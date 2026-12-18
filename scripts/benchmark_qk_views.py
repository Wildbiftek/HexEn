"""Screen Preset A normalization and window fusion candidates against installed graphs."""
import argparse
from pathlib import Path
import shutil
import tempfile

from scripts import dragonfly_study as study, distilled_transforms as dt, fidelity_control as fc
from scripts.tune_npu_strips import ROOT, digest, features, infer, load_graph, read, require, save


def probe_errors(work, arm, count):
    """Describe U16 mismatches without retaining frame data or relaxing exactness."""
    import numpy as np
    total = changed = peak = absolute = 0
    for i in range(count):
        a = np.fromfile(work/"base"/f"{i}.out", "<u2")
        b = np.fromfile(work/arm/f"{i}.out", "<u2")
        require(a.size and a.size==b.size,"Mismatched probe sizes")
        delta = np.abs(a.astype(np.int32)-b)
        total += a.size
        changed += int(np.count_nonzero(delta))
        peak = max(peak, int(delta.max()))
        absolute += int(delta.sum(dtype=np.int64))
    return dict(total=total,changed=changed,peak=peak,mean_absolute=absolute/total)


def check_renders(source, candidates, name, work, env):
    """Exercise both single and repeated passes with independent temporal histories."""
    from scripts.pace_contention import pattern
    from scripts.verify_preseta_ladder import build_overlay, render
    player = build_overlay()
    listing = pattern(work)
    files = [Path(line) for line in listing.read_text().splitlines()]
    frames = [files[i] for i in (0,1,2,3,15,0)]
    manifest = read(source/"unified_manifest.json")
    g, = [g for g in manifest["graphs"] if g["name"] == name]
    modes = [p for p in manifest["presets"] if p["pass1"]==name and p["pass2"] in ("",name)]
    require(len(modes) in (1,2) and not g.get("partition_graphs"), "Need a monolithic grid")
    single, = [p for p in modes if not p["is_2x"]]
    # A448 ships only the single pass. Give both temporary bundles the same
    # additional repeated-pass job without changing the installed ladder.
    diagnostic_pair = len(modes)==1
    if diagnostic_pair:
        modes.append(dict(single,id="2x_"+name[2:],label="Repeat probe",short="Repeat probe",
                          is_2x=True,pass2=name,res=single["res"]+"->"+single["res"]))
    manifest.update(graphs=[g],presets=modes,default_preset=modes[0]["id"])
    with fc.device():
        hashes = {}
        bundles = dict(candidates)
        if diagnostic_pair:
            bundles["installed"]=source
        else:
            hashes["installed"]=render(player,env,source,modes,frames,work,True)
        for key, folder in bundles.items():
            with tempfile.TemporaryDirectory(dir=work) as temp:
                dest=Path(temp)
                (dest/"context").mkdir()
                for path in ("context/context.bin","session.json"):
                    shutil.copyfile(folder/path,dest/path)
                shutil.copyfile(source/g["weights_file"],dest/g["weights_file"])
                save(dest/"unified_manifest.json",manifest)
                hashes[key]=render(player,env,dest,modes,frames,work,True)
        if diagnostic_pair:
            actual=render(player,env,source,[single],frames,work,True)
            require(hashes["installed"][single["id"]]==actual[single["id"]],"Reference single pass changed")
    return hashes


def profile_windows(control, candidates):
    """Attribute only comparable, exact synthetic diagnostics. Keep timings independent."""
    from scripts import v81_profile
    arms = {}
    with fc.device():
        _, base = v81_profile.profile(control)
        require(base["usable"], "Control attribution incomplete")
        for key, folder in candidates.items():
            path, candidate = v81_profile.profile(folder)
            if candidate["output_sha"] != base["output_sha"]:
                arms[key] = {"exact": False}
                continue
            result = v81_profile.comparison(base,candidate,path)
            # A site can disappear, be fused or be attributed to a neighbour.
            # Count all measured work in the C64/128 blocks, including FFNs.
            tags = [f"b{i:02}" for i in (*range(5,15),*range(56,66))]
            def block_total(report):
                return sum(report["block_cycles"].get(tag,0) for tag in tags)
            result.update(exact=True, interior_cycles=block_total(candidate),
                          interior_delta=block_total(candidate)-block_total(base))
            arms[key] = result
            print(key,"work delta %",round(result["work_change_pct"],2),
                  "C64/128 cycle delta",result["interior_delta"],flush=True)
    return dict(base_work_cycles=base["total_cycles"],arms=arms)


