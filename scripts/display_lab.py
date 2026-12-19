"""Model-free r13 DX11 display tests. Only the generated test window is captured."""
import argparse
import csv
import ctypes
import hashlib
import json
import math
import platform
from collections import Counter
from pathlib import Path
import subprocess
import time

from scripts.presentation_modes import trial_order
from scripts.display_math import check as check_blend
from scripts.qnn_game_trace import GameTrace, build_client

ROOT = Path(__file__).resolve().parents[1]
HOME = ROOT / "results" / "display_lab"
ARMS = ("game", "capture", "clear", "rgba", "signed", "epsilon", "approx",
        "copy", "shader", "full", "proxy", "marker", "hybrid", "lighting", "prepared",
        "cpu", "cpu-light", "rounded","lighting-marker","hybrid-marker","output-marker","feedback","feedback-monitor")
CHARTS = set(ARMS[2:7])


def build():
    from scripts import run_universal_overlay as overlay
    HOME.mkdir(exist_ok=True, parents=True)
    native = ROOT / "native"
    src = native / "display_probe.cpp"
    probe = HOME / "probe.exe"
    sdk = ROOT / "results" / "comp_sdk"
    inputs = (src, *native.glob("*.hpp"), *sdk.glob("*.h"), Path(__file__))
    if not probe.exists() or any(s.stat().st_mtime_ns > probe.stat().st_mtime_ns for s in inputs):
        cmd = overlay.overlay_compile_command(overlay.COMPILER, src, probe)
        cmd.remove("-I" + str(overlay.QNN_INCLUDE))
        subprocess.run(cmd + ["-I"+str(sdk), "-ld3dcompiler"], check=True, timeout=120)
    card = HOME / "source.exe"
    source = ROOT / "tests/dx11_capture.cpp"
    if not card.exists() or source.stat().st_mtime_ns > card.stat().st_mtime_ns:
        compiler = overlay.COMPILER.with_name("x86_64-w64-mingw32-clang++.exe")
        subprocess.run([compiler, "-std=c++17", "-O2", "-static", "-municode", "-D_WIN32_WINNT=0x0A00",
                        source, "-o", card, "-ld3d11", "-ldxgi", "-luser32"], check=True, timeout=120)
    return probe, card


def dist(values):
    data = sorted(values)
    if not data:
        return {"n": 0}
    if not all(math.isfinite(x) for x in data):
        raise ValueError("Invalid timing")
    return dict(n=len(data), mean=sum(data)/len(data), worst=max(data),
                **{f"p{x}": data[math.ceil(x*len(data)/100)-1] for x in (50, 95, 99)},
                **{f"over{x}": sum(v > x for v in data) for x in (50, 80, 100)})


def cadence(ticks, hz):
    gaps = [(b-a)*1000/hz for a,b in zip(ticks, ticks[1:])]
    if not gaps or min(gaps) <= 0:
        return None
    return dict(fps=1000*len(gaps)/sum(gaps), intervals=dist(gaps))


def gap_breakdown(displayed,delays,hz):
    """Display gap = spacing of the two shown submissions + change in display delay.

    Count gaps over 100 ms with 0.25 ms tolerance for clock noise at 120 Hz.
    Neither component alone identifies GPU work, DWM, or a physical scanout.
    """
    long=[]
    for i in range(1,len(displayed)):
        gap=(displayed[i]-displayed[i-1])*1000/hz
        if gap>100.25:
            change=delays[i]-delays[i-1]
            long.append((gap,gap-change,change))
    return dict(over100=len(long),from_delay=sum(dt>submission for _,submission,dt in long),
                displayed_ms=dist(g for g,_,_ in long),
                shown_submission_ms=dist(s for _,s,_ in long),
                delay_change_ms=dist(dt for _,_,dt in long))


def completion_breakdown(displayed, delays, render, calls, hz):
    """Split shown intervals using PresentMon's render completion estimate.

    Present API duration overlaps the time to GPU completion. Never subtract
    it twice. A missing or impossible completion invalidates this split only.
    """
    if any(t is None or not 0 <= t <= delay for t,delay in zip(render,delays)):
        return None
    residual=[d-g for d,g in zip(delays,render)]
    spikes=[]
    for i in range(1,len(displayed)):
        gap=(displayed[i]-displayed[i-1])*1000/hz
        if gap>100.25:
            dg=render[i]-render[i-1]
            dr=residual[i]-residual[i-1]
            spikes.append(dict(gap_ms=gap, submission_ms=gap-dg-dr,
                               completion_change_ms=dg, residual_change_ms=dr))
    return dict(render_ms=dist(render), after_render_ms=dist(residual),
                in_present_ms=dist(t for t in calls if t is not None), spikes=spikes)


