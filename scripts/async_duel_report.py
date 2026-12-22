"""Summarize telemetry from Async Vulkan vs DX12. No pixel or system trace inputs."""
import argparse
from bisect import bisect_left, bisect_right
from collections import Counter, defaultdict
import csv
import json
import math
from pathlib import Path

from scripts.benchmark_sustained_session import window_power
from scripts.renderer_duel_report import dist
from scripts.motion_shadow import shadow_stats
from scripts.async_schedules import duel_jobs, DX12_MODES, PRESENT_MODES, PACK_MODES, INPUT_LANES, ZERO_MODES, CADENCE_MODES, CLOCK_MODES, LATE_MODES, check_cadence, pacing_stats


def display_events(calls, events, hz, lo, hi):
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
    return times, dict(status="timed subset", expected=len(eligible), timed=len(times),
                       flagged=flags, modes=dict(modes))


def mailbox_qualified(quality,gaps):
    """A replaced present can signal a wait. Require observed displays."""
    count=quality.get("expected",0)
    return (count>=20 and len(gaps)==count-1 and quality.get("timed")==count and
            quality.get("flagged")==0 and quality.get("modes")=={"8":count})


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


def summary(path, power, game_pid=None, graphics=None, cooperative=False, window=0, rate=0, producer_ticks=None):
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
            or session["vk_late"] != ("late" in route)):
        raise ValueError("Unexpected path or diagnostic work: "+path.stem)
    hz=session["qpc_frequency"]
    start,end=session["qpc_window"]
    epoch,wall_end=session["wall_window_epoch_ms"]
    duration=(end-start)/hz
    if duration<9 or abs(wall_end-epoch-duration*1000)>100:
        raise ValueError("Short run or clock shift")
    # Restrict wall-clock energy and correction counts to the same measured span.
    margin=4 if duration>=30 else 2
    points=[s["ts"] for s in power if epoch+margin*1000<=s["ts"]<=wall_end-margin*1000
            and {"SOC","NPU","GPU"}<=s["power_mw"].keys()]
    if (len(points)<4 or max(b-a for a,b in zip(points,points[1:]))>1600
            or points[-1]-points[0]<(duration-2*margin-2.5)*1000):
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
            callback,begin,end,_=h["capture_clock_ms"][i]
            if 0<begin<=end<=a*1000/hz<=events[i]:
                stages["dequeue_to_display"].append(events[i]-end)
                if 0<callback<=begin<=end:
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
    elif producer_ticks is not None:
        stamps=[tick/hz for tick in producer_ticks]
    else:
        stamps=[float(line.split()[2]) for line in path.with_suffix(".source.txt").read_text().splitlines()]
    source=[s for s in stamps if lo<=s*hz<hi]
    if len(source)<10 or any(b<=a for a,b in zip(source,source[1:])):
        raise ValueError("Missing source")
    stages["source_gap"]=[(b-a)*1000 for a,b in zip(source,source[1:])]
    result=dict(mode=route,samples=len(partial),seconds=seconds,source_hz=len(source)/seconds,
                presented_hz=len(taps)/seconds,fresh_hz=len(partial)/seconds,
                watts={k:v["mean_w"] for k,v in rails.items()},
                soc_mj=1000*rails["SOC"]["energy_j"]/len(partial),
                timed_mj=1000*rails["SOC"]["energy_j"]/len(shown) if shown else None,
                events=quality, timed_fresh=len(shown), thermal_end=session["thermal_state"],
                gaps_over_25=sum(x>25 for x in stages["gap"]),
                ms={k:dist(v) for k,v in stages.items()})
    if visible:
        result["bursts"]=burst_counts(visible)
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
    if (session.get("vk_select",False)!=late or session.get("vk_hpm",False)!=(route in ("hpm","packed-hpm"))
            or session.get("vk_pack",False)!=direct or bool(h.get("direct_bytes"))!=direct):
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
</style><b>HEXEN &nbsp; / &nbsp; r21</b><h1>Async timing &amp; power</h1>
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
        page.append('<h2>Forward and reverse combined</h2><p>Requires complete ordered Mode 8 display events in both runs. '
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
                    "Worker use counts consumed publications across the whole session. Fresh/J uses only "
                    "display-confirmed corrections and whole-SoC energy in the common measurement window.</p>")
        table([("Checks",lambda r:r["cooperative"].get("checks")),
               ("Hits",lambda r:r["cooperative"].get("hits")),
               ("Crossed",lambda r:r["cooperative"].get("crossed")),
               ("Wait total ms",lambda r:r["cooperative"].get("latch_ms")),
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
    page.append('<h3>Frame intervals</h3><p>Source measures producer submissions. Overlay measures all '
                'timed displays, including repeated corrections. Fresh counts only new accepted corrections. '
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
    data={}
    reference=None
    for key in sorted(expected):
        path=folder/(key+".json")
        mode,group,window=expected[key]
        config=workload(json.loads(path.read_bytes()), mode)
        if (reference is not None and config!=reference) or config["preset"]!=plan["preset"]:
            raise ValueError("Workload changed across runs")
        reference=config
        r=summary(path,power,plan.get("pid"),group or plan.get("graphics"),bool(group),window,plan.get("rate",0))
        data[key]=r
        print(key, *(round(n,2) for n in (r["source_hz"],r["presented_hz"],r["fresh_hz"],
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
