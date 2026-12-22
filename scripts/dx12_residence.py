"""Inspect fence and calibrated GPU timings. All columns are milliseconds on the QPC clock except durations."""
import argparse
import bisect
import csv
import json
import math
import re
from collections import Counter
from pathlib import Path
from statistics import mean


def dist(values):
    data = sorted(x for x in values if x is not None)
    if not data:
        return {"n": 0}
    return dict(n=len(data), mean=round(mean(data), 3),
                **{f"p{n}": round(data[math.ceil(len(data)*n/100)-1],3) for n in (50,95,99)})


def stages(row, direct):
    start, fence, copy, submit, first, proxy, second, render, done, present = row[:10]
    if (not all(map(math.isfinite, row)) or not 0 < start <= submit <= present
            or not submit-.25 <= first <= proxy or proxy > render+.25 or render>done
            or (second and not submit <= second <= min(present,render+.25))):
        raise ValueError("Invalid calibrated marker order")
    # A wake is an upper bound for completion. Subtract only the part
    # overlapping the queued list. Don't charge a delayed witness twice.
    delay = max(0, first-submit)
    result = dict(prepare=submit-start, submit_to_gpu=delay, proxy=proxy-first,
                  inter_pass=max(0,render-proxy), reconstruction=done-render,
                  gpu_span=max(0,done-first), checkout_to_done=max(0,done-start))
    if second:
        result.update(render_queue=max(0,render-max(second,proxy)),
                      cpu_after_proxy=max(0,second-proxy))
    if len(row)==12:
        queued,marker=row[10:]
        if not (0<queued<=start and queued-.25<=marker<=first):
            raise ValueError("Invalid dispatch probe")
        # The marker can execute during CPU preparation. Only count
        # the part of its delay that is still pending at render submission.
        already_queued=max(0,marker-submit)
        result.update(dispatch=marker-queued,prior_queue=already_queued,
                      remaining_after_probe=delay-already_queued)
    elif len(row)==13:
        queued,begin,compute_end=row[10:]
        if (not second or not second<=queued<=present or not render<=compute_end
                or begin+.25<max(queued,compute_end) or done<begin):
            raise ValueError("Invalid cross-queue copy markers")
        result.update(reconstruction=compute_end-render,
                      resolve_wait=max(0,begin-max(queued,compute_end)),
                      resolve_cpu=max(0,queued-compute_end),final_copy=done-begin)
    elif len(row)!=10:
        raise ValueError("Invalid timing schema")
    if not direct and fence >= start:
        result.update(fence_observed=fence-start, post_fence_min=max(0,first-max(fence,submit)),
                      witness_after_gpu=max(0,fence-first))
    if not direct and copy >= 0:
        result["d11_query_span"] = copy
    return result


def queue_overlap(previous, row):
    """Partition submit-to-first against the immediately preceding measured list.

    The previous span includes preemption. The gap after its last marker
    can include Present, driver and other clients. Neither is active shader time.
    """
    submit, first = row[3:5]
    prior_start, prior_end = previous[4], previous[8]
    limit = row[11] if len(row) == 12 else first
    if prior_end > limit + .25 or previous[9] > row[0]:
        return {}
    # Clip to the current delay even across a clock recalibration.
    before = max(0, min(prior_start, limit) - submit)
    overlap = max(0, min(prior_end, limit) - max(submit, prior_start))
    result = dict(previous_wait=before, previous_span=overlap,
                  after_previous=max(0, first-max(submit, min(limit, prior_end))))
    if len(row) == 12:
        result.update(clear_queue_delay=max(0, limit-max(submit, prior_end)),
                      previous_done_lead=row[10]-prior_end)
    return result


def summarize(rows):
    return {k:dist(r.get(k) for r in rows) for k in sorted(set().union(*(r.keys() for r in rows)))}


