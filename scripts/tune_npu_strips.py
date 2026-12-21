"""Search Swin strip or FFN band schedules on exported HexEn graphs.

Keep the source ladder, weights, quantizers and
production context read-only. Each trial gets an isolated one-graph context.
"""
from __future__ import annotations

import argparse
import copy
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import math
import os
from pathlib import Path
import statistics
import subprocess
import sys
import tempfile

from scripts import npu_ffn

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_TARGETS = ("b384", "a512")
TARGETS = {"b384": ("preset-b", 384, "b30"), "a512": ("preset-a", 512, "b70"),
           "a384": ("preset-a", 384, "b70"), "a448": ("preset-a", 448, "b70"), "a640": ("preset-a", 640, "b70"), "b512": ("preset-b", 512, "b30"),
           "b448": ("preset-b", 448, "b30"), "b640": ("preset-b", 640, "b30")}


def opt_level(target):
    return 2 if target == "a640" else 3


OPS = ("qs ks vs qr1 qt1 qr2 kr1 kt1 kr2 vr1 vt1 vr2 sc lg pr at u1 u2 u3").split()
TYPES = (["StridedSlice"] * 3 + ["Reshape", "Transpose", "Reshape"] * 3 +
         ["MatMul", "ElementWiseAdd", "Softmax", "MatMul", "Reshape", "Transpose", "Reshape"])


def read(path):
    return json.loads(path.read_bytes())


def save(path, obj):
    tmp = path.with_suffix(".tmp")
    tmp.write_text(json.dumps(obj, indent=2, allow_nan=False) + "\n", encoding="utf-8")
    tmp.replace(path)


def require(condition, message):
    if not condition:
        raise ValueError(message)


def layout(rows, width):
    """Shapes for one contiguous set of rows of independent 8 by 8 windows."""
    r1, t1 = [rows, 8, width, 256], [rows, width, 8, 256]
    spatial = [1, 8 * rows, 8 * width, 32]
    head = [1, rows * width, 64, 32]
    score = [1, rows * width, 64, 64]
    return [spatial] * 3 + [r1, t1, head] * 3 + [score] * 3 + [head, t1, r1, spatial]


def partition(height, step):
    if isinstance(step, list):
        require(len(step) >= 2 and all(type(n) is int and n > 0 for n in step)
                and sum(step) == height, "Invalid explicit strip partition")
        return step.copy()
    require(0 < step < height, "Need at least two nonempty strips")
    return [min(step, height - start) for start in range(0, height, step)]


