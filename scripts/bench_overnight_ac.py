"""Fire-and-Forget AC Validation Suite for HexEn Overnight Commits (9b9add0..d1f20b6).

Validates the 7 new GPU feature-parity + Vulkan Matched Sync + Look Presets commits
on unlocked AC power with real SoC/GPU/NPU/SYSTEM power rail telemetry:
  Phase 1 (Clair Obscur, HDR): Mirrored ABBA — DX12 Matched Sync vs Vulkan 1.4 Matched Sync
                               (1x_384 + Neural History 50%)
  Phase 2 (Clair Obscur, HDR): GPU Foveation ON (step) vs OFF across DX12 Overlap (640->512),
                               Vulkan 1.4 Apex (640->512), DX12 Matched Sync (512->448),
                               and Vulkan 1.4 Matched Sync (512->448)
  Phase 3 (Clair Obscur, HDR): GPU Neural X-Ray (Vulkan heatmap + DX12 delta) and
                               Look Preset Cinematic + Automatic Quality (--auto-preset)
  Phase 4 (60 FPS 2880x1800 Synthetic Window):
                               Mirrored ABBA DX12 Matched Sync vs Vulkan 1.4 Matched Sync
                               (HDR 1x_384), HDR Foveated Sync (1x_512->448), and
                               SDR Matched Sync (BGRA8 1x_384, DX12 vs Vulkan)
"""
from __future__ import annotations

import argparse
import ctypes as ct
import ctypes.wintypes as wt
import json
from pathlib import Path
import statistics
import subprocess
import sys
import time
import winsound

ROOT = Path(__file__).resolve().parent.parent
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from scripts import fidelity_control as fc
from scripts import pace_dx11
from scripts import run_universal_overlay as ruo
from scripts.benchmark_sustained_session import TelemetrySampler, window_power


def beep(freq: int = 880, dur: int = 120) -> None:
    try:
        winsound.Beep(freq, dur)
    except Exception:
        pass


def beep_done() -> None:
    for f, d in ((659, 120), (880, 120), (1318, 240)):
        beep(f, d)
        time.sleep(0.05)


def check_ac_power() -> tuple[int, int]:
    class SYSTEM_POWER_STATUS(ct.Structure):
        _fields_ = [
            ("ACLineStatus", ct.c_byte),
            ("BatteryFlag", ct.c_byte),
            ("BatteryLifePercent", ct.c_byte),
            ("SystemStatusFlag", ct.c_byte),
            ("BatteryLifeTime", ct.c_ulong),
            ("BatteryFullLifeTime", ct.c_ulong),
        ]

    sps = SYSTEM_POWER_STATUS()
    ct.windll.kernel32.GetSystemPowerStatus(ct.byref(sps))
    return int(sps.ACLineStatus), int(sps.BatteryLifePercent)


def find_game_window(needle: str) -> tuple[int, int, int, int, str]:
    u32 = ct.windll.user32
    u32.SetProcessDpiAwarenessContext(ct.c_void_p(-4))
    found: list[tuple[int, int, int, int, str]] = []
    low_needle = needle.lower()

    @ct.WINFUNCTYPE(wt.BOOL, wt.HWND, wt.LPARAM)
    def cb(hwnd, _):
        if u32.IsWindowVisible(hwnd):
            buf = ct.create_unicode_buffer(256)
            u32.GetWindowTextW(hwnd, buf, 256)
            if low_needle in buf.value.lower():
                r = wt.RECT()
                u32.GetWindowRect(hwnd, ct.byref(r))
                pid = wt.DWORD()
                u32.GetWindowThreadProcessId(hwnd, ct.byref(pid))
                found.append((int(hwnd), int(pid.value), int(r.right - r.left), int(r.bottom - r.top), buf.value))
        return True

    u32.EnumWindows(cb, 0)
    if not found:
        raise RuntimeError(f"Could not find visible window matching {needle!r}")
    found.sort(key=lambda x: x[2] * x[3], reverse=True)
    return found[0]


