"""Repeatable sustained gameplay & thermal/pacing benchmark runner for HexEn (Preset B 320->384 Fast).

Always runs normal Present1(1) VSync behavior (never Present1(0) synthetic self-test pacing).
Supports two modes:
  1. Live Returnal 20-minute route mode:
       python -m scripts.benchmark_sustained_session --title "Returnal" --minutes 20 --arm async_uncapped
       python -m scripts.benchmark_sustained_session --title "Returnal" --minutes 20 --arm async_45hz
       python -m scripts.benchmark_sustained_session --title "Returnal" --minutes 20 --arm bypass
       python -m scripts.benchmark_sustained_session --title "Returnal" --minutes 20 --arm bypass_relax_power
  2. Controlled live 2880x1800 WGC + Present1(1) Returnal gameplay-clip replay mode:
       python -m scripts.benchmark_sustained_session --replay-returnal --seconds 90 --arms bypass async_uncapped async_45hz bypass_relax_power
"""

from __future__ import annotations

import argparse
from contextlib import contextmanager, nullcontext
from datetime import datetime
import json
import math
import statistics
import os
from pathlib import Path
import subprocess
import sys
import threading
import time

ROOT = Path(__file__).resolve().parent.parent
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from scripts.run_universal_overlay import COMPILER, build_overlay, resolve_default_bundle, enumerate_windows
from scripts.qnn_game_trace import GameTrace
from nrprobe.dependency_check import resolve_runtime_sdk, sdk_htp_environment

REPLAY_SRC = ROOT / "results" / "probes" / "returnal_replay_player.cpp"
REPLAY_EXE = ROOT / "results" / "probes" / "returnal_replay_player.exe"
DEFAULT_OUT_DIR = ROOT / "results" / "probes" / "sustained_pacing"

ARMS: dict[str, list[str]] = {
    "pipeline_uniform": ["--async", "--local-motion", "--wgc-interval", "system"],
    "pipeline_fast": ["--async", "--local-motion", "--wgc-interval", "1"],
    "pipeline_adaptive": ["--async", "--local-motion", "--wgc-interval", "adaptive"],
    "pipeline_eco": ["--async", "--local-motion", "--wgc-interval", "eco"],
    "pipeline_auto_adaptive": ["--async", "--local-motion", "--auto-preset", "--benchmark-calibration", "--wgc-interval", "adaptive"],
    "pipeline_auto_eco": ["--async", "--local-motion", "--auto-preset", "--benchmark-calibration", "--wgc-interval", "eco"],
    "pipeline_wake": ["--async", "--local-motion", "--auto-preset", "--benchmark-calibration", "--early-refresh", "--wgc-interval", "system"],
    "pipeline_auto": ["--async", "--local-motion", "--auto-preset", "--benchmark-calibration", "--wgc-interval", "system"],
    "pipeline_auto_fast": ["--async", "--local-motion", "--auto-preset", "--benchmark-calibration", "--wgc-interval", "auto"],
    "sync": ["--sync", "--no-npu-deadline"],
    "sync_reproject_60": ["--sync", "--npu-deadline-hz", "60", "--temporal-reprojection"],
    "sync_deadline_60": ["--sync", "--npu-deadline-hz", "60"],
    "bypass": ["--start-off", "--async"],
    "bypass_park": ["--start-off", "--async", "--park-bypass"],
    "async_uncapped": ["--async", "--max-npu-hz", "0"],
    "async_reproject": ["--async", "--max-npu-hz", "0", "--temporal-reprojection"],
    "async_local": ["--async", "--max-npu-hz", "0", "--temporal-reprojection", "--local-motion"],
    "pair_auto": ["--async", "--max-npu-hz", "0", "--temporal-reprojection", "--local-motion"],
    "pair_control": ["--async", "--max-npu-hz", "0", "--temporal-reprojection", "--local-motion", "--no-fresh-pair"],
    "pair_predictive": ["--async", "--max-npu-hz", "0", "--temporal-reprojection", "--local-motion", "--predict-cadence"],
    "pair_cadence": ["--async", "--max-npu-hz", "0", "--temporal-reprojection", "--local-motion", "--fresh-cadence"],
    "pair_fresh": ["--async", "--max-npu-hz", "0", "--temporal-reprojection", "--local-motion", "--fresh-pair"],
    "async_45hz": ["--async", "--max-npu-hz", "45"],
    "bypass_relax_power": ["--start-off", "--async", "--relax-idle-power"],
    "async_legacy_copy": ["--async", "--max-npu-hz", "0", "--legacy-async-copy"],
    "async_legacy_copy_45hz": ["--async", "--max-npu-hz", "45", "--legacy-async-copy"],
    "async_rpc1000": ["--async", "--max-npu-hz", "0", "--rpc-polling-us", "1000"],
    "async_sigskip": ["--async", "--max-npu-hz", "0", "--temporal-sigmoid-skip"],
    "async_reusehist": ["--async", "--max-npu-hz", "0", "--reuse-published-history"],
    "async_parkbypass": ["--async", "--max-npu-hz", "0", "--park-bypass"],
    "async_legacy_b0": [
        "--async",
        "--max-npu-hz",
        "0",
        "--rpc-polling-us",
        "9999",
        "--no-npu-wakeup-prio",
        "--no-temporal-sigmoid-skip",
        "--no-reuse-published-history",
        "--no-park-bypass",
        "--no-relax-idle-power",
        "--no-fast-host-pipeline",
        "--no-fast-npu-lift",
    ],
}


FAST_WINDOW_ARMS = {"pipeline_fast", "pipeline_auto_fast"}
PACED_ARMS = {"pipeline_adaptive": 3, "pipeline_auto_adaptive": 3,
              "pipeline_eco": 4, "pipeline_auto_eco": 4}
WINDOW_ARMS = FAST_WINDOW_ARMS.union(PACED_ARMS)


def verify_replay_mode(arm: str, session: dict, *, compare_interval=False) -> None:
    """Reject mislabeled timings from older executables that forced async."""
    expected = "--sync" in ARMS[arm]
    actual = session.get("config", {}).get("sync_mode")
    if actual is not expected:
        raise RuntimeError(
            f"Replay arm {arm} expected sync_mode={expected}, got {actual!r}. "
            "Rebuild the overlay before comparing timings."
        )
    if arm.startswith("pipeline_"):
        stages = session.get("live_stages_ms") or {}
        if arm in WINDOW_ARMS or compare_interval:
            if (session.get("capture") or {}).get("actual") != "Window WGC" or not stages.get("samples"):
                raise RuntimeError("Capture interval comparisons require live Window WGC samples")
            if session["capture"].get("retries") or session.get("overall", {}).get("overlay_presents_occluded"):
                raise RuntimeError("Capture interrupted or occluded during interval comparison")
        if arm in PACED_ARMS:
            counters = stages.get("pacing", {})
            if (session.get("wgc_interval_policy") != PACED_ARMS[arm] or not counters.get("fast")
                    or counters.get("failures") != 0 or stages.get("interval_after") not in (10000, 160000)):
                raise RuntimeError("Adaptive window capture unavailable or failed")
        elif arm in FAST_WINDOW_ARMS:
            if stages.get("interval_after") != 10000:
                raise RuntimeError("The timed window did not report a 1 ms WGC interval")
        elif session.get("wgc_interval_policy", 0) != 0:
            raise RuntimeError("Expected system WGC timing")
        cfg = session["config"]
        if not cfg["local_motion"] or not cfg["native_mode"] or cfg["temporal_reprojection"]:
            raise RuntimeError("Pipeline comparison requires Native and Local motion without reprojection")
        if "--benchmark-calibration" not in ARMS[arm] and (cfg["foveated_preset"] or session.get("calibrated_frames")):
            raise RuntimeError("Uniform baseline changed")
        if bool(session.get("early_refresh")) != (arm == "pipeline_wake"):
            raise RuntimeError("Unexpected early refresh policy")
        if "--benchmark-calibration" in ARMS[arm] and not session.get("calibrated_frames"):
            raise RuntimeError("No calibrated frames. Check installed profile, frame dimensions and controls")
    if "--temporal-reprojection" in ARMS[arm] and not session["config"].get("temporal_reprojection"):
        raise RuntimeError(f"Replay arm {arm} did not activate temporal reprojection")
    policies = {"pair_predictive": "predictive", "pair_cadence": "cadence", "pair_control": "off", "pair_fresh": "fresh", "pair_auto": "auto"}
    pair_test = arm in policies
    if pair_test and session["config"].get("pair_policy") != policies[arm]:
        raise RuntimeError("Unexpected two-pass cadence setting")
    if (pair_test or arm in ("async_local", "async_reproject")) and bool(session["config"].get("local_motion")) != (arm != "async_reproject"):
        raise RuntimeError("Local motion state changed during the comparison")
    if (pair_test or arm == "async_local") and not (session.get("async_handoff") or {}).get("local_motion_frames"):
        raise RuntimeError("No local motion samples recorded")
    if (pair_test or arm in ("async_reproject", "async_local")) and "suppressed_edits" not in session.get("overall", {}):
        raise RuntimeError("Rebuild the overlay to measure asynchronous scene cuts")
    if "--no-npu-deadline" in ARMS[arm] and session["config"].get("npu_deadline_hz", 0) != 0:
        raise RuntimeError(f"Replay arm {arm} unexpectedly enabled a deadline")
    if "--npu-deadline-hz" in ARMS[arm]:
        hz = int(ARMS[arm][ARMS[arm].index("--npu-deadline-hz") + 1])
        if session["config"].get("npu_deadline_hz") != hz:
            raise RuntimeError(f"Replay arm {arm} did not request the expected {hz} Hz deadline")


