"""Step 2c/2d/2e: Benchmark Preset B 2x_288_384 vs 2x_320_384 (QNN latency [locked], 2x_512 error score, flicker)."""
from __future__ import annotations

import argparse
import json
from pathlib import Path
import statistics
import subprocess
import sys
import tempfile
import time
from typing import Any

ROOT = Path(__file__).resolve().parent.parent
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from nrprobe.dependency_check import resolve_runtime_sdk, sdk_htp_environment
from scripts.locked_lab_helpers import disable_power_throttling, keep_awake
from scripts.tune_pipeline import prepare as prepare_ref, synthetic as make_synth


def _run_overlay(exe: Path, bundle: Path, cmd_args: list[str], env: dict[str, str], timeout_s: int = 180) -> None:
    proc = subprocess.Popen(
        [str(exe), "--config", str(bundle), *cmd_args],
        cwd=str(ROOT), env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
    )
    disable_power_throttling(proc.pid)
    out, _ = proc.communicate(timeout=timeout_s)
    if proc.returncode != 0:
        raise RuntimeError(f"Overlay failed (rc={proc.returncode}): {' '.join(cmd_args)}\n{out[-1200:]}")


def _fidelity_error(fid: dict[str, Any]) -> float:
    return 0.50 * float(fid["center"]) + 0.25 * float(fid["rim"]) + 0.25 * float(fid["temporal"])


