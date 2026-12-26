"""Offline Brightness-Band Effect Audit (Step 1, Step 4 Surface Lock, & Step 5 Before/After).

Measures average brightening (max(out - in, 0)) and darkening (max(in - out, 0)) across
8 brightness bands [0..31, 32..63, ..., 224..255] after each pipeline stage using the real
Hexagon V81 network (default Preset B 1x_640, Boost 1.35, Strength 100%):
  - raw_net_1x:   White point Off, Surface lock Off, HUD Guard Off, Boost 1.00 (pure network output)
  - raw_net:      White point Off, Surface lock Off, HUD Guard Off, Boost 1.35 (default boost, no filters)
  - wp_auto:      + White point Auto (default)
  - surf_lock:    + Surface lock Balanced (default)
  - hud_guard:    + HUD Guard On (full default stack)
  - sl_isolated:  White point Off + Surface lock Balanced (still & slow pan, isolates Surface Lock)
  - hg_isolated:  White point Off + HUD Guard On (isolates HUD Guard even if HiWp zeroed brightening)

Scenes use saved 2880x1800 Returnal game captures where available, plus clearly labeled
derived daylight-sky, bright-wall/snow, bright-window, and synthetic linear scRGB HDR variants
(explicitly reporting which real-game scenes were absent on disk).
"""
from __future__ import annotations

import argparse
import json
from pathlib import Path
import subprocess
import sys
import tempfile

import numpy as np
from PIL import Image

ROOT = Path(__file__).resolve().parent.parent
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from nrprobe.dependency_check import resolve_runtime_sdk, sdk_htp_environment

W, H = 2880, 1800
BAND_EDGES = [0, 32, 64, 96, 128, 160, 192, 224, 256]
BAND_NAMES = [f"{BAND_EDGES[i]:3d}-{BAND_EDGES[i+1]-1:3d}" for i in range(8)]


def _load_bgra(path: Path) -> np.ndarray:
    return np.frombuffer(path.read_bytes(), dtype=np.uint8).reshape(H, W, 4)


def _save_bgra(path: Path, arr: np.ndarray) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(np.ascontiguousarray(arr, dtype=np.uint8).tobytes())


def _load_png_bgra(path: Path) -> np.ndarray:
    im = Image.open(path).convert("RGB")
    if im.size != (W, H):
        im = im.resize((W, H), Image.Resampling.BILINEAR)
    rgb = np.asarray(im, dtype=np.uint8)
    bgra = np.empty((H, W, 4), dtype=np.uint8)
    bgra[..., 0] = rgb[..., 2]
    bgra[..., 1] = rgb[..., 1]
    bgra[..., 2] = rgb[..., 0]
    bgra[..., 3] = 255
    return bgra


def _subpixel_shift_bgra(img: np.ndarray, dx: float, dy: float) -> np.ndarray:
    ys = np.clip(np.arange(H, dtype=np.float32) - dy, 0.0, H - 1.001)
    xs = np.clip(np.arange(W, dtype=np.float32) - dx, 0.0, W - 1.001)
    y0 = np.floor(ys).astype(np.int32)
    x0 = np.floor(xs).astype(np.int32)
    y1 = np.minimum(y0 + 1, H - 1)
    x1 = np.minimum(x0 + 1, W - 1)
    fy = (ys - y0)[:, None, None]
    fx = (xs - x0)[None, :, None]
    f = img[..., :3].astype(np.float32)
    top = f[y0][:, x0] * (1.0 - fx) + f[y0][:, x1] * fx
    bot = f[y1][:, x0] * (1.0 - fx) + f[y1][:, x1] * fx
    out = np.empty_like(img)
    out[..., :3] = np.clip(np.rint(top * (1.0 - fy) + bot * fy), 0, 255).astype(np.uint8)
    out[..., 3] = 255
    return out


