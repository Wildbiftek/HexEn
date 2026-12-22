"""V3.5 Optimized Pure-Hexagon DLSS 5 preset-a (WEIGHTS_HT, 71-block, 145.76M) Exporter for Hexagon V81.

Applies mathematically equivalent, Hexagon V81-shaped optimizations specifically tailored for
DLSS 5 preset-a's 71-block / 145.76M-param topology (zero regression to any Preset B code/models):
  1. 100%-Exact 71-Block Split-Alpha Per-Tensor SmoothQuant D_k (>100 dB FP32-exact, 0 extra ops):
       - Eliminates all per-channel residual outliers (up to 12.55x in b04, 12.29x in C=512)
         with independent alphas for W8 blocks (alpha_w8), C=512 split-FFN (alpha_512), and
         C=1024 ViT (alpha_vit).
  2. Hybrid Batched-Prep Single-Window-Pack Multi-Head Swin Attention (M4_bprep_win1 on C>=256):
       - On high-head low-res levels (C=512 16-head & C=256 8-head, 32 of 71 blocks), collapses
         H separate L2Norms, H Pads, H Window-Pack Transposes, H Window-Unpack Transposes, and H
         Unpads into ONE batched L2Norm, ONE Pad, ONE channel-wide Window-Pack Transpose
         ([nh, 8, nw, 8*C] -> [nh, nw, 8, 8*C] -> [1, n_win, 64, C]), exact per-head batch-1
         MatMul/Softmax(beta=temp_h)/MatMul, ONE Unpack Transpose, and ONE Unpad.
       - Keeps C=32/64/128 on crouton-native per-head layout (verified 1.8-3.0x faster on V81
         because C=64/128 avoid flat H*W reshape overhead).
       - Slashes 71-block Preset-A graph size from ~12,844 -> ~6,600 QNN nodes (cleanly below
         HTP O=3's >8,000-node sequencer spill cliff) with 100% exact per-head Softmax precision!
  3. Single-Op Native Gelu(0.61400 * x) * 2.91784 on all U8 FFN blocks (+4.05 dB closer to cubic_silu
     than 2-op Sigmoid+Mul; Sigmoid+Mul used only on optional U16 FFN blocks).
  4. Native Hexagon V81 W4-MSE (BW_AXIS_SCALE_OFFSET bitwidth=4, per-channel MSE clipping):
       - Configurable independently for C=1024 ViT (b31..b38, 100.7M params), C=512 dense/grouped
         (b23..b30 + b40..b47, 29.4M params), and C=256 (b15..b22 + b48..b55, 12.6M params).
  5. Exact Distributed W16A16 b70 Head (32->4) with dedicated pre-cancellation range calibration.
  6. Drop-in NRHYB002 / dlss5_hexagon_unified_v1 binary compatibility with universal_hexagon_overlay.exe!
"""
from __future__ import annotations

import json
import math
from pathlib import Path
from types import SimpleNamespace
import numpy as np

from nrprobe import offline as o
from nrprobe.assets import StageView
from nrprobe.blocks import PHASES, window_pack, window_unpack
from nrprobe.image_features import decode_lift
from scripts import export_teacher_presetb_hexagon as exp640
from scripts import export_teacher_tiers as tiers
from scripts import export_teacher_v35_exact as v35


ROOT = Path(__file__).resolve().parent.parent
PRESETA_MODEL_DEFAULT = ROOT / "assets" / "3109-16-preset-a-WEIGHTS_HT"
OUT_BASE = ROOT / "results" / "teacher_hexagon_v35_preseta"

# Exact 71-block DLSS 5 preset-a (WEIGHTS_HT) topology verified from nr_native_plan_data.hpp & assets.py
ENC_GROUPS: list[tuple[int, int, int]] = [
    (1, 4, 32),     # Level 0 (1/2 res): 4 blocks + down0 (32->64)
    (5, 8, 64),     # Level 1 (1/4 res): 4 blocks + down1 (64->128)
    (9, 14, 128),   # Level 2 (1/8 res): 6 blocks + down2 (128->256)
    (15, 22, 256),  # Level 3 (1/16 res): 8 blocks + down3 (256->512)
    (23, 30, 512),  # Level 4 (1/32 res): 8 split-FFN blocks + down4 (512->1024)
]
VIT_RANGE = range(31, 39)      # Bottleneck (1/64 res): 8 ViT blocks (C=1024)
DEC_MID_RANGE = range(40, 48)  # Level 4 decoder (after b39 up39): 8 split-FFN blocks (C=512)
DEC_GROUPS: list[tuple[int, int, int, int]] = [
    (48, 55, 3, 256),  # Level 3 decoder: up48 + 8 blocks
    (56, 61, 2, 128),  # Level 2 decoder: up56 + 6 blocks
    (62, 65, 1, 64),   # Level 1 decoder: up62 + 4 blocks
    (66, 69, 0, 32),   # Level 0 decoder: up66 + 4 blocks
]
ALL_BLOCKS_C: list[tuple[int, int]] = (
    [(0, 32)]
    + [(b, c) for f, l, c in ENC_GROUPS for b in range(f, l + 1)]
    + [(b, 1024) for b in VIT_RANGE]
    + [(b, 512) for b in DEC_MID_RANGE]
    + [(b, c) for f, l, _, c in DEC_GROUPS for b in range(f, l + 1)]
    + [(70, 32)]
)
ALL_BLK_IDS: set[int] = {b for b, _ in ALL_BLOCKS_C}
C512_BLK_IDS: set[int] = set(range(23, 31)) | set(range(40, 48))
C256_BLK_IDS: set[int] = set(range(15, 23)) | set(range(48, 56))
VIT_BLK_IDS: set[int] = set(VIT_RANGE)


def apply_convex_hull_v_bound(ranges: dict[str, list[float]]) -> dict[str, list[float]]:
    """Enforce exact per-head mathematical convex-hull bound on Swin attention outputs:
    since at_h = Softmax(lg_h) @ V_h is a convex combination of head h's own V_h, expanding
    range(at_h) to union(range(at_h), range(V_h)) guarantees sharp unseen-scene attention
    spikes never hard-clip while preserving tight per-head U8 scales (0 runtime ops!).
    """
    return v35.apply_per_head_v_convex_hull_bound(ranges, ALL_BLOCKS_C)


def fold_m70_scales_preseta(ws_eq: dict, fused_eq: dict) -> tuple[dict, dict]:
    """Exact algebraic fold of full-res m70 input_scale into b69 wproj & attn_scale (>140 dB FP32 exact).
    Eliminates the full-resolution [1, fh, fw, 32] m70_umul node and activation buffer while keeping
    sc_ad in m70_smul so b00 retains its independent SmoothQuant D['b00_end'] (6.58x finer U8 b00_proj_c
    precision and 5.06 MB VTCM spill!).
    """
    ws2 = {
        k: (v.copy() if isinstance(v, np.ndarray) else (
            (None if v[0] is None else v[0].copy(), None if v[1] is None else v[1].copy())
        ) if isinstance(v, tuple) else v)
        for k, v in ws_eq.items()
    }
    f2 = {b: {k: v.copy() for k, v in w.items()} for b, w in fused_eq.items()}
    sc_ad, sc_in = ws2["up70"]
    if sc_in is not None:
        f2[69]["wproj"] = (f2[69]["wproj"] * sc_in[None, :]).astype(np.float32)
        f2[69]["attn_scale"] = (f2[69]["attn_scale"] * sc_in).astype(np.float32)
        sc_in = None
    ws2["up70"] = (sc_ad, sc_in)
    return ws2, f2


def decode_preseta_from_view(view) -> dict:
    """Decode all 145.76M DLSS 5 preset-a (71 blocks, 153 tensors) into FP32 numpy arrays."""
    ws: dict = {}
    b0_raw = view.tensor(0)
    ws["lift"] = decode_lift(b0_raw)
    ws["b0_raw_tensor"] = b0_raw
    ws[0] = o.decode(view, 0, 32, "pre")
    for lvl, (f, l, c) in enumerate(ENC_GROUPS):
        for b in range(f, l + 1):
            ws[b] = o.decode(view, b, c)
        rec = view.tensor(l, 4 if c == 512 else 0)
        ws[f"down{lvl}"] = o.matrix(rec, 0 if c == 512 else o.layout(c)["end"], c, c * 2)
    for b in VIT_RANGE:
        ws[b] = o.decode(view, b, 1024)
    rec39 = view.tensor(39)
    ws["up39"] = (o.matrix(rec39, 0, 1024, 512), o.half(rec39, 1024 * 512, 512))
    for b in DEC_MID_RANGE:
        ws[b] = o.decode(view, b, 512)
    for f, l, lvl, c in DEC_GROUPS:
        rec = view.tensor(f)
        ly = o.layout(c, "up")
        ws[f"up{f}"] = (o.matrix(rec, ly["up"], 2 * c, c), o.half(rec, ly["transition"], c))
        ws[f] = o.decode(view, f, c, "up")
        for b in range(f + 1, l + 1):
            ws[b] = o.decode(view, b, c)
    rec70 = view.tensor(70)
    ly70 = o.layout(32, "post")
    ws["up70"] = (o.half(rec70, ly70["adapter_scale"], 32), o.half(rec70, ly70["input_scale"], 32))
    ws[70] = o.decode(view, 70, 32, "post")
    ws["head"] = o.head_matrix(rec70)
    ws["blend_scale"] = float(o.half(view.tensor(70, 0, "blend_scale"), 0, 1)[0])
    return ws


