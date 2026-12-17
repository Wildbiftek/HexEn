"""Optional FFN and skip scheduling experiments on the existing QNN graph."""
from __future__ import annotations

from copy import deepcopy
from math import prod


def check(condition, message):
    if not condition:
        raise ValueError(message)


def shape(t):
    return tuple(map(int, t[7:-1]))


def shorten_skips(nodes, tensors):
    """Move only already-quantized skip conversions after their last wide use."""
    for name in ("m28_skc", "m30_skc"):
        convert = next(n for n in nodes if n["name"] == name)
        src, = convert["inputs"]
        dst, = convert["outputs"]
        check(convert["type"] == "Convert" and tensors[src][2] == "16"
              and tensors[dst][2] == "8" and shape(tensors[src]) == shape(tensors[dst]),
              "Expected an existing U16 to U8 skip conversion")
        nodes.remove(convert)
        last_use = max(i for i, n in enumerate(nodes) if src in n["inputs"])
        check(all(dst not in n["inputs"] for n in nodes[:last_use + 1]), "Skip has an earlier consumer")
        nodes.insert(last_use + 1, convert)


def region(nodes, tensors, block, merge, project=False, *, interior=False):
    """Accept only pointwise operations and exact 2x nearest-neighbor expansion."""
    prefix = "m" + block[1:]
    first = next(i for i, n in enumerate(nodes) if n["name"] == block + "_fskip")
    end = next(i for i, n in enumerate(nodes) if n["name"] == block + "_fadd") + 1
    if first and nodes[first-1]["name"] == block + "_xin":
        first -= 1
    if merge:
        check(block in ("b30", "b70"), "Expected final decoder")
        first = next(i for i, n in enumerate(nodes) if n["name"] == prefix + "_up")
    ops = nodes[first:end]
    result, = ops[-1]["outputs"]
    batch, height, width, c = shape(tensors[result])
    results = [result]
    if project:
        check(block in ("b70", "b30"), "Only the final FFN can feed the decoder head")
        names = (["y16"] if block == "b30" else []) + ["skhd_c", "q_c", "k_c", "v_c", "qn0", "kn0"]
        tail = nodes[end:end+len(names)]
        check([n["name"] for n in tail] == [block+"_"+s for s in names] and
              [n["type"] for n in tail] == (["Convert"] if block == "b30" else []) +
              ["Conv2d"]*4 + ["L2Norm"]*2, "Unexpected attention projections")
        end += len(tail)
        ops = nodes[first:end]
        results = [tail[i]["outputs"][0] for i in (-6, -3, -2, -1)]
    if interior:
        check(not merge and not project and batch == 1 and c in (32, 64, 128)
              and height > 0 and width > 0 and tensors[result][2] == "16",
              "Expected a pointwise U16 interior FFN")
    else:
        check(batch == 1 and c == 32 and height > 0 and width > 0 and height % 8 == width % 8 == 0,
              "Expected an 8-aligned C32 NHWC field")
    defined, external = set(), {}
    for n in ops:
        out, = n["outputs"]
        kind = n["type"]
        params = {p["name"]: p.get("values", p.get("value")) for p in n["params"]}
        check(shape(tensors[out])[:3] == (1, height, width) and tensors[out][1] == "0",
              "Unexpected FFN output")
        if kind == "Conv2d":
            x, weight, bias = (tensors[i] for i in n["inputs"])
            cin, cout = shape(x)[-1], shape(tensors[out])[-1]
            check(weight[1] == bias[1] == "3" and shape(weight) == (1, 1, cin, cout)
                  and shape(bias) == (cout,) and params.get("stride") == [1, 1]
                  and params.get("pad_amount") == [0]*4 and params.get("group") == 1,
                  "Only 1x1 projections can be tiled")
        elif kind == "L2Norm":
            check(project and params.get("axis") == 3 and params.get("epsilon", 0) > 0,
                  "Expected per-pixel normalization")
        elif kind == "ResizeNearestNeighbor":
            check(merge and n is ops[0] and len(n["inputs"]) == 1
                  and params == {"align_corners": False, "half_pixel_centers": False},
                  "Unsupported resize coordinates")
        else:
            check(kind in ("ElementWiseMultiply", "ElementWiseAdd", "Gelu", "Sigmoid", "Convert"),
                  f"Unexpected spatial operator {kind}")
            if kind == "Gelu":
                check(tensors[n["inputs"][0]][2] == "8", "Gelu requires U8")
        for tid in n["inputs"]:
            if tid in defined:
                continue
            if tensors[tid][1] == "3":
                check(kind == "Conv2d" or shape(tensors[tid]) == (1, 1, 1, c),
                      "Non-broadcast static tensor")
                continue
            factor = 2 if kind == "ResizeNearestNeighbor" else 1
            check(shape(tensors[tid]) == (1, height//factor, width//factor, c),
                  "Unexpected FFN input geometry")
            external[tid] = factor
        defined.add(out)
    check(not any((defined - set(results)).intersection(n["inputs"]) for n in nodes[end:]),
          "An FFN intermediate escapes the band")
    return first, end, external, height, width, results


def tile(nodes, tensors, block, rows, merge=False, project=False, *, interior=False):
    first, end, external, h, w, results = region(nodes, tensors, block, merge, project, interior=interior)
    check(0 < rows < h and rows % 8 == 0, "Band must be a positive multiple of eight below field height")
    body = nodes[first:end]
    pieces, outputs = [], {i: [] for i in results}
    for start in range(0, h, rows):
        stop = min(start + rows, h)
        prefix = f"{block}_tile{start}_"
        local = {}

        def emit(tid, node, factor=1):
            t = tensors[tid].copy()
            t[0], t[1], t[8], t[-1] = node["name"], "0", str((stop-start)//factor), "-"
            node["outputs"] = [len(tensors)]
            local[tid] = len(tensors)
            tensors.append(t)
            pieces.append(node)

        for tid, factor in external.items():
            bounds = [0, 1, 1, start//factor, stop//factor, 1, 0, w//factor, 1, 0, shape(tensors[tid])[-1], 1]
            emit(tid, dict(name=prefix + f"slice{tid}", type="StridedSlice", inputs=[tid],
                           params=[dict(name="ranges", shape=[4, 3], values=bounds, kind="tensor_i32")]), factor)
        for base in body:
            n = deepcopy(base)
            n["name"] = prefix + base["name"]
            n["inputs"] = [local.get(i, i) for i in n["inputs"]]
            emit(base["outputs"][0], n)
        for i in results:
            outputs[i].append(local[i])
    for i in results:
        name = next(n["name"] for n in body if n["outputs"] == [i])
        pieces.append(dict(name=name, type="Concat", inputs=outputs[i], outputs=[i],
                           params=[dict(name="axis", value=1, kind="uint")]))
    nodes[first:end] = pieces


def tile_columns(nodes, tensors, block, cols):
    """Split a pointwise FFN block along W into Crouton-aligned vertical tiles.

    Reduces the 128-channel row stride W*C*bytes below the Hexagon V81 16-bit
    (65,535 B) 2D-UDMA row-stride ceiling while keeping W_tile % 32 == 0.
    """
    first, end, external, h, w, results = region(nodes, tensors, block, merge=False, project=False)
    check(0 < cols < w and cols % 32 == 0,
          "Column tile width must be a positive multiple of 32 below field width")
    body = nodes[first:end]
    pieces, outputs = [], {i: [] for i in results}
    for start in range(0, w, cols):
        stop = min(start + cols, w)
        check((stop - start) % 8 == 0, "Column tile tail must stay 8-aligned")
        prefix = f"{block}_col{start}_"
        local = {}

        def emit(tid, node):
            t = tensors[tid].copy()
            t[0], t[1], t[9], t[-1] = node["name"], "0", str(stop - start), "-"
            node["outputs"] = [len(tensors)]
            local[tid] = len(tensors)
            tensors.append(t)
            pieces.append(node)

        for tid, factor in external.items():
            check(factor == 1, "Column tiling requires unmerged pointwise inputs")
            bounds = [0, 1, 1, 0, h, 1, start, stop, 1, 0, shape(tensors[tid])[-1], 1]
            emit(tid, dict(name=prefix + f"slice{tid}", type="StridedSlice", inputs=[tid],
                           params=[dict(name="ranges", shape=[4, 3], values=bounds, kind="tensor_i32")]))
        for base in body:
            n = deepcopy(base)
            n["name"] = prefix + base["name"]
            n["inputs"] = [local.get(i, i) for i in n["inputs"]]
            emit(base["outputs"][0], n)
        for i in results:
            outputs[i].append(local[i])
    for i in results:
        name = next(n["name"] for n in body if n["outputs"] == [i])
        pieces.append(dict(name=name, type="Concat", inputs=outputs[i], outputs=[i],
                           params=[dict(name="axis", value=2, kind="uint")]))
    nodes[first:end] = pieces


apply_ffn_columns = tile_columns


def transform(nodes, tensors, policy):
    if policy.get("share_convert"):
        left, right = [next(n for n in nodes if n["name"] == "b03_"+suffix) for suffix in ("xsk", "xin")]
        a, b = left["outputs"][0], right["outputs"][0]
        check(left["type"] == right["type"] == "Convert" and left["inputs"] == right["inputs"]
              and left["params"] == right["params"] and tensors[a][1:] == tensors[b][1:]
              and tensors[b][1] == "0" and nodes.index(left) < nodes.index(right),
              "Cannot share differently encoded conversions")
        nodes.remove(right)
        for n in nodes:
            if b in n["inputs"]:
                n["inputs"] = [a if i == b else i for i in n["inputs"]]
    if policy.get("early_skip"):
        shorten_skips(nodes, tensors)
    for block, rows in policy.get("tiles", {}).items():
        tile(nodes, tensors, block, rows, policy.get("merge", False) and block != "b00",
             policy.get("project", False))
    for block, cols in policy.get("columns", {}).items():
        tile_columns(nodes, tensors, block, cols)


def fusion_schedules(target):
    controls = schedules(target)
    if target == "a512":
        winner = controls["d4merge16"]
        return {"stock": {}, "d4merge16": winner,
                "d4project16": {"b70": 4, "ffn": dict(winner["ffn"], project=True)}}
    return {"stock": {}, "merge32": controls["merge32"], "share": {"ffn": {"share_convert": True}},
            "project32": {"ffn": dict(controls["merge32"]["ffn"], project=True)}}


def decoder_band_schedules():
    """Hold the four-row attention schedule fixed while varying the final FFN working set."""
    # Two concurrent 512 x rows x 128 U16 expansions span 2, 4, 6 or 8 MiB.
    # These are logical sizes. Only the compiler decides which tensors alias.
    return {"stock": {}, "e6d4": schedules("a512")["e6d4"], **{
        f"d4merge{rows}": {"b70": 4, "ffn": {"tiles": {"b70": rows}, "merge": True}}
        for rows in (16, 8, 24, 32)
    }}


def schedules(target):
    if target == "a384":
        return {"stock": {}, **{
            f"merge{rows}": {"ffn": {"tiles": {"b70": rows}, "merge": True}}
            for rows in (16, 32)
        }}
    if target == "b640":
        return {
            "stock": {},
            "merge16": {"ffn": {"tiles": {"b30": 16}, "merge": True}},
            "merge32": {"ffn": {"tiles": {"b30": 32}, "merge": True}},
            "both24": {"ffn": {"tiles": {"b00": 24, "b30": 24}}},
            "col320": {"ffn": {"columns": {"b00": 320, "b30": 320}}},
            "conv_hoist": {"ffn": {"share_convert": True, "early_skip": True}},
        }
    if target == "b512":
        return {
            "stock": {},
            "both24": {"ffn": {"tiles": {"b00": 24, "b30": 24}}},
            "col256": {"ffn": {"columns": {"b00": 256, "b30": 256}}},
            "conv_hoist": {"ffn": {"share_convert": True, "early_skip": True}},
        }
    check(target in ("a512", "b384"), "Unsupported FFN target")
    if target == "a512":
        decoder = {"tiles": {"b70": 16}}
        merged = dict(decoder, merge=True)
        return {"stock": {}, "e6d4": {"b00": 6, "b70": 4},
                "dec16": {"ffn": decoder}, "merge16": {"ffn": merged},
                "d4merge16": {"b70": 4, "ffn": merged},
                "d4both16": {"b70": 4, "ffn": {"tiles": {"b00": 16, "b70": 16}, "merge": True}}}
    return {"stock": {}, "early": {"ffn": {"early_skip": True}},
            "enc32": {"ffn": {"tiles": {"b00": 32}}},
            "merge32": {"ffn": {"tiles": {"b30": 32}, "merge": True}},
            "both32": {"ffn": {"tiles": {"b00": 32, "b30": 32}, "merge": True, "early_skip": True}}}


def liveness(nodes, tensors, decoder):
    """Logical bytes in export order, including inputs until their last read.

    Count every result before retiring its inputs. HTP can fuse operations,
    alias views or change the order, so never use this as measured traffic.
    """
    sizes = {i: (prod(shape(t)) * int(t[2]) + 7) // 8
             for i, t in enumerate(tensors) if t[1] != "3"}
    last = {v: j for j, n in enumerate(nodes) for v in n["inputs"] if v in sizes}
    live = {i: -1 for i in sizes if tensors[i][1] == "1"}
    intervals = []
    peaks = {}
    # Logical boundary results only. A backend can alias a slice, fuse a
    # join or change the layout entirely, so this is not a copy counter.
    bands = {}
    for j, node in enumerate(nodes):
        check(all(v in live or v not in sizes for v in node["inputs"]), "Non-topological input")
        for tid in node["outputs"]:
            check(tid not in live and tid in sizes, "Invalid activation")
            live[tid] = j
        name = node["name"]
        block = name.split("_", 1)[0]
        if name.startswith(block + "_tile"):
            band = bands.setdefault(block, {"slices": 0, "slice_bytes": 0, "join_bytes": 0,
                                            "projection_shapes_mkn": []})
            if node["type"] == "StridedSlice":
                band["slices"] += 1
                band["slice_bytes"] += sizes[node["outputs"][0]]
            elif node["type"] == "Conv2d":
                _, h, w, k = shape(tensors[node["inputs"][0]])
                n = shape(tensors[node["outputs"][0]])[-1]
                dims = [h*w, k, n]
                if dims not in band["projection_shapes_mkn"]:
                    band["projection_shapes_mkn"].append(dims)
        elif block in bands and node["type"] == "Concat" and all(
                tensors[i][0].startswith(block + "_tile") for i in node["inputs"]):
            bands[block]["join_bytes"] += sizes[node["outputs"][0]]
            bands[block]["count"] = len(node["inputs"])
        size = sum(sizes[i] for i in live)
        scopes = ["graph"]
        if name.startswith("b00_"):
            scopes.append("encoder")
        elif name.startswith((decoder + "_", "m" + decoder[1:] + "_")):
            scopes.append("decoder")
        for scope in scopes:
            if scope not in peaks or peaks[scope]["bytes"] < size:
                peaks[scope] = {"bytes": size, "at": name,
                                "live": {tensors[i][0]: sizes[i] for i in live}}
        for tid in set(node["inputs"]):
            if last.get(tid) == j:
                start = live.pop(tid)
                intervals.append({"tensor": tensors[tid][0], "bytes": sizes[tid],
                                  "from": start, "to": j, "span": j - start})
    check(all(tensors[i][1] == "2" for i in live), "Unused intermediate")
    intervals.sort(key=lambda x: x["span"] * x["bytes"], reverse=True)
    return {"peak": peaks, "long_lived": intervals[:10], "bands": bands}


def verify(old_n, old_t, new_n, new_t, policy):
    """Check emitted slice/concat dataflow, static inputs and FP32 band boundaries."""
    import numpy as np
    from scipy.special import expit, ndtr

    if policy.get("share_convert"):
        def signature(nodes, ts):
            return [(n["name"], n["type"], n["params"], [ts[i][0] for i in n["inputs"]],
                     [ts[i][:-1] for i in n["outputs"]]) for n in nodes]
        expected = deepcopy(old_n)
        transform(expected, old_t, {"share_convert": True})
        check(signature(expected, old_t) == signature(new_n, new_t), "Changed conversion consumers")

    # The two skip conversions are pure reorders. Check operation, original
    # input, quantizer and consumers by name after graph ID compaction.
    if policy.get("early_skip"):
        def conversion(nodes, tensors, name):
            op, = [n for n in nodes if n["name"] == name]
            out, = op["outputs"]
            src, = op["inputs"]
            uses = [(n["name"], n["inputs"].index(out)) for n in nodes if out in n["inputs"]]
            return op["type"], op["params"], tensors[src], tensors[out], uses
        for name in ("m28_skc", "m30_skc"):
            # If the merge is tiled the original conversion feeds slices.
            old = conversion(old_n, old_t, name)
            new = conversion(new_n, new_t, name)
            compare = 4 if name == "m30_skc" and policy.get("merge") else 5
            check(old[:compare] == new[:compare], f"Changed skip {name}")

    rng = np.random.default_rng(3108)
    for block, rows in policy.get("tiles", {}).items():
        merge = policy.get("merge", False) and block != "b00"
        start, end, external, h, w, outputs = region(old_n, old_t, block, merge, policy.get("project", False))
        original = old_n[start:end]
        # Use every row and eight columns. All operations except the 2x
        # expansion are pointwise. Each graph shares the same FP32 probes.
        values = {tid: rng.standard_normal((h//s, 8//s, 32), dtype=np.float32)
                  for tid, s in external.items()}

        def evaluate(node, inputs):
            kind = node["type"]
            x = inputs[0]
            if kind == "L2Norm":
                eps = next(p["value"] for p in node["params"] if p["name"] == "epsilon")
                return x / np.maximum(np.linalg.norm(x, axis=-1, keepdims=True), np.float32(eps))
            if kind == "Conv2d":
                return x @ inputs[1][0, 0] + inputs[2]
            if kind == "ResizeNearestNeighbor":
                return x.repeat(2, axis=0).repeat(2, axis=1)
            if kind == "ElementWiseAdd":
                return x + inputs[1]
            if kind == "ElementWiseMultiply":
                return x * inputs[1]
            if kind == "Sigmoid":
                return expit(x)
            if kind == "Gelu":
                return x * ndtr(x)
            check(kind == "Convert", "Unknown operation in FP32 check")
            return x

        for op in original:
            for i in op["inputs"]:
                if i not in values:
                    check(old_t[i][1] == "3", "Missing FP32 input")
                    dims = shape(old_t[i])
                    if len(dims) == 4 and dims[:3] == (1, 1, 1):
                        dims = dims[-1:]
                    values[i] = rng.standard_normal(dims, dtype=np.float32) * np.float32(0.125)
            values[op["outputs"][0]] = evaluate(op, [values[i] for i in op["inputs"]])

        by_name = {n["name"]: n for n in new_n}
        parts = {i: [] for i in outputs}
        results = {i: [] for i in outputs}
        for a in range(0, h, rows):
            b = min(h, a + rows)
            prefix = f"{block}_tile{a}_"
            mapping, data = {}, {}
            for i, factor in external.items():
                # Tensor IDs may have changed before emitting this block.
                slices = [op for op in new_n if op["name"].startswith(prefix + "slice")
                          and new_t[op["inputs"][0]][0] == old_t[i][0]]
                op, = slices
                bounds = op["params"][0]["values"]
                check(op["type"] == "StridedSlice" and
                      bounds == [0, 1, 1, a//factor, b//factor, 1, 0, w//factor, 1, 0, 32, 1],
                      "Changed tile coverage")
                mapping[i] = op["outputs"][0]
                data[i] = values[i][bounds[3]:bounds[4]]
                t = new_t[mapping[i]]
                check(new_t[op["inputs"][0]] == old_t[i] and t[2:7] == old_t[i][2:7]
                      and shape(t) == (1, (b-a)//factor, w//factor, 32), "Changed slice encoding or shape")
            for ref in original:
                op = by_name[prefix + ref["name"]]
                check(op["type"] == ref["type"] and op["params"] == ref["params"] and
                      len(op["inputs"]) == len(ref["inputs"]), "Changed tile operator")
                for i, j in zip(ref["inputs"], op["inputs"]):
                    if old_t[i][1] == "3":
                        check(new_t[j][:-1] == old_t[i][:-1], "Changed static input")
                        data[i] = values[i]
                    else:
                        check(mapping[i] == j, "Changed intermediate edge")
                out, = ref["outputs"]
                mapping[out] = op["outputs"][0]
                t = new_t[mapping[out]]
                check(t[1:8] == old_t[out][1:8] and int(t[8]) == b-a and t[9:] == old_t[out][9:],
                      "Changed tile shape or encoding")
                data[out] = evaluate(op, [data[i] for i in ref["inputs"]])
            for output in outputs:
                parts[output].append(mapping[output])
                results[output].append(data[output])
        for output in outputs:
            join = by_name[next(n["name"] for n in original if n["outputs"] == [output])]
            check(join["type"] == "Concat" and join["params"] == [dict(name="axis", value=1, kind="uint")]
                  and old_t[output] == new_t[join["outputs"][0]], "Changed FFN boundary")
            check(parts[output] == join["inputs"], "Out-of-order bands")
            check(np.array_equal(values[output], np.concatenate(results[output])), "FP32 tiled result differs")
