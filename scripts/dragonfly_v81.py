"""Dragonfly-inspired Hexagon V81 analytical cost model, wave ranker, and K0-K6 floor model.

Source-guided heuristics for the local QNN configuration. Tile geometry follows
Dragonfly. Packet costs, shuffle counts and overlap are analytical assumptions.
See docs/DRAGONFLY_V81_STUDY.md for the target differences and measurements.
"""
from __future__ import annotations

import argparse
from collections import defaultdict
from dataclasses import dataclass
import json
import math
from pathlib import Path
import re
import shutil
import subprocess

import numpy as np

from scripts import tune_npu_strips as q

ROOT = q.ROOT
VTCM_BYTES = 8 * 1024 * 1024
VTCM_RESERVE_BYTES = 256 * 1024
HVX_THREADS = 8
HVX_BESIDE_HMX = 7
HVX_VEC_BYTES = 128
CROUTON_BYTES = 2048
UDMA_2D_MAX_STRIDE = 65535


@dataclass(frozen=True)
class V81TargetSpec:
    """Dragonfly-inspired Hexagon V81 target specification (modeled on target.mojo)."""

    arch: int = 81
    vtcm_bytes: int = VTCM_BYTES
    vtcm_reserve_bytes: int = VTCM_RESERVE_BYTES
    hvx_workers: int = HVX_THREADS
    hvx_beside_hmx: int = HVX_BESIDE_HMX
    hvx_vec_bytes: int = HVX_VEC_BYTES
    crouton_tile_bytes: int = CROUTON_BYTES
    hmx_deep_k: int = 64
    udma_max_stride: int = UDMA_2D_MAX_STRIDE
    o3_safe_nodes: int = 6000
    max_graph_nodes: int = 8000

    @property
    def usable_vtcm_bytes(self) -> int:
        return self.vtcm_bytes - self.vtcm_reserve_bytes


V81_TARGET = V81TargetSpec()
V73_TARGET = V81TargetSpec(
    arch=73,
    vtcm_bytes=VTCM_BYTES,
    vtcm_reserve_bytes=VTCM_RESERVE_BYTES,
    hvx_workers=4,
    hvx_beside_hmx=3,
    hvx_vec_bytes=HVX_VEC_BYTES,
    crouton_tile_bytes=CROUTON_BYTES,
    hmx_deep_k=64,
    udma_max_stride=UDMA_2D_MAX_STRIDE,
    o3_safe_nodes=6000,
    max_graph_nodes=8000,
)
_BLOCK_PREFIX_RE = re.compile(r"^([bm]\d+)")


def get_target_spec(arch: str | int = "v81", *, vtcm_mb: int | None = None) -> V81TargetSpec:
    """Return Dragonfly target spec for Hexagon V81 (X2) or V73 (X1 Community Preview)."""
    key = str(arch).strip().lower()
    base = V73_TARGET if key in ("v73", "73") else V81_TARGET
    if vtcm_mb is None or vtcm_mb * 1024 * 1024 == base.vtcm_bytes:
        return base
    return V81TargetSpec(
        arch=base.arch,
        vtcm_bytes=int(vtcm_mb) * 1024 * 1024,
        vtcm_reserve_bytes=base.vtcm_reserve_bytes,
        hvx_workers=base.hvx_workers,
        hvx_beside_hmx=base.hvx_beside_hmx,
        hvx_vec_bytes=base.hvx_vec_bytes,
        crouton_tile_bytes=base.crouton_tile_bytes,
        hmx_deep_k=base.hmx_deep_k,
        udma_max_stride=base.udma_max_stride,
        o3_safe_nodes=base.o3_safe_nodes,
        max_graph_nodes=base.max_graph_nodes,
    )


