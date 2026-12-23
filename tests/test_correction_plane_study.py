"""Unit tests for scripts.correction_plane_study (no QNN/device required)."""
from pathlib import Path
import tempfile
import unittest

import numpy as np

from scripts import correction_plane_study as cps
from tests.cadence_fixture import synthetic_cadence


class CorrectionPlaneStudyTests(unittest.TestCase):
    def test_reconstruct_hdr_zero_edit_identity_wcg_and_hdr(self):
        rng = np.random.default_rng(7)
        h, w = 24, 32
        base = np.array(
            [
                [-0.25, 2.40, -0.12],
                [-1.50, 15.0, -0.50],
                [0.0, 0.0, 0.0],
                [2.0, 2.0, 2.0],
                [125.0, 90.0, 60.0],
                [0.18, 0.35, 0.62],
            ],
            dtype=np.float32,
        )
        full_base = np.broadcast_to(base[:, None, :], (6, 32, 3)).copy()
        mid_patch = np.broadcast_to(np.array([[[0.18, 0.35, 0.62]]], dtype=np.float32), (8, 32, 3)).copy()
        tail = rng.uniform(-0.1, 4.0, (10, 32, 3)).astype(np.float32)
        full_base = np.concatenate([full_base, mid_patch, tail], axis=0)
        guide = cps.downsample_proxy_hdr(full_base, 16, 12, white=2.0)
        zeros = np.zeros_like(guide)
        out = cps.reconstruct_hdr(full_base, zeros, guide, white=2.0)
        self.assertEqual(float(np.max(np.abs(out - full_base))), 0.0)

        # Positive edit increases uniform mid-patch pixels while JBU isolates sharp neighbors
        edit = np.full_like(guide, 0.08)
        out_ed = cps.reconstruct_hdr(full_base, edit, guide, white=2.0, hud_guard=True)
        self.assertGreater(float(np.mean(out_ed[9, 8] - full_base[9, 8])), 0.05)

    def test_aspect_fit_and_bridge_geometry(self):
        self.assertEqual(cps.aspect_fit(2880, 1800, 320, 192), (307, 192, 6, 0))
        self.assertEqual(cps.aspect_fit(2880, 1800, 384, 224), (358, 224, 13, 0))
        ramp = np.broadcast_to(np.linspace(0.0, 1.0, 320, dtype=np.float32)[None, :, None], (192, 320, 3)).copy()
        up = cps.bridge_upsample(ramp, 320, 192, 384, 224, 2880, 1800)
        self.assertEqual(up.shape, (224, 384, 3))
        self.assertTrue(np.isfinite(up).all())

    def test_encodings_identity_nonnegativity_and_clamping(self):
        white = 2.0
        b = np.array([[[0.4, 0.5, 0.6], [0.8, 0.2, 0.9]]], dtype=np.float32) * white
        r = np.array([[[0.3, 0.7, 0.45], [0.5, 0.4, 0.3]]], dtype=np.float32) * white

        # A, B, D must reconstruct R exactly on static same-base pixels
        for enc in ("A", "B", "D"):
            p, a = cps.encode_plane(b, r, encoding=enc, tol=0.02 * white)
            pf16 = p.astype(np.float16).astype(np.float32)
            af16 = a.astype(np.float16).astype(np.float32)[..., None]
            recon = pf16 + (1.0 - af16) * b
            self.assertLess(float(np.max(np.abs(recon - r))), 0.004 * white)
            if enc == "B":
                self.assertGreaterEqual(float(np.min(p)), 0.0)
                self.assertGreaterEqual(float(np.min(a)), 0.0)
                self.assertLessEqual(float(np.max(a)), 1.0)

        # Luminance-only control L preserves non-negativity and matches target luminance
        p_l, a_l = cps.encode_plane(b, r, encoding="L", tol=0.02 * white)
        self.assertGreaterEqual(float(np.min(p_l)), 0.0)
        self.assertGreaterEqual(float(np.min(a_l)), 0.0)
        self.assertLessEqual(float(np.max(a_l)), 1.0)
        recon_l = p_l + (1.0 - a_l[..., None]) * b
        self.assertLess(float(np.max(np.abs(cps.luminance_rec709(recon_l) - cps.luminance_rec709(r)))), 1e-4)

        # Signed clamping alters darkening residuals on A/D when P < 0
        b_dark = np.array([[[0.2, 0.2, 0.8]]], dtype=np.float32) * white
        r_dark = np.array([[[0.25, 0.25, 0.3]]], dtype=np.float32) * white
        p_d, a_d = cps.encode_plane(b_dark, r_dark, encoding="D", tol=0.02 * white)
        self.assertLess(float(np.min(p_d)), 0.0)
        out_sig = cps.blend_plane_over_live(p_d.astype(np.float16), a_d.astype(np.float16), b_dark, signed_clamped=False)
        out_clp = cps.blend_plane_over_live(p_d.astype(np.float16), a_d.astype(np.float16), b_dark, signed_clamped=True)
        self.assertGreater(float(np.max(np.abs(out_clp - r_dark))), float(np.max(np.abs(out_sig - r_dark))))

        # Verify upsample_plane_to_full + blend_upsampled_over_live matches blend_plane_over_live
        p_up, a_up = cps.upsample_plane_to_full(p_d.astype(np.float16), a_d.astype(np.float16), 3, 1)
        b_wide = np.broadcast_to(b_dark, (1, 3, 3)).copy()
        out_direct = cps.blend_plane_over_live(p_d.astype(np.float16), a_d.astype(np.float16), b_wide, opacity_scale=0.65)
        out_reuse = cps.blend_upsampled_over_live(p_up, a_up, b_wide, opacity_scale=0.65)
        self.assertEqual(float(np.max(np.abs(out_direct - out_reuse))), 0.0)

        # Verify warp_dx_full=-dx aligns a feature shifted left by dx (u = x + dx)
        pw = 32
        dx = 6.0
        xs = np.arange(pw, dtype=np.float32)
        p0 = (0.1 * np.exp(-((xs - 18.0) / 3.0) ** 2))[None, :, None].repeat(3, axis=2).astype(np.float16)
        a0 = np.zeros((1, pw), dtype=np.float16)
        p_warped, _ = cps.upsample_plane_to_full(p0, a0, pw, 1, warp_dx_full=-dx, clear_oob=True)
        expected_left = (0.1 * np.exp(-(((xs + dx) - 18.0) / 3.0) ** 2))[None, :, None].repeat(3, axis=2)
        self.assertLess(float(np.max(np.abs(p_warped[:, : pw - 8] - expected_left[:, : pw - 8]))), 1e-4)
        p_wrong, _ = cps.upsample_plane_to_full(p0, a0, pw, 1, warp_dx_full=dx, clear_oob=True)
        self.assertGreater(float(np.max(np.abs(p_wrong[:, : pw - 8] - expected_left[:, : pw - 8]))), 0.05)

    def test_encoding_stress_and_recorded_csv_and_quick_smoke(self):
        stress = cps.run_encoding_stress_matrix()
        self.assertIn("signed_preserved", stress["matrix"])
        self.assertIn("signed_clamped", stress["matrix"])
        self.assertEqual(stress["matrix"]["signed_preserved"]["B"]["t=0.020w"], stress["matrix"]["signed_clamped"]["B"]["t=0.020w"])
        pd_a = stress["matrix"]["signed_preserved"]["A"]["t=0.000w"]["cases"]["pure_darken"]
        pd_d = stress["matrix"]["signed_preserved"]["D"]["t=0.020w"]["cases"]["pure_darken"]
        self.assertLess(abs(pd_d["dark_obj"]["worst_crush"]), abs(pd_a["dark_obj"]["worst_crush"]))
        self.assertLess(abs(pd_a["hdr_obj"]["worst_crush"]), abs(pd_d["hdr_obj"]["worst_crush"]))

        def fake_npu(keys, p320, p384, w, h, logs_dir):
            out = {}
            for k in keys:
                g = p384[k]
                # Synthetic edge-aware directional edit
                ed = np.zeros_like(g)
                ed[..., 0] = 0.08 * (1.0 - g[..., 2]) - 0.04 * g[..., 0]
                ed[..., 1] = 0.03 * (0.5 - g[..., 1])
                ed[..., 2] = -0.05 * g[..., 2] + 0.04
                out[k] = (g, ed.astype(np.float32))
            return out

        with tempfile.TemporaryDirectory() as tmp, synthetic_cadence(tmp):
            rows = cps.load_recorded_cadence(count=12)
            self.assertEqual(len(rows), 12)
            self.assertEqual(rows[0], {"between_presents_ms": 40, "until_displayed_ms": 72})
            summary = cps.run_study(
                out_dir=Path(tmp) / "smoke",
                infer_hook=fake_npu,
                resolution=(160, 128),
                quick_smoke=True,
            )
            self.assertEqual(summary["reconstruct_zero_edit_identity_diff"], 0.0)
            self.assertTrue(Path(summary["report_html"]).is_file())
            self.assertTrue(Path(summary["summary_json"]).is_file())
            self.assertTrue((Path(tmp) / "smoke" / "clip4_encoding_stress_grid.png").is_file())
            self.assertIn("full_D_b0_c100_none_signed", summary["steady_motion"]["configs"])
            self.assertIn("low_D_b0_c100_none_signed_warp", summary["steady_motion"]["configs"])
            cont = summary["irregular_flicker"]["policies"]["held_plane_contended"]
            self.assertEqual(len(cont["latched_sources"]), 8)
            self.assertGreater(cont["mean_lag_frames"], 0.5)
            self.assertTrue(any(s < i for i, s in enumerate(cont["latched_sources"])))


if __name__ == "__main__":
    unittest.main()
