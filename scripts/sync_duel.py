"""Compare HDR Sync on generated windows or a foreground game. Numeric telemetry only."""
import argparse
import csv
import json
import math
from bisect import bisect_right
from contextlib import ExitStack, nullcontext
import subprocess
import time

from scripts import async_duel as duel
from scripts.async_duel_report import display_events
from scripts.benchmark_sustained_session import window_power
from scripts.renderer_duel_report import dist


PRESETS=("1x_320","1x_384","1x_448","1x_512","1x_640",
         "2x_320","2x_320_384","2x_384","2x_384_512","2x_512","2x_384_640","2x_512_640")


SCHEDULES=("normal","one","late","isolate","flip","priority","linear","offset","phase","phase-isolate","phase-priority",
           "ahead","ahead-isolate","ahead-priority","ahead-linear","ahead-linear-isolate","ahead-linear-priority")


def check_upload(trace,preset,resident):
    width=int(preset.split("_")[-1])
    height={320:192,384:224,448:256,512:288,640:360}[width]
    count=len(trace["events"])
    expected=width*height*8*(1 if resident else 2)*count
    if (not count or trace["upload_bytes"]!=expected or
            ("resident_draws" in trace and trace["resident_draws"]!=(count if resident else 0))):
        raise ValueError("Incorrect submitted grid bytes or unexpected matched guide route")


def check_route(s, rows, preset, mode, direct, compute):
    if s["config"]["preset"] != preset or s["dx12_failed"] or not rows:
        raise ValueError("Missing samples, wrong preset or DX12 fallback")
    matched = mode == "matched"
    h = s["hybrid"]
    if (s["direct_wgc"] != direct or s["compute_proxy"] != compute
            or bool(h["dx12_frames"]) != matched
            or (matched and (h["dx12_frames"] < len(rows)
                             or h["direct_inputs" if direct else "local_copies"] < len(rows)
                             or h["local_copies" if direct else "direct_inputs"]))):
        raise ValueError("Unexpected Sync capture or draw path")
    last_id = last_stamp = 0
    for r in rows:
        if (r["matched"] != matched or not r["source_seq"] > last_id
                or not last_stamp < r["source_ms"] <= r["call_ms"]
                or not 0 < r["dequeue_ms"] <= r["ready_ms"] <= r["call_ms"] <= r["end_ms"]
                or not all(math.isfinite(v) for v in r.values())):
            raise ValueError("Mismatched capture, repeated source or invalid Sync clocks")
        last_id, last_stamp = r["source_seq"], r["source_ms"]


def check_publication(trace, fault):
    """A failed inference cancels one reservation and leaves passthrough ungated."""
    rows=[dict(zip(trace["columns"],event,strict=True)) for event in trace["events"]]
    if (not any(r["matched"] for r in rows) or trace["cancelled"]!=int(fault=="npu")):
        raise ValueError("Missing early draw or unexpected cancellation")
    for r in rows:
        published=r["published_ms"]
        if r["matched"]:
            if not 0<r["ready_ms"]<=published<=r["call_ms"]:
                raise ValueError("Unverified edit publication")
        elif published:
            raise ValueError("Unexpected edit on bypass frame")


def post_present(rows, shown, records, hz, queue):
    """Pair by the API interval, never by query retirement order or nearest time."""
    starts=[r["call_ms"] for r in rows]
    samples={}
    for event in queue:
        if len(event)!=10 or not all(map(math.isfinite,event)):
            raise ValueError("Unexpected matched DX12 timestamp layout")
        begin,_,_,_,_,_,submit,gpu_start,gpu_end,stamp=event
        i=bisect_right(starts,stamp)-1
        if i<0 or stamp>rows[i]["end_ms"]:
            continue  # No corresponding successful Sync event.
        r=rows[i]
        if (i in samples or not r["dequeue_ms"]<=begin<=r["ready_ms"]<=submit<=starts[i]
                or not 0<gpu_start<=gpu_end):
            raise ValueError("Invalid or duplicate matched draw")
        published=r.get("published_ms",0)
        if published and not submit<=published<=starts[i]:
            raise ValueError("Invalid GPU edit release")
        samples[i]=(submit,gpu_start,gpu_end)
    grouped=[]
    prior=dict(long_waits=0,paired=0,finished_before_eligible=0)
    for i in shown.keys() & samples.keys():
        submit,gpu_start,gpu_end=samples[i]
        e=records[i]
        # Keep signed offsets. A draw can finish before Present returns.
        end=rows[i]["end_ms"]
        point=dict(call_to_display=shown[i]-starts[i],return_to_display=shown[i]-end,
                   submit_to_start=gpu_start-submit,draw_span=gpu_end-gpu_start,
                   end_gpu_to_display=shown[i]-gpu_end,end_gpu_from_return=gpu_end-end)
        # A queued draw deliberately waits for the CPU edit fence. Only the
        # part beyond publication can expose outstanding GPU delay.
        eligible=rows[i].get("published_ms",0) or submit
        point.update(lead=eligible-submit,eligible_to_start=gpu_start-eligible)
        if gpu_start-eligible>1000/30:
            prior["long_waits"]+=1
            # Never bridge a missing GPU query. The prior command list may
            # have retired even if Windows did not display that presentation.
            if i-1 in samples:
                prior["paired"]+=1
                prior["finished_before_eligible"]+=int(samples[i-1][2]<=eligible-1)
        if e.get("render_present_ms"):
            ready=int(e["present_start_qpc"])*1000/hz+float(e["render_present_ms"])
            point.update(end_gpu_to_pm_ready=ready-gpu_end,pm_ready_to_display=shown[i]-ready)
        grouped.append(point)
    report=dict(timed=len(shown),paired=len(grouped),queries=len(queue),matched=len(samples))
    if grouped:
        tail=sorted(grouped,key=lambda p:-p["call_to_display"])[:math.ceil(len(grouped)/20)]
        keys=set.intersection(*(set(p) for p in grouped))
        report["prior_draw"]=prior
        report["ms"]={k:dist([p[k] for p in grouped]) for k in sorted(keys)}
        report["slowest_5pct_mean_ms"]={k:round(math.fsum(p[k] for p in tail)/len(tail),4)
                                      for k in sorted(keys)}
    return report


