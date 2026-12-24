"""Summarize telemetry from Async Vulkan vs DX12. No pixel or system trace inputs."""
import argparse
from bisect import bisect_left, bisect_right
from collections import Counter, defaultdict
import csv
from itertools import groupby
import json
import math
from pathlib import Path
from statistics import median

from scripts.benchmark_sustained_session import window_power
from scripts.renderer_duel_report import dist
from scripts.motion_shadow import shadow_stats
from scripts.async_schedules import camera_stats, duel_jobs, DX12_MODES, DX12_TRIALS, PRESENT_MODES, PACK_MODES, INPUT_LANES, ZERO_MODES, CADENCE_MODES, CLOCK_MODES, LATE_MODES, check_cadence, pacing_stats


def helper_stats(session):
    """Session counters include warmup. Count a CV return separately from a dispatch."""
    keys=("proxy_batches","inline_batches","worker_wakes","merged_waits","precision_waits")
    counts={k:session[k] for k in keys}
    if (any(type(v) is not int or v<0 for v in counts.values())
            or counts["inline_batches"]>counts["proxy_batches"]
            or (counts["inline_batches"] and not session.get("quiet_worker"))
            or ((counts["merged_waits"] or counts["precision_waits"]) and not session.get("quiet_present"))):
        raise ValueError("Invalid worker/wait counters")
    return dict(counts, dispatched=counts["proxy_batches"]-counts["inline_batches"])


def fence_pack_stats(counts):
    """CPU preparation is not an extra draw. Keep it separate from display credit."""
    queries, pending, retired, prepared, hits = (
        counts[name] for name in ("queries", "pending", "retired", "prepared", "hits"))
    resumed = counts.get("resumed")
    if not (0 <= hits <= prepared <= retired <= queries and 0 <= pending <= queries
            and (resumed is None or (0 <= resumed <= min(pending, retired)
                                     and pending + retired - resumed <= queries))
            and math.isfinite(counts["ms"]) and counts["ms"] >= 0):
        raise ValueError("Invalid DX12 fence counters")
    out=dict(counts, unused=prepared-hits,
             mean_us=1000*counts["ms"]/prepared if prepared else None)
    if "wakes" in out:
        rows=out.pop("wakes")
        if (resumed is None or len(rows)>resumed or
                not 0 <= counts["recovered_4ms"] <= counts["room_4ms"] <= prepared or
                any(not (0 < pub <= arm <= wake and math.isfinite(wake)) for pub,arm,wake in rows)):
            raise ValueError("Invalid DX12 fence observations")
        out["wake_samples"]=len(rows)
        out["publication_to_wake_ms"]=dist([wake-pub for pub,_,wake in rows]) if rows else {}
    return out


def display_events(calls, events, hz, lo, hi, *, timed_records=None):
    """Restrict event attribution to a single well-covered PID swapchain inside API calls."""
    starts = [a for a, _ in calls]
    if any(b < a for a,b in calls) or any(b >= a for (_,b),(a,_) in zip(calls,calls[1:])):
        raise ValueError("Invalid presentation brackets")
    eligible = {i for i,t in enumerate(starts) if lo <= t < hi}
    streams = defaultdict(dict)
    pids = set()
    for e in events:
        t = int(e["present_start_qpc"])
        i = bisect_right(starts,t)-1
        if i not in eligible or t > calls[i][1]:
            continue
        pids.add(e["pid"])
        if int(e["qpc_frequency"]) != hz or len(pids) != 1:
            raise ValueError("Mixed event clocks or processes")
        stream = streams[e["swap_chain_index"]]
        if i in stream:
            raise ValueError("Ambiguous presentation")
        stream[i] = e
    streams = [s for s in streams.values() if len(s) >= .97*len(eligible)]
    if len(streams)!=1 or len(eligible)<20:
        return {}, {"status":"insufficient coverage", "expected":len(eligible)}
    times = {}
    flags = 0
    modes = Counter()
    for i,e in sorted(streams[0].items()):
        modes[e["present_mode"]] += 1
        if e["dropped"]=="1":
            flags += 1
            continue
        if e["dropped"]!="0" or not e["until_displayed_ms"]:
            raise ValueError("Unknown Windows display state")
        delay=float(e["until_displayed_ms"])
        if not 0<=delay<1000:
            raise ValueError("Invalid display time")
        times[i] = int(e["present_start_qpc"])*1000/hz+delay
        if timed_records is not None:
            timed_records[i] = e
    return times, dict(status="timed subset", expected=len(eligible), timed=len(times),
                       flagged=flags, modes=dict(modes))


def mailbox_qualified(quality,gaps):
    """A replaced present can signal a wait. Require observed displays."""
    count=quality.get("expected",0)
    return (count>=20 and len(gaps)==count-1 and quality.get("timed")==count and
            quality.get("flagged")==0 and quality.get("modes")=={"8":count})


def motion_admission(history,policy):
    """Only submitted, scored candidates have known GPU ground truth."""
    observing=policy in (1,4)
    consensus=policy in (4,5,6)
    if (policy not in (1,2,3,4,5,6) or not 0<=history["motion_probes"]<=history["starts"]
            or min(history["unknown"],history["idle_history"])<0
            or history["unknown"]>history["starts"]
            or not math.isfinite(history["history_us"]) or history["history_us"]<0
            or (policy not in (3,6) and history["history_us"])):
        raise ValueError("Invalid compact motion counters")
    rows=history["suitability"]
    counts=Counter()
    times=[]
    agreement={axis:{k:[0]*5 for k in ("pass","fail","skipped","pending","canceled")} for axis in ("spatial","temporal")}
    for weak,medium,strong,prediction,outcome,us,*votes in rows:
        if consensus:
            if len(votes)!=2 or any(v not in range(5) for v in votes) or votes[1]>votes[0]:
                raise ValueError("Invalid regional motion agreement")
            if policy in (5,6) and votes[1]>=2 and not prediction:
                raise ValueError("Motion gate rejected a matching pair")
        elif votes and votes!=[0,0]:
            raise ValueError("Unexpected regional motion agreement")
        if not (256>=weak>=medium>=strong>=0 and prediction in (0,1)
                and outcome in (-3,-2,-1,0,1) and math.isfinite(us) and us>=0):
            raise ValueError("Invalid compact motion sample")
        if consensus:
            for axis,n in zip(("spatial","temporal"),votes):
                agreement[axis][{1:"pass",0:"fail",-1:"skipped",-2:"pending",-3:"canceled"}[outcome]][int(n)]+=1
        times.append(us)
        if outcome==-3:
            if not prediction or policy!=6 or not (history.get("queue_probes") or history.get("draws")):
                raise ValueError("Unexpected motion cancellation")
            counts["canceled"]+=1
        elif outcome==-1:
            if prediction or observing:
                raise ValueError("Unexpected motion rejection")
            counts["skipped"]+=1
        elif not prediction and not observing:
            raise ValueError("Suppressed motion has a GPU submission")
        elif outcome==-2:
            counts["pending"]+=1
        else:
            counts[("pass" if prediction else "miss") if outcome else
                   ("false_alarm" if prediction else "reject")]+=1
    if (len(rows)+history["unknown"]!=history["starts"]+counts["skipped"]+counts["canceled"]
            or (policy not in (3,6) and history["idle_history"])
            or (observing and history["motion_probes"])):
        raise ValueError("Incomplete compact motion accounting")
    # The single command buffer retires in order. A veto has no timing.
    # Never shift a later verdict into a missing or unscored slot.
    support=None
    timing=history.get("timing",[])
    if not history["unknown"] and not counts["pending"] and len(timing)==history["starts"]:
        support=dict(ready=0,expired=0,interrupted=0,queued_late=0,finished_late=0)
        submitted=(row for row in rows if row[4]>=0)
        for sample,stamp in zip(submitted,timing,strict=True):
            if sample[4]!=1:
                continue
            _,queue,gpu,_,error,budget,_,status=stamp
            support[{0:"ready",1:"expired",2:"interrupted"}[status]]+=1
            if status==1 and queue>=0:
                if queue-error>budget:
                    support["queued_late"]+=1
                elif queue+error<=budget and queue+gpu-error>budget:
                    support["finished_late"]+=1
    return dict(**{k:counts[k] for k in ("pass","miss","reject","false_alarm","skipped","pending","canceled")},
                unknown=history["unknown"],probes=history["motion_probes"],
                idle_history=history["idle_history"],history_us=history["history_us"],
                motion_cooldown=history.get("motion_cooldown",0),
                cost_us=dist(times) if times else None,
                agreement=agreement if consensus else None,support_timing=support)


def warp_residence(history):
    """Whole-session calibration, including work abandoned before the fence signaled."""
    rows=history["timing"]
    if len(rows)>history["starts"] or len(rows)>90000:
        raise ValueError("More timings than Framewarp starts")
    valid=[]
    prev=0
    for row in rows:
        ordinal,queue,gpu,observed,error,budget,reserve,status=row
        if not (all(map(math.isfinite,row)) and ordinal==int(ordinal) and ordinal>prev
                and observed>=0 and gpu>=0 and error>=0 and reserve>0 and status in (0,1,2)
                and (queue==-1 or (queue>=0 and gpu>0 and error<.25 and queue+gpu<=observed+error+.02))):
            raise ValueError("Invalid Framewarp queue timing")
        prev=ordinal
        if queue>=0:
            valid.append(row)
    def summarize(samples):
        return dict(n=len(samples),queue_ms=dist([r[1] for r in samples]) if samples else None,
                    gpu_ms=dist([r[2] for r in samples]) if samples else None,
                    total_ms=dist([r[1]+r[2] for r in samples]) if samples else None,
                    gpu_over_budget=sum(r[1]+r[2]>r[5] for r in samples),
                    queue_over_budget=sum(r[1]>r[5] for r in samples))
    return dict(missing=history["starts"]-len(rows),invalid=len(rows)-len(valid),
                all=summarize(valid),ready=summarize([r for r in valid if r[7]==0]),
                expired=summarize([r for r in valid if r[7]==1]),
                interrupted=summarize([r for r in valid if r[7]==2]))


def warp_draw(history,policy):
    """Join decisions to the following prediction, never the following capture."""
    rows=history["draws"]
    if policy not in (1,2,3,4) or history.get("queue_probes") or len(rows)>90000:
        raise ValueError("Invalid real draw policy")
    timing={row[0]:row for row in history["timing"]}
    fills={row[0] for row in history["predictions"] if row[4]}
    if len(timing)!=len(history["timing"]):
        raise ValueError("Duplicate real draw GPU verdict")
    risk_code=2 if policy in (2,4) else 1
    valid=[]
    counts=Counter()
    last=0
    for row in rows:
        ordinal,wait,span,tail,budget,cost,decision=row
        if (not all(map(math.isfinite,row)) or ordinal<=last or ordinal!=int(ordinal)
                or decision not in (-1,0,1,2,3,4) or (decision<=2 and budget<=0)):
            raise ValueError("Invalid real draw sample")
        last=ordinal
        if decision in (3,4):
            if ordinal in timing or ordinal in fills:
                raise ValueError("Canceled draw has GPU work")
            counts["source" if decision==3 else "deadline"]+=1
            continue
        if decision==-1:
            if (wait,span,tail,cost)!=(-1,-1,-1,0):
                raise ValueError("Invalid unavailable draw")
            group="unknown"
        else:
            if (min(wait,tail)<0 or span<=0 or cost<=0 or
                    decision!=(risk_code if cost>budget else 0)):
                raise ValueError("Inconsistent draw prediction")
            valid.append(row)
            group=("allow","risk","veto")[int(decision)]
        counts[group]+=1
        if decision==2:
            if ordinal in timing or ordinal in fills:
                raise ValueError("Vetoed draw has GPU work")
            continue
        counts[group+"_fills"]+=ordinal in fills
        if ordinal not in timing:
            counts[group+"_missing"]+=1
            continue
        status=timing.pop(ordinal)[7]
        counts[group+("_ready","_expired","_interrupted")[int(status)]]+=1
    canceled=counts["veto"]+counts["source"]+counts["deadline"]
    if len(rows)<90000 and (len(rows)-canceled!=history["starts"] or timing or
                            not fills.issubset({row[0] for row in rows})):
        raise ValueError("Incomplete draw admission accounting")
    return dict(counts=counts,**{name:dist([r[i] for r in valid]) if valid else None
                for i,name in enumerate(("queue","span","tail","budget","cost"),1)})


def warp_probe(history,policy):
    """Score the marker only where a subsequent GPU verdict actually exists."""
    probes=history["queue_probes"]
    if policy not in (1,2,3,4,5) or min(history["probe_busy"],history["probe_bypass"])<0:
        raise ValueError("Invalid Framewarp probe policy")
    submitted={row[0]:row for row in history["timing"]}
    displayed={row[0] for row in history["predictions"] if row[4]}
    verdicts=Counter()
    joined={name:Counter() for name in ("clear","pending")}
    last=0
    sent=0
    for sample in probes:
        ordinal,slack,submit,decision,gpu,outcome=sample
        if (not all(map(math.isfinite,sample)) or ordinal!=int(ordinal) or ordinal<=last or
                min(submit,decision)<0 or (gpu<0 and gpu not in (-1,-2)) or outcome not in range(6)
                or (outcome==1 and policy not in (1,5)) or (outcome==2 and policy in (1,5))):
            raise ValueError("Invalid Framewarp probe sample")
        last=ordinal
        name=("clear","pending","veto","source","deadline","motion")[int(outcome)]
        verdicts[name]+=1
        if outcome>=2:
            if ordinal in submitted:
                raise ValueError("Canceled Framewarp has GPU timing")
            continue
        sent+=1
        if ordinal not in submitted:
            joined[name]["missing"]+=1
            continue
        _,delay,_,_,error,budget,_,status=submitted[ordinal]
        stats=joined[name]
        stats[("ready","expired","interrupted")[int(status)]]+=1
        stats["submitted_fill"]+=ordinal in displayed
        if delay>=0:
            stats["calibrated"]+=1
            stats["queued_late"]+=delay-error>budget
    if not sent<=history["starts"]<=sent+history["probe_bypass"]+(history["probe_busy"] if policy in (1,5) else 0):
        raise ValueError("Inconsistent Framewarp probe submissions")
    def metric(index):
        values=[p[index] for p in probes if p[index]>=0]
        return dist(values) if values else None
    return dict(count=len(probes),busy=history["probe_busy"],bypass=history["probe_bypass"],
                **{name:verdicts[name] for name in ("clear","pending","veto","source","deadline","motion")},
                submit_us=metric(2),decision_ms=metric(3),marker_ms=metric(4),
                invalid=sum(r[4]==-1 for r in probes),unretired=sum(r[4]==-2 for r in probes),
                scored={name:dict(values) for name,values in joined.items()})


WARP_STAGES=("guide","match","precheck","resolve","tail")


def warp_support(history):
    """Show how many tiles survive each production test, including late work."""
    rows=history["support"]
    if len(rows)!=len(history["stages"]) or len(rows)!=len(history["timing"]):
        raise ValueError("Incomplete motion support telemetry")
    groups=defaultdict(Counter)
    for row,stage,timing in zip(rows,history["stages"],history["timing"]):
        frame,tiles,matched,strong,exact,near,changed,peak,left,right,edge,cpu=row
        passed=20*changed>=tiles or peak>=12
        if (not all(math.isfinite(x) and x==int(x) for x in row) or
                not frame==stage[0]==timing[0] or passed!=stage[3] or
                not tiles>=matched>=strong>=near>=exact>=changed>=peak>=0 or
                not tiles>0 or peak>64 or bool(peak)!=bool(changed) or
                min(left,right,edge)<0 or max(left+right,edge)>strong or cpu not in range(-1,5)):
            raise ValueError("Invalid motion support telemetry")
        for group in ("all","pass" if passed else "reject"):
            groups[group].update(attempts=1,tiles=tiles,matched=matched,strong=strong,
                exact=exact,near=near,changed=changed,left=left,right=right,edge=edge,
                regional=int(peak>=12),global_pass=int(20*changed>=tiles),ready=int(timing[7]==0),
                cpu_pair=int(cpu>=2),forced=int(cpu in (0,1)),unknown=int(cpu<0))
            groups[group]["peak"]=max(groups[group]["peak"],peak)
            # Even putting every additional strong cell in the best region
            # cannot help if both thresholds remain out of reach.
            extra=near-exact
            possible=not passed and (peak+extra>=12 or 20*(changed+extra)>=tiles)
            groups[group]["possible"]+=int(possible)
            groups[group]["possible_ready"]+=int(possible and timing[7]==0)
    for g in groups.values():
        for name in ("matched","strong","exact","near","changed","left","right","edge"):
            g[name+"_pct"]=100*g[name]/g["tiles"]
    return dict(groups)


def field_comparison(history):
    """Join two independent support decisions on one source triplet and lead."""
    warp_support(history)
    stages=[]
    counts=Counter()
    for region,compact,stage in zip(history["support"],history["original"],history["stages"],strict=True):
        if len(compact)!=12 or compact[:2]!=region[:2] or compact[-1]!=region[-1]:
            raise ValueError("Mismatched field comparison")
        passed=20*compact[6]>=compact[1] or compact[7]>=12
        stages.append([*stage[:3],int(passed)])
        key=("both" if passed else "regional_only") if stage[3] else ("compact_only" if passed else "neither")
        counts.update({key:1,"attempts":1,"regional_votes":int(region[6]),"compact_votes":int(compact[6])})
    warp_support(dict(history,support=history["original"],stages=stages))
    return dict(counts)


