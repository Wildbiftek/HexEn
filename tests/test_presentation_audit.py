import unittest
from scripts.presentation_audit import audit, framewarp_audit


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
        session["hybrid"]["slip"]["layer_calls"]=[20]
        self.assertEqual(score()["layer_fill"],dict(calls=1,confirmed=1))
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
