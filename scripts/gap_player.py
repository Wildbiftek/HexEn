"""Check an isolated partition through normal player composition. Do not install or package it."""
from pathlib import Path
import argparse
import shutil
import tempfile

from scripts import gap_graphs as graphs, fidelity_player as player
from scripts.fidelity_control import q, key, graph_key


def manifest(base,mode,parts):
    m=q.read(base/"unified_manifest.json")
    slot,=m["graphs"]
    q.require(slot["name"]=="g_640" and m["preset"]=="preset-a","Only A640 supports a player trial")
    slot.pop("partition_plan", None)
    slot.update(partition_graphs=parts,schedule="partition-"+mode)
    return m


def stage(mode):
    base,src=graphs.source(360)
    source=graphs.path(360,mode)
    q.require(source is not None,"Missing partition compile receipt")
    cfg=q.read(source/"session.json")
    q.require(q.read(source/"contract.json")["meta"]["base"]==graph_key(src),"Stale parent")
    parts=[p["name"] for p in cfg["graphs"]]
    q.require(len(parts)>1 and all(s["graph_options"]["opt_level"]==2 for s in cfg["graphs"]),"Wrong profile")
    meta=manifest(base,mode,parts)
    k=key([meta,cfg,q.read(source/"receipt.json"),q.digest(base/"weights_g_640.bin")])
    root=graphs.ROOT/"player"/k[:20]
    d=root/"bundle"
    root.mkdir(exist_ok=True,parents=True)
    if not d.exists():
        with tempfile.TemporaryDirectory(dir=root) as tmp:
            bundle=Path(tmp)/"context-trial"
            (bundle/"context").mkdir(parents=True)
            for p in ("weights_g_640.bin","cpu_front_back_weights.bin"):
                shutil.copyfile(base/p,bundle/p)
            for p in ("context/context.bin","session.json","compile.json"):
                shutil.copyfile(source/p,bundle/p)
            q.save(bundle/"unified_manifest.json",meta)
            bundle.rename(d)
    q.require(q.digest(d/"context/context.bin")==q.digest(source/"context/context.bin")
              and q.read(d/"unified_manifest.json")==meta,"Invalid staged context")
    return d


def compare(mode,data,split="validation"):
    candidate=stage(mode)
    for scene,frames in data[split].items():
        r=player.compare("a",640,candidate,frames,candidate.parent/split/scene,scene=scene,
                         private_crops=False,gameplay=True)
        print(mode,scene,r["screen"],r["raw_mismatch"],r["image_mismatch"],flush=True)
        q.require(r["exact"] and r["screen"]=="byte-matched","Player output changed")


if __name__=="__main__":
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("--frames-list",type=Path,required=True)
    p.add_argument("modes",nargs="+")
    args=p.parse_args()
    data=player.split(args.frames_list)
    player.validate_split(data)
    for mode in args.modes:
        compare(mode,data)
