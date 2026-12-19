"""Paired Windows ARM64 player pacing against a local, emulated x64 DX11 test card."""
import argparse
import ctypes as ct
from pathlib import Path
import math
import statistics
import subprocess
import time

from scripts import fidelity_control as c, run_universal_overlay as overlay
from scripts.fidelity_control import q
from scripts.presentation_modes import LOAD_MODES, MODES, PROBED, SLOT_PROBES, readback_args, trial_order, verify
from scripts.pacing_report import load_coverage
from scripts.gpu_clock import clock_samples
from scripts.pace_game import build_pulse, power_samples, save_energy

HOME = c.ROOT/"results"/"pace-dx11"
HYBRID = {"cpu":[], "hybrid":["--hybrid"], "global":["--hybrid","--no-regional-motion"],
          "mailbox":["--hybrid","--present-mailbox"],
          "early":["--hybrid-early"],
          "scanout":["--scanout"],
          "opaque":["--opaque-dxgi"],
          "opaque-fallback":["--opaque-dxgi","--fast"],
          "verify":["--hybrid-verify"], "fallback":["--hybrid","--fast"]}


def fixture():
    HOME.mkdir(exist_ok=True,parents=True)
    src=c.ROOT/"tests/dx11_capture.cpp"
    compiler=overlay.COMPILER.with_name("x86_64-w64-mingw32-clang++.exe")
    target=HOME/("card-"+q.digest(src)[:16]+".exe")
    if not target.is_file():
        subprocess.run([compiler,"-std=c++17","-O2","-static","-municode","-D_WIN32_WINNT=0x0A00",
                        src,"-o",target,"-ld3d11","-ldxgi","-luser32"],check=True,timeout=120)
    return target


def intervals(stamps):
    gaps=sorted((b-a)*1000 for a,b in zip(stamps,stamps[1:]))
    q.require(len(gaps)>=20 and gaps[0]>0,"Incomplete target timing")
    return dict(target_fps=1000/statistics.mean(gaps),target_p95=gaps[math.ceil(.95*len(gaps))-1],
                target_p99=gaps[math.ceil(.99*len(gaps))-1],target_over25=sum(dt>25 for dt in gaps))