def audit_partition_ion_footprint(
    stage_dirs: list[Path],
    *,
    target: V81TargetSpec = V81_TARGET,
) -> dict:
    """Mirror QnnPartition::bind() consumer-lifetime (dims, dtype) ION slot reuse across stages."""
    stages = []
    for sd in stage_dirs:
        ns, ts = q.load_graph(sd)
        liv = analyze_vtcm_liveness(ns, ts, target=target)
        ins = [t for t in ts if t[1] == "1"]
        outs = [t for t in ts if t[1] == "2"]
        stages.append({
            "name": Path(sd).name,
            "nodes": len(ns),
            "peak_colive_mib": liv["peak_colive_mib"],
            "over_vtcm_mib": liv["over_vtcm_mib"],
            "inputs": ins,
            "outputs": outs,
        })
    last_consumer: dict[str, int] = {}
    for si in range(1, len(stages)):
        for t in stages[si]["inputs"]:
            last_consumer[t[0]] = si

    logical_edge_bytes = 0
    allocated_ion_bytes = 0
    reused_ion_slots = 0
    ion_pool: list[dict] = []
    n_stages = len(stages)
    for si, st in enumerate(stages):
        if si + 1 == n_stages:
            continue
        for t in st["outputs"]:
            name = t[0]
            if name not in last_consumer or last_consumer[name] <= si:
                continue
            bits = int(t[2])
            dims = _tensor_shape(t)
            nbytes = _tensor_bytes(t)
            logical_edge_bytes += nbytes
            reused = False
            for slot in ion_pool:
                if slot["busy_until"] < si and slot["bits"] == bits and slot["dims"] == dims:
                    slot["busy_until"] = last_consumer[name]
                    reused_ion_slots += 1
                    reused = True
                    break
            if not reused:
                allocated_ion_bytes += nbytes
                ion_pool.append({"dims": dims, "bits": bits, "bytes": nbytes, "busy_until": last_consumer[name]})

    return {
        "stage_count": n_stages,
        "logical_edge_bytes": logical_edge_bytes,
        "logical_edge_mib": round(logical_edge_bytes / (1024 * 1024), 3),
        "allocated_ion_bytes": allocated_ion_bytes,
        "allocated_ion_mib": round(allocated_ion_bytes / (1024 * 1024), 3),
        "saved_ion_bytes": max(0, logical_edge_bytes - allocated_ion_bytes),
        "saved_ion_mib": round(max(0, logical_edge_bytes - allocated_ion_bytes) / (1024 * 1024), 3),
        "reused_ion_slots": reused_ion_slots,
        "stages": [
            {
                "name": s["name"],
                "nodes": s["nodes"],
                "peak_colive_mib": s["peak_colive_mib"],
                "over_vtcm_mib": s["over_vtcm_mib"],
            }
            for s in stages
        ],
    }


