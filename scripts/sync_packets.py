"""Join matched Sync draw timestamps, competing DxgKrnl packets and timed displays."""
import argparse
from bisect import bisect_left, bisect_right
from collections import defaultdict
import csv
import json
from pathlib import Path
import random
from statistics import mean

from scripts.async_duel_report import display_events
from scripts.dx12_packets import packet_spans, read_trace_extended, union_duration
from scripts.renderer_duel_report import dist


def packet_match(packets, starts, submit, call, first, last):
    # A matched draw has a single direct command list, after proxy completion.
    # Only accept a unique packet containing BOTH markers, including resumes.
    candidates = [p for p in packets[bisect_left(starts, submit):bisect_right(starts, call)]
                  if p["dispatch"]-.25 <= first <= last <= p["stop"]+.25]
    return candidates[0] if len(candidates) == 1 else None


def observations(folder, arm, game, warmup):
    def load(suffix):
        return json.loads((folder/(arm+suffix)).read_bytes())
    session = load(".json")
    hz = session["qpc_frequency"]
    start, _ = session["qpc_window"]
    epoch, end = session["wall_window_epoch_ms"]
    points = [x["ts"] for x in load(".rails.json") if epoch+warmup*1000 <= x["ts"] <= end-2000
              and {"SOC", "GPU", "NPU"} <= x["power_mw"].keys()]
    if len(points)<4 or max(b-a for a,b in zip(points,points[1:]))>1600:
        raise ValueError("Missing power window")
    lo, hi = [start+(p-epoch)*hz/1000 for p in (points[0],points[-1])]
    t = session["live_stages_ms"]["sync"]
    rows = [dict(zip(t["columns"],a,strict=True)) for a in t["events"]]
    if not session["sync_clock"] or not all(r["matched"] for r in rows):
        raise ValueError("Expected matched Sync clock trial")
    calls = [(round(r["call_ms"]*hz/1000), round(r["end_ms"]*hz/1000)) for r in rows]
    records = {}
    with (folder/(arm+".csv")).open(encoding="utf-8-sig",newline="") as f:
        shown, coverage = display_events(calls,csv.DictReader(f),hz,lo,hi,timed_records=records)
    if not shown or len(shown)!=coverage["expected"] or coverage["flagged"]:
        raise ValueError("Incomplete display sample")
    player = int(next(iter(records.values()))["pid"])
    if player == game:
        raise ValueError("Game and overlay must have separate processes")
    stamps = [r["call_ms"] for r in rows]
    seen = set()
    for q in session["hybrid"]["dx12_queue_ms"]:
        i = bisect_right(stamps,q[9])-1
        if i not in shown:
            continue
        r = rows[i]
        if i in seen or not r["ready_ms"] <= q[6] <= r["call_ms"] <= q[9] <= r["end_ms"]:
            raise ValueError("Ambiguous GPU clock")
        seen.add(i)
        if session.get("sync_phase") and (r["eligible_cpu_ms"]<=0 or r["phase_shift_ms"] not in (0,1,3,6)):
            raise ValueError("Invalid randomized phase")
        eligible = r.get("eligible_cpu_ms") or q[6]
        if not r["ready_ms"] <= eligible <= q[6] or not 0 < q[7] <= q[8]:
            raise ValueError("Invalid GPU timeline")
        yield dict(pid=player,hz=hz,arm=arm,index=i,submit=q[6],first=q[7],last=q[8],
                   call=r["call_ms"],source=r["source_ms"],eligible=eligible,
                   delay=r.get("phase_shift_ms",0),period=r.get("refresh_ms",0),
                   left=r.get("refresh_left_ms",0),shown=shown[i])
    if seen!=shown.keys():
        raise ValueError("Missing draw markers")


def competition(spans, begin, width, r, match):
    # The interval of interest ends at kernel dispatch, before shader work.
    # Do not sum DMA slices from overlapping contexts or count idle gaps on resume.
    a, b = match["queued"], match["dispatch"]
    ready = r["eligible"]
    slices = spans[bisect_left(begin,ready-width):bisect_right(begin,b)]
    rivals = [(max(x,a),min(y,b),q,x) for x,y,q,_ in slices if y>a and x<b]

    def duration(items):
        return union_duration((x,y) for x,y,_,_ in items)

    return dict(game=duration(rivals),
                older=duration(p for p in rivals if p[2]<a),
                newer=duration(p for p in rivals if p[2]>=a),
                underway=duration(p for p in rivals if p[3]<a),
                active_at_ready=any(x<=ready<y for x,y,_,_ in slices),
                passed=any(a<q<=x<y<=b for x,y,q,_ in slices))