def motion_metrics(rows, shown):
    ages, gaps, errors, intervals = [], [], [], []
    for i, t in sorted(shown.items()):
        src = rows[i]["source_ms"]
        if not 0 < src <= rows[i]["call_ms"] <= t:
            raise ValueError("Missing or invalid WGC timestamp")
        ages.append(t-src)
        r=rows[i]
        # Use the very same timed displays for each component. WGC can
        # timestamp a capture ahead of CPU pickup, so keep the signed offset.
        intervals.append((t-src,r["dequeue_ms"]-src,r["ready_ms"]-r["dequeue_ms"],
                          r["call_ms"]-r["ready_ms"],t-r["call_ms"]))
        if i-1 in shown:
            ds = src-rows[i-1]["source_ms"]
            dt = t-shown[i-1]
            if ds <= 0 or dt <= 0:
                raise ValueError("Nonmonotonic WGC or display clock")
            gaps.append(dt)
            errors.append((dt-ds)**2)
    if not errors:
        return {}
    count=math.ceil(len(intervals)/20)
    tail=sorted(intervals,key=lambda x:-x[0])[:count]
    names=("age","source_to_pickup","pickup_to_ready","ready_to_call","call_to_display")
    means={name:round(math.fsum(col)/count,4) for name,col in zip(names,zip(*tail))}
    return dict(age=dist(ages), gaps=dist(gaps), pairs=len(errors),
                slowest_5pct=dict(count=count,mean_ms=means),
                pickup_to_display=dist([t-rows[i]['dequeue_ms'] for i,t in shown.items()]),
                call_to_display=dist([x[-1] for x in intervals]),
                return_to_display=dist([t-rows[i]["end_ms"] for i,t in shown.items()]),
                rms_ms=math.sqrt(sum(errors)/len(errors)), longest_ms=max(gaps))


def game_cadence(ticks, start, end, lo, hi, hz):
    """Score only the common power interval, retaining full-session stats separately."""
    source = [t for t in ticks if start <= t <= end]
    steady = [t for t in source if lo <= t < hi]
    gaps = [1000*(b-a)/hz for a, b in zip(steady, steady[1:])]
    if (not gaps or min(gaps) <= 0 or max(steady[0]-lo, hi-steady[-1]) > hz/4
            or max(gaps) > 250):
        raise ValueError("Incomplete steady game interval")
    return [t/hz for t in source], gaps


def dxgi_ticks(path, pid, frequency):
    """Require a closed, lossless session and one application swap chain."""
    lines=path.read_text(encoding="ascii").splitlines()
    if (not lines or lines[0]!=f"start,{frequency},50,0"
            or lines[-1]!="end,0,0,0,0,0"):
        raise ValueError("DXGI capture failed, unfinished or lost events")
    ticks=[]
    chains=set()
    for line in lines[1:-1]:
        if line=="tick":
            continue
        qpc,owner,tid,event,swap,seq,detail=map(int,line.split(","))
        if (owner,tid,event,seq,detail)!=(pid,0,42,0,0) or not swap:
            raise ValueError("Unexpected DXGI record")
        chains.add(swap)
        ticks.append(qpc)
    if len(chains)!=1 or any(b<=a for a,b in zip(ticks,ticks[1:])):
        raise ValueError("Ambiguous DXGI game clock")
    return ticks


def dxgi_stats(ticks, game_path, pid, hz, start, end):
    calls=[t for t in ticks if start<=t<=end]
    if len(calls)<3:
        raise ValueError("Insufficient DXGI Present events")
    dt=[1000*(b-a)/hz for a,b in zip(calls,calls[1:])]
    with game_path.open(encoding="utf-8-sig",newline="") as f:
        pm=[int(r["present_start_qpc"]) for r in csv.DictReader(f)
            if int(r["pid"])==pid and int(r["qpc_frequency"])==hz
            and start<=int(r["present_start_qpc"])<=end]
    # Different ETW subscriptions timestamp the same API call a few
    # microseconds apart. Require a unique one-to-one match within 50 us.
    from bisect import bisect_left, bisect_right
    tol=hz//20000
    matches=set()
    offsets=[]
    for t in pm:
        i=bisect_left(calls,t-tol)
        if i+1!=bisect_right(calls,t+tol) or i in matches:
            raise ValueError("Ambiguous DXGI cross-check")
        matches.add(i)
        offsets.append(abs(t-calls[i])*1e6/hz)
    shared=len(matches)
    if shared<10:
        raise ValueError("Cannot cross-check DXGI with PresentMon")
    return dict(clock="DXGI Present start",presents=len(calls),fps=hz*(len(calls)-1)/(calls[-1]-calls[0]),
                worst_gap_ms=max(dt),between_presents_ms=dist(dt),pm_events=len(pm),
                pm_correlated=shared,pm_max_offset_us=max(offsets),pm_out_of_order=sum(b<=a for a,b in zip(pm,pm[1:])),
                pm_missing=len(calls)-shared,leading_ms=1000*(calls[0]-start)/hz,
                trailing_ms=1000*(end-calls[-1])/hz)


def build_surface_player():
    """Keep both optional SDKs and the experimental executable outside the release build."""
    from scripts.async_vulkan import COMPILER, ROOT, apex_shaders, discover_vulkan_include, overlay
    from scripts.composition_lab import SDK
    headers=discover_vulkan_include()
    if not headers or not all((SDK/f).is_file() for f in ("Presentation.h","PresentationTypes.h")):
        raise RuntimeError("Install the Vulkan and composition lab headers first")
    spv_dir = overlay.OUT_DIR / "vk_apex_spv"
    spv_dir.mkdir(parents=True, exist_ok=True)
    apex_shaders(spv_dir)
    directory=ROOT/"results"/"sync-surface"
    directory.mkdir(parents=True,exist_ok=True)
    args=overlay.overlay_compile_command(COMPILER,ROOT/"native/universal_hexagon_overlay.cpp",
                                         directory/"surface.exe")
    args.insert(args.index("-o"),str(ROOT/"native/vulkan_apex.cpp"))
    subprocess.run(args+["-DHEXEN_SCANOUT_LAB","-DHEXEN_ASYNC_VK","-DHEXEN_VK_APEX","-DUNICODE","-D_UNICODE",
                         "-I"+str(SDK),"-I"+str(headers),"-I"+str(spv_dir)],check=True,timeout=300)


