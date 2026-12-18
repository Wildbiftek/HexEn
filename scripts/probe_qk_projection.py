"""Screen paired U16 normalization inside projection subgraphs. Never installs graphs."""
from copy import deepcopy
from pathlib import Path
import tempfile
import os

import numpy as np

from scripts import dragonfly_v81 as df, fidelity_control as fc, gap_graphs
from scripts.fused_qk_norm import pairs
from scripts.tune_npu_strips import ROOT, invoke, load_graph, read, require, save


def subgraph(by_name, tensors, axes, tag, mode, unit_path=None):
    """One feature input, separate Q/K projections and interleaved normalized heads out."""
    conv = [deepcopy(by_name[tag+"_"+side+"_c"]) for side in "qk"]
    views = [deepcopy(by_name[tag+"_"+side+"4r"]) for side in "qk"]
    norms = [deepcopy(by_name[tag+"_"+side+"n4"]) for side in "qk"]
    source = conv[0]["inputs"][0]
    require(source == conv[1]["inputs"][0], "Projections must share the feature input")
    ids = {i for op in conv+views+norms for i in op["inputs"]+op["outputs"]}
    ts = {i:tensors[i].copy() for i in ids}
    ax = {t[0]:deepcopy(axes[t[0]]) for t in ts.values() if t[0] in axes}
    qi, ki = (op["outputs"][0] for op in views)
    qo, ko = (op["outputs"][0] for op in norms)
    require(ts[qi][5:] == ts[ki][5:] and ts[qo][4:] == ts[ko][4:], "Incompatible pair")
    result, joint, tmp = len(tensors),len(tensors)+1,len(tensors)+2
    heads=int(ts[qo][9])
    ts[result]=ts[qo].copy()
    ts[result][0],ts[result][9]=tag+"_out",str(2*heads)
    ops=conv+views
    if mode=="control":
        ops+=norms
    else:
        require(mode in ("scale","view","cast","unit"),"Unknown projection trial")
        # Test whether the compiler can preserve K codes across a change
        # in physical units. The output gate rejects even a one-code error.
        if mode=="scale":
            ratio=float(ts[qi][4])/float(ts[ki][4])
            for tid in conv[1]["inputs"][1:]:
                tensor=ts[tid]
                tensor[4]=str(float(tensor[4])*ratio)
                enc=ax[tensor[0]]
                enc["scales"]=[s*ratio for s in enc["scales"]]
            ts[conv[1]["outputs"][0]][4]=ts[qi][4]
        if mode in ("cast","unit"):
            cast=tmp+1
            ts[cast]=ts[ki].copy()
            ts[cast][0]=tag+"_codes"
            if mode=="unit":
                # Preserve integer K codes via an exactly unit quantized multiplier.
                unit=tmp+2
                ratio=float(ts[qi][4])/float(ts[ki][4])
                ts[unit]=[tag+"_gain","3","16","0",str(ratio/32768),"0","4","1","1","1","32",unit_path]
                ops.append(dict(name=tag+"_codes",type="ElementWiseMultiply",inputs=[ki,unit],outputs=[cast],params=[]))
            else:
                ops.append(dict(name=tag+"_codes",type="Cast",inputs=[ki],outputs=[cast],params=[]))
            ki=cast
        ts[ki][4]=ts[qi][4]
        rows=int(ts[qi][8])
        for tid,src,suffix in ((joint,qi,"stack"),(tmp,qo,"both")):
            ts[tid]=ts[src].copy()
            ts[tid][0],ts[tid][8]=tag+"_"+suffix,str(rows*2)
        ops.extend([
            dict(name=tag+"_stack",type="Concat",inputs=[qi,ki],outputs=[joint],
                 params=[dict(name="axis",kind="uint",value=1)]),
            dict(norms[0],name=tag+"_both",inputs=[joint],outputs=[tmp]),
            dict(name=tag+"_unstack",type="Split",inputs=[tmp],outputs=[qo,ko],
                 params=[dict(name="axis",kind="uint",value=1),
                         dict(name="split_index",kind="tensor_u32",shape=[1],values=[rows])])])
    ops.append(dict(name=tag+"_out",type="Concat",inputs=[qo,ko],outputs=[result],
                    params=[dict(name="axis",kind="uint",value=2)]))
    roles={i:"1" if i==source else "2" if i==result else "3" if t[1]=="3" else "0" for i,t in ts.items()}
    return ops,ts,roles,ax,ts[source]


