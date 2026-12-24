import unittest

from scripts.composition_lab import TAG
from scripts.sync_duel import surface_events
from scripts.async_duel import check_fenced_fills, check_proxy_lab, executable
from scripts.async_schedules import DX12_TRIALS


class ProxyLab(unittest.TestCase):
    def test_controls_share_the_same_binary_and_workload(self):
        base = "dx12-slip-camera-lab-eco"
        self.assertEqual(DX12_TRIALS[base], DX12_TRIALS["dx12-slip-camera-recover-eco"])
        for option in ("high", "join", "lead", "edge", "hold"):
            mode = f"dx12-slip-camera-lab-{option}-eco"
            self.assertEqual(executable(mode), executable(base))
            self.assertEqual(DX12_TRIALS[mode][:-1], DX12_TRIALS[base])

    def test_automatic_lab_preserves_the_player_configuration(self):
        control = "dx12-framewarp-lab-base"
        self.assertEqual(DX12_TRIALS[control], DX12_TRIALS["dx12-framewarp"])
        for name in ("fence",):
            mode = f"dx12-framewarp-lab-{name}"
            self.assertEqual(executable(mode), executable(control))
            self.assertEqual(DX12_TRIALS[mode], (*DX12_TRIALS[control], "--lab-phase-"+name))

    def test_fence_can_discard_prepared_work_but_cannot_present_unconfirmed(self):
        slip=dict(protected_reals=6, prepared_fills=4, confirmed_fills=3, calls=[1, 2, 3])
        check_fenced_fills(slip)
        check_fenced_fills(dict(slip, standard_fills=1, calls=[1, 2, 3, 4]))
        for key,value in (("protected_reals",3), ("prepared_fills",2), ("confirmed_fills",2)):
            with self.assertRaises(ValueError):
                check_fenced_fills({**slip, key:value})

    def test_reject_fallback_and_impossible_counts(self):
        check_proxy_lab({}, False, False)
        check_proxy_lab({"proxy_lab": {"priority": 100}}, True, False)
        check_proxy_lab({"proxy_lab": {"draws": 12, "waits": 13, "cancels": 1}}, False, True)
        for lab, high, join in [({}, True, False), ({}, False, True),
                                ({"draws": 1, "waits": 2}, False, True),
                                ({"priority": 100}, True, True)]:
            with self.assertRaises(ValueError):
                check_proxy_lab({"proxy_lab": lab}, high, join)


class SurfaceTiming(unittest.TestCase):
    def setUp(self):
        self.calls = [(i*20, i*20+1) for i in range(1, 26)]
        self.data = dict(ids=[[i,i+100] for i in range(1,26)],
                         instances=[], status=[], frames=[],
                         flips=[[100+i,TAG,3,(i*20+2)*10000,200000] for i in range(1,26)])

    def score(self, clock=((.002,10),(.002,10))):
        return surface_events(self.data, self.calls, 1000, 40, 480, clock)

    def test_align_to_qpc_and_keep_first_display_only(self):
        self.data["flips"].reverse()
        self.data["flips"].extend([[102,TAG,3,500000,200000],[102,0,0,1,0]])
        displayed, coverage = self.score()
        self.assertEqual(coverage["timed"], 22)
        self.assertEqual(coverage["expected"], 22)
        self.assertEqual(displayed[1], 52)
        self.assertNotIn(0, displayed)
        self.assertNotIn(23, displayed)

    def test_queued_does_not_mean_displayed(self):
        self.data["flips"].pop(3)
        self.data["status"] = [[104,0,10]]
        displayed, coverage = self.score()
        self.assertNotIn(3, displayed)
        self.assertEqual(coverage["timed"], 21)
        self.assertEqual(coverage["expected"], 22)

    def test_ambiguous_clock_and_output_rejected(self):
        for clock in ([],[(.3,0),(.002,0)],[(.002,0),(.001,1)]):
            with self.assertRaises(ValueError):
                self.score(clock)
        self.data["flips"][2][2] = 4
        with self.assertRaisesRegex(ValueError, "Multiple"):
            self.score()

    def test_duplicate_and_lost_ids_rejected(self):
        self.data["ids"].append([1,101])
        with self.assertRaises(ValueError):
            self.score()
        self.data["ids"] = self.data["ids"][:-2]
        with self.assertRaises(ValueError):
            self.score()