def hierarchy_shadow(history):
    """Compare both fields on a single submission. Readiness is for the joint job."""
    rows=history["hierarchy"]
    if len(rows)!=len(history["support"]):
        raise ValueError("Missing hierarchy field")
    stages=[]
    counts=Counter()
    for a,b,stage,t in zip(history["support"],rows,history["stages"],history["timing"],strict=True):
        passed=20*b[6]>=b[1] or b[7]>=12
        if (a[:2]!=b[:2] or a[11]!=b[11] or any(x>y for x,y in zip(a[2:11],b[2:11]))
                or (stage[3] and not passed)):
            raise ValueError("Hierarchy changed the source or lost baseline votes")
        stages.append([stage[0],stage[1],stage[2],int(passed)])
        counts["attempts"]+=1
        counts["original"]+=int(stage[3])
        counts["candidate"]+=int(passed)
        for name,index in (("matches",2),("strong",3),("exact",4),("changed",6)):
            counts[name]+=int(b[index]-a[index])
        if passed and not stage[3]:
            counts[("ready","expired","interrupted")[int(t[7])]]+=1
    stats=warp_support(dict(history,support=rows,stages=stages))
    return dict(counts=counts,groups=stats)


WIDE_REASONS=("existing","small_seed","seed_cost","seed_hold","seed_margin","border",
              "fine_cost","fine_hold","in_range","hdr_hold","hdr_cost","hdr_margin",
              "history","recovered","rounded_zero")
LOCAL_REASONS=("stationary","ambiguous","hold","cost","history","detail")


def camera_guidance(history):
    """Distinguish reliable camera estimates, actual wide searches and timely support."""
    totals=Counter()
    for camera,stage,timing in zip(history["camera"],history["stages"],history["timing"],strict=True):
        frame,active,valid,cluster,stable,quadrants,dx,dy,edge,confident=camera
        if (not frame==stage[0]==timing[0] or active not in range(4) or timing[7] not in range(3)
                or not all(int(v)==v for v in (valid,cluster,stable,quadrants,edge))
                or not 128>=valid>=cluster>=stable>=quadrants>=0 or not 0<=edge<=valid
                or quadrants>4 or not (abs(dx)<=128 and abs(dy)<=48)
                or confident!=int(stable>=16 and 2*stable>=valid and quadrants>=3)):
            raise ValueError("Invalid guided camera estimate")
        guided=confident and max(abs(dx),abs(dy))>8
        totals.update(attempts=1,confident=int(confident),guided=int(guided),
                      enhanced=int(active==3),outside=int(guided and max(abs(dx),abs(dy))>16),
                      guided_pass=int(guided and stage[3]),
                      guided_ready=int(guided and stage[3] and timing[7]==0))
    return totals


def paired_motion(history):
    """Join probes by submission, including interrupted jobs. Never score a mixed triplet as enhanced."""
    def passes(row):
        return 20*row[6]>=row[1] or row[7]>=12

    stages=[[s[0],s[1],s[2],int(passes(row))]
            for s,row in zip(history["stages"],history["original"],strict=True)]
    raw=dict(history,support=history["original"],hierarchy=history["original_wide"],stages=stages)
    warp_support(history)
    warp_support(raw)
    hierarchy_shadow(history)
    hierarchy_shadow(raw)
    totals=Counter()
    sides={"original":Counter(),"enhanced":Counter()}
    pairs=zip(history["support"],history["hierarchy"],history["reasons"],history["camera"],
              raw["support"],raw["hierarchy"],history["original_reasons"],history["original_camera"],
              strict=True)
    for timing,rows in zip(history["timing"],pairs,strict=True):
        frame,size=rows[0][:2]
        active=rows[3][1]
        if (timing[7] not in (0,1,2) or any(r[0]!=frame for r in rows) or rows[4][1]!=size or rows[4][11]!=rows[0][11]
                or active not in range(4) or active!=rows[7][1]):
            raise ValueError("Unpaired motion histories")
        totals["attempts"]+=1
        for key,start in (("original",4),("enhanced",0)):
            base,wide,reasons,camera=rows[start:start+4]
            _,_,valid,cluster,stable,quadrants,dx,dy,edge,confident=camera
            if (len(reasons)!=22 or any(v<0 or int(v)!=v for v in reasons)
                    or sum(reasons[1:16])!=size or reasons[1]!=base[2]
                    or sum(reasons[16:])+base[2]!=size or base[2]+reasons[14]!=wide[2]):
                raise ValueError("Motion rejection counts do not partition the grid")
            if (not all(int(v)==v for v in (valid,cluster,stable,quadrants,edge))
                    or not 128>=valid>=cluster>=stable>=quadrants>=0 or not 0<=edge<=valid
                    or quadrants>4 or not (abs(dx)<=128 and abs(dy)<=48)
                    or confident!=int(stable>=16 and 2*stable>=valid and quadrants>=3)):
                raise ValueError("Invalid camera consensus")
            if active!=3:
                continue
            out=sides[key]
            out.update(tiles=size,matched=base[2],strong=base[3],exact=base[4],votes=base[6],
                       supported=int(passes(base)),wide_supported=int(passes(wide)),camera=int(confident),
                       outside=int(confident and max(abs(dx),abs(dy))>16),anchors=valid,
                       temporal=stable,boundary=edge)
            out.update({"local_"+k:n for k,n in zip(LOCAL_REASONS,reasons[16:])})
            out.update({"wide_"+k:n for k,n in zip(WIDE_REASONS,reasons[1:16])})
        if active==3:
            totals["paired"]+=1
            totals["original_only"]+=int(passes(rows[4]) and not passes(rows[0]))
            totals["enhanced_only"]+=int(passes(rows[0]) and not passes(rows[4]))
            if passes(rows[4]) and not passes(rows[0]):
                totals[("original_ready","original_expired","original_interrupted")[int(timing[7])]]+=1
            a,b=rows[3],rows[7]
            if a[-1] and b[-1]:
                totals["both_camera"]+=1
                totals["agree"]+=int(max(abs(a[j]-b[j]) for j in (6,7))<=4)
    return dict(totals=totals,**sides)


def warp_stages(history):
    """Join a single in-order timestamp ring to its calibrated submission."""
    rows=history["stages"]
    if len(rows)!=len(history["timing"]):
        raise ValueError("Missing Framewarp stage markers")
    samples=defaultdict(list)
    missed=Counter()
    supported=Counter()
    invalid=0
    worst=[]
    for stamp,row in zip(history["timing"],rows):
        ordinal,queue,gpu,_,error,budget,_,status=stamp
        frame,reuse,route,passed,*parts=row
        if (frame!=ordinal or reuse not in (0,1) or route not in range(4) or passed not in (0,1)
                or (route in (1,2) and passed!=route-1) or len(parts)!=len(WARP_STAGES)
                or not all(math.isfinite(x) and x>=0 for x in parts)):
            raise ValueError("Invalid Framewarp stage sample")
        # Never attribute a wrapped or out-of-order marker to actual GPU work.
        if queue<0 or not math.isclose(sum(parts),gpu,abs_tol=1e-5):
            invalid+=1
            continue
        name=("direct","veto","approved","audit")[int(route)]
        samples["all"].append(parts)
        samples[name].append(parts)
        samples["reuse" if reuse else "rebuild"].append(parts)
        if status==1:
            # A deadline inside the clock uncertainty band is ambiguous.
            boundary="queue" if queue-error>budget else "uncertain" if queue+error>budget else "after_gpu"
            end=queue
            if boundary=="after_gpu":
                for stage,span in zip(WARP_STAGES,parts):
                    end+=span
                    if end+error>budget:
                        boundary=stage if end-error>budget else "uncertain"
                        break
            missed[boundary]+=1
            if passed:
                supported[boundary]+=1
        samples[("ready","expired","interrupted")[int(status)]].append(parts)
        worst.append(dict(frame=int(frame),route=name,pass_motion=bool(passed),status=int(status),
                          queue_ms=queue,budget_ms=budget,gpu_ms=gpu,ms=dict(zip(WARP_STAGES,parts))))
    def summarize(group):
        return dict(n=len(group),**{stage:dist(values) for stage,values in zip(WARP_STAGES,zip(*group))})
    return dict(invalid=invalid,missed=dict(missed),supported_missed=dict(supported),
                groups={key:summarize(group) for key,group in samples.items()},
                longest=sorted(worst,key=lambda r:r["gpu_ms"],reverse=True)[:10])


def warp_attempts(history):
    """Separate a previous submission still pending from a newly missed deadline."""
    g=history["gates"]
    pending=history["busy"]-g["draw_wait"]-g["acquire"]
    expired=g["warp_wait"]-pending
    completed=len(history["predictions"])
    unfinished=history["starts"]-completed-expired
    if (min(pending,expired,unfinished)<0 or expired+g["deadline"]+g["retirement"]!=history["late"]
            or history["static"]>completed or g["regional"]>completed-history["static"]):
        raise ValueError("Inconsistent Framewarp attempt counts")
    return dict(pending=pending,expired=expired,interrupted=unfinished,completed=completed)


def warp_display(calls, predictions, events, hz, lo, hi, joules, seconds):
    """Join real and optional WSI calls. A prediction never earns a fresh NPU result."""
    merged=[(a,b,False) for a,b in calls]
    previous=0
    for ordinal,gpu,coverage,lead,a,b in predictions:
        if not (math.isfinite(gpu) and gpu>0 and 0<=coverage<=1 and 0<lead<=1
                and previous<ordinal<=len(calls) and ordinal==int(ordinal)):
            raise ValueError("Invalid framewarp observation")
        previous=ordinal
        if a or b:
            if not calls[int(ordinal)-1][1]<a<=b or (ordinal<len(calls) and b>=calls[int(ordinal)][0]):
                raise ValueError("Prediction outside its source interval")
            merged.append((a,b,True))
    return combined_display(merged,events,hz,lo,hi,joules,seconds,
                            [row[1] for row in predictions])


def transition_pacing(merged, observed, hz, joules, seconds):
    """Score real frames and optional fills separately on a qualified Mode 8 trace."""
    keys = sorted(observed)
    real_idx = [i for i in keys if not merged[i][2]]
    fill_idx = [i for i in keys if merged[i][2]]
    real_times = [observed[i] for i in real_idx]
    real_gaps = [b - a for a, b in zip(real_times, real_times[1:])]
    comb_times = [observed[i] for i in keys]
    comb_gaps = [b - a for a, b in zip(comb_times, comb_times[1:])]
    real_rate = len(real_idx) / seconds if seconds > 0 else 0.0
    cadence_band = "30->60" if 26 <= real_rate <= 33 else ("60->120" if 59 <= real_rate <= 61 else "other")
    real_delays = [observed[i] - merged[i][1] * 1000 / hz for i in real_idx] if hz > 0 else []
    fill_delays = [observed[i] - merged[i][1] * 1000 / hz for i in fill_idx] if hz > 0 else []
    real_delay_ok = bool(real_delays) and min(real_delays) >= 0
    fill_delay_ok = bool(fill_delays) and min(fill_delays) >= 0
    tick = 1000.0 / 120.0
    interval_kinds = []
    # Split the first gap from the second. A prediction at the correct
    # refresh can still be followed by a delayed or early real display.
    offsets = dict(early=0, late=0, uneven_successor=0)
    late_after_return = []
    for a, b in zip(real_idx, real_idx[1:]):
        if b == a + 1:
            interval_kinds.append("empty")
        elif b == a + 2 and merged[a + 1][2]:
            if cadence_band == "30->60":
                left, right = observed[a + 1] - observed[a], observed[b] - observed[a + 1]
                interval_kinds.append("paced" if abs(left - 2 * tick) <= .5 * tick and abs(right - 2 * tick) <= .5 * tick else "off_center")
            elif cadence_band == "60->120":
                interval_kinds.append("paced" if on_refresh(observed[a], observed[a + 1], observed[b]) else "off_center")
            else:
                interval_kinds.append("other_fill")
            if interval_kinds[-1]=="off_center":
                ideal = (2 if cadence_band=="30->60" else 1)*tick
                delta = observed[a+1]-observed[a]-ideal
                offsets["early" if delta<-.5*tick else "late" if delta>.5*tick else "uneven_successor"]+=1
                if delta>.5*tick and fill_delay_ok:
                    late_after_return.append(observed[a+1] - merged[a+1][1]*1000/hz)
        else:
            raise ValueError("Ambiguous transition interval")
    paced_fills = off_center_fills = empty_intervals = soc_mj_per_paced = None
    consecutive_missed = recovery_intervals = None
    if cadence_band in ("30->60", "60->120") and interval_kinds:
        paced_fills = interval_kinds.count("paced")
        off_center_fills = interval_kinds.count("off_center")
        empty_intervals = interval_kinds.count("empty")
        # An off-center fill followed by an empty interval is one continuous
        # interruption. Only a centered fill ends a missed-midpoint streak.
        runs = [(missed, sum(1 for _ in grp))
                for missed, grp in groupby(k != "paced" for k in interval_kinds)]
        streaks = [n for missed, n in runs if missed]
        ends_unrecovered = bool(runs and runs[-1][0])
        recovered_runs = streaks[:-1] if ends_unrecovered else streaks
        consecutive_missed = dict(
            max_streak=max(streaks, default=0),
            p95_streak=dist(streaks)["p95"] if streaks else 0.0,
            streaks_ge_3=sum(n >= 3 for n in streaks),
            total_missed_intervals=sum(streaks),
        )
        recovery_intervals = dict(
            runs=len(streaks),
            unrecovered=1 if ends_unrecovered else 0,
            median_intervals=median(recovered_runs) if recovered_runs else None,
            max_intervals=max(streaks, default=0),
        )
        useful_per_j = ((len(real_idx) + paced_fills) / joules) if joules > 0 else None
        soc_mj_per_paced = (1000.0 * joules / (len(real_idx) + paced_fills)) if (len(real_idx) + paced_fills) else None
    else:
        useful_per_j = (len(real_idx) / joules) if joules > 0 else None
    return dict(
        cadence_band=cadence_band,
        real_frames=len(real_idx),
        fill_frames=len(fill_idx),
        real_gaps_ms=dist(real_gaps) if real_gaps else None,
        combined_gaps_ms=dist(comb_gaps) if comb_gaps else None,
        real_delay_ms=dist(real_delays) if real_delay_ok else None,
        fill_delay_ms=dist(fill_delays) if fill_delay_ok else None,
        intervals=len(interval_kinds),
        paced_fills=paced_fills,
        off_center_fills=off_center_fills,
        missed_placement=offsets if off_center_fills is not None else None,
        late_fill_after_return_ms=dist(late_after_return) if late_after_return else None,
        empty_intervals=empty_intervals,
        useful_displays_per_joule=round(useful_per_j, 4) if useful_per_j is not None else None,
        soc_mj_per_paced_image=soc_mj_per_paced,
        consecutive_missed_midpoints=consecutive_missed,
        recovery_intervals=recovery_intervals,
        worst_transitions=dict(
            real_gap_max_ms=round(max(real_gaps), 4) if real_gaps else None,
            combined_gap_max_ms=round(max(comb_gaps), 4) if comb_gaps else None,
            real_delay_max_ms=round(max(real_delays), 4) if real_delay_ok else None,
            max_consecutive_missed_midpoints=consecutive_missed["max_streak"] if consecutive_missed else None,
            max_recovery_intervals=recovery_intervals["max_intervals"] if recovery_intervals else None,
        ),
    )


def combined_display(merged,events,hz,lo,hi,joules,seconds,gpu=(),*,score_120=False,captures=()):
    merged.sort()
    observed,quality=display_events([(a,b) for a,b,_ in merged],events,hz,lo,hi)
    gaps=display_gaps(observed,quality["expected"])
    real=sum(not merged[i][2] for i in observed)
    fills=len(observed)-real
    valid=mailbox_qualified(quality,gaps)
    # A fill can arrive one refresh before its successor after a long hold.
    # Measure spacing only across three contiguous, observed displays.
    placement=None
    if valid and fills:
        spans=[]
        for i,t in observed.items():
            if (not merged[i][2] or i-1 not in observed or i+1 not in observed
                    or merged[i-1][2] or merged[i+1][2]):
                continue
            spans.append((t-observed[i-1],observed[i+1]-t))
        if spans:
            placement=dict(samples=len(spans),before_ms=dist([a for a,b in spans]),
                           after_ms=dist([b for a,b in spans]),
                           midpoint_error_ms=dist([abs(a-b)/2 for a,b in spans]))
    result=dict(events=quality,qualified=valid,real=real,fills=fills,placement=placement,
                refresh_pairs=refresh_pairs(merged,observed,joules,seconds) if valid and score_120 else None,
                transition_pacing=transition_pacing(merged,observed,hz,joules,seconds) if valid else None,
                displayed_hz=len(observed)/seconds if valid else None,
                soc_mj_per_display=1000*joules/len(observed) if valid else None,
                gaps_ms=dist(gaps) if valid else None,
                bursts=burst_counts(gaps) if valid else None,
                gpu_ms=dist(gpu) if gpu else None)
    if score_120 and valid and 26<=real/seconds<=33:
        result["slow_pairs"]=slow_pairs(merged,observed,joules)
    if score_120 and captures:
        indices=[i for i,row in enumerate(merged) if not row[2]]
        paced=None
        if result["refresh_pairs"]:
            paced={j for j,i in enumerate(indices[:-1]) if merged[i+1][2] and i in observed and i+2 in observed
                   and on_refresh(observed[i],observed[i+1],observed[i+2])}
        result["recovery_60hz"]=recovery_stats([merged[i][:2] for i in indices],captures,
            [row[:2] for row in merged if row[2]],lo,hi,paced)
    return result