def crouton_tile_shape(dtype_bits: int) -> dict:
    """Return 2 KiB Crouton geometry and assumed HVX shuffle pass count for U8 or U16."""
    if dtype_bits == 16:
        return {
            "dtype_bits": 16,
            "tile_shape": (16, 32, 2),
            "logical_mn": (32, 32),
            "bytes": CROUTON_BYTES,
            "shuffle_passes": 1,
        }
    if dtype_bits == 8:
        return {
            "dtype_bits": 8,
            "tile_shape": (16, 32, 4),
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


def crouton_d32_bytes(dims: tuple[int, ...], bits: int) -> int:
    """Physical 2 KiB Crouton D32 footprint for rank-4/rank-3 activations."""
    if not dims or bits not in (8, 16):
        return (math.prod(dims) * max(bits, 8) + 7) // 8 if dims else 0
    elem_bytes = bits // 8
    raw = math.prod(dims) * elem_bytes
    if len(dims) == 4:
        b, h, w, c = dims
        # Crouton aligns spatial rows/cols to 8/32 and depth to 32 channels (2 KiB atoms).
        c_pad = math.ceil(max(c, 1) / 32) * 32
        hw_pad = math.ceil(max(h * w, 1) / 64) * 64
        return max(raw, b * hw_pad * c_pad * elem_bytes)
    return max(raw, math.ceil(raw / CROUTON_BYTES) * CROUTON_BYTES)


def _block_prefix(name: str) -> str:
    m = _BLOCK_PREFIX_RE.match(name or "")
    return m.group(1) if m else "other"


def analyze_vtcm_liveness(
    nodes: list[dict],
    tensors: list[list[str]],
    target: V81TargetSpec = V81_TARGET,
) -> dict:
    """Compute exact topological [first_def, last_use] co-live VTCM working-set profile.

    Modeled on Dragonfly's conv_vtcm.mojo / matmul_smem_alloc.mojo / mha.mojo liveness
    budgeter: evaluates simultaneous activation + Crouton + long-skip residency at every
    op index against `target.usable_vtcm_bytes` (7.75 MiB on Hexagon V81).
    """
    n_ops = len(nodes)
    if n_ops == 0:
        return {
            "usable_vtcm_bytes": target.usable_vtcm_bytes,
            "usable_vtcm_mib": round(target.usable_vtcm_bytes / (1024 * 1024), 3),
            "peak_raw_bytes": 0,
            "peak_raw_mib": 0.0,
            "peak_colive_bytes": 0,
            "peak_colive_mib": 0.0,
            "peak_op_index": 0,
            "peak_op_name": "",
            "over_vtcm_budget_bytes": 0,
            "over_vtcm_mib": 0.0,
            "over_vtcm_op_count": 0,
            "over_vtcm_op_fraction": 0.0,
            "block_peak_mib": {},
            "long_live_skips": [],
        }

    first_def: dict[int, int] = {}
    last_use: dict[int, int] = {}
    matrix_tids: set[int] = set()
    for idx, op in enumerate(nodes):
        is_mat = op["type"] in ("MatMul", "Conv2d", "DepthwiseConv2d")
        for tid in op["inputs"]:
            if tensors[tid][1] == "3":
                continue
            if tensors[tid][1] == "1":
                first_def.setdefault(tid, 0)
            else:
                first_def.setdefault(tid, idx)
            last_use[tid] = idx
            if is_mat:
                matrix_tids.add(tid)
        for tid in op["outputs"]:
            if tensors[tid][1] == "3":
                continue
            first_def.setdefault(tid, idx)
            last_use[tid] = max(last_use.get(tid, idx), idx)
            if tensors[tid][1] == "2":
                last_use[tid] = n_ops - 1
            if is_mat:
                matrix_tids.add(tid)

    raw_delta = [0] * (n_ops + 1)
    eff_delta = [0] * (n_ops + 1)
    long_live_skips: list[dict] = []

    for tid, start in first_def.items():
        t = tensors[tid]
        if t[1] == "3":
            continue
        end = last_use.get(tid, start)
        dims = _tensor_shape(t)
        bits = int(t[2])
        raw_b = _tensor_bytes(t)
        # Matrix ops materialize Crouton D32 physical layout alongside raw/staging edges.
        eff_b = crouton_d32_bytes(dims, bits) if tid in matrix_tids else raw_b
        raw_delta[start] += raw_b
        raw_delta[min(end + 1, n_ops)] -= raw_b
        eff_delta[start] += eff_b
        eff_delta[min(end + 1, n_ops)] -= eff_b
        span = end - start
        if span >= 50:
            long_live_skips.append({
                "name": t[0],
                "bits": bits,
                "bytes": raw_b,
                "first_def": start,
                "last_use": end,
                "span": span,
            })

    long_live_skips.sort(key=lambda x: (-x["bytes"], -x["span"]))

    cur_raw = 0
    cur_eff = 0
    peak_raw = 0
    peak_eff = 0
    peak_idx = 0
    over_count = 0
    usable = target.usable_vtcm_bytes
    block_peak: dict[str, int] = {}

    for idx, op in enumerate(nodes):
        cur_raw += raw_delta[idx]
        cur_eff += eff_delta[idx]
        if cur_raw > peak_raw:
            peak_raw = cur_raw
        if cur_eff > peak_eff:
            peak_eff = cur_eff
            peak_idx = idx
        if cur_eff > usable:
            over_count += 1
        blk = _block_prefix(op["name"])
        if cur_eff > block_peak.get(blk, 0):
            block_peak[blk] = cur_eff

    over_bytes = max(0, peak_eff - usable)
    return {
        "usable_vtcm_bytes": usable,
        "usable_vtcm_mib": round(usable / (1024 * 1024), 3),
        "peak_raw_bytes": peak_raw,
        "peak_raw_mib": round(peak_raw / (1024 * 1024), 3),
        "peak_colive_bytes": peak_eff,
        "peak_colive_mib": round(peak_eff / (1024 * 1024), 3),
        "peak_op_index": peak_idx,
        "peak_op_name": nodes[peak_idx]["name"],
        "over_vtcm_budget_bytes": over_bytes,
        "over_vtcm_mib": round(over_bytes / (1024 * 1024), 3),
        "over_vtcm_op_count": over_count,
        "over_vtcm_op_fraction": round(over_count / max(n_ops, 1), 4),
        "block_peak_mib": {k: round(v / (1024 * 1024), 3) for k, v in sorted(block_peak.items())},
        "long_live_skips": long_live_skips[:12],
    }


def recommend_partition_plan(
    nodes: list[dict],
    tensors: list[list[str]],
    *,
    opt_level: int = 3,
    target: V81TargetSpec = V81_TARGET,
    o3_max_stage_nodes: int = 2500,
) -> dict:
    """Recommend monolithic O=3 vs heterogeneous O=3/O=2 or boundary-isolated stages."""
    liveness = analyze_vtcm_liveness(nodes, tensors, target=target)
    in_dims = _tensor_shape(tensors[0]) if tensors else ()
    spatial_w = in_dims[2] if len(in_dims) == 4 else 0
    spatial_h = in_dims[1] if len(in_dims) == 4 else 0
    is_preseta = any(op["name"].startswith("b70_") for op in nodes)

    # Collect block index extents for cut recommendations.
    block_counts: dict[str, int] = defaultdict(int)
    for op in nodes:
        blk = _block_prefix(op["name"])
        if blk.startswith("b"):
            block_counts[blk] += 1
    max_blk = max((int(k[1:]) for k in block_counts if k[1:].isdigit()), default=0)

    if len(nodes) > target.o3_safe_nodes or opt_level < 3:
        # Deep / high-node graph (e.g., Preset A 640): isolate <2500-node high-res edges at O=3,
        # keep deep interior stage at O=2 to avoid HTP O=3 compile cliff while eliminating boundary spill.
        if is_preseta and max_blk >= 70:
            cuts = [0, 4, 8, 61, 65, 69]
        else:
            cuts = [0, max(1, max_blk - 1)] if max_blk >= 2 else []
        strategy = "heterogeneous_o3_edges_o2_core"
        rationale = (
            f"{len(nodes)} nodes exceeds O=3 safe budget ({target.o3_safe_nodes}) or uses O={opt_level}; "
            f"peak co-live VTCM is {liveness['peak_colive_mib']:.2f} MiB vs {liveness['usable_vtcm_mib']:.2f} MiB usable. "
            f"Partition high-res boundary stages (<{o3_max_stage_nodes} nodes) at O=3 and keep deep core at O=2."
        )
    elif spatial_w >= 640 and liveness["peak_colive_mib"] > 16.0 and max_blk >= 30:
        cuts = [0, max_blk - 1]
        strategy = "boundary_isolation_o3"
        rationale = (
            f"High-resolution {spatial_w}x{spatial_h} graph fits O=3 node budget ({len(nodes)}) but reaches "
            f"{liveness['peak_colive_mib']:.2f} MiB peak co-live VTCM; optional 3-stage boundary isolation "
            f"(cuts={tuple(cuts)}) cuts spill without dropping O=3."
        )
    else:
        cuts = []
        strategy = "monolithic_o3"
        rationale = (
            f"Graph ({len(nodes)} nodes, peak co-live {liveness['peak_colive_mib']:.2f} MiB) fits within "
            f"monolithic O=3 compile and VTCM guidelines; partitioning overhead is unnecessary."
        )

    return {
        "strategy": strategy,
        "recommended_cuts": cuts,
        "o3_max_stage_nodes": o3_max_stage_nodes,
        "nodes": len(nodes),
        "spatial": [spatial_w, spatial_h],
        "peak_colive_mib": liveness["peak_colive_mib"],
        "over_vtcm_mib": liveness["over_vtcm_mib"],
        "rationale": rationale,
    }


def score_graph(
    nodes: list[dict],
    tensors: list[list[str]],
    *,
    target: V81TargetSpec = V81_TARGET,
) -> dict:
    """Compute Dragonfly V81 architectural diagnostics and analytical cost proxy."""
    n_ops = max(len(nodes), 1)
    liveness = analyze_vtcm_liveness(nodes, tensors, target=target)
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

            # Moving K's transpose into the source does not remove the score
            # product or prove that QNN has eliminated its layout work.
            if trans_b or op["name"].endswith("_sc"):
                layout_bounce_units += 0.0042 * (tiles_a + 3.2 * tiles_b) * (1.0 + 0.35 * (shuff - 1))
                strip_count += 1
                block = op["name"].split("_")[0]
                block_strips[block].append(batch)
                # Window-batch 8-HVX wave efficiency
                we = wave_efficiency(batch, HVX_THREADS)
                strip_wave_effs.append((batch, we))
                wave_penalty_units += (1.0 - we) * batch * 0.006 * elem_bytes
            else:
                # P*V has lower measured format cost in the sampled controls.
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
    colive_spill_units = (
        liveness["over_vtcm_mib"] * (2.8 + 8.0 * liveness["over_vtcm_op_fraction"])
    )
    rank5_transposes = 0
    for op in nodes:
        if op["type"] != "Transpose":
            continue
        in_r = max((len(_tensor_shape(tensors[i])) for i in op["inputs"]), default=0)
        out_r = max((len(_tensor_shape(tensors[i])) for i in op["outputs"]), default=0)
        if max(in_r, out_r) >= 5:
            rank5_transposes += 1
    rank5_transpose_units = rank5_transposes * 1200.0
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
        + colive_spill_units
        + rank5_transpose_units
        + udma_stride_units
        + skip_spill_units
    )

    return {
        "nodes": len(nodes),
        "target_spec": {
            "arch": target.arch,
            "usable_vtcm_mib": round(target.usable_vtcm_bytes / (1024 * 1024), 3),
            "hvx_workers": target.hvx_workers,
            "hvx_beside_hmx": target.hvx_beside_hmx,
        },
        "liveness": {
            "peak_raw_mib": liveness["peak_raw_mib"],
            "peak_colive_mib": liveness["peak_colive_mib"],
            "over_vtcm_mib": liveness["over_vtcm_mib"],
            "over_vtcm_op_count": liveness["over_vtcm_op_count"],
            "over_vtcm_op_fraction": liveness["over_vtcm_op_fraction"],
            "peak_op_name": liveness["peak_op_name"],
        },
        "rank5_transposes": rank5_transposes,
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
            "colive_spill": round(colive_spill_units, 4),
            "rank5_transpose": round(rank5_transpose_units, 4),
            "udma_stride": round(udma_stride_units, 4),
            "skip_spill": round(skip_spill_units, 4),
        },
        "composite_score": round(composite, 4),
    }


