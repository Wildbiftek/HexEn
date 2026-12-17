"""Screen C32 L2 layouts at a fixed raw boundary, with no change to installed graphs."""
from pathlib import Path
from statistics import median
import argparse
import tempfile

import numpy as np

from scripts import gap_graphs as g, v81_profile
from scripts.npu_ffn import shape
from scripts.profile_npu_attention import infer
from scripts.fidelity_control import q

SITES = ("b00_qn0","b05_qn0","b09_qn0","b70_qn0","b70_kn0")


def shapes(x,y):
    b,h,w,c = shape(x)
    q.require((b,c)==(1,32) and shape(x)==shape(y) and x[2:4]==y[2:4]==["16","0"] and
              w%4==0 and h%2==0,"Expected batch-one 32-channel U16")
    return [(h,w),(2*h,w//2),(4*h,w//4),(h//2,w*2)]


def probes(x):
    """Interleave exact zero, nearly zero, rails and isolated nonzero channels."""
    z = int(x[5])
    q.require(1 < z < 65534,"Expected interior zero point")
    rng = np.random.default_rng(3108)
    count = int(np.prod(shape(x))) // 32
    uniform = rng.integers(0,65536,size=(count,32),dtype="<u2")
    edge = rng.integers(z-1,z+2,size=(count,32),dtype="<u2")
    edge[::4] = z
    edge[1::4,::2] = 0
    edge[1::4,1::2] = 65535
    edge[2::4] = z
    for i in range(2,count,4):
        edge[i,(i//4)%32] = z+1
    return uniform,edge


def study(height,runs,rounds):
    stock,src = g.source(height)
    root = v81_profile.HOME/"decoder"/"micro"
    root.mkdir(exist_ok=True,parents=True)
    home = Path(tempfile.mkdtemp(dir=root,prefix=f"{height}-"))
    ns,ts = q.load_graph(src)
    named = {op["name"]:op for op in ns}
    axes = q.read(src/"axis_scales.json")
    cfg = q.read(stock/"session.json")
    proto, = cfg["graphs"]
    cfg["graphs"] = []
    cases = {}
    for site in SITES:
        op = named[site]
        q.require(op["type"] == "L2Norm" and op["params"] == [
            dict(name="axis",kind="uint",value=3),dict(name="epsilon",kind="float",value=1e-6)],
            "Unexpected norm")
        a, = op["inputs"]
        b, = op["outputs"]
        q.require(all(ts[i][0] not in axes for i in (a,b)), "Per-axis operand")
        for i,(h,w) in enumerate(shapes(ts[a],ts[b])):
            name = f"{site}_layout{i}"
            path = "graphs/" + name
            case = ts.copy()
            for tid in (a,b):
                case[tid] = ts[tid].copy()
                case[tid][8:10] = [str(h),str(w)]
            g.emit(src,home/path,[op],case,{a:"1",b:"2"},axes)
            cfg["graphs"].append(dict(proto,name=name,graph=path))
            cases[name] = dict(site=site,h=h,w=w,ref=site+"_layout0",timings=[])
    q.save(home/"session.json",cfg)
    exe,env,lib = g.c.tools()
    receipt = g.c.compile_context(home,cfg,exe,env,timeout=300)
    print(home,flush=True)
    with tempfile.TemporaryDirectory(dir=home) as tmp:
        work = Path(tmp)
        for site in SITES:
            x = ts[named[site]["inputs"][0]]
            paths = [work/"random.raw",work/"edges.raw"]
            for data,path in zip(probes(x),paths):
                data.tofile(path)
            for name,row in cases.items():
                if row["site"] != site:
                    continue
                outputs = infer(exe,env,home,name,paths,work/name,home)
                q.require(all(p.stat().st_size == paths[0].stat().st_size for p in outputs),"Short result")
                row["hashes"] = [q.digest(p) for p in outputs]
    for index in range(rounds):
        q.invoke(exe,home,["--bench-multi",str(runs)],home/f"timing{index}.log",env)
        report = q.read(home/"bench.json")
        q.require(report["zero_copy_ion"] and report["fixed_power_applied"] and report["runs"]==runs,
                  "Unconfirmed measurement settings")
        for name,row in cases.items():
            trial = report["graphs"][name]
            row["hashes"].append(trial["out_sha256"])
            row["timings"].append(trial["qnn_ms"])
    for name,row in cases.items():
        ref = cases[row["ref"]]
        row["exact"] = row["hashes"] == ref["hashes"] and len(set(row["hashes"][2:])) == 1
        row["ms"] = median(r["median"] for r in row["timings"])
        row["p95"] = median(r["p95"] for r in row["timings"])
        row["gain"] = 100*(1-row["ms"]/ref["ms"])
        print(height,name,row["w"],round(row["ms"],4),round(row["gain"],2),row["exact"],flush=True)
    q.save(home/"results.json",dict(height=height,runs=runs,rounds=rounds,receipt=receipt,
        code=q.digest(Path(__file__)),source=g.c.graph_key(src),runtime=g.c.identity(exe,lib),cases=cases))


if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runs",type=int,default=64)
    parser.add_argument("--rounds",type=int,default=4)
    args=parser.parse_args()
    q.require(20<=args.runs<=1000 and 4<=args.rounds<=12,"Out of range")
    with g.c.device():
        for height in (256,288):
            study(height,args.runs,args.rounds)