def _percept_hdr(x_norm: np.ndarray) -> np.ndarray:
    """Exact match to hdr_pipeline::percept / vk_apex_reconstruct.frag perceptF32."""
    x = np.maximum(x_norm, 0.0).astype(np.float32)
    t = np.minimum(x, 1.0 - 0.0625 / np.maximum(x - 0.5, 0.25))
    return np.minimum(12.92 * t, 1.138 * np.sqrt(np.maximum(t, 0.0)) - 0.138 * t)


def _srgb_to_linear(s: np.ndarray) -> np.ndarray:
    return np.where(s <= 0.04045, s / 12.92, np.power(np.maximum((s + 0.055) / 1.055, 0.0), 2.4)).astype(np.float32)


def _linear_to_srgb_u8(lin: np.ndarray) -> np.ndarray:
    x = np.clip(lin, 0.0, 1.0)
    s = np.where(x <= 0.0031308, 12.92 * x, 1.055 * np.power(np.maximum(x, 0.0), 1.0 / 2.4) - 0.055)
    return np.clip(np.rint(s * 255.0), 0, 255).astype(np.uint8)


def _make_hdr_from_bgra(bgra: np.ndarray, white_scale: float = 2.0) -> np.ndarray:
    """Synthesize a calibrated linear scRGB FP16 HDR frame (white_scale=2.0 -> 160 nits SDR white)
    with realistic sunlit sky/window highlights up to 2.5x SDR white."""
    rgb_s = bgra[..., [2, 1, 0]].astype(np.float32) / 255.0
    lin = _srgb_to_linear(rgb_s) * white_scale
    # Boost bright sky/specular pixels (>0.78 sRGB) smoothly into HDR 1.0..2.4x SDR white
    pk = np.max(rgb_s, axis=-1, keepdims=True)
    hi = np.clip((pk - 0.72) / 0.28, 0.0, 1.0)
    lin = lin * (1.0 + 1.45 * hi * hi)
    rgba16 = np.empty((H, W, 4), dtype=np.float16)
    rgba16[..., :3] = lin.astype(np.float16)
    rgba16[..., 3] = np.float16(1.0)
    return rgba16


def _band_metrics_sdr(inp_bgra: np.ndarray, out_bgra: np.ndarray,
                      roi: tuple[slice, slice] | None = None) -> dict:
    a = inp_bgra[roi][..., :3].astype(np.float32) if roi else inp_bgra[..., :3].astype(np.float32)
    b = out_bgra[roi][..., :3].astype(np.float32) if roi else out_bgra[..., :3].astype(np.float32)
    pk = np.max(a, axis=-1)
    diff = b - a
    pos = np.mean(np.maximum(diff, 0.0), axis=-1)
    neg = np.mean(np.maximum(-diff, 0.0), axis=-1)
    total = float(pk.size)
    bands = []
    for i in range(8):
        lo, hi = BAND_EDGES[i], BAND_EDGES[i + 1]
        m = (pk >= lo) & (pk < hi)
        cnt = int(np.count_nonzero(m))
        bands.append({
            "band": BAND_NAMES[i],
            "pct": round(100.0 * cnt / total, 2),
            "brighten": round(float(pos[m].mean()), 3) if cnt > 0 else 0.0,
            "darken": round(float(neg[m].mean()), 3) if cnt > 0 else 0.0,
        })
    clipped = float(100.0 * np.mean(np.max(b, axis=-1) >= 254.5))
    return {
        "bands": bands,
        "overall_brighten": round(float(pos.mean()), 3),
        "overall_darken": round(float(neg.mean()), 3),
        "clipped_pct": round(clipped, 3),
    }


