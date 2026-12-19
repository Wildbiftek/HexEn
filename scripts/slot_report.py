"""Separate late presentation slots from waiting for data in a paired game study."""
import argparse
from bisect import bisect_left
import json
import math
from pathlib import Path
from statistics import mean, median

from scripts.pacing_report import compare
from scripts.presentation_modes import MODES, trial_order, verify

COLUMNS = ["end_s", "gap", "available", "compose", "need", "upload", "published",
           "mapped", "redraw", "fresh"]
JOBS = ["input","source","queued","started","published","taken",
        "first_begin","first_end","second_begin","second_end"]


def inference_overlap(session, target_qpc_s=None, gap_ms=100):
    """Intersect observed QNN host-call intervals with actual DXGI slot windows.

    Only jobs taken by the display thread are observed. Missing or skipped
    passes contribute no work. A call may span more than one presentation.
    """
    trace = session["live_stages_ms"]["slot_jobs"]
    slots = list(samples(session))
    origin = trace["origin"]
    if (not math.isfinite(origin) or origin<=0 or trace["columns"]!=JOBS or
            len(trace["rows"]) != len(slots)):
        raise ValueError("Inconsistent inference/slot streams")
    windows, ends, calls = [], [], []
    observed_jobs = published_in_time = 0
    long_inputs = 0
    before_input = until_map = after_map = 0.
    if target_qpc_s is not None:
        returns = [t * 1000 for t in target_qpc_s]
        if (len(returns) < 2 or not all(map(math.isfinite, returns)) or
                any(a >= b for a,b in zip(returns, returns[1:]))):
            raise ValueError("Invalid target Present clock")
        target_stall_ms = 0.
        stalled_inputs = 0
    inputs = {}
    for row, job in zip(slots,trace["rows"],strict=True):
        stamp, source, queued, started, published, taken, b1, e1, b2, e2 = job
        if not all(math.isfinite(v) for v in job):
            raise ValueError("Non-finite job timestamp")
        end = origin + row["end_s"]*1000
        base = end - row["gap"]
        ends.append(end)
        windows.append((base,base+row["available"],base+row["need"],base+row["compose"]))
        if stamp:
            if stamp in inputs or stamp > end:
                raise ValueError("Invalid capture stamp")
            inputs[stamp] = len(ends)-1
            if row["gap"] > gap_ms and row["mapped"] != -1:
                # A readback may already be in flight at the preceding Present.
                # Attribute only the portion inside this presentation gap.
                mapped = base + row["mapped"]
                if mapped < stamp - .01 or mapped > end + .01:
                    raise ValueError("Invalid input to map interval")
                arrival = max(base, stamp)
                mapped = min(end, max(arrival, mapped))
                long_inputs += 1
                before_input += arrival - base
                until_map += mapped - arrival
                after_map += end - mapped
                if target_qpc_s is not None and arrival > base:
                    # A Present return is a host event, not a display timestamp.
                    if returns[0] > base or returns[-1] < arrival:
                        raise ValueError("Target clock does not cover capture gap")
                    j = max(1, bisect_left(returns, base))
                    overlap = 0.
                    while j < len(returns) and returns[j-1] < arrival:
                        if returns[j] - returns[j-1] > gap_ms:
                            overlap += min(arrival, returns[j]) - max(base, returns[j-1])
                        j += 1
                    target_stall_ms += overlap
                    stalled_inputs += overlap > 0
        if not (b1 or e1 or b2 or e2):
            continue
        if not 0 < source <= queued <= started <= published <= taken <= end+.01:
            raise ValueError("Out-of-order inference")
        owner = inputs.get(source)
        if owner is not None and slots[owner]["available"] >= 0:
            observed_jobs += 1
            published_in_time += published <= windows[owner][1]
        last = started
        for begin, finish in ((b1,e1),(b2,e2)):
            if not begin and not finish:
                continue
            if not last<=begin<=finish<=published or (calls and calls[-1][1]>begin):
                raise ValueError("Invalid graph interval")
            calls.append((begin,finish,owner))
            last = finish
    if not calls:
        raise ValueError("No measured QNN calls")
    busy = late = composition = own = 0.
    hit = late_hit = 0
    for start,finish,owner in calls:
        i = bisect_left(ends,start)
        overlap = blocked = 0.
        while i<len(windows) and windows[i][0]<finish:
            base,available,need,compose = windows[i]
            work = max(0.,min(finish,available)-max(start,base))
            overlap += work
            if i==owner:
                own += work
            blocked += max(0.,min(finish,available)-max(start,need))
            composition += max(0.,min(finish,need)-max(start,compose))
            i += 1
        hit += overlap>0
        late_hit += blocked>0
        busy += overlap
        late += blocked
    return dict(calls=len(calls), matched=sum(owner is not None for _,_,owner in calls),
                **(dict(target_stall_ms=target_stall_ms, stalled_inputs=stalled_inputs)
                   if target_qpc_s is not None else {}),
                observed_jobs=observed_jobs, published_by_own_slot=published_in_time,
                long_inputs=long_inputs, long_before_input_ms=before_input,
                long_until_map_ms=until_map, long_after_map_ms=after_map,
                late_slot_ms=sum(row.get("late", 0) for row in slots),
                qnn_ms=sum(end-start for start,end,_ in calls), slot_calls=hit,
                busy_ms=busy, own_slot_ms=own, late_calls=late_hit, late_ms=late,
                composition_ms=composition, slots_unknown=sum(r["available"]<0 for r in slots))


