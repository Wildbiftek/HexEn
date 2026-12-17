"""Dragonfly-inspired Hexagon V81 analytical cost model, wave ranker, and K0-K6 floor model.

Independently authored for HexEn based on published Hexagon V81 HVX/HMX/UDMA architectural
constraints (2 KiB Crouton geometry, 8-HVX thread waves, 16-bit 2D-UDMA row-stride ceiling,
:deep HMX packets at K>=64, and VTCM raw+crouton co-residency).
"""
from __future__ import annotations

import argparse
from collections import defaultdict
import json
import math
from pathlib import Path
import shutil
import subprocess

import numpy as np

from scripts import tune_npu_strips as q

ROOT = q.ROOT
VTCM_BYTES = 8 * 1024 * 1024
HVX_THREADS = 8
HVX_VEC_BYTES = 128
CROUTON_BYTES = 2048
UDMA_2D_MAX_STRIDE = 65535


def crouton_tile_shape(dtype_bits: int) -> dict:
    """Return 2 KiB Crouton geometry and HVX shuffle pass count for U8 or U16."""
    if dtype_bits == 16:
        return {
            "dtype_bits": 16,
            "tile_shape": (8, 32, 2),
            "logical_mn": (32, 32),
            "bytes": CROUTON_BYTES,
            "shuffle_passes": 1,
        }
    if dtype_bits == 8:
        return {
            "dtype_bits": 8,
            "tile_shape": (8, 8, 32),
            "logical_mn": (64, 32),
            "bytes": CROUTON_BYTES,
            "shuffle_passes": 2,
        }
    raise ValueError(f"Unsupported Crouton element width: {dtype_bits}")


def hmx_deep_eligible(k_dim: int) -> bool:
    """Dragonfly HMX :deep packet rule: K >= 64 and aligned to 32-element Crouton depth."""
    return bool(k_dim >= 64 and k_dim % 32 == 0)


def wave_efficiency(pieces: int, threads: int = HVX_THREADS) -> float:
    """Fraction of 8-HVX thread slots filled across ceil(pieces / threads) waves."""
    if pieces <= 0:
        return 1.0
    waves = math.ceil(pieces / threads)
    return pieces / (threads * waves)


def _tensor_shape(t: list[str]) -> tuple[int, ...]:
    return tuple(map(int, t[7:-1]))


def _tensor_bytes(t: list[str]) -> int:
    return (math.prod(_tensor_shape(t)) * int(t[2]) + 7) // 8


def _params_map(node: dict) -> dict:
    return {p["name"]: p.get("values", p.get("value")) for p in node.get("params", [])}