def run_arm(
    overlay_exe: Path,
    env: dict[str, str],
    sampler: TelemetrySampler,
    work_dir: Path,
    hwnd: int,
    tag: str,
    preset: str,
    mode: str,  # "sync" or "async"
    presentation: str,  # "dx12" or "vulkan"
    extra_args: list[str],
    seconds: int,
    expect_foveated: bool = False,
    expect_auto: bool = False,
) -> dict:
    if not ct.windll.user32.IsWindow(ct.c_void_p(hwnd)):
        raise RuntimeError(f"Target window HWND={hwnd} disappeared before {tag}")

    log_json = work_dir / f"{tag}.json"
    stderr_log = work_dir / f"{tag}.stderr.log"
    log_json.unlink(missing_ok=True)

    cmd = [
        str(overlay_exe),
        "--config", str(fc.bundle("b")),
        "--hwnd", str(hwnd),
        "--always-visible", "--no-prefs", "--hide-menu",
        "--threads", "8",
        f"--{mode}",
        "--presentation", presentation,
        "--capture", "wgc",
        "--preset", preset,
        "--no-share-cpu",
        "--session-seconds", str(seconds),
        "--session-log", str(log_json),
    ]
    if not expect_auto:
        cmd.append("--no-auto-preset")
    if mode == "async":
        cmd.append("--local-motion")
    elif mode == "sync":
        cmd.append("--sync-player")
    cmd.extend(extra_args)

    t0 = time.monotonic()
    with stderr_log.open("wb") as errf:
        proc = subprocess.run(cmd, cwd=ROOT, env=env, stdout=subprocess.DEVNULL, stderr=errf, timeout=seconds + 60)
    elapsed = time.monotonic() - t0
    if proc.returncode != 0:
        tail = stderr_log.read_text(encoding="utf-8", errors="ignore")[-1200:]
        raise RuntimeError(f"overlay exited {proc.returncode} on {tag}:\n{tail}")

    time.sleep(0.5)
    sess = json.loads(log_json.read_text(encoding="utf-8"))
    ov = sess.get("overall") or {}
    ah = sess.get("async_handoff") or {}
    hyb = sess.get("hybrid") or {}
    rc = sess.get("renderer_counts") or {}
    cfg = sess.get("config") or {}
    vk_rec = sess.get("vk_recovery") or {}
    cnt = sess.get("counters") or {}
    stages = sess.get("live_stages_ms") or {}

    dur = float(ov.get("duration_s") or 0.0)
    presents = int(ov.get("overlay_presents_ok") or 0)
    disp_fps = (presents / dur) if dur > 0 else 0.0

    rails = {}
    win = sess.get("wall_window_epoch_ms")
    if win and len(win) == 2:
        wp = window_power(sampler.snapshot_samples(), win)
        rails = {k: round(float(v["mean_w"]), 2) for k, v in wp.items() if isinstance(v, dict) and "mean_w" in v}

    dx12_frames = int(rc.get("dx12") or 0)
    vk_frames = int(hyb.get("vk_frames") or 0)
    if vk_frames == 0:
        vk_frames = int((hyb.get("vk_direct") or {}).get("frames") or 0)
    total_hyb = int(hyb.get("frames") or 0)
    dx11_frames = max(0, total_hyb - dx12_frames - vk_frames)
    resident_draws = int(hyb.get("resident_draws") or 0)

    # Sync reports QNN median in live_stages_ms or unified_graph_work; Async in async_handoff.
    qnn_ms = float(ah.get("executed_qnn_ms_med") or 0.0)
    if qnn_ms <= 0.0:
        ugw = sess.get("unified_graph_work") or {}
        if ugw.get("execute_ms_per_fresh"):
            qnn_ms = float(ugw["execute_ms_per_fresh"])
        elif isinstance(stages.get("npu"), dict):
            qnn_ms = float(stages["npu"].get("p50") or 0.0)

    pack_p50 = float((stages.get("pack") or {}).get("p50") or 0.0)
    comp_p50 = float((stages.get("compose") or {}).get("p50") or 0.0)
    pres_p50 = float((stages.get("present") or {}).get("p50") or 0.0)
    vk_ion_lifted = int(ah.get("vk_ion_lifted_frames") or 0)

    row = {
        "tag": tag,
        "mode": mode,
        "presentation": presentation,
        "preset": cfg.get("preset") or preset,
        "foveated_preset": cfg.get("foveated_preset") or "",
        "foveation_enabled": bool((cfg.get("foveation") or {}).get("enabled")),
        "hdr_active": bool(cfg.get("hdr_active")),
        "nr_tone": round(float(cfg.get("nr_tone") or 1.0), 3),
        "nr_structure": round(float(cfg.get("nr_structure") or 1.0), 3),
        "image": cfg.get("image"),
        "wall_s": round(elapsed, 2),
        "duration_s": round(dur, 2),
        "resolution": sess.get("resolution"),
        "disp_fps": round(disp_fps, 2),
        "game_fps": round(float(ov.get("game_fps_avg") or 0.0), 2),
        "fresh_s": round(float(ov.get("fresh_corrections_per_s") or 0.0), 2),
        "fresh_total": int(ov.get("fresh_corrections") or 0),
        "npu_calls": int(cnt.get("npu_calls") or 0),
        "occluded": int(cnt.get("present_occluded") or 0),
        "gap_p50_ms": round(float(ov.get("overlay_gap_p50_ms") or 0.0), 2),
        "gap_p95_ms": round(float(ov.get("overlay_gap_p95_ms") or 0.0), 2),
        "age_p50_ms": round(float(ov.get("correction_age_p50_ms") or 0.0), 2),
        "age_p95_ms": round(float(ov.get("correction_age_p95_ms") or 0.0), 2),
        "qnn_ms": round(qnn_ms, 2),
        "pack_p50_ms": round(pack_p50, 3),
        "compose_p50_ms": round(comp_p50, 2),
        "present_p50_ms": round(pres_p50, 2),
        "vk_ion_lifted": vk_ion_lifted,
        "dx12_frames": dx12_frames,
        "vk_frames": vk_frames,
        "dx11_frames": dx11_frames,
        "resident_draws": resident_draws,
        "dx12_failed": bool(sess.get("dx12_failed")),
        "vk_failed": bool(sess.get("vk_failed")),
        "vk_faults": int(vk_rec.get("total_faults") or 0) if vk_rec else 0,
        "soc_w": rails.get("SOC"),
        "gpu_w": rails.get("GPU"),
        "npu_w": rails.get("NPU"),
        "sys_w": rails.get("SYSTEM"),
    }

    checks: list[str] = []
    if presentation == "dx12":
        if dx12_frames <= 0 or dx11_frames > 0 or row["dx12_failed"]:
            checks.append(f"DX12_FALLBACK(dx12={dx12_frames},dx11={dx11_frames},failed={row['dx12_failed']})")
    elif presentation == "vulkan":
        if vk_frames <= 0 or dx11_frames > 0 or row["vk_failed"] or row["vk_faults"] > 0:
            checks.append(f"VK_FALLBACK(vk={vk_frames},dx11={dx11_frames},failed={row['vk_failed']},faults={row['vk_faults']})")
    if expect_foveated:
        if not row["foveation_enabled"] or not row["foveated_preset"] or row["foveated_preset"] == row["preset"]:
            checks.append(f"FOVEATION_INACTIVE(en={row['foveation_enabled']},work={row['foveated_preset']})")
    row["check_issues"] = checks
    status = "PASS" if not checks else f"WARN:{','.join(checks)}"
    print(
        f"  [{status}] {tag:<22} | {mode:5s} {presentation:6s} | {row['preset']:>6s}->{row['foveated_preset'] or '-':<6s} "
        f"| disp {row['disp_fps']:5.1f} game {row['game_fps']:5.1f} fresh {row['fresh_s']:5.1f}/s "
        f"| age50/95 {row['age_p50_ms']:5.1f}/{row['age_p95_ms']:5.1f} gap95 {row['gap_p95_ms']:5.1f} "
        f"| qnn {row['qnn_ms']:4.1f}ms pack {row['pack_p50_ms']:.2f}ms | SoC {row['soc_w']}W GPU {row['gpu_w']}W NPU {row['npu_w']}W "
        f"| dx12={dx12_frames} vk={vk_frames} dx11={dx11_frames} res={resident_draws} ion={vk_ion_lifted}",
        flush=True,
    )
    return row


