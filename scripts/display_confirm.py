"""PresentMon Display-Confirmed Presentation Accounting & Benchmark Validity Gates.

Distinguishes API-level presentation submissions (vkQueuePresentKHR / IDXGISwapChain::Present1)
from actual hardware-confirmed displays observed via PresentMon Shared Service ETW events.

Never counts an unconfirmed submission as a confirmed display, and explicitly marks runs
INCONCLUSIVE when PresentMon coverage, power telemetry, focus/occlusion, or active renderer
invariants are violated.
"""
from __future__ import annotations

import csv
import math
from pathlib import Path
import statistics
import subprocess
import time
from typing import Any

from scripts import qnn_game_trace as qgt


def _pct(values: list[float], q: float) -> float | None:
    if not values:
        return None
    s = sorted(values)
    idx = min(len(s) - 1, max(0, math.ceil(len(s) * q) - 1))
    return round(s[idx], 3)


def _dist(values: list[float]) -> dict[str, float | int | None]:
    if not values:
        return {"n": 0, "p50": None, "p95": None, "p99": None, "max": None, "mean": None}
    return {
        "n": len(values),
        "p50": _pct(values, 0.50),
        "p95": _pct(values, 0.95),
        "p99": _pct(values, 0.99),
        "max": round(max(values), 3),
        "mean": round(sum(values) / len(values), 3),
    }


def presentmon_available() -> bool:
    try:
        qgt.build_client(present_mode=True)
        return True
    except Exception:
        return False


class OverlayDisplayTrace:
    """Attach PresentMon (with present_mode) to a live PID (overlay or game)."""

    def __init__(self, pid: int, csv_path: Path):
        self.pid = int(pid)
        self.csv_path = Path(csv_path)
        self._trace = qgt.GameTrace(self.pid, self.csv_path, present_mode=True)

    def start(self, seconds: int) -> None:
        self.csv_path.parent.mkdir(parents=True, exist_ok=True)
        self._trace.start(seconds)

    def stop(self) -> None:
        self._trace.stop()

    @property
    def error(self) -> str | None:
        return self._trace.reason


def launch_overlay_with_presentmon(
    cmd: list[str],
    *,
    cwd: Path,
    env: dict[str, str],
    stderr_path: Path,
    presentmon_csv: Path,
    seconds: int,
    timeout: int,
) -> tuple[int, str | None]:
    """Launch universal_hexagon_overlay.exe and attach PresentMon to its PID immediately."""
    presentmon_csv.parent.mkdir(parents=True, exist_ok=True)
    stderr_path.parent.mkdir(parents=True, exist_ok=True)
    with stderr_path.open("wb") as errf:
        proc = subprocess.Popen(cmd, cwd=cwd, env=env, stdout=subprocess.DEVNULL, stderr=errf)
        pm = OverlayDisplayTrace(proc.pid, presentmon_csv)
        pm.start(seconds + 20)
        try:
            rc = proc.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
            pm.stop()
            raise
        pm.stop()
    return rc, pm.error


