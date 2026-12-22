import unittest

from scripts.motion_shadow import shadow_stats
from scripts.async_schedules import check_cadence


class MotionShadowTests(unittest.TestCase):
    def setUp(self):
        self.rows=[[0]*13 for _ in range(8)]
        self.session={"vk_shadow":1,"hybrid":{"shadow":self.rows,"gpu_refinements":1}}
        self.rows[0]=[1,12,11,10,6,0,5,4,2,1,1,2,4]

    def test_partition(self):
        self.assertEqual(shadow_stats(self.session,"shadow")["missed"],2)
        for i in (6,7,8,9,10,11):
            with self.subTest(field=i),self.assertRaises(ValueError):
                other=[row[:] for row in self.rows]
                other[0][i]+=1
                shadow_stats(dict(self.session,hybrid={"shadow":other,"gpu_refinements":1}),"shadow")

    def test_missing_frame(self):
        self.session["hybrid"]["gpu_refinements"]=2
        with self.assertRaises(ValueError):
            shadow_stats(self.session,"shadow")

    def test_fallback_or_mixed(self):
        with self.assertRaises(ValueError):
            shadow_stats(self.session,"shadow8")
        with self.assertRaises(ValueError):
            shadow_stats(dict(self.session,vk_shadow=0),"select")
        self.rows[1]=self.rows[0]
        with self.assertRaises(ValueError):
            shadow_stats(self.session,"shadow")

    def test_checked_candidates_and_scratch(self):
        self.rows[0].extend([4,3,1,0,0])
        self.rows[1:]=[[0]*18 for _ in range(7)]
        self.session["vk_shadow"]=3
        self.assertEqual(shadow_stats(self.session,"shadow-tile")["added"],1)
        for at in (13,14,15,16,17):
            with self.subTest(field=at),self.assertRaises(ValueError):
                other=[row[:] for row in self.rows]
                other[0][at]+=2
                shadow_stats(dict(self.session,hybrid={"shadow":other,"gpu_refinements":1}),"shadow-tile")

    def test_rate_requires_deferral_and_single_owner(self):
        session=dict(vk_pickup=False,vk_select=True,effect_rate="half",hybrid={"deferred":3})
        check_cadence(session,"half-shadow")
        for changes in (dict(effect_rate="full"), dict(vk_pickup=True),dict(vk_select=False),
                        dict(hybrid={"deferred":0})):
            with self.assertRaises(ValueError):
                check_cadence(dict(session,**changes),"half-shadow")

    def test_generated_oracles(self):
        self.session["vk_shadow"]=4
        self.session["hybrid"]["gpu_refinements"]=7
        self.rows[0]=[0]*13
        for i in range(1,8):
            self.rows[i][:6]=[1,12,10,0 if i==3 else 10,10 if i==1 else 0,10]
        self.assertEqual(len(shadow_stats(self.session,"shadow-check")),7)
        window=dict(self.session,vk_window=True)
        self.assertEqual(len(shadow_stats(window,"shadow-window-check")),7)
        with self.assertRaises(ValueError):
            shadow_stats(window,"shadow-check")
        self.rows[4][4]=1
        with self.assertRaises(ValueError):
            shadow_stats(self.session,"shadow-check")