def render_end(t, record):
    ms=record.get("render_present_ms")
    if not ms:
        return None
    ms=float(ms)
    return t+ms if math.isfinite(ms) and ms>=0 else None


def pending_intervals(path, hz, overlay_pid, *, completions=None):
    """Union of source Present-to-render-complete intervals, not engine busy time."""
    spans=[]
    pairs=[]
    chain=None
    last=-1
    with path.open(encoding="utf-8-sig",newline="") as fp:
        for item in csv.DictReader(fp):
            current=item["pid"],item["swap_chain_index"]
            t=int(item["present_start_qpc"])*1000/hz
            if (int(item["qpc_frequency"])!=hz or t<=last or current[0]==overlay_pid or
                    (chain is not None and current!=chain)):
                raise ValueError("Ambiguous source timeline")
            chain,last=current,t
            stop=render_end(t,item)
            if stop is None:
                continue
            if completions is not None:
                pairs.append((stop,t))
            if spans and t<=spans[-1][1]:
                spans[-1]=(spans[-1][0],max(spans[-1][1],stop))
            else:
                spans.append((t,stop))
    if completions is not None:
        completions.extend(sorted(pairs))
    return spans


def marker_after_game(completions, submit, end, marker):
    """Find the last later game Present reported complete before the overlay.

    A negative offset means the independent GPU probe executed first.
    Present order is not the order that the game submitted its GPU draws.
    """
    i=bisect.bisect_left(completions,(end,-math.inf))
    while i and completions[i-1][0]>submit:
        finish,start=completions[i-1]
        if start>submit:
            return marker-finish
        i-=1
    return None


def overlap_ms(spans, start, end):
    i=max(0,bisect.bisect_right(spans,(start,math.inf))-1)
    total=0
    while i<len(spans) and spans[i][0]<end:
        a,b=spans[i]
        total+=max(0,min(end,b)-max(start,a))
        i+=1
    return total


def post_submit(row, at, present_ms, render_ms, delay):
    """Clip wall-clock spans to one displayed Present, with no double counting.

    Markers contain scheduling and preemption as well as execution. Completion
    may precede the CPU return. A compute resolve also has a final direct copy.
    """
    if not all(math.isfinite(x) and x>=0 for x in (at,present_ms,render_ms,delay)):
        raise ValueError("Invalid presentation timing")
    if render_ms>delay+.25 or row[8]>at+render_ms+.25:
        raise ValueError("GPU markers exceed completion")
    end=at+delay
    last=at
    spans={}
    finish=[("draw",row[8])]
    if len(row)==13:
        finish=[("draw",row[12]),("copy_wait",row[11]),("final_copy",row[8])]
    for key,t in (("call",at+present_ms),("first_wait",row[4]),("proxy",row[5]),
                  ("handoff",row[7]),*finish,("completion",at+render_ms),("display",end)):
        t=max(last,min(t,end))
        spans[key]=t-last
        last=t
    return spans


def dominant(sample):
    """Longest of the non-overlapping intervals after CPU submission.

    A delayed fence witness cannot prove the GPU was still copying.
    The first interval can include both pending work and scheduling.
    """
    first=sample["submit_to_gpu"]
    after=sample.get("post_fence_min")
    spans=dict(gpu_span=sample["gpu_span"],after_last_marker=sample["after_last_marker"])
    if after is None:
        spans["before_first_marker"]=first
    else:
        spans["before_fence_observed"]=first-after
        spans["after_fence_before_gpu"]=after
    return max(spans,key=spans.get)