def parse_presentmon_csv(
    csv_path: Path,
    *,
    pid: int | None = None,
    qpc_window: tuple[int, int] | None = None,
    qpc_frequency: int | None = None,
    expected_duration_s: float | None = None,
    expected_real_presents: int | None = None,
    submitted_fills: int = 0,
    refresh_period_ms: float = 8.3333,
    source_period_ms: float | None = None,
) -> dict[str, Any]:
    """Parse PresentMon CSV into confirmed display, superseded/dropped, unresolved,
    and Framewarp midpoint placement metrics.
    """
    if not csv_path.is_file():
        return {"status": "unavailable", "reason": f"Missing PresentMon CSV: {csv_path}"}

    rows_by_chain: dict[int, list[dict[str, Any]]] = {}
    freq = int(qpc_frequency) if qpc_frequency else 0
    lo = int(qpc_window[0]) if qpc_window else 0
    hi = int(qpc_window[1]) if qpc_window else 0

    with csv_path.open(encoding="utf-8-sig", newline="") as fh:
        reader = csv.DictReader(fh)
        for raw in reader:
            try:
                rpid = int(raw["pid"])
                rfreq = int(raw["qpc_frequency"])
                tick = int(raw["present_start_qpc"])
                chain = int(raw["swap_chain_index"])
                dropped = int(raw["dropped"])
            except (KeyError, ValueError, TypeError):
                continue
            if pid is not None and rpid != pid:
                continue
            if freq <= 0:
                freq = rfreq
            elif rfreq != freq:
                continue
            if qpc_window is not None and not (lo <= tick <= hi):
                continue
            until_disp: float | None = None
            raw_ud = (raw.get("until_displayed_ms") or "").strip()
            if dropped == 0 and raw_ud:
                try:
                    val = float(raw_ud)
                    if math.isfinite(val) and val >= 0.0:
                        until_disp = val
                except ValueError:
                    until_disp = None
            pmode = -1
            raw_pm = (raw.get("present_mode") or "").strip()
            if raw_pm:
                try:
                    pmode = int(raw_pm)
                except ValueError:
                    pmode = -1
            render_pres: float | None = None
            raw_rp = (raw.get("render_present_ms") or "").strip()
            if raw_rp:
                try:
                    v = float(raw_rp)
                    if math.isfinite(v) and v >= 0.0:
                        render_pres = v
                except ValueError:
                    pass
            rows_by_chain.setdefault(chain, []).append({
                "tick": tick,
                "dropped": dropped,
                "until_displayed_ms": until_disp,
                "present_mode": pmode,
                "render_present_ms": render_pres,
            })

    if not rows_by_chain or freq <= 0:
        return {"status": "unavailable", "reason": "No PresentMon records matched QPC window"}

    # Select the active overlay/game swapchain (most records in window).
    active_chain = max(rows_by_chain, key=lambda c: len(rows_by_chain[c]))
    events = sorted(rows_by_chain[active_chain], key=lambda r: r["tick"])
    if len(events) < 3:
        return {"status": "unavailable", "reason": f"Insufficient PresentMon events ({len(events)})"}

    submitted = len(events)
    confirmed_times_s: list[float] = []
    present_to_display_ms: list[float] = []
    render_present_ms: list[float] = []
    superseded_dropped = 0
    unresolved = 0
    mode_counts: dict[str, int] = {}

    origin_tick = lo if qpc_window else events[0]["tick"]
    for ev in events:
        if ev["present_mode"] >= 0:
            k = str(ev["present_mode"])
            mode_counts[k] = mode_counts.get(k, 0) + 1
        if ev["render_present_ms"] is not None:
            render_present_ms.append(ev["render_present_ms"])
        if ev["dropped"] == 1:
            superseded_dropped += 1
        elif ev["until_displayed_ms"] is not None:
            present_to_display_ms.append(ev["until_displayed_ms"])
            disp_s = (ev["tick"] - origin_tick) / freq + ev["until_displayed_ms"] * 0.001
            confirmed_times_s.append(disp_s)
        else:
            unresolved += 1

    confirmed_times_s.sort()
    display_gaps_ms = [
        (confirmed_times_s[i] - confirmed_times_s[i - 1]) * 1000.0
        for i in range(1, len(confirmed_times_s))
        if confirmed_times_s[i] > confirmed_times_s[i - 1]
    ]

    span_s = (events[-1]["tick"] - events[0]["tick"]) / freq
    coverage_ratio = (span_s / expected_duration_s) if (expected_duration_s and expected_duration_s > 0) else 1.0

    confirmed_displayed = len(confirmed_times_s)
    displayed_fps: float | None = None
    if confirmed_displayed >= 3:
        disp_span = confirmed_times_s[-1] - confirmed_times_s[0]
        if disp_span > 0.1 and (not expected_duration_s or disp_span >= 0.70 * expected_duration_s):
            displayed_fps = round((confirmed_displayed - 1) / disp_span, 2)

    submitted_fps = round((submitted - 1) / span_s, 2) if span_s > 0.1 else None
    unresolved_frac = unresolved / max(1, submitted)
    dropped_frac = superseded_dropped / max(1, submitted)

    # Late frames: display gap exceeding 1.5x expected cadence (or > 42 ms for 30 FPS / > 21 ms for 60 FPS).
    cadence_ref_ms = source_period_ms or (statistics.median(display_gaps_ms) if display_gaps_ms else 33.333)
    late_threshold_ms = max(refresh_period_ms * 1.6, cadence_ref_ms * 1.45)
    late_frames = sum(1 for g in display_gaps_ms if g > late_threshold_ms)

    # Framewarp midpoint placement & fill confirmation accounting (when fills were submitted):
    # At 30->60 Hz on 120 Hz (source ~33.33 ms = 4 refreshes), a well-placed fill splits
    # a 33.33 ms interval into two ~16.67 ms sub-intervals (a, b) with midpoint_error = |a - b| / 2.
    confirmed_fills_est = 0
    superseded_fills_est = 0
    displaced_real_est = 0
    midpoint_errors_ms: list[float] = []
    even_pairs = 0
    skewed_pairs = 0

    if submitted_fills > 0:
        if expected_real_presents is not None and expected_real_presents > 0:
            confirmed_fills_est = max(0, confirmed_displayed - expected_real_presents)
            superseded_fills_est = max(0, submitted_fills - confirmed_fills_est)
            # If total confirmed displays is LESS than expected real presents, fills displaced real frames!
            displaced_real_est = max(0, expected_real_presents - confirmed_displayed)
        src_ms = source_period_ms if (source_period_ms and source_period_ms > 0) else 33.3333
        half_ms = 0.5 * src_ms
        # Scan consecutive displayed interval pairs (a, b) whose sum matches ~1 source interval
        # (a real -> fill -> next real triple).
        i = 0
        while i + 1 < len(display_gaps_ms):
            a, b = display_gaps_ms[i], display_gaps_ms[i + 1]
            total = a + b
            if (0.80 * src_ms <= total <= 1.25 * src_ms) and a < 0.85 * src_ms and b < 0.85 * src_ms:
                err = abs(a - b) * 0.5
                midpoint_errors_ms.append(err)
                if err <= 0.60 * refresh_period_ms:
                    even_pairs += 1
                else:
                    skewed_pairs += 1
                i += 2
            else:
                i += 1
        # If expected_real_presents wasn't given, use observed split pairs as lower bound on confirmed fills.
        if expected_real_presents is None:
            confirmed_fills_est = len(midpoint_errors_ms)
            superseded_fills_est = max(0, submitted_fills - confirmed_fills_est)

    return {
        "status": "measured",
        "swap_chain_count": len(rows_by_chain),
        "active_swap_chain": active_chain,
        "covered_s": round(span_s, 3),
        "coverage_ratio": round(coverage_ratio, 3),
        "submitted_presents": submitted,
        "confirmed_displayed": confirmed_displayed,
        "superseded_dropped": superseded_dropped,
        "unresolved": unresolved,
        "dropped_pct": round(100.0 * dropped_frac, 2),
        "unresolved_pct": round(100.0 * unresolved_frac, 2),
        "submitted_fps": submitted_fps,
        "displayed_fps": displayed_fps,
        "late_frames": late_frames,
        "present_modes": mode_counts,
        "display_gap_ms": _dist(display_gaps_ms),
        "present_to_display_ms": _dist(present_to_display_ms),
        "render_present_ms": _dist(render_present_ms),
        "framewarp_confirmed": {
            "submitted_fills": int(submitted_fills),
            "confirmed_fills_est": int(confirmed_fills_est),
            "superseded_fills_est": int(superseded_fills_est),
            "confirm_rate_pct": round(100.0 * confirmed_fills_est / max(1, submitted_fills), 1)
            if submitted_fills > 0 else None,
            "displaced_real_est": int(displaced_real_est),
            "even_pairs": int(even_pairs),
            "skewed_pairs": int(skewed_pairs),
            "midpoint_error_ms": _dist(midpoint_errors_ms),
        },
    }


