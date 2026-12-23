"""Headless x64 contention test on ARM64 using signed NPU and generated moving patterns."""
import argparse
import math
from pathlib import Path
from statistics import median
import subprocess
import tempfile
import time

import numpy as np

from scripts import fidelity_control as c, run_universal_overlay as overlay
from scripts.fidelity_control import q

HOME=c.ROOT/"results"/"pace-contention"


def pattern(work):
    y,x=np.indices((1800,2880),dtype=np.int32)
    pixels=np.empty((1800,2880,4),dtype=np.uint8)
    pixels[:,:,3]=255
    for i in range(3):
        pixels[:,:,i]=((x//(21+5*i)*31+y//37*19+((x+2*y)%125))%198+25).astype(np.uint8)
    files=[]
    for i in range(16):
        p=work/f"{i}.bgra"
        np.roll(pixels,6*i,axis=1).tofile(p)
        files.append(str(p))
    listing=work/"frames.txt"
    listing.write_text("\n".join(files),encoding="utf8")
    return listing


def fixture():
    src=c.ROOT/"tests/pace_work.cpp"
    exe=HOME/("work-"+q.digest(src)[:12]+".exe")
    if not exe.exists():
        subprocess.run([overlay.COMPILER.with_name("x86_64-w64-mingw32-clang++.exe"),
                        "-D_WIN32_WINNT=0x0A00","-static","-O3","-std=c++17",src,"-o",exe],check=True)
    return exe


def analyze(out,sec):
    header,*lines=out.splitlines()
    q.require(int(header.split()[1])==0xaa64,"ARM64 host required")
    rows=[tuple(map(float,line.split())) for line in lines]
    q.require(rows and rows[-1][0]-rows[0][0]>=sec,"Truncated concurrent load")
    rows=[r for r in rows if r[0]>rows[-1][0]-sec+1]
    work=sorted(d for t,d in rows)
    q.require(len(work)>20, "No usable x64 samples")
    return dict(task_med=median(work),task_p95=work[math.ceil(len(work)*.95)-1],
                task_p99=work[math.ceil(len(work)*.99)-1],
                task_miss_pct=100*sum(t>1000/120 for t in work)/len(work))


def run(args,root,listing,load,player,env,arm,i):
    path=root/f"{i}-{arm}.json"
    shared=arm in ("share","combined","adaptive","poll250","interrupt")
    cmd=[player,"--config",c.bundle(args.family),"--preset",args.preset,"--no-prefs",
         "--threads","4" if arm=="four" else "8","--native","--"+args.schedule,
         "--local-motion","--bench-sustained-replay",listing,"--no-synth-pan","--session-log",path,
         "--session-seconds",str(args.seconds),"--warmup-seconds","1","--replay-hz",str(args.hz),
         "--adaptive-share-cpu" if arm=="adaptive" else "--share-cpu" if shared else "--no-share-cpu"]
    if args.history:
        cmd+=["--neural-history-"+args.family,"T4","--neural-strength","0.25"]
    if arm in ("quiet","combined"):
        cmd+=["--no-npu-wakeup-prio","--rpc-polling-us","0"]
    if arm in ("poll250","interrupt"):
        cmd+=["--rpc-polling-us","250" if arm=="poll250" else "0"]
    sampler=None
    if args.power:
        from scripts.benchmark_sustained_session import TelemetrySampler, window_power
        sampler=TelemetrySampler(native_exe=player)
    from scripts.locked_lab_helpers import disable_power_throttling
    with subprocess.Popen([load,*(["--near-budget"] if args.near_budget else [])],stdin=subprocess.PIPE,stdout=subprocess.PIPE) as proc:
        if args.no_power_throttle:
            disable_power_throttling(proc.pid)
        try:
            with path.with_suffix(".log").open("wb") as log:
                if sampler:
                    sampler.start()
                pproc=subprocess.Popen(cmd,env=env,cwd=c.ROOT,stdout=log,stderr=subprocess.STDOUT)
                if args.no_power_throttle:
                    disable_power_throttling(pproc.pid)
                rc=pproc.wait(timeout=70+args.seconds)
                if rc!=0:
                    raise subprocess.CalledProcessError(rc,cmd)
        finally:
            try:
                out,_=proc.communicate(b"q",timeout=10)
            finally:
                if sampler:
                    sampler.stop()
    q.require(proc.returncode==0,"x64 simulator failed")
    info=q.read(path)
    o=info["overall"]
    q.require(info["share_cpu"]==shared and info["config"]["sync_mode"]==(args.schedule=="sync")
              and info["counters"]["npu_calls"]>=5 and o["overlay_gap_samples"]>=20,
              "Incomplete player run")
    row=analyze(out,args.seconds)
    row.update({k:o[k] for k in ("overlay_gap_p95_ms","overlay_gap_p99_ms","overlay_gaps_over_25ms",
          "overlay_gaps_over_50ms","compose_ms_p95","compose_ms_p99","fresh_corrections_per_s",
          "correction_age_p95_ms","qnn_ms_med","suppressed_edits")})
    row["cpu_cores"]=info["process_cpu"]["pct_of_wall"]/100
    row["reduced_helper_decisions"]=info.get("reduced_helper_decisions",0)
    if sampler:
        rails=window_power(sampler.snapshot_samples(),info["wall_window_epoch_ms"])
        for name in ("NPU","SOC"):
            if name in rails:
                row[name+"_w"]=rails[name]["mean_w"]
    return row


def main():
    ap=argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--player",type=Path,default=overlay.EXE_PATH)
    ap.add_argument("--family",choices=("a","b"),default="b")
    ap.add_argument("--preset",default="1x_384")
    ap.add_argument("--seconds",type=int,choices=range(4,46),default=7)
    ap.add_argument("--hz",type=int,default=90)
    ap.add_argument("--rounds",type=int,choices=range(1,9),default=4)
    ap.add_argument("--history",action="store_true")
    ap.add_argument("--near-budget",action="store_true",help="Give each x64 task 3.9M iterations instead of 1.8M")
    ap.add_argument("--schedule",choices=("async","sync"),default="async")
    ap.add_argument("--power",action="store_true",help="Sample NPU and SoC watts during each replay")
    ap.add_argument("--no-power-throttle",action="store_true",help="Lab-only: opt players/load out of Windows ProcessPowerThrottling")
    ap.add_argument("--arms",nargs="+",choices=("stock","four","share","quiet","combined","adaptive","poll250","interrupt"),default=["stock","share"])
    args=ap.parse_args()
    root=HOME/str(time.time_ns())
    root.mkdir(exist_ok=True,parents=True)
    load=fixture()
    player=args.player.resolve()
    env=c.sdk_htp_environment(c.resolve_runtime_sdk()[0])
    print(root.name,args.family,args.preset,args.schedule,args.hz,flush=True)
    samples={a:[] for a in args.arms}
    with c.device(), tempfile.TemporaryDirectory(dir=root) as tmp:
        listing=pattern(Path(tmp))
        for i in range(args.rounds):
            for arm in q.order(args.arms,i):
                row=run(args,root,listing,load,player,env,arm,i)
                samples[arm].append(row)
                print(i,arm,*[round(row[k],3) for k in ("task_p95","overlay_gap_p99_ms",
                      "compose_ms_p95","cpu_cores","fresh_corrections_per_s")],flush=True)
                q.save(root/"samples.json",samples)
    summary={a:{k:median(r[k] for r in rs) for k in rs[0] if all(k in r for r in rs)} for a,rs in samples.items()}
    q.save(root/"summary.json",dict(summary=summary,simulator=q.digest(load),player=q.digest(player),
                                        family=args.family,preset=args.preset,hz=args.hz,mode=args.schedule,
                                        history=args.history,near_budget=args.near_budget,seconds=args.seconds))


if __name__=="__main__":
    main()
