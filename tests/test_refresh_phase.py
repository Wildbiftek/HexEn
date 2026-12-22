"""Deterministic checks of timing-only refresh attribution."""
import unittest
from scripts.refresh_phase import dxgi_intervals, selection_stats


class RefreshTests(unittest.TestCase):
    def setUp(self):
        self.rows = [[9,8,0,0,0,0,0,0,0,0,0,0],
                     [21,20,1,1,2,3,15,16,20,1,0,0],
                     [29,28,1,1,2,3,15,16,20,1,0,0],
                     [37,36,1,1,2,3,15,16,20,1,0,0],
                     [46,45,2,16,17,21,35.9,36.3,45,1,45,4],
                     [54,53,2,16,17,21,35.9,36.3,45,1,45,4]]

    def test_only_first_confirmed_use_and_measured_wait(self):
        r = selection_stats(self.rows, 1,60,120, {21:32,29:40,37:48,54:65})
        self.assertEqual(r["nearest_refresh_intervals"], {"4":1})
        self.assertEqual(r["counts"]["published_within_1ms_after_prior_pick"], 1)
        self.assertEqual(r["counts"]["graph_return_before_prior_pick"], 1)
        self.assertEqual(r["ms"]["long_cap_wait"]["p50"], 4)
        self.assertEqual(r["by_cap_hz"]["45"]["long_with_cap_wait"], 1)

    def test_legacy_and_mixed_layouts(self):
        older = [row[:10] for row in self.rows]
        r = selection_stats(older, 1, 60, 120, {})
        self.assertFalse(r["by_cap_hz"])
        self.assertNotIn("visible_interval", r["ms"])
        with self.assertRaises(ValueError):
            selection_stats(older[:2] + self.rows[2:], 1, 60, 120, {})

    def test_phase_instrumentation(self):
        rows = [row+[0,0,0,0] for row in self.rows]
        rows[4][12:] = [8.33, 45, 1, 1.15]
        r = selection_stats(rows, 1, 60, 120, {})
        self.assertEqual(r["counts"]["phase_waits"], 1)
        self.assertEqual(r["ms"]["phase_overshoot"]["p50"], .15)
        rows[4][13] = 0
        with self.assertRaises(ValueError):
            selection_stats(rows, 1, 60, 120, {})

    def test_dxgi_requires_adjacent_ids(self):
        calls, edits = [], []
        for i in range(1,11):
            edits.append([i*10,i*10-1,(i+1)//2,0,0,0,0,0,0,1])
            calls.append([1,i*10,i*10+1,0,0,i,0,i,i+100,0,0,0])
        info = dict(presentation_samples=calls, qpc_frequency=1000,
                    hybrid=dict(effect_clock_ms=edits))
        self.assertEqual(dxgi_intervals(info,(1,110))["refresh_counts"], {2:3})
        calls[4][6] = -1
        self.assertEqual(dxgi_intervals(info,(1,110))["refresh_counts"], {2:1})
        edits[3][0] -= 2
        with self.assertRaises(ValueError):
            dxgi_intervals(info,(1,110))

    def test_reject_bad_clock(self):
        for column, value in ((1,47),(2,0.5),(6,37),(7,float("nan")),(11,-1)):
            rows = [list(r) for r in self.rows]
            rows[4][column] = value
            with self.assertRaises(ValueError):
                selection_stats(rows, 1,60,120, {})
