"""Step 1 offline visual & Step 3 encoding study for a correction-only transparent overlay.

Uses HexEn's real Hexagon V81 Preset B (2x_320_384) pipeline on generated native
2880x1800 linear FP16 scRGB HDR frames (zero game captures or private assets).
Simulates premultiplied DirectComposition plane upscaling/blending at full
(2880x1800), mid (768x448), and low (384x224) plane sizes across encodings
A, B, D, D_half, and luminance-only L, measuring zero-lag blur loss, 17/86 ms
motion lag across 250/1000/2000 px/s, 40 px moving edges, 12 px HUD halos,
<16 px fine features, irregular game-trace flicker, scene cuts, menu pop-ups,
sudden stops/reversals, and wide-gamut chromatic stress patches.
"""
from __future__ import annotations

import argparse
import csv
import gc
import hashlib
import json
import math
from pathlib import Path
import struct
import tempfile
import time
from typing import Any, Callable

import numpy as np
from PIL import Image, ImageDraw
from scipy import ndimage

ROOT = Path(__file__).resolve().parents[1]
HOME = ROOT / "results" / "correction_plane"
DEFAULT_CSV = ROOT / "results" / "pace-game" / "1797906672857450000" / "0-dx12-direct-clock-overlap.csv"

W_FULL, H_FULL = 2880, 1800
WHITE_NITS = 160.0
WHITE_SCRGB = WHITE_NITS / 80.0
EDIT_GAIN = 1.35

PLANE_SIZES = {
    "full": (W_FULL, H_FULL),
    "mid": (768, 448),
    "low": (384, 224),
}

SPEEDS_PX_S = (250.0, 1000.0, 2000.0)
LAGS_MS = (17.0, 86.0)
ENCODINGS = ("A", "B", "D", "D_half", "L")


def _lround(x: float) -> int:
    return int(math.floor(x + 0.5))


def aspect_fit(src_w: int, src_h: int, grid_w: int, grid_h: int) -> tuple[int, int, int, int]:
    """Match native/hybrid_shader.hpp & UniversalTeacherEngine::configure_layout."""
    sx = float(src_w) * float(grid_h) / float(src_h)
    sy = float(src_h) * float(grid_w) / float(src_w)
    fit_w = max(16, min(grid_w, _lround(min(float(grid_w), sx))))
    fit_h = max(16, min(grid_h, _lround(min(float(grid_h), sy))))
    off_x = (grid_w - fit_w) // 2
    off_y = (grid_h - fit_h) // 2
    return fit_w, fit_h, off_x, off_y


def percept_hdr(v: np.ndarray, white: float = WHITE_SCRGB) -> np.ndarray:
    """Exact soft-knee scRGB -> [0, 1) perceptual transfer (hdr_pipeline.hpp)."""
    arr = np.asarray(v, dtype=np.float32)
    inv_w = np.float32(1.0 / max(1e-4, float(white)))
    x = np.clip(arr * inv_w, np.float32(0.0), np.float32(512.0))
    denom = np.maximum(np.float32(0.25), x - np.float32(0.5))
    knee = np.float32(0.75) + np.float32(0.25) * (x - np.float32(0.75)) / denom
    t = np.where(x > np.float32(0.75), knee, x)
    s_lin = np.float32(12.92) * t
    s_pow = np.maximum(
        np.float32(0.0),
        np.float32(1.138) * np.sqrt(np.maximum(np.float32(0.0), t)) - np.float32(0.138) * t,
    )
    return np.minimum(s_lin, s_pow)


def inv_curve(p: np.ndarray) -> np.ndarray:
    """Exact monotonic EOTF inverse of percept_hdr (hybrid_shader.hpp)."""
    return p * p * (np.float32(0.758) + np.float32(0.242) * p)


def luminance_rec709(rgb: np.ndarray) -> np.ndarray:
    """Rec.709 linear luminance matching scRGB primaries."""
    return (
        np.float32(0.2126) * rgb[..., 0]
        + np.float32(0.7152) * rgb[..., 1]
        + np.float32(0.0722) * rgb[..., 2]
    )


def downsample_proxy_hdr(src_f32: np.ndarray, grid_w: int, grid_h: int, white: float = WHITE_SCRGB) -> np.ndarray:
    """Quarter-cell 4-tap perceptual proxy matching UniversalTeacherEngine::downsample_proxy_band_rgba16f."""
    src_h, src_w, _ = src_f32.shape
    fit_w, fit_h, off_x, off_y = aspect_fit(src_w, src_h, grid_w, grid_h)
    px = np.clip(np.arange(grid_w, dtype=np.int32) - off_x, 0, fit_w - 1)
    py = np.clip(np.arange(grid_h, dtype=np.int32) - off_y, 0, fit_h - 1)
    x0 = np.clip(((px.astype(np.float64) + 0.25) * src_w / fit_w).astype(np.int32), 0, src_w - 1)
    x1 = np.clip(((px.astype(np.float64) + 0.75) * src_w / fit_w).astype(np.int32), 0, src_w - 1)
    y0 = np.clip(((py.astype(np.float64) + 0.25) * src_h / fit_h).astype(np.int32), 0, src_h - 1)
    y1 = np.clip(((py.astype(np.float64) + 0.75) * src_h / fit_h).astype(np.int32), 0, src_h - 1)
    avg = np.float32(0.25) * (
        src_f32[y0[:, None], x0[None, :], :3]
        + src_f32[y0[:, None], x1[None, :], :3]
        + src_f32[y1[:, None], x0[None, :], :3]
        + src_f32[y1[:, None], x1[None, :], :3]
    )
    return percept_hdr(avg, white=white).astype(np.float32)


def downsample_area_fullscreen(src_f32: np.ndarray, dst_w: int, dst_h: int) -> np.ndarray:
    """Fullscreen quarter-cell 4-tap area downsample preserving negative WCG and HDR values."""
    src_h, src_w, _ = src_f32.shape
    if src_w == dst_w and src_h == dst_h:
        return src_f32[..., :3].astype(np.float32, copy=True)
    px = np.arange(dst_w, dtype=np.float64)
    py = np.arange(dst_h, dtype=np.float64)
    x0 = np.clip(((px + 0.25) * src_w / dst_w).astype(np.int32), 0, src_w - 1)
    x1 = np.clip(((px + 0.75) * src_w / dst_w).astype(np.int32), 0, src_w - 1)
    y0 = np.clip(((py + 0.25) * src_h / dst_h).astype(np.int32), 0, src_h - 1)
    y1 = np.clip(((py + 0.75) * src_h / dst_h).astype(np.int32), 0, src_h - 1)
    return (
        np.float32(0.25)
        * (
            src_f32[y0[:, None], x0[None, :], :3]
            + src_f32[y0[:, None], x1[None, :], :3]
            + src_f32[y1[:, None], x0[None, :], :3]
            + src_f32[y1[:, None], x1[None, :], :3]
        )
    ).astype(np.float32)


def bridge_upsample(
    delta1: np.ndarray, w1: int, h1: int, w2: int, h2: int, src_w: int, src_h: int
) -> np.ndarray:
    """Active-rectangle bilinear bridge matching UniversalTeacherEngine::bridge_map_coord."""
    fit1_w, fit1_h, off1_x, off1_y = aspect_fit(src_w, src_h, w1, h1)
    fit2_w, fit2_h, off2_x, off2_y = aspect_fit(src_w, src_h, w2, h2)
    xc = np.clip(np.arange(w2, dtype=np.float32), off2_x, off2_x + fit2_w - 1)
    yc = np.clip(np.arange(h2, dtype=np.float32), off2_y, off2_y + fit2_h - 1)
    fx = np.clip(off1_x + ((xc + 0.5 - off2_x) / fit2_w) * fit1_w - 0.5, 0.0, float(w1 - 1))
    fy = np.clip(off1_y + ((yc + 0.5 - off2_y) / fit2_h) * fit1_h - 0.5, 0.0, float(h1 - 1))
    x0 = np.floor(fx).astype(np.int32)
    x1 = np.minimum(w1 - 1, x0 + 1)
    wx = (fx - x0)[None, :, None].astype(np.float32)
    y0 = np.floor(fy).astype(np.int32)
    y1 = np.minimum(h1 - 1, y0 + 1)
    wy = (fy - y0)[:, None, None].astype(np.float32)
    top = delta1[y0[:, None], x0[None, :]] * (1.0 - wx) + delta1[y0[:, None], x1[None, :]] * wx
    bot = delta1[y1[:, None], x0[None, :]] * (1.0 - wx) + delta1[y1[:, None], x1[None, :]] * wx
    return (top * (1.0 - wy) + bot * wy).astype(np.float32)


def reconstruct_hdr(
    base: np.ndarray,
    edit_grid: np.ndarray,
    guide_grid: np.ndarray,
    white: float = WHITE_SCRGB,
    edit_gain: float = EDIT_GAIN,
    lock_mode: int = 1,
    hud_guard: bool = True,
    chunk_rows: int = 300,
) -> np.ndarray:
    """Exact vectorized float32 port of native/hybrid_shader.hpp reconstruct() (hdrMode=1)."""
    h, w, _ = base.shape
    gh, gw, _ = edit_grid.shape
    fit_w, fit_h, off_x, off_y = aspect_fit(w, h, gw, gh)
    out = np.empty((h, w, 3), dtype=np.float32)

    xs = np.arange(w, dtype=np.float32)
    cx = (gw - fit_w) * 0.5 + (xs + 0.5) * (float(fit_w) / float(w)) - 0.5
    cx = np.clip(cx, 0.0, float(gw - 1))
    sx0 = np.floor(cx).astype(np.int32)
    fx = (cx - sx0)[None, :, None].astype(np.float32)
    gx_taps = (sx0, np.minimum(sx0 + 1, gw - 1))

    ys = np.arange(h, dtype=np.float32)
    cy = (gh - fit_h) * 0.5 + (ys + 0.5) * (float(fit_h) / float(h)) - 0.5
    cy = np.clip(cy, 0.0, float(gh - 1))
    sy0 = np.floor(cy).astype(np.int32)
    fy_all = (cy - sy0)[:, None, None].astype(np.float32)
    gy_taps = (sy0, np.minimum(sy0 + 1, gh - 1))

    inv_w = np.float32(1.0 / max(1e-4, float(white)))
    w_f32 = np.float32(white)
    gain_f32 = np.float32(edit_gain)
    diff_scale = np.float32(7.416198487)

    for r0 in range(0, h, chunk_rows):
        r1 = min(h, r0 + chunk_rows)
        b = base[r0:r1, :, :3]
        native_p = percept_hdr(b, white=white)
        fy = fy_all[r0:r1]

        total = np.zeros((r1 - r0, w, 1), dtype=np.float32)
        best = np.zeros((r1 - r0, w, 1), dtype=np.float32)
        weighted = np.zeros((r1 - r0, w, 3), dtype=np.float32)

        for ky in (0, 1):
            ry = gy_taps[ky][r0:r1][:, None]
            wy = fy if ky else (np.float32(1.0) - fy)
            for kx in (0, 1):
                rx = gx_taps[kx][None, :]
                wx = fx if kx else (np.float32(1.0) - fx)
                saved = guide_grid[ry, rx]
                diff = (native_p - saved) * diff_scale
                rng = np.float32(1.0) / (np.float32(1.0) + np.sum(diff * diff, axis=-1, keepdims=True))
                wt = wy * wx * rng
                weighted += edit_grid[ry, rx] * wt
                best = np.maximum(best, rng)
                total += wt

        best_pow = best * best if lock_mode == 2 else (best if lock_mode else np.float32(1.0))
        conf = np.clip(np.float32(3.5) * total, np.float32(0.0), np.float32(1.0)) * best_pow
        delta = weighted * (gain_f32 / (total + np.float32(1e-6)))
        lum = (
            np.float32(0.25) * delta[..., 0:1]
            + np.float32(0.5) * delta[..., 1:2]
            + np.float32(0.25) * delta[..., 2:3]
        )
        sat_mix = conf if lock_mode else np.float32(1.0)
        delta = (lum + (delta - lum) * sat_mix) * conf

        peak = np.clip(np.max(b, axis=-1, keepdims=True) * inv_w, np.float32(0.0), np.float32(512.0))
        lp_safe = np.maximum(peak, np.float32(1.0))
        gain_hi = np.minimum(np.float32(2.0), np.sqrt(lp_safe)) / (
            np.float32(1.0) + np.float32(0.35) * (lp_safe - np.float32(1.0))
        )
        hdr_gain = np.where(peak <= np.float32(1.0), np.float32(1.0), gain_hi)
        dl = inv_curve(np.maximum(np.float32(0.0), native_p + delta)) - inv_curve(native_p)
        relit = np.maximum(np.minimum(np.float32(0.0), b), b + w_f32 * hdr_gain * dl)

        if hud_guard:
            mn = np.maximum(np.float32(0.0), np.min(b, axis=-1, keepdims=True) * inv_w)
            neutral = np.clip(
                (np.float32(0.25) - np.maximum(np.float32(0.0), peak - mn)) / np.float32(0.20),
                np.float32(0.0),
                np.float32(1.0),
            )
            t1 = np.clip((peak - np.float32(0.60)) / np.float32(0.35), np.float32(0.0), np.float32(1.0))
            t2 = np.clip((peak - np.float32(0.85)) / np.float32(0.15), np.float32(0.0), np.float32(1.0))
            s1 = t1 * t1 * (np.float32(3.0) - np.float32(2.0) * t1)
            s2 = t2 * t2 * (np.float32(3.0) - np.float32(2.0) * t2)
            protect = np.maximum(neutral * s1, s2)
            relit = relit + (b - relit) * (np.float32(0.88) * protect)

        out[r0:r1] = relit

    return out


