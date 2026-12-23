"""Step 2 offline study: fractional box area-averaged proxy() vs 4-tap point-sampled proxy().

Measures post-alignment temporal flicker across slow sub-pixel pans with fine texture
on real Hexagon V81 Preset B (2x_320_384) inferences, plus model output drift and
visual side-by-side shimmer strips.
"""
from __future__ import annotations

import argparse
import gc
import json
import math
from pathlib import Path
import time
from typing import Any, Callable

import numpy as np

from scripts import correction_plane_study as cps
from scripts.run_universal_overlay import ROOT

HOME = ROOT / "results" / "proxy_area"


def _box_projection_1d(dst_n: int, src_n: int) -> np.ndarray:
    """Exact 1D fractional box-averaging weight matrix (dst_n, src_n) for [0, src_n) -> dst_n bins."""
    mat = np.zeros((dst_n, src_n), dtype=np.float32)
    scale = float(src_n) / float(dst_n)
    for j in range(dst_n):
        a = j * scale
        b = (j + 1) * scale
        i0 = max(0, int(math.floor(a)))
        i1 = min(src_n - 1, int(math.floor(b - 1e-12)))
        for i in range(i0, i1 + 1):
            ov = min(b, float(i + 1)) - max(a, float(i))
            if ov > 0.0:
                mat[j, i] = np.float32(ov)
    row_sums = mat.sum(axis=1, keepdims=True)
    mat /= np.maximum(row_sums, np.float32(1e-12))
    return mat


def downsample_proxy_area_hdr(
    src_f32: np.ndarray,
    grid_w: int,
    grid_h: int,
    white: float = cps.WHITE_SCRGB,
    proj_cache: dict[tuple[int, int, int, int], tuple[np.ndarray, np.ndarray]] | None = None,
) -> np.ndarray:
    """True fractional-box area average over each active-rect proxy cell -> percept_hdr()."""
    src_h, src_w, _ = src_f32.shape
    fit_w, fit_h, off_x, off_y = cps.aspect_fit(src_w, src_h, grid_w, grid_h)
    ckey = (src_w, src_h, fit_w, fit_h)
    if proj_cache is not None and ckey in proj_cache:
        wx, wy = proj_cache[ckey]
    else:
        wx = _box_projection_1d(fit_w, src_w)
        wy = _box_projection_1d(fit_h, src_h)
        if proj_cache is not None:
            proj_cache[ckey] = (wx, wy)

    rgb = np.asarray(src_f32[..., :3], dtype=np.float32)
    # Separable linear-domain area integral: (fit_h, src_h) @ (src_h, src_w*3) then (fit_w, src_w) per row
    y_avg = (wy @ rgb.reshape(src_h, src_w * 3)).reshape(fit_h, src_w, 3)
    active = np.matmul(wx[None, :, :], y_avg)  # (fit_h, fit_w, 3)

    px = np.clip(np.arange(grid_w, dtype=np.int32) - off_x, 0, fit_w - 1)
    py = np.clip(np.arange(grid_h, dtype=np.int32) - off_y, 0, fit_h - 1)
    avg = active[py[:, None], px[None, :], :]
    return cps.percept_hdr(avg, white=white).astype(np.float32)


def _bilinear_sample_shift(img: np.ndarray, dx: float, dy: float) -> np.ndarray:
    """Sample img at (x + dx, y + dy) for all interior coordinates."""
    h, w, c = img.shape
    xs = np.arange(w, dtype=np.float32) + np.float32(dx)
    ys = np.arange(h, dtype=np.float32) + np.float32(dy)
    xc = np.clip(xs, np.float32(0.0), np.float32(w - 1))
    yc = np.clip(ys, np.float32(0.0), np.float32(h - 1))
    x0 = np.floor(xc).astype(np.int32)
    x1 = np.minimum(w - 1, x0 + 1)
    y0 = np.floor(yc).astype(np.int32)
    y1 = np.minimum(h - 1, y0 + 1)
    wx = (xc - x0)[None, :, None].astype(np.float32)
    wy = (yc - y0)[:, None, None].astype(np.float32)
    top = img[y0[:, None], x0[None, :], :] * (np.float32(1.0) - wx) + img[y0[:, None], x1[None, :], :] * wx
    bot = img[y1[:, None], x0[None, :], :] * (np.float32(1.0) - wx) + img[y1[:, None], x1[None, :], :] * wx
    return top * (np.float32(1.0) - wy) + bot * wy


