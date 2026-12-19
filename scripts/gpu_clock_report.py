"""Join per-copy GPU markers, processor wake observations, node frequency and optional ETW DMA."""
import argparse
from bisect import bisect_left, bisect_right
from collections import Counter
import csv
import json
import math
from pathlib import Path
from statistics import median

from scripts.completion_report import COLUMNS
from scripts.scheduler_report import account, read_events, gpu_interval

MARKERS = ["submit_begin_ms", "submit_end_ms", "mapped_ms", "gpu_start", "gpu_end",
           "gpu_hz", "thread_id", "luid_low", "luid_high"]


def join(data, clocks, scheduler=None, presents=None):
    stages = data["live_stages_ms"]
    trace, probe = stages["copy_markers"], stages["completion_probe"]
    hz = data["qpc_frequency"]
    if not hz > 0 or not .02 <= clocks["period"] <= 1:
        raise ValueError("Invalid QPC frequency or sample period")
    if presents is not None and (len(presents)<2 or
            any(b<=a for a,b in zip(presents,presents[1:]))):
        raise ValueError("Incomplete or unordered game presents")
    lo, hi = (v*1000/hz for v in data["qpc_window"])
    if (clocks["qpc_frequency"] != hz or (scheduler and scheduler[0] != hz) or
            clocks["columns"] != ["start", "end", "low", "high", "hz", "max_hz"] or
            trace["columns"] != MARKERS or probe["columns"] != COLUMNS or
            stages["ring"]["fallback"] or stages["ring"]["consumed"] != len(trace["rows"])
            or not trace["rows"] or len(trace["rows"]) != len(probe["events"])):
        raise ValueError("Missing or inconsistent clock, marker or completion stream")
    adapter = tuple(trace["rows"][0][-2:])
    clock = [(end*1000/hz, rate, maximum)
             for start,end,low,high,rate,maximum in clocks["rows"]
             if (low,high)==adapter and 0<start<=end and rate>0 and maximum>0]
    if not clock or clock != sorted(clock) or len({x[2] for x in clock}) != 1:
        raise ValueError("Missing or unordered samples for capture adapter")
    stamps = [r[0] for r in clock]

    def rate_at(t):
        i = bisect_right(stamps,t)-1
        if i < 0 or t-stamps[i] > 2*clocks["period"]*1000:
            return None
        return clock[i][1]/1e6

    lower, upper = -math.inf, math.inf
    rates = set()
    result = []
    for marker, event in zip(trace["rows"], probe["events"], strict=True):
        begin, end, mapped, first, last, freq, tid, low, high = marker
        elapsed, wall, submit, wake, mapping = event[:5]
        if (not all(map(math.isfinite, marker+event)) or
                not lo <= begin <= end <= mapped <= hi+.1 or (low,high)!=adapter or
                abs((mapped-lo)-elapsed*1000)>.1 or abs(end-begin-submit)>.01 or
                (wake != -1 and not 0<=wake<=wall) or not 0<=mapping<=wall):
            raise ValueError("Inconsistent copy timing or adapter")
        observed = mapped-wall+wake if wake>=0 else mapped
        row = dict(wall=wall, submit=submit, mhz=rate_at(begin), completion_mhz=rate_at(observed),
                   maximum_mhz=clock[0][2]/1e6,
                   wake_to_map=wall-wake if wake>=0 else None, marker=None, packet=None)
        if freq:
            if freq<0 or not 0<first<=last:
                raise ValueError("Invalid GPU markers")
            rates.add(freq)
            # Assuming a stable timestamp domain within this session, the
            # pre-copy marker cannot execute before submission, and the last
            # marker cannot execute after observed completion.
            lower=max(lower,begin-first*1000/freq)
            upper=min(upper,observed-last*1000/freq)
            row["marker"]=first*1000/freq-begin
        if scheduler:
            switches=scheduler[1].get((trace["pid"],tid),[])
            if switches and switches[0][0]<=begin<mapped<=switches[-1][0]:
                # These are CPU intervals overlapping the DMA timeline,
                # not additive components of the GPU queue delay.
                cpu=account(switches,begin,mapped)
                row.update(cpu_wake_ms=cpu["wake"], cpu_blocked_ms=cpu["blocked"],
                           cpu_preempted_ms=cpu["preempted"], cpu_unknown_ms=cpu["unknown"])
            events=scheduler[2].get((trace["pid"],tid),[])
            # Reject ambiguous bursts of packets. Do not infer a dispatch
            # from a CPU timestamp or a nearby packet on another thread.
            i=bisect_left(events,(begin,))
            if i<len(events) and (i+1==len(events) or events[i+1][0]>=end):
                packet=gpu_interval(events,begin,end,observed)
                if packet:
                    issued,dispatch=events[i][:2]
                    packet["dispatch_mhz"]=rate_at(dispatch)
                    # Count game Present starts in (issued, dispatch]. A trace
                    # edge cannot establish how many starts we missed.
                    if presents and presents[0]<=issued<=dispatch<=presents[-1]:
                        packet["presents"]=bisect_right(presents,dispatch)-bisect_right(presents,issued)
                    row["packet"]=packet
        result.append(row)
    if scheduler and not any(r["packet"] for r in result):
        raise ValueError("No matching DMA packets in scheduler trace")
    # An empty intersection means a clock change, disjoint domains or
    # broken timestamps. Preserve the independent ETW and node data.
    valid = len(rates)==1 and 0<=upper-lower<=5
    for row in result:
        first=row.pop("marker")
        if valid and first is not None:
            row["to_marker_min"]=first+lower
            row["to_marker_max"]=first+upper
            row["after_marker_max"]=row["wall"]-row["to_marker_min"]
    return result