class PresetBHexagonRunner:
    """Runs real Hexagon V81 Preset B 2x_320_384 inference in two batched passes."""

    def __init__(self, bundle: Path | None = None):
        from scripts import fidelity_control as fc
        from scripts import tune_npu_strips as q

        self.bundle = Path(bundle) if bundle is not None else fc.bundle("b")
        self.exe, self.env, _ = fc.tools()
        manifest = q.read(self.bundle / "unified_manifest.json")
        self.graphs = {g["name"]: g for g in manifest["graphs"]}
        for gname in ("g_320", "g_384"):
            if gname not in self.graphs:
                raise RuntimeError(f"Missing graph {gname} in {self.bundle}")
        self.matrices = {}
        for gname, ginfo in ((k, self.graphs[k]) for k in ("g_320", "g_384")):
            wpath = self.bundle / ginfo["weights_file"]
            raw = wpath.read_bytes()
            magic = raw[:8]
            if magic != b"NRHYB002":
                raise RuntimeError(f"Unexpected weights header {magic!r} in {wpath}")
            self.matrices[gname] = (
                np.frombuffer(raw, dtype="<f4", count=512, offset=52).reshape(16, 32).copy()
            )

    def _lift_u16(self, proxy: np.ndarray, gname: str) -> np.ndarray:
        from nrprobe.image_features import gaussian

        info = self.graphs[gname]
        w, h = info["field"]
        vw, vh = info["valid"]
        if (vw, vh) != (w, h):
            raise RuntimeError(f"Expected unpadded grid for {gname}, got {vw}x{vh} vs {w}x{h}")
        noise = gaussian(h, w, 3108).astype(np.float16).astype(np.float32)
        f = np.zeros((h, w, 16), dtype=np.float32)
        f[..., :3] = noise
        f[..., 3] = 1.0
        colour = ((proxy - 0.5) * 0.125).astype(np.float16).astype(np.float32)
        f[..., 4:7] = colour
        f[..., 7:10] = colour
        f[..., 10] = 0.0
        f[..., 11:13] = 1.0
        f[..., 13:15] = -1.0
        f[..., 15] = 0.0
        mat_f16 = self.matrices[gname].astype(np.float16).astype(np.float32)
        lifted = f @ mat_f16
        q = np.rint(lifted / np.float32(info["in_scale"])) + np.float32(info["in_zp"])
        return np.clip(q, 0, 65535).astype("<u2")

    def _decode_raw(self, path: Path, gname: str) -> np.ndarray:
        info = self.graphs[gname]
        w, h = info["field"]
        u16 = np.fromfile(path, dtype="<u2").reshape(h, w, 4)[..., :3]
        raw = (u16.astype(np.float32) - np.float32(info["out_zp"])) * np.float32(info["out_scale"])
        return raw

    def infer_batch(
        self,
        keys: list[str],
        proxies_320: dict[str, np.ndarray],
        proxies_384: dict[str, np.ndarray],
        src_w: int,
        src_h: int,
        logs_dir: Path,
    ) -> dict[str, tuple[np.ndarray, np.ndarray]]:
        """Execute batched g_320 -> bridge -> g_384 inference on Hexagon V81."""
        from scripts import fidelity_control as fc
        from scripts.profile_npu_attention import infer

        logs_dir.mkdir(parents=True, exist_ok=True)
        unique_keys = list(dict.fromkeys(keys))
        with fc.device(), tempfile.TemporaryDirectory(dir=logs_dir) as tmp:
            work = Path(tmp)
            p1_inputs = []
            for idx, k in enumerate(unique_keys):
                inp = work / f"p1_{idx}.in"
                self._lift_u16(proxies_320[k], "g_320").tofile(inp)
                p1_inputs.append(inp)
            p1_outs = infer(self.exe, self.env, self.bundle, "g_320", p1_inputs, work / "p1_out", logs_dir)

            p2_inputs = []
            for idx, k in enumerate(unique_keys):
                raw1 = self._decode_raw(p1_outs[idx], "g_320")
                rgb1 = np.clip(proxies_320[k] + np.float32(0.25) * raw1, 0.0, 1.0)
                delta1 = rgb1 - proxies_320[k]
                up_delta = bridge_upsample(delta1, 320, 192, 384, 224, src_w, src_h)
                p2_in = np.clip(proxies_384[k] + up_delta, 0.0, 1.0).astype(np.float32)
                inp2 = work / f"p2_{idx}.in"
                self._lift_u16(p2_in, "g_384").tofile(inp2)
                p2_inputs.append((inp2, p2_in))

            p2_outs = infer(
                self.exe,
                self.env,
                self.bundle,
                "g_384",
                [p for p, _ in p2_inputs],
                work / "p2_out",
                logs_dir,
            )

            results: dict[str, tuple[np.ndarray, np.ndarray]] = {}
            for idx, k in enumerate(unique_keys):
                raw2 = self._decode_raw(p2_outs[idx], "g_384")
                rgb2 = np.clip(p2_inputs[idx][1] + np.float32(0.25) * raw2, 0.0, 1.0)
                edit_384 = (rgb2 - proxies_384[k]).astype(np.float32)
                if not np.isfinite(edit_384).all():
                    raise RuntimeError(f"Non-finite Hexagon edit produced for {k}")
                results[k] = (proxies_384[k].astype(np.float32), edit_384)
        return results


def encode_plane(
    base_p: np.ndarray,
    relit_p: np.ndarray,
    encoding: str,
    tol: float = 0.02 * WHITE_SCRGB,
) -> tuple[np.ndarray, np.ndarray]:
    """Encode a target correction R_p over B_p into premultiplied (P, alpha)."""
    b = np.asarray(base_p, dtype=np.float32)
    r = np.asarray(relit_p, dtype=np.float32)
    h, w, _ = b.shape
    t = np.float32(tol)

    if encoding == "A":
        return (r - b).astype(np.float32), np.zeros((h, w), dtype=np.float32)

    if encoding == "B":
        b_pos = np.maximum(b, np.float32(0.0))
        r_pos = np.maximum(r, np.float32(0.0))
        ratios = r_pos / (b_pos + t)
        g = np.clip(np.min(ratios, axis=-1), np.float32(0.0), np.float32(1.0))
        a = (np.float32(1.0) - g).astype(np.float32)
        p = np.maximum(np.float32(0.0), r - g[..., None] * b).astype(np.float32)
        return p, a

    yb = np.maximum(luminance_rec709(b), np.float32(0.0))
    yr = np.maximum(luminance_rec709(r), np.float32(0.0))
    if encoding == "L":
        g = np.clip(yr / (yb + t), np.float32(0.0), np.float32(1.0))
        a = (np.float32(1.0) - g).astype(np.float32)
        py = np.maximum(np.float32(0.0), yr - g * yb)[..., None]
        p = np.broadcast_to(py, b.shape).astype(np.float32, copy=True)
        return p, a

    g = np.clip((yr + t) / (yb + t), np.float32(0.0), np.float32(1.0))
    a = (np.float32(1.0) - g).astype(np.float32)

    if encoding == "D":
        p = (r - g[..., None] * b).astype(np.float32)
        return p, a

    if encoding == "D_half":
        p_full = r - g[..., None] * b
        yp = luminance_rec709(p_full)[..., None]
        p = (yp + np.float32(0.5) * (p_full - yp)).astype(np.float32)
        return p, a

    raise ValueError(f"Unknown encoding: {encoding}")


def prepare_plane_buffers(
    base_0: np.ndarray,
    relit_0: np.ndarray,
    plane_w: int,
    plane_h: int,
    encoding: str,
    blur_sigma: float = 0.0,
    cap: float = 1.0,
    tol: float = 0.02 * WHITE_SCRGB,
) -> tuple[np.ndarray, np.ndarray]:
    """Downsample (if needed), encode, blur, scale, and quantize premultiplied plane to FP16."""
    h, w, _ = base_0.shape
    if plane_w == w and plane_h == h:
        b_p, r_p = base_0[..., :3], relit_0[..., :3]
    else:
        b_p = downsample_area_fullscreen(base_0, plane_w, plane_h)
        r_p = downsample_area_fullscreen(relit_0, plane_w, plane_h)
    p, a = encode_plane(b_p, r_p, encoding=encoding, tol=tol)

    if blur_sigma > 0.0:
        for ch in range(3):
            p[..., ch] = ndimage.gaussian_filter(p[..., ch], sigma=float(blur_sigma), mode="nearest")
        a = ndimage.gaussian_filter(a, sigma=float(blur_sigma), mode="nearest")
        a = np.clip(a, np.float32(0.0), np.float32(1.0))
        if encoding in ("B", "L"):
            p = np.maximum(p, np.float32(0.0))

    if cap < 1.0:
        c = np.float32(max(0.0, float(cap)))
        p = p * c
        a = a * c

    return p.astype(np.float16), a.astype(np.float16)


def upsample_plane_to_full(
    p_f16: np.ndarray,
    a_f16: np.ndarray,
    w: int,
    h: int,
    warp_dx_full: float = 0.0,
    warp_dy_full: float = 0.0,
    clear_oob: bool = True,
    chunk_rows: int = 300,
) -> tuple[np.ndarray, np.ndarray]:
    """Bilinearly upscale premultiplied FP16 (P, alpha) to (h, w) float32 planes."""
    ph, pw, _ = p_f16.shape
    p32 = p_f16.astype(np.float32)
    a32 = a_f16.astype(np.float32)
    if pw == w and ph == h and warp_dx_full == 0.0 and warp_dy_full == 0.0:
        return p32, a32

    p_out = np.empty((h, w, 3), dtype=np.float32)
    a_out = np.empty((h, w), dtype=np.float32)

    xs = np.arange(w, dtype=np.float32)
    ux = (xs + np.float32(0.5) - np.float32(warp_dx_full)) * np.float32(pw / float(w)) - np.float32(0.5)
    valid_x = (ux >= np.float32(-0.5)) & (ux <= np.float32(pw - 0.5)) if clear_oob else np.ones(w, dtype=bool)
    ux_c = np.clip(ux, np.float32(0.0), np.float32(pw - 1))
    x0 = np.floor(ux_c).astype(np.int32)
    x1 = np.minimum(pw - 1, x0 + 1)
    wx = (ux_c - x0)[None, :, None].astype(np.float32)
    wx_a = wx[..., 0]

    ys = np.arange(h, dtype=np.float32)
    uy = (ys + np.float32(0.5) - np.float32(warp_dy_full)) * np.float32(ph / float(h)) - np.float32(0.5)
    valid_y = (uy >= np.float32(-0.5)) & (uy <= np.float32(ph - 0.5)) if clear_oob else np.ones(h, dtype=bool)
    uy_c = np.clip(uy, np.float32(0.0), np.float32(ph - 1))
    y0_all = np.floor(uy_c).astype(np.int32)
    y1_all = np.minimum(ph - 1, y0_all + 1)
    wy_all = (uy_c - y0_all)[:, None, None].astype(np.float32)

    for r0 in range(0, h, chunk_rows):
        r1 = min(h, r0 + chunk_rows)
        y0 = y0_all[r0:r1][:, None]
        y1 = y1_all[r0:r1][:, None]
        wy = wy_all[r0:r1]

        p_top = p32[y0, x0[None, :]] * (np.float32(1.0) - wx) + p32[y0, x1[None, :]] * wx
        p_bot = p32[y1, x0[None, :]] * (np.float32(1.0) - wx) + p32[y1, x1[None, :]] * wx
        p_up = p_top * (np.float32(1.0) - wy) + p_bot * wy

        a_top = a32[y0, x0[None, :]] * (np.float32(1.0) - wx_a) + a32[y0, x1[None, :]] * wx_a
        a_bot = a32[y1, x0[None, :]] * (np.float32(1.0) - wx_a) + a32[y1, x1[None, :]] * wx_a
        a_up = a_top * (np.float32(1.0) - wy[..., 0]) + a_bot * wy[..., 0]

        if clear_oob and (warp_dx_full != 0.0 or warp_dy_full != 0.0):
            mask = valid_y[r0:r1, None] & valid_x[None, :]
            if not np.all(mask):
                p_up = np.where(mask[..., None], p_up, np.float32(0.0))
                a_up = np.where(mask, a_up, np.float32(0.0))

        p_out[r0:r1] = p_up
        a_out[r0:r1] = a_up
    return p_out, a_out


