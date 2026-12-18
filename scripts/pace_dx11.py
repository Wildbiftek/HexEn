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
from scripts.presentation_modes import LOAD_MODES, MODES, readback_args, trial_order, verify
from scripts.pacing_report import load_coverage

HOME = c.ROOT/"results"/"pace-dx11"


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
            if depth is not None:
                cmd+=["--readback-depth",depth,"--present-queue",str(queue)]
                cmd+=readback_args(arm,args.readback_profile)
            if args.hdr:
                cmd+=["--hdr",args.hdr]
            if args.history:
                cmd+=["--neural-history-"+args.family,"T4","--neural-strength","0.25"]
            with dest.with_suffix(".log").open("wb") as log:
                subprocess.run(cmd,env=env,cwd=c.ROOT,check=True,timeout=args.seconds+50,
                               stdout=log,stderr=subprocess.STDOUT)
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
    row.update(intervals([t for t in stamps if t>stamps[-1]-args.seconds+1]))
    return row


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--player",type=Path,default=overlay.EXE_PATH)
    parser.add_argument("--readback-depth",choices=("0","1","2","auto"),help="Test player only")
    parser.add_argument("--readback-sweep",action="store_true",help="Compare immediate, two-slot and guarded Async")
    parser.add_argument("--readback-profile",action="store_true",help="Collect GPU timestamps and verify reused grids")
    parser.add_argument("--arms",nargs="+",choices=tuple(MODES),help="Compare named presentation policies")
    parser.add_argument("--hdr",choices=("off","auto","on"))
    parser.add_argument("--capture",choices=("auto","dxgi"),default="auto")
    parser.add_argument("--baseline",type=Path,help="Compare two builds with Share CPU active on both")
    parser.add_argument("--adaptive",action="store_true",help="Also test adaptive helper scheduling")
    parser.add_argument("--scene",choices=("repeats","busy","half-refresh","bandwidth"),default="repeats")
    parser.add_argument("--family",choices=("a","b"),default="b")
    parser.add_argument("--preset",default="1x_384")
    parser.add_argument("--history",action="store_true")
    parser.add_argument("--schedule",choices=("sync","async"),default="async")
    parser.add_argument("--seconds",type=int,choices=range(4,91),default=8)
    parser.add_argument("--rounds",type=int,choices=range(1,9),default=2)
    parser.add_argument("--build-only",action="store_true")
    args=parser.parse_args()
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
    records={name:[] for name in labels}
    print(root.name,args.scene,args.schedule,args.family,args.preset,flush=True)
    with c.device():
        for n in range(args.rounds):
            order=trial_order(list(labels),n) if args.arms else q.order(list(labels),n)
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
