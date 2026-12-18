"""Optional Hexagon global-attention encodings. Stock exporter math stays intact."""
import argparse
from pathlib import Path
import shutil
import tempfile

from scripts.tune_npu_strips import ROOT, invoke, load_graph, read, require, save

MODES = ("stock", "clipped", "narrow")
FAMILIES = {"unified": "dlss5_presetb_unified", "unified_preseta": "dlss5_preseta_unified",
            "unified_4k": "dlss5_presetb_4k_ref", "unified_preseta_4k": "dlss5_preseta_4k_ref"}


def suffix(mode):
    require(mode in MODES, "Unknown attention mode")
    return "" if mode == "stock" else "_" + mode


def variant_path(model, mode):
    require(model in FAMILIES, "Attention variants require a unified model")
    return ROOT / "models" / (FAMILIES[model] + suffix(mode))


def validate_selection(folder, mode, preset):
    manifest = read(folder / "unified_manifest.json")
    require(manifest.get("attention", "stock") == mode, f"Bundle does not contain {mode} attention")
    available = [p["id"] for p in manifest["presets"]]
    require(not preset or preset in available, f"Choose a preset from {', '.join(available)}")


def clip_op(name, src, dst, bound):
    return dict(name=name, type="ReluMinMax", inputs=[src], outputs=[dst],
                params=[dict(name="min_value", kind="float", value=-bound),
                        dict(name="max_value", kind="float", value=bound)])


def narrow_encoding(tensor, bound):
    require(tensor[2] in ("8", "16") and tensor[3] == "0", "Expected unsigned scores")
    zero = 1 << (int(tensor[2]) - 1)
    tensor[4:6] = [str(bound / zero), str(zero)]


def transform(nodes, tensors, preset, mode, opt_level):
    """Target only the eight global blocks. Preserve graph boundary IDs after packing."""
    require(mode in MODES, "Unknown attention mode")
    if mode == "stock":
        return
    first = {"preset-b": 11, "preset-a": 31}[preset]
    targets = {f"b{i:02d}_pr" for i in range(first, first + 8)}
    require(opt_level != 3 or len(nodes) + (8 if mode == "clipped" else 0) < 8000,
            "Attention variant exceeds the O=3 node budget")
    from collections import Counter
    consumers = Counter(i for op in nodes for i in op["inputs"])
    found = []
    for j, op in enumerate(nodes):
        if op["name"] not in targets:
            continue
        tag = op["name"][:-3]
        src, = op["inputs"]
        t = tensors[src]
        params = {p["name"]: p["value"] for p in op["params"]}
        require(j > 0 and op["type"] == "Softmax" and params.get("axis") == 3
                and params.get("beta") == 1 and nodes[j-1]["type"] == "MatMul"
                and nodes[j-1]["name"] == tag + "_sc" and nodes[j-1]["outputs"] == [src]
                and consumers[src] == 1 and t[1] == "0" and t[3] == "0"
                and t[6:9] == ["4", "1", "32"] and t[9] == t[10]
                and t[2] == ("16" if preset == "preset-a" else "8"),
                f"Unexpected global attention layout at {tag}")
        found.append((j, src, tag))
    require(len(found) == 8 and {nodes[j]["name"] for j, _, _ in found} == targets,
            "Expected all eight global attention blocks")
    if mode == "narrow":
        for _, src, _ in found:
            narrow_encoding(tensors[src], 3.0)
        return
    # Insert the intermediates before the sole graph output so output-last
    # consumers (including the schedule verifier) keep their existing ABI.
    last = len(tensors) - 1
    outputs = [i for i, t in enumerate(tensors) if t[1] == "2"]
    require(len(outputs) == 1 and consumers[outputs[0]] == 0, "Expected terminal graph output")
    output, = outputs
    # The A640 strip pass can append temporaries after b70_end. Swap the
    # terminal tensor back to the tail and remap the displaced temporary.
    if output != last:
        tensors[output], tensors[last] = tensors[last], tensors[output]
        found = [(j, output if src == last else src, tag) for j, src, tag in found]
        for op in nodes:
            op["inputs"] = [output if i == last else i for i in op["inputs"]]
            op["outputs"] = [output if i == last else last if i == output else i for i in op["outputs"]]
    for op in nodes:
        op["outputs"] = [i + len(found) if i == last else i for i in op["outputs"]]
    for j, src, tag in reversed(found):
        name = tag + "_bounded"
        dst = len(tensors) - 1
        tensors.insert(dst, [name, *tensors[src][1:]])
        nodes[j]["inputs"] = [dst]
        nodes.insert(j, clip_op(name, src, dst, 3.0))


