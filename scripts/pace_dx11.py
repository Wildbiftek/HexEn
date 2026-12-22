"""Paired Windows ARM64 player pacing against a local, emulated x64 DX11 test card."""
import argparse
from contextlib import nullcontext
import ctypes as ct
import json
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
from scripts.pace_game import build_pulse, power_samples, thermal_samples, save_energy, OPAQUE_TRIALS, verify_submission, hybrid_grid
from scripts.presentation_modes import RENDERER_TRIALS, passthrough_control, verify_renderer

HOME = c.ROOT/"results"/"pace-dx11"
HYBRID = {**RENDERER_TRIALS,
          "cpu":["--presentation","compatible"],"auto-output":[],"auto-dx12":["--presentation","dx12"],
          **{k.replace("quality-", "auto-"):[v] for k,v in OPAQUE_TRIALS.items()},
          "auto-fast":["--fast"], "auto-sdr":["--hdr","off"], "hybrid":["--hybrid"], "global":["--hybrid","--no-regional-motion"],
          "mailbox":["--hybrid","--present-mailbox"],
          "early":["--hybrid-early"],
          "scanout":["--scanout"],
          "opaque":["--opaque-dxgi"],
          **{rate:["--opaque-dxgi","--effect-rate",rate,"--effect-prediction"] for rate in ("half","quarter","adaptive","adaptive-half")},
          **{rate+"-warp":["--opaque-dxgi","--effect-rate",rate,"--no-effect-prediction"]
             for rate in ("half","quarter","adaptive-half")},
          **{"host-"+rate:["--effect-rate",rate,"--effect-prediction"] for rate in ("full","half","quarter","adaptive","adaptive-half")},
          "opaque-fallback":["--opaque-dxgi","--fast"],
          "verify":["--hybrid-verify"], "fallback":["--hybrid","--fast"]}


LEARNED={rate+"-htp":rate for rate in ("half","quarter","adaptive","adaptive-half")}
LEARNED["adaptive-half-warp-htp"]="adaptive-half-warp"
LEARNED["host-adaptive-half-htp"]="host-adaptive-half"
HYBRID.update({k:HYBRID[v] for k,v in LEARNED.items()})


def fixture():
    HOME.mkdir(exist_ok=True,parents=True)
    src=c.ROOT/"tests/dx11_capture.cpp"
    compiler=overlay.COMPILER.with_name("x86_64-w64-mingw32-clang++.exe")
    target=HOME/("card-"+q.digest(src)[:16]+"-"+q.digest(c.ROOT/"native/hexen_cooperative.hpp")[:16]+".exe")
    if not target.is_file():
        subprocess.run([compiler,"-std=c++17","-O2","-static","-municode","-D_WIN32_WINNT=0x0A00",
                        src,"-o",target,"-ld3d11","-ldxgi","-luser32"],check=True,timeout=120)
    return target


def graphics_producer():
    source=c.ROOT/"tests/preempt_producer.cpp"
    HOME.mkdir(exist_ok=True,parents=True)
    target=HOME/("pulse-"+q.digest(source)[:16]+"-"+q.digest(c.ROOT/"native/hexen_cooperative.hpp")[:16]+".exe")
    if not target.is_file():
        subprocess.run([overlay.COMPILER,"-std=c++17","-O2","-ffp-contract=off","-static",
                        "-D_WIN32_WINNT=0x0A00","-Inative","-Inative/third_party",source,
                        "-o",target,"-ld3d12","-ldxgi","-ld3dcompiler"],cwd=c.ROOT,check=True,timeout=120)
    return target


def graphics_window(raw,chunks,cooperative=False):
    header,payload=raw.split(b"\n",1)
    ready,pid,start,hz=header.split()
    r=json.loads(payload)
    q.require(ready==b"READY" and int(pid)>0 and int(start)==r["start_qpc"] and int(hz)==r["hz"],
              "Mismatched graphics producer clock")
    q.require(r["api"]=="dx12" and r["mode"]=="dx12-gfx" and r["chunks"]==chunks and r["units_per_batch"]==32
              and r["depth"]==2 and r["target_duty_pct"]==100 and r["checksum"]!=0,
              "Unexpected DX12 graphics producer")
    q.require(r.get("cooperative",False)==cooperative
              and r.get("lists_per_batch",chunks)==(32 if cooperative else chunks),
              "Unexpected graphics command list layout")
    return r["start_qpc"],r["end_qpc"],r["hz"],r["batches"],r["checksum"]


