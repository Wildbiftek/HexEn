import unittest
from scripts.renderer_duel_report import history, pair, power_metrics


class DuelTests(unittest.TestCase):
    def setUp(self):
        t=list(range(0,6000,50))
        self.row=dict(hz=1000,pid=15,start_qpc=0,end_qpc=6000,source_ids=list(range(1,len(t)+1)),
                      source_trace_s=[[(x-12)/1000]*3 for x in t],present_qpc=t,return_qpc=[x+2 for x in t],
                      fence_qpc=[x+2 for x in t],submit_qpc=[x-1 for x in t],drain_ms=[x-10 for x in t])
        self.events=[dict(pid=15,qpc_frequency=1000,present_start_qpc=x+1,swap_chain_index=2,
                          dropped="0",present_mode="8",until_displayed_ms="3") for x in t]

    def test_secondary_chain_not_used(self):
        noise=[dict(e,swap_chain_index=1,present_start_qpc=e["present_start_qpc"]+5) for e in self.events]
        m=history(self.row,self.events+noise)
        self.assertEqual(m["matched"],60)
        self.assertEqual(m["age"]["p50"],16)
        self.assertEqual(m["unique_s"],20)
        self.assertEqual(m["frames"][0]["id"],21)

    def test_unconfirmed_and_conflicting_drops(self):
        self.events[23]["dropped"]="1"
        self.events[29]["dropped"]="1"
        self.row.update(submitted_ids=self.row["source_ids"],seen_ids=[24,30,99]+[0]*117,
                        seen_refresh=[99,0,150]+[0]*117)
        m=history(self.row,self.events)
        self.assertEqual(m["dropped"],2)
        self.assertEqual(m["dxgi_confirmed"]["flagged"],1)
        self.assertEqual(len(m["frames"]),58)
        self.assertEqual(m["submitted_unique_s"],20)
        self.row["seen_ids"][2]=24
        with self.assertRaises(ValueError):
            history(self.row,self.events)

    def test_missing_events_cannot_imply_display(self):
        result = history(self.row, [], submissions_only=True)
        self.assertEqual(result["submitted_unique_s"], 20)
        self.assertNotIn("frames", result)
        self.assertNotIn("display_s", result)
        with self.assertRaises(ValueError):
            history(self.row, [])

    def test_incomplete_or_ambiguous_stream_rejected(self):
        for events in (self.events[40:],self.events+[self.events[36]],
                       self.events+[dict(e,swap_chain_index=3) for e in self.events]):
            with self.assertRaises(ValueError):
                history(self.row,events)
        self.events[42]["until_displayed_ms"]="nan"
        with self.assertRaises(ValueError):
            history(self.row,self.events)

    def test_energy_uses_sensor_span_and_distinct_submissions(self):
        # 30 submitted frames per second including 10 duplicate IDs.
        row = dict(self.row, epoch_offset_ms=10000, end_qpc=9000,
                   source_ids=[i*2//3 for i in range(270)],
                   submit_qpc=[i*1000/30 for i in range(270)])
        samples = [dict(ts=10000+1000*i, ac=True, power_mw=dict(SOC=20000, NPU=3000, GPU=2000))
                   for i in range(9)]
        m = power_metrics(row, samples)
        self.assertEqual(m["power_distinct_submissions"],120)
        self.assertEqual(m["soc_mj_per_submission"],1000)
        samples[3]["ac"] = False
        with self.assertRaises(ValueError):
            power_metrics(row, samples)
        with self.assertRaises(ValueError):
            power_metrics(row, samples[:3]+samples[4:])

    def test_pair_distinct_ids_only(self):
        a=dict(scope=[1],frames=[dict(id=i,age=20) for i in range(40)],
               submissions=[dict(id=i,submit_age=18,fence_age=19) for i in range(60)],
               age={"p95":25},soc_mj_per_submission=400,source_hz=120,submitted_unique_s=50)
        b=dict(a,frames=[dict(id=i,age=19) for i in range(10,60)])
        b["frames"].append(dict(id=23,age=45))
        matched=pair(a,b)
        self.assertEqual(matched["n"],30)
        self.assertEqual(matched["delta_ms"],[-1]*30)
        with self.assertRaises(ValueError):
            pair(a,dict(b,scope=[2]))
        self.assertFalse(pair(a,dict(b,frames=b["frames"][:15]))["passed"])
