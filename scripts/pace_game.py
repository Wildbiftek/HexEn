"""Compare local player builds or presentation modes with PresentMon. No images saved."""
import argparse
import ctypes as ct
import json
from pathlib import Path
import subprocess
import time

from scripts import fidelity_control as fc, run_universal_overlay as overlay
from scripts.presentation_modes import MODES, readback_args, trial_order, verify
from scripts.qnn_game_trace import GameTrace
from scripts.readback_trace import samples, summarize
from scripts.tune_npu_strips import ROOT, digest, read, require, save


def build_pulse():
    source = ROOT / "tests/gpu_pulse.cpp"
    target = ROOT / "results/pace-game" / ("pulse-" + digest(source)[:16] + ".exe")
    target.parent.mkdir(exist_ok=True, parents=True)
    if not target.is_file():
        subprocess.run([overlay.COMPILER, "-O2", "-std=c++17", "-static", source, "-o", target,
                        "-ld3d11"], check=True, timeout=120)
    return target


def foreground(hwnd, pid):
    user = ct.windll.user32
    owner = ct.c_ulong()
    handle = ct.c_void_p(hwnd)
    user.GetWindowThreadProcessId(handle, ct.byref(owner))
    return (hwnd and owner.value == pid and user.GetForegroundWindow() == hwnd
            and not user.IsIconic(handle) and user.IsWindowVisible(handle))


def tick():
    n = ct.c_longlong()
    ct.windll.kernel32.QueryPerformanceCounter(ct.byref(n))
    return n.value


def focused_target(pid, seconds):
    end = time.monotonic() + seconds
    while True:
        hwnd = ct.windll.user32.GetForegroundWindow()
        if foreground(hwnd, pid):
            return hwnd
        require(time.monotonic() < end, "Game must be in focus")
        time.sleep(.2)


def measure_arm(args, root, key, arm, env, rejected):
    # Only retry interrupted or invalid measurements, never a slow result.
    for attempt in range(args.retries + 1):
        trial = key if not attempt else f"{key}-retry{attempt}"
        hwnd = focused_target(args.pid, args.wait_focus)
        try:
            return run(args, root, trial, arm, hwnd, env)
        except ValueError as error:
            if str(error) not in ("Game left foreground during startup", "Focus lost during measurement",
                                   "Requested presentation path was not active"):
                raise
            rejected.append(dict(key=trial, arm=arm, reason=str(error)))
            save(root / "rejected.json", rejected)
            print(f"Rejected {trial}: {error}", flush=True)
            if attempt == args.retries:
                raise