def events(rows, pid, window, hz):
    """Use complete single-chain histories only. Do not silently bridge missing records."""
    lo, hi = window
    frames, displayed, delays, modes, chains = [], [], [], Counter(), set()
    drops = 0
    render, calls = [], []
    for row in rows:
        at = int(row["present_start_qpc"])
        if not lo <= at < hi:
            continue
        if (int(row["pid"]) != pid or int(row["qpc_frequency"]) != hz
                or row["dropped"] not in ("0","1")):
            raise ValueError("Unexpected trace identity or schema")
        chains.add(int(row["swap_chain_index"]))
        if frames and (at <= frames[-1] or not math.isfinite(float(row["between_presents_ms"])) or
                       abs(float(row["between_presents_ms"]) - (at-frames[-1])*1000/hz) > .1):
            raise ValueError("Discontinuous PresentMon history")
        frames.append(at)
        modes[row.get("present_mode","unknown")] += 1
        if row["dropped"] == "1":
            drops += 1
        elif row["until_displayed_ms"]:
            delay = float(row["until_displayed_ms"])
            if not math.isfinite(delay) or delay < 0:
                raise ValueError("Invalid display delay")
            delays.append(delay)
            for field,values in (("render_present_ms",render),("in_present_ms",calls)):
                raw=row.get(field)
                value=float(raw) if raw not in ("",None) else None
                values.append(value if value is not None and math.isfinite(value) and value>=0 else None)
            displayed.append(at + delay*hz/1000)
    if len(chains) != 1 or len(frames) < 3:
        raise ValueError("Missing or ambiguous swap chain")
    coverage = (frames[-1]-frames[0])/(hi-lo)
    good = (coverage >= .8 and len(displayed)+drops == len(frames) and len(displayed) >= 3
            and displayed[-1]-displayed[0] >= .8*(hi-lo))
    shown=cadence(displayed,hz) if good else None
    return dict(coverage=coverage, submitted=cadence(frames,hz), modes=dict(modes), dropped=drops,
                displayed=shown, display_delay=dist(delays),
                completion=completion_breakdown(displayed,delays,render,calls,hz) if shown else None,
                long_gaps=gap_breakdown(displayed,delays,hz) if shown else None)


def trace_summary(trace, session):
    if trace.reason:
        return dict(unavailable=trace.reason)
    try:
        with trace.path.open(encoding="utf-8-sig", newline="") as f:
            return events(csv.DictReader(f), trace.pid, session["qpc_window"], session["qpc_frequency"])
    except (ValueError, KeyError, OSError) as exc:
        return dict(unavailable=str(exc))


def report(s, stamps):
    lo, hi = s["qpc_window"]
    hz = s["qpc_frequency"]
    rows = [r for r in s["frames"] if lo <= r[3] < hi]
    published = [r for r in rows if r[6]]
    ids = {r[0] for r in rows}
    # Completion checks visit slots in ring order, independent of submission order.
    reads = sorted(r for r in s["reads"] if r[0] in ids)
    gpu = [v for i,v in s["gpu"] if i in ids and v is not None]
    media = Counter(str(mode) for i,hr,n,mode,t in s["media"] if i in ids and hr == 0 and n)
    measured = [int(v*hz) for v in stamps if lo <= v*hz < hi]
    if (len(measured)<5 or measured[-1]-measured[0] < .8*(hi-lo)
            or (s["arm"]!="game" and len(rows)<5)
            or (s["arm"] not in ("game","capture") and len(published)<5)
            or ((s["arm"].endswith("marker") or s["arm"] in ("full","proxy","rounded","cpu","cpu-light"))
                and len(reads)<5)):
        raise ValueError("Incomplete source, readback or presentation coverage")
    summary = dict(source_returns=cadence(measured,hz), captures=len(rows), submissions=len(published),
                   overlay_returns=cadence([r[5] for r in published],hz),
                   arrival_to_return=dist((r[5]-r[3])*1000/hz for r in published),
                   callback_to_acquire=dist(r[3]*1000/hz-r[2] for r in rows if 0 < r[2] <= r[3]*1000/hz),
                   read_ready=dist((done-start)*1000/hz for _,start,done,_ in reads),
                   gpu_interval=dist(gpu), media_samples=dict(media), route="unknown",
                   post_blend="unverified", timeouts=s["timeouts"], skipped=s["skips"])
    if "composition" in s:
        from scripts.composition_lab import analyze
        summary["composition"]=analyze(s)
        summary["route"]=summary["composition"]["route"]
    if "feedback" in s:
        summary["feedback"]=s["feedback"]
    if s["arm"].endswith("marker"):
        markers=[r[-1] for r in reads]
        summary["distinct_source_ids"]=len(set(markers))
        summary["ordered_ids"]=all(1 <= a <= b <= len(stamps) for a,b in zip(markers,markers[1:]))
        if not summary["ordered_ids"]:
            raise ValueError("Invalid frame marker history")
    return summary


