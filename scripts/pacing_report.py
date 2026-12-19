"""Verify a matched pace_game run and compare frame-time tails across schedules."""
import argparse
import json
import math
from pathlib import Path
import statistics

from scripts.presentation_modes import LOAD_MODES, MODES, OVERLAP, PROBED, SERVICE, SLOT_PROBES, trial_order, verify
from scripts.qnn_game_trace import renderer_stats


def pan_coverage(stages, seconds):
    """Check each complete second for coherent movement, allowing direction changes."""
    audit = stages.get("pan_audit", {})
    if audit.get("columns") != ["samples", "left", "right"]:
        raise ValueError("Missing pan audit")
    bins = audit.get("seconds")
    if not isinstance(bins, list) or any(
            not isinstance(row, list) or len(row) != 3 or
            any(type(v) is not int or v < 0 for v in row) or sum(row[1:]) > row[0] for row in bins):
        raise ValueError("Invalid pan counts")
    bins = bins[:seconds]
    return dict(pan_seconds=sum(left + right >= max(2, n / 5) for n, left, right in bins),
                pan_frames=sum(left + right for _, left, right in bins),
                pan_samples=sum(n for n, _, _ in bins))


def load_coverage(stages, adaptive):
    """Report waits by the state before the new measurement updated the window."""
    trace = stages.get("capture_load")
    if not trace and not adaptive:
        return dict(load_wait_ms=0, load_waits_outside=0)
    if not trace or trace.get("columns") != ["elapsed_s", "request_ms", "wait_ms", "prior_state"]:
        raise ValueError("Missing capture load data")
    events = trace["events"]
    if len(events) != stages["ring"]["load_samples"] or not events:
        raise ValueError("Incomplete capture load data")
    total, outside, last = 0., 0, 0.
    for elapsed, request, wait, state in events:
        if (state not in (0, 1, 2) or not last <= elapsed or not 0 <= wait <= request or
                not all(math.isfinite(x) for x in (elapsed, request, wait))):
            raise ValueError("Invalid capture load event")
        last = elapsed
        total += wait
        outside += state != 1 and wait > 0
    if adaptive and outside:
        raise ValueError("Upload wait outside moderate load")
    return dict(load_wait_ms=round(total, 3), load_waits_outside=outside)


def gap_stats(stages, overlay):
    """Classify successful present intervals, including redraws between fresh captures."""
    trace = stages.get("long_gaps")
    if trace is None:
        return {}
    columns = ["end_s","gap_ms","request_ms","map_ms","publish_ms","cooldown_ms",
               "compose_ms","upload_ms","present_ms","redraw","previous_redraw","cooling","listened","fresh"]
    if trace.get("columns") != columns:
        raise ValueError("Unknown long gap data")
    events = []
    last = 0.
    for values in trace["events"]:
        if (len(values)!=len(columns) or not all(math.isfinite(x) for x in values[:9])
                or not all(type(x) is bool for x in values[9:]) or values[0]<=last or values[1]<=50):
            raise ValueError("Invalid long gap event")
        last = values[0]
        events.append(dict(zip(columns,values)))
    for threshold in (50,80,100):
        if sum(e["gap_ms"]>threshold for e in events)!=overlay[f"overlay_gaps_over_{threshold}ms"]:
            raise ValueError("Incomplete long gap trace")
    selected = [e for e in events if 80 < e["gap_ms"] <= 110]
    return dict(gaps_80_110=len(selected), gaps_above110=sum(e["gap_ms"]>110 for e in events),
                gaps_redraw=sum(e["redraw"] for e in selected),
                gaps_after_redraw=sum(e["previous_redraw"] for e in selected),
                gaps_cooling=sum(e["cooling"] for e in selected),
                gaps_ready_early=sum(e["redraw"] and e["fresh"] and 0<=e["publish_ms"]<=20 for e in selected))


