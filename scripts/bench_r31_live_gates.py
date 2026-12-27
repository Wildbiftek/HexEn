"""Fire-and-Forget Live AC Gate Suite for HexEn r31 Promotions (Tests A, B1, B2, C).

Runs the 3 recommended live AC validation gates on unlocked AC power with real
SoC/GPU/NPU/SYSTEM power rail telemetry and winsound phase/completion beeps:

  Test A (Heavy-3D Sync Gate — decides Auto + Sync -> Vulkan default):
    Mirrored ABBA (4x16s) on target game (default: Clair Obscur) with
    --sync --sync-player --preset 1x_384 --neural-history 50:
    DX12 Matched Sync vs Vulkan 1.4 Matched Sync, plus 2 Foveated 1x_512->448 arms
    (and optional Vulkan Sync --vk-sync-ion-lift probe).

  Test B1 (Vulkan Tier-1 Contention Gate on Sub-40 FPS Heavy 3D):
    Mirrored ABBA (4x16s) Async 1x_640 on target game:
    Vulkan --no-vk-adaptive-contention vs default Tier-1-capped --vk-adaptive-contention.

  Test B2 (Vulkan Framewarp Eyeball + Fill Cadence Check under <40 W SoC):
    2x16s Async 1x_640 on target game (or 30-40 FPS scene under 40 W SoC):
    Vulkan --no-vk-framewarp vs --vk-framewarp while panning slowly.

  Test C (Optional — Sync Thermal 1/2-Rate Power Savings Gate on Hot 60 FPS Game):
    Mirrored ABBA (4x20s) in Sync while Hot (>= 48 W SoC):
    --sync-thermal-action vs --no-sync-thermal-action.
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

from scripts import bench_overnight_ac as bo
from scripts import fidelity_control as fc
from scripts import run_universal_overlay as ro
from scripts.benchmark_sustained_session import TelemetrySampler, window_power


def _beep_phase(idx: int) -> None:
    freqs = (784, 880, 988, 1046, 1175)
    bo.beep(freqs[idx % len(freqs)], 160)
    time.sleep(0.06)
    bo.beep(freqs[(idx + 1) % len(freqs)], 160)


def _run_extended_arm(
    overlay_exe: Path,
    env: dict[str, str],
    sampler: TelemetrySampler,
    work_dir: Path,
    hwnd: int,
    tag: str,
    preset: str,
    mode: str,
    presentation: str,
    extra_args: list[str],
    seconds: int,
    expect_foveated: bool = False,
) -> dict:
    row = bo.run_arm(
        overlay_exe, env, sampler, work_dir, hwnd, tag,
        preset, mode, presentation, extra_args, seconds,
        expect_foveated=expect_foveated,
    )
    sess = json.loads((work_dir / f"{tag}.json").read_text(encoding="utf-8"))
    fw = sess.get("vk_framewarp_stats") or {}
    vc = sess.get("vk_contention_stats") or {}
    tg = sess.get("thermal_guard_state") or {}
    ov = sess.get("overall") or {}
    dur = float(ov.get("duration_s") or 0.0)
    real_p = int(ov.get("overlay_presents_ok") or 0)
    fills_ok = int(fw.get("fills_presented") or 0)
    row["fills_presented"] = fills_ok
    row["fills_failed"] = int(fw.get("fills_failed") or 0)
    row["eff_disp_fps"] = round(((real_p + fills_ok) / dur), 2) if dur > 0 else row["disp_fps"]
    row["vk_cont_tiers"] = [
        int(vc.get("frames_tier0") or 0),
        int(vc.get("frames_tier1") or 0),
        int(vc.get("frames_tier2") or 0),
    ] if vc else None
    row["tier2_fps_blocked"] = int(vc.get("tier2_fps_blocked") or 0) if vc else 0
    row["thermal_state"] = tg.get("state")
    return row


def _mean(rows: list[dict], key: str) -> float | None:
    vals = [float(r[key]) for r in rows if r.get(key) is not None]
    return round(statistics.mean(vals), 2) if vals else None


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--only", choices=("all", "a", "b1", "b2", "c"), default="all",
                    help="Which live AC gate test(s) to run (default: all -> A, B1, B2)")
    ap.add_argument("--title", default="Clair Obscur", help="Target game window title substring")
    ap.add_argument("--seconds", type=int, default=16, help="Duration per arm for Tests A / B1 / B2")
    ap.add_argument("--c-seconds", type=int, default=20, help="Duration per arm for Test C")
    ap.add_argument("--preset-c", default="1x_384", help="Preset for Test C (60 FPS Hot Sync game)")
    ap.add_argument("--test-vk-sync-ion", action="store_true",
                    help="Also add 2 extra Test A arms testing opt-in --vk-sync-ion-lift under high GPU clocks")
    ap.add_argument("--out-dir", type=Path, default=ROOT / "results" / "probes" / "r31_live_gates")
    args = ap.parse_args()

    k32 = ct.windll.kernel32
    k32.SetThreadExecutionState(0x80000003)  # ES_CONTINUOUS | ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED

    ac, pct = bo.check_ac_power()
    print(f"=== HexEn r31 Live AC Gate Suite | AC={ac} Battery={pct}% | only={args.only} ===", flush=True)
    if ac != 1:
        print("WARNING: System is NOT on AC power!", flush=True)

    overlay_exe = ro.EXE_PATH
    if not overlay_exe.is_file():
        overlay_exe = ro.build_overlay()
    env = fc.sdk_htp_environment(fc.resolve_runtime_sdk()[0])
    hwnd, pid, w, h, title = bo.find_game_window(args.title)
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

    report: dict[str, object] = {
        "ac_line": ac,
        "battery_pct": pct,
        "game_title": title,
        "game_res": f"{w}x{h}",
        "tests": {},
    }
    tests_out: dict[str, object] = report["tests"]  # type: ignore[assignment]

    try:
        if args.only in ("all", "a"):
            _beep_phase(0)
            print("\n=== TEST A: Heavy-3D Sync Gate (ABBA DX12 vs Vulkan 1x_384 + NH50% + Foveated 512->448) ===", flush=True)
            a_rows = []
            for tag, pres in (
                ("a_r1_dx12_384", "dx12"),
                ("a_r1_vk_384", "vulkan"),
                ("a_r2_vk_384", "vulkan"),
                ("a_r2_dx12_384", "dx12"),
            ):
                a_rows.append(_run_extended_arm(
                    overlay_exe, env, sampler, args.out_dir, hwnd, tag,
                    "1x_384", "sync", pres, ["--neural-history", "50"], args.seconds,
                ))
            for tag, pres in (("a_fov_dx12_512", "dx12"), ("a_fov_vk_512", "vulkan")):
                a_rows.append(_run_extended_arm(
                    overlay_exe, env, sampler, args.out_dir, hwnd, tag,
                    "1x_512", "sync", pres, ["--foveate", "step"], args.seconds, expect_foveated=True,
                ))
            if args.test_vk_sync_ion:
                for tag, extra in (("a_vk384_noion", ["--no-vk-sync-ion-lift"]), ("a_vk384_ion", ["--vk-sync-ion-lift"])):
                    a_rows.append(_run_extended_arm(
                        overlay_exe, env, sampler, args.out_dir, hwnd, tag,
                        "1x_384", "sync", "vulkan", extra, args.seconds,
                    ))
            dx_a = [r for r in a_rows if r["tag"].startswith("a_r") and r["presentation"] == "dx12"]
            vk_a = [r for r in a_rows if r["tag"].startswith("a_r") and r["presentation"] == "vulkan"]
            vk_faults = sum(int(r["vk_faults"]) for r in vk_a) + sum(int(r["vk_failed"]) for r in vk_a)
            dx_fresh, vk_fresh = _mean(dx_a, "fresh_s") or 0.0, _mean(vk_a, "fresh_s") or 0.0
            dx_age95, vk_age95 = _mean(dx_a, "age_p95_ms") or 0.0, _mean(vk_a, "age_p95_ms") or 0.0
            dx_gap95, vk_gap95 = _mean(dx_a, "gap_p95_ms") or 0.0, _mean(vk_a, "gap_p95_ms") or 0.0
            a_pass = (vk_faults == 0) and (vk_fresh >= dx_fresh) and (vk_age95 <= dx_age95) and (vk_gap95 <= dx_gap95)
            tests_out["test_a"] = {
                "pass_promote_auto_vk_sync": a_pass,
                "dx12_mean": {"fresh_s": dx_fresh, "age95_ms": dx_age95, "gap95_ms": dx_gap95, "soc_w": _mean(dx_a, "soc_w")},
                "vk_mean": {"fresh_s": vk_fresh, "age95_ms": vk_age95, "gap95_ms": vk_gap95, "soc_w": _mean(vk_a, "soc_w"), "faults": vk_faults},
                "rows": a_rows,
            }
            print(f"  -> Test A Verdict: {'PASS (Auto+Sync -> Vulkan)' if a_pass else 'HOLD (keep DX12 default or load-aware)'} | "
                  f"DX12 fresh={dx_fresh:.2f} age95={dx_age95:.1f} gap95={dx_gap95:.1f} vs "
                  f"VK fresh={vk_fresh:.2f} age95={vk_age95:.1f} gap95={vk_gap95:.1f} faults={vk_faults}", flush=True)

        if args.only in ("all", "b1"):
            _beep_phase(1)
            print("\n=== TEST B1: Vulkan Tier-1 Contention Gate (Async 1x_640 ABBA: OFF vs Tier-1-capped ON) ===", flush=True)
            b1_rows = []
            for tag, extra in (
                ("b1_r1_vk_off", ["--no-vk-adaptive-contention"]),
                ("b1_r1_vk_on", ["--vk-adaptive-contention"]),
                ("b1_r2_vk_on", ["--vk-adaptive-contention"]),
                ("b1_r2_vk_off", ["--no-vk-adaptive-contention"]),
            ):
                b1_rows.append(_run_extended_arm(
                    overlay_exe, env, sampler, args.out_dir, hwnd, tag,
                    "1x_640", "async", "vulkan", extra, args.seconds,
                ))
            off_b = [r for r in b1_rows if r["tag"].endswith("_off")]
            on_b = [r for r in b1_rows if r["tag"].endswith("_on")]
            off_fps, on_fps = _mean(off_b, "disp_fps") or 0.0, _mean(on_b, "disp_fps") or 0.0
            off_age, on_age = _mean(off_b, "age_p95_ms") or 0.0, _mean(on_b, "age_p95_ms") or 0.0
            off_gap, on_gap = _mean(off_b, "gap_p95_ms") or 0.0, _mean(on_b, "gap_p95_ms") or 0.0
            t2_frames = sum((r["vk_cont_tiers"][2] if r["vk_cont_tiers"] else 0) for r in on_b)
            t2_blk = sum(int(r["tier2_fps_blocked"]) for r in on_b)
            b1_pass = (on_fps >= off_fps - 0.5) and (on_age <= off_age + 5.0)
            tests_out["test_b1"] = {
                "pass": b1_pass,
                "off_mean": {"disp_fps": off_fps, "age95_ms": off_age, "gap95_ms": off_gap},
                "on_mean": {"disp_fps": on_fps, "age95_ms": on_age, "gap95_ms": on_gap, "tier2_frames": t2_frames, "tier2_fps_blocked": t2_blk},
                "rows": b1_rows,
            }
            print(f"  -> Test B1 Verdict: {'PASS' if b1_pass else 'CHECK'} | "
                  f"OFF fps={off_fps:.2f} age95={off_age:.1f} gap95={off_gap:.1f} vs "
                  f"ON fps={on_fps:.2f} age95={on_age:.1f} gap95={on_gap:.1f} T2={t2_frames} blk={t2_blk}", flush=True)

        if args.only in ("all", "b2"):
            _beep_phase(2)
            print("\n=== TEST B2: Vulkan Framewarp Eyeball Check (<40 W SoC, pan slowly during both arms!) ===", flush=True)
            b2_rows = []
            for tag, extra in (
                ("b2_vk_fw_off", ["--no-vk-framewarp"]),
                ("b2_vk_fw_on", ["--vk-framewarp"]),
            ):
                b2_rows.append(_run_extended_arm(
                    overlay_exe, env, sampler, args.out_dir, hwnd, tag,
                    "1x_640", "async", "vulkan", extra, args.seconds,
                ))
            on_fw = b2_rows[1]
            b2_pass = (on_fw["fills_presented"] > 0) and (on_fw["fills_failed"] == 0) and (on_fw["vk_faults"] == 0)
            tests_out["test_b2"] = {"pass_telemetry": b2_pass, "rows": b2_rows}
            print(f"  -> Test B2 Telemetry: {'PASS' if b2_pass else 'CHECK'} | "
                  f"fills={on_fw['fills_presented']} fail={on_fw['fills_failed']} "
                  f"game={on_fw['game_fps']} -> eff_disp={on_fw['eff_disp_fps']} SoC={on_fw['soc_w']}W", flush=True)

        if args.only == "c":
            _beep_phase(3)
            print("\n=== TEST C: Sync Hot Thermal Action Power Savings ABBA (>= 48 W SoC, 60 FPS game) ===", flush=True)
            c_rows = []
            for tag, extra in (
                ("c_r1_action_on", ["--sync-thermal-action"]),
                ("c_r1_action_off", ["--no-sync-thermal-action"]),
                ("c_r2_action_off", ["--no-sync-thermal-action"]),
                ("c_r2_action_on", ["--sync-thermal-action"]),
            ):
                c_rows.append(_run_extended_arm(
                    overlay_exe, env, sampler, args.out_dir, hwnd, tag,
                    args.preset_c, "sync", "auto", extra, args.c_seconds,
                ))
            on_c = [r for r in c_rows if r["tag"].endswith("_on")]
            off_c = [r for r in c_rows if r["tag"].endswith("_off")]
            on_w, off_w = _mean(on_c, "soc_w"), _mean(off_c, "soc_w")
            delta_w = round((off_w - on_w), 2) if (on_w is not None and off_w is not None) else None
            tests_out["test_c"] = {
                "on_soc_w": on_w, "off_soc_w": off_w, "savings_w": delta_w,
                "on_fresh_s": _mean(on_c, "fresh_s"), "off_fresh_s": _mean(off_c, "fresh_s"),
                "rows": c_rows,
            }
            print(f"  -> Test C Summary: ON SoC={on_w}W vs OFF SoC={off_w}W (savings={delta_w}W)", flush=True)
    finally:
        sampler.stop()
        k32.SetThreadExecutionState(0x80000000)

    out_json = args.out_dir / f"summary_{args.only}.json"
    out_json.write_text(json.dumps(report, indent=2), encoding="utf-8")
    print(f"\n=== DONE | Saved -> {out_json} ===", flush=True)
    bo.beep_done()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
