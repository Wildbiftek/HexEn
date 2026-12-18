"""Read-only paired V81 ladder validation with generated moving BGRA frames."""
import argparse
import os
from pathlib import Path
import shutil
import tempfile

if __name__ == "__main__":
    os.environ.setdefault("OPENBLAS_NUM_THREADS", "1")

from scripts import dragonfly_v81 as df, fidelity_control as fc, verify_preseta_ladder as verify
from scripts.benchmark_sustained_session import TelemetrySampler, window_power
from scripts.pace_contention import pattern
from scripts.tune_npu_strips import read, require, save


def footprint(folder):
    compiled = read(folder / "compile.json")
    result = {"binary_bytes": compiled["binary_bytes"], "compile_ms": compiled["total_compile_ms"]}
    for graph in read(folder / "unified_manifest.json")["graphs"]:
        parts = graph.get("partition_graphs", [graph["name"]])
        reserved = max(compiled["compiled_htp"][p]["spill_fill_buffer_bytes"] for p in parts)
        item = {"peak_stage_spill_bytes": reserved, "intermediate_ion_bytes": 0, "stages": len(parts)}
        if len(parts) > 1:
            audit = df.audit_partition_ion_footprint([folder / "graphs" / p for p in parts])
            if "partition_plan" in graph:
                require(graph["partition_plan"] == {k: audit[k] for k in
                        ("slots", "allocated_ion_bytes", "peak_live_bytes", "logical_edge_bytes",
                         "reused_ion_slots", "edges")}, "Partition plan disagrees with emitted boundaries")
            item["intermediate_ion_bytes"] = audit["allocated_ion_bytes"]
            item["peak_live_bytes"] = audit["peak_live_bytes"]
        result[graph["name"]] = item
    return result


def measure_640(folders, temp, rounds, sampler, report, candidate_poll_us=None):
    """Measure sustained logical inference without timing context load or warmup."""
    from scripts.tune_npu_strips import invoke
    exe, env, _ = fc.tools()
    pattern_hash = None
    results = []
    for label, folder in folders.items():
        dst = temp / label
        (dst/"context").mkdir(parents=True)
        shutil.copyfile(folder/"context/context.bin", dst/"context/context.bin")
        config = read(folder/"session.json")
        if label == "stock" and candidate_poll_us is not None:
            config["graph_options"]["rpc_polling_us"] = candidate_poll_us
        manifest = read(folder/"unified_manifest.json")
        g, = [g for g in manifest["graphs"] if g["name"] == "g_640"]
        names = g.get("partition_graphs", ["g_640"])
        config["graphs"] = [s for s in config["graphs"] if s["name"] in names]
        for s in config["graphs"]:
            s["graph"] = str(folder / s["graph"])
        config["bench_chains"] = []
        manifest["graphs"] = [g]
        save(dst/"session.json", config)
        save(dst/"unified_manifest.json", manifest)
    runs = 160 if config["preset"] == "preset-a" else 560
    for i in range(rounds):
        for label in (folders if i % 2 == 0 else reversed(folders)):
            dst = temp / label
            (dst/"bench.json").unlink(missing_ok=True)
            invoke(exe, dst, ["--bench-multi", str(runs)], dst/"bench.log", env)
            data = read(dst/"bench.json")
            require(data["fixed_power_applied"] and data["zero_copy_ion"] and data["runs"] == runs,
                    "Invalid benchmark run")
            g = data["graphs"]["g_640"]
            pattern_hash = pattern_hash or g["out_sha256"]
            require(pattern_hash and pattern_hash == g["out_sha256"], "Pattern output changed")
            start, end = g["timed_epoch_ms"]
            rails = window_power(sampler.snapshot_samples(), [start, end])
            row = dict(arm=label, round=i+1, runs=runs, timing=g["qnn_ms"], rails=rails,
                       gross_mj_per_call={k: v["mean_w"]*(end-start)/runs for k,v in rails.items()})
            results.append(row)
            save(report, dict(pattern_sha256=pattern_hash, candidate_poll_us=candidate_poll_us, results=results))
            print(label, i+1, row["timing"]["median"], row["gross_mj_per_call"], flush=True)
    require(all("NPU" in r["rails"] and "SOC" in r["rails"] for r in results),
            "Incomplete NPU or SoC power data. Check the desktop power counters.")


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--family", choices=("a", "b"), required=True)
    ap.add_argument("--candidate", type=Path, required=True)
    ap.add_argument("--control", type=Path)
    ap.add_argument("--report", type=Path, required=True)
    ap.add_argument("--rounds", type=int, default=4)
    ap.add_argument("--runs", type=int, default=24)
    ap.add_argument("--power-640", action="store_true", help="Separate sustained 640 power trial")
    ap.add_argument("--candidate-poll-us", type=int, choices=(100, 250, 500, 1000),
                    help="Override candidate polling only in the temporary sustained power trial")
    args = ap.parse_args()
    if args.candidate_poll_us is not None and not args.power_640:
        ap.error("--candidate-poll-us needs --power-640")
    folders = {"control": (args.control or fc.bundle(args.family)).resolve(), "stock": args.candidate.resolve()}
    args.report = args.report.resolve()
    require(args.rounds >= 2 and args.rounds % 2 == 0 and args.runs >= 20, "Use paired rounds and at least 20 runs")
    require(len(set(folders.values())) == 2 and all(not args.report.is_relative_to(p) for p in folders.values()),
            "Keep the report outside two distinct bundles")
    args.report.parent.mkdir(exist_ok=True, parents=True)
    args.sdk_htp = True
    with fc.device(), tempfile.TemporaryDirectory(dir=args.report.parent) as td:
        sampler = TelemetrySampler(native_exe=verify.build_overlay())
        sampler.start()
        try:
            if args.power_640:
                for folder in folders.values():
                    verify.validate(folder, "stock", "preset-" + args.family)
                return measure_640(folders, Path(td), args.rounds, sampler, args.report, args.candidate_poll_us)
            args.frames_list = pattern(Path(td))
            files = args.frames_list.read_text().splitlines()
            args.frames_list.write_text("\n".join(files[i] for i in (0, 1, 2, 3, 15, 0)), encoding="utf8")
            report = verify.compare_ladders(args, folders, "preset-" + args.family,
                                            sequence=True, sampler=sampler, save_bench=False, check_reset=True)
        finally:
            sampler.stop()
        report["footprint"] = {k: footprint(path) for k, path in folders.items()}
        for name, data in report["ms"].items():
            data["wins"] = sum(r["stock"][name]["median"] < r["control"][name]["median"]
                               for r in report["rounds"])
            print(name, data, flush=True)
        require(all(verify.fingerprint(folder) == report["fingerprints"][k] for k, folder in folders.items()),
                "Bundle changed during comparison")
        from scripts.finish_qnn_ladders import decision
        report["spill"] = {k: f["g_640"]["peak_stage_spill_bytes"] for k, f in report["footprint"].items()}
        report["issues"] = decision(report, args.family+"640")
        save(args.report, report)
        require(not report["issues"], f"Hold candidate: {report['issues']}")


if __name__ == "__main__":
    main()
