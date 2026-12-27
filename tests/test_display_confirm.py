"""Unit tests for PresentMon display-confirmed accounting & benchmark validity gates."""
from __future__ import annotations

from pathlib import Path
import tempfile
import unittest

from scripts import display_confirm as dc


def _write_csv(path: Path, rows: list[tuple]) -> None:
    header = "pid,qpc_frequency,present_start_qpc,swap_chain_index,between_presents_ms,until_displayed_ms,dropped,present_mode,render_present_ms,in_present_ms\n"
    with path.open("w", encoding="utf-8", newline="") as fh:
        fh.write(header)
        for r in rows:
            fh.write(",".join("" if x is None else str(x) for x in r) + "\n")


class DisplayConfirmTests(unittest.TestCase):
    def test_clean_30_to_60_hz_confirmed_fills(self):
        freq = 10_000_000
        pid = 4242
        # 60 evenly spaced displays over 1.0 s (16.667 ms each -> 30 real + 30 confirmed fills)
        rows = []
        base_qpc = 100 * freq
        for i in range(61):
            t = base_qpc + int(round(i * (16.6667 / 1000.0) * freq))
            rows.append((pid, freq, t, 1, 16.6667 if i else "", 8.2, 0, 8, 2.5, 0.2))
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "pm.csv"
            _write_csv(p, rows)
            res = dc.parse_presentmon_csv(
                p,
                pid=pid,
                qpc_window=(base_qpc, base_qpc + 2 * freq),
                qpc_frequency=freq,
                expected_duration_s=1.0,
                expected_real_presents=31,
                submitted_fills=30,
                refresh_period_ms=8.3333,
                source_period_ms=33.3333,
            )
            self.assertEqual(res["status"], "measured")
            self.assertEqual(res["submitted_presents"], 61)
            self.assertEqual(res["confirmed_displayed"], 61)
            self.assertEqual(res["superseded_dropped"], 0)
            self.assertEqual(res["unresolved"], 0)
            self.assertAlmostEqual(res["displayed_fps"], 60.0, delta=0.2)
            fw = res["framewarp_confirmed"]
            self.assertEqual(fw["confirmed_fills_est"], 30)
            self.assertEqual(fw["superseded_fills_est"], 0)
            self.assertEqual(fw["displaced_real_est"], 0)
            self.assertEqual(fw["even_pairs"], 30)
            self.assertEqual(fw["skewed_pairs"], 0)
            self.assertLess(fw["midpoint_error_ms"]["p95"], 0.1)

    def test_superseded_fills_and_skewed_placement_never_counted_as_confirmed(self):
        freq = 10_000_000
        pid = 777
        base_qpc = 50 * freq
        rows = []
        # 20 source intervals (33.33 ms each).
        # First 10 intervals: fill is DROPPED (superseded!) -> only real displays every 33.33 ms.
        # Next 10 intervals: fill displays LATE (25 ms after real, 8.33 ms before next real -> 8.33 ms midpoint error!).
        for i in range(20):
            t_real = base_qpc + int(round(i * 0.0333333 * freq))
            rows.append((pid, freq, t_real, 1, 33.33, 8.0, 0, 8, 2.0, 0.2))
            if i < 10:
                t_fill = t_real + int(round(0.029 * freq))
                rows.append((pid, freq, t_fill, 1, 29.0, None, 1, 8, 3.0, 0.2))
            else:
                t_fill = t_real + int(round(0.025 * freq))
                rows.append((pid, freq, t_fill, 1, 25.0, 8.0, 0, 8, 3.0, 0.2))
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "pm_drop.csv"
            _write_csv(p, rows)
            res = dc.parse_presentmon_csv(
                p,
                pid=pid,
                qpc_window=(base_qpc, base_qpc + 2 * freq),
                qpc_frequency=freq,
                expected_duration_s=0.66,
                expected_real_presents=20,
                submitted_fills=20,
                refresh_period_ms=8.3333,
                source_period_ms=33.3333,
            )
            self.assertEqual(res["submitted_presents"], 40)
            self.assertEqual(res["confirmed_displayed"], 30)
            self.assertEqual(res["superseded_dropped"], 10)
            fw = res["framewarp_confirmed"]
            self.assertEqual(fw["confirmed_fills_est"], 10)
            self.assertEqual(fw["superseded_fills_est"], 10)
            self.assertEqual(fw["confirm_rate_pct"], 50.0)
            self.assertEqual(fw["even_pairs"], 0)
            self.assertGreaterEqual(fw["skewed_pairs"], 9)
            self.assertGreater(fw["midpoint_error_ms"]["p50"], 7.5)

    def test_validity_gates_reject_occluded_missing_power_and_unresolved(self):
        v_ok = dc.evaluate_run_validity(
            expected_presentation="vulkan", dx12_frames=0, vk_frames=300, cpu_frames=0,
            dx12_failed=False, vk_failed=False, vk_faults=0, occluded=0,
            require_power=True, soc_w=24.5, require_presentmon=True,
            pm_summary={"status": "measured", "coverage_ratio": 0.96, "unresolved_pct": 0.0, "confirmed_displayed": 290},
        )
        self.assertEqual(v_ok["status"], "VALID")

        v_inc = dc.evaluate_run_validity(
            expected_presentation="vulkan", dx12_frames=0, vk_frames=300, cpu_frames=0,
            dx12_failed=False, vk_failed=False, vk_faults=0, occluded=4,
            require_power=True, soc_w=None, require_presentmon=True,
            pm_summary={"status": "measured", "coverage_ratio": 0.65, "unresolved_pct": 8.0, "confirmed_displayed": 50},
        )
        self.assertEqual(v_inc["status"], "INCONCLUSIVE")
        self.assertTrue(any("OCCLUDED" in s for s in v_inc["inconclusive"]))
        self.assertTrue(any("MISSING_POWER" in s for s in v_inc["inconclusive"]))
        self.assertTrue(any("LOW_COVERAGE" in s for s in v_inc["inconclusive"]))
        self.assertTrue(any("UNRESOLVED" in s for s in v_inc["inconclusive"]))

        v_fail = dc.evaluate_run_validity(
            expected_presentation="vulkan", dx12_frames=0, vk_frames=10, cpu_frames=20,
            dx12_failed=False, vk_failed=True, vk_faults=1, occluded=0,
        )
        self.assertEqual(v_fail["status"], "FAILED")

    def test_energy_and_display_age_enrichment(self):
        extra = dc.enrich_energy_and_display_age(
            {"soc_w": 24.0, "fresh_s": 30.0, "age_p50_ms": 12.0, "age_p95_ms": 18.0},
            {"status": "measured", "displayed_fps": 60.0, "present_to_display_ms": {"p50": 8.2, "p95": 11.4}},
        )
        self.assertAlmostEqual(extra["joules_per_fresh"], 0.8, places=3)
        self.assertAlmostEqual(extra["joules_per_confirmed_display"], 0.4, places=3)
        self.assertAlmostEqual(extra["confirmed_age_p50_ms"], 20.2, places=2)
        self.assertAlmostEqual(extra["confirmed_age_p95_ms"], 29.4, places=2)


if __name__ == "__main__":
    unittest.main()