def summarize(rows):
    def med(key, values):
        valid = [r[key] for r in values if r.get(key) is not None]
        return round(median(valid),3) if valid else None
    packets = [r["packet"] for r in rows if r["packet"]]
    spans = Counter(p["presents"] for p in packets if "presents" in p)
    return dict(n=len(rows), clocked=sum(r["mhz"] is not None for r in rows),
                max_at_both=sum(r["mhz"]==r["completion_mhz"]==r["maximum_mhz"] for r in rows),
                witnessed=sum(r["wake_to_map"] is not None for r in rows),
                presents_while_queued=dict(sorted(spans.items())),
                max_at_dispatch=sum(r["packet"] is not None and
                                    r["packet"]["dispatch_mhz"]==r["maximum_mhz"] for r in rows),
                matched_cpu=sum("cpu_wake_ms" in r for r in rows),
                markers=sum("to_marker_min" in r for r in rows),
                **{key:med(key,rows) for key in ("wall","submit","mhz","completion_mhz",
                           "to_marker_min","to_marker_max","after_marker_max","wake_to_map",
                           "cpu_wake_ms","cpu_blocked_ms","cpu_preempted_ms","cpu_unknown_ms")},
                matched_dma=len(packets), clocked_dma=sum(p["dispatch_mhz"] is not None for p in packets),
                **{key:med(key,packets) for key in
                                          ("queue_to_dma","dma_span","after_retire","dispatch_mhz")})


def load_session(path, scheduler=None, game_pid=None):
    clock = path.with_suffix(".clock.json")
    if not clock.exists():
        clock = path.parent / "clock.json"
    data=json.loads(path.read_bytes())
    presents=None
    if game_pid is not None:
        from scripts.qnn_game_trace import renderer_stats
        if not scheduler:
            raise ValueError("Game cadence needs matching scheduler events")
        source=path.with_suffix(".csv")
        renderer_stats(source,game_pid,data)
        lo,hi=data["qpc_window"]
        with source.open(encoding="utf-8-sig",newline="") as stream:
            presents=[t*1000/data["qpc_frequency"] for r in csv.DictReader(stream)
                      if lo<=(t:=int(r["present_start_qpc"]))<=hi]
    return join(data,json.loads(clock.read_bytes()),scheduler,presents)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("logs", nargs="+", type=Path)
    parser.add_argument("--events", type=Path)
    parser.add_argument("--game-pid", type=int, help="Join the validated game Present stream to DMA dispatch")
    parser.add_argument("--slow-ms", type=float, default=45)
    args = parser.parse_args()
    if not math.isfinite(args.slow_ms) or args.slow_ms<=0:
        parser.error("Use a positive stall threshold")
    scheduler = read_events(args.events) if args.events else None
    rows = [r for path in args.logs for r in load_session(path,scheduler,args.game_pid)]
    print(json.dumps(dict(all=summarize(rows),
                          slow=summarize([r for r in rows if r["wall"]>=args.slow_ms]),
                          over100=summarize([r for r in rows if r["wall"]>100])),indent=2))