def _band_metrics_hdr(inp_f16: np.ndarray, out_f16: np.ndarray, white_scale: float = 2.0) -> dict:
    """Measure HDR brightening/darkening in 0-255 perceptual proxy units (nativeP * 255)
    matching the network's perceptual input scale."""
    a_p = _percept_hdr(inp_f16[..., :3].astype(np.float32) / white_scale) * 255.0
    b_p = _percept_hdr(out_f16[..., :3].astype(np.float32) / white_scale) * 255.0
    pk = np.max(a_p, axis=-1)
    diff = b_p - a_p
    pos = np.mean(np.maximum(diff, 0.0), axis=-1)
    neg = np.mean(np.maximum(-diff, 0.0), axis=-1)
    total = float(pk.size)
    bands = []
    for i in range(8):
        lo, hi = BAND_EDGES[i], BAND_EDGES[i + 1]
        m = (pk >= lo) & (pk < hi)
        cnt = int(np.count_nonzero(m))
        bands.append({
            "band": BAND_NAMES[i],
            "pct": round(100.0 * cnt / total, 2),
            "brighten": round(float(pos[m].mean()), 3) if cnt > 0 else 0.0,
            "darken": round(float(neg[m].mean()), 3) if cnt > 0 else 0.0,
        })
    return {
        "bands": bands,
        "overall_brighten": round(float(pos.mean()), 3),
        "overall_darken": round(float(neg.mean()), 3),
        "clipped_pct": 0.0,
    }