def build_replay_player() -> Path:
    if REPLAY_EXE.is_file() and REPLAY_EXE.stat().st_mtime >= REPLAY_SRC.stat().st_mtime:
        return REPLAY_EXE
    cmd = [
        str(COMPILER),
        "-O3",
        "-std=c++20",
        "-static",
        "-municode",
        "-D_WIN32_WINNT=0x0A00",
        str(REPLAY_SRC),
        "-o",
        str(REPLAY_EXE),
        "-ld3d11",
        "-ldxgi",
        "-luser32",
        "-lgdi32",
    ]
    res = subprocess.run(cmd, cwd=str(ROOT), capture_output=True, text=True)
    if res.returncode != 0:
        raise RuntimeError(f"Failed building returnal_replay_player.exe:\n{res.stderr}")
    return REPLAY_EXE


_POWERSHELL = Path(os.environ.get("SystemRoot", r"C:\Windows")) / "System32/WindowsPowerShell/v1.0/powershell.exe"
_TELEMETRY_PS_LOOP = r"""
$ErrorActionPreference = 'SilentlyContinue'
while ($true) {
    $out = [ordered]@{ ts = [DateTimeOffset]::UtcNow.ToUnixTimeMilliseconds() }
    $pm = @{}
    foreach ($r in (Get-CimInstance -ClassName Win32_PerfFormattedData_PowerMeterCounter_EnergyMeter)) {
        if ($r.Name) { $pm[$r.Name] = [int]$r.Power }
    }
    if ($pm.Count -gt 0) { $out.power_mw = $pm }
    $tz = @{}
    foreach ($z in (Get-CimInstance -ClassName Win32_PerfFormattedData_Counters_ThermalZoneInformation)) {
        $hp = [int]$z.HighPrecisionTemperature
        $c = if ($hp -gt 2000 -and $hp -lt 4200) { [math]::Round($hp / 10.0 - 273.15, 2) } elseif ($z.Temperature -gt 200 -and $z.Temperature -lt 420) { [math]::Round($z.Temperature - 273.15, 2) } else { $null }
        if ($null -ne $c -and $z.Name) { $tz[$z.Name] = $c }
    }
    if ($tz.Count -gt 0) { $out.thermal_c = $tz }
    $cpu = Get-CimInstance -ClassName Win32_PerfFormattedData_Counters_ProcessorInformation | Where-Object { $_.Name -eq '_Total' } | Select-Object -First 1
    if ($cpu) {
        $out.cpu_util_pct = [int]$cpu.PercentProcessorUtility
        $out.cpu_mhz = [int]$cpu.ProcessorFrequency
    }
    $bat = Get-CimInstance -ClassName Win32_Battery | Select-Object -First 1
    if ($bat) {
        $out.battery_status = [int]$bat.BatteryStatus
        $out.battery_pct = [int]$bat.EstimatedChargeRemaining
    }
    Write-Output ($out | ConvertTo-Json -Compress -Depth 4)
    [Console]::Out.Flush()
    Start-Sleep -Milliseconds 1000
}
"""


def sample_system_telemetry_once() -> dict[str, object]:
    """Take a single snapshot of Windows EnergyMeter rails (NPU/SoC/System mW), thermal zones, and CPU."""
    ps_once = _TELEMETRY_PS_LOOP.replace("while ($true) {", "$once = $true; while ($once) { $once = $false;").replace("Start-Sleep -Milliseconds 1000", "")
    try:
        r = subprocess.run(
            [str(_POWERSHELL), "-NoProfile", "-NonInteractive", "-Command", ps_once],
            capture_output=True,
            text=True,
            timeout=6.0,
        )
        if r.returncode == 0 and r.stdout.strip():
            return json.loads(r.stdout.strip().splitlines()[-1])
    except Exception:
        pass
    return {"ts": int(time.time() * 1000)}


def integrate_rail_energy_j(
    samples: list[dict[str, object]],
    rail: str,
    window_epoch_ms: tuple[int, int] | None = None,
    target_duration_s: float | None = None,
) -> dict[str, float | int]:
    """Compute time-weighted trapezoidal energy (J) and mean power (W) for an EnergyMeter rail."""
    pts: list[tuple[float, float]] = []
    for s in samples:
        ts = s.get("ts")
        pm = s.get("power_mw")
        if ts is None or not isinstance(pm, dict) or rail not in pm:
            continue
        ts_ms = float(ts)
        if window_epoch_ms is not None:
            if ts_ms < float(window_epoch_ms[0]) - 250.0 or ts_ms > float(window_epoch_ms[1]) + 250.0:
                continue
        pts.append((ts_ms * 0.001, float(pm[rail]) * 0.001))  # (seconds, watts)
    if not pts:
        return {"samples": 0, "mean_w": 0.0, "peak_w": 0.0, "energy_j": 0.0, "covered_s": 0.0}
    pts.sort(key=lambda x: x[0])
    peak_w = max(w for _, w in pts)
    if len(pts) == 1:
        dur = float(target_duration_s) if (target_duration_s is not None and target_duration_s > 0.0) else 0.0
        return {
            "samples": 1,
            "mean_w": round(pts[0][1], 4),
            "peak_w": round(peak_w, 4),
            "energy_j": round(pts[0][1] * dur, 4),
            "covered_s": round(dur, 3),
        }
    trap_j = 0.0
    covered_s = 0.0
    for i in range(len(pts) - 1):
        dt = pts[i + 1][0] - pts[i][0]
        if dt <= 0.0:
            continue
        trap_j += 0.5 * (pts[i][1] + pts[i + 1][1]) * dt
        covered_s += dt
    mean_w = (trap_j / covered_s) if covered_s > 1e-6 else (sum(w for _, w in pts) / len(pts))
    dur_s = float(target_duration_s) if (target_duration_s is not None and target_duration_s > 0.0) else covered_s
    energy_j = mean_w * dur_s
    return {
        "samples": len(pts),
        "mean_w": round(mean_w, 4),
        "peak_w": round(peak_w, 4),
        "energy_j": round(energy_j, 4),
        "covered_s": round(covered_s, 3),
    }


POWER_RAILS = ("NPU", "SOC", "SYSTEM", "BATTERY")
EXTENDED_POWER_RAILS = ("GPU", "MEMORY", "INFRA", "CPU_CLUSTER_0", "CPU_CLUSTER_1", "CPU_CLUSTER_2")
ALL_POWER_RAILS = (*POWER_RAILS, *EXTENDED_POWER_RAILS)


def integrate_energy_counter_j(
    samples: list[dict[str, object]],
    counter_key: str,
    window_epoch_ms: tuple[float, float] | None = None,
    wrap_max: float | None = None,
) -> dict[str, float | int | str]:
    """Difference cumulative energy counters (J) with monotonic reset & wraparound handling."""
    unit_scale = {"j": 1.0, "mj": 1e-3, "uj": 1e-6}
    pts: list[tuple[float, int, float]] = []
    for idx, s in enumerate(samples):
        ts = s.get("rail_ts", {}).get(counter_key, s.get("ts"))
        counters = s.get("energy_counters")
        raw = counters.get(counter_key) if isinstance(counters, dict) else s.get(counter_key)
        if not (isinstance(ts, (int, float)) and math.isfinite(ts)):
            continue
        if not (isinstance(raw, (int, float)) and math.isfinite(raw) and raw >= 0):
            continue
        ts_ms = float(ts)
        if window_epoch_ms is not None:
            if ts_ms < float(window_epoch_ms[0]) - 250.0 or ts_ms > float(window_epoch_ms[1]) + 250.0:
                continue
        unit = str((s.get("counter_units") or {}).get(counter_key, "J")).strip().lower()
        pts.append((ts_ms * 0.001, idx, float(raw) * unit_scale.get(unit, 1.0)))

    pts.sort(key=lambda x: (x[0], x[1]))
    if len(pts) < 2:
        return {"samples": len(pts), "energy_j": 0.0, "mean_w": 0.0, "covered_s": 0.0, "resets": 0, "unit": "J"}

    total_j = 0.0
    covered_s = 0.0
    resets = 0
    prev_t, _, prev_v = pts[0]
    for cur_t, _, cur_v in pts[1:]:
        dt = cur_t - prev_t
        if dt <= 0.0:
            prev_t, prev_v = cur_t, cur_v
            continue
        if cur_v >= prev_v:
            delta_j = cur_v - prev_v
        else:
            resets += 1
            if wrap_max is not None and wrap_max > prev_v:
                delta_j = (float(wrap_max) - prev_v) + cur_v
            else:
                # Counter reset to 0 mid-interval; accumulate only post-reset monotonic energy.
                delta_j = cur_v
        total_j += max(0.0, delta_j)
        covered_s += dt
        prev_t, prev_v = cur_t, cur_v
    mean_w = (total_j / covered_s) if covered_s > 1e-6 else 0.0
    return {
        "samples": len(pts),
        "energy_j": round(total_j, 6),
        "mean_w": round(mean_w, 4),
        "covered_s": round(covered_s, 3),
        "resets": resets,
        "unit": "J",
    }


