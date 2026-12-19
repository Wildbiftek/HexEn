"""Weight-free tests of the replay scorer, profile installer and live governor."""
from dataclasses import asdict
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

from scripts import tune_pipeline as pipeline


class PipelineTests(unittest.TestCase):
    def setUp(self):
        self.args = pipeline.parser().parse_args([])
        self.args.min_fps = 114

    def run_data(self, preset="large", **updates):
        row = dict(arm=asdict(pipeline.Arm(preset, "async")), key="100", ac=1, work=preset,
                   fps=120, fresh=42, age=42, reject=0, qnn=20, center=1, rim=1, temporal=1,
                   cpu=9, rails={"NPU": {"source":"PDH", "gross_mj_per_fresh":100}})
        row.update(updates)
        return row

    def test_limits_and_missing_rail(self):
        a = self.run_data()
        b = self.run_data("small", age=30, rails={})
        rows = pipeline.summarize([a, b], self.args)
        self.assertTrue(all(row["mj"] is None for row in rows))
        self.assertEqual(rows[0]["work"], "small")
        for changes in [dict(age=100),dict(fps=110),dict(reject=.1),dict(fresh=20),
                        dict(center=3),dict(rim=4),dict(temporal=4)]:
            rows = pipeline.summarize([a,b,{**b,**changes}], self.args)
            self.assertEqual([r["eligible"] for r in rows], [True,False])
        for changes in [dict(key="101"),dict(ac=0)]:
            with self.assertRaises(ValueError):
                pipeline.summarize([a, {**b, **changes}], self.args)

    def test_total_qnn_budget_checks_each_round(self):
        self.args.max_qnn_ms = 30.
        first = self.run_data(qnn=27, qnn_p95=28)
        second = self.run_data(qnn=28, qnn_p95=30)
        best, = pipeline.summarize([first, second], self.args)
        self.assertTrue(best["eligible"])
        self.assertEqual(best["worst_qnn_p95"], 30.)
        for tail in [None, 0., float("nan"), 30.01]:
            row, = pipeline.summarize([first, dict(second, qnn_p95=tail)], self.args)
            self.assertFalse(row["eligible"])
            self.assertIn("QNN",row["reasons"][0])
        slower = dict(second, fresh=29.5, age=70)
        row, = pipeline.summarize([first, slower], self.args)
        self.assertEqual(len(row["reasons"]),2)
        self.assertIn("29.500", row["reasons"][1])
        # Old reports cannot be relabeled as conforming to a new limit.
        with tempfile.TemporaryDirectory() as tmp, self.assertRaisesRegex(ValueError,"QNN p95"):
            pipeline.install(dict(key="100", ac=1, settings=vars(self.args),
                                  rows=[dict(best, worst_qnn_p95=None)]), Path(tmp))

    def test_tiered_fidelity(self):
        primary = self.run_data(age=52)
        cheap = self.run_data("small", age=36, center=4)
        too_blurry = self.run_data("tiny", age=33, center=6)
        cut = self.run_data("cut", age=20, reject=.20)
        runs = [primary, cheap, too_blurry, cut]
        self.assertEqual(pipeline.tiered_rows(runs,self.args), pipeline.summarize(runs,self.args))
        self.args.fallback_age = [40]
        rows = pipeline.tiered_rows(runs,self.args)
        self.assertEqual([r["work"] for r in rows if r["eligible"]], ["large","small"])
        self.assertEqual(rows[1]["fallback_age"], 40)
        self.assertEqual(len(rows), len(runs))

    def test_live_arms(self):
        from scripts.benchmark_sustained_session import verify_replay_mode
        session = dict(config=dict(sync_mode=False, local_motion=True, native_mode=True,
                                   temporal_reprojection=False, foveated_preset=""))
        verify_replay_mode("pipeline_uniform", session)
        session["capture"] = {"actual": "Window WGC"}
        session["live_stages_ms"] = {"samples": 10, "interval_after": 160000}
        with self.assertRaisesRegex(RuntimeError, "1 ms"):
            verify_replay_mode("pipeline_fast", session)
        session["live_stages_ms"]["interval_after"] = 10000
        for arm in ("pipeline_fast", "pipeline_auto_fast", "pipeline_uniform", "pipeline_auto"):
            for invalid in ({"capture": {"actual": "Monitor WGC crop"}}, {"live_stages_ms": {}}):
                with self.assertRaisesRegex(RuntimeError, "Window WGC"):
                    verify_replay_mode(arm, {**session, **invalid}, compare_interval=True)
        verify_replay_mode("pipeline_fast", session)
        with self.assertRaisesRegex(RuntimeError, "occluded"):
            verify_replay_mode("pipeline_fast", dict(session, overall={"overlay_presents_occluded": 1}))
        for arm, policy in (("pipeline_adaptive", 3), ("pipeline_eco", 4)):
            stages = dict(samples=100, interval_after=160000, pacing=dict(fast=80, limited=20, failures=0))
            paced = dict(session, wgc_interval_policy=policy, live_stages_ms=stages)
            verify_replay_mode(arm, paced)
            with self.assertRaisesRegex(RuntimeError, "Adaptive"):
                verify_replay_mode(arm, dict(paced, wgc_interval_policy=1))
            stages["pacing"]["failures"] = 1
            with self.assertRaisesRegex(RuntimeError, "Adaptive"):
                verify_replay_mode(arm, paced)
        with self.assertRaises(RuntimeError):
            verify_replay_mode("pipeline_auto", session)
        session["calibrated_frames"] = {"2x_384":100}
        verify_replay_mode("pipeline_auto", session)
        with self.assertRaises(RuntimeError):
            verify_replay_mode("pipeline_uniform", session)
        with self.assertRaisesRegex(RuntimeError,"refresh policy"):
            verify_replay_mode("pipeline_wake", session)
        session["early_refresh"] = True
        verify_replay_mode("pipeline_wake", session)
        with self.assertRaisesRegex(RuntimeError,"refresh policy"):
            verify_replay_mode("pipeline_auto", session)

    def test_install(self):
        with tempfile.TemporaryDirectory() as folder:
            home = Path(folder)
            a = self.run_data()
            report = dict(key=a["key"], ac=a["ac"], settings=vars(self.args),
                          rows=pipeline.summarize([a], self.args))
            with self.assertRaises(ValueError):
                pipeline.install(report, home)
            report["rows"] = pipeline.summarize([a,a], self.args)
            with self.assertRaisesRegex(ValueError, "replay experiment"):
                pipeline.install(dict(report, settings=dict(report["settings"], pan_recovery=True)), home)
            self.assertFalse((home/"100.json").exists())
            pipeline.install(report, home)
            payload = (home/"100.json").read_bytes()
            self.assertEqual(json.loads(payload)["rows"][0]["preset"], "large")
            self.assertNotIn(b"bundle",payload)
            pipeline.install(report, home)
            self.assertEqual((home/"100.json.bak").read_bytes(), payload)
            report["rows"][0]["rail"] = None
            with self.assertRaises(ValueError):
                pipeline.install(report, home)
            report["key"] = "../bad"
            with self.assertRaises(ValueError):
                pipeline.install(report, home)
            self.assertEqual((home/"100.json").read_bytes(), payload)

    def test_grid_filter(self):
        names = ["384","448","512"]
        presets = [dict(id="1x_"+n,pass1=n,is_2x=False) for n in names]
        presets.append(dict(id="2x_512", pass1="512", pass2="512",is_2x=True))
        manifest = dict(presets=presets, graphs=[dict(name=n,valid=[int(n),int(n)*5//8]) for n in names])
        self.args.presets = ["1x_448","2x_512"]
        self.args.strategies = ["off","single","both","dense","balanced"]
        self.args.mode = "both"
        self.args.centers = [60,70]
        arms = list(pipeline.candidates(manifest,self.args))
        self.assertTrue(any(a.pair=="dense" for a in arms))
        self.assertFalse(any(a.pair=="dense" and a.center>65 for a in arms))
        self.assertFalse(any(a.mode=="async" and a.pair in ("single","both") for a in arms))
        self.assertTrue(any(a.mode=="sync" and a.pair=="both" for a in arms))

    def test_fixed_pan_verification(self):
        from scripts.compare_pan_fidelity import summarize
        job = dict(preset="outer", working_preset="grid", frames=[dict(edit_src_idx=i) for i in (-1,0,0)])
        modes = job["pan_comparison"] = {}
        for mode in ("off", *pipeline.PAN_MODES, "guarded"):
            n = int(mode != "off")
            modes[mode] = dict(samples=3, recovered=n, weight_sum=n, rejected=2-n,
                               center=2, rim=4, temporal=8)
        self.assertEqual(summarize(job)["modes"]["legacy"]["error"], 4)
        modes["blend"].update(recovered=0, rejected=2, weight_sum=0)
        with self.assertRaisesRegex(ValueError,"Confidence"):
            summarize(job)

    def test_matched_cadence_rounds(self):
        self.args.compare_cadence = True
        rows = [self.run_data(cadence=mode, round=n, pickup=3., fresh_age=29., waits=4, hits=2, wait_ms=3.)
                for mode in pipeline.CADENCE_MODES for n in (1,2)]
        result = pipeline.comparison_rows(rows, self.args)
        self.assertEqual([r["policy"] for r in result], ["auto","cadence"])
        self.assertIn("4 / 8", pipeline.cadence_table(dict(comparison=result)))
        for changes in [dict(hits=12),dict(pickup=None),dict(key="102"),dict(work="other")]:
            with self.assertRaises(ValueError):
                pipeline.comparison_rows(rows[:-1]+[{**rows[-1],**changes}], self.args)
        with self.assertRaisesRegex(ValueError,"cannot be installed"):
            pipeline.install(dict(key="100", ac=1, settings=dict(compare_cadence=True)))

    def test_predictive_comparison_requires_three_complete_arms(self):
        self.args.compare_cadence = self.args.include_predictive = True
        modes = ("auto", "cadence", "predictive")
        rows = [self.run_data(cadence=mode, round=n, pickup=2., fresh_age=30., waits=5, hits=4, wait_ms=8.)
                for mode in modes for n in (1,2)]
        self.assertEqual([r["policy"] for r in pipeline.comparison_rows(rows, self.args)], list(modes))
        with self.assertRaisesRegex(ValueError, "Missing matched"):
            pipeline.comparison_rows(rows[:-1], self.args)

    def test_delivery_breakdown_uses_same_frames(self):
        self.args.compare_cadence = True
        rows = [self.run_data(cadence=mode, round=n, pickup=3., fresh_age=29., waits=4, hits=2, wait_ms=3.,
                              oldest=dict(samples=58,tail=3,prepare=1,pending=n,producer=28,ready=1,
                                          display_and_reuse=25,age=55+n))
                for mode in pipeline.CADENCE_MODES for n in (1,2)]
        report = pipeline.cadence_table(dict(comparison=pipeline.comparison_rows(rows,self.args)))
        self.assertIn("1.00 | 1.50 | 28.00 | 1.00 | 25.00 | 56.50",report)
        rows[0]["oldest"]["age"] += 10
        with self.assertRaisesRegex(ValueError, "timing breakdown"):
            pipeline.comparison_rows(rows, self.args)

    def test_cadence_reports_tail_and_common_rail(self):
        self.args.compare_cadence = True
        rows = [self.run_data(cadence=mode, round=n, age=35 if n==1 else 69,
                              pickup=3., fresh_age=29., waits=4, hits=2, wait_ms=3.)
                for mode in pipeline.CADENCE_MODES for n in (1,2)]
        result = pipeline.comparison_rows(rows,self.args)
        self.assertLess(result[0]["age"],self.args.max_age)
        self.assertIn("69.000",result[0]["delivery_limits"][0])
        self.assertEqual(result[0]["rail"],"NPU")
        self.assertIn("100.0",pipeline.cadence_table(dict(comparison=result)))
        for reading in ({"source":"other","gross_mj_per_fresh":100},
                        {"source":"PDH","gross_mj_per_fresh":float("nan")}, {}):
            rows[0]["rails"]={"NPU":reading}
            result = pipeline.comparison_rows(rows,self.args)
            self.assertTrue(all(r["mj"] is None and r["rail"] is None for r in result))

    def test_history_experiment(self):
        self.args.compare_history = ["T4","T6"]
        rows = [self.run_data(history=mode, round=n, history_stats=dict(conditioned=10))
                for mode in ("T0","T4","T6") for n in (1,2)]
        result = pipeline.comparison_rows(rows, self.args)
        self.assertEqual([r["policy"] for r in result], ["T0","T4","T6"])
        self.assertIn("T6",pipeline.history_table(dict(comparison=result)))
        with self.assertRaisesRegex(ValueError,"Missing matched"):
            pipeline.comparison_rows(rows[1:], self.args)
        rows[-1]["history_stats"]["conditioned"] = 0
        with self.assertRaisesRegex(ValueError,"No usable input"):
            pipeline.comparison_rows(rows, self.args)
        with self.assertRaisesRegex(ValueError,"cannot be installed"):
            pipeline.install(dict(key="100", ac=1, settings=dict(compare_history=["T4"])))

    def test_matched_pan_rounds(self):
        rows = [self.run_data(pan_mode=mode, round=n, rejection_counts=dict(recovered=1, weight_sum=.5))
                for mode in pipeline.PAN_MODES for n in (1,2)]
        result = pipeline.comparison_rows(rows, self.args)
        self.assertEqual(len(result), 4)
        table = pipeline.pan_table(dict(comparison=result, settings=vars(self.args)))
        self.assertIn("50.0%", table)
        self.assertIn("combined", table)
        with self.assertRaisesRegex(ValueError, "duplicate"):
            pipeline.comparison_rows(rows[:-1]+[rows[-2]], self.args)
        with self.assertRaisesRegex(ValueError,"Missing matched"):
            pipeline.comparison_rows(rows[:-1], self.args)
        with self.assertRaisesRegex(ValueError,"replay experiment"):
            pipeline.install(dict(key="100", ac=1, settings=dict(compare_pans=True)))

    def test_live_governor_and_quality(self):
        self.compile_and_run("pipeline_auto")

    def test_pan_recovery(self):
        self.compile_and_run("pan_recovery")

    def test_lift_quantization(self):
        if os.name != "nt":
            self.skipTest("requires ARM64 Windows toolchain")
        from scripts.run_universal_overlay import COMPILER
        if not COMPILER.is_file() or not COMPILER.name.startswith("aarch64"):
            self.skipTest("requires ARM64 Windows toolchain")
        self.compile_and_run("lift_quant", COMPILER, ["-O3","-ffp-contract=off","-march=armv8.6-a+fp16"])

    def test_neural_history(self):
        if os.name != "nt":
            self.skipTest("requires ARM64 Windows toolchain")
        from scripts.run_universal_overlay import COMPILER
        if not COMPILER.is_file() or not COMPILER.name.startswith("aarch64"):
            self.skipTest("requires ARM64 Windows toolchain")
        self.compile_and_run("neural_history", COMPILER, ["-O3","-ffp-contract=off","-march=armv8.6-a+fp16"])

    def test_sync_frames(self):
        if os.name != "nt":
            self.skipTest("requires ARM64 Windows toolchain")
        from scripts.run_universal_overlay import COMPILER
        if not COMPILER.is_file() or not COMPILER.name.startswith("aarch64"):
            self.skipTest("requires ARM64 Windows toolchain")
        self.compile_and_run("sync_frames", COMPILER, ["-march=armv8.6-a+fp16"])

    def test_native_composition(self):
        if os.name != "nt":
            self.skipTest("requires ARM64 Windows toolchain")
        from scripts.run_universal_overlay import COMPILER
        if not COMPILER.is_file() or not COMPILER.name.startswith("aarch64"):
            self.skipTest("requires ARM64 Windows toolchain")
        self.compile_and_run("compose_native", COMPILER, ["-O3","-ffp-contract=off","-march=armv8.6-a+fp16"])

    def test_panel_layout(self):
        if os.name != "nt":
            self.skipTest("Win32 panel")
        from scripts.run_universal_overlay import COMPILER
        if not COMPILER.is_file() or not COMPILER.name.startswith("aarch64"):
            self.skipTest("requires ARM64 Windows toolchain")
        self.compile_and_run("panel_layout", COMPILER,
                             ["-municode","-Inative/third_party","-luser32","-lgdi32","-lole32",
                              "-lwindowscodecs","-luuid","-lshlwapi","-lshell32"])

    def compile_and_run(self, name, compiler=None, extra=()):
        compiler = compiler or shutil.which("g++" if os.name == "nt" else "c++")
        if not compiler and os.name == "nt":
            from scripts.run_universal_overlay import COMPILER
            compiler = COMPILER if COMPILER.is_file() else None
        if not compiler:
            self.skipTest("C++17 compiler unavailable")
        with tempfile.TemporaryDirectory() as folder:
            exe = Path(folder)/(name+".exe")
            flags = ["-static"] if os.name=="nt" else []
            subprocess.run([compiler,"-std=c++17","-O1",*flags,"-Inative",
                            f"tests/{name}.cpp","-o",exe,*extra],
                           cwd=Path(__file__).resolve().parents[1],check=True,timeout=120)
            subprocess.run([exe], cwd=folder, check=True, timeout=20)