def evaluate_run_validity(
    *,
    expected_presentation: str,
    dx12_frames: int,
    vk_frames: int,
    cpu_frames: int,
    dx12_failed: bool,
    vk_failed: bool,
    vk_faults: int,
    occluded: int,
    expect_foveated: bool = False,
    foveation_enabled: bool = False,
    preset: str = "",
    foveated_preset: str = "",
    expect_fills: bool = False,
    fills_presented: int = 0,
    require_power: bool = False,
    soc_w: float | None = None,
    require_presentmon: bool = False,
    pm_summary: dict[str, Any] | None = None,
) -> dict[str, Any]:
    """Evaluate strict promotion-gate validity.

    Returns {"status": "VALID" | "INCONCLUSIVE" | "FAILED", "failures": [...], "inconclusive": [...]}.
    """
    failures: list[str] = []
    inconclusive: list[str] = []

    if expected_presentation == "dx12":
        if dx12_failed or dx12_frames <= 0 or cpu_frames > 0:
            failures.append(f"DX12_FALLBACK(dx12={dx12_frames},cpu={cpu_frames},failed={dx12_failed})")
    elif expected_presentation == "vulkan":
        if vk_failed or vk_faults > 0 or vk_frames <= 0 or cpu_frames > 0:
            failures.append(f"VK_FALLBACK(vk={vk_frames},cpu={cpu_frames},failed={vk_failed},faults={vk_faults})")

    if expect_foveated:
        if not foveation_enabled or not foveated_preset or foveated_preset == preset:
            failures.append(f"FOVEATION_INACTIVE(en={foveation_enabled},work={foveated_preset})")

    if occluded > 0:
        inconclusive.append(f"OCCLUDED_CONTAMINATION(occluded={occluded})")

    if require_power and (soc_w is None or not math.isfinite(soc_w) or soc_w <= 0.0):
        inconclusive.append("MISSING_POWER_TELEMETRY")

    if expect_fills and fills_presented <= 0:
        inconclusive.append("FEATURE_NEVER_ACTIVATED(fills_presented=0)")

    if require_presentmon:
        if not pm_summary or pm_summary.get("status") != "measured":
            reason = (pm_summary or {}).get("reason", "no_data")
            inconclusive.append(f"PRESENTMON_UNAVAILABLE({reason})")
        else:
            if float(pm_summary.get("coverage_ratio") or 0.0) < 0.80:
                inconclusive.append(f"PRESENTMON_LOW_COVERAGE({pm_summary.get('coverage_ratio')})")
            if float(pm_summary.get("unresolved_pct") or 0.0) > 5.0:
                inconclusive.append(f"PRESENTMON_UNRESOLVED({pm_summary.get('unresolved_pct')}%)")
            if int(pm_summary.get("confirmed_displayed") or 0) < 10:
                inconclusive.append(f"PRESENTMON_FEW_DISPLAYS({pm_summary.get('confirmed_displayed')})")

    status = "FAILED" if failures else ("INCONCLUSIVE" if inconclusive else "VALID")
    return {
        "status": status,
        "failures": failures,
        "inconclusive": inconclusive,
    }


