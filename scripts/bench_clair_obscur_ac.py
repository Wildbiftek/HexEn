"""Fire-and-Forget Real-Game AC Validation Suite for Clair Obscur: Expedition 33.

Runs all pending live real-game AC tests automatically against an already-open
Clair Obscur window with winsound.Beep audio cues and real SoC/GPU/NPU/SYSTEM
power rail sampling:
  Phase 0 : Native game baseline watts (10s, zero HexEn overlay running)
  Phase 1 : Mirrored ABBA (x2, 16s/arm) — dx12_legacy_640, dx12_opt_640,
            dx12_opt_320_384 (R30 Test 1), vk_default_640, vk_adapt_640
  Phase 2 : Opt-in checks (14s/arm) — vk_gmem_640, dx12_opt_dj_640
  Phase 3 : R31 Vulkan --flow-steps=record & --flow-steps=gpu --flow-catchup (16s/arm)
  Phase 4 : Real-game Framewarp check — dx12_framewarp vs vk_framewarp (16s/arm)
  Phase 5 : R30 Test 4 — Injected Vulkan faults (timeout, device_lost, present_fail)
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
from scripts import run_universal_overlay as ruo
from scripts.benchmark_sustained_session import TelemetrySampler, window_power


def beep_phase() -> None:
    try:
        winsound.Beep(880, 140)
    except Exception:
        pass


def beep_motion() -> None:
    try:
        winsound.Beep(880, 130)
        time.sleep(0.06)
        winsound.Beep(1175, 180)
    except Exception:
        pass


def beep_fault() -> None:
    try:
        winsound.Beep(660, 120)
        time.sleep(0.06)
        winsound.Beep(990, 140)
    except Exception:
        pass


def beep_done() -> None:
    try:
        for f, d in ((659, 130), (880, 130), (1318, 260)):
            winsound.Beep(f, d)
            time.sleep(0.05)
    except Exception:
        pass


def desktop_state() -> tuple[bool, str]:
    u32 = ct.windll.user32
    hd = u32.OpenInputDesktop(0, False, 1)
    locked = (hd == 0)
    if hd:
        u32.CloseDesktop(hd)
    fg = u32.GetForegroundWindow()
    buf = ct.create_unicode_buffer(256)
    u32.GetWindowTextW(fg, buf, 256)
    return locked, buf.value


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
        raise RuntimeError(f"Could not find visible game window matching {needle!r}")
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
    extra_args: list[str],
    seconds: int,
    allow_fault: bool = False,
) -> dict:
    if not ct.windll.user32.IsWindow(ct.c_void_p(hwnd)):
        raise RuntimeError(f"Target game window HWND={hwnd} disappeared before {tag}")

    log_json = work_dir / f"{tag}.json"
    stderr_log = work_dir / f"{tag}.stderr.log"
    log_json.unlink(missing_ok=True)

    cmd = [
        str(overlay_exe),
        "--config", str(fc.bundle("b")),
        "--hwnd", str(hwnd),
        "--always-visible", "--no-prefs", "--hide-menu", "--no-auto-preset",
        "--threads", "8", "--async", "--local-motion", "--capture", "wgc",
        "--preset", preset, "--no-share-cpu",
        "--session-seconds", str(seconds),
        "--session-log", str(log_json),
        *extra_args,
    ]
    t0 = time.monotonic()
    with stderr_log.open("wb") as errf:
        proc = subprocess.run(cmd, cwd=ROOT, env=env, stdout=subprocess.DEVNULL, stderr=errf, timeout=seconds + 50)
    elapsed = time.monotonic() - t0
    if proc.returncode != 0:
        tail = stderr_log.read_text(encoding="utf-8", errors="ignore")[-1200:]
        raise RuntimeError(f"overlay exited {proc.returncode} on {tag}:\n{tail}")

    time.sleep(0.6)
    sess = json.loads(log_json.read_text(encoding="utf-8"))
    ov = sess.get("overall") or {}
    ah = sess.get("async_handoff") or {}
    hyb = sess.get("hybrid") or {}
    rc = sess.get("renderer_counts") or {}
    vk_dir = hyb.get("vk_direct") or {}
    vk_cont = sess.get("vk_contention_stats") or {}
    vk_rec = sess.get("vk_recovery") or {}
    vk_fw = sess.get("vk_framewarp_stats") or {}
    mot = (ah.get("motion_telemetry") or {}).get("flow_steps") or {}

    dur = float(ov.get("duration_s") or 0.0)
    presents = int(ov.get("overlay_presents_ok") or 0)
    disp_fps = (presents / dur) if dur > 0 else 0.0

    stages = hyb.get("vk_dx_stages") or []
    vk_gpu_med = None
    if stages and len(stages) > 10:
        totals = sorted(float(s[3]) for s in stages[6:] if len(s) >= 4 and float(s[3]) > 0.0)
        if totals:
            vk_gpu_med = totals[len(totals) // 2]

    rails = {}
    win = sess.get("wall_window_epoch_ms")
    if win and len(win) == 2:
        wp = window_power(sampler.snapshot_samples(), win)
        rails = {k: round(float(v["mean_w"]), 2) for k, v in wp.items() if isinstance(v, dict) and "mean_w" in v}

    pwr = sess.get("power_source") or {}
    row = {
        "tag": tag,
        "preset": preset,
        "presentation": sess.get("presentation"),
        "wall_s": round(elapsed, 2),
        "duration_s": round(dur, 2),
        "resolution": sess.get("resolution"),
        "ac_line": pwr.get("ac_line_status"),
        "disp_fps": round(disp_fps, 2),
        "game_fps": round(float(ov.get("game_fps_avg") or 0.0), 2),
        "fresh_s": round(float(ov.get("fresh_corrections_per_s") or 0.0), 2),
        "fresh_total": int(ov.get("fresh_corrections") or 0),
        "gap_p50_ms": round(float(ov.get("overlay_gap_p50_ms") or 0.0), 2),
        "gap_p95_ms": round(float(ov.get("overlay_gap_p95_ms") or 0.0), 2),
        "gap_max_ms": round(float(ov.get("overlay_gap_max_ms") or 0.0), 2),
        "gap_over25": int(ov.get("overlay_gaps_over_25ms") or 0),
        "gap_over100": int(ov.get("overlay_gaps_over_100ms") or 0),
        "age_p50_ms": round(float(ov.get("correction_age_p50_ms") or 0.0), 2),
        "age_p95_ms": round(float(ov.get("correction_age_p95_ms") or 0.0), 2),
        "qnn_p50_ms": round(float(ah.get("executed_qnn_ms_med") or 0.0), 2),
        "prod_cpu_ms": round(float(ah.get("producer_thread_cpu_ms_per_effect") or 0.0), 2),
        "ion_lifted": int(ah.get("vk_ion_lifted_frames") or 0),
        "published": int(ah.get("fresh_effects_published") or 0),
        "dx12_frames": int(rc.get("dx12") or 0),
        "dx11_frames": int(rc.get("dx11_hybrid") or 0),
        "vk_frames": int(vk_dir.get("frames") or 0),
        "vk_proxy_early": int(vk_dir.get("proxy_early") or 0),
        "vk_proxy_piggy": int(vk_dir.get("proxy_piggybacked") or 0),
        "vk_gpu_p50_ms": round(vk_gpu_med, 3) if vk_gpu_med is not None else None,
        "vk_cont_tiers": [
            int(vk_cont.get("frames_tier0") or 0),
            int(vk_cont.get("frames_tier1") or 0),
            int(vk_cont.get("frames_tier2") or 0),
        ] if vk_cont else None,
        "vk_cont_up_down": [
            int(vk_cont.get("transitions_up") or 0),
            int(vk_cont.get("transitions_down") or 0),
        ] if vk_cont else None,
        "vk_recovery": {
            "total_faults": int(vk_rec.get("total_faults") or 0),
            "last_kind": vk_rec.get("last_kind"),
            "fence_stalls_recovered": int(vk_rec.get("fence_stalls_recovered") or 0),
            "present_rebuilds_total": int(vk_rec.get("present_rebuilds_total") or 0),
            "vk_suspended": bool(vk_rec.get("vk_suspended")),
        } if vk_rec else None,
        "flow_steps": {
            "mode": mot.get("mode"),
            "backend": mot.get("backend"),
            "steps_recorded": int(mot.get("steps_recorded") or 0),
            "step_accept_rate": round(float(mot.get("step_accept_rate") or 0.0), 4),
            "chain_color_ok_rate": round(float(mot.get("chain_color_ok_rate") or 0.0), 4),
            "chain_proposals_total": int(mot.get("chain_proposals_total") or 0),
            "chain_proposals_color_ok": int(mot.get("chain_proposals_color_ok") or 0),
            "chain_triggers": int(mot.get("chain_triggers") or 0),
            "step_ms_p50": round(float(mot.get("step_ms_p50") or 0.0), 3),
            "step_ms_p95": round(float(mot.get("step_ms_p95") or 0.0), 3),
        } if mot.get("mode") not in (None, "off") else None,
        "vk_framewarp": {
            "opportunities": int(vk_fw.get("opportunities") or 0),
            "fills_presented": int(vk_fw.get("fills_presented") or 0),
            "fills_failed": int(vk_fw.get("fills_failed") or 0),
            "veto_power": int(vk_fw.get("veto_power") or 0),
            "veto_cadence": int(vk_fw.get("veto_cadence") or 0),
            "veto_budget": int(vk_fw.get("veto_budget") or 0),
            "veto_motion": int(vk_fw.get("veto_motion") or 0),
            "veto_cooldown": int(vk_fw.get("veto_cooldown") or 0),
        } if vk_fw else None,
        "dx12_slip_presents": int(hyb.get("slip_presents") or 0),
        "dx12_slip_skipped": int(hyb.get("slip_skipped") or 0),
        "soc_w": rails.get("SOC"),
        "gpu_w": rails.get("GPU"),
        "npu_w": rails.get("NPU"),
        "sys_w": rails.get("SYSTEM"),
    }
    if not allow_fault and row["vk_recovery"] and row["vk_recovery"]["total_faults"] > 0:
        print(f"  [WARN] unexpected Vulkan fault on {tag}: {row['vk_recovery']}", flush=True)
    return row


def summarize_abba(rows: list[dict], arm_order: list[str]) -> list[dict]:
    out = []
    for name in arm_order:
        rs = [r for r in rows if r["arm"] == name]
        if not rs:
            continue
        def _mean(k: str) -> float | None:
            vals = [float(r[k]) for r in rs if r.get(k) is not None]
            return round(statistics.mean(vals), 2) if vals else None
        out.append({
            "arm": name,
            "preset": rs[0]["preset"],
            "rounds": len(rs),
            "disp_fps": _mean("disp_fps"),
            "disp_fps_rounds": [r["disp_fps"] for r in rs],
            "game_fps": _mean("game_fps"),
            "fresh_s": _mean("fresh_s"),
            "fresh_s_rounds": [r["fresh_s"] for r in rs],
            "gap_p95_ms": _mean("gap_p95_ms"),
            "age_p95_ms": _mean("age_p95_ms"),
            "qnn_p50_ms": _mean("qnn_p50_ms"),
            "prod_cpu_ms": _mean("prod_cpu_ms"),
            "ion_lifted": sum(r["ion_lifted"] for r in rs),
            "published": sum(r["published"] for r in rs),
            "vk_proxy_early": sum(r["vk_proxy_early"] for r in rs),
            "vk_proxy_piggy": sum(r["vk_proxy_piggy"] for r in rs),
            "vk_cont_tiers": [sum(r["vk_cont_tiers"][i] for r in rs) for i in range(3)] if rs[0].get("vk_cont_tiers") else None,
            "soc_w": _mean("soc_w"),
            "gpu_w": _mean("gpu_w"),
            "npu_w": _mean("npu_w"),
            "sys_w": _mean("sys_w"),
        })
    return out


def main() -> int:
    ap = argparse.ArgumentParser(description="Fire-and-forget Clair Obscur AC validation suite")
    ap.add_argument("--title", default="Clair Obscur")
    ap.add_argument("--abba-seconds", type=int, default=16)
    ap.add_argument("--rounds", type=int, default=2)
    ap.add_argument("--only-remaining", action="store_true", help="Run only Phase 4 (Framewarp) and Phase 5 (Vulkan fault injection)")
    ap.add_argument("--out", type=Path, default=ROOT / "results" / "probes" / "dx12_vs_vulkan" / "clair_obscur_ac_suite.json")
    args = ap.parse_args()

    # Keep screen awake during unattended real-game benchmark, restore on exit
    k32 = ct.windll.kernel32
    k32.SetThreadExecutionState(0x80000003)  # ES_CONTINUOUS | ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED

    locked, fg = desktop_state()
    state_label = "locked, AC" if locked else "unlocked, AC"
    hwnd, pid, w, h, full_title = find_game_window(args.title)
    print(f"[clair-ac] desktop={state_label} (fg={fg!r}) target={full_title!r} hwnd={hwnd} pid={pid} size={w}x{h}", flush=True)
    if locked:
        k32.SetThreadExecutionState(0x80000000)
        raise RuntimeError("Desktop is locked; cannot run live real-game suite.")

    overlay_exe = ruo.EXE_PATH
    if not overlay_exe.is_file():
        k32.SetThreadExecutionState(0x80000000)
        raise RuntimeError(f"Missing overlay binary: {overlay_exe}")
    env = fc.sdk_htp_environment(fc.resolve_runtime_sdk()[0])

    work_dir = args.out.parent / f"clair_run_{int(time.time())}"
    work_dir.mkdir(parents=True, exist_ok=True)

    sampler = TelemetrySampler(interval_s=0.5, native_exe=overlay_exe)
    sampler.start()
    sampler.wait_for_first_sample(timeout_s=6.0)

    report: dict = {
        "desktop_state": state_label,
        "game_title": full_title,
        "game_resolution": [w, h],
        "abba_seconds": args.abba_seconds,
        "rounds": args.rounds,
        "phases": {},
    }

    try:
        abba_summary = []
        if not args.only_remaining:
            # Phase 0: Native game baseline power (10s, zero HexEn running)
            beep_phase()
            print("\n=== PHASE 0: Native Clair Obscur Baseline Power (10s, no overlay) ===", flush=True)
            ep0 = time.time_ns() / 1e6
            time.sleep(10.0)
            ep1 = time.time_ns() / 1e6
            time.sleep(0.6)
            wp0 = window_power(sampler.snapshot_samples(), [ep0, ep1])
            base_rails = {k: round(float(v["mean_w"]), 2) for k, v in wp0.items() if isinstance(v, dict) and "mean_w" in v}
            report["phases"]["native_baseline_power"] = base_rails
            print(f"  native_baseline_power: {base_rails}", flush=True)

            # Phase 1: Core Mirrored ABBA (DX12 legacy vs DX12 opt vs 2x_320_384 vs Vulkan default vs Vulkan adapt)
            beep_phase()
            print("\n=== PHASE 1: Core Mirrored ABBA (DX12 legacy/opt/320_384 vs Vulkan default/adapt) ===", flush=True)
            abba_arms = [
                ("dx12_legacy_640", "1x_640", ["--presentation", "dx12", "--no-framewarp", "--no-dx12-compute-flow", "--no-dx12-render-pass"]),
                ("dx12_opt_640", "1x_640", ["--presentation", "dx12", "--no-framewarp"]),
                ("dx12_opt_320_384", "2x_320_384", ["--presentation", "dx12", "--no-framewarp"]),
                ("vk_default_640", "1x_640", ["--presentation", "vulkan"]),
                ("vk_adapt_640", "1x_640", ["--presentation", "vulkan", "--vk-adaptive-contention"]),
            ]
            abba_rows = []
            for rnd in range(args.rounds):
                seq = abba_arms if (rnd % 2 == 0) else list(reversed(abba_arms))
                for name, preset, extra in seq:
                    tag = f"p1_r{rnd}_{name}"
                    print(f"  -> {tag} ...", flush=True)
                    r = run_arm(overlay_exe, env, sampler, work_dir, hwnd, tag, preset, extra, args.abba_seconds)
                    r["arm"] = name
                    r["round"] = rnd
                    abba_rows.append(r)
                    print(
                        f"     disp={r['disp_fps']:.2f} game={r['game_fps']:.2f} fresh={r['fresh_s']:.2f}/s "
                        f"gap95={r['gap_p95_ms']:.1f}ms age95={r['age_p95_ms']:.1f}ms ion={r['ion_lifted']}/{r['published']} "
                        f"soc={r['soc_w']}W gpu={r['gpu_w']}W npu={r['npu_w']}W tiers={r['vk_cont_tiers']}",
                        flush=True,
                    )
            abba_summary = summarize_abba(abba_rows, [a[0] for a in abba_arms])
            report["phases"]["core_abba"] = {"summary": abba_summary, "rows": abba_rows}

            # Phase 2: Opt-in checks (Full-GMEM Vulkan & DX12 defer-join + host-grid)
            beep_phase()
            print("\n=== PHASE 2: Opt-In Mode Checks (vk_gmem_640 & dx12_opt_dj_640) ===", flush=True)
            opt_rows = []
            for name, preset, extra in (
                ("vk_gmem_640", "1x_640", ["--presentation", "vulkan", "--vk-piggyback-proxy"]),
                ("dx12_opt_dj_640", "1x_640", ["--presentation", "dx12", "--no-framewarp", "--dx12-defer-join", "--dx12-host-grid"]),
            ):
                print(f"  -> p2_{name} ...", flush=True)
                r = run_arm(overlay_exe, env, sampler, work_dir, hwnd, f"p2_{name}", preset, extra, 14)
                r["arm"] = name
                opt_rows.append(r)
                print(
                    f"     disp={r['disp_fps']:.2f} game={r['game_fps']:.2f} fresh={r['fresh_s']:.2f}/s "
                    f"gap95={r['gap_p95_ms']:.1f}ms age95={r['age_p95_ms']:.1f}ms ion={r['ion_lifted']}/{r['published']} "
                    f"soc={r['soc_w']}W gpu={r['gpu_w']}W piggy={r['vk_proxy_piggy']}",
                    flush=True,
                )
            report["phases"]["opt_in_modes"] = opt_rows

            # Phase 3: R31 Vulkan Flow Steps live audit (double beep — optional camera pan!)
            beep_motion()
            print("\n=== PHASE 3: R31 Vulkan --flow-steps=record & --flow-steps=gpu --flow-catchup ===", flush=True)
            flow_rows = []
            for name, extra in (
                ("vk_flow_record", ["--presentation", "vulkan", "--vk-adaptive-contention", "--flow-steps=record"]),
                ("vk_flow_gpu_catchup", ["--presentation", "vulkan", "--vk-adaptive-contention", "--flow-steps=gpu", "--flow-catchup"]),
            ):
                print(f"  -> p3_{name} ...", flush=True)
                r = run_arm(overlay_exe, env, sampler, work_dir, hwnd, f"p3_{name}", "1x_640", extra, 16)
                r["arm"] = name
                flow_rows.append(r)
                print(
                    f"     disp={r['disp_fps']:.2f} fresh={r['fresh_s']:.2f}/s gap95={r['gap_p95_ms']:.1f}ms "
                    f"soc={r['soc_w']}W flow_steps={r['flow_steps']}",
                    flush=True,
                )
            report["phases"]["r31_flow_steps"] = flow_rows

        # Phase 4: Real-Game Framewarp Duel (double beep — optional camera pan!)
        beep_motion()
        print("\n=== PHASE 4: Real-Game Framewarp (DX12 Slipstream vs Zero-History Vulkan Framewarp) ===", flush=True)
        fw_rows = []
        for name, extra in (
            ("dx12_framewarp", ["--presentation", "dx12", "--framewarp-auto"]),
            ("vk_framewarp", ["--presentation", "vulkan", "--vk-adaptive-contention", "--vk-framewarp"]),
        ):
            print(f"  -> p4_{name} ...", flush=True)
            r = run_arm(overlay_exe, env, sampler, work_dir, hwnd, f"p4_{name}", "1x_640", extra, 16)
            r["arm"] = name
            fw_rows.append(r)
            print(
                f"     disp={r['disp_fps']:.2f} game={r['game_fps']:.2f} fresh={r['fresh_s']:.2f}/s "
                f"gap95={r['gap_p95_ms']:.1f}ms soc={r['soc_w']}W dx12_fills={r['dx12_slip_presents']} vk_fw={r['vk_framewarp']}",
                flush=True,
            )
        report["phases"]["framewarp"] = fw_rows

        # Phase 5: R30 Test 4 — Injected Vulkan Fault Recovery (3 fault types)
        beep_fault()
        print("\n=== PHASE 5: R30 Test 4 — Injected Vulkan Fault Recovery (timeout, device_lost, present_fail) ===", flush=True)
        fault_rows = []
        for kind in ("timeout", "device_lost", "present_fail"):
            tag = f"p5_vk_fault_{kind}"
            print(f"  -> {tag} ...", flush=True)
            r = run_arm(
                overlay_exe, env, sampler, work_dir, hwnd, tag, "1x_640",
                ["--presentation", "vulkan", "--inject-vk-fault", f"{kind}:1:35"], 11, allow_fault=True,
            )
            r["fault_injected"] = kind
            fault_rows.append(r)
            print(
                f"     disp={r['disp_fps']:.2f} gapMax={r['gap_max_ms']:.1f}ms dx12={r['dx12_frames']} "
                f"vk={r['vk_frames']} dx11={r['dx11_frames']} rec={r['vk_recovery']}",
                flush=True,
            )
        report["phases"]["vk_fault_recovery"] = fault_rows

        # Compute automatic pass/fail grades
        by_arm = {s["arm"]: s for s in abba_summary}
        grades = {}
        if "dx12_opt_640" in by_arm and "dx12_opt_320_384" in by_arm:
            a640, a384 = by_arm["dx12_opt_640"], by_arm["dx12_opt_320_384"]
            fresh_ratio = (a640["fresh_s"] / a384["fresh_s"]) if a384["fresh_s"] else 0.0
            age_delta = a640["age_p95_ms"] - a384["age_p95_ms"]
            w_delta = (a640["soc_w"] - a384["soc_w"]) if (a640["soc_w"] and a384["soc_w"]) else None
            grades["r30_test1_640_vs_320_384"] = {
                "fresh_ratio": round(fresh_ratio, 3),
                "age_p95_delta_ms": round(age_delta, 2),
                "soc_w_delta": round(w_delta, 2) if w_delta is not None else None,
                "pass_fresh_ge_85pct": fresh_ratio >= 0.85,
                "pass_age_within_20ms": age_delta <= 20.0,
                "pass_watts_within_1_5w": (w_delta <= 1.5) if w_delta is not None else None,
            }
        grades["r30_test4_vk_faults_all_clean"] = all(
            (r["vk_recovery"] and (
                (r["fault_injected"] == "present_fail" and r["vk_recovery"]["present_rebuilds_total"] >= 1 and r["vk_frames"] > 50)
                or (r["fault_injected"] != "present_fail" and r["vk_recovery"]["total_faults"] >= 1 and r["dx12_frames"] > 50)
            ))
            for r in fault_rows
        )
        report["grades"] = grades

    finally:
        sampler.stop()
        k32.SetThreadExecutionState(0x80000000)

    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text(json.dumps(report, indent=2), encoding="utf-8")

    if "core_abba" in report["phases"]:
        print("\n=== PHASE 1 MIRRORED ABBA SUMMARY (Clair Obscur, unlocked AC, x2) ===")
        hdr = f"{'Arm':18s} {'DispFPS':>8s} {'GameFPS':>8s} {'Fresh/s':>8s} {'Gap95':>8s} {'Age95':>8s} {'ION%':>6s} {'SoC W':>6s} {'GPU W':>6s} {'NPU W':>6s}"
        print(hdr)
        print("-" * len(hdr))
        for s in report["phases"]["core_abba"]["summary"]:
            ion_pct = (100.0 * s["ion_lifted"] / s["published"]) if s["published"] else 0.0
            print(
                f"{s['arm']:18s} {s['disp_fps']:8.2f} {s['game_fps']:8.2f} {s['fresh_s']:8.2f} "
                f"{s['gap_p95_ms']:7.1f}m {s['age_p95_ms']:7.1f}m {ion_pct:5.1f}% "
                f"{(s['soc_w'] or 0):6.2f} {(s['gpu_w'] or 0):6.2f} {(s['npu_w'] or 0):6.2f}"
            )
    print(f"\n[clair-ac] Grades: {json.dumps(report.get('grades'), indent=2)}")
    print(f"[clair-ac] Saved -> {args.out}", flush=True)
    beep_done()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