def score_graph(nodes: list[dict], tensors: list[list[str]]) -> dict:
    """Compute Dragonfly V81 architectural diagnostics and analytical cost proxy."""
    n_ops = max(len(nodes), 1)
    first_def: dict[int, int] = {}
    last_use: dict[int, int] = {}
    for idx, op in enumerate(nodes):
        for tid in op["outputs"]:
            first_def.setdefault(tid, idx)
        for tid in op["inputs"]:
            last_use[tid] = idx

    # 1. 16-bit 2D-UDMA row-stride ceiling (W * C * elem_bytes > 65,535 B)
    live_tids = {tid for op in nodes for tid in op["inputs"] + op["outputs"]}
    udma_overflows = []
    udma_overflow_bytes = 0
    for tid in sorted(live_tids):
        t = tensors[tid]
        if t[1] == "3":
            continue
        dims = _tensor_shape(t)
        if len(dims) != 4:
            continue
        bits = int(t[2])
        b, h, w, c = dims
        if b != 1:
            continue
        row_stride = w * c * (bits // 8)
        if row_stride > UDMA_2D_MAX_STRIDE:
            nbytes = _tensor_bytes(t)
            udma_overflow_bytes += nbytes
            udma_overflows.append({
                "name": t[0],
                "shape": list(dims),
                "bits": bits,
                "row_stride_bytes": row_stride,
                "bytes": nbytes,
            })

    # 2. Long-lived skip tensors (span > 40% of DAG)
    long_skips = []
    skip_spill_bytes = 0
    for tid, start in first_def.items():
        if tensors[tid][1] == "3":
            continue
        end = last_use.get(tid, start)
        span = end - start
        if span > 0.4 * n_ops:
            nbytes = _tensor_bytes(tensors[tid])
            skip_spill_bytes += nbytes
            long_skips.append({
                "name": tensors[tid][0],
                "bits": int(tensors[tid][2]),
                "bytes": nbytes,
                "span": span,
            })
    long_skips.sort(key=lambda x: -x["bytes"])

    # 3. Duplicate Convert nodes sharing (input_tid, dtype, scale, zp)
    seen_converts: dict[tuple, str] = {}
    dup_converts = []
    dup_convert_bytes = 0
    for op in nodes:
        if op["type"] != "Convert" or len(op["inputs"]) != 1 or len(op["outputs"]) != 1:
            continue
        src = op["inputs"][0]
        dst = op["outputs"][0]
        td = tensors[dst]
        sig = (src, td[2], td[3], td[4], td[5])
        if sig in seen_converts:
            nbytes = _tensor_bytes(td)
            dup_convert_bytes += nbytes
            dup_converts.append({
                "original": seen_converts[sig],
                "duplicate": op["name"],
                "bytes": nbytes,
                "out_bits": int(td[2]),
            })
        else:
            seen_converts[sig] = op["name"]

    # 4. HMX :deep eligibility + attention layout/wave/VTCM cost
    deep_ops = 0
    shallow_ops = 0
    compute_units = 0.0
    layout_bounce_units = 0.0
    zp_bias_units = 0.0
    wave_penalty_units = 0.0
    vtcm_spill_units = 0.0
    overhang_slices = 0
    strip_count = 0
    strip_wave_effs = []
    block_strips: dict[str, list[int]] = defaultdict(list)

    vtcm_budget = max(VTCM_BYTES - min(skip_spill_bytes, VTCM_BYTES // 2), 2 * 1024 * 1024)

    for op in nodes:
        kind = op["type"]
        params = _params_map(op)
        if kind == "StridedSlice" and op["name"].endswith("_qs"):
            out_t = tensors[op["outputs"][0]]
            dims = _tensor_shape(out_t)
            if len(dims) == 4 and dims[2] > 8 and dims[2] % 32 != 0:
                overhang_slices += 1
        elif kind == "Conv2d":
            in_t = tensors[op["inputs"][0]]
            out_t = tensors[op["outputs"][0]]
            _, h, w, cin = _tensor_shape(in_t)
            cout = _tensor_shape(out_t)[-1]
            bits = int(in_t[2])
            macs = h * w * cin * cout
            if hmx_deep_eligible(cin):
                deep_ops += 1
                eff_div = 1.0
            else:
                shallow_ops += 1
                eff_div = 0.72
            dtype_mul = 1.0 if bits == 8 else 1.85
            compute_units += (macs / 1e6) * dtype_mul / eff_div
        elif kind == "MatMul":
            a_t = tensors[op["inputs"][0]]
            b_t = tensors[op["inputs"][1]]
            out_t = tensors[op["outputs"][0]]
            a_dims = _tensor_shape(a_t)
            b_dims = _tensor_shape(b_t)
            if len(a_dims) < 3:
                continue
            batch = math.prod(a_dims[:-2])
            m_dim, k_dim = a_dims[-2], a_dims[-1]
            trans_b = bool(params.get("transpose_in1", False))
            n_dim = b_dims[-2] if trans_b else b_dims[-1]
            bits = int(a_t[2])
            elem_bytes = bits // 8
            cinfo = crouton_tile_shape(bits)
            if hmx_deep_eligible(k_dim):
                deep_ops += 1
                eff_div = 1.0
            else:
                shallow_ops += 1
                eff_div = 0.72

            macs = batch * m_dim * k_dim * n_dim
            dtype_mul = 1.0 if bits == 8 else 1.85
            compute_units += (macs / 1e6) * dtype_mul / eff_div

            # Tile count & Crouton shuffle cost
            tiles_a = math.ceil((batch * m_dim * k_dim * elem_bytes) / CROUTON_BYTES)
            tiles_b = math.ceil((batch * k_dim * n_dim * elem_bytes) / CROUTON_BYTES)
            shuff = cinfo["shuffle_passes"]

            if trans_b:
                # QNN HTP transpose_in1=True triggers ForceFormat_Flat + Transpose.2D + ForceFormat_Crouton
                layout_bounce_units += 0.0042 * (tiles_a + 3.2 * tiles_b) * (1.0 + 0.35 * (shuff - 1))
                strip_count += 1
                block = op["name"].split("_")[0]
                block_strips[block].append(batch)
                # Window-batch 8-HVX wave efficiency
                we = wave_efficiency(batch, HVX_THREADS)
                strip_wave_effs.append((batch, we))
                wave_penalty_units += (1.0 - we) * batch * 0.006 * elem_bytes
            else:
                # transpose_in1=False (P*V or pre-transposed K) avoids the flat transpose bounce
                layout_bounce_units += 0.0011 * (tiles_b) * (1.0 + 0.35 * (shuff - 1))

            # Unsigned zero-point row-sum compensation cost (Q has zp!=0, Softmax P has zp==0)
            if int(a_t[5]) != 0:
                zp_bias_units += 0.0018 * tiles_a * elem_bytes

            # VTCM raw + crouton working-set pressure for this strip
            ws_raw = batch * (m_dim * k_dim + k_dim * n_dim + m_dim * n_dim) * elem_bytes
            ws_total = int(ws_raw * 2.2)  # raw + Crouton co-residency
            if ws_total > vtcm_budget:
                vtcm_spill_units += (ws_total - vtcm_budget) / (1024 * 1024) * 0.85

    # Strip-count wave efficiency per block (blocks with many strips vs 8-HVX wave multiples)
    block_strip_waves = {}
    for b, batches in sorted(block_strips.items()):
        block_strip_waves[b] = {
            "strips": len(batches),
            "windows": batches,
            "strip_count_wave_eff": wave_efficiency(len(batches), HVX_THREADS),
            "mean_batch_wave_eff": sum(wave_efficiency(w) * w for w in batches) / max(sum(batches), 1),
        }

    udma_stride_units = (udma_overflow_bytes / (1024 * 1024)) * 0.045
    skip_spill_units = (skip_spill_bytes / (1024 * 1024)) * 0.14
    mean_strip_wave_eff = (
        sum(w * e for w, e in strip_wave_effs) / max(sum(w for w, _ in strip_wave_effs), 1)
        if strip_wave_effs else 1.0
    )
    composite = (
        compute_units
        + layout_bounce_units
        + zp_bias_units
        + wave_penalty_units
        + vtcm_spill_units
        + udma_stride_units
        + skip_spill_units
    )

    return {
        "nodes": len(nodes),
        "udma_stride_overflows": {
            "count": len(udma_overflows),
            "bytes": udma_overflow_bytes,
            "tensors": udma_overflows[:16],
        },
        "long_skips": {
            "bytes": skip_spill_bytes,
            "tensors": long_skips[:8],
        },
        "duplicate_converts": {
            "count": len(dup_converts),
            "bytes": dup_convert_bytes,
            "sites": dup_converts,
        },
        "hmx_deep": {"deep_ops": deep_ops, "shallow_ops": shallow_ops},
        "attention": {
            "strip_count": strip_count,
            "mean_batch_wave_eff": mean_strip_wave_eff,
            "overhang_qs_slices": overhang_slices,
            "blocks_sample": {k: block_strip_waves[k] for k in list(block_strip_waves)[:6]},
        },
        "components": {
            "compute": round(compute_units, 4),
            "layout_bounce": round(layout_bounce_units, 4),
            "zp_bias": round(zp_bias_units, 4),
            "wave_penalty": round(wave_penalty_units, 4),
            "vtcm_spill": round(vtcm_spill_units, 4),
            "udma_stride": round(udma_stride_units, 4),
            "skip_spill": round(skip_spill_units, 4),
        },
        "composite_score": round(composite, 4),
    }


def _score_row_partition(rows: list[int], win_w: int, dtype_bits: int, max_win: int = 384) -> dict:
    """Score one candidate attention strip row partition for 8-HVX wave balance and VTCM fit."""
    batches = [r * win_w for r in rows]
    if any(b <= 0 or b > max_win for b in batches):
        raise ValueError(f"Illegal window batch in {batches}")
    elem_bytes = dtype_bits // 8
    # Batch-level 8-HVX wave occupancy + strip-launch count overhead + variance (tail imbalance)
    mean_we = sum(wave_efficiency(b) * b for b in batches) / sum(batches)
    strip_we = wave_efficiency(len(batches))
    # Prefer fewer strips (less Concat/Slice overhead), uniform strip heights, and high 8-HVX fill
    mean_b = sum(batches) / len(batches)
    imbalance = math.sqrt(sum((b - mean_b) ** 2 for b in batches) / len(batches)) / max(mean_b, 1.0)
    # Live single-stage working set (Q+K+Scores raw + Crouton co-residency in 8 MiB VTCM)
    peak_ws_mib = (max(batches) * (64 * 32 * 2 + 64 * 64) * elem_bytes * 1.5) / (1024 * 1024)
    vtcm_pen = max(0.0, peak_ws_mib - 6.0) * 0.65
    launch_pen = len(batches) * 0.025
    cost = (1.0 - mean_we) * 1.4 + (1.0 - strip_we) * 0.45 + imbalance * 0.55 + launch_pen + vtcm_pen
    return {
        "rows": rows,
        "strips": len(rows),
        "batches": batches,
        "max_batch": max(batches),
        "mean_batch_wave_eff": round(mean_we, 4),
        "strip_count_wave_eff": round(strip_we, 4),
        "imbalance": round(imbalance, 4),
        "peak_ws_MiB": round(peak_ws_mib, 3),
        "score": round(cost, 4),
    }


def wave_strip_plan(nodes: list[dict], tensors: list[list[str]], blocks: tuple[str, ...] | None = None,
                    max_win: int = 384) -> dict:
    """Select the lowest-cost 8-HVX wave-balanced non-stock strip plan for outer blocks."""
    if blocks is None:
        end_block = "b70" if any(n["name"] == "b70_end" for n in nodes) else "b30"
        blocks = ("b00", end_block)
    plan = {}
    details = {}
    for block in blocks:
        _, _, stock_rows, win_w = q.inspect_block(nodes, tensors, block)
        win_h = sum(stock_rows)
        sc = next(n for n in nodes if n["name"].startswith(block + "_h0") and n["name"].endswith("_sc"))
        bits = int(tensors[sc["inputs"][0]][2])
        candidates = []
        seen = set()
        max_step = max(1, min(win_h, max_win // win_w))
        # Uniform partitions
        for step in range(2, max_step + 1):
            parts = q.partition(win_h, step)
            key_p = tuple(parts)
            if key_p not in seen:
                seen.add(key_p)
                candidates.append(_score_row_partition(parts, win_w, bits, max_win))
        # Balanced near-uniform partitions (split win_h into k strips of floor/ceil)
        for k in range(math.ceil(win_h / max_step), min(win_h, 24) + 1):
            base, rem = divmod(win_h, k)
            if base < 1 or (base + (1 if rem else 0)) * win_w > max_win:
                continue
            parts = [base + 1] * rem + [base] * (k - rem)
            key_p = tuple(parts)
            if key_p not in seen:
                seen.add(key_p)
                candidates.append(_score_row_partition(parts, win_w, bits, max_win))
        stock_score = _score_row_partition(list(stock_rows), win_w, bits, max_win)
        candidates.sort(key=lambda c: (c["score"], c["strips"]))
        best = next((c for c in candidates if c["rows"] != list(stock_rows)), candidates[0])
        plan[block] = best["rows"]
        details[block] = {
            "win_h": win_h,
            "win_w": win_w,
            "stock": stock_score,
            "selected": best,
            "top5": candidates[:5],
        }
    return {"plan": plan, "details": details}


def spearman_rank_corr(xs: list[float], ys: list[float]) -> float:
    """Compute Spearman rank correlation coefficient without external stats dependencies."""
    if len(xs) != len(ys) or len(xs) < 2:
        return 0.0

    def _ranks(vals: list[float]) -> list[float]:
        order = sorted(range(len(vals)), key=lambda i: vals[i])
        ranks = [0.0] * len(vals)
        i = 0
        while i < len(vals):
            j = i
            while j + 1 < len(vals) and vals[order[j + 1]] == vals[order[i]]:
                j += 1
            avg = 0.5 * (i + j) + 1.0
            for k in range(i, j + 1):
                ranks[order[k]] = avg
            i = j + 1
        return ranks

    rx, ry = _ranks(xs), _ranks(ys)
    mx, my = sum(rx) / len(rx), sum(ry) / len(ry)
    num = sum((a - mx) * (b - my) for a, b in zip(rx, ry))
    den = math.sqrt(sum((a - mx) ** 2 for a in rx) * sum((b - my) ** 2 for b in ry))
    return (num / den) if den > 0 else 0.0


def pairwise_concordance(scores: list[float], actual_ms: list[float]) -> float:
    """Fraction of pairs where lower predicted score agrees with lower measured latency."""
    total = 0
    agree = 0
    for i in range(len(scores)):
        for j in range(i + 1, len(scores)):
            if actual_ms[i] == actual_ms[j]:
                continue
            total += 1
            if (scores[i] < scores[j] and actual_ms[i] < actual_ms[j]) or (
                scores[i] > scores[j] and actual_ms[i] > actual_ms[j]
            ):
                agree += 1
    return (agree / total) if total else 0.0


# --- Offline Mojo / Custom-Kernel (K0-K6) Toolchain Probe & Reference Math ---


def probe_mojo_toolchain() -> dict:
    """Inspect local WSL/Mojo/LLVM availability without modifying OS settings."""
    wsl_bin = shutil.which("wsl.exe") or shutil.which("wsl")
    wsl_installed = False
    wsl_status_text = "wsl.exe not found"
    if wsl_bin:
        try:
            proc = subprocess.run([wsl_bin, "--status"], capture_output=True, timeout=10)
            raw = proc.stdout or proc.stderr
            # wsl.exe outputs UTF-16LE on Windows
            try:
                text = raw.decode("utf-16le").strip()
            except UnicodeDecodeError:
                text = raw.decode("utf-8", errors="replace").strip()
            wsl_status_text = " ".join(text.replace("\x00", "").split())
            wsl_installed = proc.returncode == 0 and "not installed" not in wsl_status_text.lower()
        except Exception as exc:
            wsl_status_text = f"probe error: {exc}"
    mojo_bin = shutil.which("mojo")
    return {
        "wsl_present": bool(wsl_bin),
        "wsl_installed": wsl_installed,
        "wsl_status": wsl_status_text,
        "mojo_on_host": mojo_bin,
        "can_compile_dragonfly_mojo": bool(mojo_bin or wsl_installed),
        "reproducible_wsl_compile_note": (
            "Requires WSL2 Ubuntu + Modular MAX/Mojo SDK + Hexagon SDK toolchain; "
            "signed Windows Secured-Core NPU still requires QNN HTP signed skels for live execution."
        ),
    }


def _crouton_pack_u16(mat: np.ndarray) -> np.ndarray:
    """Pack [32, 32] uint16 tile into Hexagon V81 [8, 4, 8, 2] / 2 KiB Crouton layout."""
    if mat.shape != (32, 32):
        raise ValueError("Expected (32, 32) tile")
    # Logical (32 rows, 32 cols) -> (4 row-groups of 8, 8 row-in-group, 16 col-pairs, 2)
    return mat.reshape(4, 8, 16, 2).transpose(0, 2, 1, 3).copy()


def _crouton_unpack_u16(tile: np.ndarray) -> np.ndarray:
    return tile.transpose(0, 2, 1, 3).reshape(32, 32).copy()


def _crouton_transpose_u16_butterfly(tile: np.ndarray) -> np.ndarray:
    """Dragonfly-style in-Crouton transpose on a packed [32, 32] U16 tile (3-pass butterfly)."""
    # Unpack-free index permutation equivalent to Dragonfly vdealh/vshuffh + vror passes
    a = _crouton_unpack_u16(tile)
    # 3-stage power-of-2 recursive 2x2 / 4x4 / 8x8 / 16x16 block transpose
    b = a.reshape(2, 16, 2, 16).transpose(2, 1, 0, 3).reshape(32, 32)
    b = b.reshape(2, 2, 8, 2, 2, 8).transpose(0, 4, 2, 3, 1, 5).reshape(32, 32)
    b = b.reshape(4, 2, 4, 4, 2, 4).transpose(0, 4, 2, 3, 1, 5).reshape(32, 32)
    b = b.reshape(8, 2, 2, 8, 2, 2).transpose(0, 4, 2, 3, 1, 5).reshape(32, 32)
    b = b.reshape(16, 2, 16, 2).transpose(0, 3, 2, 1).reshape(32, 32)
    return _crouton_pack_u16(b)


def k0_k6_reference(q_f32: np.ndarray, k_f32: np.ndarray, v_f32: np.ndarray,
                    bias_f32: np.ndarray, eps: float = 1e-6) -> dict:
    """NumPy host reference for K0-K6 fused 64x32 window attention + in-Crouton K^T check."""
    # Inputs: [1, 8*R, 8*C, 32], bias: [1, 1, 64, 64]
    _, h, w, d = q_f32.shape
    if h % 8 != 0 or w % 8 != 0 or d != 32:
        raise ValueError("Expected [1, 8R, 8C, 32]")
    # K1: Per-pixel L2Norm along C=32
    qn = q_f32 / np.maximum(np.linalg.norm(q_f32, axis=-1, keepdims=True), np.float32(eps))
    kn = k_f32 / np.maximum(np.linalg.norm(k_f32, axis=-1, keepdims=True), np.float32(eps))

    # K2: 8x8 window pack -> [W_win, 64, 32]
    r_win, c_win = h // 8, w // 8
    def pack(x):
        return x.reshape(r_win, 8, c_win, 8, d).transpose(0, 2, 1, 3, 4).reshape(r_win * c_win, 64, d)

    qw, kw, vw = pack(qn), pack(kn), pack(v_f32)

    # K3: Verify in-Crouton 32x32 butterfly transpose exactness on quantized U16 K sub-tiles
    k_u16 = np.clip(np.rint(kw[0, :32, :] * 16384.0 + 32768.0), 0, 65535).astype(np.uint16)
    ct_tile = _crouton_pack_u16(k_u16)
    ct_t = _crouton_unpack_u16(_crouton_transpose_u16_butterfly(ct_tile))
    k3_exact = bool(np.array_equal(ct_t, k_u16.T))

    # K4: Q * K^T + bias -> Softmax
    scores = np.matmul(qw, np.swapaxes(kw, -1, -2))
    logits = scores + bias_f32.reshape(1, 64, 64)
    logits_shift = logits - logits.max(axis=-1, keepdims=True)
    probs = np.exp(logits_shift)
    probs = probs / probs.sum(axis=-1, keepdims=True)

    # K5: P * V -> [W_win, 64, 32]
    attn_w = np.matmul(probs, vw)

    # K6: Window unpack back to [1, 8R, 8C, 32]
    out = attn_w.reshape(r_win, c_win, 8, 8, d).transpose(0, 2, 1, 3, 4).reshape(1, h, w, d)
    return {
        "k3_crouton_transpose_exact": k3_exact,
        "output": out,
        "windows": r_win * c_win,
    }


def k0_k6_cycle_floor(dtype_bits: int, windows: int = 1) -> dict:
    """Analytical Hexagon V81 packet/cycle floor for fused 64x32 window attention.

    Assumes 8 HVX threads executing in parallel alongside 1 HMX matrix unit in VTCM,
    with K^T transposed in-Crouton (zero ForceFormat_Flat bounce) and Softmax staying in Crouton.
    """
    cinfo = crouton_tile_shape(dtype_bits)
    shuff = cinfo["shuffle_passes"]
    # Per-window tile counts for 64x32 Q/K/V and 64x64 scores/probs
    if dtype_bits == 16:
        # 64x32 U16 = 4 KiB = 2 Croutons (32x32 each); 64x64 U16 = 8 KiB = 4 Croutons
        qkv_tiles = 2
        score_tiles = 4
        hmx_qk_cycles = 2 * 2 * 36   # 4 output 32x32 tiles, K=32 shallow packets
        hmx_pv_cycles = 2 * 2 * 36   # 2 output 32x32 tiles, K=64 (:deep 2-step)
    else:
        # 64x32 U8 = 2 KiB = 1 Crouton (64x32); 64x64 U8 = 4 KiB = 2 Croutons
        qkv_tiles = 1
        score_tiles = 2
        hmx_qk_cycles = 2 * 24       # 2 output tiles, K=32 U8
        hmx_pv_cycles = 1 * 32       # 1 output tile, K=64 (:deep U8)

    # HVX packets per window (single-thread work; divides across 8 HVX threads)
    k1_l2norm_hvx = 64 * (4 if dtype_bits == 16 else 3)
    k2_pack_hvx = 3 * qkv_tiles * (16 * shuff)
    k3_kt_butterfly_hvx = qkv_tiles * (48 * shuff)
    k4_bias_softmax_hvx = score_tiles * (260 if dtype_bits == 16 else 185)
    k6_unpack_hvx = qkv_tiles * (16 * shuff)

    hvx_work_per_win = k1_l2norm_hvx + k2_pack_hvx + k3_kt_butterfly_hvx + k4_bias_softmax_hvx + k6_unpack_hvx
    hmx_cycles_per_win = hmx_qk_cycles + hmx_pv_cycles
    # Wall-clock timeline floor across `windows` windows on 8 HVX + 1 HMX overlapped
    total_hvx_wall = math.ceil(windows / HVX_THREADS) * hvx_work_per_win
    total_hmx_wall = windows * hmx_cycles_per_win
    fused_timeline_floor = max(total_hvx_wall, total_hmx_wall)
    return {
        "dtype_bits": dtype_bits,
        "windows": windows,
        "hvx_work_per_window_cycles": hvx_work_per_win,
        "hmx_per_window_cycles": hmx_cycles_per_win,
        "fused_timeline_floor_cycles": fused_timeline_floor,
        "fused_cycles_per_window_wall": round(fused_timeline_floor / max(windows, 1), 2),
        "breakdown_hvx_per_win": {
            "K1_l2norm": k1_l2norm_hvx,
            "K2_pack": k2_pack_hvx,
            "K3_kt_butterfly": k3_kt_butterfly_hvx,
            "K4_bias_softmax": k4_bias_softmax_hvx,
            "K6_unpack": k6_unpack_hvx,
        },
    }


def evaluate_ranker(records: list[dict]) -> dict:
    """Compare Dragonfly analytical score vs spill and work-cycles against measured median_ms."""
    if len(records) < 2:
        return {"count": len(records), "error": "Need at least 2 measured trials"}
    actual = [r["median_ms"] for r in records]
    df_scores = [r["dragonfly_score"] for r in records]
    spills = [r["spill_bytes"] for r in records]
    out = {
        "count": len(records),
        "dragonfly_spearman": round(spearman_rank_corr(df_scores, actual), 4),
        "dragonfly_concordance": round(pairwise_concordance(df_scores, actual), 4),
        "spill_spearman": round(spearman_rank_corr(spills, actual), 4),
        "spill_concordance": round(pairwise_concordance(spills, actual), 4),
    }
    with_cycles = [r for r in records if r.get("work_cycles") is not None]
    if len(with_cycles) >= 2:
        cyc = [r["work_cycles"] for r in with_cycles]
        act_c = [r["median_ms"] for r in with_cycles]
        out["work_cycles_count"] = len(with_cycles)
        out["work_cycles_spearman"] = round(spearman_rank_corr(cyc, act_c), 4)
        out["work_cycles_concordance"] = round(pairwise_concordance(cyc, act_c), 4)
    return out


def lint_graph(
    nodes: list[dict],
    tensors: list[list[str]],
    *,
    opt_level: int = 3,
    is_monolith_a640: bool = False,
) -> dict:
    """Pre-compile Hexagon V81 architectural lint checks before invoking graphFinalize."""
    score = score_graph(nodes, tensors)
    findings: list[dict] = []

    # 1. Rank-5+ Transpose prohibition (-66.1% generic HVX scalar/gather fallback on V81)
    for op in nodes:
        if op["type"] != "Transpose":
            continue
        in_rank = max((len(_tensor_shape(tensors[i])) for i in op["inputs"]), default=0)
        out_rank = max((len(_tensor_shape(tensors[i])) for i in op["outputs"]), default=0)
        rank = max(in_rank, out_rank)
        if rank >= 5:
            findings.append({
                "code": "ERR_RANK5_TRANSPOSE",
                "severity": "error",
                "op": op["name"],
                "detail": f"Rank-{rank} Transpose triggers a generic HVX fallback (~66% slower on V81); keep Transpose <= 4D.",
            })

    # 2. Monolithic A640 O=3 compile cliff prohibition
    in_dims = _tensor_shape(tensors[0]) if tensors else ()
    spatial_640 = len(in_dims) == 4 and in_dims[1] >= 360 and in_dims[2] >= 640
    if opt_level >= 3 and (is_monolith_a640 or (spatial_640 and len(nodes) > 6000)):
        findings.append({
            "code": "ERR_MONOLITH_A640_O3",
            "severity": "error",
            "op": None,
            "detail": f"O={opt_level} on a monolithic {len(nodes)}-node 640x360 graph hits the HTP compile cliff; partition with O=3 edges + O=2 core.",
        })

    # 3. O=3 8,000-node budget guard
    if opt_level >= 3 and len(nodes) >= 8000:
        findings.append({
            "code": "ERR_O3_NODE_BUDGET",
            "severity": "error",
            "op": None,
            "detail": f"Graph has {len(nodes)} nodes at O={opt_level} (V81 HTP O=3 ceiling is <8,000 nodes).",
        })

    # 4. 16-bit 2D-UDMA row-stride ceiling (> 65,535 B)
    for item in score["udma_stride_overflows"]["tensors"]:
        findings.append({
            "code": "WARN_UDMA_16BIT_STRIDE",
            "severity": "warn",
            "op": item["name"],
            "detail": f"Row stride {item['row_stride_bytes']} B exceeds 16-bit 2D-UDMA limit (65,535 B) on shape {item['shape']}.",
        })

    # 5. Duplicate Convert ops sharing input & output quantization encoding
    for item in score["duplicate_converts"]["sites"]:
        findings.append({
            "code": "WARN_DUPLICATE_CONVERT",
            "severity": "warn",
            "op": item["duplicate"],
            "detail": f"Duplicate Convert matching {item['original']} ({item['bytes']} B, {item['out_bits']}-bit).",
        })

    # 6. Unhoisted U16 long skips narrowed to U8 only after spanning > 400 ops
    first_def: dict[int, int] = {}
    for idx, op in enumerate(nodes):
        for tid in op["outputs"]:
            first_def.setdefault(tid, idx)
    for idx, op in enumerate(nodes):
        if op["type"] != "Convert" or len(op["inputs"]) != 1 or len(op["outputs"]) != 1:
            continue
        src, dst = op["inputs"][0], op["outputs"][0]
        if int(tensors[src][2]) == 16 and int(tensors[dst][2]) == 8:
            span = idx - first_def.get(src, idx)
            if span > 400:
                findings.append({
                    "code": "WARN_UNHOISTED_LONG_SKIP",
                    "severity": "warn",
                    "op": op["name"],
                    "detail": f"U16->U8 Convert on {tensors[src][0]} occurs {span} ops after definition; consider hoisting earlier if live.",
                })

    error_count = sum(1 for f in findings if f["severity"] == "error")
    warn_count = sum(1 for f in findings if f["severity"] == "warn")
    return {
        "ok": error_count == 0,
        "opt_level": opt_level,
        "nodes": len(nodes),
        "error_count": error_count,
        "warn_count": warn_count,
        "findings": findings,
        "score": score,
    }


def lint_path(target: Path, *, opt_level: int | None = None) -> dict:
    """Lint either one graph directory (graph.json) or an entire bundle directory (session.json)."""
    target = Path(target)
    if (target / "session.json").is_file():
        cfg = q.read(target / "session.json")
        default_opt = int(cfg.get("graph_options", {}).get("opt_level", 3))
        preset = cfg.get("preset", "")
        results = {}
        ok = True
        for entry in cfg.get("graphs", []):
            gname = entry["name"]
            gpath = Path(entry["graph"])
            if not gpath.is_absolute():
                gpath = target / gpath
            eff_opt = int(opt_level if opt_level is not None else entry.get("graph_options", {}).get("opt_level", default_opt))
            ns, ts = q.load_graph(gpath)
            is_mono = (preset == "preset-a" and gname == "g_640")
            rep = lint_graph(ns, ts, opt_level=eff_opt, is_monolith_a640=is_mono)
            results[gname] = rep
            ok = ok and rep["ok"]
        return {"ok": ok, "target": target.name, "graphs": results}
    ns, ts = q.load_graph(target)
    eff_opt = 3 if opt_level is None else int(opt_level)
    return lint_graph(ns, ts, opt_level=eff_opt)


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--graph", type=Path, help="Inspect one HexEn graph directory (containing graph.json)")
    ap.add_argument("--lint", type=Path, help="Run pre-compile V81 lint checks on one graph dir or a bundle dir")
    ap.add_argument("--opt-level", type=int, choices=[1, 2, 3], default=None, help="Override HTP opt_level for --lint")
    ap.add_argument("--strict", action="store_true", help="Treat lint warnings as errors (non-zero exit)")
    ap.add_argument("--probe-mojo", action="store_true", help="Report local WSL/Mojo toolchain availability")
    args = ap.parse_args()
    if args.probe_mojo:
        print(json.dumps(probe_mojo_toolchain(), indent=2))
    if args.graph:
        ns, ts = q.load_graph(args.graph)
        print(json.dumps({
            "score": score_graph(ns, ts),
            "wave_plan": wave_strip_plan(ns, ts),
        }, indent=2))
    if args.lint:
        report = lint_path(args.lint, opt_level=args.opt_level)
        print(json.dumps(report, indent=2))
        has_warns = (
            any(r["warn_count"] > 0 for r in report["graphs"].values())
            if "graphs" in report else report["warn_count"] > 0
        )
        if not report["ok"] or (args.strict and has_warns):
            raise SystemExit(1)


if __name__ == "__main__":
    main()