def enrich_energy_and_display_age(
    row: dict[str, Any],
    pm_summary: dict[str, Any] | None,
) -> dict[str, Any]:
    """Attach display-confirmed age and joules per confirmed display / fresh correction."""
    out: dict[str, Any] = {}
    soc_w = row.get("soc_w")
    fresh_s = float(row.get("fresh_s") or 0.0)
    if soc_w is not None and fresh_s > 0.0:
        out["joules_per_fresh"] = round(float(soc_w) / fresh_s, 3)

    if pm_summary and pm_summary.get("status") == "measured":
        disp_fps = pm_summary.get("displayed_fps")
        if disp_fps is not None and float(disp_fps) > 0.0:
            out["confirmed_displayed_fps"] = float(disp_fps)
            if soc_w is not None:
                out["joules_per_confirmed_display"] = round(float(soc_w) / float(disp_fps), 3)
        ptd = pm_summary.get("present_to_display_ms") or {}
        if ptd.get("p50") is not None and row.get("age_p50_ms") is not None:
            out["confirmed_age_p50_ms"] = round(float(row["age_p50_ms"]) + float(ptd["p50"]), 2)
        if ptd.get("p95") is not None and row.get("age_p95_ms") is not None:
            out["confirmed_age_p95_ms"] = round(float(row["age_p95_ms"]) + float(ptd["p95"]), 2)
    return out
