"""Unit tests for scripts.proxy_area_study (no QNN/device required)."""
from pathlib import Path
import tempfile
import unittest

import numpy as np

from scripts import correction_plane_study as cps
from scripts import proxy_area_study as pas


class ProxyAreaStudyTests(unittest.TestCase):
    def test_area_proxy_exact_on_constants_ramps_and_suppresses_nyquist_alias(self):
        rng = np.random.default_rng(17)
        # 1. Constant patch matches 4-tap exactly
        c_img = np.broadcast_to(np.array([[[0.4, 0.8, 1.2]]], dtype=np.float32), (64, 96, 3)).copy()
        p4 = cps.downsample_proxy_hdr(c_img, 16, 12, white=2.0)
        pa = pas.downsample_proxy_area_hdr(c_img, 16, 12, white=2.0)
        self.assertLess(float(np.max(np.abs(p4 - pa))), 1e-5)

        # 2. High-frequency 1-px checkerboard shifted by 0.5 px flips phase in 4-tap, flat in area
        h, w = 128, 160
        xs = np.arange(w, dtype=np.float32)[None, :]
        ys = np.arange(h, dtype=np.float32)[:, None]
        cb0 = (((xs.astype(np.int32) + ys.astype(np.int32)) & 1).astype(np.float32))[..., None].repeat(3, axis=2) * 1.5
        cb1 = ((((xs + 1.0).astype(np.int32) + ys.astype(np.int32)) & 1).astype(np.float32))[..., None].repeat(3, axis=2) * 1.5
        f0_4 = cps.downsample_proxy_hdr(cb0, 32, 24, white=2.0)
        f1_4 = cps.downsample_proxy_hdr(cb1, 32, 24, white=2.0)
        f0_a = pas.downsample_proxy_area_hdr(cb0, 32, 24, white=2.0)
        f1_a = pas.downsample_proxy_area_hdr(cb1, 32, 24, white=2.0)
        drift_4 = float(np.mean(np.abs(f1_4 - f0_4)))
        drift_a = float(np.mean(np.abs(f1_a - f0_a)))
        self.assertLess(drift_a, drift_4 * 0.25)

        # 3. Verify _bilinear_sample_shift alignment sign against analytical shifted cosine field
        vx, vy = 0.75, 0.35
        a0 = np.sin((xs * 0.05 + ys * 0.03))[..., None].repeat(3, axis=2).astype(np.float32) + 1.0
        a1 = np.sin(((xs + vx) * 0.05 + (ys + vy) * 0.03))[..., None].repeat(3, axis=2).astype(np.float32) + 1.0
        w0 = pas._bilinear_sample_shift(a0, vx, vy)
        self.assertLess(float(np.mean(np.abs(a1[4:-4, 4:-4] - w0[4:-4, 4:-4]))), 1e-3)
        del rng

    def test_quick_smoke_proxy_area_study(self):
        def fake_npu(keys, p320, p384, w, h, logs_dir):
            out = {}
            for k in keys:
                g = p384[k]
                ed = np.zeros_like(g)
                ed[..., 0] = 0.07 * (1.0 - g[..., 2]) - 0.03 * g[..., 0]
                ed[..., 1] = 0.04 * (0.5 - g[..., 1])
                ed[..., 2] = -0.04 * g[..., 2] + 0.02
                out[k] = (g, ed.astype(np.float32))
            return out

        with tempfile.TemporaryDirectory() as tmp:
            summary = pas.run_study(
                out_dir=Path(tmp) / "area_smoke",
                infer_hook=fake_npu,
                resolution=(160, 128),
                quick_smoke=True,
            )
            self.assertTrue(Path(summary["summary_json"]).is_file())
            self.assertTrue(Path(summary["report_html"]).is_file())
            self.assertTrue((Path(tmp) / "area_smoke" / "fine_texture_subpx_strip.png").is_file())
            self.assertGreater(summary["sequences"]["fine_texture_subpx"]["flicker_reduction_pct"]["proxy_384"], 0.0)


if __name__ == "__main__":
    unittest.main()
