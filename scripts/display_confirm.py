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
        return {"n": 0, "p50": None, "p95": None, "p99": None, "max": None, "mean": None, "over10_pct": None}
    return {
        "n": len(values),
        "p50": _pct(values, 0.50),
        "p95": _pct(values, 0.95),
        "p99": _pct(values, 0.99),
        "max": round(max(values), 3),
        "mean": round(sum(values) / len(values), 3),
        "over10_pct": round(100.0 * sum(1 for v in values if v > 10.0) / len(values), 2),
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
    present_join_rows: list[list[Any]] | None = None,
    stage_split_rows: list[list[Any]] | None = None,
    join_tolerance_ms: float = 5.0,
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
    gap_med_ms = statistics.median(display_gaps_ms) if display_gaps_ms else 0.0
    cadence_ref_ms = source_period_ms or (gap_med_ms if gap_med_ms > 0.0 else 33.333)
    late_threshold_ms = max(refresh_period_ms * 1.6, cadence_ref_ms * 1.45)
    late_frames = sum(1 for g in display_gaps_ms if g > late_threshold_ms)
    long_gap_15x_count = sum(1 for g in display_gaps_ms if gap_med_ms > 0.0 and g > 1.5 * gap_med_ms)
    display_gap_long_share_pct = (
        round(100.0 * long_gap_15x_count / len(display_gaps_ms), 2) if display_gaps_ms else None
    )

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

    # Per-frame QPC join between session present records [present_qpc, age_at_present_start_ms, is_fill, suppressed]
    # and PresentMon events (present_start_qpc + until_displayed_ms).
    # Computes exact per-frame capture-to-display latency WITHOUT summing unrelated percentiles,
    # and splits real-frame display latency from optional Framewarp fill presents.
    joined_display_age_ms: list[float] = []
    real_display_age_ms: list[float] = []
    real_ptd_ms: list[float] = []
    real_confirmed_times_s: list[float] = []
    fill_ptd_ms: list[float] = []
    join_matched = 0
    join_unmatched = 0
    join_total = 0
    real_dropped_joined = 0
    fill_confirmed_joined = 0
    fill_dropped_joined = 0

    if present_join_rows:
        parsed_join: list[tuple[int, float, int, int]] = []
        for row_item in present_join_rows:
            if not isinstance(row_item, (list, tuple)) or len(row_item) < 4:
                continue
            try:
                pq = int(row_item[0])
                age0 = float(row_item[1])
                is_f = int(row_item[2])
                supp = int(row_item[3])
            except (TypeError, ValueError):
                continue
            if pq <= 0 or not math.isfinite(age0) or age0 < 0.0:
                continue
            if qpc_window is not None and not (lo <= pq <= hi):
                continue
            parsed_join.append((pq, age0, is_f, supp))
        parsed_join.sort(key=lambda x: x[0])
        join_total = len(parsed_join)
        tol_ticks = int(round((join_tolerance_ms * 0.001) * freq))
        ev_idx = 0
        n_ev = len(events)
        for pq, age0, is_f, supp in parsed_join:
            # Advance ev_idx past events strictly before pq - tol_ticks
            while ev_idx < n_ev and events[ev_idx]["tick"] < pq - tol_ticks:
                ev_idx += 1
            best_i = -1
            best_dt = tol_ticks + 1
            k = ev_idx
            while k < n_ev and events[k]["tick"] <= pq + tol_ticks:
                dt = abs(events[k]["tick"] - pq)
                if dt < best_dt:
                    best_dt = dt
                    best_i = k
                k += 1
            if best_i < 0:
                join_unmatched += 1
                continue
            ev = events[best_i]
            ev_idx = best_i + 1  # consume monotonically (1:1 per present)
            join_matched += 1
            if ev["dropped"] == 1:
                if is_f:
                    fill_dropped_joined += 1
                else:
                    real_dropped_joined += 1
                continue
            ud = ev["until_displayed_ms"]
            if ud is None:
                continue
            disp_age = age0 + ud
            if not supp:
                joined_display_age_ms.append(disp_age)
            if is_f:
                fill_confirmed_joined += 1
                fill_ptd_ms.append(ud)
            else:
                real_ptd_ms.append(ud)
                disp_s = (ev["tick"] - origin_tick) / freq + ud * 0.001
                real_confirmed_times_s.append(disp_s)
                if not supp:
                    real_display_age_ms.append(disp_age)

    real_confirmed_times_s.sort()
    real_display_gaps_ms = [
        (real_confirmed_times_s[i] - real_confirmed_times_s[i - 1]) * 1000.0
        for i in range(1, len(real_confirmed_times_s))
        if real_confirmed_times_s[i] > real_confirmed_times_s[i - 1]
    ]
    join_match_rate = round(100.0 * join_matched / max(1, join_total), 2) if join_total > 0 else 0.0
    joined_age_dist = _dist(joined_display_age_ms)
    joined_age_dist["matched_n"] = join_matched
    joined_age_dist["unmatched_n"] = join_unmatched
    joined_age_dist["total_session_presents"] = join_total
    joined_age_dist["match_rate_pct"] = join_match_rate

    # r40 Step 4a + r42 Step 1a/1c/1d + r43 Step 1a: Per-frame QPC join of
    # [present_qpc, cap_to_submit, submit_to_gpu_start, gpu_start_to_end, submit_to_present,
    #  opt: submit_to_host_complete, acquire_wait_gpu, recon_after_acq, draw_end_to_host_complete,
    #  opt: source_to_pickup_ms (signed t_frame0 - captured_source_ms, null if unavailable)]
    # against PresentMon render_present_ms (GPU complete) and until_displayed_ms (on screen).
    stage_split_summary: dict[str, Any] | None = None
    if stage_split_rows:
        parsed_sp: list[tuple[int, float, float, float, float, float | None, float | None, float | None, float | None]] = []
        for sp_item in stage_split_rows:
            if not isinstance(sp_item, (list, tuple)) or len(sp_item) < 5:
                continue
            try:
                pq = int(sp_item[0])
                c2s = float(sp_item[1])
                s2g = float(sp_item[2])
                g2e = float(sp_item[3])
                s2p = float(sp_item[4])
                s2hc = float(sp_item[5]) if len(sp_item) >= 6 and sp_item[5] is not None else -1.0
                acqw = float(sp_item[6]) if len(sp_item) >= 7 and sp_item[6] is not None else -1.0
                raca = float(sp_item[7]) if len(sp_item) >= 8 and sp_item[7] is not None else -1.0
                s2pick_raw = float(sp_item[9]) if len(sp_item) >= 10 and sp_item[9] is not None else None
            except (TypeError, ValueError):
                continue
            if pq <= 0 or not all(math.isfinite(x) for x in (c2s, s2g, g2e, s2p)):
                continue
            if qpc_window is not None and not (lo <= pq <= hi):
                continue
            s2pick = (
                s2pick_raw
                if (s2pick_raw is not None and math.isfinite(s2pick_raw) and -500.0 <= s2pick_raw <= 5000.0)
                else None
            )
            parsed_sp.append((
                pq, c2s, s2g, g2e, s2p,
                s2hc if (math.isfinite(s2hc) and s2hc >= 0.0) else None,
                acqw if (math.isfinite(acqw) and acqw >= 0.0) else None,
                raca if (math.isfinite(raca) and raca >= 0.0) else None,
                s2pick,
            ))
        parsed_sp.sort(key=lambda x: x[0])
        sp_s2pick: list[float] = []
        sp_s2o: list[float] = []
        sp_c2s: list[float] = []
        sp_s2g: list[float] = []
        sp_g2e: list[float] = []
        sp_e2o: list[float] = []
        sp_c2o: list[float] = []
        sp_p2o: list[float] = []
        sp_e2hc: list[float] = []
        sp_hc2pm: list[float] = []
        sp_e2pm: list[float] = []
        sp_pm2o: list[float] = []
        sp_acqw: list[float] = []
        sp_raca: list[float] = []
        sp_matched = 0
        tol_ticks = int(round((join_tolerance_ms * 0.001) * freq))
        ev_idx = 0
        n_ev = len(events)
        for pq, c2s, s2g, g2e, s2p, s2hc, acqw, raca, s2pick in parsed_sp:
            while ev_idx < n_ev and events[ev_idx]["tick"] < pq - tol_ticks:
                ev_idx += 1
            best_i = -1
            best_dt = tol_ticks + 1
            k = ev_idx
            while k < n_ev and events[k]["tick"] <= pq + tol_ticks:
                dt = abs(events[k]["tick"] - pq)
                if dt < best_dt:
                    best_dt = dt
                    best_i = k
                k += 1
            if best_i < 0:
                continue
            ev = events[best_i]
            ev_idx = best_i + 1
            if ev["dropped"] == 1 or ev["until_displayed_ms"] is None:
                continue
            ud = ev["until_displayed_ms"]
            skew_ms = ((ev["tick"] - pq) / freq) * 1000.0
            sub_to_on_screen = s2p + skew_ms + ud
            gpu_end_rel = s2g + g2e
            gpu_end_to_on_screen = sub_to_on_screen - gpu_end_rel
            cap_to_on_screen = c2s + sub_to_on_screen
            sp_c2s.append(c2s)
            sp_s2g.append(s2g)
            sp_g2e.append(g2e)
            sp_e2o.append(gpu_end_to_on_screen)
            sp_c2o.append(cap_to_on_screen)
            sp_p2o.append(ud)
            if s2pick is not None:
                sp_s2pick.append(s2pick)
                src_to_on_screen = s2pick + cap_to_on_screen
                if src_to_on_screen >= 0.0:
                    sp_s2o.append(src_to_on_screen)
            if s2hc is not None:
                sp_e2hc.append(s2hc - gpu_end_rel)
            rp = ev.get("render_present_ms")
            if rp is not None:
                sub_to_pm_gpu = s2p + skew_ms + rp
                sp_e2pm.append(sub_to_pm_gpu - gpu_end_rel)
                sp_pm2o.append(ud - rp)
                if s2hc is not None:
                    sp_hc2pm.append(sub_to_pm_gpu - s2hc)
            if acqw is not None:
                sp_acqw.append(acqw)
            if raca is not None:
                sp_raca.append(raca)
            sp_matched += 1
        stage_split_summary = {
            "total_rows": len(parsed_sp),
            "matched_n": sp_matched,
            "match_rate_pct": round(100.0 * sp_matched / max(1, len(parsed_sp)), 2) if parsed_sp else 0.0,
            "source_to_pickup_ms": _dist(sp_s2pick),
            "source_to_on_screen_ms": _dist(sp_s2o),
            "capture_to_submit_ms": _dist(sp_c2s),
            "submit_to_gpu_start_ms": _dist(sp_s2g),
            "gpu_start_to_end_ms": _dist(sp_g2e),
            "gpu_end_to_on_screen_ms": _dist(sp_e2o),
            "capture_to_on_screen_ms": _dist(sp_c2o),
            "present_to_on_screen_ms": _dist(sp_p2o),
            "gpu_end_to_host_complete_ms": _dist(sp_e2hc),
            "host_complete_to_pm_gpu_ms": _dist(sp_hc2pm),
            "gpu_end_to_pm_gpu_ms": _dist(sp_e2pm),
            "pm_gpu_to_on_screen_ms": _dist(sp_pm2o),
            "acquire_wait_gpu_ms": _dist(sp_acqw),
            "recon_after_acq_ms": _dist(sp_raca),
        }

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
        "display_gap_long_share_pct": display_gap_long_share_pct,
        "present_to_display_ms": _dist(present_to_display_ms),
        "render_present_ms": _dist(render_present_ms),
        "joined_display_age_ms": joined_age_dist,
        "real_display_age_ms": _dist(real_display_age_ms),
        "real_present_to_display_ms": _dist(real_ptd_ms),
        "real_display_gap_ms": _dist(real_display_gaps_ms),
        "fill_present_to_display_ms": _dist(fill_ptd_ms),
        "real_dropped_joined": int(real_dropped_joined),
        "fill_confirmed_joined": int(fill_confirmed_joined),
        "fill_dropped_joined": int(fill_dropped_joined),
        "stage_split": stage_split_summary,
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
    foveation_single: str = "",
    expect_fills: bool = False,
    fills_presented: int = 0,
    expect_dx12_input: str = "",
    vk_dx12_submits: int = 0,
    expect_dx12_auto_on: bool = False,
    vk_dx12_auto_on: int = 0,
    expect_dx12_auto_off: bool = False,
    vk_dx12_auto_off: int = 0,
    expect_sync_overlap: bool = False,
    sync_overlapped_frames: int = 0,
    expect_vk_present_mode: str = "",
    actual_vk_present_mode: str = "",
    missing_keys: list[str] | None = None,
    require_power: bool = False,
    soc_w: float | None = None,
    require_presentmon: bool = False,
    pm_summary: dict[str, Any] | None = None,
) -> dict[str, Any]:
    """Evaluate strict promotion-gate validity.

    Returns {"status": "VALID" | "INCONCLUSIVE" | "FAILED", "failures": [...], "inconclusive": [...]}.
    An arm is marked VALID only when every required session key exists AND every expected feature
    actually executed on the intended backend and present mode.
    """
    failures: list[str] = []
    inconclusive: list[str] = []

    if missing_keys:
        failures.append(f"MISSING_SESSION_KEYS({','.join(missing_keys)})")

    if expected_presentation == "dx12":
        if dx12_failed or dx12_frames <= 0 or cpu_frames > 0:
            failures.append(f"DX12_FALLBACK(dx12={dx12_frames},cpu={cpu_frames},failed={dx12_failed})")
    elif expected_presentation == "vulkan":
        if vk_failed or vk_faults > 0 or vk_frames <= 0 or cpu_frames > 0:
            failures.append(f"VK_FALLBACK(vk={vk_frames},cpu={cpu_frames},failed={vk_failed},faults={vk_faults})")

    if expect_vk_present_mode:
        if not actual_vk_present_mode or actual_vk_present_mode != expect_vk_present_mode:
            failures.append(
                f"PRESENT_MODE_MISMATCH(expected={expect_vk_present_mode},actual={actual_vk_present_mode or 'missing'})"
            )

    if expect_foveated:
        # Single::Super640 ("800" / "640+") keeps working preset == "1x_640" while warping
        # the protected center to effective 800x450 / 720x450 on the native 640 grid.
        is_super640 = (
            foveation_single in ("800", "640+")
            and bool(foveated_preset)
            and foveated_preset == preset
        )
        if not foveation_enabled or not foveated_preset or (foveated_preset == preset and not is_super640):
            failures.append(f"FOVEATION_INACTIVE(en={foveation_enabled},work={foveated_preset},single={foveation_single})")

    if expect_dx12_input == "on" and vk_dx12_submits <= 0:
        inconclusive.append("FEATURE_NEVER_ACTIVATED(vk_dx12_submits=0)")
    elif expect_dx12_input == "off" and vk_dx12_submits > 0:
        failures.append(f"UNEXPECTED_DX12_INPUT(submits={vk_dx12_submits})")

    if expect_dx12_auto_on:
        if vk_dx12_auto_on <= 0:
            inconclusive.append("FEATURE_NEVER_ACTIVATED(vk_dx12_auto_on=0)")
        if vk_dx12_submits <= 0:
            inconclusive.append("FEATURE_NEVER_ACTIVATED(vk_dx12_submits=0)")
    if expect_dx12_auto_off and vk_dx12_auto_off <= 0:
        inconclusive.append("FEATURE_NEVER_ACTIVATED(vk_dx12_auto_off=0)")

    if expect_sync_overlap and sync_overlapped_frames <= 0:
        inconclusive.append("FEATURE_NEVER_ACTIVATED(sync_overlapped_frames=0)")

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
    """Attach display-confirmed age (strictly via per-frame QPC join; NEVER by adding two separate p95s!)
    and joules per confirmed display / fresh correction.
    """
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
        if pm_summary.get("dropped_pct") is not None:
            out["dropped_pct"] = float(pm_summary["dropped_pct"])

        joined = pm_summary.get("joined_display_age_ms") or {}
        if (
            int(joined.get("n") or 0) >= 10
            and float(joined.get("match_rate_pct") or 0.0) >= 70.0
            and joined.get("p50") is not None
            and joined.get("p95") is not None
        ):
            out["confirmed_age_p50_ms"] = round(float(joined["p50"]), 2)
            out["confirmed_age_p95_ms"] = round(float(joined["p95"]), 2)
            if joined.get("p99") is not None:
                out["confirmed_age_p99_ms"] = round(float(joined["p99"]), 2)
            out["confirmed_age_method"] = "per_frame_qpc_join"
            out["confirmed_age_match_rate_pct"] = float(joined["match_rate_pct"])
        else:
            out["confirmed_age_p50_ms"] = None
            out["confirmed_age_p95_ms"] = None
            out["confirmed_age_method"] = "unavailable"

        real_age = pm_summary.get("real_display_age_ms") or {}
        if int(real_age.get("n") or 0) >= 10 and real_age.get("p95") is not None:
            out["real_confirmed_age_p50_ms"] = round(float(real_age["p50"]), 2)
            out["real_confirmed_age_p95_ms"] = round(float(real_age["p95"]), 2)
        real_ptd = pm_summary.get("real_present_to_display_ms") or {}
        if int(real_ptd.get("n") or 0) >= 10 and real_ptd.get("p95") is not None:
            out["real_ptd_p50_ms"] = round(float(real_ptd["p50"]), 2)
            out["real_ptd_p95_ms"] = round(float(real_ptd["p95"]), 2)
        real_gap = pm_summary.get("real_display_gap_ms") or {}
        if int(real_gap.get("n") or 0) >= 10 and real_gap.get("p95") is not None:
            out["real_display_gap_p95_ms"] = round(float(real_gap["p95"]), 2)
        disp_gap = pm_summary.get("display_gap_ms") or {}
        if int(disp_gap.get("n") or 0) >= 10 and disp_gap.get("p99") is not None:
            out["pm_gap_p99_ms"] = round(float(disp_gap["p99"]), 2)
        if pm_summary.get("display_gap_long_share_pct") is not None:
            out["pm_long_gap_share_pct"] = float(pm_summary["display_gap_long_share_pct"])

        # r43 Step 1a: True picture delay from captured_source_ms -> on screen (plus pre-pickup stage).
        # Never silently substitute capture_to_on_screen_ms (pickup-based) for picture_delay_*!
        sp = pm_summary.get("stage_split") or {}
        if sp and float(sp.get("match_rate_pct") or 0.0) >= 70.0:
            s2p_d = sp.get("source_to_pickup_ms") or {}
            if int(s2p_d.get("n") or 0) >= 10 and s2p_d.get("mean") is not None:
                out["source_to_pickup_mean_ms"] = round(float(s2p_d["mean"]), 2)
                if s2p_d.get("p50") is not None:
                    out["source_to_pickup_p50_ms"] = round(float(s2p_d["p50"]), 2)
                if s2p_d.get("p95") is not None:
                    out["source_to_pickup_p95_ms"] = round(float(s2p_d["p95"]), 2)
            s2o_d = sp.get("source_to_on_screen_ms") or {}
            if (
                int(s2o_d.get("n") or 0) >= 10
                and s2o_d.get("mean") is not None
                and s2o_d.get("p95") is not None
            ):
                out["picture_delay_mean_ms"] = round(float(s2o_d["mean"]), 2)
                out["picture_delay_p95_ms"] = round(float(s2o_d["p95"]), 2)
                if s2o_d.get("p50") is not None:
                    out["picture_delay_p50_ms"] = round(float(s2o_d["p50"]), 2)
                out["picture_delay_method"] = "source_to_on_screen"
            else:
                out["picture_delay_mean_ms"] = None
                out["picture_delay_p95_ms"] = None
                out["picture_delay_method"] = "unavailable"
            c2o_d = sp.get("capture_to_on_screen_ms") or {}
            if (
                int(c2o_d.get("n") or 0) >= 10
                and c2o_d.get("mean") is not None
                and c2o_d.get("p95") is not None
            ):
                out["capture_to_on_screen_mean_ms"] = round(float(c2o_d["mean"]), 2)
                out["capture_to_on_screen_p95_ms"] = round(float(c2o_d["p95"]), 2)
    return out