def surface_clock():
    """Bracket the Windows interrupt clock in QPC, choosing the tightest sample."""
    import ctypes
    kernel = ctypes.windll.kernel32
    interrupt = ctypes.WinDLL('api-ms-win-core-realtime-l1-1-1.dll').QueryInterruptTimePrecise
    def sample():
        a,b,tick,hz = (ctypes.c_longlong() for _ in range(4))
        kernel.QueryPerformanceFrequency(ctypes.byref(hz))
        kernel.QueryPerformanceCounter(ctypes.byref(a))
        interrupt(ctypes.byref(tick))
        kernel.QueryPerformanceCounter(ctypes.byref(b))
        return ((b.value-a.value)*1000/hz.value,
                (b.value+a.value)*500/hz.value-tick.value/10000)
    return min(sample() for _ in range(12))


def surface_events(data, calls, hz, lo, hi, calibration):
    """Match by source ordinal and presentation ID. Only independent flips have display timestamps."""
    from scripts.composition_lab import TAG, presentation
    if len(calibration)!=2 or any(not 0<=width<.1 for width,_ in calibration):
        raise ValueError("Missing precise surface clock")
    offsets=[value for _,value in calibration]
    if not all(map(math.isfinite,offsets)) or abs(offsets[0]-offsets[1])>.25:
        raise ValueError("Surface clock drift")
    sent=dict(data["ids"])
    if set(sent)!=set(range(1,len(calls)+1)):
        raise ValueError("Incomplete surface IDs")
    selected={i+1 for i,(t,_) in enumerate(calls) if lo<=t<hi}
    info=presentation(data,selected)
    if len(selected)<20:
        raise ValueError("Insufficient surface samples")
    chosen={sent[i]:i-1 for i in selected}
    out={}
    outputs=set()
    for pid,tag,output,stamp,_ in data["flips"]:
        if pid in chosen and tag==TAG:
            outputs.add(output)
            i=chosen[pid]
            t=stamp/10000+sum(offsets)/2
            if not 0<=t-calls[i][0]*1000/hz<1000:
                raise ValueError("Invalid surface display clock")
            out[i]=min(out.get(i,t),t)
    if len(outputs)>1:
        raise ValueError("Multiple surface outputs")
    return out,dict(status="independent flip subset",expected=len(selected),timed=len(out),
                    flagged=info["skipped"]+info["canceled"],presentation=info)


def score(path, power, preset, mode, direct=False, compute=False, pid=None, game_warmup_ms=10000,
          clock_path=None, *, allow_partial_game=False):
    s = json.loads(path.read_bytes())
    if (not s["config"]["sync_mode"] or s["capture"]["actual"] != "Window WGC"
            or not s["config"]["hdr_active"] or s["capture"]["retries"]):
        raise ValueError("Expected uninterrupted HDR Window WGC Sync")
    trace = s["live_stages_ms"]["sync"]
    rows = [dict(zip(trace["columns"], a, strict=True)) for a in trace["events"]]
    check_route(s, rows, preset, mode, direct, compute)
    if s.get("matched_player") and not (0<=trace["shared_frames"]<=trace["specialized_frames"]<=trace["resident_draws"]==len(rows)):
        raise ValueError("Inconsistent adaptive input counters")
    if trace["checks"]:
        raise ValueError("Do not score a verification session")
    hz = s["qpc_frequency"]
    start, end = s["qpc_window"]
    epoch, wall_end = s["wall_window_epoch_ms"]
    if abs(wall_end-epoch-1000*(end-start)/hz) > 100:
        raise ValueError("Clock drift")
    # Leave time for the opaque flip transition. Never bridge missing game
    # events by interpreting a run's first/last timestamp as continuous.
    warmup = game_warmup_ms if pid else 3000
    points = [x["ts"] for x in power if epoch+warmup <= x["ts"] <= wall_end-2000
              and {"SOC","GPU","NPU"} <= x["power_mw"].keys()]
    if len(points)<4 or max(b-a for a,b in zip(points,points[1:]))>1600:
        raise ValueError("Power gap")
    first,last=points[0],points[-1]
    rails=window_power(power,(first,last))
    lo,hi=[start+(x-epoch)*hz/1000 for x in (first,last)]
    calls=[(round(r["call_ms"]*hz/1000),round(r["end_ms"]*hz/1000)) for r in rows]
    timed_records={}
    if (s.get("scanout") or {}).get("surface_frames"):
        shown,coverage=surface_events(s["scanout"]["composition"],calls,hz,lo,hi,
                                      json.loads(path.with_suffix(".clock.json").read_bytes()))
    else:
        with path.with_suffix(".csv").open(encoding="utf-8-sig",newline="") as f:
            shown,coverage=display_events(calls,csv.DictReader(f),hz,lo,hi,timed_records=timed_records)
    gpu=post_present(rows,shown,timed_records,hz,s["hybrid"]["dx12_queue_ms"]) if s.get("sync_clock") else None
    seconds=(last-first)/1000
    active=[r for r,(a,_) in zip(rows,calls) if lo<=a<hi]
    stages={k:dist([r[k] for r in active]) for k in ("wait","acquire","copy","map","pack","qnn","decode","compose","admission","upload")}
    stages["readback"]=dist([r["ready_ms"]-r["dequeue_ms"] for r in active])
    stages["present"]=dist([r["end_ms"]-r["call_ms"] for r in active])
    stages["host_other"]=dist([r["call_ms"]-r["ready_ms"]-sum(r[k] for k in
                              ("pack","qnn","decode","compose","admission","upload")) for r in active])
    game=None
    if pid:
        from scripts.qnn_game_trace import IncompleteGameClock, renderer_stats
        game_path=path.with_suffix(".game.csv")
        if clock_path:
            ticks=dxgi_ticks(clock_path,pid,hz)
            game=dxgi_stats(ticks,game_path,pid,hz,start,end)
        else:
            try:
                game=renderer_stats(game_path,pid,s)
            except IncompleteGameClock:
                if not allow_partial_game:
                    raise
                game={}
            game["clock"]="PresentMon"
            if game.get("worst_gap_ms",math.inf)>250:
                # No independent clock. A gap can reflect real stutter or omitted
                # events. Don't publish a whole-session game FPS in either case.
                game.update(status="partial clock",fps=None,displayed_fps=None)
            with game_path.open(encoding="utf-8-sig",newline="") as f:
                producer=list(csv.DictReader(f))
            if (not producer or any(int(r["pid"])!=pid or int(r["qpc_frequency"])!=hz for r in producer)
                    or len({r["swap_chain_index"] for r in producer if start<=int(r["present_start_qpc"])<=end})!=1):
                raise ValueError("Missing or ambiguous producer stream")
            ticks=[int(r["present_start_qpc"]) for r in producer] if "worst_gap_ms" in game else []
        try:
            source,gaps=game_cadence(ticks,start,end,lo,hi,hz)
        except ValueError:
            # Explicit scheduling and transfer trials can keep independent
            # overlay clocks when the producer interval cannot be scored.
            if clock_path or not allow_partial_game:
                raise
            source=None
            game=dict(clock="PresentMon",status="incomplete steady clock",fps=None,displayed_fps=None)
        else:
            game["steady_gaps_ms"]=dist(gaps)
            game["steady_max_ms"]=max(gaps)
    else:
        source=[float(line.split()[-1]) for line in path.with_suffix(".source.txt").read_text().splitlines() if line.strip()]
        observed=path.with_suffix(".game.csv")
        if observed.exists():
            with observed.open(encoding="utf-8-sig",newline="") as f:
                pm=[int(r["present_start_qpc"]) for r in csv.DictReader(f)]
            pm=[t for t in pm if start<=t<end]
            actual=[t for t in source if start<=t*hz<end]
            if len(pm)<2 or len(actual)<2:
                raise ValueError("Insufficient producer cross-check")
            game=dict(clock="fixture Present",presents=len(actual),pm_events=len(pm),
                      worst_gap_ms=max((b-a)*1000 for a,b in zip(actual,actual[1:])),
                      pm_out_of_order=sum(b<=a for a,b in zip(pm,pm[1:])),
                      pm_longest_forward_jump_ms=max((b-a)*1000/hz for a,b in zip(pm,pm[1:])))
    if source is not None and (len(source)<10 or any(b<=a for a,b in zip(source,source[1:]))):
        raise ValueError("Invalid source cadence")
    if not active:
        raise ValueError("No Sync frames in power window")
    # Windows can assign WGC frame timestamps ahead of CPU pickup.
    # Report actual work duration independently from that clock.
    stages["dequeue_to_call"]=dist([r["call_ms"]-r["dequeue_ms"] for r in active])
    stages["source_to_dequeue"]=dist([r["dequeue_ms"]-r["source_ms"] for r in active])
    stages["source_to_call"]=dist([r["call_ms"]-r["source_ms"] for r in active])
    stages["source_to_ready"]=dist([r["ready_ms"]-r["source_ms"] for r in active])
    fresh=sum(r["qnn"]>0 for r in active)
    producers=sum(lo<=t*hz<hi for t in source) if source is not None else None
    energy=rails["SOC"]["energy_j"]
    if producers==0 or not fresh or energy<=0:
        raise ValueError("No source, fresh inference or energy")
    return dict(seconds=seconds,warmup_ms=warmup,source_hz=producers/seconds if producers else None,game=game,
                linear_frames=trace.get("linear_frames"), shared_frames=trace.get("shared_frames"), specialized_frames=trace.get("specialized_frames"),
                shared_fallbacks=s.get("sync_shared_fallbacks"),
                upload_bytes=trace["upload_bytes"], resident_draws=trace.get("resident_draws"),
                future_source_stamps=sum(r["source_ms"]>r["dequeue_ms"] for r in active),
                capture_pool=s["wgc_buffers"], drained_session=s["live_stages_ms"]["drained_older"],
                submitted_per_source=len(active)/producers if producers else None,j_per_fresh_submit=energy/fresh,
                j_per_display=energy/len(shown) if len(shown)==len(active) else None,
                frames=len(active),matched=sum(r["matched"] for r in active),
                submitted_hz=len(active)/seconds, fresh_hz=fresh/seconds,
                watts={k:rails[k]["energy_j"]/seconds for k in ("SOC","GPU","NPU")},
                gpu=gpu, coverage=coverage, complete=len(shown)==len(active),timed_hz=len(shown)/seconds,
                display=motion_metrics(rows,shown),stages=stages)


