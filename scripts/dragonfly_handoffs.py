"""Measure exact cross-stage handoffs on private Preset B O3 controls."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from copy import deepcopy
from pathlib import Path
import tempfile

from scripts import dragonfly_study as study, gap_graphs as g
from scripts.fidelity_control import q

HOME = study.HOME/"handoffs"
CUTS = {"base": (), "exit": (29,), "wide": (0,29), "compact": ("m30_skc",29)}


def split(ns, ts, mode):
    """Consume b00_end in its producer stage and publish only the two downstream operands."""
    q.require(mode in CUTS, "Unknown partition")
    index = {op["name"]:op for op in ns}
    end, = index["b00_end"]["outputs"]
    pool, convert = index["pool0_pool"], index["m30_skc"]
    q.require(pool["type"] == "PoolAvg2d" and convert["type"] == "Convert"
              and pool["inputs"] == convert["inputs"] == [end]
              and [n for n in ns if end in n["inputs"]] == [pool,convert], "Unexpected skip consumers")
    narrow, = convert["outputs"]
    q.require(ts[end][2:4] == ["16","0"] and ts[narrow][2:4] == ["8","0"]
              and ts[end][7:] == ts[narrow][7:], "Expected existing U16 to U8 shortcut")
    if mode == "compact":
        ns.remove(convert)
        ns.insert(ns.index(pool)+1,convert)
    parts = g.segment(ns,ts,CUTS[mode])
    if mode == "compact":
        q.require({i for i,role in parts[0][1].items() if role=="2"} ==
                  {narrow,*pool["outputs"]}, "Unexpected materialization")
    return parts


def build(target, ref, mode, tools, dry):
    cfg = q.read(ref/"session.json")
    proto, = cfg["graphs"]
    q.require(cfg["preset"]=="preset-b" and proto["name"] == "g_"+target[1:]
              and proto["graph_options"]["opt_level"]==3 and proto["graph_options"]["dlbc"],
              "Need Preset B O3 with DLBC")
    src = ref/proto["graph"]
    ns,ts = q.load_graph(src)
    parts = split(ns,ts,mode)
    exe,env,lib = tools if not dry else (None,None,None)
    meta = dict(target=target,mode=mode,base=study.control.graph_key(src),
                session=q.digest(ref/"session.json"),runtime=None if dry else study.control.identity(exe,lib),
                code=[q.digest(Path(p)) for p in (__file__,g.__file__)])
    key = study.control.key(meta)
    parent = HOME/target/mode
    parent.mkdir(parents=True,exist_ok=True)
    dest = parent/key[:20]
    if not dry and study.control.ready(dest,key):
        q.require(q.read(dest/"contract.json")["meta"]==meta,"Changed build metadata")
        return dest
    with tempfile.TemporaryDirectory(dir=parent) as td:
        folder = Path(td)
        stages = {}
        cfg.update(graphs=[],bench_chains=[])
        axes = q.read(src/"axis_scales.json")
        for k,(ops,roles) in enumerate(parts):
            q.require(len(ops)<8000, "O3 node budget")
            name = f"part{k}" if len(parts)>1 else proto["name"]
            entry = dict(deepcopy(proto),name=name,graph="graphs/"+name)
            stages[name] = g.emit(src,folder/entry["graph"],ops,ts,roles,axes)
            cfg["graphs"].append(entry)
        edges = [n["outputs"] for n in list(stages.values())[:-1]]
        registered = sum(sum(edge.values()) for edge in edges)
        print(target,mode,[s["nodes"] for s in stages.values()],edges,registered,flush=True)
        if dry:
            return
        q.save(folder/"session.json",cfg)
        q.save(folder/"contract.json",dict(meta=meta,stages=stages,registered=registered))
        try:
            receipt = study.control.compile_context(folder,cfg,exe,env,timeout=2400)
        except Exception:
            if (folder/"compile.log").exists():
                (parent/"error.log").write_bytes((folder/"compile.log").read_bytes())
            raise
        q.save(folder/"receipt.json",dict(key=key,session_sha=q.digest(folder/"session.json"),**receipt))
        dest.mkdir()
        for p in folder.iterdir():
            p.rename(dest/p.name)
    print("Ready",target,mode,dest.name,flush=True)
    return dest


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("target",choices=("b512","b640"))
    ap.add_argument("--jobs",type=int,choices=range(1,5),default=3)
    ap.add_argument("--frames-list",type=Path,default=study.ROOT/"results/npu_main/unique.txt")
    ap.add_argument("--dry-run",action="store_true")
    args = ap.parse_args()
    label = args.target+"-o3"
    ref = study.cliff.control(label)
    q.require(ref is not None,"Missing reference")
    if args.dry_run:
        for mode in CUTS:
            build(args.target,ref,mode,None,True)
        return
    frames = study._validation_frames(args.frames_list)
    homes = {"stock":ref}
    with study.control.device(), ThreadPoolExecutor(args.jobs) as pool:
        tools = study.control.tools()
        jobs = {m:pool.submit(build,args.target,ref,m,tools,False) for m in CUTS}
        for m,job in jobs.items():
            homes[m] = job.result()
    out = HOME/args.target/"timing"
    record = study.compare_control_contexts(label,homes,frames,32,6,out)
    scores = study.score_tournament(record,homes)
    retained = study.score_tournament(record,homes,"stock")
    for name,row in scores.items():
        row["registered_bytes"] = 0 if name=="stock" else q.read(homes[name]/"contract.json")["registered"]
        row["vs_retained"] = retained[name]["decision"]
        print(name,row["median_ms"],row["p95_ms"],row["spill_MiB"],row["exact"],row["decision"],flush=True)
    folder = out/record["key"][:20]
    q.save(folder/"comparison.json",scores)
    print(folder,flush=True)


if __name__=="__main__":
    main()
