import tempfile
import unittest
from pathlib import Path

from scripts.scheduler_report import account, read_events, report, packet_index, gpu_interval, measure


class SchedulerTests(unittest.TestCase):
    def test_splits_waiting_from_ready_time(self):
        events = [(1, 37, 5), (49, 50, 0), (49.125, 36, 0),
                  (50, 37, 1), (51, 36, 0), (52, 37, 5), (54, 36, 0)]
        row = account(events, 0, 55)
        self.assertEqual(row["blocked"], 48)
        self.assertEqual(row["wake"], .125)
        self.assertEqual(row["preempted"], 1)
        self.assertEqual(row["unknown"], 2)
        self.assertEqual(row["scheduled"], 3.875)
        result = report([account([], 0, 3), row])
        self.assertEqual(result["slow"]["n"], 1)
        self.assertEqual(result["slow"]["wake"]["mean"], .125)
        self.assertEqual(result["all"]["total"]["p95"], 55)

    def test_incomplete_switches_and_wake_race(self):
        for events in ([(1, 37, 5)], [(1, 36, 0)], [(1, 37, 5), (2, 37, 1)]):
            with self.assertRaises(ValueError):
                account(events, 0, 3)
        self.assertEqual(account([(1, 50, 0)], 0, 3)["scheduled"], 3)

    def test_clock_and_process_isolation(self):
        with tempfile.TemporaryDirectory() as home:
            p = Path(home) / "timing.csv"
            data = "start,10000000,0,0\n10000,3,8,36,0,0,0\n20000,5,8,37,0,0,5\n"
            for tail in ("", "end,1,0,0,0,0\n", "end,0,0,0,0,1\n"):
                p.write_text(data + tail)
                with self.assertRaises(ValueError):
                    read_events(p)
            p.write_text(data + "end,0,0,0,0,0\n")
            freq, events, packets = read_events(p)
            self.assertFalse(packets)
            self.assertEqual(freq, 10000000)
            self.assertEqual(events[3, 8], [(1., 36, 0)])
            self.assertEqual(events[5, 8], [(2., 37, 5)])

    def test_last_submission_requires_matching_dispatch_and_completion(self):
        rows = [(1, 9, 5, 178, 3, 18, 0), (50, 9, 0, 175, 3, 18, 0),
                (51, 9, 0, 176, 3, 18, 0), (52, 9, 0, 180, 3, 18, 0)]
        def match(extra):
            packets = packet_index(rows + extra, 1000)
            return gpu_interval(packets[9, 5], 0, 3, 53)
        self.assertEqual(match([])["queue_to_dma"], 49)
        self.assertEqual(match([(2, 9, 6, 178, 3, 99, 0)])["dma_span"], 1)
        self.assertIsNone(match([(2, 9, 5, 178, 3, 19, 0)]))
        self.assertIsNone(match([rows[1]]))
        rows[1] = (50, 9, 0, 175, 4, 18, 0)
        self.assertIsNone(match([]))

    def test_join_uses_same_clock_and_reports_unmatched_packets(self):
        trace = dict(pid=3, columns=["surface", "submitted", "before_acquire", "local", "touch",
                                    "full", "mapped", "callback_age", "acquire_lead", "start_ms", "thread_id"],
                     rows=[[False, 1, 50, 51, 52, 53, 54, 1, 0, 100, 8]])
        session = dict(qpc_frequency=1000, readback_depth=1, readback_trace=True,
                       live_stages_ms=dict(queue_trace=trace, ring=dict(fallback=0, peak=1)))
        events = {(3, 8): [(99, 36, 0), (102, 37, 5), (149, 50, 0),
                           (149.5, 36, 0), (155, 37, 5)]}
        missing = report(measure(session, 1000, events, {}))["slow"]
        self.assertEqual(missing["matched_gpu"]["n"], 0)
        self.assertEqual(missing["event_blocked"]["mean"], 47)
        packets = {(3, 8): [(100.5, 148, 150, 151, True)]}
        result = report(measure(session, 1000, events, packets))["slow"]["matched_gpu"]
        self.assertEqual(result["wake"]["mean"], .5)
        self.assertEqual(result["queue_to_dma"]["mean"], 47.5)
        for clock, lut in ((100, events), (1000, {})):
            with self.assertRaises(ValueError):
                measure(session, clock, lut, packets)