def recovery_result(session, fault):
    trace=session["live_stages_ms"]["sync"]
    rows=[dict(zip(trace["columns"],row,strict=True)) for row in trace["events"]]
    npu,dx=session["npu_recovery"],session["overlap_recovery"]
    if (not rows or not session["config"]["hdr_active"] or session["capture"]["actual"]!="Window WGC"
            or session["dx12_failed"] or not npu or not dx or dx["overlap_suspended"]
            or npu["degraded_passthrough"] or npu["consecutive_rebuilds"]
            or npu["rebuilds_succeeded"]!=int(fault=="npu") or npu["total_faults"]!=int(fault=="npu")
            or dx["total_faults"]!=int(fault=="slot") or dx["retries_used"]!=int(fault=="slot")):
        raise ValueError("Unexpected recovery or renderer state")
    sizes=[]
    for r in rows:
        size=(int(r["width"]),int(r["height"]))
        if r["matched"] and r["qnn"]>0 and (not sizes or sizes[-1]!=size):
            sizes.append(size)
        if (r["matched"]!=bool(r["dx12"] and not r["passthrough"])
                or (r["passthrough"] and r["qnn"])):
            raise ValueError("Mislabelled recovery frame")
    gaps=[b["call_ms"]-a["call_ms"] for a,b in zip(rows,rows[1:])]
    if any(b["source_seq"]<=a["source_seq"] or b["source_ms"]<=a["source_ms"]
           for a,b in zip(rows,rows[1:])):
        raise ValueError("Source regression at recovery")
    end=session["qpc_window"][1]*1000/session["qpc_frequency"]
    fresh=sum(r["call_ms"]>end-1500 and r["matched"] and r["qnn"]>0 for r in rows)
    passthrough=sum(r["passthrough"] for r in rows)
    fallback=sum(not r["dx12"] for r in rows)
    if (sizes!=[(2880,1800),(1920,1200),(2880,1800)] or not fresh or end-rows[-1]["call_ms"]>500
            or not rows[-1]["matched"] or not rows[-1]["qnn"]>0
            or bool(passthrough)!=(fault=="npu") or bool(fallback)!=(fault=="slot")):
        raise ValueError(f"Missing recovery evidence {sizes=} {fresh=} {passthrough=} {fallback=}")
    return dict(resized=sizes, final_fresh=fresh, passthrough=passthrough,
                fallback=fallback, longest_gap_ms=max(gaps), retries=dx["retries_used"],
                rebuilds=npu["rebuilds_succeeded"])