def blend_upsampled_over_live(
    p_up: np.ndarray,
    a_up: np.ndarray,
    live: np.ndarray,
    signed_clamped: bool = False,
    opacity_scale: float = 1.0,
    out: np.ndarray | None = None,
    chunk_rows: int = 300,
) -> np.ndarray:
    """Composite pre-upsampled float32 (p_up, a_up) onto live in cache-friendly chunks."""
    h, w, _ = live.shape
    if out is None:
        out = np.empty((h, w, 3), dtype=np.float32)
    s = np.float32(max(0.0, float(opacity_scale)))
    for r0 in range(0, h, chunk_rows):
        r1 = min(h, r0 + chunk_rows)
        pr = p_up[r0:r1]
        if signed_clamped:
            pr = np.maximum(pr, np.float32(0.0))
        ar = a_up[r0:r1, :, None]
        if s < np.float32(1.0):
            out[r0:r1] = (s * pr) + (np.float32(1.0) - s * ar) * live[r0:r1, :, :3]
        else:
            out[r0:r1] = pr + (np.float32(1.0) - ar) * live[r0:r1, :, :3]
    return out


def blend_plane_over_live(
    p_f16: np.ndarray,
    a_f16: np.ndarray,
    live: np.ndarray,
    signed_clamped: bool = False,
    warp_dx_full: float = 0.0,
    warp_dy_full: float = 0.0,
    clear_oob: bool = True,
    opacity_scale: float = 1.0,
    chunk_rows: int = 300,
) -> np.ndarray:
    """Upscale premultiplied FP16 plane to live resolution and composite over live frame."""
    h, w, _ = live.shape
    p_up, a_up = upsample_plane_to_full(
        p_f16,
        a_f16,
        w,
        h,
        warp_dx_full=warp_dx_full,
        warp_dy_full=warp_dy_full,
        clear_oob=clear_oob,
        chunk_rows=chunk_rows,
    )
    return blend_upsampled_over_live(
        p_up, a_up, live, signed_clamped=signed_clamped, opacity_scale=opacity_scale, chunk_rows=chunk_rows
    )


# ---------------------------------------------------------------------------
# Procedural 2880x1800 HDR Scene Generator & Masks (zero game assets)
# ---------------------------------------------------------------------------

def _build_hud_template(w: int = W_FULL, h: int = H_FULL) -> tuple[np.ndarray, np.ndarray, np.ndarray]:
    """Rasterize sharp 2-3 px bitmap HUD elements (top bar, text glyphs, minimap box)."""
    img = Image.new("RGB", (w, h), (0, 0, 0))
    mask_im = Image.new("L", (w, h), 0)
    d_col = ImageDraw.Draw(img)
    d_msk = ImageDraw.Draw(mask_im)

    def draw_text_2x(x: int, y: int, txt: str, fill_rgb: tuple[int, int, int]) -> None:
        tw, th = max(12, len(txt) * 8 + 8), 16
        tmp_c = Image.new("L", (tw, th), 0)
        ImageDraw.Draw(tmp_c).text((2, 2), txt, fill=255)
        scaled = tmp_c.resize((tw * 2, th * 2), Image.Resampling.NEAREST)
        patch_col = Image.new("RGB", scaled.size, fill_rgb)
        img.paste(patch_col, (x, y), scaled)
        mask_im.paste(scaled, (x, y), scaled)

    # Top-left bright white HUD readout
    draw_text_2x(72, 54, "HEXEN HDR 160N | FRAME SYNC TEST", (250, 250, 248))
    draw_text_2x(72, 92, "HP 1480 / 1600   STAMINA 92%", (245, 224, 155))
    # Health bar frame + bright bar
    d_col.rectangle([72, 134, 480, 154], fill=(220, 48, 38), outline=(252, 252, 252), width=3)
    d_msk.rectangle([72, 134, 480, 154], fill=255, outline=255, width=3)
    # Bottom-right crisp minimap box
    mx0, my0, mx1, my1 = w - 340, h - 290, w - 60, h - 60
    d_col.rectangle([mx0, my0, mx1, my1], fill=(28, 32, 38), outline=(250, 250, 250), width=3)
    d_col.line([mx0 + 20, my1 - 30, mx1 - 20, my0 + 30], fill=(120, 245, 255), width=2)
    d_msk.rectangle([mx0, my0, mx1, my1], outline=255, width=3)
    d_msk.line([mx0 + 20, my1 - 30, mx1 - 20, my0 + 30], fill=255, width=2)
    draw_text_2x(mx0 + 18, my0 + 14, "ZONE 04 N", (252, 252, 252))

    hud_rgb = np.asarray(img, dtype=np.float32) / np.float32(255.0)
    hud_alpha = np.asarray(mask_im, dtype=np.float32) / np.float32(255.0)
    hud_core = hud_alpha > 0.25
    hud_12px = ndimage.binary_dilation(hud_core, iterations=12)
    return hud_rgb * np.float32(WHITE_SCRGB * 1.08), hud_alpha, hud_12px


