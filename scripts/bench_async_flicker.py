"""Quantitative live-Hexagon V81 Visual Quality & Async Anti-Detachment Flicker Benchmark.

Measures Before vs After on live Hexagon V81 (2x_320_384, 2880x1800) across:
  1. Sub-pixel camera pan temporal flicker RMS (surface-attached pixels across frames).
  2. Moving-silhouette disocclusion luma & chroma halo MAE vs 0-lag Sync ground truth.
  3. High-key bright & dark Returnal exposure stability with White Point: Off vs Auto.
  4. Real-time sustained 2x_320_384 Async replay (pass1_slipstream=on vs off, Surface Lock
     off/balanced/strict, 4T share_cpu & 8T): overlay_gap_p95_ms, compose_ms, fresh_hz,
     CPU ms/fresh, and NPU/SoC power.
"""
from __future__ import annotations

import argparse
import json
from pathlib import Path
import subprocess
import sys
import tempfile

import numpy as np

ROOT = Path(__file__).resolve().parent.parent
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from nrprobe.dependency_check import resolve_runtime_sdk, sdk_htp_environment

W, H = 2880, 1800
PITCH = W * 4
FRAME_BYTES = W * H * 4


def _load_bgra(path: Path) -> np.ndarray:
    return np.frombuffer(path.read_bytes(), dtype=np.uint8).reshape(H, W, 4)


def _save_bgra(path: Path, arr: np.ndarray) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(np.ascontiguousarray(arr, dtype=np.uint8).tobytes())


def _subpixel_shift_bgra(img: np.ndarray, dx: float, dy: float) -> np.ndarray:
    """Bilinearly shift BGRA image by (dx, dy) screen pixels (edge-clamped)."""
    ys = np.clip(np.arange(H, dtype=np.float32) - dy, 0.0, H - 1.001)
    xs = np.clip(np.arange(W, dtype=np.float32) - dx, 0.0, W - 1.001)
    y0 = np.floor(ys).astype(np.int32)
    x0 = np.floor(xs).astype(np.int32)
    y1 = np.minimum(y0 + 1, H - 1)
    x1 = np.minimum(x0 + 1, W - 1)
    fy = (ys - y0)[:, None, None]
    fx = (xs - x0)[None, :, None]
    f = img[:, :, :3].astype(np.float32)
    top = f[y0][:, x0] * (1.0 - fx) + f[y0][:, x1] * fx
    bot = f[y1][:, x0] * (1.0 - fx) + f[y1][:, x1] * fx
    out = np.empty_like(img)
    out[:, :, :3] = np.clip(np.rint(top * (1.0 - fy) + bot * fy), 0, 255).astype(np.uint8)
    out[:, :, 3] = 255
    return out


def _compose_moving_box_frame(bg: np.ndarray, fg_patch: np.ndarray, x0: int, y0: int) -> np.ndarray:
    out = bg.copy()
    ph, pw = fg_patch.shape[:2]
    out[y0:y0 + ph, x0:x0 + pw] = fg_patch
    return out


def _chroma_magnitude(rgb: np.ndarray) -> np.ndarray:
    """Return max(|R-G|, |B-G|) proxy for color fringe error."""
    r = rgb[..., 2].astype(np.float32)
    g = rgb[..., 1].astype(np.float32)
    b = rgb[..., 0].astype(np.float32)
    return np.maximum(np.abs(r - g), np.abs(b - g))


def _htp_env() -> dict[str, str]:
    lib_dir, _ = resolve_runtime_sdk()
    if lib_dir is None:
        raise FileNotFoundError("Could not locate QAIRT SDK lib directory")
    return sdk_htp_environment(lib_dir)


def _run_render_batch(exe: Path, bundle: Path, spec: dict, threads: int) -> dict:
    env = _htp_env()
    with tempfile.NamedTemporaryFile("w", suffix=".json", delete=False) as tf:
        json.dump(spec, tf, indent=2)
        spec_path = Path(tf.name)
    try:
        res = subprocess.run(
            [str(exe), "--config", str(bundle), "--threads", str(threads), "--render-batch", str(spec_path)],
            cwd=str(ROOT), env=env, capture_output=True, text=True, check=True, timeout=300,
        )
        return json.loads(res.stdout)
    finally:
        spec_path.unlink(missing_ok=True)


