"""Regression checks for matched session counters and isolated A ladder controls."""
import tempfile
import unittest
from pathlib import Path

from scripts.benchmark_sustained_session import compare_to_bypass, select_game, session_table, window_power
from scripts.qnn_game_trace import GameTrace, renderer_stats

from scripts.benchmark_sustained_session import correction_energy, verify_replay_mode
from scripts.npu_ffn import decoder_band_schedules, schedules


class SessionTests(unittest.TestCase):
    def setUp(self):
        self.session = dict(wall_window_epoch_ms=[1000, 11000], elapsed_s=10,
                            overall=dict(fresh_corrections=20, distinct_enhanced_presents=50),
                            counters=dict(npu_calls=40))
        self.samples = [dict(ts=i*1000, power_mw={"SOC": 3000, "NPU": i*100})
                        for i in range(1, 12)]

    def test_fresh_denominator_and_window(self):
        outside = dict(ts=900, power_mw={"SOC": 99000, "NPU": 99000})
        result = correction_energy(self.session, [outside, *reversed(self.samples), self.samples[0]])
        self.assertEqual(result["rails"]["SOC"]["gross_mj_per_fresh"], 1500)
        self.assertEqual(result["rails"]["NPU"]["gross_mj_per_fresh"], 300)
        self.assertNotIn("SYSTEM", result["rails"])
        self.assertEqual(result["rails"]["NPU"]["gross_mj_per_distinct"], 120)
        self.assertEqual(result["status"], "measured")

    def test_no_estimates_for_missing_stale_or_sparse_samples(self):
        for samples in ([], self.samples[:2], self.samples[4:], self.samples[:3] + self.samples[-3:],
                        [dict(ts=i*1000, power_mw={"SOC": -1, "SYSTEM": 0, "NPU": float("nan")})
                         for i in range(1, 12)]):
            self.assertEqual(correction_energy(self.session, samples)["rails"], {})
        self.session["overall"]["fresh_corrections"] = 0
        self.assertEqual(correction_energy(self.session, self.samples)["rails"], {})
        self.session["overall"].pop("fresh_corrections")
        self.assertEqual(correction_energy(self.session, self.samples)["rails"], {})

    def test_hwinfo_poll_time_and_source_continuity(self):
        samples = [{**s, "rail_source": {"NPU": "HWiNFO"}, "rail_ts": {"NPU": 1000}} for s in self.samples]
        self.assertNotIn("NPU", correction_energy(self.session, samples)["rails"])
        for s in samples:
            s["rail_ts"]["NPU"] = s["ts"]
        self.assertEqual(correction_energy(self.session, samples)["rails"]["NPU"]["source"], "HWiNFO")
        samples[-1]["rail_source"]["NPU"] = "Windows PDH"
        self.assertNotIn("NPU", correction_energy(self.session, samples)["rails"])

    def test_battery_is_separate_and_ac_transitions_disqualify_the_run(self):
        points = [{**s, "ac": False, "discharging": True,
                   "power_mw": {"BATTERY": 14000, "SOC": 6000},
                   "rail_source": {"BATTERY": "Windows battery discharge"}} for s in self.samples]
        energy = correction_energy(self.session, points)
        self.assertEqual(energy["rails"]["BATTERY"]["gross_mj_per_fresh"], 7000)
        self.assertNotIn("NPU", energy["rails"])
        points[3]["discharging"] = False
        self.assertNotIn("BATTERY", window_power(points, [1000, 11000]))
        points[4]["ac"] = True
        self.assertFalse(window_power(points, [1000, 11000]))

    def test_bypass_is_paired_across_reverse_order_and_matching_sources(self):
        data = dict(arm="sync", round=2, counters=dict(npu_calls=40),
                    overall=dict(fresh_corrections_per_s=2),
                    renderer=dict(status="measured",pid=7,fps=59,between_presents_ms=dict(p95=18)),
                    correction_energy=correction_energy(self.session, self.samples))
        self.session["overall"]["fresh_corrections"] = 0
        base = dict(arm="bypass", round=2, counters=dict(npu_calls=0),
                    renderer=dict(status="measured",pid=7,fps=60,between_presents_ms=dict(p95=17)),
                    correction_energy=correction_energy(self.session,
                        [{**s, "power_mw": {"SOC": 2000}} for s in self.samples]))
        self.assertFalse(base["correction_energy"]["rails"])
        arms = {"2_sync": data, "2_bypass": base}
        pair = compare_to_bypass(arms)["2_sync"]
        self.assertEqual(pair["game_fps_delta"], -1)
        self.assertEqual(pair["game_p95_delta_ms"], 1)
        self.assertEqual(pair["rail_delta"]["SOC"]["mj_per_fresh"], 500)
        self.assertNotIn("NPU", pair["rail_delta"])
        base["renderer"]["pid"] = 8
        base["correction_energy"]["window_power"]["SOC"]["source"] = "HWiNFO"
        self.assertEqual(compare_to_bypass(arms), {})
        base["renderer"]["pid"] = 7
        base["round"] = 1
        self.assertEqual(compare_to_bypass(arms), {})

    def test_reprojection_flag_checked(self):
        config = dict(sync_mode=True, npu_deadline_hz=60)
        with self.assertRaises(RuntimeError):
            verify_replay_mode("sync_reproject_60", {"config": config})
        config["temporal_reprojection"] = True
        verify_replay_mode("sync_reproject_60", {"config": config})

    def test_game_target(self):
        windows = [dict(title="Game", hwnd=123, pid=456), dict(title="Game launcher", hwnd=3, pid=4)]
        self.assertEqual(select_game("GAME", windows), (123, 456))
        for title in ("", "  ", "Gam", "missing"):
            with self.assertRaises(ValueError):
                select_game(title, windows)

    def test_paired_work_and_order(self):
        from scripts.benchmark_sustained_session import session_order, paired_work
        order = session_order(["sync", "async"], 2, True)
        self.assertEqual([(a, v) for _, a, v in order[:4]], [(a, v) for _, a, v in reversed(order[4:])])
        def row(variant, time, source="PDH"):
            rail = dict(source=source, gross_mj_per_fresh=time)
            return dict(variant=variant, arm="sync", round=1, resolution=[2880, 1800],
                        overall=dict(fresh_corrections=10, qnn_ms_p95=time),
                        correction_energy=dict(rails={"SOC":rail}))
        arms = {"a": row("candidate", 12)}
        self.assertFalse(paired_work(arms))
        arms["b"] = row("control", 14, "HWiNFO")
        work = paired_work(arms)["sync"]
        self.assertEqual(work["qnn_ms_p95"], {"delta": -2, "pairs": 1})
        self.assertNotIn("SOC_mj_per_fresh", work)
        arms["b"] = row("control", 14)
        self.assertEqual(paired_work(arms)["sync"]["SOC_mj_per_fresh"]["delta"], -2)
        arms["b"]["overall"]["fresh_corrections"] = 0
        self.assertFalse(paired_work(arms))

    def test_local_motion_requires_the_expected_mode_and_real_samples(self):
        sess = dict(config=dict(sync_mode=False, temporal_reprojection=True, local_motion=False),
                    overall=dict(suppressed_edits=1))
        with self.assertRaisesRegex(RuntimeError, "Local motion state"):
            verify_replay_mode("async_local", sess)
        sess["config"]["local_motion"] = True
        with self.assertRaisesRegex(RuntimeError, "No local motion"):
            verify_replay_mode("async_local", sess)
        sess["async_handoff"] = dict(local_motion_frames=42)
        verify_replay_mode("async_local", sess)
        with self.assertRaisesRegex(RuntimeError, "Local motion state"):
            verify_replay_mode("async_reproject", sess)

    def test_async_reprojection_requires_scene_cut_telemetry(self):
        sess = {"config": {"sync_mode": False, "temporal_reprojection": True}}
        with self.assertRaisesRegex(RuntimeError, "scene cuts"):
            verify_replay_mode("async_reproject", sess)
        sess["overall"] = {"suppressed_edits": 0}
        verify_replay_mode("async_reproject", sess)
        sess["config"]["temporal_reprojection"] = False
        with self.assertRaisesRegex(RuntimeError, "temporal reprojection"):
            verify_replay_mode("async_reproject", sess)

    def test_session_table_distinguishes_game_and_replay(self):
        data = dict(overall=dict(game_frame_p95_ms=16.67, qnn_ms_p95=9, correction_age_p95_ms=11,
                                 distinct_enhanced_presents=50, fresh_corrections_per_s=2),
                    counters=dict(npu_calls=40), correction_energy=correction_energy(self.session, []),
                    power_audit=dict(deadline=dict(inference_frames=40, duty_frames=8, blocked=True)))
        summary = dict(preset="1x_384", arms={"sync": data})
        table = session_table(summary)
        self.assertIn("16.67 | - | - | 9.00", table)
        self.assertIn("8/40 fallback", table)
        data["overall"].update(capture_lead_p95_ms=1.5, source_to_present_p95_ms=12.5,
                               source_age_samples=48, overlay_presents_ok=62, suppressed_edits=2)
        self.assertIn("1.50 | 12.50 | 48 | 2", session_table(summary))
        data["overall"]["source_age_samples"] = 47
        sparse = session_table(summary)
        self.assertIn("- | - | 47 | 2", sparse)
        self.assertIn("Under 80%", sparse)
        data["live_stages_ms"] = dict(samples=61,redraws=1,slow=2,drained_older=0,
            interval_after=10000, source_offset=dict(p50=-5),future_timestamps=50,
            input_age=dict(p95=43),publication_to_present=dict(p95=18))
        for key in ("wait","acquire","copy","map","host","compose","upload","present","dispatch"):
            data["live_stages_ms"][key] = dict(p95=1,slow_mean=2)
        self.assertIn("1.00 | -5.00 | 50 | 43.00 | 18.00", session_table(summary))
        data["live_stages_ms"]["oldest_5pct_mean"] = dict(samples=61, tail=4, prepare=2, pending=4,
            producer=26, ready=3, display_and_reuse=12, age=47)
        self.assertIn("4 / 61 | 2.00 | 4.00 | 26.00 | 3.00 | 12.00 | 47.00", session_table(summary))
        data["async_handoff"] = dict(late_checks=11, late_hits=9, late_wait_ms=5)
        self.assertIn("9 | 11 | 5.00", session_table(summary))
        data["async_handoff"].update(local_motion_applied=15, local_motion_frames=17,
                                     local_motion_ms_median=.087, local_motion_ms_p95=.199)
        self.assertIn("15 | 17 | 0.087 | 0.199", session_table(summary))
        data["overall"]["fresh_corrections"] = 10
        data["process_cpu"] = {"total_ms": 110}
        data["unified_graph_work"] = {"execute_ms_per_fresh": 9.5}
        self.assertIn("9.50 | 11.00 | 40", session_table(summary))
        self.assertIn("No power samples", table)
        data["renderer"] = dict(fps=42, between_presents_ms=dict(p95=26))
        self.assertIn("16.67 | 42.00 | 26.00 | 9.00", session_table(summary))
        data["renderer"].update(displayed_fps=40, dropped=4)
        data["elapsed_s"] = 2
        stages = data["live_stages_ms"]
        stages.update(pacing=dict(fast=40, limited=20, changes=1, failures=0, repeat_drains=12),
                      rejections=dict(grid=0, mismatch=2, invalid=0, reused=1, longest_run=2, recovered=3))
        table = session_table(summary)
        self.assertIn("42.00 | 40.00 | 4 | 31.00", table)
        self.assertIn("40 | 20 | 1 | 0 | 12 | 0 | 2 | 0 | 1 | 2 | 3", table)

    def test_synthetic_window_order_and_reporting(self):
        import json
        from contextlib import nullcontext
        from unittest.mock import patch
        from scripts import benchmark_sustained_session as bench
        with tempfile.TemporaryDirectory() as tmp:
            dest = Path(tmp)
            data = dict(elapsed_s=10, resolution=[2880, 1800], config={}, opening_window={},
                        final_window={}, overall=dict(game_frame_p95_ms=8, distinct_enhanced_presents=1,
                        overlay_presents_ok=800, correction_age_p95_ms=46, fresh_corrections_per_s=49,
                        qnn_ms_p95=19), counters=dict(npu_calls=490), correction_energy={"rails": {}, "window_power": {}})
            argv = ["bench", "--qnn-session", "--synthetic-scroll", "--config", tmp, "--out-dir", tmp]
            with patch("sys.argv", argv), patch.object(bench, "build_overlay"), \
                    patch.object(bench, "is_on_input_desktop", return_value=True), \
                    patch.object(bench.subprocess, "run"), patch.object(bench.time, "sleep"), \
                    patch.object(bench, "scrolling_target", side_effect=lambda _: nullcontext((10, 11))), \
                    patch.object(bench, "run_arm", return_value=data) as run:
                self.assertEqual(bench.main(), 0)
            self.assertEqual([c.kwargs["arm"] for c in run.call_args_list],
                             ["pipeline_adaptive", "pipeline_eco", "pipeline_eco", "pipeline_adaptive"])
            self.assertTrue(all(c.kwargs["game"] == (10,11) and c.kwargs["compare_interval"]
                                for c in run.call_args_list))
            summary = json.loads((dest/"sustained_pacing_summary.json").read_bytes())
            self.assertEqual(len(summary["arms"]), 4)
            self.assertIn("synthetic DX11 scroll", (dest/"summary.md").read_text(encoding="utf8"))

    def test_renderer_window_and_validation(self):
        session = dict(qpc_window=[100, 160], qpc_frequency=1000, elapsed_s=.06)
        header = "pid,qpc_frequency,present_start_qpc,swap_chain_index,between_presents_ms,until_displayed_ms,dropped"
        good = ["5,1000,90,2,99,,0", "5,1000,100,1,10,8,0", "5,1000,120,1,20,,1",
                "5,1000,135,1,15,7,0", "5,1000,160,1,25,10,0", "5,1000,180,2,20,12,0"]
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "game.csv"
            path.write_text("\n".join([header, *good]))
            stats = renderer_stats(path, 5, session)
            self.assertEqual((stats["presents"], stats["dropped"], stats["fps"]), (4, 1, 50))
            self.assertEqual(stats["between_presents_ms"]["p95"], 25)
            self.assertEqual((stats["over_50_ms"],stats["worst_gap_ms"]), (0,25))
            slow = dict(session,qpc_window=[100,211],elapsed_s=.111)
            path.write_text("\n".join([header,*good[1:5],"5,1000,211,1,51,9,0"]))
            self.assertEqual(renderer_stats(path,5,slow)["over_50_ms"],1)
            extreme=dict(session,qpc_window=[100,361],elapsed_s=.261)
            path.write_text("\n".join([header,*good[1:5],"5,1000,260,1,100,9,0","5,1000,361,1,101,9,0"]))
            delays=renderer_stats(path,5,extreme)
            self.assertEqual((delays["over_80_ms"],delays["over_100_ms"],delays["worst_gap_ms"]),(2,1,101))
            self.assertEqual(stats["displayed_samples"], 3)
            self.assertAlmostEqual(stats["displayed_fps"], 2 / .062)
            path.write_text("\n".join([header, *good]).replace("15,7,0", "15,,0"))
            self.assertIsNone(renderer_stats(path, 5, session)["displayed_fps"])
            for invalid in ("6,1000,120,1,20,,1", "5,1001,120,1,20,,1", "5,1000,120,2,20,,1",
                            "5,1000,120,1,nan,,1", "5,1000,120,1,12,,1", "5,1000,100,1,0,,1"):
                path.write_text("\n".join([header, *good[:2], invalid, *good[3:]]))
                self.assertEqual(GameTrace(5, path).summarize(session)["status"], "unavailable")
            path.write_text("\n".join([header, *good[:4]]))
            with self.assertRaisesRegex(ValueError, "80%"):
                renderer_stats(path, 5, session)

    def test_only_decoder_band_changes(self):
        plans = decoder_band_schedules()
        self.assertEqual(plans["d4merge16"], schedules("a512")["d4merge16"])
        for rows in (8, 16, 24, 32):
            self.assertEqual(plans[f"d4merge{rows}"],
                             {"b70": 4, "ffn": {"tiles": {"b70": rows}, "merge": True}})
