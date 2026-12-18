"""Paired signed V81 Dragonfly optimization campaigns on the fidelity_v1 infrastructure.

Uses fidelity_control, fidelity_cliff, fidelity_player, gap_graphs, gap_replay (gap_chain.exe),
qk_results.decide, v81_profile, and v81_trace. Never writes to installed models/ bundles.
"""
from __future__ import annotations

import argparse
from collections import defaultdict
from concurrent.futures import ThreadPoolExecutor, as_completed
from copy import deepcopy
import json
from pathlib import Path
import statistics
import subprocess
import tempfile

from scripts import (
    decoder_study,
    dragonfly_keys,
    distilled_transforms as dt,
    fused_qk_norm,
    window_fusion,
    dragonfly_v81 as df,
    fidelity_c32,
    fidelity_cliff as cliff,
    fidelity_control as control,
    fidelity_interior as interior,
    fidelity_player as player,
    gap_graphs as g,
    gap_replay,
    npu_ffn,
    v81_profile,
    v81_trace,
)
from scripts.fidelity_control import ROOT, q
from scripts.qk_results import decide

HOME = v81_profile.HOME / "dragonfly"
A640_O3_MAX_STAGE_NODES = 2500
A640_O3_LAYOUTS = {
    "tune_sides_4600_o3edges": ("sides", (0, 4, 8, 69)),
    "tune_light_4600_o3edges": ("light", (0, 4, 8, 61, 65, 69)),
}


