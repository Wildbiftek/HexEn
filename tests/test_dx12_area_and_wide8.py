"""Regression tests for DX12 Candidate B area proxy (default on Overlap) and opt-in wide-±8 refineMotion."""
from __future__ import annotations

import copy
from pathlib import Path
import unittest

from scripts.async_duel import COOP_TRIALS
from scripts.async_schedules import DX12_TRIALS
from scripts.presentation_modes import RENDERER_TRIALS, verify_renderer


ROOT = Path(__file__).resolve().parents[1]


def _make_overlap_info(*, area_proxy: bool = True, wide_refine: bool = False) -> dict:
    return {
        "present_queue": 2,
        "wgc_buffers": 2,
        "present_sync_interval": 1,
        "opaque_immediate": False,
        "opaque_flush": False,
        "gpu_above": False,
        "all_slot_waits": True,
        "predictive": True,
        "long_backoff": True,
        "final_shader": False,
        "adaptive_final": False,
        "dx12_area_proxy": area_proxy,
        "dx12_wide_refine": wide_refine,
        "pack_graphics": False,
        "resolve_compute": False,
        "adaptive_proxy": True,
        "capture_clock": True,
        "proxy_prime": False,
        "proxy_stage": False,
        "dx12_schedule": "off",
        "direct_wgc": True,
        "hybrid_early": True,
        "split_proxy": True,
        "compute_proxy": False,
        "hwnd_flip": False,
        "presentation": "DX12",
        "dx12_failed": False,
        "opaque_frames": 24,
        "opaque_fallbacks": 0,
        "effect_rate": "full",
        "config": {"native_mode": True, "hdr_active": True},
        "capture": {"actual": "Window WGC"},
        "counters": {"npu_calls": 10},
        "overall": {"fresh_corrections": 10, "qnn_ms_med": 4.5, "overlay_presents_ok": 24},
        "live_stages_ms": {"admission": {"attached": True, "timeouts": 0}, "capture_buffers": 2},
        "hybrid": {
            "frames": 24,
            "unedited": 0,
            "mapped": 0,
            "offers": 24,
            "gpu_refinements": 24,
            "submitted": 24,
            "direct_inputs": 24,
            "dx12_input_bytes": 0,
            "local_copies": 0,
            "slot_offers": 10,
            "slot_prepared": 10,
            "slot_wakes": 10,
            "slot_checks": 20,
            "dx12_priority": 0,
            "cpu_frames": 0,
            "dx12_frames": 24,
            "isolated_queue": False,
            "capture_clock_ms": [0.1] * 24,
            "balance": {
                "max_hold": 0,
                "extensions": 0,
                "forecasts": 20,
                "hits": 10,
                "pressure": 15,
                "late_slots": 12,
                "withheld": 0,
                "unavailable": 0,
                "graphics": 12,
                "compute": 12,
                "observations": [12, 12],
                "kept": 8,
                "rejected": 2,
                "trials": 10,
                "timeout_exits": 0,
            },
        },
    }