def _run_sustained_arm(exe: Path, bundle: Path, frames_list: Path, out_json: Path,
                       seconds: int, threads: int, extra_args: list[str], preset: str = "2x_320_384") -> dict:
    env = _htp_env()
    cmd = [
        str(exe), "--config", str(bundle), "--threads", str(threads),
        "--preset", preset, "--boost", "1.35", "--no-synth-pan",
        "--warmup-seconds", "2", "--session-seconds", str(seconds),
        "--session-log", str(out_json),
        "--bench-sustained-replay", str(frames_list),
        *extra_args,
    ]
    subprocess.run(cmd, cwd=str(ROOT), env=env, capture_output=True, text=True, check=True, timeout=seconds + 90)
    return json.loads(out_json.read_text(encoding="utf-8"))


def main() -> int:
    ap = argparse.ArgumentParser(description="Live Hexagon V81 Visual Quality & Async Flicker Benchmark")
    ap.add_argument("--bundle", type=Path, default=ROOT / "models" / "dlss5_presetb_unified")
    ap.add_argument("--exe", type=Path, default=ROOT / "results" / "universal_hexagon_overlay" / "universal_hexagon_overlay.exe")
    ap.add_argument("--replay-dir", type=Path, default=ROOT / "results" / "probes" / "exp2_async_zerocopy" / "sustained_ab" / "replay_frames")
    ap.add_argument("--seconds", type=int, default=12)
    ap.add_argument("--threads", type=int, default=8)
    ap.add_argument("--preset", type=str, default="2x_320_384")
    ap.add_argument("--out", type=Path, default=ROOT / "results" / "probes" / "visual_quality_pass" / "async_flicker_benchmark.json")
    args = ap.parse_args()

    exe = args.exe.resolve()
    bundle = args.bundle.resolve()
    replay_files = sorted(args.replay_dir.glob("rf_*.bgra"))
    if not replay_files:
        raise FileNotFoundError(f"No replay frames found in {args.replay_dir}")
    base_img = _load_bgra(replay_files[0])

    report: dict = {
        "bundle": str(bundle.relative_to(ROOT)),
        "preset": args.preset,
        "resolution": [W, H],
        "source_frame": replay_files[0].name,
    }

    with tempfile.TemporaryDirectory() as tmp_str:
        tmp = Path(tmp_str)

        # ------------------------------------------------------------------
        # Test 1 & 2: Deterministic live-V81 render-batch on:
        #   (A) Sub-pixel camera pan (+2.8 px/frame -> ~0.35 proxy cells/frame!)
        #   (B) Moving high-contrast foreground silhouette over Returnal scene
        #   (C) Bright high-key & dark Returnal frames for White Point Auto
        # ------------------------------------------------------------------
        pan_paths: list[Path] = []
        pan_shifts = [i * 2.8 for i in range(8)]
        for i, dx in enumerate(pan_shifts):
            p = tmp / f"pan_{i:02d}.bgra"
            _save_bgra(p, _subpixel_shift_bgra(base_img, dx, 0.0))
            pan_paths.append(p)

        # Moving silhouette: 384x480 high-contrast sleeve/character block moving +28 px/frame across Returnal bg
        fg = np.zeros((480, 384, 4), dtype=np.uint8)
        yy, xx = np.mgrid[0:480, 0:384]
        fg[..., 0] = np.clip(35 + (xx * 90 // 384) + ((yy // 16) % 2) * 24, 0, 255)
        fg[..., 1] = np.clip(45 + (yy * 80 // 480) + ((xx // 20) % 2) * 20, 0, 255)
        fg[..., 2] = np.clip(165 + ((xx + yy) % 48), 0, 255)
        fg[..., 3] = 255
        sil_paths: list[Path] = []
        sil_xs = [760 + i * 28 for i in range(8)]
        for i, sx in enumerate(sil_xs):
            p = tmp / f"sil_{i:02d}.bgra"
            _save_bgra(p, _compose_moving_box_frame(base_img, fg, sx, 620))
            sil_paths.append(p)

        # Bright & dark Returnal exposure frames
        bright_img = base_img.copy()
        bright_img[..., :3] = np.clip(base_img[..., :3].astype(np.float32) * 1.48 + 30.0, 0, 255).astype(np.uint8)
        dark_img = base_img.copy()
        dark_img[..., :3] = np.clip(base_img[..., :3].astype(np.float32) * 0.42, 0, 255).astype(np.uint8)
        p_bright = tmp / "bright.bgra"
        p_dark = tmp / "dark.bgra"
        _save_bgra(p_bright, bright_img)
        _save_bgra(p_dark, dark_img)

        def make_job(name: str, paths: list[Path], **opts) -> dict:
            return {
                "name": name,
                "preset": args.preset,
                "boost": 1.35,
                "strength_pct": 100,
                "temporal": 0.30,
                "reset_temporal_per_frame": False,
                **opts,
                "frames": [
                    {"in_bgra": str(p), "out_bgra": str(tmp / f"{name}_{i:02d}.bgra")}
                    for i, p in enumerate(paths)
                ],
            }

        spec = {
            "width": W,
            "height": H,
            "jobs": [
                # Sub-pixel pan jobs
                make_job("pan_sync_ref", pan_paths, async_cadence_fps=0.0, local_motion=False, temporal_reprojection=True, surface_lock=0),
                make_job("pan_sync_1x", pan_paths, preset="1x_384", async_cadence_fps=0.0, local_motion=False, temporal_reprojection=True, surface_lock=0),
                make_job("pan_before", pan_paths, async_cadence_fps=50.0, source_fps=60.0, npu_latency_ms=17.5, local_motion=False, temporal_reprojection=False, surface_lock=0),
                make_job("pan_after_bal", pan_paths, async_cadence_fps=50.0, source_fps=60.0, npu_latency_ms=17.5, local_motion=True, temporal_reprojection=True, surface_lock=1),
                make_job("pan_after_strict", pan_paths, async_cadence_fps=50.0, source_fps=60.0, npu_latency_ms=17.5, local_motion=True, temporal_reprojection=True, surface_lock=2),
                # Moving silhouette jobs
                make_job("sil_sync_ref", sil_paths, async_cadence_fps=0.0, local_motion=False, temporal_reprojection=True, surface_lock=0),
                make_job("sil_before_nolm", sil_paths, async_cadence_fps=50.0, source_fps=60.0, npu_latency_ms=17.5, local_motion=False, temporal_reprojection=False, surface_lock=0),
                make_job("sil_before_lm_nolock", sil_paths, async_cadence_fps=50.0, source_fps=60.0, npu_latency_ms=17.5, local_motion=True, temporal_reprojection=False, surface_lock=0),
                make_job("sil_after_bal", sil_paths, async_cadence_fps=50.0, source_fps=60.0, npu_latency_ms=17.5, local_motion=True, temporal_reprojection=True, surface_lock=1),
                make_job("sil_after_strict", sil_paths, async_cadence_fps=50.0, source_fps=60.0, npu_latency_ms=17.5, local_motion=True, temporal_reprojection=True, surface_lock=2),
                # White Point bright/dark exposure jobs
                make_job("wp_bright_off", [p_bright], async_cadence_fps=0.0, white_point_mode=0, reset_temporal_per_frame=True),
                make_job("wp_bright_auto", [p_bright], async_cadence_fps=0.0, white_point_mode=1, reset_temporal_per_frame=True),
                make_job("wp_dark_off", [p_dark], async_cadence_fps=0.0, white_point_mode=0, reset_temporal_per_frame=True),
                make_job("wp_dark_auto", [p_dark], async_cadence_fps=0.0, white_point_mode=1, reset_temporal_per_frame=True),
            ],
        }
        print("[bench] Running live Hexagon V81 --render-batch (pan, moving silhouette, white point)...", flush=True)
        rb = _run_render_batch(exe, bundle, spec, args.threads)
        jobs_by_name = {j["name"]: j for j in rb["jobs"]}

        # Evaluate Test 1: Sub-pixel pan surface-attached temporal flicker RMS (crop interior away from shift border)
        # Compare edit(frame t) warped back to frame 0 vs edit(frame t-1) warped back, and vs Sync ground truth!
        pan_metrics = {}
        sync_pan_imgs = [_load_bgra(tmp / f"pan_sync_ref_{i:02d}.bgra") for i in range(len(pan_paths))]
        for name in ("pan_before", "pan_after_bal", "pan_after_strict"):
            outs = [_load_bgra(tmp / f"{name}_{i:02d}.bgra") for i in range(len(pan_paths))]
            err_vs_sync = []
            chroma_vs_sync = []
            temp_flicker = []
            prev_aligned_edit = None
            for i in range(2, len(pan_paths)):
                src_i = _load_bgra(pan_paths[i])
                sl = (slice(160, H - 160), slice(200, W - 200))
                diff_sync = outs[i][sl][..., :3].astype(np.float32) - sync_pan_imgs[i][sl][..., :3].astype(np.float32)
                err_vs_sync.append(float(np.sqrt(np.mean(diff_sync * diff_sync))))
                c_out = _chroma_magnitude(outs[i][sl])
                c_ref = _chroma_magnitude(sync_pan_imgs[i][sl])
                chroma_vs_sync.append(float(np.mean(np.abs(c_out - c_ref))))
                # Surface-attached temporal edit stability: align output back by -pan_shifts[i]
                unshifted = _subpixel_shift_bgra(outs[i], -pan_shifts[i], 0.0)
                edit_world = unshifted[sl][..., :3].astype(np.float32) - base_img[sl][..., :3].astype(np.float32)
                if prev_aligned_edit is not None:
                    d_t = edit_world - prev_aligned_edit
                    temp_flicker.append(float(np.sqrt(np.mean(d_t * d_t))))
                prev_aligned_edit = edit_world
            compose_med = float(np.median([f["compose_ms"] for f in jobs_by_name[name]["frames"][2:]]))
            pan_metrics[name] = {
                "rms_vs_sync_lsb": round(float(np.mean(err_vs_sync)), 4),
                "chroma_mae_vs_sync_lsb": round(float(np.mean(chroma_vs_sync)), 4),
                "surface_attached_flicker_rms_lsb": round(float(np.mean(temp_flicker)), 4),
                "compose_ms_med": round(compose_med, 4),
            }
        # Measure 1x/2x alternating pumping RMS vs steady 2x on the Returnal pan sequence
        sync_1x_imgs = [_load_bgra(tmp / f"pan_sync_1x_{i:02d}.bgra") for i in range(len(pan_paths))]
        sl_pan = (slice(160, H - 160), slice(200, W - 200))
        alt_flicker = []
        steady_flicker = []
        prev_alt = None
        prev_steady = None
        for i in range(2, len(pan_paths)):
            cur_alt_img = sync_1x_imgs[i] if (i % 2 == 1) else sync_pan_imgs[i]
            u_alt = _subpixel_shift_bgra(cur_alt_img, -pan_shifts[i], 0.0)[sl_pan][..., :3].astype(np.float32) - base_img[sl_pan][..., :3].astype(np.float32)
            u_std = _subpixel_shift_bgra(sync_pan_imgs[i], -pan_shifts[i], 0.0)[sl_pan][..., :3].astype(np.float32) - base_img[sl_pan][..., :3].astype(np.float32)
            if prev_alt is not None:
                alt_flicker.append(float(np.sqrt(np.mean((u_alt - prev_alt) ** 2))))
                steady_flicker.append(float(np.sqrt(np.mean((u_std - prev_steady) ** 2))))
            prev_alt = u_alt
            prev_steady = u_std
        pan_metrics["pumping_1x2x_alt_rms_lsb"] = round(float(np.mean(alt_flicker)), 4)
        pan_metrics["steady_2x_ref_rms_lsb"] = round(float(np.mean(steady_flicker)), 4)
        report["subpixel_pan"] = pan_metrics

        # Evaluate Test 2: Moving silhouette disocclusion band (newly uncovered 28px strip behind moving block)
        sil_metrics = {}
        sync_sil_imgs = [_load_bgra(tmp / f"sil_sync_ref_{i:02d}.bgra") for i in range(len(sil_paths))]
        for name in ("sil_before_nolm", "sil_before_lm_nolock", "sil_after_bal", "sil_after_strict"):
            outs = [_load_bgra(tmp / f"{name}_{i:02d}.bgra") for i in range(len(sil_paths))]
            halo_mae = []
            halo_chroma_mae = []
            halo_p99 = []
            for i in range(2, len(sil_paths)):
                # Disoccluded wake strip [sx - 40 : sx + 8] along the trailing edge of the moving box!
                sx = sil_xs[i]
                sl = (slice(620, 620 + 480), slice(sx - 40, sx + 8))
                d = np.abs(outs[i][sl][..., :3].astype(np.float32) - sync_sil_imgs[i][sl][..., :3].astype(np.float32))
                halo_mae.append(float(np.mean(d)))
                halo_p99.append(float(np.percentile(d, 99)))
                cd = np.abs(_chroma_magnitude(outs[i][sl]) - _chroma_magnitude(sync_sil_imgs[i][sl]))
                halo_chroma_mae.append(float(np.mean(cd)))
            sil_metrics[name] = {
                "disocclusion_halo_mae_lsb": round(float(np.mean(halo_mae)), 4),
                "disocclusion_halo_p99_lsb": round(float(np.mean(halo_p99)), 4),
                "disocclusion_chroma_mae_lsb": round(float(np.mean(halo_chroma_mae)), 4),
                "compose_ms_med": round(float(np.median([f["compose_ms"] for f in jobs_by_name[name]["frames"][2:]])), 4),
            }
        report["moving_silhouette"] = sil_metrics

        # Evaluate Test 3: White Point Auto vs Off on Bright & Dark Returnal frames
        def wp_stats(in_img: np.ndarray, out_path: Path) -> dict:
            out = _load_bgra(out_path)[..., :3].astype(np.float32)
            inp = in_img[..., :3].astype(np.float32)
            delta = out - inp
            hi_mask = np.max(inp, axis=-1) >= 220.0
            clipped_hi = float(np.mean(np.max(out, axis=-1) >= 254.5) * 100.0)
            hi_rms = float(np.sqrt(np.mean(delta[hi_mask] ** 2))) if np.any(hi_mask) else 0.0
            return {
                "mean_luma_in": round(float(np.mean(inp)), 3),
                "mean_luma_out": round(float(np.mean(out)), 3),
                "edit_rms_lsb": round(float(np.sqrt(np.mean(delta * delta))), 4),
                "highlight_edit_rms_lsb": round(hi_rms, 4),
                "clipped_hi_pct": round(clipped_hi, 4),
            }

        report["white_point_exposure"] = {
            "bright_off": wp_stats(bright_img, tmp / "wp_bright_off_00.bgra"),
            "bright_auto": wp_stats(bright_img, tmp / "wp_bright_auto_00.bgra"),
            "dark_off": wp_stats(dark_img, tmp / "wp_dark_off_00.bgra"),
            "dark_auto": wp_stats(dark_img, tmp / "wp_dark_auto_00.bgra"),
        }

        # ------------------------------------------------------------------
        # Test 4: Real-time sustained 2x_320_384 Async replay (Jank, CPU, Thermal)
        # ------------------------------------------------------------------
        frames_list = tmp / "replay_list.txt"
        frames_list.write_text("\n".join(str(p.resolve()) for p in replay_files) + "\n", encoding="utf-8")

        sustained_arms = {
            "before_slipstream_nolock": [
                "--no-local-motion", "--no-temporal-reprojection", "--surface-lock", "off",
                "--pass1-slipstream", "--elastic-sync", "--share-cpu",
            ],
            "before_reproj_slipstream_sharecpu": [
                "--no-local-motion", "--temporal-reprojection", "--surface-lock", "off",
                "--pass1-slipstream", "--elastic-sync", "--share-cpu",
            ],
            "after_default_balanced_sharecpu": [
                "--local-motion", "--temporal-reprojection", "--surface-lock", "balanced",
                "--no-pass1-slipstream", "--elastic-sync", "--share-cpu",
            ],
            "after_strict_sharecpu": [
                "--local-motion", "--temporal-reprojection", "--surface-lock", "strict",
                "--no-pass1-slipstream", "--elastic-sync", "--share-cpu",
            ],
            "after_default_balanced_8t": [
                "--local-motion", "--temporal-reprojection", "--surface-lock", "balanced",
                "--no-pass1-slipstream", "--elastic-sync", "--no-share-cpu",
            ],
            "after_wp_auto_balanced_sharecpu": [
                "--local-motion", "--temporal-reprojection", "--surface-lock", "balanced",
                "--no-pass1-slipstream", "--white-point", "auto", "--elastic-sync", "--share-cpu",
            ],
        }
        sustained_res = {}
        for aname, flags in sustained_arms.items():
            print(f"[bench] Running sustained live-V81 replay arm: {aname} ({args.seconds}s)...", flush=True)
            oj = tmp / f"{aname}.json"
            srep = _run_sustained_arm(exe, bundle, frames_list, oj, args.seconds, args.threads, flags, preset=args.preset)
            ov = srep.get("overall", {})
            ah = srep.get("async_handoff", {})
            pc = srep.get("process_cpu", {})
            sustained_res[aname] = {
                "distinct_enhanced_fps": round(float(ov.get("distinct_enhanced_fps", 0.0)), 2),
                "fresh_corrections_per_s": round(float(ov.get("fresh_corrections_per_s", 0.0)), 2),
                "qnn_ms_med": round(float(ov.get("qnn_ms_med", 0.0)), 3),
                "qnn_ms_p95": round(float(ov.get("qnn_ms_p95", 0.0)), 3),
                "compose_ms_med": round(float(ov.get("compose_ms_med", 0.0)), 3),
                "compose_ms_p95": round(float(ov.get("compose_ms_p95", 0.0)), 3),
                "overlay_gap_p95_ms": round(float(ov.get("overlay_gap_p95_ms", 0.0)), 3),
                "corr_age_p50_ms": round(float(ov.get("correction_age_p50_ms", 0.0)), 3),
                "corr_age_p95_ms": round(float(ov.get("correction_age_p95_ms", 0.0)), 3),
                "cpu_ms_per_fresh": round(float(pc.get("ms_per_fresh_effect", 0.0)), 3),
                "pass1_slipstream_reused": int(ah.get("pass1_slipstream_reused", 0)),
            }
        report["sustained_replay"] = sustained_res

    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(report, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
