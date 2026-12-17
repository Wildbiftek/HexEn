"""Matched single-graph experiments for Preset A. No installation or staging."""
import argparse
from concurrent.futures import ThreadPoolExecutor, as_completed
from contextlib import ExitStack
from pathlib import Path
import tempfile

from scripts import decoder_bands as decoder, decoder_heads, gap_graphs as g, gap_replay, v81_profile
from scripts.fidelity_control import q
from scripts.qk_results import decide

HOME = v81_profile.HOME / "decoder"
HEAD_MODES = ("group","pack","mid","deep","middeep","wide")
CONTROLS = {328: "inner10", 256: "grid_whole_200004", 288: "stock"}


def source(height):
    stock, graph = g.source(height)
    label = CONTROLS[height]
    if label == "stock":
        return stock, graph
    prior = g.path(height, label)
    q.require(prior is not None, "Missing control " + label)
    meta = q.read(prior/"contract.json")["meta"]
    q.require(meta["base"] == g.c.graph_key(graph) and meta["mode"] == label and not meta["cuts"]
              and q.read(stock/"session.json") == q.read(prior/"session.json"), "Stale source")
    src = prior/"graphs"/graph.name
    # Reproduce the strip plan against the original calibrated export.
    if height == 328:
        ns,ts = q.load_graph(graph)
        q.apply_plan(ns,ts,{f"b{i:02}": 10 for i in (1,2,3,4,66,67,68,69)},graph)
    else:
        from scripts import gap_grid
        model = gap_grid.Graph(graph)
        gap_grid.retune(model,[2,0,0,0,0,4])
        ns,ts = model.nodes,model.ts
    (ops,roles), = g.segment(ns,ts,())
    with tempfile.TemporaryDirectory(dir=src.parent.parent) as td:
        test = Path(td)/src.name
        g.emit(graph,test,ops,ts,roles,q.read(graph/"axis_scales.json"))
        # Retained A448 may bind identical files from the original full ladder.
        expected, actual = q.load_graph(test), q.load_graph(src)
        q.require(expected[0] == actual[0] and len(expected[1]) == len(actual[1]) and
                  q.read(test/"axis_scales.json") == q.read(src/"axis_scales.json"), "Changed reference graph")
        for a,b in zip(expected[1],actual[1]):
            q.require(a[:-1] == b[:-1] and (a[-1] == "-") == (b[-1] == "-"), "Changed tensor contract")
            if a[-1] != "-":
                q.require(q.digest(test/a[-1]) == q.digest(src/b[-1]), "Changed constant")
    return prior, src


def emit(src, dst, mode):
    ns, ts = q.load_graph(src)
    axes = q.read(src/"axis_scales.json")
    if mode in HEAD_MODES:
        decoder_heads.apply(ns,ts,axes,mode)
    elif mode != "base":
        decoder.transform(ns, ts, axes, mode)
    (ops, roles), = g.segment(ns, ts, ())
    q.require(len(ops) < 8000, "Node limit")
    stage = g.emit(src,dst,ops,ts,roles,axes)
    q.require(stage["inputs"].keys() == {"b0_in"} and stage["outputs"].keys() == {"b70_end"},
              "Changed graph boundary")
    return stage


