"""Probe one signed HTP normalization for adjacent query and key vectors.

Only reads the graph's activation descriptors. No model weights are copied.
The packed graph requires one contiguous, losslessly centered Q/K input.
"""
import argparse
from pathlib import Path
import statistics
import tempfile

import numpy as np

from scripts import fidelity_control as fc, v81_norm_probe as probe
from scripts.tune_npu_strips import ROOT, invoke, load_graph, read, require, save


def pairs(path):
    nodes, tensors = load_graph(path)
    yield from compatible_sites(nodes, tensors)


def compatible_sites(nodes, tensors):
    by_name = {n["name"]: n for n in nodes}
    for q in nodes:
        if not q["name"].endswith("_qn4") or q["type"] != "L2Norm":
            continue
        tag = q["name"][:-4]
        k = by_name[tag + "_kn4"]
        a, b = [tensors[n["inputs"][0]] for n in (q, k)]
        y, z = [tensors[n["outputs"][0]] for n in (q, k)]
        require(a[6:] == b[6:] == y[6:] == z[6:] and a[6:8] == ["4", "1"] and a[-2:] == ["32", "-"]
                and all(t[1:4] == ["0", "16", "0"] and float(t[4]) > 0 for t in (a,b,y,z))
                and y[4:6] == z[4:6] and k["type"] == "L2Norm" and q["params"] == k["params"]
                and {p["name"]:p["value"] for p in q["params"]} == {"axis":3,"epsilon":1e-6},
                f"Incompatible normalization at {tag}")
        yield tag, a, b, y


def fuse(nodes, ts, unit):
    """Research only. Preserve both projections and normalize complete heads once.

    A physical scale ratio applied to K produces a unit multiplier in code
    space. Different zero points could saturate after rebasing, so skip them.
    """
    by_name={op["name"]:op for op in nodes}
    sites=[tag for tag,a,b,y in compatible_sites(nodes,ts) if a[5]==b[5]]
    require(sites, "No joint U16 normalization with a common zero point")
    changes={}
    for tag in sites:
        qn,kn=(by_name[tag+"_"+side+"n4"] for side in "qk")
        qi,ki=qn["inputs"][0],kn["inputs"][0]
        qo,ko=qn["outputs"][0],kn["outputs"][0]
        restore=by_name[tag+"_qnr"]
        require(restore["type"]=="Reshape" and restore["inputs"]==[qo] and
                by_name[tag+"_k4r"]["outputs"]==[ki], "Unexpected normalization view")
        rows=int(ts[qi][8])
        gain,scaled,joint,result=range(len(ts),len(ts)+4)
        ratio=float(ts[qi][4])/float(ts[ki][4])
        ts.append([tag+"_gain","3","16","0",str(ratio/32768),"0","4","1","1","1","32",str(unit)])
        for src,suffix,factor in ((qi,"codes",1),(qi,"stack",2),(qo,"both",2)):
            tensor=ts[src].copy()
            tensor[0],tensor[8]=tag+"_"+suffix,str(rows*factor)
            ts.append(tensor)
        changes[qn["name"]]=[]
        changes[restore["name"]]=[]
        changes[kn["name"]]=[
            dict(name=tag+"_codes", type="ElementWiseMultiply",inputs=[ki,gain],outputs=[scaled],params=[]),
            dict(name=tag+"_stack",type="Concat",inputs=[qi,scaled],outputs=[joint],
                 params=[dict(name="axis",kind="uint",value=1)]),
            dict(qn,name=tag+"_both",inputs=[joint],outputs=[result]),
            dict(name=tag+"_unstack",type="Split",inputs=[result],outputs=[qo,ko],
                 params=[dict(name="axis",kind="uint",value=1),
                         dict(name="split_index",kind="tensor_u32",shape=[1],values=[rows])]),
            restore]
    nodes[:]=[op for node in nodes for op in changes.get(node["name"],[node])]
    return {"merged_pairs":sites}


def pack(q, k, q_zero, k_zero):
    """Return None on overflow. Saturation would alter the direction of a vector."""
    require(q.shape == k.shape and q.ndim == 2 and q.shape[1] == 32
            and q.dtype == k.dtype == np.uint16, "Expected matching U16 vectors")
    joined = np.empty((2*len(q), 32), dtype="<u2")
    for dest, data, zero in ((joined[:len(q)], q, q_zero), (joined[len(q):], k, k_zero)):
        delta = 32768 - int(zero)
        if delta == 0:
            dest[:] = data
        else:
            if int(data.min()) + delta < 0 or int(data.max()) + delta > 65535:
                return None
            np.add(data, delta & 65535, out=dest, dtype=np.uint16)
    return joined


def inputs(n, zero, seed):
    rng = np.random.default_rng(seed)
    raw = rng.integers(-2048, 2049, (n,32), dtype=np.int32)
    raw[:32] = np.eye(32, dtype=np.int32)
    raw[32:64] = -raw[:32]
    raw[64] = 0
    raw[65:97] = np.arange(-16,16)
    raw[97:] *= rng.integers(1, 13, (n-97,1), dtype=np.int32)
    return np.clip(raw+zero, 0, 65535).astype("<u2")