def build_scenes(work: Path) -> tuple[dict[str, dict], list[str]]:
    replay_dir = ROOT / "results" / "probes" / "exp2_async_zerocopy" / "sustained_ab" / "replay_frames"
    dark_path = replay_dir / "rf_12_warm_doorway_edge.bgra"
    lamp_path = replay_dir / "rf_00_returnal_live_01.bgra"
    mid_png = ROOT / "results" / "snaps" / "returnal_test_trio_raw.png"

    missing = [
        "No saved real-game daylight/sky capture on disk -> derived from returnal_test_trio_raw.png with textured sky/cloud band.",
        "No saved real-game bright-wall/snow capture on disk -> derived from returnal_test_trio_raw.png exposed high with textured neutral wall/snow regions.",
        "No saved real-game raw HDR FP16 (scRGB) capture on disk -> synthesized calibrated scRGB FP16 (160 nits SDR white, highlights to 2.4x) from daylight_sky.",
    ]

    dark_bgra = _load_bgra(dark_path)
    lamp_bgra = _load_bgra(lamp_path)
    mid_bgra = _load_png_bgra(mid_png)

    # Same mid-tone room + bright window (upper-right ~3.6% of interior area, levels 242..254)
    win_bgra = mid_bgra.copy()
    yy, xx = np.mgrid[0:H, 0:W]
    wy0, wy1, wx0, wx1 = 220, 620, 2000, 2480
    # Textured bright window pane (soft glare + mullions)
    w_base = 244.0 + 9.0 * np.sin((xx[wy0:wy1, wx0:wx1] - wx0) * 0.015) * np.cos((yy[wy0:wy1, wx0:wx1] - wy0) * 0.02)
    w_pane = np.clip(np.rint(w_base), 238, 254).astype(np.uint8)
    win_bgra[wy0:wy1, wx0:wx1, 0] = np.clip(w_pane.astype(np.int32) - 4, 0, 255).astype(np.uint8)
    win_bgra[wy0:wy1, wx0:wx1, 1] = w_pane
    win_bgra[wy0:wy1, wx0:wx1, 2] = np.clip(w_pane.astype(np.int32) + 2, 0, 255).astype(np.uint8)
    # Soft glow halo around window
    for dy_g in range(-24, 25):
        pass

    # Daylight scene with textured sky & bright clouds in upper 38%
    day_bgra = mid_bgra.copy()
    f = mid_bgra[..., :3].astype(np.float32)
    day_f = np.clip(f * 1.42 + 28.0, 0.0, 255.0)
    sky_h = int(H * 0.38)
    sy = yy[:sky_h, :].astype(np.float32) / float(sky_h)
    sx = xx[:sky_h, :].astype(np.float32) / float(W)
    cloud = (0.5 + 0.30 * np.sin(sx * 14.0 + sy * 3.0) * np.cos(sy * 9.0 - sx * 5.0)
             + 0.20 * np.sin(sx * 31.0 - sy * 17.0))
    cloud = np.clip((cloud - 0.32) / 0.55, 0.0, 1.0)
    # Sky gradient (warm-blue daylight) + neutral bright clouds (210..248)
    sky_r = (148.0 + 48.0 * sy) * (1.0 - cloud) + (226.0 + 22.0 * cloud) * cloud
    sky_g = (182.0 + 38.0 * sy) * (1.0 - cloud) + (228.0 + 21.0 * cloud) * cloud
    sky_b = (224.0 + 20.0 * sy) * (1.0 - cloud) + (232.0 + 18.0 * cloud) * cloud
    blend_sky = np.clip(1.0 - np.maximum(0.0, (sy - 0.78) / 0.22), 0.0, 1.0)[..., None]
    sky_bgr = np.stack([sky_b, sky_g, sky_r], axis=-1)
    day_f[:sky_h] = day_f[:sky_h] * (1.0 - blend_sky) + sky_bgr * blend_sky
    day_bgra[..., :3] = np.clip(np.rint(day_f), 0, 255).astype(np.uint8)

    # Bright walls / snow scene: textured neutral sunlit walls & snowfield (levels 175..248)
    snow_bgra = mid_bgra.copy()
    # Compress shadow floor up and brighten neutral stone/snow while keeping real texture detail
    sf = mid_bgra[..., :3].astype(np.float32)
    luma = 0.114 * sf[..., 0] + 0.587 * sf[..., 1] + 0.299 * sf[..., 2]
    # Neutralize 65% toward snow/plaster white while preserving micro-texture & shadows
    neutral = luma[..., None] * 0.65 + sf * 0.35
    snow_f = np.clip(neutral * 1.15 + 78.0, 0.0, 252.0)
    # Add sunlit snow ridge (215..246) across lower half + bright plaster wall upper-left
    wall_mask = (yy < 950) & (xx < 1500)
    ridge = 218.0 + 24.0 * np.sin(xx * 0.004 + yy * 0.003) + 8.0 * np.sin(xx * 0.031) * np.cos(yy * 0.027)
    snow_f[wall_mask, 0] = np.clip(0.45 * snow_f[wall_mask, 0] + 0.55 * ridge[wall_mask], 185, 248)
    snow_f[wall_mask, 1] = np.clip(0.45 * snow_f[wall_mask, 1] + 0.55 * ridge[wall_mask], 185, 248)
    snow_f[wall_mask, 2] = np.clip(0.45 * snow_f[wall_mask, 2] + 0.55 * ridge[wall_mask], 185, 248)
    snow_bgra[..., :3] = np.clip(np.rint(snow_f), 0, 255).astype(np.uint8)

    # Calibrated synthetic linear scRGB HDR frame derived from daylight_sky (160 nits SDR white, scale=2.0)
    hdr_f16 = _make_hdr_from_bgra(day_bgra, white_scale=2.0)

    scenes: dict[str, dict] = {}
    for key, arr, origin in [
        ("dark_scene", dark_bgra, "real_game: rf_12_warm_doorway_edge.bgra"),
        ("dark_with_lamp", lamp_bgra, "real_game: rf_00_returnal_live_01.bgra"),
        ("mid_room", mid_bgra, "real_game: returnal_test_trio_raw.png"),
        ("mid_room_window", win_bgra, "derived: returnal_test_trio_raw.png + 3.6% bright window"),
        ("daylight_sky", day_bgra, "derived: returnal_test_trio_raw.png exposed + textured sky/clouds"),
        ("bright_walls_snow", snow_bgra, "derived: returnal_test_trio_raw.png neutral bright wall/snow"),
    ]:
        p = work / f"in_{key}.bgra"
        _save_bgra(p, arr)
        scenes[key] = {"path": p, "arr": arr, "hdr": False, "origin": origin}

    p_hdr = work / "in_hdr_daylight.rgba16f"
    p_hdr.write_bytes(np.ascontiguousarray(hdr_f16).tobytes())
    scenes["hdr_daylight"] = {"path": p_hdr, "arr": hdr_f16, "hdr": True, "white_scale": 2.0,
                              "origin": "derived_hdr: daylight_sky -> linear scRGB FP16 (160 nits, peaks 2.4x)"}
    return scenes, missing