def window_power(samples, window):
    """Use the native sensor timestamps and a single power source per window."""
    start, end = window
    seconds = (end - start) / 1000
    if not math.isfinite(seconds) or seconds <= 0:
        return {}
    rows = [s for s in samples if start <= s.get("ts", -1) <= end]
    ac_states = {s["ac"] for s in rows if isinstance(s.get("ac"), bool)}
    if len(ac_states) > 1:
        return {}
    rails = {}
    for name in ALL_POWER_RAILS:
        # An AC transition or charging interval cannot be bridged by interpolation.
        if name == "BATTERY" and (not rows or any(s.get("ac") is not False or
                s.get("discharging") is not True for s in rows)):
            continue
        points = {}
        sources = set()
        for s in rows:
            value = (s.get("power_mw") or {}).get(name)
            ts = s.get("rail_ts", {}).get(name, s.get("ts"))
            if (isinstance(ts, (int, float)) and start <= ts <= end and
                    isinstance(value, (int, float)) and math.isfinite(value) and value >= 0):
                sources.add(s.get("rail_source", {}).get(name, "Windows EnergyMeter"))
                points[ts] = {**s, "ts": ts}
        if len(sources) != 1:
            continue
        times = sorted(points)
        if len(times) < 3 or max(b - a for a, b in zip(times, times[1:])) > 3000:
            continue
        stats = integrate_rail_energy_j(list(points.values()), name, target_duration_s=seconds)
        if stats["covered_s"] < 0.8 * seconds or stats["mean_w"] <= 0:
            continue
        rails[name] = {
            **stats,
            "source": next(iter(sources)),
            "ac": next(iter(ac_states), None),
            "units": {"mean_w": "W", "peak_w": "W", "energy_j": "J"},
        }
    return rails


def work_accounting_summary(session: dict) -> dict[str, object]:
    """Separate fresh 2-pass logical corrections from cached reuse, repeated presents, and drops."""
    ov = session.get("overall") or {}
    counters = session.get("counters") or {}
    cfg = session.get("config") or {}
    renderer = session.get("renderer") or {}
    stages = session.get("live_stages_ms") or {}
    admission = stages.get("admission") or {}
    fresh = ov.get("fresh_corrections")
    distinct = ov.get("distinct_enhanced_presents")
    presents_ok = ov.get("overlay_presents_ok")
    npu_calls = counters.get("npu_calls")
    reused_calls = counters.get("reused_graph_calls")
    returned = counters.get("returned_corrections")
    repeated = (
        max(0, int(presents_ok) - int(distinct))
        if isinstance(presents_ok, int) and isinstance(distinct, int)
        else None
    )
    discarded = (
        max(0, int(returned) - int(fresh))
        if isinstance(returned, int) and isinstance(fresh, int)
        else None
    )
    timeouts = ov.get("timeouts") if ov.get("timeouts") is not None else admission.get("timeouts")
    drops = renderer.get("dropped") if renderer else ov.get("drops")
    preset_id = str(cfg.get("preset") or "")
    return {
        "fresh_corrections": fresh,
        "two_pass_single_correction": bool(preset_id.startswith("2x_")) if preset_id else None,
        "distinct_enhanced_presents": distinct,
        "cached_reuse": reused_calls,
        "repeated_presents": repeated,
        "submitted_npu_calls": npu_calls,
        "discarded_outputs": discarded,
        "suppressed_edits": ov.get("suppressed_edits"),
        "timeouts": timeouts,
        "drops": drops,
    }


def correction_energy(session: dict, samples: list[dict]) -> dict:
    """Keep a bypass power baseline even when there are no fresh corrections."""
    ov = session["overall"]
    fresh = ov.get("fresh_corrections")
    distinct = ov.get("distinct_enhanced_presents")
    matched_displayed = ov.get("displayed_fresh_corrections") or (session.get("renderer") or {}).get("displayed_fresh_corrections")
    if isinstance(matched_displayed, (int, float)) and matched_displayed > 0:
        display_attr = "matched_display_id"
        disp_count = float(matched_displayed)
    elif fresh:
        display_attr = "fresh_output_proxy"
        disp_count = float(fresh)
    else:
        display_attr = "unavailable"
        disp_count = None

    result = {
        "fresh_corrections": fresh,
        "display_attribution": display_attr,
        "work_accounting": work_accounting_summary(session),
        "overlapping_rails_non_additive": True,
        "rails": {},
        "window_power": {},
        "status": "unavailable",
        "reason": "Invalid session time window",
    }
    start, end = session["wall_window_epoch_ms"]
    duration = (end - start) / 1000
    if duration <= 0 or abs(session["elapsed_s"] - duration) > 0.25:
        return result
    rails = window_power(samples, (start, end))
    result["window_power"] = rails
    if not rails:
        result["reason"] = ("No power samples" if not any(s.get("power_mw") for s in samples)
                            else "No stable source with sufficient power coverage")
        return result
    if not fresh:
        result["reason"] = "No fresh corrections"
        return result
    for name, stats in rails.items():
        e_j = float(stats["energy_j"])
        row = {
            **stats,
            "gross_mj_per_fresh": round(1000 * e_j / fresh, 4),
            "gross_fresh_per_j": round(fresh / e_j, 4) if e_j > 0 else None,
            "display_attribution": display_attr,
        }
        if distinct and distinct >= fresh:
            row["gross_mj_per_distinct"] = round(1000 * e_j / distinct, 4)
        if disp_count and e_j > 0:
            dfpj = round(disp_count / e_j, 4)
            gmj_d = round(1000 * e_j / disp_count, 4)
            row["displayed_fresh_per_j"] = dfpj
            if display_attr == "matched_display_id":
                row["gross_mj_per_displayed_fresh"] = gmj_d
            else:
                row["displayed_fresh_per_j_proxy"] = dfpj
                row["gross_mj_per_displayed_fresh_proxy"] = gmj_d
        result["rails"][name] = row
    result["status"] = "measured"
    del result["reason"]
    return result


def _mean_temp_c(session: dict) -> float | None:
    if isinstance(session.get("thermal_max_zone_c_mean"), (int, float)):
        return float(session["thermal_max_zone_c_mean"])
    st = ((session.get("system_telemetry") or {}).get("overall") or {}).get("thermal_max_zone_c_mean")
    return float(st) if isinstance(st, (int, float)) else None


def _session_fps(session: dict) -> float | None:
    ren = session.get("renderer") or {}
    if ren.get("status") == "measured" and isinstance(ren.get("fps"), (int, float)) and ren["fps"] > 0:
        return float(ren["fps"])
    ov_fps = (session.get("overall") or {}).get("game_fps_avg")
    return float(ov_fps) if isinstance(ov_fps, (int, float)) and ov_fps > 0 else None


def incremental_soc_energy(
    active_session: dict,
    active_samples: list[dict] | None,
    bypass_session: dict,
    bypass_samples: list[dict] | None = None,
    *,
    rail: str = "SOC",
    max_fps_drift_pct: float = 5.0,
    max_temp_drift_c: float = 5.0,
) -> dict[str, object]:
    """Subtract matched interleaved bypass watts from active rail energy, flagging divergence cleanly."""
    reasons: list[str] = []
    if (bypass_session.get("counters") or {}).get("npu_calls", 0):
        reasons.append("bypass_had_npu_calls")
    if active_session.get("resolution") != bypass_session.get("resolution"):
        reasons.append("resolution_mismatch")
    ren_a = active_session.get("renderer") or {}
    ren_b = bypass_session.get("renderer") or {}
    if ren_a.get("status") == ren_b.get("status") == "measured" and ren_a.get("pid") != ren_b.get("pid"):
        reasons.append("renderer_pid_mismatch")

    a_start, a_end = active_session.get("wall_window_epoch_ms", [0, 0])
    active_s = (a_end - a_start) / 1000.0 if a_end > a_start else float(active_session.get("elapsed_s") or 0.0)
    fresh = (active_session.get("overall") or {}).get("fresh_corrections")
    if not (isinstance(fresh, (int, float)) and fresh > 0):
        reasons.append("no_fresh_corrections")

    if active_samples is not None and a_end > a_start:
        a_wp = window_power(active_samples, (a_start, a_end))
    else:
        a_wp = (active_session.get("correction_energy") or {}).get("window_power") or {}
    b_start, b_end = bypass_session.get("wall_window_epoch_ms", [0, 0])
    if bypass_samples is not None and b_end > b_start:
        b_wp = window_power(bypass_samples, (b_start, b_end))
    else:
        b_wp = (bypass_session.get("correction_energy") or {}).get("window_power") or {}

    a_rail = a_wp.get(rail)
    b_rail = b_wp.get(rail)
    if not a_rail or not b_rail:
        reasons.append(f"missing_{rail}_rail")
    elif (a_rail.get("source"), a_rail.get("ac")) != (b_rail.get("source"), b_rail.get("ac")):
        reasons.append("sensor_or_ac_mismatch")

    a_fps, b_fps = _session_fps(active_session), _session_fps(bypass_session)
    if a_fps and b_fps:
        fps_drift_pct = abs(a_fps - b_fps) * 100.0 / b_fps
        if fps_drift_pct > max_fps_drift_pct:
            reasons.append(f"workload_fps_drift_{fps_drift_pct:.2f}pct")
    a_temp, b_temp = _mean_temp_c(active_session), _mean_temp_c(bypass_session)
    if a_temp is not None and b_temp is not None:
        dt_c = abs(a_temp - b_temp)
        if dt_c > max_temp_drift_c:
            reasons.append(f"thermal_drift_{dt_c:.2f}C")

    delta_w = None
    inc_mj = None
    negative = False
    if a_rail and b_rail:
        delta_w = float(a_rail["mean_w"]) - float(b_rail["mean_w"])
        if fresh and active_s > 0:
            inc_mj = round(1000.0 * delta_w * active_s / float(fresh), 4)
            negative = inc_mj < 0

    bypass_work = {
        "capture_route": (bypass_session.get("capture") or {}).get("actual") or "replay_host",
        "present_sync_interval": bypass_session.get("present_sync_interval"),
        "bypass_npu_calls": (bypass_session.get("counters") or {}).get("npu_calls", 0),
        "bypass_elapsed_s": bypass_session.get("elapsed_s"),
    }
    return {
        "status": "measured" if (inc_mj is not None and not reasons) else ("unreliable" if inc_mj is not None else "unavailable"),
        "rail": rail,
        "source": (a_rail or {}).get("source"),
        "ac": (a_rail or {}).get("ac"),
        "active_mean_w": (a_rail or {}).get("mean_w"),
        "bypass_mean_w": (b_rail or {}).get("mean_w"),
        "delta_watts": round(delta_w, 4) if delta_w is not None else None,
        "active_s": round(active_s, 3),
        "fresh_corrections": fresh,
        "incremental_mj_per_fresh": inc_mj,
        "negative_estimate": negative,
        "reliable": len(reasons) == 0 and inc_mj is not None,
        "unreliable_reasons": reasons,
        "bypass_work_retained": bypass_work,
    }


