"""Summarize repeated renderer trials from pace_game or pace_dx11 --display-events.

Only timing metadata is read. A measured admission failure remains in the
comparison, even if the swapchain later recovered. Never installs a profile.
"""
import argparse
import bisect
import csv
import json
import math
from pathlib import Path
from statistics import median

from scripts.presentation_modes import PASSTHROUGH, RENDERER_TRIALS, trial_order, verify_renderer


def load(path):
    return json.loads(path.read_bytes())


def source_finishes(path, hz, lo, hi, overlay_pid):
    """PresentMon submission and reported render completion, including hidden frames."""
    rows=[]
    identity=None
    with path.open(encoding="utf-8-sig",newline="") as fp:
        for r in csv.DictReader(fp):
            qpc=int(r["present_start_qpc"])
            if not lo<=qpc<hi:
                continue
            submitted=qpc*1000/hz
            stream=(r["pid"],r["swap_chain_index"])
            if (int(r["qpc_frequency"])!=hz or stream[0]==overlay_pid or
                    (identity and identity!=stream) or (rows and submitted<=rows[-1][0])):
                raise ValueError("Ambiguous source order")
            identity=stream
            latency=float(r["render_present_ms"] or "nan")
            if not math.isfinite(latency) or latency<0:
                raise ValueError("Missing source completion")
            rows.append((submitted,submitted+latency))
    return rows


def render_order(source, slow):
    """Count game completions during long overlay waits, without inferring GPU ownership."""
    ends=sorted((end,start) for start,end in source)
    matched=multiple=later=close=0
    for submit,complete in slow:
        if not source or submit<source[0][0] or complete>source[-1][0]:
            continue
        matched+=1
        left=bisect.bisect_right(ends,(submit,math.inf))
        # A tie at the trace clock's resolution cannot establish who finished first.
        right=bisect.bisect_left(ends,(complete,-math.inf))
        multiple+=right-left>=2
        later+=any(t>submit for _,t in ends[left:right])
        close+=right>left and complete-ends[right-1][0]<=3
    return dict(over_80_ordered=matched,over_80_multiple=multiple,
                over_80_later_game_first=later,over_80_within_3=close)


def source_gaps(path,hz,overlay_pid,intervals):
    """Compare callback droughts with source submission gaps, never fence times.

    Covered DX11 events can arrive out of order. Sort by the unique CPU
    Present timestamp on one chain and require samples bracketing the gap.
    A match is evidence of a source gap, not proof of GPU ownership.
    """
    stamps=[]
    streams=set()
    with path.open(encoding="utf-8-sig",newline="") as fp:
        for row in csv.DictReader(fp):
            streams.add((row["pid"],row["swap_chain_index"]))
            if int(row["qpc_frequency"])!=hz or row["pid"]==overlay_pid:
                raise ValueError("Wrong source clock or process")
            stamps.append(int(row["present_start_qpc"])*1000/hz)
    if len(streams)!=1 or len(stamps)!=len(set(stamps)):
        raise ValueError("Ambiguous source gaps")
    stamps.sort()
    covered=overlap=near=0
    for left,right in intervals:
        if left<stamps[0] or right>stamps[-1]:
            continue
        covered+=1
        i=bisect.bisect_right(stamps,left)
        j=bisect.bisect_left(stamps,right)
        near+=min(right-stamps[j-1],stamps[j]-right)<=5
        overlap+=any(min(right,stamps[k])-max(left,stamps[k-1])>=.9*(right-left)
                     for k in range(i,j+1))
    return dict(source_bracketed=covered, source_gap_90=overlap, source_within_5=near)


