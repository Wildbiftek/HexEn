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

    def test_renderer_scope_and_fallback(self):
        with tempfile.TemporaryDirectory() as tmp:
            root=Path(tmp)
            row=dict.fromkeys(("target_p99","overlay_gap_p95_ms","overlay_gap_p99_ms",
                               "correction_age_p95_ms","fresh_corrections_per_s","cpu_cores",
                               "dx12_busy","early_offers"),1)
            row["frames"]=42
            arms=("dx11","dx12","dx12-direct")
            report=dict(scene="fixture",seconds=8,players=dict.fromkeys(arms,"same"),
                        samples={k:[row,row] for k in arms})
            (root/"summary.json").write_text(json.dumps(report))
            for arm in arms:
                direct=arm=="dx12-direct"
                d=dict(presentation=arm.split("-")[0].upper(),dx12_failed=False,opaque_fallbacks=0,opaque_frames=42,
                       hybrid_early=False,hardware={"profile":"X2"},resolution=[2880,1800],
                       pipeline_key="one",config=dict(preset="pair",native_mode=True,hdr_active=True),effect_rate="full",
                       present_queue=2,present_sync_interval=1,direct_wgc=direct,
                       live_stages_ms=dict(admission=dict(attached=1,timeouts=0,fallback=0)),
                       overall={"overlay_presents_ok":42},capture={"actual":"Window WGC","retries":0},
                       hybrid=dict(frames=42,cpu_frames=0,unedited=2,gpu_refinements=40,dx12_frames=42 if arm!="dx11" else 0,
                                   direct_inputs=42 if direct else 0,dx12_input_bytes=0,local_copies=0))
                for i in range(2):
                    path=root/f"{i}-{arm}.json"
                    path.write_text(json.dumps(d))
            self.assertFalse(pipeline.screen_renderers(root)["installable"])
            for patch in (dict(dx12_failed=True), dict(pipeline_key="different"),dict(hardware={"profile":"X"}),
                          dict(direct_wgc=False),dict(hybrid={**d["hybrid"],"direct_inputs":41}),
                          dict(hybrid={**d["hybrid"],"dx12_input_bytes":4096}),
                          dict(live_stages_ms=dict(admission=dict(attached=1,timeouts=1,fallback=1)))):
                path.write_text(json.dumps({**d,**patch}))
                with self.assertRaises(ValueError):
                    pipeline.screen_renderers(root)

    def test_renderer_display_history(self):
        from scripts.renderer_report import display_metrics, records
        hist=dict(fps=24, intervals=dict(p99=83))
        history=dict(source=dict(coverage=.99,submitted=hist,displayed=None),
                     overlay=dict(coverage=.99,displayed=hist,display_delay=dict(n=200,p95=55)))
        self.assertEqual(display_metrics(history)["displayed_fps"],24)
        missing={**history,"source":dict(unavailable="gap")}
        self.assertIsNone(display_metrics(missing,synthetic=True)["source_submit_fps"])
        self.assertIsNone(display_metrics(history,overlay_only=True)["source_submit_fps"])
        self.assertIsNone(display_metrics(missing,overlay_only=True)["source_submit_p99_ms"])
        with self.assertRaises(ValueError):
            display_metrics(missing)
        history["overlay"]["coverage"]=.5
        with self.assertRaises(ValueError):
            display_metrics(history,overlay_only=True)
        with self.assertRaises(ValueError):
            display_metrics(history)
        arms=["dx11","dx12-direct"]
        with tempfile.TemporaryDirectory() as tmp:
            root=Path(tmp)
            rows=[dict(arm=a,key=f"{i}-{a}") for i,order in enumerate([arms,arms[::-1]]) for a in order]
            self.assertEqual(len(records(root,rows)[0]),4)
            for invalid in (rows[:-1],rows[::-1],rows+[rows[0]]):
                with self.assertRaises(ValueError):
                    records(root,invalid)
            rows[2]["key"]="1-dx12-direct-retry1"
            self.assertEqual(len(records(root,rows)[0]),4)

    def test_direct_capture_queue_and_ownership(self):
        from scripts.presentation_modes import verify_renderer
        session=dict(presentation="DX12",present_queue=1,present_sync_interval=1,
                     dx12_failed=False,hybrid_early=False,direct_wgc=True,effect_rate="full",
                     opaque_frames=31,opaque_fallbacks=0,overall=dict(overlay_presents_ok=31),
                     config=dict(native_mode=True,hdr_active=True),capture=dict(actual="Window WGC"),
                     hybrid=dict(frames=31,dx12_frames=31,cpu_frames=0,unedited=1,gpu_refinements=30,
                                 direct_inputs=31,dx12_input_bytes=0,local_copies=0),
                     live_stages_ms=dict(admission=dict(attached=1,fallback=1,timeouts=1)))
        verify_renderer(session,"dx12-direct-one")
        base=dict(session,present_queue=2,capture_clock=True,
                  hybrid=dict(session["hybrid"],capture_clock_ms=[[0,1,2,3]]*31))
        balance=dict(graphics=13,compute=18,trials=1,kept=1,rejected=0,
                     observations=[12,17],unavailable=0)
        switched=dict(base,hybrid_early=True,split_proxy=True,adaptive_proxy=True,
                      hybrid=dict(base["hybrid"],balance=balance))
        verify_renderer(switched,"dx12-direct-clock-adaptive")
        forecast=dict(balance,forecasts=30,pressure=10,late_slots=8,hits=7,
                      withheld=1,extensions=0,max_hold=36)
        trial=dict(switched,predictive=True,long_backoff=True,
                   hybrid=dict(switched["hybrid"],balance=forecast,slot_checks=8,
                               slot_wakes=6,slot_prepared=5,slot_offers=3))
        verify_renderer(trial,"dx12-direct-clock-predict")
        broad=dict(trial,all_slot_waits=True,hybrid=dict(trial["hybrid"],slot_checks=30))
        verify_renderer(broad,"dx12-direct-clock-overlap")
        verify_renderer(dict(broad,pack_graphics=True),"dx12-direct-clock-pack-overlap")
        verify_renderer(dict(broad,present_queue=1),"dx12-direct-clock-one-overlap")
        compute=dict(broad,compute_proxy=True,adaptive_proxy=False)
        verify_renderer(compute,"dx12-direct-clock-fixed-overlap")
        verify_renderer(dict(compute,resolve_compute=True),"dx12-direct-clock-resolve-overlap")
        for variant in ("resolve","fixed","pack","one","isolated-high"):
            with self.assertRaises(ValueError):
                verify_renderer(broad,"dx12-direct-clock-"+variant+"-overlap")
        with self.assertRaises(ValueError):
            verify_renderer(broad,"dx12-direct-clock-predict")
        limited=dict(trial,predictive=False,hybrid=dict(base["hybrid"],
                     balance=dict(balance,max_hold=36,extensions=0,forecasts=0)))
        verify_renderer(limited,"dx12-direct-clock-backoff")
        for invalid in (dict(hits=9),dict(pressure=7),dict(extensions=2),
                        dict(withheld=2),dict(max_hold=288),dict(forecasts=0)):
            with self.assertRaises(ValueError):
                verify_renderer(dict(trial,hybrid=dict(trial["hybrid"],balance=dict(forecast,**invalid))),
                                "dx12-direct-clock-predict")
        with self.assertRaises(ValueError):
            verify_renderer(trial,"dx12-direct-clock-backoff")
        for invalid in (dict(graphics=11),dict(trials=0),dict(unavailable=1),
                        dict(observations=[12,20])):
            with self.assertRaises(ValueError):
                verify_renderer(dict(switched,hybrid=dict(base["hybrid"],balance=dict(balance,**invalid))),
                                "dx12-direct-clock-adaptive")
        with self.assertRaises(ValueError):
            verify_renderer(switched,"dx12-direct-clock-split")
        for tag, options in (("above",dict(gpu_above=True)),
                             ("compute",dict(compute_proxy=True,split_proxy=True,hybrid_early=True)),
                             ("hwnd",dict(hwnd_flip=True)),
                             ("zero",dict(opaque_immediate=True,present_sync_interval=0))):
            arm="dx12-direct-clock-"+tag
            verify_renderer(dict(base,**options),arm)
            with self.assertRaises(ValueError):
                verify_renderer(base,arm)
            with self.assertRaises(ValueError):
                verify_renderer(dict(base,**options),"dx12-direct-clock")
        with self.assertRaises(ValueError):
            verify_renderer(session,"dx12-direct")
        with self.assertRaises(ValueError):
            verify_renderer({**session,"present_queue":2},"dx12-direct-high")
        verify_renderer({**session,"present_queue":2,"hybrid":{**session["hybrid"],"dx12_priority":100}},
                        "dx12-direct-high")
        scheduled=dict(session,present_queue=2,dx12_schedule="paced",
                       hybrid=dict(session["hybrid"],submission=dict(checks=30,pending=6,hot=20,
                                                                     delayed=4,splits=0)))
        verify_renderer(scheduled,"dx12-direct-paced")
        with self.assertRaises(ValueError):
            verify_renderer(scheduled,"dx12-direct")
        with self.assertRaises(ValueError):
            verify_renderer(dict(scheduled,dx12_schedule="rush"),"dx12-direct-rush")
        with self.assertRaises(ValueError):
            verify_renderer(dict(scheduled,hybrid=session["hybrid"]),"dx12-direct-paced")
        stage=dict(session,present_queue=2,capture_clock=True,proxy_prime=True,
                   proxy_stage=True,hybrid_early=True,hybrid=dict(session["hybrid"],
                   capture_clock_ms=[[0,1,2,3]]*31,slot_checks=28,slot_wakes=6,slot_prepared=5,
                   slot_offers=0,early_offers=0,early_wakes=12,staged_pairs=10,staged_used=9))
        verify_renderer(stage,"dx12-direct-stage")
        for changes in (dict(early_offers=1),dict(staged_used=11),dict(slot_wakes=4),
                        dict(capture_clock_ms=[])):
            with self.assertRaises(ValueError):
                verify_renderer(dict(stage,hybrid=dict(stage["hybrid"],**changes)),"dx12-direct-stage")
        with self.assertRaises(ValueError):
            verify_renderer(stage,"dx12-direct-prime")
        for tag,key in (("blit","blits"),("draw","plain_draws"),("proxy","proxy_only")):
            trial="dx12-direct-clock-"+tag
            h=dict(session["hybrid"],gpu_refinements=0,unedited=31,offers=0,mapped=0,
                   submitted=31 if tag=="proxy" else 0,capture_clock_ms=[[0,1,2,3]]*31)
            h[key]=31
            control=dict(session,present_queue=2,capture_clock=True,hybrid=h,counters=dict(npu_calls=0),
                         overall=dict(overlay_presents_ok=31,fresh_corrections=0,qnn_ms_med=0))
            verify_renderer(control,trial)
            isolated=dict(h,isolated_queue=True,capture_queue_priority=0,dx12_priority=100)
            verify_renderer(dict(control,hybrid=isolated),trial+"-isolated-high")
            with self.assertRaises(ValueError):
                verify_renderer(control,"dx12-direct-clock")
            with self.assertRaises(ValueError):
                verify_renderer(control,trial+"-isolated")
            with self.assertRaises(ValueError):
                verify_renderer(dict(control,counters=dict(npu_calls=1)),trial)
            with self.assertRaises(ValueError):
                verify_renderer(dict(control,hybrid=dict(h,offers=1)),trial)
            with self.assertRaises(ValueError):
                verify_renderer(dict(control,hybrid=dict(isolated,capture_queue_priority=100)),
                                trial+"-isolated-high")
        session["hybrid"]["local_copies"]=1
        with self.assertRaises(ValueError):
            verify_renderer(session,"dx12-direct-one")

    def test_synthetic_dma(self):
        from scripts.dx12_packets import read_trace,packet,classify
        rows=[(1,178,0),(2,175,0),(3,176,1),(4,175,0),(20,176,0),(21,180,0)]
        self.assertEqual(packet(rows[::-1]),(1,2,20,1))
        self.assertIsNone(packet(rows[:-1]))
        self.assertIsNone(packet(rows+[rows[1]]))
        self.assertIsNone(packet(rows[:2]+[(3,176,0)]+rows[3:]))
        result=classify(19.5,packet(rows),[(0,1,19,0),(1.25,1.5,5,0)])
        self.assertTrue(result["older_ended_near"])
        self.assertTrue(result["newer_dispatched_first"])
        self.assertEqual(result["dispatched_to_gpu_ms"],17.5)
        with self.assertRaises(ValueError):
            classify(22,packet(rows),[])
        with tempfile.TemporaryDirectory() as tmp:
            path=Path(tmp)/"test.csv"
            path.write_text("start,1000,50,0\nend,0,1,0,0,0\n")
            with self.assertRaises(ValueError):
                read_trace(path)

    def test_source_render_order(self):
        from scripts.renderer_report import render_order, source_finishes
        from scripts.dx12_residence import marker_after_game
        with tempfile.TemporaryDirectory() as tmp:
            p=Path(tmp)/"game.csv"
            header="pid,qpc_frequency,present_start_qpc,swap_chain_index,render_present_ms\n"
            lines=["7,1000,10,1,60\n","7,1000,50,1,50\n","7,1000,120,1,20\n"]
            p.write_text(header+"".join(lines))
            source=source_finishes(p,1000,0,200,"6")
            # Include a later game submission that finishes first, an
            # isolated gap and an interval outside the source coverage.
            s=render_order(source,[(20,102),(75,110),(5,110)])
            self.assertEqual(s,dict(over_80_ordered=2,over_80_later_game_first=1,
                                    over_80_multiple=1,over_80_within_3=1))
            self.assertEqual(render_order(source,[(50,100)])["over_80_later_game_first"],0)
            tied = render_order([(10,15),(60,100),(110,120)], [(50,100)])
            self.assertEqual(tied["over_80_later_game_first"], 0)
            ends=sorted((end,begin) for begin,end in source)
            self.assertEqual(marker_after_game(ends,20,102,100.4),100.4-100)
            self.assertEqual(marker_after_game(ends,20,102,40),-60)
            self.assertIsNone(marker_after_game(ends,50,110,109))
            self.assertIsNone(marker_after_game(ends,20,100,99))
            for invalid in (lines[::-1],lines+[lines[-1]],[lines[0].replace(",60",",nan")]):
                p.write_text(header+"".join(invalid))
                with self.assertRaises(ValueError):
                    source_finishes(p,1000,0,200,"6")

    def test_producer_report_keeps_mixed_modes_separate(self):
        from scripts.renderer_report import producer_report, PRODUCERS
        from unittest.mock import patch
        with tempfile.TemporaryDirectory() as tmp, patch("scripts.renderer_report.verify_renderer"), \
                patch("scripts.renderer_report.capture_metrics") as timing:
            root=Path(tmp)
            info=dict(hardware={},resolution=[2880,1800],config={},pipeline_key="test",capture=dict(retries=0),
                      qpc_frequency=1000,qpc_window=[0,12000],
                      live_stages_ms=dict(admission=dict(timeouts=0)),
                      overall=dict(fresh_corrections_per_s=30,correction_age_p95_ms=35))
            history=dict(qpc_frequency=1000,qpc_window=[1000,9000],source={},
                         overlay=dict(dropped=1,coverage=1,displayed=dict(fps=30,intervals=dict(p99=42)),
                                      display_delay=dict(n=240,p95=22)))
            study=dict(rounds=2,arm="dx12-direct-clock-overlap",samples=[])
            path=root/"producer.json"
            for i,scenes in enumerate((PRODUCERS, reversed(PRODUCERS))):
                for scene in scenes:
                    (root/f"{i}-{scene}.json").write_text(json.dumps(info))
                    (root/f"{i}-{scene}.display.json").write_text(json.dumps(history))
                    study["samples"].append(dict(trial=i,scene=scene,soc_w=None,
                                                metrics=dict(target_fps=32,target_p99=34)))
            path.write_text(json.dumps(study))
            stage=dict(p95=8)
            timing.return_value=dict(displayed=240,shown_modes={"8":240},pending_render=stage,
                                     display_tail=stage,ready_to_display=dict(p95=16))
            summary=producer_report(root)["summary"]
            self.assertEqual(summary["bandwidth"]["dropped"],2)
            self.assertEqual(summary["bandwidth-fine"]["ready_ms"],16)
            duel=dict(study,duel="bandwidth-fine",samples=[
                row for row in study["samples"] if row["scene"] in ("bandwidth","bandwidth-fine")])
            path.write_text(json.dumps(duel))
            self.assertEqual(set(producer_report(root)["summary"]),{"bandwidth","bandwidth-fine"})
            path.write_text(json.dumps(dict(duel,duel="bandwidth")))
            with self.assertRaises(ValueError):
                producer_report(root)
            path.write_text(json.dumps(study))
            timing.return_value["shown_modes"]={"4":10,"8":230}
            self.assertFalse(producer_report(root)["summary"])
            study["pulse_exe"]="shader"
            path.write_text(json.dumps(study))
            with self.assertRaises(ValueError):
                producer_report(root)
            del study["pulse_exe"]
            study["samples"].pop()
            path.write_text(json.dumps(study))
            with self.assertRaises(ValueError):
                producer_report(root)

    def test_capture_ready_join(self):
        from scripts.renderer_report import capture_metrics
        with tempfile.TemporaryDirectory() as tmp:
            path=Path(tmp)/"trial.overlay.csv"
            rows=[[t-18,t-3,t-2,t] for t in range(1010,3510,100)]
            rows[3][0]=0  # callback changed while taking the newest frame
            s=dict(qpc_frequency=1000,qpc_window=[0,6600],hybrid=dict(capture_clock_ms=rows))
            header="pid,qpc_frequency,present_start_qpc,swap_chain_index,dropped,until_displayed_ms\n"
            lines=[f"5,1000,{r[3]},1,0,60\n" for r in rows]
            lines[0]="5,1000,1010,1,1,\n"
            path.write_text(header+"".join(lines))
            result=capture_metrics(s,path)
            self.assertEqual((result["matched"],result["displayed"],result["stable"]),(25,24,23))
            self.assertEqual(result["shown_modes"],{"unknown":24})
            self.assertEqual(result["ready_to_display"]["p95"],78)
            self.assertEqual(result["ready_to_acquire"]["p99"],16)
            self.assertEqual(result["acquire_to_display"]["p50"],62)
            self.assertEqual(result["acquire_to_present"]["p95"],2)
            self.assertEqual(result["over_80"],0)
            self.assertEqual((result["submit_gaps_100"],result["gaps_with_notice"],
                              result["gaps_90_before_notice"]),(24,23,0))
            rows[1][0]=rows[1][3]-4
            self.assertEqual(capture_metrics(s,path)["gaps_90_before_notice"],1)
            rows[1][0]=rows[1][3]-18
            extended=dict(s,qpc_window=[0,11000])
            pulse=dict(start=1200,end=6200,frequency=1000)
            self.assertEqual(capture_metrics(extended,path,pulse=pulse)["matched"],23)
            sparse=capture_metrics(extended,path,pulse=dict(pulse,start=2200,end=7200))
            self.assertEqual(sparse["displayed"],13)
            self.assertIsNone(sparse["ready_to_display"]["p95"])
            with self.assertRaises(ValueError):
                capture_metrics(s,path,pulse=pulse)
            with self.assertRaises(ValueError):
                capture_metrics(extended,path,pulse=dict(pulse,frequency=1001))
            path.write_text(header+"".join(lines).replace(",60\n",",180\n"))
            slow=capture_metrics(s,path)
            self.assertEqual((slow["over_80"],slow["over_80_post_90"]),(23,23))
            self.assertEqual(slow["over_80_timed"],0)
            self.assertIsNone(slow["pending_render"]["p95"])
            data=[x.rstrip()+",5,155\n" for x in lines]
            data[-1]=data[-1].replace(",5,155",",15,10")
            path.write_text(header.rstrip()+",in_present_ms,render_present_ms\n"+
                            "".join(data).replace(",60,",",180,"))
            timed=capture_metrics(s,path)
            self.assertEqual((timed["over_80_timed"],timed["over_80_render_40"],timed["over_80_display_40"]),
                             (23,22,1))
            self.assertEqual(timed["stage_samples"],23)
            self.assertEqual([timed[k]["p50"] for k in
                              ("present_call","pending_render","display_tail")],[5,150,25])
            path.write_text(header+"".join(lines))
            for i,bad in [(0,rows[4][0]),(0,rows[5][2]),(1,float("nan")),(2,rows[5][3]+1)]:
                saved=rows[5][i]
                rows[5][i]=bad
                with self.assertRaises(ValueError):
                    capture_metrics(s,path)
                rows[5][i]=saved
            for invalid in [lines[3:],lines[::-1],lines+[lines[-1]],
                            [x.replace(",60",",-1") for x in lines],
                            [lines[0].replace("5,1000","6,1000"),*lines[1:]]]:
                path.write_text(header+"".join(invalid))
                with self.assertRaises(ValueError):
                    capture_metrics(s,path)

    def test_bridge_room(self):
        from scripts.renderer_report import bridge_windows
        def test(*ticks):
            return tuple(bridge_windows([[t,t,t,t+1] for t in ticks],1,501).values())
        self.assertEqual(test(10,50,90,140),(1,0,0))
        self.assertEqual(test(10,50,90,145),(1,1,0))
        self.assertEqual(test(10,50,90,148),(1,1,1))
        self.assertEqual(test(10,50,90,0,200),(0,0,0))
        self.assertEqual(test(10,25,65,160),(0,0,0))
        self.assertEqual(test(10,70,130,250),(0,0,0))

    def test_source_gap_clock(self):
        from scripts.renderer_report import source_gaps
        with tempfile.TemporaryDirectory() as tmp:
            path=Path(tmp)/"fixture.csv"
            header="pid,qpc_frequency,present_start_qpc,swap_chain_index\n"
            records="".join(f"2,1000,{t},1\n" for t in (100,300,200,500))
            path.write_text(header+records)
            result=source_gaps(path,1000,"1",[(1,110),(105,301),(310,499),(400,501)])
            self.assertEqual(result,dict(source_bracketed=2,source_gap_90=1,source_within_5=2))
            for hz,pid in ((2000,"1"),(1000,"2")):
                with self.assertRaises(ValueError):
                    source_gaps(path,hz,pid,[])
            path.write_text(header+records+records)
            with self.assertRaises(ValueError):
                source_gaps(path,1000,"1",[])

    def test_dx12_fence_bounds(self):
        from scripts.dx12_residence import stages, dominant
        raw=[10,80,.2,11,85,86,0,86,88,12]
        s=stages(raw,False)
        self.assertEqual((s["submit_to_gpu"],s["fence_observed"],s["post_fence_min"]),(74,70,5))
        self.assertEqual((s["proxy"],s["reconstruction"]),(1,2))
        self.assertEqual(dominant(dict(s,after_last_marker=5)),"before_fence_observed")
        self.assertEqual(dominant(dict(s,after_last_marker=99)),"after_last_marker")
        probed=stages([*raw,9,71],False)
        self.assertEqual((probed["dispatch"],probed["prior_queue"],probed["remaining_after_probe"]),(62,60,14))
        self.assertEqual(stages([*raw,9,10],True)["remaining_after_probe"],74)
        with self.assertRaises(ValueError):
            stages([*raw,9,86],True)
        self.assertNotIn("fence_observed",stages(raw,True))
        raw[1]=87
        self.assertEqual(stages(raw,False)["post_fence_min"],0)
        raw[1]=-1
        self.assertNotIn("post_fence_min",stages(raw,False))
        for index,value in [(4,9),(5,84),(6,13),(8,85),(8,float("nan"))]:
            broken=raw.copy()
            broken[index]=value
            with self.assertRaises(ValueError):
                stages(broken,False)

    def test_post_submission_partition(self):
        from scripts.dx12_residence import post_submit
        row=[10,-1,-1,12,21,22,13,83,84,14]
        parts=post_submit(row,14,3,72,81)
        self.assertEqual(tuple(parts.values()),(3,4,1,61,1,2,9))
        self.assertEqual(sum(parts.values()),81)
        self.assertEqual(tuple(post_submit(row,14,80,72,81).values()),(80,0,0,0,0,0,1))
        for render in (45,82,float("nan")):
            with self.assertRaises(ValueError):
                post_submit(row,14,3,render,81)

    def test_bridge_requires_displayed_base(self):
        from scripts.renderer_report import bridge_windows
        rows=[[t,t,t,t+1] for t in (10,30,50,95)]
        for time,ready in ((75,1),(76,0),(float("inf"),0)):
            result=bridge_windows(rows,1,100,{51:time})
            self.assertEqual((result["bridge_matched"],result["bridge_base_visible"]),(1,ready))

    def test_dx12_prior_list_overlap(self):
        from scripts.dx12_residence import queue_overlap
        current=[10,-1,-1,12,81,82,0,83,84,13,9,78]
        for first,done,expected in [(2,4,(0,0,66)), (4,34,(0,22,44)),
                                    (25,27,(13,2,51)), (76,78.1,(64,2,0))]:
            prev=[1,-1,-1,2,first,first,0,first,done,3]
            result=queue_overlap(prev,current)
            self.assertEqual(tuple(result[k] for k in ("previous_wait","previous_span","clear_queue_delay")),expected)
            self.assertEqual(sum(expected)+3,69)
            self.assertNotIn("clear_queue_delay",queue_overlap(prev,current[:10]))
        self.assertFalse(queue_overlap(current,current))

    def test_queue_trace_display_join(self):
        from scripts.dx12_residence import analyze
        from unittest.mock import patch
        with tempfile.TemporaryDirectory() as tmp, patch("scripts.presentation_modes.verify_renderer"):
            session=Path(tmp)/"trial.json"
            events=session.with_suffix(".overlay.csv")
            rows=[[t,t+85,1,t+1,t+87,t+88,0,t+88,t+90,t+2] for t in range(1000,3000,100)]
            info=dict(qpc_window=[0,6000],qpc_frequency=1000,
                      hybrid=dict(frames=20,dx12_queue_ms=rows),live_stages_ms=dict(admission=dict(timeouts=1)))
            session.write_text(json.dumps(info))
            header="pid,qpc_frequency,present_start_qpc,swap_chain_index,dropped,until_displayed_ms\n"
            lines=[f"5,1000,{r[-1]},1,0,94\n" for r in rows]
            events.write_text(header+"".join(lines))
            result=analyze(session,"dx12")
            self.assertEqual(result["over_80_dominant"],{"before_fence_observed":20})
            self.assertEqual(result["steady"]["after_last_marker"]["mean"],6)
            self.assertEqual(result["over_80_probed"],0)
            info["hybrid"]["dx12_queue_ms"]=[r+[r[0]-1,r[0]+76] for r in rows]
            session.write_text(json.dumps(info))
            result=analyze(session,"dx12")
            self.assertEqual(result["over_80_prior_majority"],20)
            self.assertEqual(result["over_80_clear_above_40"],19)
            self.assertEqual(result["over_80_previous_finished"],19)
            self.assertEqual(result["over_80_previous_span_above_40"],0)
            info["hybrid"]["dx12_queue_ms"].reverse()
            session.write_text(json.dumps(info))
            self.assertEqual(result,analyze(session,"dx12"))
            source=session.with_suffix(".csv")
            source.write_text(header+"".join(lines))
            bad_source=analyze(session,"dx12")
            self.assertEqual(bad_source["source_status"],"invalid source timeline")
            self.assertEqual(bad_source["over_80_source_compared"],0)
            self.assertEqual(bad_source["matched"],20)
            source.write_text(header.rstrip()+",render_present_ms\n"+"".join(
                line.replace("5,1000","8,1000").rstrip()+",80\n" for line in lines))
            events.write_text(header.rstrip()+",render_present_ms\n"+"".join(
                line.rstrip()+",90\n" for line in lines))
            self.assertEqual(analyze(session,"dx12")["over_80_source_above_40"],19)
            for bad in (lines[3:],lines[::-1],lines+[lines[-1]],[x.replace(",94",",2") for x in lines]):
                events.write_text(header+"".join(bad))
                with self.assertRaises(ValueError):
                    analyze(session,"dx12")

    def test_pending_source_intervals(self):
        from scripts.dx12_residence import pending_intervals, overlap_ms
        with tempfile.TemporaryDirectory() as tmp:
            source=Path(tmp)/"game.csv"
            header="pid,qpc_frequency,present_start_qpc,swap_chain_index,render_present_ms\n"
            lines=["7,1000,10,1,50\n","7,1000,20,1,50\n","7,1000,80,1,12\n"]
            source.write_text(header+"".join(lines))
            spans=pending_intervals(source,1000,"5")
            self.assertEqual(spans,[(10,70),(80,92)])
            self.assertEqual(overlap_ms(spans,30,85),45)
            self.assertEqual(overlap_ms(spans,64,46),0)
            self.assertEqual(overlap_ms(spans,1,9),0)
            for hz,pid in [(999,"5"),(1000,"7")]:
                with self.assertRaises(ValueError):
                    pending_intervals(source,hz,pid)
            source.write_text(header+"".join(lines[::-1]))
            with self.assertRaises(ValueError):
                pending_intervals(source,1000,"5")

    def test_frame_pipeline(self):
        self.compile_and_run("frame_pipeline")

    def test_panel_layout(self):
        if os.name != "nt":
            self.skipTest("Win32 panel")
        from scripts.run_universal_overlay import COMPILER
        if not COMPILER.is_file() or not COMPILER.name.startswith("aarch64"):
            self.skipTest("requires ARM64 Windows toolchain")
        self.compile_and_run("panel_layout", COMPILER,
                             ["-municode","-Inative/third_party","-luser32","-lgdi32","-lole32",
                              "-lwindowscodecs","-luuid","-lshlwapi","-lshell32"])

    def test_thermal_pacing(self):
        self.compile_and_run("thermal_pacing")

    def test_vk_ion_ring(self):
        self.compile_and_run("vk_ion_ring")

    def test_fse_standdown(self):
        self.compile_and_run("fse_standdown")

    def test_borderless_autolock(self):
        self.compile_and_run("borderless_autolock")

    def test_gpu_auto_hysteresis(self):
        self.compile_and_run("gpu_auto_hysteresis")

    def test_gpu_foveation_math(self):
        self.compile_and_run("gpu_foveation_math")

    def test_look_presets(self):
        self.compile_and_run("look_presets")

    def test_vk_selfcheck(self):
        self.compile_and_run("vk_selfcheck")

    def test_gpu_antiflicker(self):
        self.compile_and_run("gpu_antiflicker")

    def test_flow_steps(self):
        self.compile_and_run("flow_steps")

    def test_vk_flow_steps_parity_smoke(self):
        if os.name != "nt":
            self.skipTest("Adreno Vulkan QCOM block-match parity test")
        from scripts.run_universal_overlay import COMPILER, OUT_DIR
        from scripts import async_vulkan as avk
        vk_inc = avk.discover_vulkan_include()
        if not COMPILER.is_file() or not COMPILER.name.startswith("aarch64") or not vk_inc:
            self.skipTest("requires ARM64 Windows toolchain + Vulkan headers")
        spv_dir = OUT_DIR / "vk_apex_spv"
        if not (spv_dir / "vkFlowMatchF.hpp").is_file():
            avk.apex_shaders(spv_dir)
        with tempfile.TemporaryDirectory() as folder:
            exe = Path(folder) / "vk_flow_steps_bench.exe"
            subprocess.run(
                [COMPILER, "-std=c++17", "-O2", "-static", "-march=armv8.6-a+fp16+dotprod+i8mm",
                 "-Inative", "-Itests", f"-I{spv_dir}", f"-I{vk_inc}",
                 "tests/vk_flow_steps_bench.cpp", "-o", exe],
                cwd=Path(__file__).resolve().parents[1], check=True, timeout=120,
            )
            subprocess.run([exe, "--quick"], cwd=folder, check=True, timeout=60)

    def test_vk_flow_catchup_smoke(self):
        if os.name != "nt":
            self.skipTest("Adreno Vulkan catch-up test")
        from scripts.run_universal_overlay import COMPILER, OUT_DIR
        from scripts import async_vulkan as avk
        vk_inc = avk.discover_vulkan_include()
        if not COMPILER.is_file() or not COMPILER.name.startswith("aarch64") or not vk_inc:
            self.skipTest("requires ARM64 Windows toolchain + Vulkan headers")
        spv_dir = OUT_DIR / "vk_apex_spv"
        cu_hdr = spv_dir / "vkApexFlowCatchup.hpp"
        flow_src = Path(__file__).resolve().parents[1] / "native" / "vk_apex_flow.comp"
        if not cu_hdr.is_file() or flow_src.stat().st_mtime > cu_hdr.stat().st_mtime:
            avk.apex_shaders(spv_dir)
        with tempfile.TemporaryDirectory() as folder:
            exe = Path(folder) / "vk_flow_catchup_bench.exe"
            subprocess.run(
                [COMPILER, "-std=c++17", "-O2", "-static", "-march=armv8.6-a+fp16+dotprod+i8mm",
                 "-Inative", f"-I{spv_dir}", f"-I{vk_inc}",
                 "tests/vk_flow_catchup_bench.cpp", "-o", exe],
                cwd=Path(__file__).resolve().parents[1], check=True, timeout=120,
            )
            subprocess.run([exe, "--quick"], cwd=folder, check=True, timeout=60)

    def test_vk_base_tier_check(self):
        if os.name != "nt":
            self.skipTest("Adreno Vulkan 1.3 base-tier test")
        from scripts.run_universal_overlay import COMPILER, OUT_DIR
        from scripts import async_vulkan as avk
        vk_inc = avk.discover_vulkan_include()
        if not COMPILER.is_file() or not COMPILER.name.startswith("aarch64") or not vk_inc:
            self.skipTest("requires ARM64 Windows toolchain + Vulkan headers")
        spv_dir = OUT_DIR / "vk_apex_spv"
        cu_hdr = spv_dir / "vkApexFlowCatchup.hpp"
        flow_src = Path(__file__).resolve().parents[1] / "native" / "vk_apex_flow.comp"
        if not cu_hdr.is_file() or flow_src.stat().st_mtime > cu_hdr.stat().st_mtime:
            avk.apex_shaders(spv_dir)
        with tempfile.TemporaryDirectory() as folder:
            vk_obj = Path(folder) / "vulkan_apex.o"
            exe = Path(folder) / "vk_base_tier_check.exe"
            common = [
                COMPILER, "-std=c++17", "-O2", "-DUNICODE", "-D_UNICODE",
                "-march=armv8.6-a+fp16+dotprod+i8mm",
                "-DHEXEN_ASYNC_VK", "-DHEXEN_VK_APEX",
                "-Inative", f"-I{spv_dir}", f"-I{vk_inc}",
            ]
            subprocess.run([*common, "-c", "native/vulkan_apex.cpp", "-o", vk_obj],
                           cwd=Path(__file__).resolve().parents[1], check=True, timeout=120)
            subprocess.run([*common, "-static", "tests/vk_base_tier_check.cpp", vk_obj, "-o", exe,
                            "-ld3d11", "-ld3d12", "-ldxgi", "-ldcomp", "-luser32", "-lgdi32", "-lole32", "-luuid"],
                           cwd=Path(__file__).resolve().parents[1], check=True, timeout=120)
            subprocess.run([exe], cwd=folder, check=True, timeout=60)

    def test_vk_dx12_input_bench(self):
        if os.name != "nt":
            self.skipTest("Adreno Vulkan + DX12 Compute input test")
        from scripts.run_universal_overlay import COMPILER, OUT_DIR
        from scripts import async_vulkan as avk
        vk_inc = avk.discover_vulkan_include()
        if not COMPILER.is_file() or not COMPILER.name.startswith("aarch64") or not vk_inc:
            self.skipTest("requires ARM64 Windows toolchain + Vulkan headers")
        spv_dir = OUT_DIR / "vk_apex_spv"
        cu_hdr = spv_dir / "vkApexFlowCatchup.hpp"
        flow_src = Path(__file__).resolve().parents[1] / "native" / "vk_apex_flow.comp"
        if not cu_hdr.is_file() or flow_src.stat().st_mtime > cu_hdr.stat().st_mtime:
            avk.apex_shaders(spv_dir)
        with tempfile.TemporaryDirectory() as folder:
            vk_obj = Path(folder) / "vulkan_apex.o"
            exe = Path(folder) / "vk_dx12_input_bench.exe"
            common = [
                COMPILER, "-std=c++17", "-O2", "-DUNICODE", "-D_UNICODE",
                "-march=armv8.6-a+fp16+dotprod+i8mm",
                "-DHEXEN_ASYNC_VK", "-DHEXEN_VK_APEX",
                "-Inative", f"-I{spv_dir}", f"-I{vk_inc}",
            ]
            subprocess.run([*common, "-c", "native/vulkan_apex.cpp", "-o", vk_obj],
                           cwd=Path(__file__).resolve().parents[1], check=True, timeout=120)
            subprocess.run([*common, "-static", "tests/vk_dx12_input_bench.cpp", vk_obj, "-o", exe,
                            "-ld3d11", "-ld3d12", "-ldxgi", "-ldcomp", "-luser32", "-lgdi32", "-lole32", "-luuid"],
                           cwd=Path(__file__).resolve().parents[1], check=True, timeout=120)
            subprocess.run([exe], cwd=folder, check=True, timeout=120)

    def test_vk_foveate_area_bench(self):
        if os.name != "nt":
            self.skipTest("Adreno Vulkan foveated area box-filter test requires Windows ARM64")
        from scripts.run_universal_overlay import COMPILER, OUT_DIR
        from scripts import async_vulkan as avk
        from scripts.vulkan_live import discover_vulkan_include
        if not COMPILER.is_file() or not COMPILER.name.startswith("aarch64"):
            self.skipTest("requires ARM64 Windows toolchain")
        vk_inc = discover_vulkan_include()
        if not vk_inc:
            self.skipTest("Vulkan headers not installed")
        spv_dir = OUT_DIR / "vk_apex_spv"
        proxy_src = Path(__file__).resolve().parents[1] / "native" / "vk_apex_proxy.comp"
        proxy_hdr = spv_dir / "vkApexProxyBox.hpp"
        if not proxy_hdr.is_file() or proxy_src.stat().st_mtime > proxy_hdr.stat().st_mtime:
            avk.apex_shaders(spv_dir)
        with tempfile.TemporaryDirectory() as folder:
            vk_obj = Path(folder) / "vulkan_apex.o"
            exe = Path(folder) / "vk_foveate_area_bench.exe"
            common = [
                COMPILER, "-std=c++17", "-O2", "-DUNICODE", "-D_UNICODE",
                "-march=armv8.6-a+fp16+dotprod+i8mm",
                "-DHEXEN_ASYNC_VK", "-DHEXEN_VK_APEX",
                "-Inative", f"-I{spv_dir}", f"-I{vk_inc}",
            ]
            subprocess.run([*common, "-c", "native/vulkan_apex.cpp", "-o", vk_obj],
                           cwd=Path(__file__).resolve().parents[1], check=True, timeout=120)
            subprocess.run([*common, "-static", "tests/vk_foveate_area_bench.cpp", vk_obj, "-o", exe,
                            "-ld3d11", "-ld3d12", "-ldxgi", "-ldcomp", "-luser32", "-lgdi32", "-lole32", "-luuid"],
                           cwd=Path(__file__).resolve().parents[1], check=True, timeout=120)
            subprocess.run([exe], cwd=folder, check=True, timeout=120)

    def test_vk_framewarp_replay(self):
        if os.name != "nt":
            self.skipTest("Adreno Vulkan Framewarp replay test requires Windows ARM64")
        from scripts.run_universal_overlay import COMPILER, OUT_DIR
        from scripts.vulkan_live import discover_vulkan_include
        if not COMPILER.is_file() or not COMPILER.name.startswith("aarch64"):
            self.skipTest("requires ARM64 Windows toolchain")
        vk_inc = discover_vulkan_include()
        if not vk_inc:
            self.skipTest("Vulkan headers not installed")
        spv_dir = OUT_DIR / "vk_apex_spv"
        with tempfile.TemporaryDirectory() as folder:
            vk_obj = Path(folder) / "vulkan_apex.o"
            exe = Path(folder) / "vk_framewarp_replay.exe"
            common = [
                COMPILER, "-std=c++17", "-O2", "-DUNICODE", "-D_UNICODE",
                "-march=armv8.6-a+fp16+dotprod+i8mm",
                "-DHEXEN_ASYNC_VK", "-DHEXEN_VK_APEX",
                "-Inative", f"-I{spv_dir}", f"-I{vk_inc}",
            ]
            subprocess.run([*common, "-c", "native/vulkan_apex.cpp", "-o", vk_obj],
                           cwd=Path(__file__).resolve().parents[1], check=True, timeout=120)
            subprocess.run([*common, "-static", "tests/vk_framewarp_replay.cpp", vk_obj, "-o", exe,
                            "-ld3d11", "-ld3d12", "-ldxgi", "-ldcomp", "-luser32", "-lgdi32", "-lole32", "-luuid"],
                           cwd=Path(__file__).resolve().parents[1], check=True, timeout=120)
            subprocess.run([exe], cwd=folder, check=True, timeout=120)

    def test_vk_clock_unit(self):
        from scripts.run_universal_overlay import COMPILER
        if not COMPILER.is_file():
            self.skipTest("requires native compiler")
        with tempfile.TemporaryDirectory() as folder:
            exe = Path(folder) / "vk_clock.exe"
            subprocess.run(
                [COMPILER, "-std=c++17", "-O2", "-static", "-Inative",
                 "tests/vk_clock.cpp", "-o", exe],
                cwd=Path(__file__).resolve().parents[1], check=True, timeout=120,
            )
            subprocess.run([exe], cwd=folder, check=True, timeout=30)

    def test_vk_draw_timing_check(self):
        if os.name != "nt":
            self.skipTest("Adreno Vulkan draw timing check")
        from scripts.run_universal_overlay import COMPILER, OUT_DIR
        from scripts import async_vulkan as avk
        vk_inc = avk.discover_vulkan_include()
        if not COMPILER.is_file() or not COMPILER.name.startswith("aarch64") or not vk_inc:
            self.skipTest("requires ARM64 Windows toolchain + Vulkan headers")
        spv_dir = OUT_DIR / "vk_apex_spv"
        cu_hdr = spv_dir / "vkApexFlowCatchup.hpp"
        flow_src = Path(__file__).resolve().parents[1] / "native" / "vk_apex_flow.comp"
        if not cu_hdr.is_file() or flow_src.stat().st_mtime > cu_hdr.stat().st_mtime:
            avk.apex_shaders(spv_dir)
        with tempfile.TemporaryDirectory() as folder:
            vk_obj = Path(folder) / "vulkan_apex.o"
            exe = Path(folder) / "vk_draw_timing_check.exe"
            common = [
                COMPILER, "-std=c++17", "-O2", "-DUNICODE", "-D_UNICODE",
                "-march=armv8.6-a+fp16+dotprod+i8mm",
                "-DHEXEN_ASYNC_VK", "-DHEXEN_VK_APEX",
                "-Inative", f"-I{spv_dir}", f"-I{vk_inc}",
            ]
            subprocess.run([*common, "-c", "native/vulkan_apex.cpp", "-o", vk_obj],
                           cwd=Path(__file__).resolve().parents[1], check=True, timeout=120)
            subprocess.run([*common, "-static", "tests/vk_draw_timing_check.cpp", vk_obj, "-o", exe,
                            "-ld3d11", "-ld3d12", "-ldxgi", "-ldcomp", "-luser32", "-lgdi32", "-lole32", "-luuid"],
                           cwd=Path(__file__).resolve().parents[1], check=True, timeout=120)
            subprocess.run([exe], cwd=folder, check=True, timeout=60)

    def test_vk_inline_step_check(self):
        if os.name != "nt":
            self.skipTest("Adreno Vulkan inline GPU flow step check")
        from scripts.run_universal_overlay import COMPILER, OUT_DIR
        from scripts import async_vulkan as avk
        vk_inc = avk.discover_vulkan_include()
        if not COMPILER.is_file() or not COMPILER.name.startswith("aarch64") or not vk_inc:
            self.skipTest("requires ARM64 Windows toolchain + Vulkan headers")
        spv_dir = OUT_DIR / "vk_apex_spv"
        cu_hdr = spv_dir / "vkApexFlowCatchup.hpp"
        flow_src = Path(__file__).resolve().parents[1] / "native" / "vk_apex_flow.comp"
        if not cu_hdr.is_file() or flow_src.stat().st_mtime > cu_hdr.stat().st_mtime:
            avk.apex_shaders(spv_dir)
        with tempfile.TemporaryDirectory() as folder:
            vk_obj = Path(folder) / "vulkan_apex.o"
            exe = Path(folder) / "vk_inline_step_check.exe"
            common = [
                COMPILER, "-std=c++17", "-O2", "-DUNICODE", "-D_UNICODE",
                "-march=armv8.6-a+fp16+dotprod+i8mm",
                "-DHEXEN_ASYNC_VK", "-DHEXEN_VK_APEX",
                "-Inative", f"-I{spv_dir}", f"-I{vk_inc}",
            ]
            subprocess.run([*common, "-c", "native/vulkan_apex.cpp", "-o", vk_obj],
                           cwd=Path(__file__).resolve().parents[1], check=True, timeout=120)
            subprocess.run([*common, "-static", "tests/vk_inline_step_check.cpp", vk_obj, "-o", exe,
                            "-ld3d11", "-ld3d12", "-ldxgi", "-ldcomp", "-luser32", "-lgdi32", "-lole32", "-luuid"],
                           cwd=Path(__file__).resolve().parents[1], check=True, timeout=120)
            subprocess.run([exe], cwd=folder, check=True, timeout=60)

    def test_vk_dx12_wait_cases(self):
        if os.name != "nt":
            self.skipTest("WARP DX12 wait concurrency test requires Windows")
        from scripts.run_universal_overlay import COMPILER
        if not COMPILER.is_file():
            self.skipTest("requires native Windows toolchain")
        with tempfile.TemporaryDirectory() as folder:
            exe = Path(folder) / "vk_dx12_wait_cases.exe"
            subprocess.run(
                [COMPILER, "-std=c++17", "-O2", "-static", "-DUNICODE", "-D_UNICODE",
                 "-Inative", "tests/vk_dx12_wait_cases.cpp", "-o", exe,
                 "-ld3d11", "-ld3d12", "-ldxgi", "-lole32", "-luuid"],
                cwd=Path(__file__).resolve().parents[1], check=True, timeout=120,
            )
            subprocess.run([exe], cwd=folder, check=True, timeout=60)

    def test_vk_dx12_async_late_check(self):
        if os.name != "nt":
            self.skipTest("Adreno Vulkan Step 3 late-DX12 & flicker test")
        from scripts.run_universal_overlay import COMPILER, OUT_DIR
        from scripts import async_vulkan as avk
        vk_inc = avk.discover_vulkan_include()
        if not COMPILER.is_file() or not COMPILER.name.startswith("aarch64") or not vk_inc:
            self.skipTest("requires ARM64 Windows toolchain + Vulkan headers")
        spv_dir = OUT_DIR / "vk_apex_spv"
        cu_hdr = spv_dir / "vkApexFlowCatchup.hpp"
        flow_src = Path(__file__).resolve().parents[1] / "native" / "vk_apex_flow.comp"
        if not cu_hdr.is_file() or flow_src.stat().st_mtime > cu_hdr.stat().st_mtime:
            avk.apex_shaders(spv_dir)
        with tempfile.TemporaryDirectory() as folder:
            vk_obj = Path(folder) / "vulkan_apex.o"
            exe = Path(folder) / "vk_dx12_async_late_check.exe"
            common = [
                COMPILER, "-std=c++17", "-O2", "-DUNICODE", "-D_UNICODE",
                "-march=armv8.6-a+fp16+dotprod+i8mm",
                "-DHEXEN_ASYNC_VK", "-DHEXEN_VK_APEX",
                "-Inative", f"-I{spv_dir}", f"-I{vk_inc}",
            ]
            subprocess.run([*common, "-c", "native/vulkan_apex.cpp", "-o", vk_obj],
                           cwd=Path(__file__).resolve().parents[1], check=True, timeout=120)
            subprocess.run([*common, "-static", "tests/vk_dx12_async_late_check.cpp", vk_obj, "-o", exe,
                            "-ld3d11", "-ld3d12", "-ldxgi", "-ldcomp", "-luser32", "-lgdi32", "-lole32", "-luuid"],
                           cwd=Path(__file__).resolve().parents[1], check=True, timeout=120)
            subprocess.run([exe], cwd=folder, check=True, timeout=120)

    def test_vk_dx12_auto_check(self):
        if os.name != "nt":
            self.skipTest("Adreno Vulkan DX12-input auto hardening test")
        from scripts.run_universal_overlay import COMPILER, OUT_DIR
        from scripts import async_vulkan as avk
        vk_inc = avk.discover_vulkan_include()
        if not COMPILER.is_file() or not COMPILER.name.startswith("aarch64") or not vk_inc:
            self.skipTest("requires ARM64 Windows toolchain + Vulkan headers")
        spv_dir = OUT_DIR / "vk_apex_spv"
        cu_hdr = spv_dir / "vkApexFlowCatchup.hpp"
        flow_src = Path(__file__).resolve().parents[1] / "native" / "vk_apex_flow.comp"
        if not cu_hdr.is_file() or flow_src.stat().st_mtime > cu_hdr.stat().st_mtime:
            avk.apex_shaders(spv_dir)
        with tempfile.TemporaryDirectory() as folder:
            vk_obj = Path(folder) / "vulkan_apex.o"
            exe = Path(folder) / "vk_dx12_auto_check.exe"
            common = [
                COMPILER, "-std=c++17", "-O2", "-DUNICODE", "-D_UNICODE",
                "-march=armv8.6-a+fp16+dotprod+i8mm",
                "-DHEXEN_ASYNC_VK", "-DHEXEN_VK_APEX",
                "-Inative", f"-I{spv_dir}", f"-I{vk_inc}",
            ]
            subprocess.run([*common, "-c", "native/vulkan_apex.cpp", "-o", vk_obj],
                           cwd=Path(__file__).resolve().parents[1], check=True, timeout=120)
            subprocess.run([*common, "-static", "tests/vk_dx12_auto_check.cpp", vk_obj, "-o", exe,
                            "-ld3d11", "-ld3d12", "-ldxgi", "-ldcomp", "-luser32", "-lgdi32", "-lole32", "-luuid"],
                           cwd=Path(__file__).resolve().parents[1], check=True, timeout=120)
            subprocess.run([exe], cwd=folder, check=True, timeout=90)

    def test_vk_present_pacing_check(self):
        if os.name != "nt":
            self.skipTest("Adreno Vulkan present pacing fallback check")
        from scripts.run_universal_overlay import COMPILER, OUT_DIR
        from scripts import async_vulkan as avk
        vk_inc = avk.discover_vulkan_include()
        if not COMPILER.is_file() or not COMPILER.name.startswith("aarch64") or not vk_inc:
            self.skipTest("requires ARM64 Windows toolchain + Vulkan headers")
        spv_dir = OUT_DIR / "vk_apex_spv"
        cu_hdr = spv_dir / "vkApexFlowCatchup.hpp"
        flow_src = Path(__file__).resolve().parents[1] / "native" / "vk_apex_flow.comp"
        if not cu_hdr.is_file() or flow_src.stat().st_mtime > cu_hdr.stat().st_mtime:
            avk.apex_shaders(spv_dir)
        with tempfile.TemporaryDirectory() as folder:
            vk_obj = Path(folder) / "vulkan_apex.o"
            exe = Path(folder) / "vk_present_pacing_check.exe"
            common = [
                COMPILER, "-std=c++17", "-O2", "-DUNICODE", "-D_UNICODE",
                "-march=armv8.6-a+fp16+dotprod+i8mm",
                "-DHEXEN_ASYNC_VK", "-DHEXEN_VK_APEX",
                "-Inative", f"-I{spv_dir}", f"-I{vk_inc}",
            ]
            subprocess.run([*common, "-c", "native/vulkan_apex.cpp", "-o", vk_obj],
                           cwd=Path(__file__).resolve().parents[1], check=True, timeout=120)
            subprocess.run([*common, "-static", "tests/vk_present_pacing_check.cpp", vk_obj, "-o", exe,
                            "-ld3d11", "-ld3d12", "-ldxgi", "-ldcomp", "-luser32", "-lgdi32", "-lole32", "-luuid"],
                           cwd=Path(__file__).resolve().parents[1], check=True, timeout=120)
            subprocess.run([exe], cwd=folder, check=True, timeout=60)

    def test_frame_lifecycle(self):
        if os.name != "nt":
            self.skipTest("ARM64 host compiler check")
        from scripts.run_universal_overlay import COMPILER
        if not COMPILER.is_file():
            self.skipTest("native compiler unavailable")
        with tempfile.TemporaryDirectory() as folder:
            exe = Path(folder) / "frame_lifecycle.exe"
            subprocess.run([COMPILER, "-std=c++17", "-O2", "-static", "-Inative",
                            "tests/frame_lifecycle.cpp", "-o", exe],
                           cwd=Path(__file__).resolve().parents[1], check=True, timeout=120)
            subprocess.run([exe], cwd=folder, check=True, timeout=60)

    def test_soc_governor(self):
        if os.name != "nt":
            self.skipTest("ARM64 host compiler check")
        from scripts.run_universal_overlay import COMPILER
        if not COMPILER.is_file():
            self.skipTest("native compiler unavailable")
        with tempfile.TemporaryDirectory() as folder:
            exe = Path(folder) / "soc_governor.exe"
            subprocess.run([COMPILER, "-std=c++17", "-O2", "-static", "-Inative",
                            "tests/soc_governor.cpp", "-o", exe],
                           cwd=Path(__file__).resolve().parents[1], check=True, timeout=120)
            subprocess.run([exe], cwd=folder, check=True, timeout=60)

    def test_vk_contention_policy(self):
        if os.name != "nt":
            self.skipTest("ARM64 host compiler check")
        from scripts.run_universal_overlay import COMPILER
        if not COMPILER.is_file():
            self.skipTest("native compiler unavailable")
        with tempfile.TemporaryDirectory() as folder:
            exe = Path(folder) / "vk_contention_policy.exe"
            subprocess.run([COMPILER, "-std=c++17", "-O2", "-static", "-Inative",
                            "tests/vk_contention_policy.cpp", "-o", exe],
                           cwd=Path(__file__).resolve().parents[1], check=True, timeout=120)
            subprocess.run([exe], cwd=folder, check=True, timeout=60)

    def test_dx12_foveate_area_bench(self):
        if os.name != "nt":
            self.skipTest("Adreno DX12 foveate-area check requires Windows ARM64")
        from scripts.run_universal_overlay import COMPILER
        if not COMPILER.is_file() or not COMPILER.name.startswith("aarch64"):
            self.skipTest("requires ARM64 Windows toolchain")
        with tempfile.TemporaryDirectory() as folder:
            exe = Path(folder) / "dx12_foveate_area_bench.exe"
            subprocess.run([COMPILER, "-std=c++17", "-O2", "-static", "-DUNICODE", "-D_UNICODE",
                            "-march=armv8.6-a+fp16+dotprod+i8mm", "-Inative",
                            "tests/dx12_foveate_area_bench.cpp", "-o", exe,
                            "-ld3d11", "-ld3d12", "-ldxgi", "-ld3dcompiler", "-luser32", "-lgdi32", "-lole32", "-luuid"],
                           cwd=Path(__file__).resolve().parents[1], check=True, timeout=120)
            subprocess.run([exe], cwd=folder, check=True, timeout=180)

    def test_dx12_draw_timers_check(self):
        if os.name != "nt":
            self.skipTest("Adreno DX12 draw timers check requires Windows ARM64")
        from scripts.run_universal_overlay import COMPILER
        if not COMPILER.is_file() or not COMPILER.name.startswith("aarch64"):
            self.skipTest("requires ARM64 Windows toolchain")
        with tempfile.TemporaryDirectory() as folder:
            exe = Path(folder) / "dx12_draw_timers_check.exe"
            subprocess.run([COMPILER, "-std=c++17", "-O2", "-static", "-DUNICODE", "-D_UNICODE",
                            "-march=armv8.6-a+fp16+dotprod+i8mm", "-Inative",
                            "tests/dx12_draw_timers_check.cpp", "-o", exe,
                            "-ld3d11", "-ld3d12", "-ldxgi", "-ld3dcompiler", "-luser32", "-lgdi32", "-lole32", "-luuid"],
                           cwd=Path(__file__).resolve().parents[1], check=True, timeout=120)
            subprocess.run([exe], cwd=folder, check=True, timeout=60)

    def test_vk_queue_contention_probe(self):
        if os.name != "nt":
            self.skipTest("Adreno Vulkan queue contention probe requires Windows ARM64")
        from scripts.run_universal_overlay import COMPILER, OUT_DIR
        from scripts.vulkan_live import discover_vulkan_include
        if not COMPILER.is_file() or not COMPILER.name.startswith("aarch64"):
            self.skipTest("requires ARM64 Windows toolchain")
        vk_inc = discover_vulkan_include()
        spv_dir = OUT_DIR / "vk_apex_spv"
        if not vk_inc or not (spv_dir / "vkFlowPyr.hpp").is_file():
            self.skipTest("Vulkan headers or compiled SPIR-V missing")
        with tempfile.TemporaryDirectory() as folder:
            exe = Path(folder) / "vk_queue_probe.exe"
            subprocess.run([COMPILER, "-std=c++17", "-O2", "-static", "-DUNICODE", "-D_UNICODE",
                            "-Inative", f"-I{spv_dir}", f"-I{vk_inc}",
                            "tests/vk_queue_contention_probe.cpp", "-o", exe,
                            "-ld3d12", "-ldxgi", "-ld3dcompiler", "-luser32", "-lole32", "-luuid"],
                           cwd=Path(__file__).resolve().parents[1], check=True, timeout=120)
            subprocess.run([exe], cwd=folder, check=True, timeout=120)

    def test_motion_chain_accuracy_smoke(self):
        if os.name != "nt":
            self.skipTest("ARM64 NEON motion test")
        from scripts.run_universal_overlay import COMPILER
        if not COMPILER.is_file() or not COMPILER.name.startswith("aarch64"):
            self.skipTest("requires ARM64 Windows toolchain")
        with tempfile.TemporaryDirectory() as folder:
            exe = Path(folder) / "motion_chain_accuracy.exe"
            subprocess.run(
                [COMPILER, "-std=c++17", "-O2", "-static", "-march=armv8.6-a+fp16+dotprod+i8mm",
                 "-Inative", "-Inative/third_party", "tests/motion_chain_accuracy.cpp", "-o", exe],
                cwd=Path(__file__).resolve().parents[1], check=True, timeout=120,
            )
            subprocess.run([exe, "--quick", "--threads", "4"], cwd=folder, check=True, timeout=60)
            subprocess.run([exe, "--quick", "--chain", "--threads", "4"], cwd=folder, check=True, timeout=60)
            subprocess.run([exe, "--eval-match", "--quick", "--threads", "4"], cwd=folder, check=True, timeout=60)

    def test_motion_match_eval_unit(self):
        if os.name != "nt":
            self.skipTest("ARM64 NEON motion eval test")
        from scripts.run_universal_overlay import COMPILER
        if not COMPILER.is_file() or not COMPILER.name.startswith("aarch64"):
            self.skipTest("requires ARM64 Windows toolchain")
        with tempfile.TemporaryDirectory() as folder:
            exe = Path(folder) / "motion_match_eval_test.exe"
            subprocess.run(
                [COMPILER, "-std=c++17", "-O2", "-static", "-march=armv8.6-a+fp16+dotprod+i8mm",
                 "-Inative", "tests/motion_match_eval_test.cpp", "-o", exe],
                cwd=Path(__file__).resolve().parents[1], check=True, timeout=60,
            )
            subprocess.run([exe], cwd=folder, check=True, timeout=30)

    def test_motion_replay_selftest(self):
        if os.name != "nt":
            self.skipTest("ARM64 motion replay test")
        from scripts.run_universal_overlay import COMPILER
        if not COMPILER.is_file() or not COMPILER.name.startswith("aarch64"):
            self.skipTest("requires ARM64 Windows toolchain")
        with tempfile.TemporaryDirectory() as folder:
            exe = Path(folder) / "motion_replay.exe"
            subprocess.run(
                [COMPILER, "-std=c++17", "-O3", "-ffp-contract=off", "-static",
                 "-march=armv8.6-a+fp16+dotprod+i8mm",
                 "-Inative", "tests/motion_replay.cpp", "-o", exe],
                cwd=Path(__file__).resolve().parents[1], check=True, timeout=60,
            )
            subprocess.run([exe, "--self-test"], cwd=folder, check=True, timeout=60)

    def test_dx12_vs_vulkan_plan_disables_framewarp(self):
        from scripts.bench_dx12_vs_vulkan import build_live_game_commands
        plan = build_live_game_commands("Clair Obscur", "1x_640", 30, 2, Path("models/b"), Path("results/out"))
        dx_arms = [p for p in plan if p["arm"].startswith("dx12_")]
        vk_arms = [p for p in plan if p["arm"].startswith("vulkan_")]
        self.assertEqual(len(dx_arms), 2)
        self.assertEqual(len(vk_arms), 2)
        for p in dx_arms:
            self.assertIn("--no-framewarp", p["cmd"])
        for p in vk_arms:
            self.assertNotIn("--no-framewarp", p["cmd"])

    def test_dx12_inline_step_check(self):
        if os.name != "nt":
            self.skipTest("Adreno DX12 inline HLSL short-step parity test")
        from scripts.run_universal_overlay import COMPILER
        if not COMPILER.is_file() or not COMPILER.name.startswith("aarch64"):
            self.skipTest("requires ARM64 Windows toolchain")
        with tempfile.TemporaryDirectory() as folder:
            exe = Path(folder) / "dx12_inline_step_check.exe"
            subprocess.run([
                COMPILER, "-std=c++17", "-O2", "-static",
                "-march=armv8.6-a+fp16+dotprod+i8mm",
                "-Inative", "tests/dx12_inline_step_check.cpp", "-o", exe,
                "-ld3d11", "-ld3d12", "-ldxgi", "-ld3dcompiler", "-lole32", "-luuid",
            ], cwd=Path(__file__).resolve().parents[1], check=True, timeout=120)
            subprocess.run([exe], cwd=folder, check=True, timeout=60)

    def test_run_universal_overlay_vulkan_and_r30_flags(self):
        import sys
        from unittest import mock
        from scripts import run_universal_overlay as ruo
        captured: list[list[str]] = []

        def fake_run_overlay(cmd, cfg_dir, sdk_htp, *args, **kwargs):
            captured.append(list(cmd))
            return 0

        with tempfile.TemporaryDirectory() as tmp:
            cfg = Path(tmp) / "bundle"
            (cfg / "context").mkdir(parents=True)
            (cfg / "context" / "context.bin").write_bytes(b"stub")
            argv = [
                "run_universal_overlay.py",
                "--config", str(cfg),
                "--monitor", "0",
                "--presentation", "vulkan",
                "--no-sync-selfcheck",
                "--flow-steps", "gpu",
                "--flow-catchup",
                "--vk-base-tier",
                "--gpu-antiflicker",
                "--no-legacy-bright",
                "--skip-dep-check",
            ]
            with mock.patch.object(sys, "argv", argv), \
                 mock.patch.object(ruo, "build_overlay", return_value=Path("universal_hexagon_overlay.exe")), \
                 mock.patch.object(ruo, "_run_overlay", side_effect=fake_run_overlay):
                rc = ruo.main()
        self.assertEqual(rc, 0)
        self.assertEqual(len(captured), 1)
        cmd = captured[0]
        self.assertIn("--presentation", cmd)
        self.assertEqual(cmd[cmd.index("--presentation") + 1], "vulkan")
        for flag in ("--no-sync-selfcheck", "--flow-catchup", "--vk-base-tier",
                     "--gpu-antiflicker", "--no-legacy-bright"):
            self.assertIn(flag, cmd)
        self.assertEqual(cmd[cmd.index("--flow-steps") + 1], "gpu")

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
