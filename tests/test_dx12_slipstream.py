"""DX12 real/optional Present attribution, independent of the Windows hardware."""
import unittest

from scripts.async_duel_report import slip_display
from scripts.async_schedules import DX12_TRIALS


class Slipstream(unittest.TestCase):
    def setUp(self):
        self.calls = [(i, i+2) for i in range(10, 410, 20)]
        self.fills = [(i+10,i+12) for i,_ in self.calls]
        self.events = [dict(pid="11", qpc_frequency="1000", present_start_qpc=str(i+1),
                            swap_chain_index="0", present_mode="8", dropped="0", until_displayed_ms="3")
                       for i,_ in sorted(self.calls + self.fills)]

    def score(self, fills):
        return slip_display(self.calls, fills, self.events, 1000, 0, 420, 8, .4)

    def test_confirmed_fills(self):
        r = self.score(self.fills)
        self.assertTrue(r["qualified"])
        self.assertEqual((r["real"],r["fills"]), (20,20))
        self.assertAlmostEqual(r["soc_mj_per_display"],200)
        self.assertEqual(r["gaps_ms"]["p95"],10)
        self.assertEqual(r["placement"]["samples"],19)
        self.assertEqual(r["placement"]["midpoint_error_ms"]["p95"],0)
        self.assertIsNone(r["gpu_ms"])
        self.assertEqual(self.score([])["fills"],0)

    def test_incomplete_and_flagged(self):
        self.events[1]["dropped"]="1"
        r=self.score(self.fills)
        self.assertFalse(r["qualified"])
        self.assertEqual(r["fills"],19)
        self.assertIsNone(r["displayed_hz"])
        self.assertIsNone(r["placement"])
        self.events.pop(1)
        self.assertIsNone(self.score(self.fills)["soc_mj_per_display"])

    def test_late_placement(self):
        for e in self.events[1::2]:
            e["until_displayed_ms"]="9"
        p=self.score(self.fills)["placement"]
        self.assertEqual(p["before_ms"]["p50"],16)
        self.assertEqual(p["after_ms"]["p50"],4)
        self.assertEqual(p["midpoint_error_ms"]["p50"],6)

    def test_stale_or_overlapping(self):
        for fills in [[(9,10)],[(12,13)],[(20,30)],[(18,20),(23,24)],[(21,20)]]:
            with self.assertRaises(ValueError):
                self.score(fills)

    def test_player_route(self):
        self.assertEqual(DX12_TRIALS["dx12-framewarp"], ("--framewarp-auto",))

    def test_trial_routes(self):
        for name in ("shadow","fill","auto","uma","camera-shadow","camera-auto","camera-early-auto","camera-adaptive-auto","camera-forecast-auto"):
            args=DX12_TRIALS["dx12-slip-"+name]
            self.assertIn("--dx12-grid-ring",args)
            self.assertEqual("--dx12-warp-camera" in args,name.startswith("camera-"))
            self.assertEqual("--dx12-warp-early" in args,name in ("camera-early-auto","camera-adaptive-auto","camera-forecast-auto"))
            self.assertEqual("--dx12-warp-adaptive" in args,name in ("camera-adaptive-auto","camera-forecast-auto"))
            self.assertEqual("--dx12-warp-forecast" in args,name=="camera-forecast-auto")
            self.assertEqual("--soc-governor" in args,name in ("auto","uma","camera-auto","camera-early-auto","camera-adaptive-auto","camera-forecast-auto"))
            self.assertEqual("--dx12-warp-shadow" in args,name.endswith("shadow"))
            self.assertEqual("--dx12-warp-fill" in args,not name.endswith("shadow"))
            self.assertEqual("--dx12-uma-proxy" in args,name=="uma")