def midpoint_room(calls, captures, observed, hz, phase=1.13):
    """Counterfactual at 120 Hz on a qualified 60 Hz control. Never score displays from it."""
    if len(captures)!=len(calls) or not observed:
        return None
    tick=1000/120
    room=[]
    already=0
    counts={ms:0 for ms in (5.4,5.6,6.5,7.6)}
    for i,shown in observed.items():
        if i+1 not in observed:
            continue
        begin,following=captures[i][1],captures[i+1][1]
        present=calls[i][1]*1000/hz
        if not 0<begin<present<following:
            continue
        due=present+phase*tick
        free=min(following,shown+tick)-due
        room.append(free)
        already+=shown<=due
        if 1.65*tick<observed[i+1]-shown<2.35*tick:
            for ms in counts:
                counts[ms]+=free>=ms
    return dict(intervals=len(room),already_shown=already,room_ms=dist(room),
                modeled_fit={str(ms):n for ms,n in counts.items()}) if room else None


def slow_headroom(calls, captures, observed, hz):
    """Screen unfilled 120 Hz traces for confirmed display and time before the next drain."""
    if len(captures)!=len(calls):
        return None
    target=2.13*1000/120
    delays=[]
    confirmed=uniform=general=0
    for i,t in observed.items():
        if i+1 not in observed:
            continue
        submitted=calls[i][1]*1000/hz
        following=captures[i+1][1]
        if not submitted>0 or not following>0:
            return None
        delays.append(t-submitted)
        if t<=submitted+target:
            confirmed+=1
            room=following-submitted-target
            uniform+=room>=5.4
            general+=room>=7.6
    if not delays:
        return None
    return dict(intervals=len(delays),by_target=confirmed,uniform_room=uniform,
                general_room=general,present_end_to_display_ms=dist(delays))


def slow_pairs(merged,observed,joules):
    """Count correctly placed 30 → 60 fills on a qualified 120 Hz trace."""
    real=[i for i in observed if not merged[i][2]]
    tick=1000/120
    paced=uneven=0
    for i,j in zip(real,real[1:]):
        if j==i+1:
            continue
        if j!=i+2 or not merged[i+1][2]:
            raise ValueError("Ambiguous slow midpoint")
        gaps=observed[i+1]-observed[i],observed[j]-observed[i+1]
        if all(abs(x-2*tick)<=.5*tick for x in gaps):
            paced+=1
        else:
            uneven+=1
    return dict(intervals=len(real)-1,on_time=paced,off_center=uneven,
                empty=len(real)-1-paced-uneven,soc_mj_per_paced_image=1000*joules/(len(real)+paced))


def on_refresh(left,mid,right):
    tick=1000/120
    return max(abs(mid-left-tick),abs(right-mid-tick))<=tick*.25


def refresh_pairs(merged, observed, joules, seconds):
    """Score only interior 60 → 120 intervals on an already qualified trace."""
    real=[i for i in observed if not merged[i][2]]
    if len(real)<2 or not 59<=len(real)/seconds<=61:
        return None
    ok=off=0
    for a,b in zip(real,real[1:]):
        if b==a+1:
            continue
        if b!=a+2 or not merged[a+1][2]:
            raise ValueError("Ambiguous midpoint")
        if on_refresh(observed[a],observed[a+1],observed[b]):
            ok+=1
        else:
            off+=1
    return dict(intervals=len(real)-1, on_time=ok, off_center=off, empty=len(real)-1-ok-off,
                coverage_pct=100*ok/(len(real)-1), soc_mj_per_paced_image=1000*joules/(len(real)+ok))


def recovery_stats(calls, captures, fills, lo, hi, paced=None):
    """Count submitted fills after a late callback followed by a catch-up at 60 Hz."""
    if len(calls)!=len(captures):
        return None
    tick=1000/120
    start=[a for a,_ in calls]
    owners={bisect_right(start,a)-1 for a,_ in fills}
    times=[row[0] for row in captures]
    gaps=[(b-a)/tick for a,b in zip(times,times[1:])]
    delays=[]
    display=[]
    # Require a steady lead-in and room for the same 12 source intervals
    # on either schedule. Include failures even if no fill was attempted.
    for i in range(6,len(calls)-12):
        if start[i-6]<lo or start[i+12]>=hi or i-1 not in owners:
            continue
        if (2.5<gaps[i-1]<3.5 and 0.5<gaps[i]<1.5 and abs(gaps[i]+gaps[i-1]-4)<.35
                and all(abs(g-2)<.35 for g in gaps[i-6:i-1])):
            delays.append(next((j for j in range(12) if i+j in owners),12))
            if paced is not None:
                display.append(next((j for j in range(12) if i+j in paced),12))
    return dict(pairs=len(delays),unrecovered_12=delays.count(12),
                missed_before_paced_display_capped_12=dist(display) if display else None,
                missed_before_submit_capped_12=dist(delays) if delays else None)


def slip_display(calls, fills, events, hz, lo, hi, joules, seconds, captures=()):
    """Require a unique preceding real presentation for each optional draw."""
    starts=[a for a,_ in calls]
    merged=[(a,b,False) for a,b in calls]
    last=-1
    for a,b in fills:
        index=bisect_right(starts,a)-1
        if (index<=last or a<=calls[index][1] or b<a or
                (index+1<len(calls) and b>=starts[index+1])):
            raise ValueError("Unpaired DX12 fill")
        merged.append((a,b,True))
        last=index
    return combined_display(merged,events,hz,lo,hi,joules,seconds,score_120=True,captures=captures)


def display_gaps(events,expected):
    """Only measure the overlay cadence when no unknown interval is bridged."""
    if expected<2 or len(events)!=expected:
        return []
    stamps=[events[i] for i in sorted(events)]
    gaps=[b-a for a,b in zip(stamps,stamps[1:])]
    return gaps if min(gaps)>0 else []


def burst_counts(gaps):
    """Count each long hold once even if both neighbors are short."""
    long=[i for i,gap in enumerate(gaps) if gap>=80]
    paired=sum((i>0 and gaps[i-1]<12) or (i+1<len(gaps) and gaps[i+1]<12) for i in long)
    return dict(intervals=len(gaps), short=sum(g<12 for g in gaps), long=len(long), paired=paired)


def display_coverage(events, edits):
    """Time between consecutive display events with a valid correction.

    Count repeats at their actual duration. Never extend a previous frame
    over a missing or dropped display event, or after the last observation.
    """
    covered = enhanced = integral = 0.
    intervals = 0
    for i,t in events.items():
        if i+1 not in events:
            continue
        dt=events[i+1]-t
        if dt<0:
            return None
        intervals+=1
        covered+=dt
        if edits[i][9]:
            source=edits[i][3]
            if not 0<source<=t or not edits[i][2]:
                raise ValueError("Invalid displayed correction")
            enhanced+=dt
            # Age starts at t-source and increases linearly while held.
            integral+=dt*(t-source+dt/2)
    if not covered:
        return None
    return dict(intervals=intervals, observed_ms=covered, enhanced_ms=enhanced,
                enhanced_pct=100*enhanced/covered, age_ms=integral/enhanced if enhanced else None)


def pickup_stats(rows, captures, calls, hz, lo, hi, late=False):
    """Join by the source stamp in the WGC-drain to Present interval.
    The observer's time is an upper bound on GPU completion, in host QPC ms.
    """
    if len(captures)!=len(calls) or hz<=0:
        raise ValueError("Missing pickup anchors")
    starts=[a*1000/hz for a,_ in calls]
    waits, packing, advance = [], [], []
    previous = -1
    for source,ready,queued in rows:
        i = bisect_left(starts,source)
        if (i>=len(calls) or i<=previous or
                not captures[i][2]<=source<=starts[i] or
                not source<=ready<=queued or (not late and ready<starts[i])):
            raise ValueError("Ambiguous or out-of-order worker input")
        previous=i
        if lo<=calls[i][0]<hi:
            waits.append(ready-source)
            packing.append(queued-ready)
            advance.append(calls[i][1]*1000/hz-queued)
    if not waits:
        raise ValueError("No independent input deliveries")
    return dict(delivered=len(waits),before_return=sum(d>0 for d in advance),
                source_to_observer_ms=dist(waits), observer_to_queue_ms=dist(packing),
                queue_lead_ms=dist(advance))


def workload(session, mode):
    """Exclude timing/energy comparisons across different player settings."""
    config = session["config"].copy()
    if (config["sync_mode"] or not config["enabled"] or not config["native_mode"]
            or not config["os_hdr_enabled"] or not session["effective_share_cpu"]):
        raise ValueError("Expected native HDR Async with Share CPU")
    # Only these explicit controls may change the host poll budget.
    if mode.endswith("-eco"):
        if config["rpc_polling_us"]!=250 or config["use_preset_polling"]:
            raise ValueError("Polling override was not applied")
    elif mode.endswith("-irq"):
        if config["rpc_polling_us"] or config["rpc_polling_pass2_us"] or config["use_preset_polling"]:
            raise ValueError("Expected interrupt-only pickup on both passes")
        config["rpc_polling_pass2_us"]=-1
    elif not config["use_preset_polling"]:
        raise ValueError("Missing preset polling policy")
    del config["rpc_polling_us"], config["use_preset_polling"]
    return config


def selection_stats(edits, calls, hz):
    """Count newly selected effects published during the preceding render interval.

    The return stamp can be later than GPU submission. This is an overlap
    diagnostic, not a count of updates that could have been shown earlier.
    """
    if len(edits) != len(calls) or len(calls) < 2 or hz <= 0:
        raise ValueError("Missing selection clocks")
    changed = overlapping = skipped = after_stall = 0
    gaps = []
    for prior, current, (_, end) in zip(edits, edits[1:], calls):
        gap = current[1] - prior[1]
        if gap < 0:
            raise ValueError("Unordered selection clocks")
        gaps.append(gap)
        if current[2] > prior[2]:
            changed += 1
            # Sequence jumps count intermediate publications the renderer
            # did not take. No inference-cost estimate is implied.
            jump=int(current[2]-prior[2])-1
            skipped+=jump
            if gap>80:
                after_stall+=jump
            overlapping += prior[1] < current[7] <= end * 1000 / hz
    return dict(changed=changed, published_during_previous_call=overlapping,
                selection_gap_ms=dist(gaps), skipped=skipped, skipped_after_80ms=after_stall,
                gaps_over_80ms=sum(g>80 for g in gaps), gaps_under_10ms=sum(g<10 for g in gaps))


def selection_window(early, edits, fresh, timed):
    """Publications newly available between the old and deferred selection points."""
    if len(early)!=len(edits) or any(not 0<t<=row[1] for t,row in zip(early,edits)):
        raise ValueError("Missing or unordered late selection timestamps")
    arrived = [i for i in fresh if early[i]<edits[i][7]<=edits[i][1]]
    return dict(gained=len(arrived), timed=sum(i in timed for i in arrived),
                window_ms=dist([edits[i][1]-early[i] for i in fresh]))


def dx_proxy_stages(rows, count):
    """Per-slot DX12 timestamps. Calibration maps the first marker onto host QPC."""
    if not rows or not count-3 <= len(rows) <= count:
        raise ValueError("Incomplete DX12 proxy observations")
    ready=0
    values=defaultdict(list)
    for row in rows:
        if len(row) not in (5,6) or not all(map(math.isfinite,row)):
            raise ValueError("Malformed DX12 proxy marker")
        signal,submit,start,span,early,*dispatch=row
        # Sub-millisecond negative offsets are clock calibration noise. Preserve them.
        if not (0<signal<=submit and start>=submit-1 and span>=0 and early in (0,1)):
            raise ValueError("Invalid DX12 proxy timeline")
        ready+=int(early)
        values["host"].append(submit-signal)
        values["start"].append(start-submit)
        values["span"].append(span)
        if dispatch:
            if not 0<=dispatch[0]<=span:
                raise ValueError("Invalid DX12 dispatch span")
            values["dispatch"].append(dispatch[0])
            values["tail"].append(span-dispatch[0])
    if "dispatch" in values and len(values["dispatch"])!=len(rows):
        raise ValueError("Mixed DX12 probe versions")
    return dict(samples=len(rows),ready=ready,ms={k:dist(v) for k,v in values.items()})


def draw_rate(load, chunks, hz, lo, hi):
    """Only compare runs covered by the same independent drawing workload."""
    if (load["chunks"] != chunks or load["hz"] != hz or not load["checksum"]
            or load["batches"] <= 0 or not load["start"] <= lo < hi <= load["end"]):
        raise ValueError("Invalid graphics load or coverage")
    return load["batches"] * hz / (load["end"] - load["start"])


def gpu_stages(rows,calls,hz,lo,hi,events,*,batch=False,mixed_fold=False):
    """Single-swapchain diagnostic. Refuse partial or ambiguous ID joins."""
    ordered=sorted(rows)
    if not ordered or len(rows)!=len(calls) or hz<=0:
        raise ValueError("Incomplete GPU clock coverage")
    groups=defaultdict(list)
    for i,(row,(begin,end)) in enumerate(zip(ordered,calls)):
        seq,proxy,draw,error,p0,p1,d0,d1=row
        # A batch or piggybacked submit folds proxy + draw together after acquisition.
        # Demand-gated folding may alternate between early proxy and folded single submit.
        valid_proxy = proxy==draw if batch else ((proxy==draw or 0<proxy<=begin*1000/hz) if mixed_fold else 0<proxy<=begin*1000/hz)
        if (seq!=i+1 or not 0<=error<.25 or not valid_proxy or not begin*1000/hz<=draw<=end*1000/hz
                or not proxy-error<=p0<=p1<=proxy+1000 or not draw-error<=d0<=d1<=draw+1000):
            raise ValueError(f"GPU calibration, ID or call mismatch at {i+1}: {row}")
        if not lo<=begin<hi:
            continue
        groups["calibration_error"].append(error)
        groups["proxy_start"].append(p0-proxy)
        groups["proxy_span"].append(p1-p0)
        groups["proxy_elapsed"].append(p1-proxy)
        # Compare intervals in the calibrated clock domain. Overlap can
        # include time preempted or waiting on a dependency within a span.
        if i:
            a,b=ordered[i-1][6:8]
            groups["prior_draw_overlap"].append(max(0,min(b,p1)-max(a,p0)))
        groups["draw_start"].append(d0-draw)
        groups["draw_span"].append(d1-d0)
        # CPU submissions and GPU execution overlap. Count only the
        # interval remaining after both prerequisites, never their sum.
        if i:
            groups["proxy_after_prior"].append(max(0,p0-max(proxy,ordered[i-1][7])))
        residual=max(0,d0-max(draw,p1))
        groups["draw_after_proxy"].append(residual)
        groups["close" if draw-proxy<2 else "separate"].append(residual)
        if i in events:
            if events[i]<d1-error:
                raise ValueError("Display precedes GPU completion")
            groups["after_draw"].append(events[i]-d1)
    if not groups:
        raise ValueError("Empty GPU interval")
    return dict(samples=len(groups["draw_start"]),displayed=len(groups.get("after_draw",[])),
                close=len(groups.get("close",[])),separate=len(groups.get("separate",[])),
                max_calibration_error_ns=round(max(groups["calibration_error"])*1e6),
                ms={k:dist(v) for k,v in groups.items()})


def elapsed_stages(rows,markers,calls,lo,hi):
    """The tiled draw query has a narrower scope than the command timestamps."""
    if not rows or len(rows)!=len(markers) or len(rows)!=len(calls):
        raise ValueError("Incomplete Qualcomm draw queries")
    elapsed=[]
    remainder=[]
    for i,((seq,value),row,(start,_)) in enumerate(zip(sorted(rows),sorted(markers),calls)):
        span=row[7]-row[6]
        if seq!=i+1 or seq!=row[0] or not 0<value<=span+.001:
            raise ValueError("Invalid elapsed query value or presentation ID")
        if lo<=start<hi:
            elapsed.append(value)
            remainder.append(max(0,span-value))
    if not elapsed:
        raise ValueError("No elapsed query in power window")
    return dict(tiled_draw=dist(elapsed),outside_draw=dist(remainder))


