"""DX12 real/optional Present attribution, independent of the Windows hardware."""
import unittest

from scripts.async_duel_report import midpoint_room, recovery_stats, slip_display, slow_headroom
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
        self.assertIsNone(r["refresh_pairs"])
        self.assertEqual(r["fills"],19)
        self.assertIsNone(r["displayed_hz"])
        self.assertIsNone(r["placement"])
        self.events.pop(1)
        self.assertIsNone(self.score(self.fills)["soc_mj_per_display"])

    def test_paced_images_exclude_off_center_and_edge_fills(self):
        # The 20th fill lacks a subsequent real frame. The first is
        # observed too close to the next real frame and the second is absent.
        self.events[1]["until_displayed_ms"]="6"
        self.events.pop(3)
        events=[dict(e,qpc_frequency="1200") for e in self.events]
        r=slip_display(self.calls,self.fills[:1]+self.fills[2:],events,1200,0,420,8,1/3)
        self.assertTrue(r["qualified"])
        score=r["refresh_pairs"]
        self.assertEqual(score["intervals"],19)
        self.assertEqual(score["on_time"],17)
        self.assertEqual(score["off_center"],1)
        self.assertEqual(score["empty"],1)
        self.assertAlmostEqual(score["soc_mj_per_paced_image"],8000/37)
        self.assertIsNone(self.score([])["refresh_pairs"])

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

    def test_midpoint_room(self):
        calls=[(10,11),(27,28),(43,44)]
        captures=[(0,10),(0,27),(0,43)]
        r=midpoint_room(calls,captures,{0:23,1:39.67,2:56.34},1000)
        self.assertEqual(r["intervals"],2)
        self.assertEqual(r["already_shown"],0)
        # The next capture leaves 6.583 and 5.583 ms after the two deadlines.
        self.assertEqual(r["modeled_fit"],{"5.4":2,"5.6":1,"6.5":1,"7.6":0})
        early=midpoint_room(calls,captures,{0:23,1:39.67,2:56.34},1000,1.03)
        self.assertEqual(early["modeled_fit"],{"5.4":2,"5.6":2,"6.5":1,"7.6":0})
        self.assertIsNone(midpoint_room(calls,captures,{0:23,2:56.34},1000))
        self.assertIsNone(midpoint_room(calls,[],{0:23},1000))

    def test_display_recovery_needs_a_qualified_midpoint(self):
        captures=[(1000*(2*i+(i==6))/120,) for i in range(20)]
        events=[dict(e,qpc_frequency="1200") for e in self.events]
        events[13]["until_displayed_ms"]="8"
        def score():
            return slip_display(self.calls,self.fills,events,1200,0,400,8,1/3,captures)["recovery_60hz"]
        self.assertEqual(score()["missed_before_submit_capped_12"]["p50"],0)
        self.assertEqual(score()["missed_before_paced_display_capped_12"]["p50"],1)
        events[13]["dropped"]="1"
        self.assertIsNone(score()["missed_before_paced_display_capped_12"])

    def test_slow_midpoints_require_both_gaps_and_all_displays(self):
        events=[dict(e,qpc_frequency="600") for e in self.events]
        def score():
            return slip_display(self.calls,self.fills,events,600,0,400,10,2/3)
        events[1]["until_displayed_ms"]="11.33"
        s=score()["slow_pairs"]
        self.assertEqual((s["on_time"],s["off_center"],s["empty"]),(18,1,0))
        self.assertAlmostEqual(s["soc_mj_per_paced_image"],10000/38)
        events[3]["dropped"]="1"
        self.assertNotIn("slow_pairs",score())

    def test_slow_headroom_uses_real_display_and_next_drain(self):
        calls=[(i,i+1) for i in (9,42,75,108,141)]
        captures=[(0,b) for b in (4,40,68,100,126)]
        # 1 ample interval, 1 late display, 1 fitting only uniform motion,
        # 1 with the next capture already due.
        r=slow_headroom(calls,captures,{0:25,1:62,2:93,3:121,4:162},1000)
        self.assertEqual((r["intervals"],r["by_target"],r["uniform_room"],r["general_room"]),(4,3,2,1))
        self.assertIsNone(slow_headroom(calls,[],{},1000))

    def test_ground_routes(self):
        base = DX12_TRIALS["dx12-slip-camera-forecast-auto"]
        reserve = DX12_TRIALS["dx12-slip-camera-reserve-auto"]
        self.assertEqual(reserve, (*base, "--dx12-warp-reserve"))
        ground = DX12_TRIALS["dx12-slip-camera-ground-auto"]
        self.assertEqual(ground, (*reserve, "--ground-effect"))
        self.assertEqual(DX12_TRIALS["dx12-slip-camera-cubic-auto"], (*ground, "--dx12-warp-cubic"))
        clock = DX12_TRIALS["dx12-slip-camera-clock-auto"]
        self.assertEqual(clock, (*ground, "--ground-clock"))
        self.assertEqual(DX12_TRIALS["dx12-slip-camera-clock-eco"], clock)
        self.assertEqual(DX12_TRIALS["dx12-slip-camera-fresh-eco"], (*clock, "--ground-fresh"))
        self.assertEqual(DX12_TRIALS["dx12-slip-camera-recover-eco"], (*clock, "--ground-fresh", "--ground-recover"))

    def test_recovery_requires_prior_fill_and_isolated_delay(self):
        times=[(1000*(2*i+(i==6))/120,) for i in range(20)]
        def score(fills,hi=410):
            return recovery_stats(self.calls,times,fills,0,hi)
        self.assertEqual(score([self.fills[5],self.fills[10]])["missed_before_submit_capped_12"]["p50"],4)
        self.assertEqual(score([self.fills[5]])["unrecovered_12"],1)
        self.assertEqual(score(self.fills,360)["pairs"],0)
        self.assertEqual(score([])["pairs"],0)
        times[7]=times[8]
        self.assertEqual(score(self.fills)["pairs"],0)

    def test_power_routes(self):
        self.assertEqual(DX12_TRIALS["dx12-slip-camera-room-eco"],
                         (*DX12_TRIALS["dx12-slip-camera-recover-eco"],"--ground-room"))

        self.assertEqual(DX12_TRIALS["dx12-slip-camera-advance-eco"],
                         (*DX12_TRIALS["dx12-slip-camera-room-eco"],"--dx12-uma-proxy","--ground-advance"))

        self.assertEqual(DX12_TRIALS["dx12-slip-camera-guard-eco"],
                         (*DX12_TRIALS["dx12-slip-camera-room-uma-eco"],"--ground-guard"))
        self.assertEqual(DX12_TRIALS["dx12-slip-camera-taper-eco"],
                         (*DX12_TRIALS["dx12-slip-camera-recover-eco"],"--ground-taper"))
        self.assertEqual(DX12_TRIALS["dx12-slip-camera-steady-eco"],
                         (*DX12_TRIALS["dx12-slip-camera-taper-eco"],"--ground-steady"))
        self.assertEqual(DX12_TRIALS["dx12-slip-camera-steady-uma-eco"],
                         (*DX12_TRIALS["dx12-slip-camera-steady-eco"],"--dx12-uma-proxy"))
        self.assertEqual(DX12_TRIALS["dx12-slip-camera-coast-eco"],
                         (*DX12_TRIALS["dx12-slip-camera-recover-eco"],"--ground-coast"))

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