def interval_gaps(spans, left, right):
    """Intervals with no recorded game DMA across any observed context."""
    cursor = left
    for x,y,_,_ in spans:
        if x>=right:
            break
        if x>cursor:
            yield cursor, x
        cursor = max(cursor, y)
    if cursor<right:
        yield cursor, right


def compare(frames, trace, game):
    hz, events, _, _ = read_trace_extended(trace)
    packets = defaultdict(list)
    for (pid,context,_), raw in events.items():
        p = packet_spans(raw)
        if p:
            packets[pid].append(dict(p,context=context))
    for group in packets.values():
        group.sort(key=lambda p:p["queued"])
    starts = {pid:[p["queued"] for p in group] for pid,group in packets.items()}
    if not packets.get(game):
        raise ValueError("No game packets")
    spans = sorted((a,b,p["queued"],p["context"]) for p in packets[game] for a,b,_ in p["spans"])
    begin = [s[0] for s in spans]
    width = max(b-a for a,b,_,_ in spans)
    pairs = []
    for r in frames:
        pid = r["pid"]
        if hz!=r["hz"] or pid not in starts:
            raise ValueError("No matching scheduler process or clock")
        match = packet_match(packets[pid],starts[pid],r["submit"],r["call"],r["first"],r["last"])
        if match is None:
            continue
        pairs.append(dict(r,context=match["context"],host=match["queued"]-r["submit"],
                          queue=match["dispatch"]-match["queued"],to_marker=r["first"]-match["dispatch"],
                          preemptions=match["preemptions"],**competition(spans,begin,width,r,match)))
    for arm in {r["arm"] for r in pairs}:
        group = [r for r in pairs if r["arm"] == arm]
        left, right = min(r["eligible"] for r in group), max(r["shown"] for r in group)
        gaps = [b-a for a,b in interval_gaps(spans[bisect_left(begin,left-width):], left, right)]
        stats = dict(span_ms=right-left,coverage=1-sum(gaps)/(right-left),gaps=len(gaps),
                     half_ms=sum(t>=.5 for t in gaps),one_ms=sum(t>=1 for t in gaps),
                     longest_ms=max(gaps,default=0))
        for r in group:
            r["game_coverage"] = stats
    return pairs


def describe(values):
    return dict(mean=round(mean(values),4),**dist(values))


def refresh_policy(frames, minimum=20):
    """Estimate signed cost relative to immediate draw, using held-out phase bins."""
    arms = sorted({r["arm"] for r in frames}, key=lambda s:int(s.split("-")[0]))
    if len(arms)!=4 or any(r["period"]<=0 or r["left"]<=0 for r in frames):
        return None
    schedules = [a.partition("-")[2] for a in arms]
    if schedules != schedules[::-1]:
        return None
    train, test = defaultdict(list), defaultdict(list)
    for r in frames:
        bucket = int((r["left"] % r["period"])*4/r["period"])
        table = train if r["arm"] in arms[:2] else test
        table[bucket,r["delay"]].append(r["shown"]-r["eligible"])
    choices = []
    for k in range(4):
        options = {d:mean(v) for (b,d),v in train.items() if b==k and len(v)>=minimum}
        if 0 not in options:
            return None
        choices.append(min(options, key=lambda d:(options[d],d)))

    def score(table):
        total, count = 0, 0
        for k, d in enumerate(choices):
            if not table[k,d] or not table[k,0]:
                return None
            n = sum(len(v) for (b,_),v in table.items() if b==k)
            total += n*(mean(table[k,d])-mean(table[k,0]))
            count += n
        return round(total/count,4)

    return dict(delay_ms=choices,train_delta_ms=score(train),reverse_delta_ms=score(test))