def samples(session):
    trace = session["live_stages_ms"]["slot_timing"]
    if trace["columns"] != COLUMNS or not session["slot_probe"]:
        raise ValueError("Wrong slot timing schema or missing observer")
    raw = trace["rows"]
    if len(raw) != session["overall"]["overlay_presents_ok"] - 1 or len(raw) < 5:
        raise ValueError("Incomplete slot trace")
    prior = None
    for values in raw:
        row = dict(zip(COLUMNS, values, strict=True))
        if (not all(math.isfinite(n) for n in values[:8]) or
                not 0 <= row["compose"] <= row["need"] <= row["upload"] <= row["gap"] or
                not (row["available"] == -1 or 0 <= row["available"] <= row["upload"]) or
                type(row["redraw"]) is not bool or type(row["fresh"]) is not bool):
            raise ValueError("Inconsistent slot timing")
        if prior and abs((row["end_s"]-prior["end_s"])*1000-row["gap"]) > .01:
            raise ValueError("Discontinuous presentation history")
        row["following"] = bool(prior and prior["redraw"])
        row["wait"] = row["upload"]-row["need"]
        if row["available"] >= 0:
            row["late"] = max(0, row["available"]-row["need"])
            row["early"] = max(0, row["need"]-row["available"])
        if row["fresh"] and row["published"] != -1:
            row["delivery"] = row["gap"]-row["published"]
        yield row
        prior = row


def describe(rows):
    def typical(name):
        subset = [row[name] for row in rows if name in row]
        return round(median(subset), 3) if subset else None

    return dict(n=len(rows), fresh=sum(r["fresh"] for r in rows),
                ready_by_compose=sum(0 <= r["available"] <= r["compose"] for r in rows),
                over80=sum(r["gap"] > 80 for r in rows),
                over100=sum(r["gap"] > 100 for r in rows),
                unknown=sum("late" not in r for r in rows),
                late8=sum(r.get("late", 0) >= 8 for r in rows),
                early8=sum(r.get("early", 0) >= 8 for r in rows),
                waited8=sum(r["wait"] >= 8 for r in rows),
                **{name+"_median_ms": typical(name) for name in
                   ("gap", "available", "need", "upload", "wait", "delivery")})


