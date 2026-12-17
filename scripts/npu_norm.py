"""Exact scheduling options for a single Q/K head. No arithmetic or padding changes."""
from collections import Counter
import re

from scripts.npu_ffn import check, shape


def candidates(nodes,tensors):
    """Select independent, unexposed, per-tensor NHWC vectors only."""
    uses=Counter(i for op in nodes for i in op["inputs"])
    by_name={op["name"]:op for op in nodes}
    for op in nodes:
        match=re.fullmatch(r"(b[0-9]{2})_(q|k)n0",op["name"])
        if not match or op["type"]!="L2Norm" or len(op["inputs"])!=1 or len(op["outputs"])!=1:
            continue
        block,side=match.groups()
        producer=by_name.get(block+"_"+side+"_c")
        if not producer or producer["type"]!="Conv2d" or producer["outputs"]!=op["inputs"]:
            continue
        i,=op["inputs"]
        j,=op["outputs"]
        x,y=tensors[i],tensors[j]
        if uses[i]!=1 or not uses[j] or any(t[1]!="0" or t[2] not in ("8","16") or
                t[3]!="0" or t[6]!="4" or t[-1]!="-" or len(t)!=12 for t in (x,y)):
            continue
        if x[2]!=y[2] or shape(x)!=shape(y) or shape(x)[0]!=1 or shape(x)[3]!=32:
            continue
        if op["params"]!=[dict(name="axis",value=3,kind="uint"),
                          dict(name="epsilon",value=1e-6,kind="float")]:
            continue
        yield block,side,op,producer


def prioritize(nodes,tensors,report):
    """Rank only matched Q/K pairs. The counts are work estimates, not saved wall time."""
    sites={}
    for block,side,op,_ in candidates(nodes,tensors):
        sites.setdefault(block,{})[side]=op["name"]
    scores=report.get("site_cycles") if report and report.get("usable") else {}
    def score(block):
        pair=sites[block]
        values=[scores.get(n) for n in pair.values()]
        return sum(values) if all(values) else None
    rows=[dict(block=b,cycles=score(b)) for b,d in sites.items() if len(d)==2]
    return sorted(rows,key=lambda r:(-(r["cycles"] or 0),r["block"]))


def rewrite(nodes,tensors,policy,axes):
    """Fold two spatial dimensions only, or move the norm next to its sole producer."""
    index={op["name"]:op for op in nodes}
    check(len(index)==len(nodes) and policy,"Expected unique nodes and a nonempty policy")
    selected=[s for s in candidates(nodes,tensors) if s[0] in policy]
    check(len(selected)==2*len(policy),"Unsupported or incomplete Q/K pair")
    replaced={}
    for block,side,op,producer in selected:
        mode=policy[block]
        i,=op["inputs"]
        j,=op["outputs"]
        check(all(tensors[k][0] not in axes for k in (i,j)), "Per-axis normalization operand")
        if mode=="packed":
            # Only a bare, complete, unpadded partition can commute with L2.
            # Keep each 32-channel vector in one 8x8 window. Projection and V
            # remain in their original order and all pre-norm views inherit x.
            from scripts.tune_npu_strips import inspect_block, OPS
            first,end,heights,_=inspect_block(nodes,tensors,block)
            slot=0 if side=="q" else 1
            reads=Counter(i for n in nodes for i in n["inputs"])
            check(reads[j]==len(heights),"Padding or extra L2 consumer")
            replaced[op["name"]]=[]
            for k in range(len(heights)):
                off=first+k*len(OPS)
                path=[nodes[off+slot],*nodes[off+3+slot*3:off+6+slot*3]]
                check(path[0]["inputs"]==[j],"Only direct slices are supported")
                previous=i
                for n in path:
                    dst,=n["outputs"]
                    check(reads[dst]==1 and tensors[dst][2:7]==tensors[j][2:7]
                          and tensors[dst][0] not in axes,"Unexpected view encoding or consumer")
                    if n is not path[0]:
                        check(n["inputs"]==[previous],"Broken view path")
                    if n is path[-1]:
                        check(shape(tensors[dst])[-2:]==(64,32),"Not a C32 window")
                        t=tensors[dst].copy()
                        t[0]+="_raw"
                        t[2:6]=tensors[i][2:6]
                        raw=len(tensors)
                        tensors.append(t)
                        replaced[n["name"]]=[dict(n,name=t[0],outputs=[raw]),
                             dict(op,name=n["name"],inputs=[raw],outputs=[dst])]
                    else:
                        tensors[dst][2:6]=tensors[i][2:6]
                        if n is path[0]:
                            replaced[n["name"]]=[dict(n,inputs=[i])]
                    previous=dst
            continue
        if mode=="early":
            check(nodes.index(producer)<nodes.index(op),"Unordered Q/K producer")
            replaced[producer["name"]]=[producer,op]
            replaced[op["name"]]=[]
            continue
        check(mode in ("fold64","fold128","fold256"),"Unsupported Q/K layout")
        width=int(mode[4:])
        _,h,w,c=shape(tensors[i])
        check(h*w%width==0 and width!=w and min(h,w)>0,"Nonintegral or identity spatial fold")
        def temporary(tid,tag):
            t=tensors[tid].copy()
            t[0]=op["name"]+"_"+tag
            t[8:10]=[str(h*w//width),str(width)]
            tensors.append(t)
            return len(tensors)-1
        a,b=temporary(i,"flat"),temporary(j,"unit")
        def view(tag,src,dst):
            return dict(type="Reshape",name=op["name"]+"_"+tag,inputs=[src],outputs=[dst],params=[])
        replaced[op["name"]]=[view("in",i,a),dict(op,inputs=[a],outputs=[b]),view("out",b,j)]
    nodes[:]=[new for old in nodes for new in replaced.get(old["name"],[old])]
    names=[n["name"] for n in nodes]
    check(len(names)==len(set(names)) and len(nodes)<8000,"Duplicate names or graph too large")


def plans(ranking,budget):
    check(1<=budget<=12 and ranking,"Need an eligible Q/K pair and a positive budget")
    best=[r["block"] for r in ranking if r["cycles"]][:2]
    check(best,"No usable Q/K counters")
    result={"stock":{}}
    for sites in (best,best[:1],best[1:]):
        for mode in ("fold64","early","packed","fold128","fold256"):
            if sites and len(result)<=budget:
                if mode=="packed":
                    if sites!=best or "b00" not in best:
                        continue
                    sites_for_mode=["b00"]
                else:
                    sites_for_mode=sites
                result[mode+"-"+"-".join(sites_for_mode)]={"norm":dict.fromkeys(sites_for_mode,mode)}
    return result
