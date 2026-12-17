"""Private Preset A graph partitions. Never modify the source bundle."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import math
import os
import tempfile

from scripts import fidelity_control as c, fidelity_cliff as cliff
from scripts.fidelity_control import q, CLIFF

ROOT=CLIFF/"gap"
REALTIME={256:448,288:512}
SOURCES={256:"a448-o3",288:"a512-o3",312:"a544x306-o2",320:"a544x320-o2",328:"a544x324-o2",360:"a640-o2"}
CUTS={"halves":(38,), "stages":(0,4,14,38,55,61,65,69), "outer":(0,69), "core":(4,65),
      "encoder":(4,), "decoder":(65,), "entry":(0,), "exit":(69,), "whole":()}


def source(height):
    h=cliff.control(SOURCES[height])
    q.require(h is not None,"Missing control "+SOURCES[height])
    spec,=q.read(h/"session.json")["graphs"]
    level=3 if height in REALTIME else 2
    q.require(spec["graph_options"]["opt_level"]==level and spec["graph_options"]["dlbc"],
              f"Expected O{level} and DLBC")
    if height in REALTIME:
        q.require(spec["name"]==f"g_{REALTIME[height]}","Unexpected real-time grid")
    g=h/"graphs"/spec["name"]
    q.require(int(q.load_graph(g)[1][0][8])==height,"Wrong input height")
    return h,g


def segment(ns,ts,cuts):
    """Derive every live cut edge, including long skips. Keep exactly one producer."""
    where={op["name"]:i for i,op in enumerate(ns)}
    # Named boundaries allow cuts after both consumers of a wide activation.
    names=[b if isinstance(b,str) else f"b{b:02}_end" for b in cuts]
    q.require(len(where)==len(ns) and all(n in where for n in names), "Ambiguous or missing boundary")
    stops=[where[n]+1 for n in names]+[len(ns)]
    q.require(all(a<b for a,b in zip([0]+stops,stops)),"Empty or unordered partition")
    avail={i for i,t in enumerate(ts) if t[1] in ("1","3")}
    for n in ns:
        q.require(set(n["inputs"])<=avail and not avail.intersection(n["outputs"]),"Invalid DAG")
        avail.update(n["outputs"])
    required={i for i,t in enumerate(ts) if t[1]=="2"}
    groups=[]
    for start,stop in reversed(list(zip([0]+stops,stops))):
        ops=ns[start:stop]
        produced={i for op in ops for i in op["outputs"]}
        consumed={i for op in ops for i in op["inputs"]}
        outputs=required & produced
        inputs={i for i in consumed-produced if ts[i][1]!="3"}
        q.require(inputs and outputs,"Disconnected stage")
        required=(required-produced)|inputs
        roles={i:("3" if ts[i][1]=="3" else "1" if i in inputs else "2" if i in outputs else "0")
               for i in sorted(produced|consumed)}
        groups.append((ops,roles))
    q.require(required=={i for i,t in enumerate(ts) if t[1]=="1"},"Unbound partition input")
    return groups[::-1]


def emit(src,dst,ops,ts,roles,axes):
    dst.mkdir(parents=True)
    ids={old:i for i,old in enumerate(roles)}
    live=[]
    for i,role in roles.items():
        t=ts[i].copy()
        t[1]=role
        if t[-1]!="-":
            t[-1]=Path(os.path.relpath(src/t[-1],dst)).as_posix()
        live.append(t)
    q.require(len(set(t[0] for t in live))==len(live),"Duplicate names")
    q.save(dst/"graph.json",[dict(op,inputs=[ids[i] for i in op["inputs"]],
                                 outputs=[ids[i] for i in op["outputs"]]) for op in ops])
    (dst/"tensors.txt").write_text("".join(" ".join(t)+"\n" for t in live),encoding="utf8")
    q.save(dst/"axis_scales.json",{t[0]:axes[t[0]] for t in live if t[0] in axes})
    def io(role):
        return {t[0]:math.prod(map(int,t[7:-1]))*int(t[2])//8 for t in live if t[1]==role}
    return dict(first=ops[0]["name"],last=ops[-1]["name"],nodes=len(ops),inputs=io("1"),outputs=io("2"))


def path(height,mode):
    parent=ROOT/f"{height}-{mode}"
    if (parent/"index.json").exists():
        k=q.read(parent/"index.json")["key"]
        d=parent/k[:20]
        if c.ready(d,k):
            return d
    return None


def centered_rows(rows):
    """Keep both edge strips and center one or two wider strips among two-row strips."""
    wide=rows[0]
    inner=sum(rows[1:-1])
    for count in (2,1):
        left=inner-wide*count
        if left>0 and left%2==0:
            narrow=left//2
            return [wide]+[2]*(narrow//2)+[wide]*count+[2]*(narrow-narrow//2)+[rows[-1]]
    raise ValueError("No legal centered split")


def build(height,mode,tools):
    exe,env,lib=tools
    if height in REALTIME:
        # Compile from the stock ladder while the matching isolated control builds.
        home=cliff.control("a-full")
        cfg=q.read(home/"session.json")
        name=f"g_{REALTIME[height]}"
        cfg["graphs"]=[s for s in cfg["graphs"] if s["name"]==name]
        cfg["bench_chains"]=[]
        src=home/"graphs"/name
        q.require(cfg["graphs"][0]["graph_options"]=={"opt_level":3,"dlbc":True}
                  and int(q.load_graph(src)[1][0][8])==height,"Expected stock O3 grid")
    else:
        home,src=source(height)
        cfg=q.read(home/"session.json")
    proto,=cfg["graphs"]
    nodes,ts=q.load_graph(src)
    plan={}
    if mode in ("mix_head","mix_both","mix_two"):
        q.require(height in REALTIME,"Centered experiments require a real-time grid")
        for b in ("b00","b70"):
            if b=="b00" and mode=="mix_head":
                continue
            old=q.inspect_block(nodes,ts,b)[2]
            plan[b]=2 if b=="b00" and mode=="mix_two" else centered_rows(old)
        q.apply_plan(nodes,ts,plan,src)
    elif mode.startswith("grid_"):
        from scripts import gap_grid as grid
        _,layout,limits=mode.split("_")
        q.require(height in REALTIME and layout in CUTS and len(limits)==6
                  and limits.isascii() and limits.isdigit(),"Expected grid_layout_123456")
        steps=list(map(int,limits))
        model=grid.Graph(src)
        grid.retune(model,steps)
        nodes,ts=model.nodes,model.ts
        CUTS[mode]=CUTS[layout]
        plan=dict(layout=layout,steps=steps,tool=q.digest(Path(grid.__file__)),
                  interior=q.digest(Path(grid.interior.__file__)))
    elif mode.startswith("tune_"):
        from scripts import fidelity_interior as interior
        from scripts.fidelity_c32 import Graph
        import re
        match=re.fullmatch(r"tune_([a-z]+)_([0-9])([0-9])([0-4])([0-4])",mode)
        q.require(match and match[1] in CUTS and (height in REALTIME or height==360),
                  "Expected tune_layout_HMEX at A448, A512 or A640")
        layout,half,middle,entry,exit_step=match.groups()
        CUTS[mode]=CUTS[layout]
        model=Graph(src)
        if int(half):
            for b in interior.blocks(model,32):
                interior.apply(model,b,int(half))
        if int(middle):
            for b in interior.blocks(model,64):
                interior.apply(model,b,int(middle))
        for b,rows in (("b00",entry),("b70",exit_step)):
            if int(rows):
                # The final residual is C4, but its preprojection attention is C32.
                q.reschedule(model.nodes,model.ts,b,int(rows))
                interior.compact(model)
        nodes,ts=model.nodes,model.ts
        plan=dict(half=half,middle=middle,entry=entry,exit=exit_step,layout=layout,
                  tool=q.digest(Path(interior.__file__)))
    elif mode in ("encoder10","decoder10","shift10","plain10","match312"):
        q.require(height in (320,328),"Expected a 544-wide ablation")
        blocks=(1,2,3,4,66,67,68,69)
        for i in blocks:
            name=f"b{i:02}"
            # Inspect the original padding and crop origin. End padding alone
            # does not imply a shifted key domain.
            slices=[n for n in nodes if n["name"]==name+"_uc0"]
            ranges=slices[0]["params"][0]["values"] if slices else [0]*12
            shifted=bool(ranges[3])
            if (mode=="match312" or (mode=="encoder10" and i<5) or
                    (mode=="decoder10" and i>65) or (mode=="shift10" and shifted) or
                    (mode=="plain10" and not shifted)):
                plan[name]=10
        if mode=="match312":
            plan.update(b00=3,b70=5)
        q.require(plan,"No matching sites")
        q.apply_plan(nodes,ts,plan,src)
    elif mode in ("entry3","exit5","pair35","inner10"):
        q.require(height==328,"Only the taller 544 control takes this schedule")
        if mode in ("entry3","pair35"):
            plan["b00"]=3
        if mode in ("exit5","pair35"):
            plan["b70"]=5
        if mode=="inner10":
            plan={f"b{b:02}":10 for b in (1,2,3,4,66,67,68,69)}
        q.apply_plan(nodes,ts,plan,src)
    else:
        q.require(mode in CUTS,"Unknown treatment")
    cuts=CUTS.get(mode,())
    meta=dict(format=1,height=height,mode=mode,cuts=cuts,plan=plan,base=c.graph_key(src),
              session=q.digest(home/"session.json"),runtime=c.identity(exe,lib),
              implementation=[q.digest(Path(p)) for p in (__file__,q.__file__)])
    k=c.key(meta)
    parent=ROOT/f"{height}-{mode}"
    d=parent/k[:20]
    if not c.ready(d,k):
        parent.mkdir(parents=True,exist_ok=True)
        with tempfile.TemporaryDirectory(dir=parent) as tmp:
            folder=Path(tmp)
            cfg["graphs"]=[]
            stages={}
            axes=q.read(src/"axis_scales.json")
            for i,(ops,roles) in enumerate(segment(nodes,ts,cuts)):
                if plan or height in REALTIME:
                    q.require(len(ops)<8000,"Per-graph tuner node budget exceeded")
                name=f"part{i}" if cuts else proto["name"]
                stages[name]=emit(src,folder/"graphs"/name,ops,ts,roles,axes)
                cfg["graphs"].append(dict(proto,name=name,graph="graphs/"+name))
            q.save(folder/"session.json",cfg)
            q.save(folder/"contract.json",dict(meta=meta,stages=stages))
            print("building",height,mode,[s["nodes"] for s in stages.values()],flush=True)
            try:
                receipt=c.compile_context(folder,cfg,exe,env)
            except Exception:
                c.shutil.copyfile(folder/"compile.log",parent/"error.log")
                raise
            q.save(folder/"receipt.json",dict(key=k,session_sha=q.digest(folder/"session.json"),**receipt))
            if d.exists():
                d.rename(parent/f"invalid-{c.time.time_ns()}")
            folder.rename(d)
    q.save(parent/"index.json",dict(key=k))
    print("ready",height,mode,flush=True)
    return d


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("experiments",nargs="+",help="height-mode, e.g. 312-halves 328-halves")
    p.add_argument("--jobs",type=int,choices=range(1,11),default=2)
    a=p.parse_args()
    tools=c.tools()
    def one(label):
        try:
            h,m=label.split("-")
            build(int(h),m,tools)
        except Exception as err:
            print("failed",label,repr(err),flush=True)
            return label
    with ThreadPoolExecutor(a.jobs) as pool:
        failed=list(filter(None,pool.map(one,dict.fromkeys(a.experiments))))
    q.require(not failed,str(failed))


if __name__=="__main__":
    main()
