"""Unit tests for pure-Vulkan contention reducers, VK_EXT_host_image_copy probe, and Dozen Node 4 diagnostics."""
from __future__ import annotations

import json
from pathlib import Path
import tempfile
import unittest

from scripts import soc_scope
from scripts.async_duel_report import gpu_stages
from scripts.async_schedules import (
    CLOCK_MODES,
    INPUT_LANES,
    PACK_MODES,
    THREE_BUFFERS,
    WGC_TRIALS,
    ZERO_GPU,
    ZERO_TIMED,
    pacing_stats,
)

ROOT = Path(__file__).resolve().parents[1]


class VkContentionTests(unittest.TestCase):
    def test_new_gfx_host_and_timed_modes_registered(self) -> None:
        self.assertEqual(WGC_TRIALS["zero-gfx-host"], ("ring", "tiled", "host"))
        self.assertEqual(WGC_TRIALS["zero-gfx-host-skipsem"], ("ring", "tiled", "host", "skip-ready-sem"))
        self.assertEqual(
            WGC_TRIALS["zero-gfx-host-piggy"],
            ("ring", "tiled", "host", "skip-ready-sem", "piggyback-proxy"),
        )
        self.assertEqual(
            WGC_TRIALS["zero-gfx-host-demand"],
            ("ring", "tiled", "host", "skip-ready-sem", "demand-proxy"),
        )
        for mode in (
            "zero-gfx-host",
            "zero-gfx-host-skipsem",
            "zero-gfx-host-piggy",
            "zero-gfx-host-demand",
            "zero-compute-host-skipsem-time",
            "zero-gfx-host-skipsem-time",
            "zero-gfx-host-piggy-time",
            "zero-gfx-host-demand-time",
        ):
            self.assertIn(mode, ZERO_GPU)
            self.assertIn(mode, THREE_BUFFERS)
            self.assertIn(mode, PACK_MODES)
            if mode.startswith("zero-gfx-"):
                self.assertEqual(INPUT_LANES.get(mode, 0), 0)
            if mode.endswith("-time"):
                self.assertIn(mode, ZERO_TIMED)
                self.assertIn(mode, CLOCK_MODES)

    def test_pacing_stats_validates_piggyback_and_demand_flags(self) -> None:
        base_session = {
            "vk_capture": False,
            "vk_ahead": True,
            "vk_on12": False,
            "vk_zero": True,
            "vk_hint": False,
            "vk_split_input": False,
            "vk_dx_compute": False,
            "vk_ring": True,
            "vk_tiled": True,
            "vk_host": True,
            "vk_skip_ready_sem": True,
            "vk_piggyback_proxy": False,
            "vk_demand_proxy": False,
            "vk_predict_present": False,
            "vk_refresh": False,
            "vk_batch": False,
            "vk_trim": False,
            "vk_smooth": False,
            "vk_admit": False,
            "vk_lane": 0,
            "wgc_buffers": 3,
            "live_stages_ms": {"capture_buffers": 3},
            "hybrid_check": True,
            "hybrid": {
                "vulkan_frames": 10,
                "vk_gate": {"grid_writes": 5, "grid_reuse": 2, "host_ms": 1.1, "grid_upload": 5},
                "vk_direct": {
                    "frames": 10,
                    "released": 10,
                    "imports": 2,
                    "peak": 3,
                    "superseded": 0,
                    "switches": 0,
                    "lanes": [10, 0, 0],
                    "proxy_piggybacked": 7,
                    "proxy_early": 3,
                },
            },
        }
        piggy = {**base_session, "vk_piggyback_proxy": True}
        self.assertIsNone(pacing_stats(piggy, "zero-gfx-host-piggy"))
        demand = {**base_session, "vk_demand_proxy": True}
        self.assertIsNone(pacing_stats(demand, "zero-gfx-host-demand"))

        with self.assertRaises(ValueError):
            pacing_stats(base_session, "zero-gfx-host-piggy")
        with self.assertRaises(ValueError):
            pacing_stats({**piggy, "vk_lane": 2}, "zero-gfx-host-piggy")
        with self.assertRaises(ValueError):
            pacing_stats({**demand, "vk_skip_ready_sem": False}, "zero-gfx-host-demand")

    def test_gpu_stages_supports_piggyback_and_mixed_demand_folding(self) -> None:
        hz = 1000
        calls = [(100 * i + 20, 100 * i + 40) for i in range(4)]
        # Rows alternating early (proxy <= begin) and folded (proxy == draw)
        rows = [
            [1, 15.0, 22.0, 0.001, 15.5, 16.0, 22.5, 23.0],
            [2, 122.0, 122.0, 0.001, 122.2, 122.6, 122.7, 123.5],
            [3, 214.0, 221.0, 0.001, 214.5, 215.0, 221.4, 222.2],
            [4, 323.0, 323.0, 0.001, 323.2, 323.5, 323.6, 324.4],
        ]
        # Strict default must reject folded rows (proxy == draw)
        with self.assertRaises(ValueError):
            gpu_stages(rows, calls, hz, 0, 1000, {})
        # Piggyback (batch=True) must reject early rows (proxy < draw)
        with self.assertRaises(ValueError):
            gpu_stages(rows, calls, hz, 0, 1000, {}, batch=True)
        # Demand (mixed_fold=True) accepts alternating folded + early submissions cleanly
        res = gpu_stages(rows, calls, hz, 0, 1000, {}, mixed_fold=True)
        self.assertEqual(res["samples"], 4)
        self.assertIn("proxy_start", res["ms"])
        self.assertIn("draw_span", res["ms"])
        # Pure folded rows pass batch=True
        folded_rows = [[i + 1, 100 * i + 22.0, 100 * i + 22.0, 0.001, 100 * i + 22.2, 100 * i + 22.6, 100 * i + 22.7, 100 * i + 23.5] for i in range(4)]
        fres = gpu_stages(folded_rows, calls, hz, 0, 1000, {}, batch=True)
        self.assertEqual(fres["samples"], 4)

    def test_vk_contention_report_never_installable_and_tracks_dozen_diag(self) -> None:
        study = {
            "schema": 1,
            "installable": False,
            "platform": {"cpu": "Snapdragon X2 Elite Extreme", "os_build": 28000, "ac": 1, "saver": 0, "primary_hz": 120},
            "native_vk_icd": {
                "device_name": "Qualcomm(R) Adreno(TM) X2-90 GPU",
                "vendor_id": 0x5143,
                "device_id": 909329968,
                "driver_id": 8,
                "driver_name": "Qualcomm Technologies Inc. Adreno Vulkan Driver",
                "driver_version": 2151157760,
                "driver_info": "Driver Build",
                "api_decoded": "1.4.351",
                "device_uuid": [1] * 16,
                "luid": 77423,
                "icd_kind": "native_qualcomm",
            },
            "host_read_idle": {
                "d3d11_external_host_transfer": False,
                "d3d11_external_benchmark": {"supported": False, "vk_result": -1},
                "local_optimal_benchmark": {"supported": True, "exact_parity_diffs": 0, "copy_ms": {"p50": 56.0}},
            },
            "host_read_contended": {"d3d11_external_benchmark": {"supported": False, "vk_result": -1}},
            "dozen_vs_native": {
                "pdh_engines": {
                    "vk-async": {"running_ms": {"eng_0_engtype_3D": 2500.0}, "diagnostic_dozen": False},
                    "vk-dozen-async": {"running_ms": {"eng_4_engtype_Compute": 2550.0}, "diagnostic_dozen": True},
                },
                "paired_summary": {
                    "vk_async_native": {"svc_p95_mean_ms": 10.2, "installable": False},
                    "vk_dozen_async_diag": {"svc_p95_mean_ms": 15.8, "diagnostic_dozen": True, "installable": False},
                },
            },
        }
        with tempfile.TemporaryDirectory() as tmp:
            d = Path(tmp)
            (d / "vk_contention_study.json").write_text(json.dumps(study), encoding="utf-8")
            rep = soc_scope.vk_contention_report(d)
            self.assertEqual(rep["kind"], "vk_contention_report")
            self.assertFalse(rep["installable"])
            self.assertFalse(rep["promotion_allowed"])
            self.assertTrue(rep["synthetic_only"])
            self.assertFalse(rep["d3d11_external_host_transfer"])
            self.assertIn("vk-dozen-async", rep["pdh_engines"])

    def test_native_contracts_for_reducers_and_dozen_diag(self) -> None:
        vk_hdr = (ROOT / "native" / "async_vulkan.hpp").read_text(encoding="utf-8")
        self.assertIn("piggybackProxy", vk_hdr)
        self.assertIn("demandProxy", vk_hdr)
        self.assertIn("proxyNeeded", vk_hdr)
        self.assertIn("proxyPiggybacked", vk_hdr)
        self.assertIn("proxyEarly", vk_hdr)

        lh_hdr = (ROOT / "native" / "live_hybrid.hpp").read_text(encoding="utf-8")
        self.assertIn("proxy_piggybacked", lh_hdr)
        self.assertIn("proxy_early", lh_hdr)

        audit_hdr = (ROOT / "native" / "vk_priority_audit.hpp").read_text(encoding="utf-8")
        self.assertIn("select_dozen_diagnostic_device", audit_hdr)
        self.assertIn("VK_ERROR_OUT_OF_HOST_MEMORY", audit_hdr)


if __name__ == "__main__":
    unittest.main()