def resize_fixture(hwnd,card,fault):
    import ctypes
    user=ctypes.WinDLL("user32")
    owner=ctypes.c_ulong()
    for delay,w,h in ((6,1920,1200),(4,2880,1800)):
        time.sleep(delay)
        user.GetWindowThreadProcessId(ctypes.c_void_p(hwnd),ctypes.byref(owner))
        if card.poll() is not None or owner.value!=card.pid:
            raise RuntimeError("Lost test window")
        if fault=="slot" and w==1920:
            user.ShowWindowAsync(ctypes.c_void_p(hwnd),6)
            time.sleep(.8)
            user.ShowWindowAsync(ctypes.c_void_p(hwnd),4)
            time.sleep(.85)
        if not user.SetWindowPos(ctypes.c_void_p(hwnd),0,0,0,w,h,0x14):
            raise RuntimeError("Fixture resize failed")


def run(args,target,env,power,path,mode):
    source=duel.game_source(path,args) if args.pid else duel.generated_source(target,path,args)
    with source as (hwnd,card):
        cmd=[args.executable,"--config",duel.fc.bundle(args.family),"--hwnd",str(hwnd),"--always-visible",
             "--no-prefs","--hide-menu","--no-auto-preset","--threads",str(args.workers),"--sync","--native",
             "--capture","wgc","--preset",args.preset,"--session-seconds",str(args.seconds),
             "--session-log",path,"--share-cpu","--hdr","on","--sync-trace"]
        if args.surface_order and args.surface=="flip-join":
            cmd.append("--lab-draw-join")
        if args.surface_order and args.surface.endswith("-fast"):
            cmd.append("--lab-proxy-high")
        if args.surface_order and not args.surface.startswith("flip"):
            cmd.append({"draw":"--sync-surface-draw","pump":"--sync-surface-pump",
                        "pump-linear":"--sync-surface-pump","pump-split":"--sync-surface-split",
                        "pump-fast":"--sync-surface-split"}.get(args.surface,"--sync-surface"))
        if args.sync_ahead:
            cmd.append("--sync-ahead")
        if args.cadence:
            cmd.append("--sync-cadence")
        cmd.append("--sync-overlap" if args.overlap else "--no-sync-overlap")
        if args.no_sync_thermal_action:
            cmd.append("--no-sync-thermal-action")
        if args.poll_us is not None:
            cmd.extend(["--rpc-polling-us",str(args.poll_us)])
        if args.fallback:
            # Exercise normal eligibility without forcing a direct route.
            cmd.append("--sync-player")
            cmd.extend(["--presentation","dx11"] if args.fallback=="dx11" else ["--split","50"])
        if mode=="matched":
            if args.player:
                cmd.append("--sync-player")
                if args.sync_clock:
                    cmd.append("--sync-clock")
                if args.submit!="normal":
                    cmd.extend("--sync-"+v for v in args.submit.split("-"))
            else:
                route="--sync-compute" if args.compute else "--sync-direct" if args.direct else "--sync-matched"
                cmd.extend(["--presentation","dx12",route])
                cmd.extend(["--wgc-buffers",str(args.buffers)])
                if args.resident:
                    cmd.append("--sync-resident")
                    if args.sync_draw:
                        cmd.append("--sync-draw")
                    if args.sync_shared:
                        cmd.append("--sync-shared")
                    if args.sync_linear:
                        cmd.append("--sync-linear")
                    if args.sync_cycle:
                        cmd.append("--sync-cycle")
                elif args.upload:
                    cmd.append("--sync-upload")
            if args.immediate:
                cmd.append("--opaque-immediate")
            if args.verify:
                cmd.extend(["--sync-verify","--temporal","0"])
        if args.recovery:
            if not args.production:
                cmd.extend(["--npu-recovery","--overlap-recovery"])
            if args.recovery=="npu":
                cmd.extend(["--inject-npu-fail","65"])
            if args.recovery=="slot":
                cmd.extend(["--inject-overlap-fault","slot_stall:1","--overlap-retry-base-ms","500"])
        surface=bool(args.surface_order and not args.surface.startswith("flip"))
        if surface:
            before=surface_clock()
        with ExitStack() as observers, duel.graphics_load(path,args), path.with_suffix(".log").open("wb") as log, subprocess.Popen(
                cmd,cwd=duel.ROOT,env=env,stdout=log,stderr=subprocess.STDOUT) as player:
            trace=duel.GameTrace(player.pid,path.with_suffix(".csv"),present_mode=True)
            if card and args.trace_source:
                producer=duel.GameTrace(card.pid,path.with_suffix(".game.csv"),present_mode=True)
                producer.start(args.seconds)
                observers.callback(producer.stop)
            try:
                if not args.verify:
                    trace.start(args.seconds)
                if args.recovery:
                    resize_fixture(hwnd,card,args.recovery)
                if args.pid:
                    deadline=time.monotonic()+args.seconds+35
                    while player.poll() is None:
                        if not duel.foreground(hwnd,args.pid) or time.monotonic()>deadline:
                            raise RuntimeError("Focus loss or timeout")
                        time.sleep(.05)
                if player.wait(timeout=args.seconds+35) or (card and card.poll() is not None):
                    raise RuntimeError("Sync fixture failed: "+path.stem)
            finally:
                if player.poll() is None:
                    player.kill()
                trace.stop()
    if surface:
        path.with_suffix(".clock.json").write_text(json.dumps([before,surface_clock()]))
    if card and args.trace_source and producer.reason:
        raise RuntimeError(producer.reason)
    session=json.loads(path.read_bytes())
    if args.surface_order:
        duel.check_proxy_lab(session,"--lab-proxy-high" in cmd,"--lab-draw-join" in cmd)
    if surface:
        data=session["scanout"]
        n=len(session["live_stages_ms"]["sync"]["events"])
        if (bool(data.get("split"))!=(args.surface in ("pump-split","pump-fast")) or
                bool(data.get("pump"))!=args.surface.startswith("pump") or not n or data["surface_frames"]!=n
                or data["compute_frames"]!=(0 if args.surface=="draw" else n)
                or data["scratch"] or len(data["composition"]["ids"])!=n):
            raise ValueError("Unexpected matched presentation route")
    if not args.player and (bool(session.get("sync_draw")) != args.sync_draw or bool(session.get("sync_shared")) != args.sync_shared):
        raise ValueError("Incorrect matched shader or shared input route")
    if bool(session.get("matched_player")) != (mode=="matched" and args.player):
        raise ValueError("Player selection differs from requested route")
    if mode=="matched" and bool(session["live_stages_ms"]["sync"]["upload_bytes"])!=args.upload:
        raise ValueError("Unexpected grid upload")
    ahead=args.sync_ahead or args.submit.startswith("ahead")
    if ahead!=bool(session.get("sync_ahead")):
        raise ValueError("Unexpected draw scheduling")
    if ahead:
        check_publication(session["live_stages_ms"]["sync"],args.recovery)
    if args.recovery:
        return {"recovery":recovery_result(session,args.recovery)}
    if mode=="matched" and args.upload:
        trace=session["live_stages_ms"]["sync"]
        check_upload(trace,args.preset,args.player or args.resident)
        if trace.get("linear_frames",0)!=(len(trace["events"]) if args.sync_linear or "linear" in args.submit else 0):
            raise ValueError("Unexpected matched edit transfer")
    if args.player and mode=="matched" and (
            bool(session.get("sync_clock"))!=args.sync_clock or
            bool(session.get("sync_offset"))!=(args.submit=="offset") or
            bool(session.get("sync_phase"))!=args.submit.startswith("phase") or
            bool(session.get("sync_late"))!=(args.submit=="late") or
            bool(session["hybrid"]["isolated_queue"])!=args.submit.endswith(("isolate","priority")) or
            bool(session["hybrid"]["dx12_priority"])!=args.submit.endswith("priority") or
            bool(session["hybrid"]["capture_queue_priority"])):
        raise ValueError("Unexpected player schedule")
    depth=1 if args.submit in ("one","late") else 2
    if (session["present_sync_interval"]!=int(not(mode=="matched" and (args.immediate or args.submit=="flip")))
            or session["live_stages_ms"]["capture_buffers"]!=session["wgc_buffers"]
            or (mode=="matched" and (session["wgc_buffers"]!=args.buffers or session["present_queue"]!=depth))):
        raise ValueError("Unexpected presentation or capture policy")
    if args.verify:
        trace=session["live_stages_ms"]["sync"]
        check_route(session,[dict(zip(trace["columns"],row,strict=True)) for row in trace["events"]],
                    args.preset,mode,args.direct or args.compute,args.compute)
        checks=trace["checks"]
        if len(checks)!=6 or not all(c["cpu_effect"]["rms"]>0 and c["extra_calls"]==int(args.preset[0]) for c in checks):
            raise ValueError("Incomplete or inactive matched audit")
        if any(c["proxy"]["changed"] or c["end_to_end"]["rms"]>.0005 or
               c["end_to_end"]["max"]>.01 for c in checks):
            raise ValueError("Matched proxy or RGB error exceeds the generated replay gate")
        if args.sync_cycle and [c["shared_input"] for c in checks] != [True,False]*3:
            raise ValueError("Expected three checks of each input transfer")
        return {"checks":checks}
    samples=power.snapshot_samples()
    path.with_suffix(".rails.json").write_text(json.dumps(samples))
    if args.dxgi_clock:
        return None  # Score only after the independent session has drained.
    result=score(path,samples,args.preset,mode,mode=="matched" and (args.direct or args.compute),
                 mode=="matched" and args.compute,args.pid,args.game_warmup*1000,
                 allow_partial_game=args.shared_compare or bool(args.submit_order) or args.cadence_compare or args.overlap_compare)
    if args.surface_order:
        # Keep j_per_display strict. This additionally counts the energy
        # spent on every untimed frame against the ones we can confirm.
        result["surface"]=dict(route=args.surface, clock="GetDisplayedTime" if surface else "PresentMon",
            handoff="worker enqueue" if args.surface.startswith("pump") else "API call",
            j_per_timed_display=result["watts"]["SOC"]/result["timed_hz"] if result["timed_hz"] else None)
    result["sync_draw"]=session.get("sync_draw",False)
    result["sync_shared"]=session.get("sync_shared",False)
    if session.get("sync_cadence"):
        result["sync_cadence"]=session["sync_cadence"]
    if session.get("sync_overlap"):
        result["sync_overlap"]=session["sync_overlap"]
    if session.get("sync_thermal"):
        result["sync_thermal"]=session["sync_thermal"]
    if (mode=="matched" and result["matched"]!=result["frames"]) or (mode=="cpu" and result["matched"]):
        raise ValueError("Unexpected renderer or mismatched source")
    return result