def score_schedule(
    nodes: list[dict],
    tensors: list[list[str]],
    *,
    opt_level: int = 3,
    target: V81TargetSpec = V81_TARGET,
) -> dict:
    """Score a candidate schedule including O=3 node-cliff guard and co-live VTCM pressure."""
    rep = score_graph(nodes, tensors, target=target)
    cliff = 5000.0 if (opt_level >= 3 and len(nodes) > target.o3_safe_nodes) else 0.0
    rep["opt_level"] = opt_level
    rep["components"]["o3_cliff"] = cliff
    rep["composite_score"] = round(rep["composite_score"] + cliff, 4)
    return rep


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
        "can_compile_dragonfly_mojo": None if mojo_bin or wsl_installed else False,
        "reproducible_wsl_compile_note": (
            "A host compiler or WSL alone does not verify Hexagon code generation. "
            "Verify the matching Dragonfly compiler plugin and SDK with an offline build."
        ),
    }


def _crouton_pack_u16(mat: np.ndarray) -> np.ndarray:
    """Spatial-major D32 atom, 16 pairs of rows with interleaved uint16 lanes."""
    if mat.shape[-2:] != (32, 32) or mat.dtype != np.uint16:
        raise ValueError("Expected 32 by 32 uint16 tiles")
    return mat.reshape(*mat.shape[:-2], 16, 2, 32).swapaxes(-2, -1).copy()


