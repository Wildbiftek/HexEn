import unittest

from scripts.completion_report import COLUMNS, observations, stats
from scripts.presentation_modes import readback_args


class CompletionTests(unittest.TestCase):
    def setUp(self):
        self.rows = [
            [2.01, 110, .08, 109.9, .02, 48, 1.6, 17, 10, 2, 1],
            [2.05, 18, .04, 17, .02, 48, 1.6, 16, 50, 2, 1],
            [7.20, 158, .12, -1, .05, 53, 1.9, 18, 3201, 2, 1]]
        probe = dict(columns=COLUMNS, events=self.rows, power_deferrals=0)
        self.session = dict(qpc_frequency=1000, qpc_window=[1000, 11000],
                            live_stages_ms=dict(completion_probe=probe, ring=dict(consumed=3)))
        self.pulse = dict(start=3000, end=8000, frequency=1000)

    def test_straddling_copy_uses_arrival_and_only_prior_limits(self):
        counters = [{"qpc": q, "_total/% performance limit": limit}
                    for q, limit in [(980, 92), (3000, 99), (9000, 100)]]
        rows, watts, _ = observations(self.session, self.pulse, counters)
        self.assertEqual([r["phase"] for r in rows], ["before", "burst", "after"])
        self.assertEqual([r["limit"] for r in rows], [None, 99, None])
        self.assertEqual(watts, [48])
        summary = stats(rows)
        self.assertEqual(summary["over100"], 2)
        self.assertEqual(summary["witnessed"], 1)
        self.assertEqual(summary["slow_after_wake_ms"], .1)

    def test_invalid_sample_or_clock(self):
        self.rows[0][3] = 112
        with self.assertRaisesRegex(ValueError, "Invalid completion"):
            observations(self.session, self.pulse, [])
        self.rows.pop()
        with self.assertRaisesRegex(ValueError, "Incomplete"):
            observations(self.session, self.pulse, [])

    def test_redraw_requires_matching_map_and_observed_wake(self):
        self.session["live_stages_ms"]["redraw_copies"] = dict(events=[
            [2, 100, 5, 0, 48, True, 10, 0], [7.201, 100, 5, 0, 48, True, -1, 0]])
        self.rows[0][3] = 104
        rows, _, _ = observations(self.session, self.pulse, [])
        self.assertEqual(stats(rows)["slow_redraws"], 1)
        self.assertEqual(stats(rows)["late_after_redraw"], 1)

    def test_only_one_schedule_change(self):
        control = set(readback_args("service2"))
        meter = control | {"--completion-probe"}
        self.assertEqual(set(readback_args("meter2")), meter)
        self.assertEqual(set(readback_args("split2")), meter | {"--split-present"})
        self.assertEqual(set(readback_args("eco2")), meter | {"--power-redraw"})
        self.assertEqual(set(readback_args("isolated2")), control | {"--split-present"})
