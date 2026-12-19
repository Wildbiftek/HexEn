"""Weight-free checks for the optional pretrained motion lab."""

import unittest
from pathlib import Path
from tempfile import TemporaryDirectory

import numpy as np

from scripts.bench_flow_ports import challenge, summarize, turn
from scripts.flow_graph import graph
from scripts.tune_npu_strips import read


class PortTests(unittest.TestCase):
    def test_chart_contract(self):
        for frame in (turn(0, 0.025), challenge(2, -0.013, 4)):
            self.assertEqual(frame.shape, (600, 960, 4))
            self.assertEqual(frame.dtype, np.uint8)
            self.assertTrue((frame[:, :, 3] == 255).all())
        self.assertFalse(np.array_equal(turn(1, 0.025), turn(-1, 0.025)))

    def test_replay_uses_source_decision_only(self):
        a = [dict(tag=tag, ms=0.3, mae=1) for tag in ("roll", "translation")]
        b = [
            dict(
                tag=x["tag"],
                htp_ms=2,
                steps=[("enc", 2)],
                roll_ms=0.05,
                model_ms=12,
                native_mae=4 if i == 0 else 0,
                flow_error=0.1,
                warp_diff=0.3,
                native_ms=5,
                native_htp_ms=1.8,
                roll=0.04 if i == 0 else 0,
            )
            for i, x in enumerate(a)
        ]
        b[0]["rotate_mae"] = 2
        result = summarize(a, b, "ifr")["holdout"]
        self.assertEqual(result["selected"], 1)
        self.assertEqual(result["routed"], 2.5)
        self.assertEqual(result["rigid"], 1.5)
        self.assertEqual(result["cpp_ms"], 5)
        self.assertNotIn("cpp_ms", summarize(a, b, "neu")["holdout"])
        with self.assertRaises(ValueError):
            summarize(a, b[::-1], "ifr")
        with self.assertRaises(ValueError):
            summarize(a, b[:1], "ifr")
        b[0]["htp_ms"] = 0
        with self.assertRaises(ValueError):
            summarize(a, b, "ifr")

    def test_static_calibrated_partition(self):
        with TemporaryDirectory() as name:
            root = Path(name)
            stage = root / "unit"
            stage.mkdir()
            w = np.array([0.25, -0.50, 0.5, -1], dtype="<f4")
            w.tofile(stage / "1w.raw")
            np.zeros(4, dtype="<f4").tofile(stage / "1b.raw")
            steps = [
                dict(op="input", src=[], dims=[1, 4, 4, 1], unit=True, peak=1),
                dict(op="conv", src=[0], dims=[1, 4, 4, 4], peak=1, shape=[1, 1, 1, 4], stride=1, pad=0),
                dict(op="shuffle", src=[1], dims=[1, 8, 8, 1], peak=1, output=True),
            ]
            layout = graph(root, "unit", steps)
            self.assertEqual(layout["inputs"][0]["zp"], 0)
            self.assertEqual(layout["outputs"][0]["shape"], [1, 8, 8, 1])
            self.assertEqual(steps[1]["scale"], steps[2]["scale"])
            path = root / "graphs" / "unit"
            np.testing.assert_array_equal(np.fromfile(path / "t1w.bin", "i1"), [127, -127, 127, -127])
            self.assertEqual(read(path / "graph.json")[-1]["type"], "DepthToSpace")
            np.testing.assert_allclose(read(path / "axis_scales.json")["t1w"]["scales"], abs(w) / 127)
