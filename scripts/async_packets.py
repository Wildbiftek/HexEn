"""Join calibrated Vulkan submissions with bounded, PID-filtered DxgKrnl packets."""
import argparse
from bisect import bisect_left, bisect_right
from collections import defaultdict
import csv
import json
from pathlib import Path

from scripts.async_duel_report import gpu_stages, fence_stages, display_events
from scripts.dx12_packets import read_trace, packet_spans, union_duration
from scripts.dx12_residence import dist


def candidates(packets, starts, submit, limit, first, last, error):
    """Packets queued in the CPU bracket containing both markers."""
    if not 0 < submit <= limit or not submit-error <= first <= last or not 0 <= error < .25:
        raise ValueError("Invalid submission bracket")
    matches=[]
    for packet in packets[bisect_left(starts,submit):bisect_right(starts,limit)]:
        # A packet can be interrupted and resumed. Do not match a marker
        # solely because it falls in the gap between those two slices.
        if all(any(a-error <= t <= b+error for a,b,_ in packet["spans"]) for t in (first,last)):
            matches.append(packet)
    return matches


def match_packet(packets, starts, submit, limit, first, last, error):
    matches=candidates(packets,starts,submit,limit,first,last,error)
    return matches[0] if len(matches)==1 else None


def bounds(options,total):
    # A queue-present packet can overlap a draw in the same API bracket.
    # Keep the min and max across candidates, never select the closest.
    result=dict(matched=len(options),total=total,ambiguous=sum(len(x)>1 for x in options),
                qualified=total>=20 and len(options)>=.95*total)
    for metric in ("queue_to_dispatch","dispatch_to_marker","queue_after_dependency"):
        result[metric]={label:dist(op(row[metric] for row in choices) for choices in options)
                        for label,op in (("min",min),("max",max))}
    return result


def measure(packet, submit, first, last, dependency, rivals):
    enqueue=packet["queued"]
    dispatch=packet["dispatch"]
    stop=packet["stop"]
    relevant=[p for p in rivals if p["queued"]<first and p["stop"]>submit]
    def busy(a,b):
        return union_duration((max(a,x),min(b,y)) for p in relevant for x,y,_ in p["spans"])
    # Time overlaps measure recorded DMA intervals, not exclusive occupancy.
    return dict(submit_to_queue=enqueue-submit, queue_to_dispatch=dispatch-enqueue,
                dispatch_to_marker=first-dispatch, submit_to_marker=first-submit,
                marker_span=last-first, marker_to_stop=stop-last,
                queue_after_dependency=max(0,dispatch-max(enqueue,dependency)),
                start_after_dependency=max(0,first-max(submit,dependency)),
                game_during_queue=busy(enqueue,dispatch),
                game_during_start=busy(submit,first),
                game_after_dispatch=busy(dispatch,first),
                preemptions=packet["preemptions"],
                later_game_first=int(any(p["queued"]>enqueue and p["dispatch"]<dispatch
                                         for p in relevant)))


def describe(rows,total):
    result=dict(matched=len(rows),total=total,qualified=total>=20 and len(rows)>=.95*total)
    if rows:
        result["ms"]={k:dist(r[k] for r in rows) for k in rows[0]
                      if k not in ("preemptions","later_game_first")}
        result["preemptions"]=sum(r["preemptions"] for r in rows)
        result["later_game_first"]=sum(r["later_game_first"] for r in rows)
    return result


def correlate(path, game, frequency, packets):
    session=json.loads(path.read_bytes())
    if (session["qpc_frequency"]!=frequency or not session["vk_zero"] or not session["vk_host"]
            or session["vk_lane"]!=2 or session["hybrid"]["local_copies"]
            or session["hybrid_check"] or session["hybrid"]["vulkan_failed"] or session["vk_batch"]):
        raise ValueError("Expected live direct host-copy timestamps on the scheduler clock")
    with path.with_suffix(".csv").open(encoding="utf-8-sig",newline="") as f:
        trace=list(csv.DictReader(f))
    pids={int(e["pid"]) for e in trace}
    if len(pids)!=1 or game in pids:
        raise ValueError("Ambiguous player PID")
    player=pids.pop()
    ours=packets.get(player,[])
    starts=[p["queued"] for p in ours]
    lo,hi=session["qpc_window"]
    scale=1000/frequency
    rivals=[p for p in packets.get(game,[]) if p["stop"]>=lo*scale and p["queued"]<=hi*scale]
    h=session["hybrid"]
    calls=h["api_calls"]
    clocks=sorted(h["vk_clocks"])
    displayed,quality=display_events(calls,trace,frequency,lo,hi)
    gpu_stages(clocks,calls,frequency,lo,hi,displayed)
    fence=fence_stages(h["vk_direct"]["fence"],clocks,calls,frequency,lo,hi)
    result=dict(game_packets=len(rivals),player_packets=len(ours),display=quality,
                ready=fence["ready"],frames=fence["samples"])
    for name in ("proxy","draw"):
        matched=[]
        options=[]
        total=slow=0
        for i,((begin,end),row) in enumerate(zip(calls,clocks)):
            if not lo<=begin<hi:
                continue
            _,proxy,draw,error,p0,p1,d0,d1=row
            if name=="proxy":
                submit,limit,first,last=proxy,draw,p0,p1
                dep=clocks[i-1][7] if i else 0
            else:
                submit,limit,first,last=draw,end*scale,d0,d1
                dep=p1
            total+=1
            slow+=first-submit>=20
            choices=[measure(item,submit,first,last,dep,rivals)
                     for item in candidates(ours,starts,submit,limit,first,last,error)]
            if choices:
                options.append(choices)
            if len(choices)==1:
                matched.append(choices[0])
        result[name]=describe(matched,total)
        result[name]["bounds"]=bounds(options,total)
        result[name]["slow_bounds"]=bounds([c for c in options if c[0]["submit_to_marker"]>=20],slow)
        result[name]["slow"]=describe([r for r in matched if r["submit_to_marker"]>=20],slow)
    return result


def analyze(folder):
    plan=json.loads((folder/"plan.json").read_bytes())
    if not plan.get("scheduler") or not plan["pid"] or plan.get("verify") or plan.get("resize"):
        raise ValueError("Expected a foreground scheduler run")
    hz,events=read_trace(folder/"scheduler.csv")
    packets=defaultdict(list)
    for (pid,_,_),series in events.items():
        item=packet_spans(series)
        if item:
            packets[pid].append(item)
    for values in packets.values():
        values.sort(key=lambda p:p["queued"])
    runs={}
    for i in range(1 if plan["once"] else 2):
        for mode in plan["modes"]:
            if mode=="zero-compute-host-time":
                key=f"{i}-{mode}"
                runs[key]=correlate(folder/(key+".json"),plan["pid"],hz,packets)
    if not runs:
        raise ValueError("No host-copy clock runs")
    if any(not run["game_packets"] or not run["player_packets"] for run in runs.values()):
        raise ValueError("Missing game or player GPU packets")
    return dict(installable=False,runs=runs)


if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folder",type=Path)
    folder=parser.parse_args().folder
    result=analyze(folder)
    (folder/"dispatch.json").write_text(json.dumps(result,indent=2),encoding="utf8")
    for key,row in result["runs"].items():
        print(key,row["frames"],"frames",row["proxy"]["matched"],"proxy",row["draw"]["matched"],"draw")