def run_benchmark(new_bundle: Path, inst_bundle: Path, out_dir: Path, rounds: int = 4, seconds: int = 8,
                  reuse_speed: bool = True) -> dict[str, Any]:
    out_dir.mkdir(parents=True, exist_ok=True)
    exe = (ROOT / "results" / "universal_hexagon_overlay" / "universal_hexagon_overlay.exe").resolve()
    sdk, _ = resolve_runtime_sdk()
    if sdk is None:
        raise RuntimeError("QAIRT SDK not found")
    env = sdk_htp_environment(sdk)
    unique_list = (ROOT / "results" / "npu_main" / "unique.txt").resolve()

    arms = [
        ("new_288_384", new_bundle.resolve(), "2x_288_384"),
        ("new_320_384", new_bundle.resolve(), "2x_320_384"),
        ("installed_320_384", inst_bundle.resolve(), "2x_320_384"),
    ]

    # 2c & 2d: Mirrored 4-round QNN latency test [locked]
    speed_runs: list[dict[str, Any]] = []
    with keep_awake():
        for rnd in range(rounds):
            order = arms if (rnd % 2 == 0) else list(reversed(arms))
            for name, bundle, preset in order:
                out_json = out_dir / "speed" / f"{name}_r{rnd}.json"
                out_json.parent.mkdir(parents=True, exist_ok=True)
                if not (reuse_speed and out_json.is_file()):
                    _run_overlay(
                        exe, bundle,
                        [
                            "--threads", "8",
                            "--preset", preset,
                            "--async", "--native", "--local-motion",
                            "--no-synth-pan", "--no-thermal-guard",
                            "--replay-hz", "60",
                            "--warmup-seconds", "2",
                            "--session-seconds", str(seconds),
                            "--bench-sustained-replay", str(unique_list),
                            "--session-log", str(out_json),
                        ],
                        env, timeout_s=seconds + 90,
                    )
                d = json.loads(out_json.read_text(encoding="utf-8"))
                ov = d["overall"]
                ah = d.get("async_handoff") or {}
                cnt = d.get("counters") or {}
                rec = {
                    "arm": name,
                    "preset": preset,
                    "round": rnd,
                    "locked": True,
                    "qnn_ms_med": float(ov["qnn_ms_med"]),
                    "qnn_ms_p95": float(ov["qnn_ms_p95"]),
                    "fresh_per_s": float(ov["fresh_corrections_per_s"]),
                    "npu_calls": int(cnt.get("npu_calls", 0)),
                    "executed_qnn_samples": int(ah.get("executed_qnn_samples", 0)),
                }
                speed_runs.append(rec)
                print(
                    f"[2c locked] r{rnd} {name:<18s} qnn_med={rec['qnn_ms_med']:.3f} p95={rec['qnn_ms_p95']:.3f} n={rec['executed_qnn_samples']}",
                    flush=True,
                )

    per_round_deltas: list[dict[str, Any]] = []
    for rnd in range(rounds):
        by_arm = {r["arm"]: r for r in speed_runs if r["round"] == rnd}
        q288 = by_arm["new_288_384"]["qnn_ms_med"]
        q320_new = by_arm["new_320_384"]["qnn_ms_med"]
        q320_inst = by_arm["installed_320_384"]["qnn_ms_med"]
        per_round_deltas.append({
            "round": rnd,
            "new_288_384_med_ms": q288,
            "new_320_384_med_ms": q320_new,
            "installed_320_384_med_ms": q320_inst,
            "gain_vs_new_320_ms": round(q320_new - q288, 4),
            "gain_vs_installed_320_ms": round(q320_inst - q288, 4),
            "new_320_shift_vs_installed_ms": round(q320_new - q320_inst, 4),
        })

    speed_summary: dict[str, Any] = {}
    for name, _, _ in arms:
        grp = [r for r in speed_runs if r["arm"] == name]
        meds = [r["qnn_ms_med"] for r in grp]
        p95s = [r["qnn_ms_p95"] for r in grp]
        speed_summary[name] = {
            "qnn_ms_med": round(statistics.median(meds), 4),
            "qnn_ms_med_spread": round(max(meds) - min(meds), 4),
            "qnn_ms_p95": round(statistics.median(p95s), 4),
            "qnn_ms_p95_spread": round(max(p95s) - min(p95s), 4),
            "rounds_med_ms": [round(x, 4) for x in meds],
        }

    min_gain_vs_new320 = min(r["gain_vs_new_320_ms"] for r in per_round_deltas)
    min_gain_vs_inst320 = min(r["gain_vs_installed_320_ms"] for r in per_round_deltas)
    max_abs_shift = max(abs(r["new_320_shift_vs_installed_ms"]) for r in per_round_deltas)

    # 2e Part 1: R20 2x_512 error evaluation (synthetic seed=25 matching tune_pipeline + real unique.txt)
    quality_results: dict[str, Any] = {}
    with keep_awake(), tempfile.TemporaryDirectory(dir=out_dir) as tmp_s:
        tmp = Path(tmp_s)

        def eval_corpus(corpus_name: str, frames_list_arg: Path | None) -> dict[str, Any]:
            cdir = tmp / corpus_name
            cdir.mkdir(parents=True, exist_ok=True)
            class _Args:
                frames_list = frames_list_arg
                seed = 25
                stress = False
                reference = "2x_512"
                boost = 1.35
                native = False

            def launch_inst(cargs):
                _run_overlay(exe, inst_bundle.resolve(), [str(x) for x in cargs], env, timeout_s=240)

            listing, ref = prepare_ref(cdir, _Args(), launch_inst)
            out_q: dict[str, Any] = {}
            for name, bundle, preset in arms:
                rjson = cdir / f"qual_{name}.json"
                _run_overlay(
                    exe, bundle,
                    [
                        "--bench-sustained-replay", str(listing),
                        "--replay-reference", str(ref),
                        "--preset", preset,
                        "--threads", "8",
                        "--async", "--fast",
                        "--boost", "1.35",
                        "--no-synth-pan", "--no-thermal-guard",
                        "--replay-foveation", "off",
                        "--max-npu-hz", "0",
                        "--local-motion", "--temporal-reprojection",
                        "--no-npu-deadline",
                        "--warmup-seconds", "2",
                        "--session-seconds", "11",
                        "--replay-hz", "60",
                        "--session-log", str(rjson),
                    ],
                    env, timeout_s=120,
                )
                d = json.loads(rjson.read_text(encoding="utf-8"))
                fid = d["fidelity"]
                err = _fidelity_error(fid)
                out_q[name] = {
                    "error": round(err, 4),
                    "center": round(float(fid["center"]), 4),
                    "rim": round(float(fid["rim"]), 4),
                    "temporal": round(float(fid["temporal"]), 4),
                    "fresh_per_s": round(float(d["overall"]["fresh_corrections_per_s"]), 2),
                }
            limit_base = out_q["new_320_384"]["error"]
            out_q["delta_288_vs_new320"] = round(out_q["new_288_384"]["error"] - limit_base, 4)
            out_q["limit_plus_025"] = round(limit_base + 0.25, 4)
            out_q["within_r20_tolerance"] = out_q["new_288_384"]["error"] <= limit_base + 0.25
            return out_q

        quality_results["synth_r20"] = eval_corpus("synth_r20", None)
        quality_results["unique_real"] = eval_corpus("unique_real", unique_list)

    # 2e Part 2: bench_async_flicker comparison (2x_320_384 vs 2x_288_384 on new bundle)
    flicker_results: dict[str, Any] = {}
    with keep_awake():
        for preset in ("2x_320_384", "2x_288_384"):
            fout = out_dir / f"flicker_{preset}.json"
            proc = subprocess.run(
                [
                    sys.executable, "-B", "-m", "scripts.bench_async_flicker",
                    "--bundle", str(new_bundle.resolve()),
                    "--preset", preset,
                    "--seconds", "8",
                    "--out", str(fout),
                ],
                cwd=str(ROOT), env=env, capture_output=True, text=True, check=True, timeout=300,
            )
            fdat = json.loads(fout.read_text(encoding="utf-8"))
            flicker_results[preset] = {
                "subpixel_pan": fdat["subpixel_pan"],
                "moving_silhouette": fdat["moving_silhouette"],
                "sustained_after_bal": fdat["sustained_replay"]["after_default_balanced_sharecpu"],
            }

    speed_go = (min_gain_vs_new320 >= 0.8) and (min_gain_vs_inst320 >= 0.8) and (max_abs_shift <= 0.30)
    qual_go = quality_results["synth_r20"]["within_r20_tolerance"] and quality_results["unique_real"]["within_r20_tolerance"]

    # Check flicker: surface-attached flicker & disocclusion halo MAE on balanced arm not meaningfully worse
    f320 = flicker_results["2x_320_384"]
    f288 = flicker_results["2x_288_384"]
    pan_f_320 = f320["subpixel_pan"]["pan_after_bal"]["surface_attached_flicker_rms_lsb"]
    pan_f_288 = f288["subpixel_pan"]["pan_after_bal"]["surface_attached_flicker_rms_lsb"]
    halo_320 = f320["moving_silhouette"]["sil_after_bal"]["disocclusion_halo_mae_lsb"]
    halo_288 = f288["moving_silhouette"]["sil_after_bal"]["disocclusion_halo_mae_lsb"]

    report = {
        "locked": True,
        "rounds": rounds,
        "seconds_per_arm": seconds,
        "speed_summary": speed_summary,
        "per_round_deltas": per_round_deltas,
        "min_gain_vs_new_320_ms": round(min_gain_vs_new320, 4),
        "min_gain_vs_installed_320_ms": round(min_gain_vs_inst320, 4),
        "max_abs_320_shift_ms": round(max_abs_shift, 4),
        "quality_vs_2x512": quality_results,
        "flicker": flicker_results,
        "flicker_summary": {
            "pan_flicker_320_lsb": pan_f_320,
            "pan_flicker_288_lsb": pan_f_288,
            "halo_mae_320_lsb": halo_320,
            "halo_mae_288_lsb": halo_288,
        },
        "gates": {
            "speed_ge_08ms_every_round": speed_go,
            "no_320_shift_gt_03ms": max_abs_shift <= 0.30,
            "quality_within_r20_tol": qual_go,
        },
        "speed_runs": speed_runs,
    }
    (out_dir / "step2_288_384_report.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(json.dumps({k: v for k, v in report.items() if k not in ("speed_runs", "flicker")}, indent=2))
    return report


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--new-bundle", type=Path, default=ROOT / "results" / "locked_resilience" / "1798052000" / "presetb_288_320_384")
    ap.add_argument("--installed-bundle", type=Path, default=ROOT / "models" / "dlss5_presetb_unified")
    ap.add_argument("--out-dir", type=Path, default=ROOT / "results" / "locked_resilience" / "1798052000" / "step2")
    ap.add_argument("--rounds", type=int, default=4)
    ap.add_argument("--seconds", type=int, default=8)
    args = ap.parse_args()
    run_benchmark(args.new_bundle, args.installed_bundle, args.out_dir, rounds=args.rounds, seconds=args.seconds)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
