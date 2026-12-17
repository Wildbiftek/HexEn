"""Private b70 schedule study. Keep every trained operation and shifted window."""
from collections import Counter
from copy import deepcopy

from scripts import tune_npu_strips as q
from scripts.npu_ffn import shape

check = q.require


def advance_shortcut(nodes, tensors):
    """Move the existing scale to immediately after pooling, retaining each rounding."""
    by_name = {n["name"]: n for n in nodes}
    skip, = by_name["b00_end"]["outputs"]
    pool = by_name["pool0_pool"]
    check(pool["inputs"] == [skip] and pool["type"] == "PoolAvg2d", "Unexpected pool")
    uses = [n for n in nodes if skip in n["inputs"] and n is not pool]
    check(uses and len(uses) in (1, 18), "Unknown shortcut fanout")
    move = []
    for op in uses:
        if op["type"] == "StridedSlice":
            check(op["inputs"] == [skip], "Unexpected shortcut slice")
            move.append(op)
            output, = op["outputs"]
            scales = [n for n in nodes if output in n["inputs"]]
            check(len(scales) == 1, "Shared shortcut slice")
            op = scales[0]
        check(op["name"].endswith("m70_smul") and op["type"] == "ElementWiseMultiply"
              and tensors[op["inputs"][1]][1] == "3", "Expected original static skip scale")
        move.append(op)
    for op in move:
        nodes.remove(op)
    pos = nodes.index(pool) + 1
    nodes[pos:pos] = move


