import unittest
from scripts.presentation_audit import audit, framewarp_audit, opportunities


def call(t, frame, shown, refresh, epoch=1):
    return [epoch, t, t+5, 0, 0, frame, 0, shown, refresh, 0, 0, 0]


def event(t, drop=True, chain=1):
    return dict(pid="7", qpc_frequency="1000", present_start_qpc=str(t),
                swap_chain_index=str(chain), dropped=str(int(drop)))


class PresentationAuditTests(unittest.TestCase):
    def setUp(self):
        self.session = dict(qpc_frequency=1000,
                            presentation_samples=[call(10, 1, 0, 0), call(20, 2, 1, 100),
                                                  call(30, 3, 1, 100), call(40, 4, 3, 114)],
                            display_samples=[[1, 32, 0, 2, 111, 0]])

    def test_depth_cutoff_uses_bracketing_ticks_and_bound_ids(self):
        slip=dict(calls=[],depth_tags=[[0,108]])
        rows=[[105,0,12,0,"motion"],[145,0,0,-1,"power"]]
        ticks=[call(105,1,0,0),call(145,2,1,100)]
        ticks[0][9:11]=100,100
        ticks[1][9:11]=104,140
        session=dict(warp_depth=True,overlay_hides=0,qpc_frequency=1200,
                     presentation_samples=ticks,hybrid=dict(api_calls=[[105,110],[145,150]],
                                                          slip=slip,opportunities=rows))
        seen={105:(1,1,100),145:(1,2,104)}
        def get():
            return opportunities(session,seen,(100,160))["depth"]
        self.assertEqual(get()["early"],{"motion":1})
        self.assertFalse(get()["early_three_live"])
        rows[:0]=[[101,0,0,0,"motion"],[103,0,0,0,"motion"]]
        session["hybrid"]["api_calls"][:0]=[[101,102],[103,104]]
        slip["depth_tags"]=[[2,108]]
        self.assertEqual(get()["early_three_live"],{"motion":1})
        rows[0][3]=-1
        self.assertFalse(get()["early_three_live"])
        del rows[:2]
        del session["hybrid"]["api_calls"][:2]
        slip["depth_tags"]=[[0,109]]
        self.assertEqual(get()["late"],{"motion":1})
        ticks[0][10]=0
        self.assertEqual(get()["unknown"],{"motion":1})
        for other in ((2,2,104),(1,3,104),(1,2,105)):
            seen[145]=other
            self.assertFalse(get()["four_tick"])
        for bad in ([[0,109],[0,110]],[[0,0]],[[1,111]],[[2,111]]):
            slip["depth_tags"]=bad
            with self.assertRaises(ValueError):
                get()

    def test_opportunities_require_bound_neighboring_real_displays(self):
        rows = [[10,0,12,-1,"pressure"], [30,40,11,10,"submitted"], [50,0,-1,-1,"power"]]
        session = dict(hybrid=dict(api_calls=[[10,15],[30,35],[50,55]],
                                   slip=dict(calls=[[40,45]]), opportunities=rows))
        seen = {10:(1,7,100),30:(1,8,104),40:(1,9,106)}
        result = opportunities(session, seen, (10,60))
        self.assertEqual(result["empty_four_tick"], {"pressure":1})
        self.assertEqual(result["shadow_supported"], {"pressure":1,"submitted":1})
        self.assertEqual(result["live_supported"], {"submitted":1})
        self.assertEqual((result["unmapped"],result["confirmed"]), (1,1))
        slip=session["hybrid"]["slip"]
        slip["lens_indices"]=[0]
        self.assertEqual(opportunities(session,seen,(10,60))["perspective_empty"],{"pressure":1})
        for bad in ([0,0],[2],[-1],[3]):
            slip["lens_indices"]=bad
            with self.assertRaises(ValueError):
                opportunities(session,seen,(10,60))
        slip["lens_indices"]=[]
        for other in ((2,8,104), (1,9,104), (1,8,105)):
            seen[30] = other
            self.assertFalse(opportunities(session, seen, (10,60))["empty_four_tick"])
        del seen[30]
        self.assertFalse(opportunities(session, seen, (10,60))["empty_four_tick"])
        for bad in ([30,41,11,10,"submitted"], [30,40,11,9,"submitted"], [10,40,11,10,"submitted"]):
            rows[1] = bad
            with self.assertRaises(ValueError):
                opportunities(session, seen, (10,60))

    def test_display_after_window_and_mixed_chains(self):
        # Ignore an unrelated UI chain. A display can arrive after our last submission.
        result = audit(self.session, [event(33), event(24, False), event(18, chain=2), event(11)], (10, 40))
        self.assertEqual(result["pm_joined"], 3)
        self.assertEqual(result["dropped_but_confirmed"], 2)
        self.assertEqual(result["confirmed"], 3)
        self.assertEqual(result["adjacent_gaps_refreshes"], {11: 1, 3: 1})
        self.assertEqual(result["long_gaps"], [dict(epoch=1, frame=2, refreshes=11,
                                                   next_refreshes=3, submit_gap_ms=10)])

    def test_no_invented_gaps_or_drops(self):
        self.session["display_samples"][0][2] = -1
        result = audit(self.session, [event(10), event(10, False), event(21)], (10, 45))
        self.assertEqual(result["unresolved"], 2)
        self.assertEqual(result["media_errors"], {"-1": 1})
        self.assertEqual(result["adjacent_gaps_refreshes"], {})
        self.assertEqual(result["ambiguous"], 1)
        self.assertEqual(result["dropped_but_confirmed"], 0)

    def test_framewarp_secondary_evidence_requires_complete_ids(self):
        session = dict(self.session, overlay_hides=0,
                       hybrid=dict(api_calls=[[10,15],[30,35]], slip=dict(calls=[[20,25]])))
        session["display_samples"] = [[1,32,0,2,102,0]]
        session["presentation_samples"][-1][8] = 104
        rows = [event(11,False),dict(event(21),present_mode="3"),event(31,False)]
        def score():
            return framewarp_audit(session,rows,(10,40))
        report = score()
        self.assertEqual(report["fill"]["flagged_confirmed"],1)
        self.assertNotIn("layer_fill",report)
        session["hybrid"]["slip"].update(retry_matches=1,retry_calls=[20])
        self.assertEqual(score()["retry_fill"],dict(calls=1,confirmed=1,pairs={"2+2":1}))
        for invalid in ([10],[20,20],[24]):
            session["hybrid"]["slip"]["retry_calls"]=invalid
            with self.assertRaises(ValueError):
                score()
        session["hybrid"]["slip"]["retry_calls"]=[]
        session["hybrid"]["slip"]["layer_calls"]=[20]
        self.assertEqual(score()["layer_fill"],dict(calls=1,confirmed=1))
        session["warp_perspective"]=True
        session["hybrid"]["slip"].update(lens_calls=[20],lens=[1,1,10,10,0,10,1])
        self.assertEqual(score()["perspective_fill"],dict(calls=1,confirmed=1,pairs={"2+2":1}))
        session["warp_depth"]=True
        session["hybrid"]["slip"].update(depth_calls=[20],live_scaled=[1,10,10,1])
        with self.assertRaises(ValueError):
            score()  # A single display cannot be credited to both estimators.
        session["hybrid"]["slip"].update(lens_calls=[])
        self.assertEqual(score()["depth_fill"],dict(calls=1,confirmed=1,pairs={"2+2":1}))
        session["warp_depth"]=False
        session["warp_perspective"]=False
        for invalid in ([10],[20,20],[24]):
            session["hybrid"]["slip"]["layer_calls"]=invalid
            with self.assertRaises(ValueError):
                score()
        session["hybrid"]["slip"]["layer_calls"]=[]
        self.assertEqual(report["pm_dropped"],1)
        self.assertEqual(report["confirmed_by_flag_mode"],{"3":1})
        self.assertEqual(report["spacing"]["pairs"],{"2+2":1})
        session["overlay_hides"]=1
        self.assertIsNone(score()["spacing"])
        session["overlay_hides"]=0
        rows.pop()
        self.assertIsNone(score()["spacing"])
        rows.append(event(31))
        session["display_samples"].clear()
        self.assertIsNone(score()["spacing"])
        session["hybrid"]["slip"]["calls"].clear()
        with self.assertRaises(ValueError):
            score()

    def test_restart_and_clock_validation(self):
        self.session["presentation_samples"].append(call(60, 1, 0, 0, epoch=2))
        self.assertEqual(audit(self.session, [event(61)], (55, 70))["confirmed"], 0)
        with self.assertRaises(ValueError):
            audit(self.session, [event(12)], (10, 50), pid=8)
        with self.assertRaises(ValueError):
            audit(self.session, [event(12), event(22, chain=2)], (10, 50))
        with self.assertRaises(ValueError):
            audit(self.session, [dict(event(12), qpc_frequency="42")], (10, 50))
