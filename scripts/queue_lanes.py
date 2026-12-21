"""Compare three DX12 fence completion times under one generated DX11 pulse."""
import argparse
import csv
import json
import subprocess
import time

from scripts.dx12_residence import dist
from scripts.pace_game import build_pulse
from scripts.run_universal_overlay import COMPILER, ROOT


def measure(exe, load, out):
    with out.open("wb") as stream, subprocess.Popen([exe], stdout=stream) as lanes:
        time.sleep(1.5)
        if lanes.poll() is not None:
            raise RuntimeError("Probe startup failed")
        start,end,hz,count = map(int,subprocess.check_output(load,timeout=9).split())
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
    return dict(start=start,end=end,hz=hz,batches=count,
                **{k:{name:dist(r[i] for r in rows) for i,name in enumerate(ns)} for k,rows in data.items()})


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--copies",type=int,choices=range(1,769),default=512)
    args = parser.parse_args()
    root = ROOT/"results"/"graphics"/str(time.time_ns())
    root.mkdir(parents=True)
    exe = root/"lanes.exe"
    subprocess.run([COMPILER,"-std=c++17","-static","-O2","-D_WIN32_WINNT=0x0A00",
                    ROOT/"tests/queue_lanes.cpp","-o",exe,"-ld3d12"],check=True)
    pulse = build_pulse()
    for tag,flags in (("copy",[str(args.copies)]),("compute",["4","shader"])):
        result = measure(exe,[pulse,*flags],root/(tag+".csv"))
        (root/(tag+".json")).write_text(json.dumps(result,indent=2))
        print(root.name,tag,result,flush=True)
