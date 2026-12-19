"""Compare arrival, event and map timing with optional Windows thermal counters."""
import argparse
from bisect import bisect_right
import json
import math
from pathlib import Path
from statistics import mean, median

from scripts.pacing_report import compare
from scripts.presentation_modes import PROBED

COLUMNS = ["mapped_s", "arrival_to_map_ms", "submit_ms", "arrival_to_wake_ms", "map_ms",
           "soc_w", "npu_w", "qnn_ms", "power_age_ms", "thermal", "ac"]


def observations(session, pulse, counters):
    stages = session["live_stages_ms"]
    probe = stages["completion_probe"]
    rows = probe["events"]
    hz = session["qpc_frequency"]
    begin, end = session["qpc_window"]
    if (probe["columns"] != COLUMNS or len(rows) != stages["ring"]["consumed"]
            or not rows or pulse["frequency"] != hz or not begin < pulse["start"] < pulse["end"] < end
            or not 5 * hz <= pulse["end"] - pulse["start"] <= 6 * hz):
        raise ValueError("Incomplete copy samples or invalid stress window")
    times = [s["qpc"] for s in counters]
    if times != sorted(times):
        raise ValueError("Out-of-order thermal data")
    result = []
    watts = {}
    # The existing redraw log already pairs each copy with its own map.
    # Match the two clocks at map time. Never infer a match from row order.
    redraw_maps = sorted(end_s * 1000 + to_map for end_s, _, _, _, _, _, to_map, _
                         in stages.get("redraw_copies", {}).get("events", []) if to_map >= 0)
    for row in rows:
        t, wall, submit, wake, mapping, soc, npu, qnn, age, state, ac = row
        if (not all(map(math.isfinite, row)) or min(t, wall, submit, mapping) < 0
                or (wake != -1 and not 0 <= wake <= wall)):
            raise ValueError("Invalid completion timings")
        arrival = begin + (t - wall / 1000) * hz
        # Always match to the preceding sample. Discard stale readings and
        # never borrow one from another arm, even across short intervals.
        i = bisect_right(times, arrival) - 1
        sample = counters[i] if i >= 0 and times[i] >= begin and arrival-times[i] < 2*hz else {}
        limit = sample.get("_total/% performance limit")
        phase = "before" if arrival < pulse["start"] else "burst" if arrival < pulse["end"] else "after"
        match = bisect_right(redraw_maps, t*1000 + .01)
        redraw = match > 0 and abs(redraw_maps[match-1] - t*1000) <= .01
        result.append(dict(phase=phase, limit=limit, wall=wall, submit=submit, wake=wake, redraw=redraw,
                           mapping=mapping, qnn=qnn, thermal=state))
        # Repeated reads of one power sample are not independent readings.
        if 0 <= age < 3000 and soc > 0:
            watts[round(t * 1000 - age)] = soc
    return result, list(watts.values()), probe["power_deferrals"]


def stats(rows):
    slow = [r for r in rows if r["wall"] > 100]
    seen = [r for r in slow if r["wake"] >= 0]
    def med(values):
        return round(median(values), 3) if values else None
    return dict(copies=len(rows), over100=len(slow), witnessed=len(seen),
                slow_redraws=sum(r["redraw"] for r in slow),
                late_after_redraw=sum(r["redraw"] and r["wall"]-r["wake"] > 2 for r in seen),
                wake_over100=sum(r["wake"] > 100 for r in seen),
                after_wake_over2=sum(r["wall"]-r["wake"] > 2 for r in seen),
                slow_submit_ms=med([r["submit"] for r in slow]),
                slow_map_ms=med([r["mapping"] for r in slow]),
                slow_wake_ms=med([r["wake"] for r in seen]),
                slow_after_wake_ms=med([r["wall"]-r["wake"] for r in seen]),
                slow_qnn_ms=med([r["qnn"] for r in slow if r["qnn"] > 0]),
                usual_qnn_ms=med([r["qnn"] for r in rows if r["wall"] <= 100 and r["qnn"] > 0]))


def study(folder, arms, seconds, rounds, readback_profile=False, *, admission_study=False):
    if not set(arms) <= PROBED or "meter2" not in arms:
        raise ValueError("Use an instrumented control and instrumented candidates")
    report = compare(folder, arms, seconds, rounds, readback_profile=readback_profile,
                     admission_study=admission_study)
    path = folder / "thermal.jsonl"
    counters = [json.loads(line) for line in path.read_bytes().splitlines()] if path.exists() else []
    grouped = {name: [] for name in arms}
    powers = {name: [] for name in arms}
    energy = {name: [] for name in arms}
    deferrals = dict.fromkeys(arms, 0)
    intensity = set()
    for run in report["trials"]:
        key, name = run["key"], run["arm"]
        session = json.loads((folder / (key + ".json")).read_bytes())
        pulse = json.loads((folder / (key + ".pulse.json")).read_bytes())
        intensity.add(pulse["copies"])
        rows, power, delayed = observations(session, pulse, counters)
        grouped[name].extend(rows)
        powers[name].append(mean(power) if power else None)
        if power and run["fresh_per_s"] > 0:
            energy[name].append(mean(power)/run["fresh_per_s"])
        deferrals[name] += delayed
    if len(intensity) != 1:
        raise ValueError("Mismatched GPU bursts")
    for name, rows in grouped.items():
        report["schedules"][name].update(stats(rows), power_deferrals=deferrals[name],
            soc_w=round(mean(powers[name]), 3) if None not in powers[name] else None,
            gross_soc_j_per_fresh=round(mean(energy[name]), 3) if len(energy[name]) == rounds else None,
            phases={p: stats([r for r in rows if r["phase"] == p]) for p in ("before", "burst", "after")})
    all_rows = [row for group in grouped.values() for row in group]
    report["pooled"] = stats(all_rows)
    report["during_burst"] = stats([r for r in all_rows if r["phase"] == "burst"])
    report["outside_burst"] = stats([r for r in all_rows if r["phase"] != "burst"])
    report["processor_limits"] = {
        "below100": stats([r for r in all_rows if r["limit"] is not None and r["limit"] < 100]),
        "full": stats([r for r in all_rows if r["limit"] is not None and r["limit"] >= 100]),
        "unknown": stats([r for r in all_rows if r["limit"] is None])}
    return report


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folder", type=Path)
    parser.add_argument("--arms", nargs="+", default=["meter2", "split2", "eco2"])
    parser.add_argument("--seconds", type=int, default=20)
    parser.add_argument("--rounds", type=int, default=3)
    parser.add_argument("--readback-profile", action="store_true")
    parser.add_argument("--admission-study", action="store_true",
                        help="Retain and count recovered presentation timeouts for diagnosis only")
    args = parser.parse_args()
    print(json.dumps(study(args.folder, args.arms, args.seconds, args.rounds, args.readback_profile,
                           admission_study=args.admission_study), indent=2))
