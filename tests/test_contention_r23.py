"""Unit tests for R23 GPU contention probes, Item 1/2/3a/4a contracts."""
from __future__ import annotations

import json
from pathlib import Path
import re
import tempfile
import unittest

from scripts import async_schedules, coop_game, inframe_lab, pace_game

ROOT = Path(__file__).resolve().parent.parent


class ContentionR23Tests(unittest.TestCase):
    def test_d3d12_dyn_priority_header_never_requests_realtime(self) -> None:
        hdr = (ROOT / "native" / "d3d12_dyn_priority.hpp").read_text(encoding="utf-8")
        self.assertIn("3a3c3165-0ee7-4b8e-a0af-6356b4c3bbb9", hdr)
        self.assertIn("0x2u", hdr)
        self.assertIn("60u", hdr)
        self.assertIn("probe_windows_hags", hdr)
        self.assertIn("probe_queue_groupings", hdr)
        self.assertIn("probe_dynamic_priority", hdr)
        self.assertIn("HwSchMode", hdr)
        # Never define enum values or call SetGlobalPriority with SOFT_REALTIME/HARD_REALTIME.
        self.assertIsNone(
            re.search(r"GLOBAL_PRIORITY_(?:SOFT|HARD)_REALTIME\s*=", hdr),
            "Realtime priority enum values must never be defined",
        )
        self.assertIsNone(
            re.search(r"SetGlobalPriority\([^)]*(?:REALTIME|1[89]|[23]\d)", hdr),
            "Realtime priority levels must never be passed to SetGlobalPriority",
        )

    def test_pace_game_off_arm_energy_preserves_window_power_and_hags(self) -> None:
        samples = [
            {"ts": 1000.0, "power_mw": {"SOC": 24000.0, "GPU": 15000.0}, "ac": True},
            {"ts": 2000.0, "power_mw": {"SOC": 25000.0, "GPU": 16000.0}, "ac": True},
            {"ts": 3000.0, "power_mw": {"SOC": 26000.0, "GPU": 17000.0}, "ac": True},
        ]

        class _Sampler:
            def snapshot_samples(self):
                return samples

        with tempfile.TemporaryDirectory() as tmp:
            dest = Path(tmp) / "0-off.json"
            sess = {"qpc_window": [100, 200], "qpc_frequency": 50, "elapsed_s": 2.0, "wall_window_epoch_ms": [1000.0, 3000.0]}
            energy = pace_game.save_energy(dest, sess, _Sampler())
            self.assertEqual(energy["status"], "bypass")
            self.assertEqual(energy["rails"], {})
            self.assertAlmostEqual(energy["window_power"]["SOC"]["mean_w"], 25.0, places=2)
            self.assertAlmostEqual(energy["window_power"]["GPU"]["mean_w"], 16.0, places=2)
            disk = json.loads(dest.with_suffix(".energy.json").read_text(encoding="utf-8"))
            self.assertEqual(disk["status"], "bypass")

        hags = pace_game.hags_registry_state()
        self.assertIn(hags["status"], {"enabled", "disabled", "default_or_unset", "unavailable", "unknown"})

    def test_inframe_item3a_gate_and_non_installable(self) -> None:
        base = {
            "timeouts": 0,
            "frame_interval_ms": {"p95": 20.0},
            "total_gpu_ms": {"p95": 19.9},
        }
        good_inline = {
            "timeouts": 0,
            "frame_interval_ms": {"p95": 21.4},
            "total_gpu_ms": {"p95": 21.3},
            "reconstruct_gpu_ms": {"p95": 0.73},
            "inline_gap_plus_rec_ms": {"p95": 0.78},
        }
        verdict = inframe_lab.evaluate_item3a_gate(base, good_inline)
        self.assertTrue(verdict["go"])
        self.assertFalse(verdict["installable"])
        self.assertAlmostEqual(verdict["added_frame_p95_ms"], 1.4, places=3)

        slow_inline = {
            "timeouts": 0,
            "frame_interval_ms": {"p95": 23.5},
            "total_gpu_ms": {"p95": 22.8},
            "reconstruct_gpu_ms": {"p95": 0.73},
            "inline_gap_plus_rec_ms": {"p95": 0.78},
        }
        self.assertFalse(inframe_lab.evaluate_item3a_gate(base, slow_inline)["go"])

        timeout_inline = {**good_inline, "timeouts": 1}
        self.assertFalse(inframe_lab.evaluate_item3a_gate(base, timeout_inline)["go"])

    def test_dx12_discard_is_opt_in_only(self) -> None:
        dx12_hpp = (ROOT / "native" / "dx12_hybrid.hpp").read_text(encoding="utf-8")
        overlay_cpp = (ROOT / "native" / "universal_hexagon_overlay.cpp").read_text(encoding="utf-8")
        self.assertIn("discard_targets=false", dx12_hpp)
        self.assertIn("bool enable_discard=false", dx12_hpp)
        self.assertIn("dx12_discard=false", overlay_cpp)
        self.assertIn("--dx12-discard", overlay_cpp)
        self.assertIn("dx12-discard", async_schedules.DX12_TRIALS)
        self.assertIn("local-discard", coop_game.TRIALS)


if __name__ == "__main__":
    unittest.main()
