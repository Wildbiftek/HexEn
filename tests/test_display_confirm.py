"""Unit tests for PresentMon display-confirmed accounting & benchmark validity gates."""
from __future__ import annotations

from pathlib import Path
import tempfile
import unittest

from scripts import display_confirm as dc


def _write_csv(path: Path, rows: list[tuple]) -> None:
    header = "pid,qpc_frequency,present_start_qpc,swap_chain_index,between_presents_ms,until_displayed_ms,dropped,present_mode,render_present_ms,in_present_ms\n"
    with path.open("w", encoding="utf-8", newline="") as fh:
        fh.write(header)
        for r in rows:
            fh.write(",".join("" if x is None else str(x) for x in r) + "\n")


class DisplayConfirmTests(unittest.TestCase):
    def test_clean_30_to_60_hz_confirmed_fills(self):
        freq = 10_000_000
        pid = 4242
        # 60 evenly spaced displays over 1.0 s (16.667 ms each -> 30 real + 30 confirmed fills)
        rows = []
        base_qpc = 100 * freq
        for i in range(61):
            t = base_qpc + int(round(i * (16.6667 / 1000.0) * freq))
            rows.append((pid, freq, t, 1, 16.6667 if i else "", 8.2, 0, 8, 2.5, 0.2))
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "pm.csv"
            _write_csv(p, rows)
            res = dc.parse_presentmon_csv(
                p,
                pid=pid,
                qpc_window=(base_qpc, base_qpc + 2 * freq),
                qpc_frequency=freq,
                expected_duration_s=1.0,
                expected_real_presents=31,
                submitted_fills=30,
                refresh_period_ms=8.3333,
                source_period_ms=33.3333,
            )
            self.assertEqual(res["status"], "measured")
            self.assertEqual(res["submitted_presents"], 61)
            self.assertEqual(res["confirmed_displayed"], 61)
            self.assertEqual(res["superseded_dropped"], 0)
            self.assertEqual(res["unresolved"], 0)
            self.assertAlmostEqual(res["displayed_fps"], 60.0, delta=0.2)
            fw = res["framewarp_confirmed"]
            self.assertEqual(fw["confirmed_fills_est"], 30)
            self.assertEqual(fw["superseded_fills_est"], 0)
            self.assertEqual(fw["displaced_real_est"], 0)
            self.assertEqual(fw["even_pairs"], 30)
            self.assertEqual(fw["skewed_pairs"], 0)
            self.assertLess(fw["midpoint_error_ms"]["p95"], 0.1)

    def test_superseded_fills_and_skewed_placement_never_counted_as_confirmed(self):
        freq = 10_000_000
        pid = 777
        base_qpc = 50 * freq
        rows = []
        # 20 source intervals (33.33 ms each).
        # First 10 intervals: fill is DROPPED (superseded!) -> only real displays every 33.33 ms.
        # Next 10 intervals: fill displays LATE (25 ms after real, 8.33 ms before next real -> 8.33 ms midpoint error!).
        for i in range(20):
            t_real = base_qpc + int(round(i * 0.0333333 * freq))
            rows.append((pid, freq, t_real, 1, 33.33, 8.0, 0, 8, 2.0, 0.2))
            if i < 10:
                t_fill = t_real + int(round(0.029 * freq))
                rows.append((pid, freq, t_fill, 1, 29.0, None, 1, 8, 3.0, 0.2))
            else:
                t_fill = t_real + int(round(0.025 * freq))
                rows.append((pid, freq, t_fill, 1, 25.0, 8.0, 0, 8, 3.0, 0.2))
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "pm_drop.csv"
            _write_csv(p, rows)
            res = dc.parse_presentmon_csv(
                p,
                pid=pid,
                qpc_window=(base_qpc, base_qpc + 2 * freq),
                qpc_frequency=freq,
                expected_duration_s=0.66,
                expected_real_presents=20,
                submitted_fills=20,
                refresh_period_ms=8.3333,
                source_period_ms=33.3333,
            )
            self.assertEqual(res["submitted_presents"], 40)
            self.assertEqual(res["confirmed_displayed"], 30)
            self.assertEqual(res["superseded_dropped"], 10)
            fw = res["framewarp_confirmed"]
            self.assertEqual(fw["confirmed_fills_est"], 10)
            self.assertEqual(fw["superseded_fills_est"], 10)
            self.assertEqual(fw["confirm_rate_pct"], 50.0)
            self.assertEqual(fw["even_pairs"], 0)
            self.assertGreaterEqual(fw["skewed_pairs"], 9)
            self.assertGreater(fw["midpoint_error_ms"]["p50"], 7.5)

    def test_validity_gates_reject_occluded_missing_power_and_unresolved(self):
        v_ok = dc.evaluate_run_validity(
            expected_presentation="vulkan", dx12_frames=0, vk_frames=300, cpu_frames=0,
            dx12_failed=False, vk_failed=False, vk_faults=0, occluded=0,
            require_power=True, soc_w=24.5, require_presentmon=True,
            pm_summary={"status": "measured", "coverage_ratio": 0.96, "unresolved_pct": 0.0, "confirmed_displayed": 290},
        )
        self.assertEqual(v_ok["status"], "VALID")

        v_inc = dc.evaluate_run_validity(
            expected_presentation="vulkan", dx12_frames=0, vk_frames=300, cpu_frames=0,
            dx12_failed=False, vk_failed=False, vk_faults=0, occluded=4,
            require_power=True, soc_w=None, require_presentmon=True,
            pm_summary={"status": "measured", "coverage_ratio": 0.65, "unresolved_pct": 8.0, "confirmed_displayed": 50},
        )
        self.assertEqual(v_inc["status"], "INCONCLUSIVE")
        self.assertTrue(any("OCCLUDED" in s for s in v_inc["inconclusive"]))
        self.assertTrue(any("MISSING_POWER" in s for s in v_inc["inconclusive"]))
        self.assertTrue(any("LOW_COVERAGE" in s for s in v_inc["inconclusive"]))
        self.assertTrue(any("UNRESOLVED" in s for s in v_inc["inconclusive"]))

        v_fail = dc.evaluate_run_validity(
            expected_presentation="vulkan", dx12_frames=0, vk_frames=10, cpu_frames=20,
            dx12_failed=False, vk_failed=True, vk_faults=1, occluded=0,
        )
        self.assertEqual(v_fail["status"], "FAILED")

    def test_energy_and_display_age_requires_per_frame_qpc_join(self):
        # Without per-frame join data, confirmed_age_p95_ms MUST NOT sum age_p95 + ptd_p95!
        no_join = dc.enrich_energy_and_display_age(
            {"soc_w": 24.0, "fresh_s": 30.0, "age_p50_ms": 12.0, "age_p95_ms": 18.0},
            {"status": "measured", "displayed_fps": 60.0, "present_to_display_ms": {"p50": 8.2, "p95": 11.4}},
        )
        self.assertAlmostEqual(no_join["joules_per_fresh"], 0.8, places=3)
        self.assertAlmostEqual(no_join["joules_per_confirmed_display"], 0.4, places=3)
        self.assertIsNone(no_join["confirmed_age_p50_ms"])
        self.assertIsNone(no_join["confirmed_age_p95_ms"])
        self.assertEqual(no_join["confirmed_age_method"], "unavailable")

    def test_per_frame_qpc_join_never_sums_separate_p95s(self):
        # Construct 20 frames with ANTI-CORRELATED capture-to-present age and present-to-display:
        # 10 frames: age=30 ms, ptd=5 ms  -> true total = 35 ms
        # 10 frames: age=10 ms, ptd=25 ms -> true total = 35 ms
        # Separate p95s would give 30 + 25 = 55 ms (WRONG!), true per-frame p95 is 35 ms!
        freq = 10_000_000
        pid = 1337
        base_qpc = 200 * freq
        pm_rows = []
        join_rows = []
        for i in range(20):
            t = base_qpc + int(round(i * 0.0333333 * freq))
            age0 = 30.0 if (i % 2 == 0) else 10.0
            ptd = 5.0 if (i % 2 == 0) else 25.0
            pm_rows.append((pid, freq, t + 1200, 1, 33.33 if i else "", ptd, 0, 8, 2.0, 0.2))
            join_rows.append([t, age0, 0, 0])
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "pm_join.csv"
            _write_csv(p, pm_rows)
            res = dc.parse_presentmon_csv(
                p,
                pid=pid,
                qpc_window=(base_qpc - freq, base_qpc + 2 * freq),
                qpc_frequency=freq,
                expected_duration_s=0.65,
                expected_real_presents=20,
                present_join_rows=join_rows,
            )
            self.assertEqual(res["joined_display_age_ms"]["matched_n"], 20)
            self.assertAlmostEqual(res["joined_display_age_ms"]["p95"], 35.0, places=2)
            self.assertAlmostEqual(res["real_display_age_ms"]["p95"], 35.0, places=2)
            extra = dc.enrich_energy_and_display_age(
                {"soc_w": 20.0, "fresh_s": 30.0, "age_p50_ms": 30.0, "age_p95_ms": 30.0},
                res,
            )
            self.assertEqual(extra["confirmed_age_method"], "per_frame_qpc_join")
            self.assertAlmostEqual(extra["confirmed_age_p95_ms"], 35.0, places=2)

    def test_feature_activation_and_missing_key_gates(self):
        from scripts import bench_r32_live_ac as br
        from scripts import bench_stats as bs

        # Missing required key must fail instead of defaulting to 0
        bad_sess = {
            "overall": {"duration_s": 30.0, "overlay_presents_ok": 900, "game_fps_avg": 30.0,
                        "fresh_corrections_per_s": 25.0, "correction_age_p50_ms": 20.0,
                        "correction_age_p95_ms": 40.0, "overlay_gap_p95_ms": 50.0},
            "vk_dx12_input": {"submits": 10},  # missing waits_skipped, service_ms_p50/p95, transitions!
            "sync_overlap": {},  # missing overlapped_frames!
            "async_handoff": {},  # missing pickup_ms_med/p95!
        }
        _, missing = br.extract_session_metrics(bad_sess, mode="async", presentation="vulkan")
        self.assertIn("vk_dx12_input.waits_skipped", missing)
        self.assertIn("vk_dx12_input.service_ms_p50", missing)
        self.assertIn("sync_overlap.overlapped_frames", missing)
        self.assertIn("async_handoff.pickup_ms_med", missing)
        self.assertIn("root.vk_actual_present_mode", missing)

        # Feature activation checks: dx12_input=on with 0 submits, wrong present mode, 0 overlapped frames
        v_bad = dc.evaluate_run_validity(
            expected_presentation="vulkan", dx12_frames=0, vk_frames=900, cpu_frames=0,
            dx12_failed=False, vk_failed=False, vk_faults=0, occluded=0,
            expect_dx12_input="on", vk_dx12_submits=0,
            expect_sync_overlap=True, sync_overlapped_frames=0,
            expect_vk_present_mode="fifo_wait2", actual_vk_present_mode="fifo_latest",
            missing_keys=["vk_dx12_input.waits_skipped"],
        )
        self.assertEqual(v_bad["status"], "FAILED")
        self.assertTrue(any("MISSING_SESSION_KEYS" in s for s in v_bad["failures"]))
        self.assertTrue(any("PRESENT_MODE_MISMATCH" in s for s in v_bad["failures"]))
        self.assertTrue(any("vk_dx12_submits=0" in s for s in v_bad["inconclusive"]))
        self.assertTrue(any("sync_overlapped_frames=0" in s for s in v_bad["inconclusive"]))

        # Interleaved 6-block schedule + A/A noise calibration + paired regression detection
        sched = bs.interleaved_blocks_schedule([
            ("arm_a", "async", "vulkan", "1x_640", [], False),
            ("arm_b", "async", "vulkan", "1x_640", [], False),
        ], blocks=6)
        self.assertEqual(len(sched), 12)
        self.assertEqual([x[1] for x in sched[:4]], ["arm_a", "arm_b", "arm_b", "arm_a"])

        rows_a = [{"block": i + 1, "fresh_s": 20.0 + (i % 2) * 0.2, "age_p95_ms": 80.0, "game_fps": 30.0,
                   "validity": {"status": "VALID"}} for i in range(6)]
        rows_b = [{"block": i + 1, "fresh_s": 23.0 + (i % 2) * 0.2, "age_p95_ms": 92.0, "game_fps": 30.0,
                   "validity": {"status": "VALID"}} for i in range(6)]
        comp = bs.paired_comparison(rows_a, rows_b, mode="async")
        self.assertEqual(comp["metrics"]["fresh_s"]["verdict"], "IMPROVED")
        self.assertEqual(comp["metrics"]["age_p95_ms"]["verdict"], "REGRESSED")
        self.assertIn("age_p95_ms", comp["regressions"])
        table = bs.format_comparison_table("arm_a", "arm_b", comp)
        self.assertIn("REGRESSIONS DETECTED: age_p95_ms", table)

    def test_auto_heavy_load_requires_dx12_activation_and_aa_noise_gating(self):
        from scripts import bench_r32_live_ac as br
        from scripts import bench_stats as bs

        # Step 1c: auto arm under heavy load with 0 DX12 submits MUST be INCONCLUSIVE, not VALID
        v_no_sub = dc.evaluate_run_validity(
            expected_presentation="vulkan", dx12_frames=0, vk_frames=700, cpu_frames=0,
            dx12_failed=False, vk_failed=False, vk_faults=0, occluded=0,
            expect_dx12_input="auto", vk_dx12_submits=0,
            expect_dx12_auto_on=True, vk_dx12_auto_on=0,
        )
        self.assertEqual(v_no_sub["status"], "INCONCLUSIVE")
        self.assertTrue(any("vk_dx12_submits=0" in s for s in v_no_sub["inconclusive"]))
        self.assertTrue(any("vk_dx12_auto_on=0" in s for s in v_no_sub["inconclusive"]))

        # Even if auto_on flipped once but 0 submits happened, still INCONCLUSIVE!
        v_zero_sub = dc.evaluate_run_validity(
            expected_presentation="vulkan", dx12_frames=0, vk_frames=700, cpu_frames=0,
            dx12_failed=False, vk_failed=False, vk_faults=0, occluded=0,
            expect_dx12_input="auto", vk_dx12_submits=0,
            expect_dx12_auto_on=True, vk_dx12_auto_on=1,
        )
        self.assertEqual(v_zero_sub["status"], "INCONCLUSIVE")
        self.assertTrue(any("vk_dx12_submits=0" in s for s in v_zero_sub["inconclusive"]))

        # Step 1b: same-mode + same-preset A/A noise floor must gate paired_comparison verdicts
        aa_a = [{"block": i + 1, "gap_p95_ms": 60.0 + (4.0 if i % 2 == 0 else -4.0),
                 "validity": {"status": "VALID"}} for i in range(6)]
        aa_b = [{"block": i + 1, "gap_p95_ms": 60.0 + (-4.0 if i % 2 == 0 else 4.0),
                 "validity": {"status": "VALID"}} for i in range(6)]
        aa_noise = bs.summarize_aa_noise(aa_a, aa_b, metrics=("gap_p95_ms",))
        self.assertGreater(aa_noise["gap_p95_ms"]["sdc_95"], 5.0)
        aa_map = {("async", "1x_640"): aa_noise}
        self.assertIsNotNone(br.resolve_aa_noise(aa_map, "async", "1x_640"))
        self.assertIsNone(br.resolve_aa_noise(aa_map, "async", "1x_384"))
        self.assertIsNone(br.resolve_aa_noise(aa_map, "sync", "1x_640"))

        # r35 Step 6: A/A noise is used ONLY for block-count sizing, NEVER to waive a regression!
        # A consistent +3.1 ms gap shift (exceeding the fixed 3.0 ms limit, wholly > 0) MUST remain
        # REGRESSED even when aa_noise has a huge 12+ ms SDC!
        ab_a = [{"block": i + 1, "gap_p95_ms": 60.0, "validity": {"status": "VALID"}} for i in range(6)]
        ab_b = [{"block": i + 1, "gap_p95_ms": 63.1 + 0.05 * i, "validity": {"status": "VALID"}} for i in range(6)]
        comp_no_aa = bs.paired_comparison(ab_a, ab_b, mode="async", metrics=("gap_p95_ms",))
        comp_with_aa = bs.paired_comparison(ab_a, ab_b, mode="async", metrics=("gap_p95_ms",),
                                            aa_noise=br.resolve_aa_noise(aa_map, "async", "1x_640"))
        self.assertEqual(comp_no_aa["metrics"]["gap_p95_ms"]["verdict"], "REGRESSED")
        self.assertEqual(comp_with_aa["metrics"]["gap_p95_ms"]["verdict"], "REGRESSED")
        rec = bs.recommended_blocks_from_aa(aa_noise, mode="async", min_blocks=6)
        self.assertIn("gap_p95_ms", rec)
        self.assertGreater(rec["gap_p95_ms"]["recommended_blocks"], 6)

    def test_step6_fixed_non_inferiority_pass_rules(self):
        from scripts import bench_stats as bs

        # Required Case 1: KCD II Sync game FPS -1.95 [-3.09, -0.81] -> MUST be REGRESSED (never pass!)
        lim_kcd2 = bs.allowed_loss_limit("game_fps", 43.15)  # 3% of 43.15 = 1.2945
        self.assertAlmostEqual(lim_kcd2, 1.2945, places=4)
        v_kcd2 = bs.classify_ci_verdict(-3.09, -0.81, higher_is_better=True, allowed_loss=lim_kcd2)
        self.assertEqual(v_kcd2, "REGRESSED")
        self.assertFalse(bs.is_pass_verdict(v_kcd2))

        # Also test via full paired_metric_diff with 6 blocks matching mean=-1.95, 95% CI=[-3.09, -0.81]
        # Half-width = 1.14, t_crit(5)=2.571, sd = 1.14 * sqrt(6) / 2.571 = 1.0861 -> symmetric deltas
        deltas_kcd2 = [-3.25, -2.65, -2.05, -1.85, -1.25, -0.65]
        rows_a_k = [{"block": i + 1, "game_fps": 43.15, "validity": {"status": "VALID"}} for i in range(6)]
        rows_b_k = [{"block": i + 1, "game_fps": 43.15 + deltas_kcd2[i], "validity": {"status": "VALID"}} for i in range(6)]
        res_k = bs.paired_metric_diff(rows_a_k, rows_b_k, "game_fps")
        self.assertEqual(res_k["verdict"], "REGRESSED")
        self.assertFalse(res_k["passed"])

        # Required Case 2: Clair Obscur Async game FPS -1.1 [-2.3, +0.1] -> MUST be INCONCLUSIVE (never pass!)
        lim_co = bs.allowed_loss_limit("game_fps", 24.75)  # 3% of 24.75 = 0.7425
        self.assertAlmostEqual(lim_co, 0.7425, places=4)
        v_co = bs.classify_ci_verdict(-2.3, +0.1, higher_is_better=True, allowed_loss=lim_co)
        self.assertEqual(v_co, "INCONCLUSIVE")
        self.assertFalse(bs.is_pass_verdict(v_co))

        # Also verify via paired_comparison with 6 blocks matching mean=-1.10, 95% CI=[-2.31, +0.11]
        deltas_co = [-2.70, -1.95, -1.25, -0.95, -0.25, +0.50]
        rows_a_c = [{"block": i + 1, "game_fps": 24.75, "validity": {"status": "VALID"}} for i in range(6)]
        rows_b_c = [{"block": i + 1, "game_fps": 24.75 + deltas_co[i], "validity": {"status": "VALID"}} for i in range(6)]
        comp_co = bs.paired_comparison(rows_a_c, rows_b_c, mode="async", metrics=("game_fps",))
        self.assertEqual(comp_co["metrics"]["game_fps"]["verdict"], "INCONCLUSIVE")
        self.assertIn("game_fps", comp_co["inconclusive"])
        self.assertFalse(comp_co["all_primary_passed"])

        # Case 3: r33 Async gap p95 +6.35 [+1.2, +11.5] vs fixed 3.0 ms limit -> REGRESSED!
        self.assertEqual(
            bs.classify_ci_verdict(+1.2, +11.5, higher_is_better=False, allowed_loss=bs.allowed_loss_limit("gap_p95_ms", 55.0)),
            "REGRESSED",
        )

        # Case 4: NO MEANINGFUL LOSS when bad end stays inside limit (both directions) -> PASS!
        v_nml_gap = bs.classify_ci_verdict(-1.0, +2.4, higher_is_better=False, allowed_loss=3.0)
        self.assertEqual(v_nml_gap, "NO MEANINGFUL LOSS")
        self.assertTrue(bs.is_pass_verdict(v_nml_gap))
        v_nml_fps = bs.classify_ci_verdict(-0.6, +0.2, higher_is_better=True, allowed_loss=0.9)
        self.assertEqual(v_nml_fps, "NO MEANINGFUL LOSS")
        self.assertTrue(bs.is_pass_verdict(v_nml_fps))

        # Case 5: IMPROVED when entire 95% CI is strictly on the good side of zero -> PASS!
        v_imp_age = bs.classify_ci_verdict(-28.0, -14.0, higher_is_better=False, allowed_loss=5.0)
        self.assertEqual(v_imp_age, "IMPROVED")
        self.assertTrue(bs.is_pass_verdict(v_imp_age))
        v_imp_fresh = bs.classify_ci_verdict(+1.5, +4.2, higher_is_better=True, allowed_loss=0.6)
        self.assertEqual(v_imp_fresh, "IMPROVED")
        self.assertTrue(bs.is_pass_verdict(v_imp_fresh))

    def test_wait_gap_correlation_and_thresholds(self):
        # 20 real frames: 18 normal (gap=33 ms, dx12_wait=1 ms), 2 stalled (gap=95 ms, dx12_wait=45 ms)
        rows = []
        for i in range(20):
            stalled = (i in (7, 15))
            dxw = 45.0 if stalled else 1.0
            gap = 95.0 if stalled else 33.3
            rows.append([10000 + i * 333, 50.0, 0, 0, dxw, 0.01, 0.05, gap])
        # Also include a fill row which should be ignored
        rows.append([10500, 40.0, 1, 0, 0.0, 0.0, 0.0, 16.6])
        stats = dc.analyze_wait_gap_correlation(rows)
        self.assertEqual(stats["n_frames"], 20)
        self.assertEqual(stats["dx12_wait_ms"]["over_5ms"], 2)
        self.assertEqual(stats["dx12_wait_ms"]["over_40ms"], 2)
        self.assertAlmostEqual(stats["dx12_wait_ms"]["max"], 45.0, places=2)
        self.assertEqual(stats["long_gap_count"], 2)
        self.assertEqual(stats["long_gap_with_dx12_wait_over_5ms"], 2)
        self.assertEqual(stats["long_gap_with_dx12_wait_over_40ms"], 2)
        self.assertGreater(stats["gap_dx12_wait_pearson_r"], 0.99)

    def test_step1_symmetric_dx12_admission_wait_and_na_fields(self):
        from scripts import bench_r32_live_ac as br

        # DX12 Async session with live_stages_ms.admission_wait recorded -> populates pace_wait & present_wait,
        # places wait before_capture, and reports None ("n/a") for unmeasured Vulkan-only fields (never 0!).
        dx12_sess = {
            "overall": {"duration_s": 30.0, "overlay_presents_ok": 750, "game_fps_avg": 25.0,
                        "fresh_corrections_per_s": 22.5, "correction_age_p50_ms": 44.0,
                        "correction_age_p95_ms": 77.0, "overlay_gap_p95_ms": 54.0},
            "renderer_counts": {"dx12": 750, "cpu": 0},
            "async_handoff": {"pickup_ms_med": 3.0, "pickup_ms_p95": 5.6},
            "live_stages_ms": {"admission_wait": {"n": 749, "p50": 0.003, "p95": 39.18}},
        }
        row, missing = br.extract_session_metrics(dx12_sess, mode="async", presentation="dx12")
        self.assertEqual(missing, [])
        self.assertEqual(row["pace_wait_placement"], "before_capture")
        self.assertAlmostEqual(row["pace_wait_p50_ms"], 0.003, places=3)
        self.assertAlmostEqual(row["pace_wait_p95_ms"], 39.18, places=2)
        self.assertAlmostEqual(row["present_wait_p95_ms"], 39.18, places=2)
        self.assertAlmostEqual(row["npu_pickup_p50_ms"], 3.0, places=2)
        self.assertAlmostEqual(row["npu_pickup_p95_ms"], 5.6, places=2)
        for unmeasured in ("vk_actual_present_mode", "vk_dx12_submits", "dx12_active_share_pct",
                           "dx12_late_draw_rate_pct", "dx12_service_backoffs", "dx12_service_reprobes",
                           "vk_dx12_service_p50_ms", "acquire_p95_ms", "dx12_wait_p95_ms"):
            self.assertIsNone(row[unmeasured], f"DX12 row must report None (n/a) for {unmeasured}, not 0")

        # DX12 without admission_wait -> pace_wait is None ("n/a"), never 0!
        dx12_no_aw = dict(dx12_sess)
        dx12_no_aw["live_stages_ms"] = {}
        row_na, _ = br.extract_session_metrics(dx12_no_aw, mode="async", presentation="dx12")
        self.assertIsNone(row_na["pace_wait_p50_ms"])
        self.assertIsNone(row_na["pace_wait_p95_ms"])
        self.assertEqual(row_na["pace_wait_placement"], "n/a")

        # Vulkan Async session with DX12 input active: active share, late-draw rate, backoffs, re-probes, placement
        vk_sess = {
            "overall": {"duration_s": 30.0, "overlay_presents_ok": 1000, "game_fps_avg": 33.0,
                        "fresh_corrections_per_s": 25.0, "correction_age_p50_ms": 48.0,
                        "correction_age_p95_ms": 85.0, "overlay_gap_p95_ms": 58.0},
            "hybrid": {"vk_frames": 1000},
            "async_handoff": {"pickup_ms_med": 2.9, "pickup_ms_p95": 6.1},
            "vk_actual_present_mode": "fifo_wait2",
            "vk_dx12_input": {
                "mode": "auto", "submits": 500, "waits_skipped": 420,
                "late_draw_fallbacks": 25, "service_ms_p50": 1.8, "service_ms_p95": 4.2,
                "gpu_ms_p50": 1.6, "gpu_ms_p95": 3.1,
                "auto_on_transitions": 2, "auto_off_transitions": 1,
                "service_backoffs": 1, "service_reprobes": 2,
            },
            "vk_present_pacing": {
                "wait_ms_p50": 0.01, "wait_ms_p95": 12.5, "wait_ms_max": 28.0,
                "wait_over_5ms": 50, "wait_over_40ms": 0,
                "acquire_ms_p50": 0.02, "acquire_ms_p95": 0.10, "acquire_ms_max": 0.5,
                "acquire_over_5ms": 0, "acquire_over_40ms": 0,
                "dx12_wait_calls": 500, "dx12_wait_ms_p50": 1.4, "dx12_wait_ms_p95": 3.1,
                "dx12_wait_ms_max": 4.5, "dx12_wait_over_5ms": 0, "dx12_wait_over_40ms": 0,
            },
        }
        vrow, vmiss = br.extract_session_metrics(vk_sess, mode="async", presentation="vulkan")
        self.assertEqual(vmiss, [])
        self.assertEqual(vrow["pace_wait_placement"], "after_capture")
        self.assertAlmostEqual(vrow["dx12_active_share_pct"], 50.0, places=2)
        self.assertAlmostEqual(vrow["dx12_late_draw_rate_pct"], 5.0, places=2)
        self.assertEqual(vrow["dx12_service_backoffs"], 1)
        self.assertEqual(vrow["dx12_service_reprobes"], 2)
        self.assertAlmostEqual(vrow["npu_pickup_p50_ms"], 2.9, places=2)
        self.assertAlmostEqual(vrow["npu_pickup_p95_ms"], 6.1, places=2)
        self.assertEqual(br.fmt_ms_cell(None), "n/a")

    def test_foveation_validator_accepts_super640(self):
        from scripts import bench_r32_live_ac as br

        # Single::Super640 ("800") keeps foveated_preset == "1x_640" while warping protected center
        v_s640 = dc.evaluate_run_validity(
            expected_presentation="vulkan", dx12_frames=0, vk_frames=750, cpu_frames=0,
            dx12_failed=False, vk_failed=False, vk_faults=0, occluded=0,
            expect_foveated=True, foveation_enabled=True,
            preset="1x_640", foveated_preset="1x_640", foveation_single="800",
        )
        self.assertEqual(v_s640["status"], "VALID")

        # Same working preset WITHOUT Super640 must still fail!
        v_noop = dc.evaluate_run_validity(
            expected_presentation="vulkan", dx12_frames=0, vk_frames=750, cpu_frames=0,
            dx12_failed=False, vk_failed=False, vk_faults=0, occluded=0,
            expect_foveated=True, foveation_enabled=True,
            preset="1x_640", foveated_preset="1x_640", foveation_single="off",
        )
        self.assertEqual(v_noop["status"], "FAILED")
        self.assertTrue(any("FOVEATION_INACTIVE" in s for s in v_noop["failures"]))

        # extract_session_metrics preserves config.foveation.single
        sess = {
            "overall": {"duration_s": 30.0, "overlay_presents_ok": 750, "game_fps_avg": 25.0,
                        "fresh_corrections_per_s": 25.0, "correction_age_p50_ms": 27.0,
                        "correction_age_p95_ms": 55.0, "overlay_gap_p95_ms": 58.0},
            "config": {"preset": "1x_640", "foveated_preset": "1x_640",
                       "foveation": {"enabled": True, "single": "800"}},
            "renderer_counts": {"dx12": 750, "cpu": 0},
            "sync_overlap": {"overlapped_frames": 0},
        }
        row, _ = br.extract_session_metrics(sess, mode="sync", presentation="dx12")
        self.assertEqual(row["foveation_single"], "800")

    def test_r36_tier_shares_single_submit_gate_fps_and_long_gap_share(self):
        from scripts import bench_r32_live_ac as br

        # 1. PresentMon long-gap share (> 1.5x arm median gap) + pm_gap_p99_ms
        freq = 10_000_000
        pid = 9001
        base_qpc = 100 * freq
        # 20 display intervals: 18 at 33.3 ms, 2 long gaps at 66.7 ms (> 1.5 * 33.3 = 50 ms) => 10.0%
        rows = []
        t = base_qpc
        for i in range(21):
            rows.append((pid, freq, t, 1, 33.3 if i else "", 8.0, 0, 8, 2.0, 0.2))
            dt_ms = 66.7 if i in (5, 14) else 33.3
            t += int(round((dt_ms / 1000.0) * freq))
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "pm_gaps.csv"
            _write_csv(p, rows)
            pm = dc.parse_presentmon_csv(
                p, pid=pid, qpc_window=(base_qpc - freq, t + freq), qpc_frequency=freq,
                expected_duration_s=0.73,
            )
            self.assertAlmostEqual(pm["display_gap_long_share_pct"], 10.0, places=1)
            extra = dc.enrich_energy_and_display_age({"soc_w": 30.0, "fresh_s": 25.0}, pm)
            self.assertAlmostEqual(extra["pm_long_gap_share_pct"], 10.0, places=1)
            self.assertGreater(extra["pm_gap_p99_ms"], 60.0)

        # 2. Session JSON tier shares, single-submit %, honest gate FPS, gap_p99 & long_gap_share
        sess = {
            "overall": {
                "duration_s": 30.0, "overlay_presents_ok": 1000, "game_fps_avg": 41.2,
                "fresh_corrections_per_s": 26.5, "correction_age_p50_ms": 22.0,
                "correction_age_p95_ms": 48.0, "overlay_gap_p95_ms": 50.0,
                "overlay_gap_p99_ms": 68.4, "overlay_long_gap_share_pct": 8.5,
            },
            "hybrid": {"vk_frames": 1000},
            "renderer_counts": {"dx12": 0, "cpu": 0},
            "async_handoff": {"pickup_ms_med": 3.1, "pickup_ms_p95": 8.2},
            "vk_actual_present_mode": "fifo_wait2",
            "vk_contention_stats": {
                "enabled": True, "samples": 1000,
                "frames_tier0": 100, "frames_tier1": 400, "frames_tier2": 500,
                "tier2_fps_blocked": 12, "tier2_gate": "nogate",
                "gate_fps_ewma": 40.8, "gate_fps_mean": 40.5, "gate_fps_p50": 41.0,
                "dropped_adjusted_frames": 14,
            },
            "vk_dx12_input": {
                "mode": "off", "submits": 0, "waits_skipped": 0,
                "service_ms_p50": 0.0, "service_ms_p95": 0.0,
                "auto_on_transitions": 0, "auto_off_transitions": 0,
            },
            "vk_present_pacing": {
                "wait_ms_p50": 0.5, "wait_ms_p95": 12.0, "wait_ms_max": 32.0,
                "wait_over_5ms": 180, "wait_over_40ms": 0,
                "acquire_ms_p50": 0.1, "acquire_ms_p95": 0.5, "acquire_ms_max": 1.2,
                "acquire_over_5ms": 0, "acquire_over_40ms": 0,
                "dx12_wait_calls": 0, "dx12_wait_ms_p50": 0.0, "dx12_wait_ms_p95": 0.0,
                "dx12_wait_ms_max": 0.0, "dx12_wait_over_5ms": 0, "dx12_wait_over_40ms": 0,
                "pace_before_capture_mode": "auto", "pace_before_capture_active_frames": 850,
                "proxy_piggybacked": 480, "proxy_early": 520,
            },
        }
        row, missing = br.extract_session_metrics(sess, mode="async", presentation="vulkan")
        self.assertEqual(missing, [])
        self.assertAlmostEqual(row["gap_p99_ms"], 68.4, places=2)
        self.assertAlmostEqual(row["long_gap_share_pct"], 8.5, places=2)
        self.assertAlmostEqual(row["vk_tier0_pct"], 10.0, places=1)
        self.assertAlmostEqual(row["vk_tier1_pct"], 40.0, places=1)
        self.assertAlmostEqual(row["vk_tier2_pct"], 50.0, places=1)
        self.assertEqual(row["vk_tier2_blocked"], 12)
        self.assertEqual(row["vk_tier2_gate"], "nogate")
        self.assertAlmostEqual(row["vk_single_submit_pct"], 48.0, places=1)
        self.assertAlmostEqual(row["vk_gate_fps_p50"], 41.0, places=1)
        self.assertEqual(row["vk_gate_fps_dropped_adjusted"], 14)
        self.assertAlmostEqual(row["pace_before_active_pct"], 85.0, places=1)

    def test_r37_picture_regression_gate_and_telemetry_extraction(self):
        from scripts import bench_r32_live_ac as br
        from scripts import bench_stats as bs

        # 1. Picture-matching gate: improving speed while clearly worsening bad_moving_pct MUST NOT pass!
        base_rows = [
            {"block": i + 1, "fresh_s": 25.0, "age_p95_ms": 80.0, "confirmed_age_p95_ms": 110.0,
             "picture_delay_mean_ms": 40.0, "picture_delay_p95_ms": 62.0, "gap_p95_ms": 50.0,
             "game_fps": 35.0, "confirmed_displayed_fps": 35.0, "joules_per_confirmed_display": 1.4,
             "mme_bad_pct": 6.0 + 0.05 * (i % 2), "mme_bad_moving_pct": 9.0 + 0.1 * (i % 2),
             "mme_bad_still_pct": 0.15 + 0.01 * (i % 2), "validity": {"status": "VALID"}}
            for i in range(6)
        ]
        cand_rows = [
            {"block": i + 1, "fresh_s": 30.0, "age_p95_ms": 65.0, "confirmed_age_p95_ms": 95.0,
             "picture_delay_mean_ms": 38.0, "picture_delay_p95_ms": 59.0, "gap_p95_ms": 42.0,
             "game_fps": 42.0, "confirmed_displayed_fps": 42.0, "joules_per_confirmed_display": 1.2,
             "mme_bad_pct": 11.0 + 0.05 * (i % 2), "mme_bad_moving_pct": 16.5 + 0.1 * (i % 2),
             "mme_bad_still_pct": 0.15 + 0.01 * (i % 2), "validity": {"status": "VALID"}}
            for i in range(6)
        ]
        comp_trade = bs.paired_comparison(base_rows, cand_rows, mode="async", require_picture=True)
        self.assertEqual(comp_trade["metrics"]["game_fps"]["verdict"], "IMPROVED")
        self.assertEqual(comp_trade["metrics"]["mme_bad_moving_pct"]["verdict"], "REGRESSED")
        self.assertTrue(comp_trade["picture_regressed"])
        self.assertFalse(comp_trade["all_primary_passed"])
        tbl = bs.format_comparison_table("base", "cand", comp_trade)
        self.assertIn("PICTURE TRADE", tbl)

        # When moving-tile matching is equal/better, all_primary_passed holds.
        cand_clean = [
            dict(r, mme_bad_pct=5.8 + 0.05 * (i % 2), mme_bad_moving_pct=8.8 + 0.1 * (i % 2))
            for i, r in enumerate(cand_rows)
        ]
        comp_ok = bs.paired_comparison(base_rows, cand_clean, mode="async", require_picture=True)
        self.assertFalse(comp_ok["picture_regressed"])
        self.assertTrue(comp_ok["all_primary_passed"])

        # r38 Step 1.2 reversal blind-spot gate: even if mme_bad_moving_pct improves,
        # overall mme_bad_pct regressing MUST fail the picture gate!
        base_rev = [dict(r, mme_bad_pct=5.0 + 0.05 * (i % 2), mme_bad_moving_pct=15.0 + 0.1 * (i % 2)) for i, r in enumerate(base_rows)]
        cand_rev = [dict(r, mme_bad_pct=7.2 + 0.05 * (i % 2), mme_bad_moving_pct=11.0 + 0.1 * (i % 2)) for i, r in enumerate(cand_rows)]
        comp_rev = bs.paired_comparison(base_rev, cand_rev, mode="async", require_picture=True)
        self.assertEqual(comp_rev["metrics"]["mme_bad_moving_pct"]["verdict"], "IMPROVED")
        self.assertEqual(comp_rev["metrics"]["mme_bad_pct"]["verdict"], "REGRESSED")
        self.assertEqual(comp_rev["picture_overall_verdict"], "REGRESSED")
        self.assertTrue(comp_rev["picture_regressed"])
        self.assertFalse(comp_rev["all_primary_passed"])
        self.assertIn("mme_bad_pct REGRESSED", bs.format_comparison_table("base", "cand", comp_rev))

        # 2. Extract r37 flow shedding, draw stage summary, motion_match_eval & 6-stage pickup breakdown
        sess = {
            "overall": {
                "duration_s": 30.0, "overlay_presents_ok": 1200, "game_fps_avg": 42.5,
                "fresh_corrections_per_s": 32.0, "correction_age_p50_ms": 62.0,
                "correction_age_p95_ms": 98.0, "overlay_gap_p95_ms": 46.0,
            },
            "hybrid": {
                "vk_frames": 1200,
                "vk_flow": {
                    "catchup_waits": 40, "catchup_already_ready": 1100,
                    "step_gpu_ms_samples": 1200, "step_gpu_ms_p50": 0.19, "step_gpu_ms_p95": 0.42,
                },
                "vk_stage_summary": {
                    "samples": 1200,
                    "flow_ms_p50": 0.04, "flow_ms_p95": 0.12, "flow_over_10ms_pct": 0.1,
                    "recon_ms_p50": 0.95, "recon_ms_p95": 2.40, "recon_over_10ms_pct": 2.5,
                    "draw_ms_p50": 1.05, "draw_ms_p95": 2.80, "draw_over_10ms_pct": 2.7,
                },
            },
            "async_handoff": {
                "pickup_ms_med": 22.4, "pickup_ms_p95": 31.2,
                "motion_telemetry": {
                    "flow_steps": {
                        "mode": "cpu", "backend": "cpu",
                        "steps_recorded": 1190, "chains_built": 600, "chain_triggers": 85,
                    }
                },
                "motion_match_eval": {
                    "enabled": True, "stride": 8, "samples": 150, "gpu_flow_samples": 140,
                    "eval_ms_p50": 1.45, "eval_ms_p95": 1.82,
                    "overall": {
                        "tiles_total": 10000, "tiles_moving": 4000, "tiles_still": 6000,
                        "bad_pct": 6.0, "bad_moving_pct": 12.5, "bad_still_pct": 1.6,
                        "gave_up_pct": 0.4, "moving_share_pct": 40.0,
                    },
                    "by_age": {
                        "<40ms": {"frames": 50, "tiles_total": 3000, "tiles_moving": 1200, "tiles_still": 1800,
                                  "bad_moving_pct": 9.0, "bad_still_pct": 1.0, "gave_up_pct": 0.2},
                    },
                },
                "pickup_breakdown": {
                    "samples": 800, "piggybacked_pct": 75.0, "via_dx12_pct": 0.0,
                    "npu_busy_at_queue_pct": 20.0, "gpu_ion_lifted_pct": 100.0,
                    "capture_to_proxy_submit_ms": {"n": 800, "p50": 8.4, "p95": 15.2},
                    "gpu_queue_wait_ms": {"n": 800, "p50": 12.1, "p95": 21.0},
                    "proxy_gpu_ms": {"n": 800, "p50": 0.22, "p95": 0.35},
                    "worker_wakeup_ms": {"n": 800, "p50": 0.85, "p95": 4.2},
                    "total_pickup_ms": {"n": 800, "p50": 22.3, "p95": 31.1},
                },
            },
            "vk_actual_present_mode": "fifo_wait2",
            "vk_flow_steps_suspended_frames": 1188,
            "vk_flow_steps_shed_switches": 3,
            "vk_dx12_input": {
                "mode": "off", "submits": 0, "waits_skipped": 0, "busy_skips": 4,
                "service_ms_p50": 0.0, "service_ms_p95": 0.0,
                "auto_on_transitions": 0, "auto_off_transitions": 0,
            },
            "vk_present_pacing": {
                "wait_ms_p50": 0.1, "wait_ms_p95": 8.0, "wait_ms_max": 20.0,
                "wait_over_5ms": 80, "wait_over_40ms": 0,
                "acquire_ms_p50": 0.05, "acquire_ms_p95": 0.2, "acquire_ms_max": 0.8,
                "acquire_over_5ms": 0, "acquire_over_40ms": 0,
                "dx12_wait_calls": 0, "dx12_wait_ms_p50": 0.0, "dx12_wait_ms_p95": 0.0,
                "dx12_wait_ms_max": 0.0, "dx12_wait_over_5ms": 0, "dx12_wait_over_40ms": 0,
            },
        }
        row, missing = br.extract_session_metrics(sess, mode="async", presentation="vulkan")
        self.assertEqual(missing, [])
        self.assertAlmostEqual(row["vk_flow_shed_pct"], 99.0, places=1)
        self.assertEqual(row["vk_flow_shed_switches"], 3)
        self.assertEqual(row["vk_flow_backend"], "cpu")
        self.assertEqual(row["vk_flow_steps_recorded"], 1190)
        self.assertEqual(row["vk_dx12_busy_skips"], 4)
        self.assertAlmostEqual(row["vk_stage_recon_p95_ms"], 2.40, places=2)
        self.assertAlmostEqual(row["mme_bad_moving_pct"], 12.5, places=2)
        self.assertAlmostEqual(row["mme_eval_ms_p50"], 1.45, places=2)
        self.assertEqual(row["pickup_breakdown"]["samples"], 800)
        self.assertAlmostEqual(row["pickup_breakdown"]["gpu_queue_wait_ms"]["p50"], 12.1, places=1)

    def test_camera_macro_struct_trajectory_and_foreground_guard(self):
        import ctypes as ct
        import time
        from scripts import camera_macro as cm

        # On 64-bit Windows (ARM64/x64), Win32 INPUT struct must be exactly 40 bytes.
        self.assertEqual(ct.sizeof(cm.INPUT), 40)

        # Orbit mode: constant +dx every tick.
        orbit_seq = [cm.step_dx("orbit", i, 6, 60.0) for i in range(120)]
        self.assertTrue(all(d == 6 for d in orbit_seq))

        # Sweep mode: symmetric +dx / -dx with exact zero net drift over a full cycle.
        sweep_seq = [cm.step_dx("sweep", i, 6, 60.0, sweep_half_s=1.0) for i in range(120)]
        self.assertEqual(sum(sweep_seq[:60]), 360)
        self.assertEqual(sum(sweep_seq[60:]), -360)
        self.assertEqual(sum(sweep_seq), 0)

        # var_speed mode: purely tick-indexed deterministic, smooth ~0.4x..1.6x speeds,
        # short stops (0s), direction reversals, and exact zero net drift per 8 s cycle.
        vs_seq = [cm.step_dx("var_speed", i, 10, 60.0) for i in range(480)]
        vs_seq_2 = [cm.step_dx("var_speed", i, 10, 60.0) for i in range(480, 960)]
        self.assertEqual(vs_seq, vs_seq_2)
        self.assertEqual(sum(vs_seq), 0)
        # Forward ramp [0..168): starts ~4 (0.4x), peaks ~16 (1.6x), positive throughout.
        fwd = vs_seq[:168]
        self.assertGreaterEqual(min(fwd), 3)
        self.assertLessEqual(min(fwd), 5)
        self.assertGreaterEqual(max(fwd), 15)
        self.assertLessEqual(max(fwd), 17)
        # Stop #1 [168..240) and Stop #2 [408..480) are pure zeros.
        self.assertTrue(all(d == 0 for d in vs_seq[168:240]))
        self.assertTrue(all(d == 0 for d in vs_seq[408:480]))
        # Reverse ramp [240..408): negative mirror (-16..-4).
        rev = vs_seq[240:408]
        self.assertLessEqual(max(rev), -3)
        self.assertLessEqual(min(rev), -15)

        # Foreground guard: never sends when another window is focused; sends cleanly when focused.
        sent: list[int] = []
        fg_state = {"hwnd": 999}  # unfocused initially
        cfg = cm.CameraMacroConfig(mode="orbit", dx=5, hz=100.0, require_foreground=True)
        runner = cm.CameraMacroRunner(
            1234, cfg,
            send_fn=lambda d: (sent.append(d) or True),
            foreground_fn=lambda: fg_state["hwnd"],
        )
        runner.start()
        time.sleep(0.08)
        self.assertEqual(len(sent), 0)
        fg_state["hwnd"] = 1234
        time.sleep(0.10)
        st = runner.stop()
        self.assertGreater(st["ticks_sent"], 3)
        self.assertGreater(st["ticks_paused_unfocused"], 2)
        self.assertEqual(st["send_errors"], 0)
        self.assertEqual(st["net_dx"], sum(sent))

    def test_r38_dx12_draw_timers_and_vk_catchup_extraction(self):
        from scripts import bench_r32_live_ac as br

        dx_on = {
            "overall": {"duration_s": 30.0, "overlay_presents_ok": 1200, "game_fps_avg": 45.0,
                        "fresh_corrections_per_s": 35.0, "correction_age_p50_ms": 48.0,
                        "correction_age_p95_ms": 74.0, "overlay_gap_p95_ms": 40.0},
            "renderer_counts": {"dx12": 1200, "cpu": 0},
            "async_handoff": {"pickup_ms_med": 3.0, "pickup_ms_p95": 5.5},
            "dx12_draw_timers": {
                "enabled": True, "samples": 1198, "draws_over_10ms": 12,
                "draw_over_10ms_pct": 1.0017,
                "submit_to_gpu_start_p50_ms": 0.42, "submit_to_gpu_start_p95_ms": 2.31,
                "gpu_start_to_end_p50_ms": 1.65, "gpu_start_to_end_p95_ms": 4.18,
            },
        }
        row, missing = br.extract_session_metrics(dx_on, mode="async", presentation="dx12")
        self.assertEqual(missing, [])
        self.assertEqual(row["dx12_draw_samples"], 1198)
        self.assertAlmostEqual(row["dx12_draw_wait_p50_ms"], 0.42, places=2)
        self.assertAlmostEqual(row["dx12_draw_wait_p95_ms"], 2.31, places=2)
        self.assertAlmostEqual(row["dx12_draw_gpu_p50_ms"], 1.65, places=2)
        self.assertAlmostEqual(row["dx12_draw_gpu_p95_ms"], 4.18, places=2)
        self.assertAlmostEqual(row["dx12_draw_over10_pct"], 1.0, places=2)

        dx_off = dict(dx_on)
        dx_off["dx12_draw_timers"] = {"enabled": False}
        row_off, _ = br.extract_session_metrics(dx_off, mode="async", presentation="dx12")
        self.assertIsNone(row_off["dx12_draw_samples"])
        self.assertIsNone(row_off["dx12_draw_gpu_p50_ms"])
        self.assertIsNone(row_off["dx12_draw_over10_pct"])

        sync_sess = {
            "overall": {"duration_s": 30.0, "overlay_presents_ok": 720, "game_fps_avg": 24.0,
                        "fresh_corrections_per_s": 24.0, "correction_age_p50_ms": 14.5,
                        "correction_age_p95_ms": 37.5, "overlay_gap_p95_ms": 59.0},
            "hybrid": {"vk_frames": 720},
            "vk_actual_present_mode": "fifo_wait2",
            "vk_dx12_input": {
                "mode": "auto", "submits": 720, "waits_skipped": 700,
                "service_ms_p50": 1.5, "service_ms_p95": 3.0,
                "auto_on_transitions": 1, "auto_off_transitions": 0,
            },
            "vk_present_pacing": {
                "wait_ms_p50": 0.1, "wait_ms_p95": 21.0, "wait_ms_max": 30.0,
                "wait_over_5ms": 40, "wait_over_40ms": 0,
                "acquire_ms_p50": 0.05, "acquire_ms_p95": 0.2, "acquire_ms_max": 0.8,
                "acquire_over_5ms": 0, "acquire_over_40ms": 0,
                "dx12_wait_calls": 0, "dx12_wait_ms_p50": 0.0, "dx12_wait_ms_p95": 0.0,
                "dx12_wait_ms_max": 0.0, "dx12_wait_over_5ms": 0, "dx12_wait_over_40ms": 0,
            },
            "sync_overlap": {"enabled": True, "overlapped_frames": 300},
            "sync_stage_breakdown": {
                "samples": 720,
                "capture_ms": {"n": 720, "p50": 0.2, "p95": 0.5},
                "capture_lead_ms": {"n": 720, "p50": 1.1, "p95": 2.4},
                "proxy_ms": {"n": 720, "p50": 2.0, "p95": 4.5},
                "npu_ms": {"n": 720, "p50": 9.1, "p95": 10.2},
                "draw_ms": {"n": 720, "p50": 0.4, "p95": 0.9},
                "present_ms": {"n": 720, "p50": 0.3, "p95": 21.8},
                "present_wait_ms": {"n": 720, "p50": 0.1, "p95": 21.0},
                "acquire_ms": {"n": 720, "p50": 0.05, "p95": 0.2},
                "total_ms": {"n": 720, "p50": 14.5, "p95": 37.5},
            },
            "sync_thermal": {"hot_frames": 120, "stride_skips": 45},
        }
        srow, smiss = br.extract_session_metrics(sync_sess, mode="sync", presentation="vulkan")
        self.assertEqual(smiss, [])
        self.assertEqual(srow["sync_overlapped"], 300)
        self.assertEqual(srow["sync_thermal_hot_frames"], 120)
        self.assertEqual(srow["sync_thermal_stride_skips"], 45)
        self.assertEqual(srow["sync_stage_breakdown"]["samples"], 720)
        self.assertAlmostEqual(srow["sync_stage_breakdown"]["present_ms"]["p95"], 21.8, places=2)
        self.assertAlmostEqual(srow["sync_stage_breakdown"]["npu_ms"]["p50"], 9.1, places=2)

    def test_r38_benchmark_phases_and_trimmed_7c(self):
        import types
        from scripts import bench_r32_live_ac as br

        args = types.SimpleNamespace(
            phases=["r38_record_clips", "r38_step2_motion", "r38_step3a_inline",
                    "r38_step4_draws", "r38_step5_sync", "r38_step6_fw", "r38_step6_light", "r38_final"],
            blocks=6, long_blocks=4, r37_long_seconds=90, r37_step4_blocks=4, r37_7b_blocks=6,
            r38_7c_seconds=60, r38_clip_seconds=20, r38_catchup_radius=4, r38_catchup_scale_max=2.5,
            eval_motion_match=8, out_dir=Path("results/probes/test_r38"),
            vk_dx12_input_arm="on", dx12_readback="copy", include_direct=False, step5_preset="2x_320_384",
        )
        plan = br.build_plan(args)
        pids = {pid: desc for pid, desc, _ in plan}
        for want in (
            "r38_record_clips_640", "r38_step2_orbit_640", "r38_step2_var_640",
            "r38_step3a_inline_640", "r38_step4_draws_still_640", "r38_step4_draws_orbit_640",
            "r38_step5_sync_384", "r38_step6_fw_640", "r38_step6_light_640",
            "r38_step7a_motion_640", "r38_step7b_orbit_640", "r38_step7c_still_640", "r38_step7d_sync_384",
        ):
            self.assertIn(want, pids, f"Missing r38 phase {want}")
        self.assertIn("60s arms", pids["r38_step7c_still_640"])
        # Confirm Step 4 & 7b/7c run with scorer OFF (no --eval-motion-match) while Step 2/3A/7a have scorer ON.
        by_id = {pid: sched for pid, _, sched in plan}
        for pid in ("r38_step4_draws_still_640", "r38_step4_draws_orbit_640", "r38_step7b_orbit_640", "r38_step7c_still_640"):
            for arm in by_id[pid]:
                self.assertNotIn("--eval-motion-match", arm[5], f"{pid} must run scorer OFF")
        for pid in ("r38_step2_orbit_640", "r38_step2_var_640", "r38_step7a_motion_640"):
            for arm in by_id[pid]:
                self.assertIn("--eval-motion-match", arm[5], f"{pid} must run scorer ON")

    def test_var_speed_camera_macro_focused_pct_not_penalized_by_stops(self):
        from scripts import camera_macro as cm
        # Simulate var_speed ticks: 100% focused, ~70% active (30% intentional zero-dx stops)
        sent: list[int] = []
        r = cm.CameraMacroRunner(
            hwnd=1234,
            cfg=cm.CameraMacroConfig(mode="var_speed", dx=6, hz=60.0),
            send_fn=lambda d: (sent.append(d), True)[1],
            foreground_fn=lambda: 1234,
        )
        r._ticks_total = 480
        r._ticks_sent = 336
        r._ticks_paused = 0
        st = r.stats()
        self.assertAlmostEqual(st["active_pct"], 70.0, places=1)
        self.assertAlmostEqual(st["focused_pct"], 100.0, places=1)

    def test_step4a_per_frame_stage_split_join(self):
        freq = 10_000_000
        pid = 9001
        base_qpc = 300 * freq
        pm_rows = []
        split_rows = []
        # 10 frames with known per-frame stage split:
        #   capture->submit = 3.0 ms, submit->gpu_start = 4.0 ms, gpu_start->end = 2.0 ms,
        #   submit->present = 0.2 ms, present->on_screen = 15.8 ms
        # => sub_to_on_screen = 16.0 ms, gpu_end->on_screen = 10.0 ms, capture->on_screen = 19.0 ms!
        for i in range(10):
            t = base_qpc + int(round(i * 0.038 * freq))
            pm_rows.append((pid, freq, t, 1, 38.0 if i else "", 15.8, 0, 8, 2.0, 0.2))
            split_rows.append([t, 3.0, 4.0, 2.0, 0.2])
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "pm_split.csv"
            _write_csv(p, pm_rows)
            res = dc.parse_presentmon_csv(
                p,
                pid=pid,
                qpc_window=(base_qpc - freq, base_qpc + 2 * freq),
                qpc_frequency=freq,
                expected_duration_s=0.35,
                expected_real_presents=10,
                stage_split_rows=split_rows,
            )
            sp = res["stage_split"]
            self.assertIsNotNone(sp)
            self.assertEqual(sp["matched_n"], 10)
            self.assertAlmostEqual(sp["capture_to_submit_ms"]["p50"], 3.0, places=2)
            self.assertAlmostEqual(sp["submit_to_gpu_start_ms"]["p50"], 4.0, places=2)
            self.assertAlmostEqual(sp["gpu_start_to_end_ms"]["p50"], 2.0, places=2)
            self.assertAlmostEqual(sp["gpu_end_to_on_screen_ms"]["p50"], 10.0, places=2)
            self.assertAlmostEqual(sp["capture_to_on_screen_ms"]["p50"], 19.0, places=2)
            self.assertAlmostEqual(sp["present_to_on_screen_ms"]["p50"], 15.8, places=2)

    def test_r42_step1_post_draw_hypothesis_a_vs_b_and_over10(self):
        freq = 10_000_000
        pid = 9002
        base_qpc = 400 * freq

        def run_case(sub_to_host_ms: float, pm_render_present_ms: float, acq_wait_ms: float, recon_after_ms: float):
            pm_rows = []
            split_rows = []
            # 10 frames: c2s=2.0, s2g=4.0, g2e=2.0 (so gpu_end_rel=6.0), s2p=0.2,
            # ud=18.0. Half the frames have s2g=12.0 so over10_pct=50.0% on s2g.
            for i in range(10):
                t = base_qpc + int(round(i * 0.038 * freq))
                s2g = 12.0 if i < 5 else 4.0
                g2e = 2.0
                gpu_end = s2g + g2e
                s2hc = gpu_end + sub_to_host_ms
                pm_rp = (gpu_end + pm_render_present_ms) - 0.2  # sub_to_pm_gpu = s2p + pm_rp
                pm_rows.append((pid, freq, t, 1, 38.0 if i else "", 24.0, 0, 8, pm_rp, 0.2))
                split_rows.append([t, 2.0, s2g, g2e, 0.2, s2hc, acq_wait_ms, recon_after_ms, sub_to_host_ms])
            with tempfile.TemporaryDirectory() as td:
                p = Path(td) / "pm_ab.csv"
                _write_csv(p, pm_rows)
                res = dc.parse_presentmon_csv(
                    p,
                    pid=pid,
                    qpc_window=(base_qpc - freq, base_qpc + 2 * freq),
                    qpc_frequency=freq,
                    expected_duration_s=0.35,
                    expected_real_presents=10,
                    stage_split_rows=split_rows,
                )
            return res["stage_split"]

        # Hypothesis A: host completion is ALSO late (+6.0 ms after qBase+7), PM GPU complete matches host (+0.2 ms)
        sp_a = run_case(sub_to_host_ms=6.0, pm_render_present_ms=6.2, acq_wait_ms=11.0, recon_after_ms=1.5)
        self.assertAlmostEqual(sp_a["gpu_end_to_host_complete_ms"]["mean"], 6.0, places=2)
        self.assertAlmostEqual(sp_a["host_complete_to_pm_gpu_ms"]["mean"], 0.2, places=2)
        self.assertAlmostEqual(sp_a["gpu_end_to_pm_gpu_ms"]["mean"], 6.2, places=2)
        self.assertAlmostEqual(sp_a["acquire_wait_gpu_ms"]["mean"], 11.0, places=2)
        self.assertAlmostEqual(sp_a["acquire_wait_gpu_ms"]["over10_pct"], 100.0, places=1)
        self.assertAlmostEqual(sp_a["recon_after_acq_ms"]["mean"], 1.5, places=2)
        self.assertAlmostEqual(sp_a["recon_after_acq_ms"]["over10_pct"], 0.0, places=1)
        self.assertAlmostEqual(sp_a["submit_to_gpu_start_ms"]["over10_pct"], 50.0, places=1)

        # Hypothesis B: host completion is EARLY (+0.2 ms after qBase+7), only PresentMon GPU complete is late (+6.0 ms)
        sp_b = run_case(sub_to_host_ms=0.2, pm_render_present_ms=6.2, acq_wait_ms=0.1, recon_after_ms=1.6)
        self.assertAlmostEqual(sp_b["gpu_end_to_host_complete_ms"]["mean"], 0.2, places=2)
        self.assertAlmostEqual(sp_b["host_complete_to_pm_gpu_ms"]["mean"], 6.0, places=2)
        self.assertAlmostEqual(sp_b["gpu_end_to_pm_gpu_ms"]["mean"], 6.2, places=2)

    def test_r43_step1a_source_to_pickup_and_picture_delay(self):
        freq = 10_000_000
        pid = 9003
        base_qpc = 500 * freq
        pm_rows = []
        split_rows = []
        # 12 frames with signed source_to_pickup_ms alternating -2.0 ms (WGC vblank lead) and +14.0 ms (pre-capture wait)
        # c2s=3.0, s2g=4.0, g2e=2.0, s2p=0.2, ud=18.8 -> cap_to_on_screen = 3.0 + 0.2 + 18.8 = 22.0 ms
        # source_to_on_screen = 20.0 ms (even) and 36.0 ms (odd) -> mean = 28.0 ms, p95 = 36.0 ms!
        for i in range(12):
            t = base_qpc + int(round(i * 0.033 * freq))
            s2pick = -2.0 if (i % 2 == 0) else 14.0
            pm_rows.append((pid, freq, t, 1, 33.0 if i else "", 18.8, 0, 8, 6.0, 0.2))
            split_rows.append([t, 3.0, 4.0, 2.0, 0.2, 6.2, 0.1, 1.5, 0.2, s2pick])
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "pm_s2p.csv"
            _write_csv(p, pm_rows)
            res = dc.parse_presentmon_csv(
                p,
                pid=pid,
                qpc_window=(base_qpc - freq, base_qpc + 2 * freq),
                qpc_frequency=freq,
                expected_duration_s=0.40,
                expected_real_presents=12,
                stage_split_rows=split_rows,
            )
        sp = res["stage_split"]
        self.assertEqual(sp["source_to_pickup_ms"]["n"], 12)
        self.assertAlmostEqual(sp["source_to_pickup_ms"]["mean"], 6.0, places=2)
        self.assertAlmostEqual(sp["source_to_pickup_ms"]["p95"], 14.0, places=2)
        self.assertAlmostEqual(sp["capture_to_on_screen_ms"]["mean"], 22.0, places=2)
        self.assertEqual(sp["source_to_on_screen_ms"]["n"], 12)
        self.assertAlmostEqual(sp["source_to_on_screen_ms"]["mean"], 28.0, places=2)
        self.assertAlmostEqual(sp["source_to_on_screen_ms"]["p95"], 36.0, places=2)

        extra = dc.enrich_energy_and_display_age({"soc_w": 24.0, "fresh_s": 30.0}, res)
        self.assertEqual(extra["picture_delay_method"], "source_to_on_screen")
        self.assertAlmostEqual(extra["source_to_pickup_mean_ms"], 6.0, places=2)
        self.assertAlmostEqual(extra["picture_delay_mean_ms"], 28.0, places=2)
        self.assertAlmostEqual(extra["picture_delay_p95_ms"], 36.0, places=2)
        self.assertAlmostEqual(extra["capture_to_on_screen_mean_ms"], 22.0, places=2)

        # Legacy 9-column rows (no source_to_pickup_ms) MUST NOT fabricate picture_delay_mean_ms!
        legacy_rows = [r[:9] for r in split_rows]
        with tempfile.TemporaryDirectory() as td:
            p2 = Path(td) / "pm_legacy.csv"
            _write_csv(p2, pm_rows)
            res2 = dc.parse_presentmon_csv(
                p2, pid=pid, qpc_window=(base_qpc - freq, base_qpc + 2 * freq),
                qpc_frequency=freq, expected_duration_s=0.40, expected_real_presents=12,
                stage_split_rows=legacy_rows,
            )
        extra2 = dc.enrich_energy_and_display_age({"soc_w": 24.0, "fresh_s": 30.0}, res2)
        self.assertEqual(extra2["picture_delay_method"], "unavailable")
        self.assertIsNone(extra2["picture_delay_mean_ms"])
        self.assertIsNone(extra2["picture_delay_p95_ms"])
        self.assertAlmostEqual(extra2["capture_to_on_screen_mean_ms"], 22.0, places=2)

    def test_r43_step2a_short_queue_predictor_analyzer(self):
        from scripts import r43_late_apex_analysis as laa

        # Synthetic 2-cluster Clair Obscur shadow trace with alternating short (<10ms) / long (~28ms)
        # queues so alternation predictor achieves AUC ~ 1.0 and GPU-latch catches 60% of frames!
        rows = []
        for i in range(40):
            is_short = (i % 2 == 0)
            s2g = 6.0 if is_short else 28.0
            prev1 = 28.0 if is_short else 6.0
            prev2 = 6.0 if is_short else 28.0
            c2s = 4.0
            own_rel = 20.0
            own_bgs = (c2s + s2g) - own_rel  # -10.0 on short, +12.0 on long
            rows.append([c2s, s2g, 1.8, own_rel, own_bgs, prev1, prev2, prev1, prev2, 40.0 if is_short else 33.3, 0.0])

        res = laa.analyze_shadow_rows(rows)
        self.assertEqual(res["n"], 40)
        self.assertAlmostEqual(res["short_queue_pct"], 50.0, places=1)
        self.assertAlmostEqual(res["predictors"]["prev_s2g_1_high_alternation"]["roc_auc"], 1.0, places=3)
        self.assertAlmostEqual(res["predictors"]["prev_game_present_gap_high"]["roc_auc"], 1.0, places=3)
        self.assertAlmostEqual(res["gpu_latch"]["pct_0ms"], 50.0, places=1)
        self.assertAlmostEqual(res["gpu_latch"]["pct_2ms"], 50.0, places=1)
        self.assertAlmostEqual(res["gpu_latch"]["pct_4ms"], 50.0, places=1)
        # Budget 16 ms catches 100% of frames (need=16ms <= 16), adding 10 ms on short & 0 ms on long -> 5.0 ms mean lb!
        b16 = [b for b in res["budget_sweep"] if b["budget_ms"] == 16.0][0]
        self.assertAlmostEqual(b16["own_catch_pct"], 100.0, places=1)
        self.assertAlmostEqual(b16["lower_bound_added_delay_ms"], 5.0, places=2)


if __name__ == "__main__":
    unittest.main()
