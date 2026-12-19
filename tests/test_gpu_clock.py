import unittest
import ctypes as ct

from scripts.gpu_clock import Node, ExtendedNode, Query, Adapter
from scripts.gpu_clock_report import COLUMNS, MARKERS, join, summarize
from scripts.presentation_modes import readback_args


class ClockTests(unittest.TestCase):
    def setUp(self):
        self.clock = dict(columns=["start","end","low","high","hz","max_hz"],
                          qpc_frequency=1000, period=.05,
                          rows=[[99,100,6,0,310000000,1850000000],
                                [130,131,6,0,1850000000,1850000000]])
        self.m = [[110,111,113,200,201,1000,8,6,0],
                  [130,131,202,289,290,1000,8,6,0]]
        self.ev = [[.013,3,1,2.5,.1,50,2,17,10,2,1],
                   [.102,72,1,71.5,.1,50,2,17,99,2,1]]
        self.data = dict(qpc_frequency=1000,qpc_window=[100,300],
                         live_stages_ms=dict(ring=dict(consumed=2,fallback=0),
                             copy_markers=dict(columns=MARKERS,pid=5,rows=self.m),
                             completion_probe=dict(columns=COLUMNS,events=self.ev)))

    def test_clock_domain_and_dispatch(self):
        scheduler=(1000, {}, {(5,8): [(130.1,199,200,201,True)]})
        a,b=join(self.data,self.clock,scheduler)
        self.assertIsNone(a["packet"])
        self.assertEqual(b["mhz"],310)
        self.assertEqual(b["completion_mhz"],1850)
        self.assertEqual(b["packet"]["dispatch_mhz"],1850)
        self.assertAlmostEqual(b["packet"]["queue_to_dma"],68.9)
        self.assertEqual(b["to_marker_min"],69)
        self.assertEqual(b["to_marker_max"],70.5)
        self.assertEqual(summarize([a,b])["matched_dma"],1)

    def test_missing_is_unknown_and_inconsistent_domain_rejected(self):
        self.m[1][3:5]=[401,402]
        self.clock["rows"].pop()
        rows=join(self.data,self.clock)
        self.assertNotIn("to_marker_min",rows[1])
        self.assertIsNone(rows[1]["completion_mhz"])
        self.assertEqual(summarize(rows)["markers"],0)
        self.m[1][3:6]=[0,0,0]
        self.assertEqual(summarize(join(self.data,self.clock))["markers"],1)

    def test_count_only_presents_inside_queue_interval(self):
        switches=[(100,36,0),(150,37,5),(179,50,0),(180,36,0),(205,37,5)]
        scheduler=(1000, {(5,8):switches}, {(5,8): [(130.1,199,200,201,True)]})
        rows=join(self.data,self.clock,scheduler,[115,130.1,155,178,199,200])
        self.assertEqual(summarize(rows)["presents_while_queued"], {3:1})
        self.assertEqual(summarize(rows)["max_at_dispatch"], 1)
        self.assertEqual(rows[1]["cpu_blocked_ms"],29)
        self.assertEqual(rows[1]["cpu_wake_ms"],1)
        short=join(self.data,self.clock,scheduler,[115,130.1,155])
        self.assertEqual(summarize(short)["presents_while_queued"], {})
        with self.assertRaisesRegex(ValueError,"unordered"):
            join(self.data,self.clock,scheduler,[150,130])

    def test_wrong_adapter_and_ambiguous_packets(self):
        with self.assertRaisesRegex(ValueError,"No matching"):
            join(self.data,self.clock,(1000,{},{
                 (5,8):[(130.1,199,200,201,True),(130.2,199,200,201,True)]}))
        self.m[1][7]=7
        with self.assertRaisesRegex(ValueError,"adapter"):
            join(self.data,self.clock)

    def test_hints_only_in_isolated_capture(self):
        for arm in ("priority_probe2","priority2"):
            self.assertIn("--split-present",readback_args(arm))
            self.assertIn("--capture-priority",readback_args(arm))
        self.assertNotIn("--capture-priority",readback_args("service2"))
        self.assertEqual(set(readback_args("yield2")),set(readback_args("isolated2"))|{"--yield-present"})
        self.assertEqual(set(readback_args("handoff2")),set(readback_args("service2"))|{"--copy-handoff"})
        self.assertEqual(set(readback_args("handoff_probe2")),set(readback_args("meter2"))|{"--copy-handoff"})
        self.assertEqual(set(readback_args("safe_handoff2")),set(readback_args("handoff2"))|{"--guard-handoff"})
        self.assertEqual(set(readback_args("split_handoff2")),set(readback_args("handoff2"))|{"--split-present"})
        self.assertEqual(set(readback_args("slot_handoff2")),set(readback_args("split_handoff2"))|{"--slot-redraw"})

    def test_wddm_abi(self):
        if ct.sizeof(ct.c_void_p)==8:
            self.assertEqual([ct.sizeof(t) for t in (Adapter,Query,Node,ExtendedNode)], [20,24,56,64])