def post_redraw_stats(stages, arm):
    """Match only the same in-flight copy, never a newer replacement."""
    trace = stages.get("redraw_copies")
    if not trace and arm not in SERVICE and "shifted_timers" not in stages["ring"]:
        return {}
    expected = ["end_s","copy_age_ms","work_ms","admission_ms","cooldown_ms",
                "signalled","to_map_ms","next_admission_ms"]
    if trace is None and stages["ring"].get("refreshes")==0:
        trace = dict(columns=expected,events=[])
    if not trace or trace.get("columns") != expected or len(trace["events"]) != stages["ring"]["refreshes"]:
        raise ValueError("Incomplete redraw copy history")
    rows = trace["events"]
    previous = 0.
    for end, age, work, wait, cooldown, ready, remaining, following in rows:
        if (not all(math.isfinite(x) for x in (end,age,work,wait,cooldown,remaining,following))
                or end<=previous or min(age,work,wait)<0 or type(ready) is not bool
                or any(v<0 and v!=-1 for v in (remaining,following))):
            raise ValueError("Invalid redraw timing")
        cost = max(8*work,wait) if arm in SERVICE else 8*(work+wait)
        if abs(cooldown-min(240,max(48,cost)))>.01:
            raise ValueError("Incorrect redraw cooldown")
        previous = end
    admission = stages["admission"]
    races = admission.get("races",0)
    wins = admission.get("copy_wins",0)
    if not 0 <= wins <= races or (arm!="copy2" and races):
        raise ValueError("Incorrect copy priority accounting")
    return dict(post_redraws=len(rows), post_signalled=sum(r[5] for r in rows),
                post_matched=sum(r[6]>=0 for r in rows), post_long=sum(r[6]>=60 for r in rows),
                post_blocked=sum(r[3]>=8 for r in rows),
                post_blocked_ready=sum(r[3]>=8 and r[5] for r in rows),
                post_following_blocked=sum(r[7]>=8 for r in rows),
                post_cooldown100=sum(r[4]>=100 for r in rows),
                post_shifts=stages["ring"].get("shifted_timers",0),
                post_races=races, post_wins=wins)


def admission_stats(stages, arm):
    gate = stages["admission"]
    rows = stages.get("admission_slow", {}).get("events", [])
    if (sum(r[4] for r in rows) != gate["timeouts"] or sum(r[5] for r in rows) != gate["recovered"]
            or not 0 <= gate["overlap_ready"] <= gate["overlap_uploads"] <= gate["overlaps"]
            or (arm not in OVERLAP and gate["overlaps"])):
        raise ValueError("Inconsistent admission timing")
    return dict(admit_early_timeouts=sum(not r[2] and r[4] for r in rows),
                admit_late_timeouts=sum(r[2] and r[4] for r in rows),
                admit_recovered=gate["recovered"], admit_overlaps=gate["overlaps"],
                admit_uploads=gate["overlap_uploads"], admit_ready=gate["overlap_ready"],
                admit_over80=sum(r[1]>80 for r in rows),
                early_wait_max=gate["early_max_ms"], late_wait_max=gate["late_max_ms"],
                upload_p99=stages["upload"]["p99"], present_p99=stages["present"]["p99"])