def inspect_block(nodes, tensors, block):
    """Reject unexpected lowerings instead of guessing how to rewrite them."""
    prefix = block + "_h0s"
    first = next(i for i, n in enumerate(nodes) if n["name"] == prefix + "0_qs")
    end = next(i for i, n in enumerate(nodes) if n["name"] == block + "_scat0")
    cat = nodes[end]
    require(cat["type"] == "Concat" and cat["params"][0]["value"] == 1 and
            end - first == len(OPS) * len(cat["inputs"]), f"{block}: unsupported concatenation")
    batch, h, w, channels = map(int, tensors[cat["outputs"][0]][7:11])
    require(batch == 1 and channels == 32 and h % 8 == w % 8 == 0, "Expected 8x8 C32 windows")
    sizes, signature, start = [], None, 0
    for k, tid in enumerate(cat["inputs"]):
        rows = int(tensors[tid][8]) // 8
        require(rows > 0, "Empty strip")
        sizes.append(rows)
        offset = first + k * len(OPS)
        strip = nodes[offset:offset + len(OPS)]
        ids, sig = {}, []
        for j, (node, dims) in enumerate(zip(strip, layout(rows, w // 8))):
            name = f"{prefix}{k}_{OPS[j]}"
            out, = node["outputs"]
            t = tensors[out]
            require(node["type"] == TYPES[j] and node["name"] == t[0] == name and
                    t[1] == "0" and t[6] == "4" and list(map(int, t[7:11])) == dims and
                    t[-1] == "-", f"{name}: unexpected tensor or operation")
            params = copy.deepcopy(node["params"])
            if j < 3:
                bounds = params[0]["values"]
                require(bounds == [0, 1, 1, start*8, (start+rows)*8, 1, 0, w, 1, 0, 32, 1],
                        f"{name}: noncontiguous or strided input")
                bounds[3:5] = [0, 0]
            elif node["type"] == "Transpose":
                require(params[0]["values"] == [0, 2, 1, 3], f"{name}: unexpected packing")
            elif node["type"] == "Softmax":
                require(params[0]["name"] == "axis" and params[0]["value"] == 3,
                        f"{name}: normalization must stay inside each window")
            sig.append(([ids.get(x, x) for x in node["inputs"]], params, t[1:7]))
            ids[out] = name.split("_")[-1]
        require(out == tid and (signature is None or sig == signature),
                f"{block}: inconsistent strip dataflow, attributes or quantizers")
        start += rows
        signature = sig
    require(start * 8 == h, "Incomplete window coverage")
    return first, end, sizes, w // 8


def reschedule(nodes, tensors, block, step):
    first, end, old, width = inspect_block(nodes, tensors, block)
    sizes = partition(sum(old), step)
    require(max(sizes) * width <= 384, "Exceeds window limit")
    if sizes == old:
        return
    cat = nodes[end]
    cat["inputs"] = []
    replacement, start = [], 0
    for k, rows in enumerate(sizes):
        ids = {}
        for j, dims in enumerate(layout(rows, width)):
            n = copy.deepcopy(nodes[first + j])
            n["name"] = f"{block}_h0s{k}_{OPS[j]}"
            n["inputs"] = [ids.get(x, x) for x in n["inputs"]]
            if j < 3:
                n["params"][0]["values"][3:5] = [8 * start, 8 * (start + rows)]
            out, = n["outputs"]
            t = tensors[out].copy()
            t[0] = n["name"]
            t[7:11] = list(map(str, dims))
            n["outputs"] = [len(tensors)]
            ids[out] = len(tensors)
            tensors.append(t)
            replacement.append(n)
        cat["inputs"].append(n["outputs"][0])
        start += rows
    nodes[first:end] = replacement
    inspect_block(nodes, tensors, block)


def load_graph(src):
    return (read(src / "graph.json"),
            [line.split() for line in (src / "tensors.txt").read_text().splitlines()])


def apply_plan(nodes, tensors, plan, src=None):
    if "transforms" in plan:
        require(src is not None, "Transform plans require source graph directory")
        require("kt_notrans5d" not in plan["transforms"] or bool(str(plan.get("changed_premise") or "").strip()), "Rank-5 kt_notrans5d requires explicit changed_premise in PGO")
        from scripts.dragonfly_study import apply_transform
        width = int(tensors[0][9]) if tensors and len(tensors[0]) > 9 else int(src.name.split("_")[-1])
        apply_transform(nodes, tensors, "+".join(plan["transforms"]), width, src)
    for block, step in plan.items():
        if block in ("windows", "norm", "transforms", "partition", "changed_premise"):
            continue
        if block == "ffn":
            npu_ffn.transform(nodes, tensors, step)
        else:
            reschedule(nodes, tensors, block, step)
    if "windows" in plan:
        from scripts.npu_windows import specialize
        for block, mode in plan["windows"].items():
            specialize(nodes, tensors, block, mode, src)
    if "norm" in plan:
        from scripts.npu_norm import rewrite
        require(src is not None and not ("windows" in plan or "ffn" in plan), "Unsupported normalization plan")
        rewrite(nodes, tensors, plan["norm"], read(src / "axis_scales.json"))
    require(len(nodes) < 8000, "Schedule exceeds the strip tuner node budget")


def emit_graph(src, dst, plan):
    nodes, tensors = load_graph(src)
    apply_plan(nodes, tensors, plan, src)
    # Compact IDs after dropping obsolete strip outputs. Static files stay in
    # the original bundle, referenced relative to this trial's graph directory.
    used = sorted({i for n in nodes for i in n["inputs"] + n["outputs"]})
    remap = {old: new for new, old in enumerate(used)}
    live = [tensors[i] for i in used]
    require(len({t[0] for t in live}) == len(live), "Duplicate tensor name")
    available = {i for i in used if tensors[i][1] in ("1", "3")}
    for n in nodes:
        require(available.issuperset(n["inputs"]), f"Missing input at {n['name']}")
        available.update(n["outputs"])
        for key in ("inputs", "outputs"):
            n[key] = [remap[i] for i in n[key]]
    for t in live:
        if t[-1] != "-":
            t[-1] = Path(os.path.relpath(src / t[-1], dst)).as_posix()
    dst.mkdir(parents=True, exist_ok=True)
    save(dst / "graph.json", nodes)
    (dst / "tensors.txt").write_text("".join(" ".join(t) + "\n" for t in live), encoding="utf-8")
    (dst / "axis_scales.json").write_bytes((src / "axis_scales.json").read_bytes())
    return len(nodes)


def prepare(bundle, directory, target, plan):
    preset, res, _ = TARGETS[target]
    name = f"g_{res}"
    s = read(bundle / "session.json")
    require(s["preset"] == preset, "Bundle preset mismatch")
    graph, = [g for g in s["graphs"] if g["name"] == name]
    src = bundle / "graphs" / name
    directory.mkdir(parents=True, exist_ok=True)
    path = directory / "graph" if plan else src
    if plan:
        emit_graph(src, path, plan)
    graph["graph"] = Path(os.path.relpath(path, ROOT)).as_posix()
    s["graph_options"].update(vtcm_mb=8, opt_level=opt_level(target), dcvs_burst=True,
                              sleep_latency_us=10, hmx_timeout_us=30000, zero_copy_ion=True)
    graph.setdefault("graph_options", {}).update(dlbc=True, opt_level=opt_level(target))
    s["graph_options"]["rpc_polling_us"] = 1000
    s["graphs"] = [graph]
    s["bench_chains"] = []
    save(directory / "session.json", s)


def plans(target, rows=None):
    """Choose a small factorial search or a caller's list of encoder/decoder pairs."""
    decoder = TARGETS[target][2]
    defaults = {"b384": [(2, 3), (4, 2), (2, 2)], "a512": [(6, 4), (4, 5)], "a448": [(2,4),(2,3),(3,4)],
                "a384": [(7, 4), (4, 6), (4, 4)], "a640": [(3, 4), (4, 4), (4, 2)], "b512": [(3, 4), (4, 4), (4, 2), (3, 5)],
                "b448": [(4, 3), (2, 5), (4, 5), (4, 4), (2, 4), (3, 5)],
                "b640": [(2, 4), (4, 4), (4, 2)]}
    result = {"stock": {}}
    for enc, dec in rows or defaults[target]:
        require(enc > 0 and dec > 0, "Expected positive encoder and decoder rows")
        if target == "a640":
            # Shifted decoder pads to 81 windows. Keep both strips within the O2 working set.
            require(enc * 80 <= 384 and dec * 81 <= 384, "A640 allows at most four window rows")
        result[f"e{enc}d{dec}"] = {"b00": enc, decoder: dec}
    return result


def graph_info(bundle, target):
    preset, res, decoder = TARGETS[target]
    manifest = read(bundle / "unified_manifest.json")
    require(manifest["preset"] == preset, "Wrong preset")
    info, = [g for g in manifest["graphs"] if g["name"] == f"g_{res}"]
    require(info["in_bits"] == info["out_bits"] == 16, "Expected U16 graph boundaries")
    src = bundle / "graphs" / info["name"]
    nodes, ts = load_graph(src)
    require(list(map(int, ts[0][7:11])) == [1, info["field"][1], res, 32], "Unexpected input size")
    output, = [t for t in ts if t[1] == "2"]
    require(list(map(int, output[7:11])) == [1, info["field"][1], res, 4], "Unexpected output size")
    info["strips"] = {b: inspect_block(nodes, ts, b)[2] for b in ("b00", decoder)}
    return info


def features(bundle, info, frame_list):
    """Deterministic U16 parity probes, including optional local 2880x1800 BGRA.

    Construct the reset-lane feature pack in NumPy. Both graphs receive the
    same tensor. This checks the NPU boundary, not NEON rounding or composition.
    """
    import numpy as np
    from nrprobe.image_features import gaussian
    w, h = info["field"]
    pack = (bundle / info["weights_file"]).read_bytes()
    require(pack.startswith(b"NRHYB002"), "Unexpected CPU weight pack")
    lift = np.frombuffer(pack, dtype="<f4", count=512, offset=52).reshape(16, 32)
    f = np.zeros((h, w, 16), np.float32)
    f[:, :, :3] = gaussian(h, w, 3108)
    f[:, :, [3, 11, 12]] = 1
    f[:, :, 13:15] = -1
    y, x = np.indices((h, w), dtype=np.float32)
    images = [np.zeros((h, w, 3), np.float32), np.ones((h, w, 3), np.float32),
              np.stack([x / w, y / h, (x + y) % 2], axis=-1),
              np.random.default_rng(3108).random((h, w, 3), dtype=np.float32)]
    if frame_list:
        from PIL import Image
        paths = [Path(line.strip()) for line in frame_list.read_text(encoding="utf-8-sig").splitlines()
                 if line.strip()]
        require(paths, "Empty frame list")
        for path in paths:
            if not path.is_absolute():
                path = frame_list.parent / path
            require(path.stat().st_size == 2880 * 1800 * 4, f"Expected 2880x1800 BGRA: {path}")
            im = Image.frombytes("RGB", (2880, 1800), path.read_bytes(), "raw", "BGRX")
            images.append(np.asarray(im.resize((w, h), Image.Resampling.BILINEAR), np.float32) / 255)
    for rgb in images:
        f[:, :, 4:7] = f[:, :, 7:10] = (rgb - 0.5) * 0.125
        q = np.rint((f @ lift) / info["in_scale"]) + info["in_zp"]
        yield np.clip(q, 0, 65535).astype("<u2").tobytes()


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def invoke(exe, home, args, log, env, timeout=1800):
    with log.open("w", encoding="utf-8") as stream:
        p = subprocess.run([exe, home, *args], cwd=ROOT, env=env, stdout=stream,
                           stderr=subprocess.STDOUT, timeout=timeout)
    if p.returncode:
        raise RuntimeError(f"{args[0]} failed ({p.returncode}), see {log}")


def infer(exe, env, home, info, inputs, folder):
    folder.mkdir(parents=True, exist_ok=True)
    records = [{"in": os.path.relpath(path, folder), "out": f"{i}.out"}
               for i, path in enumerate(inputs)]
    for item in records:
        # Never accept stale inference results on a resumed trial.
        (folder / item["out"]).unlink(missing_ok=True)
    save(folder / "manifest.json", {"frames": records})
    invoke(exe, home, ["--infer-graph", info["name"], folder], folder / "infer.log", env)
    expected = math.prod(info["field"]) * 4 * 2
    outputs = [folder / item["out"] for item in records]
    require(outputs and all(p.stat().st_size == expected for p in outputs), "Invalid inference outputs")
    return [digest(p) for p in outputs]


def rail_estimate(samples, window, runs, rail):
    """Estimate gross rail mJ per inference from sustained, in-window samples."""
    from scripts.benchmark_sustained_session import window_power
    stats = window_power(samples, window).get(rail)
    if not stats or runs <= 0:
        return None
    return stats["mean_w"] * (window[1] - window[0]) / runs


def measure(exe, env, home, name, runs, index, sampler):
    invoke(exe, home, ["--bench-multi", str(runs)], home / f"round{index}.log", env)
    report = read(home / "bench.json")
    require(report["zero_copy_ion"] and report["fixed_power_applied"] and report["runs"] == runs,
            "Benchmark did not confirm ION, fixed power votes and requested iteration count")
    graph = report["graphs"][name]
    window = graph["timed_epoch_ms"]
    samples = sampler.snapshot_samples() if sampler else []
    result = {"median_ms": graph["qnn_ms"]["median"], "p95_ms": graph["qnn_ms"]["p95"],
              "pattern_sha256": graph["out_sha256"], "window": window,
              "npu_mj": rail_estimate(samples, window, runs, "NPU"),
              "soc_mj": rail_estimate(samples, window, runs, "SOC")}
    save(home / f"round{index}.json", result)
    return result

def fp32_strip_check(before, after, width):
    """Verify all window boundaries, attention batches and the inverse pack in FP32."""
    import numpy as np
    rng = np.random.default_rng(3108)
    shape = (sum(before) * 8, width * 8, 32)
    qkv = rng.standard_normal((3, *shape), dtype=np.float32)
    bias = rng.standard_normal((64, 64), dtype=np.float32)

    def forward(sizes):
        result = np.empty(shape, np.float32)
        pos = 0
        for r in sizes:
            section = slice(pos, pos + r * 8)
            def pack(t):
                return t[section].reshape(r, 8, width, 256).transpose(0, 2, 1, 3).reshape(1, r*width, 64, 32)
            q, k, v = map(pack, qkv)
            logits = (q @ k.swapaxes(-1, -2)) * np.float32(0.125) + bias
            prob = np.exp(logits - logits.max(axis=-1, keepdims=True))
            out = (prob / prob.sum(axis=-1, keepdims=True)) @ v
            result[section] = out.reshape(r, width, 8, 256).transpose(0, 2, 1, 3).reshape(r*8, width*8, 32)
            pos += r * 8
        require(pos == shape[0], "Window partition lost rows")
        return result

    require(np.array_equal(forward(before), forward(after)), "FP32 window parity failed")


def check_plan(src, trial, plan):
    old_n, old_t = load_graph(src)
    new_n, new_t = load_graph(trial)
    def static_inputs(folder, tensors):
        return {t[0]: (t[1:-1], (folder / t[-1]).resolve() if t[-1] != "-" else None)
                for t in tensors if t[1] == "3"}
    require(static_inputs(src, old_t) == static_inputs(trial, new_t), "Changed static tensor bindings")
    require((src / "axis_scales.json").read_bytes() == (trial / "axis_scales.json").read_bytes(),
            "Changed per-axis scales")
    if "norm" in plan or "transforms" in plan:
        with tempfile.TemporaryDirectory(dir=trial.parent) as tmp:
            other=Path(tmp)
            emit_graph(src,other,plan)
            require(load_graph(other)==(new_n,new_t),"Transform plan or encoding changed")
        if "transforms" in plan:
            from scripts.dragonfly_v81 import lint_graph
            lint = lint_graph(new_n, new_t, opt_level=3 if "640" not in src.name or "preseta" not in str(src).lower() else 2)
            require(lint["ok"], f"Transform lint failed: {lint['findings']}")
    if "windows" in plan:
        # Rebuild from the immutable source, including ID compaction and all quantizers.
        from scripts.npu_windows import verify
        with tempfile.TemporaryDirectory(dir=trial.parent) as tmp:
            path = Path(tmp)
            emit_graph(src, path, plan)
            require(load_graph(path) == (new_n, new_t), "Window specialization changed")
        for block in plan["windows"]:
            first, end, before, width = inspect_block(old_n, old_t, block)
            after = partition(sum(before), plan[block]) if block in plan else before
            verify(old_n, old_t, block, after, width)
            if before != after:
                fp32_strip_check(before, after, width)
    for block in plan:
        if block in ("windows", "norm", "transforms", "partition", "changed_premise") or block in plan.get("windows", {}):
            continue
        if block == "ffn":
            npu_ffn.verify(old_n, old_t, new_n, new_t, plan[block])
            continue
        _, _, before, width = inspect_block(old_n, old_t, block)
        _, _, after, width2 = inspect_block(new_n, new_t, block)
        require(width == width2, "Changed width")
        if before != after:
            fp32_strip_check(before, after, width)


def source_key(bundle, info, lib):
    """Bind expensive cached compiles to content, not just the graph name."""
    folder = bundle / "graphs" / info["name"]
    paths = [bundle / "session.json", bundle / "unified_manifest.json",
             bundle / "context/context.bin", bundle / info["weights_file"],
             folder / "graph.json", folder / "axis_scales.json", folder / "tensors.txt",
             lib / "QnnHtp.dll", lib / "QnnSystem.dll"]
    paths.extend(sorted({folder / t[-1] for t in load_graph(folder)[1] if t[-1] != "-"}))
    key = hashlib.sha256()
    for p in paths:
        key.update(digest(p).encode())
    return key.hexdigest()


def receipt(folder, key, plan):
    files = ["session.json", "compile.json", "context/context.bin"]
    if plan:
        files += ["graph/graph.json", "graph/tensors.txt", "graph/axis_scales.json"]
    return {"source": key, "plan": plan, "files": {f: digest(folder / f) for f in files}}


def compile_trial(bundle, target, home, key, plan, exe, env):
    marker = home / "receipt.json"
    name = f"g_{TARGETS[target][1]}"
    src = bundle / "graphs" / name
    if marker.exists():
        require(read(marker) == receipt(home, key, plan), f"Cache changed. Use a fresh --output for {home.name}")
        if plan:
            check_plan(src, home / "graph", plan)
    else:
        if home.exists() and any(home.iterdir()):
            require((home / "pending.json").is_file() and
                    read(home / "pending.json") == {"source": key, "plan": plan},
                    f"Unrecognized or stale trial {home}. Use a fresh --output")
        home.mkdir(parents=True, exist_ok=True)
        save(home / "pending.json", {"source": key, "plan": plan})
        prepare(bundle, home, target, plan)
        if plan:
            check_plan(src, home / "graph", plan)
        print(f"  Compiling {home.name}", flush=True)
        invoke(exe, home, ["--compile-multi"], home / "compile.log", env)
    report = read(home / "compile.json")
    htp = report["compiled_htp"][name]
    require(htp["vtcm_MB"] == 8 * 1024**2 and htp["hvx_threads"] == 8 and
            htp["optimization_level"] == opt_level(target) and htp["dlbc"] == 1,
            "Unexpected compiler settings for this target")
    if not marker.exists():
        save(marker, receipt(home, key, plan))
        if (home / "pending.json").is_file():
            (home / "pending.json").unlink()
    nodes, tensors = load_graph(home / "graph" if plan else src)
    blocks = ("b00", TARGETS[target][2])
    strips = {}
    for b in blocks:
        if "transforms" in plan or b in plan.get("windows", {}) or plan.get("norm",{}).get(b)=="packed":
            width = inspect_block(*load_graph(src), b)[3]
            sc_rows = [int(tensors[n["outputs"][0]][8])
                       for n in nodes if n["name"].startswith(b + "_h0s") and n["name"].endswith("_sc")]
            if sc_rows and all(v >= width and v % width == 0 for v in sc_rows):
                strips[b] = [v // width for v in sc_rows]
            else:
                try:
                    strips[b] = inspect_block(nodes, tensors, b)[2]
                except (StopIteration, ValueError):
                    strips[b] = [inspect_block(*load_graph(src), b)[2][0]]
        else:
            strips[b] = inspect_block(nodes, tensors, b)[2]
    score = {n["name"]: tensors[n["outputs"][0]] for n in nodes
             if n["name"].startswith(blocks) and n["name"].endswith("_sc")}
    peak = {b: max((math.prod(map(int, t[7:11])) * int(t[2]) // 8
                    for name, t in score.items() if name.startswith(b + "_h0")), default=0) for b in blocks}
    if not peak.get(blocks[0]):
        peak = {b: max((math.prod(map(int, t[7:11])) * int(t[2]) // 8
                        for name, t in score.items() if name.startswith(b + "_")), default=0) for b in blocks}
    parity = "exact" if plan else "control"
    if plan == {"ffn": {"early_skip": True}}:
        parity = "reorder only"
    elif plan == {"ffn": {"share_convert": True}}:
        parity = "identical conversion"
    return {"rows": strips, "peak_score_bytes": peak, "nodes": len(nodes),
            "logical": npu_ffn.liveness(nodes, tensors, blocks[1]), "ffn": plan.get("ffn", {}),
            "spill_bytes": htp["spill_fill_buffer_bytes"], "binary_bytes": report["binary_bytes"],
            "compile_s": report["total_compile_ms"] / 1000, "fp32": parity}


def rank(trials):
    """Gate on fidelity, tail latency, spill, consistency and any available energy evidence."""
    def aggregate(row):
        for key in ("median_ms", "p95_ms", "npu_mj", "soc_mj"):
            values = [r[key] for r in row["rounds"]]
            row[key] = statistics.median(values) if None not in values else None

    base = trials["stock"]
    aggregate(base)
    hashes = {r["pattern_sha256"] for r in base["rounds"]}
    require(len(hashes) == 1, "Unstable stock pattern output")
    winners = []
    for label, row in trials.items():
        if label == "stock" or "rounds" not in row:
            continue
        require(len(row["rounds"]) == len(base["rounds"]), "Unpaired timings")
        aggregate(row)
        reasons = []
        if not row["exact"] or any(r["pattern_sha256"] not in hashes for r in row["rounds"]):
            reasons.append("output mismatch")
        if row["spill_bytes"] > base["spill_bytes"]:
            reasons.append("more spill")
        if row["p95_ms"] > base["p95_ms"]:
            reasons.append("higher p95")
        wins = sum(a["median_ms"] < b["median_ms"] for a, b in zip(row["rounds"], base["rounds"]))
        row["median_wins"] = wins
        row["speedup_pct"] = 100 * (1 - row["median_ms"] / base["median_ms"])
        if row["speedup_pct"] < 1 or wins * 4 < len(base["rounds"]) * 3:
            reasons.append("no consistent 1% gain")
        for key in ("npu_mj", "soc_mj"):
            if (row[key] is None) != (base[key] is None) or (
                    base[key] is not None and row[key] > base[key]):
                reasons.append(f"{key} missing or higher")
        row["rejected"] = reasons
        if not reasons:
            winners.append(label)
    return min(winners, key=lambda k: trials[k]["median_ms"], default="stock")


def order(labels, index):
    # Every pair of rounds reverses the entire sequence. Rotate the first
    # position across pairs to avoid consistently testing stock at the ends.
    shift = (index // 2) % len(labels)
    seq = labels[shift:] + labels[:shift]
    return seq[::-1] if index % 2 else seq


def write_summary(root, report):
    def metric(value):
        return f"{value:.3f}" if value is not None else "—"

    lines = [
        f"# Hexagon {report.get('mode', 'strip')} search · {report['target']}", "",
        f"Timing pick **{report['timing_pick']}**. The installed ladder is unchanged.", "",
        f"{report['inputs']} parity probes, {report['rounds']} rounds, "
        f"{report['runs']} timed calls per graph per round using the {report['runtime']} runtime.", "",
        "| Schedule | Nodes | Spill MiB | Median ms | p95 ms | NPU mJ | SoC mJ | Decision |",
        "|---|---:|---:|---:|---:|---:|---:|---|",
    ]
    for label, row in report["trials"].items():
        if "error" in row:
            lines.append(f"| {label} | — | — | — | — | — | — | Failed, see summary.json |")
            continue
        schedule = " / ".join(str(max(v)) for v in row["rows"].values())
        status = ", ".join(row.get("rejected", [])) or ("Control" if label == "stock" else "Eligible")
        values = [metric(row.get(k)) for k in ("median_ms", "p95_ms", "npu_mj", "soc_mj")]
        lines.append(f"| {label} ({schedule}) | {row['nodes']} | {row['spill_bytes']/2**20:.3f} | "
                     + " | ".join(values) + f" | {status} |")
    lines.extend(["", "Schedules show maximum encoder / decoder window rows. "
                  "Spill is allocated buffer capacity. Timing is for isolated graphs.",
                  "A dash means unavailable. The SoC rail includes the NPU."])
    if report["trials"]["stock"].get("profile"):
        lines.extend(["","## Compiled attribution","",
                      "One synthetic diagnostic input. Counters are aggregate work. Clean timings above decide selection.",
                      "A zero node assignment may reflect fusion or missing attribution.","",
                      "| Schedule | Positive nodes | Work Mcycles | Work change | L2Norm Mcycles |",
                      "|---|---:|---:|---:|---:|"])
        for label,row in report["trials"].items():
            if p:=row.get("profile"):
                norm=p["operator_cycles"].get("L2Norm")
                shown=f"{norm/1e6:.2f}" if norm else "—"
                lines.append(f"| {label} | {p['positive']}/{p['source_count']} | {p['work_cycles']/1e6:.2f} | "
                             f"{p['work_change_pct']:+.2f}% | {shown} |")
    if report.get("norm_ranking"):
        lines.extend(["", "## Q/K site priority", "", f"Ranked by `{report['ranking_metric']}`.", "",
                      "| Pair | Million cycles |", "|---|---:|"])
        for pair in report["norm_ranking"]:
            value = metric(pair["cycles"]/1e6 if pair["cycles"] else None)
            lines.append(f"| {pair['block']} | {value} |")
    if report.get("trace_report"):
        lines.extend(["", f"Local trace comparison at `{report['trace_report']}` from the repository root."])
    if not report["energy_complete"]:
        lines.extend(["", "**Energy comparison incomplete.** Latency alone cannot establish a power saving."])
    if report.get("ffn"):
        lines.extend(["", "## Logical activation peaks", "",
                      "Export order, before HTP fusion, aliasing or rescheduling. "
                      "These estimates exclude static weights and do not measure DDR traffic.", "",
                      "Band I/O sums the results of the added slices and joins, which may be views.", "",
                      "| Schedule | Graph MiB | First block MiB | Final block MiB | Band I/O MiB | Graph peak at | Exact probes |",
                      "|---|---:|---:|---:|---:|---|---:|"])
        for label, row in report["trials"].items():
            if "error" in row:
                continue
            peak = row["logical"]["peak"]
            sizes = " | ".join(metric(peak[k]["bytes"] / 2**20) for k in ("graph", "encoder", "decoder"))
            exact = report["inputs"] - len(row["mismatched_probes"])
            io = sum(b["slice_bytes"] + b["join_bytes"] for b in row["logical"]["bands"].values())
            lines.append(f"| {label} | {sizes} | {io / 2**20:.3f} | `{peak['graph']['at']}` | {exact}/{report['inputs']} |")
    if report.get("render_check", {}).get("presets"):
        check = report["render_check"]
        status = "matched" if check["exact"] else "differed"
        lines.extend(["", f"Full-resolution renders ({', '.join(check['presets'])}) {status} on "
                      f"{check['frames_per_preset']} images per preset."])
    (root / "summary.md").write_text("\n".join(lines) + "\n", encoding="utf-8")


def standalone_presets(manifest, name):
    # At 640 the two-pass presets depend on a smaller graph that is absent
    # from a single-graph trial. Always use the actual ladder bindings.
    return [p for p in manifest["presets"] if p["pass1"] == name and not p.get("tile_ref")
            and (p["pass2"] == name if p["is_2x"] else not p.get("pass2"))]


def stage_winner(bundle, home, report):
    """Expose only the timed graph's self-contained presets to --config."""
    label = report["timing_pick"]
    require(report["complete"] and label != "stock", "No winning trial to stage")
    row = report["trials"][label]
    require(row["exact"] and not row["rejected"], "Failed trial checks")
    manifest = read(bundle / "unified_manifest.json")
    name = report["graph"]
    graph, = [g for g in manifest["graphs"] if g["name"] == name]
    graph["weights_file"] = Path(os.path.relpath(bundle / graph["weights_file"], home)).as_posix()
    graph["nodes"] = row["nodes"]
    manifest["graphs"] = [graph]
    manifest["presets"] = standalone_presets(manifest, name)
    manifest["default_preset"] = next(p["id"] for p in manifest["presets"] if not p["is_2x"])
    output = home / "unified_manifest.json"
    if output.exists():
        require(read(output) == manifest, "Refusing to overwrite a different trial manifest")
    else:
        save(output, manifest)
    return manifest["default_preset"]


def verify_rendered_winner(bundle, home, frames_list, env):
    """Compare full-resolution sequences with identical histories and no saved game captures."""
    from scripts.run_universal_overlay import build_overlay
    exe = build_overlay()
    sources = [(frames_list.parent / line.strip()).resolve(strict=True)
               for line in frames_list.read_text(encoding="utf-8-sig").splitlines() if line.strip()]
    require(sources and all(p.stat().st_size == 2880 * 1800 * 4 for p in sources), "Bad BGRA input")
    trial = read(home / "unified_manifest.json")
    graph, = trial["graphs"]
    bindings = standalone_presets(read(bundle / "unified_manifest.json"), graph["name"])
    presets = [p["id"] for p in bindings]
    require(bool(presets) and trial["presets"] == bindings and len(set(presets)) == len(presets),
            "Trial does not cover the standalone presets in the installed ladder")
    hashes = {}
    for label, model in (("installed", bundle), ("trial", home)):
        hashes[label] = {}
        for preset in presets:
            with tempfile.TemporaryDirectory(dir=home.parent) as tmp:
                work = Path(tmp).resolve()
                outputs = [work / f"{i}.bgra" for i in range(len(sources))]
                frames = [dict(in_bgra=str(src), out_bgra=str(dst))
                          for src, dst in zip(sources, outputs, strict=True)]
                spec = work / "jobs.json"
                save(spec, {"jobs": [dict(name=preset, preset=preset, frames=frames, temporal=.30,
                                         native_mode=True, reset_temporal_per_frame=False)]})
                subprocess.run([exe, "--config", model, "--threads", "8", "--render-batch", spec],
                               env=env, cwd=ROOT, stdout=subprocess.DEVNULL, check=True,
                               timeout=max(120, len(sources) * 3))
                require(all(p.stat().st_size == 2880 * 1800 * 4 for p in outputs), "Short render")
                hashes[label][preset] = [digest(p) for p in outputs]
    return {"exact": hashes["installed"] == hashes["trial"], "frames_per_preset": len(sources),
            "presets": presets, "hashes": hashes}


def tune(args, target, bundle):
    from nrprobe.dependency_check import resolve_runtime_sdk, sdk_htp_environment
    from scripts.convert_dlss5_weights import ensure_unified_compiler
    from scripts.benchmark_sustained_session import TelemetrySampler, sample_system_telemetry_once

    info = graph_info(bundle, target)
    root = (args.output / target).resolve()
    require(not root.is_relative_to(bundle) and not bundle.is_relative_to(root),
            "Use a separate tuning directory outside the bundle")
    if args.norm_budget:
        candidates = {"stock": {}}
    elif args.decoder_bands:
        require(not info.get("schedule"), "Use a stock unscheduled --bundle for the decoder sweep")
        candidates = npu_ffn.decoder_band_schedules()
    elif args.fusion:
        candidates = npu_ffn.fusion_schedules(target)
    else:
        candidates = npu_ffn.schedules(target) if args.ffn else plans(target, args.rows)
    src = bundle / "graphs" / info["name"]
    ns, ts = load_graph(src)
    for label, plan in candidates.items():
        nodes, tensors = copy.deepcopy(ns), copy.deepcopy(ts)
        apply_plan(nodes, tensors, plan,src)
        peak = npu_ffn.liveness(nodes, tensors, TARGETS[target][2])["peak"]["graph"]
        print(f"{target} {label}: {len(nodes)} nodes, {peak['bytes']/2**20:.3f} MiB "
              f"logical peak at {peak['at']}", flush=True)
    if args.list:
        if args.norm_budget:
            from scripts.npu_norm import prioritize
            print("Eligible Q/K sites (ranked only after profiling):", [r["block"] for r in prioritize(ns,ts,None)])
        return

    lib, _ = resolve_runtime_sdk(bundle_dir=bundle)
    require(lib is not None, "Missing QAIRT SDK")
    env = sdk_htp_environment(lib) if args.sdk_htp else None
    exe = ensure_unified_compiler(lib)
    key = source_key(bundle, info, lib)
    mode = "norm" if args.norm_budget else "bands" if args.decoder_bands else "fusion" if args.fusion else "ffn" if args.ffn else ""
    reports = root / mode
    reports.mkdir(parents=True, exist_ok=True)
    report = {"target": target, "opt_level": opt_level(target), "source_sha256": key, "graph": info["name"], "ffn": bool(mode and mode!="norm"),
              "mode": mode or "strip",
              "baseline_rows": info["strips"], "runs": args.runs, "rounds": args.rounds,
              "runtime": "sdk" if args.sdk_htp else "system", "trials": {}}
    trials = report["trials"]
    checkpoint = reports / "progress.json"
    # Independent graphs may be finalized in parallel. Never overlap the timing
    # or parity phases with a compiler job from this search.
    def build(label):
        return compile_trial(bundle, target, root / label, key, candidates[label], exe, env)

    traces = {}
    def timeline(folder):
        from scripts import v81_trace
        if folder not in traces:
            traces[folder] = v81_trace.summarize(folder)
        return traces[folder]

    if args.norm_budget:
        from scripts import npu_norm, v81_profile
        if args.seed_control:
            # Profile an earlier identical single-grid source while still
            # compiling a matched stock arm with the proposed layouts.
            from scripts import fidelity_cliff
            from scripts.fidelity_control import graph_key
            seed=fidelity_cliff.control(f"{target}-o{opt_level(target)}")
            require(seed is not None,"Missing retained one-grid control")
            seed_cfg,seed_src=v81_profile.source_graph(seed)
            with tempfile.TemporaryDirectory(dir=reports) as tmp:
                prepare(bundle,Path(tmp),target,{})
                expected=read(Path(tmp)/"session.json")
            seed_cfg["graphs"][0]["graph"]=expected["graphs"][0]["graph"]
            require(seed_cfg==expected and graph_key(seed_src)==graph_key(src),
                    "Retained profile seed is not equivalent to the requested graph")
        else:
            build("stock")
            seed=root/"stock"
        folder,baseline=v81_profile.profile(seed,trace=args.optrace)
        report["ranking_seed"]=baseline["key"]
        require(baseline["usable"],"Missing or incomplete stock counters. No inferred zero-cost sites.")
        counters = baseline
        report["ranking_metric"] = "detailed_work_cycles"
        if args.optrace:
            from scripts import v81_trace
            counters = v81_trace.norm_counters(timeline(folder), baseline)
            report["ranking_metric"] = "l2_dominant_path_cycles"
        report["norm_ranking"]=npu_norm.prioritize(ns,ts,counters)
        candidates=npu_norm.plans(report["norm_ranking"],args.norm_budget)
        report["plans"]=candidates
        print("Profile-guided candidates:",list(candidates),flush=True)
    with ThreadPoolExecutor(max_workers=args.jobs) as pool:
        pending = {label: pool.submit(build, label) for label in candidates}
        for label, job in pending.items():
            try:
                trials[label] = job.result()
                print(f"  {label}: {trials[label]['spill_bytes']/2**20:.3f} MiB spill allocation", flush=True)
            except (RuntimeError, ValueError, subprocess.TimeoutExpired) as exc:
                if label == "stock":
                    raise
                trials[label] = {"error": str(exc)}
                print(f"  {label}: {exc}", file=sys.stderr)
            save(checkpoint, report)
    if args.compile_only:
        require(not any("error" in row for row in trials.values()), "One or more trials failed")
        return

    with tempfile.TemporaryDirectory(dir=root) as scratch:
        temp = Path(scratch)
        inputs = []
        for i, data in enumerate(features(bundle, info, args.frames_list)):
            path = temp / f"{i}.in"
            path.write_bytes(data)
            inputs.append(path)
        expected = infer(exe, env, bundle, info, inputs, temp / "installed")
        report["inputs"] = len(inputs)
        report["bytes_compared_per_graph"] = len(inputs) * math.prod(info["field"]) * 8
        report["input_sha256"] = [digest(p) for p in inputs]
        report["installed_output_sha256"] = expected
        for label, row in trials.items():
            if "error" in row:
                continue
            actual = infer(exe, env, root / label, info, inputs, temp / label)
            row["exact"] = actual == expected
            row["mismatched_probes"] = [i for i, pair in enumerate(zip(actual, expected))
                                        if pair[0] != pair[1]]
            if row["exact"]:
                row["rounds"] = []
            else:
                row["rejected"] = ["installed output mismatch"]
            save(checkpoint, report)
        require(trials["stock"]["exact"], "Single-graph control differs from installed output")

    labels = [label for label, row in trials.items() if row.get("exact")]
    if args.profile or args.norm_budget or args.optrace:
        from scripts import v81_profile
        compared = {}
        for label in labels:
            folder,profile=v81_profile.profile(root/label,trace=args.optrace)
            require(profile["usable"],f"Incomplete {label} counters, inspect {folder}")
            if label=="stock":
                if args.norm_budget:
                    v81_profile.comparison(baseline,profile,folder)
                baseline=profile
            elif profile["output_sha"]!=baseline["output_sha"]:
                row=trials[label]
                row.pop("rounds")
                row["exact"]=False
                row["rejected"]=["diagnostic output mismatch"]
                row["rejected_profile"]=profile["key"]
                save(checkpoint,report)
                continue
            trials[label]["profile"]=v81_profile.comparison(baseline,profile,folder)
            if args.optrace:
                timeline(folder)
                compared[label] = folder
            print("Profile",label,trials[label]["profile"]["work_change_pct"],flush=True)
            save(checkpoint,report)
        labels = [label for label in labels if trials[label]["exact"]]
        if args.optrace:
            from scripts import v81_trace
            identity = {label: traces[path]["key"] for label,path in compared.items()}
            output = v81_profile.HOME / "comparisons" / v81_profile.key(identity)[:20] / "comparison.html"
            v81_trace.trace_report(list(compared.values()), output, list(compared))
            report["trace_report"] = str(output.relative_to(ROOT))
            print("Compiled comparison", output, flush=True)
    available = sample_system_telemetry_once().get("power_mw", {})
    sampler = TelemetrySampler() if any(k in available for k in ("NPU", "SOC")) else None
    # Make a default round long enough for the 1 Hz sampler when accessible.
    runs = args.runs or ({"b384": 1600, "b448": 1200, "a384": 430, "a448": 350, "a512": 270, "a640": 100, "b512": 900, "b640": 600}[target] if sampler else 120)
    report["runs"] = runs
    report["sampled_rails"] = [k for k in ("NPU", "SOC") if k in available]
    try:
        if sampler:
            sampler.start()
            sampler.wait_for_first_sample()
        for index in range(args.rounds):
            for label in order(labels, index):
                token = f"{mode}{index}" if mode else index
                timed = measure(exe, env, root / label, info["name"], runs, token, sampler)
                trials[label]["rounds"].append(timed)
                print(f"  {index+1}/{args.rounds} {label}: {timed['median_ms']:.3f} ms "
                      f"p95 {timed['p95_ms']:.3f} ms", flush=True)
                save(checkpoint, report)
    finally:
        if sampler:
            sampler.stop()
    report["timing_pick"] = rank(trials)
    report["energy_complete"] = all(trials[k][rail] is not None for k in labels
                                    for rail in ("soc_mj", "npu_mj"))
    report["complete"] = not any("error" in row for row in trials.values())
    staged = None
    if args.stage_winner and report["complete"] and report["timing_pick"] != "stock":
        home = root / report["timing_pick"]
        marker = home / "unified_manifest.json"
        existed = marker.exists()
        preset = stage_winner(bundle, home, report)
        if args.verify_render:
            # A failed render must not leave a new launchable trial behind or
            # remove an older manifest supplied by the user.
            staged_hash = digest(marker)
            try:
                result = verify_rendered_winner(bundle, home, args.frames_list, env)
                report["render_check"] = result
                require(result["exact"], "Full-resolution render mismatch. Keep stock.")
            except BaseException:
                if not existed and marker.is_file() and digest(marker) == staged_hash:
                    marker.unlink()
                report["trials"][report["timing_pick"]]["rejected"].append("render verification failed")
                report["timing_pick"] = "stock"
                report["complete"] = False
                save(reports / "summary.json", report)
                write_summary(reports, report)
                save(checkpoint, report)
                raise
            print(f"  Exact renders for {result['frames_per_preset']} inputs per preset")
        staged = f'  Experimental single-graph overlay: --config "{home}" --preset {preset}'
    save(reports / "summary.json", report)
    write_summary(reports, report)
    save(checkpoint, report)
    print(f"  Report: {reports / 'summary.json'}")
    for label, row in trials.items():
        if row.get("rejected"):
            print(f"  {label}: {', '.join(row['rejected'])}")
    print(f"{target} timing pick: {report['timing_pick']}. Energy data complete: "
          f"{report['energy_complete']}. No installed files changed.", flush=True)
    if staged:
        print(staged)
    return report


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--target", choices=[*TARGETS, "both"], default="both")
    ap.add_argument("--bundle", type=Path, help="Override a single target's unified bundle")
    ap.add_argument("--output", type=Path, default=ROOT / "results" / "npu_autotune")
    ap.add_argument("--sdk-htp", action="store_true", help="Use the local SDK runtime for subprocesses")
    ap.add_argument("--profile",action="store_true",help="Collect isolated signed SDK diagnostics before clean measurements")
    ap.add_argument("--seed-control",action="store_true",help="Use a verified private one-grid control for ranking and rebuild stock alongside the candidates")
    ap.add_argument("--optrace",action="store_true",help="Also compile separate instrumented contexts and decode matched schematics")
    modes = ap.add_mutually_exclusive_group()
    modes.add_argument("--norm-budget",type=int,choices=range(1,13),
                       help="Rank C32 Q/K pairs by attributed cycles and screen up to N exact layouts")
    modes.add_argument("--ffn", action="store_true", help="Test FFN bands, decoder merge and skip lifetimes")
    modes.add_argument("--decoder-bands", action="store_true", help="Compare merged A512 FFN bands at 8/16/24/32 rows")
    modes.add_argument("--fusion", action="store_true", help="Carry decoder bands through attention projections")
    ap.add_argument("--verify-render", action="store_true",
                    help="Compare all standalone RGB-JBU renders to the installed ladder")
    ap.add_argument("--stage-winner", action="store_true",
                    help="Expose a timing winner via --config in its trial folder, using the source weights")
    ap.add_argument("--rows", nargs="+", help="Encoder,decoder pairs for one target, e.g. 2,3 4,2 2,2")
    ap.add_argument("--frames-list", type=Path, help="Optional 2880x1800 BGRA paths, one per line")
    ap.add_argument("--rounds", type=int, default=4, help="Even, at least four")
    ap.add_argument("--runs", type=int, help="Timed calls per round (auto for 1 Hz power sampling)")
    ap.add_argument("--jobs", type=int, choices=range(1, 5), default=1,
                    help="Parallel graph compiles only. Inference measurements stay serialized.")
    ap.add_argument("--compile-only", action="store_true")
    ap.add_argument("--list", action="store_true", help="Show schedules and node counts without compiling")
    args = ap.parse_args()
    if args.seed_control and not args.norm_budget:
        ap.error("--seed-control needs --norm-budget")
    if (args.norm_budget or args.profile or args.optrace) and not (args.sdk_htp or args.list):
        ap.error("Use --sdk-htp for matching diagnostics and clean measurements")
    if args.norm_budget and (args.rows or args.compile_only or args.stage_winner):
        ap.error("--norm-budget is a measured research screen, with no staging or manual strips")
    if (args.profile or args.optrace) and args.compile_only:
        ap.error("Profiling needs execution")
    if args.verify_render and not (args.stage_winner and args.frames_list):
        ap.error("--verify-render requires --stage-winner and --frames-list")
    if args.stage_winner and (args.list or args.compile_only):
        ap.error("--stage-winner requires a timing run")
    if args.decoder_bands and (args.target != "a512" or args.rows):
        ap.error("--decoder-bands requires --target a512 and cannot use --rows")
    if args.ffn and args.target not in (*DEFAULT_TARGETS, "both", "a384", "b640"):
        ap.error("FFN schedules require b384, b640, a384 or a512")
    if args.fusion and args.target not in (*DEFAULT_TARGETS, "both"):
        ap.error("Fusion schedules require b384 or a512")
    if (args.ffn or args.fusion) and args.rows:
        ap.error("--ffn and --fusion use fixed controls and cannot be combined with --rows")
    if args.target == "both" and (args.bundle or args.rows):
        ap.error("Select one target with --bundle or --rows")
    if args.rounds < 4 or args.rounds % 2 or (args.runs is not None and args.runs < 20):
        ap.error("Use an even number of rounds >= 4 and at least 20 timed runs")
    if args.rows:
        try:
            args.rows = [tuple(map(int, token.split(","))) for token in args.rows]
            if any(len(pair) != 2 or min(pair) <= 0 for pair in args.rows):
                raise ValueError
        except ValueError:
            ap.error("--rows expects positive integer pairs such as 2,3 4,2")
    from scripts.run_universal_overlay import resolve_default_bundle
    failed = False
    for target in DEFAULT_TARGETS if args.target == "both" else [args.target]:
        try:
            bundle = args.bundle or resolve_default_bundle("unified" if TARGETS[target][0] == "preset-b" else "unified_preseta")
            from scripts.fidelity_control import device
            from contextlib import nullcontext
            with (nullcontext() if args.list else device()):
                report = tune(args, target, bundle.resolve())
            if report and not report["complete"]:
                failed = True
        except (OSError, ValueError, KeyError, RuntimeError, subprocess.SubprocessError, StopIteration) as exc:
            print(f"{target}: {exc}", file=sys.stderr)
            failed = True
    return int(failed)


if __name__ == "__main__":
    raise SystemExit(main())