class Dx12AreaAndWide8Tests(unittest.TestCase):
    def test_overlap_promotes_area_proxy_and_keeps_wide8_opt_in(self) -> None:
        overlay_cpp = (ROOT / "native" / "universal_hexagon_overlay.cpp").read_text(encoding="utf-8")
        self.assertIn("default_area_proxy = (st.release_overlap || all_slot_waits) && !resolve_compute;", overlay_cpp)
        self.assertIn("--no-dx12-area-proxy", overlay_cpp)
        self.assertIn("bool dx12_foveate_area = true;", overlay_cpp)
        self.assertIn("--no-dx12-foveate-area", overlay_cpp)
        self.assertIn("dx12_discard = false, dx12_wide_refine = false;", overlay_cpp)

        ship_overlap = RENDERER_TRIALS["dx12-direct-clock-overlap"]
        self.assertNotIn("--dx12-wide-refine", ship_overlap)

        shader_src = (ROOT / "native" / "hybrid_shader.hpp").read_text(encoding="utf-8")
        lab_block = shader_src.split('R"lab(', 1)[1].split(')lab"', 1)[0]
        # Shipping ±4 refineMotion path must remain intact under the default branch.
        for snippet in (
            "for(int i=-1;i<81;i++)",
            "i%9-4,i/9-4",
            "if(i==40) continue;",
        ):
            self.assertIn(snippet, lab_block)

        # scripts/hybrid_study.py dxc_variants relies on unique count == 1 for these 3 anchors.
        for anchor in (
            "float err=dot(abs(now-ref.rgb),float3(1,1,1));",
            "float3 diff=(nativeP-saved.rgb)*7.416198487;",
            "float range=lden2/(lden2+dot(diff,diff));",
        ):
            self.assertEqual(lab_block.count(anchor), 1, f"Expected unique anchor: {anchor}")

    def test_trial_arm_registrations(self) -> None:
        base_overlap = RENDERER_TRIALS["dx12-direct-clock-overlap"]
        self.assertEqual(
            RENDERER_TRIALS["dx12-direct-clock-area-overlap"],
            [*base_overlap, "--dx12-area-proxy"],
        )
        self.assertEqual(
            RENDERER_TRIALS["dx12-direct-clock-4tap-overlap"],
            [*base_overlap, "--no-dx12-area-proxy"],
        )
        self.assertEqual(
            RENDERER_TRIALS["dx12-direct-clock-wide8-overlap"],
            [*base_overlap, "--dx12-wide-refine"],
        )
        self.assertEqual(
            RENDERER_TRIALS["dx12-direct-clock-area-wide8-overlap"],
            [*base_overlap, "--dx12-area-proxy", "--dx12-wide-refine"],
        )

        self.assertEqual(DX12_TRIALS["dx12-area"], ("--dx12-area-proxy",))
        self.assertEqual(DX12_TRIALS["dx12-4tap"], ("--no-dx12-area-proxy",))
        self.assertEqual(DX12_TRIALS["dx12-wide8"], ("--dx12-wide-refine",))
        self.assertEqual(DX12_TRIALS["dx12-area-wide8"], ("--dx12-area-proxy", "--dx12-wide-refine"))

        self.assertEqual(COOP_TRIALS["area"], ("--dx12-area-proxy",))
        self.assertEqual(COOP_TRIALS["4tap"], ("--no-dx12-area-proxy",))
        self.assertEqual(COOP_TRIALS["wide8"], ("--dx12-wide-refine",))
        self.assertEqual(COOP_TRIALS["area-wide8"], ("--dx12-area-proxy", "--dx12-wide-refine"))

    def test_overlap_power_trials_are_independent(self) -> None:
        for suffix, field in (("qos", "display_qos"), ("thermal", "thermal_cadence")):
            arm = f"dx12-direct-clock-{suffix}-overlap"
            self.assertEqual(RENDERER_TRIALS[arm],
                             [*RENDERER_TRIALS["dx12-direct-clock-overlap"], "--" + field.replace("_", "-")])
            info = _make_overlap_info(area_proxy=True, wide_refine=False)
            with self.assertRaises(ValueError):
                verify_renderer(info, arm)
            info[field] = True
            verify_renderer(info, arm)
            info["thermal_cadence"] = info["display_qos"] = True
            with self.assertRaises(ValueError):
                verify_renderer(info, arm)

    def test_verify_renderer_enforces_area_and_wide8_flags(self) -> None:
        cases = (
            ("dx12-direct-clock-overlap", True, False),
            ("dx12-direct-clock-4tap-overlap", False, False),
            ("dx12-direct-clock-area-overlap", True, False),
            ("dx12-direct-clock-wide8-overlap", True, True),
            ("dx12-direct-clock-area-wide8-overlap", True, True),
        )
        for arm, exp_area, exp_wide in cases:
            with self.subTest(arm=arm):
                verify_renderer(_make_overlap_info(area_proxy=exp_area, wide_refine=exp_wide), arm)

                bad_area = copy.deepcopy(_make_overlap_info(area_proxy=not exp_area, wide_refine=exp_wide))
                with self.assertRaises(ValueError):
                    verify_renderer(bad_area, arm)

                bad_wide = copy.deepcopy(_make_overlap_info(area_proxy=exp_area, wide_refine=not exp_wide))
                with self.assertRaises(ValueError):
                    verify_renderer(bad_wide, arm)

        # Legacy fixtures omitting dx12_area_proxy remain accepted on dx12-direct-clock-overlap,
        # whereas explicit area / 4tap trial arms require dx12_area_proxy telemetry.
        legacy_overlap = copy.deepcopy(_make_overlap_info(area_proxy=True, wide_refine=False))
        del legacy_overlap["dx12_area_proxy"]
        verify_renderer(legacy_overlap, "dx12-direct-clock-overlap")
        for strict_arm in ("dx12-direct-clock-area-overlap", "dx12-direct-clock-4tap-overlap", "dx12-direct-clock-area-wide8-overlap"):
            info = copy.deepcopy(legacy_overlap)
            info["dx12_wide_refine"] = strict_arm.endswith("-area-wide8-overlap")
            with self.assertRaises(ValueError):
                verify_renderer(info, strict_arm)

    def test_native_symbols_present(self) -> None:
        shader = (ROOT / "native" / "hybrid_shader.hpp").read_text(encoding="utf-8")
        for sym in ("HEXEN_AREA_PROXY", "void csAreaMid", "float4 areaProxy", "HEXEN_WIDE_REFINE"):
            self.assertIn(sym, shader)

        live = (ROOT / "native" / "live_hybrid.hpp").read_text(encoding="utf-8")
        for sym in ("area_mid", "csAreaMid", "HEXEN_AREA_PROXY", "HEXEN_WIDE_REFINE"):
            self.assertIn(sym, live)

        dx12 = (ROOT / "native" / "dx12_hybrid.hpp").read_text(encoding="utf-8")
        for sym in ("dispatch_area_proxy", "mid_pso", "mid_srv_base"):
            self.assertIn(sym, dx12)

        overlay = (ROOT / "native" / "universal_hexagon_overlay.cpp").read_text(encoding="utf-8")
        for sym in ("--dx12-area-proxy", "--no-dx12-area-proxy", "--dx12-wide-refine", "dx12_area_proxy", "dx12_wide_refine"):
            self.assertIn(sym, overlay)


if __name__ == "__main__":
    unittest.main()
