"""Additional precision-preserving schedules for the low-overlap Q/K groups."""
from scripts import npu_norm
from scripts.npu_ffn import check, shape


def group_heads(nodes, tensors, blocks):
    """Make existing independent slice/norm pairs adjacent, with separate per-head encodings."""
    index = {op["name"]: op for op in nodes}
    check(len(index) == len(nodes), "Duplicate operator")
    for block, count in blocks:
        plan = []
        for side in "qk":
            projection = index[f"{block}_{side}_c"]
            check(projection["type"] == "Conv2d", "Expected attention projection")
            for head in range(count):
                take = index[f"{block}_{side}s{head}"]
                norm = index[f"{block}_{side}n{head}"]
                x, = take["outputs"]
                y, = norm["outputs"]
                check(take["type"] == "StridedSlice" and take["inputs"] == projection["outputs"]
                      and norm["type"] == "L2Norm" and norm["inputs"] == [x]
                      and shape(tensors[x]) == shape(tensors[y])
                      and shape(tensors[x])[::3] == (1,32)
                      and tensors[x][2] == tensors[y][2] == "16"
                      and norm["params"] == [dict(name="axis",kind="uint",value=3),
                                             dict(name="epsilon",kind="float",value=1e-6)],
                      "Unexpected interior Q/K contract")
                plan.extend((take,norm))
        moved = {n["name"] for n in plan}
        check(len(moved) == count*4, "Incomplete heads")
        start = next(i for i,n in enumerate(nodes) if n["name"] in moved)
        before = {o for n in nodes[:start] for o in n["outputs"]}
        for op in plan:
            check(set(op["inputs"]) <= before, "Would cross a producer")
            before.update(op["outputs"])
        nodes[start:] = plan + [n for n in nodes[start:] if n["name"] not in moved]


def apply(nodes, tensors, axes, mode):
    if mode in ("mid","deep","wide","middeep"):
        fold_heads(nodes,tensors,axes,mode)
    elif mode == "pack":
        npu_norm.rewrite(nodes,tensors,{"b00":"packed"},axes)
    elif mode == "group":
        blocks = [(f"b{i:02}",2 if i <= 8 or i >= 62 else 4)
                  for i in (*range(5,15), *range(56,66))]
        group_heads(nodes,tensors,blocks)
    else:
        raise ValueError("Unknown interior plan")

def fold_heads(nodes, tensors, axes, mode):
    """Reinterpret contiguous C32 vectors only within the unpadded per-head normalization."""
    check(mode in ("mid","deep","middeep","wide"), "Unknown spatial layout")
    index = {op["name"]: op for op in nodes}
    check(len(index)==len(nodes), "Duplicate operation")
    changes = {}
    total = 0
    for i in (*range(5,15), *range(56,66)):
        heads = 2 if i <= 8 or i >= 62 else 4
        if (heads == 2 and mode == "deep") or (heads == 4 and mode in ("mid","wide")):
            continue
        for side in "qk":
            for head in range(heads):
                name = f"b{i:02}_{side}n{head}"
                op = index[name]
                a, = op["inputs"]
                b, = op["outputs"]
                x,y = tensors[a],tensors[b]
                check(op["type"] == "L2Norm" and op["params"] == [
                    dict(name="axis",kind="uint",value=3),dict(name="epsilon",kind="float",value=1e-6)]
                    and index[f"b{i:02}_{side}s{head}"]["outputs"] == [a]
                    and shape(x) == shape(y) and all(
                        t[1:4] == ["0","16","0"] and t[0] not in axes and t[-1] == "-" for t in (x,y)),
                    "Unexpected normalization boundary")
                batch,h,w,c = shape(x)
                check(batch==1 and c==32 and h%2==0 and w%4==0,"Bad per-head shape")
                if heads==2:
                    nh,nw = (h//2,w*2) if mode=="wide" else (h*4,w//4)
                else:
                    check(w in (56,64),"Unknown C128 grid")
                    factor = 2 if w==56 else 4
                    nh,nw = h*factor,w//factor
                ids = []
                for template,tag in ((x,"flat"),(y,"unit")):
                    t = template.copy()
                    t[0] = name+"_"+tag
                    t[8:10] = [str(nh),str(nw)]
                    ids.append(len(tensors))
                    tensors.append(t)
                changes[name] = [
                    dict(name=name+"_in",type="Reshape",inputs=[a],outputs=[ids[0]],params=[]),
                    dict(op,inputs=[ids[0]],outputs=[ids[1]]),
                    dict(name=name+"_out",type="Reshape",inputs=[ids[1]],outputs=[b],params=[])]
                total += 1
    check(total == {"mid":32,"wide":32,"deep":96,"middeep":128}[mode],"Incomplete head coverage")
    nodes[:] = [n for old in nodes for n in changes.get(old["name"],[old])]
    check(len(nodes)<8000 and len({n["name"] for n in nodes})==len(nodes),"Bad graph size")
