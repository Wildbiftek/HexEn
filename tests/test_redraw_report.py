"""Replay the independent redraw benchmark without a game or a GPU."""
import unittest
from unittest.mock import patch

from scripts.redraw_report import COLUMNS, compare, summarize


def session(*events):
    return {"live_stages_ms": dict(redraw_study=dict(columns=COLUMNS, events=list(events)),
                                   ring=dict(late_redraws=sum(len(e) > 3 and e[3] >= 0 for e in events)))}


class RedrawReportTests(unittest.TestCase):
    draw = [True, 40, 37, 9, 23, 30, 70, 100]
    skip = [False, 41, 38, -1, 24, 29, 78, 110]

    def test_paired_assignment_and_missing_successors(self):
        censored = [False, 44, 37, -1, 23, 30, -1, -1]
        report = summarize([session(self.skip, self.draw, self.draw),
                            session(self.skip), session(self.draw, censored)])
        self.assertEqual(report["pairs"], 2)
        self.assertEqual(report["skip"]["missing"], 1)
        self.assertEqual(report["draw_minus_skip_ms"]["correction"]["n"], 1)
        self.assertEqual(report["draw_minus_skip_ms"]["correction"]["median"], -8)
        self.assertEqual(report["draw_minus_skip_ms"]["map"]["n"], 2)
        self.assertEqual((report["correction_earlier"],report["correction_later"]), (1,0))

    @patch("scripts.redraw_report.verify")
    def test_complete_independent_runs(self, _verify):
        record = dict(session(self.draw, self.skip), resolution=[100, 100],
                      config=dict(enabled=True, sync_mode=False, local_motion=True,
                                  boost=1, preset="test", native_mode=True, hdr_active=False),
                      capture=dict(retries=0, actual="Window WGC"), effective_share_cpu=True,
                      qpc_window=[100, 200], counters=dict(npu_calls=20))
        self.assertEqual(compare([record])["pairs"], 1)
        with self.assertRaisesRegex(ValueError, "Duplicate"):
            compare([record, record])
        with self.assertRaisesRegex(ValueError, "settings"):
            compare([record, dict(record, effective_share_cpu=False)])
        with self.assertRaisesRegex(ValueError, "No complete pairs"):
            compare([dict(record, **session(self.draw))])

    def test_reject_inconsistent_trials(self):
        for invalid in (session(self.draw, self.draw), session([False, *self.draw[1:]]),
                        session([*self.draw[:6], 24, 100]), session([True, 30])):
            with self.assertRaises(ValueError):
                summarize([invalid])
