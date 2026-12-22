"""Deterministic synthetic & C++ unit tests for PGO QNN distillation and whole-SoC energy tuning."""
from __future__ import annotations

from dataclasses import asdict
import json
import math
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

import numpy as np

from scripts import benchmark_sustained_session as bench
from scripts import distill as d
from scripts import distill_pgo as pgo
from scripts import dragonfly_v81 as df
from scripts import tune_pipeline as pipeline

try:
    from test_tune_npu_strips import fixture as strip_fixture
    from test_distill import projection_fixture
except ImportError:
    from tests.test_tune_npu_strips import fixture as strip_fixture
    from tests.test_distill import projection_fixture

ROOT = Path(__file__).resolve().parents[1]


class TestProfileGuidedOptimization(unittest.TestCase):
    def test_transform_registry_dedup_guardrails_and_manifest(self):
        p1 = pgo.canonical_plan({"transforms": ["kt_crd", "wave_strips", "kt_crd"], "changed_premise": ""})
        p2 = pgo.canonical_plan({"transforms": ["wave_strips", "kt_crd"]})
        self.assertEqual(p1, {"transforms": ["wave_strips", "kt_crd"]})
        self.assertEqual(p1, p2)

        with self.assertRaisesRegex(ValueError, "historically_rejected"):
            pgo.validate_plan_preconditions({"transforms": ["kt_notrans5d"]}, target="b512")
        with self.assertRaisesRegex(ValueError, "historically_rejected"):
            pgo.validate_plan_preconditions({"windows": {"b00": "field", "b30": "field"}}, target="b512")
        pgo.validate_plan_preconditions(
            {"transforms": ["kt_notrans5d"]}, target="b512", changed_premise="new V81 gather kernel"
        )
        with self.assertRaisesRegex(ValueError, "prohibited"):
            pgo.validate_plan_preconditions({}, target="a640", opt_level=3, changed_premise="override")
        with self.assertRaisesRegex(ValueError, "forbidden"):
            pgo.validate_plan_preconditions(
                {"transforms": ["a640_monolith_o3"]}, target="a640", opt_level=2, changed_premise="override"
            )

        man = pgo.plan_to_manifest(p1, "b512", reason="qk tax", bottleneck="qk_layout_tax")
        unpacked, meta = pgo.manifest_to_plan(man, target="b512")
        self.assertEqual(unpacked, p1)
        self.assertEqual(meta["bottleneck"], "qk_layout_tax")

        tampered = dict(man, plan={"transforms": ["ffn_col"]})
        with self.assertRaisesRegex(ValueError, "digest mismatch"):
            pgo.manifest_to_plan(tampered, target="b512")
        with self.assertRaisesRegex(ValueError, "does not match"):
            pgo.manifest_to_plan(man, target="b640")

    def test_precompile_features_profile_join_and_trace_validation(self):
        n, t = projection_fixture()
        feats = pgo.extract_precompile_features(n, t, target_spec=df.V81_TARGET, opt_level=3)
        for key in pgo.PRECOMPILE_FEATURE_KEYS:
            self.assertIn(key, feats["scalars"])
        self.assertTrue(feats["uncertainty"]["compiled_spill_unobserved"])

        joined_unknown = pgo.join_profile_evidence(compile_info={"spill_bytes": 4096})
        self.assertIsNone(joined_unknown["metrics"]["profile_work_cycles"])
        self.assertIsNone(joined_unknown["metrics"]["profile_qk_layout_tax_pct"])
        self.assertTrue(joined_unknown["caveats"]["overlapping_counters_non_additive"])

        bad_tl = {"overall": {"timeline_cycles": 1000}, "resource_union_cycles": {"HVX_only": -5}}
        with self.assertRaisesRegex(ValueError, "Negative"):
            pgo.validate_trace_payload(bad_tl)
        bad_sum = {"overall": {"timeline_cycles": 1000}, "resource_union_cycles": {"HVX_only": 100}}
        with self.assertRaisesRegex(ValueError, "Inconsistent"):
            pgo.validate_trace_payload(bad_sum)
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            tl = {
                "key": "trace_abc",
                "overall": {"timeline_cycles": 1000},
                "resource_union_cycles": {"HVX_only": 700, "HMX_only": 200, "idle": 100},
                "dragonfly": {
                    "stall_breakdown": {"HVX_only_pct": 70.0, "HMX_only_pct": 20.0, "idle_pct": 10.0},
                    "crouton_roles": {"k_pack": {"force_crouton": {"path": 50}}, "qk_matmul": {"force_flat": {"path": 30}}},
                },
                "norms": {"b00_qn0": {"path": 120, "mean_active": 5.5}},
                "source_types": [{"op": "L2Norm", "percent_dominant_path_cycles_htp_0": 12.0}],
            }
            rep = {"key": "trace_abc", "usable": False, "total_cycles": 900}
            (folder / "timeline.json").write_text(json.dumps(tl), encoding="utf-8")
            (folder / "report.json").write_text(json.dumps(rep), encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "unusable"):
                pgo.join_profile_evidence(trace_folder=folder)
            rep["usable"] = True
            (folder / "report.json").write_text(json.dumps(rep), encoding="utf-8")
            ev = pgo.join_profile_evidence(trace_folder=folder)
            self.assertAlmostEqual(ev["metrics"]["profile_qk_layout_tax_pct"], 8.0)
            self.assertAlmostEqual(ev["metrics"]["profile_l2norm_mean_workers"], 5.5)

    def test_observation_store_legacy_import_and_arch_isolation(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            old_distill = root / "old_distill" / "b512" / "runs" / "abc123"
            old_distill.mkdir(parents=True)
            rec = {
                "key": "abc123",
                "status": "screened",
                "exact": True,
                "median_ms": 13.5,
                "p95_ms": 13.9,
                "spill_bytes": 0,
                "soc_mj": None,
                "npu_mj": None,
                "spec": {"backend": "qnn", "target": "b512", "source": "src1", "cohort": [], "variant": {"b00": 4}},
            }
            (old_distill / "record.json").write_text(json.dumps(rec), encoding="utf-8")

            store = pgo.ObservationStore(root / "pgo")
            imp = store.import_legacy(distill_root=root / "old_distill")
            self.assertEqual(imp["distill_records"], 1)
            imp2 = store.import_legacy(distill_root=root / "old_distill")
            self.assertEqual(len(store.records()), 1)
            r0 = store.records()[0]
            self.assertEqual(r0["provenance"], "legacy_import")
            self.assertIsNone(r0["soc_mj"])
            self.assertIn("soc_mj", r0["incomplete_fields"])

            store.append({"observation_id": "v73_rec", "target": "b384", "target_arch": "v73", "plan": {"b00": 2}})
            self.assertEqual(len(store.records(target_arch="v81")), 1)
            self.assertEqual(len(store.records(target_arch="v73")), 1)

        v81_dev = {"drivers": [{"QnnHtpV81StubDrv.dll": "aaa"}]}
        v73_dev = {"drivers": [{"QnnHtpV73StubDrv.dll": "bbb"}]}
        self.assertEqual(d.resolve_target_arch("auto", v81_dev)[0], "v81")
        self.assertEqual(d.resolve_target_arch("auto", v73_dev)[0], "v73")
        with self.assertRaisesRegex(ValueError, "does not match"):
            d.resolve_target_arch("v81", v73_dev, allow_mismatch=False)
        self.assertEqual(d.resolve_target_arch("v81", v73_dev, allow_mismatch=True)[0], "v81")

    def test_paired_ranker_leak_guard_failure_isolation_and_cv(self):
        ranker = pgo.PairedRanker()
        with self.assertRaisesRegex(ValueError, "Postcompile leakage"):
            ranker._vectorize({"nodes": 100.0, "compiled_spill_bytes": 1024.0}, list(pgo.PRECOMPILE_FEATURE_KEYS), stage=1)

        # Synthetic multi-cohort data with missing energy on half & failed build
        records = []
        rng = np.random.default_rng(7)
        for c_idx in range(3):
            cid = f"cohort_{c_idx}"
            base_pre = {k: 10.0 for k in pgo.PRECOMPILE_FEATURE_KEYS}
            records.append({
                "target": "b512", "target_arch": "v81", "cohort_id": cid, "plan": {},
                "status": "control", "exact": True, "median_ms": 14.0, "spill_bytes": 1000, "soc_mj": 70.0,
                "precompile": {"scalars": dict(base_pre)},
            })
            for j in range(5):
                f = dict(base_pre)
                # Negative predicted_ms & lower traffic correlate strictly with faster latency, while heuristic lags
                f["traffic_mib"] = 10.0 + j * 2.0 + float(rng.normal(0, 0.05))
                f["dragonfly_composite_score"] = 50.0 - j * 3.0  # intentionally anti-correlated heuristic!
                if c_idx == 2 and j == 4:
                    # Failed compile must NOT become fast latency nor train w_lat
                    records.append({
                        "target": "b512", "target_arch": "v81", "cohort_id": cid,
                        "plan": {"b00": j + 1}, "status": "failed", "exact": False,
                        "median_ms": None, "soc_mj": None, "precompile": {"scalars": f},
                    })
                else:
                    med = 12.0 + 0.5 * f["traffic_mib"]
                    records.append({
                        "target": "b512", "target_arch": "v81", "cohort_id": cid,
                        "plan": {"b00": j + 1}, "status": "screened", "exact": True,
                        "median_ms": med, "spill_bytes": 1000,
                        "soc_mj": (med * 5.0) if (j % 2 == 0) else None,
                        "precompile": {"scalars": f},
                    })
        rep = ranker.fit_and_validate(records, target_arch="v81", target="b512")
        self.assertTrue(rep["accepted"], msg=str(rep))
        self.assertEqual(rep["timed_samples"], 14)
        self.assertIn("cv_best_gain_model", rep)
        self.assertGreater(rep["cv_spearman_model"], 0.85)
        self.assertGreater(rep["cv_best_gain_model"], rep["cv_best_gain_heuristic"])
        # The duplicate stock arm is intentionally last and absurdly slow.
        aa = [dict(r, is_aa_control=True, median_ms=999, soc_mj=999)
              for r in records if not r["plan"]]
        self.assertTrue(aa)
        self.assertEqual(rep, ranker.fit_and_validate(records+aa, target_arch="v81", target="b512"))
        self.assertGreater(rep["energy_samples"], 6)
        pred = ranker.predict({k: 10.0 for k in pgo.PRECOMPILE_FEATURE_KEYS}, stage=1)
        self.assertIsNotNone(pred["log_energy_ratio"])
        self.assertTrue(math.isfinite(pred["log_latency_ratio"]))

        # Sparse / unfamiliar target falls back cleanly
        unfamiliar = ranker.fit_and_validate(records, target_arch="v81", target="a640")
        self.assertFalse(unfamiliar["accepted"])
        self.assertEqual(unfamiliar["fallback_reason"], "unfamiliar_target")

        # Contradictory noisy data fails CV -> fallback
        noisy = []
        for c_idx in range(2):
            cid = f"n_{c_idx}"
            base = {k: 1.0 for k in pgo.PRECOMPILE_FEATURE_KEYS}
            noisy.append({
                "target": "b512", "target_arch": "v81", "cohort_id": cid, "plan": {},
                "status": "control", "exact": True, "median_ms": 14.0, "spill_bytes": 0,
                "precompile": {"scalars": dict(base)},
            })
            for j in range(4):
                sc = dict(base, dragonfly_composite_score=float(j), traffic_mib=float(j))
                # Reverse slope between cohorts -> CV Spearman negative!
                med = 13.0 + (j if c_idx == 0 else (3 - j))
                noisy.append({
                    "target": "b512", "target_arch": "v81", "cohort_id": cid,
                    "plan": {"b00": j + 1}, "status": "screened", "exact": True,
                    "median_ms": med, "spill_bytes": 0, "precompile": {"scalars": sc},
                })
        weak = ranker.fit_and_validate(noisy, target_arch="v81", target="b512")
        self.assertFalse(weak["accepted"])
        self.assertEqual(weak["fallback_reason"], "weak_cv_vs_heuristic")

    def test_history_defers_only_measured_matching_plans(self):
        for name, measured in (("kt_crd", ("b384", "b512", "b640", "a512")),
                               ("s2d_qv_d2s", ("b384", "b512"))):
            key = pgo.sha256_obj({"transforms": [name]})
            for target in ("b384", "b512", "b640", "a512", "a448"):
                self.assertEqual(key in pgo.prior_rejections(target, "v81", []), target in measured)
                self.assertNotIn(key, pgo.prior_rejections(target, "v73", []))
        plan = {"transforms": ["split_heads"]}
        row = dict(target="b384", target_arch="v81", provenance="pgo_run", plan=plan,
                   exact=True, status="rejected", paired=dict(pairs=4, median_pct=-5))
        key = pgo.sha256_obj(plan)
        prior = pgo.prior_rejections
        self.assertIn(key, prior("b384", "v81", [row]))
        self.assertNotIn(key, prior("b512", "v81", [row]))
        self.assertNotIn(key, prior("b384", "v73", [row]))
        self.assertNotIn(key, prior("b384", "v81", [row, dict(row, status="screened")]))
        self.assertNotIn(key, prior("b384", "v81", [dict(row, paired=dict(pairs=1, median_pct=-5))]))
        self.assertIn(pgo.sha256_obj({"transforms": ["ffn_col"]}), prior("b512", "v81", []))
        self.assertNotIn(pgo.sha256_obj({"transforms": ["ffn_col", "conv_hoist"]}), prior("b512", "v81", []))

    def test_propose_candidates_skip_failed_and_distill_key_invalidation(self):
        n, t = projection_fixture()
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "g_512"
            src.mkdir()
            (src / "graph.json").write_text(json.dumps(n), encoding="utf-8")
            (src / "tensors.txt").write_text("".join(" ".join(row) + "\n" for row in t), encoding="utf-8")
            (src / "axis_scales.json").write_text("{}", encoding="utf-8")
            info = {"name": "g_512", "field": [24, 40], "strips": {"b00": [3, 2], "b30": [3, 2]}}

            store = pgo.ObservationStore(Path(tmp) / "obs")
            plan_fail = pgo.canonical_plan({"windows": {"b00": "field"}})
            store.append({
                "observation_id": "fail_win",
                "target": "b512",
                "target_arch": "v81",
                "plan_id": pgo.sha256_obj({"target": "b512", "plan": plan_fail}),
                "plan": plan_fail,
                "status": "failed",
            })
            prop_skip = pgo.propose_candidates("b512", src, info, store=store, budget=8, retry_failed=False)
            self.assertNotIn(plan_fail, [c["plan"] for c in prop_skip["candidates"]])
            prop_retry = pgo.propose_candidates("b512", src, info, store=store, budget=8, retry_failed=True)
            self.assertIn(plan_fail, [c["plan"] for c in prop_retry["candidates"]])

            # compiler_key changes when monitored scripts change
            f1 = Path(tmp) / "fake_exe"
            f1.write_bytes(b"exe")
            k1 = d.compiler_key("src_a", f1)
            k2 = d.compiler_key("src_b", f1)
            self.assertNotEqual(k1, k2)

    def test_distill_resume_and_retry_failed_smoke(self):
        with tempfile.TemporaryDirectory() as tmp:
            out_dir = Path(tmp) / "runs_out"
            common = dict(backend="qnn", target="b512", runs=10, rounds=2, cohort=[{"b00": 4}])
            store = d.Store(out_dir / "b512" / "runs", common)
            row = store.record({"b00": 4})
            store.fail(row, RuntimeError("transient compile error"))
            self.assertEqual(store.record({"b00": 4})["status"], "failed")
            # Simulate retry_failed reset
            reloaded = store.record({"b00": 4})
            reset_row = dict(spec=reloaded["spec"], key=reloaded["key"], status="pending", rounds=[])
            store.save(reset_row)
            self.assertEqual(store.record({"b00": 4})["status"], "pending")

            # build_trial with retry_failed=True wipes stale files inside ctx/ before recompiling
            bcache = d.Store(out_dir / "b512" / "build", dict(backend="qnn", source="s1", target="b512"))
            brow = bcache.record({})
            bcache.fail(brow, ValueError("dlbc=0 fallback"))
            stale_ctx = bcache.root / brow["key"] / "ctx"
            stale_ctx.mkdir(parents=True, exist_ok=True)
            stale_file = stale_ctx / "stale_compile.json"
            stale_file.write_text("{}", encoding="utf-8")
            with self.assertRaisesRegex(RuntimeError, "dlbc=0"):
                d.build_trial(out_dir, "b512", Path(tmp), "s1", {}, Path("exe"), {})
            self.assertTrue(stale_file.exists())
            with patch("scripts.tune_npu_strips.compile_trial", return_value={"nodes": 10}) as ct:
                ctx_path, info = d.build_trial(
                    out_dir, "b512", Path(tmp), "s1", {}, Path("exe"), {}, retry_failed=True
                )
            self.assertTrue(ct.called)
            self.assertFalse(stale_file.exists())
            self.assertEqual(ctx_path, stale_ctx)
            self.assertEqual(info["nodes"], 10)

    def test_power_accounting_counter_resets_extended_rails_and_incremental_bypass(self):
        samples = [
            {
                "ts": i * 1000,
                "power_mw": {
                    "SOC": 4000, "NPU": 200, "GPU": 350, "MEMORY": 600,
                    "INFRA": 900, "CPU_CLUSTER_0": 250, "CPU_CLUSTER_1": 400, "CPU_CLUSTER_2": 500,
                },
                "energy_counters": {"SOC_J": (i * 4.0) if i <= 5 else ((i - 6) * 4.0)},
            }
            for i in range(1, 12)
        ]
        wp = bench.window_power(samples, [1000, 11000])
        for rail in (*("SOC", "NPU"), *bench.EXTENDED_POWER_RAILS):
            self.assertIn(rail, wp)
            self.assertEqual(wp[rail]["units"]["energy_j"], "J")

        # Cumulative counter reset handling: i=1..5 adds 16 J (dt=4s -> 4W), reset between 5 & 6 -> i=6..11 starts at 0 -> +20 J (5*4s), total 36 J!
        ctr = bench.integrate_energy_counter_j(samples, "SOC_J", (1000, 11000))
        self.assertEqual(ctr["resets"], 1)
        self.assertAlmostEqual(ctr["energy_j"], 36.0, places=3)

        # Wraparound counter check (wrap at 10.0 J: 8 -> 2 = 4 J delta)
        wrap_pts = [
            {"ts": 1000, "energy_counters": {"SOC_J": 4.0}},
            {"ts": 2000, "energy_counters": {"SOC_J": 8.0}},
            {"ts": 3000, "energy_counters": {"SOC_J": 2.0}},
        ]
        wctr = bench.integrate_energy_counter_j(wrap_pts, "SOC_J", wrap_max=10.0)
        self.assertEqual(wctr["resets"], 1)
        self.assertAlmostEqual(wctr["energy_j"], 8.0, places=4)

        sess = {
            "wall_window_epoch_ms": [1000, 11000],
            "elapsed_s": 10.0,
            "resolution": [2880, 1800],
            "config": {"preset": "2x_320_384"},
            "overall": {
                "fresh_corrections": 200,
                "distinct_enhanced_presents": 350,
                "overlay_presents_ok": 600,
                "suppressed_edits": 5,
                "game_fps_avg": 60.0,
            },
            "counters": {"npu_calls": 400, "reused_graph_calls": 120, "returned_corrections": 210},
            "renderer": {"status": "measured", "pid": 42, "fps": 60.0, "dropped": 2, "between_presents_ms": {"p95": 16.9}},
            "live_stages_ms": {"admission": {"timeouts": 1}},
        }
        ce = bench.correction_energy(sess, samples)
        self.assertTrue(ce["overlapping_rails_non_additive"])
        self.assertEqual(ce["display_attribution"], "fresh_output_proxy")
        self.assertIn("displayed_fresh_per_j_proxy", ce["rails"]["SOC"])
        wa = ce["work_accounting"]
        self.assertTrue(wa["two_pass_single_correction"])
        self.assertEqual(wa["cached_reuse"], 120)
        self.assertEqual(wa["repeated_presents"], 250)
        self.assertEqual(wa["discarded_outputs"], 10)
        self.assertEqual(wa["drops"], 2)
        self.assertEqual(wa["timeouts"], 1)

        # Matched display ID attribution
        sess_matched = {**sess, "overall": {**sess["overall"], "displayed_fresh_corrections": 195}}
        ce_m = bench.correction_energy(sess_matched, samples)
        self.assertEqual(ce_m["display_attribution"], "matched_display_id")
        self.assertIn("gross_mj_per_displayed_fresh", ce_m["rails"]["SOC"])
        self.assertNotIn("displayed_fresh_per_j_proxy", ce_m["rails"]["SOC"])

        # Incremental SoC energy: negative retained + divergent FPS flagged unreliable
        higher_bypass_samples = [{**s, "power_mw": {"SOC": 4500}} for s in samples]
        bypass_sess = {
            "wall_window_epoch_ms": [1000, 11000],
            "elapsed_s": 10.0,
            "resolution": [2880, 1800],
            "counters": {"npu_calls": 0},
            "overall": {"game_fps_avg": 60.0},
            "renderer": {"status": "measured", "pid": 42, "fps": 60.0},
        }
        sess["correction_energy"] = ce
        bypass_sess["correction_energy"] = {"window_power": bench.window_power(higher_bypass_samples, [1000, 11000])}
        neg_inc = bench.incremental_soc_energy(sess, samples, bypass_sess, higher_bypass_samples, rail="SOC")
        self.assertTrue(neg_inc["negative_estimate"])
        self.assertLess(neg_inc["incremental_mj_per_fresh"], 0.0)
        self.assertTrue(neg_inc["reliable"])

        drifted_bypass = {**bypass_sess, "renderer": {"status": "measured", "pid": 42, "fps": 45.0}}
        bad_inc = bench.incremental_soc_energy(sess, samples, drifted_bypass, higher_bypass_samples, rail="SOC")
        self.assertFalse(bad_inc["reliable"])
        self.assertTrue(any("workload_fps_drift" in r for r in bad_inc["unreliable_reasons"]))

    def test_three_objectives_pareto_noise_tie_and_rollback(self):
        # Never silently substitute NPU when --rail SOC is requested
        npu_only = dict(
            arm=asdict(pipeline.Arm("1x_384", "async")),
            key="200", ac=1, work="384", fps=60.0, fresh=40.0, age=35.0,
            reject=0.0, qnn=9.0, center=1.0, rim=1.0, temporal=1.0, cpu=4.0,
            rails={"NPU": {"source": "PDH", "gross_mj_per_fresh": 80.0}},
        )
        self.assertEqual(pipeline.comparable_rail([npu_only], "auto"), "NPU")
        self.assertIsNone(pipeline.comparable_rail([npu_only], "SOC"))

        # Three objectives on 3 distinct Pareto-comparable candidates + 1 dominated
        def make_run(preset, pair, age, qnn, err, soc_mj, dfpj, attr="matched_display_id"):
            return dict(
                arm=asdict(pipeline.Arm(preset, "async", pair)),
                key="200", ac=1, work=preset, fps=60.0, fresh=40.0, age=age,
                reject=0.0, qnn=qnn, qnn_p95=qnn + 1.0, center=err, rim=err, temporal=err, cpu=4.0,
                display_attribution=attr,
                rails={"SOC": {
                    "source": "PDH",
                    "gross_mj_per_fresh": soc_mj,
                    "gross_fresh_per_j": 1000.0 / soc_mj,
                    "displayed_fresh_per_j": dfpj,
                    "display_attribution": attr,
                }},
            )

        fast_hot = make_run("2x_320_384", "off", age=22.0, qnn=8.0, err=1.00, soc_mj=160.0, dfpj=5.0)
        bal_arm = make_run("2x_320_384", "balanced", age=32.0, qnn=11.0, err=1.00, soc_mj=110.0, dfpj=8.5)
        eff_arm = make_run("2x_320_384", "first", age=38.0, qnn=12.0, err=1.10, soc_mj=100.0, dfpj=11.0)
        dominated = make_run("2x_320_384", "dense", age=45.0, qnn=14.0, err=1.20, soc_mj=130.0, dfpj=7.0)
        runs = [fast_hot, dict(fast_hot), bal_arm, dict(bal_arm), eff_arm, dict(eff_arm), dominated, dict(dominated)]

        p_args = pipeline.parser().parse_args(["--objective", "performance", "--rail", "SOC", "--min-fps", "57", "--hz", "60", "--min-fresh", "30"])
        r_perf = pipeline.summarize(runs, p_args)
        self.assertEqual(r_perf[0]["arm"]["pair"], "off")  # fastest age & qnn

        b_args = pipeline.parser().parse_args(["--objective", "balanced", "--rail", "SOC", "--min-fps", "57", "--hz", "60", "--min-fresh", "30"])
        r_bal = pipeline.summarize(runs, b_args)
        self.assertEqual(r_bal[0]["arm"]["pair"], "balanced")  # best error+energy balance
        dom_row = next(r for r in r_bal if r["arm"]["pair"] == "dense")
        self.assertFalse(dom_row["pareto_optimal"])
        self.assertTrue(len(dom_row["dominated_by"]) >= 1)

        e_args = pipeline.parser().parse_args(["--objective", "efficiency", "--rail", "SOC", "--min-fps", "57", "--hz", "60", "--min-fresh", "30"])
        r_eff = pipeline.summarize(runs, e_args)
        self.assertEqual(r_eff[0]["arm"]["pair"], "first")  # highest displayed fresh/J

        # Noise tie-break: 1.5% energy diff (<3% noise) with same/higher error prefers stock ("off")
        stock = make_run("1x_384", "off", age=30.0, qnn=8.0, err=1.00, soc_mj=100.0, dfpj=10.0)
        cand_noisy = make_run("1x_384", "balanced", age=30.0, qnn=8.0, err=1.02, soc_mj=98.5, dfpj=10.15)
        r_noise = pipeline.summarize([stock, cand_noisy], b_args)
        self.assertEqual(r_noise[0]["arm"]["pair"], "off")
        self.assertTrue(next(r for r in r_noise if r["arm"]["pair"] == "balanced")["within_noise_of_stock"])

        self.assertEqual(r_noise, pipeline.summarize([cand_noisy, stock], b_args))
        other = dict(cand_noisy, arm=dict(cand_noisy["arm"], motion=True))
        self.assertFalse(any(r["within_noise_of_stock"] for r in pipeline.summarize([stock, other], b_args)))
        proxy = make_run("1x_384", "first", 30, 8, 1, 120, 50, "fresh_output_proxy")
        mixed = pipeline.summarize([stock, proxy], e_args)
        self.assertEqual(mixed[0]["arm"]["pair"], "off")
        for row in mixed:
            self.assertEqual(row["display_attribution"], "fresh_output_proxy")
            self.assertEqual(row["displayed_fresh_per_j"], row["fresh_per_j"])

        # Install v1 metadata without "bundle" substring + atomic rollback
        with tempfile.TemporaryDirectory() as tmp:
            home = Path(tmp)
            rep1 = dict(key="200", ac=1, objective="balanced", rail="SOC", tradeoff=r_bal[0]["tradeoff"],
                        model_fingerprint="abc12345", settings=vars(b_args), rows=r_bal)
            pipeline.install(rep1, home=home)
            p_bytes1 = (home / "200.json").read_bytes()
            self.assertNotIn(b"bundle", p_bytes1)
            loaded1 = json.loads(p_bytes1)
            self.assertEqual(loaded1["objective"], "balanced")
            self.assertEqual(loaded1["rail"], "SOC")

            rep2 = dict(rep1, objective="efficiency", tradeoff=r_eff[0]["tradeoff"], rows=r_eff)
            pipeline.install(rep2, home=home)
            self.assertEqual(json.loads((home / "200.json").read_bytes())["objective"], "efficiency")
            pipeline.rollback_profile("200", home=home)
            self.assertEqual((home / "200.json").read_bytes(), p_bytes1)
            with self.assertRaisesRegex(ValueError, "Invalid calibration profile key"):
                pipeline.rollback_profile("../bad", home=home)

    def test_cpp_governor_objective_tradeoff_and_fallback(self):
        compiler = shutil.which("g++" if os.name == "nt" else "c++")
        if not compiler and os.name == "nt":
            from scripts.run_universal_overlay import COMPILER
            compiler = str(COMPILER) if COMPILER.is_file() else None
        if not compiler:
            self.skipTest("C++17 compiler unavailable")
        cpp = r"""
#include "pipeline_auto.hpp"
#include <cassert>
#include <fstream>
int main() {
    using namespace pipeline;
    using json = nlohmann::json;
    struct Preset { std::string id; bool is_2x, is_tile_ref; };
    const std::vector<Preset> presets = {{"small", false, false}, {"large", true, false}};
    const char* f_legacy = "legacy.json";
    const char* f_ext = "ext.json";
    json row = {{"preset", "large"}, {"mode", "async"}, {"pair", "balanced"}, {"center", 60},
                {"threads", 8}, {"cap", 0}, {"motion", true}, {"deadline", 0}, {"age", 40.0}};
    json legacy = {{"version", 1}, {"key", "555"}, {"ac", 1}, {"max_age", 65}, {"max_reject", 0.05},
                   {"boost", 1.0}, {"native", true}, {"reproject", false}, {"rows", json::array({row})}};
    std::ofstream(f_legacy) << legacy;
    Governor gov;
    assert(gov.fallback_reason() == "unloaded");
    assert(gov.load(f_legacy, "555", presets));
    assert(gov.objective() == "balanced");
    assert(gov.tradeoff().empty());
    assert(gov.rail().empty());
    assert(gov.fallback_reason() == "none");
    Conditions mismatch{0, 8, 0, 0.0, 1.0, false, true, true, true, false};
    assert(gov.choose(mismatch) == nullptr);
    assert(gov.fallback_reason() == "conditions_mismatch");

    json ext = legacy;
    ext["objective"] = "efficiency";
    ext["rail"] = "SOC";
    ext["tradeoff"] = {{"gross_mj_per_fresh", 112.5}, {"display_attribution", "fresh_output_proxy"}};
    std::ofstream(f_ext) << ext;
    assert(gov.load(f_ext, "555", presets));
    assert(gov.objective() == "efficiency");
    assert(gov.rail() == "SOC");
    assert(gov.tradeoff().find("112.5") != std::string::npos);
    assert(gov.fallback_reason() == "none");
    assert(!gov.load("missing.json", "555", presets));
    assert(gov.fallback_reason() == "unloaded");
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as folder:
            src = Path(folder) / "gov_test.cpp"
            exe = Path(folder) / "gov_test.exe"
            src.write_text(cpp, encoding="utf-8")
            flags = ["-static"] if os.name == "nt" else []
            subprocess.run(
                [compiler, "-std=c++17", "-O1", *flags, f"-I{ROOT / 'native'}", str(src), "-o", str(exe)],
                cwd=ROOT, check=True, timeout=120,
            )
            subprocess.run([str(exe)], cwd=folder, check=True, timeout=20)