def block_cost(frames):
    """Use only complete randomized quartets. Bootstrap one-second clusters within each run."""
    blocks = defaultdict(dict)
    for r in frames:
        block = blocks[r["arm"],r["index"]//4]
        if r["delay"] in block:
            raise ValueError("Repeated phase in a randomized quartet")
        block[r["delay"]] = r
    groups = defaultdict(lambda:defaultdict(list))
    for (arm,_), block in sorted(blocks.items()):
        if len(block)<4:
            continue
        if set(block)!={0,1,3,6}:
            raise ValueError("Unexpected phase assignment")
        base = block[0]
        chunk = int(min(v["eligible"] for v in block.values())//1000)
        for delay in (1,3,6):
            row = block[delay]
            diff = (row["shown"]-row["eligible"])-(base["shown"]-base["eligible"])
            groups[delay][arm,chunk].append(diff)

    rng = random.Random(27)
    result = {}
    for delay, chunks in groups.items():
        runs = defaultdict(list)
        for (arm,_), values in chunks.items():
            runs[arm].append((sum(values),len(values)))
        def estimate(samples):
            sums, counts = zip(*samples)
            return round(sum(sums)/sum(counts),4)
        trials = sorted(estimate(pair for run in runs.values() for pair in rng.choices(run,k=len(run)))
                        for _ in range(2000))
        result[str(delay)] = dict(blocks=sum(map(len,chunks.values())),clusters=len(chunks),
            mean_ms=estimate(pair for run in runs.values() for pair in run),
            interval_ms=[trials[50],trials[1949]])
    return result


def summarize(frames, pairs):
    wait = lambda r:r["first"]-r["submit"]
    groups = {}
    for delay in sorted({f["delay"] for f in frames}):
        arm = [r for r in frames if r["delay"]==delay]
        groups[str(int(delay))] = dict(count=len(arm),
            shift=describe([r["submit"]-r["eligible"] for r in arm]),
            wait=describe([wait(r) for r in arm]),
            remaining=describe([r["shown"]-r["eligible"] for r in arm]),
            age=describe([r["shown"]-r["source"] for r in arm]))
    slow = [r for r in pairs if wait(r)>1000/30]
    result = dict(trials=groups,frames=len(frames),paired=len(pairs),
                  delayed=sum(wait(f)>1000/30 for f in frames),delayed_pairs=len(slow))
    if frames and all(r["arm"].partition("-")[2].startswith("phase") for r in frames):
        result["phase_policy"] = refresh_policy(frames)
        result["paired_cost"] = {"all":block_cost(frames)}
        for schedule in sorted({r["arm"].split("-",1)[1] for r in frames}):
            result["paired_cost"][schedule] = block_cost(
                [r for r in frames if r["arm"].split("-",1)[1]==schedule])
    if pairs:
        result["draw_ms"] = describe([r["last"]-r["first"] for r in pairs])
        result["active_at_ready"] = sum(r["active_at_ready"] for r in pairs)
        result["game_coverage"] = {r["arm"]:r["game_coverage"] for r in pairs}
    if slow:
        result["slow_ms"] = {key:describe([r[key] for r in slow])
                             for key in ("host","queue","to_marker","game","older","newer","underway")}
        queued = sum(r["queue"] for r in slow)
        result.update(preempted=sum(bool(r["preemptions"]) for r in slow),
                      queue_dominant=sum(r["queue"]>wait(r)/2 for r in slow),
                      later_game_slice_finished=sum(r["passed"] for r in slow),
                      later_game_ten_ms=sum(r["newer"]>=10 for r in slow),
                      game_overlap_fraction=sum(r["game"] for r in slow)/queued if queued else None)
    return result


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("folder",type=Path)
    folder = ap.parse_args().folder
    plan = json.loads((folder/"plan.json").read_bytes())
    arms = json.loads((folder/"summary.json").read_bytes())
    if plan.get("submit_order") and list(arms)!=[f"{i}-{v}" for i,v in enumerate(plan["submit_order"])]:
        raise ValueError("Incomplete trial sequence")
    frames = [f for arm in arms for f in observations(folder,arm,plan["pid"],plan["game_warmup"])]
    pairs = compare(frames,folder/"gpu.csv",plan["pid"])
    print(json.dumps(summarize(frames,pairs),indent=2))


if __name__=="__main__":
    main()