def analyze(path, arm):
    from scripts.presentation_modes import verify_renderer
    info=json.loads(path.read_bytes())
    verify_renderer(info,arm)
    hz=info["qpc_frequency"]
    lo,hi=info["qpc_window"]
    start,end=lo*1000/hz+1000,hi*1000/hz-3000
    rows=info["hybrid"]["dx12_queue_ms"]
    if len(rows)<.95*info["hybrid"]["frames"]:
        raise ValueError("Insufficient retired GPU samples")
    pulse=path.with_suffix(".pulse.json")
    if pulse.exists():
        p=json.loads(pulse.read_bytes())
        if hz!=p["frequency"]:
            raise ValueError("Mixed clocks")
        burst=p["start"]*1000/hz,p["end"]*1000/hz
    else:
        burst=None
    observed={}
    chains=set()
    previous=None
    with path.with_suffix(".overlay.csv").open(encoding="utf-8-sig",newline="") as fp:
        for r in csv.DictReader(fp):
            t=int(r["present_start_qpc"])*1000/hz
            if not start<=t<end:
                continue
            chains.add((r["pid"],r["swap_chain_index"]))
            if ((previous is not None and t<=previous) or int(r["qpc_frequency"])!=hz
                    or r["dropped"] not in ("0","1")):
                raise ValueError("Invalid presentation order, clock or drop status")
            observed[t]=r
            previous=t
    if len(chains)!=1:
        raise ValueError("Missing or mixed overlay presentations")
    times=sorted(observed)
    source=path.with_suffix(".source.csv")
    if not source.exists():
        source=path.with_suffix(".csv")
    spans=[]
    source_status="no independent marker"
    completions=[]
    if rows and len(rows[0])==12:
        source_status="unavailable"
        if source.exists():
            # Source events are optional corroboration. A broken source
            # sequence must not discard independently validated GPU joins.
            try:
                spans=pending_intervals(source,hz,next(iter(chains))[0],completions=completions)
                if spans:
                    source_status="observed intervals only"
            except (KeyError,ValueError,OverflowError,csv.Error):
                source_status="invalid source timeline"
    partitions=[]
    groups={"steady":[],"display_over_80":[],"gpu_over_25":[]}
    matched=0
    invalid=0
    last_index, last_row, last_end = None, None, None
    if len({len(r) for r in rows})!=1:
        raise ValueError("Mixed queue trace schemas")
    for row in sorted(rows,key=lambda s:s[9]):
        prior_index, prior_row, prior_end = last_index, last_row, last_end
        last_index, last_row, last_end = None, None, None
        call=row[9]
        if not start<=call<end:
            continue
        try:
            result=stages(row,info.get("direct_wgc",False))
        except ValueError:
            invalid+=1
            continue
        index=bisect.bisect_left(times,call-.01)
        if index<len(times) and times[index]-call<=1.0:
            at=times[index]
            item=observed.pop(at,None)
            if item is not None:
                matched+=1
                # A missing marker or a missing Present breaks adjacency.
                if prior_row is not None and prior_index == index-1:
                    result.update(queue_overlap(prior_row, row))
                last_index, last_row, last_end = index, row, render_end(at,item)
                lead=result.get("previous_done_lead")
                if lead is not None:
                    if prior_end is not None and prior_end>=prior_row[8]-.25:
                        clear=max(row[3],prior_end,prior_row[8])
                        result["after_prior_render_complete"]=max(0,row[11]-clear)
                        if spans:
                            result["source_outstanding"]=overlap_ms(spans,clear,row[11])
                    phase=("pending" if lead<-.25 else "early" if .25<lead<2.5 else
                           "late" if 2.5<=lead<9 else "clear" if lead>=9 else "boundary")
                    groups.setdefault("probe_"+phase,[]).append(result)
                if item["dropped"]=="0":
                    if not item["until_displayed_ms"]:
                        raise ValueError("Missing display delay")
                    delay=float(item["until_displayed_ms"])
                    if not math.isfinite(delay) or delay<0 or at+delay<row[8]-.25:
                        raise ValueError("Invalid display delay")
                    if item.get("in_present_ms") and item.get("render_present_ms"):
                        try:
                            parts=post_submit(row,at,float(item["in_present_ms"]),
                                              float(item["render_present_ms"]),delay)
                        except ValueError:
                            # Count incomplete clock joins separately. Never drop
                            # a real display interval from the primary result.
                            pass
                        else:
                            partitions.append((delay,parts))
                            result.update({"post_"+k:v for k,v in parts.items()})
                    result["display_delay"]=delay
                    result["after_last_marker"]=at+delay-row[8]
                    if delay>80:
                        if completions and last_end is not None and row[8]-.25<=last_end<=at+delay+.25:
                            result["render_end_vs_marker"]=last_end-row[8]
                            offset=marker_after_game(completions,at,last_end,row[11])
                            if offset is not None:
                                result["probe_vs_later_game"]=offset
                        groups["display_over_80"].append(result)
        groups["steady"].append(result)
        if result["gpu_span"]>25:
            groups["gpu_over_25"].append(result)
        if burst:
            key="pulse" if burst[0]<=row[0]<burst[1] else "outside"
            groups.setdefault(key,[]).append(result)
    total=len(groups["steady"])
    if total<20 or invalid>.05*total or matched<.9*max(total,len(times)):
        raise ValueError(f"Insufficient calibrated coverage: {total} valid, {invalid} invalid, {matched} joined")
    slow=groups["display_over_80"]
    verified=[s for s in slow if "prior_queue" in s]
    paired=[s for s in verified if "clear_queue_delay" in s]
    slow_parts=[s for ms,s in partitions if ms>=40]
    return dict(valid=total,invalid=invalid,matched=matched,source_status=source_status,
                displayed=sum("display_delay" in s for s in groups["steady"]),
                partitioned=len(partitions), post_40=len(slow_parts),
                post_40_dominant=dict(Counter(max(s,key=s.get) for s in slow_parts)),
                over_80_paired=len(paired),
                over_80_source_compared=sum("source_outstanding" in s for s in paired),
                over_80_after_render_above_40=sum(s.get("after_prior_render_complete",0)>40 for s in paired),
                over_80_source_above_40=sum(s.get("source_outstanding",0)>40 for s in paired),
                over_80_previous_finished=sum(s["previous_done_lead"]>.25 for s in paired),
                over_80_finished_and_clear_above_40=sum(s["previous_done_lead"]>.25 and
                                                        s["clear_queue_delay"]>40 for s in paired),
                over_80_clear_above_40=sum(s["clear_queue_delay"]>40 for s in paired),
                over_80_previous_span_above_40=sum(s["previous_span"]>40 for s in paired),
                over_80_dominant=dict(Counter(map(dominant,slow))),
                over_80_probed=len(verified),
                over_80_probe_after_game_3=sum(0<=s.get("probe_vs_later_game",-1)<=3 for s in verified),
                over_80_prior_majority=sum(s["prior_queue"]>s["submit_to_gpu"]*.5 for s in verified),
                over_80_prior_above_40=sum(s["prior_queue"]>40 for s in verified),
                timeouts=info["live_stages_ms"]["admission"]["timeouts"],
                **{k:summarize(v) for k,v in groups.items()})


def report(folder):
    from scripts.presentation_modes import RENDERER_TRIALS
    summary=json.loads((folder/"summary.json").read_bytes())
    if isinstance(summary,list):
        keys=[(r["key"],r["arm"]) for r in summary]
    else:
        keys=[(f"{i}-{arm}",arm) for arm,items in summary["samples"].items() for i in range(len(items))]
    if (not keys or len(set(k for k,_ in keys))!=len(keys) or
            any(a not in RENDERER_TRIALS or not a.startswith("dx12") or
                not re.fullmatch(r"[0-9]+-"+re.escape(a)+r"(?:-retry[1-3])?",key) for key,a in keys)):
        raise ValueError("Expected DX12 renderer runs")
    return {key:analyze(folder/(key+".json"),arm) for key,arm in keys}


if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folder",type=Path)
    print(json.dumps(report(parser.parse_args().folder),indent=2,allow_nan=False))