def apply_graph(folder, preset, mode, opt_level):
    nodes, ts = load_graph(folder)
    transform(nodes, ts, preset, mode, opt_level)
    if mode != "stock":
        save(folder / "graph.json", nodes)
        (folder / "tensors.txt").write_text("".join(" ".join(t) + "\n" for t in ts), encoding="utf-8")
    return len(nodes)


B512_CENTERED = "e3d5-centered"
B512_CENTERED_ROWS = (5, *([2] * 5), 5, 5, *([2] * 5), 2)
STOCK_SCHEDULES = {"b512": B512_CENTERED, "a448": "e2d4", "a640": "e4d2"}
A640_LIGHT_CUTS = (0, 4, 8, 61, 65, 69)
A640_O3_MAX_STAGE_NODES = 2500
A640_ALL_O3_CUTS = (0, 4, 8, 34, 61, 65, 69)
A640_ALL_O3_MAX_STAGE_NODES = 3000
B640_3STAGE_CUTS = (0, 29)


def v81_640_schedule(arch, profile, vit_bits, c512_bits, vtcm_mb):
    """The new cuts were measured only on the standard V81 unified W4/W8 ladder."""
    return (arch, profile, vit_bits, c512_bits, vtcm_mb) == ("v81", "unified", 4, 8, 8)


def monolithic_options(preset, width, arch):
    wide = int(width) >= 640 if preset == "preset-a" else int(width) > 640
    return {"dlbc": arch != "v73" and int(width) not in (288, 320), "opt_level": 2 if wide else 3}


def partition_preseta_a640(
    gdir: Path,
    graphs_root: Path,
    gname: str = "g_640",
    *,
    cuts: tuple[int, ...] = A640_ALL_O3_CUTS,
    o3_max_nodes: int = A640_ALL_O3_MAX_STAGE_NODES,
    tile_b70_rows: int | None = 24,
) -> tuple[list[str], list[dict], int, str]:
    """Apply the verified 4600 interior strip schedule and 8-stage All-O=3 ViT-split partition (+ b70 24-row tiling).

    Splits the legacy 5,363-node O=2 interior stage at b34 (120 KiB ViT bottleneck) so all 8 stages
    compile at O=3 with 0.00 MiB spill (-5.12 ms / -6.40% byte-exact on Hexagon V81).
    Preserves `gdir` (and its `weights/` directory) on disk so emitted stage folders
    (`graphs/g_640_p0 .. g_640_p7`) bind weights relatively without duplication.
    """
    from scripts import fidelity_c32, fidelity_interior, gap_graphs, npu_ffn

    model = fidelity_c32.Graph(gdir)
    for b in fidelity_interior.blocks(model, 32):
        fidelity_interior.apply(model, b, 4)
    for b in fidelity_interior.blocks(model, 64):
        fidelity_interior.apply(model, b, 6)
    nodes, ts = model.nodes, model.ts

    # Attention rebuilds use the original 4600 schedule, without stage-local tiling.
    save(gdir / "graph.json", nodes)
    (gdir / "tensors.txt").write_text("".join(" ".join(t) + "\n" for t in ts), encoding="utf-8")

    applied_tile = False
    if tile_b70_rows is not None and any(n["name"] == "b70_fskip" for n in nodes):
        npu_ffn.transform(nodes, ts, {"tiles": {"b70": int(tile_b70_rows)}})
        applied_tile = True

    axes = read(gdir / "axis_scales.json") if (gdir / "axis_scales.json").is_file() else {}
    part_names: list[str] = []
    part_specs: list[dict] = []
    total_nodes = 0
    for idx, (ops, roles) in enumerate(gap_graphs.segment(nodes, ts, cuts)):
        stage_name = f"{gname}_p{idx}"
        stage_dir = graphs_root / stage_name
        if stage_dir.exists():
            shutil.rmtree(stage_dir)
        info = gap_graphs.emit(gdir, stage_dir, ops, ts, roles, axes)
        opt = 3 if info["nodes"] <= o3_max_nodes else 2
        part_names.append(stage_name)
        part_specs.append({
            "name": stage_name,
            "graph": f"graphs/{stage_name}",
            "graph_options": {"dlbc": True, "opt_level": opt},
        })
        total_nodes += info["nodes"]

    require(any(s["graph_options"]["opt_level"] == 3 for s in part_specs),
            "Expected A640 stages to use O=3")
    if all(s["graph_options"]["opt_level"] == 3 for s in part_specs):
        sched = f"partition-a640-{len(part_specs)}stage-all-o3" + (f"-tile{tile_b70_rows}" if applied_tile else "")
    else:
        require(any(s["graph_options"]["opt_level"] == 2 for s in part_specs),
                "Expected large A640 interior stage to remain at O=2")
        sched = ("partition-tune_light_4600_o3edges" if cuts == A640_LIGHT_CUTS and not applied_tile
                 else f"partition-a640-{len(part_specs)}stage-mixed" + (f"-tile{tile_b70_rows}" if applied_tile else ""))
    return part_names, part_specs, total_nodes, sched