def spawn_synth_card(fixture_exe: Path, hdr: bool, lifetime: int = 160) -> tuple[subprocess.Popen, int]:
    linear = "1" if hdr else "0"
    proc = subprocess.Popen(
        [str(fixture_exe), "focus-probe", "2880", "1800", "0", "0", "2", linear, "0", str(lifetime)],
        cwd=ROOT,
        stdout=subprocess.PIPE,
        stderr=subprocess.DEVNULL,
        text=True,
    )
    line = proc.stdout.readline().strip() if proc.stdout else ""
    if not line.isdigit():
        proc.kill()
        raise RuntimeError(f"dx11_capture failed to start (stdout={line!r})")
    time.sleep(0.8)
    return proc, int(line)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--title", default="Clair Obscur")
    ap.add_argument("--seconds", type=int, default=16)
    ap.add_argument("--synth-seconds", type=int, default=12)
    ap.add_argument("--only-sync", action="store_true", help="Re-run only Sync arms (Phases 1, 2-Sync, 4)")
    ap.add_argument("--synth-only", action="store_true", help="Run only Phase 4 unloaded 60 FPS synthetic Sync suite")
    ap.add_argument("--out-dir", type=Path, default=ROOT / "results" / "probes" / "overnight_ac")
    args = ap.parse_args()

    k32 = ct.windll.kernel32
    k32.SetThreadExecutionState(0x80000003)  # ES_CONTINUOUS | ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED

    ac, pct = check_ac_power()
    print(f"=== Overnight Features AC Validation | AC={ac} Battery={pct}% ===", flush=True)
    if ac != 1:
        print("WARNING: System is NOT on AC power!", flush=True)

    overlay_exe = ruo.EXE_PATH
    if not overlay_exe.is_file():
        overlay_exe = ruo.build_overlay()
    env = fc.sdk_htp_environment(fc.resolve_runtime_sdk()[0])
    fixture_exe = pace_dx11.fixture()
    hwnd = pid = w = h = 0
    title = "(synthetic-only)"
    if not args.synth_only:
        hwnd, pid, w, h, title = find_game_window(args.title)
        print(f"Target game: {title!r} (HWND={hwnd}, PID={pid}, {w}x{h})", flush=True)
        try:
            ct.windll.user32.SwitchToThisWindow(wt.HWND(hwnd), True)
            time.sleep(0.6)
        except Exception:
            pass

    args.out_dir.mkdir(parents=True, exist_ok=True)
    sampler = TelemetrySampler(interval_s=0.5, native_exe=overlay_exe)
    sampler.start()
    sampler.wait_for_first_sample(timeout_s=6.0)

    results: dict[str, object] = {
        "ac_line": ac,
        "battery_pct": pct,
        "game_title": title,
        "game_res": f"{w}x{h}",
        "arms": [],
    }
    arms: list[dict] = results["arms"]  # type: ignore[assignment]

    try:
        if not args.synth_only:
            # Phase 1: Clair Obscur — DX12 Matched Sync vs Vulkan 1.4 Matched Sync (HDR, 1x_384, Neural History 50%)
            beep(880, 140)
            print("\n--- Phase 1: Clair Obscur Matched Sync ABBA (DX12 vs Vulkan, 1x_384 + Neural History 50%) ---", flush=True)
            for tag, pres in (
                ("p1_r1_dx12_sync", "dx12"),
                ("p1_r1_vk_sync", "vulkan"),
                ("p1_r2_vk_sync", "vulkan"),
                ("p1_r2_dx12_sync", "dx12"),
            ):
                arms.append(run_arm(
                    overlay_exe, env, sampler, args.out_dir, hwnd, tag,
                    "1x_384", "sync", pres, ["--neural-history", "50"], args.seconds,
                ))

            # Phase 2: Clair Obscur — GPU Foveation ON vs OFF (Async 2x_512_640 balanced + Sync 1x_512 step)
            beep(988, 140)
            print("\n--- Phase 2: Clair Obscur GPU Foveation (DX12 & Vulkan, Async 2x_512_640->2x_384_640 & Sync 1x_512->1x_448) ---", flush=True)
            p2_arms = [
                ("p2_dx12_async_off", "async", "dx12", "2x_512_640", ["--foveate", "off"], False),
                ("p2_dx12_async_fov", "async", "dx12", "2x_512_640", ["--foveate", "balanced"], True),
                ("p2_vk_async_off", "async", "vulkan", "2x_512_640", ["--foveate", "off"], False),
                ("p2_vk_async_fov", "async", "vulkan", "2x_512_640", ["--foveate", "balanced"], True),
                ("p2_dx12_sync_off", "sync", "dx12", "1x_512", ["--foveate", "off"], False),
                ("p2_dx12_sync_fov", "sync", "dx12", "1x_512", ["--foveate", "step"], True),
                ("p2_vk_sync_off", "sync", "vulkan", "1x_512", ["--foveate", "off"], False),
                ("p2_vk_sync_fov", "sync", "vulkan", "1x_512", ["--foveate", "step"], True),
            ]
            for tag, mode, pres, preset, extra, exp_fov in p2_arms:
                if args.only_sync and mode != "sync":
                    continue
                arms.append(run_arm(
                    overlay_exe, env, sampler, args.out_dir, hwnd, tag,
                    preset, mode, pres, extra, args.synth_seconds,
                    expect_foveated=exp_fov,
                ))

            # Phase 3: Clair Obscur — GPU Neural X-Ray + Look Preset Cinematic + Auto Quality
            if not args.only_sync:
                beep(1046, 140)
                print("\n--- Phase 3: Clair Obscur GPU Neural X-Ray, Look Preset Cinematic & Auto Quality ---", flush=True)
                arms.append(run_arm(
                    overlay_exe, env, sampler, args.out_dir, hwnd, "p3_vk_xray_heat",
                    "1x_640", "async", "vulkan", ["--xray", "heatmap"], args.synth_seconds,
                ))
                arms.append(run_arm(
                    overlay_exe, env, sampler, args.out_dir, hwnd, "p3_dx12_xray_delta",
                    "1x_640", "async", "dx12", ["--xray", "delta"], args.synth_seconds,
                ))
                arms.append(run_arm(
                    overlay_exe, env, sampler, args.out_dir, hwnd, "p3_vk_cinematic_auto",
                    "1x_640", "async", "vulkan", ["--look-preset", "cinematic", "--auto-preset"], args.synth_seconds,
                    expect_auto=True,
                ))

        # Phase 4: 60 FPS 2880x1800 Synthetic Window — HDR & SDR Matched Sync (DX12 vs Vulkan)
        beep(1175, 160)
        print("\n--- Phase 4A: 60 FPS Synthetic HDR (2880x1800) DX12 vs Vulkan Matched Sync ABBA + Foveated ---", flush=True)
        synth_hdr, shwnd = spawn_synth_card(fixture_exe, hdr=True, lifetime=260)
        try:
            for tag, pres, preset, extra, exp_fov in (
                ("p4_hdr_r1_dx12", "dx12", "1x_384", ["--neural-history", "50"], False),
                ("p4_hdr_r1_vk", "vulkan", "1x_384", ["--neural-history", "50"], False),
                ("p4_hdr_r2_vk", "vulkan", "1x_384", ["--neural-history", "50"], False),
                ("p4_hdr_r2_dx12", "dx12", "1x_384", ["--neural-history", "50"], False),
                ("p4_hdr_512_dx12", "dx12", "1x_512", ["--foveate", "off"], False),
                ("p4_hdr_fov_dx12", "dx12", "1x_512", ["--foveate", "step"], True),
                ("p4_hdr_512_vk", "vulkan", "1x_512", ["--foveate", "off"], False),
                ("p4_hdr_fov_vk", "vulkan", "1x_512", ["--foveate", "step"], True),
            ):
                arms.append(run_arm(
                    overlay_exe, env, sampler, args.out_dir, shwnd, tag,
                    preset, "sync", pres, extra, args.synth_seconds, expect_foveated=exp_fov,
                ))
        finally:
            synth_hdr.terminate()
            try:
                synth_hdr.wait(timeout=5)
            except Exception:
                synth_hdr.kill()
            time.sleep(0.8)

        print("\n--- Phase 4B: 60 FPS Synthetic SDR (BGRA8 2880x1800) DX12 vs Vulkan Matched Sync ---", flush=True)
        synth_sdr, sdr_hwnd = spawn_synth_card(fixture_exe, hdr=False, lifetime=120)
        try:
            for tag, pres in (("p4_sdr_dx12", "dx12"), ("p4_sdr_vk", "vulkan")):
                arms.append(run_arm(
                    overlay_exe, env, sampler, args.out_dir, sdr_hwnd, tag,
                    "1x_384", "sync", pres, ["--hdr", "off"], args.synth_seconds,
                ))
        finally:
            synth_sdr.terminate()
            try:
                synth_sdr.wait(timeout=5)
            except Exception:
                synth_sdr.kill()

    finally:
        sampler.stop()
        k32.SetThreadExecutionState(0x80000000)

    out_json = args.out_dir / "summary.json"
    out_json.write_text(json.dumps(results, indent=2), encoding="utf-8")
    issues = [f"{a['tag']}: {a['check_issues']}" for a in arms if a["check_issues"]]
    print(f"\n=== DONE | {len(arms)} arms saved to {out_json} | issues={len(issues)} ===", flush=True)
    for iss in issues:
        print("  ISSUE:", iss, flush=True)
    beep_done()
    return 0 if not issues else 1


if __name__ == "__main__":
    raise SystemExit(main())