def compare_to_bypass(arms):
    """Pair only within a round. Reverse-order rounds can finish bypass last."""
    pairs = {}
    for key, data in arms.items():
        if data["arm"] in ("bypass", "bypass_park", "bypass_relax_power"):
            continue
        reference = next((r for r in arms.values() if r["round"] == data["round"]
                          and r.get("variant") == data.get("variant")
                          and r["arm"] in ("bypass", "bypass_park", "bypass_relax_power")), None)
        if not reference or reference["counters"]["npu_calls"]:
            continue
        if data.get("resolution") != reference.get("resolution"):
            continue
        pair = {"rail_delta": {}, "incremental_rails": {}}
        game = data.get("renderer") or {}
        base = reference.get("renderer") or {}
        if (game.get("status") == base.get("status") == "measured" and
                game["pid"] == base["pid"]):
            pair["game_p95_delta_ms"] = round(game["between_presents_ms"]["p95"] -
                                               base["between_presents_ms"]["p95"], 4)
            pair["game_fps_delta"] = round(game["fps"] - base["fps"], 4)
        fresh_rate = data["overall"].get("fresh_corrections_per_s")
        control = reference["correction_energy"]["window_power"]
        for name, rail in data["correction_energy"]["window_power"].items():
            prior = control.get(name)
            if not prior or (rail["source"], rail["ac"]) != (prior["source"], prior["ac"]):
                continue
            delta = rail["mean_w"] - prior["mean_w"]
            inc = incremental_soc_energy(data, None, reference, None, rail=name)
            pair["rail_delta"][name] = dict(
                source=rail["source"],
                watts=round(delta, 4),
                mj_per_fresh=round(1000 * delta / fresh_rate, 4) if fresh_rate else None,
                negative_estimate=delta < 0,
                reliable=inc["reliable"],
                unreliable_reasons=inc["unreliable_reasons"],
            )
            pair["incremental_rails"][name] = inc
        if pair["rail_delta"] or "game_p95_delta_ms" in pair:
            pairs[key] = pair
    return pairs


class TelemetrySampler:
    """Streams 1 Hz hardware EnergyMeter power rails (NPU/SoC/System mW) & thermal zones from one persistent PowerShell process."""

    def __init__(self, interval_s: float = 1.0, native_exe: Path | None = None) -> None:
        self.native_exe = native_exe
        self.interval_s = interval_s
        self.samples: list[dict[str, object]] = []
        self._lock = threading.Lock()
        self._proc: subprocess.Popen[str] | None = None
        self._t0 = 0.0
        self._thr: threading.Thread | None = None

    def start(self) -> None:
        self._t0 = time.monotonic()
        ms = max(250, int(round(self.interval_s * 1000.0)))
        script = _TELEMETRY_PS_LOOP.replace("Start-Sleep -Milliseconds 1000", f"Start-Sleep -Milliseconds {ms}")
        self._proc = subprocess.Popen(
            [str(self.native_exe), "--power-stream"] if self.native_exe else
            [str(_POWERSHELL), "-NoProfile", "-NonInteractive", "-Command", script],
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
            text=True,
        )
        self._thr = threading.Thread(target=self._reader, daemon=True)
        self._thr.start()

    def _reader(self) -> None:
        assert self._proc is not None and self._proc.stdout is not None
        for line in self._proc.stdout:
            line = line.strip()
            if not line:
                continue
            try:
                s = json.loads(line)
                s["elapsed_s"] = round(time.monotonic() - self._t0, 2)
                with self._lock:
                    self.samples.append(s)
            except Exception:
                pass

    def snapshot_samples(self) -> list[dict[str, object]]:
        with self._lock:
            return list(self.samples)

    def wait_for_first_sample(self, timeout_s: float = 8.0) -> bool:
        deadline = time.monotonic() + timeout_s
        while time.monotonic() < deadline:
            with self._lock:
                if self.samples:
                    return True
            time.sleep(0.05)
        return False

    def stop(self) -> dict[str, object]:
        if self._proc is not None:
            try:
                self._proc.terminate()
                self._proc.wait(timeout=4.0)
            except Exception:
                try:
                    self._proc.kill()
                except Exception:
                    pass
        if self._thr is not None:
            self._thr.join(timeout=4.0)
        return self.summarize()

    def summarize(self) -> dict[str, object]:
        samples = self.snapshot_samples()
        if not samples:
            return {"samples": 0}
        max_el = max(float(s.get("elapsed_s", 0.0)) for s in samples)
        win = 300.0 if max_el >= 600.0 else max(1.0, max_el / 3.0)

        def _agg(sub: list[dict[str, object]]) -> dict[str, object]:
            out: dict[str, object] = {"samples": len(sub)}
            rails = (*POWER_RAILS, "GPU", "MEMORY", "INFRA", "CPU_CLUSTER_0", "CPU_CLUSTER_1", "CPU_CLUSTER_2")
            for r in rails:
                vals = [
                    float(s["power_mw"][r])
                    for s in sub
                    if isinstance(s.get("power_mw"), dict) and r in s["power_mw"]
                ]
                if vals:
                    out[f"power_{r.lower()}_w_mean"] = round((sum(vals) / len(vals)) / 1000.0, 3)
                    out[f"power_{r.lower()}_w_peak"] = round(max(vals) / 1000.0, 3)
            # Summarize active core thermal zones (exclude static high-offset TZ37 separately so real skin/die rise is clear)
            core_tz_max = []
            tz99_vals = []
            tz1_vals = []
            for s in sub:
                tz = s.get("thermal_c")
                if not isinstance(tz, dict):
                    continue
                if r"\_SB.TZ99" in tz:
                    tz99_vals.append(float(tz[r"\_SB.TZ99"]))
                if r"\_SB.TZ1" in tz:
                    tz1_vals.append(float(tz[r"\_SB.TZ1"]))
                cvals = [float(v) for k, v in tz.items() if "TZ37" not in k and 15.0 < float(v) < 110.0]
                if cvals:
                    core_tz_max.append(max(cvals))
            if core_tz_max:
                out["thermal_max_zone_c_mean"] = round(sum(core_tz_max) / len(core_tz_max), 2)
                out["thermal_max_zone_c_peak"] = round(max(core_tz_max), 2)
            if tz99_vals:
                out["thermal_tz99_c_mean"] = round(sum(tz99_vals) / len(tz99_vals), 2)
                out["thermal_tz99_c_peak"] = round(max(tz99_vals), 2)
            if tz1_vals:
                out["thermal_tz1_c_mean"] = round(sum(tz1_vals) / len(tz1_vals), 2)
            cpu_u = [float(s["cpu_util_pct"]) for s in sub if s.get("cpu_util_pct") is not None]
            if cpu_u:
                out["cpu_util_pct_mean"] = round(sum(cpu_u) / len(cpu_u), 1)
            cpu_m = [float(s["cpu_mhz"]) for s in sub if s.get("cpu_mhz") is not None]
            if cpu_m:
                out["cpu_mhz_mean"] = round(sum(cpu_m) / len(cpu_m), 0)
            return out

        opening = [s for s in samples if float(s.get("elapsed_s", 0.0)) <= win]
        final = [s for s in samples if float(s.get("elapsed_s", 0.0)) >= max(0.0, max_el - win)]
        return {
            "overall": _agg(samples),
            "opening_window": _agg(opening),
            "final_window": _agg(final),
            "raw_sample_count": len(samples),
            "first_sample": samples[0],
            "last_sample": samples[-1],
        }


def prepare_replay_frame_list(work_dir: Path) -> Path:
    sys.path.insert(0, str(ROOT / "results" / "probes"))
    import prep_returnal_frame as prep

    frames_dir = work_dir / "replay_frames"
    frames_dir.mkdir(parents=True, exist_ok=True)
    paths: list[str] = []
    # Extract 16 genuine 2880x1800 Returnal frames across 3 distinct gameplay scenes (with motion + cuts)
    plan = [
        ("returnal_live_01", [0, 2, 4, 6, 8, 10]),
        ("blue_boulder_sleeve", [0, 2, 4, 6, 8, 10]),
        ("warm_doorway_edge", [0, 4]),
        ("red_portal_chamber", [0, 4]),
    ]
    idx = 0
    for sc, fidxs in plan:
        raws, _, _ = prep.extract_returnal_frames(sc, fidxs)
        for raw in raws:
            p = frames_dir / f"rf_{idx:02d}_{sc}.bgra"
            if not p.is_file() or p.stat().st_size != len(raw):
                p.write_bytes(raw)
            paths.append(str(p))
            idx += 1
    list_file = work_dir / "replay_frames.txt"
    list_file.write_text("\n".join(paths) + "\n", encoding="utf-8")
    return list_file