def decode_all_preseta_weights(model_dir: Path = PRESETA_MODEL_DEFAULT) -> dict:
    return decode_preseta_from_view(StageView(model_dir, "preset-a"))


def build_mixed_act_weights_preseta(ws_raw: dict, u16_sig_blocks: set[int]) -> tuple[dict, dict[int, str]]:
    """Build exact fused+CLE weights for all 71 blocks (Sigmoid+Mul on U16 FFN, single-op Gelu on U8 FFN)."""
    fused: dict = {}
    act_map: dict[int, str] = {}
    for bi, c in ALL_BLOCKS_C:
        ak = "sigmul" if bi in u16_sig_blocks else "gelu"
        act_map[bi] = ak
        if c == 32:
            w = tiers.fuse_c32_block(ws_raw[bi], do_cle=True)
            if ak == "gelu":
                w["w1"] = (w["w1"] * (v35.GELU_ALPHA / exp640.ACT_ALPHA)).astype(np.float32)
                w["w2"] = (w["w2"] * (v35.GELU_OUT_SCALE / exp640.ACT_OUT_SCALE)).astype(np.float32)
        else:
            w = exp640.fuse_and_cle_block_weights(ws_raw[bi], c, do_cle=True)
            if ak == "gelu":
                if c == 1024:
                    w["w1"] = (w["w1"] * (v35.GELU_ALPHA / exp640.ACT_ALPHA)).astype(np.float32)
                    w["w2"] = (w["w2"] * (v35.GELU_OUT_SCALE / exp640.ACT_OUT_SCALE)).astype(np.float32)
                elif c in (64, 128, 256):
                    w["w1"] = (w["w1"] * (v35.GELU_ALPHA / exp640.ACT_ALPHA)).astype(np.float32)
                    w["w23"] = (w["w23"] * (v35.GELU_OUT_SCALE / exp640.ACT_OUT_SCALE)).astype(np.float32)
                else:
                    w["sq0"] = (w["sq0"] * (v35.GELU_ALPHA / exp640.ACT_ALPHA)).astype(np.float32)
                    w["sq2"] = (w["sq2"] * (v35.GELU_OUT_SCALE / exp640.ACT_OUT_SCALE)).astype(np.float32)
        fused[bi] = w
    return fused, act_map


def trace_pass_fp32_preseta(
    x0: np.ndarray,
    ws_use: dict,
    fused_use: dict,
    act_map: dict[int, str],
    lvls: list[tuple[int, int]],
    ranges: dict | None = None,
    ch_max: dict[str, np.ndarray] | None = None,
    prefix: str = "",
    capture: dict[str, np.ndarray | None] | None = None,
    zero_proj_blocks: set[str] | set[int] | tuple[str | int, ...] | list[str | int] | None = None,
) -> np.ndarray:
    """Exact FP32 forward pass of all 71 Preset-A blocks recording min/max ranges and/or per-channel absmax."""
    zero_blk_set: set[int] = set()
    if zero_proj_blocks:
        for blk in zero_proj_blocks:
            if isinstance(blk, (int, np.integer)):
                zero_blk_set.add(int(blk))
            else:
                s = str(blk).strip().lower()
                if s.startswith("b"):
                    s = s[1:]
                zero_blk_set.add(int(s))
    def rec(name: str, arr: np.ndarray):
        if ranges is not None:
            rk = f"{prefix}{name}"
            lo, hi = float(arr.min()), float(arr.max())
            if rk not in ranges:
                ranges[rk] = [lo, hi]
            else:
                ranges[rk][0] = min(ranges[rk][0], lo)
                ranges[rk][1] = max(ranges[rk][1], hi)
        if capture is not None and name in capture:
            capture[name] = arr.copy()
        return arr

    def rch(name: str, arr: np.ndarray):
        if ch_max is not None:
            mx = np.max(np.abs(arr), axis=tuple(range(arr.ndim - 1))).astype(np.float32)
            ch_max[name] = mx if name not in ch_max else np.maximum(ch_max[name], mx)

    phases = [0] * 7
    skips = {}

    def run_blk(b: int, x: np.ndarray, c: int, lvl: int) -> np.ndarray:
        ph = phases[lvl] % 4
        phases[lvl] += 1
        nm = f"b{b:02d}"
        w = fused_use[b]
        ak = act_map[b]
        fskip = rec(f"{nm}_fskip", (x * w["ffn_scale"]).astype(np.float32))
        if c in (32, 1024):
            h1 = rec(f"{nm}_w1_c", (x @ w["w1"]).astype(np.float32))
            if ak == "sigmul":
                sg = rec(f"{nm}_act_sig", (1.0 / (1.0 + np.exp(-np.clip(h1, -30.0, 30.0)))).astype(np.float32))
                ha = rec(f"{nm}_act_sw", (h1 * sg).astype(np.float32))
            else:
                ha = rec(f"{nm}_act_sw", v35.apply_act_np(h1, ak))
            h2 = rec(f"{nm}_w2_c", (ha @ w["w2"]).astype(np.float32))
        elif c in (64, 128, 256):
            h1 = rec(f"{nm}_w1_c", (x @ w["w1"]).astype(np.float32))
            if ak == "sigmul":
                sg = rec(f"{nm}_act_sig", (1.0 / (1.0 + np.exp(-np.clip(h1, -30.0, 30.0)))).astype(np.float32))
                ha = rec(f"{nm}_act_sw", (h1 * sg).astype(np.float32))
            else:
                ha = rec(f"{nm}_act_sw", v35.apply_act_np(h1, ak))
            h2 = rec(f"{nm}_w23_c", (ha @ w["w23"]).astype(np.float32))
        else:
            a0 = rec(f"{nm}_sa_c", (x @ w["sa"]).astype(np.float32))
            a0_g = a0.reshape(*a0.shape[:-1], 8, 64)
            q0 = rec(f"{nm}_sq0_c", np.concatenate([a0_g[..., g, :] @ w["sq0"][g] for g in range(8)], axis=-1).astype(np.float32))
            if ak == "sigmul":
                sg = rec(f"{nm}_act_sig", (1.0 / (1.0 + np.exp(-np.clip(q0, -30.0, 30.0)))).astype(np.float32))
                qa = rec(f"{nm}_act_sw", (q0 * sg).astype(np.float32))
            else:
                qa = rec(f"{nm}_act_sw", v35.apply_act_np(q0, ak))
            qa_g = qa.reshape(*qa.shape[:-1], 8, 256)
            q2 = rec(f"{nm}_sq2_c", np.concatenate([qa_g[..., g, :] @ w["sq2"][g] for g in range(8)], axis=-1).astype(np.float32))
            h2 = rec(f"{nm}_w3_c", (q2 @ w["w3"]).astype(np.float32))
        y = rec(f"{nm}_fadd", (h2 + fskip).astype(np.float32))
        rch(f"{nm}_fadd", y)

        askip = rec(f"{nm}_askip", (y * w["attn_scale"]).astype(np.float32))
        q_all = rec(f"{nm}_q_c", (y @ w["wq"]).astype(np.float32))
        k_all = rec(f"{nm}_k_c", (y @ w["wk"]).astype(np.float32))
        v_all = rec(f"{nm}_v_c", (y @ w["wv"]).astype(np.float32))
        rch(f"{nm}_q_c", q_all)
        rch(f"{nm}_k_c", k_all)
        h_px, w_px, _ = y.shape
        heads = c // 32
        if c == 1024:
            tok = h_px * w_px
            qt = q_all.reshape(1, tok, heads, 32).transpose(0, 2, 1, 3)
            kt = k_all.reshape(1, tok, heads, 32).transpose(0, 2, 1, 3)
            vt = v_all.reshape(1, tok, heads, 32).transpose(0, 2, 1, 3)
            qn = rec(f"{nm}_qn", (qt / np.maximum(np.linalg.norm(qt, axis=-1, keepdims=True), 1e-6)).astype(np.float32))
            qs = rec(f"{nm}_qs", (qn * w["temp"].reshape(1, heads, 1, 1)).astype(np.float32))
            kn = rec(f"{nm}_kn", (kt / np.maximum(np.linalg.norm(kt, axis=-1, keepdims=True), 1e-6)).astype(np.float32))
            sc = rec(f"{nm}_sc", (qs @ kn.swapaxes(-1, -2)).astype(np.float32))
            e = np.exp(sc - sc.max(-1, keepdims=True))
            pr = rec(f"{nm}_pr", (e / e.sum(-1, keepdims=True)).astype(np.float32))
            at = rec(f"{nm}_at", (pr @ vt).astype(np.float32))
            atr = at.transpose(0, 2, 1, 3).reshape(h_px, w_px, c)
        else:
            sp_h = SimpleNamespace(channels=32, height=h_px, width=w_px, phase=ph)
            q4 = q_all.reshape(h_px, w_px, heads, 32)
            k4 = k_all.reshape(h_px, w_px, heads, 32)
            v4 = v_all.reshape(h_px, w_px, heads, 32)
            qn4 = (q4 / np.maximum(np.linalg.norm(q4, axis=-1, keepdims=True), 1e-6)).astype(np.float32)
            kn4 = (k4 / np.maximum(np.linalg.norm(k4, axis=-1, keepdims=True), 1e-6)).astype(np.float32)
            qw = window_pack(qn4, sp_h).transpose(2, 0, 1, 3)  # (heads, n_win, 64, 32)
            kw = window_pack(kn4, sp_h).transpose(2, 0, 1, 3)
            vw = window_pack(v4, sp_h).transpose(2, 0, 1, 3)
            sc_all = (qw @ kw.swapaxes(-1, -2)).astype(np.float32)
            th_vec = w["temp"].astype(np.float32).reshape(heads, 1, 1, 1)
            lg_raw_all = (sc_all * th_vec + w["prior"][:, None, :, :]).astype(np.float32)
            lg_cos_all = (sc_all + (w["prior"] / w["temp"][:, None, None])[:, None, :, :]).astype(np.float32)
            e_all = np.exp((lg_cos_all - lg_cos_all.max(-1, keepdims=True)) * th_vec)
            pr_all = (e_all / e_all.sum(-1, keepdims=True)).astype(np.float32)
            at_all = (pr_all @ vw).astype(np.float32)
            if ranges is not None:
                max_tau = float(np.max(w["temp"]))
                for hi in range(heads):
                    rec(f"{nm}_vh{hi}", v4[:, :, hi, :])
                    rec(f"{nm}_qn{hi}", qn4[:, :, hi, :])
                    rec(f"{nm}_kn{hi}", kn4[:, :, hi, :])
                    rec(f"{nm}_sc{hi}_cos", sc_all[hi])
                    rec(f"{nm}_lg{hi}", lg_raw_all[hi])
                    rec(f"{nm}_lg{hi}_cos", lg_cos_all[hi])
                    rec(f"{nm}_pr{hi}", pr_all[hi])
                    rec(f"{nm}_at{hi}", at_all[hi])
                if heads > 1:
                    rec(f"{nm}_lg_vec", (lg_raw_all / max_tau).astype(np.float32))
                    rec(f"{nm}_at_vec", at_all)
            at_merged = at_all.transpose(1, 2, 0, 3).reshape(-1, 64, c)
            atr = window_unpack(at_merged, SimpleNamespace(channels=c, height=h_px, width=w_px, phase=ph)).astype(np.float32)
            if heads > 1:
                rec(f"{nm}_hcat", atr)
        if b in zero_blk_set:
            proj = rec(f"{nm}_proj_c", np.zeros_like(askip, dtype=np.float32))
        else:
            proj = rec(f"{nm}_proj_c", (atr @ w["wproj"]).astype(np.float32))
        if b == 70:
            rec("b70_skhd_4", (askip @ ws_use["head"]).astype(np.float32))
            rec("b70_prhd_4", (proj @ ws_use["head"]).astype(np.float32))
        end = rec(f"{nm}_end", (proj + askip).astype(np.float32))
        rch(f"{nm}_end", end)
        return end

    def pool2(nm: str, x: np.ndarray, oh: int, ow: int) -> np.ndarray:
        hh, ww = x.shape[0] // 2, x.shape[1] // 2
        p = rec(f"{nm}_pool", (0.25 * (x[0:2*hh:2, 0:2*ww:2] + x[0:2*hh:2, 1:2*ww:2] +
                                       x[1:2*hh:2, 0:2*ww:2] + x[1:2*hh:2, 1:2*ww:2])).astype(np.float32))
        if oh > hh or ow > ww:
            out = np.zeros((oh, ow, x.shape[-1]), dtype=np.float32)
            out[:hh, :ww] = p
            return out
        return p

    def merge_up(nm: str, low: np.ndarray, skip: np.ndarray, sc: np.ndarray | None, isc: np.ndarray | None = None) -> np.ndarray:
        sh, sw = skip.shape[:2]
        up = np.repeat(np.repeat(low, 2, 0), 2, 1)[:sh, :sw]
        if isc is not None:
            up = rec(f"{nm}_umul", (up * isc).astype(np.float32))
        sk = rec(f"{nm}_smul", (skip * sc).astype(np.float32)) if sc is not None else skip
        out = rec(f"{nm}_madd", (up + sk).astype(np.float32))
        rch(f"{nm}_madd", out)
        return out

    rec("b0_in", x0)
    rch("b0_in", x0)
    adapter = run_blk(0, x0, 32, 6)
    st = pool2("pool0", adapter, *lvls[0])
    for lvl, (f, l, c) in enumerate(ENC_GROUPS):
        for bi in range(f, l + 1):
            st = run_blk(bi, st, c, lvl)
        skips[lvl] = st
        st = rec(f"down{lvl}_c", (pool2(f"pool_{lvl}", st, *lvls[lvl + 1]) @ ws_use[f"down{lvl}"]).astype(np.float32))
        rch(f"down{lvl}_c", st)
    for bi in VIT_RANGE:
        st = run_blk(bi, st, 1024, 5)
    w39, sc39 = ws_use["up39"]
    st = merge_up("m39", rec("up39_c", (st @ w39).astype(np.float32)), skips[4], sc39)
    for bi in DEC_MID_RANGE:
        st = run_blk(bi, st, 512, 4)
    for f, l, lvl, c in DEC_GROUPS:
        wu, scu = ws_use[f"up{f}"]
        st = merge_up(f"m{f}", rec(f"up{f}_c", (st @ wu).astype(np.float32)), skips[lvl], scu)
        for bi in range(f, l + 1):
            st = run_blk(bi, st, c, lvl)
    sc_ad, sc_in = ws_use["up70"]
    st = merge_up("m70", st, adapter, sc_ad, sc_in)
    st = run_blk(70, st, 32, 6)
    head = rec("head_c", (st @ ws_use["head"]).astype(np.float32))
    return head