B960_O3EDGES_CUTS = (0, 2, 27, 29)
B960_WIDE_CUTS = (0, 29)


def partition_presetb_highres(
    gdir: Path,
    graphs_root: Path,
    gname: str = "g_960",
    *,
    cuts: tuple[int, ...] = B960_O3EDGES_CUTS,
    o3_max_nodes: int = A640_O3_MAX_STAGE_NODES,
    core_opt_level: int = 2,
    tile_last_rows: int | None = None,
    schedule_name: str = "partition-b960-o3edges",
) -> tuple[list[str], list[dict], int, str]:
    """Partition high-res Preset B (>=640) into O=3 boundary stages + O=2/O=3 core on zero-copy ION."""
    from scripts import gap_graphs, npu_ffn

    nodes, ts = load_graph(gdir)
    if tile_last_rows is not None and any(n["name"] == "b30_fskip" for n in nodes):
        npu_ffn.transform(nodes, ts, {"tiles": {"b30": int(tile_last_rows)}})
    axes = read(gdir / "axis_scales.json") if (gdir / "axis_scales.json").is_file() else {}
    part_names: list[str] = []
    part_specs: list[dict] = []
    total_nodes = 0
    for idx, (ops, roles) in enumerate(gap_graphs.segment(nodes, ts, cuts)):
        stage_name = f"{gname}_p{idx}"
        stage_dir = graphs_root / stage_name
        if stage_dir.exists():
            shutil.rmtree(stage_dir)
        info = gap_graphs.emit(gdir, stage_dir, ops, ts, roles, axes)
        opt = 3 if info["nodes"] <= o3_max_nodes else int(core_opt_level)
        part_names.append(stage_name)
        part_specs.append({
            "name": stage_name,
            "graph": f"graphs/{stage_name}",
            "graph_options": {"dlbc": True, "opt_level": opt},
        })
        total_nodes += info["nodes"]
    return part_names, part_specs, total_nodes, schedule_name


def tune_stock_graph(folder, key, *, centered=False):
    """Return the operation count and schedule name, preserving the graph ABI."""
    if centered or STOCK_SCHEDULES.get(key) == B512_CENTERED:
        require(key == "b512", "Centered strips require B512")
        plan = {"b00": 3, "b30": list(B512_CENTERED_ROWS)}
        return reschedule_graph(folder, plan), B512_CENTERED
    if key == "a512":
        return tune_a512(folder), "d4merge16"
    from scripts.tune_npu_strips import plans
    label = STOCK_SCHEDULES[key]
    return reschedule_graph(folder, plans(key)[label]), label