def apply_kt_notrans(nodes: list[dict], tensors: list[list[str]], mode: str = "4d") -> int:
    """Pre-transpose attention K windows to [1, W, 32, 64] so Q*K^T MatMul uses transpose_in1=False.

    mode="4d": inserts a rank-4 Transpose([0, 1, 3, 2]) on kr2 -> [1, W, 32, 64].
    mode="5d": folds the transpose into K's window pack via rank-5 Transpose([0, 2, 4, 1, 3])
               with zero added nodes.
    """
    q.require(mode in ("4d", "5d"), f"Unsupported kt_notrans mode: {mode}")
    producer = {o: idx for idx, n in enumerate(nodes) for o in n["outputs"]}
    consumers: dict[int, list[int]] = defaultdict(list)
    for idx, n in enumerate(nodes):
        for tid in n["inputs"]:
            consumers[tid].append(idx)

    rewritten = 0
    new_nodes: list[dict] = []
    for idx, op in enumerate(nodes):
        if op["type"] == "MatMul":
            t1_param = next((p for p in op.get("params", []) if p.get("name") == "transpose_in1"), None)
            if t1_param and t1_param.get("value") is True:
                kr2_tid = op["inputs"][1]
                kr2_t = tensors[kr2_tid]
                kr2_dims = list(map(int, kr2_t[7:-1]))
                q.require(
                    len(kr2_dims) == 4 and kr2_dims[3] == 32 and len(consumers[kr2_tid]) == 1,
                    f"Unexpected K tensor for {op['name']}: {kr2_dims}",
                )
                done_5d = False
                if mode == "5d" and kr2_dims[2] == 64:
                    kr2_idx = producer.get(kr2_tid)
                    if kr2_idx is not None and nodes[kr2_idx]["type"] == "Reshape":
                        kt1_tid = nodes[kr2_idx]["inputs"][0]
                        kt1_idx = producer.get(kt1_tid)
                        if (
                            kt1_idx is not None
                            and nodes[kt1_idx]["type"] == "Transpose"
                            and len(consumers[kt1_tid]) == 1
                        ):
                            kr1_tid = nodes[kt1_idx]["inputs"][0]
                            kr1_idx = producer.get(kr1_tid)
                            if (
                                kr1_idx is not None
                                and nodes[kr1_idx]["type"] == "Reshape"
                                and len(consumers[kr1_tid]) == 1
                            ):
                                ks_tid = nodes[kr1_idx]["inputs"][0]
                                ks_dims = list(map(int, tensors[ks_tid][7:-1]))
                                if (
                                    len(ks_dims) == 4
                                    and ks_dims[0] == 1
                                    and ks_dims[3] == 32
                                    and ks_dims[1] % 8 == 0
                                    and ks_dims[2] % 8 == 0
                                    and (ks_dims[1] // 8) * (ks_dims[2] // 8) == kr2_dims[1]
                                ):
                                    r_win, c_win = ks_dims[1] // 8, ks_dims[2] // 8
                                    tensors[kr1_tid] = tensors[kr1_tid][:6] + [
                                        "5", str(r_win), "8", str(c_win), "8", "32", "-"
                                    ]
                                    tensors[kt1_tid] = tensors[kt1_tid][:6] + [
                                        "5", str(r_win), str(c_win), "32", "8", "8", "-"
                                    ]
                                    nodes[kt1_idx]["params"] = [{
                                        "name": "perm",
                                        "values": [0, 2, 4, 1, 3],
                                        "shape": [5],
                                        "kind": "tensor_u32",
                                    }]
                                    tensors[kr2_tid] = tensors[kr2_tid][:6] + [
                                        "4", "1", str(r_win * c_win), "32", "64", "-"
                                    ]
                                    t1_param["value"] = False
                                    done_5d = True
                                    rewritten += 1
                if not done_5d:
                    kt2_tid = len(tensors)
                    kt2_name = kr2_t[0] + "_t"
                    kt2_t = kr2_t[:6] + ["4", str(kr2_dims[0]), str(kr2_dims[1]), str(kr2_dims[3]), str(kr2_dims[2]), "-"]
                    kt2_t[0] = kt2_name
                    kt2_t[1] = "0"
                    tensors.append(kt2_t)
                    new_nodes.append({
                        "name": op["name"] + "_kt",
                        "type": "Transpose",
                        "inputs": [kr2_tid],
                        "outputs": [kt2_tid],
                        "params": [{
                            "name": "perm",
                            "values": [0, 1, 3, 2],
                            "shape": [4],
                            "kind": "tensor_u32",
                        }],
                    })
                    op["inputs"][1] = kt2_tid
                    t1_param["value"] = False
                    rewritten += 1
        new_nodes.append(op)
    nodes[:] = new_nodes
    q.require(rewritten > 0, "No transpose_in1=True MatMul sites found")
    return rewritten


def apply_transform(nodes: list[dict], tensors: list[list[str]], mode: str, width: int, src: Path) -> dict:
    """Apply one or '+'-combined Dragonfly graph transforms in place and return metadata."""
    info = {}
    if mode == "base":
        return info
    tokens = mode.split("+")
    q.require(len(set(tokens)) == len(tokens), f"Duplicate transform token in {mode}")
    end_block = "b70" if any(n["name"] == "b70_end" for n in nodes) else "b30"
    for tok in tokens:
        if tok == "ffn_both24":
            npu_ffn.transform(nodes, tensors, {"tiles": {"b00": 24, end_block: 24}})
            info["ffn_both24"] = {"b00": 24, end_block: 24}
        elif tok == "ffn_col":
            col = width // 2
            q.require(col % 32 == 0, f"Width {width} cannot split cleanly into 32-aligned columns")
            npu_ffn.transform(nodes, tensors, {"columns": {"b00": col, end_block: col}})
            info["ffn_col"] = {"b00": col, end_block: col}
        elif tok == "conv_hoist":
            npu_ffn.transform(nodes, tensors, {"share_convert": True, "early_skip": True})
            info["conv_hoist"] = True
        elif tok == "wave_strips":
            wp = df.wave_strip_plan(nodes, tensors)
            q.apply_plan(nodes, tensors, wp["plan"], src)
            info["wave_strips"] = wp["plan"]
        elif tok in ("key_row", "key_inner", "key_rotate"):
            q.require(len(tokens) == 1, "Keep direct packing trials isolated")
            info[tok] = dragonfly_keys.pack(nodes, tensors, q.read(src/"axis_scales.json"), tok)
        elif tok == "kt_notrans4d":
            info["kt_notrans4d_sites"] = apply_kt_notrans(nodes, tensors, mode="4d")
        elif tok == "kt_notrans5d":
            info["kt_notrans5d_sites"] = apply_kt_notrans(nodes, tensors, mode="5d")
        elif tok in ("qk_256_rows64", "qk_512_rows64", "qk_512_rows8"):
            _, channels, rows = tok.split("_")
            info[tok] = dt.reframe_qk(nodes, tensors, int(rows[4:]), int(channels))
        elif tok in ("qk_rows64", "qk_spatial"):
            info[tok] = dt.reframe_qk(nodes, tensors, 64 if tok == "qk_rows64" else 0)
        elif tok in ("win_in","win_out","win_both"):
            info[tok] = window_fusion.fuse(nodes,tensors,tok)
        elif tok == "kt_crd":
            info["kt_crd"] = dt.apply_kt_crd(nodes, tensors)
        elif tok == "vit_kt_fused":
            info["vit_kt_fused"] = dt.apply_vit_kt_fused(nodes, tensors)
        elif tok == "s2d_qv_d2s":
            info["s2d_qv_d2s"] = dt.apply_s2d_qv_d2s(nodes, tensors)
        elif tok == "split_heads":
            info["split_heads"] = dt.apply_split_heads(nodes, tensors)
        else:
            raise ValueError(f"Unknown dragonfly mode token: {tok}")
    return info


def _compact_and_emit(src: Path, dst: Path, nodes: list[dict], tensors: list[list[str]], axes: dict) -> dict:
    (ops, roles), = g.segment(nodes, tensors, ())
    q.require(len(ops) < 8000, f"Per-graph O3 node budget exceeded ({len(ops)})")
    return g.emit(src, dst, ops, tensors, roles, axes)


def build_single(target: str, base_home: Path, src: Path, cfg: dict, mode: str, sdk_tools) -> Path:
    """Compile one isolated single-graph challenger using fidelity_control.compile_context."""
    q.require(all(t.replace("_","").isalnum() for t in mode.split("+")), "Invalid challenger name")
    exe, env, lib = sdk_tools
    entry, = cfg["graphs"]
    width = int(entry["name"][2:])
    meta = dict(
        version=1,
        target=target,
        mode=mode,
        source=control.graph_key(src),
        session=cfg,
        runtime=control.identity(exe, lib),
        code=[q.digest(Path(p)) for p in (__file__, npu_ffn.__file__, df.__file__, g.__file__,
                                         dragonfly_keys.__file__, q.__file__, dt.__file__)],
    )
    if any(tok.startswith("win_") for tok in mode.split("+")):
        meta["code"].append(q.digest(Path(window_fusion.__file__)))
    if mode == "qk_unit":
        meta["code"].append(q.digest(Path(fused_qk_norm.__file__)))
    token = control.key(meta)
    parent = HOME / target / mode
    parent.mkdir(parents=True, exist_ok=True)
    folder = parent / token[:20]
    graph_rel = entry["graph"]
    q.require(graph_rel == "graphs/" + src.name, f"Unexpected graph path {graph_rel}")

    if control.ready(folder, token):
        q.save(parent / "index.json", dict(key=token, folder=folder.name))
        print("Cached", target, mode, folder.name, flush=True)
        return folder

    with tempfile.TemporaryDirectory(dir=parent) as td:
        trial = Path(td)
        ns, ts = q.load_graph(src)
        axes = q.read(src / "axis_scales.json")
        if mode == "qk_unit":
            unit = trial / "unit.bin"
            unit.write_bytes(b"\x00\x80"*32)
            tinfo = fused_qk_norm.fuse(ns, ts, unit.resolve())
        else:
            tinfo = apply_transform(ns, ts, mode, width, src)
        lint = df.lint_graph(ns, ts, opt_level=entry["graph_options"]["opt_level"])
        q.require(lint["ok"], f"Precompile lint failed: {lint['findings']}")
        score = df.score_graph(ns, ts)
        stage = _compact_and_emit(src, trial / graph_rel, ns, ts, axes)
        q.save(trial / "build.json", dict(meta=meta, transform=tinfo, dragonfly_score=score, stage=stage))
        q.save(trial / "session.json", cfg)
        print("Compile", target, mode, "nodes=", stage["nodes"], "score=", score["composite_score"], flush=True)
        try:
            receipt = control.compile_context(trial, cfg, exe, env, timeout=2400)
        except Exception:
            if (trial / "compile.log").is_file():
                control.shutil.copyfile(trial / "compile.log", parent / "error.log")
            raise
        q.save(trial / "receipt.json", dict(key=token, session_sha=q.digest(trial / "session.json"), **receipt))
        if folder.exists():
            folder.rename(parent / f"invalid-{control.time.time_ns()}")
        folder.mkdir()
        for item in trial.iterdir():
            item.rename(folder / item.name)
    q.save(parent / "index.json", dict(key=token, folder=folder.name))
    print("Ready", target, mode, folder.name, flush=True)
    return folder


def player_inputs_for_control(control_label: str, frames: list[Path]):
    """Extract real player-lifted inputs and raw U16 SHA-256 reference hashes for any control."""
    base = cliff.control(control_label)
    q.require(base is not None, f"Missing private control {control_label}")
    cfg = q.read(base / "session.json")
    entry, = cfg["graphs"]
    w = int(entry["name"][2:])
    k = control.key([
        control_label,
        q.digest(base / "context/context.bin"),
        q.digest(player.binary()),
        [q.digest(p) for p in frames],
        q.digest(base / f"weights_g_{w}.bin"),
        q.digest(base / "unified_manifest.json"),
    ])
    folder = HOME / "inputs" / control_label / k[:20]
    folder.mkdir(parents=True, exist_ok=True)
    record = folder / "record.json"
    if record.exists():
        r = q.read(record)
        if r["key"] == k and all((folder / n).is_file() and q.digest(folder / n) == v for n, v in r["files"].items()):
            return folder, r
    with tempfile.TemporaryDirectory(dir=folder) as tmp:
        work = Path(tmp)
        player.execute(work, base, w, frames, ("reset",))
        rows = []
        hashes = []
        for i in range(len(frames)):
            name = f"{i}.input"
            (work / f"reset-{i}.input").replace(folder / name)
            rows.append(name)
            hashes.append(q.digest(work / f"reset-{i}.raw"))
    files = {n: q.digest(folder / n) for n in rows}
    q.require(len(set(files.values())) == len(rows), "Repeated player inputs")
    q.save(folder / "io.json", dict(frames=rows))
    files["io.json"] = q.digest(folder / "io.json")
    r = dict(key=k, control=control_label, files=files, raw=hashes)
    q.save(record, r)
    return folder, r


def compare_control_contexts(control_label: str, homes: dict[str, Path], frames: list[Path],
                             calls: int, rounds: int, destination: Path) -> dict:
    """Paired alternating gap_chain.exe timing + exact U16 parity for any Preset A or B control."""
    q.require(rounds >= 2 and rounds % 2 == 0 and 4 <= calls <= 1000, "Need even paired rounds")
    exe = gap_replay.binary()
    _, env, lib = control.tools()
    folder, refs = player_inputs_for_control(control_label, frames)
    meta = dict(
        calls=calls,
        rounds=rounds,
        control=control_label,
        inputs=refs,
        identity=control.identity(exe, lib),
        contexts={m: q.read(d / "receipt.json")["binary_sha"] for m, d in homes.items()},
    )
    k = control.key(meta)
    root = destination / k[:20]
    root.mkdir(parents=True, exist_ok=True)
    out = root / "results.json"
    if out.exists():
        r = q.read(out)
        if r["key"] == k:
            return r
    data = {name: [] for name in homes}
    for i in range(rounds):
        with control.device():
            for m in q.order(list(homes), i):
                output = root / f"{i}-{m}.json"
                with output.with_suffix(".log").open("w") as stream:
                    subprocess.run(
                        [exe, homes[m], folder / "io.json", str(calls), "0", output],
                        env=env,
                        cwd=ROOT,
                        stdout=stream,
                        stderr=subprocess.STDOUT,
                        timeout=300,
                        check=True,
                    )
                r = q.read(output)
                q.require(len(r["times"]) == calls and len(r["hashes"]) == len(frames), "Truncated execution")
                data[m].append(r)
                print(control_label, i, m, round(r["total"]["median"], 3), r["hashes"] == refs["raw"], flush=True)
    arms = {name: gap_replay.summary(rows, refs["raw"]) for name, rows in data.items()}
    result = dict(key=k, meta=meta, arms=arms, samples=data)
    q.require(arms["stock"]["exact"], "Replay differs from the stock player")
    q.save(out, result)
    return result


def score_tournament(result: dict, homes: dict[str, Path], baseline_key: str = "base") -> dict:
    """Apply qk_results.decide() against matched control (base or stock)."""
    def samples(m):
        return [s["total"] for s in result["samples"][m]]

    def spill_sum(m):
        htps = q.read(homes[m] / "compile.json")["compiled_htp"].values()
        return sum(h["spill_fill_buffer_bytes"] for h in htps)

    ref = baseline_key if baseline_key in homes else "stock"
    q.require(result["arms"][ref]["exact"], f"Baseline {ref} differs from player")
    rows = {}
    for m in homes:
        row = decide(samples(ref), samples(m), spill_sum(ref), spill_sum(m), result["arms"][m]["exact"])
        if m == "stock":
            row["decision"] = "retained control"
        elif m == ref:
            row["decision"] = "matched fresh control"
        row["stages_ms"] = [round(x, 3) for x in result["arms"][m]["stages"]]
        row["transfer_ms"] = round(result["arms"][m]["transfer"], 4)
        row["handoff_bytes"] = result["arms"][m]["bytes"]
        rows[m] = row
    return rows


# --- Step 4: Heterogeneous O3 Boundary + O2 Interior Partitioned A640 ---


def build_a640_o3edges_session(src: Path, proto: dict, layout_name: str, cuts: tuple[int, ...],
                               dst_root: Path) -> tuple[dict, dict]:
    """Emit partitioned A640 stages with O=3 on small boundary stages and O=2 on the interior."""
    q.require(bool(cuts), "Monolithic A640 O3 is strictly forbidden")
    model = fidelity_c32.Graph(src)
    # Match the retained 4600 interior strip schedule (half=4 on C32, middle=6 on C64)
    for b in interior.blocks(model, 32):
        interior.apply(model, b, 4)
    for b in interior.blocks(model, 64):
        interior.apply(model, b, 6)
    nodes, ts = model.nodes, model.ts
    axes = q.read(src / "axis_scales.json")

    stages = {}
    graphs_cfg = []
    for idx, (ops, roles) in enumerate(g.segment(nodes, ts, cuts)):
        name = f"part{idx}"
        stage_info = g.emit(src, dst_root / "graphs" / name, ops, ts, roles, axes)
        opt = 3 if len(ops) < A640_O3_MAX_STAGE_NODES else 2
        stage_info["opt_level"] = opt
        stages[name] = stage_info
        g_entry = deepcopy(proto)
        g_entry["name"] = name
        g_entry["graph"] = "graphs/" + name
        g_entry["graph_options"] = dict(g_entry.get("graph_options", {}), opt_level=opt, dlbc=True)
        graphs_cfg.append(g_entry)

    q.require(any(g_e["graph_options"]["opt_level"] == 2 for g_e in graphs_cfg),
              "Expected large interior stage to remain at O2")
    q.require(any(g_e["graph_options"]["opt_level"] == 3 for g_e in graphs_cfg),
              "Expected small boundary stages to use O3")
    return stages, graphs_cfg


def build_a640_o3edges(mode: str, sdk_tools) -> Path:
    """Compile one heterogeneous O3+O2 partitioned A640 context."""
    q.require(mode in A640_O3_LAYOUTS, f"Unknown A640 O3-edge mode: {mode}")
    layout_name, cuts = A640_O3_LAYOUTS[mode]
    exe, env, lib = sdk_tools
    home_src, src = g.source(360)
    cfg = q.read(home_src / "session.json")
    proto, = cfg["graphs"]

    meta = dict(
        version=1,
        height=360,
        mode=mode,
        layout=layout_name,
        cuts=cuts,
        o3_max_nodes=A640_O3_MAX_STAGE_NODES,
        base=control.graph_key(src),
        session=q.digest(home_src / "session.json"),
        runtime=control.identity(exe, lib),
        code=[q.digest(Path(p)) for p in (__file__, g.__file__, interior.__file__)],
    )
    token = control.key(meta)
    parent = HOME / "a640" / mode
    parent.mkdir(parents=True, exist_ok=True)
    folder = parent / token[:20]

    if control.ready(folder, token):
        q.save(parent / "index.json", dict(key=token, folder=folder.name))
        print("Cached A640", mode, folder.name, flush=True)
        return folder

    with tempfile.TemporaryDirectory(dir=parent) as td:
        work = Path(td)
        stages, graphs_cfg = build_a640_o3edges_session(src, proto, layout_name, cuts, work)
        cfg["graphs"] = graphs_cfg
        q.save(work / "session.json", cfg)
        q.save(work / "contract.json", dict(meta=meta, stages=stages))
        print(
            "Compile A640",
            mode,
            [(n, s["nodes"], f"O{s['opt_level']}") for n, s in stages.items()],
            flush=True,
        )
        try:
            receipt = control.compile_context(work, cfg, exe, env, timeout=3600)
        except Exception:
            if (work / "compile.log").is_file():
                control.shutil.copyfile(work / "compile.log", parent / "error.log")
            raise
        q.save(work / "receipt.json", dict(key=token, session_sha=q.digest(work / "session.json"), **receipt))
        if folder.exists():
            folder.rename(parent / f"invalid-{control.time.time_ns()}")
        folder.mkdir()
        for item in work.iterdir():
            item.rename(folder / item.name)
    q.save(parent / "index.json", dict(key=token, folder=folder.name))
    print("Ready A640", mode, folder.name, flush=True)
    return folder


def _validation_frames(frames_list: Path) -> list[Path]:
    scenes = player.split(frames_list)
    player.validate_split(scenes)
    frames = [p for v in scenes["validation"].values() for p in v][:4]
    q.require(len(frames) == 4, "Need 4 validation frames")
    return frames


def run_preset_b_campaign(target: str, modes: list[str], frames_list: Path,
                          calls: int, rounds: int, jobs: int, optrace_modes: list[str]) -> dict:
    control_label = f"{target}-o3"
    stock = cliff.control(control_label)
    q.require(stock is not None, f"Missing control {control_label}")
    cfg = q.read(stock / "session.json")
    entry, = cfg["graphs"]
    src = stock / entry["graph"]
    frames = _validation_frames(frames_list)
    sdk_tools = control.tools()
    all_modes = ["base", *[m for m in modes if m != "base"]]

    homes = {"stock": stock}
    failed = {}
    with ThreadPoolExecutor(max_workers=jobs) as pool:
        futs = {pool.submit(build_single, target, stock, src, deepcopy(cfg), m, sdk_tools): m for m in all_modes}
        for fut in as_completed(futs):
            m = futs[fut]
            try:
                homes[m] = fut.result()
            except Exception as err:
                failed[m] = repr(err)
                print("Build failed", target, m, err, flush=True)

    ordered = {"stock": stock, **{m: homes[m] for m in all_modes if m in homes}}
    q.require("base" in ordered and len(ordered) > 2, f"Need base + >=1 challenger ({failed})")
    result = compare_control_contexts(control_label, ordered, frames, calls, rounds, HOME / target / "timing")
    rows = score_tournament(result, ordered, baseline_key="base")
    out_dir = HOME / target / "timing" / result["key"][:20]
    summary = dict(target=target, control=control_label, failed=failed, comparison=rows)
    q.save(out_dir / "comparison.json", summary)
    latest = "keys_comparison.json" if any(m.startswith("key_") for m in modes) else "latest_comparison.json"
    q.save(HOME / target / latest, summary)
    for m, r in rows.items():
        print(f"[{target}] {m:16s} med={r['median_ms']:7.3f}ms p95={r['p95_ms']:7.3f}ms "
              f"gain={r['gain_pct']:+6.2f}% spill={r['spill_MiB']:6.2f}MiB exact={r['exact']} -> {r['decision']}",
              flush=True)

    # Optional Optrace verification on selected exact arms
    if optrace_modes:
        trace_paths = []
        trace_labels = []
        with control.device():
            for m in ["stock", *optrace_modes]:
                if m not in ordered:
                    continue
                if m != "stock" and not rows[m]["exact"]:
                    print("Skip Optrace on non-exact arm:", m, flush=True)
                    continue
                p, _ = v81_profile.profile(ordered[m], trace=True)
                v81_trace.summarize(p)
                trace_paths.append(p)
                trace_labels.append(f"{target}-{m}")
        if len(trace_paths) >= 2:
            v81_trace.trace_report(trace_paths, HOME / target / "optrace_compare.html", trace_labels)
    return summary


def run_a448_campaign(modes: list[str], frames_list: Path, calls: int, rounds: int,
                      jobs: int, optrace_modes: list[str]) -> dict:
    retained, src = decoder_study.source(256)
    cfg = q.read(retained / "session.json")
    frames = _validation_frames(frames_list)
    sdk_tools = control.tools()
    all_modes = ["base", *[m for m in modes if m != "base"]]
    homes = {"stock": retained}
    failed = {}
    with ThreadPoolExecutor(max_workers=jobs) as pool:
        futs = {pool.submit(build_single, "a448", retained, src, deepcopy(cfg), m, sdk_tools): m for m in all_modes}
        for fut in as_completed(futs):
            m = futs[fut]
            try:
                homes[m] = fut.result()
            except Exception as err:
                failed[m] = repr(err)
                print("Build failed a448", m, err, flush=True)
    ordered = {"stock": retained, **{m: homes[m] for m in all_modes if m in homes}}
    q.require("base" in ordered and len(ordered) > 2, f"Need base + >=1 challenger ({failed})")
    result = gap_replay.compare_contexts(256, ordered, frames, calls, rounds, HOME / "a448" / "timing")
    rows = score_tournament(result, ordered, baseline_key="base")
    out_dir = HOME / "a448" / "timing" / result["key"][:20]
    summary = dict(target="a448", failed=failed, comparison=rows)
    q.save(out_dir / "comparison.json", summary)
    q.save(HOME / "a448" / "latest_comparison.json", summary)
    for m, r in rows.items():
        print(f"[a448] {m:16s} med={r['median_ms']:7.3f}ms p95={r['p95_ms']:7.3f}ms "
              f"gain={r['gain_pct']:+6.2f}% spill={r['spill_MiB']:6.2f}MiB exact={r['exact']} -> {r['decision']}",
              flush=True)

    if optrace_modes:
        trace_paths = []
        trace_labels = []
        with control.device():
            for m in ["stock", *optrace_modes]:
                if m not in ordered:
                    continue
                if m != "stock" and not rows[m]["exact"]:
                    continue
                p, _ = v81_profile.profile(ordered[m], trace=True)
                v81_trace.summarize(p)
                trace_paths.append(p)
                trace_labels.append(f"a448-{m}")
        if len(trace_paths) >= 2:
            v81_trace.trace_report(trace_paths, HOME / "a448" / "optrace_compare.html", trace_labels)
    return summary


def run_a640_o3edges_campaign(frames_list: Path, calls: int, rounds: int, jobs: int) -> dict:
    stock, _ = g.source(360)
    light_o2 = g.path(360, "tune_light_4600")
    sides_o2 = g.path(360, "tune_sides_4600")
    q.require(light_o2 is not None and sides_o2 is not None,
              "Missing cached 360-tune_light_4600 or 360-tune_sides_4600")
    frames = _validation_frames(frames_list)
    sdk_tools = control.tools()
    built = {}
    failed = {}
    with ThreadPoolExecutor(max_workers=min(jobs, 2)) as pool:
        futs = {pool.submit(build_a640_o3edges, m, sdk_tools): m for m in A640_O3_LAYOUTS}
        for fut in as_completed(futs):
            m = futs[fut]
            try:
                built[m] = fut.result()
            except Exception as err:
                failed[m] = repr(err)
                print("Build failed A640", m, err, flush=True)

    ordered = {
        "stock": stock,
        "tune_light_4600": light_o2,
        "tune_sides_4600": sides_o2,
    }
    for m in A640_O3_LAYOUTS:
        if m in built:
            ordered[m] = built[m]
    q.require(len(ordered) > 3, f"No A640 O3-edge contexts built ({failed})")

    result = gap_replay.compare_contexts(360, ordered, frames, calls, rounds, HOME / "a640" / "timing")
    vs_stock = score_tournament(result, ordered, baseline_key="stock")
    vs_sides = score_tournament(result, ordered, baseline_key="tune_sides_4600")
    vs_light = score_tournament(result, ordered, baseline_key="tune_light_4600")

    compile_stats = {}
    for m, folder in ordered.items():
        rec = q.read(folder / "receipt.json")
        comp = q.read(folder / "compile.json")["compiled_htp"]
        compile_stats[m] = {
            "seconds": round(rec.get("seconds", 0.0), 1),
            "peak_working_GiB": round(rec["peak_working_bytes"] / 2**30, 2) if rec.get("peak_working_bytes") else None,
            "stages_opt": {k: v["optimization_level"] for k, v in comp.items()},
            "spill_sum_MiB": round(sum(v["spill_fill_buffer_bytes"] for v in comp.values()) / 2**20, 2),
        }

    summary = dict(
        target="a640_o3edges",
        failed=failed,
        compile_stats=compile_stats,
        vs_stock=vs_stock,
        vs_sides_o2=vs_sides,
        vs_light_o2=vs_light,
    )
    out_dir = HOME / "a640" / "timing" / result["key"][:20]
    q.save(out_dir / "comparison.json", summary)
    q.save(HOME / "a640" / "latest_comparison.json", summary)
    for m, r in vs_stock.items():
        print(f"[a640] {m:24s} med={r['median_ms']:7.3f}ms p95={r['p95_ms']:7.3f}ms "
              f"vs_stock={r['gain_pct']:+6.2f}% vs_sides={vs_sides[m]['gain_pct']:+6.2f}% "
              f"spill={r['spill_MiB']:6.2f}MiB exact={r['exact']} stages={r['stages_ms']}",
              flush=True)
    return summary


def run_ranker_calibration() -> dict:
    """Evaluate Dragonfly analytical ranker vs spill and work_cycles across measured trials."""
    records = []
    # Collect from newly run dragonfly single-graph campaigns
    for target in ("b512", "b640", "a448"):
        comp_path = HOME / target / "latest_comparison.json"
        if not comp_path.is_file():
            continue
        comp = q.read(comp_path)["comparison"]
        for mode, row in comp.items():
            if not row.get("exact"):
                continue
            if mode == "stock":
                if target in ("b512", "b640"):
                    folder = cliff.control(f"{target}-o3")
                else:
                    folder, _ = decoder_study.source(256)
            else:
                idx = HOME / target / mode / "index.json"
                if not idx.is_file():
                    continue
                folder = HOME / target / mode / q.read(idx)["folder"]
            cfg = q.read(folder / "session.json")
            src = folder / cfg["graphs"][0]["graph"]
            ns, ts = q.load_graph(src)
            sc = df.score_graph(ns, ts)
            htp, = q.read(folder / "compile.json")["compiled_htp"].values()
            records.append({
                "family": target,
                "label": f"{target}:{mode}",
                "median_ms": row["median_ms"],
                "spill_bytes": htp["spill_fill_buffer_bytes"],
                "dragonfly_score": sc["composite_score"],
                "components": sc["components"],
            })

    # Also add cached Optrace controls (cross-grid & cross-preset correlation!)
    runs_dir = v81_profile.HOME / "runs"
    if runs_dir.is_dir():
        control_timings = {}
        for f in ("a", "b"):
            bp = control.CLIFF / f"installed-{f}" / "baseline.json"
            if bp.is_file():
                for gname, gdata in q.read(bp)["graphs"].items():
                    control_timings[(f"preset-{f}", gname)] = gdata["qnn_ms"]["median"]
        seen_runs = set()
        for d in sorted(runs_dir.iterdir()):
            if not (d / "index.json").is_file():
                continue
            f = d / q.read(d / "index.json")["folder"]
            if not (f / "report.json").is_file():
                continue
            rep = q.read(f / "report.json")
            if not rep.get("trace") or not rep.get("usable"):
                continue
            preset = rep["identity"]["session"]["preset"]
            gname = rep["clean"]["name"]
            dims = rep["clean"]["inputs"][0]["info"]["dimensions"]
            key_r = (preset, gname, tuple(dims))
            if key_r in seen_runs:
                continue
            ms = control_timings.get((preset, gname))
            if ms is None:
                continue
            gpath = Path(rep["identity"]["session"]["graphs"][0]["graph"])
            if not gpath.is_absolute():
                # Resolve via matching control
                ctrl_lbl = f"{preset[-1]}{gname[2:]}-o{rep['clean']['blob']['optimizationLevel']}"
                ch = cliff.control(ctrl_lbl)
                if ch:
                    gpath = ch / gpath
            if not (gpath / "graph.json").is_file():
                continue
            seen_runs.add(key_r)
            ns, ts = q.load_graph(gpath)
            sc = df.score_graph(ns, ts)
            records.append({
                "family": "cross_grid_optrace",
                "label": f"{preset[-1]}{gname[2:]}x{dims[1]}",
                "median_ms": ms,
                "spill_bytes": rep["clean"]["blob"]["spillFillBufferSize"],
                "work_cycles": rep["total_cycles"],
                "dragonfly_score": sc["composite_score"],
                "components": sc["components"],
            })

    by_family = {}
    for fam in sorted({r["family"] for r in records}):
        sub = [r for r in records if r["family"] == fam]
        by_family[fam] = df.evaluate_ranker(sub)
    overall = df.evaluate_ranker(records)
    out = {
        "overall": overall,
        "by_family": by_family,
        "records": records,
        "mojo_probe": df.probe_mojo_toolchain(),
        "k0_k6_floors": {
            "u16_per_win": df.k0_k6_cycle_floor(16, 1),
            "u8_per_win": df.k0_k6_cycle_floor(8, 1),
            "u16_256win": df.k0_k6_cycle_floor(16, 256),
            "u8_256win": df.k0_k6_cycle_floor(8, 256),
        },
    }
    HOME.mkdir(parents=True, exist_ok=True)
    q.save(HOME / "ranker_eval.json", out)
    print(json.dumps({"overall": overall, "by_family": by_family}, indent=2), flush=True)
    return out


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument(
        "--campaign",
        choices=("b512", "b640", "a448", "a640_o3edges", "ranker"),
        required=True,
    )
    ap.add_argument("--modes", nargs="+", help="Override challenger modes")
    ap.add_argument("--frames-list", type=Path, default=ROOT / "results/npu_main/unique.txt")
    ap.add_argument("--calls", type=int, default=24)
    ap.add_argument("--rounds", type=int, default=4)
    ap.add_argument("--jobs", type=int, default=3)
    ap.add_argument("--optrace", nargs="*", default=[], help="Exact challenger modes to Optrace-verify")
    args = ap.parse_args()

    if args.campaign == "b512":
        modes = args.modes or ["ffn_both24", "ffn_col", "conv_hoist", "wave_strips", "kt_notrans4d", "kt_notrans5d"]
        run_preset_b_campaign("b512", modes, args.frames_list, args.calls, args.rounds, args.jobs, args.optrace)
    elif args.campaign == "b640":
        modes = args.modes or ["ffn_both24", "ffn_col", "conv_hoist", "wave_strips", "kt_notrans4d", "kt_notrans5d"]
        run_preset_b_campaign("b640", modes, args.frames_list, args.calls, args.rounds, args.jobs, args.optrace)
    elif args.campaign == "a448":
        modes = args.modes or ["kt_notrans4d", "kt_notrans5d"]
        run_a448_campaign(modes, args.frames_list, args.calls, args.rounds, args.jobs, args.optrace)
    elif args.campaign == "a640_o3edges":
        run_a640_o3edges_campaign(args.frames_list, min(args.calls, 20), args.rounds, args.jobs)
    elif args.campaign == "ranker":
        run_ranker_calibration()


if __name__ == "__main__":
    main()
