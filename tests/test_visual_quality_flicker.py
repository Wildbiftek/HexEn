"""Unit tests for the Visual Quality & Async Anti-Detachment Flicker Pass.

Covers:
  - Launcher CLI parsing & forwarding for --surface-lock, --white-point,
    --temporal-reprojection/--no-temporal-reprojection, --pass1-slipstream/--no-pass1-slipstream,
    --nr-tone, --nr-structure, and --nr-style.
  - Native UI & persistence symbols (CycleWhitePoint, CycleSurfaceLock, Paper white,
    WhitePointAnchorTracker, surface_lock, white_point_mode, white_point_pct).
  - scripts/probe_nr_conditioning.py helper math and live silicon probe artifact validation
    when present locally.
"""
from __future__ import annotations

import json
from pathlib import Path
import subprocess
import sys
import unittest
from unittest.mock import patch

import numpy as np

from scripts import probe_nr_conditioning as probe_cond
from scripts import run_universal_overlay as launcher

ROOT = Path(__file__).resolve().parent.parent
NATIVE_DIR = ROOT / "native"


class TestVisualQualityFlickerPass(unittest.TestCase):
    def test_native_symbols_and_defaults(self) -> None:
        panel_hpp = (NATIVE_DIR / "unified_overlay_panel.hpp").read_text(encoding="utf-8")
        for sym in (
            "CycleWhitePoint",
            "CycleSurfaceLock",
            "effective_white_point_pct",
            "Paper white",
            "White point",
            "Surface lock",
            "Lock: Balanced",
            "Lock: Strict",
            "WP: Auto (",
        ):
            self.assertIn(sym, panel_hpp, f"Missing symbol {sym!r} in unified_overlay_panel.hpp")

        extras_hpp = (NATIVE_DIR / "overlay_extras.hpp").read_text(encoding="utf-8")
        for sym in (
            "enum class WhitePointMode",
            "struct WhitePointConfig",
            "struct WhitePointAnchorTracker",
            "int surface_lock = 1;",
            "int white_point_mode = 1;",
            "int white_point_pct = 100;",
            '"surface_lock"',
            '"white_point_mode"',
            '"white_point_pct"',
            "bool local_motion = true;",
            "int fit_streak = 0;",
            "cooldown_frames = 90;",
        ):
            self.assertIn(sym, extras_hpp, f"Missing symbol {sym!r} in overlay_extras.hpp")

        post_view_hpp = (NATIVE_DIR / "overlay_post_view.hpp").read_text(encoding="utf-8")
        self.assertIn("int surface_lock = 0;", post_view_hpp)

        eng_hpp = (NATIVE_DIR / "universal_teacher_engine.hpp").read_text(encoding="utf-8")
        for sym in (
            "set_white_point_scale",
            "set_nr_conditioning",
            "white_point_edit_f32",
            "white_point_edit_scalar",
            "Chroma Detachment Lock",
            "r_best",
        ):
            self.assertIn(sym, eng_hpp, f"Missing symbol {sym!r} in universal_teacher_engine.hpp")

        lm_hpp = (NATIVE_DIR / "local_motion.hpp").read_text(encoding="utf-8")
        for sym in (
            "sample_tile_cost",
            "struct TileVec",
            "Sub-pixel residual refinement around (0,0)",
            "3x3 valid-neighbor consensus",
        ):
            self.assertIn(sym, lm_hpp, f"Missing symbol {sym!r} in local_motion.hpp")

        ov_cpp = (NATIVE_DIR / "universal_hexagon_overlay.cpp").read_text(encoding="utf-8")
        for sym in (
            "std::atomic<bool> pass1_slipstream{false};",
            "bool temporal_reprojection = true;",
            "--no-temporal-reprojection",
            "--surface-lock",
            "--white-point",
            "--nr-tone",
            "--nr-structure",
            "--nr-style",
            "float smooth_weight = 1.0f;",
        ):
            self.assertIn(sym, ov_cpp, f"Missing symbol {sym!r} in universal_hexagon_overlay.cpp")

    def test_launcher_cli_help_and_forwarding(self) -> None:
        res = subprocess.run(
            [sys.executable, "-m", "scripts.run_universal_overlay", "--help"],
            cwd=str(ROOT),
            capture_output=True,
            text=True,
            check=True,
        )
        for flag in (
            "--surface-lock",
            "--white-point",
            "--temporal-reprojection",
            "--no-temporal-reprojection",
            "--pass1-slipstream",
            "--no-pass1-slipstream",
            "--nr-tone",
            "--nr-structure",
            "--nr-style",
        ):
            self.assertIn(flag, res.stdout, f"CLI flag {flag!r} missing from --help")

        captured: list[list[str]] = []

        def fake_run_overlay(cmd, cfg_dir, sdk_htp, *args, **kwargs):
            captured.append(list(cmd))
            return 0

        fake_bundle = ROOT / "models" / "dlss5_presetb_unified"
        argv = [
            "run_universal_overlay",
            "--skip-dep-check",
            "--config", str(fake_bundle),
            "--monitor", "0",
            "--surface-lock", "strict",
            "--white-point", "auto",
            "--no-temporal-reprojection",
            "--pass1-slipstream",
            "--nr-tone", "0.85",
            "--nr-structure", "1.10",
            "--nr-style", "0.04",
        ]
        with patch("sys.argv", argv), \
                patch.object(launcher, "build_overlay", return_value=Path("universal_hexagon_overlay.exe")), \
                patch.object(launcher, "_run_overlay", side_effect=fake_run_overlay), \
                patch.object(Path, "exists", return_value=True):
            rc = launcher.main()
        self.assertEqual(rc, 0)
        self.assertEqual(len(captured), 1)
        cmd = captured[0]
        self.assertIn("--surface-lock", cmd)
        self.assertEqual(cmd[cmd.index("--surface-lock") + 1], "strict")
        self.assertIn("--white-point", cmd)
        self.assertEqual(cmd[cmd.index("--white-point") + 1], "auto")
        self.assertIn("--no-temporal-reprojection", cmd)
        self.assertIn("--pass1-slipstream", cmd)
        self.assertEqual(cmd[cmd.index("--nr-tone") + 1], "0.85")
        self.assertEqual(cmd[cmd.index("--nr-structure") + 1], "1.1")
        self.assertEqual(cmd[cmd.index("--nr-style") + 1], "0.04")

    def test_probe_conditioning_helper_math(self) -> None:
        rgb = probe_cond.load_proxy_from_frame(None, 64, 36)
        self.assertEqual(rgb.shape, (36, 64, 3))
        self.assertGreaterEqual(float(rgb.min()), 0.0)
        self.assertLessEqual(float(rgb.max()), 1.0)
        noise = probe_cond.precompute_noise(36, 64, 3108)
        self.assertEqual(noise.shape, (36, 64, 3))
        meta = {
            "grid_w": 64, "grid_h": 36, "field_w": 64, "field_h": 36,
            "in_scale": 1.0 / 16384.0, "in_zp": 32768,
            "lift": np.eye(16, 32, dtype=np.float16),
        }
        q_base = probe_cond.pack_u16_input(rgb, meta, noise, style=0.0, tone=1.0, structure=1.0, white_point=1.0)
        q_wp = probe_cond.pack_u16_input(rgb, meta, noise, style=0.0, tone=1.0, structure=1.0, white_point=1.25)
        self.assertEqual(q_base.shape, (36, 64, 32))
        self.assertEqual(q_base.dtype, np.uint16)
        # White point 1.25 compresses input proxy channels (lanes 4..9) cleanly without changing lane 11/12
        self.assertLess(float(q_wp[..., 4:7].mean()), float(q_base[..., 4:7].mean()))
        self.assertTrue(np.array_equal(q_wp[..., 11:13], q_base[..., 11:13]))

    def test_live_silicon_conditioning_probe_report_if_present(self) -> None:
        rep_path = ROOT / "results" / "probes" / "visual_quality_pass" / "nr_conditioning_probe_returnal.json"
        if not rep_path.is_file():
            self.skipTest("Local live V81 conditioning probe report not present")
        rep = json.loads(rep_path.read_text(encoding="utf-8"))
        for bname, bdata in rep.get("bundles", {}).items():
            if "error" in bdata:
                continue
            cases = bdata["cases"]
            for safe_key in ("neutral", "tone_0.65", "tone_0.85", "tone_1.15", "struct_0.65", "struct_0.85", "struct_1.15"):
                self.assertAlmostEqual(cases[safe_key]["in_sat_lo_pct"], 0.0, places=3, msg=f"{bname} {safe_key}")
                self.assertAlmostEqual(cases[safe_key]["in_sat_hi_pct"], 0.0, places=3, msg=f"{bname} {safe_key}")
                self.assertAlmostEqual(cases[safe_key]["out_sat_lo_pct"], 0.0, places=3, msg=f"{bname} {safe_key}")
                self.assertAlmostEqual(cases[safe_key]["out_sat_hi_pct"], 0.0, places=3, msg=f"{bname} {safe_key}")


if __name__ == "__main__":
    unittest.main()