def tune_a512(folder):
    """Reschedule only the final Preset A 512 block. Keep all local weight bindings."""
    from scripts import npu_ffn
    return reschedule_graph(folder, npu_ffn.schedules("a512")["d4merge16"])


def reschedule_graph(folder, plan):
    """Validate a locally staged graph before replacing its operation list."""
    from scripts.tune_npu_strips import check_plan, emit_graph
    with tempfile.TemporaryDirectory(dir=folder) as tmp:
        trial = Path(tmp)
        count = emit_graph(folder, trial, plan)
        check_plan(folder, trial, plan)
        _, tensors = load_graph(trial)
        for t in tensors:
            if t[-1] != "-":
                t[-1] = (trial / t[-1]).resolve().relative_to(folder.resolve()).as_posix()
        (folder / "tensors.txt").write_text("".join(" ".join(t) + "\n" for t in tensors), encoding="utf-8")
        shutil.copyfile(trial / "graph.json", folder / "graph.json")
        return count


def stage(bundle, home, mode, resolutions, sdk, *, tune_decoder=False):
    manifest = read(bundle / "unified_manifest.json")
    session = read(bundle / "session.json")
    require(manifest.get("attention", "stock") == "stock", "Start from a stock bundle")
    require(manifest["preset"] == session["preset"], "Preset mismatch")
    if tune_decoder:
        require(manifest["preset"] == "preset-a" and (not resolutions or "512" in resolutions)
                and any(g["name"] == "g_512" for g in manifest["graphs"]), "Tuning requires Preset A 512")
    names = {g["name"] for g in manifest["graphs"] if not resolutions or g["res_key"] in resolutions}
    require(names and (not resolutions or names == {"g_" + r for r in resolutions}),
            "Requested resolutions missing from source bundle")
    require(not (resolutions and any("tile_ref" in p for p in manifest["presets"])),
            "Rebuild tiled bundles with all resolutions")
    graphs = [g for g in manifest["graphs"] if g["name"] in names]
    orig_session_by_name = {s["name"]: s for s in session["graphs"]}
    new_session_graphs = []
    session.pop("sdk", None)
    session["graph_options"].update(rpc_polling_us=1000, hmx_timeout_us=30000, sleep_latency_us=10,
                                    zero_copy_ion=True, dcvs_burst=True, vtcm_mb=8)
    session["bench_chains"] = [c for c in session["bench_chains"] if set(c) <= names]
    presets = [p for p in manifest["presets"] if p["pass1"] in names and
               (not p["pass2"] or p["pass2"] in names)]
    require(presets, "No runnable presets")
    if manifest["default_preset"] not in {p["id"] for p in presets}:
        manifest["default_preset"] = presets[0]["id"]
    manifest.update(graphs=graphs, presets=presets, attention=mode)
    home.mkdir(parents=True, exist_ok=True)
    for g in graphs:
        name = g["name"]
        require(name == "g_" + g["res_key"] and g["res_key"].isdigit()
                and g["weights_file"] == f"weights_{name}.bin", "Unexpected graph paths")
        shutil.copy2(bundle / g["weights_file"], home / g["weights_file"])
        parts = g.get("partition_graphs")
        if parts:
            if mode == "stock":
                if (bundle / "graphs" / name).is_dir():
                    shutil.copytree(bundle / "graphs" / name, home / "graphs" / name)
                for pname in parts:
                    spec = dict(orig_session_by_name[pname])
                    spec["graph"] = f"graphs/{pname}"
                    shutil.copytree(bundle / "graphs" / pname, home / spec["graph"])
                    new_session_graphs.append(spec)
                continue
            # Non-stock global attention variants expect a monolithic physical graph matching check_attention_bundle.
            require((bundle / "graphs" / name / "graph.json").is_file(),
                    f"Partitioned stock bundle missing monolithic graphs/{name} for {mode} rebuild")
            g.pop("partition_graphs", None)
            g.pop("partition_plan", None)
            g.pop("schedule", None)
            if manifest["preset"] == "preset-a":
                g["schedule"] = "4600"
            arch = session.get("target_htp_arch", manifest.get("target_htp_arch", "v81"))
            spec = {"name": name, "graph": f"graphs/{name}",
                    "graph_options": monolithic_options(manifest["preset"], g["res_key"], arch)}
        else:
            spec = dict(orig_session_by_name[name])
            spec["graph"] = f"graphs/{name}"
        dst = home / spec["graph"]
        shutil.copytree(bundle / spec["graph"], dst)
        g["nodes"] = apply_graph(dst, manifest["preset"], mode, spec["graph_options"]["opt_level"])
        if tune_decoder and name == "g_512" and g.get("schedule") != "d4merge16":
            g["nodes"] = tune_a512(dst)
            g["schedule"] = "d4merge16"
        new_session_graphs.append(spec)
    session["graphs"] = new_session_graphs
    default = next(p["pass1"] for p in presets if p["id"] == manifest["default_preset"])
    shutil.copy2(home / f"weights_{default}.bin", home / "cpu_front_back_weights.bin")
    save(home / "session.json", session)
    save(home / "unified_manifest.json", manifest)


