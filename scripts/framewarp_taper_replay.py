"""Reproducible Checkpoint 01 trace scoring & causal graceful-degradation replay.

Never reads future capture or future display timestamps inside policy decisions.
Model traces and counterfactual timing checks cannot establish live GPU power
savings or fabricate missing Windows presentation events.
"""
from __future__ import annotations

import argparse
from collections import Counter
import csv
from itertools import groupby
import json
import math
from pathlib import Path
from statistics import median
import sys

ROOT = Path(__file__).resolve().parent.parent
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from scripts.benchmark_sustained_session import window_power
from scripts.async_duel_report import display_events, slip_display
from scripts.renderer_duel_report import dist

POLICIES = (
    "full",
    "alternate",
    "placement_guard",
    "immediate_coast",
    "tapered_hysteretic",
)
MODES = ("Full", "Economy", "Coast", "Recover")


def verify_causality(records: list[dict], policy: str, cadence_band: str = "30->60") -> bool:
    """Confirm prefix decisions [0..k] are bit-identical when future records change."""
    if len(records) < 4:
        return True
    base = simulate_policy(records, policy=policy, cadence_band=cadence_band)["decisions"]
    target_phase = 1.03 if cadence_band == "60->120" else 2.13
    tick = 1000.0 / 120.0
    probes = sorted({1, len(records) // 2, len(records) - 2})
    for k in probes:
        mutated = [dict(r) for r in records]
        mutated[k]["next_capture_ms"] = (mutated[k].get("next_capture_ms") or 0.0) + 123.0
        dec_t = mutated[k]["present_end_ms"] + target_phase * tick
        if mutated[k].get("display_ms") is not None and mutated[k]["display_ms"] > dec_t:
            mutated[k]["display_ms"] = dec_t + 99.0
        for j in range(k + 1, len(mutated)):
            mutated[j]["capture_ms"] += 50.0
            mutated[j]["present_end_ms"] += 50.0
            mutated[j]["next_capture_ms"] = None
            mutated[j]["display_ms"] = None
            mutated[j]["watts"] = 60.0
            mutated[j]["hot"] = True
        head = simulate_policy(mutated, policy=policy, cadence_band=cadence_band)["decisions"]
        if head[: k + 1] != base[: k + 1]:
            return False
    return True


def simulate_policy(
    records: list[dict],
    *,
    policy: str,
    cadence_band: str = "30->60",
    target_phase: float | None = None,
    ignore_power_counterfactual: bool = False,
) -> dict:
    """Evaluate causal fill admission policies on an ordered sequence of real frames.

    At step i (decision instant t_dec), only causal knowledge from frames <= i is
    accessible: past display observations completed by t_dec, current/past captures
    and Present ends, valid power samples older than 0..3000 ms, and current/past
    cuts or cadence checks. Future capture_ms[i+1] and display_ms > t_dec are
    strictly withheld until post-decision scoring.
    """
    if policy not in POLICIES:
        raise ValueError(f"Unknown policy: {policy}")
    if cadence_band not in ("30->60", "60->120"):
        raise ValueError(f"Unsupported cadence_band: {cadence_band}")

    tick = 1000.0 / 120.0
    if target_phase is None:
        target_phase = 1.03 if cadence_band == "60->120" else 2.13
    expected_ticks = 2 if cadence_band == "60->120" else 4
    soft_lim = 15.0 if cadence_band == "60->120" else 15.5
    hard_lim = 16.5 if cadence_band == "60->120" else 17.75
    fast_cost = 5.4
    general_cost = 7.6

    mode = "Full" if policy in ("full", "alternate", "placement_guard") else "Coast"
    limited = False
    last_power_stamp = -1.0
    cool_samples = 0
    coast_frames = 0
    recover_frames = 0
    clean_delay_streak = 0
    miss_streak = 0
    pending_unfit = 0
    guard_strikes = 0
    guard_cooldown = 0
    guard_level = 0
    prev_id = None
    prev_refresh_cnt = None
    steady = 0
    last_dt = None
    eligible_counter = 0

    mode_counts: Counter[str] = Counter()
    decisions: list[dict] = []
    admitted = 0
    modeled_fit_uniform = 0
    modeled_fit_general = 0
    modeled_unfit = 0
    suppressed_in_coast = 0
    suppressed_power = 0
    economy_fast_vetoes = 0
    state_switches = 0
    recovery_events = 0
    recover_miss_runs: list[int] = []
    current_miss_run = 0
    unknown_events = 0
    rearm_events = 0

    # Causal pending display queue: stores real frames whose display has not yet
    # occurred by an earlier t_dec so their real delay becomes known later when
    # t_dec catches up.
    pending_obs: list[tuple[int, float, float | None, bool, str | None]] = []
    latest_observed_real_idx = -1
    latest_observed_delay = None

    def switch_mode(next_mode: str) -> None:
        nonlocal mode, state_switches, recovery_events
        if next_mode != mode:
            state_switches += 1
            if mode == "Recover" and next_mode in ("Full", "Economy"):
                recovery_events += 1
            mode = next_mode

    for i, rec in enumerate(records):
        pid = int(rec.get("present_id", i + 1)) & 0xFFFFFFFF
        rcount = int(rec.get("refresh_count", (i + 1) * expected_ticks)) & 0xFFFFFFFF
        cap_ms = float(rec["capture_ms"])
        pres_end = float(rec["present_end_ms"])
        refresh_ms = float(rec.get("refresh_ms", tick))
        t_dec = pres_end + target_phase * refresh_ms

        ac = 1 if ignore_power_counterfactual else int(rec.get("ac", 1))
        watts = 25.0 if ignore_power_counterfactual else rec.get("watts", 25.0)
        p_stamp = t_dec - 10.0 if ignore_power_counterfactual else rec.get("power_stamp_ms", cap_ms)
        hot = False if ignore_power_counterfactual else bool(rec.get("hot", False))
        expected_work = float(rec.get("expected_work_ms", 16.0))
        scene_cut = bool(rec.get("scene_cut", False))
        uniform_motion = bool(rec.get("uniform_motion", True))
        cubic = bool(rec.get("cubic", False))

        # 1. Process causal display completions up to t_dec (never future frames j > i).
        still_pending = []
        pending_obs.append((
            i,
            pres_end,
            rec.get("display_ms"),
            bool(rec.get("dropped", False)),
            rec.get("present_mode", "8"),
        ))
        for idx_p, p_end, d_ms, dropped_p, pmode_p in pending_obs:
            if d_ms is None or dropped_p or (pmode_p is not None and str(pmode_p) != "8"):
                # Completed/dropped at arrival of next frame if idx_p < i.
                if idx_p < i:
                    unknown_events += 1
                    clean_delay_streak = 0
                else:
                    still_pending.append((idx_p, p_end, d_ms, dropped_p, pmode_p))
                continue
            if float(d_ms) <= t_dec:
                delay = max(0.0, float(d_ms) - p_end)
                latest_observed_real_idx = idx_p
                latest_observed_delay = delay
                if delay <= soft_lim:
                    clean_delay_streak = min(64, clean_delay_streak + 1)
                    miss_streak = 0
                elif delay > hard_lim:
                    clean_delay_streak = 0
                    miss_streak = min(64, miss_streak + 1)
                else:
                    clean_delay_streak = 0
            else:
                still_pending.append((idx_p, p_end, d_ms, dropped_p, pmode_p))
        pending_obs = still_pending

        # Wrap-safe counter delta & cadence tracking
        dt = (cap_ms - float(records[i - 1]["capture_ms"])) if i > 0 else 0.0
        ticks = round(dt / refresh_ms) if i > 0 and refresh_ms > 0 else 0
        refresh_ok = 8.2 <= refresh_ms <= 8.5
        cadence_ok = (
            i > 0
            and refresh_ok
            and not scene_cut
            and ticks == expected_ticks
            and abs(dt - expected_ticks * refresh_ms) < 0.26 * refresh_ms
        )
        if prev_id is not None and prev_refresh_cnt is not None:
            id_delta = (pid - prev_id) & 0xFFFFFFFF
            ref_delta = (rcount - prev_refresh_cnt) & 0xFFFFFFFF
            if id_delta == 0 or id_delta > 64 or ref_delta > 64:
                steady = 0
        prev_id, prev_refresh_cnt = pid, rcount

        if cadence_ok:
            steady = min(16, steady + 1)
        else:
            steady = 0
            clean_delay_streak = 0
        last_dt = dt

        # 2. Check power/thermal hysteresis (identical invariant to Governor).
        power_valid = (
            ac == 1
            and watts is not None
            and math.isfinite(watts)
            and 0.0 < float(watts) < 45.0
            and p_stamp is not None
            and 0.0 <= (t_dec - float(p_stamp)) < 3000.0
            and not hot
        )
        if (watts is not None and float(watts) >= 45.0) or hot:
            limited = True
            cool_samples = 0
            last_power_stamp = float(p_stamp) if p_stamp is not None else -1.0
        elif limited and p_stamp is not None and float(p_stamp) != last_power_stamp and watts is not None:
            last_power_stamp = float(p_stamp)
            if ac == 1 and 0.0 <= (t_dec - last_power_stamp) < 3000.0 and not hot and float(watts) < 42.0:
                cool_samples += 1
                if cool_samples >= 2:
                    limited = False
                    rearm_events += 1
            else:
                cool_samples = 0
        power_ok = power_valid and not limited

        confirmed_curr = latest_observed_real_idx == i
        confirmed_prev = latest_observed_real_idx >= max(0, i - 1)
        slot_ok = confirmed_curr if cadence_band == "30->60" else confirmed_prev

        delay_known = latest_observed_delay is not None
        hard_slip = delay_known and float(latest_observed_delay) > hard_lim
        soft_slip = delay_known and float(latest_observed_delay) > soft_lim
        # NPU work_tight controls graphics-proxy fusion vs split pickup, not GPU Coast/Economy.
        allow_fill = False
        fast_only = False

        if not power_ok or not cadence_ok:
            if not power_ok:
                suppressed_power += 1
            if policy in ("immediate_coast", "tapered_hysteretic"):
                switch_mode("Coast")
                coast_frames += 1
                recover_frames = 0
                pending_unfit = 0
            elif policy == "placement_guard" and (not power_ok or scene_cut):
                guard_strikes = guard_cooldown = guard_level = 0
        elif policy == "full":
            mode = "Full"
            if steady >= 5 and slot_ok:
                allow_fill = True
        elif policy == "alternate":
            mode = "Full"
            if steady >= 5 and slot_ok:
                eligible_counter += 1
                if eligible_counter % 2 == 1:
                    allow_fill = True
        elif policy == "placement_guard":
            mode = "Full"
            if guard_cooldown > 0:
                guard_cooldown -= 1
            elif steady >= 5 and slot_ok:
                allow_fill = True
        elif policy in ("immediate_coast", "tapered_hysteretic"):
            backlog = pending_unfit >= 2
            headroom_clean = (not backlog) and (not soft_slip) and (not delay_known or clean_delay_streak >= 3)
            if backlog or hard_slip:
                switch_mode("Coast")
                coast_frames += 1
                recover_frames = 0
                if pending_unfit >= 2:
                    pending_unfit = 0
            elif mode == "Coast":
                coast_frames += 1
                if coast_frames >= 4 and headroom_clean and steady >= 2:
                    switch_mode("Recover")
                    recover_frames = 0
            elif mode == "Recover":
                if soft_slip or not cadence_ok:
                    switch_mode("Coast")
                    coast_frames = 1
                    recover_frames = 0
                else:
                    recover_frames += 1
                    if recover_frames >= 2 and steady >= 5 and slot_ok and (not delay_known or clean_delay_streak >= 5):
                        switch_mode("Full")
            else:  # Full or Economy
                if policy == "immediate_coast":
                    if soft_slip:
                        switch_mode("Coast")
                        coast_frames = 1
                        recover_frames = 0
                    elif steady >= 5 and slot_ok:
                        allow_fill = True
                else:  # tapered_hysteretic
                    if mode == "Full" and (soft_slip or pending_unfit >= 1):
                        switch_mode("Economy")
                    elif mode == "Economy" and (not soft_slip and pending_unfit == 0 and (not delay_known or clean_delay_streak >= 4)):
                        switch_mode("Full")
                    if mode == "Economy":
                        fast_only = True
                    if steady >= 5 and slot_ok:
                        allow_fill = True

        # Enforce fast-only cost filter in Economy BEFORE submission.
        vetoed_fast = False
        if allow_fill and fast_only and (not uniform_motion or cubic):
            allow_fill = False
            vetoed_fast = True
            economy_fast_vetoes += 1

        if mode == "Coast" and cadence_ok and power_ok:
            suppressed_in_coast += 1

        mode_counts[mode] += 1

        # 3. Post-decision scoring using scoring-only future capture / display info.
        next_cap = rec.get("next_capture_ms")
        free_ms = None
        if next_cap is not None:
            if cadence_band == "60->120" and rec.get("display_ms") is not None and not rec.get("dropped"):
                free_ms = min(float(next_cap), float(rec["display_ms"]) + refresh_ms) - t_dec
            else:
                free_ms = float(next_cap) - t_dec

        cost_needed = (8.8 if cubic else general_cost) if not uniform_motion else (6.5 if cubic else fast_cost)
        fit_fast = (free_ms is not None) and (free_ms >= fast_cost)
        fit_needed = (free_ms is not None) and (free_ms >= cost_needed)

        if allow_fill:
            admitted += 1
            if free_ms is not None:
                if free_ms >= fast_cost:
                    modeled_fit_uniform += 1
                if fit_needed:
                    modeled_fit_general += 1
                    pending_unfit = 0
                    if policy == "placement_guard":
                        guard_strikes = 0
                        guard_level = 0
                else:
                    modeled_unfit += 1
                    pending_unfit += 1
                    if policy == "placement_guard":
                        guard_strikes += 1
                        if guard_strikes >= 3:
                            guard_cooldown = 15 << guard_level
                            guard_level = min(2, guard_level + 1)
                            guard_strikes = 0

        if i > 0 and rec.get("next_capture_ms") is not None:
            is_paced_step = allow_fill and fit_needed
            if not is_paced_step:
                current_miss_run += 1
            elif current_miss_run > 0:
                recover_miss_runs.append(current_miss_run)
                current_miss_run = 0

        decisions.append({
            "idx": i,
            "mode": mode,
            "allow_fill": allow_fill,
            "fast_only": fast_only,
            "vetoed_fast": vetoed_fast,
            "power_ok": power_ok,
        })

    if current_miss_run > 0:
        recover_miss_runs.append(current_miss_run)

    span_s = ((float(records[-1]["capture_ms"]) - float(records[0]["capture_ms"])) / 1000.0) if len(records) >= 2 else 0.0
    switches_per_min = (state_switches * 60.0 / span_s) if span_s > 0 else 0.0
    return {
        "policy": policy,
        "cadence_band": cadence_band,
        "frames": len(records),
        "admitted": admitted,
        "modeled_fit_uniform": modeled_fit_uniform,
        "modeled_fit_fills": modeled_fit_general,
        "modeled_unfit_fills": modeled_unfit,
        "suppressed_in_coast": suppressed_in_coast,
        "suppressed_power": suppressed_power,
        "economy_fast_vetoes": economy_fast_vetoes,
        "state_switches": state_switches,
        "switches_per_min": round(switches_per_min, 2),
        "rearm_events": rearm_events,
        "recovery_events": recovery_events,
        "mode_counts": {m: mode_counts[m] for m in MODES},
        "max_missed_streak": max(recover_miss_runs, default=0),
        "unknown_events": unknown_events,
        "decisions": decisions,
    }


def load_run_records(folder: Path, run_key: str) -> tuple[list[dict], dict]:
    """Build causal replay records & measured summary from a recorded async_duel run."""
    session = json.loads((folder / f"{run_key}.json").read_bytes())
    summary_all = json.loads((folder / "summary.json").read_bytes())
    plan_json = json.loads((folder / "plan.json").read_bytes()) if (folder / "plan.json").is_file() else {}
    run_sum = summary_all["runs"][run_key]
    power = json.loads((folder / "power.json").read_bytes())
    uniform_scene = plan_json.get("load") in (10, 12, 20)

    h = session["hybrid"]
    hz = session["qpc_frequency"]
    start, end = session["qpc_window"]
    epoch, wall_end = session["wall_window_epoch_ms"]
    margin = 4000 if (end - start) / hz >= 30 else 2000
    pts = [
        x for x in power
        if epoch + margin <= x["ts"] <= wall_end - margin and {"SOC", "NPU", "GPU"} <= x["power_mw"].keys()
    ]
    lo, hi = [start + (v - epoch) * hz / 1000.0 for v in (pts[0]["ts"], pts[-1]["ts"])]

    calls = h["api_calls"]
    captures = h.get("capture_clock_ms", ())
    slip_calls = h["slip"]["calls"]
    merged = sorted([(a, b, 0) for a, b in calls] + [(a, b, 1) for a, b in slip_calls])
    with (folder / f"{run_key}.csv").open(encoding="utf-8-sig", newline="") as f:
        ev_rows = list(csv.DictReader(f))
    obs, quality = display_events([(a, b) for a, b, _ in merged], ev_rows, hz, lo, hi)
    sd = slip_display(calls, slip_calls, ev_rows, hz, lo, hi, run_sum["watts"]["SOC"] * run_sum["seconds"], run_sum["seconds"], captures)

    # Index raw PresentMon rows by merged present index so dropped/Mode4 flags stay visible.
    starts_merged = [a for a, _, _ in merged]
    ev_by_merged = {}
    for e in ev_rows:
        t_qpc = int(e["present_start_qpc"])
        # bisect_right inline
        lo_b, hi_b = 0, len(starts_merged)
        while lo_b < hi_b:
            mid_b = (lo_b + hi_b) // 2
            if starts_merged[mid_b] <= t_qpc:
                lo_b = mid_b + 1
            else:
                hi_b = mid_b
        idx_m = lo_b - 1
        if 0 <= idx_m < len(merged) and lo <= starts_merged[idx_m] < hi and t_qpc <= merged[idx_m][1]:
            ev_by_merged[idx_m] = e

    records: list[dict] = []
    merged_real_map = {(a, b): idx_m for idx_m, (a, b, is_fill) in enumerate(merged) if not is_fill}
    in_win_calls = [(k, ab) for k, ab in enumerate(calls) if lo <= ab[0] < hi]
    for pos, (orig_k, (a, b)) in enumerate(in_win_calls):
        idx_m = merged_real_map[(a, b)]
        end_ms = b * 1000.0 / hz
        cap_ms = captures[orig_k][1] if orig_k < len(captures) else (a * 1000.0 / hz - 1.0)
        next_cap = captures[orig_k + 1][1] if orig_k + 1 < len(captures) else None
        wall_ms = epoch + (a - start) * 1000.0 / hz
        p_idx = 0
        while p_idx + 1 < len(pts) and pts[p_idx + 1]["ts"] <= wall_ms:
            p_idx += 1
        watts = pts[p_idx]["power_mw"]["SOC"] / 1000.0 if pts else run_sum["watts"]["SOC"]
        age_p = max(0.0, wall_ms - pts[p_idx]["ts"]) if pts else 10.0
        ev_raw = ev_by_merged.get(idx_m)
        disp_ms = obs.get(idx_m)
        records.append({
            "present_id": orig_k + 1,
            "refresh_count": int(round((end_ms - in_win_calls[0][1][1] * 1000.0 / hz) / (1000.0 / 120.0))) + 4,
            "capture_ms": cap_ms,
            "present_end_ms": end_ms,
            "display_ms": disp_ms,
            "dropped": bool(ev_raw and ev_raw.get("dropped") == "1"),
            "present_mode": ev_raw.get("present_mode") if ev_raw else None,
            "next_capture_ms": next_cap,
            "ac": 1,
            "watts": round(watts, 3),
            "power_stamp_ms": cap_ms - age_p + 10.0,
            "hot": False,
            "expected_work_ms": float(run_sum.get("ms", {}).get("inference", {}).get("p50", 16.0)),
            "refresh_ms": 1000.0 / 120.0,
            "scene_cut": False,
            "uniform_motion": uniform_scene,
            "cubic": False,
        })

    rate = run_sum.get("source_hz", 30.0)
    band = "60->120" if 59.0 <= rate <= 61.0 else "30->60"
    meta = {
        "folder": str(folder.as_posix()),
        "run_key": run_key,
        "mode": run_sum.get("mode"),
        "source_hz": round(run_sum.get("source_hz", 0.0), 3),
        "presented_hz": round(run_sum.get("presented_hz", 0.0), 3),
        "cadence_band": band,
        "soc_w": round(run_sum["watts"]["SOC"], 3),
        "qualified": sd["qualified"],
        "events_mode": quality.get("modes"),
        "transition_pacing": sd.get("transition_pacing"),
        "slow_headroom": run_sum.get("slow_headroom_120hz"),
        "recovery_60hz": sd.get("recovery_60hz"),
        "slip_reported": run_sum.get("slip"),
    }
    return records, meta


def clair_obscur_room_streaks() -> dict | None:
    """Reproduce retrospective 514 / 411 Clair Obscur opportunity counts from saved logs."""
    streaks: Counter[int] = Counter()
    runs_checked = 0
    total_intervals = 0
    target_confirmed = 0
    for tag in ("coLight", "coRoom"):
        log_path = ROOT / "results" / "framewarp" / f"slip-{tag}.log"
        if not log_path.is_file():
            return None
        base = ROOT / log_path.read_text(encoding="utf-8", errors="ignore").splitlines()[0]
        if not (base / "summary.json").is_file():
            return None
        power = json.loads((base / "power.json").read_bytes())
        summary_data = json.loads((base / "summary.json").read_bytes())
        for k, r in summary_data["runs"].items():
            j = json.loads((base / f"{k}.json").read_bytes())
            h = j["hybrid"]
            hz = j["qpc_frequency"]
            start, end = j["qpc_window"]
            epoch, wall_end = j["wall_window_epoch_ms"]
            margin = 4000 if (end - start) / hz >= 30 else 2000
            points = [
                s["ts"] for s in power
                if epoch + margin <= s["ts"] <= wall_end - margin and {"SOC", "NPU", "GPU"} <= s["power_mw"].keys()
            ]
            lo, hi = [start + (v - epoch) * hz / 1000.0 for v in (points[0], points[-1])]
            merged = sorted([(a, b, 0) for a, b in h["api_calls"]] + [(a, b, 1) for a, b in h["slip"]["calls"]])
            with (base / f"{k}.csv").open(encoding="utf-8-sig", newline="") as f:
                obs, q = display_events([(a, b) for a, b, _ in merged], csv.DictReader(f), hz, lo, hi)
            if not r["slip_display"]["qualified"] or len(obs) != q["expected"]:
                raise RuntimeError(f"Unqualified Clair Obscur run {tag}/{k}")
            runs_checked += 1
            total_intervals += r["slow_headroom_120hz"]["intervals"]
            target_confirmed += r["slow_headroom_120hz"]["by_target"]
            good = [
                t <= merged[i][1] * 1000.0 / hz + 17.75
                and h["capture_clock_ms"][i + 1][1] >= merged[i][1] * 1000.0 / hz + 17.75 + 7.6
                for i, t in sorted(obs.items())
                if i + 1 in obs
            ]
            if sum(good) != r["slow_headroom_120hz"]["general_room"]:
                raise RuntimeError("Mismatched general_room count")
            streaks.update(len(list(grp)) for yes, grp in groupby(good) if yes)
    return {
        "runs": runs_checked,
        "total_intervals": total_intervals,
        "by_target_confirmed": target_confirmed,
        "eligible_general_room": sum(n * c for n, c in streaks.items()),
        "total_streaks": sum(streaks.values()),
        "isolated_len1": streaks[1],
        "streak_histogram": {str(k): streaks[k] for k in sorted(streaks)},
    }


def alternate_drop_reproduction() -> dict | None:
    """Reproduce roomTaper.txt offline fill thinning on guardFull & guardClean traces."""
    import statistics
    out = {}
    for tag in ("guardFull", "guardClean"):
        log_path = ROOT / "results" / "framewarp" / f"slip-{tag}.log"
        if not log_path.is_file():
            return None
        base = ROOT / log_path.read_text(encoding="utf-8", errors="ignore").splitlines()[0]
        if not (base / "summary.json").is_file():
            return None
        power = json.loads((base / "power.json").read_bytes())
        summary_data = json.loads((base / "summary.json").read_bytes())
        rows = []
        for k, r in summary_data["runs"].items():
            j = json.loads((base / f"{k}.json").read_bytes())
            h = j["hybrid"]
            hz = j["qpc_frequency"]
            start, end = j["qpc_window"]
            epoch, wall_end = j["wall_window_epoch_ms"]
            margin = 4000 if (end - start) / hz >= 30 else 2000
            points = [
                s["ts"] for s in power
                if epoch + margin <= s["ts"] <= wall_end - margin and {"SOC", "NPU", "GPU"} <= s["power_mw"].keys()
            ]
            lo, hi = [start + (v - epoch) * hz / 1000.0 for v in (points[0], points[-1])]
            merged = sorted([(a, b, 0) for a, b in h["api_calls"]] + [(a, b, 1) for a, b in h["slip"]["calls"]])
            with (base / f"{k}.csv").open(encoding="utf-8-sig", newline="") as f:
                obs, q = display_events([(a, b) for a, b, _ in merged], csv.DictReader(f), hz, lo, hi)
            if not r["slip_display"]["qualified"] or len(obs) != q["expected"]:
                continue
            for div in (1, 2, 3, 0):
                times = []
                cnt = 0
                for idx_m, t in sorted(obs.items()):
                    if not merged[idx_m][2]:
                        cnt += 1
                    elif not div or cnt % div:
                        continue
                    times.append(t)
                gaps = [b - a for a, b in zip(times, times[1:])]
                rows.append({
                    "keep_every_n": div,
                    "hz": round(len(times) / r["seconds"], 1),
                    "stddev_ms": round(statistics.pstdev(gaps), 2),
                    "p95_ms": round(statistics.quantiles(gaps, n=20)[18], 2),
                    "gaps_over_37_5ms": sum(g > 37.5 for g in gaps),
                })
        out[tag] = rows
    return out


def _reproduce_logs(write_json: Path | None = None) -> dict:
    report: dict[str, object] = {}
    co = clair_obscur_room_streaks()
    if co is not None:
        report["clair_obscur_screen"] = co
    alt = alternate_drop_reproduction()
    if alt is not None:
        report["alternate_drop_reproduction"] = alt

    log_groups = {
        "clean_30fps": ["slip-guardClean.log", "slip-guardFull.log"],
        "loaded_30fps_29b": ["slip-warmPrep.log"],
        "loaded_30fps_35b_room": ["slip-warmPrep35.log"],
        "loaded_30fps_35b_guard": ["slip-roomGuard.log"],
        "isolated_60fps_recover": ["slip-recoverFinal.log"],
        "clair_obscur_low": ["slip-coLight.log", "slip-coRoom.log"],
    }
    traces: dict[str, list[dict]] = {}
    for group, logs in log_groups.items():
        group_rows = []
        for log_name in logs:
            lp = ROOT / "results" / "framewarp" / log_name
            if not lp.is_file():
                continue
            base = ROOT / lp.read_text(encoding="utf-8", errors="ignore").splitlines()[0]
            if not (base / "summary.json").is_file():
                continue
            summary_data = json.loads((base / "summary.json").read_bytes())
            for run_key in summary_data["runs"]:
                recs, meta = load_run_records(base, run_key)
                band = meta["cadence_band"]
                sim_actual = {
                    p: {k: v for k, v in simulate_policy(recs, policy=p, cadence_band=band).items() if k != "decisions"}
                    for p in POLICIES
                }
                row = {"log": log_name, **meta, "causal_actual_power": sim_actual}
                if group == "clair_obscur_low":
                    row["causal_timing_only_30w_counterfactual"] = {
                        p: {
                            k: v
                            for k, v in simulate_policy(
                                recs, policy=p, cadence_band=band, ignore_power_counterfactual=True
                            ).items()
                            if k != "decisions"
                        }
                        for p in POLICIES
                    }
                group_rows.append(row)
        if group_rows:
            traces[group] = group_rows
    report["traces"] = traces

    # Repeated-control noise bands from mirrored pairs inside loaded & 60 FPS logs.
    noise = {}
    for group_key in ("loaded_30fps_35b_room", "loaded_30fps_35b_guard", "isolated_60fps_recover"):
        rows = traces.get(group_key, [])
        by_mode: dict[str, list[dict]] = {}
        for row in rows:
            if row["qualified"]:
                by_mode.setdefault(row["mode"], []).append(row)
        for mode_name, pair in by_mode.items():
            if len(pair) == 2:
                a, b = pair
                tp_a, tp_b = a["transition_pacing"], b["transition_pacing"]
                mj_a, mj_b = tp_a.get("soc_mj_per_paced_image"), tp_b.get("soc_mj_per_paced_image")
                ud_a, ud_b = tp_a.get("useful_displays_per_joule"), tp_b.get("useful_displays_per_joule")
                noise[f"{group_key}:{mode_name}"] = {
                    "soc_w_delta": round(abs(a["soc_w"] - b["soc_w"]), 3),
                    "real_p95_delta_ms": round(abs(tp_a["real_gaps_ms"]["p95"] - tp_b["real_gaps_ms"]["p95"]), 3),
                    "useful_per_j_pct_spread": round(
                        100.0 * abs(ud_a - ud_b) / ((ud_a + ud_b) / 2.0), 2
                    ) if ud_a and ud_b else None,
                    "mj_paced_pct_spread": round(
                        100.0 * abs(mj_a - mj_b) / ((mj_a + mj_b) / 2.0), 2
                    ) if mj_a and mj_b else None,
                }
    report["noise_bands"] = noise

    if write_json is not None:
        write_json.parent.mkdir(parents=True, exist_ok=True)
        write_json.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    return report


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--write-json", type=Path, default=None, help="Write replay summary JSON path.")
    args = ap.parse_args()
    out = _reproduce_logs(args.write_json)
    if "clair_obscur_screen" in out:
        co = out["clair_obscur_screen"]
        print(
            f"[Clair Obscur] runs={co['runs']} total={co['total_intervals']} "
            f"confirmed_by_target={co['by_target_confirmed']} eligible={co['eligible_general_room']} "
            f"streaks={co['total_streaks']} isolated_len1={co['isolated_len1']}"
        )
    if "alternate_drop_reproduction" in out:
        for tag, rows in out["alternate_drop_reproduction"].items():
            print(f"[{tag}] " + ", ".join(f"n={r['keep_every_n']}: {r['hz']}Hz p95={r['p95_ms']}ms" for r in rows))
    for grp, rows in out.get("traces", {}).items():
        print(f"\n=== {grp} ({len(rows)} runs) ===")
        for r in rows:
            tp = r["transition_pacing"] or {}
            rg = (tp.get("real_gaps_ms") or {}).get("p95")
            cg = (tp.get("combined_gaps_ms") or {}).get("p95")
            rd = (tp.get("real_delay_ms") or {}).get("p95")
            upj = tp.get("useful_displays_per_joule")
            print(
                f"  {r['run_key']} | src={r['source_hz']:.2f} W={r['soc_w']:.2f} "
                f"comb_p95={cg} real_p95={rg} real_delay_p95={rd} "
                f"paced={tp.get('paced_fills')} off={tp.get('off_center_fills')} useful/J={upj}"
            )
            sim = r["causal_actual_power"]
            line = "    causal:" + " ".join(
                f"{p[:5]}={sim[p]['admitted']}(fit={sim[p]['modeled_fit_fills']},unfit={sim[p]['modeled_unfit_fills']},coast={sim[p]['suppressed_in_coast']})"
                for p in ("full", "placement_guard", "immediate_coast", "tapered_hysteretic")
            )
            print(line)
            if "causal_timing_only_30w_counterfactual" in r:
                cf = r["causal_timing_only_30w_counterfactual"]
                print(
                    "    timing-only(30W):"
                    + " ".join(
                        f"{p[:5]}={cf[p]['admitted']}(fit={cf[p]['modeled_fit_fills']},unfit={cf[p]['modeled_unfit_fills']})"
                        for p in ("full", "placement_guard", "immediate_coast", "tapered_hysteretic")
                    )
                )
    if out.get("noise_bands"):
        print("\n=== Repeated-control noise bands ===")
        for k, v in out["noise_bands"].items():
            print(f"  {k}: {v}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