def fence_stages(fences,markers,calls,hz,lo,hi):
    """Bound post-fence time without treating a CPU wake as device time."""
    if not fences or len(fences)!=len(markers) or len(markers)!=len(calls):
        raise ValueError("Incomplete capture fence trace")
    ready=0
    values=defaultdict(list)
    ordered=sorted(markers)
    for i,(f,m,(begin,_)) in enumerate(zip(fences,ordered,calls)):
        seq,signal,pending,observed,early=f
        frame,submit,_,error,start,*_=m
        if (seq!=i+1 or frame!=seq or not 0<signal<=pending<=observed
                or early not in (0,1) or not signal<=submit<=start+error
                or (early and observed>submit) or pending>start+error):
            raise ValueError(f"Misaligned capture fence {i+1}")
        if not lo<=begin<hi:
            continue
        ready+=int(early)
        values["ready_by"].append(observed-signal)
        values["pending_min"].append(max(0,pending-submit))
        values["pending_max"].append(max(0,min(observed,start+error)-submit))
        values["dispatch_min"].append(max(0,start-error-max(submit,observed)))
        values["dispatch_max"].append(max(0,start+error-max(submit,pending)))
        if i:
            # Exclude all time overlapping the previous draw, even on a
            # separate lane. This is a conservative residual, not causality.
            prior=ordered[i-1]
            prior_end=prior[7]+prior[3]
            values["residual_min"].append(max(0,start-error-max(submit,observed,prior_end)))
    return dict(ready=ready,samples=len(values["ready_by"]),
                ms={k:dist(v) for k,v in values.items()})


def timed_budget(edits,calls,events,shown,hz):
    """Additive means on identical confirmed corrections. Keep API bracket
    differences visible by grouping selection and submission together."""
    if not shown or hz<=0:
        raise ValueError("Missing confirmed correction times")
    totals=Counter()
    for i in shown:
        source,offer,run,done,published=edits[i][3:8]
        call=calls[i][0]*1000/hz
        display=events[i]
        if not 0<source<=offer<=run<=done<=published<=call<=display:
            raise ValueError("Unordered correction journey")
        totals.update(dict(input=offer-source,mailbox=run-offer,network=done-run,
                           publish=published-done,selection=call-published,
                           display=display-call,total=display-source))
    return {k:ms/len(shown) for k,ms in totals.items()}


def game_clock_gap(stamps, capture_ms):
    """Flag long holes contradicted by continuing capture. Never replace game FPS with capture FPS."""
    if len(stamps)<2:
        return None
    callbacks=sorted({r[0]/1000 for r in capture_ms if r and r[0]>0})
    for left,right in sorted(zip(stamps,stamps[1:]),key=lambda ab:ab[1]-ab[0],reverse=True):
        if right-left<.25:
            break
        count=bisect_right(callbacks,right)-bisect_right(callbacks,left)
        if count>=5:
            return dict(gap_ms=round((right-left)*1000,3),callbacks=count)
    return None


def summary(path, power, game_pid=None, graphics=None, cooperative=False, window=0, rate=0, producer_ticks=None, *, warmup_seconds=None):
    session = json.loads(path.read_bytes())
    h = session["hybrid"]
    route = path.stem.split("-",1)[1]
    if cooperative:
        route=route.removesuffix(f"-w{window}").removesuffix(f"-g{graphics}")
    dx = route in DX12_MODES
    if (not h["frames"] or h["frames"] != (session["overlap_frames"] if dx else h["vulkan_frames"])
            or h["vulkan_failed"] or h["cpu_frames"] or session["dx12_failed"]
            or session["capture"]["actual"]!="Window WGC" or session["capture"]["retries"]
            or not session["config"]["hdr_active"] or not session["config"]["local_motion"]
            or session["hybrid_check"] or not h["gpu_refinements"]
            or session["vk_staged"] != ("staged" in route)
            or session["vk_late"] != ("late" in route.split("-"))):
        raise ValueError("Unexpected path or diagnostic work: "+path.stem)
    hz=session["qpc_frequency"]
    start,end=session["qpc_window"]
    epoch,wall_end=session["wall_window_epoch_ms"]
    duration=(end-start)/hz
    if duration<9 or abs(wall_end-epoch-duration*1000)>100:
        raise ValueError("Short run or clock shift")
    # Restrict wall-clock energy and correction counts to the same measured span.
    margin=4 if duration>=30 else 2
    if warmup_seconds is not None and (warmup_seconds != 4 or duration < 12):
        raise ValueError("Invalid predeclared display warmup")
    warmup=warmup_seconds or margin
    points=[s["ts"] for s in power if epoch+warmup*1000<=s["ts"]<=wall_end-margin*1000
            and {"SOC","NPU","GPU"}<=s["power_mw"].keys()]
    if (len(points)<4 or max(b-a for a,b in zip(points,points[1:]))>1600
            or points[-1]-points[0]<(duration-warmup-margin-2.5)*1000):
        raise ValueError("Power sampling gap")
    first,last=points[0],points[-1]
    rails=window_power(power,(first,last))
    seconds=(last-first)/1000
    if not all(k in rails and abs(rails[k]["covered_s"]-seconds)<.002 for k in ("SOC","GPU","NPU")):
        raise ValueError("Incomplete rail coverage")
    lo,hi=[start+(v-epoch)*hz/1000 for v in (first,last)]
    calls,edits=h["api_calls"],h["effect_clock_ms"]
    if not calls or len(calls)!=len(edits):
        raise ValueError("Missing effect clock")
    with path.with_suffix(".csv").open(encoding="utf-8-sig", newline="") as stream:
        events,quality=display_events(calls,csv.DictReader(stream),hz,lo,hi)
    partial,shown={},{}
    taps=[]
    stages=defaultdict(list)
    prev=0
    cached=0
    for i,((a,b),row) in enumerate(zip(calls,edits)):
        _,pick,seq,source,offer,run,done,published,taken,accepted = row[:10]
        if not lo<=a<hi:
            if a<lo and accepted:
                prev=seq
            continue
        taps.append(a*1000/hz)
        if i in events and len(h.get("capture_clock_ms",()))==len(calls):
            callback,begin,dequeued,_=h["capture_clock_ms"][i]
            if 0<begin<=dequeued<=a*1000/hz<=events[i]:
                stages["dequeue_to_display"].append(events[i]-dequeued)
                if 0<callback<=begin<=dequeued:
                    stages["callback_to_display"].append(events[i]-callback)
        if not accepted or not seq or seq<=prev:
            continue
        # A cache hit publishes an updated temporal decode with no graph
        # completion. Retain the call and energy, exclude it from fresh work.
        if done==0 and 0<source<=offer<=run<=published<=taken<=a*1000/hz:
            cached+=1
            prev=seq
            if cached>session.get("counters",{}).get("reused_graph_calls",0):
                raise ValueError("Missing graph completion without cache reuse")
            continue
        if not 0<source<=offer<=run<=done<=published<=taken<=a*1000/hz:
            raise ValueError("Invalid neural timestamps")
        prev=seq
        partial[i]=seq
        stages["source_to_offer"].append(offer-source)
        stages["pending"].append(run-offer)
        stages["inference"].append(done-run)
        stages["published_to_call"].append(a*1000/hz-published)
        stages["fresh_age"].append(a*1000/hz-source)
        if i in events:
            shown[i]=events[i]-source
            stages["timed_fresh_call_to_display"].append(events[i]-a*1000/hz)
    if len(partial)<10 or len(taps)<20:
        raise ValueError("Insufficient corrections")
    if shown:
        if min(shown.values()) < 0:
            raise ValueError("Display before source")
        stages["timed_fresh_age"]=list(shown.values())
    stages["gap"]=[b-a for a,b in zip(taps,taps[1:])]
    visible=display_gaps(events,len(taps))
    if visible:
        stages["display_gap"]=visible
    if game_pid:
        from scripts.qnn_game_trace import renderer_stats
        source_path=path.with_suffix(".game.csv")
        game = renderer_stats(source_path,game_pid,session)
        with source_path.open(encoding="utf-8-sig",newline="") as file:
            stamps=[int(row["present_start_qpc"])/hz for row in csv.DictReader(file)]
        gap=game_clock_gap([s for s in stamps if start<=s*hz<=end],h.get("capture_clock_ms",()))
        if gap:
            game["capture_during_gap"]=gap
            game["status"]="conflicting clocks"
    elif producer_ticks is not None:
        stamps=[tick/hz for tick in producer_ticks]
    else:
        stamps=[float(line.split()[2]) for line in path.with_suffix(".source.txt").read_text().splitlines()]
    source=[s for s in stamps if lo<=s*hz<hi]
    if len(source)<10 or any(b<=a for a,b in zip(source,source[1:])):
        raise ValueError("Missing source")
    stages["source_gap"]=[(b-a)*1000 for a,b in zip(source,source[1:])]
    result=dict(mode=route,samples=len(partial),seconds=seconds,warmup_s=warmup,source_hz=len(source)/seconds,
                presented_hz=len(taps)/seconds,fresh_hz=len(partial)/seconds,
                watts={k:v["mean_w"] for k,v in rails.items()},
                soc_mj=1000*rails["SOC"]["energy_j"]/len(partial),
                timed_mj=1000*rails["SOC"]["energy_j"]/len(shown) if shown else None,
                events=quality, timed_fresh=len(shown), thermal_end=session["thermal_state"],
                gaps_over_25=sum(x>25 for x in stages["gap"]),
                ms={k:dist(v) for k,v in stages.items()})
    if visible:
        result["bursts"]=burst_counts(visible)
    if dx and "slip" in h:
        slip=h["slip"]
        shadow_camera=route in ("dx12-slip-camera-shadow","dx12-slip-camera-tracks-shadow","dx12-slip-camera-accel-shadow")
        if shadow_camera or route.startswith("dx12-framewarp"):
            result["camera_stats"]=camera_stats(slip,shadow=shadow_camera)
            if session.get("warp_poll"):
                result["poll_counts"]=session["poll_counts"]
        if shadow_camera and (slip["samples"]!=h["mapped"] or slip["calls"]):
            raise ValueError("Incomplete camera observation or unexpected shadow present")
        with path.with_suffix(".csv").open(encoding="utf-8-sig",newline="") as stream:
            result["slip_display"]=slip_display(calls,slip["calls"],csv.DictReader(stream),
                                                hz,lo,hi,rails["SOC"]["energy_j"],seconds,h.get("capture_clock_ms",()))
        if session.get("presentation_samples"):
            from scripts.presentation_audit import framewarp_audit
            with path.with_suffix(".csv").open(encoding="utf-8-sig", newline="") as stream:
                result["dxgi_audit"]=framewarp_audit(session,csv.DictReader(stream),(lo,hi))
        result["slip"]={k:v for k,v in slip.items() if k not in ("calls","layer_calls","retry_calls","lens_indices","lens_calls","depth_tags","depth_calls")}
        result["low_grid"]={k:h.get(k,0) for k in ("low_swaps","low_restores","low_compares","low_checks")}
        result["slip"]["submitted"]=len(slip["calls"])
        if "degrade_transitions" in slip and duration>0:
            result["slip"]["state_switches_per_min"]=round(slip["degrade_transitions"]*60/duration,4)
        if (not slip["calls"] and result["slip_display"]["qualified"] and
                23<=result["presented_hz"]<=33):
            result["slow_headroom_120hz"]=slow_headroom(calls,h.get("capture_clock_ms",()),events,hz)
        result["recovery_60hz"]=result["slip_display"].pop("recovery_60hz",None)
        if (route=="dx12" and not slip["calls"] and result["slip_display"]["qualified"]
                and 59<=result["source_hz"]<=61):
            capture_times=h.get("capture_clock_ms",())
            result["midpoint_model_120hz"]=midpoint_room(calls,capture_times,events,hz)
            result["ground_model_120hz"]=midpoint_room(calls,capture_times,events,hz,1.03)
    if "vk_warp" in h:
        with path.with_suffix(".csv").open(encoding="utf-8-sig", newline="") as stream:
            result["warp_display"]=warp_display(calls,h["vk_warp"]["predictions"],csv.DictReader(stream),
                                                hz,lo,hi,rails["SOC"]["energy_j"],seconds)
        result["warp_history"]={k:v for k,v in h["vk_warp"].items() if k not in ("predictions","plan","timing","suitability","stages","queue_probes","draws","support","hierarchy",
            "original","original_wide","reasons","original_reasons","camera","original_camera")}
        if session.get("vk_warp_predict"):
            result["motion_admission"]=motion_admission(h["vk_warp"],session["vk_warp_predict"])
        if session.get("vk_warp_queue"):
            result["warp_residence"]=warp_residence(h["vk_warp"])
        if session.get("vk_warp_draw"):
            result["warp_draw"]=warp_draw(h["vk_warp"],session["vk_warp_draw"])
        if session.get("vk_warp_probe"):
            result["warp_probe"]=warp_probe(h["vk_warp"],session["vk_warp_probe"])
        if session.get("vk_warp_support"):
            result["warp_support"]=warp_support(h["vk_warp"])
        if session.get("vk_warp_hierarchy"):
            result["hierarchy"]=hierarchy_shadow(h["vk_warp"])
        if session.get("vk_field_compare"):
            result["field_comparison"]=field_comparison(h["vk_warp"])
        if session.get("vk_warp_field"):
            w=result["warp_history"]
            w["fields_used_early"]=w["starts"]-w.get("field_deferred",0)
            w["fields_unused"]=w["capture_fields"]-w["fields_used_early"]
            w["fields_saved"]=w.get("field_chances",w["capture_fields"])-w["capture_fields"]-w.get("field_deferred",0)
        if session.get("vk_warp_guided"):
            result["camera_guidance"]=camera_guidance(h["vk_warp"])
        if session.get("vk_warp_pair"):
            result["paired_motion"]=paired_motion(h["vk_warp"])
        if session.get("vk_warp_stages"):
            result["warp_stages"]=warp_stages(h["vk_warp"])
        if "gates" in h["vk_warp"]:
            result["warp_attempts"]=warp_attempts(h["vk_warp"])
        if plan:=h["vk_warp"].get("plan"):
            result["warp_timing"]={key:dist(list(values)) for key,values in zip(
                ("source_ms","prior_ms","arrival_ms","lead","target_ms"),zip(*plan))}
    if shown:
        result["timed_budget_ms"]=timed_budget(edits,calls,events,shown,hz)
    if bool(h.get("vk_clocks"))!=(route in CLOCK_MODES):
        raise ValueError("Unexpected GPU clock mode")
    if route in CLOCK_MODES:
        result["gpu"]=gpu_stages(
            h["vk_clocks"],calls,hz,lo,hi,events,
            batch=session.get("vk_batch",False) or session.get("vk_piggyback_proxy",False),
            mixed_fold=session.get("vk_demand_proxy",False),
        )
        if session.get("vk_elapsed"):
            result["gpu"]["ms"].update(elapsed_stages(h["vk_elapsed_ms"],h["vk_clocks"],calls,lo,hi))
        if route in ZERO_MODES and "fence" in h["vk_direct"]:
            result["fence"]=fence_stages(h["vk_direct"]["fence"],h["vk_clocks"],calls,hz,lo,hi)
    coverage=display_coverage(events,edits)
    if coverage:
        result["coverage"]=coverage
    result["cached_publications"]=cached
    result["full_session_selection"] = selection_stats(edits,calls,hz)
    producer = session["async_handoff"]
    result["full_session_handoff"] = dict(offers=h["offers"], executed=producer["executed_qnn_samples"],
                                         published=producer["fresh_effects_published"],
                                         consumed=producer["fresh_effects_consumed"],
                                         early=h["early_offers"], mapped=h["mapped"],
                                         wakes=h["early_wakes"], retired_busy=h["vulkan_busy"])
    late = route in LATE_MODES
    check_cadence(session,route)
    pacing=pacing_stats(session,route)
    if session.get("vk_dx_time"):
        result["dx_proxy"]=dx_proxy_stages(h.get("vk_dx_stages",[]),h["vulkan_frames"])
    elif h.get("vk_dx_stages"):
        raise ValueError("Unexpected DX12 proxy observations")
    if route in ZERO_MODES:
        result["direct_wgc"]={k:v for k,v in h["vk_direct"].items() if k!="fence"}
        result["direct_wgc"]["copies"]=h["local_copies"]
        if "vk_gate" in h:
            gate=h["vk_gate"]
            result["gate"]={k:v for k,v in gate.items() if k!="age"}
            if gate["age"]:
                result["gate"]["age"]=dist(gate["age"])
    if "mailbox" in route:
        result["mailbox_qualified"]=mailbox_qualified(quality,visible)
    if route in PRESENT_MODES:
        result["meter"]=h["vk_present"]
    if pacing:
        result["pacing"]=pacing
    motion=shadow_stats(session,route)
    if motion:
        result["shadow"]=motion
    direct = route in PACK_MODES
    # DX12 also packs into the mapped ring. Keep Vulkan route checks separate.
    ring = dx and session.get("dx12_grid_ring",False) and not session.get("dx12_host_grid",False)
    if route in DX12_TRIALS:
        for field, flag in (("warp_tracks", "--dx12-warp-tracks"), ("warp_fixed","--dx12-warp-fixed"),
                            ("fence_pack", "--dx12-fence-pack"), ("draw_fit", "--dx12-draw-fit"),
                            ("quiet_worker", "--dx12-quiet-worker"), ("quiet_present", "--dx12-quiet-present")):
            if session.get(field, False) != (flag in DX12_TRIALS[route]):
                raise ValueError("Wrong DX12 scheduling trial")
        if session.get("warp_cap",False)!=bool({"--dx12-warp-cap","--dx12-warp-fixed"}.intersection(DX12_TRIALS[route])):
            raise ValueError("Wrong core cap trial")
        if session.get("warp_nominal",False)!=bool({"--dx12-warp-nominal","--dx12-warp-cap","--dx12-warp-fixed"}.intersection(DX12_TRIALS[route])):
            raise ValueError("Wrong duty power trial")
        if "worker_wakes" in session and route.startswith("dx12-framewarp"):
            result["worker_session"]=helper_stats(session)
        if session.get("fence_pack") or session.get("draw_fit"):
            if not ring or not h.get("direct_bytes"):
                raise ValueError("DX12 scheduling trial did not use the grid ring")
            if session.get("fence_pack"):
                result["fence_pack"]=fence_pack_stats(h["fence_pack"])
    if route.startswith("dx12-framewarp") and not (ring and session.get("framewarp_player") and
            session.get("warp_forecast") and h.get("direct_bytes") and (sum(h["slip"]["window"]) or h["slip"].get("bypassed"))):
        raise ValueError("Player Framewarp did not run")
    if route.startswith("dx12-slip-") and (not ring or not h.get("direct_bytes") or
            session.get("dx12_warp") != (1 if route.endswith("shadow") else 2)
            or session.get("warp_cubic",False) != ("--dx12-warp-cubic" in DX12_TRIALS[route])
            or session.get("ground",False) != ("--ground-effect" in DX12_TRIALS[route])
            or session.get("ground_clock",False) != ("--ground-clock" in DX12_TRIALS[route])
            or session.get("ground_fresh",False) != ("--ground-fresh" in DX12_TRIALS[route])
            or session.get("ground_guard",False) != ("--ground-guard" in DX12_TRIALS[route])
            or session.get("ground_taper",False) != ("--ground-taper" in DX12_TRIALS[route])
            or session.get("ground_steady",False) != ("--ground-steady" in DX12_TRIALS[route])
            or session.get("ground_coast",False) != ("--ground-coast" in DX12_TRIALS[route])
            or session.get("ground_advance",False) != ("--ground-advance" in DX12_TRIALS[route])
            or session.get("ground_room",False) != ("--ground-room" in DX12_TRIALS[route])
            or session.get("ground_recover",False) != ("--ground-recover" in DX12_TRIALS[route])
            or session.get("warp_reserve",False) != ("--dx12-warp-reserve" in DX12_TRIALS[route])
            or session.get("warp_forecast",False) != ("--dx12-warp-forecast" in DX12_TRIALS[route])
            or session.get("warp_adaptive",False) != ("--dx12-warp-adaptive" in DX12_TRIALS[route])
            or session.get("warp_early",False) != ("--dx12-warp-early" in DX12_TRIALS[route])
            or session.get("warp_camera",False) != route.startswith("dx12-slip-camera-")
            or session.get("soc_governor") != ("--soc-governor" in DX12_TRIALS[route])
            or session.get("dx12_uma_proxy") != ("--dx12-uma-proxy" in DX12_TRIALS[route])):
        raise ValueError("Unexpected Slipstream mode")
    if (session.get("vk_select",False)!=late or session.get("vk_hpm",False)!=(route in ("hpm","packed-hpm"))
            or session.get("vk_pack",False)!=direct or (not ring and bool(h.get("direct_bytes"))!=direct)):
        raise ValueError("Unexpected selection mode")
    if late and h.get("early_selection_ms"):
        result["late"] = selection_window(h["early_selection_ms"],edits,partial,shown)
    result["direct_bytes"] = h.get("direct_bytes",0)
    if (late and route not in CADENCE_MODES) or route in ("pickup","second","compute"):
        if session.get("vk_lane",0)!=INPUT_LANES.get(route,0):
            raise ValueError("Unexpected Vulkan input queue")
        worker=session["async_handoff"]["vk_pickup"]
        if (not session["vk_pickup"] or worker["accepted"]!=len(worker["clock_ms"])
                or h["offers"]!=worker["accepted"] or h["early_offers"]):
            raise ValueError("Mixed or incomplete worker trace")
        result["worker"]=pickup_stats(worker["clock_ms"],h["capture_clock_ms"],calls,hz,lo,hi,late)
        if "gpu" in result:
            # pickup_stats checked each mapping against the capture bracket.
            starts=[a*1000/hz for a,_ in calls]
            markers=sorted(h["vk_clocks"])
            delays=[]
            for source,observed,_ in worker["clock_ms"]:
                i=bisect_left(starts,source)
                if lo<=calls[i][0]<hi:
                    delays.append(observed-markers[i][5])
            result["gpu"]["ms"]["proxy_to_observer"]=dist(delays)
    result["first_ms"]=first
    if graphics:
        load = json.loads(path.with_suffix(".load.json").read_bytes())
        if load.get("window",0)!=window or load.get("rate",0)!=rate:
            raise ValueError("Wrong cooperative limits")
        if load.get("cooperative",False)!=cooperative:
            raise ValueError("Wrong producer layout")
        result["load_batches_per_s"] = draw_rate(load, graphics, hz, lo, hi)
        if rate and abs(result["load_batches_per_s"]-rate)>max(.5,.02*rate):
            raise ValueError("Producer missed its requested batch rate")
        result["load_checksum"] = load["checksum"]
        if cooperative:
            result["producer"]=dict(groups=graphics,window=window,rate=rate)
    result["soc_series"]=[[(s["ts"]-first)/1000,s["power_mw"]["SOC"]/1000] for s in power
                          if first<=s["ts"]<=last and "SOC" in s["power_mw"]]
    if game_pid:
        # Renderer counters cover the full session, unlike the trimmed rail window.
        result["game_full_session"] = game
        if game.get("capture_during_gap"):
            result["raw_source_hz"]=result["source_hz"]
            result["source_hz"]=None
    if len(shown) == len(partial):
        stamps = [events[i] for i in shown]
        if all(b > a for a, b in zip(stamps, stamps[1:])):
            intervals=[b-a for a,b in zip(stamps, stamps[1:])]
            result["ms"]["fresh_display_gap"] = dist(intervals)
            # A long interval counts only for the time beyond 80 ms. This
            # metric cannot be inferred from submission or selection clocks.
            result["overdue_pct"]=100*sum(max(0,x-80) for x in intervals)/sum(intervals)
    if duration>=40:
        for label,edge in (("early",first),("late",last-15000)):
            p=window_power(power,(edge,edge+15000))
            if "SOC" not in p:
                raise ValueError("Missing sustained samples")
            q=start+(edge-epoch)*hz/1000
            result.setdefault("sustained",{})[label]=dict(soc_w=p["SOC"]["mean_w"],
                               fresh_hz=sum(q<=calls[i][0]<q+15*hz for i in partial)/15)
    return result