def bridge_windows(clocks,start,end,shown=None):
    """Optimistic timing-only replay. No claim that a flip or motion is safe.

    The optional display join asks whether the real base was already
    visible at that instant. Drops count as unseen, missing joins as unknown.
    Only prior notifications set the target. The next one is used exclusively
    to score available time. Never interpolate a missing or unstable callback.
    """
    eligible=late=room=measured=visible=0
    for i in range(2,len(clocks)-1):
        a,b,c,d=(row[0] for row in clocks[i-2:i+2])
        if not start<=a<b<c<d<end:
            continue
        ab,bc=b-a,c-b
        if not (8<=ab<=55 and 8<=bc<=55 and abs(ab-bc)<=.2*bc):
            continue
        due=c+1.25*bc
        if due<clocks[i][3] or due-c>70:
            continue
        eligible+=1
        late+=d>due
        room+=d>=due+8
        if shown is not None and d>=due+8 and clocks[i][3] in shown:
            measured+=1
            visible+=shown[clocks[i][3]]<=due
    result=dict(bridge_stable=eligible,bridge_due=late,bridge_room_8=room)
    if shown is not None:
        result.update(bridge_matched=measured,bridge_base_visible=visible)
    return result


STAGES = ("present_call","pending_render","display_tail")

def capture_metrics(info, path, *, source_path=None, pulse=None, gap_path=None, shown_out=None):
    """Pair CPU Present calls to the same chain's display records, one-to-one.

    Availability is the last stable WGC notification. A callback racing
    the drain has no reliable frame association, so retain only its exact
    acquisition time. Never substitute the source's rendering timestamp.
    """
    from scripts.dx12_residence import dist
    hz=info["qpc_frequency"]
    lo,hi=info["qpc_window"]
    start,end=lo*1000/hz+1000,hi*1000/hz-3000
    if pulse is not None:
        a,b=pulse["start"]*1000/hz,pulse["end"]*1000/hz
        if pulse["frequency"]!=hz or not start<=a<b<=end or not 5000<=b-a<=6000:
            raise ValueError("Pressure interval outside display coverage")
        start,end=a,b
    times,delays,completion,chains=[],[],[],set()
    shown_modes={}
    with path.open(encoding="utf-8-sig",newline="") as fp:
        for r in csv.DictReader(fp):
            t=int(r["present_start_qpc"])*1000/hz
            if not start<=t<end:
                continue
            chains.add((r["pid"],r["swap_chain_index"]))
            if (int(r["qpc_frequency"])!=hz or (times and t<=times[-1]) or
                    r["dropped"] not in ("0","1")):
                raise ValueError("Invalid display clock or order")
            times.append(t)
            delay=None if r["dropped"]=="1" else float(r["until_displayed_ms"])
            if delay is not None and (delay<0 or not math.isfinite(delay)):
                raise ValueError("Invalid Present-to-display delay")
            if delay is not None:
                mode=r.get("present_mode") or "unknown"
                shown_modes[mode]=shown_modes.get(mode,0)+1
            delays.append(delay)
            completion.append((r.get("in_present_ms"),r.get("render_present_ms")))
    ready,acquired,wait,cpu,post_share=[],[],[],[],[]
    slow_render,slow_display,slow=[],[],[]
    shown={}
    stages={name:[] for name in STAGES}
    gaps=known=0
    before_notice=[]
    previous=last_ready=matched=eligible=displayed=0
    index=0
    for notice,begin,taken,call in info["hybrid"]["capture_clock_ms"]:
        if (not all(map(math.isfinite,(notice,begin,taken,call))) or
                not previous<begin<=taken<=call or (notice and not last_ready<notice<=begin)):
            raise ValueError("Invalid or repeated capture clock")
        # Pacing can fail before the callback even with a very short
        # ready-to-display latency. Exclude gaps crossing the trace boundary.
        if start<=previous<call<end and call-previous>=100:
            gaps+=1
            if notice:
                known+=1
                if notice-previous>=.9*(call-previous):
                    before_notice.append((previous,notice))
        previous=call
        if notice:
            last_ready=notice
        if not start<=call<end:
            continue
        eligible+=1
        index=bisect.bisect_left(times,call-.01,lo=index)
        if index==len(times) or times[index]-call>1:
            continue
        matched+=1
        t,delay=times[index],delays[index]
        shown[call]=math.inf if delay is None else t+delay
        index+=1
        if delay is None:
            continue
        displayed+=1
        acquired.append(t+delay-taken)
        cpu.append(call-taken)
        if notice:
            ready.append(t+delay-notice)
            wait.append(taken-notice)
            if ready[-1]>80:
                post_share.append(delay/ready[-1])
            inside,rendered=completion[index-1]
            if inside and rendered:
                inside,rendered=float(inside),float(rendered)
                if (math.isfinite(inside) and inside>=0 and math.isfinite(rendered)
                        and 0<=rendered<=delay+.25):
                    # Intersect each stage with [Present entry, display].
                    # Rendering can finish before the CPU returns.
                    stages["present_call"].append(min(delay,inside))
                    stages["pending_render"].append(max(0,min(delay,rendered)-inside))
                    stages["display_tail"].append(max(0,delay-max(inside,rendered)))
                    if ready[-1]>80:
                        slow_render.append(stages["pending_render"][-1])
                        slow_display.append(stages["display_tail"][-1])
                        slow.append((t,t+rendered))
    if (len(chains)!=1 or matched<.95*max(len(times),eligible) or
            len(ready)<.9*max(displayed,sum(v is not None for v in delays))):
        raise ValueError("Insufficient capture-to-display coverage")
    if displayed<20:
        if pulse is None:
            raise ValueError("Insufficient capture-to-display coverage")
        # A heavily starved source can still have a complete matched trace.
        # Retain throughput; do not report latency tails on a handful of frames.
        return dict(displayed=displayed, ready_to_display=dict.fromkeys(("p50","p95","p99")))
    if shown_out is not None:
        shown_out.update((call, t) for call,t in shown.items() if math.isfinite(t))
    order=bridge_windows(info["hybrid"]["capture_clock_ms"],start,end,shown)
    if source_path is not None:
        source=source_finishes(source_path,hz,lo,hi,next(iter(chains))[0])
        order.update(render_order(source,slow))
    if gap_path is not None:
        order.update(source_gaps(gap_path,hz,next(iter(chains))[0],before_notice))
    timed=len(stages["pending_render"])
    parts={k:dist(v) if timed>=max(20,.9*len(ready)) else dict.fromkeys(("p50","p95","p99"))
           for k,v in stages.items()}
    return dict(**order,**parts,shown_modes=shown_modes,stage_samples=timed,calls=eligible,matched=matched,displayed=displayed,stable=len(ready),
                submit_gaps_100=gaps,gaps_with_notice=known,gaps_90_before_notice=len(before_notice),
                over_80=len(post_share),over_80_post_90=sum(x>=.9 for x in post_share),
                over_80_timed=len(slow_render),over_80_render_40=sum(x>40 for x in slow_render),
                over_80_display_40=sum(x>40 for x in slow_display),
                ready_to_display=dist(ready),ready_to_acquire=dist(wait),
                acquire_to_display=dist(acquired),acquire_to_present=dist(cpu))