def bands(nodes, tensors, axes, *, local_qkv, narrow):
    """Slice only real rows. Normalize before zero padding. Keep the original strip kernels."""
    first, end, heights, cols = q.inspect_block(nodes, tensors, "b70")
    index = {n["name"]: n for n in nodes}
    check(len(index) == len(nodes), "Duplicate node")
    get = lambda key: index["b70_" + key]
    out = lambda op: op["outputs"][0]
    source = out(get("fadd"))
    batch, h, w, c = shape(tensors[source])
    check(batch == 1 and c == 32 and sum(heights)*8 == h+8 and cols*8 == w+8,
          "Expected four-pixel shift")
    check(max(heights)*cols <= 384, "Strip exceeds window budget")
    use = Counter(i for n in nodes for i in n["inputs"])
    cat, crop, head = get("scat0"), get("uc0"), get("prhd_c")
    check(nodes[end:end+3] == [cat,crop,head] and crop["inputs"] == cat["outputs"]
          and head["inputs"][0] == out(crop) and use[out(cat)] == use[out(crop)] == 1
          and crop["params"][0]["values"] == [0,1,1,4,h+4,1,4,w+4,1,0,32,1],
          "Unexpected output crop")
    def validate_conv(op, channels):
        params = {p["name"]: p.get("values", p.get("value")) for p in op["params"]}
        check(op["type"] == "Conv2d" and shape(tensors[op["inputs"][1]]) == (1,1,32,channels)
              and params == dict(stride=[1,1], dilation=[1,1], pad_amount=[0]*4, group=1)
              and all(tensors[i][1] == "3" for i in op["inputs"][1:]), "Expected pointwise projection")
    validate_conv(head, 4)
    check(all(tensors[v][2:6] == tensors[out(cat)][2:6] for v in cat["inputs"]+[out(crop)]),
          "Unexpected output requantization")
    for letter in "qkv":
        proj = get(letter+"_c")
        validate_conv(proj, 32)
        check(proj["inputs"][0] == source and use[out(proj)] == 1, "Shared projection")
        pad = get(letter+"0pad")
        before = proj
        if letter != "v":
            before = get(letter+"n0")
            check(before["type"] == "L2Norm" and before["inputs"] == proj["outputs"]
                  and before["params"] == [dict(name="axis",kind="uint",value=3),
                                           dict(name="epsilon",kind="float",value=1e-6)]
                  and use[out(before)] == 1, "Unexpected Q/K norm")
        check(pad["type"] == "Pad" and pad["inputs"] == before["outputs"]
              and pad["params"] == [dict(name="scheme",kind="uint",value=0),
                                     dict(name="pad_amount",kind="tensor_u32",shape=[4,2],values=[0,0,4,4,4,4,0,0]),
                                     dict(name="pad_constant_value",kind="float",value=0.0)]
              and use[out(pad)] == len(heights)
              and tensors[out(before)][2:6] == tensors[out(pad)][2:6], "Changed padding")
    start = nodes.index(get("q_c")) if local_qkv else first
    if local_qkv:
        check([n["name"][4:] for n in nodes[start:first]] ==
              ["q_c","k_c","v_c","qn0","kn0","q0pad","k0pad","v0pad"], "Unexpected QKV region")
    new, outputs = [], []
    def emit(template, tag, inputs, encoding, dims):
        t = tensors[encoding].copy()
        check(t[1:4] == ["0","16","0"] and t[0] not in axes and t[-1] == "-",
              "Expected internal per-tensor U16")
        t[0] = f"b70_local{band}_{tag}"
        t[7:11] = list(map(str, dims))
        tid = len(tensors)
        tensors.append(t)
        new.append(dict(deepcopy(template),name=t[0],inputs=inputs,outputs=[tid]))
        return tid
    y = 0
    for band, rows in enumerate(heights):
        offset = first + band*len(q.OPS)
        ops = deepcopy(nodes[offset:offset+len(q.OPS)])
        top = 4 if band == 0 else 0
        bottom = 4 if band == len(heights)-1 else 0
        real = rows*8 - top - bottom
        check(real > 0, "Empty band")
        if local_qkv:
            base = emit(ops[0],"slice",[source],source,(1,real,w,32))
            new[-1]["params"][0]["values"] = [0,1,1,y,y+real,1,0,w,1,0,32,1]
            ids = {}
            for letter, op in zip("qkv",ops[:3]):
                proj = get(letter+"_c")
                raw = emit(proj,letter,[base,*proj["inputs"][1:]],out(proj),(1,real,w,32))
                if letter != "v":
                    norm = get(letter+"n0")
                    raw = emit(norm,letter+"n",[raw],out(norm),(1,real,w,32))
                pad = get(letter+"0pad")
                check(op["inputs"] == pad["outputs"] and use[out(op)] == 1
                      and tensors[out(op)][2:6] == tensors[out(pad)][2:6], "Changed strip input")
                ids[out(op)] = emit(pad,letter+"pad",[raw],out(op),(1,rows*8,w+8,32))
                new[-1]["params"][1]["values"][2:4] = [top,bottom]
            ops = ops[3:]
            for op in ops:
                op["inputs"] = [ids.get(i,i) for i in op["inputs"]]
        new.extend(ops)
        if narrow:
            strip = out(ops[-1])
            check(strip == cat["inputs"][band] and use[strip] == 1, "Unexpected strip consumer")
            cropped = emit(crop,"crop",[strip],out(crop),(1,real,w,32))
            new[-1]["params"][0]["values"] = [0,1,1,top,top+real,1,4,w+4,1,0,32,1]
            outputs.append(emit(head,"out",[cropped,*head["inputs"][1:]],out(head),(1,real,w,4)))
        y += real
    check(y == h, "Incomplete coverage")
    if narrow:
        new.append(dict(cat,name=head["name"],inputs=outputs,outputs=head["outputs"]))
    nodes[start:end+(3 if narrow else 0)] = new


def transform(nodes, tensors, axes, mode):
    modes = mode.split("+")
    check(len(set(modes)) == len(modes) and set(modes) <= {"scale","qkv","head"}, "Bad decoder mode")
    if "scale" in modes:
        advance_shortcut(nodes,tensors)
    if "qkv" in modes or "head" in modes:
        bands(nodes,tensors,axes,local_qkv="qkv" in modes,narrow="head" in modes)
    check(len(nodes) < 8000 and len({n["name"] for n in nodes}) == len(nodes), "Invalid node count")
