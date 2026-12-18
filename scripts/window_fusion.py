"""Exact spatial permutations for U16 Swin. Research graphs only."""
from collections import defaultdict
from copy import deepcopy
from math import prod

from scripts.tune_npu_strips import require


def fuse(nodes, ts, mode):
    """Share window packing before Q/K/V or inverse packing after head concatenation.

    A bijection of spatial rows commutes with pointwise convolution, slicing
    channels and normalizing a complete head. Padding does not commute with a
    biased projection, so only the return path can cross a padded boundary.
    """
    require(mode in ("win_in","win_out","win_both"), "Unknown window transform")
    ops = {n["name"]: n for n in nodes}
    uses = defaultdict(list)
    for n in nodes:
        for i in n["inputs"]:
            uses[i].append(n["name"])
    require(len(ops)==len(nodes), "Duplicate operation name")
    before, after, remove, redirect = defaultdict(list), defaultdict(list), set(), {}
    inputs, outputs = [], []

    def dims(i):
        return tuple(map(int, ts[i][7:-1]))

    def resize(i, shape):
        require(ts[i][1:4]==["0","16","0"] and ts[i][6]=="4" and ts[i][-1]=="-",
                "Expected internal unsigned 16-bit activation")
        ts[i][7:-1] = list(map(str,shape))

    def check_chain(chain, src, shapes, tail):
        for j,(op,shape) in enumerate(zip(chain,shapes)):
            dst, = op["outputs"]
            require(op["type"]==("Transpose" if j==1 else "Reshape") and op["inputs"]==[src]
                    and dims(dst)==shape and prod(dims(src))==prod(shape)
                    and ts[src][1:7]==ts[dst][1:7] and ts[dst][1:4]==["0","16","0"]
                    and uses[dst]==[chain[j+1]["name"] if j<2 else tail],
                    f"Invalid view, encoding or fan-out at {op['name']}")
            if j==1:
                require(op["params"][0]["values"]==[0,2,1,3], "Unexpected window permutation")
            src=dst
        remove.update(n["name"] for n in chain)
        return src

    def emit(chain, src, shapes, prefix, dest, out=None):
        for j,(old,shape) in enumerate(zip(chain,shapes)):
            name=prefix+str(j)
            if j==len(chain)-1 and out is not None:
                i=out
                require(dims(i)==shape, "Incompatible output")
            else:
                i=len(ts)
                ts.append(ts[src].copy())
                ts[i][0]=name
                resize(i,shape)
            dest.append(dict(deepcopy(old),name=name,inputs=[src],outputs=[i]))
            src=i
        return src

    for cat in nodes:
        if not cat["name"].endswith("_hcat"):
            continue
        tag=cat["name"][:-5]
        if tag+"_h0_qr1" not in ops:
            continue
        target,=cat["outputs"]
        _,h,w,c=dims(target)
        require(cat["type"]=="Concat" and cat["params"][0]["value"]==3
                and dims(target)==(1,h,w,c) and c in (64,128) and len(cat["inputs"])*32==c,
                "Unexpected head concatenation")
        heads=range(c//32)
        r,_,s,_=dims(ops[tag+"_h0_qr1"]["outputs"][0])
        win=(1,r*s,64,32)
        packed=(1,r*s,64,c)
        split=(r,8,s,256)
        perm=(r,s,8,256)
        full=(1,r*8,s*8,32)
        if mode!="win_out" and (h,w)==(8*r,8*s) and tag+"_q0pad" not in ops:
            source=ops[tag+"_q_c"]["inputs"][0]
            require(dims(source)==(1,h,w,c),"Incompatible projection input")
            for side in "qkv":
                conv=ops[tag+"_"+side+"_c"]
                t,=conv["outputs"]
                params={p["name"]:p.get("values",p.get("value")) for p in conv["params"]}
                require(conv["type"]=="Conv2d" and conv["inputs"][0]==source
                        and dims(conv["inputs"][1])==(1,1,c,c) and dims(t)==(1,h,w,c)
                        and params==dict(stride=[1,1],dilation=[1,1],pad_amount=[0]*4,group=1)
                        and uses[t]==[f"{tag}_{side}s{k}" for k in heads], "Unsupported projection")
                resize(t,packed)
                for k in heads:
                    sl=ops[f"{tag}_{side}s{k}"]
                    x,=sl["outputs"]
                    ranges=sl["params"][0]["values"]
                    require(sl["type"]=="StridedSlice" and sl["inputs"]==[t] and
                            ranges==[0,1,1,0,h,1,0,w,1,k*32,(k+1)*32,1] and dims(x)==full,
                            "Non-contiguous head")
                    ranges[4],ranges[7]=r*s,64
                    resize(x,win)
                    if side!="v":
                        norm=ops[f"{tag}_{side}n{k}"]
                        require(norm["type"]=="L2Norm" and norm["inputs"]==[x] and uses[x]==[norm["name"]]
                                and {p["name"]:p["value"] for p in norm["params"]}==dict(axis=3,epsilon=1e-6),
                                "Incompatible normalization")
                        x,=norm["outputs"]
                        require(dims(x)==full, "Incomplete head")
                        resize(x,win)
                    prefix=f"{tag}_h{k}_"
                    chain=[ops[prefix+side+suffix] for suffix in ("r1","t1","r2")]
                    require(uses[x]==[chain[0]["name"]],"Extra unpacked consumer")
                    old=check_chain(chain,x,(split,perm,win),prefix+("at" if side=="v" else "sc"))
                    redirect[old]=x
            first=tag+"_q_c"
            packed_input=emit(chain,source,((r,8,s,8*c),(r,s,8,8*c),packed),tag+"_shared_in",before[first])
            for side in "qkv":
                ops[tag+"_"+side+"_c"]["inputs"][0]=packed_input
            inputs.append(tag)
        if mode!="win_in":
            tiles=[]
            crop_ranges=None
            for k in heads:
                prefix=f"{tag}_h{k}_"
                src,=ops[prefix+"at"]["outputs"]
                chain=[ops[prefix+j] for j in ("u1","u2","u3")]
                require(dims(src)==win and uses[src]==[prefix+"u1"],"Unexpected attention output")
                crop=ops.get(f"{tag}_uc{k}")
                old=check_chain(chain,src,(perm,split,full),crop["name"] if crop else cat["name"])
                if crop:
                    dst,=crop["outputs"]
                    vals=crop["params"][0]["values"]
                    require(crop["type"]=="StridedSlice" and crop["inputs"]==[old] and uses[dst]==[cat["name"]]
                            and ts[dst][1:7]==ts[old][1:7] and vals[:3]==[0,1,1] and vals[9:]==[0,32,1]
                            and vals[5]==vals[8]==1 and vals[4]-vals[3]==h and vals[7]-vals[6]==w
                            and (crop_ranges is None or vals==crop_ranges), "Different head crops")
                    crop_ranges=vals
                    remove.add(crop["name"])
                    old=dst
                require(cat["inputs"][k]==old and bool(crop)==(full[1:3]!=(h,w)), "Invalid head order or crop")
                tiles.append(src)
            merged=len(ts)
            ts.append(ts[target].copy())
            ts[merged][0]=tag+"_window_concat"
            resize(merged,packed)
            cat.update(inputs=tiles,outputs=[merged])
            shapes=[(r,s,8,8*c),(r,8,s,8*c),(1,r*8,s*8,c)]
            if crop_ranges:
                crop=deepcopy(crop)
                crop["params"][0]["values"][10]=c
                chain.append(crop)
                shapes.append((1,h,w,c))
            emit(chain,merged,shapes,tag+"_shared_out",after[cat["name"]],target)
            outputs.append(tag)
    require(inputs or outputs,"No eligible Swin windows")
    new=[]
    for op in nodes:
        name=op["name"]
        if name not in remove:
            op["inputs"]=[redirect.get(i,i) for i in op["inputs"]]
            new.extend(before.get(name,()))
            new.append(op)
            new.extend(after.get(name,()))
    saved=len(nodes)-len(new)
    nodes[:]=new
    return dict(shared_inputs=inputs,shared_outputs=outputs,removed_ops=saved)