def run(target,exe,dest,env,args,share,settle,adaptive=False,depth=None,queue=0,arm=None):
    desk=ct.WinDLL("user32")
    traces={}
    line=""
    with subprocess.Popen([target,args.scene],stdout=subprocess.PIPE,text=True) as game:
        try:
            line=game.stdout.readline()
            q.require(line.strip().isdigit(),"DX11 fixture failed")
            hwnd=int(line)
            time.sleep(.5)
            # Only the synthetic window is targeted. Never capture to disk.
            cmd=[exe,"--config",c.bundle(args.family),"--hwnd",str(hwnd),"--always-visible",
                 "--no-prefs","--hide-menu","--no-auto-preset","--threads","8","--"+args.schedule,
                 "--local-motion","--capture",args.capture,"--preset",args.preset,
                 "--session-seconds",str(args.seconds),"--session-log",dest,
                 "--adaptive-share-cpu" if adaptive else "--share-cpu" if share else "--no-share-cpu"]
            if settle:
                cmd.append("--settle-repeats")
            if args.compositors:
                cmd+=["--native",*HYBRID[arm]]
            if depth is not None:
                cmd+=["--readback-depth",depth,"--present-queue",str(queue)]
                cmd+=readback_args(arm,args.readback_profile)
            if args.hdr:
                cmd+=["--hdr",args.hdr]
            if args.history:
                cmd+=["--neural-history-"+args.family,"T4","--neural-strength","0.25"]
            with dest.with_suffix(".log").open("wb") as log, clock_samples(
                    dest.with_suffix(".clock.json"), args.gpu_clock):
                with subprocess.Popen(cmd,env=env,cwd=c.ROOT,stdout=log,stderr=subprocess.STDOUT) as player:
                    try:
                        if args.display_events:
                            from scripts.qnn_game_trace import GameTrace
                            for tag,pid in (("source",game.pid),("overlay",player.pid)):
                                traces[tag]=GameTrace(pid,dest.with_suffix("."+tag+".csv"),present_mode=True)
                                traces[tag].start(args.seconds+5)
                        if args.gpu_pulse:
                            # The offscreen competitor is independent of the window.
                            # Frame availability cannot throttle this copy stream.
                            time.sleep(6)
                            q.require(player.poll() is None,"Overlay exited before pressure pulse")
                            command=[args.pulse_exe,str(args.gpu_pulse)]
                            if args.shader_pulse:
                                command.append("shader")
                            out=subprocess.check_output(command,timeout=9,
                                                        creationflags=subprocess.CREATE_NO_WINDOW)
                            first,last,hz,batches=map(int,out.split())
                            q.require(hz>0 and 5*hz<=last-first<=6*hz and batches>0,"Invalid pressure pulse")
                            q.save(dest.with_suffix(".pulse.json"),dict(start=first,end=last,frequency=hz,
                                batches=batches,copies=0 if args.shader_pulse else args.gpu_pulse,
                                dispatches=args.shader_pulse))
                        q.require(player.wait(timeout=args.seconds+50)==0,"Overlay failed, check session log")
                    finally:
                        if player.poll() is None:
                            player.kill()
                        for trace in traces.values():
                            trace.stop()
        finally:
            if game.poll() is None and line.strip().isdigit():
                desk.PostMessageW(ct.c_void_p(int(line)),0x10,0,0)
            try:
                out,_=game.communicate(timeout=10)
            except subprocess.TimeoutExpired:
                game.kill()
                game.wait()
                raise
    q.require(game.returncode==0,"Test card stopped unexpectedly")
    stamps=[float(x) for x in out.splitlines()]
    info=q.read(dest)
    if getattr(args, "power", None):
        save_energy(dest, info, args.power)
    if args.gpu_pulse:
        lo,hi=info["qpc_window"]
        q.require(info["qpc_frequency"]==hz and lo<first<last<hi,"Pulse outside measured interval")
    o=info["overall"]
    if depth is not None:
        ring=info["live_stages_ms"]["ring"]
        verify(info,depth,queue,arm,args.readback_profile)
    routes=("DXGI",) if args.capture=="dxgi" else ("Window WGC","Monitor WGC crop")
    q.require(info["resolution"]==[2880,1800] and info["capture"]["actual"] in routes
              and (args.hdr not in ("off","on") or info["config"]["hdr_active"]==(args.hdr=="on"))
              and info["config"]["sync_mode"]==(args.schedule=="sync") and info["share_cpu"]==share and info["settle_repeats"]==settle
              and info["counters"]["npu_calls"]>4 and o["overlay_gap_samples"]>20,
              "Incomplete run or invalid capture route")
    row={k:o[k] for k in ("overlay_presents_ok","overlay_gap_p95_ms","overlay_gap_p99_ms",
                          "overlay_gaps_over_25ms","overlay_gaps_over_50ms","compose_ms_p95",
                          "source_to_present_p95_ms","fresh_corrections_per_s","suppressed_edits")}
    row["cpu_cores"]=info["process_cpu"]["pct_of_wall"]/100
    if traces:
        from scripts.display_lab import trace_summary
        # Restrict both histories to the same steady interval. The PM service
        # can lose the last batch on process exit. Never extrapolate the tail.
        lo,hi=info["qpc_window"]
        hz=info["qpc_frequency"]
        window=dict(qpc_window=[lo+hz,hi-3*hz],qpc_frequency=hz)
        result={tag:trace_summary(t,window) for tag,t in traces.items()}
        q.save(dest.with_suffix(".display.json"),dict(**window,**result))
        for tag,series in result.items():
            shown=series.get("displayed")
            row[tag+"_display_fps"]=shown["fps"] if shown else None
            row[tag+"_display_p99"]=shown["intervals"]["p99"] if shown else None
    if args.compositors:
        h=info["hybrid"]
        q.require(info["hybrid_requested"]==(arm!="cpu") and not info["live_stages_ms"]["admission"]["timeouts"],
                  "Wrong compositor configuration or presentation timeout")
        if arm in ("cpu","fallback","opaque-fallback"):
            q.require(h["frames"]==0 and (arm=="cpu" or h["cpu_frames"]>0),"Missing CPU control")
            if arm=="opaque-fallback":
                q.require(info["opaque_dxgi"] and info["opaque_frames"]==0, "Opaque output escaped fallback")
        else:
            q.require(h["frames"]>=20 and h["frames"]>h["unedited"] and h["cpu_frames"]==0
                      and h["offers"]>=5 and info["regional_motion"]==(arm!="global"),
                      "Hybrid route not active: "+h["reason"])
            q.require(bool(h["checked_pairs"])==(arm=="verify"),"Incorrect parity diagnostics")
            if arm=="scanout":
                from scripts.composition_lab import analyze
                route=analyze(info)
                q.require(route["presents"]==o["overlay_presents_ok"],"Missing composition submissions")
                row.update({k:route[k] for k in ("independent","scanout","composed","unobserved","skipped")})
            if arm=="opaque":
                q.require(info["opaque_dxgi"] and info["live_stages_ms"]["admission"]["attached"]
                          and info["opaque_frames"]==o["overlay_presents_ok"] and not info["opaque_fallbacks"],
                          "Opaque DXGI control did not attach")
            if arm=="early":
                q.require(h["early_offers"]>0, "No early proxy offers")
            if arm=="verify":
                q.require(h["samples"]==h["checked_pairs"]*442368 and not h["different"],
                          "Proxy comparison failed. See live session JSON for maximum error.")
            q.require(info.get("present_sync_interval")==int(arm!="mailbox"),"Unexpected swap interval")
        row.update({key:h[key] for key in ("frames","mapped","skipped","offers","unedited","duplicate",
                   "regional_recoveries","regional_rejects","masked_cells","checked_pairs","different",
                   "samples","max_abs_error","cpu_frames")})
    if depth is not None:
        stages=info["live_stages_ms"]
        if "capture_load" in stages or arm in LOAD_MODES:
            row.update(load_coverage(stages,arm in LOAD_MODES))
            row.update({key:ring[key] for key in ("load_samples","load_moderate","load_heavy",
                                                  "load_entries","load_exits","gate_waits")})
        if info.get("readback_trace"):
            from scripts.readback_trace import samples, summarize
            for kind, timing in summarize(samples(info)).items():
                for part in ("first_completion","after_acquire","touch","full","map"):
                    row[f"{kind}_{part}_p95"]=timing[part]["p95"]
        row.update(readback_p95=stages["readback"]["p95"],present_p95=stages["present"]["p95"],
                   request_to_map_p95=stages.get("request_to_map",{}).get("p95"),
                   pre_wait_p95=stages.get("pre_wait",{}).get("p95"),
                   request_age_p95=stages.get("request_age",{}).get("p95"),
                   gpu_p95=stages.get("gpu_copy",{}).get("p95"),gpu_samples=stages.get("gpu_copy",{}).get("n",0),
                   refreshes=ring["refreshes"],whole=ring["whole_copies"],
                   late_redraws=ring.get("late_redraws",0),overlay_max_ms=o["overlay_gap_max_ms"],
                   overlay_over80=o["overlay_gaps_over_80ms"],
                   refresh_backoffs=ring.get("refresh_backoffs",0),
                   spare_releases=ring.get("spare_releases",0),
                   proxy_reuses=ring.get("proxy_reuses",0),proxy_checks=ring.get("proxy_checks",0),
                   refresh_compose_ms=stages.get("refresh_compose",{}).get("total",0),
                   refresh_upload_ms=stages.get("refresh_upload",{}).get("total",0),
                   admission_p95=stages.get("admission_wait",{}).get("p95",0),
                   age_p95=o["correction_age_p95_ms"],limited=ring["limited"],backoffs=ring["backoffs"])
    row["reduced_helper_decisions"]=info.get("reduced_helper_decisions",0)
    # Fixed late window on the target's own present-return clock. Exclude launch.
    if args.compositors:
        lo, hi = info["qpc_window"]
        hz = info["qpc_frequency"]
        # Exclude launch and any post-exit PresentMon drain time.
        selected = [t for t in stamps if lo+hz <= t*hz < hi]
        q.require(len(selected)>20 and selected[-1]-selected[0] >= .8*(args.seconds-1),
                  "Incomplete paired target interval")
        row.update(intervals(selected))
    else:
        row.update(intervals([t for t in stamps if t>stamps[-1]-args.seconds+1]))
    if arm in SLOT_PROBES:
        # Preserve the test card's QPC Present returns for correlation with
        # slot intervals. Write only after both processes have stopped.
        q.save(dest.with_suffix(".target.json"), dict(present_qpc_s=stamps))
    return row


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--player",type=Path,default=overlay.EXE_PATH)
    parser.add_argument("--measure-energy",action="store_true",help="Record power and gross energy per correction")
    parser.add_argument("--gpu-clock", action="store_true", help="Log WDDM engine frequency by QPC")
    parser.add_argument("--gpu-pulse",type=int,default=0,help="Five seconds of independent GPU pressure")
    parser.add_argument("--shader-pulse",type=int,default=0,choices=range(1,17),
                        help="Synthetic only, compute dispatches per offscreen batch")
    parser.add_argument("--readback-depth",choices=("0","1","2","auto"),help="Test player only")
    parser.add_argument("--readback-sweep",action="store_true",help="Compare immediate, two-slot and guarded Async")
    parser.add_argument("--readback-profile",action="store_true",help="Collect GPU timestamps and verify reused grids")
    parser.add_argument("--arms",nargs="+",choices=tuple(MODES),help="Compare named presentation policies")
    parser.add_argument("--hdr",choices=("off","auto","on"))
    parser.add_argument("--capture",choices=("auto","dxgi"),default="auto")
    parser.add_argument("--baseline",type=Path,help="Compare two builds with Share CPU active on both")
    parser.add_argument("--adaptive",action="store_true",help="Also test adaptive helper scheduling")
    parser.add_argument("--scene",choices=("repeats","busy","half-refresh","bandwidth","waves"),default="repeats")
    parser.add_argument("--family",choices=("a","b"),default="b")
    parser.add_argument("--compositors",nargs="+",choices=HYBRID,
                        help="Live model, synthetic window. Use --schedule async --preset 2x_320_384")
    parser.add_argument("--display-events",action="store_true",help="Separate PresentMon histories for synthetic compositor comparisons")
    parser.add_argument("--preset",default="1x_384")
    parser.add_argument("--history",action="store_true")
    parser.add_argument("--schedule",choices=("sync","async"),default="async")
    parser.add_argument("--seconds",type=int,choices=range(4,91),default=8)
    parser.add_argument("--rounds",type=int,choices=range(1,9),default=2)
    parser.add_argument("--build-only",action="store_true")
    args=parser.parse_args()
    if args.display_events and (not args.compositors or args.seconds<9):
        parser.error("Use --compositors and at least 9 seconds for displayed intervals")
    if args.compositors and (len(set(args.compositors))!=len(args.compositors) or args.baseline or
            args.arms or args.adaptive or args.readback_depth or args.readback_sweep or
            args.schedule!="async" or args.preset!="2x_320_384" or args.capture=="dxgi"):
        parser.error("Use unique compositor arms with Async WGC 2x_320_384")
    if args.arms and SLOT_PROBES.intersection(args.arms) and not set(args.arms)<=SLOT_PROBES:
        parser.error("Compare slot observers only with other slot observers")
    if args.arms and PROBED.intersection(args.arms) and not set(args.arms)<=PROBED:
        parser.error("Compare completion probes only with other instrumented schedules")
    if args.gpu_clock and not set(args.arms or ()).intersection(PROBED):
        parser.error("Use an instrumented schedule with --gpu-clock")
    if args.shader_pulse:
        if args.gpu_pulse:
            parser.error("Select one pressure source")
        args.gpu_pulse=args.shader_pulse
    if args.gpu_pulse:
        if not args.arms or not 1<=args.gpu_pulse<=768 or args.seconds<14:
            parser.error("GPU pulse needs named schedules, 1-768 copies and at least 14 seconds")
        args.pulse_exe=build_pulse()
    if args.arms and (args.readback_sweep or len(set(args.arms))!=len(args.arms)):
        parser.error("Select distinct arms without --readback-sweep")
    if (args.readback_sweep or args.arms) and (args.baseline or args.readback_depth or args.adaptive or args.schedule!="async"):
        parser.error("Readback sweep requires Async and a single player with no other comparison flags")
    target=fixture()
    if args.build_only:
        return
    env=c.sdk_htp_environment(c.resolve_runtime_sdk()[0])
    root=HOME/str(time.time_ns())
    root.mkdir()
    labels={"standard":(args.player.resolve(),False),"shared":(args.player.resolve(),True)}
    if args.scene=="repeats" and args.schedule=="async":
        labels={"wait":(args.player.resolve(),False),**labels}
    if args.baseline:
        labels={"baseline":(args.baseline.resolve(),True),"shared":(args.player.resolve(),True)}
    if args.adaptive and args.schedule=="async":
        labels["adaptive"]=(args.player.resolve(),True)
    if args.readback_sweep or args.arms:
        labels={name:(args.player.resolve(),True) for name in (args.arms or ("immediate","ring","guarded"))}
    if args.compositors:
        labels={name:(args.player.resolve(),True) for name in args.compositors}
    records={name:[] for name in labels}
    print(root.name,args.scene,args.schedule,args.family,args.preset,flush=True)
    with c.device(), power_samples(root,args.measure_energy) as power:
        args.power=power
        for n in range(args.rounds):
            order=trial_order(list(labels),n) if args.arms or args.compositors else q.order(list(labels),n)
            for name in order:
                exe,share=labels[name]
                depth,queue=MODES.get(name,(None if name=="baseline" else args.readback_depth,0))
                row=run(target,exe,root/f"{n}-{name}.json",env,args,share,name=="wait",name=="adaptive",depth,queue,name)
                records[name].append(row)
                print(name,{k:round(v,2) for k,v in row.items() if v is not None},flush=True)
                q.save(root/"summary.json",dict(samples=records,scene=args.scene,seconds=args.seconds,
                       target=q.digest(target),players={k:q.digest(v[0]) for k,v in labels.items()}))


if __name__=="__main__":
    main()