def mirrored_results(runs):
    """Pool energy and counts only for two complete, ordered Mode 8 traces."""
    result={}
    for key,first in runs.items():
        if not key.startswith("0-") or "1-"+key[2:] not in runs:
            continue
        mode=key[2:]
        pair=(first,runs["1-"+mode])
        def complete(row):
            if row.get("game_full_session",{}).get("capture_during_gap"):
                return False
            # A complete real-only stream can hide a dropped or missing
            # optional Present. Require its combined display trace too.
            if "slip_display" in row and not (row["slip_display"] or {}).get("qualified"):
                return False
            if row.get("mode","").removesuffix("-eco").endswith("-fill") and not row.get("warp_display",{}).get("qualified"):
                return False
            q=row["events"]
            count=q["expected"]
            return (count>=20 and q.get("timed")==count and q.get("flagged")==0
                    and q.get("modes")=={"8":count}
                    and row.get("bursts",{}).get("intervals")==count-1
                    and row.get("coverage",{}).get("intervals")==count-1
                    and row["timed_fresh"]>0)
        if not all(map(complete,pair)):
            result[mode]={"qualified":False}
            continue
        seconds=sum(r["seconds"] for r in pair)
        fresh=sum(r["timed_fresh"] for r in pair)
        def mean(read):
            return sum(read(r)*r["seconds"] for r in pair)/seconds
        watts={k:mean(lambda r:r["watts"][k]) for k in ("SOC","GPU","MEMORY","NPU")
               if all(k in r["watts"] for r in pair)}
        observed=sum(r["coverage"]["observed_ms"] for r in pair)
        result[mode]=dict(qualified=True,seconds=seconds,source_hz=mean(lambda r:r["source_hz"]),
                          timed_hz=fresh/seconds,timed_mj=1000*seconds*watts["SOC"]/fresh,
                          watts=watts,enhanced_pct=100*sum(r["coverage"]["enhanced_ms"] for r in pair)/observed,
                          **{k:sum(r["bursts"][k] for r in pair) for k in ("intervals","long","paired")})
        # Reuse the same display IDs and power windows. A 60->120 segment
        # cannot contribute evidence to a 30->60 result (or vice versa).
        pacing=[r.get("slip_display",{}).get("transition_pacing") for r in pair]
        if (all(p and p.get("paced_fills") is not None for p in pacing)
                and pacing[0]["cadence_band"]==pacing[1]["cadence_band"] and watts["SOC"]>0):
            totals={k:sum(p[k] for p in pacing)
                    for k in ("real_frames","fill_frames","intervals","paced_fills")}
            useful=totals["real_frames"]+totals["paced_fills"]
            result[mode]["framewarp"]=dict(cadence_band=pacing[0]["cadence_band"],**totals,
                useful_hz=useful/seconds,useful_displays_per_joule=useful/(seconds*watts["SOC"]))
    return result


