"""No GPU, weights or game required."""
import unittest
from unittest.mock import patch

from scripts.transition_report import cycle, decide, phase_stats, sustained


class TransitionTests(unittest.TestCase):
    @patch("scripts.transition_report.renderer_stats")
    def test_align_phases_to_measured_pulse_and_reject_mismatched_clock(self, renderer):
        pulse = dict(start=8000,end=13000,frequency=1000,copies=32,batches=110)
        stages = dict(ring=dict(load_samples=200),capture_load=dict(
            columns=["elapsed_s","request_ms","wait_ms","prior_state"],
            events=[[i/10, 30, 0, 2 if 70<=i<120 else 1] for i in range(200)]))
        session = dict(qpc_frequency=1000,qpc_window=[1000,21000],gate_load=True,live_stages_ms=stages)
        renderer.side_effect = [dict(covered_s=span, fps=fps, between_presents_ms={"p99":55},
                                     worst_gap_ms=64,over_80_ms=0)
                                for span,fps in [(5,27),(4.5,20),(5,26)]]
        stages["admission_slow"] = dict(events=[[2.2,9,False,False,False,False],
                                               [8.6,100,True,True,True,False],
                                               [8.8,.01,True,False,False,True]])
        stats = phase_stats("x",1,session,pulse)
        self.assertTrue(cycle(stats))
        self.assertEqual(stats["before"]["admission"]["slow_before_capture"],1)
        self.assertEqual(stats["stress"]["admission"],
                         dict(timeouts=1,slow_before_capture=0,slow_before_upload=1,slow_after_redraw=1))
        self.assertEqual([c.args[2]["qpc_window"] for c in renderer.call_args_list],
                         [[3000,8000],[8250,12750],[15000,20000]])
        with self.assertRaisesRegex(ValueError,"Unmatched"):
            phase_stats("x",1,session,dict(pulse,frequency=500))

    def test_continuous_samples_not_just_a_spike_or_missing_data(self):
        samples = [(i/10, 40, 0, 2) for i in range(6)]
        self.assertTrue(sustained(samples, True))
        self.assertFalse(sustained(samples, False))
        self.assertFalse(sustained(samples[:-1] + [(1.4,40,0,2)], True))
        samples[2] = (.2, 40, 0, 1)
        self.assertFalse(sustained(samples, True))

    def test_demand_both_clocks_and_recovery(self):
        phases = {k:dict(fps=fps, sustained=True) for k,fps in
                  (("before",27),("stress",21),("after",26))}
        self.assertTrue(cycle(phases))
        phases["after"]["sustained"] = False
        self.assertFalse(cycle(phases))
        phases["after"].update(fps=24, sustained=True)
        self.assertFalse(cycle(phases))
        phases["after"]["fps"] = 26
        phases["stress"]["fps"] = 27
        self.assertFalse(cycle(phases))

    def test_no_promotion_with_missing_cycles_timeouts_or_regression(self):
        ref = dict(fresh_per_s=20, game_p99=50, overlay_p99=70, request_age_p95=120,
                   game_max=65, overlay_max=82, drops=0, game_over80=0, game_over100=0,
                   overlay_over80=1, overlay_over100=0, gate_waits=0)
        candidate = dict(ref, fresh_per_s=21, gate_waits=12)
        self.assertEqual(decide(ref,candidate,[2,2],True), [])
        self.assertTrue(decide(ref,candidate,[2,1],True))
        self.assertTrue(decide(ref,candidate,[2,2],False))
        for change in (dict(overlay_max=90),dict(game_p99=52),dict(fresh_per_s=20.9),
                       dict(drops=1),dict(gate_waits=0),dict(overlay_over100=1)):
            self.assertTrue(decide(ref,dict(candidate,**change),[2,2],True))
