"""Unit tests for Preset A 5-resolution parity, high-res graph options, 4K Reference bundles, and Sync checkbox."""
from __future__ import annotations

from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

from scripts import convert_dlss5_weights as conv
from scripts import export_teacher_v35_exact as v35
from scripts import export_teacher_v35_preseta as v35a
from scripts import onboard_dlss5 as onboard
from scripts import run_universal_overlay as launcher
from tests.test_preseta_strips_and_dlbc import _synthetic_c32_block_weights, _synthetic_ranges

ROOT = Path(__file__).resolve().parent.parent


class TestHighResAnd4KRef(unittest.TestCase):
    def test_res_specs_and_profiles_parity_and_ref4k(self) -> None:
        self.assertEqual(conv.RES_SPECS["640"], (640, 360, 640, 360))
        self.assertEqual(conv.RES_SPECS["960"], (960, 540, 960, 540))
        self.assertEqual(conv.RES_SPECS["1280"], (1280, 720, 1280, 720))

        self.assertEqual(conv.PROFILES["unified"]["resolutions"], ["320", "384", "448", "512", "640"])
        self.assertIn("ref4k", conv.PROFILES)
        ref4k = conv.PROFILES["ref4k"]
        self.assertEqual(ref4k["wbits_vit"], 8)
        self.assertTrue(ref4k["include_4k_tiled"])
        self.assertEqual(ref4k["resolutions"], ["512", "640", "960"])
        self.assertEqual(ref4k["resolutions_preseta"], ["384", "512", "640"])

    def test_ref4k_preset_generation_and_tile_ref_schema(self) -> None:
        pb_presets = conv.build_presets_for_graphs(["512", "640", "960"], include_4k_tiled=True)
        pb_by_id = {p["id"]: p for p in pb_presets}
        self.assertGreaterEqual(len(pb_presets), 8)
        self.assertIn("1x_960", pb_by_id)
        self.assertIn("2x_640_960", pb_by_id)
        self.assertIn("1x_4k_ref", pb_by_id)
        self.assertIn("2x_4k_ref", pb_by_id)
        tr_b = pb_by_id["1x_4k_ref"]["tile_ref"]
        self.assertEqual((tr_b["target_w"], tr_b["target_h"]), (3840, 2160))
        self.assertEqual(tr_b["global_graph"], "g_640")
        self.assertEqual(tr_b["tile_graph"], "g_960")
        self.assertAlmostEqual(tr_b["overlap"], 0.25)
        self.assertEqual(tr_b["hf_radius"], 48)
        self.assertFalse(pb_by_id["1x_4k_ref"]["is_2x"])
        self.assertTrue(pb_by_id["2x_4k_ref"]["is_2x"])

        pa_presets = conv.build_presets_for_graphs(["384", "512", "640"], include_4k_tiled=True)
        pa_by_id = {p["id"]: p for p in pa_presets}
        self.assertGreaterEqual(len(pa_presets), 9)
        self.assertIn("1x_4k_ref", pa_by_id)
        self.assertIn("2x_4k_ref", pa_by_id)
        tr_a = pa_by_id["1x_4k_ref"]["tile_ref"]
        self.assertEqual((tr_a["target_w"], tr_a["target_h"]), (3840, 2160))
        self.assertEqual(tr_a["global_graph"], "g_640")
        self.assertEqual(tr_a["tile_graph"], "g_640")
        self.assertAlmostEqual(tr_a["overlap"], 0.20)
        self.assertEqual(tr_a["hf_radius"], 32)

    def test_highres_banded_ffn_and_adaptive_strips_on_c32_block(self) -> None:
        w = _synthetic_c32_block_weights()
        ranges = _synthetic_ranges(0)
        with tempfile.TemporaryDirectory() as td_b, tempfile.TemporaryDirectory() as td_a:
            # Preset B builder: 960x540 with c32_strip_max_win=360 + tail-allowing FFN banding (135 -> exact 4 bands)
            bb = v35.TeacherV35Builder(
                Path(td_b), ranges,
                ffn_u16_blocks=set(), attn_u16_blocks=set(), skip_u8_blocks={0},
                act_map={0: "gelu"}, c32_strip_max_win=360, other_strip_max_win=360,
                c32_ffn_band_h=140,
            )
            xb = bb.add_act("b0_in", [1, 540, 960, 32], role=1)
            bb.add_presetb_block_v35(0, xb, "b0_in", 540, 960, 32, 0, w, role=2)
            w1_b = [n for n in bb.nodes if n["type"] == "Conv2d" and "_w1_c" in n["name"]]
            self.assertEqual(len(w1_b), 4)  # 140+140+140+120 = 540 (tail band allowed!)
            self.assertEqual(len({(n["inputs"][1], n["inputs"][2]) for n in w1_b}), 1)

            # Preset A builder: 640x360 with c32_strip_max_win=384 + highres_c32_ffn_band_h=120
            ba = v35a.TeacherV35PresetABuilder(
                Path(td_a), ranges,
                ffn_u16_blocks={0}, attn_u16_blocks={0}, skip_u8_blocks=set(),
                act_map={0: "sigmul"}, c32_strip_max_win=384, c64_strip_max_win=384,
                highres_c32_ffn_band_h=120,
            )
            xa = ba.add_act("b0_in", [1, 360, 640, 32], role=1)
            ba.add_preseta_block(0, xa, "b0_in", 360, 640, 32, 0, w, role=2)
            w1_a = [n for n in ba.nodes if n["type"] == "Conv2d" and "_w1_c" in n["name"]]
            self.assertEqual(len(w1_a), 3)  # 120*3 = 360
            sc_a = [n for n in ba.nodes if n["type"] == "MatMul" and "_sc" in n["name"]]
            self.assertLessEqual(len(sc_a), 15)  # 45 rows / 4 = 12 balanced strips

    def test_onboard_and_launcher_4k_wiring(self) -> None:
        self.assertIn("unified_4k", launcher.MODEL_CONFIGS)
        self.assertIn("unified_preseta_4k", launcher.MODEL_CONFIGS)

        onboard_src = (ROOT / "scripts" / "onboard_dlss5.py").read_text(encoding="utf-8")
        self.assertIn('"ref4k"', onboard_src)
        self.assertIn("dlss5_presetb_4k_ref", onboard_src)
        self.assertIn("dlss5_preseta_4k_ref", onboard_src)
        # V81 Preset A/B must default to "unified" (5-res parity) while V73 defaults to "fast"
        self.assertIn('default_profile = "fast" if target_is_v73 else "unified"', onboard_src)
        self.assertIn("args.profile or default_profile", onboard_src)

        res = subprocess.run(
            [sys.executable, "-m", "scripts.convert_dlss5_weights", "--help"],
            cwd=str(ROOT),
            capture_output=True,
            text=True,
            check=True,
        )
        self.assertIn("ref4k", res.stdout)
        self.assertIn("960", res.stdout)

        # Ensure discover_existing_bundles runs cleanly
        bundles = onboard.discover_existing_bundles()
        self.assertIsInstance(bundles, list)

    def test_native_sync_checkbox_and_4k_tile_engine_symbols(self) -> None:
        panel_hpp = (ROOT / "native" / "unified_overlay_panel.hpp").read_text(encoding="utf-8")
        for sym in (
            "bool is_tile_ref = false;",
            "find_sync_checkbox_rect",
            "debug_paint_signature",
            "find_deadline_rect",
            'b.kind == BtnKind::ToggleSync ? L"Sync" : L"NPU deadline"',
            'L"Local motion compensation"',
            'DrawTextW(dc, caption,',
            "case BtnKind::DeadlineRate:",
        ):
            self.assertIn(sym, panel_hpp)

        extras_hpp = (
            (ROOT / "native" / "overlay_extras.hpp").read_text(encoding="utf-8")
            + "\n"
            + (ROOT / "native" / "thermal_pacing.hpp").read_text(encoding="utf-8")
        )
        self.assertIn("is_tile_ref", extras_hpp)

        eng_hpp = (ROOT / "native" / "universal_teacher_engine.hpp").read_text(encoding="utf-8")
        for sym in ("CompositorCanvasTag", "box_blur_rgb_separable", "resample_rgb_active_rect"):
            self.assertIn(sym, eng_hpp)

        ov_cpp = (ROOT / "native" / "universal_hexagon_overlay.cpp").read_text(encoding="utf-8")
        for sym in (
            "run_tiled_4k_ref_sync",
            "Preset B 4K",
            "Preset A 4K",
            "v35_4k_ref_ladder",
            "v35_preseta_4k_ref_ladder",
            "f9_sync_checkbox_and_4k_ref",
            "last_sync_out_gidx",
        ):
            self.assertIn(sym, ov_cpp)


if __name__ == "__main__":
    unittest.main()