def is_on_input_desktop() -> bool:
    """Conservative replay selection. Matching desktop names alone cannot prove capture access."""
    import ctypes as c
    from ctypes import wintypes as w

    try:
        u32 = c.WinDLL("user32")
        k32 = c.WinDLL("kernel32")
        adv = c.WinDLL("advapi32")
        token = w.HANDLE()
        # Query only. AppContainer processes can share the Default desktop
        # name while both monitor capture APIs still return E_ACCESSDENIED.
        if not adv.OpenProcessToken(w.HANDLE(-1), 0x0008, c.byref(token)):
            return False
        try:
            restricted, size = w.DWORD(), w.DWORD()
            if not adv.GetTokenInformation(token, 29, c.byref(restricted), c.sizeof(restricted), c.byref(size)):
                return False
            if restricted.value:
                return False
        finally:
            k32.CloseHandle(token)

        u32.OpenInputDesktop.restype = u32.GetThreadDesktop.restype = w.HANDLE
        hi = u32.OpenInputDesktop(0, False, 0x0001)  # DESKTOP_READOBJECTS
        if not hi:
            return False
        try:
            def name(handle):
                buf = c.create_unicode_buffer(256)
                need = w.DWORD()
                if handle and u32.GetUserObjectInformationW(w.HANDLE(handle), 2, buf, c.sizeof(buf), c.byref(need)):
                    return buf.value.casefold()
                return ""

            active = name(hi)
            return bool(active and active == name(u32.GetThreadDesktop(k32.GetCurrentThreadId())))
        finally:
            u32.CloseDesktop(w.HANDLE(hi))
    except (AttributeError, OSError):
        return False