def intervals(stamps):
    gaps=sorted((b-a)*1000 for a,b in zip(stamps,stamps[1:]))
    q.require(len(gaps)>=20 and gaps[0]>0,"Incomplete target timing")
    return dict(target_fps=1000/statistics.mean(gaps),target_p95=gaps[math.ceil(.95*len(gaps))-1],
                target_p99=gaps[math.ceil(.99*len(gaps))-1],target_over25=sum(dt>25 for dt in gaps))


def run(target,exe,dest,env,args,share,settle,adaptive=False,depth=None,queue=0,arm=None):
    learned=arm in LEARNED
    if learned:
        arm=LEARNED[arm]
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
            if learned:
                cmd.extend(["--htp-motion",args.htp_motion.resolve()])
            if arm=="sync-gen":
                cmd.append("--sync-frame-gen")
            if settle:
                cmd.append("--settle-repeats")
            if args.compositors:
                if not arm.startswith("auto-"):
                    cmd.append("--native")
                cmd+=HYBRID[arm]
                if getattr(args, "thermal_fresh", False):
                    cmd.append("--thermal-fresh")
                if getattr(args, "thermal_legacy", False):
                    cmd.append("--thermal-legacy")
                if getattr(args, "refresh_lock", False):
                    cmd.append("--refresh-lock")
                if getattr(args, "presentation_probe", False):
                    cmd.append("--presentation-probe")
                if getattr(args,"dx12_queue_trace",False):
                    cmd.append("--dx12-dispatch-probe" if args.dx12_dispatch_probe else "--dx12-queue-trace")
                if getattr(args,"panel","hidden")!="hidden":
                    cmd.append("--show-menu")
                    if args.panel=="summary":
                        cmd.append("--mini-panel")
            elif arm not in ("baseline","sync-gen","sync-real"):
                cmd+=["--presentation","compatible"]
            if depth is not None:
                cmd+=["--readback-depth",depth,"--present-queue",str(queue)]
                cmd+=readback_args(arm,args.readback_profile)
            if args.hdr and arm!="auto-sdr":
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
                            if args.graphics_pulse:
                                command=[args.pulse_exe,"--mode","dx12-gfx","--depth","2",
                                         "--chunks",str(args.graphics_pulse),"--seconds","5"]
                                if args.cooperative_lists:
                                    command.append("--cooperative")
                            elif args.shader_pulse:
                                command.append(getattr(args,"shader_group","shader"))
                            elif args.pulse_flush16:
                                command.append("flush16")
                            with subprocess.Popen(command, stdout=subprocess.PIPE,
                                                  creationflags=subprocess.CREATE_NO_WINDOW) as pulse:
                                try:
                                    out,_=pulse.communicate(timeout=9)
                                except subprocess.TimeoutExpired:
                                    pulse.kill()
                                    raise
                                q.require(pulse.returncode==0, "Pressure pulse failed")
                                if args.scheduler_gpu:
                                    q.save(dest.with_suffix(".roles.json"),
                                           dict(source=game.pid,overlay=player.pid,pulse=pulse.pid))
                            checksum=None
                            if args.graphics_pulse:
                                first,last,hz,batches,checksum=graphics_window(out,args.graphics_pulse,args.cooperative_lists)
                                extra=[]
                            else:
                                first,last,hz,batches,*extra=map(int,out.split())
                            vulkan=None
                            if getattr(args,"vulkan_include",None):
                                from scripts.vulkan_producer import identity
                                vulkan=identity(args.shader_group,extra)
                            elif extra:
                                raise ValueError("Unexpected pulse result")
                            q.require(hz>0 and 5*hz<=last-first<=6*hz and batches>0,"Invalid pressure pulse")
                            q.save(dest.with_suffix(".pulse.json"),dict(start=first,end=last,frequency=hz,
                                shader_group=getattr(args,"shader_group",None),vulkan=vulkan,batches=batches,
                                graphics_checksum=checksum,cooperative_lists=args.cooperative_lists,
                                graphics_chunks=args.graphics_pulse,draws=32 if args.graphics_pulse else 0,
                                copies=0 if args.shader_pulse or args.graphics_pulse else args.gpu_pulse,
                                dispatches=args.shader_pulse,flush16=args.pulse_flush16))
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
              and (info["counters"]["npu_calls"]==0 if passthrough_control(arm) else info["counters"]["npu_calls"]>4)
              and o["overlay_gap_samples"]>20,
              "Incomplete run or invalid capture route")
    row={k:o[k] for k in ("overlay_presents_ok","overlay_gap_p95_ms","overlay_gap_p99_ms",
                          "overlay_gaps_over_25ms","overlay_gaps_over_50ms","compose_ms_p95",
                          "source_to_present_p95_ms","fresh_corrections_per_s","suppressed_edits")}
    # WGC may supply usable timestamps for only a few frames during startup.
    # Keep the denominator with the source-age percentile in summaries.
    row.update({k:o.get(k) for k in ("source_age_samples","source_age_coverage","correction_age_p95_ms")})
    row["cpu_cores"]=info["process_cpu"]["pct_of_wall"]/100
    if learned:
        from scripts.bench_motion_htp import verify as check_htp
        check_htp(info["htp_motion"])
        row.update({"motion_"+k:info["htp_motion"][k] for k in
                    ("requests","deferred","executed","delivered","expired","busy","accepted_tiles","wait_ms","qnn_ms")})
    if args.sync_midpoints:
        status=info["sync_frame_gen"]
        q.require(status["requested"]==(arm=="sync-gen") and not status["failed"]
                  and (status["submitted"]>5 if arm=="sync-gen" else not status["submitted"]),
                  "Sync interpolation inactive or failed")
        row.update(midpoints=status["submitted"],midpoint_checks=status["checks"],
                   midpoint_ms=status["processing_ms"]/max(1,status["checks"]))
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
        q.require(info["config"]["preset"]==args.preset,"Unexpected renderer grid")
        h=info["hybrid"]
        gate=info["live_stages_ms"]["admission"]
        q.require(info["hybrid_requested"]==(arm!="cpu") and (arm in RENDERER_TRIALS or not gate["timeouts"]),
                  "Wrong compositor configuration or presentation timeout")
        if arm.startswith("auto-") or arm.startswith("host-"):
            trial=arm.replace("auto-","quality-")
            if trial in OPAQUE_TRIALS or arm in ("auto-output","auto-dx12"):
                verify_submission(info,"quality" if arm in ("auto-output","auto-dx12") else trial)
            gpu=(arm in ("auto-output","auto-dx12","auto-sdr") or trial in OPAQUE_TRIALS) and hybrid_grid(args.preset)
            q.require(info["config"]["preset"]==args.preset and
                      (arm!="auto-sdr" or not info["config"]["hdr_active"]),"Wrong benchmark preset or HDR mode")
            q.require(info["presentation"]==("DX12" if arm=="auto-dx12" else "Auto") and bool(h["frames"])==gpu and
                      info["opaque_frames"]==o["overlay_presents_ok"]
                      and not info["opaque_fallbacks"],"Unexpected automatic presenter")
            if gpu:
                q.require(h["frames"]>h["unedited"] and h["gpu_refinements"]>0 and not h["cpu_frames"],
                          "Automatic GPU reconstruction inactive")
            if arm in ("auto-output","auto-dx12","auto-sdr") and gpu:
                q.require(info["release_overlap"] and not info["dx12_failed"] and
                          info["overlap_frames"]==h["frames"]==h["dx12_frames"]==h["direct_inputs"]
                          and not h["dx12_input_bytes"] and not h["local_copies"] and
                          h["balance"]["forecasts"]>0 and h["slot_checks"]>0,
                          "Default Overlap did not run on direct input")
            if not gpu:
                q.require(not info.get("overlap_frames",0),"Overlap escaped its eligibility checks")
            row["opaque_frames"]=info["opaque_frames"]
        if arm in RENDERER_TRIALS:
            verify_renderer(info,arm)
            row.update(direct_inputs=h.get("direct_inputs",0),timeouts=gate["timeouts"],
                       admission_failure=bool(gate["fallback"] or gate["timeouts"]))
            row.update({k:h[k] for k in ("dx12_input_bytes","dx12_busy","dx12_frames","frames","unedited","early_wakes","early_offers")})
            row["npu_calls"]=info["counters"]["npu_calls"]
        elif arm.startswith("auto-"):
            row["npu_calls"]=info["counters"]["npu_calls"]
        elif arm.startswith("host-"):
            q.require(not h["frames"] and info["effect_rate"]==arm[5:] and
                      (arm=="host-full" or info["host_effect"]["steps"]>0),"Host cadence inactive")
            row.update(info["host_effect"])
            row["npu_calls"]=info["counters"]["npu_calls"]
        elif arm in ("cpu","fallback","opaque-fallback"):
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
            if arm in ("opaque","half","quarter","adaptive","adaptive-half","half-warp","quarter-warp","adaptive-half-warp"):
                if arm!="opaque":
                    q.require(info["effect_rate"]==arm.removesuffix("-warp") and
                              info["effect_prediction"]==(not arm.endswith("-warp")),
                              "Wrong effect cadence")
                    q.require(not arm.endswith("-warp") or h["predicted"]==0,"Prediction leaked into warp")
                row.update({k:h.get(k,0) for k in ("predicted","deferred","reused","settled","gpu_refinements")})
                row["npu_calls"]=info["counters"]["npu_calls"]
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