def render_fine_pan_frame(
    t_idx: int,
    vx: float,
    vy: float,
    kind: str,
    hud_cache: tuple[np.ndarray, np.ndarray, np.ndarray],
    w: int = cps.W_FULL,
    h: int = cps.H_FULL,
) -> np.ndarray:
    """Generate HDR linear scRGB frames with dense 1-3 px textures under slow sub-pixel pans."""
    sx = float(t_idx) * vx
    sy = float(t_idx) * vy

    if kind == "outdoor_fine_pan":
        base, _ = cps.render_hdr_scene(sx, sx * 1.15, "outdoor", hud_cache, None, with_menu=False, need_masks=False, w=w, h=h)
        # Add fine 2-px cobblestone micro-grooves + iron railing pickets on lower-middle strip
        x = np.arange(w, dtype=np.float32)[None, :]
        y = np.arange(h, dtype=np.float32)[:, None]
        u = x + np.float32(sx)
        v = y + np.float32(sy)
        band = (y >= np.float32(h * 0.48)) & (y < np.float32(h * 0.86))
        cobble = ((np.mod(u, np.float32(4.5)) < np.float32(1.5)) | (np.mod(v, np.float32(4.5)) < np.float32(1.4))) & band
        glint = (np.mod(u + v * np.float32(0.5), np.float32(9.0)) < np.float32(1.6)) & (y >= np.float32(h * 0.62)) & (y < np.float32(h * 0.72))
        out = base.copy()
        out[..., :3] = np.where(cobble[..., None], out[..., :3] * np.float32(0.32), out[..., :3])
        out[..., 0] = np.where(glint, np.float32(2.6), out[..., 0])
        out[..., 1] = np.where(glint, np.float32(2.2), out[..., 1])
        out[..., 2] = np.where(glint, np.float32(1.4), out[..., 2])
        # Re-composite crisp static HUD so HUD remains stationary
        hud_rgb, hud_alpha, _ = hud_cache
        ha = hud_alpha[..., None]
        out = hud_rgb * ha + out * (np.float32(1.0) - ha)
        return out.astype(np.float16).astype(np.float32)

    # fine_texture_subpx: high-frequency 1-3 px architectural brickwork, wire grating, micro-glints
    x = np.arange(w, dtype=np.float32)[None, :]
    y = np.arange(h, dtype=np.float32)[:, None]
    u = x + np.float32(sx)
    v = y + np.float32(sy)

    # Brick lattice (fine 1.8 px mortar lines at half-row stagger)
    row_id = np.floor(v / np.float32(9.0))
    u_stagger = u + np.mod(row_id, np.float32(2.0)) * np.float32(11.0)
    mortar = (np.mod(v, np.float32(9.0)) < np.float32(1.8)) | (np.mod(u_stagger, np.float32(22.0)) < np.float32(1.8))
    warm_zone = np.float32(0.5) + np.float32(0.5) * np.tanh(np.sin(u * np.float32(0.008) + v * np.float32(0.004)) * np.float32(3.5))

    brick_r = np.float32(0.18) + np.float32(0.85) * warm_zone + np.float32(0.12) * np.sin(u * np.float32(0.27))
    brick_g = np.float32(0.15) + np.float32(0.52) * warm_zone + np.float32(0.09) * np.cos(v * np.float32(0.23))
    brick_b = np.float32(0.20) + np.float32(0.24) * warm_zone

    frame = np.empty((h, w, 3), dtype=np.float32)
    frame[..., 0] = np.where(mortar, np.float32(0.03), brick_r)
    frame[..., 1] = np.where(mortar, np.float32(0.032), brick_g)
    frame[..., 2] = np.where(mortar, np.float32(0.045), brick_b)

    # Thin diagonal tension cables (1.5 px) across upper third
    wire_d = np.abs(np.mod(v + u * np.float32(0.38), np.float32(38.0)) - np.float32(19.0))
    wire = (wire_d < np.float32(0.85)) & (y < np.float32(h * 0.45))
    frame[..., :3] = np.where(wire[..., None], np.float32(0.015), frame[..., :3])

    # Fine vertical iron balustrade pickets (period 5.5 px, width 1.6 px) on right half
    picket = (np.mod(u, np.float32(5.5)) < np.float32(1.6)) & (x > np.float32(w * 0.52)) & (y > np.float32(h * 0.30))
    frame[..., 0] = np.where(picket, np.float32(0.04), frame[..., 0])
    frame[..., 1] = np.where(picket, np.float32(0.045), frame[..., 1])
    frame[..., 2] = np.where(picket, np.float32(0.055), frame[..., 2])

    # HDR specular micro-highlights (1.7 px)
    spec = (np.mod(u * np.float32(0.73) + v * np.float32(0.41), np.float32(17.0)) < np.float32(1.7)) & (np.mod(u, np.float32(13.0)) < np.float32(1.7))
    frame[..., 0] = np.where(spec, np.float32(3.8), frame[..., 0])
    frame[..., 1] = np.where(spec, np.float32(3.4), frame[..., 1])
    frame[..., 2] = np.where(spec, np.float32(2.4), frame[..., 2])

    hud_rgb, hud_alpha, _ = hud_cache
    if np.any(hud_alpha > 0):
        ha = hud_alpha[..., None]
        frame = hud_rgb * ha + frame * (np.float32(1.0) - ha)
    return frame.astype(np.float16).astype(np.float32)


