"""Exercise queue trace accounting without Windows or a display."""
import unittest

from scripts.presentation_modes import readback_args, verify
from scripts.readback_trace import samples, summarize


class TraceTests(unittest.TestCase):
    def setUp(self):
        self.rows = []
        for i in range(24):
            q = 50 if i % 4 in (1, 2) else 12
            self.rows.append([bool(i%2), .2, q+1, q+3, q+6, q+6.25, .1, -1, q, .04])
        self.trace = dict(columns=["surface", "submitted", "local", "touch", "full", "mapped",
                                   "callback_age", "source_offset", "before_acquire", "acquire_lead"],
                          rows=self.rows)
        self.stages = dict(queue_trace=self.trace, ring=dict(submitted=24, consumed=24, peak=1, fallback=0),
                           admission=dict(attached=1, waits=24, fallback=0, timeouts=0),
                           admission_wait=dict(n=24), capture_buffers=1)
        self.session = dict(readback_depth=1, readback_trace=True, live_stages_ms=self.stages,
                            config=dict(sync_mode=False), present_queue=2, wgc_buffers=1)

    def test_differences_and_common_slow_subset(self):
        self.rows[0][-2] = -1  # warmup
        report = summarize(samples(self.session))
        self.assertEqual(report["control"]["samples"], 11)
        for group in report.values():
            self.assertEqual(group["slow"], 6)
            self.assertEqual(group["first_completion"]["slow_mean"], 50)
            self.assertEqual(group["touch"]["p95"], 2)
            self.assertEqual(group["full"]["slow_mean"], 3)
            self.assertEqual(group["map"]["p50"], .25)
            self.assertEqual(group["total"]["slow_mean"], 56.25)
        self.assertIsNone(summarize(samples(self.session), 100)["control"]["total"]["slow_mean"])

    def test_modes(self):
        self.assertEqual(readback_args("trace1"), ["--readback-trace", "--wgc-buffers", "1"])
        self.assertEqual(readback_args("trace2"), ["--readback-trace"])
        with self.assertRaises(ValueError):
            readback_args("trace1", profile=True)
        verify(self.session, "1", 2, "trace1")
        with self.assertRaises(ValueError):
            verify(self.session, "1", 2, "fixed1")
        self.stages["ring"]["trace_failures"] = 1
        with self.assertRaises(ValueError):
            verify(self.session, "1", 2, "trace1")
        with self.assertRaises(ValueError):
            list(samples(self.session))

    def test_previous_upload_and_present_times_are_nested(self):
        self.trace["columns"].extend(["prior_present","prior_to_capture","prior_upload","prior_cpu","cpu_to_upload"])
        for row in self.rows:
            row.extend([10,.4,7,2,6])
        report=summarize(samples(self.session))
        self.assertEqual(report["surface"]["upload_to_present"]["p95"],3)
        self.assertEqual(report["surface"]["after_prior"]["slow_mean"],40)
        self.assertEqual(report["surface"]["during_cpu"]["p95"],5)
        self.assertEqual(report["surface"]["cpu_to_upload"]["slow_mean"],6)
        for bad in (-1, -2, float("nan")):
            self.rows[0][-1]=bad
            with self.assertRaises(ValueError):
                list(samples(self.session))
        self.rows[0][-1]=6
        self.rows[0][-2]=100
        with self.assertRaises(ValueError):
            list(samples(self.session))
        self.rows[0][-2]=2
        self.rows[0][-3]=100
        with self.assertRaises(ValueError):
            list(samples(self.session))

    def test_reject_invalid_timing(self):
        for bad in (-1, float("nan"), 1000):
            self.rows[0][3] = bad
            with self.assertRaises(ValueError):
                list(samples(self.session))
        self.rows.clear()
        with self.assertRaises(ValueError):
            summarize(samples(self.session))
