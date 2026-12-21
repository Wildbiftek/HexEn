"""Compare simultaneous DX12 completions under offscreen DX11 or native Vulkan pressure."""
import argparse
import csv
import hashlib
import json
import subprocess
import time
from pathlib import Path
from statistics import median

from scripts.dx12_residence import dist
from scripts.pace_game import build_pulse
from scripts.run_universal_overlay import COMPILER, ROOT


def measure(exe, load, out):
    with out.open("wb") as stream, subprocess.Popen([exe], stdout=stream) as lanes:
        time.sleep(1.5)
        if lanes.poll() is not None:
            raise RuntimeError("Probe startup failed")
        start,end,hz,count,*extra = map(int,subprocess.check_output(load,timeout=9).split())
        identity=None
        if str(load[-1]).startswith("vk-"):
            from scripts.vulkan_producer import identity as identify
            identity=identify(load[-1],extra)
        elif extra:
            raise ValueError("Unexpected pressure metadata")
        if lanes.wait(timeout=10) or not 5*hz <= end-start <= 6*hz or not count:
            raise RuntimeError("Incomplete queue comparison")
    data = {"busy": [], "quiet": []}
    with out.open() as f:
        for row in csv.DictReader(f):
            if int(row["hz"]) != hz:
                raise ValueError("QPC mismatch")
            ns = ("direct", "compute", "copy")
            stamps = [int(row[k]) for k in ns]
            stops = [int(row[k+"_end"]) for k in ns]
            if min(stops)<max(stamps) or max(stamps)-min(stamps) > hz/1000:
                continue
            if min(stamps)>=start and max(stops)<=end:
                group = "busy"
            elif max(stops)<start or min(stamps)>end:
                group = "quiet"
            else:
                continue
            data[group].append([(b-a)*1000/hz for a,b in zip(stamps,stops)])
    if min(map(len,data.values())) < 20:
        raise ValueError("Too few simultaneous submissions")
    return dict(start=start,end=end,hz=hz,batches=count,vulkan=identity,batches_s=count*hz/(end-start),
                **{k:{name:dist(r[i] for r in rows) for i,name in enumerate(ns)} for k,rows in data.items()})


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--copies",type=int,choices=range(1,769),default=512)
    parser.add_argument("--vulkan-include",type=Path,help="Compare both Vulkan families and DX11 on a mirrored schedule")
    parser.add_argument("--sync-study",action="store_true",
                        help="Hold Vulkan dispatch granularity fixed and vary host synchronization and depth")
    args = parser.parse_args()
    if args.sync_study and not args.vulkan_include:
        parser.error("--sync-study requires --vulkan-include")
    root = ROOT/"results"/"graphics"/str(time.time_ns())
    root.mkdir(parents=True)
    exe = root/"lanes.exe"
    subprocess.run([COMPILER,"-std=c++17","-static","-O2","-Wl,--no-insert-timestamp","-D_WIN32_WINNT=0x0A00",
                    ROOT/"tests/queue_lanes.cpp","-o",exe,"-ld3d12"],check=True)
    pulse = build_pulse()
    if args.vulkan_include:
        from scripts.vulkan_producer import build,GROUPS,SYNC_GROUPS
        from scripts.soc_scope import platform_key, cache
        vk=build(args.vulkan_include.resolve())
        platform=platform_key()
        binaries={k:hashlib.sha256(p.read_bytes()).hexdigest()
                  for k,p in (("probe",exe),("dx11",pulse),("vk",vk))}
        order=list(SYNC_GROUPS) if args.sync_study else ["shader","shader-pair","shader-one",*GROUPS]
        series={k:[] for k in order}
        expected=None
        print(root.name,flush=True)
        for i,arms in enumerate((order,order[::-1])):
            for tag in arms:
                result=measure(exe,[vk if tag in GROUPS+SYNC_GROUPS else pulse,"4",tag],root/f"{i}-{tag}.csv")
                if platform_key()!=platform:
                    raise ValueError("Power or display changed during comparison")
                if tag in GROUPS+SYNC_GROUPS:
                    key=[result["vulkan"][k] for k in ("device","driver","checksum")]
                    if expected and key!=expected:
                        raise ValueError("Vulkan adapter or pixel mismatch")
                    expected=key
                series[tag].append(result)
                (root/f"{i}-{tag}.json").write_text(json.dumps(result,indent=2))
                print(i,tag,round(result["batches_s"]*4,2),
                      *[result["busy"][lane]["p95"] for lane in ("direct","compute","copy")],flush=True)
        summary={}
        for tag,runs in series.items():
            row={lane:median(r["busy"][lane]["p95"] for r in runs) for lane in ("direct","compute","copy")}
            row["dispatches_s"]=median(4*r["batches_s"] for r in runs)
            summary[tag]=row
        (root/"comparison.json").write_text(json.dumps(dict(platform=platform,sync_study=args.sync_study,binaries=binaries,vulkan_key=expected,
            p95_ms=summary,installable=False),indent=2))
        print("Offscreen SoC choices",cache(root)["winner"])
        raise SystemExit(0)
    for tag,flags in (("copy",[str(args.copies)]),("compute",["4","shader"])):
        result = measure(exe,[pulse,*flags],root/(tag+".csv"))
        (root/(tag+".json")).write_text(json.dumps(result,indent=2))
        print(root.name,tag,result,flush=True)
