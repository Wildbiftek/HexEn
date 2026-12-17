"""Rank-four direct K packing for a private, matched Swin study."""
from collections import Counter
from scripts import tune_npu_strips as q


def layout(rows, cols, mode):
    """Factor [r,y,c,x,d] -> [r,c,d,y,x] without a rank-five tensor."""
    q.require(rows > 0 and cols > 0, "Empty window")
    if mode == "key_row":
        q.require(rows == 1, "Expected one window row")
        return [([8, cols, 8, 32], [1, 3, 0, 2])]
    if mode == "key_inner":
        return [([rows*8, cols, 8, 32], [0, 1, 3, 2]),
                ([rows, 8, cols*32, 8], [0, 2, 1, 3])]
    q.require(mode == "key_rotate", "Unknown K layout")
    return [([rows, 8, cols*8, 32], [0, 2, 3, 1]),
            ([rows*cols, 8, 32, 8], [0, 2, 3, 1])]


def pack(nodes, ts, axes, mode):
    outer = ("b00", "b70" if any(n["name"] == "b70_end" for n in nodes) else "b30")
    if mode == "key_row":
        for block in outer:
            q.reschedule(nodes, ts, block, 1)
    by_name = {n["name"]:n for n in nodes}
    q.require(len(by_name) == len(nodes), "Duplicate names")
    uses = Counter(i for n in nodes for i in n["inputs"])
    replacements = {}
    count = 0
    for first in nodes:
        if not first["name"].endswith("_kr1"):
            continue
        prefix = first["name"][:-3]
        if mode == "key_row" and prefix[:3] not in outer:
            continue
        swap, view, score = [by_name[prefix+s] for s in ("kt1","kr2","sc")]
        x, = first["inputs"]
        a, b, c = (op["outputs"][0] for op in (first,swap,view))
        r, y, w, d = map(int,ts[a][7:-1])
        expected = [[1,r*8,w*8,32],[r,8,w,256],[r,w,8,256],[1,r*w,64,32]]
        q.require([list(map(int,ts[i][7:-1])) for i in (x,a,b,c)] == expected and
                  all(ts[i][1:7] == ts[x][1:7] and ts[i][0] not in axes and ts[i][-1]=="-"
                      for i in (x,a,b,c)) and ts[x][1:4] in (["0","16","0"],["0","8","0"]),
                  f"Unexpected K shape or encoding at {prefix}")
        q.require([n["type"] for n in (first,swap,view,score)] == ["Reshape","Transpose","Reshape","MatMul"]
                  and swap["inputs"] == [a] and view["inputs"] == [b] and score["inputs"][1] == c
                  and all(uses[i]==1 for i in (a,b,c))
                  and swap["params"][0]["values"] == [0,2,1,3]
                  and list(map(int,ts[score["inputs"][0]][7:-1])) == expected[-1]
                  and score["params"] == [dict(name="transpose_in1",value=True,kind="bool")],
                  f"Unsupported attention dataflow at {prefix}")
        ops = []
        src = x
        for k,(dims,perm) in enumerate(layout(r,w,mode)):
            for op,shape,params in (
                (first,dims,[]),
                (swap,[dims[j] for j in perm],[dict(name="perm",values=perm,shape=[4],kind="tensor_u32")])
            ):
                name = prefix+"k"+str(k)+"_"+op["type"]
                tid = len(ts)
                ts.append([name,*ts[x][1:7],*map(str,shape),"-"])
                ops.append(dict(op,name=name,inputs=[src],outputs=[tid],params=params))
                src = tid
        ts[c][9:11] = ["32","64"]
        replacements[first["name"]] = ops
        replacements[swap["name"]] = []
        replacements[view["name"]] = [dict(view,inputs=[src])]
        replacements[score["name"]] = [dict(score,params=[dict(name="transpose_in1",value=False,kind="bool")])]
        count += 1
    nodes[:] = [new for n in nodes for new in replacements.get(n["name"], [n])]
    q.require(count and len(nodes) < 8000 and len({n["name"] for n in nodes}) == len(nodes),
              "Invalid direct K plan")
    return count
