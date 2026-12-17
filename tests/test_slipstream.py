"""Release comparisons must fail closed before reporting a performance win."""
import copy
import unittest

from scripts.slipstream_compare import compare
from scripts.slipstream_ladder import verdict


class SlipstreamTests(unittest.TestCase):
    def test_compare(self):
        item = dict(hashes=["one", "two"], work="g_384", compose=[1.,2.],
                    processing=[30.,31.], qnn=[28.,29.])
        pairs = [{key:{"test":copy.deepcopy(item)} for key in ("source","r9")} for _ in range(2)]
        pairs[0]["source"]["test"]["compose"] = [.8,1.9]
        result = compare(pairs)["test"]
        self.assertEqual(result["compose"]["wins"], 1)
        self.assertEqual(result["processing"]["r9"]["p95"], 31.)
        for key, value in (("hashes", ["new","two"]), ("work","different"),
                           ("processing", [30]), ("qnn",[28,float("nan")])):
            edited = copy.deepcopy(pairs)
            edited[1]["source"]["test"][key] = value
            with self.assertRaises(ValueError):
                compare(edited)

    def test_graph_gates(self):
        presets = [dict(id=str(i), pass1="g_320", pass2="g_384") for i in range(12)]
        stats = {p["id"]:dict(wins=3, reduction_pct=1., control=dict(qnn=dict(p95=4)),
                              trial=dict(qnn=dict(p95=4))) for p in presets}
        spill = {"g_384":[200,200]}
        self.assertEqual(verdict(stats, presets, spill), [])
        spill["g_384"][1] += 1
        stats["5"]["wins"] -= 1
        stats["6"]["trial"]["qnn"]["p95"] += .01
        self.assertEqual(len(verdict(stats, presets, spill)), 3)
        with self.assertRaises(ValueError):
            verdict(stats, presets[:-1], spill)
