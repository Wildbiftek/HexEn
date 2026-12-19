"""Compare native, previous learned and current learned motion on a focused WGC game."""
import argparse
import json
from pathlib import Path
import subprocess
import time

from scripts import fidelity_control as fc
from scripts.display_lab import trace_summary
from scripts.pace_game import foreground, focused_target
from scripts.pace_standalone import counter
from scripts.qnn_game_trace import GameTrace, build_client
from scripts.run_universal_overlay import ROOT, build_overlay
from scripts.tune_npu_strips import digest, require


def run(root,args,env,hwnd,key,exe,arm):
    log=root/(key+".json")
    cmd=[exe,"--hwnd",str(hwnd),"--hdr","auto","--session-seconds",str(args.seconds),"--session-log",log]
    rate="half" if args.effect=="adaptive-half" and arm in ("old-native","before") else args.effect
    if args.effect or args.sync:
        cmd+=["--config",fc.bundle(args.family),"--always-visible","--no-prefs","--hide-menu",
              "--no-auto-preset","--threads","8","--local-motion","--share-cpu",
              "--capture","auto","--native","--preset","2x_320_384"]
        if args.sync:
            cmd+=["--sync","--present-queue","2"]
            if arm!="real":
                cmd+=["--sync-frame-gen"]
        else:
            cmd+=["--async","--opaque-dxgi","--effect-rate",rate,
                  "--no-effect-prediction" if args.no_prediction else "--effect-prediction"]
    else:
        cmd+=["--frame-gen-only"]
    if arm=="neu":
        cmd+=["--neu-trial",args.neu.resolve()]
    if arm in ("before","after"):
        cmd+=["--htp-motion",args.motion.resolve()]
    source=GameTrace(args.pid,root/(key+".source.csv"),present_mode=True)
    plane=None
    hz=counter("QueryPerformanceFrequency")
    source.start(args.seconds)
    try:
        time.sleep(.5)
        if not source.proc or source.proc.poll() is not None:
            raise RuntimeError(source.reason or "PresentMon unavailable")
        require(foreground(hwnd,args.pid),"Game lost focus")
        start=counter("QueryPerformanceCounter")
        with (root/(key+".log")).open("wb") as log_file, subprocess.Popen(
                cmd,env=env,cwd=ROOT,stdout=log_file,stderr=subprocess.STDOUT) as proc:
            try:
                plane=GameTrace(proc.pid,root/(key+".overlay.csv"),present_mode=True)
                plane.start(args.seconds)
                deadline=time.monotonic()+args.seconds+35
                while proc.poll() is None:
                    require(foreground(hwnd,args.pid),"Game lost focus")
                    require(time.monotonic()<deadline,"Player timed out")
                    time.sleep(.05)
                require(proc.returncode==0,"Player failed")
                stop=counter("QueryPerformanceCounter")
            finally:
                if proc.poll() is None:
                    proc.terminate()
            require(foreground(hwnd,args.pid),"Game lost focus")
    finally:
        if plane:
            plane.stop()
        source.stop()
    session=json.loads(log.read_bytes())
    info=session.get("htp_motion") or {}
    if arm in ("before","after"):
        require(info.get("arch")==81 and info["ion"] and not info["failed"],"Invalid V81 session")
    else:
        require(not info,"Motion model active in control")
    if args.sync:
        status=session["sync_frame_gen"]
        require(session["config"]["hdr_active"] and session["config"]["sync_mode"] and
                session["capture"]["actual"]=="Window WGC" and not status["failed"] and
                status["requested"]==(arm!="real") and
                (status["submitted"]>0 if arm!="real" else status["submitted"]==0),
                "Sync generation or WGC unavailable")
        start,stop=session["qpc_window"]
    elif args.effect:
        require(session["config"]["hdr_active"] and session["capture"]["actual"]=="Window WGC"
                and session.get("opaque_frames",0)>0 and session["effect_rate"]==rate
                and session["effect_prediction"]== (not args.no_prediction),"Wrong effect route")
        start,stop=session["qpc_window"]
    else:
        require(session["frame_gen_only"] and session["originals"]>10 and session["generated"]>0
                and session["hdr"] and (session["width"],session["height"])==(2880,1800),
                "Wrong standalone route or inactive scene")
    neu=session.get("neu_trial")
    if arm=="neu":
        require(neu and neu["calls"]>0 and neu["htp_ms"]>0,"NeuFlow trial inactive")
    else:
        require(not neu,"Unexpected NeuFlow trial in control")
    # Discard start-up and PresentMon's final delivery tail on both processes.
    window=dict(qpc_window=[start+2*hz,stop-3*hz],qpc_frequency=hz)
    display=dict(source=trace_summary(source,window),overlay=trace_summary(plane,window),**window)
    (root/(key+".display.json")).write_text(json.dumps(display,indent=2))
    def fps(name,kind):
        d=display[name]
        if d.get("coverage",0)<.8:
            return None
        return (d.get(kind) or {}).get("fps")
    mid=session.get("sync_frame_gen",{})
    step=mid["processing_ms"]/max(1,mid["checks"]) if args.sync else session.get("mean_motion_ms")
    hybrid=session.get("hybrid",{})
    host=session.get("host_effect",{})
    row=dict(key=key,rate=rate,offers=hybrid.get("offers",0),skipped=hybrid.get("deferred",0)+host.get("deferred",0),
             profile=session.get("compatibility"),player=digest(exe),source=fps("source","submitted"),
             displayed=fps("overlay","displayed"),drops=display["overlay"].get("dropped"),
             midpoints=mid.get("submitted"),step=step,fresh=session.get("overall",{}).get("fresh_corrections_per_s"),
             htp=info,neu=neu,roll_pairs=mid.get("roll_pairs",session.get("roll_pairs",0)),
             roll_tiles=mid.get("roll_tiles",session.get("roll_tiles",0)),
             generated=session.get("generated"),originals=session.get("originals"))
    print(key,*[round(v,3) if v is not None else "-" for v in
                 (row["source"],row["displayed"],row["step"],row["fresh"])],
          info.get("delivered"),info.get("pan_tiles"),flush=True)
    return row


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("--pid",type=int,required=True)
    p.add_argument("--motion",type=Path)
    p.add_argument("--neu",type=Path,help="Local 384-wide NeuFlow run with adjacent benchmark executable")
    p.add_argument("--baseline",type=Path,required=True)
    route=p.add_mutually_exclusive_group()
    route.add_argument("--effect",choices=["half","quarter","adaptive-half"])
    route.add_argument("--sync",action="store_true",help="Compare finished enhanced frames")
    p.add_argument("--no-prediction",action="store_true")
    p.add_argument("--family",choices=["a","b"],default="b")
    p.add_argument("--seconds",type=int,default=12)
    p.add_argument("--wait-focus",type=int,default=0)
    p.add_argument("--arms",nargs="+",choices=["real","native","old-native","before","after","neu"],
                   default=["native","before","after","after","before","native"])
    args=p.parse_args()
    if "neu" in args.arms and (not args.neu or args.sync or args.effect):
        p.error("NeuFlow needs --neu and standalone frame generation")
    if any(arm in ("before","after") for arm in args.arms) and not args.motion:
        p.error("Learned tile arms require --motion")
    if "real" in args.arms and not args.sync:
        p.error("The real-only control requires --sync")
    if args.seconds<10:
        p.error("Use at least ten seconds")
    root=ROOT/"results"/"pace-motion-game"/str(time.time_ns())
    root.mkdir(parents=True)
    print(root.name,flush=True)
    player=build_overlay()
    build_client(present_mode=True)
    env=fc.sdk_htp_environment(fc.resolve_runtime_sdk()[0])
    hwnd=focused_target(args.pid,args.wait_focus)
    rows=[]
    with fc.device():
        for i,arm in enumerate(args.arms):
            exe=args.baseline.resolve() if arm in ("before","old-native") else player
            if arm=="neu":
                home=args.neu.resolve()
                cfg=json.loads((home/"config.json").read_bytes())
                require(cfg.get("model")=="neu" and cfg.get("width")==384 and cfg.get("levels")==8,
                        "The native NeuFlow trial requires a 384-wide eight-update run")
                exe=home.parent/"neu_trial.exe"
            rows.append(run(root,args,env,hwnd,f"{i}-{arm}",exe,arm))
            (root/"summary.json").write_text(json.dumps(rows,indent=2))


if __name__=="__main__":
    main()