def screen(width, modes, rounds, runs, single_control=None, check_player=False, profile=False):
    sdk = fc.tools()
    source = fc.bundle("a")
    name = f"g_{width}"
    graph = source/"graphs"/name
    info, = [g for g in read(source/"unified_manifest.json")["graphs"] if g["name"] == name]
    require(len(set(modes)) == len(modes) and rounds >= 2 and rounds % 2 == 0 and runs > 0,
            "Use distinct modes, paired rounds and positive runs")
    require(not profile or single_control is not None, "Profiling requires a matched isolated --single-control")
    control = source if single_control is None else single_control.resolve()
    if single_control is not None:
        spec, = read(control/"session.json")["graphs"]
        compiled = read(control/"compile.json")["compiled_htp"][name]
        require(spec["name"] == name and compiled["optimization_level"] == 3 and compiled["dlbc"] == 1,
                "Expected a single O3 + DLBC control")
        base_ops, base_ts = load_graph(control/"graphs"/name)
        ops, ts = load_graph(graph)
        require(ops == base_ops and [t[:-1] for t in ts] == [t[:-1] for t in base_ts],
                "Control differs from installed operations or encodings")
    candidates = {mode: study.build_single(f"r12_a{width}", source, graph, fc.plan("a", width), mode, sdk)
                  for mode in modes}
    output = ROOT/"results"/"qk_views"/str(width)
    output.mkdir(exist_ok=True, parents=True)
    with tempfile.TemporaryDirectory(dir=output) as td:
        work = Path(td)
        # Keep the original benchmark files intact for both types of control.
        cfg = fc.plan("a", width)
        cfg["graphs"][0]["graph"] = str(graph)
        save(work/"session.json", cfg)
        (work/"context").mkdir()
        shutil.copyfile(control/"context/context.bin", work/"context/context.bin")
        paths = []
        for i, raw in enumerate(features(source, info, None)):
            path = work/f"{i}.raw"
            path.write_bytes(raw)
            paths.append(path)
        exe, env, _ = sdk
        with fc.device():
            hashes = {k: infer(exe, env, folder, info, paths, work/k)
                      for k, folder in {"base": work, **candidates}.items()}
            if single_control is not None:
                require(hashes["base"] == infer(exe, env, source, info, paths, work/"installed"),
                        "Single-graph control differs from installed bytes")
        report = dt.paired_bench_variants(work, candidates, name, sdk, rounds=rounds, runs_per_round=runs)
        report["probe_hashes"] = hashes
        report["probe_errors"] = {k:probe_errors(work,k,len(paths)) for k in candidates}
        result_path=output/("+".join(modes)+("-single.json" if single_control else ".json"))
        save(result_path,report)
        if check_player:
            renders=check_renders(source,candidates,name,work,env)
            report["player_hashes"]=renders
            report["player_exact"]=all(v==renders["installed"] for v in renders.values())
        report["control"] = "single" if single_control else "unified"
        report["context_sha256"] = {k: digest(d/"context/context.bin")
                                    for k, d in {"base": control, **candidates}.items()}
        for k, arm in report["arms"].items():
            arm["probes_exact"] = hashes[k] == hashes["base"]
            if check_player:
                arm["player_exact"] = k=="base" or renders[k]==renders["installed"]
            print(width, k, arm["median_ms"], arm["p95_ms"], arm["round_wins"],
                  arm["byte_exact_vs_base"], arm["probes_exact"], flush=True)
        save(result_path,report)
        if profile:
            save(output/("+".join(modes)+"-profile.json"),profile_windows(control,candidates))
        require(report.get("player_exact",True) and
                all(a["probes_exact"] and a["byte_exact_vs_base"] for a in report["arms"].values()),
                "Output mismatch. Reject the layout.")


if __name__ == "__main__":
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--width", type=int, required=True, choices=(448, 512))
    ap.add_argument("--modes", nargs="+", choices=("qk_rows64", "qk_spatial", "qk_256_rows64",
                    "qk_512_rows64", "qk_512_rows8", "qk_unit","win_in","win_out","win_both"), default=["qk_rows64", "qk_spatial"])
    ap.add_argument("--rounds", type=int, default=4)
    ap.add_argument("--runs", type=int, default=32)
    ap.add_argument("--single-control", type=Path, help="Matched isolated stock build for confirmation")
    ap.add_argument("--check-player", action="store_true", help="Check temporal 1x and 2x renders against installed")
    ap.add_argument("--profile", action="store_true", help="Collect independent QNN operator counters on single graphs")
    args = ap.parse_args()
    screen(args.width, args.modes, args.rounds, args.runs, args.single_control, args.check_player,args.profile)