def build(height, src, cfg, mode, sdk):
    exe, env, lib = sdk
    meta = dict(version=1, height=height, mode=mode, source=g.c.graph_key(src), session=cfg,
                runtime=g.c.identity(exe,lib), code=[q.digest(Path(s)) for s in
                    (decoder.__file__,g.__file__)])
    if mode in HEAD_MODES:
        meta["interior"] = [q.digest(Path(m.__file__)) for m in (decoder_heads,decoder_heads.npu_norm)]
    key = g.c.key(meta)
    parent = HOME / str(height) / mode
    parent.mkdir(parents=True, exist_ok=True)
    folder = parent/key[:20]
    entry, = cfg["graphs"]
    graph = entry["graph"]
    q.require(graph == "graphs/"+src.name, "Invalid graph path")
    with tempfile.TemporaryDirectory(dir=parent) as td:
        trial = Path(td)
        stage = emit(src,trial/graph,mode)
        if g.c.ready(folder,key):
            q.require(q.read(folder/"build.json") == meta and
                      g.c.graph_key(folder/graph) == g.c.graph_key(trial/graph), "Changed cache")
        else:
            q.require(not folder.exists(), "Incomplete or modified bundle")
            q.save(trial/"build.json",meta)
            q.save(trial/"session.json",cfg)
            print("Compile",height,mode,stage["nodes"],flush=True)
            receipt = g.c.compile_context(trial,cfg,exe,env,timeout=2400)
            q.save(trial/"receipt.json",dict(key=key,session_sha=q.digest(trial/"session.json"),**receipt))
            folder.mkdir()
            for item in trial.iterdir():
                item.rename(folder/item.name)
    q.save(parent/"index.json",dict(key=key))
    print("Ready",height,mode,folder.name,flush=True)
    return folder


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("height",choices=["realtime", *map(str,CONTROLS)],
                        help="Padded height or realtime for both A448 and A512")
    parser.add_argument("modes",nargs="+")
    parser.add_argument("--frames-list",type=Path)
    parser.add_argument("--jobs",type=int,choices=range(1,5),default=4)
    parser.add_argument("--calls",type=int,default=24)
    parser.add_argument("--rounds",type=int,default=4)
    parser.add_argument("--dry-run",action="store_true")
    parser.add_argument("--compile-only",action="store_true")
    args = parser.parse_args()
    heights = (256,288) if args.height == "realtime" else (int(args.height),)
    if args.modes == ["interior"]:
        q.require(args.height=="realtime","The measured interior sweep uses A448 and A512")
        args.modes = ["mid","middeep","deep","wide"]
        selected = {256:["base","mid","deep","middeep"],288:["base","mid","wide","middeep"]}
    else:
        selected = {h:["base",*args.modes] for h in heights}
    labels = ["base", *args.modes]
    q.require(len(set(labels)) == len(labels) <= 9, "Duplicate or excessive variants")
    for mode in args.modes:
        if mode in HEAD_MODES:
            continue
        tokens = mode.split("+")
        q.require(len(set(tokens)) == len(tokens) and set(tokens) <= {"scale","qkv","head"}, "Bad trial")
    inputs = {h:source(h) for h in heights}
    if not (args.dry_run or args.compile_only):
        q.require(args.frames_list and 20 <= args.calls <= 1000 and args.rounds >= 4 and not args.rounds%2,
                  "Use validation frames and at least four matched rounds")
        scenes = gap_replay.player.split(args.frames_list)
        gap_replay.player.validate_split(scenes)
        frames = [p for v in scenes["validation"].values() for p in v][:4]
        q.require(len(frames) == 4, "Missing validation frames")
    if args.dry_run:
        for h,(_,src) in inputs.items():
            for m in selected[h]:
                with tempfile.TemporaryDirectory() as td:
                    print(h,m,emit(src,Path(td)/"test",m)["nodes"])
        return
    homes = {h:{} for h in heights}
    failed = []
    with g.c.device(), ExitStack() as stack:
        sdk = g.c.tools()
        jobs = {}
        for h,(retained,src) in inputs.items():
            cfg = q.read(retained/"session.json")
            # Bound simultaneous large A512 finalizations independently of A448.
            count = min(args.jobs,3) if len(heights)>1 else args.jobs
            pool = stack.enter_context(ThreadPoolExecutor(count))
            for m in selected[h]:
                jobs[pool.submit(build,h,src,cfg,m,sdk)] = (h,m)
        for job in as_completed(jobs):
            h,m = jobs[job]
            try:
                homes[h][m] = job.result()
            except (ValueError, OSError, RuntimeError, TimeoutError) as error:
                failed.append((h,m))
                print("Build failed",h,m,error,flush=True)
    if not args.compile_only:
        for h,(retained,_) in inputs.items():
            if "base" in homes[h] and len(homes[h])>1:
                ordered = {m:homes[h][m] for m in selected[h] if m in homes[h]}
                run(h,retained,ordered,frames,args.calls,args.rounds)
    q.require(not failed, f"Unfinished decoder trials {failed}")


def run(height,retained,homes,frames,calls,rounds):
    group = {"stock":retained, **homes}
    result = gap_replay.compare_contexts(height,group,frames,calls,rounds,HOME/"timing")
    def samples(m):
        return [s["total"] for s in result["samples"][m]]
    def spill(m):
        htp, = q.read(group[m]/"compile.json")["compiled_htp"].values()
        return htp["spill_fill_buffer_bytes"]
    q.require(result["arms"]["base"]["exact"], "Fresh control differs")
    rows = {}
    for m in group:
        row = decide(samples("base"),samples(m),spill("base"),spill(m),result["arms"][m]["exact"])
        if m in ("stock","base"):
            row["decision"] = "retained" if m == "stock" else "matched control"
        rows[m] = row
        print(height,m,round(row["median_ms"],3),round(row["p95_ms"],3),row["spill_MiB"],
              row["decision"],flush=True)
    folder = HOME/"timing"/result["key"][:20]
    q.save(folder/"comparison.json",rows)
    print(folder,flush=True)


if __name__ == "__main__":
    main()