def _crouton_unpack_u16(tile: np.ndarray) -> np.ndarray:
    if tile.shape[-3:] != (16, 32, 2) or tile.dtype != np.uint16:
        raise ValueError("Expected spatial-major uint16 tiles")
    return tile.swapaxes(-2, -1).reshape(*tile.shape[:-3], 32, 32)


def _crouton_transpose_u16_butterfly(tile: np.ndarray) -> np.ndarray:
    """Host permutation oracle. This does not simulate HVX instructions or latency."""
    if tile.shape[-3:] != (16, 32, 2) or tile.dtype != np.uint16:
        raise ValueError("Expected spatial-major uint16 tiles")
    pairs = tile.reshape(*tile.shape[:-3], 16, 16, 2, 2)
    return pairs.swapaxes(-4, -3).swapaxes(-2, -1).reshape(tile.shape)


def k0_k6_reference(q_f32: np.ndarray, k_f32: np.ndarray, v_f32: np.ndarray,
                    bias_f32: np.ndarray, eps: float = 1e-6) -> dict:
    """NumPy host reference for K0-K6 fused 64x32 window attention + in-Crouton K^T check."""
    # Inputs: [1, 8*R, 8*C, 32], bias: [1, 1, 64, 64]
    batch, h, w, d = q_f32.shape
    if (batch != 1 or k_f32.shape != q_f32.shape or v_f32.shape != q_f32.shape
            or min(h,w) <= 0 or h % 8 != 0 or w % 8 != 0 or d != 32):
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
    k_u16 = np.clip(np.rint(kw.reshape(-1,32,32) * 16384.0 + 32768.0), 0, 65535).astype(np.uint16)
    ct_tile = _crouton_pack_u16(k_u16)
    ct_t = _crouton_unpack_u16(_crouton_transpose_u16_butterfly(ct_tile))
    k3_exact = bool(np.array_equal(ct_t, k_u16.swapaxes(-2,-1)))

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
    q.require(windows > 0, "Positive window count required")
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
        # Sensitivity only: reserve one HVX worker-cycle per active HMX
        # cycle, as in the AIC200 scheduling budget. Neither is a QNN timing.
        "seven_beside_hmx_cycles": max(fused_timeline_floor,
            math.ceil((windows * hvx_work_per_win + total_hmx_wall) / HVX_THREADS)),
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
    target: V81TargetSpec = V81_TARGET,
) -> dict:
    """Pre-compile Hexagon V81/V73 architectural lint checks before invoking graphFinalize."""
    score = score_graph(nodes, tensors, target=target)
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
                "detail": f"Rank-{rank} Transpose is excluded by the B512 packing regression. Use at most four axes.",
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
        "peak_colive_mib": score["liveness"]["peak_colive_mib"],
        "over_vtcm_mib": score["liveness"]["over_vtcm_mib"],
        "error_count": error_count,
        "warn_count": warn_count,
        "findings": findings,
        "score": score,
    }