def run_arm(
    arm: str,
    seconds: int,
    out_dir: Path,
    bundle: Path,
    preset: str,
    boost: float,
    title: str | None,
    replay_list: Path | None,
    threads: int,
    headless_replay: bool = False,
    sdk_htp: bool = False,
    direct_replay: bool = False,
    native_power: bool = False,
    game: tuple[int, int] | None = None,
    compare_interval: bool = False,
) -> dict[str, object]:
    out_dir.mkdir(parents=True, exist_ok=True)
    sess_json = out_dir / f"{arm}_session.json"
    replay_json = out_dir / f"{arm}_replay_presenter.json"
    if sess_json.exists():
        sess_json.unlink()

    replay_proc = None
    target_title = title or "Returnal Replay 2880x1800"
    overlay_exe = build_overlay()
    env = None
    if sdk_htp:
        lib, _ = resolve_runtime_sdk()
        if lib is None:
            raise RuntimeError("QAIRT SDK missing")
        env = sdk_htp_environment(lib)
    if replay_list is not None and not direct_replay:
        exe = build_replay_player()
        replay_proc = subprocess.Popen(
            [
                str(exe),
                "--frames-list",
                str(replay_list),
                "--seconds",
                str(seconds + 6),
                "--out-json",
                str(replay_json),
            ],
            cwd=str(ROOT),
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        assert replay_proc.stderr is not None
        ready_deadline = time.monotonic() + 20.0
        while time.monotonic() < ready_deadline:
            ln = replay_proc.stderr.readline()
            if not ln:
                break
            if "[replay] READY" in ln:
                break
        time.sleep(0.3)

    if headless_replay and replay_list is not None:
        cmd = [
            str(overlay_exe),
            "--config",
            str(bundle),
            "--threads",
            str(threads),
            "--bench-sustained-replay",
            str(replay_list),
            "--preset",
            preset,
            "--fast",
            "--boost",
            f"{boost:.2f}",
            "--session-log",
            str(sess_json),
            "--session-seconds",
            str(seconds),
        ] + ARMS[arm]
    else:
        cmd = [
            str(overlay_exe),
            "--config",
            str(bundle),
            "--threads",
            str(threads),
            *(["--hwnd", str(game[0])] if game else ["--title-match", target_title]),
            "--always-visible",
            "--no-prefs",
            "--hide-menu",
            "--preset",
            preset,
            "--native" if arm.startswith("pipeline_") else "--fast",
            "--boost",
            f"{boost:.2f}",
            "--strength",
            "100",
            "--temporal",
            "0.30",
            "--session-log",
            str(sess_json),
            "--session-seconds",
            str(seconds),
        ] + ARMS[arm]

    if compare_interval and arm.startswith("pipeline_"):
        cmd += ["--capture", "wgc"]
    if direct_replay:
        cmd += ["--no-synth-pan", "--warmup-seconds", "2"]
    mode_lbl = "headless-60Hz" if (headless_replay and replay_list is not None) else "WGC+Present1(1)"
    print(f"[bench] Starting arm={arm} ({seconds}s, {mode_lbl}, preset={preset}, boost={boost:.2f}x)...", flush=True)
    sampler = TelemetrySampler(interval_s=1.0, native_exe=overlay_exe if native_power else None)
    trace = None
    if game:
        if not any((w["hwnd"], w["pid"]) == game for w in enumerate_windows()):
            raise RuntimeError("The selected game window closed or changed")
        trace = GameTrace(game[1], out_dir / f"{arm}_game.csv")
    sampler.start()
    try:
        if trace:
            trace.start(seconds)
        res = subprocess.run(cmd, cwd=str(ROOT), env=env, capture_output=True, text=True, timeout=seconds + 60)
    finally:
        sys_tel = sampler.stop()
        if trace:
            trace.stop()
        if replay_proc is not None:
            try:
                replay_proc.wait(timeout=15)
            except subprocess.TimeoutExpired:
                replay_proc.terminate()
                replay_proc.wait(timeout=5)

    if res.returncode != 0 or not sess_json.is_file():
        print(res.stderr, file=sys.stderr)
        raise RuntimeError(f"Arm {arm} failed (rc={res.returncode})")
    if res.stderr:
        for ln in res.stderr.strip().splitlines()[-12:]:
            print("  [ov]", ln, flush=True)

    sess_data = json.loads(sess_json.read_text(encoding="utf-8"))
    verify_replay_mode(arm, sess_data, compare_interval=compare_interval)
    if "--benchmark-calibration" not in ARMS[arm] and sess_data["config"]["preset"] != preset:
        raise RuntimeError("Selected preset changed during measurement")
    if game and bool(sess_data["config"]["enabled"]) != ("--start-off" not in ARMS[arm]):
        raise RuntimeError("Overlay enable state changed during measurement")
    sess_data["arm"] = arm
    if trace:
        sess_data["renderer"] = trace.summarize(sess_data)
    sess_data["system_telemetry"] = sys_tel
    samples = sampler.snapshot_samples()
    sess_data["correction_energy"] = correction_energy(sess_data, samples)
    if native_power:
        # Keep the low-rate readings so each derived joule figure can be audited.
        sess_data["power_samples"] = samples
    if replay_proc is not None and replay_json.is_file():
        sess_data["replay_presenter"] = json.loads(replay_json.read_text(encoding="utf-8"))
    sess_json.write_text(json.dumps(sess_data, indent=2) + "\n", encoding="utf-8")
    ov = sess_data["overall"]
    print(
        f"[bench] Done arm={arm}: source_p95={ov['game_frame_p95_ms']:.2f}ms "
        f"(fps={ov['game_fps_avg']:.1f}), distinct_enh_fps={ov['distinct_enhanced_fps']:.1f}, "
        f"age_p95={ov['correction_age_p95_ms']:.2f}ms, qnn_p95={ov['qnn_ms_p95']:.2f}ms, "
        f"npu_calls={sess_data['counters']['npu_calls']}",
        flush=True,
    )
    return sess_data


@contextmanager
def scrolling_target(exe):
    """Own one timed synthetic window. Never fall back to a desktop or game."""
    import ctypes
    if not is_on_input_desktop():
        raise RuntimeError("Synthetic window capture needs an active desktop")
    with subprocess.Popen([exe, "scroll"], stdout=subprocess.PIPE, text=True) as child:
        hwnd = 0
        try:
            hwnd = int(child.stdout.readline())
            yield hwnd, child.pid
        finally:
            if child.poll() is None and hwnd:
                owner = ctypes.c_ulong()
                user = ctypes.windll.user32
                handle = ctypes.c_void_p(hwnd)
                user.GetWindowThreadProcessId(handle, ctypes.byref(owner))
                if owner.value == child.pid:
                    user.PostMessageW(handle, 0x0010, 0, 0)
            try:
                child.wait(timeout=4)
            except subprocess.TimeoutExpired:
                child.terminate()
                child.wait(timeout=5)


def select_game(title, windows):
    match = title.strip().casefold()
    candidates = [w for w in windows if match and match in w["title"].casefold()]
    exact = [w for w in candidates if w["title"].casefold() == match]
    candidates = exact or candidates
    if len(candidates) != 1:
        raise ValueError("Use a title identifying exactly one visible game window")
    w = candidates[0]
    return w["hwnd"], w["pid"]


def session_order(arms, rounds, compare=False):
    variants = ("control", "candidate") if compare else ("control",)
    pairs = [(arm, variant) for arm in arms for variant in variants]
    return [(i, arm, variant) for i in range(rounds)
            for arm, variant in (pairs if i % 2 == 0 else reversed(pairs))]


def source_age_reliable(overall):
    """Require representative timestamps for a source-to-present comparison."""
    if "overlay_presents_ok" not in overall:
        return False
    accepted = overall["overlay_presents_ok"] - overall.get("suppressed_edits", 0)
    return accepted > 0 and overall.get("source_age_samples", 0) >= .8 * accepted


def paired_work(arms):
    """Median candidate minus control, only for completed pairs with fresh results."""
    grouped = {}
    for row in arms.values():
        grouped.setdefault((row["arm"], row["round"]), {})[row["variant"]] = row
    result = {}
    for (arm, _), group in grouped.items():
        if set(group) != {"control", "candidate"}:
            continue
        old, new = group["control"], group["candidate"]
        if old["resolution"] != new["resolution"] or not all(
                r["overall"].get("fresh_corrections") for r in (old, new)):
            continue
        deltas = result.setdefault(arm, {})
        def add(key, measure):
            a, b = measure(old), measure(new)
            if a is not None and b is not None:
                deltas.setdefault(key, []).append(b - a)
        for field in ("qnn_ms_p95", "correction_age_p95_ms", "fresh_corrections_per_s",
                      "source_to_present_p95_ms", "correction_age_p99_ms", "suppressed_edits"):
            if field == "source_to_present_p95_ms" and not all(source_age_reliable(r["overall"]) for r in (old,new)):
                continue
            add(field, lambda r: r["overall"].get(field))
        add("graph_ms_per_fresh", lambda r: (r.get("unified_graph_work") or {}).get("execute_ms_per_fresh"))
        for name, rail in new["correction_energy"]["rails"].items():
            base = old["correction_energy"]["rails"].get(name)
            if base and rail["source"] == base["source"] and old.get("power_source") == new.get("power_source"):
                add(name + "_mj_per_fresh", lambda r: r["correction_energy"]["rails"][name]["gross_mj_per_fresh"])
    return {arm: {key: dict(pairs=len(v), delta=round(statistics.median(v), 5))
                  for key, v in values.items()} for arm, values in result.items()}


def session_table(summary):
    lines = [f"# HexEn QNN at {summary['preset']}", "",
             "Game intervals come from PresentMon. Source intervals come from capture or replay.",
             "Energy is gross rail mJ per fresh correction. A dash means unavailable.", "",
             "Work per fresh correction includes all unified graph calls and process CPU time. "
             "Graph time includes host waits and cannot establish device utilization or power.", "",
             "Age starts at host processing. Source age starts at the captured image timestamp and ends "
             "after Present returns. It excludes scanout. Suppressed edits show the current source unchanged.", "",
             "Duty shows frames running with the lower power request over eligible frames.",
             "A fallback means the timing guard returned to BURST.", "",
             "| Run | Source p95 ms | Game FPS | Game p95 ms | QNN p95 ms | Age p95 ms | Age p99 ms | Capture lead p95 ms | Source age p95 ms | Timestamped | Suppressed | Fresh/s | Graph ms/fresh | CPU ms/fresh | Calls | Reused calls | Returns | Duty | NPU mJ | SoC mJ | System mJ | Battery mJ |",
             "|---|" + "---:|" * 21]
    if summary.get("mode") == "synthetic_scroll_2880x1800":
        lines[0] = f"# HexEn synthetic DX11 scroll at {summary['preset']}"
        lines[2] = "Game columns measure the generated scrolling window. The fixture does not run a game."
    notes = set()
    def fmt(value):
        return "-" if value is None else f"{value:.2f}"
    for key, data in summary["arms"].items():
        ov, counters = data["overall"], data["counters"]
        game = data.get("renderer") or {}
        energy = data["correction_energy"]
        for info in (game, energy):
            if info.get("reason"):
                notes.add(info["reason"].replace("\n", " "))
        usable = source_age_reliable(ov)
        if not usable and ov.get("overlay_presents_ok"):
            notes.add("Under 80% valid source timestamps. Capture lead and source age omitted for affected runs.")
        graph_work = data.get("unified_graph_work") or {}
        total_cpu = (data.get("process_cpu") or {}).get("total_ms")
        fresh = ov.get("fresh_corrections")
        row = [key, fmt(ov["game_frame_p95_ms"]), fmt(game.get("fps")),
               fmt((game.get("between_presents_ms") or {}).get("p95")),
               fmt(ov["qnn_ms_p95"] if counters["npu_calls"] else None),
               fmt(ov["correction_age_p95_ms"] if ov["distinct_enhanced_presents"] else None),
               fmt(ov.get("correction_age_p99_ms") if ov["distinct_enhanced_presents"] else None),
               fmt(ov.get("capture_lead_p95_ms") if usable else None), fmt(ov.get("source_to_present_p95_ms") if usable else None),
               str(ov.get("source_age_samples", "-")), str(ov.get("suppressed_edits", "-")),
               fmt(ov.get("fresh_corrections_per_s")), fmt(graph_work.get("execute_ms_per_fresh")),
               fmt(total_cpu / fresh if fresh and total_cpu is not None else None), str(counters["npu_calls"]),
               str(counters.get("reused_graph_calls", "-")), str(counters.get("returned_corrections", "-"))]
        guard = (data.get("power_audit") or {}).get("deadline") or {}
        duty = "-"
        if guard.get("inference_frames"):
            duty = f"{guard['duty_frames']}/{guard['inference_frames']}"
            if guard.get("blocked"):
                duty += " fallback"
        row.append(duty)
        row.extend(fmt(energy["rails"].get(rail, {}).get("gross_mj_per_fresh"))
                   for rail in POWER_RAILS)
        lines.append("| " + " | ".join(row) + " |")
    live = [(key, row["live_stages_ms"]) for key,row in summary["arms"].items()
            if (row.get("live_stages_ms") or {}).get("samples")]
    if live:
        lines.extend(["", "## New capture timing", "",
                      "Milliseconds at p95 for successful presentations of newly captured frames. "
                      "Wait includes idle time. Copy includes releasing the capture surface. "
                      "Map measures CPU time waiting for read access. Present excludes upload. "
                      "Redraws reuse an earlier capture and are counted separately.", "",
                      "| Run | New | Redraws | Drained | Wait | Acquire | Copy | Map | Host | Compose | Upload | Present | Dispatch |",
                      "|---|" + "---:|" * 12])
        for key,s in live:
            row = [key, str(s["samples"]), str(s["redraws"]), str(s["drained_older"])]
            row.extend(fmt(s[k]["p95"]) for k in ("wait","acquire","copy","map","host","compose","upload","present","dispatch"))
            lines.append("| " + " | ".join(row) + " |")
        lines.extend(["", "Slow means dispatch exceeded 12 ms. The next two means use only those frames. "
                      "The remaining columns compare readback after a redraw with other frames.", "",
                      "| Run | Slow | Mean Map | Mean Present | After redraw | Map p95 after redraw | Map p95 otherwise |",
                      "|---|---:|---:|---:|---:|---:|---:|"])
        for key,s in live:
            row = [key, str(s["slow"])]
            row.extend(fmt(s[k]["slow_mean"] if s["slow"] else None) for k in ("map","present"))
            row.extend([str(s.get("after_redraw","-")), fmt(s.get("map_after_redraw_p95")),
                        fmt(s.get("map_regular_p95"))])
            lines.append("| " + " | ".join(row) + " |")
        lines.extend(["", "## Capture clock and Async handoff", "",
                      "Offset is host dispatch minus the source timestamp. Negative means Windows "
                      "reported a future time. Input age keeps the original dispatch time on a redraw. "
                      "Handoff measures fresh publication through the first accepted Present return.", "",
                      "| Run | WGC min ms | Offset p50 ms | Future stamps | Input age p95 ms | Handoff p95 ms |",
                      "|---|---:|---:|---:|---:|---:|"])
        for key,s in live:
            ticks=s.get("interval_after",-1)
            lines.append("| " + " | ".join([key, fmt(ticks/10000 if ticks>=0 else None),
                fmt(s.get("source_offset",{}).get("p50")), str(s.get("future_timestamps","-")),
                fmt(s.get("input_age",{}).get("p95")),fmt(s.get("publication_to_present",{}).get("p95"))]) + " |")
    tails = [(key, (row.get("live_stages_ms") or {}).get("oldest_5pct_mean"))
             for key, row in summary["arms"].items()]
    if any(t for _, t in tails):
        lines.extend(["", "## Oldest 5% of accepted Async corrections", "",
                      "Mean milliseconds on the same presentations, selected by total input age. "
                      "Prepare starts at host capture and includes staging. Pending ends at producer pickup. "
                      "Producer includes inference and decoding. Ready ends at the first display pickup. "
                      "Display includes reuse through Present return or the end of replay composition. "
                      "These times exclude scanout.", "",
                      "| Run | Tail / accepted | Prepare | Pending | Producer | Ready | Display + reuse | Total |",
                      "|---|---:|---:|---:|---:|---:|---:|---:|"])
        for key,t in tails:
            if t:
                values = [fmt(t[name]) for name in
                          ("prepare","pending","producer","ready","display_and_reuse","age")]
                lines.append("| " + " | ".join([key, f'{t["tail"]} / {t["samples"]}', *values]) + " |")
    game_rows = [(key, row) for key, row in summary["arms"].items() if row.get("renderer")]
    if game_rows:
        lines.extend(["", "## Game and overlay rates", "",
                      "Shown estimates game frames reaching display from PresentMon display times. "
                      "Overlay counts successful HexEn presents, including reused corrections. "
                      "Fresh counts newly computed corrections accepted for display.", "",
                      "| Run | Game submits/s | Shown/s | Dropped | Overlay/s | Fresh/s | Fresh age p95 ms |",
                      "|---|---:|---:|---:|---:|---:|---:|"])
        for key,row in game_rows:
            game = row["renderer"]
            o = row["overall"]
            overlay_rate = o.get("overlay_presents_ok", 0) / row["elapsed_s"] if row.get("elapsed_s") else None
            lines.append("| " + " | ".join([key, fmt(game.get("fps")), fmt(game.get("displayed_fps")),
                str(game.get("dropped", "-")), fmt(overlay_rate), fmt(o.get("fresh_corrections_per_s")),
                fmt(o.get("fresh_age_p95_ms") if o.get("fresh_corrections") else None)]) + " |")
    measured = [(key, row["live_stages_ms"]) for key,row in summary["arms"].items()
                if (row.get("live_stages_ms") or {}).get("rejections")
                and (row["live_stages_ms"].get("samples") or row.get("async_handoff"))]
    if measured:
        lines.extend(["", "## Adaptive capture and correction suppression", "",
                      "Fast and limited count arriving frames while the controller is active. "
                      "Repeat drains avoid a new submission on the first unchanged frame. "
                      "Grid changes, scene mismatches and invalid inputs explain suppressed edits. "
                      "Reused is the subset with an older result. Longest counts consecutive suppressions. "
                      "Recovered counts verified pans accepted after a rejected initial match.", "",
                      "| Run | Fast | Limited | Changes | Failures | Repeat drains | Grid | Mismatch | Invalid | Reused | Longest | Recovered |",
                      "|---|" + "---:|" * 11])
        for key,s in measured:
            p, r = s.get("pacing", {}), s["rejections"]
            counts = [p.get(k, "-") for k in ("fast","limited","changes","failures","repeat_drains")]
            counts += [r.get(k, "-") for k in ("grid","mismatch","invalid","reused","longest_run","recovered")]
            lines.append("| " + " | ".join([key, *map(str, counts)]) + " |")
    pipeline = [(key, row) for key, row in summary["arms"].items()
                if row.get("arm","").startswith("pipeline_")]
    if pipeline:
        lines.extend(["", "## Live pipeline", "",
                      "Counts cover successful overlay presents. Uncalibrated frames include startup "
                      "and any return to ordinary Auto. Power is gross mean rail power.", "",
                      "| Run | Calibrated / total | Measured choices (frames) | NPU W | SoC W |",
                      "|---|---:|---|---:|---:|"])
        for key, row in pipeline:
            counts = row.get("calibrated_frames", {})
            rendered = row["overall"]["overlay_presents_ok"]
            choices = ", ".join(f"{p} ({n})" for p,n in counts.items()) or "Uniform"
            rails = row["correction_energy"]["window_power"]
            watts = [fmt(rails.get(name, {}).get("mean_w")) for name in ("NPU", "SOC")]
            lines.append(f"| {key} | {sum(counts.values())} / {rendered} | {choices} | {watts[0]} | {watts[1]} |")
    timing = [(key, row["async_handoff"]) for key, row in pipeline
              if "dispatch_ms_p50" in (row.get("async_handoff") or {})]
    if timing:
        lines.extend(["", "## Low-rate capture timing", "",
                      "Dispatch runs from host processing start to Present return for a newly captured frame. "
                      "Compare it with correction age to detect delayed presentation. "
                      "Game FPS and dispatch measure different work. Neither measures input lag.", "",
                      "| Run | Gap presents / checks | Dispatch p50 ms | Dispatch p95 ms | Fresh age p95 ms |",
                      "|---|---:|---:|---:|---:|"])
        for key, stats in timing:
            fresh = summary["arms"][key]["overall"]["fresh_age_p95_ms"]
            lines.append(f"| {key} | {stats.get('gap_presents',0)} / {stats.get('gap_checks',0)} | "
                         f"{stats['dispatch_ms_p50']:.2f} | {stats['dispatch_ms_p95']:.2f} | {fresh:.2f} |")
    motion = [(key, row["async_handoff"]) for key, row in summary["arms"].items()
              if (row.get("async_handoff") or {}).get("local_motion_frames")]
    if motion:
        lines.extend(["", "## Local motion", "",
                      "Time includes matching and the proxy warp. Applied counts frames with a local match.", "",
                      "| Run | Applied | Checked | Median ms | p95 ms |", "|---|---:|---:|---:|---:|"])
        for key, stats in motion:
            lines.append(f"| {key} | {stats['local_motion_applied']} | {stats['local_motion_frames']} | "
                         f"{stats['local_motion_ms_median']:.3f} | {stats['local_motion_ms_p95']:.3f} |")
    pairs = [(key,row) for key,row in summary["arms"].items()
             if "pair_policy" in row.get("config",{}) and "pair_waits" in (row.get("async_handoff") or {})]
    if pairs:
        lines.extend(["", "## Async input scheduling", "",
                      "Pickup measures time from frame processing start to inference pickup. "
                      "Waits happen on the worker. Hits count newer inputs received during those waits.", "",
                      "| Run | Policy | Pickup p95 ms | Fresh age p95 ms | Suppressed age p95 ms | Hits | Waits | Total wait ms |",
                      "|---|---|---:|---:|---:|---:|---:|---:|"])
        for key,row in pairs:
            stats = row["async_handoff"]
            ov = row["overall"]
            lines.append(f"| {key} | {row['config']['pair_policy']} | {stats['pickup_ms_p95']:.2f} | "
                         f"{ov['fresh_age_p95_ms']:.2f} | {ov['suppressed_age_p95_ms']:.2f} | "
                         f"{stats['pair_hits']} | {stats['pair_waits']} | {stats['pair_wait_ms']:.2f} |")
    waits = [(key, row["async_handoff"]) for key, row in summary["arms"].items()
             if (row.get("async_handoff") or {}).get("late_checks")]
    if waits:
        lines.extend(["", "## Late asynchronous corrections", "",
                      "A hit means a newer edit arrived during the short wait. The scene check can still reject it.", "",
                      "| Run | Hits | Checks | Total waited ms |", "|---|---:|---:|---:|"])
        for key, stats in waits:
            lines.append(f"| {key} | {stats['late_hits']} | {stats['late_checks']} | "
                         f"{stats['late_wait_ms']:.2f} |")
    if summary.get("vs_bypass"):
        lines.extend(["", "## Change from bypass in the same round", "",
                      "Positive watts mean more draw. Keep the same route and frame cap. "
                      "Battery covers the whole laptop. Never add overlapping rails.", "",
                      "| Run | Game FPS | Game p95 ms | NPU W | SoC W | System W | Battery W |",
                      "|---|---:|---:|---:|---:|---:|---:|"])
        for key, pair in summary["vs_bypass"].items():
            row = [key, fmt(pair.get("game_fps_delta")), fmt(pair.get("game_p95_delta_ms"))]
            row.extend(fmt(pair["rail_delta"].get(k, {}).get("watts")) for k in POWER_RAILS)
            lines.append("| " + " | ".join(row) + " |")
    if summary.get("paired_work"):
        lines.extend(["", "## Candidate minus control", "",
                      "Median of matched differences. Lower time and higher fresh/s are favorable.", "",
                      "| Mode | Metric | Pairs | Change |", "|---|---|---:|---:|"])
        for arm, values in summary["paired_work"].items():
            for metric, value in values.items():
                lines.append(f"| {arm} | {metric} | {value['pairs']} | {value['delta']:+.3f} |")
    ext_rows = [
        (key, data) for key, data in summary["arms"].items()
        if any(r in (data.get("correction_energy") or {}).get("window_power", {}) for r in EXTENDED_POWER_RAILS)
    ]
    if ext_rows:
        lines.extend(["", "## Extended SoC sub-rails (non-additive reference only)", "",
                      "Mean watts from Windows PDH. Overlapping sub-rails must NEVER be summed with SOC.", "",
                      "| Run | GPU W | Memory W | Infra W | CPU0 W | CPU1 W | CPU2 W |",
                      "|---|---:|---:|---:|---:|---:|---:|"])
        for key, data in ext_rows:
            wp = data["correction_energy"]["window_power"]
            vals = [fmt((wp.get(r) or {}).get("mean_w")) for r in EXTENDED_POWER_RAILS]
            lines.append("| " + " | ".join([key, *vals]) + " |")
    return "\n".join(lines + [""] + sorted(notes)) + "\n"


def main() -> int:
    ap = argparse.ArgumentParser(description="HexEn sustained Present1(1) pacing & thermal benchmark.")
    ap.add_argument("--qnn-session", action="store_true", help="Run matched QNN comparisons with native telemetry")
    ap.add_argument("--synthetic-scroll", action="store_true",
                    help="Measure a generated 2880x1800 DX11 window without a game (source build)")
    ap.add_argument("--title", type=str, default=None, help='Live game window title substring (e.g. "Returnal")')
    ap.add_argument("--replay-returnal", action="store_true", help="Run controlled 2880x1800 D3D11 Returnal clip replay")
    ap.add_argument("--headless-replay", action="store_true", help="Use direct 60 Hz async producer/consumer replay + concurrent D3D11 load (auto-selected off interactive Default desktop)")
    ap.add_argument("--minutes", type=float, default=None, help="Duration per arm in minutes (e.g. 20)")
    ap.add_argument("--seconds", type=int, help="Duration per arm in seconds (overridden by --minutes)")
    ap.add_argument("--arm", choices=list(ARMS.keys()), default=None, help="Single arm to run")
    ap.add_argument("--arms", nargs="+", choices=list(ARMS.keys()), default=None, help="Sequence of arms to run")
    ap.add_argument("--preset", type=str)
    ap.add_argument("--boost", type=float, default=1.75)
    ap.add_argument("--threads", type=int)
    ap.add_argument("--config", type=Path, default=None)
    ap.add_argument("--compare-config", type=Path, help="Alternate a second QNN bundle on the same local replay")
    ap.add_argument("--native-power", action="store_true", help="Sample NPU and SoC via PDH/HWiNFO in place of CIM system telemetry")
    ap.add_argument("--sdk-htp", action="store_true", help="Use the selected SDK V81 runtime for the overlay child")
    ap.add_argument("--frames-list", type=Path, help="Headless local 2880x1800 BGRA list without a concurrent player")
    ap.add_argument("--rounds", type=int, help="Repeat arms in alternating order")
    ap.add_argument("--out-dir", type=Path)
    args = ap.parse_args()
    game = None
    if args.synthetic_scroll and not args.qnn_session:
        ap.error("--synthetic-scroll requires --qnn-session")
    if args.qnn_session:
        if (sum(map(bool, (args.title, args.frames_list, args.synthetic_scroll))) != 1
                or args.replay_returnal or args.headless_replay):
            ap.error("Specify one of --title, --frames-list or --synthetic-scroll")
        if args.synthetic_scroll:
            if not is_on_input_desktop():
                ap.error("Synthetic window capture needs an active desktop")
            args.seconds = 10 if args.seconds is None else args.seconds
            args.preset = args.preset or "2x_384_512"
            if not args.arm and not args.arms:
                args.arms = ["pipeline_adaptive", "pipeline_eco"]
        if args.title:
            if not is_on_input_desktop():
                ap.error("Live measurement requires an interactive terminal on your gaming desktop")
            try:
                game = select_game(args.title, enumerate_windows())
            except ValueError as exc:
                ap.error(str(exc))
        args.sdk_htp = args.native_power = True
        if not args.arm and not args.arms:
            args.arms = (["bypass"] if game else []) + ["sync", "sync_deadline_60", "sync_reproject_60"]
        args.out_dir = args.out_dir or ROOT / "results/qnn_sessions" / datetime.now().strftime("%Y%m%d-%H%M%S-%f")
    args.out_dir = args.out_dir or DEFAULT_OUT_DIR
    if args.preset is None:
        args.preset = "1x_384" if args.qnn_session else "2x_320_384"
    if args.threads is None:
        args.threads = 8 if args.qnn_session else 4
    if args.rounds is None:
        args.rounds = 2 if args.qnn_session else 1
    if args.seconds is None:
        args.seconds = 30 if args.qnn_session else 90

    seconds = int(round(args.minutes * 60.0)) if args.minutes is not None else int(args.seconds)
    arms = [args.arm] if args.arm else (args.arms if args.arms else ["bypass", "async_uncapped", "async_45hz", "bypass_relax_power"])
    if args.synthetic_scroll and (seconds > 15 or any(not a.startswith("pipeline_") for a in arms)):
        ap.error("Use pipeline arms of up to 15 s with the 30 s DX11 fixture")
    if not game and not args.synthetic_scroll and any(a.startswith("pipeline_") for a in arms):
        ap.error("Pipeline comparisons require --qnn-session and --title or --synthetic-scroll")
    if game and seconds > 3600:
        ap.error("Live QNN session limit is 60 minutes per arm")
    if args.rounds < 1 or seconds < 1 or len(set(arms)) != len(arms):
        ap.error("Use positive rounds and duration with distinct arms")
    if args.frames_list and (args.replay_returnal or args.title):
        ap.error("Use --frames-list separately from live capture and --replay-returnal")
    bundle = args.config.resolve() if args.config else resolve_default_bundle("unified")
    variants = {"control": bundle}
    if args.compare_config:
        if not (args.qnn_session and args.frames_list and args.rounds % 2 == 0):
            ap.error("--compare-config requires --qnn-session, --frames-list and an even number of rounds")
        candidate = args.compare_config.resolve()
        if candidate == bundle:
            ap.error("Control and candidate are the same directory")
        variants["candidate"] = candidate
        manifests = [json.loads((d / "unified_manifest.json").read_bytes()) for d in variants.values()]
        if (manifests[0]["preset"] != manifests[1]["preset"] or
                any(args.preset not in {p["id"] for p in m["presets"]} for m in manifests)):
            ap.error("Use matching families and an available preset")
    out_dir = args.out_dir.resolve()
    if args.qnn_session and (out_dir / "sustained_pacing_summary.json").exists():
        ap.error("Use an empty --out-dir or omit it for a timestamped run")
    out_dir.mkdir(parents=True, exist_ok=True)
    fixture = out_dir / "scroll.exe"
    if args.synthetic_scroll:
        source = ROOT / "tests/dx11_capture.cpp"
        if not source.is_file() or fixture.exists() or fixture.is_symlink():
            ap.error("Synthetic scroll requires the source checkout and a fresh output directory")
        build_overlay()
        subprocess.run([COMPILER, "-std=c++17", "-static", "-municode", "-D_WIN32_WINNT=0x0A00",
                        source, "-o", fixture, "-ld3d11", "-ldxgi", "-luser32"], check=True, timeout=90)

    replay_list = args.frames_list.resolve() if args.frames_list else (
        prepare_replay_frame_list(out_dir) if (args.replay_returnal or args.headless_replay) else None)
    on_input_desk = is_on_input_desktop()
    use_headless = bool(args.frames_list or args.headless_replay) or (bool(args.replay_returnal) and not on_input_desk)
    if args.replay_returnal and not on_input_desk and not args.headless_replay:
        print(
            "[bench] Note: Interactive desktop capture unavailable or restricted — "
            "auto-selecting --headless-replay (real Hexagon V81 + Oryon NEON + concurrent D3D11 2880x1800 GPU replay + EnergyMeter rails). "
            "Run from an interactive Default desktop terminal for live WGC + Present1(1) scanout.",
            flush=True,
        )
    summary: dict[str, object] = {
        "mode": (
            "synthetic_scroll_2880x1800" if args.synthetic_scroll else
            "headless_local_frames" if args.frames_list else "headless_60hz_plus_d3d11_gpu_replay_2880x1800"
            if use_headless
            else ("replay_returnal_2880x1800" if args.replay_returnal else f"live_window:{args.title or 'Monitor0'}")
        ),
        "on_input_desktop": on_input_desk,
        "seconds_per_arm": seconds,
        "preset": args.preset,
        "bundle": bundle.name,
        "threads": args.threads,
        "boost": args.boost,
        "present_sync_interval": None if use_headless else 1,
        "arms": {},
    }
    order = session_order(arms, args.rounds, bool(args.compare_config))
    if args.compare_config:
        from scripts.tune_npu_strips import digest
        summary["contexts"] = {label: {"name": d.name, "sha256": digest(d / "context/context.bin")}
                               for label, d in variants.items()}
    summary["planned_arms"] = len(order)
    sum_path = out_dir / "sustained_pacing_summary.json"
    print(f"[bench] Saving each completed arm to {sum_path}", flush=True)
    for index, (i, arm, variant) in enumerate(order):
        destination = out_dir if args.rounds == 1 else out_dir / f"round_{i+1}"
        if args.compare_config:
            destination = destination / variant
        with scrolling_target(fixture) if args.synthetic_scroll else nullcontext(game) as target:
            data = run_arm(
                arm=arm, seconds=seconds, out_dir=destination, bundle=variants[variant],
                preset=args.preset, boost=args.boost, title=args.title, replay_list=replay_list,
                threads=args.threads, headless_replay=use_headless, sdk_htp=args.sdk_htp,
                native_power=args.native_power, direct_replay=bool(args.frames_list),
                game=target, compare_interval=bool(WINDOW_ARMS.intersection(arms)),
            )
            if args.synthetic_scroll and data["resolution"] != [2880, 1800]:
                raise RuntimeError("Synthetic window size changed")
        key = arm if args.rounds == 1 else f"{i+1}_{arm}"
        if args.compare_config:
            key += "_" + variant
        summary["arms"][key] = {
            "variant": variant,
            "elapsed_s": data["elapsed_s"],
            "arm": arm, "round": i + 1, "resolution": data["resolution"],
            "config": data["config"],
            "renderer": data.get("renderer"),
            "calibrated_frames": data.get("calibrated_frames", {}),
            "live_stages_ms": data.get("live_stages_ms", {}),
            "wgc_interval_policy": data.get("wgc_interval_policy"),
            "correction_energy": data["correction_energy"],
            "overall": data["overall"],
            "opening_window": data["opening_window"],
            "final_window": data["final_window"],
            "counters": data["counters"],
            "power_source": data.get("power_source"),
            "power_audit": data.get("power_audit"),
            "sync_replay": data.get("sync_replay"),
            "process_cpu": data.get("process_cpu"),
            "unified_graph_work": data.get("unified_graph_work"),
            "async_handoff": data.get("async_handoff"),
            "replay_presenter": data.get("replay_presenter"),
            "system_telemetry_summary": {
                k: v for k, v in data.get("system_telemetry", {}).items() if k in ("overall", "opening_window", "final_window")
            },
        }
        summary["vs_bypass"] = compare_to_bypass(summary["arms"])
        if args.compare_config:
            summary["paired_work"] = paired_work(summary["arms"])
        tmp = sum_path.with_suffix(".tmp")
        tmp.write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")
        tmp.replace(sum_path)
        if args.qnn_session:
            (out_dir / "summary.md").write_text(session_table(summary), encoding="utf-8")
        if index + 1 < len(order):
            time.sleep(1.0 if args.frames_list else 5.0)

    print(f"[bench] Wrote summary -> {sum_path}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