def run(args, folder, key, arm, grid, pad, hdr, screen, binaries):
    probe, card = binaries
    x,y,w,h = screen["desktop"]
    if args.hd:
        if w<1920 or h<1080:
            return dict(status="skipped", reason="1080p does not fit on output")
        w,h=1920,1080
    stress={"light":0,"cpu":1,"bandwidth":2}[args.load]
    traces = {}
    with subprocess.Popen([card,"probe",*map(str,(w,h,x,y,args.interval,int(hdr),stress))],
                          stdout=subprocess.PIPE, text=True) as game:
        hwnd = None
        try:
            first = game.stdout.readline().strip()
            if not first.isdigit():
                raise ValueError("Source failed to initialize")
            hwnd=int(first)
            cmd=[probe,str(args.output),first,arm,*map(str,(args.seconds,int(hdr),grid,pad,args.rate,
                                                         int(args.gpu_time),int(args.trace),args.rebuild_rate)),args.presenter]
            with subprocess.Popen(cmd, stdout=subprocess.PIPE,text=True) as player:
                try:
                    if args.trace:
                        for title,pid in (("target",game.pid),("plane",player.pid)):
                            if title=="plane" and arm in ("game","capture"):
                                continue
                            t=GameTrace(pid,folder/f"{key}-{title}.csv",present_mode=True)
                            traces[title]=t
                            t.start(args.seconds+4)
                    raw,_=player.communicate(timeout=args.seconds+16)
                finally:
                    if player.poll() is None:
                        player.kill()
                    for t in traces.values():
                        t.stop()
        finally:
            if hwnd:
                ctypes.windll.user32.PostMessageW(ctypes.c_void_p(hwnd),0x10,0,0)
            try:
                text,_=game.communicate(timeout=4)
            except subprocess.TimeoutExpired:
                game.kill()
                game.wait()
                raise
    if not raw.strip():
        raise ValueError(f"Empty display probe output (exit 0x{player.returncode & 0xffffffff:08x})")
    s=json.loads(raw)
    stamps=list(map(float,text.splitlines()))
    s["target_returns_s"]=stamps
    (folder/f"{key}.json").write_text(json.dumps(s))
    if s["status"]!="ok":
        return dict(status=s["status"],reason=s["reason"])
    if game.returncode or player.returncode or screen!=s["output"]:
        raise ValueError("Output changed or test process failed")
    result=report(s,stamps)
    for title,t in traces.items():
        result[title]=trace_summary(t,s)
    return dict(status="ok", **result)


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output",type=int,default=0)
    parser.add_argument("--presenter",choices=("dxgi","dxgi-opaque","shared","displayable","opaque"),default="dxgi")
    parser.add_argument("--seconds",type=int,choices=range(1,61),default=4)
    parser.add_argument("--rounds",type=int,choices=range(1,9),default=1)
    parser.add_argument("--arms",nargs="+",choices=ARMS,default=["game","capture","clear","signed","rgba","copy","shader","proxy"])
    parser.add_argument("--format",choices=["auto","fp16","bgra8"],default="auto")
    parser.add_argument("--grid",type=int,choices=[0,320,384,448,512,640],default=0)
    parser.add_argument("--pad",action="store_true")
    parser.add_argument("--rate",type=int,choices=range(1,241),default=30)
    parser.add_argument("--rebuild-rate",type=int,choices=[0,30,45,60,90,120],default=0,
                        help="Limit reconstruction only. 0 processes every usable capture.")
    parser.add_argument("--load",choices=["light","cpu","bandwidth"],default="light")
    parser.add_argument("--interval",type=int,choices=range(1,5),default=1)
    parser.add_argument("--hd",action="store_true",help="1080p window, no display mode change")
    parser.add_argument("--trace",action="store_true",help="Collect PresentMon data for both processes")
    parser.add_argument("--gpu-time",action="store_true")
    parser.add_argument("--list",action="store_true")
    parser.add_argument("--replay",action="store_true",help="Offscreen HDR verification only")
    args=parser.parse_args()
    if len(set(args.arms))!=len(args.arms) or args.output < 0 or (args.grid and args.pad):
        parser.error("Use unique arms and an attached output. Test scaling and padding separately.")
    if args.presenter!="dxgi" and set(args.arms).intersection({"game","capture","cpu","cpu-light"}):
        parser.error("Select GPU arms for presentation-manager tests, e.g. --arms shader hybrid")
    if args.presenter in ("opaque","dxgi-opaque") and set(args.arms).intersection(CHARTS|{"lighting","lighting-marker","prepared"}):
        parser.error("Opaque scanout requires full-image arms")
    binaries=build()
    detected=subprocess.run([binaries[0],str(args.output)],capture_output=True,check=False)
    if detected.returncode:
        print(detected.stdout.decode())
        return 1
    screen=json.loads(detected.stdout)["output"]
    if args.replay:
        return subprocess.run([binaries[0],str(args.output),"replay"]).returncode
    if args.list:
        for i in range(screen["outputs"]):
            print(json.loads(subprocess.check_output([binaries[0],str(i)])))
        return
    if args.trace:
        try:
            build_client(present_mode=True)
        except (OSError,subprocess.SubprocessError) as exc:
            print("PresentMon unavailable",exc)
    hdr=screen["hdr"] if args.format=="auto" else args.format=="fp16"
    verification_data={}
    if hdr:
        verification=subprocess.run([binaries[0],str(args.output),"replay"],capture_output=True)
        verification_data=json.loads(verification.stdout)
    folder=HOME/str(time.time_ns())
    folder.mkdir()
    print(folder.name,screen,flush=True)
    (folder/"blend.json").write_text(json.dumps(check_blend(),indent=2))
    if hdr:
        (folder/"verification.json").write_bytes(verification.stdout)
    summary=dict(schema=1,output=screen,os=platform.version(),fp16=hdr,settings=vars(args),
                 binaries=[hashlib.sha256(b.read_bytes()).hexdigest() for b in binaries],runs={})
    failed=False
    for i in range(args.rounds):
        for arm in trial_order(args.arms,i):
            key=f"{i}-{arm}"
            if (hdr and arm not in ("game","capture","copy","cpu","cpu-light")
                    and verification_data.get("status")!="ok"):
                result=dict(status="skipped",reason=verification_data.get("reason","GPU replay unavailable"))
            elif (hdr and arm in ("signed","epsilon","approx")
                    and not verification_data["verification"]["chart_fp16"]):
                result=dict(status="skipped",reason="Signed FP16 shader patch mismatch")
            elif args.gpu_time and arm in ("cpu","cpu-light"):
                result=dict(status="skipped",reason="CPU control requires --gpu-time off")
            elif not hdr and arm in ("signed","epsilon","approx","hybrid","lighting","prepared","cpu","cpu-light",
                                      "rounded","lighting-marker","hybrid-marker","output-marker"):
                result=dict(status="skipped",reason="Signed test requires FP16")
            else:
                try:
                    result=run(args,folder,key,arm,args.grid if arm in CHARTS else 0,
                               2 if args.pad else 0,hdr,screen,binaries)
                except (OSError,subprocess.SubprocessError,ValueError) as e:
                    result=dict(status="failed",reason=str(e))
            failed |= result["status"]!="ok" and result["status"]!="skipped"
            summary["runs"][key]=result
            (folder/"summary.json").write_text(json.dumps(summary,indent=2,allow_nan=False))
            print(key,result["status"],result.get("reason",""),result.get("media_samples"),
                  result.get("submissions"),result.get("plane",{}).get("modes"),flush=True)
    return int(failed)


if __name__=="__main__":
    raise SystemExit(main())
