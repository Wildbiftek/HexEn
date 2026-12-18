"""Check load transitions using both the game's QPC timestamps and HexEn's capture clock."""
import argparse
import json
from pathlib import Path

from scripts.pacing_report import compare, load_coverage
from scripts.qnn_game_trace import renderer_stats
from scripts.presentation_modes import LOAD_MODES, trial_order


def sustained(events, heavy):
    """Require at least half a second of contiguous observations."""
    start = previous = None
    count = 0
    for elapsed, _, _, state in events:
        if (state == 2) != heavy:
            start = previous = None
            count = 0
            continue
        if previous is None or elapsed - previous > .25:
            start, count = elapsed, 0
        previous = elapsed
        count += 1
        if count >= 6 and elapsed - start >= .5:
            return True
    return False


def cycle(phases):
    before, stress, after = (phases[k] for k in ("before", "stress", "after"))
    return (all(p["sustained"] for p in phases.values())
            and stress["fps"] <= .9 * min(before["fps"], after["fps"])
            and after["fps"] >= .9 * before["fps"])


def phase_stats(path, pid, session, pulse):
    freq = session["qpc_frequency"]
    lo, hi = session["qpc_window"]
    start, end = pulse["start"], pulse["end"]
    if (freq != pulse["frequency"] or not 1 <= pulse["copies"] <= 96 or pulse["batches"] < 5
            or not lo+3*freq < start < end < hi-3*freq or not 5*freq <= end-start <= 6*freq):
        raise ValueError("Unmatched GPU pulse")
    stages = session["live_stages_ms"]
    load_coverage(stages, session["gate_load"])
    events = stages["capture_load"]["events"]
    # Keep only the interiors of each phase. Leave two seconds for draining
    # and the 24-sample history to clear after the competing queue stops.
    windows = (("before", max(lo+freq, start-5*freq), start),
               ("stress", start+freq//4, end-freq//4),
               ("after", end+2*freq, min(hi, end+7*freq)))
    result = {}
    for name, a, b in windows:
        clip = dict(session, qpc_window=[a,b], elapsed_s=(b-a)/freq)
        game = renderer_stats(path, pid, clip)
        if game["covered_s"] < .9 * clip["elapsed_s"]:
            raise ValueError("Insufficient game timing in " + name)
        samples = [e for e in events if (a-lo)/freq <= e[0] < (b-lo)/freq]
        if not samples:
            raise ValueError("Missing captures in " + name)
        result[name] = dict(fps=game["fps"], game_p99=game["between_presents_ms"]["p99"],
                            worst=game["worst_gap_ms"], over80=game["over_80_ms"],
                            n=len(samples), heavy=sum(e[3]==2 for e in samples),
                            waits=sum(e[2]>0 for e in samples),
                            sustained=sustained(samples, name=="stress"))
        # Older logs have aggregate admission counters only. Never infer the
        # timing of an old timeout from the nearest delayed capture.
        if "admission_slow" in stages:
            waits = [row for row in stages["admission_slow"]["events"] if (a-lo)/freq <= row[0] < (b-lo)/freq]
            result[name]["admission"] = dict(
                timeouts=sum(row[4] for row in waits),
                slow_before_capture=sum(not row[2] and row[1]>=8 for row in waits),
                slow_before_upload=sum(row[2] and row[1]>=8 for row in waits),
                slow_after_redraw=sum(row[3] and row[1]>=8 for row in waits))
    return result


def decide(control, trial, cycles, clean):
    """Fixed checks. An incomplete or invalid run cannot qualify for promotion."""
    failed = []
    if not clean:
        failed.append("Incomplete or interrupted comparison")
    if min(cycles) < 2:
        failed.append("Insufficient confirmed transitions")
    if trial["fresh_per_s"] < 1.05 * control["fresh_per_s"]:
        failed.append("Fresh correction gain below 5%")
    for field in ("game_p99", "overlay_p99", "request_age_p95", "game_max", "overlay_max"):
        if trial[field] > 1.03 * control[field]:
            failed.append(field + " regressed over 3%")
    for field in ("drops", "game_over80", "game_over100", "overlay_over80", "overlay_over100"):
        if trial[field] > control[field]:
            failed.append("Increase in " + field)
    if not trial["gate_waits"]:
        failed.append("Adaptive waits never exercised")
    return failed


def evaluate(folder, candidate, seconds, rounds):
    arms = ["stall2", candidate]
    if candidate not in LOAD_MODES or rounds < 2 or seconds < 19:
        raise ValueError("Need two or more complete rounds of a supported adaptive schedule")
    rows = json.loads((folder / "summary.json").read_bytes())
    order = [(i, arm) for i in range(rounds) for arm in trial_order(arms, i)]
    if len(rows) != len(order):
        raise ValueError("Incomplete pulse series")
    copies, trials, invalid = set(), [], []
    for entry, (index, arm) in zip(rows, order):
        key = f"{index}-{arm}"
        if entry["key"] != key or entry["arm"] != arm:
            raise ValueError("Unexpected trial order")
        session = json.loads((folder / (key + ".json")).read_bytes())
        pulse = json.loads((folder / (key + ".pulse.json")).read_bytes())
        copies.add(pulse["copies"])
        source = folder / (key + ".csv")
        pid = entry["renderer"]["pid"]
        game = renderer_stats(source, pid, session)
        stages, overall = session["live_stages_ms"], session["overall"]
        phases = phase_stats(source, pid, session, pulse)
        admission = stages["admission"]
        if admission["timeouts"] or admission["fallback"] or entry.get("admission_failure"):
            invalid.append(key + " presentation fallback")
        if session["capture"]["retries"] or session["capture"]["actual"] != "Window WGC":
            invalid.append(key + " capture changed")
        trials.append(dict(arm=arm, key=key, phases=phases, cycle=cycle(phases),
                           timeouts=admission["timeouts"], game_p99=game["between_presents_ms"]["p99"],
                           game_max=game["worst_gap_ms"], drops=game["dropped"],
                           overlay_p99=overall["overlay_gap_p99_ms"], overlay_max=overall["overlay_gap_max_ms"],
                           fresh_per_s=overall["fresh_corrections_per_s"],
                           request_age_p95=stages["request_age"]["p95"], gate_waits=stages["ring"]["gate_waits"],
                           heavy_extensions=stages["ring"].get("heavy_extensions", 0),
                           heavy_completions=stages["ring"].get("heavy_completions", 0)))
    if len(copies) != 1:
        invalid.append("Different GPU workload sizes")
    if candidate=="load48" and not any(t["heavy_extensions"] for t in trials if t["arm"]==candidate):
        invalid.append("Heavy-load extension never exercised")
    cycles = {arm: sum(t["cycle"] for t in trials if t["arm"] == arm) for arm in arms}
    # Always replay the ordinary checks, including admission and full coverage.
    # Diagnostics from failed trials remain visible but cannot be promoted.
    schedules = None
    try:
        report = compare(folder, arms, seconds, rounds)
    except ValueError as exc:
        invalid.append(str(exc))
        if min(cycles.values()) < 2:
            invalid.append("Insufficient confirmed transitions")
    else:
        schedules = report["schedules"]
        if report["rejected"]:
            invalid.append("Rejected trial in comparison")
        invalid.extend(decide(schedules["stall2"], schedules[candidate], cycles.values(), not invalid))
    return dict(promote=not invalid, reasons=invalid, cycles=cycles, copies=sorted(copies),
                schedules=schedules, trials=trials)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folder", type=Path)
    parser.add_argument("--candidate", choices=sorted(LOAD_MODES), default="load32")
    parser.add_argument("--seconds", type=int, default=21)
    parser.add_argument("--rounds", type=int, default=2)
    args = parser.parse_args()
    print(json.dumps(evaluate(args.folder, args.candidate, args.seconds, args.rounds), indent=2))