def run(work, tools, modes):
    exe,env,_=tools
    src=fc.bundle("a")/"graphs/g_512"
    ns,ts=load_graph(src)
    by_name={op["name"]:op for op in ns}
    axes=read(src/"axis_scales.json")
    cfg=fc.plan("a",512)
    cfg.update(graphs=[],bench_chains=[])
    tags=[tag for tag,q,k,_ in pairs(src) if q[5]==k[5]]
    unit=work/"unit.bin"
    np.full(32,32768,dtype="<u2").tofile(unit)
    require(tags,"No matching pair")
    for tag in tags:
        for mode in modes:
            name=tag+"_"+mode
            ops,local,roles,ax,source=subgraph(by_name,ts,axes,tag,mode,os.path.relpath(unit,src))
            graph=work/"graphs"/name
            gap_graphs.emit(src,graph,ops,local,roles,ax)
            lint=df.lint_graph(*load_graph(graph))
            require(lint["ok"],f"{name} failed lint: {lint['findings']}")
            cfg["graphs"].append(dict(name=name,graph="graphs/"+name,
                                      graph_options=dict(dlbc=True,opt_level=3)))
            io=work/("io_"+name)
            io.mkdir()
            save(io/"manifest.json",dict(frames=[{"in":f"{i}.raw","out":f"{i}.out"} for i in range(4)]))
            rng=np.random.default_rng(12)
            size=int(np.prod([int(v) for v in source[7:-1]]))
            for i,span in enumerate((0,128,2048,30000)):
                raw=rng.integers(-span,span+1,size=size)+int(source[5])
                np.clip(raw,0,65535).astype("<u2").tofile(io/f"{i}.raw")
    save(work/"session.json",cfg)
    try:
        invoke(exe,work,["--compile-multi"],work/"compile.log",env)
        invoke(exe,work,["--infer-all"],work/"infer.log",env)
        invoke(exe,work,["--bench-multi","64"],work/"timing.log",env)
    except RuntimeError:
        for log in work.glob("*.log"):
            print(log.read_text(errors="replace")[-500:])
        raise
    data=read(work/"bench.json")
    require(data["fixed_power_applied"] and data["zero_copy_ion"], "Unconfirmed power/ION")
    rows=[]
    for tag in tags:
        def output(mode):
            io=work/("io_"+tag+"_"+mode)
            return np.stack([np.fromfile(io/f"{i}.out","<u2") for i in range(4)]).astype(np.int32)
        ref=output("control")
        for mode in modes:
            delta=np.abs(output(mode)-ref)
            rows.append(dict(tag=tag,mode=mode,values=int(delta.size),max_lsb=int(delta.max()),
                             errors=[int(np.count_nonzero(r)) for r in delta],
                             us=data["graphs"][tag+"_"+mode]["qnn_ms"]["median"]*1000))
    return rows


if __name__=="__main__":
    out=ROOT/"results/fused_qk_norm"
    out.mkdir(exist_ok=True,parents=True)
    modes=("control","view","cast","scale","unit")
    with fc.device(),tempfile.TemporaryDirectory(dir=out) as td:
        rows=run(Path(td),fc.tools(),modes)
    save(out/"projection.json",rows)
    for mode in modes:
        group=[r for r in rows if r["mode"]==mode]
        print(mode,"exact sites",sum(not any(r["errors"]) for r in group),"/",len(group),
              "mismatches",sum(sum(r["errors"]) for r in group),"median us",np.median([r["us"] for r in group]))
    require(all(not any(r["errors"]) for r in rows if r["mode"]=="unit"),
            "Unit-gain fusion changed projected outputs")