def post_align_flicker_pair(
    prev_arr: np.ndarray,
    cur_arr: np.ndarray,
    dx: float,
    dy: float,
    margin_x: int,
    margin_y: int,
    norm_scale: float = 1.0,
) -> tuple[float, float, np.ndarray]:
    """Compute post-alignment temporal diff |cur - warp(prev, dx, dy)| over interior ROI."""
    warped = _bilinear_sample_shift(prev_arr, dx, dy)
    h, w, _ = cur_arr.shape
    y0, y1 = margin_y, max(margin_y + 1, h - margin_y)
    x0, x1 = margin_x, max(margin_x + 1, w - margin_x)
    diff = np.abs(cur_arr[y0:y1, x0:x1, :3] - warped[y0:y1, x0:x1, :3]) / np.float32(norm_scale)
    mae = float(np.mean(diff))
    p99 = cps._fast_p99(diff)
    return mae, p99, diff


def run_study(
    out_dir: Path | None = None,
    infer_hook: Callable[[list[str], dict[str, np.ndarray], dict[str, np.ndarray], int, int, Path], dict[str, tuple[np.ndarray, np.ndarray]]] | None = None,
    resolution: tuple[int, int] = (cps.W_FULL, cps.H_FULL),
    quick_smoke: bool = False,
) -> dict[str, Any]:
    t0 = time.perf_counter()
    w, h = resolution
    if out_dir is None:
        out_dir = HOME / str(time.time_ns())
    out_dir.mkdir(parents=True, exist_ok=True)

    hud_cache = cps._build_hud_template(w, h)
    n_frames = 6 if quick_smoke else 16
    seq_specs = [
        ("fine_texture_subpx", 0.75, 0.35),
        ("outdoor_fine_pan", 1.50, 0.00),
    ]

    proj_cache: dict[tuple[int, int, int, int], tuple[np.ndarray, np.ndarray]] = {}
    keys_4tap: list[str] = []
    keys_area: list[str] = []
    proxies_320: dict[str, np.ndarray] = {}
    proxies_384: dict[str, np.ndarray] = {}

    print(f"[1/3] Generating fine-texture sub-pixel pan proxies ({len(seq_specs) * n_frames * 2} grid pairs)...", flush=True)
    for kind, vx, vy in seq_specs:
        for t in range(n_frames):
            img = render_fine_pan_frame(t, vx, vy, kind, hud_cache, w=w, h=h)
            k4 = f"{kind}_{t:02d}_4tap"
            ka = f"{kind}_{t:02d}_area"
            keys_4tap.append(k4)
            keys_area.append(ka)
            proxies_320[k4] = cps.downsample_proxy_hdr(img, 320, 192, white=cps.WHITE_SCRGB)
            proxies_384[k4] = cps.downsample_proxy_hdr(img, 384, 224, white=cps.WHITE_SCRGB)
            proxies_320[ka] = downsample_proxy_area_hdr(img, 320, 192, white=cps.WHITE_SCRGB, proj_cache=proj_cache)
            proxies_384[ka] = downsample_proxy_area_hdr(img, 384, 224, white=cps.WHITE_SCRGB, proj_cache=proj_cache)
            del img
    gc.collect()

    all_keys = keys_4tap + keys_area
    runner = infer_hook or cps.PresetBHexagonRunner().infer_batch
    npu_results = runner(all_keys, proxies_320, proxies_384, w, h, out_dir / "npu_logs")
    print(f"[1/3] NPU complete ({time.perf_counter() - t0:.1f}s)", flush=True)

    fit320_w, fit320_h, _, _ = cps.aspect_fit(w, h, 320, 192)
    fit384_w, fit384_h, _, _ = cps.aspect_fit(w, h, 384, 224)
    crop_box = (
        max(0, min(w - 384, int(w * 0.50))),
        max(0, min(h - 384, int(h * 0.42))),
        min(w, max(0, min(w - 384, int(w * 0.50))) + 384),
        min(h, max(0, min(h - 384, int(h * 0.42))) + 384),
    )

    print("[2/3] Measuring post-alignment proxy/edit/output flicker & drift...", flush=True)
    seq_summaries: dict[str, Any] = {}
    for kind, vx, vy in seq_specs:
        vx_320, vy_320 = vx * (fit320_w / float(w)), vy * (fit320_h / float(h))
        vx_384, vy_384 = vx * (fit384_w / float(w)), vy * (fit384_h / float(h))

        metrics_by_arm: dict[str, dict[str, list[float]]] = {
            "4tap": {"p320": [], "p320_p99": [], "p384": [], "p384_p99": [], "edit": [], "edit_p99": [], "out0": [], "out0_p99": [], "out1": [], "out1_p99": []},
            "area": {"p320": [], "p320_p99": [], "p384": [], "p384_p99": [], "edit": [], "edit_p99": [], "out0": [], "out0_p99": [], "out1": [], "out1_p99": []},
        }
        edit_diffs: list[np.ndarray] = []
        edit_abs_4tap: list[float] = []
        edit_abs_area: list[float] = []
        out_sq_errs: list[float] = []

        prev_out0: dict[str, np.ndarray | None] = {"4tap": None, "area": None}
        prev_out1: dict[str, np.ndarray | None] = {"4tap": None, "area": None}
        vis_last: dict[str, Any] = {}

        for t in range(n_frames):
            img_t = render_fine_pan_frame(t, vx, vy, kind, hud_cache, w=w, h=h)
            k4 = f"{kind}_{t:02d}_4tap"
            ka = f"{kind}_{t:02d}_area"
            km1_4 = f"{kind}_{t - 1:02d}_4tap"
            km1_a = f"{kind}_{t - 1:02d}_area"

            g4, e4 = npu_results[k4]
            ga, ea = npu_results[ka]
            edit_diffs.append(np.abs(ea - e4))
            edit_abs_4tap.append(float(np.mean(np.abs(e4))))
            edit_abs_area.append(float(np.mean(np.abs(ea))))

            # Age 0 full-res outputs
            o0_4 = cps.reconstruct_hdr(img_t, e4, g4, white=cps.WHITE_SCRGB)
            o0_a = cps.reconstruct_hdr(img_t, ea, ga, white=cps.WHITE_SCRGB)
            out_sq_errs.append(float(np.mean(((o0_a - o0_4) / np.float32(cps.WHITE_SCRGB)) ** 2)))

            # Age 1 outputs (t-1 edit + guide warped forward by 1 frame step over t)
            if t >= 1:
                g4_p, e4_p = npu_results[km1_4]
                ga_p, ea_p = npu_results[km1_a]
                e4_w = _bilinear_sample_shift(e4_p, vx_384, vy_384)
                g4_w = _bilinear_sample_shift(g4_p, vx_384, vy_384)
                ea_w = _bilinear_sample_shift(ea_p, vx_384, vy_384)
                ga_w = _bilinear_sample_shift(ga_p, vx_384, vy_384)
                o1_4 = cps.reconstruct_hdr(img_t, e4_w, g4_w, white=cps.WHITE_SCRGB)
                o1_a = cps.reconstruct_hdr(img_t, ea_w, ga_w, white=cps.WHITE_SCRGB)
            else:
                o1_4 = o0_4
                o1_a = o0_a

            mx_g = min(20, max(4, 384 // 16))
            my_g = min(16, max(4, 224 // 14))
            mx_f = min(24, max(4, w // 12))
            my_f = min(24, max(4, h // 12))

            if t >= 1:
                for arm_lbl, km1, kt, o0_cur, o1_cur in (
                    ("4tap", km1_4, k4, o0_4, o1_4),
                    ("area", km1_a, ka, o0_a, o1_a),
                ):
                    m, p99, _ = post_align_flicker_pair(proxies_320[km1], proxies_320[kt], vx_320, vy_320, mx_g, my_g, 1.0)
                    metrics_by_arm[arm_lbl]["p320"].append(m)
                    metrics_by_arm[arm_lbl]["p320_p99"].append(p99)

                    m, p99, _ = post_align_flicker_pair(proxies_384[km1], proxies_384[kt], vx_384, vy_384, mx_g, my_g, 1.0)
                    metrics_by_arm[arm_lbl]["p384"].append(m)
                    metrics_by_arm[arm_lbl]["p384_p99"].append(p99)

                    m, p99, _ = post_align_flicker_pair(npu_results[km1][1], npu_results[kt][1], vx_384, vy_384, mx_g, my_g, 1.0)
                    metrics_by_arm[arm_lbl]["edit"].append(m)
                    metrics_by_arm[arm_lbl]["edit_p99"].append(p99)

                    assert prev_out0[arm_lbl] is not None
                    m, p99, _ = post_align_flicker_pair(prev_out0[arm_lbl], o0_cur, vx, vy, mx_f, my_f, cps.WHITE_SCRGB)
                    metrics_by_arm[arm_lbl]["out0"].append(m)
                    metrics_by_arm[arm_lbl]["out0_p99"].append(p99)

                    if t >= 2 and prev_out1[arm_lbl] is not None:
                        m1, p99_1, _ = post_align_flicker_pair(prev_out1[arm_lbl], o1_cur, vx, vy, mx_f, my_f, cps.WHITE_SCRGB)
                        metrics_by_arm[arm_lbl]["out1"].append(m1)
                        metrics_by_arm[arm_lbl]["out1_p99"].append(p99_1)

            if t == n_frames - 1 and prev_out0["4tap"] is not None and prev_out0["area"] is not None:
                x0, y0, x1, y1 = crop_box
                w4 = _bilinear_sample_shift(prev_out0["4tap"], vx, vy)
                wa = _bilinear_sample_shift(prev_out0["area"], vx, vy)
                vis_last = {
                    "base": cps.scrgb_to_srgb_u8(img_t[y0:y1, x0:x1]),
                    "out4": cps.scrgb_to_srgb_u8(o0_4[y0:y1, x0:x1]),
                    "outA": cps.scrgb_to_srgb_u8(o0_a[y0:y1, x0:x1]),
                    "shim4": cps.error_heatmap_u8(o0_4[y0:y1, x0:x1], w4[y0:y1, x0:x1], amplify=8.0),
                    "shimA": cps.error_heatmap_u8(o0_a[y0:y1, x0:x1], wa[y0:y1, x0:x1], amplify=8.0),
                    "diff8": cps.error_heatmap_u8(o0_a[y0:y1, x0:x1], o0_4[y0:y1, x0:x1], amplify=8.0),
                }

            prev_out0["4tap"] = o0_4
            prev_out0["area"] = o0_a
            prev_out1["4tap"] = o1_4
            prev_out1["area"] = o1_a
            del img_t

        if vis_last:
            cps._save_labeled_strip(
                [
                    ("Base HDR", vis_last["base"]),
                    ("4-tap Out", vis_last["out4"]),
                    ("Area Out", vis_last["outA"]),
                    ("4-tap Shimmer x8", vis_last["shim4"]),
                    ("Area Shimmer x8", vis_last["shimA"]),
                    ("Model Diff x8", vis_last["diff8"]),
                ],
                out_dir / f"{kind}_strip.png",
            )

        def _red_pct(k: str) -> float:
            b = float(np.mean(metrics_by_arm["4tap"][k]))
            a = float(np.mean(metrics_by_arm["area"][k]))
            return round(100.0 * (b - a) / max(1e-9, b), 2)

        ed_all = np.concatenate([d.ravel() for d in edit_diffs])
        mse_out = float(np.mean(out_sq_errs))
        psnr = 99.0 if mse_out <= 1e-12 else 10.0 * math.log10(1.0 / mse_out)
        ratio_mag = float(np.mean(edit_abs_area)) / max(1e-9, float(np.mean(edit_abs_4tap)))

        seq_summaries[kind] = {
            "pan_px_per_frame": [vx, vy],
            "frames": n_frames,
            "4tap": {k: round(float(np.mean(v)), 6) for k, v in metrics_by_arm["4tap"].items()},
            "area": {k: round(float(np.mean(v)), 6) for k, v in metrics_by_arm["area"].items()},
            "flicker_reduction_pct": {
                "proxy_320": _red_pct("p320"),
                "proxy_384": _red_pct("p384"),
                "edit_384": _red_pct("edit"),
                "output_age0": _red_pct("out0"),
                "output_age1": _red_pct("out1"),
            },
            "model_drift": {
                "edit_mean_abs_diff": round(float(np.mean(ed_all)), 5),
                "edit_p99_abs_diff": round(cps._fast_p99(ed_all), 5),
                "edit_max_abs_diff": round(float(np.max(ed_all)), 5),
                "edit_magnitude_ratio_area_over_4tap": round(ratio_mag, 4),
                "output_psnr_db": round(psnr, 2),
            },
        }
        del edit_diffs, prev_out0, prev_out1
        gc.collect()

    print(f"[3/3] Evaluating Go Gate & building report ({time.perf_counter() - t0:.1f}s)...", flush=True)
    min_edit_red = min(sv["flicker_reduction_pct"]["edit_384"] for sv in seq_summaries.values())
    min_out0_red = min(sv["flicker_reduction_pct"]["output_age0"] for sv in seq_summaries.values())
    min_psnr = min(sv["model_drift"]["output_psnr_db"] for sv in seq_summaries.values())
    min_mag = min(sv["model_drift"]["edit_magnitude_ratio_area_over_4tap"] for sv in seq_summaries.values())
    max_mag = max(sv["model_drift"]["edit_magnitude_ratio_area_over_4tap"] for sv in seq_summaries.values())
    go_pass = (min_edit_red >= 10.0) and (min_out0_red >= 10.0) and (0.85 <= min_mag) and (max_mag <= 1.15) and (min_psnr >= 35.0)

    summary = {
        "schema": 1,
        "resolution": [w, h],
        "white_nits": cps.WHITE_NITS,
        "white_scrgb": cps.WHITE_SCRGB,
        "elapsed_s": round(time.perf_counter() - t0, 2),
        "go_gate": {
            "pass": go_pass,
            "min_edit_flicker_reduction_pct": round(min_edit_red, 2),
            "min_output_age0_flicker_reduction_pct": round(min_out0_red, 2),
            "min_output_psnr_db": round(min_psnr, 2),
            "edit_magnitude_ratio_range": [round(min_mag, 4), round(max_mag, 4)],
        },
        "sequences": seq_summaries,
    }
    (out_dir / "summary.json").write_text(json.dumps(summary, indent=2, allow_nan=False), encoding="utf-8")

    rows = []
    for k, sv in seq_summaries.items():
        red = sv["flicker_reduction_pct"]
        dr = sv["model_drift"]
        rows.append(
            f"<tr><td><code>{k}</code></td><td>{red['proxy_320']:.1f}%</td><td>{red['proxy_384']:.1f}%</td>"
            f"<td><b>{red['edit_384']:.1f}%</b></td><td><b>{red['output_age0']:.1f}%</b></td><td>{red['output_age1']:.1f}%</td>"
            f"<td>{dr['edit_mean_abs_diff']:.4f}</td><td>{dr['edit_magnitude_ratio_area_over_4tap']:.3f}x</td>"
            f"<td>{dr['output_psnr_db']:.2f} dB</td></tr>"
        )
    imgs = [f"<div><h4>{p.name}</h4><img src='{p.name}' style='max-width:100%;border:1px solid #333'/></div>" for p in sorted(out_dir.glob("*.png"))]
    html = f"""<!DOCTYPE html>
<html><head><meta charset="utf-8"><title>HexEn Step 2 Proxy Area Study</title>
<style>
body{{font-family:Segoe UI,sans-serif;background:#11141a;color:#e6edf3;margin:24px;line-height:1.45}}
table{{border-collapse:collapse;width:100%;margin:16px 0;font-size:13px}}
th,td{{border:1px solid #2d333b;padding:6px 8px;text-align:right}}
th:first-child,td:first-child{{text-align:left}}
th{{background:#1c2129}}
code{{background:#1f242c;padding:2px 5px;border-radius:4px}}
.box{{background:#161b22;border:1px solid #30363d;border-radius:8px;padding:16px;margin:16px 0}}
</style></head><body>
<h1>HexEn Step 2 · Fractional Box Area Proxy vs 4-Tap Proxy</h1>
<div class="box">
<b>Go Gate (&ge;10% flicker reduction, preserved strength &amp; quality):</b>
<b style="color:{'#3fb950' if go_pass else '#f85149'}">{'PASS' if go_pass else 'FAIL'}</b> &middot;
<b>Min Edit Reduction:</b> {min_edit_red:.1f}% &middot;
<b>Min Out Age-0 Reduction:</b> {min_out0_red:.1f}%
</div>
<table>
<tr><th>Sequence</th><th>Proxy 320 Red %</th><th>Proxy 384 Red %</th><th>Edit 384 Red %</th><th>Out Age-0 Red %</th><th>Out Age-1 Red %</th><th>Edit Mean Drift</th><th>Edit Mag Ratio</th><th>Out PSNR</th></tr>
{''.join(rows)}
</table>
{''.join(imgs)}
</body></html>"""
    rpath = out_dir / "report.html"
    rpath.write_text(html, encoding="utf-8")
    summary["report_html"] = str(rpath)
    summary["summary_json"] = str(out_dir / "summary.json")
    return summary


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--out", type=Path, default=None)
    ap.add_argument("--quick-smoke", action="store_true")
    args = ap.parse_args()
    s = run_study(out_dir=args.out, quick_smoke=args.quick_smoke)
    print(f"Report: {s['report_html']}")
    print(f"Summary: {s['summary_json']}")
    print("Go/No-Go:", json.dumps(s["go_gate"]))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
