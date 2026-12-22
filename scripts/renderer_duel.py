"""Compare matched Sync HDR producer frames with Vulkan and DX12 using numeric traces only."""
import argparse
import ctypes
import hashlib
import json
import subprocess
import time

from scripts import vulkan_live as lab
from scripts.benchmark_sustained_session import window_power
from scripts.pace_game import power_samples
from scripts.qnn_game_trace import GameTrace, build_client
from scripts.soc_scope import platform_key, fingerprint
from scripts.renderer_duel_report import report

DX = lab.OUT/"dx12_live.exe"
ARMS = {"dx12":(DX,[]), "vulkan":(lab.PLAYER,[]), "compute":(DX,["--compute"]),
        "dx-eco":(DX,["--share-cpu","--no-poll"]), "cached":(DX,["--cached"]), "pipeline":(DX,["--pipeline"]),
        "vk-share":(lab.PLAYER,["--share-cpu"]), "vk-sleep":(lab.PLAYER,["--no-poll"]),
        "vk-eco":(lab.PLAYER,["--share-cpu","--no-poll"])}


def link_dx():
    cmd = lab.overlay.overlay_compile_command(lab.COMPILER, lab.ROOT/"tests/dx12_live.cpp", DX)
    cmd.remove("-municode")
    subprocess.run([*cmd,lab.OUT/"live.o","-ld3dcompiler","-Inative","-Inative/third_party","-Wl,--gc-sections"],
                   check=True, timeout=120, cwd=lab.ROOT)


def epoch_offset(hz):
    tick = ctypes.c_longlong()
    ctypes.windll.kernel32.QueryPerformanceCounter(ctypes.byref(tick))
    return 1000*(time.time()-tick.value/hz)


def launch(exe, extra, args, env, seconds, dest):
    if exe==DX:
        args=[exe, *args[1:4], "--seconds",str(seconds),"--out",dest] + (["--paired"] if "--paired" in args else [])
    with subprocess.Popen([exe,*args[1:],*extra], cwd=lab.ROOT, env=env,
                          stdout=subprocess.DEVNULL) as proc:
        trace = GameTrace(proc.pid, dest.with_suffix(".csv"), present_mode=True)
        before = epoch_offset(10_000_000)
        try:
            trace.start(seconds)
            proc.wait(timeout=seconds+45)
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait()
            trace.stop()
        if proc.returncode:
            raise RuntimeError(f"{exe.name} exited {proc.returncode}")
    row = json.loads(dest.read_bytes())
    hz = row["hz"]
    after = epoch_offset(hz)
    if hz != 10_000_000 or abs(after-before)>25:
        raise ValueError("Clock changed during measurement")
    row.update(pid=proc.pid, epoch_offset_ms=(before+after)/2, trace_error=trace.reason)
    dest.write_text(json.dumps(row), encoding="utf-8")


def measure(target, env, folder, name, power, seconds, paired, scene, exe, extra):
    dest = folder/(name+".json")
    row = lab.trial(target, env, dest, seconds, paired, 1, "buffer", scene,
                    runner=lambda *a: launch(exe,extra,*a))
    # Give the sensor stream a chance to flush its last PDH sample.
    time.sleep(.6)
    window = [row["epoch_offset_ms"]+row[k]*1000/row["hz"] for k in ("start_qpc","end_qpc")]
    row["rails"] = window_power(power.snapshot_samples(), window)
    dest.write_text(json.dumps(row), encoding="utf-8")
    print("power", {k:round(v["mean_w"],2) for k,v in row["rails"].items()}, row["trace_error"], flush=True)
    return row


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--arms", nargs="+", choices=ARMS, default=["dx12","vulkan"])
    parser.add_argument("--seconds", type=int, choices=range(8,31), default=12)
    parser.add_argument("--scene", choices=lab.SCENES, default="shallow")
    parser.add_argument("--groups",action="store_true",help="Compare 34, 17 and 68-copy host batches on each backend")
    parser.add_argument("--batches", type=int, nargs="+", choices=(8,17,34,68),
                        help="Grouped host comparison in specified order, first size is the reference")
    parser.add_argument("--single", action="store_true")
    parser.add_argument("--once", action="store_true")
    parser.add_argument("--build", action="store_true")
    args=parser.parse_args()
    if len(set(args.arms))!=len(args.arms):
        parser.error("Duplicate arm")
    if args.batches and (args.groups or len(set(args.batches))!=len(args.batches)):
        parser.error("Choose distinct --batches or use --groups")
    if (args.groups or args.batches) and args.scene!="grouped":
        parser.error("Batch tuning requires --scene grouped")
    if args.build:
        lab.build()
        link_dx()
    build_client(present_mode=True)
    target=lab.fixture()
    env=lab.fc.sdk_htp_environment(lab.fc.resolve_runtime_sdk()[0])
    folder=lab.HOME/str(time.time_ns())
    folder.mkdir(parents=True)
    print(folder.relative_to(lab.ROOT),flush=True)
    platform=platform_key()
    jobs={arm:(arm,args.scene) for arm in args.arms}
    if args.groups or args.batches:
        labels={8:"small",17:"fine",34:"grouped",68:"coarse"}
        jobs={arm+"-"+labels[size]:(arm,labels[size]) for arm in args.arms
              for size in args.batches or (34,17,68)}
    scope=dict(platform=platform, scene=args.scene, jobs=jobs, seconds=args.seconds, single=args.single,
               binaries={arm:hashlib.sha256(ARMS[arm][0].read_bytes()).hexdigest() for arm in args.arms},
               fixture=hashlib.sha256(target.read_bytes()).hexdigest())
    meta=dict(scope=scope, key=fingerprint(scope), arms=list(jobs), rounds=1 if args.once else 2)
    (folder/"plan.json").write_text(json.dumps(meta,indent=2),encoding="utf-8")
    with lab.fc.device(), power_samples(folder,True) as power:
        for i in range(1 if args.once else 2):
            for key in list(jobs)[::-1 if i else 1]:
                arm,scene=jobs[key]
                name=f"{i}-{key}"
                exe,extra=ARMS[arm]
                row=measure(target,env,folder,name,power,args.seconds,not args.single,scene,exe,extra)
                if row["api"]!=("dx12" if exe==DX else "vulkan") or row["oracle_max_abs"]>.002:
                    raise ValueError("Shader preflight or backend mismatch")
                for key,flag in (("no_poll","--no-poll"),("share","--share-cpu"),("compute","--compute"),
                                 ("cached","--cached"),("pipelined","--pipeline")):
                    if row.get(key,False)!=(flag in extra):
                        raise ValueError("Unexpected scheduling configuration")
                if platform_key()!=platform:
                    raise RuntimeError("Power or display changed")
    report(folder)


if __name__=="__main__":
    main()