def clock_trial(args,env,out):
    from concurrent.futures import ThreadPoolExecutor
    from scripts.collect_scheduler import build,collect
    from threading import Event
    ready=Event()
    path=out/"present-clock.csv"
    exe=build(dxgi_clock=True)
    duel.focused_target(args.pid,30)
    with ThreadPoolExecutor(max_workers=1) as pool:
        job=pool.submit(collect,exe,path,True,ready,(args.pid,))
        while not ready.wait(.2):
            if job.done():
                job.result()
                raise RuntimeError("Missing DXGI collector header")
        if not path.read_bytes().splitlines()[0].endswith(b",50,0"):
            raise RuntimeError("DXGI timing unavailable")
        with duel.fc.device(),duel.power_samples(out,True) as power:
            for k in ("0-cpu","1-matched"):
                run(args,None,env,power,out/(k+".json"),k.split("-")[1])
                print(k,"finished",flush=True)
        job.result()
    results={}
    for k in ("0-cpu","1-matched"):
        m=k.split("-")[1]
        samples=json.loads((out/(k+".rails.json")).read_bytes())
        r=score(out/(k+".json"),samples,args.preset,m,m=="matched",m=="matched",
                args.pid,args.game_warmup*1000,path)
        results[k]=r
        print(k,r["game"],flush=True)
    (out/"summary.json").write_text(json.dumps(results,indent=2))