def run(args, root, key, arm, hwnd, env):
    pulse = None
    trace = GameTrace(args.pid, root / (key+".csv"))
    dest = root / (key+".json")
    cmd = None
    if arm != "off":
        old = arm == "baseline"
        cmd = [args.baseline if old else overlay.EXE_PATH, "--config", fc.bundle("b") if old else args.bundle,
               "--hwnd", str(hwnd), "--always-visible", "--no-prefs", "--hide-menu", "--no-auto-preset",
               "--threads", "8", "--async", "--local-motion", "--capture", "dxgi" if arm=="dxgi" else "auto", "--native",
               "--preset", args.preset, "--session-seconds", str(args.seconds), "--session-log", dest]
        if arm == "adaptive":
            cmd.append("--adaptive-share-cpu")
        if args.audit_pan:
            cmd.append("--audit-pan")
        if arm in MODES:
            depth, queue = MODES[arm]
            cmd.extend(["--readback-depth", depth, "--present-queue", str(queue)])
            cmd.extend(readback_args(arm,args.readback_profile))
    trace.start(args.seconds)
    try:
        time.sleep(.6)
        require(trace.proc and trace.proc.poll() is None, "PresentMon failed to start")
        require(foreground(hwnd,args.pid), "Game left foreground during startup")
        start = tick()
        with (root / (key+".log")).open("wb") as out:
            proc = subprocess.Popen(cmd, cwd=ROOT, env=env, stdout=out, stderr=subprocess.STDOUT) if cmd else None
            deadline = time.monotonic()+args.seconds
            pulse_at = time.monotonic()+8
            try:
                while (proc.poll() is None if proc else time.monotonic() < deadline):
                    require(foreground(hwnd,args.pid), "Focus lost during measurement")
                    require(time.monotonic() < deadline+50, "Overlay timeout")
                    if args.gpu_pulse and pulse is None and time.monotonic() >= pulse_at:
                        pulse = subprocess.Popen([args.pulse_exe, str(args.gpu_pulse)],
                                                 stdout=subprocess.PIPE, creationflags=subprocess.CREATE_NO_WINDOW)
                    time.sleep(.05)
            finally:
                if pulse is not None and pulse.poll() is None:
                    pulse.terminate()
                    pulse.wait(timeout=5)
                if proc and proc.poll() is None:
                    proc.terminate()
                    proc.wait(timeout=5)
        end = tick()
        # The service can take several seconds to deliver the final batch.
        # Focus after the measured window has closed cannot change that data.
        require(foreground(hwnd,args.pid), "Focus lost during measurement")
    finally:
        trace.stop()
    admission_failure = False
    if cmd:
        require(proc.returncode == 0, "Overlay failed")
        session = read(dest)
        require(session["config"]["enabled"] and session["config"]["preset"] == args.preset
                and not session["config"]["sync_mode"] and session["config"]["local_motion"]
                and session["counters"]["npu_calls"] > 4, "Invalid overlay run")
        if arm in MODES:
            try:
                verify(session, *MODES[arm], arm, args.readback_profile)
            except ValueError as error:
                # Preserve all arms in a controlled stress test, including failures.
                # The strict comparison still rejects any admission fallback.
                if not args.gpu_pulse or str(error)!="Requested presentation path was not active":
                    raise
                admission_failure = True
        if args.audit_pan:
            require(session["live_stages_ms"].get("pan_audit"), "Missing pan measurements")
    else:
        freq = ct.c_longlong()
        ct.windll.kernel32.QueryPerformanceFrequency(ct.byref(freq))
        session = dict(qpc_window=[start,end], qpc_frequency=freq.value, elapsed_s=(end-start)/freq.value)
        save(dest,session)
    game = trace.summarize(session)
    require(game["status"]=="measured", game.get("reason","No game timing"))
    if args.gpu_pulse:
        require(pulse is not None and pulse.returncode == 0, "Incomplete GPU pulse")
        first, last, frequency, batches = map(int, pulse.communicate()[0].split())
        lo, hi = session["qpc_window"]
        require(frequency==session["qpc_frequency"] and batches>=5 and
                lo+3*frequency < first < last < hi-3*frequency and
                5*frequency <= last-first <= 6*frequency, "Invalid GPU pulse timing")
        save(root / (key+".pulse.json"), dict(start=first, end=last, frequency=frequency,
                                             batches=batches, copies=args.gpu_pulse))
    stats = session.get("overall",{})
    return dict(key=key, arm=arm, renderer=game, admission_failure=admission_failure, resolution=session.get("resolution"),
                queue=summarize(samples(session)) if session.get("readback_trace") else None,
                hdr=session.get("config",{}).get("hdr_active"),
                stages={k:session.get("live_stages_ms",{}).get(k) for k in
                        ("map","readback","pre_wait","request_to_map","pan_audit","gpu_copy","ring","compose","upload","present","admission","admission_wait",
                         "request_age","refresh_compose","refresh_upload","readback_future","readback_elapsed",
                         "capture_buffers","interval_after","drained_older")},
                capture=session.get("capture",{}).get("actual"), shared=session.get("effective_share_cpu"),
                thermal=session.get("thermal_state"), reduced=session.get("reduced_helper_decisions",0),
                overlay={k:stats.get(k) for k in ("overlay_gap_p99_ms","overlay_gaps_over_50ms",
                    "overlay_gap_max_ms","overlay_gaps_over_80ms","overlay_gaps_over_100ms",
                    "qnn_ms_med","fresh_corrections_per_s","correction_age_p95_ms","source_to_present_p95_ms",
                    "source_age_coverage","overlay_presents_ok","suppressed_edits")})


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--pid",type=int,required=True)
    ap.add_argument("--baseline",type=Path)
    ap.add_argument("--bundle",type=Path,required=True)
    ap.add_argument("--seconds",type=int,default=12)
    ap.add_argument("--rounds",type=int,default=2)
    ap.add_argument("--gpu-pulse",type=int,default=0,
                    help="Five seconds of offscreen GPU contention, 1-96 copies per batch")
    ap.add_argument("--retries",type=int,default=0,choices=range(4),
                    help="Retry focus loss or presentation fallback, preserving each rejected attempt")
    ap.add_argument("--wait-focus",type=int,default=0,help="Seconds to wait for the game before each run")
    ap.add_argument("--preset",default="2x_320_384")
    ap.add_argument("--readback-profile",action="store_true",help="Collect GPU timestamps and verify reused grids")
    ap.add_argument("--audit-pan",action="store_true",help="Count coherent horizontal shifts per second on live captures")
    ap.add_argument("--arms",nargs="+",choices=("off","baseline","current","adaptive","dxgi",*MODES),
                    default=["off","baseline","current"])
    args = ap.parse_args()
    if args.gpu_pulse:
        require(1<=args.gpu_pulse<=96 and args.seconds>=19 and not args.retries and
                set(args.arms)<=set(MODES), "Pulse needs 1-96 copies, 19+ seconds, named modes and no retries")
        args.pulse_exe = build_pulse()
    require("baseline" not in args.arms or args.baseline, "Supply --baseline for the baseline arm")
    require(not args.audit_pan or not {"off","baseline"}.intersection(args.arms), "Pan audit needs the current player")
    require(args.pid>0 and 4<=args.seconds<=3600 and args.rounds>0 and args.wait_focus>=0 and len(set(args.arms))==len(args.arms),
            "Use a game PID, 4–3600 seconds, positive rounds and distinct arms")
    root = ROOT/"results/pace-game"/str(time.time_ns())
    root.mkdir(parents=True)
    print(root.name,flush=True)
    env=fc.sdk_htp_environment(fc.resolve_runtime_sdk()[0])
    rows, rejected=[], []
    with fc.device():
        ct.windll.user32.GetForegroundWindow.restype=ct.c_void_p
        for i in range(args.rounds):
            for arm in trial_order(args.arms,i):
                key=f"{i}-{arm}"
                row=measure_arm(args,root,key,arm,env,rejected)
                rows.append(row)
                save(root/"summary.json",rows)
                print(key,json.dumps(row),flush=True)


if __name__=="__main__":
    main()
