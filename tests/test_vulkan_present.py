import unittest

from scripts.vulkan_present import compare


class PresentTrialTests(unittest.TestCase):
    def setUp(self):
        self.rows = {}
        for i in range(2):
            for direct in (False, True):
                for groups in (1, 4):
                    host = dict(cooperative=True, chunks=groups, lists_per_batch=32, units_per_batch=32,
                                checksum=32, hz=1000, depth=2, start_qpc=100, end_qpc=6000, batches_per_s=56)
                    self.rows[i,direct,groups] = dict(
                        producer=host, start_qpc=500, end_qpc=5500, hz=1000, depth=1, direct=direct,
                        adapter="fixture", driver_version=12, images=3, live_qualified=False, rate_hz=52,
                        submit_to_present_observed_ms={"p95": 20 if direct and groups==4 else 35})

    def test_two_orders_required_and_never_installable(self):
        result=compare(self.rows, {})
        self.assertFalse(result["installable"])
        self.assertEqual([x["passed"] for x in result["candidates"]], [False,False,True])
        self.rows[1,True,4]["producer"]["batches_per_s"]=47
        self.assertFalse(compare(self.rows, {})["candidates"][-1]["passed"])

    def test_reject_incomplete_evidence(self):
        for key,value in (("checksum",42),("end_qpc",4500),("hz",500),("chunks",1)):
            host=self.rows[1,True,4]["producer"]
            old=host[key]
            host[key]=value
            with self.assertRaises(ValueError):
                compare(self.rows,{})
            host[key]=old