def synthetic(folder, gap_ms=100):
    """Check paired DX11 trials and distinguish synthetic from game timing."""
    summary = json.loads((folder/"summary.json").read_bytes())
    groups = summary["samples"]
    arms = list(groups)
    traced = arms == ["watch2","flow_watch2"]
    if not traced and arms != ["service2","flow2"]:
        raise ValueError("Expected matching baseline and inference overlap arms")
    rounds = len(groups[arms[0]])
    if rounds < 2 or len(groups[arms[1]]) != rounds or len(set(summary["players"].values()))!=1:
        raise ValueError("Need complete pairs from the same player")
    previous = 0
    settings = set()
    sessions = {arm:[] for arm in arms}
    targets = {arm:[] for arm in arms}
    for n in range(rounds):
        for arm in trial_order(arms,n):
            path = folder / f"{n}-{arm}.json"
            d = json.loads(path.read_bytes())
            verify(d,*MODES[arm],arm)
            lo,hi = d["qpc_window"]
            if not previous < lo < hi or not summary["seconds"]-.1 <= d["elapsed_s"] < summary["seconds"]+1:
                raise ValueError("Bad trial order or duration")
            previous = hi
            pulse = path.with_suffix(".pulse.json")
            pressure = (0,0)
            if pulse.exists():
                meta = json.loads(pulse.read_bytes())
                if (not lo<meta["start"]<meta["end"]<hi or meta["frequency"]!=d["qpc_frequency"]
                        or meta["batches"]<=0 or not 5<=(meta["end"]-meta["start"])/meta["frequency"]<=6):
                    raise ValueError("Invalid pressure window")
                pressure = meta["copies"], meta.get("dispatches",0)
            cfg = d["config"]
            settings.add((d["capture"]["actual"],tuple(d["resolution"]),cfg["preset"],cfg["local_motion"],
                          cfg["hdr_active"],d["share_cpu"],pressure))
            if not cfg["enabled"] or cfg["sync_mode"] or d["counters"]["npu_calls"]<5:
                raise ValueError("Inactive or incorrect player mode")
            sessions[arm].append(d)
            target = path.with_suffix(".target.json")
            if traced and target.exists():
                targets[arm].append(json.loads(target.read_bytes())["present_qpc_s"])
    if len(settings)!=1:
        raise ValueError("Inconsistent player, scene or pressure settings")
    if any(targets.values()) and any(len(t)!=rounds for t in targets.values()):
        raise ValueError("Incomplete target clock coverage")
    result = dict(scene=summary["scene"],seconds=summary["seconds"],rounds=rounds,gap_ms=gap_ms,
                  settings=settings.pop(),schedules={})
    for arm,group in groups.items():
        runs = sessions[arm]
        stats = {k:round(mean(row[k] for row in group),3) for k in
                 ("target_fps","target_p99","readback_p95","request_age_p95",
                  "overlay_gap_p99_ms","fresh_corrections_per_s","cpu_cores")}
        for k in ("overlay_gaps_over_50ms","overlay_gaps_over_80ms","overlay_gaps_over_100ms"):
            stats[k] = sum(d["overall"][k] for d in runs)
        for k in ("immediate_checks","immediate_busy","timeouts","joins"):
            stats[k] = sum(d["live_stages_ms"]["admission"].get(k,0) for d in runs)
        if traced:
            measurements=[inference_overlap(d, targets[arm][i] if targets[arm] else None, gap_ms)
                          for i,d in enumerate(runs)]
            stats["inference"]={key:round(sum(r[key] for r in measurements),3) for key in measurements[0]}
            stats["long"]=describe([r for d in runs for r in samples(d) if r["gap"]>gap_ms])
        result["schedules"][arm]=stats
    return result


def study(folder, rounds, seconds, admission_study=False, candidate="fresh_watch2"):
    arms = ["watch2", candidate]
    result = compare(folder, arms, seconds, rounds, admission_study=admission_study)
    for arm in arms:
        rows = []
        deferred = 0
        overlaps = []
        for trial in result["trials"]:
            if trial["arm"] != arm:
                continue
            path = folder / (trial["key"] + ".json")
            session = json.loads(path.read_bytes())
            rows.extend(samples(session))
            if "slot_jobs" in session["live_stages_ms"]:
                overlaps.append(inference_overlap(session))
            deferred += session["live_stages_ms"]["ring"]["redraws_deferred"]
        result["schedules"][arm]["slots"] = dict(
            all=describe(rows), redraw=describe([r for r in rows if r["redraw"]]),
            following=describe([r for r in rows if r["following"]]),
            fresh_capture=describe([r for r in rows if r["fresh"] and not r["redraw"]]),
            long=describe([r for r in rows if r["gap"] > 80]), deferred=deferred)
        if overlaps or candidate=="flow_watch2":
            if len(overlaps)!=rounds:
                raise ValueError("Incomplete inference timing coverage")
            result["schedules"][arm]["inference"] = {
                key:round(sum(r[key] for r in overlaps),3) for key in overlaps[0]}
    return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folder", type=Path)
    parser.add_argument("--synthetic",action="store_true",help="Compare a paired pace_dx11 inference overlap series")
    parser.add_argument("--gap-ms",type=int,choices=[50,80,100],help="Synthetic overlay and target gap threshold")
    parser.add_argument("--rounds", type=int, default=2)
    parser.add_argument("--seconds", type=int, default=20)
    parser.add_argument("--admission-study", action="store_true")
    parser.add_argument("--candidate", choices=["fresh_watch2", "join_watch2","flow_watch2"], default="fresh_watch2")
    args = parser.parse_args()
    if args.gap_ms and not args.synthetic:
        parser.error("--gap-ms requires --synthetic")
    report = synthetic(args.folder, args.gap_ms or 100) if args.synthetic else study(
        args.folder, args.rounds, args.seconds, args.admission_study, args.candidate)
    print(json.dumps(report, indent=2))
