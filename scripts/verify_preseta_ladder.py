"""Check all real-time A graphs, parity probes, renders and matched QNN timings locally."""
import argparse
from pathlib import Path
import shutil
import statistics
import subprocess
import tempfile

from nrprobe.dependency_check import resolve_runtime_sdk, sdk_htp_environment
from scripts.attention_modes import MODES, variant_path, monolithic_options
from scripts.convert_dlss5_weights import build_presets_for_graphs, ensure_unified_compiler
from scripts.run_universal_overlay import build_overlay
from scripts.tune_npu_strips import ROOT, digest, features, infer, invoke, read, require, save
from scripts.verify_project_health import check_attention_bundle

WIDTHS = ("320", "384", "448", "512", "640")


def fingerprint(folder):
    return {name: digest(folder / name) for name in
            ("context/context.bin", "compile.json", "session.json", "unified_manifest.json",
             "cpu_front_back_weights.bin", *(f"weights_g_{width}.bin" for width in WIDTHS))}


def validate(folder, mode, preset="preset-a"):
    m = read(folder / "unified_manifest.json")
    cfg = read(folder / "session.json")
    require(m["preset"] == cfg["preset"] == preset and m.get("attention", "stock") == mode,
            "Wrong model or attention mode")
    graphs = {g["name"]: g for g in m["graphs"]}
    names = {"g_" + w for w in WIDTHS}
    require(set(graphs) == names and len(m["graphs"]) == len(names), "Incomplete graph set")
    expected_physical = set()
    for name, g in graphs.items():
        parts = g.get("partition_graphs")
        if parts:
            require(preset in ("preset-a", "preset-b") and mode == "stock" and name in ("g_640", "g_960", "g_1280") and len(parts) >= 2,
                    "Unexpected partitioned graph")
            expected_physical.update(parts)
        else:
            expected_physical.add(name)
    require(len(cfg["graphs"]) == len(expected_physical)
            and {g["name"] for g in cfg["graphs"]} == expected_physical, "Incomplete physical graph set")
    expected = build_presets_for_graphs(list(WIDTHS))
    def bindings(rows):
        return sorted((p["id"], p["pass1"], p["pass2"], p["is_2x"]) for p in rows)
    require(bindings(m["presets"]) == bindings(expected), "Incomplete pass bindings")
    require(m["default_preset"] in {p["id"] for p in expected}, "Invalid default")
    compiled = read(folder / "compile.json")
    arch = cfg.get("target_htp_arch", m.get("target_htp_arch", "v81"))
    require(arch in ("v73", "v81") and arch == m.get("target_htp_arch", arch), "Target mismatch")
    specs = {spec["name"]: spec["graph_options"] for spec in cfg["graphs"]}
    require(compiled["binary_bytes"] == (folder / "context/context.bin").stat().st_size,
            "Truncated context")
    for name, g in graphs.items():
        require(g["weights_file"] == f"weights_{name}.bin" and g["in_bits"] == g["out_bits"] == 16,
                "Expected U16 graph boundaries and local CPU weights")
        parts = g.get("partition_graphs")
        opts = monolithic_options(preset, g["res_key"], arch)
        if parts:
            for pname in parts:
                h = compiled["compiled_htp"][pname]
                require(h["optimization_level"] in (2, 3)
                        and h["optimization_level"] == specs[pname]["opt_level"]
                        and h["dlbc"] == int(opts["dlbc"]),
                        f"Incorrect partitioned HTP schedule on {pname}")
        else:
            h = compiled["compiled_htp"][name]
            require(h["optimization_level"] == opts["opt_level"]
                    and h["dlbc"] == int(opts["dlbc"]), "Incorrect HTP schedule")
    if mode != "stock":
        check_attention_bundle(folder, m, cfg)
    return graphs, expected


def render(exe, env, folder, presets, frames, tmp, temporal=False):
    """Run each preset with its own history and keep only hashes after each job."""
    hashes = {}
    for p in presets:
        with tempfile.TemporaryDirectory(dir=tmp) as scratch:
            work = Path(scratch)
            outputs = [work / f"{i}.bgra" for i in range(len(frames))]
            job = dict(name=p["id"], preset=p["id"], native_mode=True,
                       reset_temporal_per_frame=not temporal, temporal=0.3 if temporal else 0.0,
                       temporal_reprojection=temporal,
                       frames=[dict(in_bgra=str(src), out_bgra=str(dst))
                               for src, dst in zip(frames, outputs)])
            save(work / "jobs.json", dict(jobs=[job]))
            subprocess.run([exe, "--config", folder, "--threads", "8", "--render-batch", work / "jobs.json"],
                           env=env, cwd=ROOT, check=True, timeout=max(120, len(frames)*3),
                           stdout=subprocess.DEVNULL)
            require(all(path.stat().st_size == 2880*1800*4 for path in outputs), "Wrong render size")
            hashes[p["id"]] = [digest(path) for path in outputs] if temporal else digest(outputs[0])
    return hashes


def benchmark(exe, env, folder, runs, tmp):
    # Do not overwrite an installed bundle's bench.json or change its polling settings.
    cfg = read(folder / "session.json")
    cfg["graph_options"].update(rpc_polling_us=1000, zero_copy_ion=True, dcvs_burst=True)
    for graph in cfg["graphs"]:
        graph["graph"] = str(folder / "graphs" / graph["name"])
    save(tmp / "session.json", cfg)
    if (folder / "unified_manifest.json").is_file():
        shutil.copyfile(folder / "unified_manifest.json", tmp / "unified_manifest.json")
    (tmp / "context").mkdir(exist_ok=True)
    shutil.copyfile(folder / "context/context.bin", tmp / "context/context.bin")
    (tmp / "bench.json").unlink(missing_ok=True)
    invoke(exe, tmp, ["--bench-multi", str(runs)], tmp / "benchmark.log", env)
    data = read(tmp / "bench.json")
    require(data["zero_copy_ion"] and data["fixed_power_applied"], "Expected ION and fixed power")
    return data