def _run_render_batch(exe: Path, bundle: Path, spec: dict, threads: int, extra_flags: list[str] | None = None) -> dict:
    lib_dir, _ = resolve_runtime_sdk()
    env = sdk_htp_environment(lib_dir) if lib_dir else None
    with tempfile.NamedTemporaryFile("w", suffix=".json", delete=False) as tf:
        json.dump(spec, tf, indent=2)
        spec_path = Path(tf.name)
    try:
        cmd = [str(exe), "--config", str(bundle), "--threads", str(threads), *(extra_flags or []),
               "--render-batch", str(spec_path)]
        res = subprocess.run(cmd, cwd=str(ROOT), env=env, capture_output=True, text=True, check=True, timeout=300)
        return json.loads(res.stdout)
    finally:
        spec_path.unlink(missing_ok=True)


def run_audit(exe: Path, bundle: Path, preset: str, threads: int,
              legacy_bright: bool = False, include_pan: bool = True,
              save_sbs_dir: Path | None = None, sbs_compare_legacy: bool = False,
              wp_knee: float = 0.80) -> dict:
    extra = ["--legacy-bright"] if legacy_bright else ["--no-legacy-bright"]
    with tempfile.TemporaryDirectory() as td:
        work = Path(td)
        scenes, missing = build_scenes(work)
        jobs = []

        def add_stage_jobs(sc_key: str, sc: dict, tag_prefix: str = "", extra_job_flags: dict | None = None):
            is_hdr = sc["hdr"]
            in_k = "in_rgba16f" if is_hdr else "in_bgra"
            out_k = "out_rgba16f" if is_hdr else "out_bgra"
            ext = ".rgba16f" if is_hdr else ".bgra"
            stages = [
                ("raw_net_1x", dict(boost=1.00, white_point_mode=0, surface_lock=0, hud_guard=False)),
                ("raw_net",    dict(boost=1.35, white_point_mode=0, surface_lock=0, hud_guard=False)),
                ("wp_auto",    dict(boost=1.35, white_point_mode=1, surface_lock=0, hud_guard=False)),
                ("surf_lock",  dict(boost=1.35, white_point_mode=1, surface_lock=1, hud_guard=False)),
                ("hud_guard",  dict(boost=1.35, white_point_mode=1, surface_lock=1, hud_guard=True)),
                ("sl_iso",     dict(boost=1.35, white_point_mode=0, surface_lock=1, hud_guard=False)),
                ("hg_iso",     dict(boost=1.35, white_point_mode=0, surface_lock=0, hud_guard=True)),
            ]
            for st_name, opts in stages:
                jname = f"{tag_prefix}{sc_key}__{st_name}"
                out_p = work / f"out_{jname}{ext}"
                j = {
                    "name": jname,
                    "preset": preset,
                    "strength_pct": 100,
                    "temporal": 0.0,
                    "reset_temporal_per_frame": True,
                    "hdr": is_hdr,
                    "hdr_white_nits": 160.0,
                    "wp_knee": wp_knee,
                    **opts,
                    **(extra_job_flags or {}),
                    "frames": [{in_k: str(sc["path"]), out_k: str(out_p)}],
                }
                jobs.append((j, sc_key, st_name, out_p))

        for sc_key, sc in scenes.items():
            add_stage_jobs(sc_key, sc)

        # Slow pan sequence (8 frames, +2.8 px/frame) on mid_room & daylight_sky for Surface Lock (Step 4)
        pan_jobs = []
        if include_pan:
            for sc_key in ("mid_room", "daylight_sky", "bright_walls_snow"):
                arr = scenes[sc_key]["arr"]
                pan_paths = []
                for i in range(6):
                    pp = work / f"pan_{sc_key}_{i:02d}.bgra"
                    _save_bgra(pp, _subpixel_shift_bgra(arr, i * 2.8, 0.0))
                    pan_paths.append(pp)
                for sl_val, sl_lbl in ((0, "sl0"), (1, "sl1")):
                    jname = f"pan_{sc_key}__{sl_lbl}"
                    frames = [{"in_bgra": str(pp), "out_bgra": str(work / f"out_{jname}_{i:02d}.bgra")}
                              for i, pp in enumerate(pan_paths)]
                    j = {
                        "name": jname,
                        "preset": preset,
                        "boost": 1.35,
                        "strength_pct": 100,
                        "temporal": 0.30,
                        "reset_temporal_per_frame": False,
                        "async_cadence_fps": 42.0,
                        "source_fps": 60.0,
                        "npu_latency_ms": 21.5,
                        "local_motion": True,
                        "temporal_reprojection": True,
                        "continuous_async": True,
                        "white_point_mode": 0,
                        "surface_lock": sl_val,
                        "hud_guard": False,
                        "frames": frames,
                    }
                    pan_jobs.append((j, sc_key, sl_lbl, pan_paths))

        spec = {"width": W, "height": H, "jobs": [x[0] for x in jobs] + [x[0] for x in pan_jobs]}
        rb = _run_render_batch(exe, bundle, spec, threads, extra_flags=extra)
        by_name = {j["name"]: j for j in rb["jobs"]}

        out_scenes: dict[str, dict] = {}
        for sc_key, sc in scenes.items():
            out_scenes[sc_key] = {"origin": sc["origin"], "hdr": sc["hdr"], "stages": {}}

        for j, sc_key, st_name, out_p in jobs:
            sc = scenes[sc_key]
            finfo = by_name[j["name"]]["frames"][0]
            if sc["hdr"]:
                out_arr = np.frombuffer(out_p.read_bytes(), dtype=np.float16).reshape(H, W, 4)
                m = _band_metrics_hdr(sc["arr"], out_arr, sc["white_scale"])
            else:
                out_arr = _load_bgra(out_p)
                m = _band_metrics_sdr(sc["arr"], out_arr)
            m["wp_scale"] = round(float(finfo.get("white_point_scale", 1.0)), 4)
            m["decode_ms"] = round(float(finfo.get("decode_and_history_ms") or 0.0), 4)
            m["compose_ms"] = round(float(finfo.get("compose_ms") or 0.0), 4)
            out_scenes[sc_key]["stages"][st_name] = m

        # Measure Surface Lock removal on slow pan (frames 3..5, interior crop)
        pan_report = {}
        if include_pan:
            sl_crop = (slice(160, H - 160), slice(200, W - 200))
            for sc_key in ("mid_room", "daylight_sky", "bright_walls_snow"):
                acc = {"sl0": None, "sl1": None}
                for sl_lbl in ("sl0", "sl1"):
                    jname = f"pan_{sc_key}__{sl_lbl}"
                    b_pos = np.zeros(8, dtype=np.float64)
                    b_neg = np.zeros(8, dtype=np.float64)
                    b_pct = np.zeros(8, dtype=np.float64)
                    n_f = 0
                    for i in range(3, 6):
                        inp = _load_bgra(work / f"pan_{sc_key}_{i:02d}.bgra")
                        out = _load_bgra(work / f"out_{jname}_{i:02d}.bgra")
                        m = _band_metrics_sdr(inp, out, roi=sl_crop)
                        for bi in range(8):
                            b_pos[bi] += m["bands"][bi]["brighten"]
                            b_neg[bi] += m["bands"][bi]["darken"]
                            b_pct[bi] += m["bands"][bi]["pct"]
                        n_f += 1
                    acc[sl_lbl] = [
                        {"band": BAND_NAMES[bi], "pct": round(b_pct[bi] / n_f, 2),
                         "brighten": round(b_pos[bi] / n_f, 3), "darken": round(b_neg[bi] / n_f, 3)}
                        for bi in range(8)
                    ]
                pan_report[sc_key] = acc

        # Optional side-by-side PNG saver (game | legacy | new) for Step 5
        if save_sbs_dir is not None:
            save_sbs_dir.mkdir(parents=True, exist_ok=True)
            leg_by_name = None
            if sbs_compare_legacy:
                spec_leg = {"width": W, "height": H, "jobs": [x[0] for x in jobs if x[2] == "hud_guard"]}
                # Write to distinct files
                leg_paths = {}
                for x in spec_leg["jobs"]:
                    sc_key = x["name"].split("__")[0]
                    is_hdr = x["hdr"]
                    out_k = "out_rgba16f" if is_hdr else "out_bgra"
                    ext = ".rgba16f" if is_hdr else ".bgra"
                    lp = work / f"leg_{sc_key}{ext}"
                    x = dict(x)
                    x["frames"] = [{**x["frames"][0], out_k: str(lp)}]
                    leg_paths[sc_key] = (lp, x)
                spec_leg["jobs"] = [v[1] for v in leg_paths.values()]
                _run_render_batch(exe, bundle, spec_leg, threads, extra_flags=["--legacy-bright"])
                leg_by_name = {k: v[0] for k, v in leg_paths.items()}

            for j, sc_key, st_name, out_p in jobs:
                if st_name != "hud_guard":
                    continue
                sc = scenes[sc_key]
                def to_rgb_thumb(arr_or_path, is_hdr):
                    if isinstance(arr_or_path, Path):
                        if is_hdr:
                            f16 = np.frombuffer(arr_or_path.read_bytes(), dtype=np.float16).reshape(H, W, 4)
                            rgb = _linear_to_srgb_u8(f16[..., :3].astype(np.float32) / sc["white_scale"])
                        else:
                            bgra = _load_bgra(arr_or_path)
                            rgb = bgra[..., [2, 1, 0]]
                    else:
                        if is_hdr:
                            rgb = _linear_to_srgb_u8(arr_or_path[..., :3].astype(np.float32) / sc["white_scale"])
                        else:
                            rgb = arr_or_path[..., [2, 1, 0]]
                    return Image.fromarray(rgb).resize((960, 600), Image.Resampling.LANCZOS)

                from PIL import ImageDraw
                im_in = to_rgb_thumb(sc["arr"], sc["hdr"])
                im_new = to_rgb_thumb(out_p, sc["hdr"])
                bar_h = 24
                if leg_by_name and sc_key in leg_by_name:
                    im_leg = to_rgb_thumb(leg_by_name[sc_key], sc["hdr"])
                    canvas = Image.new("RGB", (960 * 3 + 4, 600 + bar_h), (20, 22, 26))
                    canvas.paste(im_in, (0, bar_h))
                    canvas.paste(im_leg, (962, bar_h))
                    canvas.paste(im_new, (1924, bar_h))
                    dr = ImageDraw.Draw(canvas)
                    dr.text((12, 6), f"Game ({sc_key})", fill=(235, 235, 240))
                    dr.text((974, 6), "r29 (--legacy-bright)", fill=(255, 185, 120))
                    dr.text((1936, 6), "New (--no-legacy-bright: unified WP + text HUD)", fill=(120, 235, 190))
                else:
                    canvas = Image.new("RGB", (960 * 2 + 2, 600 + bar_h), (20, 22, 26))
                    canvas.paste(im_in, (0, bar_h))
                    canvas.paste(im_new, (962, bar_h))
                    dr = ImageDraw.Draw(canvas)
                    dr.text((12, 6), f"Game ({sc_key})", fill=(235, 235, 240))
                    dr.text((974, 6), "r29" if legacy_bright else "New (--no-legacy-bright)", fill=(120, 235, 190))
                canvas.save(save_sbs_dir / f"sbs_{sc_key}.png")

        return {
            "preset": preset,
            "legacy_bright": legacy_bright,
            "missing_scenes": missing,
            "scenes": out_scenes,
            "pan_surface_lock": pan_report,
        }


