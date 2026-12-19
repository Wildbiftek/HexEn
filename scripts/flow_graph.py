"""Compile calibrated, static motion partitions with the project QNN compiler."""

import json

import numpy as np

from scripts import dragonfly_v81 as df
from scripts.tune_npu_strips import require, save


def graph(root, name, steps):
    folder = root / "graphs" / name
    folder.mkdir(parents=True, exist_ok=True)
    tensors, nodes, axes = [], [], {}

    def tensor(label, role, bits, scale, zp, dims, data=None):
        path = "-"
        if data is not None:
            path = label + ".bin"
            data.tofile(folder / path)
        tensors.append(
            list(
                map(str, [label, role, bits, int(data is not None), float(scale), zp, len(dims), *dims, path])
            )
        )
        return len(tensors) - 1

    def vector(k, v):
        return dict(name=k, kind="tensor_u32", shape=[2, 2] if len(v) == 4 else [len(v)], values=v)

    def flag(k, v):
        return dict(name=k, kind="bool", value=v)

    def integer(k, v):
        return dict(name=k, kind="uint", value=v)

    ids = []
    desc = {"inputs": [], "outputs": []}
    for i, g in enumerate(steps):
        op = g["op"]
        key = "t" + str(i)
        dims = g["dims"]
        args = [ids[j] for j in g["src"]]
        params = []
        scale = max(g["peak"] * 1.25, 0.0001) / 32767
        zp = 32768
        if args:
            src = steps[g["src"][0]]
            s0 = src["scale"]
        if op == "input":
            if g.get("unit"):
                scale, zp = 1 / 65535, 0
        elif op == "conv":
            typ = "Conv2d"
            w = np.fromfile(root / name / f"{i}w.raw", "<f4").reshape(g["shape"])
            b = np.fromfile(root / name / f"{i}b.raw", "<f4")
            ws = np.maximum(np.abs(w).max((0, 1, 2)), 1.0e-7) / 127
            ws = np.maximum(ws, np.abs(b) / 2.0e9 / s0)
            bs = ws * s0
            for label, data, bits, scales, axis in ((key + "w", w, 8, ws, 3), (key + "b", b, 32, bs, 0)):
                code = np.rint(data / scales).astype("i1" if bits == 8 else "<i4")
                args.append(tensor(label, 3, bits, max(scales), 0, list(data.shape), code))
                axes[label] = dict(axis=axis, scales=scales.tolist(), offsets=[0] * len(scales))
            params = [
                vector("stride", [g["stride"]] * 2),
                vector("pad_amount", [g["pad"]] * 4),
                vector("dilation", [1, 1]),
                integer("group", 1),
            ]
        elif op == "act":
            if g["alpha"] == 0:
                typ = "Relu"
                scale, zp = 2 * scale / 65535 * 32767, 0
            else:
                typ = "Prelu"
                args.append(
                    tensor(
                        key + "slope",
                        3,
                        16,
                        g["alpha"] / 16384,
                        0,
                        [dims[-1]],
                        np.full(dims[-1], 16384, "<u2"),
                    )
                )
        elif op == "add":
            typ = "ElementWiseAdd"
        elif op == "shuffle":
            typ = "DepthToSpace"
            scale, zp = s0, src["zp"]
            params = [vector("block_size", [2, 2]), integer("mode", 1)]
        elif op == "cat":
            typ = "Concat"
            params = [integer("axis", 3)]
        elif op == "cut":
            typ = "StridedSlice"
            scale, zp = s0, src["zp"]
            _, h, w, channels = dims
            params = [
                dict(
                    name="ranges",
                    shape=[4, 3],
                    kind="tensor_i32",
                    values=[0, 1, 1, 0, h, 1, 0, w, 1, g["start"], g["start"] + channels, 1],
                )
            ]
        elif op == "attention":
            q, k, v = args
            tokens = dims[2]
            shape = [1, 1, tokens, tokens]
            scores = tensor(key + "scores", 0, 16, max(0.1, g["bound"] * 1.25) / 32767, 32768, shape)
            prob = tensor(key + "prob", 0, 16, 1 / 65535, 0, shape)
            nodes.append(
                dict(
                    name=key + "scores",
                    type="MatMul",
                    inputs=[q, k],
                    outputs=[scores],
                    params=[flag("transpose_in1", True)],
                )
            )
            nodes.append(
                dict(
                    name=key + "prob",
                    type="Softmax",
                    inputs=[scores],
                    outputs=[prob],
                    params=[integer("axis", 3), dict(name="beta", kind="float", value=1.0)],
                )
            )
            typ = "MatMul"
            args = [prob, v]
        elif op == "pool":
            typ = "PoolAvg2d"
            scale, zp = s0, src["zp"]
            params = [
                vector("filter_size", [2, 2]),
                vector("stride", [2, 2]),
                vector("pad_amount", [0] * 4),
                flag("count_pad_for_edges", False),
            ]
        elif op == "up":
            typ = "ResizeNearestNeighbor" if g["nearest"] else "ResizeBilinear"
            scale, zp = s0, src["zp"]
            params = [flag("align_corners", False), flag("half_pixel_centers", not g["nearest"])]
        else:
            raise ValueError(op)
        role = 1 if op == "input" else 2 if g.get("output") else 0
        g.update(scale=float(scale), zp=zp)
        index = tensor(key, role, 16, scale, zp, dims)
        if role:
            desc["inputs" if role == 1 else "outputs"].append(dict(shape=dims, scale=float(scale), zp=zp))
        ids.append(index)
        if args:
            nodes.append(dict(name=key, type=typ, inputs=args, outputs=[index], params=params))
    lint = df.lint_graph(nodes, tensors)
    require(lint["ok"], str(lint.get("findings")))
    save(folder / "graph.json", nodes)
    save(folder / "axis_scales.json", axes)
    (folder / "tensors.txt").write_text("".join(" ".join(t) + "\n" for t in tensors))
    return desc


def lower(home):
    traces = json.loads((home / "stages.json").read_text())
    meta = {name: graph(home, name, steps) for name, steps in traces.items()}
    save(home / "layout.json", meta)
    save(
        home / "session.json",
        dict(
            format="dlss5_hexagon_unified_v1",
            preset="motion",
            share_mode="same_name",
            context_options=dict(weight_sharing=False),
            graph_options=dict(
                vtcm_mb=8,
                opt_level=3,
                rpc_polling_us=1000,
                dcvs_burst=True,
                sleep_latency_us=10,
                hmx_timeout_us=30000,
                zero_copy_ion=True,
            ),
            graphs=[
                dict(name=n, graph="graphs/" + n, graph_options=dict(dlbc=False, opt_level=3)) for n in meta
            ],
            bench_chains=[],
        ),
    )
