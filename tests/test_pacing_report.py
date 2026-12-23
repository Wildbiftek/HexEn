"""No game, weights or active trace required."""
import json
from pathlib import Path
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

from scripts import pace_game, pacing_report


class PacingReportTests(unittest.TestCase):
    def test_queue_wait_is_separate_from_redraw_work(self):
        row = [2.,56.,8.,25.,64.,True,.5,12.]
        trace = dict(columns=["end_s","copy_age_ms","work_ms","admission_ms","cooldown_ms",
                              "signalled","to_map_ms","next_admission_ms"],events=[row])
        data = dict(redraw_copies=trace,ring=dict(refreshes=1),admission={})
        stats = pacing_report.post_redraw_stats(data,"service2")
        self.assertEqual(stats["post_matched"],1)
        self.assertEqual(stats["post_blocked_ready"],1)
        self.assertEqual(stats["post_following_blocked"],1)
        with self.assertRaisesRegex(ValueError,"cooldown"):
            pacing_report.post_redraw_stats(data,"wake2")
        row[4],row[6] = 240.,-1.
        self.assertEqual(pacing_report.post_redraw_stats(data,"wake2")["post_matched"],0)
        data["ring"]["refreshes"]=2
        with self.assertRaisesRegex(ValueError,"Incomplete"):
            pacing_report.post_redraw_stats(data,"wake2")

    def test_trace_matches_present_gaps_and_keeps_longer_tail_separate(self):
        columns = ["end_s","gap_ms","request_ms","map_ms","publish_ms","cooldown_ms",
                   "compose_ms","upload_ms","present_ms","redraw","previous_redraw","cooling","listened","fresh"]
        events = [[i+1,gap,-1,-1,12,45,6,2,.3,True,False,True,True,True]
                  for i,gap in enumerate([80,81,100,110,111])]
        data = dict(long_gaps=dict(columns=columns,events=events))
        overall = dict(overlay_gaps_over_50ms=5,overlay_gaps_over_80ms=4,overlay_gaps_over_100ms=2)
        report = pacing_report.gap_stats(data,overall)
        self.assertEqual(report["gaps_80_110"],3)
        self.assertEqual(report["gaps_above110"],1)
        self.assertEqual(report["gaps_ready_early"],3)
        events.pop()
        with self.assertRaisesRegex(ValueError,"Incomplete"):
            pacing_report.gap_stats(data,overall)

    def test_admission_study_does_not_hide_late_timeout(self):
        gate = dict(timeouts=1,recovered=1,overlaps=2,overlap_uploads=2,overlap_ready=1,
                    early_max_ms=2.1,late_max_ms=100.4)
        stages = dict(admission=gate,present=dict(p99=.7),upload=dict(p99=3),
                      admission_slow=dict(events=[[1,2,False,False,False,False],
                                                  [1.1,100.4,True,False,True,False],
                                                  [1.3,.1,False,False,False,True]]))
        info=pacing_report.admission_stats(stages,"overlap2")
        self.assertEqual(info["admit_early_timeouts"],0)
        self.assertEqual(info["admit_late_timeouts"],1)
        self.assertEqual(info["late_wait_max"],100.4)
        with self.assertRaisesRegex(ValueError,"Inconsistent"):
            pacing_report.admission_stats(stages,"stall2")
        stages["admission_slow"]["events"].pop()
        with self.assertRaisesRegex(ValueError,"Inconsistent"):
            pacing_report.admission_stats(stages,"overlap2")

    def test_capture_load_checks_state_before_the_completed_frame(self):
        trace = dict(columns=["elapsed_s","request_ms","wait_ms","prior_state"],
                     events=[[.1,28,0,0],[.2,72,25,1],[.3,33,0,2]])
        stages = dict(ring=dict(load_samples=3),capture_load=trace)
        self.assertEqual(pacing_report.load_coverage(stages,True)["load_wait_ms"],25)
        trace["events"][2][2]=4
        self.assertEqual(pacing_report.load_coverage(stages,False)["load_waits_outside"],1)
        with self.assertRaisesRegex(ValueError,"outside"):
            pacing_report.load_coverage(stages,True)
        trace["events"][2][2]=34
        with self.assertRaisesRegex(ValueError,"Invalid"):
            pacing_report.load_coverage(stages,False)
        trace["events"].pop()
        with self.assertRaisesRegex(ValueError,"Incomplete"):
            pacing_report.load_coverage(stages,True)

    def test_pan_audit_requires_repeated_horizontal_shifts_per_second(self):
        def audit(bins):
            return {"pan_audit":dict(columns=["samples","left","right"],seconds=bins)}
        self.assertEqual(pacing_report.pan_coverage(audit([[10,2,0],[10,0,2],[8,1,1],[5,4,0]]),3),
                         dict(pan_seconds=3,pan_frames=6,pan_samples=28))
        self.assertEqual(pacing_report.pan_coverage(audit([[20,0,0],[1,1,0],[20,2,1]]),3)["pan_seconds"],0)
        for invalid in ({},audit(None),audit([[3,3,1]]),audit([[1,0]]),audit([[2,0,-1]])):
            with self.assertRaises(ValueError):
                pacing_report.pan_coverage(invalid,1)

    def test_retry_only_invalid_attempts(self):
        args = SimpleNamespace(pid=7, wait_focus=1, retries=1)
        rejected = []
        with tempfile.TemporaryDirectory() as tmp, patch.object(pace_game, "focused_target", return_value=9):
            root = Path(tmp)
            slow = {"overlay": {"overlay_gap_p99_ms": 180}}
            with patch.object(pace_game, "run", side_effect=[ValueError("Focus lost during measurement"),slow]) as run:
                result = pace_game.measure_arm(args, root, "0-guard32", "guard32", {}, rejected)
                self.assertEqual(result, slow)
                self.assertEqual([c.args[2] for c in run.call_args_list], ["0-guard32","0-guard32-retry1"])
            self.assertEqual(json.loads((root/"rejected.json").read_bytes()), rejected)
            with patch.object(pace_game, "run", side_effect=ValueError("Capture guard was inactive")) as run:
                with self.assertRaisesRegex(ValueError, "inactive"):
                    pace_game.measure_arm(args, root, "1-guard32", "guard32", {}, rejected)
                run.assert_called_once()

    def test_replay_requires_complete_matching_runs(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            path = root / "summary.json"
            path.write_text("[]")
            with self.assertRaisesRegex(ValueError,"Incomplete"):
                pacing_report.compare(root, ["stall2","guard32"], 45, 2)
            rows = [dict(arm="stall2", key="../unexpected")]*4
            path.write_text(json.dumps(rows))
            with self.assertRaisesRegex(ValueError,"order"):
                pacing_report.compare(root, ["stall2","guard32"], 45, 2)

    def test_summary_averages_percentiles_but_sums_spikes_and_keeps_peaks(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            data = dict(elapsed_s=45, resolution=[1600, 900], capture=dict(actual="Window WGC"),
                        effective_share_cpu=True, counters=dict(npu_calls=700),
                        process_cpu=dict(pct_of_wall=50),
                        config=dict(sync_mode=False,enabled=True,local_motion=True,preset="test",
                                    hdr_active=True,native_mode=True,boost=1,surface_lock=1),
                        overall=dict(overlay_presents_ok=80,suppressed_edits=5,overlay_gaps_over_50ms=5,
                                     overlay_gaps_over_80ms=2,overlay_gaps_over_100ms=1,
                                     overlay_gap_p99_ms=76,overlay_gap_max_ms=110,fresh_corrections_per_s=15),
                        live_stages_ms=dict(request_age=dict(n=75,p95=140),samples=80,
                                            request_to_map=dict(n=80,p95=61),ring={}))
            rows = []
            for n, arm in [(0,"stall2"),(0,"guard32"),(1,"guard32"),(1,"stall2")]:
                key = f"{n}-{arm}"
                rows.append(dict(arm=arm, key=key, renderer=dict(pid=9)))
                (root/(key+".json")).write_text(json.dumps(data))
            (root/"summary.json").write_text(json.dumps(rows))
            game = dict(covered_s=44, fps=30, over_80_ms=2, over_100_ms=1, dropped=0)
            games = [dict(game, between_presents_ms=dict(p99=t),worst_gap_ms=t+60) for t in (50,51,55,60)]
            with patch.object(pacing_report, "verify"), patch.object(pacing_report,"renderer_stats",side_effect=games):
                report = pacing_report.compare(root, ["stall2","guard32"],45,2)
            standard = report["schedules"]["stall2"]
            self.assertEqual(standard["game_max"],120)
            self.assertEqual(standard["game_p99"],55)
            self.assertEqual(standard["overlay_over80"],4)
            data.update(qpc_frequency=1000,qpc_window=[100,45100])
            for row in rows:
                (root/(row["key"]+".json")).write_text(json.dumps(data))
            short = dict(games[0], covered_s=38)
            with patch.object(pacing_report,"verify"), patch.object(pacing_report,"renderer_stats",return_value=short) as stats:
                args = (root, ["stall2","guard32"],45,2)
                with self.assertRaisesRegex(ValueError,"Incomplete Async"):
                    pacing_report.compare(*args)
                with self.assertRaisesRegex(ValueError,"Exploratory"):
                    pacing_report.compare(*args,game_seconds=35)
                stats.reset_mock()
                report = pacing_report.compare(*args,game_seconds=39)
                self.assertTrue(report["exploratory"])
                self.assertEqual(report["game_seconds"],39)
                self.assertEqual([call.args[2]["qpc_window"] for call in stats.call_args_list],
                                 [[100,45100],[100,39100]]*4)
                with self.assertRaisesRegex(ValueError,"motion"):
                    pacing_report.compare(*args,game_seconds=39,require_pan=True)

    def test_matched_game_metrics_separates_startup_and_flags_overlay_anomalies(self):
        # Mirror Run 1 0-dx12-direct-clock-blit: whole-session game FPS (19.42)
        # includes startup stall while matched [+1s, -3s] window game FPS is 23.54
        # and overlay displayed FPS is 23.92.
        full_renderer = {"status": "measured", "fps": 19.42335714978194}
        displays = {
            "source": {"coverage": 0.834, "submitted": {"fps": 23.540569114244114}},
            "overlay": {"displayed": {"fps": 23.923885351133762}},
        }
        m = pace_game.matched_game_metrics(full_renderer, displays, {})
        self.assertAlmostEqual(m["window_game_fps"], 23.540569114244114, places=6)
        self.assertAlmostEqual(m["window_game_coverage"], 0.834, places=4)
        self.assertAlmostEqual(m["full_session_game_fps"], 19.42335714978194, places=6)
        self.assertAlmostEqual(m["startup_fps_delta"], 19.42335714978194 - 23.540569114244114, places=6)
        self.assertAlmostEqual(m["overlay_displayed_fps"], 23.923885351133762, places=6)
        self.assertTrue(m["overlay_exceeds_game_fps"])
        self.assertTrue(m["overlay_exceeds_full_game_fps"])
        self.assertEqual(
            m["anomalies"],
            ["overlay_fps_exceeds_window_game_fps", "overlay_fps_exceeds_full_game_fps"],
        )

        # Overlap where full-session startup dilution makes full game FPS (19.39)
        # look lower than overlay FPS (22.83), while matched-window game FPS
        # (23.35) does not trigger the anomaly.
        m_mixed = pace_game.matched_game_metrics(
            {"status": "measured", "fps": 19.39},
            {"source": {"coverage": 0.824, "submitted": {"fps": 23.35}},
             "overlay": {"displayed": {"fps": 22.83}}},
            {},
        )
        self.assertFalse(m_mixed["overlay_exceeds_game_fps"])
        self.assertTrue(m_mixed["overlay_exceeds_full_game_fps"])
        self.assertEqual(m_mixed["anomalies"], ["overlay_fps_exceeds_full_game_fps"])

        # Clean run where overlay FPS stays below both full and matched game rates.
        m_ok = pace_game.matched_game_metrics(
            {"status": "measured", "fps": 23.5},
            {"source": {"coverage": 0.90, "submitted": {"fps": 23.6}},
             "overlay": {"displayed": {"fps": 23.0}}},
            {},
        )
        self.assertFalse(m_ok["overlay_exceeds_game_fps"])
        self.assertFalse(m_ok["overlay_exceeds_full_game_fps"])
        self.assertEqual(m_ok["anomalies"], [])
