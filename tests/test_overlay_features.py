"""Unit tests for the 8 HexEn overlay UX & diagnostic features.

Verifies static source wiring, launcher CLI & linker configuration, and (when a
local silicon probe report is present) end-to-end live Hexagon V81 verification
results from ``--test-overlay-features``.
"""
from __future__ import annotations

import json
import io
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

from scripts import run_universal_overlay as launcher

ROOT = Path(__file__).resolve().parent.parent
NATIVE_DIR = ROOT / "native"
SCRIPTS_DIR = ROOT / "scripts"


class TestOverlayFeatures(unittest.TestCase):
    def test_skyrim_fullscreen_hint_uses_display_mode(self):
        with tempfile.TemporaryDirectory() as tmp:
            prefs = Path(tmp) / "SkyrimPrefs.ini"
            self.assertFalse(launcher._skyrim_fullscreen_requested(prefs))
            for mode, borderless, expected in [(1, 1, True), (1, 0, True), (0, 1, False), (0, 0, False)]:
                for encoding in ("utf-8-sig", "utf-16"):
                    raw = (f"[Display]\nbBorderless={borderless}\nbFull Screen = {mode} ; option\n"
                           "; bFull Screen=1\n[Other]\nbFull Screen=1\n").encode(encoding)
                    prefs.write_bytes(raw)
                    self.assertEqual(launcher._skyrim_fullscreen_requested(prefs), expected)
                    self.assertEqual(prefs.read_bytes(), raw)

    def test_list_handles_unicode_titles_on_legacy_console(self):
        window = dict(fullscreen=True, width=2880, height=1800, proc="Example.exe",
                      title="Example\u200b", pid=123)
        with io.TextIOWrapper(io.BytesIO(), encoding="cp1252") as console, \
                patch("sys.stdout", console), patch("sys.argv", ["overlay", "--list"]), \
                patch.object(launcher, "enumerate_windows", return_value=[window]):
            self.assertEqual(launcher.main(), 0)
            console.flush()
            self.assertIn(b"Screen-size", console.buffer.getvalue())
            self.assertIn(b"Example", console.buffer.getvalue())

    def test_headers_and_symbols_present(self) -> None:
        post_view_hpp = (NATIVE_DIR / "overlay_post_view.hpp").read_text(encoding="utf-8")
        for sym in (
            "struct OverlayPostView",
            "apply_hud_guard_row",
            "vmaxv_u8(mx8) <= 205u",
            "render_xray_span",
            "apply_row_neon",
        ):
            self.assertIn(sym, post_view_hpp, f"Missing symbol {sym!r} in overlay_post_view.hpp")

        extras_hpp = (
            (NATIVE_DIR / "overlay_extras.hpp").read_text(encoding="utf-8")
            + "\n"
            + (NATIVE_DIR / "thermal_pacing.hpp").read_text(encoding="utf-8")
        )
        for sym in (
            "write_bgra_png_wic",
            "save_matched_png_trio",
            "load_png_bgra_wic",
            "class NpuPowerMeter",
            r"\\Energy Meter(NPU)\\Power",
            r"\\Energy Meter(SOC)\\Power",
            "class AutoPresetGovernor",
            "struct AppProfileEntry",
            "resolve_hwnd_exe_lower",
        ):
            self.assertIn(sym, extras_hpp, f"Missing symbol {sym!r} in overlay_extras.hpp")

        panel_hpp = (NATIVE_DIR / "unified_overlay_panel.hpp").read_text(encoding="utf-8")
        for sym in (
            "set_mini_mode",
            "ToggleMini",
            "ToggleAuto",
            "ToggleHudGuard",
            "CycleXray",
            "SnapPng",
            "PinApp",
            "Split: Cursor",
            "Split: Loupe",
            "WM_NCLBUTTONDBLCLK",
            "on_visible_tick",
        ):
            self.assertIn(sym, panel_hpp, f"Missing symbol {sym!r} in unified_overlay_panel.hpp")

        engine_hpp = (NATIVE_DIR / "universal_teacher_engine.hpp").read_text(encoding="utf-8")
        self.assertIn('#include "overlay_post_view.hpp"', engine_hpp)
        self.assertIn("post_view->apply_row_neon", engine_hpp)

        overlay_cpp = (NATIVE_DIR / "universal_hexagon_overlay.cpp").read_text(encoding="utf-8")
        for sym in (
            '#include "overlay_extras.hpp"',
            "HK_SNAPSHOT",
            "HK_MINI_PANEL",
            "HK_HUD_GUARD",
            "HK_AUTO_PRESET",
            "HK_XRAY_CYCLE",
            "sync_active_app_profile",
            "toggle_pin_current_app",
            "run_test_overlay_features",
            "--test-overlay-features",
            "--mini-panel",
            "--hud-guard",
            "--auto-preset",
            "--xray",
            "--snapshot-dir",
        ):
            self.assertIn(sym, overlay_cpp, f"Missing symbol {sym!r} in universal_hexagon_overlay.cpp")

    def test_launcher_sources_libs_and_cli_help(self) -> None:
        launcher_src = (SCRIPTS_DIR / "run_universal_overlay.py").read_text(encoding="utf-8")
        for token in (
            "overlay_post_view.hpp",
            "overlay_extras.hpp",
            "-lwindowscodecs",
            "-lpdh",
            "-luuid",
            '"cursor"',
            '"loupe"',
            "--mini-panel",
            "--hud-guard",
            "--auto-preset",
            "--xray",
            "--snapshot-dir",
        ):
            self.assertIn(token, launcher_src, f"Missing token {token!r} in run_universal_overlay.py")

        res = subprocess.run(
            [sys.executable, "-m", "scripts.run_universal_overlay", "--help"],
            cwd=str(ROOT),
            capture_output=True,
            text=True,
            check=True,
        )
        help_txt = res.stdout
        for flag in (
            "--mini-panel",
            "--hud-guard",
            "--no-hud-guard",
            "--auto-preset",
            "--no-auto-preset",
            "--xray",
            "--snapshot-dir",
            "cursor",
            "loupe",
        ):
            self.assertIn(flag, help_txt, f"CLI flag {flag!r} missing from --help output")

    def test_live_silicon_feature_report_if_present(self) -> None:
        report_path = ROOT / "results" / "probes" / "overlay_features_test" / "report.json"
        if not report_path.is_file():
            self.skipTest("Local live silicon feature report not generated in clean checkout")
        rep = json.loads(report_path.read_text(encoding="utf-8"))
        self.assertTrue(rep.get("all_checks_passed"), f"Overlay feature check failed: {rep}")
        self.assertEqual(rep.get("default_postview_zero_diff_bytes"), 0)
        for key in (
            "f1_snapshot_png_trio",
            "f2_app_profiles",
            "f3_mini_pill_ui",
            "f4_hud_guard",
            "f5_auto_preset_governor",
            "f6_xray_views",
            "f7_cursor_wipe_and_loupe",
            "f8_tops_and_pdh_power",
            "f9_sync_checkbox_and_4k_ref",
        ):
            self.assertTrue(rep[key]["ok"], f"Feature check {key} did not pass: {rep[key]}")
        self.assertTrue(rep["f9_sync_checkbox_and_4k_ref"]["sync_checkbox_ok"])
        self.assertTrue(rep["f9_sync_checkbox_and_4k_ref"]["governor_skips_tile_ref"])
        self.assertTrue(rep["f9_sync_checkbox_and_4k_ref"]["tile_ref_ok"])
        self.assertEqual(rep["f3_mini_pill_ui"]["mini_size"], [244, 28])
        self.assertEqual(rep["f3_mini_pill_ui"]["hidden_pdh_polls"], 0)
        self.assertEqual(rep["f3_mini_pill_ui"]["hidden_timer_ticks"], 0)
        self.assertEqual(rep["f4_hud_guard"]["dark_midtone_diff_bytes"], 0)
        self.assertGreater(rep["f8_tops_and_pdh_power"]["active_tops"], 0.5)
        self.assertGreater(rep["f8_tops_and_pdh_power"]["npu_watts"], 0.05)
        self.assertGreater(rep["f8_tops_and_pdh_power"]["soc_watts"], 0.5)


if __name__ == "__main__":
    unittest.main()