def print_summary(rep: dict) -> None:
    print(f"=== BRIGHTNESS-BAND EFFECT AUDIT (preset={rep['preset']}, legacy_bright={rep['legacy_bright']}) ===")
    for note in rep["missing_scenes"]:
        print(f"  [missing] {note}")
    for sc_key, sc in rep["scenes"].items():
        st = sc["stages"]
        wp = st["wp_auto"]["wp_scale"]
        print(f"\n--- {sc_key} ({sc['origin']}) | WP Auto W={wp:.4f} ---")
        print(f"{'Band':>7s} {'Pix%':>5s} | {'Net1x+':>6s} {'Net1x-':>6s} | {'Raw+':>6s} {'Raw-':>6s} | {'+WP+':>6s} {'+WP-':>6s} | {'+SL+':>6s} {'+SL-':>6s} | {'+HG+':>6s} {'+HG-':>6s} | {'HGiso+':>6s} {'HGiso-':>6s}")
        for i in range(8):
            r1 = st["raw_net_1x"]["bands"][i]
            r0 = st["raw_net"]["bands"][i]
            w1 = st["wp_auto"]["bands"][i]
            s1 = st["surf_lock"]["bands"][i]
            h1 = st["hud_guard"]["bands"][i]
            hi = st["hg_iso"]["bands"][i]
            print(f"{r0['band']:>7s} {r0['pct']:5.1f} | "
                  f"{r1['brighten']:6.2f} {r1['darken']:6.2f} | "
                  f"{r0['brighten']:6.2f} {r0['darken']:6.2f} | "
                  f"{w1['brighten']:6.2f} {w1['darken']:6.2f} | "
                  f"{s1['brighten']:6.2f} {s1['darken']:6.2f} | "
                  f"{h1['brighten']:6.2f} {h1['darken']:6.2f} | "
                  f"{hi['brighten']:6.2f} {hi['darken']:6.2f}")
        print(f"  OVERALL+: raw1x={st['raw_net_1x']['overall_brighten']:.2f} raw={st['raw_net']['overall_brighten']:.2f} "
              f"wp={st['wp_auto']['overall_brighten']:.2f} sl={st['surf_lock']['overall_brighten']:.2f} hg={st['hud_guard']['overall_brighten']:.2f} | "
              f"clipped%: raw={st['raw_net']['clipped_pct']:.2f}% wp={st['wp_auto']['clipped_pct']:.2f}% hg={st['hud_guard']['clipped_pct']:.2f}%")


