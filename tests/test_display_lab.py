"""Model-free checks, including hosts without DXGI, PresentMon or a GPU."""
import math
import unittest

from scripts.display_math import check, half, rgba
from scripts.display_lab import events, report
from scripts.display_report import correlate, route


class DisplayTests(unittest.TestCase):
    def test_rgba_fixture_and_motion_error(self):
        base=(.4,.5,.6)
        target=(.3,.6,.55)
        p,a=rgba(base,target)
        self.assertAlmostEqual(a,.25)
        for i,t,v,expected in zip(base,target,p,(0,.225,.10)):
            self.assertAlmostEqual(v,expected)
            self.assertAlmostEqual(v+(1-a)*i,t)
            self.assertAlmostEqual(v+(1-a)*(i+.15)-(t+.15),-a*.15)
        self.assertEqual(rgba((0,1,1),(1,0,1)),([1,0,1],1))
        self.assertEqual(rgba((0,1,1),(0,1,1)),([0,0,0],0))
        for invalid in (math.nan,1.1,-.01):
            with self.assertRaises(ValueError):
                rgba((invalid,0,1),base)

    def test_signed_alpha_storage_and_error(self):
        self.assertEqual(half(-.125),-.125)
        self.assertEqual(half(.125)+(1-half(1/1024))*.5,.62451171875)
        data=check()
        self.assertEqual(len(data["sweep"]),144)
        self.assertLess(data["max_error"]["real"],1e-12)
        self.assertLess(data["max_error"]["bgra8"],1/255)
        self.assertTrue(all(r["error"]==0 for r in data["sweep"] if r["epsilon"]==0))

    def setUp(self):
        self.rows=[dict(pid=20,present_start_qpc=i*100+10,qpc_frequency=1000,
                        between_presents_ms=100,until_displayed_ms="20",dropped="0",
                        swap_chain_index=1,present_mode="4") for i in range(10)]
        self.frames=[[i+1,0,0,i*100,i*100+8,i*100+12,True] for i in range(10)]
        self.reads=[[i+1,0,0,i+1] for i in range(10)]
        self.returns=[i*.1 for i in range(10)]

    def test_coverage_modes_and_drops(self):
        self.rows[2].update(dropped="1",until_displayed_ms="")
        trace=events(self.rows,20,(0,940),1000)
        self.assertEqual(trace["dropped"],1)
        self.assertEqual(trace["displayed"]["intervals"]["worst"],200)
        self.assertEqual(route({"0":10},trace),"composed")
        self.assertEqual(route({"1":10},trace),"unknown")
        self.assertEqual(route({"1":10},dict(trace,modes={"8":10})),"overlay_indicated_unconfirmed")
        self.rows[5]["until_displayed_ms"]=""
        self.assertIsNone(events(self.rows,20,(0,1000),1000)["displayed"])
        self.assertEqual(route({"0":10},None),"unknown")

    def test_incomplete_and_ambiguous(self):
        for field,bad in (("qpc_frequency",123),("pid",5),("present_start_qpc",1),
                          ("swap_chain_index",2),("between_presents_ms","nan"),("until_displayed_ms","nan")):
            rows=self.rows.copy()
            rows[4]=dict(rows[4],**{field:bad})
            with self.assertRaises(ValueError):
                events(rows,20,(0,1000),1000)
        self.assertIsNone(events(self.rows[:5],20,(0,1000),1000)["displayed"])

    def test_marker_alignment_and_repeats(self):
        self.reads[3][-1]=3
        self.rows[6].update(dropped="1",until_displayed_ms="")
        def joined():
            return correlate(self.frames,self.reads,self.rows,self.returns,(0,1000),1000)
        summary=joined()
        self.assertEqual(summary["status"],"complete")
        self.assertEqual(summary["matched_unique"],8)
        self.assertEqual(summary["counts"],dict(repeat=1,dropped=1))
        self.assertAlmostEqual(summary["observed_age_ms"]["mean"],30)
        self.frames[1][5]=220
        self.assertIsNone(joined()["displayed_unique"])
        self.rows[1]["swap_chain_index"]=2
        self.assertEqual(joined()["status"],"ambiguous")

    def test_ring_poll_order_is_not_capture_order(self):
        s=dict(qpc_frequency=1000,qpc_window=[0,1000],frames=self.frames,arm="marker",
               reads=list(reversed(self.reads)),gpu=[],media=[],skips=0,timeouts=0)
        self.assertTrue(report(s,self.returns)["ordered_ids"])
        s["reads"][3][-1]=0
        with self.assertRaisesRegex(ValueError,"marker"):
            report(s,self.returns)

    def test_source_frame_advancement_and_lost_events(self):
        returns=[t+.009 for t in self.returns]
        target=[dict(row,present_start_qpc=i*100+3,until_displayed_ms="5")
                for i,row in enumerate(self.rows)]
        overlay=[dict(row,until_displayed_ms="120") for row in self.rows]
        def pair():
            return correlate(self.frames,self.reads,overlay,returns,(0,1000),1000,target)
        summary=pair()
        self.assertEqual(summary["source_id_difference"]["p50"],1)
        self.assertEqual(summary["same_base"],0)
        target.pop(4)
        self.assertEqual(pair()["base_join"],"ambiguous")