def main():
    ap=argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--family",choices=("a","b"),default="b")
    ap.add_argument("--workers",type=int,choices=(2,4,6,8),default=8,help="CPU preparation and decode workers")
    ap.add_argument("--poll-us",type=int,choices=(0,250,500,1000),help="Override fixed FastRPC polling for this trial only")
    ap.add_argument("--build-surface",action="store_true",help="Build the optional generated surface lab and exit")
    ap.add_argument("--surface-order",help="Generated HDR lab only. Comma-separated flip,draw,compute,linear,pump,pump-linear,pump-split,flip-fast,pump-fast,flip-join")
    ap.add_argument("--sync-draw",action="store_true",help="Specialize the resident Sync draw")
    ap.add_argument("--sync-cycle",action="store_true",help="Alternate both input routes on each pixel replay frame")
    ap.add_argument("--sync-shared",action="store_true",help="Write compact input directly into mapped UMA")
    ap.add_argument("--resident",action="store_true",help="Reuse same-frame guide from the matched compute proxy")
    ap.add_argument("--cadence",action="store_true",help="Enable opt-in --sync-cadence integer refresh lock")
    ap.add_argument("--cadence-compare",action="store_true",help="ABBA comparison of stock vs --sync-cadence in Matched Sync")
    ap.add_argument("--cadence-first",action="store_true",help="Start --cadence-compare with cadence first")
    ap.add_argument("--overlap",action="store_true",help="Enable opt-in --sync-overlap multi-slot GPU proxy pipelining")
    ap.add_argument("--overlap-compare",action="store_true",help="ABBA comparison of stock vs --sync-overlap in Matched Sync")
    ap.add_argument("--overlap-first",action="store_true",help="Start --overlap-compare with overlap first")
    ap.add_argument("--no-sync-thermal-action",action="store_true",help="Disable Sync ThermalState::Hot action during ABBA scheduling trials")
    ap.add_argument("--preset",choices=PRESETS,default="2x_320_384")
    ap.add_argument("--resident-first",action="store_true",help="Reverse the guide comparison order")
    ap.add_argument("--audit-ladder",action="store_true",help="Generated six-frame pixel checks for every A and B preset")
    ap.add_argument("--fallback",choices=("dx11","split"),help="Require ordinary CPU Sync in the automatic player")
    ap.add_argument("--source-interval",type=int,choices=(1,2,3,4),default=2)
    ap.add_argument("--load",type=int,choices=(12,19),default=19)
    ap.add_argument("--seconds",type=int,choices=range(12,76),default=15)
    ap.add_argument("--pid",type=int,help="Foreground game, numeric telemetry only")
    ap.add_argument("--game-warmup",type=int,choices=range(3,21),metavar="SECONDS")
    ap.add_argument("--gpu-clock",action="store_true",help="Request one administrator prompt for 150 s of game and player GPU packets")
    ap.add_argument("--dxgi-clock",action="store_true",help="Request one admin prompt for bounded PID-only Present timing")
    ap.add_argument("--trace-source",action="store_true",help="Compare synthetic PresentMon against the producer clock")
    ap.add_argument("--production",action="store_true",help="Use the regular native player instead of the lab binary")
    ap.add_argument("--graphics",type=int,choices=(1,4,16))
    ap.add_argument("--rate",type=int,choices=range(1,241),metavar="HZ")
    group=ap.add_mutually_exclusive_group()
    group.add_argument("--compare",action="store_true")
    group.add_argument("--matched",action="store_true")
    group.add_argument("--shared-compare",action="store_true",help="Resident Sync vs direct shared input and specialized draw in both orders")
    group.add_argument("--guide-compare",action="store_true",help="ABBA generated comparison of uploaded vs GPU-resident guide")
    route=ap.add_mutually_exclusive_group()
    route.add_argument("--direct",action="store_true")
    route.add_argument("--compute",action="store_true")
    route.add_argument("--player",action="store_true",help="Use normal renderer eligibility and switching")
    ap.add_argument("--sync-ahead",action="store_true",help="Queue a resident draw before inference and release it on the edit fence")
    ap.add_argument("--sync-linear",action="store_true",help="Use typed FP16 edit reads in a resident lab trial")
    ap.add_argument("--sync-clock",action="store_true",help="Collect calibrated DX12 draw timestamps")
    ap.add_argument("--submit-order",help="Comma-separated matched player trials: "+",".join(SCHEDULES))
    ap.add_argument("--verify",action="store_true")
    ap.add_argument("--recovery",choices=("resize","npu","slot"))
    ap.add_argument("--upload",action="store_true")
    ap.add_argument("--immediate",action="store_true")
    ap.add_argument("--buffers",type=int,choices=(2,3),default=2)
    args=ap.parse_args()
    if args.build_surface:
        return build_surface_player()
    if args.surface_order:
        args.surface_order=args.surface_order.split(",")
        if (any(v not in ("flip","draw","compute","linear","pump","pump-linear","pump-split","flip-fast","pump-fast","flip-join") for v in args.surface_order)
                or args.pid or args.production or args.player or args.compare or args.recovery or args.audit_ladder
                or args.guide_compare or args.shared_compare or args.sync_cycle or args.sync_shared or args.sync_ahead
                or args.sync_linear or args.immediate or args.submit_order or args.fallback or args.seconds>90):
            ap.error("Use --surface-order with a standalone generated source")
        args.matched=args.resident=args.compute=args.sync_draw=True
        args.buffers=3
    args.submit="normal"
    if args.submit_order is not None:
        args.submit_order=args.submit_order.split(",")
        if any(v not in SCHEDULES for v in args.submit_order):
            ap.error("Unknown presentation schedule")
    if args.cadence_compare and args.overlap_compare:
        ap.error("Choose either --cadence-compare or --overlap-compare")
    if args.cadence_compare:
        args.matched=args.player=args.production=True
    if args.overlap_compare:
        args.matched=args.player=args.production=True
    if (args.sync_clock or args.submit_order) and (not args.player or not args.matched or args.recovery):
        ap.error("Presentation experiments require --player --matched timing runs")
    if args.game_warmup is None:
        args.game_warmup=3 if args.dxgi_clock else 10
    if args.trace_source and (args.pid or args.verify or args.audit_ladder or args.recovery):
        ap.error("Producer-clock cross-checks require generated timing runs")
    if args.shared_compare:
        if (args.audit_ladder or args.verify or args.production or args.player or args.direct or
                args.recovery or args.sync_draw or args.sync_shared or args.fallback):
            ap.error("Shared comparison needs the two fixed resident lab routes")
        args.compute=args.resident=args.matched=True
        args.buffers=3
    if args.resident_first and not args.guide_compare:
        ap.error("--resident-first requires --guide-compare")
    if args.guide_compare:
        if args.audit_ladder or args.verify or args.pid or args.production or args.player or args.direct or args.recovery:
            ap.error("Guide comparison requires generated matched compute timing")
        args.compute=args.upload=args.matched=True
        args.buffers=3
    if args.audit_ladder:
        if args.pid or args.production or args.compare or args.player or args.direct or args.graphics or args.recovery:
            ap.error("Ladder replay requires the isolated lab fixture")
        args.compute=args.verify=args.resident=args.matched=True
        args.buffers=3
        args.seconds=20
    if args.fallback and (args.matched or args.compare or args.player or args.pid or args.graphics):
        ap.error("Fallback checks need an isolated generated CPU Sync run")
    if (args.sync_draw or args.sync_shared) and (not args.resident or not args.matched or args.player or args.guide_compare):
        ap.error("Sync shader and UMA trials require a standalone resident run")
    if args.sync_ahead and (not args.matched or not (args.resident or args.player)
                            or args.submit_order or args.audit_ladder or args.guide_compare or args.shared_compare):
        ap.error("Use --sync-ahead in a single resident or matched player run")
    if args.sync_linear and not (args.matched and args.resident and not args.player and not args.audit_ladder):
        ap.error("Use --sync-linear with an explicit resident lab run")
    if args.sync_cycle and not (args.verify and args.sync_shared and args.sync_draw):
        ap.error("Input cycling needs --verify --sync-shared --sync-draw")
    if args.resident:
        if not args.compute:
            ap.error("Resident guide requires --compute")
        args.upload=True
    if args.production and (args.compare or args.matched) and not args.player:
        ap.error("Use --player for matched Sync on the production binary")
    if args.player:
        if args.immediate or args.verify:
            ap.error("Use lab routing for pixel checks or presentation overrides")
        args.compute=args.upload=True
        args.buffers=3
    if args.recovery and (not args.matched or args.seconds<15 or args.verify or args.graphics):
        ap.error("Use --matched and at least 15 seconds for standalone recovery")
    if args.pid is not None and (args.pid<=0 or args.recovery or args.verify or args.graphics or args.rate):
        ap.error("Game comparison accepts timing only")
    if args.gpu_clock and (not args.pid or not args.production or not args.sync_clock or args.compare or
                           args.dxgi_clock or (args.seconds+5)*len(args.submit_order or ["normal"])>130):
        ap.error("GPU clock requires bounded --pid --production --player --matched --sync-clock trials")
    if args.dxgi_clock and (not args.pid or not args.player or not args.compare or args.seconds>26):
        ap.error("DXGI clock needs --pid --compare --player and at most 26 seconds per arm")
    if args.pid and args.seconds<args.game_warmup+8:
        ap.error("Game measurements need at least eight seconds beyond warmup")
    if args.recovery:
        import ctypes
        ctypes.windll.user32.SetProcessDpiAwarenessContext(ctypes.c_void_p(-4))
    args.window=0
    args.source_lifetime=args.seconds+40
    args.groups=bool(args.rate)
    if args.rate and not args.graphics:
        ap.error("--rate requires --graphics")
    args.rate=args.rate or 0
    if args.graphics:
        duel.graphics_producer()
    if (args.direct or args.compute or args.upload or args.immediate or args.buffers!=2) and not (args.compare or args.matched):
        ap.error("Select --matched or --compare for routing")
    if args.verify and not args.matched:
        ap.error("Pixel checks require --matched and run separately from timing")
    out=duel.ROOT/"results"/"sync-duel"/str(time.time_ns())
    out.mkdir(parents=True)
    print(out.relative_to(duel.ROOT),flush=True)
    (out/"plan.json").write_text(json.dumps(vars(args)))
    if args.production:
        from scripts.run_universal_overlay import build_overlay
        args.executable=build_overlay()
    else:
        args.executable=duel.ROOT/"results"/"sync-surface"/"surface.exe" if args.surface_order else duel.PLAYER
    target=None if args.pid else duel.fixture()
    if not args.verify:
        duel.build_client(present_mode=True)
    env=duel.fc.sdk_htp_environment(duel.fc.resolve_runtime_sdk()[0])
    results={}
    if args.dxgi_clock:
        return clock_trial(args,env,out)
    clock=nullcontext()
    if args.gpu_clock:
        from scripts.collect_scheduler import live_gpu
        clock=live_gpu(out/"gpu.csv",args.pid)
    with clock,duel.fc.device(),(nullcontext() if args.verify else duel.power_samples(out,True)) as power:
        if args.audit_ladder:
            for family in ("b","a"):
                for preset in PRESETS:
                    args.family,args.preset=family,preset
                    name=family+preset
                    r=run(args,target,env,power,out/(name+".json"),"matched")
                    results[name]=r
                    (out/"summary.json").write_text(json.dumps(results,indent=2))
                    print(name,max(c["end_to_end"]["rms"] for c in r["checks"]),flush=True)
            return
        modes=["cpu","matched","matched","cpu"] if args.compare else ["matched" if args.matched else "cpu"]
        if args.cadence_compare:
            modes=["matched"]*4
        if args.overlap_compare:
            modes=["matched"]*4
        if args.guide_compare or args.shared_compare:
            modes=["matched"]*4
        if args.submit_order:
            modes=["matched"]*len(args.submit_order)
        if args.surface_order:
            modes=["matched"]*len(args.surface_order)
        for i,mode in enumerate(modes):
            name=f"{i}-{mode}"
            if args.surface_order:
                args.surface=args.surface_order[i]
                args.sync_linear=args.surface.endswith("linear")
                name=f"{i}-{args.surface}"
            if args.submit_order:
                args.submit=args.submit_order[i]
                name=f"{i}-{args.submit}"
            if args.shared_compare:
                args.sync_draw=args.sync_shared=i in (1,2)
                name=f"{i}-"+("shared" if args.sync_shared else "resident")
            if args.guide_compare:
                args.resident=(i in (1,2)) != args.resident_first
                name=f"{i}-"+("resident" if args.resident else "uploaded")
            if args.cadence_compare:
                args.cadence=(i in (1,2)) != args.cadence_first
                name=f"{i}-"+("cadence" if args.cadence else "stock")
            if args.overlap_compare:
                args.overlap=(i in (1,2)) != args.overlap_first
                name=f"{i}-"+("overlap" if args.overlap else "stock")
            r=run(args,target,env,power,out/(name+".json"),mode)
            results[name]=r
            (out/"summary.json").write_text(json.dumps(results,indent=2))
            if args.recovery:
                print(name,r["recovery"],flush=True)
                continue
            if args.verify:
                print(name,r["checks"][-1],flush=True)
                continue
            print(name,r["fresh_hz"],r["source_hz"],r["watts"]["SOC"],r["coverage"],r["display"],flush=True)


if __name__=="__main__":
    main()