def lint_path(
    target: Path,
    *,
    opt_level: int | None = None,
    include_liveness: bool = False,
    include_partition: bool = False,
    hw_target: V81TargetSpec = V81_TARGET,
) -> dict:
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
            rep = lint_graph(ns, ts, opt_level=eff_opt, is_monolith_a640=is_mono, target=hw_target)
            if include_liveness:
                rep["liveness_detail"] = analyze_vtcm_liveness(ns, ts, target=hw_target)
            if include_partition:
                rep["partition_recommendation"] = recommend_partition_plan(ns, ts, opt_level=eff_opt, target=hw_target)
            results[gname] = rep
            ok = ok and rep["ok"]
        return {"ok": ok, "target": target.name, "arch": hw_target.arch, "graphs": results}
    ns, ts = q.load_graph(target)
    eff_opt = 3 if opt_level is None else int(opt_level)
    rep = lint_graph(ns, ts, opt_level=eff_opt, target=hw_target)
    if include_liveness:
        rep["liveness_detail"] = analyze_vtcm_liveness(ns, ts, target=hw_target)
    if include_partition:
        rep["partition_recommendation"] = recommend_partition_plan(ns, ts, opt_level=eff_opt, target=hw_target)
    return rep


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--graph", type=Path, help="Inspect one HexEn graph directory (containing graph.json)")
    ap.add_argument("--bundle", type=Path, help="Target a HexEn bundle directory (containing session.json)")
    ap.add_argument("--arch", choices=["v81", "v73"], default="v81", help="Target Hexagon architecture spec (v81 or v73)")
    ap.add_argument("--vtcm-mb", type=int, default=None, help="Optional VTCM size override in MiB (e.g. 4 or 8)")
    ap.add_argument("--lint", nargs="?", const="__BUNDLE__", default=None,
                    help="Run pre-compile V81/V73 lint checks on a graph/bundle path (or --bundle)")
    ap.add_argument("--audit-partition", type=Path, default=None,
                    help="Audit cross-stage consumer-lifetime ION pooling and VTCM liveness for a partitioned bundle")
    ap.add_argument("--liveness", action="store_true", help="Include co-live topological VTCM liveness profile")
    ap.add_argument("--recommend-partition", action="store_true",
                    help="Include heterogeneous O=3/O=2 stage-partition recommendation")
    ap.add_argument("--opt-level", type=int, choices=[1, 2, 3], default=None, help="Override HTP opt_level for --lint")
    ap.add_argument("--strict", action="store_true", help="Treat lint warnings as errors (non-zero exit)")
    ap.add_argument("--probe-mojo", action="store_true", help="Report local WSL/Mojo toolchain availability")
    args = ap.parse_args()
    hw_target = get_target_spec(args.arch, vtcm_mb=args.vtcm_mb)
    if args.probe_mojo:
        print(json.dumps(probe_mojo_toolchain(), indent=2))
    if args.audit_partition is not None:
        bdir = Path(args.audit_partition)
        um = q.read(bdir / "unified_manifest.json")
        out = {}
        for g in um.get("graphs", []):
            pnames = g.get("partition_graphs")
            if pnames:
                out[g["name"]] = audit_partition_ion_footprint([bdir / "graphs" / pn for pn in pnames], target=hw_target)
        print(json.dumps({"bundle": bdir.name, "arch": hw_target.arch, "partitions": out}, indent=2))
    if args.graph:
        ns, ts = q.load_graph(args.graph)
        out = {
            "score": score_graph(ns, ts, target=hw_target),
            "wave_plan": wave_strip_plan(ns, ts),
        }
        if args.liveness:
            out["liveness"] = analyze_vtcm_liveness(ns, ts, target=hw_target)
        if args.recommend_partition:
            out["partition_recommendation"] = recommend_partition_plan(
                ns, ts, opt_level=3 if args.opt_level is None else args.opt_level, target=hw_target
            )
        print(json.dumps(out, indent=2))
    if args.lint is not None:
        lint_target = args.bundle if args.lint == "__BUNDLE__" else Path(args.lint)
        if lint_target is None:
            ap.error("--lint requires a path or --bundle <dir>")
        report = lint_path(
            lint_target,
            opt_level=args.opt_level,
            include_liveness=args.liveness,
            include_partition=args.recommend_partition,
            hw_target=hw_target,
        )
        print(json.dumps(report, indent=2))
        has_warns = (
            any(r["warn_count"] > 0 for r in report["graphs"].values())
            if "graphs" in report else report["warn_count"] > 0
        )
        if not report["ok"] or (args.strict and has_warns):
            raise SystemExit(1)
    elif args.bundle and (args.liveness or args.recommend_partition):
        report = lint_path(
            args.bundle,
            opt_level=args.opt_level,
            include_liveness=args.liveness,
            include_partition=args.recommend_partition,
            hw_target=hw_target,
        )
        print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
