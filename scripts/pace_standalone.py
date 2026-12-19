"""Live DX11 check for standalone HexEn. Uses a generated window and timing counters only."""
import argparse
import ctypes
import json
from pathlib import Path
import subprocess
import time

from scripts.display_lab import trace_summary
from scripts.pace_dx11 import fixture
from scripts.qnn_game_trace import GameTrace, build_client
from scripts.run_universal_overlay import ROOT, build_overlay


def counter(name):
    value=ctypes.c_longlong()
    if not getattr(ctypes.windll.kernel32,name)(ctypes.byref(value)):
        raise OSError(name)
    return value.value


def check(root,player,card,mode,key,motion,scene):
    log=root/(key+".json")
    monitor=mode in ("monitor","monitor-sdr")
    desk=ctypes.WinDLL("user32")
    desk.GetForegroundWindow.restype=ctypes.c_void_p
    desk.SetProcessDpiAwarenessContext(ctypes.c_void_p(-4))
    desk.WindowFromPoint.restype=ctypes.c_void_p
    with subprocess.Popen([card,scene],stdout=subprocess.PIPE,text=True) as game:
        handle=int(game.stdout.readline())
        try:
            def active():
                return desk.GetForegroundWindow()==handle

            if monitor:
                # Monitor capture also works with a non-activating card. Its
                # click-through output must leave the card underneath.
                if (desk.GetSystemMetrics(0),desk.GetSystemMetrics(1))!=(2880,1800):
                    raise RuntimeError("Monitor check requires 2880x1800")
                desk.SetWindowPos(ctypes.c_void_p(handle),ctypes.c_void_p(-1),0,0,2880,1800,0x0010)
                def active():
                    return all(desk.WindowFromPoint(ctypes.c_int64((y<<32)|x))==handle
                               for x,y in ((320,200),(1440,900),(2500,1450)))
            until=time.monotonic()+4
            while not active() and time.monotonic()<until:
                time.sleep(.1)
            time.sleep(.5)
            if not active():
                raise RuntimeError("Generated target not visible or window inactive")
            target=["--monitor","0"] if monitor else ["--hwnd",str(handle)]
            cmd=[player,"--frame-gen-only",*target,"--hdr","off" if mode in ("sdr","monitor-sdr") else "auto",
                 "--session-seconds","12","--session-log",log]
            if motion:
                cmd.extend(["--htp-motion",motion])
            hz=counter("QueryPerformanceFrequency")
            start=counter("QueryPerformanceCounter")
            with subprocess.Popen(cmd) as process:
                trace=GameTrace(process.pid,root/(key+".csv"),present_mode=True)
                try:
                    trace.start(16)
                    deadline=time.monotonic()+30
                    while process.poll() is None:
                        if not active() or time.monotonic()>deadline:
                            raise RuntimeError("Interrupted standalone test")
                        time.sleep(.1)
                    stop=counter("QueryPerformanceCounter")
                finally:
                    if process.poll() is None:
                        process.terminate()
                    trace.stop()
                if process.returncode:
                    raise RuntimeError(f"Standalone player failed (exit {process.returncode})")
        finally:
            if game.poll() is None:
                desk.PostMessageW(ctypes.c_void_p(handle),0x10,0,0)
            game.communicate(timeout=10)
    session=json.loads(log.read_bytes())
    if not (session["frame_gen_only"] and (motion or session["npu_calls"]==0) and
            session["originals"]>10 and session["generated"]>0):
        raise ValueError("Missing standalone original or generated frames")
    if motion:
        from scripts.bench_motion_htp import verify
        field=session["htp_motion"]
        if (field.get("pan_tiles") or field.get("filtered_tiles")) and not field["executed"] and not field.get("packed"):
            # An entirely verified pan is a valid bypass benchmark. Never
            # pass it off as measured neural inference.
            if field["failed"] or not field["ion"] or field["arch"]!=81:
                raise ValueError("Invalid motion session")
            print(key,"verified pan bypass, no inference",flush=True)
        else:
            verify(field)
    window=dict(qpc_window=[start+2*hz,stop-3*hz],qpc_frequency=hz)
    result=trace_summary(trace,window)
    (root/(key+".display.json")).write_text(json.dumps(dict(**window,overlay=result,scene=scene),indent=2))
    print(key,session,(result.get("displayed") or {}).get("fps"),result.get("dropped"),flush=True)


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--modes",choices=("window","sdr","monitor","monitor-sdr"),nargs="+",default=["window"])
    parser.add_argument("--scene",choices=("focus","fractional"),default="focus",
                        help="Integer pan at refresh or a 2.5 pixel midpoint at quarter refresh")
    parser.add_argument("--htp-motion",type=Path,help="Pair native and learned estimates in reversed order")
    args=parser.parse_args()
    if len(set(args.modes))!=len(args.modes):
        parser.error("Choose distinct modes")
    root=ROOT/"results"/"pace-standalone"/str(time.time_ns())
    root.mkdir(parents=True)
    print(root.name,flush=True)
    build_client(present_mode=True)
    player,card=build_overlay(),fixture()
    for mode in args.modes:
        if args.htp_motion:
            for i,learned in enumerate((False,True,True,False)):
                key=f"{mode}-{i}-"+("htp" if learned else "cpu")
                check(root,player,card,mode,key,args.htp_motion.resolve() if learned else None,args.scene)
        else:
            check(root,player,card,mode,mode,None,args.scene)


if __name__=="__main__":
    main()