def comparison_html(runs):
    """Offline plot. Draw each run on the same zero-based scale, including power excursions."""
    from html import escape
    import math

    page = ["""<!doctype html><meta charset="utf-8"><meta name="viewport" content="width=device-width">
<title>HexEn · Async comparison</title><style>
body{background:#10151c;color:#e4e9ef;font:16px/1.5 system-ui;margin:4% auto;max-width:1024px;padding:0 16px}
h1{font-size:clamp(25px,4vw,38px);letter-spacing:-.025em;margin:0}h2{font-size:19px;margin:26px 0 4px}
p{color:#b3c1d4;margin:.4em 0 1em}.scroll{overflow-x:auto}
table{width:100%;white-space:nowrap;border-collapse:collapse;font-variant-numeric:tabular-nums}
th,td{text-align:right;padding:.45em .6em;border-bottom:1px solid #344254}
tr>:first-child{text-align:left}th{font-size:14px;color:#bfcbda}svg{width:100%;display:block}
figure{margin:0}section{display:grid;grid-template-columns:repeat(auto-fit,minmax(min(360px,100%),1fr));gap:1em}
figcaption{font-size:14px}b{color:#76e2cc}
</style><b>HEXEN &nbsp; / &nbsp; RENDERER LAB</b><h1>Async timing &amp; power</h1>
<p>Measured intervals exclude startup and shutdown. Watts cover the whole SoC including the source.
Fresh/s counts new corrections accepted by the player. Timed/s counts only those with a matched
Windows display event on that call. Energy is reported per accepted and per timed correction.
Cached publications are excluded from both counts. GPU and NPU readings can overlap with other rails.</p>"""]
    order = sorted(runs, key=lambda k: runs[k]["first_ms"])
    def table(columns,rows=runs,keys=order):
        page.append('<div class="scroll"><table><thead><tr><th>Run</th>')
        for title, _ in columns:
            page.append('<th scope="col">'+escape(title)+'</th>')
        page.append('</tr></thead><tbody>')
        for k in keys:
            page.append('<tr><th scope="row">'+escape(k)+'</th>')
            for _, read in columns:
                v=read(rows[k])
                cell="—" if v is None else f"{v:.2f}" if isinstance(v,float) else escape(str(v))
                page.append('<td>'+cell+'</td>')
            page.append('</tr>')
        page.append('</tbody></table></div>')
    pairs=mirrored_results(runs)
    if pairs:
        page.append('<h2>Both blocks combined</h2><p>Requires complete ordered Mode 8 display events in both runs. '
                    'Rates and power use the measured seconds. Energy uses total joules per timed correction. '
                    'A complete trace alone does not qualify a schedule for release.</p>')
        table([("Trace",lambda r:"Complete" if r["qualified"] else "Excluded"),
               ("Source/s",lambda r:r.get("source_hz")),("Timed/s",lambda r:r.get("timed_hz")),
               ("Enhanced %",lambda r:r.get("enhanced_pct")),("Long",lambda r:r.get("long")),
               ("Paired",lambda r:r.get("paired")),("Intervals",lambda r:r.get("intervals")),
               ("SoC W",lambda r:r.get("watts",{}).get("SOC")),("GPU W",lambda r:r.get("watts",{}).get("GPU")),
               ("Memory W",lambda r:r.get("watts",{}).get("MEMORY")),("mJ/timed",lambda r:r.get("timed_mj"))],
              pairs,list(pairs))
        page.append('<h2>Individual runs</h2>')
    table([("Span (s)",lambda r:r["seconds"]),("Source/s",lambda r:r["source_hz"]),
           ("Calls/s",lambda r:r["presented_hz"]),("Fresh/s",lambda r:r["fresh_hz"]),
           ("Timed/s",lambda r:r["timed_fresh"]/r["seconds"] if r["timed_fresh"] else None),
           ("SoC W",lambda r:r["watts"]["SOC"]),("GPU W",lambda r:r["watts"]["GPU"]),
           ("Memory W",lambda r:r["watts"].get("MEMORY")),
           ("NPU W",lambda r:r["watts"]["NPU"]),("mJ/fresh",lambda r:r["soc_mj"]),
           ("mJ/timed",lambda r:r.get("timed_mj"))])
    if runs and all(r.get("game_full_session") for r in runs.values()):
        page.append("<h2>Game pacing</h2><p>Game submissions across the entire session, including warm-up. "
                    "The overlay and its optional fills are measured separately. FPS is suppressed when "
                    "capture continues across a long game event gap. Raw counts are retained.</p>")
        table([("Clock",lambda r:r["game_full_session"].get("status")),
               ("Capture callbacks in gap",lambda r:r["game_full_session"].get("capture_during_gap",{}).get("callbacks")),
               ("Game FPS",lambda r:None if r["game_full_session"].get("capture_during_gap") else r["game_full_session"]["fps"]),
               ("Median ms",lambda r:r["game_full_session"]["between_presents_ms"]["median"]),
               ("p95 ms",lambda r:r["game_full_session"]["between_presents_ms"]["p95"]),
               ("p99 ms",lambda r:r["game_full_session"]["between_presents_ms"]["p99"]),
               ("Over 50 ms",lambda r:r["game_full_session"]["over_50_ms"]),
               ("Dropped",lambda r:r["game_full_session"]["dropped"])])
    if any("dxgi_audit" in r for r in runs.values()):
        page.append("<h2>DXGI display ID audit</h2><p>Confirmed IDs and refresh counts are independent "
                    "of PresentMon timestamps. Flagged events remain excluded from the primary score. "
                    "A 2+2 pair at 120 Hz has two refreshes on each side of the fill. Hides cover the whole session.</p>")
        table([(label,lambda r,k=k:r.get("dxgi_audit",{}).get(k)) for k,label in
               (("submitted","Submitted"),("confirmed","DXGI seen"),("pm_dropped","Flagged"),
                ("dropped_but_confirmed","Flagged but seen"),("unresolved","Unresolved"),
                ("overlay_hides_session","Hides"))] +
              [("2+2 pairs",lambda r:r["dxgi_audit"]["spacing"]["pairs"].get("2+2",0)
                                if r.get("dxgi_audit",{}).get("spacing") else None)])
    if any("fence_pack" in r for r in runs.values()):
        page.append("<h2>DX12 correction preparation</h2><p>Full session including warm-up. "
                    "Hits count reused uploads. Only the display trace can confirm presentation.</p>")
        table([(label,lambda r,k=k:r.get("fence_pack",{}).get(k))
               for k,label in (("queries","Checks"),("deferred","Skipped checks"),("pending","Draw busy"),("resumed","Fence wakes"),
                               ("retired","Retired"),("prepared","Prepared"),("hits","Reused"),
                               ("unused","Unused"),("mean_us","Mean pack us"),
                               ("room_4ms","4 ms opportunities"),("recovered_4ms","Busy at publication"))])
    if any(r.get("mode","").startswith(("dx12-slip-","dx12-framewarp")) for r in runs.values()):
        page.append("<h2>DX12 Slipstream</h2><p>Display rates include fills only on complete ordered "
                    "Mode 8 traces. Match counts and CPU time cover the whole session including warm-up. "
                    "For 60 FPS input the 120 Hz score credits an extra image only between two real images "
                    "with both spacings within 25% of 8.33 ms. Energy per paced image counts real images "
                    "plus these well-timed fills.</p>")
        table([("Fused draws",lambda r:r.get("slip",{}).get("fused")),
               ("Direct pack MiB",lambda r:r.get("direct_bytes",0)/1048576),
               ("Samples",lambda r:r.get("slip",{}).get("samples")),
               ("Valid patches",lambda r:r.get("slip",{}).get("valid")),
               ("Wide matches",lambda r:r.get("slip",{}).get("wide")),
               ("Stable patches",lambda r:r.get("slip",{}).get("stable") if "-camera-" in r["mode"] else None),
               ("Supported",lambda r:r.get("slip",{}).get("supported")),
               ("Submitted",lambda r:r.get("slip",{}).get("submitted")),
               ("Before draw finished",lambda r:r.get("slip",{}).get("before_draw_end")),
               ("Early supported",lambda r:r.get("slip",{}).get("early_supported")),
               ("Avoided waits",lambda r:r.get("slip",{}).get("avoided_wait")),
               *[(label,lambda r,i=i:(r.get("slip",{}).get("power_holds") or [None]*5)[i])
                 for i,label in enumerate(("AC unavailable","Invalid power","Thermal veto","45 W veto","Rearming"))],
               *[(label,lambda r,k=k:r.get("slip",{}).get("placement_"+k))
                 for k,label in (("good","DXGI centered"),("bad","DXGI uneven"),("unknown","DXGI unobserved"),
                                 ("skips","Placement cooldown"))],
               ("Slow recovery samples",lambda r:r.get("slip",{}).get("slow_samples")),
               ("Warm samples",lambda r:r.get("slip",{}).get("warm_samples")),
               ("Paired delays",lambda r:r.get("slip",{}).get("rejoined")),
               ("Recovery samples",lambda r:r.get("slip",{}).get("primed")),
               ("60 Hz delays after a fill",lambda r:(r.get("recovery_60hz") or {}).get("pairs")),
               ("No submission in 12 intervals",lambda r:(r.get("recovery_60hz") or {}).get("unrecovered_12")),
               ("Median misses before submission (cap 12)",lambda r:((r.get("recovery_60hz") or {})
                    .get("missed_before_submit_capped_12") or {}).get("p50")),
               ("Median misses before paced display (cap 12)",lambda r:((r.get("recovery_60hz") or {})
                    .get("missed_before_paced_display_capped_12") or {}).get("p50")),
               ("Power vetoes",lambda r:r.get("slip",{}).get("power_veto")),
               ("Backoff",lambda r:r.get("slip",{}).get("backoff")),
               ("Power bypass",lambda r:r.get("slip",{}).get("bypassed")),
               ("Real draw pending",lambda r:r.get("slip",{}).get("pending")),
               ("Comparable histories",lambda r:r.get("slip",{}).get("comparable")),
               ("Stable ≥10 regions",lambda r:r.get("slip",{}).get("stable_fields")),
               ("Capture clock only / equal steps only / both / verified extras",
                   lambda r:[r["camera_stats"]["clock"][k] for k in ("timed_only","equal_only","both","verified")]
                   if r.get("camera_stats",{}).get("clock") else None),
               ("Protected confirmation retries / matched IDs",lambda r:[r["slip"][k] for k in
                    ("confirmation_retries","retry_matches")] if "confirmation_retries" in r.get("slip",{}) else None),
               ("Confirmed retry fills and refresh intervals",lambda r:r.get("dxgi_audit",{}).get("retry_fill")),
               ("Perspective fits and reverse checks",lambda r:r.get("camera_stats",{}).get("lens")),
               ("Observer perspective fits and reverse checks",lambda r:r.get("camera_stats",{}).get("observer_lens")),
               ("Peak support with fixed and variable depth",lambda r:r.get("camera_stats",{}).get("depth_probe")),
               ("Additional observer decisions",lambda r:r.get("dxgi_audit",{}).get("opportunities",{}).get("perspective_added")),
               ("Variable depth verification",lambda r:r.get("camera_stats",{}).get("live_depth")),
               ("Depth opportunity timing",lambda r:r.get("dxgi_audit",{}).get("opportunities",{}).get("depth")),
               ("Depth fill spacing",lambda r:r.get("dxgi_audit",{}).get("depth_fill")),
               ("Perspective fill spacing",lambda r:r.get("dxgi_audit",{}).get("perspective_fill")),
               ("Observer-supported decisions",lambda r:r.get("dxgi_audit",{}).get("opportunities",{}).get("shadow_supported")),
               ("Empty four-refresh intervals with observer support",lambda r:r.get("dxgi_audit",{}).get("opportunities",{}).get("empty_four_tick")),
               ("Normal / short CPU waits / switches / failures",lambda r:r.get("poll_counts")),
               ("Eligible triples / measured votes / fixed votes / groups / reverse checks / passed / measured wins / fixed wins",
                    lambda r:r.get("slip",{}).get("acceleration")),
               ("Nominal duty samples",lambda r:r.get("slip",{}).get("nominal_samples")),
               ("Core cap backed off",lambda r:r.get("slip",{}).get("cap_backoff")),
               ("Dual regions / mature regions / mature fields / clusters / reverse checks / passed / recovered",
                    lambda r:r.get("slip",{}).get("tracks")),
               ("Retired spare slots used",lambda r:r.get("slip",{}).get("protected_slots")),
               ("Predictions missing HUD history",lambda r:r.get("slip",{}).get("missing_hold")),
               ("History resets / gaps / priming / irregular / comparable",lambda r:r.get("slip",{}).get("intervals")),
               ("Stationary / flat / residual / weak / ambiguous / tiny / edge",lambda r:r["slip"]["region_loss"][:7]
                    if r.get("slip",{}).get("region_loss") else None),
               ("No prior / reversed / scale change / velocity mismatch / stable",lambda r:r["slip"]["region_loss"][7:]
                    if r.get("slip",{}).get("region_loss") else None),
               ("Recovered by layers",lambda r:r.get("slip",{}).get("layer_fields")),
               ("Reverse matches",lambda r:r.get("slip",{}).get("inverse_valid")),
               ("Recovered by reverse check",lambda r:r.get("slip",{}).get("reverse_fields")),
               ("Recovered displays in window",lambda r:r.get("dxgi_audit",{}).get("layer_fill",{}).get("confirmed")),
               ("Legacy ≥10 regions",lambda r:sum(r["slip"]["base_votes"][10:])
                    if r.get("slip",{}).get("base_votes") else None),
               ("Selected ≥10 regions",lambda r:sum(r["slip"]["votes"][10:])
                    if r.get("slip",{}).get("base_votes") else None),
               ("Bidirectional patch matches",lambda r:r.get("slip",{}).get("phase_matches")),
               ("Fused guide reads",lambda r:r.get("slip",{}).get("fused_guides")),
               ("Using warm history",lambda r:r.get("slip",{}).get("seeded")),
               ("Qualified with warm history",lambda r:r.get("slip",{}).get("seeded_accepted")),
               ("Weak motion",lambda r:r.get("slip",{}).get("quality_veto")),
               ("Real unconfirmed",lambda r:r.get("slip",{}).get("unconfirmed")),
               ("Reservations",lambda r:r.get("slip",{}).get("reserved")),
               ("Reservation vetoes",lambda r:r.get("slip",{}).get("reservation_veto")),
               ("Draw budget vetoes",lambda r:r.get("slip",{}).get("draw_cost_veto")),
               *[(label,lambda r,i=i:(r.get("slip",{}).get("governor") or [None]*5)[i])
                 for i,label in enumerate(("Power hold","Recovery","Base","Cruise","Fill eligible"))],
               *[(label,lambda r,i=i:(r.get("slip",{}).get("window") or [None]*5)[i])
                 for i,label in enumerate(("Ready","Cadence veto","GPU cooldown","Missing feedback","Learning"))],
               ("Match µs",lambda r:1000*r["slip"]["match_ms"]/r["slip"]["samples"]
                    if r.get("slip",{}).get("samples") else None),
               ("Full trace",lambda r:"Yes" if r.get("slip_display",{}).get("qualified") else "Excluded"),
               ("Fills seen",lambda r:r.get("slip_display",{}).get("fills")),
               *[(label,lambda r,k=k:((r.get("slip_display",{}).get("transition_pacing") or {})
                                       .get("missed_placement") or {}).get(k))
                 for k,label in (("early","Early fills"),("late","Late fills"),
                                 ("uneven_successor","On time, uneven next real"))],
               *[(label,lambda r,k=k:(r.get("slip_display",{}).get("refresh_pairs") or {}).get(k))
                 for label,k in (("120 Hz coverage %","coverage_pct"),("Off-center","off_center"),
                                 ("Empty intervals","empty"),("mJ/paced image","soc_mj_per_paced_image"))],
               *[(label,lambda r,k=k:(r.get("slow_headroom_120hz") or {}).get(k))
                 for k,label in (("intervals","Slow control intervals"),("by_target","Real shown by 17.75 ms"),
                                 ("uniform_room","5.4 ms to spare"),("general_room","7.6 ms to spare"))],
               ("30 Hz paced fills",lambda r:(r.get("slip_display",{}).get("slow_pairs") or {}).get("on_time")),
               ("30 Hz off-center",lambda r:(r.get("slip_display",{}).get("slow_pairs") or {}).get("off_center")),
               ("Late fill after Present p50 ms",lambda r:((r.get("slip_display",{}).get("transition_pacing") or {})
                                                        .get("late_fill_after_return_ms") or {}).get("p50")),
               ("30 Hz mJ/paced",lambda r:(r.get("slip_display",{}).get("slow_pairs") or {}).get("soc_mj_per_paced_image")),
               ("Paired fills",lambda r:(r.get("slip_display",{}).get("placement") or {}).get("samples")),
               ("Midpoint error p95 ms",lambda r:((r.get("slip_display",{}).get("placement") or {})
                                                   .get("midpoint_error_ms") or {}).get("p95")),
               ("Display Hz",lambda r:r.get("slip_display",{}).get("displayed_hz")),
               ("Gap p50 ms",lambda r:(r.get("slip_display",{}).get("gaps_ms") or {}).get("p50")),
               ("Gap p95 ms",lambda r:(r.get("slip_display",{}).get("gaps_ms") or {}).get("p95")),
               ("Real gap p95 ms",lambda r:((r.get("slip_display",{}).get("transition_pacing") or {}).get("real_gaps_ms") or {}).get("p95")),
               ("Real gap p99 ms",lambda r:((r.get("slip_display",{}).get("transition_pacing") or {}).get("real_gaps_ms") or {}).get("p99")),
               ("Real delay p95 ms",lambda r:((r.get("slip_display",{}).get("transition_pacing") or {}).get("real_delay_ms") or {}).get("p95")),
               ("Max missed streak",lambda r:((r.get("slip_display",{}).get("transition_pacing") or {}).get("consecutive_missed_midpoints") or {}).get("max_streak")),
               ("Useful displays/J",lambda r:(r.get("slip_display",{}).get("transition_pacing") or {}).get("useful_displays_per_joule")),
               ("State switches/min",lambda r:r.get("slip",{}).get("state_switches_per_min")),
               ("Degrade rejected",lambda r:r.get("slip",{}).get("degrade_rejected")),
               ("Missed real deadlines",lambda r:r.get("slip",{}).get("degrade_missed_real")),
               *[(label,lambda r,i=i:(r.get("slip",{}).get("degrade_modes") or [None]*4)[i])
                 for i,label in enumerate(("Mode Full","Mode Economy","Mode Coast","Mode Recover"))],
               ("mJ/display",lambda r:r.get("slip_display",{}).get("soc_mj_per_display"))])
    if any(r.get("mode","").removesuffix("-eco").endswith(("-fill","-shadow")) and "warp_display" in r for r in runs.values()):
        page.append("<h2>Framewarp</h2><p>Display rate includes real images and predictions. "
                    "Energy per display and gap statistics require a complete, ordered Mode 8 trace. "
                    "Prediction time and history counts include warm-up. History copies are explicit "
                    "image transfers. Target draws write both attachments in a single pass.</p>")
        table([("Full trace",lambda r:"Yes" if r.get("warp_display",{}).get("qualified") else "Excluded"),
               ("Real",lambda r:r.get("warp_display",{}).get("real")),
               ("Fills",lambda r:r.get("warp_display",{}).get("fills")),
               ("Display Hz",lambda r:r.get("warp_display",{}).get("displayed_hz")),
               ("Gap p50 ms",lambda r:(r.get("warp_display",{}).get("gaps_ms") or {}).get("p50")),
               ("Gap p95 ms",lambda r:(r.get("warp_display",{}).get("gaps_ms") or {}).get("p95")),
               ("Warp p50 ms",lambda r:(r.get("warp_display",{}).get("gpu_ms") or {}).get("p50")),
               ("mJ/display",lambda r:r.get("warp_display",{}).get("soc_mj_per_display"))])
        page.append("<p>Display spacing includes real frames and confirmed fills. Paired counts each "
                    "hold of at least 80 ms next to an interval below 12 ms once, even with two short neighbors.</p>")
        table([(title,lambda r,key=key:(r.get("warp_display",{}).get("bursts") or {}).get(key))
               for title,key in (("Intervals","intervals"),("Below 12 ms","short"),
                                 ("At least 80 ms","long"),("Paired","paired"))])
        table([(title,lambda r,key=key:r.get("warp_history",{}).get(key,0)) for title,key in (
            ("History copies","copies"),("Target draws","history_draws"),("Skipped","skipped"),
            ("Predictions started","starts"),("Low motion","static"),("Busy","busy"),
            ("Late","late"),("New source","source"))])
        if any("motion_admission" in r for r in runs.values()):
            page.append("<h3>Motion before submission</h3><p>Whole session. Only observation mode scores "
                        "all candidates against GPU motion support. Skips have no GPU verdict. "
                        "A GPU pass does not guarantee display. Costs are in microseconds.</p>")
            table([(label,lambda r,k=k:r.get("motion_admission",{}).get(k)) for label,k in (
                ("Both pass","pass"),("Both reject","reject"),("CPU only","false_alarm"),
                ("Missed support","miss"),("Motion skips","skipped"),("Canceled","canceled"),("History skipped","idle_history"),
                ("Motion cooldown","motion_cooldown"),("Probes","probes"),("Pending","pending"),("Unknown","unknown"))]+[
                ("CPU p50",lambda r:(r.get("motion_admission",{}).get("cost_us") or {}).get("p50")),
                ("CPU p95",lambda r:(r.get("motion_admission",{}).get("cost_us") or {}).get("p95"))])
            if any(r.get("motion_admission",{}).get("support_timing") for r in runs.values()):
                page.append("<h4>GPU-supported candidates</h4><p>Ready means the worker observed completion "
                            "in time for the next check. The last two columns split calibrated expiries by "
                            "whether the first GPU marker or only the end marker missed the budget. "
                            "A GPU span includes any intervening stalls.</p>")
                table([(label,lambda r,key=key:(r.get("motion_admission",{}).get("support_timing") or {}).get(key))
                       for label,key in (("Ready","ready"),("Expired","expired"),("Interrupted","interrupted"),
                                         ("Started late","queued_late"),("Ended late","finished_late"))])
            if any(r.get("motion_admission",{}).get("agreement") for r in runs.values()):
                page.append("<h3>Neighbor agreement</h3><p>Matching patches out of four. The observer "
                            "records the peak. Active runs stop at the first qualifying group. "
                            "Temporal agreement also requires improvement in both "
                            "intervals. Counts include only GPU-scored decisions.</p>")
                for axis in ("spatial","temporal"):
                    def bin_count(r,k,i):
                        bins=r.get("motion_admission",{}).get("agreement")
                        return bins[axis][k][i] if bins else None
                    page.append(f"<h4>{axis.title()} agreement</h4>")
                    table([(f"{k.title()} {i}",lambda r,k=k,i=i:bin_count(r,k,i))
                           for k in ("pass","fail") for i in range(5)])
        if any(r.get("warp_history",{}).get("prechecks") for r in runs.values()):
            page.append("<p>Prechecks run on the motion grid. Avoided counts predictions that skipped "
                        "the full HDR resolve, including work that completed after its deadline.</p>")
            table([(title,lambda r,key=key:r.get("warp_history",{}).get(key)) for title,key in (
                ("Prechecks","prechecks"),("Avoided","avoided"),("Audits","audits"))])
        if any("warp_draw" in r for r in runs.values()):
            page.append("<h3>Real draw prediction</h3><p>Whole sessions. Queue includes driver time and "
                        "dependencies. Tail measures time since the draw ended. The observer submits risky "
                        "work to check the forecast. Vetoes have no GPU verdict. Fill calls can miss display.</p>")
            table([(key.title()+" ms "+q,lambda r,k=key,q=q:(r.get("warp_draw",{}).get(k) or {}).get(q))
                   for key in ("queue","span","tail","budget","cost") for q in ("p50","p95")])
            table([(key.replace("_"," ").title(),lambda r,k=key:r["warp_draw"]["counts"].get(k,0)
                   if "warp_draw" in r else None) for key in ("unknown","source","deadline","veto","allow","allow_ready",
                   "allow_expired","allow_interrupted","allow_missing","allow_fills","risk","risk_ready",
                   "risk_expired","risk_interrupted","risk_missing","risk_fills")])
        if any("warp_probe" in r for r in runs.values()):
            page.append("<h3>Graphics queue probe</h3><p>Whole sessions. The observer proceeds with a "
                        "pending marker. Vetoes have no GPU verdict. A ready prediction may still miss display. "
                        "Decision time includes the CPU motion check. Marker time ends at the GPU timestamp.</p>")
            table([(label,lambda r,k=k:r.get("warp_probe",{}).get(k)) for label,k in (
                ("Markers","count"),("Bypass","bypass"),("Prior busy","busy"),("Motion veto","motion"),
                ("Capture","source"),("Deadline","deadline"),("Probe veto","veto"))]+[
                (title+" "+q,lambda r,k=k,q=q:(r.get("warp_probe",{}).get(k) or {}).get(q))
                for title,k in (("Submit µs","submit_us"),("Decision ms","decision_ms"),("Marker ms","marker_ms"))
                for q in ("p50","p95")])
            for state in ("clear","pending"):
                page.append("<h4>"+state.title()+" marker at submission</h4>")
                table([(label,lambda r,k=k,s=state:r["warp_probe"]["scored"][s].get(k,0)
                        if "warp_probe" in r else None) for label,k in (
                    ("Ready","ready"),("Expired","expired"),("Interrupted","interrupted"),
                    ("Calibrated","calibrated"),("Queued late","queued_late"),
                    ("Fills submitted","submitted_fill"),("Missing","missing"))])
        if any("field_comparison" in r for r in runs.values()):
            page.append("<h3>Matched triplets</h3><p>Both matchers see the same original guides, "
                        "enhanced history and lead. Only regional motion drives output. Joint timings "
                        "include the compact shadow check.</p>")
            table([(title,lambda r,k=k:r["field_comparison"].get(k,0) if "field_comparison" in r else None)
                   for title,k in (("Both","both"),("Compact only","compact_only"),("Regional only","regional_only"),
                                   ("Neither","neither"),("Compact votes","compact_votes"),("Regional votes","regional_votes"))])
        if any("fields_unused" in r.get("warp_history",{}) for r in runs.values()):
            page.append("<h3>Regional matching during capture</h3><p>Deferred searches run only after admission. "
                        "Saved counts eligible fields never computed.</p>")
            table([(title,lambda r,k=k:r.get("warp_history",{}).get(k)) for title,k in
                   (("Original guides","capture_guides"),("Early","capture_fields"),("Deferred","field_deferred"),
                    ("Used early","fields_used_early"),("Unused","fields_unused"),("Saved","fields_saved"),("Attempts","starts"))])
        if any("camera_guidance" in r for r in runs.values()):
            page.append("<h3>Capture guides and camera motion</h3><p>Confident estimates over eight pixels "
                        "center the local search. Ready counts motion checks completed within budget. "
                        "Use display events to count actual fills.</p>")
            table([("Guides",lambda r:r.get("warp_history",{}).get("capture_guides"))]+[
                (label,lambda r,k=k:r["camera_guidance"].get(k,0) if "camera_guidance" in r else None)
                for label,k in (("Attempts","attempts"),("Enhanced triplets","enhanced"),("Confident","confident"),
                                ("Guided","guided"),("Over 16 px","outside"),("Guided passes","guided_pass"),
                                ("Guided ready","guided_ready"))])
        if any("hierarchy" in r for r in runs.values()):
            page.append("<h3>Hierarchical motion shadow</h3><p>Both searches used the same three frames. "
                        "Only the original field could reach the display. Ready, expired and interrupted "
                        "split the additional supported predictions by the combined workload's outcome. "
                        "Match timings include both searches.</p>")
            table([(label,lambda r,k=k:r["hierarchy"]["counts"].get(k,0) if "hierarchy" in r else None)
                   for label,k in (("Attempts","attempts"),("Original","original"),("Candidate","candidate"),
                                   ("New ready","ready"),("New expired","expired"),("New interrupted","interrupted"),
                                   ("Added matches","matches"),("Added strong","strong"),
                                   ("Added exact","exact"),("Added changed","changed"))]+[
                   (label,lambda r,k=k:r.get("hierarchy",{}).get("groups",{}).get("all",{}).get(k))
                   for label,k in (("Strong %","strong_pct"),("Exact %","exact_pct"),("Changed %","changed_pct"))])
        if any("paired_motion" in r for r in runs.values()):
            page.append("<h3>Original and enhanced motion</h3><p>Only triplets with enhancement active "
                        "on all three draws count as paired. Camera agreement allows four pixels per axis. "
                        "Timing includes the extra attachment and both searches.</p>")
            for side,fields in (("totals",("attempts","paired","original_only","enhanced_only","original_ready","original_expired","original_interrupted","both_camera","agree")),
                                ("original",()),("enhanced",())):
                page.append("<h4>"+side.title()+"</h4>")
                table([(k.replace("_"," ").title(),lambda r,k=k,s=side:r["paired_motion"][s].get(k,0)
                        if "paired_motion" in r else None) for k in fields or
                       ("tiles","matched","strong","exact","votes","supported","wide_supported","camera","outside")])
                if side!="totals":
                    for prefix,keys in (("local_",LOCAL_REASONS),("wide_",WIDE_REASONS)):
                        table([((prefix+k).replace("_"," ").title(),
                                lambda r,k=prefix+k,s=side:r["paired_motion"][s].get(k,0)
                                if "paired_motion" in r else None) for k in keys])
        if any("warp_support" in r for r in runs.values()):
            page.append("<h3>Motion support</h3><p>Whole sessions, including interrupted work. "
                        "Percentages use all sampled tiles in each group. Near counts strong matches "
                        "with two neighbors within one pixel per axis, including exact agreement. "
                        "Only the exact rule affects the image. Edge counts strong vectors at the search limit. "
                        "Near ceiling counts on-time rejections that could reach either threshold if every "
                        "additional tile changed visibly in the strongest region. It is an upper bound.</p>")
            for group,title in (("all","All predictions"),("reject","Insufficient motion")):
                page.append("<h4>"+title+"</h4>")
                table([(label,lambda r,k=k,g=group:r.get("warp_support",{}).get(g,{}).get(k))
                       for label,k in (("Attempts","attempts"),("Ready","ready"),("CPU pair","cpu_pair"),
                           ("Forced","forced"),("Matched %","matched_pct"),("Strong %","strong_pct"),
                           ("Exact %","exact_pct"),("Near %","near_pct"),("Changed %","changed_pct"),
                           ("Peak / 64","peak"),("Near ceiling","possible_ready"),("Left %","left_pct"),("Right %","right_pct"),("Edge %","edge_pct"))])
        if any("warp_stages" in r for r in runs.values()):
            page.append("<h3>Framewarp GPU stages</h3><p>Calibrated whole-session spans in milliseconds. "
                        "Intervals include dependencies, stalls and timestamp overhead. A skipped indirect "
                        "dispatch can still incur synchronization time. The direct path bypasses the precheck.</p>")
            def stage_span(r,stage,q):
                return r.get("warp_stages",{}).get("groups",{}).get("all",{}).get(stage,{}).get(q)
            table([("Valid",lambda r:r.get("warp_stages",{}).get("groups",{}).get("all",{}).get("n")),
                   ("Invalid",lambda r:r.get("warp_stages",{}).get("invalid"))]+[
                       (stage.title()+" "+q,lambda r,s=stage,q=q:stage_span(r,s,q))
                       for stage in WARP_STAGES for q in ("p50","p95")])
            for group,title in (("missed","Expired attempts"),("supported_missed","Supported expiries")):
                page.append(f"<h4>{title} by first missed boundary</h4>")
                table([(stage.replace("_"," ").title(),lambda r,s=stage,g=group:
                        r["warp_stages"][g].get(s,0) if "warp_stages" in r else None)
                       for stage in ("queue",*WARP_STAGES,"after_gpu","uncertain")])
        if any("warp_residence" in r for r in runs.values()):
            page.append("<h3>Prediction timing</h3><p>Whole runs including interrupted predictions. "
                        "Queue time includes driver submission up to the first GPU timestamp. "
                        "Total ends at the last GPU timestamp. Host polling is excluded. "
                        "Deferred counts later refresh targets. Pressure counts rejected attempts.</p>")
            table([(label,lambda r,k=k,q=q:((r.get("warp_residence",{}).get("all",{}).get(k) or {}).get(q)))
                   for label,k,q in (("Queue p50 ms","queue_ms","p50"),("Queue p95 ms","queue_ms","p95"),
                                     ("GPU p50 ms","gpu_ms","p50"),("Total p95 ms","total_ms","p95"))]+[
                   ("Valid",lambda r:r.get("warp_residence",{}).get("all",{}).get("n")),
                   ("Invalid",lambda r:r.get("warp_residence",{}).get("invalid")),
                   ("Missing",lambda r:r.get("warp_residence",{}).get("missing")),
                   ("Deferred",lambda r:r.get("warp_history",{}).get("deferred")),
                   ("Pressure",lambda r:r.get("warp_history",{}).get("pressure"))])
            page.append("<p>Expired predictions only. Queue over budget counts cases where even the first "
                        "GPU timestamp missed the deadline. Total over budget includes those cases.</p>")
            table([(label,lambda r,key=key:r.get("warp_residence",{}).get("expired",{}).get(key))
                   for label,key in (("Expired samples","n"),("Queue over budget","queue_over_budget"),
                                     ("Total over budget","gpu_over_budget"))]+[
                   (label,lambda r,key=key:(r.get("warp_residence",{}).get("expired",{}).get(key) or {}).get("p50"))
                   for label,key in (("Queue p50 ms","queue_ms"),("GPU p50 ms","gpu_ms"),("Total p50 ms","total_ms"))])
        if any("warp_attempts" in r for r in runs.values()):
            page.append("<p>Pending counts attempts blocked by prior GPU work. The last three columns "
                        "divide starts into waits that expired, interruptions and completed motion checks.</p>")
            table([(title,lambda r,key=key:r.get("warp_attempts",{}).get(key)) for title,key in (
                ("Pending","pending"),("Expired","expired"),("Interrupted","interrupted"),("Checked","completed"))])
        if any("warp_timing" in r for r in runs.values()):
            page.append("<p>Plans include interrupted attempts. Lead is a fraction of the latest source interval. "
                        "Target is the estimated refresh time after capture pickup.</p>")
            table([(title,lambda r,k=k,q=q:r.get("warp_timing",{}).get(k,{}).get(q)) for title,k,q in (
                ("Source p50 ms","source_ms","p50"),("Pickup p50 ms","arrival_ms","p50"),
                ("Lead p50","lead","p50"),("Lead p95","lead","p95"),("Target p50 ms","target_ms","p50"))])
        table([(title,lambda r,key=key:r.get("warp_history",{}).get("gates",{}).get(key)) for title,key in (
            ("Clock","clock"),("Cadence","cadence"),("Source jitter","jitter"),("Pickup jitter","arrival"),
            ("Host delay","delay"),("Draw pending","fence"),("Warmup","warmup"),("Cooldown","cooldown"))])
        table([(title,lambda r,key=key:r.get("warp_history",{}).get("gates",{}).get(key)) for title,key in (
            ("Draw wait","draw_wait"),("No slot","deadline"),("Warp wait","warp_wait"),
            ("Retirement","retirement"),("Acquire","acquire"),("Local passes","regional"))])
    if any("cooperative" in r for r in runs.values()):
        page.append("<h2>DX12 submissions</h2><p>Producer Hz counts calls to Present. "
                    "The add-on counters include warm-up. A budget expiry ends a voluntary CPU wait. "
                    "The renderer continues submitting its original work.</p>")
        table([("Producer Hz",lambda r:r["render_hz"]),
               ("Producer gap p95 ms",lambda r:r["render_gap"]["p95"]),
               ("Calls/frame",lambda r:r["cooperative"].get("groups",0)/r["cooperative"]["frames"]
                if r["cooperative"].get("frames") else None),
               ("Signals",lambda r:r["cooperative"].get("signals")),
               ("Waits",lambda r:r["cooperative"].get("waits")),
               ("Budget expiries",lambda r:r["cooperative"].get("timeouts")),
               ("Faults",lambda r:r["cooperative"].get("faults"))])
        page.append("<h2>Correction timing</h2><p>Checks count brief waits for work already in flight. "
                    "Hits count results caught before selection. Crossed counts waits spanning a producer signal. "
                    "Near misses count repeated selections followed by a single accepted result that was "
                    "already running and arrived within the wait cap. These counts include warm-up. "
                    "Worker use counts consumed publications across the whole session. Fresh/J uses only "
                    "display-confirmed corrections and whole-SoC energy in the common measurement window.</p>")
        table([("Checks",lambda r:r["cooperative"].get("checks")),
               ("Hits",lambda r:r["cooperative"].get("hits")),
               ("Crossed",lambda r:r["cooperative"].get("crossed")),
               ("Wait total ms",lambda r:r["cooperative"].get("latch_ms")),
               ("Repeats",lambda r:r.get("alignment_opportunities",{}).get("repeated")),
               ("Near misses",lambda r:r.get("alignment_opportunities",{}).get("near")),
               ("Worker use %",lambda r:r.get("consumed_pct")),
               ("Fresh/J",lambda r:1000/r["timed_mj"] if r.get("timed_mj") else None)])
    if any("producer" in r for r in runs.values()):
        page.append("<h2>Cooperative producer</h2><p>Every batch has 32 independent draws. "
                    "Zero window keeps whole batches in flight. Zero target runs uncapped. "
                    "Compare producer throughput alongside correction age and energy.</p>")
        table([("Groups",lambda r:r.get("producer",{}).get("groups")),
               ("Window",lambda r:r.get("producer",{}).get("window")),
               ("Target/s",lambda r:r.get("producer",{}).get("rate")),
               ("Batches/s",lambda r:r.get("load_batches_per_s")),
               ("Display gap p95 ms",lambda r:r["ms"].get("display_gap",{}).get("p95")),
               ("Age p95 ms",lambda r:r["ms"].get("timed_fresh_age",{}).get("p95")),
               ("Flagged",lambda r:r["events"].get("flagged"))])
    page.append('<h2>Power over time</h2><p>Each trace starts at the first retained sensor reading. Hover over a point for its value.</p><section>')
    ceiling=max(5,5*math.ceil(max(w for r in runs.values() for _,w in r["soc_series"])/5))
    for k in order:
        r=runs[k]
        color="#7abaff" if r["mode"] in DX12_MODES else "#ffbc77"
        label=escape(k)
        page.append(f'<figure><figcaption>{label} · {r["watts"]["SOC"]:.2f} W mean</figcaption>'
                    f'<svg viewBox="0 0 440 146" role="img" aria-label="SoC watts for {label}">')
        for w in [0,ceiling/2,ceiling]:
            y=118-104*w/ceiling
            page.append(f'<path d="M40 {y}h390" stroke="#354253"/><text x="0" y="{y+4}" fill="#bfcbda" font-size="12">{w:g} W</text>')
        pts=[(40+390*s/r["seconds"],118-104*w/ceiling) for s,w in r["soc_series"]]
        coords=' '.join(f'{x:.2f},{y:.2f}' for x,y in pts)
        page.append(f'<polyline points="{coords}" stroke="{color}" stroke-width="2" fill="none"/>')
        for (x,y),(s,w) in zip(pts,r["soc_series"]):
            page.append(f'<circle cx="{x}" cy="{y}" r="4" fill="transparent"><title>{s:.1f} s · {w:.2f} W</title></circle>')
        page.append(f'<text x="40" y="138" fill="#bfcbda" font-size="12">0 s</text><text x="430" text-anchor="end" y="138" fill="#bfcbda" font-size="12">{r["seconds"]:.1f} s</text></svg></figure>')
    page.append('</section><h2>Fresh corrections · milliseconds</h2><p>Windows age runs from capture drain to a matched display event. The timed column shows the number matched out of all fresh corrections. Time past 80 ms counts the portion of each gap beyond 80 ms. Gaps require complete, ordered fresh display data. Physical panel latency is outside this measurement.</p>')
    page.append('<h3>Frame intervals</h3><p>Source measures producer submissions. Overlay measures real '
                'frames including repeated corrections. The Framewarp table includes extra predictions. '
                'Fresh counts only new accepted corrections. '
                'PresentMon mode 8 means hardware-composed independent flip.</p>')
    table([("Mode 8 / events",lambda r: f'{r["events"]["modes"].get("8",0)} / {sum(r["events"]["modes"].values())}'
            if r.get("events",{}).get("modes") else None)]+[
           (label+" "+q,lambda r,k=k,q=q:r["ms"].get(k,{}).get(q))
           for k,label in (("source_gap","Source"),("display_gap","Overlay"),("fresh_display_gap","Fresh"))
           for q in ("p50","p95")])
    if any("bursts" in r for r in runs.values()):
        page.append("<p>Paired counts holds of at least 80 ms immediately before or after an interval under 12 ms. "
                    "Only complete, ordered display traces qualify.</p>")
        table([(name,lambda r,k=k:r.get("bursts",{}).get(k)) for k,name in (
            ("intervals","Intervals"),("short","Under 12 ms"),("long","At least 80 ms"),("paired","Paired"))])
    page.append('<h3>Correction latency</h3>')
    table([("Offer p50",lambda r:r["ms"]["source_to_offer"]["p50"]),
           ("Inference p50",lambda r:r["ms"]["inference"]["p50"]),
           ("Call to display p95",lambda r:r["ms"].get("timed_fresh_call_to_display",{}).get("p95")),
           ("Age p50",lambda r:r["ms"].get("timed_fresh_age",{}).get("p50")),
           ("Age p95",lambda r:r["ms"].get("timed_fresh_age",{}).get("p95")),
           ("Gap p95",lambda r:r["ms"].get("fresh_display_gap",{}).get("p95")),
           ("Time past 80 ms (%)",lambda r:r.get("overdue_pct")),
           ("Cached",lambda r:r.get("cached_publications")),
           ("Flagged calls",lambda r:r.get("events",{}).get("flagged")),
           ("Timed",lambda r:f'{r["timed_fresh"]} / {r["samples"]}')])
    if any("timed_budget_ms" in r for r in runs.values()):
        page.append('<h2>Where the time went · mean milliseconds</h2><p>Each row uses the same '
                    'confirmed fresh corrections across all columns, from source drain to Windows display. '
                    'Input includes GPU work and host pickup. Selection runs from publication to the API bracket, '
                    'whose start varies by backend. Add selection and display when comparing backends.</p>')
        table([(label,lambda r,k=k:r.get("timed_budget_ms",{}).get(k)) for k,label in (
            ("input","Input"),("mailbox","Mailbox"),("network","Inference"),("publish","Publish"),
            ("selection","Selection"),("display","Display"),("total","Total"))])
    if any("coverage" in r for r in runs.values()):
        page.append('<h2>Time with an accepted correction</h2><p>Consecutive Windows display events only. '
                    'Repeated edits count for their full duration. Mean age includes the time each edit was held. '
                    'Region masks can exclude parts of a frame. Missing or flagged calls break the interval.</p>')
        table([("Observed ms",lambda r:r.get("coverage",{}).get("observed_ms")),
               ("Enhanced %",lambda r:r.get("coverage",{}).get("enhanced_pct")),
               ("Mean age ms",lambda r:r.get("coverage",{}).get("age_ms"))])
    if any(r["mode"] in LATE_MODES for r in runs.values()):
        page.append('<p>Late selection moves the call marker past acquisition. Compare source-to-display age '
                    'across schedules. Call-to-display spans use different starting points.</p>')
    if all("full_session_handoff" in r for r in runs.values()):
        page.append('<h2>Neural work · whole session</h2><p>These counters include startup and shutdown. '
                    'The player can replace a queued input or a completed correction before it is used. '
                    'Consumption occurs before display confirmation.</p>')
        table([("Offered",lambda r:r["full_session_handoff"]["offers"]),
               ("Executed",lambda r:r["full_session_handoff"]["executed"]),
               ("Published",lambda r:r["full_session_handoff"]["published"]),
               ("Consumed",lambda r:r["full_session_handoff"]["consumed"]),
               ("Consumed %",lambda r:100*r["full_session_handoff"]["consumed"] /
                r["full_session_handoff"]["published"] if r["full_session_handoff"]["published"] else None)])
    if all("full_session_selection" in r for r in runs.values()):
        page.append('<h2>Selection timing · whole session</h2><p>Overlap counts newly selected effects '
                    'published between the preceding selection and render return. Skipped IDs are publications between consecutive selections. After &gt;80 ms counts skips across selection gaps longer than 80 ms.</p>')
        table([("Gap p50 (ms)",lambda r:r["full_session_selection"]["selection_gap_ms"]["p50"]),
               ("Gap p95 (ms)",lambda r:r["full_session_selection"]["selection_gap_ms"]["p95"]),
               ("Gaps >80 ms",lambda r:r["full_session_selection"].get("gaps_over_80ms")),
               ("Gaps <10 ms",lambda r:r["full_session_selection"].get("gaps_under_10ms")),
               ("Skipped IDs",lambda r:r["full_session_selection"].get("skipped")),
               ("After >80 ms",lambda r:r["full_session_selection"].get("skipped_after_80ms")),
               ("Overlap / changes",lambda r:'{published_during_previous_call} / {changed}'.format(
                   **r["full_session_selection"]))])
    if any("late" in r for r in runs.values()):
        page.append('<h2>Late selection</h2><p>New arrivals were published after the original selection point '
                    'and accepted on this frame. Counts use the measured window. Direct writes cover the whole session.</p>')
        table([("Window p50 (ms)",lambda r:r.get("late",{}).get("window_ms",{}).get("p50")),
               ("New arrivals",lambda r:r.get("late",{}).get("gained")),
               ("Timed arrivals",lambda r:r.get("late",{}).get("timed")),
               ("Direct MiB",lambda r:r.get("direct_bytes",0)/1048576)])
    if any("direct_wgc" in r for r in runs.values()):
        page.append('<h2>Direct WGC import · whole session</h2>'
                    '<p>Frames stay checked out until the final Vulkan fence retires. '
                    'Copies count full-frame capture copies only.</p>')
        table([(name,lambda r,k=k:r.get("direct_wgc",{}).get(k)) for k,name in (
            ("frames","Direct frames"),("imports","Imports"),("released","Returned"),("copies","Copies"),
            ("peak","Peak leases"),("waits","Pool waits"),("wait_ms","Total wait ms"))])
    if any("lanes" in r.get("direct_wgc",{}) for r in runs.values()):
        page.append("<h2>Direct proxy queues</h2>")
        table([(name,lambda r,i=i:r.get("direct_wgc",{}).get("lanes",[None]*3)[i])
               for i,name in enumerate(("Graphics","Second","Compute"))]+[
               ("Switches",lambda r:r.get("direct_wgc",{}).get("switches")),
               ("Skipped unpack",lambda r:r.get("direct_wgc",{}).get("superseded"))])
    if any("gate" in r for r in runs.values()):
        page.append("<h2>Capture admission · whole session</h2><p>Age is measured at WGC dequeue. "
                    "Invalid or future source timestamps are counted separately. Skips count older frames drained.</p>")
        table([(title,lambda r,k=k:r.get("gate",{}).get(k)) for k,title in (
            ("calls","Gates"),("wait_ms","Total ms"),("drained","Selected"),("skipped","Skipped"),
            ("invalid","Invalid"),("reused","Cached descriptors"),("rescued","Slot rescues"),
            ("grid_writes","New grids"),("grid_reuse","Reused grids"),("grid_upload","Image uploads"),("host_ms","Host upload ms"))]+[
            ("Age ms "+q,lambda r,q=q:r.get("gate",{}).get("age",{}).get(q)) for q in ("p50","p95")])
        page.append("<p>Windows capture timestamps can lead the host clock. Use the independent host "
                    "callback and dequeue intervals below. Callback measurements omit ambiguous arrivals.</p>")
        table([(title+" "+q,lambda r,k=k,q=q:r["ms"].get(k,{}).get(q))
               for k,title in (("callback_to_display","Callback to display ms"),
                               ("dequeue_to_display","Dequeue to display ms")) for q in ("p50","p95")])
    if any("mailbox_qualified" in r for r in runs.values()):
        table([("Complete mailbox Mode 8 trace",lambda r:r.get("mailbox_qualified"))])
    if any("meter" in r for r in runs.values()):
        page.append("<h2>Refresh scheduling · whole session</h2><p>Wait times are cumulative milliseconds. "
                    "Refresh targets use the primary DWM clock with a DirectComposition fallback.</p>")
        table([(title,lambda r,k=k:r.get("meter",{}).get(k)) for k,title in (
            ("opportunities","Bursts"),("busy","Prior draw busy"),("timeouts","Budget expired"),
            ("wait_ms","Fence wait"),("synced","Aligned waits"),("sleep_ms","Timer wait"),
            ("late","Overruns"),("period_ms","Period"),("samples","Clock reads"),("misses","Unavailable"))])
    if any("dx_proxy" in r for r in runs.values()):
        page.append("<h2>DX12 input · milliseconds</h2><p>Host time starts at the capture signal. "
                    "Start is relative to CPU submission. Dispatch includes barriers. "
                    "Tail includes the compact copy if used. GPU spans include stalls.</p>")
        table([("Ready at submit",lambda r:"{ready} / {samples}".format(**r["dx_proxy"]) if "dx_proxy" in r else None)]+[
            (key+" "+q,lambda r,key=key,q=q:r.get("dx_proxy",{}).get("ms",{}).get(key,{}).get(q))
            for key in ("host","start","span","dispatch","tail") for q in ("p50","p95")])
    if any("fence" in r for r in runs.values()):
        page.append("<h2>Capture fence · milliseconds</h2><p>Ready at submit comes from the D3D11 fence. "
                    "After-ready measures from the later of host submit and producer readiness to the first GPU marker. "
                    "Bounds allow for clock uncertainty and delayed observer wakeup. Residual also excludes time through the previous draw end.</p>")
        table([("Ready at submit",lambda r:"{ready} / {samples}".format(**r["fence"]) if "fence" in r else None)]+[
            (title+" "+q,lambda r,k=k,q=q:r.get("fence",{}).get("ms",{}).get(k,{}).get(q))
            for k,title in (("pending_min","Pending min"),("pending_max","Pending max"),
                            ("dispatch_min","After-ready min"),("dispatch_max","After-ready max"),
                            ("residual_min","Residual min"))
            for q in ("p50","p95")])
    if any("gpu" in r for r in runs.values()):
        page.append('<h2>GPU timestamps · diagnostic only</h2>'
                    '<p>Start measures host submit to first GPU marker. Spans include barriers and possible '
                    'preemption. Calibrated timestamps can perturb scheduling. Times are in milliseconds.</p>')
        table([(title+" "+q,lambda r,k=k,q=q:r.get("gpu",{}).get("ms",{}).get(k,{}).get(q))
               for k,title in (("proxy_start","Proxy start"),("proxy_span","Proxy span"),
                               ("proxy_to_observer","Proxy end to observer"),
                               ("prior_draw_overlap","Prior draw overlap"),
                               ("draw_start","Draw start"),("draw_span","Draw span"),
                               ("after_draw","To display")) for q in ("p50","p95")])
        if any("tiled_draw" in r.get("gpu",{}).get("ms",{}) for r in runs.values()):
            page.append("<p>Qualcomm tiled draw time is scoped inside the render pass. "
                        "The remainder includes other commands, barriers and stalls. It cannot identify preemption alone.</p>")
            table([(title+" "+q,lambda r,k=k,q=q:r.get("gpu",{}).get("ms",{}).get(k,{}).get(q))
                   for k,title in (("tiled_draw","Draw ms"),("outside_draw","Other ms"))
                   for q in ("p50","p95","p99")])
        page.append('<p>Delay remaining before the draw starts once the proxy is done and the draw is '
                    'submitted. Close means less than 2 ms between CPU submissions. This is an observed '
                    'association, not a measurement of scheduler time alone.</p>')
        table([("Close calls",lambda r:r.get("gpu",{}).get("close")),
               ("Delay p50",lambda r:r.get("gpu",{}).get("ms",{}).get("close",{}).get("p50")),
               ("Separated calls",lambda r:r.get("gpu",{}).get("separate")),
               ("Delay p50",lambda r:r.get("gpu",{}).get("ms",{}).get("separate",{}).get("p50"))])
    if any("pacing" in r for r in runs.values()):
        page.append('<h2>Backpressure · whole session</h2>'
                    '<p>Borrowed slots follow an expired wait. Forced waits retain the two-present limit. '
                    'Replacements used a newer input before inference began.</p>')
        table([(label,lambda r,key=key:r.get("pacing",{}).get(key)) for key,label in (
            ("bounded","Bounded waits"),("borrowed","Borrowed"),("forced","Forced waits"),("gpu_busy","Busy draws"),
            ("holds","Holds"),("held_ms","Held ms"),("replaced","Replaced"),("released","Selection wakes"))])
    if any("shadow" in r for r in runs.values()):
        page.append('<h2>Qualcomm motion · observation only</h2>'
                    '<p>Full-session block counts. Dense sampling uses four cells per native tile. '
                    'RGB support measures improvement over the global pan estimate. '
                    'Agreement is with the rounded native vector, not ground truth.</p>')
        table([(name,lambda r,k=k:r.get("shadow",{}).get(k)) for k,name in (
            ("frames","Frames"),("valid","In bounds"),("proposed","Proposals"),("supported","RGB supported"),
            ("agree","Same move"),("extra","Native still"),("conflict","Different move"),
            ("missed","Native only"),("audited","RGB audits"),("confirmed","Passed margin"),
            ("added","Passed, native still"),("changed","Passed, different"))])
    if any("worker" in r for r in runs.values()):
        page.append('<h2>Independent input pickup · milliseconds</h2>'
                    '<p>The observer wakes after GPU completion. Its delay includes scheduling. '
                    'Positive lead means HexEn offered the input before the rendering call returned.</p>')
        table([("To observer p50",lambda r:r.get("worker",{}).get("source_to_observer_ms",{}).get("p50")),
               ("To observer p95",lambda r:r.get("worker",{}).get("source_to_observer_ms",{}).get("p95")),
               ("To mailbox p50",lambda r:r.get("worker",{}).get("observer_to_queue_ms",{}).get("p50")),
               ("Lead p50",lambda r:r.get("worker",{}).get("queue_lead_ms",{}).get("p50")),
               ("Early / offers",lambda r:'{before_return} / {delivered}'.format(**r["worker"])
                if "worker" in r else None)])
    if any("load_batches_per_s" in r for r in runs.values()):
        page.append('<h2>Independent DX12 drawing load</h2>'
                    '<p>Each batch contains 32 draws. Rates cover the full load process.</p>')
        table([("Batches/s",lambda r:r.get("load_batches_per_s"))])
    return "".join(page)