def display_metrics(history, *, synthetic=False, overlay_only=False):
    source, overlay = history["source"], history["overlay"]
    valid_source = not overlay_only and .8 <= source.get("coverage", 0) <= 1.1 and bool(source.get("submitted"))
    if (not .8 <= overlay.get("coverage", 0) <= 1.1 or (not (synthetic or overlay_only) and not valid_source)
            or not overlay.get("displayed")
            or not overlay.get("display_delay", {}).get("n")):
        raise ValueError("Insufficient common display history")
    # A fully covered game can have no displayed samples even while its
    # submissions are well measured. Only quote displayed FPS for the overlay.
    return dict(source_submit_fps=source["submitted"]["fps"] if valid_source else None,
                source_submit_p99_ms=source["submitted"]["intervals"]["p99"] if valid_source else None,
                displayed_fps=overlay["displayed"]["fps"],
                displayed_p99_ms=overlay["displayed"]["intervals"]["p99"],
                display_delay_p95_ms=overlay["display_delay"]["p95"])


def records(folder, summary):
    if isinstance(summary, list):
        meta = folder/"renderer_run.json"
        run = load(meta) if meta.exists() else {}
        arms = run.get("arms", list(dict.fromkeys(r["arm"] for r in summary)))
        rounds = run.get("rounds", len(summary)//max(1,len(arms)))
        player = run.get("player")
        samples = [(r["arm"], r["key"]) for r in summary]
    else:
        arms = list(summary["samples"])
        rounds = summary.get("rounds",len(summary["samples"][arms[0]]) if arms else 0)
        if any(len(rows) != rounds for rows in summary["samples"].values()):
            raise ValueError("Incomplete synthetic series")
        builds = {summary["players"][key] for key in arms}
        if len(builds) != 1:
            raise ValueError("Mixed builds")
        player = builds.pop()
        samples = [(arm, f"{i}-{arm}") for i in range(rounds) for arm in trial_order(arms,i)]
    if len(arms) < 2 or rounds < 2 or not set(arms) <= set(RENDERER_TRIALS):
        raise ValueError("Need repeated renderer trials")
    expected = [(a,f"{i}-{a}") for i in range(rounds) for a in trial_order(arms,i)]
    if len(samples) != len(expected):
        raise ValueError("Missing renderer trials")
    for (arm,key),(name,base) in zip(samples,expected):
        if arm != name or key not in (base, *(f"{base}-retry{n}" for n in range(1,4))):
            raise ValueError("Unexpected trial order or sample")
    return samples, player


def record_final_draw(total, key, draw):
    """Keep fallback runs visible even if another run dominates the median."""
    usage = total.setdefault("final_draw", {"runs": [], "active_every_run": True})
    count = draw["specialized"]
    share = count / (count + draw["standard"])
    usage["runs"].append(dict(draw, run=key, specialized_share=round(share, 5)))
    usage["active_every_run"] &= count > 0
    return share


def routing_metrics(history, h):
    """Game submissions and internal GPU spans only. No inference about display."""
    from scripts.dx12_residence import dist, stages
    source = history["source"]
    rows = h.get("dx12_queue_ms", [])
    if not .8 <= source.get("coverage", 0) <= 1.1 or not source.get("submitted") or not rows:
        raise ValueError("Routing requires measured game submissions and GPU clocks")
    spans = dist(stages(row, True)["reconstruction"] for row in rows)
    return dict(source_submit_fps=source["submitted"]["fps"],
                source_submit_p99_ms=source["submitted"]["intervals"]["p99"],
                reconstruction_p50_ms=spans["p50"], reconstruction_p95_ms=spans["p95"])


def compare(folder, *, overlay_only=False, order=False, session_only=False, source_clock=False,
            routing_only=False):
    summary = load(folder/"summary.json")
    if routing_only and (not isinstance(summary, list) or overlay_only or order or session_only or source_clock):
        raise ValueError("Use routing-only by itself on paired game runs")
    if source_clock and not isinstance(summary,dict):
        raise ValueError("Source gap analysis requires synthetic DX11 traces")
    if order and (overlay_only or not isinstance(summary,list)):
        raise ValueError("Render order requires paired game traces")
    samples, player = records(folder,summary)
    if routing_only and {arm for arm, _ in samples} != {
            "dx12-direct-clock-overlap", "dx12-direct-clock-adaptive-final-overlap"}:
        raise ValueError("Routing requires matching Overlap and adaptive shader runs")
    common = None
    checksum = None
    values = {}
    totals = {}
    for arm,key in samples:
        info = load(folder/(key+".json"))
        verify_renderer(info,arm)
        h = info["hybrid"]
        overall = info["overall"]
        gate = info["live_stages_ms"]["admission"]
        # Resolve includes three extra cross-queue handoff markers. The
        # original ten columns are common to both instrumented renderers.
        width=len((h.get("dx12_queue_ms") or [[]])[0])
        if width==13 and info.get("resolve_compute"):
            width=10
        scope = (info["hardware"],info["resolution"],info["config"],info["pipeline_key"],
                 info.get("camera_fov",0),info["capture"]["actual"],width,
                 info.get("capture_clock",False))
        if (common is not None and scope != common) or info["capture"]["retries"]:
            raise ValueError("Mixed environment, capture or pipeline settings")
        common = scope
        history = load(folder/(key+".display.json"))
        lo,hi = info["qpc_window"]
        hz = info["qpc_frequency"]
        if history["qpc_window"] != [lo+hz,hi-3*hz] or history["qpc_frequency"] != hz:
            raise ValueError("Display interval does not belong to measured session")
        row = routing_metrics(history, h) if routing_only else display_metrics(
            history, synthetic=isinstance(summary, dict), overlay_only=overlay_only)
        if isinstance(summary,dict) and not overlay_only:
            # The fixture maintains its own Present-return clock even if
            # Windows omits occluded source events. Keep the clocks separate.
            series = summary["samples"][arm][int(key.partition("-")[0])]
            row["target_return_p99_ms"] = series["target_p99"]
        control=any(h.get(k,0) for k in PASSTHROUGH.values())
        row.update(correction_age_p95_ms=None if control else overall["correction_age_p95_ms"],
                   fresh_per_s=None if control else overall["fresh_corrections_per_s"])
        energy = folder/(key+".energy.json")
        rails = load(energy).get("rails",{}) if energy.exists() else {}
        for rail in ("SOC","NPU","SYSTEM"):
            data=rails.get(rail,{})
            row[rail.lower()+"_w"]=data.get("mean_w")
            row[rail.lower()+"_mj_per_fresh"]=data.get("gross_mj_per_fresh")
        values.setdefault(arm,[]).append(row)
        total = totals.setdefault(arm,dict(timeouts=0, admission_fallbacks=0, dropped=0,
                                          direct_inputs=0, copied_input_bytes=0))
        if info.get("adaptive_final"):
            row["specialized_share"] = record_final_draw(total, key, h["final_draw"])
        total["timeouts"] += gate["timeouts"]
        total["admission_fallbacks"] += gate["fallback"]
        if routing_only:
            total["dropped"] = None
        else:
            total["dropped"] += history["overlay"]["dropped"]
        total["direct_inputs"] += h.get("direct_inputs",0)
        total["copied_input_bytes"] += h["dx12_input_bytes"]
        if info.get("adaptive_proxy"):
            decision=h["balance"]
            for k in ("graphics","compute","trials","kept","rejected","quiet","slow","resets","unavailable"):
                total[k]=total.get(k,0)+decision[k]
            for k in ("no_gain","lost_cadence","timeout_exits","extensions","held","forecasts",
                      "pressure","hits","late_slots","withheld"):
                if k in decision:
                    total[k]=total.get(k,0)+decision[k]
            if "max_hold" in decision:
                total["max_hold"]=max(total.get("max_hold",0),decision["max_hold"])
            row["compute_share"]=decision["compute"]/h["direct_inputs"]
            for i,lane in enumerate(("graphics","compute")):
                count=decision["observations"][i]
                row[lane+"_observed_ms"]=decision["wait_ms"][i]/count if count else None
        if control:
            for field in PASSTHROUGH.values():
                total[field]=total.get(field,0)+h[field]
        if order and not info.get("capture_clock"):
            raise ValueError("Render order requires capture clocks")
        if info.get("capture_clock") and not routing_only:
            timing=capture_metrics(info,folder/(key+".overlay.csv"),
                                   source_path=folder/(key+".csv") if order else None,
                                   gap_path=folder/(key+".source.csv") if source_clock else None)
            if source_clock:
                for name in ("source_bracketed","source_gap_90","source_within_5"):
                    total[name]=total.get(name,0)+timing[name]
            if isinstance(summary,dict) and summary.get("pulse") and not session_only:
                pressure=load(folder/(key+".pulse.json"))
                if (pressure["copies"]+pressure["dispatches"]+pressure.get("draws",0) != summary["pulse"] or
                        pressure.get("graphics_chunks",0)!=summary.get("graphics_chunks",0) or
                        pressure.get("draws",0)!=(32 if summary.get("graphics_chunks") else 0) or
                        pressure["dispatches"] != summary["shader"] or pressure["batches"]<=0 or
                        pressure.get("flush16",False)!=summary.get("flush16",False)):
                    raise ValueError("Mixed workloads")
                if pressure.get("draws"):
                    current = pressure.get("graphics_checksum")
                    if not current or (checksum is not None and checksum != current):
                        raise ValueError("Different producer output")
                    checksum = current
                # Bucket by Present time, including frames displayed after load ends.
                hot=capture_metrics(info,folder/(key+".overlay.csv"),pulse=pressure)
                seconds=(pressure["end"]-pressure["start"])/hz
                row["pulse_batches_per_s"]=pressure["batches"]/seconds
                row["pulse_shown_per_s"]=hot["displayed"]/seconds
                total["sparse_pulses"]=total.get("sparse_pulses",0)+int(hot["displayed"]<20)
                for p in ("p50","p95","p99"):
                    row[f"pulse_ready_{p}_ms"]=hot["ready_to_display"][p]
                    for stage in STAGES:
                        row[f"pulse_{stage}_{p}_ms"]=hot.get(stage,{}).get(p)
                total["pulse_stage_samples"]=total.get("pulse_stage_samples",0)+hot.get("stage_samples",0)
            total.setdefault("shown_modes",[]).append(timing["shown_modes"])
            if order:
                for name in ("over_80_ordered","over_80_multiple","over_80_later_game_first","over_80_within_3"):
                    total[name]=total.get(name,0)+timing[name]
            for metric in ("ready_to_display","ready_to_acquire","acquire_to_display","acquire_to_present",*STAGES):
                for percentile in ("p50","p95","p99"):
                    row[f"{metric}_{percentile}_ms"]=timing[metric][percentile]
            for name in ("matched","calls","displayed","stable","stage_samples","bridge_stable","bridge_due","bridge_room_8",
                         "bridge_matched","bridge_base_visible",
                         "submit_gaps_100","gaps_with_notice",
                         "gaps_90_before_notice","over_80","over_80_post_90",
                         "over_80_timed","over_80_render_40","over_80_display_40"):
                total[name]=total.get(name,0)+timing[name]
            for name in ("slot_checks","slot_wakes","slot_prepared","slot_offers","slot_work_ms",
                         "early_offers","early_wakes"):
                total[name]=total.get(name,0)+h[name]
            if info.get("proxy_stage"):
                for name in ("staged_pairs","staged_used"):
                    total[name]=total.get(name,0)+h[name]
        if overlay_only:
            total["min_source_coverage"] = min(total.get("min_source_coverage",1),
                                               history["source"].get("coverage",0))
        if info.get("dx12_schedule","off") != "off":
            for field,count in h["submission"].items():
                key = "submission_"+field
                prior = total.get(key,0)
                total[key] = max(prior,count) if field=="max_ms" else prior+count
    metrics = {}
    for arm,rows in values.items():
        metrics[arm] = {k:round(median(r[k] for r in rows),3) if all(r[k] is not None for r in rows)
                        else None for k in rows[0]}
    return dict(source="game" if isinstance(summary,list) else "synthetic",player=player,overlay_only=overlay_only,
                routing_only=routing_only,session_only=session_only,rounds=len(samples)//len(metrics),median_of_runs=metrics,totals=totals,installable=False)


GRAPHICS_GROUPS = {"gfx-one":1,"gfx-four":4,"gfx-sixteen":16}
SHADER_GROUPS = ("shader","shader-pair","shader-one")
PRODUCERS = ("bandwidth","bandwidth-flush","bandwidth-slices","bandwidth-fine")


DROP_PHASES = ("drops_before", "drops_during", "drops_after")


def drop_phases(rows, history, burst):
    """Classify by submission time. Preserve all drops in the release gate."""
    lo, hi = history["qpc_window"]
    start, end = burst["start"], burst["end"]
    if not lo <= start < end <= hi or burst["frequency"] != history["qpc_frequency"]:
        raise ValueError("Incompatible pressure clock")
    counts = dict.fromkeys(DROP_PHASES, 0)
    for row in rows:
        at = int(row["present_start_qpc"])
        if lo <= at < hi and row["dropped"] == "1":
            if int(row["qpc_frequency"]) != burst["frequency"]:
                raise ValueError("Mismatched drop clock")
            counts[DROP_PHASES[bisect.bisect_right((start, end), at)]] += 1
    if sum(counts.values()) != history["overlay"]["dropped"]:
        raise ValueError("Drop count differs from display history")
    return counts


def producer_report(folder):
    """Only compare complete mirrored sets with a common displayed flip mode."""
    study=load(folder/"producer.json")
    arm=study["arm"]
    rounds=study["rounds"]
    vk_key=None
    scenes=SHADER_GROUPS if "pulse_exe" in study else PRODUCERS
    if "vulkan" in study:
        from scripts.vulkan_producer import GROUPS,identity
        lane=study["vulkan"]
        if lane not in ("main","async","both") or "pulse_exe" not in study:
            raise ValueError("Invalid Vulkan measurement scope")
        scenes=[s for s in GROUPS if lane=="both" or s.startswith("vk-"+lane+"-")]
    checksum=None
    if study.get("graphics_sweep"):
        if "vulkan" in study or "pulse_exe" not in study:
            raise ValueError("Invalid DX12 graphics study")
        scenes=tuple(GRAPHICS_GROUPS)
    if "duel" in study:
        if study["duel"] not in scenes[1:]:
            raise ValueError("Unsupported producer policy")
        scenes=[scenes[0],study["duel"]]
    expected=[(i,k) for i in range(rounds) for k in trial_order(list(scenes),i)]
    if (arm!="dx12-direct-clock-overlap" or rounds<2 or rounds%2 or
            [(r["trial"],r["scene"]) for r in study["samples"]]!=expected):
        raise ValueError("Incomplete or reordered producer study")
    samples=[]
    modes=set()
    scope=None
    for entry in study["samples"]:
        i,scene=entry["trial"],entry["scene"]
        path=folder/f"{i}-{scene}.json"
        info=load(path)
        verify_renderer(info,arm)
        current=[info[k] for k in ("hardware","resolution","config","pipeline_key")]
        if info["capture"]["retries"] or (scope is not None and scope!=current):
            raise ValueError("Inconsistent renderer settings")
        scope=current
        history=load(path.with_suffix(".display.json"))
        hz=info["qpc_frequency"]
        lo,hi=info["qpc_window"]
        if history["qpc_window"]!=[lo+hz,hi-3*hz] or history["qpc_frequency"]!=hz:
            raise ValueError("Mismatched producer trace")
        stats=display_metrics(history,synthetic=True,overlay_only=True)
        burst=None
        if "pulse_exe" in study:
            burst=load(path.with_suffix(".pulse.json"))
            if "vulkan" in study:
                evidence=burst.get("vulkan") or {}
                keys=("device","driver","family","flags","checksum")
                if set(evidence)!=set(keys) or identity(scene,[evidence[k] for k in keys])!=evidence:
                    raise ValueError("Incomplete Vulkan evidence")
                key=(evidence["device"],evidence["driver"],evidence["checksum"])
                if vk_key and key!=vk_key:
                    raise ValueError("Vulkan driver, device or pixel mismatch")
                vk_key=key
            elif burst.get("vulkan"):
                raise ValueError("Unexpected Vulkan evidence")
            draws=32 if study.get("graphics_sweep") else 0
            if burst.get("cooperative_lists",False)!=study.get("cooperative_lists",False):
                raise ValueError("Mixed command list layouts")
            if draws:
                current_sum=burst.get("graphics_checksum")
                if not current_sum or (checksum is not None and checksum!=current_sum):
                    raise ValueError("Different producer output")
                checksum=current_sum
            if (burst["shader_group"]!=scene or burst["dispatches"]!=(0 if draws else 4) or burst["copies"]
                    or burst.get("draws",0)!=draws or burst.get("graphics_chunks",0)!=GRAPHICS_GROUPS.get(scene,0)
                    or burst["batches"]<=0 or burst["frequency"]!=hz
                    or not 5*hz<=burst["end"]-burst["start"]<=6*hz):
                raise ValueError("Mismatched shader workload")
        timing=capture_metrics(info,path.with_suffix(".overlay.csv"),pulse=burst)
        if timing["displayed"]<20:
            raise ValueError("Insufficient producer study samples")
        modes.update(timing["shown_modes"])
        samples.append(dict(trial=i,scene=scene,modes=timing["shown_modes"],
                            target_fps=entry["metrics"]["target_fps"],
                            target_p99_ms=entry["metrics"]["target_p99"],
                            displayed_fps=stats["displayed_fps"],gap_p99_ms=stats["displayed_p99_ms"],
                            fresh=info["overall"]["fresh_corrections_per_s"],
                            age_ms=info["overall"]["correction_age_p95_ms"],
                            timeouts=info["live_stages_ms"]["admission"]["timeouts"],
                            soc_w=entry["soc_w"],dropped=history["overlay"]["dropped"],
                            pending_ms=timing["pending_render"]["p95"],
                            tail_ms=timing["display_tail"]["p95"],
                            ready_ms=timing["ready_to_display"]["p95"]))
        if burst:
            with path.with_suffix(".overlay.csv").open(encoding="utf-8-sig", newline="") as fp:
                samples[-1].update(drop_phases(csv.DictReader(fp), history, burst))
            seconds=(burst["end"]-burst["start"])/hz
            samples[-1]["pulse_fps"]=timing["displayed"]/seconds
            samples[-1]["draws_s" if draws else "dispatches_s"]=(draws or 4)*burst["batches"]/seconds
    consistent=len(modes)==1 and "unknown" not in modes
    summary={}
    if consistent:
        for scene in scenes:
            rows=[r for r in samples if r["scene"]==scene]
            counters = ("timeouts", "dropped") + (DROP_PHASES if "pulse_exe" in study else ())
            summary[scene]={k:round(median(r[k] for r in rows),3)
                            for k in rows[0] if k not in ("scene","trial","modes",*counters)
                            and all(r[k] is not None for r in rows)}
            for k in counters:
                summary[scene][k]=sum(r[k] for r in rows)
    return dict(common_mode=consistent,vulkan_key=vk_key,samples=samples,summary=summary,installable=False)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folder",type=Path)
    parser.add_argument("--overlay-only",action="store_true",
                        help="Exclude all source performance metrics when the covered game history is incomplete")
    parser.add_argument("--routing-only",action="store_true",
                        help="Game shader routing and GPU clocks only, without display claims")
    parser.add_argument("--source-gaps",action="store_true",
                        help="Check long capture gaps against synthetic DX11 source submissions")
    parser.add_argument("--session-only",action="store_true",
                        help="Keep complete session metrics only, without estimating a separate short pulse window")
    parser.add_argument("--render-order",action="store_true",
                        help="Correlate slow overlay frames with game render completions")
    args=parser.parse_args()
    if (args.folder/"producer.json").is_file():
        if args.source_gaps or args.render_order or args.session_only or args.routing_only:
            parser.error("Producer studies use source Present returns and full overlay timing")
        report=producer_report(args.folder)
    else:
        report=compare(args.folder,overlay_only=args.overlay_only,order=args.render_order,
                       session_only=args.session_only,source_clock=args.source_gaps,routing_only=args.routing_only)
    print(json.dumps(report,indent=2,allow_nan=False))
