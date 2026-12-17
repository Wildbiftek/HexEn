"""Ground truth for the procedural motion lab. No models or device required."""
import unittest
from pathlib import Path
import tempfile

try:
    import numpy as np
    from PIL import Image
except ImportError:
    np = None


@unittest.skipIf(np is None, "requires NumPy and Pillow")
class MotionOracle(unittest.TestCase):
    def test_backwards_visibility_and_cuts(self):
        from scripts.neural_history_lab import H, W, scene, textures
        assets = textures()
        y, x = np.mgrid[:H, :W]
        for i in (1, 4, 17, 23, 25):
            prior = scene(i - 1, assets)[0]
            now, ids, dx, visible = scene(i, assets)
            self.assertTrue(visible.any())
            np.testing.assert_array_equal(now[visible], prior[y[visible], (x + dx)[visible]])
            if i in (4, 17):
                self.assertTrue(np.all(dx[ids == 0] > 0))
                self.assertTrue(np.all(dx[ids == 1] < 0))
                self.assertTrue(np.all(dx[ids == 2] == 0))
                self.assertTrue(np.any(~visible & (x + dx < W)))
        for i in (0, 21, 22, 24):
            self.assertFalse(scene(i, assets)[3].any())

    def test_replay_identity_and_private_trace_directory(self):
        from scripts.neural_history_lab import job
        with tempfile.TemporaryDirectory() as directory:
            scratch = Path(directory)
            source = Path("private") / "sample.bgra"
            frames = job("case", [source, source], {"variant": 4}, scratch=scratch)["frames"]
            self.assertEqual([f["source_id"] for f in frames], [1, 2])
            self.assertGreater(frames[1]["source_ms"], frames[0]["source_ms"])
            for frame in frames:
                self.assertEqual(Path(frame["trace"]).parent, scratch)
                self.assertEqual(Path(frame["in_bgra"]), source)
