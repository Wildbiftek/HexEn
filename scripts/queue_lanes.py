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


def measure(exe, load, out, audit_path=None):
    cmd = list(load) + (["--audit-json", str(audit_path)] if audit_path is not None else [])
    with out.open("wb") as stream, subprocess.Popen([exe], stdout=stream) as lanes:
        time.sleep(1.5)
        if lanes.poll() is not None:
            raise RuntimeError("Probe startup failed")
        start,end,hz,count,*extra = map(int,subprocess.check_output(cmd,timeout=9).split())
        identity=None
        vk_mode = next((str(a) for a in load if str(a).startswith("vk-")), None)
        if vk_mode:
            from scripts.vulkan_producer import identity as identify
            identity=identify(vk_mode,extra)
        elif extra:
            raise ValueError("Unexpected pressure metadata")
        if lanes.wait(timeout=10) or not 5*hz <= end-start <= 6*hz or not count:
            raise RuntimeError("Incomplete queue comparison")
    vk_audit = None
    if audit_path is not None and Path(audit_path).is_file():
        vk_audit = json.loads(Path(audit_path).read_text())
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
    return dict(start=start,end=end,hz=hz,batches=count,vulkan=identity,vk_audit=vk_audit,batches_s=count*hz/(end-start),
                **{k:{name:dist(r[i] for r in rows) for i,name in enumerate(ns)} for k,rows in data.items()})


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--copies",type=int,choices=range(1,769),default=512)
    parser.add_argument("--vulkan-include",type=Path,help="Compare both Vulkan families and DX11 on a mirrored schedule")
    parser.add_argument("--auto-vulkan",action="store_true",help="Auto-discover local Vulkan-Headers include directory")
    parser.add_argument("--sync-study",action="store_true",
                        help="Hold Vulkan dispatch granularity fixed and vary host synchronization and depth")
    parser.add_argument("--lpac-priorities",action="store_true",
                        help="Compare vk-main/vk-async across default/low/med/high global priorities on queue_lanes")
    args = parser.parse_args()
    vk_inc = args.vulkan_include
    if args.auto_vulkan and not vk_inc:
        from scripts.graphics_lab import discover_vulkan_include
        vk_inc = discover_vulkan_include()
        if not vk_inc:
            parser.error("--auto-vulkan could not find Vulkan-Headers include directory")
    if (args.sync_study or args.lpac_priorities) and not vk_inc:
        parser.error("--sync-study and --lpac-priorities require --vulkan-include or --auto-vulkan")
    root = ROOT/"results"/"graphics"/str(time.time_ns())
    root.mkdir(parents=True)
    exe = root/"lanes.exe"
    subprocess.run([COMPILER,"-std=c++17","-static","-O2","-Wl,--no-insert-timestamp","-D_WIN32_WINNT=0x0A00",
                    ROOT/"tests/queue_lanes.cpp","-o",exe,"-ld3d12"],check=True)
    pulse = build_pulse()
    if vk_inc:
        from scripts.vulkan_producer import build,GROUPS,SYNC_GROUPS,LPAC_GROUPS,ALL_GROUPS
        from scripts.soc_scope import platform_key, cache
        vk=build(vk_inc.resolve())
        platform=platform_key()
        binaries={k:hashlib.sha256(p.read_bytes()).hexdigest()
                  for k,p in (("probe",exe),("dx11",pulse),("vk",vk))}
        if args.lpac_priorities:
            order = ["shader-one", *LPAC_GROUPS]
        elif args.sync_study:
            order = list(SYNC_GROUPS)
        else:
            order = ["shader","shader-pair","shader-one",*GROUPS]
        series={k:[] for k in order}
        expected=None
        print(root.name,flush=True)
        for i,arms in enumerate((order,order[::-1])):
            for tag in arms:
                is_vk_arm = tag in ALL_GROUPS
                audit_path = (root / f"{i}-{tag}-audit.json") if (args.lpac_priorities and is_vk_arm) else None
                result=measure(exe,[vk if is_vk_arm else pulse,"4",tag],root/f"{i}-{tag}.csv", audit_path=audit_path)
                if platform_key()!=platform:
                    raise ValueError("Power or display changed during comparison")
                if is_vk_arm:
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
            if runs[0].get("vk_audit"):
                row["vk_audit"]=runs[0]["vk_audit"]
            summary[tag]=row
        (root/"comparison.json").write_text(json.dumps(dict(platform=platform,sync_study=args.sync_study,
            lpac_priorities=args.lpac_priorities,binaries=binaries,vulkan_key=expected,
            p95_ms=summary,installable=False),indent=2))
        if not args.lpac_priorities:
            print("Offscreen SoC choices",cache(root)["winner"])
        else:
            print("LPAC queue_lanes comparison saved:", root/"comparison.json")
        raise SystemExit(0)
    for tag,flags in (("copy",[str(args.copies)]),("compute",["4","shader"])):
        result = measure(exe,[pulse,*flags],root/(tag+".csv"))
        (root/(tag+".json")).write_text(json.dumps(result,indent=2))
        print(root.name,tag,result,flush=True)