def producer_study(root,args,target,env):
    """Pair identical images, work per source frame, and player across producer policies."""
    from scripts.renderer_report import capture_metrics, PRODUCERS, SHADER_GROUPS
    from scripts.soc_scope import platform_key
    arm,=args.compositors
    exe=args.player.resolve()
    pressure=bool(args.shader_pulse or args.graphics_sweep)
    scenes=list(SHADER_GROUPS if args.shader_pulse else PRODUCERS)
    result=dict(platform=platform_key(),arm=arm,player=q.digest(exe),fixture=q.digest(target),seconds=args.seconds,
                rounds=args.rounds,traced=args.dx12_queue_trace,samples=[])
    if args.vulkan_include:
        from scripts.vulkan_producer import GROUPS
        scenes=[s for s in GROUPS if not args.vulkan_lane or s.startswith("vk-"+args.vulkan_lane+"-")]
        result["vulkan"]=args.vulkan_lane or "both"
    if args.graphics_sweep:
        from scripts.renderer_report import GRAPHICS_GROUPS
        result["graphics_sweep"]=True
        result["cooperative_lists"]=args.cooperative_lists
        scenes=list(GRAPHICS_GROUPS)
    prior=None
    if args.confirm_offscreen:
        from scripts.soc_scope import lane_report, confirmation
        prior=lane_report(args.confirm_offscreen)
        args.producer_duel=confirmation(prior,args.vulkan_lane or "dx11",result["platform"],q.digest(args.pulse_exe))
        result["queue_trial"]=prior["key"]
    if args.producer_duel:
        if args.producer_duel not in scenes[1:]:
            raise ValueError("Select a non-control candidate from this producer workload")
        result["duel"]=args.producer_duel
        scenes=[scenes[0],args.producer_duel]
    if pressure:
        result["pulse_exe"]=q.digest(args.pulse_exe)
    scope=None
    for i in range(args.rounds):
        for scene in trial_order(scenes,i):
            if (q.digest(exe)!=result["player"] or q.digest(target)!=result["fixture"]
                    or (pressure and q.digest(args.pulse_exe)!=result["pulse_exe"])):
                raise ValueError("Binary changed during producer study")
            if pressure:
                if args.graphics_sweep:
                    args.graphics_pulse=GRAPHICS_GROUPS[scene]
                args.scene="half-refresh"
                args.shader_group=scene
            else:
                args.scene=scene
            path=root/f"{i}-{scene}.json"
            row=run(target,exe,path,env,args,True,False,arm=arm)
            info=q.read(path)
            if not row["overlay_display_fps"]:
                raise ValueError("Incomplete display history. Keep the desktop unlocked throughout the study.")
            current=[info[k] for k in ("hardware","resolution","config","pipeline_key")]
            if platform_key()!=result["platform"] or info["capture"]["retries"] or (scope is not None and current!=scope):
                raise ValueError("Producer study changed renderer configuration")
            scope=current
            burst=q.read(path.with_suffix(".pulse.json")) if pressure else None
            if prior and args.vulkan_lane:
                evidence=burst["vulkan"]
                scope_key=prior["scope"]
                if ([evidence[k] for k in ("device","driver","checksum")]!=scope_key["vulkan"]
                        or [evidence["family"],evidence["flags"]]!=scope_key["families"][args.vulkan_lane]):
                    raise ValueError("Queue trial adapter, driver, family or shader output changed")
            timing=capture_metrics(info,path.with_suffix(".overlay.csv"),pulse=burst)
            energy=path.with_suffix(".energy.json")
            rails=q.read(energy)["rails"] if energy.exists() else {}
            entry=dict(scene=scene,trial=i,metrics=row,timing=timing,
                       soc_w=rails.get("SOC",{}).get("mean_w"))
            result["samples"].append(entry)
            q.save(root/"producer.json",result)
            print(i,scene,timing["ready_to_display"],"source FPS",round(row["target_fps"],2),
                  "session display FPS",round(row["overlay_display_fps"],2),flush=True)
    from scripts.soc_scope import cache
    try:
        decision=cache(root)
    except ValueError as exc:
        print("Unranked producer study:",exc)
    else:
        print("SoC lab selection",decision["winner"] or "retain control",decision["key"])


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--vulkan-include",type=Path,help="Use native Vulkan-Headers include/ for the shader producer")
    parser.add_argument("--vulkan-lane",choices=("main","async"),help="Restrict the Vulkan queue comparison")
    parser.add_argument("--confirm-offscreen",type=Path,metavar="RUN",help="Display-test the compatible queue study winner")
    parser.add_argument("--producer-duel",metavar="NAME",help="Compare just the control and a named producer policy")
    parser.add_argument("--producer-study",action="store_true",
                        help="Hold Overlap fixed and vary only producer submission depth in mirrored order")
    parser.add_argument("--player",type=Path,default=overlay.EXE_PATH)
    parser.add_argument("--dx12-queue-trace",action="store_true",help="Collect calibrated DX12 and capture timings")
    parser.add_argument("--dx12-dispatch-probe",action="store_true",help="Add a source-independent marker to queue tracing")
    parser.add_argument("--scheduler-gpu", action="store_true",
                        help="Request UAC once for a GPU-only packet trace of the synthetic processes")
    parser.add_argument("--thermal-samples",action="store_true",
                        help="Sample Windows thermal zones and processor performance limits once per second")
    parser.add_argument("--measure-energy",action="store_true",help="Record power and gross energy per correction")
    parser.add_argument("--gpu-clock", action="store_true", help="Log WDDM engine frequency by QPC")
    parser.add_argument("--gpu-pulse",type=int,default=0,help="Five seconds of independent GPU pressure")
    parser.add_argument("--cooperative-lists",action="store_true",
                        help="Use 32 fixed direct lists per batch and vary only submission boundaries")
    parser.add_argument("--graphics-sweep",action="store_true",help="Mirror the r19 1/4/16-chunk graphics producers on the displayed Overlap path")
    parser.add_argument("--graphics-pulse",type=int,choices=(1,4,16),default=0,
                        help="Five seconds of the r19 DX12 graphics load, 32 draws split into N chunks")
    parser.add_argument("--pulse-flush16",action="store_true",
                        help="Synthetic control only. Flush each 16 copies within the pressure batch")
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
    parser.add_argument("--scene",choices=("repeats","busy","half-refresh","bandwidth","bandwidth-30","bandwidth-wait",
                                         "bandwidth-flush","bandwidth-slices","bandwidth-fine","waves"),default="repeats")
    parser.add_argument("--family",choices=("a","b"),default="b")
    parser.add_argument("--compositors",nargs="+",choices=HYBRID,
                        help="Live model, synthetic window. Use Async and an ordinary preset. Legacy controls need 2x_320_384")
    parser.add_argument("--panel",choices=("hidden","summary","graph"),default="hidden",
                        help="Compare panel cost under an identical compositor workload")
    governor=parser.add_mutually_exclusive_group()
    governor.add_argument("--thermal-legacy", action="store_true",help="r20 presentation-weighted governor control")
    parser.add_argument("--refresh-lock", action="store_true",help="Align producer to predicted edit selection")
    governor.add_argument("--thermal-fresh", action="store_true",
                        help="Trial governor sampled on new corrections only (timed DX12 clock arms)")
    parser.add_argument("--presentation-probe", action="store_true",
                        help="Cross-check timed Async display events against DXGI presentation IDs")
    parser.add_argument("--display-events",action="store_true",help="Separate PresentMon histories for synthetic compositor comparisons")
    parser.add_argument("--preset",default="1x_384")
    parser.add_argument("--history",action="store_true")
    parser.add_argument("--htp-motion",type=Path,help="Motion bundle for a compositor ending in -htp")
    parser.add_argument("--sync-midpoints",action="store_true",
                        help="Compare finished Sync frames with and without interpolation")
    parser.add_argument("--schedule",choices=("sync","async"),default="async")
    parser.add_argument("--seconds",type=int,choices=range(4,91),default=8)
    parser.add_argument("--rounds",type=int,choices=range(1,9),default=2)
    parser.add_argument("--build-only",action="store_true")
    from scripts.presentation_modes import check_retired_renderers
    parser.add_argument("--include-retired", action="store_true", help="Allow historical renderer controls")
    args=parser.parse_args()
    if (args.thermal_fresh or args.thermal_legacy or args.refresh_lock) and (not args.compositors or args.schedule != "async" or
                               any("--capture-clock" not in HYBRID[a] for a in args.compositors)):
        parser.error("Governor and refresh experiments need Async DX12 clock arms")
    if args.presentation_probe and (not args.display_events or not args.compositors or args.schedule != "async"):
        parser.error("Use --presentation-probe with Async compositors and --display-events")
    check_retired_renderers(parser, args.compositors, args.include_retired)
    if args.confirm_offscreen and (not args.producer_study or args.producer_duel or args.shader_pulse!=4
                                   or not args.measure_energy or (args.vulkan_include and not args.vulkan_lane)):
        parser.error("Use --producer-study --shader-pulse 4 --measure-energy and select a lane for Vulkan")
    if args.producer_duel and not args.producer_study:
        parser.error("Use --producer-duel with --producer-study")
    if args.vulkan_lane and not args.vulkan_include:
        parser.error("Vulkan lane requires --vulkan-include")
    if args.vulkan_include and not (args.producer_study and args.shader_pulse==4):
        parser.error("Vulkan comparison needs --producer-study --shader-pulse 4")
    if args.producer_study:
        if (args.compositors or args.arms or args.baseline or args.adaptive or args.sync_midpoints
                or args.gpu_pulse or args.shader_pulse not in (0,4) or args.scene!="repeats" or args.capture!="auto"
                or args.family!="b" or args.schedule!="async" or args.hdr=="off" or args.panel!="hidden"
                or args.rounds<2 or args.rounds%2 or args.seconds<9):
            parser.error("Producer study needs standard Async HDR, even rounds and at least nine seconds")
        args.compositors=["dx12-direct-clock-overlap"]
        args.preset="2x_320_384"
        args.display_events=True
    args.dx12_queue_trace |= args.dx12_dispatch_probe
    if args.dx12_dispatch_probe and any(a.endswith(("-compute","-adaptive","-backoff","-predict","-overlap"))
                                         for a in args.compositors or ()):
        parser.error("Independent direct marker cannot precede a compute proxy")
    if args.dx12_queue_trace and (not args.compositors or not all(a.startswith("dx12") for a in args.compositors)):
        parser.error("Queue profiling requires DX12 compositors")
    if args.dx12_queue_trace and not args.display_events:
        parser.error("Use --display-events for queue attribution")
    if bool(args.htp_motion)!=bool(set(args.compositors or ()).intersection(LEARNED)):
        parser.error("Pair --htp-motion with a learned compositor arm")
    if args.sync_midpoints and (args.schedule!="sync" or args.compositors or args.baseline or args.arms
                                or args.readback_depth or args.adaptive or args.readback_sweep):
        parser.error("Use --schedule sync and no other comparison for --sync-midpoints")
    if args.display_events and (not (args.compositors or args.sync_midpoints) or args.seconds<9):
        parser.error("Use --compositors and at least 9 seconds for displayed intervals")
    if args.compositors and (len(set(args.compositors))!=len(args.compositors) or args.baseline or
            args.arms or args.adaptive or args.readback_depth or args.readback_sweep or
            args.schedule!="async" or args.capture=="dxgi" or
            (args.preset!="2x_320_384" and not all(
                a.startswith(("host-","auto-")) or a=="cpu" or
                (hybrid_grid(args.preset) and a in RENDERER_TRIALS and a.endswith("-overlap"))
                for a in args.compositors))):
        parser.error("Use unique Async WGC arms and a supported grid for the selected renderer.")
    if args.arms and SLOT_PROBES.intersection(args.arms) and not set(args.arms)<=SLOT_PROBES:
        parser.error("Compare slot observers only with other slot observers")
    if args.arms and PROBED.intersection(args.arms) and not set(args.arms)<=PROBED:
        parser.error("Compare completion probes only with other instrumented schedules")
    if args.gpu_clock and not set(args.arms or ()).intersection(PROBED):
        parser.error("Use an instrumented schedule with --gpu-clock")
    if args.cooperative_lists and not args.graphics_sweep:
        parser.error("Use --cooperative-lists with --producer-study --graphics-sweep")
    if args.graphics_sweep:
        if not args.producer_study or args.shader_pulse or args.graphics_pulse or args.pulse_flush16:
            parser.error("Use --graphics-sweep with --producer-study and no other pulse")
        args.gpu_pulse=32
    if args.graphics_pulse:
        if args.gpu_pulse or args.shader_pulse or args.producer_study or not args.compositors or args.pulse_flush16:
            parser.error("Use graphics pressure alone with timed renderer trials")
        args.gpu_pulse=32
    if args.pulse_flush16 and (args.gpu_pulse<=16 or args.shader_pulse):
        parser.error("Flushing requires a copy pulse larger than 16")
    if args.shader_pulse:
        if args.gpu_pulse:
            parser.error("Select one pressure source")
        args.gpu_pulse=args.shader_pulse
    if args.panel!="hidden" and not args.compositors:
        parser.error("Panel comparisons require --compositors")
    if args.gpu_pulse:
        renderer_pulse=bool(args.compositors) and set(args.compositors)<=set(RENDERER_TRIALS)
        if not (args.arms or renderer_pulse) or not 1<=args.gpu_pulse<=768 or args.seconds<14:
            parser.error("GPU pulse needs named schedules, 1-768 copies and at least 14 seconds")
        if args.graphics_pulse or args.graphics_sweep:
            args.pulse_exe=graphics_producer()
        elif args.vulkan_include:
            from scripts.vulkan_producer import build
            args.pulse_exe=build(args.vulkan_include.resolve())
        else:
            args.pulse_exe=build_pulse()
    if args.arms and (args.readback_sweep or len(set(args.arms))!=len(args.arms)):
        parser.error("Select distinct arms without --readback-sweep")
    if (args.readback_sweep or args.arms) and (args.baseline or args.readback_depth or args.adaptive or args.schedule!="async"):
        parser.error("Readback sweep requires Async and a single player with no other comparison flags")
    if args.scheduler_gpu and (not args.dx12_dispatch_probe or not args.gpu_pulse or
                               args.rounds*len(args.compositors)*(args.seconds+5)>125):
        parser.error("GPU scheduler trials need a pulse, dispatch probes and a short series")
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
    if args.sync_midpoints:
        labels={name:(args.player.resolve(),True) for name in ("sync-real","sync-gen")}
    records={name:[] for name in labels}
    print(root.name,"producer-study" if args.producer_study else args.scene,args.schedule,args.family,args.preset,flush=True)
    trace=nullcontext()
    if args.scheduler_gpu:
        from scripts.collect_scheduler import synthetic_gpu
        trace=synthetic_gpu(root/"scheduler.csv",target,args.pulse_exe)
    with c.device(), trace, thermal_samples(root,args.thermal_samples), power_samples(root,args.measure_energy) as power:
        args.power=power
        if args.producer_study:
            return producer_study(root,args,target,env)
        for n in range(args.rounds):
            order=trial_order(list(labels),n) if args.arms or args.compositors or args.sync_midpoints else q.order(list(labels),n)
            for name in order:
                exe,share=labels[name]
                depth,queue=MODES.get(name,(None if name=="baseline" else args.readback_depth,0))
                row=run(target,exe,root/f"{n}-{name}.json",env,args,share,name=="wait",name=="adaptive",depth,queue,name)
                records[name].append(row)
                print(name,{k:round(v,2) for k,v in row.items() if v is not None},flush=True)
                q.save(root/"summary.json",dict(samples=records,scene=args.scene,seconds=args.seconds,rounds=args.rounds,
                       panel=args.panel,pulse=args.gpu_pulse,shader=args.shader_pulse,family=args.family,
                       flush16=args.pulse_flush16,graphics_chunks=args.graphics_pulse,
                       target=q.digest(target),players={k:q.digest(v[0]) for k,v in labels.items()}))


if __name__=="__main__":
    main()
