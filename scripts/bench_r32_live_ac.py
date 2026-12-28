"""Fire-and-Forget Live AC Benchmark Suite for HexEn vk-r32-hardening (Steps 1, 4, 5).

Runs strict mirrored ABBA / ABCCBA live-game comparisons (>= 30 s per arm, warm SoC)
with hardware SoC / GPU / NPU watt rails, reporting median and min..max spread for:
  - corrections/s (fresh_s)
  - correction age p50 / p95 (ms)
  - display gap p95 (ms)
  - game FPS
  - SoC / GPU / NPU watts

Phases:
  step1       Clair Obscur Async 2x_512_640:
                (1A) Foveation off vs balanced (DX12 --no-framewarp & Pure Vulkan, cap off)
                (1B) Thermal relative cap off vs on (DX12 & Pure Vulkan, foveate balanced)
  step1_60fps Optional 60 FPS Hot game (e.g. RE3 / Skyrim / KCD2) Async 1x_640:
                Thermal relative cap off vs on (DX12 --no-framewarp & Pure Vulkan)
  step4       Clair Obscur Main Experiment (Pure Vulkan vs Vulkan+--vk-dx12-input vs DX12):
                (4A) Async 1x_640 mirrored A B C C B A
                (4B) Sync  1x_384 mirrored A B C C B A
                Evaluates KEEP rule: Async age95 drop >= 15 ms, Sync age95 <= 40 ms,
                game FPS drop <= 1.0%, 0 faults.
  step5       Clair Obscur Vulkan Sync Overlap regression check (2x_320_384 mirrored ABBA):
                Pure Vulkan Sync (--no-vk-sync-overlap) vs --vk-sync-overlap

Pure Vulkan remains untouched whenever --vk-dx12-input off (default).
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

from scripts import display_confirm as dc
from scripts import fidelity_control as fc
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


def mirrored_schedule(specs: list[tuple[str, str, str, str, list[str], bool]]) -> list[tuple[str, str, str, str, str, list[str], bool]]:
    """Build mirrored A B ... B A schedule from arm specs:
    (group, mode, presentation, preset, extra_args, expect_foveated).
    Returns list of (tag, group, mode, presentation, preset, extra_args, expect_foveated).
    """
    out = []
    for idx, (grp, mode, pres, preset, extra, exp_fov) in enumerate(specs):
        out.append((f"{grp}_r1", grp, mode, pres, preset, list(extra), exp_fov))
    for idx, (grp, mode, pres, preset, extra, exp_fov) in enumerate(reversed(specs)):
        out.append((f"{grp}_r2", grp, mode, pres, preset, list(extra), exp_fov))
    return out


def build_plan(args: argparse.Namespace) -> list[tuple[str, str, list[tuple[str, str, str, str, str, list[str], bool]]]]:
    """Return ordered list of (phase_id, description, scheduled_arms)."""
    want = set(args.phases)
    if "all" in want:
        want = {"step1", "step4", "step5"}
        if args.hot_60fps_title:
            want.add("step1_60fps")

    plan: list[tuple[str, str, list[tuple[str, str, str, str, str, list[str], bool]]]] = []

    if "step1" in want:
        plan.append((
            "step1a_dx12_fov",
            "Step 1a/d: DX12 Async 2x_512_640 Foveation off vs balanced (cap OFF, ABBA)",
            mirrored_schedule([
                ("s1_dx12_fov_off", "async", "dx12", "2x_512_640",
                 ["--no-framewarp", "--no-thermal-relative-caps", "--foveate", "off"], False),
                ("s1_dx12_fov_bal", "async", "dx12", "2x_512_640",
                 ["--no-framewarp", "--no-thermal-relative-caps", "--foveate", "balanced"], True),
            ]),
        ))
        plan.append((
            "step1a_vk_fov",
            "Step 1a/d: Pure Vulkan Async 2x_512_640 Foveation off vs balanced (cap OFF, ABBA)",
            mirrored_schedule([
                ("s1_vk_fov_off", "async", "vulkan", "2x_512_640",
                 ["--vk-dx12-input", "off", "--no-thermal-relative-caps", "--foveate", "off"], False),
                ("s1_vk_fov_bal", "async", "vulkan", "2x_512_640",
                 ["--vk-dx12-input", "off", "--no-thermal-relative-caps", "--foveate", "balanced"], True),
            ]),
        ))
        plan.append((
            "step1b_dx12_cap",
            "Step 1a/c: DX12 Async 2x_512_640 (balanced) Thermal Relative Cap OFF vs ON (ABBA)",
            mirrored_schedule([
                ("s1_dx12_cap_off", "async", "dx12", "2x_512_640",
                 ["--no-framewarp", "--foveate", "balanced", "--no-thermal-relative-caps"], True),
                ("s1_dx12_cap_on", "async", "dx12", "2x_512_640",
                 ["--no-framewarp", "--foveate", "balanced", "--thermal-relative-caps"], True),
            ]),
        ))
        plan.append((
            "step1b_vk_cap",
            "Step 1a/c: Pure Vulkan Async 2x_512_640 (balanced) Thermal Relative Cap OFF vs ON (ABBA)",
            mirrored_schedule([
                ("s1_vk_cap_off", "async", "vulkan", "2x_512_640",
                 ["--vk-dx12-input", "off", "--foveate", "balanced", "--no-thermal-relative-caps"], True),
                ("s1_vk_cap_on", "async", "vulkan", "2x_512_640",
                 ["--vk-dx12-input", "off", "--foveate", "balanced", "--thermal-relative-caps"], True),
            ]),
        ))

    if "step1_60fps" in want:
        plan.append((
            "step1c_60fps_cap_dx12",
            "Step 1a/c (60 FPS Hot): DX12 Async 1x_640 Thermal Relative Cap OFF vs ON (ABBA)",
            mirrored_schedule([
                ("s1_60_dx12_cap_off", "async", "dx12", "1x_640",
                 ["--no-framewarp", "--no-thermal-relative-caps"], False),
                ("s1_60_dx12_cap_on", "async", "dx12", "1x_640",
                 ["--no-framewarp", "--thermal-relative-caps"], False),
            ]),
        ))
        plan.append((
            "step1c_60fps_cap_vk",
            "Step 1a/c (60 FPS Hot): Pure Vulkan Async 1x_640 Thermal Relative Cap OFF vs ON (ABBA)",
            mirrored_schedule([
                ("s1_60_vk_cap_off", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "off", "--no-thermal-relative-caps"], False),
                ("s1_60_vk_cap_on", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "off", "--thermal-relative-caps"], False),
            ]),
        ))

    if "step4" in want:
        rb = args.dx12_readback
        async_specs = [
            ("s4_async_vk_pure", "async", "vulkan", "1x_640",
             ["--vk-dx12-input", "off", "--no-thermal-relative-caps"], False),
            ("s4_async_vk_dx12in", "async", "vulkan", "1x_640",
             ["--vk-dx12-input", args.vk_dx12_input_arm, "--vk-dx12-readback", rb,
              "--no-thermal-relative-caps"], False),
            ("s4_async_dx12_ref", "async", "dx12", "1x_640",
             ["--no-framewarp", "--no-thermal-relative-caps"], False),
        ]
        if args.include_direct and rb != "direct":
            async_specs.insert(2, (
                "s4_async_vk_dx12dir", "async", "vulkan", "1x_640",
                ["--vk-dx12-input", args.vk_dx12_input_arm, "--vk-dx12-readback", "direct",
                 "--no-thermal-relative-caps"], False,
            ))
        plan.append((
            "step4_async_640",
            f"Step 4A: Async 1x_640 Pure Vulkan vs Vulkan+DX12-Input({args.vk_dx12_input_arm}/{rb}) vs DX12 Overlap",
            mirrored_schedule(async_specs),
        ))

        sync_specs = [
            ("s4_sync_vk_pure", "sync", "vulkan", "1x_384",
             ["--vk-dx12-input", "off", "--no-vk-sync-overlap"], False),
            ("s4_sync_vk_dx12in", "sync", "vulkan", "1x_384",
             ["--vk-dx12-input", args.vk_dx12_input_arm, "--vk-dx12-readback", rb,
              "--no-vk-sync-overlap"], False),
            ("s4_sync_dx12_ref", "sync", "dx12", "1x_384", [], False),
        ]
        if args.include_direct and rb != "direct":
            sync_specs.insert(2, (
                "s4_sync_vk_dx12dir", "sync", "vulkan", "1x_384",
                ["--vk-dx12-input", args.vk_dx12_input_arm, "--vk-dx12-readback", "direct",
                 "--no-vk-sync-overlap"], False,
            ))
        plan.append((
            "step4_sync_384",
            f"Step 4B: Sync 1x_384 Pure Vulkan vs Vulkan+DX12-Input({args.vk_dx12_input_arm}/{rb}) vs DX12 Sync",
            mirrored_schedule(sync_specs),
        ))

    if "step5" in want:
        plan.append((
            "step5_vk_sync_overlap",
            f"Step 5: Pure Vulkan Sync ({args.step5_preset}) --no-vk-sync-overlap vs --vk-sync-overlap (ABBA)",
            mirrored_schedule([
                ("s5_vk_sync_off", "sync", "vulkan", args.step5_preset,
                 ["--vk-dx12-input", "off", "--no-vk-sync-overlap"], False),
                ("s5_vk_sync_on", "sync", "vulkan", args.step5_preset,
                 ["--vk-dx12-input", "off", "--vk-sync-overlap"], False),
            ]),
        ))

    if "vk_wsi" in want:
        plan.append((
            "vk_wsi_async_640",
            "Vulkan WSI Present Pacing (Async 1x_640): fifo_latest vs fifo vs fifo_wait2 vs fifo_wait1 vs VK+DX12(fifo) vs DX12",
            mirrored_schedule([
                ("wsi_a_vk_flr", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "off", "--vk-present-mode", "fifo_latest"], False),
                ("wsi_a_vk_fifo", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "off", "--vk-present-mode", "fifo"], False),
                ("wsi_a_vk_wait2", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "off", "--vk-present-mode", "fifo_wait2"], False),
                ("wsi_a_vk_wait1", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "off", "--vk-present-mode", "fifo_wait1"], False),
                ("wsi_a_vkdx_fifo", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "on", "--vk-dx12-readback", "copy", "--vk-present-mode", "fifo"], False),
                ("wsi_a_dx12_ref", "async", "dx12", "1x_640",
                 ["--no-framewarp"], False),
            ]),
        ))

    if "vk_wsi_sync" in want:
        plan.append((
            "vk_wsi_sync_384",
            "Vulkan WSI Present Pacing (Sync 1x_384): fifo_latest vs fifo vs fifo_wait2 vs VK+DX12(fifo) vs DX12",
            mirrored_schedule([
                ("wsi_s_vk_flr", "sync", "vulkan", "1x_384",
                 ["--vk-dx12-input", "off", "--no-vk-sync-overlap", "--vk-present-mode", "fifo_latest"], False),
                ("wsi_s_vk_fifo", "sync", "vulkan", "1x_384",
                 ["--vk-dx12-input", "off", "--no-vk-sync-overlap", "--vk-present-mode", "fifo"], False),
                ("wsi_s_vk_wait2", "sync", "vulkan", "1x_384",
                 ["--vk-dx12-input", "off", "--no-vk-sync-overlap", "--vk-present-mode", "fifo_wait2"], False),
                ("wsi_s_vkdx_fifo", "sync", "vulkan", "1x_384",
                 ["--vk-dx12-input", "on", "--vk-dx12-readback", "copy", "--no-vk-sync-overlap", "--vk-present-mode", "fifo"], False),
                ("wsi_s_dx12_ref", "sync", "dx12", "1x_384", [], False),
            ]),
        ))

    return plan


def run_arm(
    overlay_exe: Path,
    env: dict[str, str],
    sampler: TelemetrySampler,
    work_dir: Path,
    hwnd: int,
    tag: str,
    group: str,
    mode: str,
    presentation: str,
    preset: str,
    extra_args: list[str],
    seconds: int,
    warmup_seconds: int,
    expect_foveated: bool,
    use_presentmon: bool = False,
    trace_lifecycle: bool = False,
) -> dict:
    if not ct.windll.user32.IsWindow(ct.c_void_p(hwnd)):
        raise RuntimeError(f"Target window HWND={hwnd} disappeared before {tag}")

    log_json = work_dir / f"{tag}.json"
    stderr_log = work_dir / f"{tag}.stderr.log"
    pm_csv = work_dir / f"{tag}.presentmon.csv"
    log_json.unlink(missing_ok=True)
    pm_csv.unlink(missing_ok=True)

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
        "--no-auto-preset",
        "--warmup-seconds", str(warmup_seconds),
        "--session-seconds", str(seconds),
        "--session-log", str(log_json),
    ]
    if trace_lifecycle:
        cmd.append("--trace-lifecycle")
    if mode == "async":
        cmd.append("--local-motion")
    else:
        cmd.append("--sync-player")
    cmd.extend(extra_args)

    t0 = time.monotonic()
    pm_err: str | None = None
    if use_presentmon:
        rc_code, pm_err = dc.launch_overlay_with_presentmon(
            cmd, cwd=ROOT, env=env, stderr_path=stderr_log, presentmon_csv=pm_csv,
            seconds=seconds + warmup_seconds, timeout=seconds + warmup_seconds + 90,
        )
    else:
        with stderr_log.open("wb") as errf:
            proc = subprocess.run(cmd, cwd=ROOT, env=env, stdout=subprocess.DEVNULL, stderr=errf,
                                  timeout=seconds + warmup_seconds + 90)
            rc_code = proc.returncode
    elapsed = time.monotonic() - t0
    if rc_code != 0:
        tail = stderr_log.read_text(encoding="utf-8", errors="ignore")[-1200:]
        raise RuntimeError(f"overlay exited {rc_code} on {tag}:\n{tail}")

    time.sleep(0.5)
    sess = json.loads(log_json.read_text(encoding="utf-8"))
    ov = sess.get("overall") or {}
    ah = sess.get("async_handoff") or {}
    hyb = sess.get("hybrid") or {}
    rc = sess.get("renderer_counts") or {}
    cfg = sess.get("config") or {}
    vk_rec = sess.get("vk_recovery") or {}
    cnt = sess.get("counters") or {}
    dxin = sess.get("vk_dx12_input") or {}
    sync_ov = sess.get("sync_overlap") or {}

    dur = float(ov.get("duration_s") or 0.0)
    presents = int(ov.get("overlay_presents_ok") or 0)
    disp_fps = (presents / dur) if dur > 0 else 0.0

    rails: dict[str, float] = {}
    win = sess.get("wall_window_epoch_ms")
    if win and len(win) == 2:
        wp = window_power(sampler.snapshot_samples(), win)
        rails = {k: round(float(v["mean_w"]), 2) for k, v in wp.items()
                 if isinstance(v, dict) and "mean_w" in v}

    dx12_frames = int(rc.get("dx12") or 0)
    vk_frames = int(hyb.get("vk_frames") or 0) or int((hyb.get("vk_direct") or {}).get("frames") or 0)
    cpu_frames = int(rc.get("cpu") or 0)

    row = {
        "tag": tag,
        "group": group,
        "mode": mode,
        "presentation": presentation,
        "preset": cfg.get("preset") or preset,
        "foveated_preset": cfg.get("foveated_preset") or "",
        "foveation_enabled": bool((cfg.get("foveation") or {}).get("enabled")),
        "thermal_relative_caps": bool(cfg.get("thermal_relative_caps")),
        "thermal_state": cfg.get("thermal_state") or "",
        "wall_s": round(elapsed, 2),
        "duration_s": round(dur, 2),
        "disp_fps": round(disp_fps, 2),
        "game_fps": round(float(ov.get("game_fps_avg") or 0.0), 2),
        "fresh_s": round(float(ov.get("fresh_corrections_per_s") or 0.0), 2),
        "age_p50_ms": round(float(ov.get("correction_age_p50_ms") or 0.0), 2),
        "age_p95_ms": round(float(ov.get("correction_age_p95_ms") or 0.0), 2),
        "gap_p95_ms": round(float(ov.get("overlay_gap_p95_ms") or 0.0), 2),
        "soc_w": rails.get("SOC"),
        "gpu_w": rails.get("GPU"),
        "npu_w": rails.get("NPU"),
        "dx12_frames": dx12_frames,
        "vk_frames": vk_frames,
        "cpu_frames": cpu_frames,
        "dx12_failed": bool(sess.get("dx12_failed")),
        "vk_failed": bool(sess.get("vk_failed")),
        "vk_faults": int(vk_rec.get("total_faults") or 0) if vk_rec else 0,
        "vk_dx12_submits": int(dxin.get("submits") or 0),
        "vk_dx12_skip_waits": int(dxin.get("skip_waits") or 0),
        "vk_dx12_service_ms": round(float(dxin.get("service_ms_p50") or 0.0), 2),
        "sync_overlapped": int(sync_ov.get("overlapped") or 0),
        "npu_pickup_p50_ms": round(float(ah.get("pickup_ms_p50") or 0.0), 2),
        "occluded": int(cnt.get("present_occluded") or 0),
    }

    pm_summary: dict | None = None
    if use_presentmon:
        qwin = sess.get("qpc_window")
        qfreq = sess.get("qpc_frequency")
        fw_stats = sess.get("vk_framewarp_stats") or {}
        if pm_err:
            pm_summary = {"status": "unavailable", "reason": pm_err}
        elif qwin and len(qwin) == 2 and qfreq:
            pm_summary = dc.parse_presentmon_csv(
                pm_csv,
                qpc_window=(int(qwin[0]), int(qwin[1])),
                qpc_frequency=int(qfreq),
                expected_duration_s=dur,
                expected_real_presents=presents,
                submitted_fills=int(fw_stats.get("fills_presented") or 0),
            )
        else:
            pm_summary = {"status": "unavailable", "reason": "Session JSON missing qpc_window/qpc_frequency"}

    validity = dc.evaluate_run_validity(
        expected_presentation=presentation,
        dx12_frames=dx12_frames,
        vk_frames=vk_frames,
        cpu_frames=cpu_frames,
        dx12_failed=row["dx12_failed"],
        vk_failed=row["vk_failed"],
        vk_faults=row["vk_faults"],
        occluded=row["occluded"],
        expect_foveated=expect_foveated,
        foveation_enabled=row["foveation_enabled"],
        preset=row["preset"],
        foveated_preset=row["foveated_preset"],
        require_power=True,
        soc_w=row["soc_w"],
        require_presentmon=use_presentmon,
        pm_summary=pm_summary,
    )
    row["validity"] = validity
    row["issues"] = list(validity["failures"]) + list(validity["inconclusive"])
    if pm_summary is not None:
        row["presentmon"] = pm_summary
    row.update(dc.enrich_energy_and_display_age(row, pm_summary))

    status = validity["status"] if validity["status"] == "VALID" else f"{validity['status']}:{','.join(row['issues'])}"
    pm_str = ""
    if pm_summary and pm_summary.get("status") == "measured":
        pm_str = (
            f" | PM disp={pm_summary.get('displayed_fps')}fps "
            f"drop={pm_summary.get('superseded_dropped')} "
            f"J/disp={row.get('joules_per_confirmed_display')}"
        )
    print(
        f"  [{status}] {tag:<22} | fresh {row['fresh_s']:5.2f}/s | age50/95 {row['age_p50_ms']:5.1f}/{row['age_p95_ms']:5.1f}ms "
        f"| gap95 {row['gap_p95_ms']:5.1f}ms | game {row['game_fps']:5.1f} | SoC {row['soc_w']}W GPU {row['gpu_w']}W NPU {row['npu_w']}W "
        f"| th={row['thermal_state']} dxIn={row['vk_dx12_submits']} ov={row['sync_overlapped']}{pm_str}",
        flush=True,
    )
    return row


def summarize_group(rows: list[dict]) -> dict:
    def med_spread(key: str) -> dict | None:
        vals = [float(r[key]) for r in rows if r.get(key) is not None]
        if not vals:
            return None
        return {
            "med": round(statistics.median(vals), 2),
            "min": round(min(vals), 2),
            "max": round(max(vals), 2),
            "spread": round(max(vals) - min(vals), 2),
            "n": len(vals),
        }

    return {
        "group": rows[0]["group"],
        "fresh_s": med_spread("fresh_s"),
        "age_p50_ms": med_spread("age_p50_ms"),
        "age_p95_ms": med_spread("age_p95_ms"),
        "gap_p95_ms": med_spread("gap_p95_ms"),
        "game_fps": med_spread("game_fps"),
        "soc_w": med_spread("soc_w"),
        "gpu_w": med_spread("gpu_w"),
        "npu_w": med_spread("npu_w"),
        "issues": sum(len(r["issues"]) for r in rows),
    }


def fmt_ms_cell(d: dict | None) -> str:
    if not d:
        return "-"
    return f"{d['med']:.2f} ({d['min']:.2f}..{d['max']:.2f})"


def print_phase_summary(phase_id: str, desc: str, phase_rows: list[dict]) -> dict[str, dict]:
    by_group: dict[str, list[dict]] = {}
    for r in phase_rows:
        by_group.setdefault(r["group"], []).append(r)
    summaries = {g: summarize_group(rs) for g, rs in by_group.items()}
    print(f"\n  Summary [{phase_id}] — {desc}", flush=True)
    print(f"  {'Group':<22} | {'fresh/s':<19} | {'age50 ms':<19} | {'age95 ms':<19} | {'gap95 ms':<19} | {'game FPS':<19} | {'SoC/GPU/NPU W'}", flush=True)
    for g, s in summaries.items():
        sw = f"{s['soc_w']['med']:.1f}/{s['gpu_w']['med']:.1f}/{s['npu_w']['med']:.1f}" if (s["soc_w"] and s["gpu_w"] and s["npu_w"]) else "-"
        print(
            f"  {g:<22} | {fmt_ms_cell(s['fresh_s']):<19} | {fmt_ms_cell(s['age_p50_ms']):<19} "
            f"| {fmt_ms_cell(s['age_p95_ms']):<19} | {fmt_ms_cell(s['gap_p95_ms']):<19} "
            f"| {fmt_ms_cell(s['game_fps']):<19} | {sw}",
            flush=True,
        )
    return summaries


def evaluate_verdicts(all_summaries: dict[str, dict[str, dict]]) -> list[str]:
    verdicts: list[str] = []

    for pid, off_k, on_k, label in (
        ("step1b_dx12_cap", "s1_dx12_cap_off", "s1_dx12_cap_on", "Step 1b DX12 2x_512_640 cap"),
        ("step1b_vk_cap", "s1_vk_cap_off", "s1_vk_cap_on", "Step 1b Vulkan 2x_512_640 cap"),
        ("step1c_60fps_cap_dx12", "s1_60_dx12_cap_off", "s1_60_dx12_cap_on", "Step 1c DX12 1x_640 60FPS cap"),
        ("step1c_60fps_cap_vk", "s1_60_vk_cap_off", "s1_60_vk_cap_on", "Step 1c Vulkan 1x_640 60FPS cap"),
    ):
        sm = all_summaries.get(pid)
        if sm and off_k in sm and on_k in sm and sm[off_k]["soc_w"] and sm[on_k]["soc_w"]:
            saved_w = sm[off_k]["soc_w"]["med"] - sm[on_k]["soc_w"]["med"]
            hot = sm[off_k]["soc_w"]["med"] >= 48.0
            verdict = "KEEP default ON" if (hot and saved_w >= 2.0) else "REVERT default to OFF (keep flag)"
            verdicts.append(
                f"{label}: SoC {sm[off_k]['soc_w']['med']:.2f}W -> {sm[on_k]['soc_w']['med']:.2f}W "
                f"(saved {saved_w:+.2f}W, hot={hot}) => {verdict}"
            )

    a4 = all_summaries.get("step4_async_640")
    s4 = all_summaries.get("step4_sync_384")
    if a4 and s4 and "s4_async_vk_pure" in a4 and "s4_async_vk_dx12in" in a4 and "s4_sync_vk_dx12in" in s4:
        a_pure = a4["s4_async_vk_pure"]
        a_dx = a4["s4_async_vk_dx12in"]
        s_dx = s4["s4_sync_vk_dx12in"]
        age_drop = a_pure["age_p95_ms"]["med"] - a_dx["age_p95_ms"]["med"]
        sync_age95 = s_dx["age_p95_ms"]["med"]
        fps_drop_pct = 100.0 * (a_pure["game_fps"]["med"] - a_dx["game_fps"]["med"]) / max(1e-6, a_pure["game_fps"]["med"])
        faults = a_dx["issues"] + s_dx["issues"]
        ok = (age_drop >= 15.0) and (sync_age95 <= 40.0) and (fps_drop_pct <= 1.0) and (faults == 0)
        verdicts.append(
            f"Step 4 (--vk-dx12-input): Async age95 drop={age_drop:+.1f}ms (need >=15.0), "
            f"Sync age95={sync_age95:.1f}ms (need <=40.0), game FPS drop={fps_drop_pct:+.2f}% (need <=1.0%), "
            f"issues={faults} => {'KEEP' if ok else 'DROP (leave unmerged / opt-in rejected)'}"
        )

    s5 = all_summaries.get("step5_vk_sync_overlap")
    if s5 and "s5_vk_sync_off" in s5 and "s5_vk_sync_on" in s5:
        off5, on5 = s5["s5_vk_sync_off"], s5["s5_vk_sync_on"]
        df = on5["fresh_s"]["med"] - off5["fresh_s"]["med"]
        da = on5["age_p95_ms"]["med"] - off5["age_p95_ms"]["med"]
        reg = (df < -0.5) or (da > 2.0) or (on5["issues"] > 0)
        verdicts.append(
            f"Step 5 (Clair Obscur Vulkan Sync Overlap): fresh {off5['fresh_s']['med']:.2f}->{on5['fresh_s']['med']:.2f}/s "
            f"({df:+.2f}/s), age95 {off5['age_p95_ms']['med']:.1f}->{on5['age_p95_ms']['med']:.1f}ms ({da:+.1f}ms), "
            f"issues={on5['issues']} => {'NO REGRESSION (PASS)' if not reg else 'REGRESSION DETECTED'}"
        )

    return verdicts


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--title", default="Clair Obscur", help="Primary heavy-3D game window title substring")
    ap.add_argument("--hot-60fps-title", default="", help="Optional 60 FPS Hot game title for Step 1c (1x_640 cap)")
    ap.add_argument("--phases", nargs="+", default=["all"],
                    choices=["all", "step1", "step1_60fps", "step4", "step5", "vk_wsi", "vk_wsi_sync"],
                    help="Phases to run (default: all)")
    ap.add_argument("--seconds", type=int, default=30, help="Measured seconds per arm (minimum 30 per spec)")
    ap.add_argument("--warmup-seconds", type=int, default=3, help="Overlay internal warmup seconds per arm")
    ap.add_argument("--prewarm-seconds", type=int, default=15, help="Initial SoC thermal soak before first arm")
    ap.add_argument("--vk-dx12-input-arm", choices=["on", "auto"], default="on",
                    help="Mode for Step 4 Vulkan+DX12-Input arm (default: on)")
    ap.add_argument("--dx12-readback", choices=["copy", "direct"], default="copy",
                    help="Readback path for Step 4 DX12 compute producer (default: copy)")
    ap.add_argument("--include-direct", action="store_true",
                    help="Also include a DirectCpuVisible arm alongside CopyReadback in Step 4")
    ap.add_argument("--step5-preset", default="2x_320_384",
                    help="Preset for Step 5 Clair Obscur Vulkan Sync Overlap check (default: 2x_320_384)")
    ap.add_argument("--out-dir", type=Path, default=ROOT / "results" / "probes" / "r32_live_ac")
    ap.add_argument("--presentmon", action=argparse.BooleanOptionalAction, default=True,
                    help="Attach PresentMon display confirmation to each overlay arm (default: on if installed)")
    ap.add_argument("--trace-lifecycle", action="store_true",
                    help="Enable --trace-lifecycle per-stage critical-path breakdown on each arm")
    ap.add_argument("--dry-run", action="store_true", help="Print full mirrored schedule and exit without launching")
    args = ap.parse_args()

    plan = build_plan(args)
    if args.dry_run:
        total_arms = sum(len(arms) for _, _, arms in plan)
        est_min = (args.prewarm_seconds + total_arms * (args.seconds + args.warmup_seconds + 3)) / 60.0
        print(f"=== DRY RUN: {len(plan)} phases, {total_arms} arms, ~{est_min:.1f} min ===")
        for pid, desc, sched in plan:
            print(f"\n[{pid}] {desc}")
            for tag, grp, mode, pres, preset, extra, exp_fov in sched:
                print(f"  - {tag:<22} | {mode:5s} {pres:6s} {preset:<10s} {' '.join(extra)}")
        return 0

    k32 = ct.windll.kernel32
    k32.SetThreadExecutionState(0x80000003)  # ES_CONTINUOUS | ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED

    ac, pct = check_ac_power()
    print(f"=== HexEn vk-r32-hardening Live AC Suite | AC={ac} Battery={pct}% ===", flush=True)
    if ac != 1:
        print("WARNING: System is NOT on AC power! Results will be battery-throttled.", flush=True)

    overlay_exe = ruo.EXE_PATH
    if not overlay_exe.is_file():
        overlay_exe = ruo.build_overlay()
    env = fc.sdk_htp_environment(fc.resolve_runtime_sdk()[0])

    use_pm = bool(args.presentmon and dc.presentmon_available())
    print(f"PresentMon display confirmation: {'ACTIVE' if use_pm else 'OFF/UNAVAILABLE'}", flush=True)
    args.out_dir.mkdir(parents=True, exist_ok=True)
    sampler = TelemetrySampler(interval_s=0.5, native_exe=overlay_exe)
    sampler.start()
    sampler.wait_for_first_sample(timeout_s=6.0)

    all_arms: list[dict] = []
    all_summaries: dict[str, dict[str, dict]] = {}
    try:
        need_primary = any(not pid.startswith("step1c_60fps") for pid, _, _ in plan)
        primary_hwnd = 0
        primary_title = ""
        if need_primary:
            primary_hwnd, pid_p, pw, ph, primary_title = find_game_window(args.title)
            print(f"Primary game: {primary_title!r} (HWND={primary_hwnd}, PID={pid_p}, {pw}x{ph})", flush=True)
            try:
                ct.windll.user32.SwitchToThisWindow(wt.HWND(primary_hwnd), True)
                time.sleep(0.8)
            except Exception:
                pass
            if args.prewarm_seconds > 0:
                print(f"Pre-warming SoC for {args.prewarm_seconds}s on {primary_title!r}...", flush=True)
                run_arm(
                    overlay_exe, env, sampler, args.out_dir, primary_hwnd,
                    "prewarm", "prewarm", "async", "dx12", "1x_640",
                    ["--no-framewarp", "--no-thermal-relative-caps"],
                    args.prewarm_seconds, 2, False,
                )

        hot60_hwnd = 0
        if any(pid.startswith("step1c_60fps") for pid, _, _ in plan):
            hot60_title = args.hot_60fps_title or args.title
            hot60_hwnd, pid6, w6, h6, t6 = find_game_window(hot60_title)
            print(f"60 FPS Hot game: {t6!r} (HWND={hot60_hwnd}, PID={pid6}, {w6}x{h6})", flush=True)

        for pid, desc, sched in plan:
            beep(880, 140)
            print(f"\n=== [{pid}] {desc} ===", flush=True)
            hwnd = hot60_hwnd if pid.startswith("step1c_60fps") else primary_hwnd
            try:
                ct.windll.user32.SwitchToThisWindow(wt.HWND(hwnd), True)
                time.sleep(0.5)
            except Exception:
                pass
            phase_rows: list[dict] = []
            for tag, grp, mode, pres, preset, extra, exp_fov in sched:
                row = run_arm(
                    overlay_exe, env, sampler, args.out_dir, hwnd,
                    tag, grp, mode, pres, preset, extra,
                    args.seconds, args.warmup_seconds, exp_fov,
                    use_presentmon=use_pm, trace_lifecycle=args.trace_lifecycle,
                )
                row["phase"] = pid
                phase_rows.append(row)
                all_arms.append(row)
            all_summaries[pid] = print_phase_summary(pid, desc, phase_rows)

    finally:
        sampler.stop()
        k32.SetThreadExecutionState(0x80000000)

    verdicts = evaluate_verdicts(all_summaries)
    print("\n=== AUTOMATIC VERDICTS ===", flush=True)
    for v in verdicts:
        print(" ", v, flush=True)

    out = {
        "ac_line": ac,
        "battery_pct": pct,
        "seconds_per_arm": args.seconds,
        "warmup_seconds": args.warmup_seconds,
        "arms": all_arms,
        "summaries": all_summaries,
        "verdicts": verdicts,
    }
    out_path = args.out_dir / "summary.json"
    out_path.write_text(json.dumps(out, indent=2), encoding="utf-8")
    print(f"\nSaved full results to {out_path}", flush=True)
    beep_done()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