def add_graph(cfg, home, name, src, dst, packed):
    rows, cols = map(int,src[8:10])
    nodes, ts = probe.graph(rows*(2 if packed else 1), cols)
    ts[0][4:6] = [src[4], "32768"] if packed else src[4:6]
    ts[1][4:6] = dst[4:6]
    require(probe.df.lint_graph(nodes,ts)["ok"], "Invalid U16 graph")
    path = home/"graphs"/name
    path.mkdir(parents=True)
    save(path/"graph.json", nodes)
    save(path/"axis_scales.json", {})
    (path/"tensors.txt").write_text("".join(" ".join(t)+"\n" for t in ts), encoding="ascii")
    cfg["graphs"].append(dict(name=name, graph="graphs/"+name, graph_options=dict(dlbc=True,opt_level=3)))


def study(width, work, sdk, rounds):
    exe, env, _ = sdk
    name = f"g_{width}"
    source = fc.bundle("a")/"graphs"/name
    cfg = fc.plan("a",width)
    cfg.update(graphs=[],bench_chains=[])
    sites = list(pairs(source))
    require(len(sites)==32, "Expected 32 Preset A Q/K pairs")
    # Use a packed graph for each distinct spatial shape and output encoding.
    grouped = {}
    tests = {}
    for i,(tag,q,k,y) in enumerate(sites):
        key = tuple(y[4:])
        if key not in grouped:
            grouped[key] = tag+"_pair"
            add_graph(cfg,work,grouped[key],q,y,True)
        graph = grouped[key]
        for side, desc in (("q",q),("k",k)):
            add_graph(cfg,work,tag+side,desc,y,False)
        cfg["bench_chains"].append([tag+"q",tag+"k"])
        count = int(q[8])*int(q[9])
        q0,k0 = int(q[5]),int(k[5])
        a,b = inputs(count,q0,12+2*i),inputs(count,k0,13+2*i)
        both = pack(a,b,q0,k0)
        require(both is not None, "Synthetic test outside common signed range")
        for slot, data in ((tag+"q",a),(tag+"k",b),(graph,both)):
            prefix = tag+"-"+slot
            io = work/("io_"+slot)
            io.mkdir(exist_ok=True)
            data.tofile(io/(prefix+".raw"))
            tests.setdefault(slot,[]).append({"in":prefix+".raw","out":prefix+".out"})
    save(work/"session.json",cfg)
    invoke(exe,work,["--compile-multi"],work/"compile.log",env)
    for slot, frames in tests.items():
        save(work/("io_"+slot)/"manifest.json",{"frames":frames})
    invoke(exe,work,["--infer-all"],work/"infer.log",env)
    rows = []
    for tag,q,k,y in sites:
        graph = grouped[tuple(y[4:])]
        def result(slot):
            return np.fromfile(work/("io_"+slot)/(tag+"-"+slot+".out"),dtype="<u2").astype(np.int32)
        reference = np.concatenate((result(tag+"q"),result(tag+"k")))
        actual = result(graph)
        require(reference.size == actual.size == 64*int(q[8])*int(q[9]),"Missing normalization results")
        delta = np.abs(reference-actual)
        rows.append(dict(tag=tag, packed=graph, values=int(actual.size), common_zero=q[5]==k[5],
                         mismatches=int(np.count_nonzero(delta)), max_lsb=int(delta.max())))
    for _ in range(rounds):
        invoke(exe,work,["--bench-multi","64"],work/"timing.log",env)
        bench = read(work/"bench.json")
        require(bench["zero_copy_ion"] and bench["fixed_power_applied"], "Unconfirmed power/ION")
        for row in rows:
            tag = row["tag"]
            before = bench["chains"][tag+"q->"+tag+"k"]["total_ms"]["median"]
            after = bench["graphs"][row["packed"]]["qnn_ms"]["median"]
            row.setdefault("isolated_us",[]).append([before*1000,after*1000])
    return rows


def main():
    ap=argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--rounds",type=int,default=3)
    args=ap.parse_args()
    require(args.rounds>0,"Expected a positive number of rounds")
    out=ROOT/"results"/"fused_qk_norm"
    out.mkdir(parents=True,exist_ok=True)
    with fc.device():
        sdk=fc.tools()
        for width in (448,512):
            with tempfile.TemporaryDirectory(dir=out) as td:
                rows=study(width,Path(td),sdk,args.rounds)
            save(out/f"a{width}.json",rows)
            print(width, sum(r["values"] for r in rows),sum(r["mismatches"] for r in rows),
                  "mismatches, median separate / packed us",
                  [round(statistics.median(t[i] for r in rows for t in r["isolated_us"]),2)
                   for i in (0,1)],flush=True)
    require(all(not r["mismatches"] for width in (448,512) for r in read(out/f"a{width}.json")),
            "Reject non-exact normalization")


if __name__=="__main__":
    main()
