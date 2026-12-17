"""Matched local replay of released players. Retain timings and hashes only."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

from scripts import fidelity_control as c
from scripts.fidelity_control import q
from scripts.fidelity_player import split, validate_split
from scripts.run_universal_overlay import build_overlay

HOME = c.ROOT/"results"/"mode_history"
RELEASES = ("r4","r6","r7","r8")


def player(version):
    if version == "source":
        return build_overlay()
    suffix = "r9-glass" if version=="r9" else version
    folder, = (c.ROOT/"dist").glob(f"HexEn-Portable-*-{suffix}")
    rel = "bin/universal_hexagon_overlay.exe"
    exe = folder/rel
    q.require(q.digest(exe) == q.read(folder/"bin/BUILD_INFO.json")["binaries"][rel]["sha256"],
              "Archived player differs from its build record")
    return exe


def modes(presets, focus):
    for p in presets:
        key = p["id"]
        if not focus:
            yield key, key, {}
        elif not p["is_2x"]:
            grids = {"1x_384":["step"],"1x_448":["384","320"],
                     "1x_512":["step","384","320"],"1x_640":["step"]}
            for grid in grids.get(key, []):
                yield key+"/"+grid, key, dict(enabled=True,single=grid)
        else:
            for pair in ["first","balanced","dense","both","mixed","fast"]:
                if key.startswith("2x_320") or (pair not in ("first","both") and not key.startswith("2x_512")):
                    continue
                yield key+"/"+pair, key, dict(enabled=True,pair=pair)


def replay(exe, env, family, frames, reverse, focus, *, threads=8, selected=None, count=12, warm=4):
    bundle = c.bundle(family)
    presets = q.read(bundle/"unified_manifest.json")["presets"]
    items = list(modes(presets,focus))
    if selected:
        items = [item for item in items if item[0] in selected]
        q.require(len(items)==len(selected), "Missing or duplicate preset")
    sequence = [dict(in_bgra=str(frames[i % len(frames)]),out_bgra=os.devnull) for i in range(warm+count)]
    jobs = [dict(name=name,preset=pid,native_mode=True,boost=1.,temporal=.30,
                 temporal_reprojection=True,reset_temporal_per_frame=False,
                 foveation=config,frames=sequence) for name,pid,config in items]
    if reverse:
        jobs.reverse()
    with tempfile.TemporaryDirectory(dir=HOME) as folder:
        spec, report = Path(folder)/"jobs.json", Path(folder)/"report.json"
        q.save(spec,dict(jobs=jobs,report_json=str(report)))
        p = subprocess.run([exe,"--config",bundle,"--threads",str(threads),"--render-batch",spec],
                           cwd=c.ROOT,env=env,capture_output=True,timeout=600)
        if p.returncode:
            raise RuntimeError(str(p.stderr[-500:]))
        results = q.read(report)["jobs"]
    q.require([r["name"] for r in results]==[j["name"] for j in jobs],"Invalid job order")
    data = {}
    for r,j in zip(results,jobs):
        pid = j["preset"]
        work = r.get("working_preset",r["preset"])
        q.require(r["preset"]==pid and (work!=pid if focus else work==pid),f"Grid selection failed {j['name']} {work}")
        passes = 2 if pid.startswith("2x") else 1
        rows = r["frames"]
        q.require(len(rows)==warm+count and all(row["npu_calls"]==passes and row["qnn_ms"]>0 for row in rows),
                  "Unexpected reuse or missing inference")
        data[j["name"]] = dict(work=work,hashes=[row["out_fnv64"] for row in rows],
                                qnn=[row["qnn_ms"] for row in rows[warm:]],
                                compose=[row["compose_ms"] for row in rows[warm:] if "compose_ms" in row],
                                decode=[row["decode_and_history_ms"] for row in rows[warm:] if "decode_and_history_ms" in row],
                                processing=[row["processing_ms"] for row in rows[warm:] if "processing_ms" in row])
    return data


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--frames-list",type=Path,required=True)
    ap.add_argument("--set",choices=["history","source","focus"],required=True)
    args = ap.parse_args()
    HOME.mkdir(parents=True,exist_ok=True)
    data = split(args.frames_list)
    dataset = validate_split(data)
    frames = next(iter(data["validation"].values()))
    versions = RELEASES if args.set=="history" else ("source",)
    env = c.tools()[1]
    exes = {v:player(v) for v in versions}
    models = {f:q.digest(c.bundle(f)/"context/context.bin") for f in "ab"}
    with c.device():
        for idx in range(2):
            for version in (versions[::-1] if idx else versions):
                for family in ("ba" if idx else "ab"):
                    key = version if args.set!="focus" else "focus"
                    path = HOME/f"{key}-{family}-{idx}.json"
                    exe = exes[version]
                    identity = dict(player=q.digest(exe),dataset=dataset,model=models[family],script=q.digest(Path(__file__)))
                    if path.exists() and q.read(path)["identity"]==identity:
                        continue
                    print(key,family,idx,"starting",flush=True)
                    rows = replay(exe,env,family,frames,idx,args.set=="focus")
                    q.require(identity["player"]==q.digest(exe),"Player changed mid-run")
                    q.save(path,dict(identity=identity,rows=rows))
                    print(key,family,idx,len(rows),"OK",flush=True)


if __name__=="__main__":
    main()