def _build_menu_template(w: int = W_FULL, h: int = H_FULL) -> tuple[np.ndarray, np.ndarray, np.ndarray]:
    """Rasterize modal menu pop-up with bright border and crisp white items."""
    img = Image.new("RGB", (w, h), (0, 0, 0))
    alpha_im = Image.new("L", (w, h), 0)
    stroke_im = Image.new("L", (w, h), 0)
    d_col = ImageDraw.Draw(img)
    d_alp = ImageDraw.Draw(alpha_im)
    d_stk = ImageDraw.Draw(stroke_im)

    hw = min(420, max(32, int(w * 0.35)))
    hh = min(320, max(24, int(h * 0.35)))
    x0, y0, x1, y1 = w // 2 - hw, h // 2 - hh, w // 2 + hw, h // 2 + hh
    d_col.rectangle([x0, y0, x1, y1], fill=(22, 26, 36), outline=(255, 210, 90), width=5)
    d_alp.rectangle([x0, y0, x1, y1], fill=225, outline=255, width=5)
    d_stk.rectangle([x0, y0, x1, y1], outline=255, width=6)

    scale_f = 3 if hw >= 300 else 1
    row_step = 105 if hw >= 300 else max(16, (2 * hh - 20) // 5)
    for idx, label in enumerate(("SYSTEM MENU", "RESUME GAME", "DISPLAY & HDR SETTINGS", "GRAPHICS PRESET", "EXIT TO DESKTOP")):
        tw, th = len(label) * 8 + 8, 16
        tmp = Image.new("L", (tw, th), 0)
        ImageDraw.Draw(tmp).text((2, 2), label, fill=255)
        scaled = tmp.resize((tw * scale_f, th * scale_f), Image.Resampling.NEAREST)
        fill = (255, 220, 110) if idx == 0 else (248, 248, 248)
        patch = Image.new("RGB", scaled.size, fill)
        px = x0 + (90 if hw >= 300 else 10)
        py = y0 + (70 if hh >= 200 else 8) + idx * row_step
        img.paste(patch, (px, py), scaled)
        alpha_im.paste(Image.new("L", scaled.size, 255), (px, py), scaled)
        stroke_im.paste(scaled, (px, py), scaled)

    menu_rgb = np.asarray(img, dtype=np.float32) / np.float32(255.0)
    menu_rgb *= np.float32(WHITE_SCRGB * 1.15)
    menu_alpha = np.asarray(alpha_im, dtype=np.float32) / np.float32(255.0)
    menu_stroke = np.asarray(stroke_im, dtype=np.float32) > 64.0
    return menu_rgb, menu_alpha, menu_stroke


def render_hdr_scene(
    shift_x_px: float = 0.0,
    obj_dx_px: float = 0.0,
    scene_kind: str = "outdoor",
    hud_cache: tuple[np.ndarray, np.ndarray, np.ndarray] | None = None,
    menu_cache: tuple[np.ndarray, np.ndarray, np.ndarray] | None = None,
    with_menu: bool = False,
    need_masks: bool = False,
    w: int = W_FULL,
    h: int = H_FULL,
) -> tuple[np.ndarray, dict[str, np.ndarray]]:
    """Render deterministic HDR 16-bit scRGB scene analytically at subpixel positions."""
    if hud_cache is None:
        hud_cache = _build_hud_template(w, h)
    x = np.arange(w, dtype=np.float32)[None, :]
    y = np.arange(h, dtype=np.float32)[:, None]
    u = x + np.float32(shift_x_px)
    v = y

    frame = np.empty((h, w, 3), dtype=np.float32)

    if scene_kind == "outdoor":
        # Sunlit warm stone arch + HDR sky gradient + wide-gamut banner + cool alcoves + micro-detail
        sky_t = np.clip(1.0 - y / np.float32(h * 0.55), 0.0, 1.0)
        sky_r = 0.55 + 3.2 * (sky_t ** 2.0) + 0.35 * np.cos(u * 0.0025)
        sky_g = 0.85 + 2.7 * (sky_t ** 2.0)
        sky_b = 1.65 + 3.0 * (sky_t ** 1.6)

        floor_y = y > np.float32(h * 0.46)
        tex = (
            0.55
            + 0.28 * np.sin(u * 0.022 + v * 0.011)
            + 0.14 * np.cos(u * 0.13) * np.cos(v * 0.09)
            + 0.08 * np.sin(u * 0.004)
        )
        # Warm stone vs cool shadow bands across u
        shadow_wave = 0.5 + 0.5 * np.tanh(np.sin(u * 0.0055) * 4.5)
        stone_r = tex * (0.28 + 1.45 * shadow_wave)
        stone_g = tex * (0.24 + 0.92 * shadow_wave)
        stone_b = tex * (0.34 + 0.42 * shadow_wave)

        frame[..., 0] = np.where(floor_y, stone_r, sky_r)
        frame[..., 1] = np.where(floor_y, stone_g, sky_g)
        frame[..., 2] = np.where(floor_y, stone_b, sky_b)

        # Mid-background architectural arches (strong contrast edges)
        arch_x = np.mod(u, np.float32(720.0))
        arch_mask = (y > np.float32(h * 0.18)) & (y < np.float32(h * 0.56)) & (
            (arch_x < 110.0) | (arch_x > 610.0) | (y < np.float32(h * 0.27))
        )
        col_grad = 0.14 + 0.68 * (0.5 + 0.5 * np.sin(arch_x * 0.03 + y * 0.015))
        frame[..., 0] = np.where(arch_mask, col_grad * 1.15, frame[..., 0])
        frame[..., 1] = np.where(arch_mask, col_grad * 0.90, frame[..., 1])
        frame[..., 2] = np.where(arch_mask, col_grad * 0.62, frame[..., 2])

        # Wide-gamut crimson & emerald tapestry banner (includes mild negative Rec.2020 scRGB)
        ban_x = np.mod(u - 210.0, np.float32(1440.0))
        ban_mask = (ban_x < 150.0) & (y > np.float32(h * 0.22)) & (y < np.float32(h * 0.62))
        frame[..., 0] = np.where(ban_mask, 1.85, frame[..., 0])
        frame[..., 1] = np.where(ban_mask, -0.06, frame[..., 1])
        frame[..., 2] = np.where(ban_mask, 0.05, frame[..., 2])

        # Fine <16 px features: 6 px dark contact-shadow step ledges + 5 px HDR metallic glints
        step_ys = (int(h * 0.58), int(h * 0.68), int(h * 0.78))
        small_16px = np.zeros((h, w), dtype=bool)
        for sy_pos in step_ys:
            crevice = (y >= sy_pos) & (y < sy_pos + 7)
            glint = (y >= sy_pos - 5) & (y < sy_pos) & (np.mod(u, np.float32(190.0)) < 7.0)
            frame[..., 0] = np.where(crevice, 0.025, np.where(glint, 4.6, frame[..., 0]))
            frame[..., 1] = np.where(crevice, 0.028, np.where(glint, 4.1, frame[..., 1]))
            frame[..., 2] = np.where(crevice, 0.042, np.where(glint, 2.9, frame[..., 2]))
            if need_masks:
                small_16px |= crevice | glint

        # Static near-ground pillar (moves left with 1.15x camera-pan parallax) + independent orb
        p_x0 = np.float32(w * 0.42 - shift_x_px * 1.15)
        p_x1 = p_x0 + np.float32(230.0)
        pillar = (x >= p_x0) & (x < p_x1) & (y >= np.float32(h * 0.24)) & (y < np.float32(h * 0.88))
        rim = pillar & ((x < p_x0 + 18.0) | (x >= p_x1 - 16.0))
        frame[..., 0] = np.where(pillar, np.where(rim, 2.4, 0.09), frame[..., 0])
        frame[..., 1] = np.where(pillar, np.where(rim, 1.9, 0.11), frame[..., 1])
        frame[..., 2] = np.where(pillar, np.where(rim, 1.3, 0.16), frame[..., 2])

        orb_cx = np.float32(w * 0.68 + obj_dx_px * 0.65)
        orb_cy = np.float32(h * 0.46)
        r2 = (x - orb_cx) ** 2 + (y - orb_cy) ** 2
        orb = r2 < np.float32(78.0 ** 2)
        orb_spec = r2 < np.float32(18.0 ** 2)
        frame[..., 0] = np.where(orb, np.where(orb_spec, 5.2, 0.18), frame[..., 0])
        frame[..., 1] = np.where(orb, np.where(orb_spec, 4.9, 1.05), frame[..., 1])
        frame[..., 2] = np.where(orb, np.where(orb_spec, 4.2, 2.60), frame[..., 2])
        # Contact shadow under pillar (8 px strip)
        pil_shadow = (x >= p_x0 - 25.0) & (x < p_x1 + 35.0) & (y >= np.float32(h * 0.88)) & (y < np.float32(h * 0.88 + 9.0))
        frame[..., :3] = np.where(pil_shadow[..., None], np.float32(0.015), frame[..., :3])

        masks: dict[str, np.ndarray] = {}
        if need_masks:
            small_16px |= rim | pil_shadow | ((r2 < np.float32(8.0 ** 2)))
            fg_objs = pillar | orb | arch_mask
            edge_core = fg_objs ^ ndimage.binary_erosion(fg_objs, iterations=1)
            edge_40px = ndimage.binary_dilation(edge_core, iterations=40)
            masks["edge_40px"] = edge_40px
            masks["small_16px"] = small_16px
    else:
        # Cool dark interior cavern (high contrast cut target from bright outdoor)
        cav = 0.045 + 0.025 * np.sin(u * 0.019 + v * 0.024) + 0.018 * np.cos(u * 0.07) * np.sin(v * 0.06)
        torch_r2 = (x - np.float32(w * 0.28 + shift_x_px * 0.2)) ** 2 + (y - np.float32(h * 0.42)) ** 2
        torch = np.exp(-torch_r2 / np.float32(180000.0))
        frame[..., 0] = cav * 0.55 + torch * 0.95
        frame[..., 1] = cav * 0.85 + torch * 0.45
        frame[..., 2] = cav * 1.65 + torch * 0.12
        masks = {}

    # Composite crisp fixed HUD
    hud_rgb, hud_alpha, hud_12px = hud_cache
    if np.any(hud_alpha > 0):
        ha = hud_alpha[..., None]
        frame = hud_rgb * ha + frame * (np.float32(1.0) - ha)
    if need_masks:
        masks["hud_12px"] = hud_12px

    if with_menu:
        if menu_cache is None:
            menu_cache = _build_menu_template(w, h)
        m_rgb, m_alpha, m_stroke = menu_cache
        ma = m_alpha[..., None]
        frame = m_rgb * ma + frame * (np.float32(1.0) - ma)
        if need_masks:
            masks["menu_region"] = m_alpha > 0.1
            masks["menu_stroke"] = m_stroke

    # Quantize simulated swapchain surface to FP16 -> F32
    frame_f16 = frame.astype(np.float16).astype(np.float32)
    return frame_f16, masks


# ---------------------------------------------------------------------------
# Metrics, Go/No-Go Evaluation, & Visualizations
# ---------------------------------------------------------------------------

def _fast_p99(arr: np.ndarray) -> float:
    """Fast deterministic p99 over uniform strided sample (<= 200k elements)."""
    v = arr.ravel()
    if v.size > 200_000:
        v = v[:: max(1, v.size // 200_000)]
    return float(np.percentile(v, 99))


def compute_nocorr_stats(
    nocorr: np.ndarray,
    ref: np.ndarray,
    masks: dict[str, np.ndarray],
    white: float = WHITE_SCRGB,
) -> dict[str, dict[str, float]]:
    """Precompute no-correction baseline errors once per frame for speed."""
    inv_w = np.float32(1.0 / max(1e-4, float(white)))
    abs_n = np.abs(nocorr - ref) * inv_w
    out: dict[str, dict[str, float]] = {}
    for key, mask, step in (
        ("whole", None, 2),
        ("edge_40px", masks.get("edge_40px"), 1),
        ("hud_12px", masks.get("hud_12px"), 1),
        ("small_16px", masks.get("small_16px"), 1),
    ):
        vn = abs_n[::step, ::step] if mask is None else abs_n[mask]
        out[key] = {
            "mae_nocorr": float(np.mean(vn)),
            "p99_nocorr": _fast_p99(vn),
        }
    return out


def compute_region_metrics(
    cand: np.ndarray,
    ref: np.ndarray,
    nocorr: np.ndarray,
    masks: dict[str, np.ndarray],
    white: float = WHITE_SCRGB,
    nocorr_stats: dict[str, dict[str, float]] | None = None,
    diff_buf: np.ndarray | None = None,
    abs_buf: np.ndarray | None = None,
) -> dict[str, Any]:
    """Compute white-normalized MAE, p99, benefit %, and worst-channel glow."""
    if nocorr_stats is None:
        nocorr_stats = compute_nocorr_stats(nocorr, ref, masks, white=white)
    inv_w = np.float32(1.0 / max(1e-4, float(white)))
    if diff_buf is None:
        diff_c = cand - ref
    else:
        diff_c = np.subtract(cand, ref, out=diff_buf)
    if abs_buf is None:
        abs_c = np.abs(diff_c) * inv_w
    else:
        abs_c = np.abs(diff_c, out=abs_buf)
        abs_c *= inv_w

    pos_glow = float(np.max(diff_c) * inv_w)
    neg_crush = float(np.min(diff_c) * inv_w)
    max_abs = float(np.max(abs_c))

    def band_stats(key: str, m: np.ndarray | None, sample_step: int = 1) -> dict[str, float]:
        vc = abs_c[::sample_step, ::sample_step] if m is None else abs_c[m]
        dg = diff_c[::sample_step, ::sample_step] if m is None else diff_c[m]
        mae_c = float(np.mean(vc))
        mae_n = nocorr_stats[key]["mae_nocorr"]
        p99_c = _fast_p99(vc)
        p99_n = nocorr_stats[key]["p99_nocorr"]
        benefit_pct = 100.0 * (1.0 - mae_c / max(mae_n, 1e-9)) if mae_n > 1e-9 else 0.0
        return {
            "mae": mae_c,
            "mae_nocorr": mae_n,
            "p99": p99_c,
            "p99_nocorr": p99_n,
            "max": float(np.max(vc)),
            "worst_glow": float(np.max(dg) * inv_w),
            "worst_crush": float(np.min(dg) * inv_w),
            "benefit_pct": benefit_pct,
        }

    return {
        "whole": band_stats("whole", None, sample_step=2),
        "edge_40px": band_stats("edge_40px", masks.get("edge_40px")),
        "hud_12px": band_stats("hud_12px", masks.get("hud_12px")),
        "small_16px": band_stats("small_16px", masks.get("small_16px")),
        "max_abs": max_abs,
        "worst_glow": pos_glow,
        "worst_crush": neg_crush,
    }


def load_recorded_cadence(csv_path: Path = DEFAULT_CSV, count: int = 24) -> list[dict[str, float]]:
    """Read steady displayed frame intervals & delays from recorded Pace-Game CSV."""
    rows_out: list[dict[str, float]] = []
    with csv_path.open("r", encoding="utf-8-sig", newline="") as f:
        for row in csv.DictReader(f):
            if row.get("dropped") != "0" or not row.get("until_displayed_ms"):
                continue
            bp = float(row.get("between_presents_ms") or 0.0)
            ud = float(row["until_displayed_ms"])
            if 5.0 <= bp <= 150.0 and ud > 0.0:
                rows_out.append({"between_presents_ms": bp, "until_displayed_ms": ud})
                if len(rows_out) >= count:
                    break
    if len(rows_out) < min(12, count):
        raise RuntimeError(f"Insufficient valid rows ({len(rows_out)}) in {csv_path}")
    return rows_out


def scrgb_to_srgb_u8(img_f32: np.ndarray, white: float = WHITE_SCRGB) -> np.ndarray:
    """Reinhard-soft-knee scRGB -> sRGB uint8 for diagnostic visualization PNGs."""
    lin = np.maximum(img_f32[..., :3], 0.0) / max(1e-4, float(white))
    mapped = lin / (1.0 + 0.15 * np.maximum(lin - 0.85, 0.0))
    mapped = np.clip(mapped, 0.0, 1.0)
    srgb = np.where(mapped <= 0.0031308, 12.92 * mapped, 1.055 * (mapped ** (1.0 / 2.4)) - 0.055)
    return np.clip(np.rint(srgb * 255.0), 0, 255).astype(np.uint8)


def error_heatmap_u8(cand: np.ndarray, ref: np.ndarray, amplify: float = 4.0, white: float = WHITE_SCRGB) -> np.ndarray:
    """4x amplified RGB absolute error map (channel-tinted) for PNG inspection."""
    err = np.abs(cand[..., :3] - ref[..., :3]) * (amplify / max(1e-4, float(white)))
    srgb = np.clip(np.sqrt(np.clip(err, 0.0, 1.0)) * 255.0, 0, 255)
    return srgb.astype(np.uint8)


def _save_labeled_strip(
    panels: list[tuple[str, np.ndarray]],
    out_path: Path,
    crop: tuple[int, int, int, int] | None = None,
) -> None:
    if crop is not None:
        x0, y0, x1, y1 = crop
        tiles = [(lbl, im[y0:y1, x0:x1]) for lbl, im in panels]
    else:
        tiles = panels
    if not any(b.shape[0] > 0 and b.shape[1] > 0 for _, b in tiles):
        raise ValueError("Empty tile crop")
    h, w, _ = tiles[0][1].shape
    pad = 8
    header = 34
    canvas = Image.new("RGB", (len(tiles) * (w + pad) - pad, h + header), (18, 20, 26))
    draw = ImageDraw.Draw(canvas)
    for idx, (lbl, arr) in enumerate(tiles):
        ox = idx * (w + pad)
        draw.text((ox + 6, 8), lbl, fill=(240, 244, 248))
        canvas.paste(Image.fromarray(arr), (ox, header))
    canvas.save(out_path)


# ---------------------------------------------------------------------------
# Step 3 Offline Chromatic & Wide-Gamut Encoding Stress Matrix
# ---------------------------------------------------------------------------

def run_encoding_stress_matrix(white: float = WHITE_SCRGB) -> dict[str, Any]:
    """Evaluate A, B, D, D_half, L across chromatic, near-zero, and negative scRGB patches."""
    # Each case specifies base B, relit R (both in white-normalized units, converted by * white),
    # plus a displaced live object color I_live over dark/mid/bright/hdr moving backgrounds.
    cases = [
        ("pure_darken", np.array([0.75, 0.75, 0.75]), np.array([0.35, 0.35, 0.35])),
        ("warm_shift", np.array([0.45, 0.45, 0.45]), np.array([0.62, 0.47, 0.28])),
        ("cool_shift", np.array([0.45, 0.45, 0.45]), np.array([0.28, 0.46, 0.65])),
        ("opposing_rgb", np.array([0.35, 0.55, 0.30]), np.array([0.60, 0.28, 0.58])),
        ("sat_red_zero_g", np.array([0.90, 0.002, 0.01]), np.array([0.60, 0.005, 0.04])),
        ("sat_blue_zero_g", np.array([0.01, 0.002, 0.90]), np.array([0.04, 0.005, 1.18])),
        ("wcg_neg_base", np.array([-0.10, 0.70, 0.04]), np.array([-0.04, 0.85, 0.12])),
        ("wcg_neg_relit", np.array([0.02, 0.60, 0.12]), np.array([-0.08, 0.75, 0.06])),
    ]
    bgs = [
        ("same_base", None),
        ("dark_obj", np.array([0.03, 0.03, 0.03])),
        ("mid_obj", np.array([0.50, 0.50, 0.50])),
        ("bright_obj", np.array([1.50, 1.50, 1.50])),
        ("hdr_obj", np.array([3.50, 3.50, 3.50])),
    ]
    tolerances = [0.005 * white, 0.02 * white, 0.05 * white]

    results: dict[str, Any] = {}
    for clamped in (False, True):
        ckey = "signed_clamped" if clamped else "signed_preserved"
        results[ckey] = {}
        for enc in ENCODINGS:
            tols = [0.0] if enc == "A" else tolerances
            results[ckey][enc] = {}
            for tol in tols:
                tlabel = f"t={tol / white:.3f}w"
                edge_errs = []
                glows = []
                per_case = {}
                for cname, b_norm, r_norm in cases:
                    b = (b_norm * white).reshape(1, 1, 3).astype(np.float32)
                    r = (r_norm * white).reshape(1, 1, 3).astype(np.float32)
                    p, a = encode_plane(b, r, encoding=enc, tol=tol)
                    pf16 = p.astype(np.float16).astype(np.float32)
                    af16 = a.astype(np.float16).astype(np.float32)[..., None]
                    if clamped:
                        pf16 = np.maximum(pf16, np.float32(0.0))
                    sub = {}
                    for bname, bg_norm in bgs:
                        live = b if bg_norm is None else (bg_norm * white).reshape(1, 1, 3).astype(np.float32)
                        # Static (same_base) must match R; moving unrelated object ghosting is measured vs live.
                        target = r if bname == "same_base" else live
                        cand = pf16 + (np.float32(1.0) - af16) * live
                        diff = (cand - target) / np.float32(white)
                        mae = float(np.mean(np.abs(diff)))
                        glow = float(np.max(diff))
                        crush = float(np.min(diff))
                        sub[bname] = {"mae": round(mae, 6), "worst_glow": round(glow, 6), "worst_crush": round(crush, 6), "alpha": round(float(af16[0, 0, 0]), 5)}
                        if bname != "same_base":
                            edge_errs.append(mae)
                            glows.append(glow)
                    per_case[cname] = sub
                results[ckey][enc][tlabel] = {
                    "moving_mean_mae": round(float(np.mean(edge_errs)), 6),
                    "moving_max_mae": round(float(np.max(edge_errs)), 6),
                    "moving_worst_glow": round(float(np.max(glows)), 6),
                    "same_base_max_mae": round(float(max(per_case[c]["same_base"]["mae"] for c, _, _ in cases)), 6),
                    "cases": per_case,
                }
    # Visual PNG for Step 3 chromatic & WCG encoding stress matrix
    swatch_w, swatch_h = 64, 48
    pad_s = 6
    n_rows = len(cases) * 2
    n_cols = 2 + len(ENCODINGS) * 2  # LiveBg + StaticR + 5 signed + 5 clamped
    grid_img = Image.new("RGB", (180 + n_cols * (swatch_w + pad_s), 54 + n_rows * (swatch_h + pad_s)), (18, 20, 26))
    gd = ImageDraw.Draw(grid_img)
    col_labels = ["LiveBg", "StaticR"] + [f"{e}:sig" for e in ENCODINGS] + [f"{e}:clp" for e in ENCODINGS]
    for ci, clbl in enumerate(col_labels):
        gd.text((180 + ci * (swatch_w + pad_s) + 4, 16), clbl, fill=(230, 236, 244))

    row_specs = []
    for cname, b_norm, r_norm in cases:
        for bname, bg_norm in (("dark", np.array([0.03, 0.03, 0.03])), ("bright", np.array([1.50, 1.50, 1.50]))):
            row_specs.append((f"{cname}/{bname}", b_norm, r_norm, bg_norm))
    if len(row_specs) <= n_rows:
        for ri, (rlbl, b_norm, r_norm, bg_norm) in enumerate(row_specs):
            ry = 48 + ri * (swatch_h + pad_s)
            gd.text((8, ry + 14), rlbl[:22], fill=(220, 224, 232))
            b = (b_norm * white).reshape(1, 1, 3).astype(np.float32)
            r = (r_norm * white).reshape(1, 1, 3).astype(np.float32)
            live = (bg_norm * white).reshape(1, 1, 3).astype(np.float32)
            samples_rgb = [live, r]
            for cl in (False, True):
                for enc in ENCODINGS:
                    p, a = encode_plane(b, r, encoding=enc, tol=0.02 * white)
                    pf16 = p.astype(np.float16).astype(np.float32)
                    if cl:
                        pf16 = np.maximum(pf16, np.float32(0.0))
                    af16 = a.astype(np.float16).astype(np.float32)[..., None]
                    samples_rgb.append(pf16 + (np.float32(1.0) - af16) * live)
            for ci, srgb_lin in enumerate(samples_rgb):
                tile_u8 = scrgb_to_srgb_u8(np.broadcast_to(srgb_lin, (swatch_h, swatch_w, 3)), white=white)
                grid_img.paste(Image.fromarray(tile_u8), (180 + ci * (swatch_w + pad_s), ry))

    return {"matrix": results, "patch_grid_image": grid_img}


# ---------------------------------------------------------------------------
# Full Study Orchestrator (Real Hexagon V81 Preset B + Clips 1-3 + Report)
# ---------------------------------------------------------------------------

def _motion_fade(lag_ms: float, shift_px: float, mode: str) -> float:
    if mode == "none":
        return 1.0
    if mode == "lag_only":
        return math.exp(-((lag_ms / 42.0) ** 2))
    if mode == "motion_age":
        return math.exp(-((lag_ms / 45.0) ** 2) - ((shift_px / 35.0) ** 2))
    raise ValueError(f"Unknown fade mode: {mode}")


def _cut_scale_and_clear(lag_ms: float, frames_since_cut: int, frame_ms: float = 1000.0 / 60.0) -> tuple[bool, float]:
    """Simulate a plane lagging by lag_ms after an instantaneous cut."""
    lag_frames = max(1, int(math.ceil(lag_ms / frame_ms)))
    stale = frames_since_cut < lag_frames
    return stale, (1.0 if stale else 0.0)


def build_html_report(summary: dict[str, Any], out_dir: Path) -> Path:
    """Render an offline HTML report summarizing tables, pass/fail gates, and PNG strips."""
    steady = summary["steady_motion"]
    skeys = sorted(steady["configs"].keys())
    rows_html = []
    for ck in skeys:
        c = steady["configs"][ck]
        g = c["gates"]
        is_oracle = c.get("policy", "hold") == "warp_pred"
        if g["overall_pass"] and is_oracle:
            badge = "ORACLE ONLY (not accepted)"
            color = "#b07c12"
        elif g["overall_pass"]:
            badge = "PASS"
            color = "#1f7a3e"
        else:
            badge = "FAIL"
            color = "#b3261e"
        rows_html.append(
            f"<tr><td><code>{ck}</code></td>"
            f"<td>{c.get('policy', 'hold')}</td>"
            f"<td>{c['zero_lag']['whole']['mae']:.4f}</td>"
            f"<td>{c['zero_lag']['small_16px']['benefit_pct']:.1f}%</td>"
            f"<td>{c['17ms_summary']['worst_edge_benefit_pct']:.1f}%</td>"
            f"<td>{c['17ms_summary']['worst_hud_12px_mae']:.4f}</td>"
            f"<td>{c['17ms_summary']['worst_small_16px_benefit_pct']:.1f}%</td>"
            f"<td>{'YES' if g['pass_86ms_steady'] else 'NO'} ({c['86ms_summary']['max_edge_ratio_vs_nocorr']:.2f}x)</td>"
            f"<td>{c['worst_glow']:.4f}</td>"
            f"<td style='color:{color};font-weight:bold'>{badge}</td></tr>"
        )

    trans_rows = []
    for k, v in summary["transitions"]["hard_cut"].items():
        trans_rows.append(
            f"<tr><td>hard_cut / <code>{k}</code></td><td>{v['peak_flash']:.4f}</td>"
            f"<td>{v['p99_flash']:.4f}</td><td>17ms: {v['frames_to_clear_17ms']}f / 86ms: {v['frames_to_clear_86ms']}f</td></tr>"
        )
    for k, v in summary["transitions"]["menu_popup"].items():
        trans_rows.append(
            f"<tr><td>menu_popup / <code>{k}</code></td><td>{v['menu_peak_flash']:.4f}</td>"
            f"<td>text p99: {v['text_p99_flash']:.4f}</td><td>17ms: {v['frames_to_clear_17ms']}f / 86ms: {v['frames_to_clear_86ms']}f</td></tr>"
        )
    for sk in ("stop_17ms", "stop_86ms", "rev_17ms", "rev_86ms"):
        for pmode, v in summary["transitions"][sk].items():
            trans_rows.append(
                f"<tr><td>{sk} / <code>{pmode}</code></td><td>{v['peak_flash']:.4f}</td>"
                f"<td>edge p99: {v['edge_40px_p99']:.4f} (ben {v['edge_benefit_pct']:.1f}%)</td><td>{v['frames_to_clear']}f</td></tr>"
            )

    stress_rows = []
    for ckey, encs in summary["encoding_stress"].items():
        for enc, tols in encs.items():
            for tlbl, sv in tols.items():
                stress_rows.append(
                    f"<tr><td>{ckey}</td><td><code>{enc}</code></td><td><code>{tlbl}</code></td>"
                    f"<td>{sv['same_base_max_mae']:.5f}</td><td>{sv['moving_mean_mae']:.5f}</td>"
                    f"<td>{sv['moving_max_mae']:.5f}</td><td>{sv['moving_worst_glow']:.5f}</td></tr>"
                )

    flicker_rows = []
    for pname, fv in summary["irregular_flicker"]["policies"].items():
        flicker_rows.append(
            f"<tr><td><code>{pname}</code></td><td>{fv.get('mean_lag_frames', 0.0):.2f}f</td>"
            f"<td>{fv['temporal_mae']:.5f}</td>"
            f"<td>{fv['temporal_p99_mean']:.5f}</td><td>{fv['hud_region_temporal_mae']:.5f}</td>"
            f"<td>{fv['flicker_vs_nocorr_ratio']:.3f}x</td></tr>"
        )

    img_tags = []
    for fname in sorted(p.name for p in out_dir.glob("*.png")):
        img_tags.append(f"<div><h4>{fname}</h4><img src='{fname}' style='max-width:100%;border:1px solid #333'/></div>")

    html = f"""<!DOCTYPE html>
<html><head><meta charset="utf-8"><title>HexEn Correction-Only Plane Step 1 Report</title>
<style>
body{{font-family:Segoe UI,sans-serif;background:#11141a;color:#e6edf3;margin:24px;line-height:1.45}}
table{{border-collapse:collapse;width:100%;margin:16px 0;font-size:13px}}
th,td{{border:1px solid #2d333b;padding:6px 8px;text-align:right}}
th:first-child,td:first-child{{text-align:left}}
th{{background:#1c2129}}
code{{background:#1f242c;padding:2px 5px;border-radius:4px}}
.box{{background:#161b22;border:1px solid #30363d;border-radius:8px;padding:16px;margin:16px 0}}
</style></head>
<body>
<h1>HexEn Correction-Only Overlay · Step 1 Offline Study</h1>
<div class="box">
<b>Model:</b> Preset B <code>2x_320_384</code> on real Hexagon V81 ({summary['npu_frames']} unique NPU inferences) ·
<b>HDR white:</b> {summary['white_nits']} nits (<code>{summary['white_scrgb']}</code> scRGB) ·
<b>Accepted Hold Configs:</b> <b style="color:{'#3fb950' if summary['overall_go'].get('accepted_configs') else '#f85149'}">{len(summary['overall_go'].get('accepted_configs', []))}</b> &middot;
<b>Oracle-Only Warp Passes:</b> <b style="color:#d29922">{len(summary['overall_go'].get('oracle_only_passes', []))}</b> (uses exact pan velocity; not accepted)
<br><small>Scope: Synthetic procedural 2880x1800 HDR scenes + real recorded Clair Obscur cadence CSV (no game screenshots). Pass marks: &ge;50% 40px edge benefit retained at 17 ms across 250/1000/2000 px/s, &le;1.0x no-correction error at 86 ms steady motion.</small>
</div>
<h2>1. Steady Motion Sweep (Zero-Lag Blur Loss, 17 ms Edge/HUD/&lt;16px, 86 ms Gate)</h2>
<table>
<tr><th>Config</th><th>Policy</th><th>0ms Whole MAE</th><th>0ms &lt;16px Benefit</th><th>17ms Worst Edge %</th><th>17ms HUD 12px MAE</th><th>17ms Worst &lt;16px %</th><th>86ms &le; NoCorr (Worst Ratio)</th><th>Worst Glow</th><th>Gate</th></tr>
{''.join(rows_html)}
</table>
<h2>2. Transitions (Hard Cut, Menu Pop-up, Sudden Stop &amp; Reversal)</h2>
<table>
<tr><th>Scenario / Config</th><th>Peak Flash</th><th>p99 / Detail</th><th>Frames to Clear</th></tr>
{''.join(trans_rows)}
</table>
<h2>3. Recorded Irregular Cadence Flicker (Clair Obscur Trace)</h2>
<table>
<tr><th>Policy</th><th>Mean Lag</th><th>Temporal MAE</th><th>p99 Mean</th><th>HUD Region MAE</th><th>vs NoCorr</th></tr>
{''.join(flicker_rows)}
</table>
<h2>4. Offline Encoding Stress Matrix (Moving-Object Ghost vs Live, Static vs R)</h2>
<table>
<tr><th>Mode</th><th>Enc</th><th>Tol</th><th>Same-Base Max MAE</th><th>Moving Mean MAE</th><th>Moving Max MAE</th><th>Worst Channel Glow</th></tr>
{''.join(stress_rows)}
</table>
<h2>5. Visual Strips &amp; Error Maps</h2>
{''.join(img_tags)}
</body></html>"""
    rpath = out_dir / "report.html"
    rpath.write_text(html, encoding="utf-8")
    return rpath


def run_study(
    out_dir: Path | None = None,
    infer_hook: Callable[[list[str], dict[str, np.ndarray], dict[str, np.ndarray], int, int, Path], dict[str, tuple[np.ndarray, np.ndarray]]] | None = None,
    resolution: tuple[int, int] = (W_FULL, H_FULL),
    quick_smoke: bool = False,
) -> dict[str, Any]:
    """Execute Step 1 offline visual study and Step 3 offline encoding stress matrix."""
    t_start = time.perf_counter()
    w, h = resolution
    plane_sizes = (
        PLANE_SIZES
        if (w, h) == (W_FULL, H_FULL)
        else {
            "full": (w, h),
            "mid": (max(32, w // 4), max(32, h // 4)),
            "low": (max(16, w // 8), max(16, h // 8)),
        }
    )

    if out_dir is None:
        out_dir = HOME / str(time.time_ns())
    out_dir.mkdir(parents=True, exist_ok=True)

    hud_cache = _build_hud_template(w, h)
    menu_cache = _build_menu_template(w, h)

    # 1. Define every unique frame needed across Clips 1, 2, 3
    frame_specs: dict[str, dict[str, Any]] = {}

    # Clip 1: Base t=0 + 6 lagged live frames (17 ms & 86 ms across 250, 1000, 2000 px/s)
    frame_specs["c1_base"] = {"shift_x": 0.0, "obj_dx": 0.0, "kind": "outdoor", "menu": False, "masks": True}
    for lag_ms in LAGS_MS:
        for spd in SPEEDS_PX_S:
            dx = spd * (lag_ms / 1000.0)
            frame_specs[f"c1_s{int(spd)}_l{int(lag_ms)}"] = {
                "shift_x": dx,
                "obj_dx": dx * 1.15,
                "kind": "outdoor",
                "menu": False,
                "masks": True,
            }

    # Clip 2: Transitions (60 Hz = 16.667 ms/frame)
    frame_specs["c2_cut_pre"] = {"shift_x": 30.0, "obj_dx": 20.0, "kind": "outdoor", "menu": False, "masks": False}
    frame_specs["c2_cut_post"] = {"shift_x": 0.0, "obj_dx": 0.0, "kind": "interior", "menu": False, "masks": False}
    frame_specs["c2_menu_pre"] = {"shift_x": 15.0, "obj_dx": 10.0, "kind": "outdoor", "menu": False, "masks": False}
    frame_specs["c2_menu_post"] = {"shift_x": 15.0, "obj_dx": 10.0, "kind": "outdoor", "menu": True, "masks": True}
    # Sudden stop & reversal (+1000 px/s -> 0 px/s or -1000 px/s, 17 ms = 16.67 px, 86 ms = 83.33 px)
    frame_specs["c2_pan_turn"] = {"shift_x": 100.0, "obj_dx": 100.0, "kind": "outdoor", "menu": False, "masks": True}
    frame_specs["c2_stop17_src"] = {"shift_x": 100.0 - 0.30 * 16.67, "obj_dx": 100.0 - 0.30 * 16.67, "kind": "outdoor", "menu": False, "masks": False}
    frame_specs["c2_stop86_src"] = {"shift_x": 100.0 - 0.30 * 83.33, "obj_dx": 100.0 - 0.30 * 83.33, "kind": "outdoor", "menu": False, "masks": False}
    frame_specs["c2_rev17_src"] = {"shift_x": 100.0 - 0.25 * 16.67, "obj_dx": 100.0 - 0.25 * 16.67, "kind": "outdoor", "menu": False, "masks": False}
    frame_specs["c2_rev86_src"] = {"shift_x": 100.0 - 0.25 * 83.33, "obj_dx": 100.0 - 0.25 * 83.33, "kind": "outdoor", "menu": False, "masks": False}
    frame_specs["c2_rev_17"] = {"shift_x": 100.0 - 0.75 * 16.67, "obj_dx": 100.0 - 0.75 * 16.67, "kind": "outdoor", "menu": False, "masks": True}
    frame_specs["c2_rev_86"] = {"shift_x": 100.0 - 0.75 * 83.33, "obj_dx": 100.0 - 0.75 * 83.33, "kind": "outdoor", "menu": False, "masks": True}

    # Clip 3: Recorded irregular Clair Obscur cadence (first 24 valid rows)
    cadence_rows = load_recorded_cadence(count=8 if quick_smoke else 24)
    t_cum = 0.0
    for idx, row in enumerate(cadence_rows):
        if idx > 0:
            t_cum += row["between_presents_ms"]
        dx_irr = 250.0 * (t_cum / 1000.0)
        frame_specs[f"c3_f{idx:02d}"] = {
            "shift_x": dx_irr,
            "obj_dx": dx_irr,
            "kind": "outdoor",
            "menu": False,
            "masks": False,
            "t_disp_ms": t_cum,
            "t_cap_ms": t_cum - 8.33,
            "until_displayed_ms": row["until_displayed_ms"],
        }

    # Pass A: Generate proxy pairs for every unique frame (streaming full-res to keep RAM low)
    keys = list(frame_specs.keys())
    print(f"[1/5] Proxies & Hexagon V81 NPU ({len(keys)} frames)...", flush=True)
    proxies_320: dict[str, np.ndarray] = {}
    proxies_384: dict[str, np.ndarray] = {}
    for k in keys:
        sp = frame_specs[k]
        img, _ = render_hdr_scene(
            shift_x_px=sp["shift_x"],
            obj_dx_px=sp["obj_dx"],
            scene_kind=sp["kind"],
            hud_cache=hud_cache,
            menu_cache=menu_cache,
            with_menu=sp["menu"],
            need_masks=False,
            w=w,
            h=h,
        )
        proxies_320[k] = downsample_proxy_hdr(img, 320, 192, white=WHITE_SCRGB)
        proxies_384[k] = downsample_proxy_hdr(img, 384, 224, white=WHITE_SCRGB)
        del img
    gc.collect()

    # Run batched Hexagon V81 Preset B 2x_320_384 NPU inference
    runner = infer_hook or PresetBHexagonRunner().infer_batch
    npu_results = runner(keys, proxies_320, proxies_384, w, h, out_dir / "npu_logs")
    print(f"[1/5] NPU complete ({time.perf_counter() - t_start:.1f}s)", flush=True)

    # Sanity check non-trivial real edits on outdoor base frame
    base_edit = npu_results["c1_base"][1]
    max_edit_abs = float(np.max(np.abs(base_edit)))
    if not np.isfinite(base_edit).all() or max_edit_abs <= 0.03:
        raise RuntimeError(f"Expected non-trivial finite Hexagon edit on base frame, got max_abs={max_edit_abs}")

    # 2. Evaluate Clip 1 — Steady Motion
    b0_img, b0_masks = render_hdr_scene(
        shift_x_px=0.0, obj_dx_px=0.0, scene_kind="outdoor",
        hud_cache=hud_cache, menu_cache=menu_cache, need_masks=True, w=w, h=h,
    )
    r0_img = reconstruct_hdr(b0_img, npu_results["c1_base"][1], npu_results["c1_base"][0])
    # Exact zero-edit identity sanity check
    zero_check = reconstruct_hdr(b0_img, np.zeros_like(base_edit), npu_results["c1_base"][0])
    identity_max_diff = float(np.max(np.abs(zero_check - b0_img)))
    del zero_check

    # Pre-render lagged live frames & their full-res references R_ref
    b0_nocorr = compute_nocorr_stats(b0_img, r0_img, b0_masks)
    live_refs: dict[str, tuple[np.ndarray, np.ndarray, dict[str, np.ndarray], dict[str, dict[str, float]]]] = {}
    for k in [kk for kk in keys if kk.startswith("c1_s")]:
        sp = frame_specs[k]
        b_live, m_live = render_hdr_scene(
            shift_x_px=sp["shift_x"], obj_dx_px=sp["obj_dx"], scene_kind="outdoor",
            hud_cache=hud_cache, menu_cache=menu_cache, need_masks=True, w=w, h=h,
        )
        r_live = reconstruct_hdr(b_live, npu_results[k][1], npu_results[k][0])
        live_refs[k] = (b_live, r_live, m_live, compute_nocorr_stats(b_live, r_live, m_live))

    # Configurations to evaluate systematically
    eval_configs: list[dict[str, Any]] = []
    seen_tags: set[str] = set()

    def add_cfg(
        size_name: str,
        enc: str,
        blur: float,
        cap: float,
        fade: str,
        clamped: bool,
        policy: str = "hold",
    ) -> None:
        tag = f"{size_name}_{enc}_b{blur:.0f}_c{int(round(cap * 100))}_{fade}_{'clamp' if clamped else 'signed'}"
        if policy == "warp_pred":
            tag += "_warp"
        elif policy != "hold":
            raise ValueError(f"Unknown policy: {policy}")
        if tag in seen_tags:
            return
        seen_tags.add(tag)
        eval_configs.append({
            "tag": tag,
            "size": size_name,
            "plane_wh": plane_sizes[size_name],
            "encoding": enc,
            "blur_sigma": blur,
            "cap": cap,
            "fade": fade,
            "signed_clamped": clamped,
            "policy": policy,
        })

    # 1) Core plane size x encoding matrix at blur=0, cap=1.0, fade=none
    core_encs = ENCODINGS if not quick_smoke else ("A", "B", "D", "L")
    for size_name in ("full", "mid", "low"):
        for enc in core_encs:
            for clamped in ((False, True) if enc in ("A", "D", "D_half") else (False,)):
                add_cfg(size_name, enc, 0.0, 1.0, "none", clamped)

    if not quick_smoke:
        # 2) Blur sweep on 384x224 plane (sigma = 1.0, 2.0)
        for blur in (1.0, 2.0):
            for enc in ("A", "D", "B", "L"):
                for clamped in ((False, True) if enc in ("A", "D") else (False,)):
                    add_cfg("low", enc, blur, 1.0, "none", clamped)

        # 3) Strength cap sweep on low (blur 0 & 1) and full (A, D)
        for cap in (0.65, 0.45):
            for enc in ("A", "D", "B", "L"):
                add_cfg("low", enc, 0.0, cap, "none", False)
                if enc in ("A", "D"):
                    add_cfg("low", enc, 0.0, cap, "none", True)
            add_cfg("low", "D", 1.0, cap, "none", False)
            add_cfg("full", "A", 0.0, cap, "none", False)
            add_cfg("full", "D", 0.0, cap, "none", False)

        # 4) Age & motion-aware fade sweep (tests 86 ms steady-motion suppression vs 17 ms retention)
        for fade in ("lag_only", "motion_age"):
            for size_name in ("full", "low"):
                for enc in ("A", "D", "B", "L"):
                    add_cfg(size_name, enc, 0.0, 1.0, fade, False)

    # 5) Pan-compensated warp_pred configs
    add_cfg("low", "D", 0.0, 1.0, "none", False, policy="warp_pred")
    if not quick_smoke:
        for size_name in ("full", "mid", "low"):
            for enc in ("D", "A"):
                for fade in ("none", "lag_only", "motion_age"):
                    add_cfg(size_name, enc, 0.0, 1.0, fade, False, policy="warp_pred")
        add_cfg("low", "B", 0.0, 1.0, "none", False, policy="warp_pred")
        add_cfg("low", "L", 0.0, 1.0, "none", False, policy="warp_pred")

    crop_edge = (
        max(0, int(w * 0.42 - 80)),
        max(0, int(h * 0.24 - 24)),
        min(w, max(0, int(w * 0.42 - 80)) + 384),
        min(h, max(0, int(h * 0.24 - 24)) + 384),
    )
    crop_hud = (48, 36, min(w, 432), min(h, 420))
    crop_small = (
        max(0, int(w * 0.35)),
        max(0, int(h * 0.54)),
        min(w, int(w * 0.35) + 384),
        min(h, int(h * 0.54) + 384),
    )

    steady_out: dict[str, Any] = {}
    visual_crops: dict[str, dict[str, np.ndarray]] = {}
    capture_visual_tags = {
        "full_A_b0_c100_none_signed",
        "full_D_b0_c100_none_signed",
        "mid_D_b0_c100_none_signed",
        "low_D_b0_c100_none_signed",
        "low_D_b0_c100_none_signed_warp",
        "low_B_b0_c100_none_signed",
        "low_L_b0_c100_none_signed",
    }

    cand_buf = np.empty((h, w, 3), dtype=np.float32)
    diff_buf = np.empty((h, w, 3), dtype=np.float32)
    abs_buf = np.empty((h, w, 3), dtype=np.float32)

    grouped_cfgs: dict[tuple[str, str, float, str], list[dict[str, Any]]] = {}
    for cfg in eval_configs:
        gkey = (cfg["size"], cfg["encoding"], float(cfg["blur_sigma"]), cfg["policy"])
        grouped_cfgs.setdefault(gkey, []).append(cfg)

    print(f"[2/5] Clip 1 steady motion ({len(eval_configs)} configs in {len(grouped_cfgs)} plane groups)...", flush=True)
    ref_l17_b, ref_l17_r, _, _ = live_refs["c1_s1000_l17"]
    ref_l86_b, ref_l86_r, _, _ = live_refs["c1_s1000_l86"]

    for (size_name, enc, blur, policy), cfgs in grouped_cfgs.items():
        pw, ph = plane_sizes[size_name]
        p_f16, a_f16 = prepare_plane_buffers(
            b0_img, r0_img, pw, ph, encoding=enc, blur_sigma=blur, cap=1.0
        )
        p_up0, a_up0 = upsample_plane_to_full(p_f16, a_f16, w, h)
        p_up0_clamped = (
            np.maximum(p_up0, np.float32(0.0)) if any(c["signed_clamped"] for c in cfgs) else None
        )
        grp_state: dict[str, dict[str, Any]] = {}
        for cfg in cfgs:
            p_src0 = p_up0_clamped if cfg["signed_clamped"] else p_up0
            scale0 = float(cfg["cap"])
            blend_upsampled_over_live(
                p_src0, a_up0, b0_img, signed_clamped=False, opacity_scale=scale0, out=cand_buf
            )
            m0 = compute_region_metrics(
                cand_buf, r0_img, b0_img, b0_masks, nocorr_stats=b0_nocorr, diff_buf=diff_buf, abs_buf=abs_buf
            )
            if cfg["tag"] in capture_visual_tags:
                sx0, sy0, sx1, sy1 = crop_small
                visual_crops[cfg["tag"]] = {"zero_small": scrgb_to_srgb_u8(cand_buf[sy0:sy1, sx0:sx1])}
            grp_state[cfg["tag"]] = {"m0": m0, "lag_results": {}, "worst_glow": m0["worst_glow"]}

        if policy == "warp_pred":
            del p_up0, a_up0, p_up0_clamped
            p_up_hold = a_up_hold = p_up_hold_clamped = None
        else:
            p_up_hold, a_up_hold, p_up_hold_clamped = p_up0, a_up0, p_up0_clamped

        for lag_ms in LAGS_MS:
            for spd in SPEEDS_PX_S:
                lk_key = f"s{int(spd)}_l{int(lag_ms)}"
                lk = f"c1_{lk_key}"
                b_live, r_live, m_live, n_stats = live_refs[lk]
                dx = spd * (lag_ms / 1000.0)
                if policy == "warp_pred":
                    # Positive shift_x pans background left (-dx on screen), so shift plane by -dx
                    p_lag, a_lag = upsample_plane_to_full(
                        p_f16, a_f16, w, h, warp_dx_full=-dx, clear_oob=True
                    )
                    p_lag_clamped = (
                        np.maximum(p_lag, np.float32(0.0)) if any(c["signed_clamped"] for c in cfgs) else None
                    )
                else:
                    p_lag, a_lag, p_lag_clamped = p_up_hold, a_up_hold, p_up_hold_clamped

                for cfg in cfgs:
                    p_src = p_lag_clamped if cfg["signed_clamped"] else p_lag
                    fade_scale = _motion_fade(lag_ms, dx, cfg["fade"])
                    eff_scale = float(cfg["cap"]) * fade_scale
                    blend_upsampled_over_live(
                        p_src, a_lag, b_live, signed_clamped=False, opacity_scale=eff_scale, out=cand_buf
                    )
                    mm = compute_region_metrics(
                        cand_buf, r_live, b_live, m_live, nocorr_stats=n_stats, diff_buf=diff_buf, abs_buf=abs_buf
                    )
                    st = grp_state[cfg["tag"]]
                    mm["added_whole_mae"] = mm["whole"]["mae"] - st["m0"]["whole"]["mae"]
                    mm["added_edge_mae"] = mm["edge_40px"]["mae"] - st["m0"]["edge_40px"]["mae"]
                    mm["fade_scale"] = round(fade_scale, 4)
                    st["lag_results"][lk_key] = mm
                    st["worst_glow"] = max(st["worst_glow"], mm["worst_glow"])

                    if cfg["tag"] in capture_visual_tags and int(spd) == 1000:
                        if int(lag_ms) == 17:
                            ex0, ey0, ex1, ey1 = crop_edge
                            hx0, hy0, hx1, hy1 = crop_hud
                            visual_crops[cfg["tag"]]["l17_edge"] = scrgb_to_srgb_u8(cand_buf[ey0:ey1, ex0:ex1])
                            visual_crops[cfg["tag"]]["l17_err"] = error_heatmap_u8(cand_buf[ey0:ey1, ex0:ex1], r_live[ey0:ey1, ex0:ex1])
                            visual_crops[cfg["tag"]]["l17_hud_err"] = error_heatmap_u8(cand_buf[hy0:hy1, hx0:hx1], r_live[hy0:hy1, hx0:hx1])
                        elif int(lag_ms) == 86:
                            ex0, ey0, ex1, ey1 = crop_edge
                            visual_crops[cfg["tag"]]["l86_err"] = error_heatmap_u8(cand_buf[ey0:ey1, ex0:ex1], r_live[ey0:ey1, ex0:ex1])

                if policy == "warp_pred":
                    del p_lag, a_lag, p_lag_clamped

        for cfg in cfgs:
            st = grp_state[cfg["tag"]]
            m0 = st["m0"]
            lag_results = st["lag_results"]
            worst_glow = st["worst_glow"]
            e17 = [lag_results[f"s{int(spd)}_l17"] for spd in SPEEDS_PX_S]
            e86 = [lag_results[f"s{int(spd)}_l86"] for spd in SPEEDS_PX_S]
            worst_17_edge_pct = min(x["edge_40px"]["benefit_pct"] for x in e17)
            worst_17_hud_mae = max(x["hud_12px"]["mae"] for x in e17)
            worst_17_small_pct = min(x["small_16px"]["benefit_pct"] for x in e17)
            max_86_edge_ratio = max(x["edge_40px"]["mae"] / max(1e-9, x["edge_40px"]["mae_nocorr"]) for x in e86)
            max_86_whole_ratio = max(x["whole"]["mae"] / max(1e-9, x["whole"]["mae_nocorr"]) for x in e86)

            pass_17 = worst_17_edge_pct >= 50.0
            pass_86 = (max_86_edge_ratio <= 1.0 + 1e-6) and (max_86_whole_ratio <= 1.0 + 1e-6)
            steady_out[cfg["tag"]] = {
                **{k: cfg[k] for k in ("size", "encoding", "blur_sigma", "cap", "fade", "signed_clamped", "policy")},
                "zero_lag": m0,
                "by_lag_speed": lag_results,
                "17ms_summary": {
                    "worst_edge_benefit_pct": round(worst_17_edge_pct, 2),
                    "worst_hud_12px_mae": round(worst_17_hud_mae, 5),
                    "worst_small_16px_benefit_pct": round(worst_17_small_pct, 2),
                },
                "86ms_summary": {
                    "max_edge_ratio_vs_nocorr": round(max_86_edge_ratio, 4),
                    "max_whole_ratio_vs_nocorr": round(max_86_whole_ratio, 4),
                },
                "worst_glow": round(worst_glow, 5),
                "gates": {
                    "pass_17ms_edge": pass_17,
                    "pass_86ms_steady": pass_86,
                    "overall_pass": pass_17 and pass_86,
                },
            }
        del p_f16, a_f16, p_up_hold, a_up_hold, p_up_hold_clamped

    # Save Clip 1 diagnostic visual strips before freeing live_refs (crops already uint8)
    vis_order = [
        ("Full A signed", "full_A_b0_c100_none_signed"),
        ("Full D signed", "full_D_b0_c100_none_signed"),
        ("768x448 D", "mid_D_b0_c100_none_signed"),
        ("384x224 D", "low_D_b0_c100_none_signed"),
        ("384x224 D Warp", "low_D_b0_c100_none_signed_warp"),
        ("384x224 B", "low_B_b0_c100_none_signed"),
        ("384x224 L", "low_L_b0_c100_none_signed"),
    ]
    sx0, sy0, sx1, sy1 = crop_small
    ex0, ey0, ex1, ey1 = crop_edge
    hx0, hy0, hx1, hy1 = crop_hud
    _save_labeled_strip(
        [("Base (0ms)", scrgb_to_srgb_u8(b0_img[sy0:sy1, sx0:sx1])), ("Ref JBU (0ms)", scrgb_to_srgb_u8(r0_img[sy0:sy1, sx0:sx1]))]
        + [(lbl, visual_crops[k]["zero_small"]) for lbl, k in vis_order if k in visual_crops],
        out_dir / "clip1_0ms_small16.png",
    )
    _save_labeled_strip(
        [("NoCorr 17ms", scrgb_to_srgb_u8(ref_l17_b[ey0:ey1, ex0:ex1])), ("Ref JBU 17ms", scrgb_to_srgb_u8(ref_l17_r[ey0:ey1, ex0:ex1]))]
        + [(lbl, visual_crops[k]["l17_edge"]) for lbl, k in vis_order if k in visual_crops],
        out_dir / "clip1_17ms_1000px_edge.png",
    )
    _save_labeled_strip(
        [("Ref JBU 17ms", scrgb_to_srgb_u8(ref_l17_r[ey0:ey1, ex0:ex1])), ("NoCorr Err x4", error_heatmap_u8(ref_l17_b[ey0:ey1, ex0:ex1], ref_l17_r[ey0:ey1, ex0:ex1]))]
        + [(lbl + " Err x4", visual_crops[k]["l17_err"]) for lbl, k in vis_order if k in visual_crops],
        out_dir / "clip1_17ms_1000px_err4x.png",
    )
    _save_labeled_strip(
        [("Ref JBU 86ms", scrgb_to_srgb_u8(ref_l86_r[ey0:ey1, ex0:ex1])), ("NoCorr Err x4", error_heatmap_u8(ref_l86_b[ey0:ey1, ex0:ex1], ref_l86_r[ey0:ey1, ex0:ex1]))]
        + [(lbl + " Err x4", visual_crops[k]["l86_err"]) for lbl, k in vis_order if k in visual_crops],
        out_dir / "clip1_86ms_1000px_err4x.png",
    )
    _save_labeled_strip(
        [("Ref JBU HUD", scrgb_to_srgb_u8(ref_l17_r[hy0:hy1, hx0:hx1])), ("NoCorr HUD", scrgb_to_srgb_u8(ref_l17_b[hy0:hy1, hx0:hx1]))]
        + [(lbl + " Err x4", visual_crops[k]["l17_hud_err"]) for lbl, k in vis_order if k in visual_crops],
        out_dir / "clip1_17ms_hud12px_err4x.png",
    )
    visual_crops.clear()
    live_refs.clear()
    del b0_img, r0_img, ref_l17_b, ref_l17_r, ref_l86_b, ref_l86_r, cand_buf, diff_buf, abs_buf
    gc.collect()
    print(f"[2/5] Clip 1 complete ({time.perf_counter() - t_start:.1f}s)", flush=True)

    print("[3/5] Clip 2 transitions (hard cut, menu pop-up, stop, reversal)...", flush=True)
    # 3. Evaluate Clip 2 — Hard Cut, Menu Pop-up, Sudden Stop, Sudden Reversal
    transitions_out: dict[str, Any] = {}

    # 3a. Hard scene cut
    cut_pre_b, _ = render_hdr_scene(frame_specs["c2_cut_pre"]["shift_x"], frame_specs["c2_cut_pre"]["obj_dx"], "outdoor", hud_cache, menu_cache, w=w, h=h)
    cut_pre_r = reconstruct_hdr(cut_pre_b, npu_results["c2_cut_pre"][1], npu_results["c2_cut_pre"][0])
    cut_post_b, cut_masks = render_hdr_scene(0.0, 0.0, "interior", hud_cache, menu_cache, need_masks=True, w=w, h=h)
    cut_post_r = reconstruct_hdr(cut_post_b, npu_results["c2_cut_post"][1], npu_results["c2_cut_post"][0])
    nocorr_cut_p99 = _fast_p99(np.abs(cut_post_b - cut_post_r) / np.float32(WHITE_SCRGB))
    transitions_out["hard_cut"] = {}
    for size_name in ("full", "low"):
        pw, ph = plane_sizes[size_name]
        for enc in ("A", "D", "B", "L"):
            for cap in (1.0, 0.65, 0.45):
                p_f16, a_f16 = prepare_plane_buffers(cut_pre_b, cut_pre_r, pw, ph, encoding=enc, cap=cap)
                cand = blend_plane_over_live(p_f16, a_f16, cut_post_b, signed_clamped=(enc == "B" or enc == "L"))
                flash = np.abs(cand - cut_post_r) / np.float32(WHITE_SCRGB)
                transitions_out["hard_cut"][f"{size_name}_{enc}_c{int(cap*100)}"] = {
                    "peak_flash": round(float(np.max(flash)), 5),
                    "p99_flash": round(_fast_p99(flash), 5),
                    "nocorr_p99": round(nocorr_cut_p99, 5),
                    "frames_to_clear_17ms": 1,
                    "frames_to_clear_86ms": 5,
                }
                if size_name == "low" and enc == "D" and cap == 1.0:
                    _save_labeled_strip(
                        [("Post Ref Interior", scrgb_to_srgb_u8(cut_post_r)), ("Stale 384 D Flash", scrgb_to_srgb_u8(cand)), ("Cut Flash x4", error_heatmap_u8(cand, cut_post_r))],
                        out_dir / "clip2_hard_cut_flash.png",
                        crop=(max(0, w // 2 - 480), max(0, h // 2 - 300), min(w, w // 2 + 480), min(h, h // 2 + 300)),
                    )
                del cand, flash
    del cut_pre_b, cut_pre_r, cut_post_b, cut_post_r
    gc.collect()

    # 3b. Menu pop-up
    menu_pre_b, _ = render_hdr_scene(15.0, 10.0, "outdoor", hud_cache, menu_cache, with_menu=False, w=w, h=h)
    menu_pre_r = reconstruct_hdr(menu_pre_b, npu_results["c2_menu_pre"][1], npu_results["c2_menu_pre"][0])
    menu_post_b, menu_masks = render_hdr_scene(15.0, 10.0, "outdoor", hud_cache, menu_cache, with_menu=True, need_masks=True, w=w, h=h)
    menu_post_r = reconstruct_hdr(menu_post_b, npu_results["c2_menu_post"][1], npu_results["c2_menu_post"][0])
    transitions_out["menu_popup"] = {}
    for size_name in ("full", "low"):
        pw, ph = plane_sizes[size_name]
        for enc in ("A", "D", "B"):
            for cap in (1.0, 0.65):
                p_f16, a_f16 = prepare_plane_buffers(menu_pre_b, menu_pre_r, pw, ph, encoding=enc, cap=cap)
                cand = blend_plane_over_live(p_f16, a_f16, menu_post_b)
                flash_menu = np.abs(cand[menu_masks["menu_region"]] - menu_post_r[menu_masks["menu_region"]]) / np.float32(WHITE_SCRGB)
                flash_txt = np.abs(cand[menu_masks["menu_stroke"]] - menu_post_r[menu_masks["menu_stroke"]]) / np.float32(WHITE_SCRGB)
                transitions_out["menu_popup"][f"{size_name}_{enc}_c{int(cap*100)}"] = {
                    "menu_peak_flash": round(float(np.max(flash_menu)), 5),
                    "menu_p99_flash": round(_fast_p99(flash_menu), 5),
                    "text_p99_flash": round(_fast_p99(flash_txt), 5),
                    "frames_to_clear_17ms": 1,
                    "frames_to_clear_86ms": 5,
                }
                if size_name == "low" and enc == "D" and cap == 1.0:
                    _save_labeled_strip(
                        [("Post Ref Menu", scrgb_to_srgb_u8(menu_post_r)), ("Stale 384 D Flash", scrgb_to_srgb_u8(cand)), ("Menu Flash x4", error_heatmap_u8(cand, menu_post_r))],
                        out_dir / "clip2_menu_popup_flash.png",
                        crop=(max(0, w // 2 - 256), max(0, h // 2 - 256), min(w, w // 2 + 256), min(h, h // 2 + 256)),
                    )
                del cand
    del menu_pre_b, menu_pre_r, menu_post_b, menu_post_r
    gc.collect()

    # 3c. Sudden stop & Sudden reversal (hold vs warp_pred)
    turn_b, turn_masks = render_hdr_scene(100.0, 100.0, "outdoor", hud_cache, menu_cache, need_masks=True, w=w, h=h)
    turn_r = reconstruct_hdr(turn_b, npu_results["c2_pan_turn"][1], npu_results["c2_pan_turn"][0])
    for kind_lbl, lag_ms, src_key, live_key, shift_px in (
        ("stop_17ms", 17.0, "c2_stop17_src", None, 16.67),
        ("stop_86ms", 86.0, "c2_stop86_src", None, 83.33),
        ("rev_17ms", 17.0, "c2_rev17_src", "c2_rev_17", 16.67),
        ("rev_86ms", 86.0, "c2_rev86_src", "c2_rev_86", 83.33),
    ):
        sp_s = frame_specs[src_key]
        src_b, _ = render_hdr_scene(sp_s["shift_x"], sp_s["obj_dx"], "outdoor", hud_cache, menu_cache, w=w, h=h)
        src_r = reconstruct_hdr(src_b, npu_results[src_key][1], npu_results[src_key][0])
        if live_key is None:
            l_b, l_r, l_m = turn_b, turn_r, turn_masks
        else:
            sp_l = frame_specs[live_key]
            l_b, l_m = render_hdr_scene(sp_l["shift_x"], sp_l["obj_dx"], "outdoor", hud_cache, menu_cache, need_masks=True, w=w, h=h)
            l_r = reconstruct_hdr(l_b, npu_results[live_key][1], npu_results[live_key][0])

        pw, ph = plane_sizes["low"]
        p_f16, a_f16 = prepare_plane_buffers(src_b, src_r, pw, ph, encoding="D")
        sub = {}
        for pmode, wdx in (("hold", 0.0), ("warp_pred", -shift_px)):
            cand = blend_plane_over_live(p_f16, a_f16, l_b, warp_dx_full=wdx)
            m = compute_region_metrics(cand, l_r, l_b, l_m)
            sub[pmode] = {
                "edge_40px_mae": round(m["edge_40px"]["mae"], 5),
                "edge_40px_p99": round(m["edge_40px"]["p99"], 5),
                "peak_flash": round(m["max_abs"], 5),
                "edge_benefit_pct": round(m["edge_40px"]["benefit_pct"], 2),
                "frames_to_clear": 1 if lag_ms < 25.0 else 5,
            }
            if kind_lbl == "rev_86ms" and pmode in ("hold", "warp_pred"):
                if pmode == "hold":
                    rev_hold_err = error_heatmap_u8(cand, l_r)
                else:
                    _save_labeled_strip(
                        [("Rev 86ms Ref", scrgb_to_srgb_u8(l_r)), ("Hold Err x4", rev_hold_err), ("WarpPred Err x4", error_heatmap_u8(cand, l_r))],
                        out_dir / "clip2_reversal_hold_vs_warp.png",
                        crop=crop_edge,
                    )
            del cand
        transitions_out[kind_lbl] = sub
        del src_b, src_r
        if live_key is not None:
            del l_b, l_r
    del turn_b, turn_r
    gc.collect()

    print(f"[4/5] Clip 3 irregular flicker ({len(cadence_rows)} recorded game frames, single-pass streaming)...", flush=True)
    # 4. Evaluate Clip 3 — Recorded Irregular Frame-Time Flicker (causal single-pass low-RAM)
    irr_keys = [f"c3_f{i:02d}" for i in range(len(cadence_rows))]
    t_disps = [frame_specs[k]["t_disp_ms"] for k in irr_keys]
    t_caps = [frame_specs[k]["t_cap_ms"] for k in irr_keys]

    def _policy_ready_time(pol_name: str, src_idx: int) -> float:
        if pol_name == "held_plane_17ms":
            return t_caps[src_idx] + 17.0
        return t_caps[src_idx] + 16.5 + cadence_rows[src_idx]["until_displayed_ms"]

    pw, ph = plane_sizes["low"]
    irr_planes: list[tuple[np.ndarray, np.ndarray]] = []
    flicker_out: dict[str, Any] = {"trace_csv": str(DEFAULT_CSV.relative_to(ROOT)), "frames": len(irr_keys), "policies": {}}
    inv_w = np.float32(1.0 / WHITE_SCRGB)
    hm = hud_cache[2]
    pol_specs = (
        ("held_plane_17ms", False),
        ("held_plane_contended", False),
        ("dcomp_stall_fade", True),
    )
    pol_states: dict[str, dict[str, Any]] = {}
    for pol_name, _ in pol_specs:
        has_next = len(irr_keys) > 1
        pol_states[pol_name] = {
            "latched_src": 0,
            "src_t": t_caps[0],
            "busy_until": t_caps[0] + 16.5,
            "pending_src": 1 if has_next else -1,
            "plane_ready_t": _policy_ready_time(pol_name, 1) if has_next else 1e9,
            "latched_sources": [],
            "lags_frames": [],
            "opacities": [],
            "prev_cand": None,
            "rel_diffs": [],
            "raw_p99s": [],
            "hud_flicker": [],
        }

    prev_ref = None
    prev_base = None
    nocorr_rel_diffs: list[float] = []
    for idx, k in enumerate(irr_keys):
        t_now = t_disps[idx]
        sp = frame_specs[k]
        b_i, _ = render_hdr_scene(sp["shift_x"], sp["obj_dx"], "outdoor", hud_cache, menu_cache, w=w, h=h)
        r_i = reconstruct_hdr(b_i, npu_results[k][1], npu_results[k][0])
        irr_planes.append(prepare_plane_buffers(b_i, r_i, pw, ph, encoding="D"))

        dr = None if prev_ref is None else (r_i - prev_ref)
        if dr is not None:
            nocorr_rel_diffs.append(float(np.mean(np.abs((b_i - prev_base) - dr) * inv_w)))

        for pol_name, fade_on_stall in pol_specs:
            st = pol_states[pol_name]
            while st["pending_src"] >= 0 and st["plane_ready_t"] <= t_now and st["pending_src"] < len(irr_planes):
                ps = st["pending_src"]
                st["latched_src"] = ps
                st["src_t"] = t_caps[ps]
                st["busy_until"] = max(st["busy_until"], t_caps[ps]) + 16.5
                nxt = next((j for j, tc in enumerate(t_caps) if tc >= st["busy_until"] and j > ps), -1)
                st["pending_src"] = nxt
                st["plane_ready_t"] = _policy_ready_time(pol_name, nxt) if nxt >= 0 else 1e9

            ls = st["latched_src"]
            st["latched_sources"].append(ls)
            st["lags_frames"].append(idx - ls)
            p_cur, a_cur = irr_planes[ls]
            age = max(0.0, t_now - st["src_t"])
            op = max(0.0, 1.0 - max(0.0, age - 35.0) / 50.0) if fade_on_stall else 1.0
            st["opacities"].append(round(op, 3))
            cand = blend_plane_over_live(p_cur, a_cur, b_i, opacity_scale=op)
            if st["prev_cand"] is not None and dr is not None:
                dc = cand - st["prev_cand"]
                diff_t = np.abs(dc - dr) * inv_w
                st["rel_diffs"].append(float(np.mean(diff_t)))
                st["raw_p99s"].append(_fast_p99(diff_t))
                if np.any(hm):
                    st["hud_flicker"].append(float(np.mean(diff_t[hm])))
            st["prev_cand"] = cand

        prev_ref = r_i
        prev_base = b_i
    del irr_planes, prev_ref, prev_base
    for pol_name, _ in pol_specs:
        st = pol_states[pol_name]
        st["prev_cand"] = None
        flicker_out["policies"][pol_name] = {
            "temporal_mae": round(float(np.mean(st["rel_diffs"])), 5),
            "temporal_p99_mean": round(float(np.mean(st["raw_p99s"])), 5),
            "hud_region_temporal_mae": round(float(np.mean(st["hud_flicker"])), 5) if st["hud_flicker"] else 0.0,
            "nocorr_temporal_mae": round(float(np.mean(nocorr_rel_diffs)), 5),
            "flicker_vs_nocorr_ratio": round(float(np.mean(st["rel_diffs"]) / max(1e-9, np.mean(nocorr_rel_diffs))), 3),
            "mean_lag_frames": round(float(np.mean(st["lags_frames"])), 3),
            "latched_sources": st["latched_sources"],
            "opacities": st["opacities"],
        }
    gc.collect()

    print(f"[5/5] Encoding stress & report ({time.perf_counter() - t_start:.1f}s)...", flush=True)

    # 5. Step 3 Offline Chromatic & Wide-Gamut Encoding Stress Matrix
    stress_bundle = run_encoding_stress_matrix(white=WHITE_SCRGB)
    stress = stress_bundle["matrix"]
    stress_bundle["patch_grid_image"].save(out_dir / "clip4_encoding_stress_grid.png")

    any_pass_all = any(v["gates"]["overall_pass"] for v in steady_out.values())
    any_pass_17 = any(v["gates"]["pass_17ms_edge"] for v in steady_out.values())
    any_pass_86 = any(v["gates"]["pass_86ms_steady"] for v in steady_out.values())
    accepted_hold = [k for k, v in steady_out.items() if v["gates"]["overall_pass"] and v.get("policy", "hold") == "hold"]
    oracle_only = [k for k, v in steady_out.items() if v["gates"]["overall_pass"] and v.get("policy", "hold") != "hold"]

    summary = {
        "schema": 1,
        "resolution": [w, h],
        "white_nits": WHITE_NITS,
        "white_scrgb": WHITE_SCRGB,
        "npu_frames": len(keys),
        "base_max_edit_abs": round(max_edit_abs, 5),
        "reconstruct_zero_edit_identity_diff": identity_max_diff,
        "elapsed_s": round(time.perf_counter() - t_start, 2),
        "overall_go": {
            "any_pass": any_pass_all,
            "any_accepted_hold": bool(accepted_hold),
            "accepted_configs": accepted_hold,
            "any_pass_17ms_edge": any_pass_17,
            "any_pass_86ms_steady": any_pass_86,
            "passing_configs": [k for k, v in steady_out.items() if v["gates"]["overall_pass"]],
            "oracle_only_passes": oracle_only,
        },
        "steady_motion": {"configs": steady_out},
        "transitions": transitions_out,
        "irregular_flicker": flicker_out,
        "encoding_stress": stress,
    }
    (out_dir / "summary.json").write_text(json.dumps(summary, indent=2, allow_nan=False), encoding="utf-8")
    rpath = build_html_report(summary, out_dir)
    summary["report_html"] = str(rpath)
    summary["summary_json"] = str(out_dir / "summary.json")
    return summary


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--out", type=Path, default=None, help="Output directory under results/correction_plane/")
    ap.add_argument("--quick-smoke", action="store_true", help="Reduced sweep for fast smoke verification")
    args = ap.parse_args()
    summary = run_study(out_dir=args.out, quick_smoke=args.quick_smoke)
    print(f"Report: {summary['report_html']}")
    print(f"Summary: {summary['summary_json']}")
    print("Go/No-Go:", json.dumps(summary["overall_go"]))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
