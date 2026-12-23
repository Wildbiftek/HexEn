"""Unit tests for tests/realign_replay.cpp and scripts.realignment_study."""
from pathlib import Path
import tempfile
import unittest

import numpy as np

from scripts import realignment_study as rs
from tests.cadence_fixture import synthetic_cadence


# An emulated Python process can report AMD64 on an ARM64 host.
@unittest.skipUnless(rs.COMPILER.is_file() and rs.COMPILER.name.startswith("aarch64"),
                     "Native Windows ARM64 replay uses NEON and D3D11")
class RealignmentStudyTests(unittest.TestCase):
    def test_cpp_realign_replay_self_test(self):
        info = rs.run_cpp_self_test()
        self.assertEqual(info["status"], "ok")
        self.assertEqual(info["proxy_diffs"], 0)
        self.assertEqual(info["max_same_err"], 0.0)
        self.assertLessEqual(info["age1_cut_p99_ratio"], 1.25)
        ship_mae, w8_mae, w12_mae = info["patch_mae"]
        self.assertLess(w8_mae, ship_mae)
        self.assertLess(w12_mae, ship_mae)

    def test_quick_smoke_realignment_study(self):
        def fake_npu(keys, p320, p384, w, h, logs_dir):
            out = {}
            for k in keys:
                g = p384[k]
                ed = np.zeros_like(g)
                ed[..., 0] = 0.09 * (1.0 - g[..., 2]) - 0.04 * g[..., 0]
                ed[..., 1] = 0.03 * (0.5 - g[..., 1])
                ed[..., 2] = -0.05 * g[..., 2] + 0.04
                out[k] = (g, ed.astype(np.float32))
            return out

        with tempfile.TemporaryDirectory() as tmp, synthetic_cadence(tmp):
            summary = rs.run_study(
                out_dir=Path(tmp) / "realign_smoke",
                infer_hook=fake_npu,
                resolution=(160, 128),
                quick_smoke=True,
            )
            self.assertTrue(Path(summary["summary_json"]).is_file())
            self.assertTrue(Path(summary["report_html"]).is_file())
            self.assertTrue((Path(tmp) / "realign_smoke" / "steady_60fps_age1_2000px_err4x.png").is_file())
            self.assertIn("wide8", summary["gpu_refine_bench"]["arms"])
            fl = summary["flicker_sequences"]
            a1 = fl["seq_clair_age1_best"]["arms"]["shipping"]
            cnt = fl["seq_clair_contended"]["arms"]["shipping"]
            self.assertGreater(cnt["mean_delta_err"], a1["mean_delta_err"])


if __name__ == "__main__":
    unittest.main()
