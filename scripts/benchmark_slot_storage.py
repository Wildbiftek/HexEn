"""Compare private ARM64 player builds during full-resolution offline render replay."""
import argparse
import ctypes as ct
from pathlib import Path
from statistics import median
import subprocess
import tempfile
import time

from scripts import fidelity_control as c, fidelity_player as player

ROOT = c.ROOT / "results" / "dragonfly-player"


class Memory(ct.Structure):
    # PROCESS_MEMORY_COUNTERS_EX on Windows ARM64
    _fields_ = [("size",ct.c_uint32), ("faults",ct.c_uint32),
                ("peak",ct.c_size_t), ("working",ct.c_size_t),
                ("unused",ct.c_size_t*6), ("private",ct.c_size_t)]


def replay(exe, model, frames, work, share=False):
    jobs = []
    outputs = []
    meta = c.q.read(model/"unified_manifest.json")
    for i, preset in enumerate(meta["presets"]):
        for history in (False, True):
            job = dict(name=f"p{i}_{int(history)}",preset=preset["id"],native_mode=True,
                       temporal=.30,share_cpu=share,frames=[])
            if history:
                job["neural_history"] = dict(variant=4,strength=.25)
            for frame in frames:
                dest = work / f"{len(outputs)}.bgra"
                outputs.append(dest)
                job["frames"].append(dict(in_bgra=str(frame),out_bgra=str(dest)))
            jobs.append(job)
    spec = work/"render.json"
    c.q.save(spec,dict(jobs=jobs,report_json=str(work/"report.json")))
    measure = ct.WinDLL("psapi").GetProcessMemoryInfo
    measure.argtypes = [ct.c_void_p,ct.POINTER(Memory),ct.c_uint32]
    measure.restype = ct.c_int
    samples = []
    info = Memory()
    info.size = ct.sizeof(info)
    env = c.sdk_htp_environment(c.resolve_runtime_sdk()[0])
    with (work/"render.log").open("wb") as log:
        cmd = [exe,"--config",model,"--threads","8","--render-batch",spec]
        with subprocess.Popen(cmd,cwd=c.ROOT,stdout=log,stderr=subprocess.STDOUT,env=env) as p:
            deadline = time.monotonic()+240
            while p.poll() is None:
                if time.monotonic() > deadline:
                    p.kill()
                    raise TimeoutError("Offline replay")
                if outputs[0].exists() and not outputs[-1].exists() and measure(int(p._handle),ct.byref(info),info.size):
                    samples.append((info.private,info.working))
                time.sleep(.01)
    c.q.require(p.returncode==0,(work/"render.log").read_text(errors="replace")[-440:])
    observed = c.q.read(work/"report.json")["jobs"]
    c.q.require([j["working_preset"] for j in observed]==[j["preset"] for j in jobs],
                "Unexpected preset substitution")
    for job, actual in zip(jobs, observed):
        c.q.require(actual.get("share_cpu",False)==share, "Wrong CPU mode")
        c.q.require(len(actual["frames"])==len(frames) and all(
            bool(f.get("neural_history"))==("neural_history" in job) for f in actual["frames"]),
            "Missing frame or unexpected history setting")
    c.q.require(len(samples)>=10 and all(f.stat().st_size == 2880*1800*4 for f in outputs),
                "Incomplete replay or insufficient memory samples")
    return dict(private_mib=median(s[0] for s in samples)/2**20,
                working_mib=median(s[1] for s in samples)/2**20,
                samples=len(samples), hashes=[c.q.digest(f) for f in outputs])


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("before",type=Path)
    ap.add_argument("after",type=Path)
    ap.add_argument("--frames-list",type=Path,default=c.ROOT/"results/npu_main/unique.txt")
    ap.add_argument("--compare-sharing",action="store_true",help="Enable CPU sharing for the second player")
    args = ap.parse_args()
    data = player.split(args.frames_list)
    player.validate_split(data)
    frames = [p for scene in data["validation"].values() for p in scene][:2]
    c.q.require(len(frames)==2 and c.q.digest(frames[0])!=c.q.digest(frames[1]), "Need distinct inputs")
    ROOT.mkdir(parents=True,exist_ok=True)
    report = {}
    with c.device():
        for preset in ("a","b"):
            model = c.ROOT/"models"/f"dlss5_preset{preset}_unified"
            meta = c.q.read(model/"unified_manifest.json")
            c.q.require(len(meta["presets"])==12, "Use a standard ladder")
            record = dict(model=c.q.digest(model/"context/context.bin"),runs=[])
            for name in ("before","after","after","before"):
                exe = getattr(args,name).resolve()
                with tempfile.TemporaryDirectory(dir=ROOT) as td:
                    row = replay(exe,model,frames,Path(td),args.compare_sharing and name=="after")
                if record["runs"]:
                    c.q.require(row["hashes"]==record["runs"][0]["hashes"],"Rendered output mismatch")
                print(preset,name,len(row["hashes"]),row["private_mib"],row["working_mib"],flush=True)
                record["runs"].append(dict(build=name,exe=c.q.digest(exe),**row))
            report[preset] = record
            c.q.save(ROOT/("sharing.json" if args.compare_sharing else "storage.json"),report)


if __name__ == "__main__":
    main()