def compare(folder, arms, seconds, rounds, require_pan=False, game_seconds=None, admission_study=False,
            readback_profile=False):
    if rounds < 2 or len(arms) < 2 or len(set(arms)) != len(arms) or seconds < 4:
        raise ValueError("Need at least two rounds and two distinct schedules")
    if any(arm not in MODES for arm in arms):
        raise ValueError("Unknown presentation schedule")
    if PROBED.intersection(arms) and not set(arms) <= PROBED:
        raise ValueError("Do not mix independent event observers with uninstrumented schedules")
    if SLOT_PROBES.intersection(arms) and not set(arms) <= SLOT_PROBES:
        raise ValueError("Do not mix slot observers with standard presentation")
    if admission_study and (game_seconds is not None or not {"stall2","overlap2","wake2","service2","meter2","watch2"}.intersection(arms) or
                            not set(arms) <= {"stall2", *OVERLAP}):
        raise ValueError("Admission study requires the standard control and full game streams")
    if game_seconds is not None and not .8 * seconds <= game_seconds < seconds:
        raise ValueError("Exploratory game window must cover at least 80% and be shorter than the run")
    rows = json.loads((folder / "summary.json").read_bytes())
    plan = [(n, arm) for n in range(rounds) for arm in trial_order(arms, n)]
    if len(rows) != len(plan):
        raise ValueError("Incomplete run or unexpected number of trials")
    signature = None
    trials = []
    for entry, (n, arm) in zip(rows, plan):
        key = entry["key"]
        prefix = f"{n}-{arm}"
        if (entry["arm"] != arm or key not in [prefix, *(f"{prefix}-retry{i}" for i in range(1, 4))]):
            raise ValueError("Unexpected trial order")
        d = json.loads((folder / (key + ".json")).read_bytes())
        verify(d, *MODES[arm], arm, profile=readback_profile, study_timeouts=admission_study)
        cfg, stages, overlay = d["config"], d["live_stages_ms"], d["overall"]
        pid = entry["renderer"]["pid"]
        source = folder / (key + ".csv")
        g = renderer_stats(source, pid, d)
        coverage = g["covered_s"]
        if game_seconds is not None:
            # Validate the original stream first. Apply the same prefix to
            # every game trace, keeping the overlay and pan audit full length.
            start = d["qpc_window"][0]
            end = start + round(game_seconds * d["qpc_frequency"])
            g = renderer_stats(source, pid, dict(d, qpc_window=[start, end], elapsed_s=game_seconds))
        if (not seconds - .1 <= d["elapsed_s"] < seconds + 1
                or g["covered_s"] < (game_seconds or seconds) * .9 or cfg["sync_mode"] or not cfg["enabled"]
                or not cfg["local_motion"] or d["counters"]["npu_calls"] < 5
                or stages.get("request_age", {}).get("n", 0) < 5
                or stages["request_age"]["n"] != overlay["overlay_presents_ok"] - overlay["suppressed_edits"]
                or stages["request_to_map"]["n"] != stages["samples"]):
            raise ValueError(f"Incomplete Async run in {key}")
        current = (pid, d["resolution"], d["capture"]["actual"], d["effective_share_cpu"],
                   cfg["preset"], cfg["hdr_active"], cfg["native_mode"], cfg["boost"], cfg["surface_lock"],
                   "pan_audit" in stages, "long_gaps" in stages)
        if signature is not None and signature != current:
            raise ValueError(f"Game or player settings changed during {key}")
        signature = current
        motion = pan_coverage(stages, seconds) if "pan_audit" in stages else {}
        if require_pan and motion.get("pan_seconds") != seconds:
            raise ValueError(f"Insufficient motion evidence in {key}")
        trials.append(dict(arm=arm, key=key, original_coverage_s=coverage, game_coverage_s=g["covered_s"],
                           game_fps=g["fps"], game_p99=g["between_presents_ms"]["p99"],
                           game_max=g["worst_gap_ms"], game_over80=g["over_80_ms"], game_over100=g["over_100_ms"],
                           drops=g["dropped"], overlay_p99=overlay["overlay_gap_p99_ms"],
                           overlay_max=overlay["overlay_gap_max_ms"], overlay_over50=overlay["overlay_gaps_over_50ms"],
                           overlay_over80=overlay["overlay_gaps_over_80ms"], overlay_over100=overlay["overlay_gaps_over_100ms"],
                           request_age_p95=stages["request_age"]["p95"], readback_with_wait_p95=stages["request_to_map"]["p95"],
                           fresh_per_s=overlay["fresh_corrections_per_s"], cpu_cores=d["process_cpu"]["pct_of_wall"]/100,
                           suppressed_pct=100*overlay["suppressed_edits"]/overlay["overlay_presents_ok"],
                           **motion, **load_coverage(stages, arm in LOAD_MODES),
                           **gap_stats(stages, overlay),
                           **(post_redraw_stats(stages, arm) if arm in SERVICE or d.get("readback_budget")
                              or "redraw_copies" in stages else {}),
                           **(admission_stats(stages, arm) if admission_study else {}),
                           **{k:stages["ring"].get(k, 0) for k in ("gate_waits","gate_expired","gate_bursts",
                               "load_samples","load_moderate","load_heavy","load_entries","load_exits","gate_issued",
                               "gate_spikes","gate_backoffs","gate_skipped","window_refreshes","risk_entries",
                               "risk_frames","late_redraws","cooldown_wakes","recovery_releases","gate_bypassed")}))
    results = {}
    for arm in arms:
        group = [t for t in trials if t["arm"] == arm]
        result = {}
        for name in group[0]:
            if name in ("arm", "key"):
                continue
            fn = max if name.endswith("_max") else (
                sum if "_over" in name or name.startswith(("gate_", "pan_", "risk_", "load_", "admit_", "gaps_", "post_")) or name in ("drops","window_refreshes","late_redraws","cooldown_wakes","recovery_releases")
                else statistics.mean)
            result[name] = round(fn(t[name] for t in group), 3)
        results[arm] = result
    rejected = folder / "rejected.json"
    return dict(seconds=seconds, rounds=rounds, game_seconds=game_seconds or seconds,
                exploratory=game_seconds is not None or admission_study or readback_profile or bool((PROBED|SLOT_PROBES).intersection(arms)),
                admission_study=admission_study, readback_profile=readback_profile,
                schedules=results, trials=trials,
                rejected=json.loads(rejected.read_bytes()) if rejected.exists() else [])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folder", type=Path)
    parser.add_argument("--seconds", type=int, default=45)
    parser.add_argument("--rounds", type=int, default=2)
    parser.add_argument("--readback-profile", action="store_true", help="Require GPU timestamps on all schedules")
    parser.add_argument("--require-pan", action="store_true", help="Require evidence of horizontal motion in every second")
    parser.add_argument("--admission-study", action="store_true", help="Diagnostic comparison including recovered queue timeouts")
    parser.add_argument("--game-seconds", type=int, help="Exploratory only. Compare the first N seconds of each game trace")
    parser.add_argument("--arms", nargs="+", choices=tuple(MODES), default=["stall2","guard32","backoff32"])
    args = parser.parse_args()
    print(json.dumps(compare(args.folder, args.arms, args.seconds, args.rounds,
                             args.require_pan, args.game_seconds, args.admission_study, args.readback_profile), indent=2))