def main() -> int:
    ap = argparse.ArgumentParser(description="Offline brightness-band effect audit across pipeline stages")
    ap.add_argument("--exe", type=Path, default=ROOT / "results" / "universal_hexagon_overlay" / "universal_hexagon_overlay.exe")
    ap.add_argument("--bundle", type=Path, default=ROOT / "models" / "dlss5_presetb_unified")
    ap.add_argument("--preset", default="1x_640")
    ap.add_argument("--threads", type=int, default=8)
    ap.add_argument("--legacy-bright", action="store_true")
    ap.add_argument("--wp-knee", type=float, default=0.80)
    ap.add_argument("--no-pan", action="store_true")
    ap.add_argument("--save-sbs", type=Path, default=None)
    ap.add_argument("--sbs-compare-legacy", action="store_true")
    ap.add_argument("--out", type=Path, default=ROOT / "results" / "probes" / "bright_audit" / "audit.json")
    args = ap.parse_args()

    rep = run_audit(args.exe.resolve(), args.bundle.resolve(), args.preset, args.threads,
                    legacy_bright=args.legacy_bright, include_pan=not args.no_pan,
                    save_sbs_dir=args.save_sbs, sbs_compare_legacy=args.sbs_compare_legacy,
                    wp_knee=args.wp_knee)
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text(json.dumps(rep, indent=2) + "\n", encoding="utf-8")
    print_summary(rep)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