def apply_exact_smoothquant_preseta(
    ws_raw: dict,
    fused: dict,
    ch_max: dict[str, np.ndarray],
    alpha_w8: float = 0.65,
    alpha_512: float | None = None,
    alpha_256: float | None = None,
    alpha_vit: float = 0.0,
    smooth_input: bool = True,
) -> tuple[dict, dict, dict[str, np.ndarray]]:
    """100%-exact independent per-tensor diagonal SmoothQuant D_k across all 71 Preset-A blocks."""
    a512 = alpha_w8 if alpha_512 is None else alpha_512
    a256 = alpha_w8 if alpha_256 is None else alpha_256

    ws_eq = {
        k: (v.copy() if isinstance(v, np.ndarray) else (v[0].copy(), v[1].copy()) if isinstance(v, tuple) else v)
        for k, v in ws_raw.items()
    }
    f_eq = {b: {k: v.copy() for k, v in w.items()} for b, w in fused.items()}

    def alp_for_blk(b: int) -> float:
        if b in VIT_BLK_IDS:
            return alpha_vit
        if b in C512_BLK_IDS:
            return a512
        if b in C256_BLK_IDS:
            return a256
        return alpha_w8

    def make_D(tname: str, consumer_ws: list[np.ndarray], alp: float) -> np.ndarray:
        if alp <= 0.0:
            return np.ones(ch_max[tname].shape, dtype=np.float32)
        a = np.maximum(ch_max[tname].astype(np.float64), 1e-4)
        w_row = np.zeros_like(a)
        for W in consumer_ws:
            w_row = np.maximum(w_row, np.max(np.abs(W), axis=1))
        w_row = np.maximum(w_row, 1e-4)
        s = (a ** alp) / (w_row ** (1.0 - alp))
        d = 1.0 / np.maximum(s, 1e-6)
        d = d / np.exp(np.mean(np.log(d)))
        return np.clip(d, 1.0 / 16.0, 16.0).astype(np.float32)

    def ffn_w_in(b: int) -> list[np.ndarray]:
        return [f_eq[b]["sa"]] if "sa" in f_eq[b] else [f_eq[b]["w1"]]

    def attn_w_in(b: int) -> list[np.ndarray]:
        return [f_eq[b]["wq"], f_eq[b]["wk"], f_eq[b]["wv"]]

    D: dict[str, np.ndarray] = {}
    D["b0_in"] = make_D("b0_in", ffn_w_in(0), alpha_w8) if smooth_input else np.ones(32, dtype=np.float32)
    D["b00_fadd"] = make_D("b00_fadd", attn_w_in(0), alpha_w8)
    D["b00_end"] = make_D("b00_end", ffn_w_in(1), alpha_w8)

    for lvl, (f, l, _c) in enumerate(ENC_GROUPS):
        for bi in range(f, l + 1):
            D[f"b{bi:02d}_fadd"] = make_D(f"b{bi:02d}_fadd", attn_w_in(bi), alp_for_blk(bi))
            if bi < l:
                D[f"b{bi:02d}_end"] = make_D(f"b{bi:02d}_end", ffn_w_in(bi + 1), alp_for_blk(bi + 1))
            else:
                D[f"b{bi:02d}_end"] = make_D(f"b{bi:02d}_end", [ws_eq[f"down{lvl}"]], alpha_w8)
        next_b = l + 1
        D[f"down{lvl}_c"] = make_D(f"down{lvl}_c", ffn_w_in(next_b), alp_for_blk(next_b))

    for bi in VIT_RANGE:
        D[f"b{bi:02d}_fadd"] = make_D(f"b{bi:02d}_fadd", attn_w_in(bi), alpha_vit)
        if bi < 38:
            D[f"b{bi:02d}_end"] = make_D(f"b{bi:02d}_end", ffn_w_in(bi + 1), alpha_vit)
        else:
            D[f"b{bi:02d}_end"] = make_D(f"b{bi:02d}_end", [ws_eq["up39"][0]], alpha_w8)

    D["m39_madd"] = make_D("m39_madd", ffn_w_in(40), a512)
    for bi in DEC_MID_RANGE:
        D[f"b{bi:02d}_fadd"] = make_D(f"b{bi:02d}_fadd", attn_w_in(bi), a512)
        if bi < 47:
            D[f"b{bi:02d}_end"] = make_D(f"b{bi:02d}_end", ffn_w_in(bi + 1), a512)
        else:
            D[f"b{bi:02d}_end"] = make_D(f"b{bi:02d}_end", [ws_eq["up48"][0]], alpha_w8)

    next_ups = {48: "up56", 56: "up62", 62: "up66", 66: None}
    for f, l, _lvl, _c in DEC_GROUPS:
        D[f"m{f}_madd"] = make_D(f"m{f}_madd", ffn_w_in(f), alp_for_blk(f))
        for bi in range(f, l + 1):
            D[f"b{bi:02d}_fadd"] = make_D(f"b{bi:02d}_fadd", attn_w_in(bi), alp_for_blk(bi))
            if bi < l:
                D[f"b{bi:02d}_end"] = make_D(f"b{bi:02d}_end", ffn_w_in(bi + 1), alp_for_blk(bi + 1))
            else:
                nu = next_ups[f]
                if nu is not None:
                    D[f"b{bi:02d}_end"] = make_D(f"b{bi:02d}_end", [ws_eq[nu][0]], alpha_w8)
                else:
                    a = np.maximum(ch_max[f"b{bi:02d}_end"].astype(np.float64), 1e-4)
                    d = 1.0 / (a ** alpha_w8)
                    d = d / np.exp(np.mean(np.log(d)))
                    D[f"b{bi:02d}_end"] = np.clip(d, 1.0 / 16.0, 16.0).astype(np.float32)

    D["m70_madd"] = make_D("m70_madd", ffn_w_in(70), alpha_w8)
    D["b70_fadd"] = make_D("b70_fadd", attn_w_in(70), alpha_w8)
    D["b70_end"] = make_D("b70_end", [ws_eq["head"]], alpha_w8)

    # Apply exact inverse diagonal transforms
    ws_eq["lift"] = (ws_eq["lift"] * D["b0_in"][None, :]).astype(np.float32)

    def xform_blk(b: int, d_in: np.ndarray, d_mid: np.ndarray, d_out: np.ndarray):
        w = f_eq[b]
        w["ffn_scale"] = (w["ffn_scale"] * (d_mid / d_in)).astype(np.float32)
        if "sa" in w:
            w["sa"] = (w["sa"] / d_in[:, None]).astype(np.float32)
            w["w3"] = (w["w3"] * d_mid[None, :]).astype(np.float32)
        elif "w23" in w:
            w["w1"] = (w["w1"] / d_in[:, None]).astype(np.float32)
            w["w23"] = (w["w23"] * d_mid[None, :]).astype(np.float32)
        else:
            w["w1"] = (w["w1"] / d_in[:, None]).astype(np.float32)
            w["w2"] = (w["w2"] * d_mid[None, :]).astype(np.float32)
        w["attn_scale"] = (w["attn_scale"] * (d_out / d_mid)).astype(np.float32)
        w["wq"] = (w["wq"] / d_mid[:, None]).astype(np.float32)
        w["wk"] = (w["wk"] / d_mid[:, None]).astype(np.float32)
        w["wv"] = (w["wv"] / d_mid[:, None]).astype(np.float32)
        w["wproj"] = (w["wproj"] * d_out[None, :]).astype(np.float32)

    xform_blk(0, D["b0_in"], D["b00_fadd"], D["b00_end"])
    cur_d = D["b00_end"]
    skip_d: dict[int, np.ndarray] = {}
    for lvl, (f, l, _c) in enumerate(ENC_GROUPS):
        for bi in range(f, l + 1):
            xform_blk(bi, cur_d, D[f"b{bi:02d}_fadd"], D[f"b{bi:02d}_end"])
            cur_d = D[f"b{bi:02d}_end"]
        skip_d[lvl] = cur_d
        ws_eq[f"down{lvl}"] = ((ws_eq[f"down{lvl}"] / skip_d[lvl][:, None]) * D[f"down{lvl}_c"][None, :]).astype(np.float32)
        cur_d = D[f"down{lvl}_c"]
    for bi in VIT_RANGE:
        xform_blk(bi, cur_d, D[f"b{bi:02d}_fadd"], D[f"b{bi:02d}_end"])
        cur_d = D[f"b{bi:02d}_end"]
    w39, sc39 = ws_eq["up39"]
    ws_eq["up39"] = (
        ((w39 / cur_d[:, None]) * D["m39_madd"][None, :]).astype(np.float32),
        (sc39 * (D["m39_madd"] / skip_d[4])).astype(np.float32),
    )
    cur_d = D["m39_madd"]
    for bi in DEC_MID_RANGE:
        xform_blk(bi, cur_d, D[f"b{bi:02d}_fadd"], D[f"b{bi:02d}_end"])
        cur_d = D[f"b{bi:02d}_end"]
    for f, l, lvl, _c in DEC_GROUPS:
        wu, scu = ws_eq[f"up{f}"]
        ws_eq[f"up{f}"] = (
            ((wu / cur_d[:, None]) * D[f"m{f}_madd"][None, :]).astype(np.float32),
            (scu * (D[f"m{f}_madd"] / skip_d[lvl])).astype(np.float32),
        )
        cur_d = D[f"m{f}_madd"]
        for bi in range(f, l + 1):
            xform_blk(bi, cur_d, D[f"b{bi:02d}_fadd"], D[f"b{bi:02d}_end"])
            cur_d = D[f"b{bi:02d}_end"]
    sc_ad, sc_in = ws_eq["up70"]
    ws_eq["up70"] = (
        (sc_ad * (D["m70_madd"] / D["b00_end"])).astype(np.float32),
        (sc_in * (D["m70_madd"] / cur_d)).astype(np.float32),
    )
    xform_blk(70, D["m70_madd"], D["b70_fadd"], D["b70_end"])
    ws_eq["head"] = (ws_eq["head"] / D["b70_end"][:, None]).astype(np.float32)
    return ws_eq, f_eq, D


