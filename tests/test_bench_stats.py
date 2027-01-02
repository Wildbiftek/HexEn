"""Regression tests for scripts/bench_stats.py promotion gates (r41 Step 0).

Covers Section 3.1 (stationary-tile, moving-tile, overall-tile, simultaneous, inconclusive,
insufficient-sample, missing-picture, and missing-region picture gates), Section 3.2 (no silent
shrinking of the mandatory primary denominator + speed-only vs picture-required schemas), and
Section 3.3 (min paired block coverage enforcement).
"""
from __future__ import annotations

import unittest

from scripts import bench_stats as bs


def _make_full_rows(
    n_blocks: int = 6,
    *,
    fresh_s: float = 30.0,
    confirmed_age_p95_ms: float = 110.0,
    age_p95_ms: float = 70.0,
    picture_delay_mean_ms: float | None = 38.0,
    picture_delay_p95_ms: float | None = 62.0,
    gap_p95_ms: float = 42.0,
    confirmed_displayed_fps: float = 45.0,
    game_fps: float = 45.0,
    joules_per_confirmed_display: float = 1.10,
    mme_bad_pct: float | None = 6.0,
    mme_bad_moving_pct: float | None = 9.0,
    mme_bad_still_pct: float | None = 0.12,
    jitter: float = 0.01,
    valid: bool = True,
) -> list[dict]:
    rows = []
    for i in range(n_blocks):
        s = jitter if (i % 2 == 0) else -jitter
        row = {
            "block": i + 1,
            "fresh_s": fresh_s + s,
            "confirmed_age_p95_ms": confirmed_age_p95_ms + s,
            "age_p95_ms": age_p95_ms + s,
            "gap_p95_ms": gap_p95_ms + s,
            "confirmed_displayed_fps": confirmed_displayed_fps + s,
            "game_fps": game_fps + s,
            "joules_per_confirmed_display": joules_per_confirmed_display + s * 0.01,
            "validity": {"status": "VALID" if valid else "FAILED"},
        }
        if picture_delay_mean_ms is not None:
            row["picture_delay_mean_ms"] = picture_delay_mean_ms + s
        if picture_delay_p95_ms is not None:
            row["picture_delay_p95_ms"] = picture_delay_p95_ms + s
        if mme_bad_pct is not None:
            row["mme_bad_pct"] = mme_bad_pct + s
        if mme_bad_moving_pct is not None:
            row["mme_bad_moving_pct"] = mme_bad_moving_pct + s
        if mme_bad_still_pct is not None:
            row["mme_bad_still_pct"] = mme_bad_still_pct + s * 0.1
        rows.append(row)
    return rows