def check(args):
    folders = {"control": args.control.resolve(), **{k: getattr(args, k).resolve() for k in MODES}}
    require(len(set(folders.values())) == len(folders), "Select four distinct ladders")
    return compare_ladders(args, folders, "preset-a")


def compare_ladders(args, folders, preset, *, sequence=False, sampler=None, save_bench=True, check_reset=False):
    """Compare a stock candidate and optional arithmetic variants to a control."""
    sdk, _ = resolve_runtime_sdk()
    require(sdk is not None, "QAIRT SDK missing")
    exe, overlay = ensure_unified_compiler(sdk), build_overlay()
    env = sdk_htp_environment(sdk) if args.sdk_htp else None
    info = {}
    for k, folder in folders.items():
        info[k], presets = validate(folder, "stock" if k == "control" else k, preset)
    report = {"runs": args.runs, "rounds": [], "parity": {}, "renders": {}, "ms": {}}
    report["fingerprints"] = {k: fingerprint(p) for k,p in folders.items()}
    args.report.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.report.parent) as work:
        tmp = Path(work).resolve()
        for name, g in info["control"].items():
            for k, folder in folders.items():
                require(all(g[field] == info[k][name][field] for field in
                            ("field", "valid", "in_scale", "out_scale", "in_zp", "out_zp")),
                        f"Boundary mismatch at {k} {name}")
                require(digest(folder / g["weights_file"]) == digest(folders["control"] / g["weights_file"]),
                        "CPU packs differ")
            with tempfile.TemporaryDirectory(dir=tmp) as scratch:
                paths = []
                for i, inp in enumerate(features(folders["control"], g, args.frames_list)):
                    f = Path(scratch) / f"{i}.in"
                    f.write_bytes(inp)
                    paths.append(f)
                hashes = [infer(exe, env, folders[k], g, paths, Path(scratch) / k) for k in ("control", "stock")]
                require(hashes[0] == hashes[1], f"Stock U16 mismatch at {name}")
                report["parity"][name] = len(paths)
                print(name, len(paths), "byte-identical U16 outputs", flush=True)
        if args.frames_list:
            frames = [(args.frames_list.parent / line.strip()).resolve(strict=True) for line in
                      args.frames_list.read_text(encoding="utf-8-sig").splitlines() if line.strip()]
            if not sequence:
                frames = frames[:1]
            require(frames, "Empty sequence")
            report["frames_per_preset"] = len(frames)
            for k, folder in folders.items():
                report["renders"][k] = render(overlay, env, folder, presets, frames, tmp, sequence)
                if sequence and check_reset:
                    report.setdefault("reset_renders", {})[k] = render(overlay, env, folder, presets, frames[:1], tmp)
                print(k, len(frames) * len(presets), "renders checked", flush=True)
            require(report["renders"]["control"] == report["renders"]["stock"], "Stock render mismatch")
            if "reset_renders" in report:
                require(report["reset_renders"]["control"] == report["reset_renders"]["stock"], "Reset render mismatch")
        save(args.report, report)
        for i in range(args.rounds):
            results = {}
            for k in (folders if i % 2 == 0 else reversed(folders)):
                data = benchmark(exe, env, folders[k], args.runs, tmp)
                if k in ("control", "stock"):
                    hashes = {name: data["graphs"][name]["out_sha256"] for name in info[k]}
                    require(all(hashes.values()) and hashes == report.setdefault("pattern_sha256", hashes),
                            f"Benchmark pattern mismatch at {k}, round {i + 1}")
                if sampler:
                    from scripts.benchmark_sustained_session import window_power
                    windows = [data["graphs"][name]["timed_epoch_ms"] for name in info[k]]
                    window = [min(w[0] for w in windows), max(w[1] for w in windows)]
                    rails = window_power(sampler.snapshot_samples(), window)
                    report.setdefault("graph_sweep_power", {}).setdefault(k, []).append(rails)
                if sequence and save_bench and k == "stock" and i + 1 == args.rounds:
                    # Keep a real bench-multi output for offline GGUF fixtures.
                    # Only the staged candidate receives it, never the control.
                    save(folders[k] / "bench.json", data)
                results[k] = {p["id"]: (data["chains"][p["pass1"]+"->"+p["pass2"]]["total_ms"]
                               if p["is_2x"] else data["graphs"][p["pass1"]]["qnn_ms"]) for p in presets}
                print(i+1, k, " ".join(f"{t['median']:.2f}" for t in results[k].values()), flush=True)
            report["rounds"].append(results)
            save(args.report, report)
    for p in presets:
        name = p["id"]
        report["ms"][name] = {k: {field: statistics.median(r[k][name][field] for r in report["rounds"])
                                   for field in ("median", "p95")} for k in folders}
    save(args.report, report)
    return report


if __name__ == "__main__":
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--control", type=Path, required=True)
    for label in MODES:
        ap.add_argument("--" + label, type=Path, default=variant_path("unified_preseta", label))
    ap.add_argument("--report", type=Path, default=ROOT / "results" / "attention" / "a_ladder.json")
    ap.add_argument("--frames-list", type=Path, help="2880x1800 BGRA inputs, one path per line")
    ap.add_argument("--sdk-htp", action="store_true")
    ap.add_argument("--rounds", type=int, default=2)
    ap.add_argument("--runs", type=int, default=24)
    args = ap.parse_args()
    if args.rounds < 1 or args.runs < 1:
        ap.error("Use positive --runs and --rounds")
    check(args)
