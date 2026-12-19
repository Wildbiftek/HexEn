"""Presentation slot diagnostics without a GPU or a desktop."""
import unittest
from pathlib import Path

from scripts.pacing_report import compare
from scripts.presentation_modes import readback_args
from scripts.slot_report import COLUMNS, JOBS, describe, inference_overlap, samples


class SlotTimingTests(unittest.TestCase):
    def setUp(self):
        # Rows are relative to the preceding Present return. A correction
        # may have been published before that return.
        self.rows = [
            [.10, 50, .2, 40, 47, 47, 10, -1, True, True],
            [.12, 20, 12, 11, 18, 18, -1, 10, False, False],
            [.22, 100, 96, 42, 48, 97, -1.5, -1, True, True],
            [.25, 30, -1, 20, 27, 28, -1, 19, False, False],
            [.33, 80, 10, 72, 78, 78, 15, 70, False, True]]
        self.session = dict(slot_probe=True, overall=dict(overlay_presents_ok=6),
                            live_stages_ms=dict(slot_timing=dict(columns=COLUMNS, rows=self.rows)))

    def test_late_early_and_missing_are_separate(self):
        rows = list(samples(self.session))
        summary = describe(rows)
        self.assertEqual([summary[k] for k in ("n","late8","early8","unknown","waited8")],
                         [5,1,2,1,1])
        self.assertEqual([i for i,r in enumerate(rows) if r["following"]], [1,3])
        self.assertEqual(summary["ready_by_compose"], 2)
        self.assertEqual(rows[2]["delivery"], 101.5)
        self.assertEqual(describe([])["gap_median_ms"], None)

    def test_reject_wrong_order_and_incomplete_coverage(self):
        self.rows[0][2] = 49
        with self.assertRaisesRegex(ValueError, "Inconsistent"):
            list(samples(self.session))
        self.rows[0][2] = 40
        self.rows[1][0] = .13
        with self.assertRaisesRegex(ValueError, "Discontinuous"):
            list(samples(self.session))
        self.rows.pop()
        with self.assertRaisesRegex(ValueError, "Incomplete"):
            list(samples(self.session))

    def jobs(self):
        # The third input's correction is first taken on the fifth present.
        jobs = [[0]*10 for _ in self.rows]
        jobs[2][0] = 1100
        jobs[4] = [0,1100,1150,1151,1179,1222,1158,1164,1166,1175]
        self.session["live_stages_ms"]["slot_jobs"] = dict(origin=1000, columns=JOBS, rows=jobs)
        return jobs

    def test_work_matches_source_and_excludes_time_between_graphs(self):
        self.jobs()
        result = inference_overlap(self.session)
        self.assertEqual((result["calls"], result["matched"], result["slots_unknown"]), (2,2,1))
        self.assertEqual((result["qnn_ms"], result["busy_ms"], result["own_slot_ms"]), (15,15,15))
        self.assertEqual((result["observed_jobs"], result["published_by_own_slot"], result["late_slot_ms"]), (1,1,48))
        self.assertEqual((result["late_calls"], result["late_ms"], result["composition_ms"]), (1,7,4))

    def test_one_pass_spanning_presents_counts_only_known_busy_time(self):
        jobs = self.jobs()
        jobs[4] = [0,1100,1150,1151,1262,1263,1210,1261,0,0]
        result = inference_overlap(self.session)
        self.assertEqual((result["calls"], result["slot_calls"], result["own_slot_ms"]), (1,1,6))
        self.assertEqual((result["qnn_ms"], result["late_ms"], result["busy_ms"]), (51,6,16))
        self.assertEqual(result["published_by_own_slot"], 0)

    def test_long_gap_excludes_previous_frame_time(self):
        self.jobs()
        self.rows[2][1] = 105
        self.rows[2][7] = 89
        for row in self.rows[2:]:
            row[0] += .005
        result = inference_overlap(self.session)
        self.assertEqual(result["long_inputs"], 1)
        self.assertEqual((result["long_before_input_ms"], result["long_until_map_ms"],
                          result["long_after_map_ms"]), (0,89,16))

    def test_target_stall_is_clipped_at_previous_present_and_input(self):
        jobs = self.jobs()
        self.rows[4][0:2] = [.45,200]
        self.rows[4][7] = 160
        jobs[4][0] = 1400
        result = inference_overlap(self.session, [1.15, 1.22, 1.35, 1.41])
        self.assertEqual((result["long_before_input_ms"], result["target_stall_ms"]), (150,100))
        for invalid in ([1.15,1.35], [1.4,1.1], [1.3,1.5]):
            with self.assertRaises(ValueError):
                inference_overlap(self.session, invalid)

    def test_invalid_job_timestamps_and_missing_rows_fail(self):
        for index, value in [(7,1157), (8,1163), (9,float("nan")), (5,1178)]:
            self.jobs()[4][index] = value
            with self.assertRaises(ValueError):
                inference_overlap(self.session)
        self.jobs().pop()
        with self.assertRaises(ValueError):
            inference_overlap(self.session)

    def test_schedule_isolation(self):
        base = set(readback_args("service2"))
        self.assertEqual(set(readback_args("flow2")), base | {"--overlap-inference"})
        self.assertEqual(set(readback_args("flow_watch2")), set(readback_args("flow2")) | {"--slot-probe"})
        self.assertEqual(set(readback_args("fresh2")), base | {"--fresh-first"})
        self.assertEqual(set(readback_args("watch2")), base | {"--slot-probe"})
        self.assertEqual(set(readback_args("fresh_watch2")), set(readback_args("fresh2")) | {"--slot-probe"})
        self.assertEqual(set(readback_args("join2")), set(readback_args("fresh2")) | {"--join-after-redraw"})
        self.assertEqual(set(readback_args("join_watch2")), set(readback_args("join2")) | {"--slot-probe"})
        self.assertEqual(set(readback_args("qos2")), base | {"--display-qos"})
        self.assertEqual(set(readback_args("mailbox2")), base | {"--present-mailbox"})
        self.assertEqual(set(readback_args("adapt2")), base | {"--adaptive-stall"})
        self.assertEqual(set(readback_args("qos_adapt2")), base | {"--display-qos", "--adaptive-stall"})
        self.assertEqual(set(readback_args("phase1_2")), base | {"--display-qos", "--present-mailbox", "--adaptive-stall"})
        with self.assertRaisesRegex(ValueError, "slot observers"):
            compare(Path("."), ["watch2","service2"], 20, 2)