class TestBenchStatsPromotionGate(unittest.TestCase):
    def test_stationary_only_regression_blocks_promotion(self):
        base = _make_full_rows(mme_bad_pct=15.0, mme_bad_moving_pct=20.0, mme_bad_still_pct=0.11)
        # Moving & overall IMPROVE dramatically, but stationary rises by +0.31 pp (> 0.10 pp limit)!
        cand = _make_full_rows(mme_bad_pct=10.0, mme_bad_moving_pct=12.0, mme_bad_still_pct=0.42)

        for req_pic in (False, True):
            comp = bs.paired_comparison(base, cand, mode="async", require_picture=req_pic)
            self.assertEqual(comp["metrics"]["mme_bad_pct"]["verdict"], "IMPROVED")
            self.assertEqual(comp["metrics"]["mme_bad_moving_pct"]["verdict"], "IMPROVED")
            self.assertEqual(comp["metrics"]["mme_bad_still_pct"]["verdict"], "REGRESSED")
            self.assertEqual(comp["picture_still_verdict"], "REGRESSED")
            self.assertIn("mme_bad_still_pct", comp["picture_regressions"])
            self.assertTrue(comp["picture_regressed"])
            self.assertEqual(comp["picture_gate_verdict"], "REGRESSED")
            self.assertFalse(comp["all_primary_passed"])
            tbl = bs.format_comparison_table("base", "cand", comp)
            self.assertIn("mme_bad_still_pct REGRESSED", tbl)
            self.assertIn("PRIMARY GATE: FAIL (REGRESSED)", tbl)

    def test_moving_only_regression_blocks_promotion(self):
        base = _make_full_rows(mme_bad_pct=8.0, mme_bad_moving_pct=10.0, mme_bad_still_pct=0.12)
        cand = _make_full_rows(mme_bad_pct=8.1, mme_bad_moving_pct=12.5, mme_bad_still_pct=0.10)
        comp = bs.paired_comparison(base, cand, mode="async", require_picture=True)
        self.assertEqual(comp["metrics"]["mme_bad_moving_pct"]["verdict"], "REGRESSED")
        self.assertTrue(comp["picture_regressed"])
        self.assertEqual(comp["picture_regressions"], ["mme_bad_moving_pct"])
        self.assertFalse(comp["all_primary_passed"])

    def test_overall_only_regression_blocks_promotion(self):
        base = _make_full_rows(mme_bad_pct=5.0, mme_bad_moving_pct=14.0, mme_bad_still_pct=0.12)
        cand = _make_full_rows(mme_bad_pct=6.5, mme_bad_moving_pct=11.0, mme_bad_still_pct=0.10)
        comp = bs.paired_comparison(base, cand, mode="async", require_picture=True)
        self.assertEqual(comp["metrics"]["mme_bad_pct"]["verdict"], "REGRESSED")
        self.assertEqual(comp["metrics"]["mme_bad_moving_pct"]["verdict"], "IMPROVED")
        self.assertEqual(comp["metrics"]["mme_bad_still_pct"]["verdict"], "IMPROVED")
        self.assertTrue(comp["picture_regressed"])
        self.assertFalse(comp["all_primary_passed"])

    def test_multiple_simultaneous_regressions(self):
        base = _make_full_rows(game_fps=45.0, mme_bad_pct=5.0, mme_bad_moving_pct=8.0, mme_bad_still_pct=0.10)
        cand = _make_full_rows(game_fps=40.0, mme_bad_pct=7.5, mme_bad_moving_pct=11.0, mme_bad_still_pct=0.35)
        comp = bs.paired_comparison(base, cand, mode="async", require_picture=True)
        self.assertFalse(comp["all_primary_passed"])
        self.assertEqual(set(comp["picture_regressions"]), set(bs.PICTURE_METRICS))
        self.assertIn("game_fps", comp["regressions"])
        tbl = bs.format_comparison_table("base", "cand", comp)
        self.assertIn("mme_bad_pct REGRESSED", tbl)
        self.assertIn("mme_bad_moving_pct REGRESSED", tbl)
        self.assertIn("mme_bad_still_pct REGRESSED", tbl)

    def test_inconclusive_picture_blocks_when_required(self):
        base = _make_full_rows(mme_bad_still_pct=0.15)
        cand = _make_full_rows(mme_bad_still_pct=0.15)
        # Wide oscillation spanning [-0.10, +0.35] -> exceeds 0.10 pp limit on bad side, crosses 0 -> INCONCLUSIVE.
        deltas = [-0.08, +0.36, -0.04, +0.32, -0.02, +0.26]
        for r, d in zip(cand, deltas):
            r["mme_bad_still_pct"] = 0.15 + d
        comp = bs.paired_comparison(base, cand, mode="async", require_picture=True)
        self.assertEqual(comp["metrics"]["mme_bad_still_pct"]["verdict"], "INCONCLUSIVE")
        self.assertEqual(comp["picture_gate_verdict"], "INCONCLUSIVE")
        self.assertFalse(comp["picture_validated"])
        self.assertFalse(comp["all_primary_passed"])

    def test_insufficient_paired_samples_marks_invalid_and_blocks(self):
        base = _make_full_rows(n_blocks=1)
        cand = _make_full_rows(n_blocks=1)
        comp = bs.paired_comparison(base, cand, mode="async", require_picture=True)
        self.assertFalse(comp["all_primary_passed"])
        self.assertEqual(comp["primary_measured"], 0)
        self.assertEqual(len(comp["primary_invalid"]), len(bs.PRIMARY_METRICS["async"]))
        self.assertEqual(comp["picture_gate_verdict"], "INVALID")
        self.assertIn("INVALID", comp["metrics"]["game_fps"]["verdict"])

    def test_missing_required_picture_metrics_blocks_picture_mode_but_not_speed_mode(self):
        base = _make_full_rows(mme_bad_pct=None, mme_bad_moving_pct=None, mme_bad_still_pct=None)
        cand = _make_full_rows(mme_bad_pct=None, mme_bad_moving_pct=None, mme_bad_still_pct=None)

        # Speed-only experiment: passes speed gate, explicitly marks picture NOT APPLICABLE & picture_validated=False.
        comp_speed = bs.paired_comparison(base, cand, mode="async", experiment_type="speed")
        self.assertTrue(comp_speed["all_primary_passed"])
        self.assertEqual(comp_speed["picture_gate_verdict"], "NOT APPLICABLE")
        self.assertFalse(comp_speed["picture_validated"])
        self.assertEqual(comp_speed["metrics"]["mme_bad_still_pct"]["verdict"], "NOT APPLICABLE")

        # Picture-required experiment: missing picture metrics MUST fail as INVALID!
        comp_pic = bs.paired_comparison(base, cand, mode="async", experiment_type="picture")
        self.assertFalse(comp_pic["all_primary_passed"])
        self.assertEqual(comp_pic["picture_gate_verdict"], "INVALID")
        self.assertEqual(set(comp_pic["picture_invalid"]), set(bs.PICTURE_METRICS))
        self.assertEqual(comp_pic["metrics"]["mme_bad_still_pct"]["verdict"], "INVALID")

    def test_missing_stationary_or_moving_region_in_otherwise_valid_samples(self):
        # Stationary region missing (None) while moving & overall are valid -> blocks require_picture=True!
        base = _make_full_rows(mme_bad_still_pct=None)
        cand = _make_full_rows(mme_bad_still_pct=None)
        comp = bs.paired_comparison(base, cand, mode="async", require_picture=True)
        self.assertFalse(comp["all_primary_passed"])
        self.assertEqual(comp["picture_gate_verdict"], "INVALID")
        self.assertEqual(comp["picture_invalid"], ["mme_bad_still_pct"])

        # Moving region missing in all but 1 block -> insufficient pairs -> blocks require_picture=True!
        base2 = _make_full_rows()
        cand2 = _make_full_rows()
        for r in cand2[1:]:
            r["mme_bad_moving_pct"] = None
        comp2 = bs.paired_comparison(base2, cand2, mode="async", require_picture=True)
        self.assertFalse(comp2["all_primary_passed"])
        self.assertEqual(comp2["picture_gate_verdict"], "INVALID")
        self.assertEqual(comp2["picture_invalid"], ["mme_bad_moving_pct"])

    def test_missing_mandatory_primary_metric_never_shrinks_denominator(self):
        base = _make_full_rows()
        cand = _make_full_rows()
        for r in base + cand:
            del r["confirmed_age_p95_ms"]
        comp = bs.paired_comparison(base, cand, mode="async", experiment_type="speed")
        self.assertEqual(comp["primary_required"], 9)
        self.assertEqual(comp["primary_measured"], 8)
        self.assertEqual(comp["primary_missing"], ["confirmed_age_p95_ms"])
        self.assertEqual(comp["metrics"]["confirmed_age_p95_ms"]["verdict"], "INVALID")
        self.assertFalse(comp["all_primary_passed"])
        tbl = bs.format_comparison_table("base", "cand", comp)
        self.assertIn("MISSING / INVALID PRIMARY METRICS: confirmed_age_p95_ms", tbl)

    def test_full_pass_and_min_blocks_coverage(self):
        base = _make_full_rows(n_blocks=6, fresh_s=30.0, mme_bad_pct=10.0, mme_bad_moving_pct=15.0, mme_bad_still_pct=0.20)
        cand = _make_full_rows(n_blocks=6, fresh_s=32.0, mme_bad_pct=7.5, mme_bad_moving_pct=10.5, mme_bad_still_pct=0.12)
        comp = bs.paired_comparison(base, cand, mode="async", require_picture=True, enforce_min_blocks=True)
        self.assertTrue(comp["all_primary_passed"])
        self.assertTrue(comp["picture_validated"])
        self.assertEqual(comp["picture_gate_verdict"], "PASS")
        self.assertTrue(comp["meets_min_blocks"])
        self.assertEqual(comp["min_paired_blocks"], 6)

        # 4 paired blocks: passes screening (enforce_min_blocks=False) with coverage note,
        # fails strict promotion gate (enforce_min_blocks=True).
        comp4_screen = bs.paired_comparison(base[:4], cand[:4], mode="async", require_picture=True)
        self.assertTrue(comp4_screen["all_primary_passed"])
        self.assertFalse(comp4_screen["meets_min_blocks"])
        self.assertIn("COVERAGE NOTE", bs.format_comparison_table("base", "cand", comp4_screen))

        comp4_strict = bs.paired_comparison(
            base[:4], cand[:4], mode="async", require_picture=True, enforce_min_blocks=True
        )
        self.assertFalse(comp4_strict["all_primary_passed"])

    def test_r43_picture_delay_primary_gate_async_and_sync(self):
        # Step 1b: picture_delay_mean_ms (limit +3.0 ms) and picture_delay_p95_ms (limit +5.0 ms)
        # are mandatory primary metrics for both async and sync.
        for mode in ("async", "sync"):
            self.assertIn("picture_delay_mean_ms", bs.PRIMARY_METRICS[mode])
            self.assertIn("picture_delay_p95_ms", bs.PRIMARY_METRICS[mode])

            base = _make_full_rows(picture_delay_mean_ms=35.0, picture_delay_p95_ms=55.0)

            # 1. Within limits (+2.4 ms mean <= 3.0, +4.2 ms p95 <= 5.0) -> NO MEANINGFUL LOSS -> PASS
            cand_ok = _make_full_rows(picture_delay_mean_ms=37.4, picture_delay_p95_ms=59.2)
            c_ok = bs.paired_comparison(base, cand_ok, mode=mode, experiment_type="speed")
            self.assertEqual(c_ok["metrics"]["picture_delay_mean_ms"]["verdict"], "NO MEANINGFUL LOSS")
            self.assertEqual(c_ok["metrics"]["picture_delay_p95_ms"]["verdict"], "NO MEANINGFUL LOSS")
            self.assertTrue(c_ok["all_primary_passed"])

            # 2. Mean worsens by +3.6 ms (> 3.0 ms) -> REGRESSED -> FAIL
            cand_mean_bad = _make_full_rows(picture_delay_mean_ms=38.6, picture_delay_p95_ms=56.0)
            c_mb = bs.paired_comparison(base, cand_mean_bad, mode=mode, experiment_type="speed")
            self.assertEqual(c_mb["metrics"]["picture_delay_mean_ms"]["verdict"], "REGRESSED")
            self.assertIn("picture_delay_mean_ms", c_mb["regressions"])
            self.assertFalse(c_mb["all_primary_passed"])

            # 3. p95 worsens by +6.0 ms (> 5.0 ms) -> REGRESSED -> FAIL
            cand_p95_bad = _make_full_rows(picture_delay_mean_ms=36.0, picture_delay_p95_ms=61.0)
            c_pb = bs.paired_comparison(base, cand_p95_bad, mode=mode, experiment_type="speed")
            self.assertEqual(c_pb["metrics"]["picture_delay_p95_ms"]["verdict"], "REGRESSED")
            self.assertIn("picture_delay_p95_ms", c_pb["regressions"])
            self.assertFalse(c_pb["all_primary_passed"])

            # 4. Missing picture delay -> INVALID -> blocks promotion (never shrinks denominator!)
            base_miss = _make_full_rows(picture_delay_mean_ms=None, picture_delay_p95_ms=None)
            cand_miss = _make_full_rows(picture_delay_mean_ms=None, picture_delay_p95_ms=None)
            c_miss = bs.paired_comparison(base_miss, cand_miss, mode=mode, experiment_type="speed")
            self.assertEqual(c_miss["metrics"]["picture_delay_mean_ms"]["verdict"], "INVALID")
            self.assertEqual(c_miss["metrics"]["picture_delay_p95_ms"]["verdict"], "INVALID")
            self.assertIn("picture_delay_mean_ms", c_miss["primary_missing"])
            self.assertIn("picture_delay_p95_ms", c_miss["primary_missing"])
            self.assertFalse(c_miss["all_primary_passed"])


if __name__ == "__main__":
    unittest.main()