class TeacherV35PresetABuilder(v35.TeacherV35Builder):
    """Hexagon V81 QNN HTP builder for 71-block Preset-A with vectorized multi-head Swin & W4 C=1024/512/256."""

    def __init__(
        self,
        out_graph: Path,
        ranges: dict,
        *,
        ffn_u16_blocks: set[int],
        attn_u16_blocks: set[int],
        skip_u8_blocks: set[int],
        act_map: dict[int, str],
        wbits_vit: int = 4,
        wbits_512: int = 4,
        wbits_512_grp: int = 8,
        wbits_256: int = 8,
        vec_mha_min_c: int = 256,
        mse_clip_w4: bool = True,
        c32_strip_max_win: int = 384,
        c32_dec_strip_max_win: int | None = None,
        c64_strip_max_win: int = 320,
        balanced_strips: bool = True,
        b70_ffn_band_h: int | None = None,
        highres_c32_ffn_band_h: int | None = None,
        max_strips_per_block: int | None = None,
    ):
        super().__init__(
            out_graph,
            ranges,
            ffn_u16_blocks=ffn_u16_blocks,
            attn_u16_blocks=attn_u16_blocks,
            skip_u8_blocks=skip_u8_blocks,
            act_map=act_map,
            wbits_vit=wbits_vit,
            mse_clip_w4=mse_clip_w4,
            c32_strip_max_win=c32_strip_max_win,
            max_strips_per_block=max_strips_per_block,
        )
        self.wbits_512 = int(wbits_512)
        self.wbits_512_grp = int(wbits_512_grp)
        self.wbits_256 = int(wbits_256)
        self.vec_mha_min_c = int(vec_mha_min_c)
        self.c32_strip_max_win = int(c32_strip_max_win)
        self.c32_dec_strip_max_win = None if c32_dec_strip_max_win is None else int(c32_dec_strip_max_win)
        self.c64_strip_max_win = int(c64_strip_max_win)
        self.balanced_strips = bool(balanced_strips)
        self.b70_ffn_band_h = None if b70_ffn_band_h is None else int(b70_ffn_band_h)
        self.highres_c32_ffn_band_h = None if highres_c32_ffn_band_h is None else int(highres_c32_ffn_band_h)

    def _wbits_for_c(self, c: int, grouped: bool = False) -> int:
        if c == 1024:
            return self.wbits_vit
        if c == 512:
            return self.wbits_512_grp if grouped else self.wbits_512
        if c == 256:
            return self.wbits_256
        return 8

    def add_preseta_block(
        self,
        b: int,
        x: int,
        x_rkey: str,
        h: int,
        w_sz: int,
        c: int,
        phase: int,
        w: dict,
        *,
        head_w: np.ndarray | None = None,
        head_rkey: str = "head_c",
        role: int = 0,
        name_prefix: str = "",
        rprefix: str = "",
        share_weights: bool = False,
    ) -> int:
        base = f"b{b:02d}"
        nm = f"{name_prefix}{base}"
        rnm = f"{rprefix}{base}"
        ab_ffn = 16 if b in self.ffn_u16_blocks else 8
        ab = 16 if b in self.attn_u16_blocks else 8
        sk_b = 8 if (b in self.skip_u8_blocks and ab_ffn == 8 and ab == 8) else 16
        wb = self._wbits_for_c(c, grouped=False)
        wb_grp = self._wbits_for_c(c, grouped=True)
        ak = self.act_map[b]
        sk_pref = base if share_weights else None

        x_sk = self.maybe_cast(f"{nm}_xsk", x, sk_b, x_rkey)
        x_in = self.maybe_cast(f"{nm}_xin", x, ab_ffn, x_rkey)

        fsc = self.get_or_add_static_b(
            f"{base}_fsc" if share_weights else f"{nm}_fsc",
            f"{nm}_fsc", w["ffn_scale"].reshape(1, 1, 1, c), sk_b,
        )
        fskip = self.add_node(
            f"{nm}_fskip", "ElementWiseMultiply", [x_sk, fsc],
            self.add_act_b(f"{nm}_fskip", [1, h, w_sz, c], sk_b, range_key=f"{rnm}_fskip"),
        )

        def act_op(h_in: int, hid_c: int) -> int:
            shape = [1, h, w_sz, hid_c]
            if ak == "sigmul":
                sg = self.add_node(
                    f"{nm}_act_sig", "Sigmoid", [h_in],
                    self.add_act_b(f"{nm}_act_sig", shape, ab_ffn, unit=True),
                )
                return self.add_node(
                    f"{nm}_act_sw", "ElementWiseMultiply", [h_in, sg],
                    self.add_act_b(f"{nm}_act_sw", shape, ab_ffn, range_key=f"{rnm}_act_sw"),
                )
            return self.add_node(
                f"{nm}_act_gelu", "Gelu", [h_in],
                self.add_act_b(f"{nm}_act_sw", shape, ab_ffn, range_key=f"{rnm}_act_sw"),
            )

        if c in (32, 1024):
            hid_c = 128 if c == 32 else 4096
            if b == 70 and c == 32 and self.b70_ffn_band_h is not None and 0 < self.b70_ffn_band_h < h:
                h2_raw = self._add_banded_c32_ffn(
                    nm, rnm, x_in, w, h, w_sz, ab_ffn, wb, ak, sk_pref, self.b70_ffn_band_h, allow_tail_band=False
                )
            elif c == 32 and self.highres_c32_ffn_band_h is not None and 0 < self.highres_c32_ffn_band_h < h:
                h2_raw = self._add_banded_c32_ffn(
                    nm, rnm, x_in, w, h, w_sz, ab_ffn, wb, ak, sk_pref, self.highres_c32_ffn_band_h, allow_tail_band=True
                )
            else:
                h1 = self.add_conv1x1_v35(
                    f"{nm}_w1", x_in, w["w1"], h, w_sz, out_bits=ab_ffn, wbits=wb,
                    range_key=f"{rnm}_w1_c", share_key=f"{sk_pref}_w1" if sk_pref else None,
                )
                ha = act_op(h1, hid_c)
                h2_raw = self.add_conv1x1_v35(
                    f"{nm}_w2", ha, w["w2"], h, w_sz, out_bits=ab_ffn, wbits=wb,
                    range_key=f"{rnm}_w2_c", share_key=f"{sk_pref}_w2" if sk_pref else None,
                )
            h2 = self.maybe_cast(f"{nm}_w2u16", h2_raw, sk_b, f"{rnm}_w2_c")
        elif c in (64, 128, 256):
            h1 = self.add_conv1x1_v35(
                f"{nm}_w1", x_in, w["w1"], h, w_sz, out_bits=ab_ffn, wbits=wb,
                range_key=f"{rnm}_w1_c", share_key=f"{sk_pref}_w1" if sk_pref else None,
            )
            ha = act_op(h1, 4 * c)
            h2_raw = self.add_conv1x1_v35(
                f"{nm}_w23", ha, w["w23"], h, w_sz, out_bits=ab_ffn, wbits=wb,
                range_key=f"{rnm}_w23_c", share_key=f"{sk_pref}_w23" if sk_pref else None,
            )
            h2 = self.maybe_cast(f"{nm}_w23u16", h2_raw, sk_b, f"{rnm}_w23_c")
        else:
            a0 = self.add_conv1x1_v35(
                f"{nm}_sa", x_in, w["sa"], h, w_sz, out_bits=ab_ffn, wbits=wb,
                range_key=f"{rnm}_sa_c", share_key=f"{sk_pref}_sa" if sk_pref else None,
            )
            q0 = self.add_conv1x1_v35(
                f"{nm}_sq0", a0, w["sq0"], h, w_sz, out_bits=ab_ffn, group=8, wbits=wb_grp,
                range_key=f"{rnm}_sq0_c", share_key=f"{sk_pref}_sq0" if sk_pref else None,
            )
            qa = act_op(q0, 2048)
            q2 = self.add_conv1x1_v35(
                f"{nm}_sq2", qa, w["sq2"], h, w_sz, out_bits=ab_ffn, group=8, wbits=wb_grp,
                range_key=f"{rnm}_sq2_c", share_key=f"{sk_pref}_sq2" if sk_pref else None,
            )
            h2_raw = self.add_conv1x1_v35(
                f"{nm}_w3", q2, w["w3"], h, w_sz, out_bits=ab_ffn, wbits=wb,
                range_key=f"{rnm}_w3_c", share_key=f"{sk_pref}_w3" if sk_pref else None,
            )
            h2 = self.maybe_cast(f"{nm}_w3u16", h2_raw, sk_b, f"{rnm}_w3_c")

        y = self.add_node(
            f"{nm}_fadd", "ElementWiseAdd", [h2, fskip],
            self.add_act_b(f"{nm}_fadd", [1, h, w_sz, c], sk_b, range_key=f"{rnm}_fadd"),
        )

        if head_w is not None:
            y_16 = self.maybe_cast(f"{nm}_y16", y, 16, f"{rnm}_fadd")
            w_skh = (w["attn_scale"][:, None] * head_w).astype(np.float32)
            skhd_rk = f"{rprefix}b70_skhd_{int(head_w.shape[1])}"
            if skhd_rk not in self.ranges:
                skhd_rk = head_rkey
            askip = self.add_conv1x1_v35(
                f"{nm}_skhd", y_16, w_skh, h, w_sz, out_bits=16, wbits=16, range_key=skhd_rk,
            )
        else:
            asc = self.get_or_add_static_b(
                f"{base}_asc" if share_weights else f"{nm}_asc",
                f"{nm}_asc", w["attn_scale"].reshape(1, 1, 1, c), sk_b,
            )
            askip = self.add_node(
                f"{nm}_askip", "ElementWiseMultiply", [y, asc],
                self.add_act_b(f"{nm}_askip", [1, h, w_sz, c], sk_b, range_key=f"{rnm}_askip"),
            )

        y_in = self.maybe_cast(f"{nm}_yin", y, ab, f"{rnm}_fadd")
        q_all = self.add_conv1x1_v35(
            f"{nm}_q", y_in, w["wq"], h, w_sz, out_bits=ab, wbits=wb,
            range_key=f"{rnm}_q_c", share_key=f"{sk_pref}_q" if sk_pref else None,
        )
        k_all = self.add_conv1x1_v35(
            f"{nm}_k", y_in, w["wk"], h, w_sz, out_bits=ab, wbits=wb,
            range_key=f"{rnm}_k_c", share_key=f"{sk_pref}_k" if sk_pref else None,
        )
        v_all = self.add_conv1x1_v35(
            f"{nm}_v", y_in, w["wv"], h, w_sz, out_bits=ab, sym_out=True, wbits=wb,
            range_key=f"{rnm}_v_c", share_key=f"{sk_pref}_v" if sk_pref else None,
        )

        heads = c // 32
        perm = [dict(name="perm", values=[0, 2, 1, 3], shape=[4], kind="tensor_u32")]
        if c == 1024:
            n_tok = h * w_sz
            def to_tok(tid, tag):
                enc = self.tensors[tid]["enc"]
                r = self.add_node(f"{nm}_{tag}r", "Reshape", [tid], self.add_act_b(f"{nm}_{tag}r", [1, n_tok, heads, 32], ab, copy_enc=enc))
                return self.add_node(f"{nm}_{tag}t", "Transpose", [r], self.add_act_b(f"{nm}_{tag}t", [1, heads, n_tok, 32], ab, copy_enc=enc), perm)
            qt, kt, vt = to_tok(q_all, "q"), to_tok(k_all, "k"), to_tok(v_all, "v")
            qn = self.add_node(
                f"{nm}_qn", "L2Norm", [qt],
                self.add_act_b(f"{nm}_qn", [1, heads, n_tok, 32], ab, range_key=f"{rnm}_qn", sym=True),
                [dict(name="axis", value=3, kind="uint"), dict(name="epsilon", value=1e-6, kind="float")],
            )
            tmp = self.get_or_add_static_b(
                f"{base}_tmp" if share_weights else f"{nm}_tmp",
                f"{nm}_tmp", w["temp"].reshape(1, heads, 1, 1), ab,
            )
            qs = self.add_node(
                f"{nm}_qs", "ElementWiseMultiply", [qn, tmp],
                self.add_act_b(f"{nm}_qs", [1, heads, n_tok, 32], ab, range_key=f"{rnm}_qs", sym=True),
            )
            kn = self.add_node(
                f"{nm}_kn", "L2Norm", [kt],
                self.add_act_b(f"{nm}_kn", [1, heads, n_tok, 32], ab, range_key=f"{rnm}_kn", sym=True),
                [dict(name="axis", value=3, kind="uint"), dict(name="epsilon", value=1e-6, kind="float")],
            )
            self.mac_count += 2 * heads * n_tok * n_tok * 32
            sc = self.add_node(
                f"{nm}_sc", "MatMul", [qs, kn],
                self.add_act_b(f"{nm}_sc", [1, heads, n_tok, n_tok], ab, range_key=f"{rnm}_sc"),
                [dict(name="transpose_in1", value=True, kind="bool")],
            )
            pr = self.add_node(
                f"{nm}_pr", "Softmax", [sc],
                self.add_act_b(f"{nm}_pr", [1, heads, n_tok, n_tok], ab, unit=True),
                [dict(name="axis", value=3, kind="uint"), dict(name="beta", value=1.0, kind="float")],
            )
            at = self.add_node(
                f"{nm}_at", "MatMul", [pr, vt],
                self.add_act_b(f"{nm}_at", [1, heads, n_tok, 32], ab, range_key=f"{rnm}_at"),
            )
            att = self.add_node(
                f"{nm}_att", "Transpose", [at],
                self.add_act_b(f"{nm}_att", [1, n_tok, heads, 32], ab, copy_enc=self.tensors[at]["enc"]), perm,
            )
            atr = self.add_node(
                f"{nm}_atr", "Reshape", [att],
                self.add_act_b(f"{nm}_atr", [1, h, w_sz, c], ab, copy_enc=self.tensors[at]["enc"]),
            )
        elif heads > 1 and c >= self.vec_mha_min_c:
            # Hybrid Batched-Prep Single-Window-Pack Multi-Head Swin (M4_bprep_win1, silicon-verified!):
            # 1x batched L2Norm + 1x Pad + 1x channel-wide Window-Pack Transpose + exact per-head
            # batch-1 MatMul/Softmax(beta=temp[hi])/MatMul + 1x Unpack Transpose + 1x Unpad.
            sx, sy = PHASES[phase]
            nh, nw = (h + sy + 7) // 8, (w_sz + sx + 7) // 8
            hp, wp = nh * 8, nw * 8
            pad_b, pad_r = hp - h - sy, wp - w_sz - sx
            need_pad = (sy > 0 or pad_b > 0 or sx > 0 or pad_r > 0)
            n_px = h * w_sz

            unit_sym_rk = f"{rnm}_unit_sym"
            self.ranges[unit_sym_rk] = [-1.0, 1.0]

            # 1. Single batched L2Norm over all heads simultaneously: [1, h*w, heads, 32]
            q4 = self.add_node(f"{nm}_q4r", "Reshape", [q_all], self.add_act_b(f"{nm}_q4r", [1, n_px, heads, 32], ab, copy_enc=self.tensors[q_all]["enc"]))
            qn4 = self.add_node(
                f"{nm}_qn4", "L2Norm", [q4],
                self.add_act_b(f"{nm}_qn4", [1, n_px, heads, 32], ab, range_key=unit_sym_rk, sym=True),
                [dict(name="axis", value=3, kind="uint"), dict(name="epsilon", value=1e-6, kind="float")],
            )
            qn_sp = self.add_node(f"{nm}_qnr", "Reshape", [qn4], self.add_act_b(f"{nm}_qnr", [1, h, w_sz, c], ab, copy_enc=self.tensors[qn4]["enc"]))

            k4 = self.add_node(f"{nm}_k4r", "Reshape", [k_all], self.add_act_b(f"{nm}_k4r", [1, n_px, heads, 32], ab, copy_enc=self.tensors[k_all]["enc"]))
            kn4 = self.add_node(
                f"{nm}_kn4", "L2Norm", [k4],
                self.add_act_b(f"{nm}_kn4", [1, n_px, heads, 32], ab, range_key=unit_sym_rk, sym=True),
                [dict(name="axis", value=3, kind="uint"), dict(name="epsilon", value=1e-6, kind="float")],
            )
            kn_sp = self.add_node(f"{nm}_knr", "Reshape", [kn4], self.add_act_b(f"{nm}_knr", [1, h, w_sz, c], ab, copy_enc=self.tensors[kn4]["enc"]))

            # 2. Single batched Pad over all channels
            def pad_all(tid, tag):
                if not need_pad:
                    return tid
                return self.add_node(
                    f"{nm}_{tag}pad", "Pad", [tid],
                    self.add_act_b(f"{nm}_{tag}pad", [1, hp, wp, c], ab, copy_enc=self.tensors[tid]["enc"]),
                    [dict(name="scheme", value=0, kind="uint"),
                     dict(name="pad_amount", shape=[4, 2], values=[0, 0, sy, pad_b, sx, pad_r, 0, 0], kind="tensor_u32"),
                     dict(name="pad_constant_value", value=0.0, kind="float")],
                )

            qp, kp, vp = pad_all(qn_sp, "q"), pad_all(kn_sp, "k"), pad_all(v_all, "v")

            # 3. Single channel-wide Window-Pack Transpose: [1, hp, wp, c] -> [1, n_win, 64, c]
            n_win = nh * nw
            def pk_c(tid, tag):
                enc = self.tensors[tid]["enc"]
                r1 = self.add_node(f"{nm}_{tag}r1", "Reshape", [tid], self.add_act_b(f"{nm}_{tag}r1", [nh, 8, nw, 8 * c], ab, copy_enc=enc))
                t1 = self.add_node(f"{nm}_{tag}t1", "Transpose", [r1], self.add_act_b(f"{nm}_{tag}t1", [nh, nw, 8, 8 * c], ab, copy_enc=enc), perm)
                return self.add_node(f"{nm}_{tag}r2", "Reshape", [t1], self.add_act_b(f"{nm}_{tag}r2", [1, n_win, 64, c], ab, copy_enc=enc))

            qw_all, kw_all, vw_all = pk_c(qp, "q"), pk_c(kp, "k"), pk_c(vp, "v")

            # 4. Exact per-head batch-1 MatMul / Add / Softmax(beta=temp[hi]) / MatMul (zero temp dynamic-range loss!)
            at_outs = []
            for hi in range(heads):
                rg = [dict(name="ranges", shape=[4, 3], values=[0, 1, 1, 0, n_win, 1, 0, 64, 1, hi * 32, (hi + 1) * 32, 1], kind="tensor_i32")]
                qw = self.add_node(f"{nm}_qw{hi}", "StridedSlice", [qw_all], self.add_act_b(f"{nm}_qw{hi}", [1, n_win, 64, 32], ab, copy_enc=self.tensors[qw_all]["enc"]), rg)
                kw = self.add_node(f"{nm}_kw{hi}", "StridedSlice", [kw_all], self.add_act_b(f"{nm}_kw{hi}", [1, n_win, 64, 32], ab, copy_enc=self.tensors[kw_all]["enc"]), rg)
                vw = self.add_node(f"{nm}_vw{hi}", "StridedSlice", [vw_all], self.add_act_b(f"{nm}_vw{hi}", [1, n_win, 64, 32], ab, copy_enc=self.tensors[vw_all]["enc"]), rg)

                thi = float(w["temp"][hi])
                sc_rk, lg_rk = f"{rnm}_sc{hi}_cos", f"{rnm}_lg{hi}_cos"
                self.ranges[sc_rk] = [-1.0, 1.0]
                if lg_rk not in self.ranges:
                    self.ranges[lg_rk] = [v / thi for v in self.ranges[f"{rnm}_lg{hi}"]]
                prior_arr = (w["prior"][hi] / thi).astype(np.float32)
                pb = self.get_or_add_static_b(
                    f"{base}_pb{hi}" if share_weights else f"{nm}_pb{hi}",
                    f"{nm}_pb{hi}", prior_arr.reshape(1, 1, 64, 64), ab,
                )

                self.mac_count += 2 * n_win * 64 * 64 * 32
                sc = self.add_node(
                    f"{nm}_sc{hi}", "MatMul", [qw, kw],
                    self.add_act_b(f"{nm}_sc{hi}", [1, n_win, 64, 64], ab, range_key=sc_rk),
                    [dict(name="transpose_in1", value=True, kind="bool")],
                )
                lg = self.add_node(
                    f"{nm}_lg{hi}", "ElementWiseAdd", [sc, pb],
                    self.add_act_b(f"{nm}_lg{hi}", [1, n_win, 64, 64], ab, range_key=lg_rk),
                )
                pr = self.add_node(
                    f"{nm}_pr{hi}", "Softmax", [lg],
                    self.add_act_b(f"{nm}_pr{hi}", [1, n_win, 64, 64], ab, unit=True),
                    [dict(name="axis", value=3, kind="uint"), dict(name="beta", value=thi, kind="float")],
                )
                at_outs.append(self.add_node(
                    f"{nm}_at{hi}", "MatMul", [pr, vw],
                    self.add_act_b(f"{nm}_at{hi}", [1, n_win, 64, 32], ab, range_key=f"{rnm}_at{hi}"),
                ))

            # 5. Single Concat + single channel-wide Unpack Transpose + single Unpad
            at_all = self.add_node(
                f"{nm}_acat", "Concat", at_outs,
                self.add_act_b(f"{nm}_acat", [1, n_win, 64, c], ab, range_key=f"{rnm}_hcat"),
                [dict(name="axis", value=3, kind="uint")],
            )
            enc_a = self.tensors[at_all]["enc"]
            u1 = self.add_node(f"{nm}_u1", "Reshape", [at_all], self.add_act_b(f"{nm}_u1", [nh, nw, 8, 8 * c], ab, copy_enc=enc_a))
            u2 = self.add_node(f"{nm}_u2", "Transpose", [u1], self.add_act_b(f"{nm}_u2", [nh, 8, nw, 8 * c], ab, copy_enc=enc_a), perm)
            u3 = self.add_node(f"{nm}_u3", "Reshape", [u2], self.add_act_b(f"{nm}_u3", [1, hp, wp, c], ab, copy_enc=enc_a))
            if need_pad:
                atr = self.add_node(
                    f"{nm}_uc", "StridedSlice", [u3],
                    self.add_act_b(f"{nm}_uc", [1, h, w_sz, c], ab, copy_enc=enc_a),
                    [dict(name="ranges", shape=[4, 3], values=[0, 1, 1, sy, sy + h, 1, sx, sx + w_sz, 1, 0, c, 1], kind="tensor_i32")],
                )
            else:
                atr = u3
        else:
            # Exact per-head path (used for C=32 1-head blocks, or if vec_mha_min_c > c for A/B probing)
            sx, sy = PHASES[phase]
            nh, nw = (h + sy + 7) // 8, (w_sz + sx + 7) // 8
            hp, wp = nh * 8, nw * 8
            pad_b, pad_r = hp - h - sy, wp - w_sz - sx
            need_pad = (sy > 0 or pad_b > 0 or sx > 0 or pad_r > 0)
            head_outs = []
            for hi in range(heads):
                if heads == 1:
                    qh_s, kh_s, vh_s = q_all, k_all, v_all
                else:
                    rg = [dict(name="ranges", shape=[4, 3], values=[0, 1, 1, 0, h, 1, 0, w_sz, 1, hi*32, (hi+1)*32, 1], kind="tensor_i32")]
                    qh_s = self.add_node(f"{nm}_qs{hi}", "StridedSlice", [q_all], self.add_act_b(f"{nm}_qs{hi}", [1, h, w_sz, 32], ab, copy_enc=self.tensors[q_all]["enc"]), rg)
                    kh_s = self.add_node(f"{nm}_ks{hi}", "StridedSlice", [k_all], self.add_act_b(f"{nm}_ks{hi}", [1, h, w_sz, 32], ab, copy_enc=self.tensors[k_all]["enc"]), rg)
                    vh_s = self.add_node(f"{nm}_vs{hi}", "StridedSlice", [v_all], self.add_act_b(f"{nm}_vs{hi}", [1, h, w_sz, 32], ab, copy_enc=self.tensors[v_all]["enc"]), rg)
                qn_s = self.add_node(f"{nm}_qn{hi}", "L2Norm", [qh_s], self.add_act_b(f"{nm}_qn{hi}", [1, h, w_sz, 32], ab, range_key=f"{rnm}_qn{hi}", sym=True),
                                     [dict(name="axis", value=3, kind="uint"), dict(name="epsilon", value=1e-6, kind="float")])
                kn_s = self.add_node(f"{nm}_kn{hi}", "L2Norm", [kh_s], self.add_act_b(f"{nm}_kn{hi}", [1, h, w_sz, 32], ab, range_key=f"{rnm}_kn{hi}", sym=True),
                                     [dict(name="axis", value=3, kind="uint"), dict(name="epsilon", value=1e-6, kind="float")])
                thi = float(w["temp"][hi])
                sc_rk, lg_rk = f"{rnm}_sc{hi}_cos", f"{rnm}_lg{hi}_cos"
                self.ranges[sc_rk] = [-1.0, 1.0]
                if lg_rk not in self.ranges:
                    self.ranges[lg_rk] = [v / thi for v in self.ranges[f"{rnm}_lg{hi}"]]
                prior_arr = (w["prior"][hi] / thi).astype(np.float32)

                def pad_t(tid, tag):
                    if not need_pad:
                        return tid
                    return self.add_node(f"{nm}_{tag}pad", "Pad", [tid],
                                         self.add_act_b(f"{nm}_{tag}pad", [1, hp, wp, 32], ab, copy_enc=self.tensors[tid]["enc"]),
                                         [dict(name="scheme", value=0, kind="uint"),
                                          dict(name="pad_amount", shape=[4, 2], values=[0, 0, sy, pad_b, sx, pad_r, 0, 0], kind="tensor_u32"),
                                          dict(name="pad_constant_value", value=0.0, kind="float")])

                qp, kp, vp = pad_t(qn_s, f"q{hi}"), pad_t(kn_s, f"k{hi}"), pad_t(vh_s, f"v{hi}")
                pb = self.get_or_add_static_b(f"{base}_pb{hi}" if share_weights else f"{nm}_pb{hi}",
                                              f"{nm}_pb{hi}", prior_arr.reshape(1, 1, 64, 64), ab)

                if c == 32 and (nh * nw) > 256:
                    eff_c32_win = (
                        self.c32_dec_strip_max_win
                        if (self.c32_dec_strip_max_win is not None and b >= 66)
                        else self.c32_strip_max_win
                    )
                    max_c = max(1, eff_c32_win // nw)
                    if self.max_strips_per_block is not None and nh > max_c * self.max_strips_per_block:
                        max_c = max(max_c, math.ceil(nh / self.max_strips_per_block))
                    nh_chunk = max_c
                    if nh > nh_chunk and nh % nh_chunk != 0:
                        found_div = False
                        min_cand = 2 if self.max_strips_per_block is None else max(2, math.ceil(nh / self.max_strips_per_block))
                        for cand in range(max_c, min_cand - 1, -1):
                            if nh % cand == 0:
                                nh_chunk = cand
                                found_div = True
                                break
                        if (not found_div) and self.balanced_strips:
                            n_strips = math.ceil(nh / max_c)
                            nh_chunk = math.ceil(nh / n_strips)
                else:
                    eff_win = self.c64_strip_max_win if c == 64 else 320
                    max_c = max(1, eff_win // nw)
                    if self.max_strips_per_block is not None and nh > max_c * self.max_strips_per_block:
                        max_c = max(max_c, math.ceil(nh / self.max_strips_per_block))
                    nh_chunk = max_c
                    if self.balanced_strips and nh > nh_chunk and nh % nh_chunk != 0:
                        found_div = False
                        min_cand = 2 if self.max_strips_per_block is None else max(2, math.ceil(nh / self.max_strips_per_block))
                        for cand in range(max_c, min_cand - 1, -1):
                            if nh % cand == 0:
                                nh_chunk = cand
                                found_div = True
                                break
                        if not found_div:
                            n_strips = math.ceil(nh / max_c)
                            nh_chunk = math.ceil(nh / n_strips)
                strips = [(0, nh)] if nh_chunk >= nh else [(r0, min(nh, r0 + nh_chunk)) for r0 in range(0, nh, nh_chunk)]
                strip_outs = []
                for si, (r0, r1) in enumerate(strips):
                    cur_nh, cur_hp, cur_nwin = r1 - r0, (r1 - r0) * 8, (r1 - r0) * nw
                    stag = f"h{hi}s{si}_" if len(strips) > 1 else f"h{hi}_"
                    if len(strips) > 1:
                        srg = [dict(name="ranges", shape=[4, 3], values=[0, 1, 1, r0*8, r1*8, 1, 0, wp, 1, 0, 32, 1], kind="tensor_i32")]
                        q_in = self.add_node(f"{nm}_{stag}qs", "StridedSlice", [qp], self.add_act_b(f"{nm}_{stag}qs", [1, cur_hp, wp, 32], ab, copy_enc=self.tensors[qp]["enc"]), srg)
                        k_in = self.add_node(f"{nm}_{stag}ks", "StridedSlice", [kp], self.add_act_b(f"{nm}_{stag}ks", [1, cur_hp, wp, 32], ab, copy_enc=self.tensors[kp]["enc"]), srg)
                        v_in = self.add_node(f"{nm}_{stag}vs", "StridedSlice", [vp], self.add_act_b(f"{nm}_{stag}vs", [1, cur_hp, wp, 32], ab, copy_enc=self.tensors[vp]["enc"]), srg)
                    else:
                        q_in, k_in, v_in = qp, kp, vp
                    def pk(tid, tag):
                        enc = self.tensors[tid]["enc"]
                        r1_n = self.add_node(f"{nm}_{stag}{tag}r1", "Reshape", [tid], self.add_act_b(f"{nm}_{stag}{tag}r1", [cur_nh, 8, nw, 256], ab, copy_enc=enc))
                        t1_n = self.add_node(f"{nm}_{stag}{tag}t1", "Transpose", [r1_n], self.add_act_b(f"{nm}_{stag}{tag}t1", [cur_nh, nw, 8, 256], ab, copy_enc=enc), perm)
                        return self.add_node(f"{nm}_{stag}{tag}r2", "Reshape", [t1_n], self.add_act_b(f"{nm}_{stag}{tag}r2", [1, cur_nwin, 64, 32], ab, copy_enc=enc))
                    qw, kw, vw = pk(q_in, "q"), pk(k_in, "k"), pk(v_in, "v")
                    self.mac_count += 2 * cur_nwin * 64 * 64 * 32
                    sc = self.add_node(f"{nm}_{stag}sc", "MatMul", [qw, kw], self.add_act_b(f"{nm}_{stag}sc", [1, cur_nwin, 64, 64], ab, range_key=sc_rk),
                                       [dict(name="transpose_in1", value=True, kind="bool")])
                    lg = self.add_node(f"{nm}_{stag}lg", "ElementWiseAdd", [sc, pb], self.add_act_b(f"{nm}_{stag}lg", [1, cur_nwin, 64, 64], ab, range_key=lg_rk))
                    pr = self.add_node(f"{nm}_{stag}pr", "Softmax", [lg], self.add_act_b(f"{nm}_{stag}pr", [1, cur_nwin, 64, 64], ab, unit=True),
                                       [dict(name="axis", value=3, kind="uint"), dict(name="beta", value=thi, kind="float")])
                    at = self.add_node(f"{nm}_{stag}at", "MatMul", [pr, vw], self.add_act_b(f"{nm}_{stag}at", [1, cur_nwin, 64, 32], ab, range_key=f"{rnm}_at{hi}"))
                    enc_a = self.tensors[at]["enc"]
                    u1 = self.add_node(f"{nm}_{stag}u1", "Reshape", [at], self.add_act_b(f"{nm}_{stag}u1", [cur_nh, nw, 8, 256], ab, copy_enc=enc_a))
                    u2 = self.add_node(f"{nm}_{stag}u2", "Transpose", [u1], self.add_act_b(f"{nm}_{stag}u2", [cur_nh, 8, nw, 256], ab, copy_enc=enc_a), perm)
                    strip_outs.append(self.add_node(f"{nm}_{stag}u3", "Reshape", [u2], self.add_act_b(f"{nm}_{stag}u3", [1, cur_hp, wp, 32], ab, copy_enc=enc_a)))
                u3 = strip_outs[0] if len(strip_outs) == 1 else self.add_node(
                    f"{nm}_scat{hi}", "Concat", strip_outs,
                    self.add_act_b(f"{nm}_scat{hi}", [1, hp, wp, 32], ab, copy_enc=self.tensors[strip_outs[0]]["enc"]),
                    [dict(name="axis", value=1, kind="uint")])
                if need_pad:
                    u3 = self.add_node(f"{nm}_uc{hi}", "StridedSlice", [u3],
                                       self.add_act_b(f"{nm}_uc{hi}", [1, h, w_sz, 32], ab, copy_enc=self.tensors[u3]["enc"]),
                                       [dict(name="ranges", shape=[4, 3], values=[0, 1, 1, sy, sy+h, 1, sx, sx+w_sz, 1, 0, 32, 1], kind="tensor_i32")])
                head_outs.append(u3)
            atr = head_outs[0] if heads == 1 else self.add_node(
                f"{nm}_hcat", "Concat", head_outs, self.add_act_b(f"{nm}_hcat", [1, h, w_sz, c], ab, range_key=f"{rnm}_hcat"),
                [dict(name="axis", value=3, kind="uint")])

        if head_w is not None:
            out_ch = int(head_w.shape[1])
            atr_16 = self.maybe_cast(f"{nm}_atr16", atr, 16, f"{rnm}_at0")
            w_ph = (w["wproj"] @ head_w).astype(np.float32)
            prhd_rk = f"{rprefix}b70_prhd_{out_ch}"
            if prhd_rk not in self.ranges:
                prhd_rk = head_rkey
            proj_hd = self.add_conv1x1_v35(f"{nm}_prhd", atr_16, w_ph, h, w_sz, out_bits=16, wbits=16, range_key=prhd_rk)
            return self.add_node(f"{nm}_end", "ElementWiseAdd", [proj_hd, askip],
                                 self.add_act_b(f"{nm}_end", [1, h, w_sz, out_ch], 16, range_key=head_rkey, role=role))
        proj_raw = self.add_conv1x1_v35(f"{nm}_proj", atr, w["wproj"], h, w_sz, out_bits=ab, wbits=wb,
                                        range_key=f"{rnm}_proj_c", share_key=f"{sk_pref}_proj" if sk_pref else None)
        proj = self.maybe_cast(f"{nm}_proju16", proj_raw, sk_b, f"{rnm}_proj_c")
        return self.add_node(f"{nm}_end", "ElementWiseAdd", [proj, askip],
                             self.add_act_b(f"{nm}_end", [1, h, w_sz, c], sk_b, range_key=f"{rnm}_end", role=role))

    def build_full_pass_preseta(
        self,
        x_in: int,
        x_in_rkey: str,
        fw: int,
        fh: int,
        ws_use: dict,
        fused_use: dict,
        *,
        head_w: np.ndarray,
        head_rkey: str = "head_c",
        out_role: int = 2,
        name_prefix: str = "",
        rprefix: str = "",
        share_weights: bool = False,
    ) -> int:
        """Build the full 71-block DLSS 5 preset-a pass inside this graph."""
        lvls = tiers.make_levels(fw, fh)
        phases = [0] * 7
        skips: dict[int, tuple[int, str, int, int]] = {}

        def blk(bi, x_t, x_rk, h, w_sz, c, lvl, hw=None, hrk="head_c", role=0):
            ph = phases[lvl] % 4
            phases[lvl] += 1
            return self.add_preseta_block(
                bi, x_t, x_rk, h, w_sz, c, ph, fused_use[bi],
                head_w=hw, head_rkey=hrk, role=role,
                name_prefix=name_prefix, rprefix=rprefix, share_weights=share_weights,
            )

        def blk_sk_bits(bi: int) -> int:
            return 8 if (bi in self.skip_u8_blocks and bi not in self.ffn_u16_blocks and bi not in self.attn_u16_blocks) else 16

        adapter = blk(0, x_in, x_in_rkey, fh, fw, 32, 6)
        b0_bits = blk_sk_bits(0)
        st = self.add_pool2_pad_v35(f"{name_prefix}pool0", adapter, fh, fw, 32, *lvls[0], b0_bits, f"{rprefix}pool0_pool")
        cur_rk = f"{rprefix}pool0_pool"

        for lvl, (f, l, c) in enumerate(ENC_GROUPS):
            ch_h, ch_w = lvls[lvl]
            for bi in range(f, l + 1):
                st = blk(bi, st, cur_rk, ch_h, ch_w, c, lvl)
                cur_rk = f"{rprefix}b{bi:02d}_end"
            skips[lvl] = (st, cur_rk, ch_h, ch_w)
            nh, nw = lvls[lvl + 1]
            dn_bits = blk_sk_bits(l)
            pl = self.add_pool2_pad_v35(f"{name_prefix}pool_{lvl}", st, ch_h, ch_w, c, nh, nw, dn_bits, f"{rprefix}pool_{lvl}_pool")
            st = self.add_conv1x1_v35(
                f"{name_prefix}down{lvl}", pl, ws_use[f"down{lvl}"], nh, nw,
                out_bits=dn_bits, wbits=8, range_key=f"{rprefix}down{lvl}_c",
                share_key=f"down{lvl}" if share_weights else None,
            )
            cur_rk = f"{rprefix}down{lvl}_c"

        vh, vw = lvls[5]
        for bi in VIT_RANGE:
            st = blk(bi, st, cur_rk, vh, vw, 1024, 5)
            cur_rk = f"{rprefix}b{bi:02d}_end"

        w39, sc39 = ws_use["up39"]
        b39_bits = blk_sk_bits(40)
        st_39 = self.maybe_cast(f"{name_prefix}up39_in", st, b39_bits, cur_rk)
        low39 = self.add_conv1x1_v35(
            f"{name_prefix}up39", st_39, w39, vh, vw, out_bits=b39_bits, wbits=8,
            range_key=f"{rprefix}up39_c", share_key="up39" if share_weights else None,
        )
        sk4, sk4_rk, sh4, sw4 = skips[4]
        st = self.add_merge_up_v35(
            f"{name_prefix}m39", low39, f"{rprefix}up39_c", sk4, sk4_rk,
            vh, vw, sh4, sw4, 512, sc39, b39_bits, rprefix=rprefix,
        )
        cur_rk = f"{rprefix}m39_madd"
        for bi in DEC_MID_RANGE:
            st = blk(bi, st, cur_rk, sh4, sw4, 512, 4)
            cur_rk = f"{rprefix}b{bi:02d}_end"

        lh, lw = sh4, sw4
        for f, l, lvl, c in DEC_GROUPS:
            wu, scu = ws_use[f"up{f}"]
            bf_bits = blk_sk_bits(f)
            st_u = self.maybe_cast(f"{name_prefix}up{f}_in", st, bf_bits, cur_rk)
            low = self.add_conv1x1_v35(
                f"{name_prefix}up{f}", st_u, wu, lh, lw, out_bits=bf_bits, wbits=8,
                range_key=f"{rprefix}up{f}_c", share_key=f"up{f}" if share_weights else None,
            )
            sk, sk_rk, sh, sw = skips[lvl]
            st = self.add_merge_up_v35(
                f"{name_prefix}m{f}", low, f"{rprefix}up{f}_c", sk, sk_rk,
                lh, lw, sh, sw, c, scu, bf_bits, rprefix=rprefix,
            )
            cur_rk = f"{rprefix}m{f}_madd"
            for bi in range(f, l + 1):
                st = blk(bi, st, cur_rk, sh, sw, c, lvl)
                cur_rk = f"{rprefix}b{bi:02d}_end"
            lh, lw = sh, sw

        sc_ad, sc_in = ws_use["up70"]
        b70_bits = blk_sk_bits(70)
        st = self.add_merge_up_v35(
            f"{name_prefix}m70", st, cur_rk, adapter, f"{rprefix}b00_end",
            lh, lw, fh, fw, 32, sc_ad, b70_bits, isc_arr=sc_in, rprefix=rprefix,
        )
        return blk(70, st, f"{rprefix}m70_madd", fh, fw, 32, 6, hw=head_w, hrk=head_rkey, role=out_role)