def report(folder):
    power=json.loads((folder/"power.json").read_bytes())
    plan=json.loads((folder/"plan.json").read_bytes())
    if plan.get("resize") or plan.get("verify"):
        raise ValueError("Do not score diagnostic runs")
    # Clock probes have a separate packet report. Never pool their throughput
    # with ordinary playback or require a game FPS trace for a GPU packet join.
    modes=plan["modes"]
    if plan.get("scheduler") and any(m not in CLOCK_MODES for m in modes):
        modes=[m for m in modes if m not in CLOCK_MODES]
        print("Performance only. See scripts.async_packets for clock probes.")
    expected={f"{i}-{label}":(mode,g,w) for i in range(1 if plan["once"] else 2)
              for mode,g,w,label in duel_jobs(dict(plan,modes=modes))}
    order=sorted(expected)
    if plan.get("randomize"):
        from scripts.async_schedules import randomized_blocks
        blocks=randomized_blocks(modes,plan["order_seed"])
        order=[f"{i}-{mode}" for i,block in enumerate(blocks) for mode in block]
        if blocks!=plan["block_order"] or set(order)!=set(expected):
            raise ValueError("Inconsistent randomized order")
    data={}
    reference=None
    prior_end=None
    source=(folder/"continuous.source.txt").read_text().splitlines() if plan.get("continuous") else None
    for key in order:
        path=folder/(key+".json")
        mode,group,window=expected[key]
        # The player can write its session and still fail at shutdown.
        # The harness saves energy only after a clean exit and trace stop.
        if not path.with_suffix(".energy.json").is_file():
            raise ValueError("Incomplete player run: "+path.stem)
        measured=json.loads(path.read_bytes())
        if plan.get("randomize"):
            start,end=measured["qpc_window"]
            if prior_end is not None and start<=prior_end:
                raise ValueError("Unexpected randomized run sequence")
            prior_end=end
        config=workload(measured, mode)
        if (reference is not None and config!=reference) or config["preset"]!=plan["preset"]:
            raise ValueError("Workload changed across runs")
        reference=config
        r=summary(path,power,plan.get("pid"),group or plan.get("graphics"),bool(group),window,plan.get("rate",0),
                  producer_ticks=([float(line.split()[2])*measured["qpc_frequency"] for line in source]
                                  if source is not None else None),
                  warmup_seconds=plan.get("warmup_seconds"))
        data[key]=r
        print(key, *(round(n,2) if n is not None else "clock gap" for n in (r["source_hz"],r["presented_hz"],r["fresh_hz"],
              r["ms"]["fresh_age"]["p95"],r["ms"]["gap"]["p95"],r["watts"]["SOC"],r["soc_mj"])),
              r["events"]["status"],"timed/s",round(r["timed_fresh"]/r["seconds"],2) if r["timed_fresh"] else None,
              "mJ/timed",round(r["timed_mj"],2) if r["timed_mj"] is not None else None,
              "timed age ms",r["ms"].get("timed_fresh_age"))
    if len({r.get("load_checksum") for r in data.values()}) > 1:
        raise ValueError("Graphics load output changed across runs")
    (folder/"comparison.html").write_text(comparison_html(data),encoding="utf8")
    (folder/"summary.json").write_text(json.dumps(dict(installable=False,plan=plan,performance_modes=modes,runs=data,mirrored=mirrored_results(data)),indent=2),
                                       encoding="utf8")


if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folder",type=Path)
    report(parser.parse_args().folder)