def analyze_wait_gap_correlation(present_join_rows: list | None) -> dict[str, Any]:
    """Summarize per-frame DX12 wait, present wait, acquire time, and correlation with long overlay gaps.

    Expects optional extended present_join rows:
      [present_qpc, age_at_present_start_ms, is_fill, suppressed,
       dx12_wait_ms, present_wait_ms, acquire_ms, overlay_gap_ms]
    """
    dx_vals: list[float] = []
    pw_vals: list[float] = []
    acq_vals: list[float] = []
    pairs: list[tuple[float, float]] = []  # (overlay_gap_ms, dx12_wait_ms)

    for row in (present_join_rows or []):
        if not isinstance(row, (list, tuple)) or len(row) < 8:
            continue
        try:
            is_fill = int(row[2])
            dxw = float(row[4])
            pw = float(row[5])
            acq = float(row[6])
            gap = float(row[7])
        except (TypeError, ValueError):
            continue
        if is_fill:
            continue
        if not all(math.isfinite(x) and x >= 0.0 for x in (dxw, pw, acq, gap)):
            continue
        dx_vals.append(dxw)
        pw_vals.append(pw)
        acq_vals.append(acq)
        if gap > 0.0:
            pairs.append((gap, dxw))

    def _summarize(vals: list[float]) -> dict[str, Any]:
        d = _dist(vals)
        d["over_5ms"] = sum(1 for v in vals if v > 5.0)
        d["over_40ms"] = sum(1 for v in vals if v > 40.0)
        return d

    long_gap_count = 0
    long_gap_dx_over_5ms = 0
    long_gap_dx_over_40ms = 0
    long_gap_dx_mean: float | None = None
    normal_gap_dx_mean: float | None = None
    gap_p95: float | None = None
    pearson_r: float | None = None

    if len(pairs) >= 10:
        gaps_only = sorted(g for g, _ in pairs)
        gap_p95 = _pct(gaps_only, 0.95)
        long_dx = [dxw for g, dxw in pairs if gap_p95 is not None and g >= gap_p95]
        norm_dx = [dxw for g, dxw in pairs if gap_p95 is not None and g < gap_p95]
        long_gap_count = len(long_dx)
        long_gap_dx_over_5ms = sum(1 for v in long_dx if v > 5.0)
        long_gap_dx_over_40ms = sum(1 for v in long_dx if v > 40.0)
        if long_dx:
            long_gap_dx_mean = round(sum(long_dx) / len(long_dx), 3)
        if norm_dx:
            normal_gap_dx_mean = round(sum(norm_dx) / len(norm_dx), 3)
        mg = sum(g for g, _ in pairs) / len(pairs)
        md = sum(d for _, d in pairs) / len(pairs)
        num = sum((g - mg) * (d - md) for g, d in pairs)
        den_g = sum((g - mg) ** 2 for g, _ in pairs)
        den_d = sum((d - md) ** 2 for _, d in pairs)
        if den_g > 1e-12 and den_d > 1e-12:
            pearson_r = round(num / math.sqrt(den_g * den_d), 4)

    return {
        "n_frames": len(dx_vals),
        "dx12_wait_ms": _summarize(dx_vals),
        "present_wait_ms": _summarize(pw_vals),
        "acquire_ms": _summarize(acq_vals),
        "gap_p95_ms": round(gap_p95, 3) if gap_p95 is not None else None,
        "long_gap_count": long_gap_count,
        "long_gap_with_dx12_wait_over_5ms": long_gap_dx_over_5ms,
        "long_gap_with_dx12_wait_over_40ms": long_gap_dx_over_40ms,
        "long_gap_dx12_wait_mean_ms": long_gap_dx_mean,
        "normal_gap_dx12_wait_mean_ms": normal_gap_dx_mean,
        "gap_dx12_wait_pearson_r": pearson_r,
    }