def main():
    from nrprobe.dependency_check import resolve_runtime_sdk, sdk_htp_environment
    from scripts.convert_dlss5_weights import ensure_unified_compiler
    from scripts.run_universal_overlay import resolve_default_bundle

    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--attention", required=True, choices=MODES,
                    help="Select global arithmetic or rebuild an unchanged stock control with --output")
    ap.add_argument("--model", default="unified", choices=FAMILIES)
    ap.add_argument("--bundle", type=Path)
    ap.add_argument("--output", type=Path)
    ap.add_argument("--resolutions", help="Optional comma-separated subset of the stock ladder")
    ap.add_argument("--a512-d4merge16", action="store_true",
                    help="Use four decoder window rows and 16-row final FFN/merge bands at A 512")
    ap.add_argument("--sdk-htp", action="store_true")
    args = ap.parse_args()
    if args.attention == "stock" and args.output is None:
        ap.error("Use --output to put the rebuilt stock control in a separate directory.")
    bundle = (args.bundle or resolve_default_bundle(args.model)).resolve()
    if not args.bundle:
        expected = "preset-a" if "preseta" in args.model else "preset-b"
        require(read(bundle / "unified_manifest.json")["preset"] == expected,
                f"Install the requested {expected} source ladder or pass --bundle explicitly")
    dest = (args.output or (bundle.with_name(bundle.name + suffix(args.attention)) if args.bundle
                            else variant_path(args.model, args.attention))).resolve()
    require(not dest.exists() and not dest.is_relative_to(bundle), "Choose a new, separate output directory")
    sdk, _ = resolve_runtime_sdk(bundle_dir=bundle)
    require(sdk is not None, "QAIRT SDK missing")
    exe = ensure_unified_compiler(sdk)
    env = sdk_htp_environment(sdk) if args.sdk_htp else None
    resolutions = {r.strip() for r in args.resolutions.split(",")} if args.resolutions else None
    dest.parent.mkdir(parents=True, exist_ok=True)
    logs = ROOT / "results" / "attention"
    logs.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=dest.parent) as tmp:
        home = Path(tmp) / "bundle"
        stage(bundle, home, args.attention, resolutions, sdk, tune_decoder=args.a512_d4merge16)
        print(f"Compiling {args.attention} -> {dest}", flush=True)
        invoke(exe, home, ["--compile-multi"], logs / (dest.name + ".log"), env, timeout=7200)
        require((home / "context/context.bin").stat().st_size > 0, "Empty context")
        home.rename(dest)
    print(f'Launch with .\\HexEn.ps1 --config "{dest}" --attention {args.attention} --sync'
          + (" --sdk-htp" if args.sdk_htp else ""))


if __name__ == "__main__":
    main()
