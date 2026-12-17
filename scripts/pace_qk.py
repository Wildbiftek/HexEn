"""Preserve C32 vectors and full row pitch while exposing independent normalization bands."""
import argparse
from concurrent.futures import ThreadPoolExecutor, as_completed
from pathlib import Path
import tempfile

from scripts import decoder_study, gap_graphs as g, gap_replay, dragonfly_study
from scripts.fidelity_control import q

HOME = dragonfly_study.HOME/"norm-bands"
ARMS = ("base", "half", "inner", "exit")


def split_norms(nodes, tensors, axes, mode):
    """Split only spatial height before padding, keeping each original quantizer."""
    q.require(mode in ("half","inner"), "Unknown normalization schedule")
    blocks = (set(range(1,5)) | set(range(66,70)) if mode=="half"
              else set(range(5,15)) | set(range(56,66)))
    planned = []
    sites = 0
    for op in nodes:
        name = op["name"]
        if op["type"]!="L2Norm" or not name.startswith("b") or int(name[1:3]) not in blocks:
            planned.append(op)
            continue
        src, = op["inputs"]
        dst, = op["outputs"]
        a,b = tensors[src],tensors[dst]
        q.require(name[3:6] in ("_qn","_kn") and a[6:] == b[6:] and
                  all(t[0] not in axes and t[1:4]==["0","16","0"] and t[6:8]==["4","1"]
                      and t[-2:]==["32","-"] for t in (a,b)) and
                  [p["value"] for p in op["params"] if p["name"]=="axis"]==[3],
                  "Expected per-head C32 unsigned normalization")
        h,w=map(int,a[8:10])
        q.require(h%4==0 and h>=16,"Need aligned spatial bands")
        # Two large pieces preserve the vector axis and the complete row.
        mid=((h//2+4)//8)*8
        chunks=[]
        for i,(lo,hi) in enumerate(((0,mid),(mid,h))):
            pair=[]
            for tag,t in (("input",a),("norm",b)):
                pair.append(len(tensors))
                tensors.append([f"{name}_{tag}{i}", *t[1:8],str(hi-lo),*t[9:]])
            raw,norm=pair
            param=dict(name="ranges",shape=[4,3],kind="tensor_i32",
                       values=[0,1,1,lo,hi,1,0,w,1,0,32,1])
            planned.append(dict(name=tensors[raw][0],type="StridedSlice",inputs=[src],
                                outputs=[raw],params=[param]))
            planned.append(dict(op,name=tensors[norm][0],inputs=[raw],outputs=[norm]))
            chunks.append(norm)
        planned.append(dict(name=name,type="Concat",inputs=chunks,outputs=[dst],
                            params=[dict(name="axis",value=1,kind="uint")]))
        sites+=1
    q.require(sites and len(planned)<8000,"Invalid normalization budget")
    nodes[:]=planned
    return sites


def build(height, mode, src, config, sdk):
    exe,env,lib=sdk
    cfg=dict(config,graphs=[],bench_chains=[])
    proto,=config["graphs"]
    q.require(proto["graph_options"]==dict(opt_level=3,dlbc=True),"Expected O3 and DLBC")
    meta=dict(arm=mode, source=g.c.graph_key(src),config=config,runtime=g.c.identity(exe,lib),
              code=[q.digest(Path(f)) for f in (__file__,g.__file__)])
    key=g.c.key(meta)
    parent=HOME/str(height)/mode
    dest=parent/key[:20]
    if g.c.ready(dest,key):
        return dest
    parent.mkdir(parents=True,exist_ok=True)
    nodes,ts=q.load_graph(src)
    axes=q.read(src/"axis_scales.json")
    if mode in ("inner","half"):
        sites=split_norms(nodes,ts,axes,mode)
        q.require(sites==(16 if mode=="half" else 128),"Unexpected normalization count")
    stages=g.segment(nodes,ts,(69,) if mode=="exit" else ())
    with tempfile.TemporaryDirectory(dir=parent) as tmp:
        folder=Path(tmp)
        info={}
        for i,(ops,roles) in enumerate(stages):
            name=f"part{i}" if mode=="exit" else proto["name"]
            q.require(len(ops)<8000,"O3 node limit")
            cfg["graphs"].append(dict(proto,graph="graphs/"+name,name=name))
            info[name]=g.emit(src,folder/"graphs"/name,ops,ts,roles,axes)
        print("Building",height,mode,[s["nodes"] for s in info.values()],flush=True)
        q.save(folder/"session.json",cfg)
        q.save(folder/"contract.json",dict(meta=meta,stages=info))
        try:
            receipt=g.c.compile_context(folder,cfg,exe,env,timeout=2700)
        except Exception:
            (parent/"error.log").write_bytes((folder/"compile.log").read_bytes())
            raise
        q.save(folder/"receipt.json",dict(key=key,session_sha=q.digest(folder/"session.json"),**receipt))
        dest.mkdir()
        for path in folder.iterdir():
            path.rename(dest/path.name)
    print("Ready",height,mode,dest.name,flush=True)
    return dest


def main():
    ap=argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--jobs",type=int,choices=range(1,9),default=3)
    ap.add_argument("--compile-only",action="store_true")
    ap.add_argument("--frames-list",type=Path,default=g.c.ROOT/"results/npu_main/unique.txt")
    args=ap.parse_args()
    sdk=g.c.tools()
    heights=(256,288)
    source={h:decoder_study.source(h) for h in heights}
    groups={h:{"stock":source[h][0]} for h in heights}
    with ThreadPoolExecutor(args.jobs) as pool:
        jobs={pool.submit(build,h,m,source[h][1],q.read(source[h][0]/"session.json"),sdk):(h,m)
              for m in ARMS for h in heights}
        for job in as_completed(jobs):
            h,m=jobs[job]
            groups[h][m]=job.result()
    if args.compile_only:
        return
    frames=dragonfly_study._validation_frames(args.frames_list)
    for h in heights:
        homes={m:groups[h][m] for m in ("stock",*ARMS)}
        record=gap_replay.compare_contexts(h,homes,frames,32,6,HOME/"timing")
        rows=dragonfly_study.score_tournament(record,homes)
        stock=dragonfly_study.score_tournament(record,homes,"stock")
        for m,row in rows.items():
            row["vs_retained"]=stock[m]["decision"]
            print(h,m,row["median_ms"],row["p95_ms"],row["spill_MiB"],row["exact"],row["decision"],flush=True)
        q.save(HOME/"timing"/record["key"][:20]/"comparison.json",rows)


if __name__=="__main__":
    main()
