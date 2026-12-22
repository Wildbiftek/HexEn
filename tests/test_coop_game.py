"""Policy checks independent of Windows and local game installations."""
import unittest
from scripts.coop_game import TRIALS, check_lease


class CooperativeGame(unittest.TestCase):
    def test_alignment(self):
        row=dict(policy=5,checks=10,hits=8,crossed=0,latch_ms=15,requested_ms=20)
        check_lease(row,"local")
        check_lease(dict(row,requested_ms=50),"local",max_cap=5.0)
        for patch in (dict(hits=11),dict(crossed=1),dict(requested_ms=39),
                      dict(groups=1),dict(checks=0),dict(latch_ms=-1)):
            with self.subTest(patch=patch),self.assertRaises(ValueError):
                check_lease(dict(row,**patch),"local")
        with self.assertRaises(ValueError):
            check_lease(dict(row,requested_ms=51),"local",max_cap=5.0)
        for trial in ("local-cap5","local-idskip","local-uma","local-ring",
                      "local-host-grid","local-slack","local-slipstream","local-p1-combo"):
            self.assertIn(trial,TRIALS)
        active=dict(row,policy=4,frames=50,groups=400,signals=390,waits=350,timeouts=5,crossed=7)
        check_lease(active,"align")
        with self.assertRaises(ValueError):
            check_lease(dict(active,policy=3),"adaptive")

    def test_passive_and_observe(self):
        check_lease({"policy":0},"off")
        row=dict(policy=1,frames=100,groups=800,signals=0,waits=0,timeouts=0,faults=0)
        check_lease(row,"observe")
        for policy,patch in [("observe",dict(frames=0)),("observe",dict(signals=1)),
                             ("off",dict(policy=0)),("limit",dict(policy=2)),
                             ("observe",dict(faults=1))]:
            with self.subTest(policy=policy,patch=patch),self.assertRaises(ValueError):
                check_lease(dict(row,**patch),policy)

    def test_early_exit_and_budget(self):
        row=dict(policy=3,frames=50,groups=50,signals=0,waits=0,timeouts=0,faults=0)
        check_lease(row,"adaptive")
        check_lease(dict(row,signals=49,waits=10,timeouts=3),"adaptive")
        for patch in (dict(signals=51),dict(timeouts=1),dict(waits=-1),dict(policy=2)):
            with self.subTest(patch=patch),self.assertRaises(ValueError):
                check_lease(dict(row,**patch),"adaptive")
