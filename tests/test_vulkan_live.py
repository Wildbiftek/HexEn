"""Clock joins and promotion guardrails without a GPU, model or game."""
import unittest
from scripts.vulkan_live import compare_host, source_metrics, validate
from scripts.presentation_modes import RENDERER_TRIALS


class LiveTrialTests(unittest.TestCase):
    def setUp(self):
        self.times = [i / 100 for i in range(1, 60)]
        self.trace = dict(hz=1000, start_qpc=10, end_qpc=315, presented_ids=30,
                          source_ids=list(range(1, 31)), observed_qpc=list(range(25, 316, 10)))

    def test_join_preserves_repeats_and_ignores_warmup(self):
        self.trace["source_ids"][17] = 17
        result = source_metrics(self.trace, self.times)
        self.assertEqual(result["repeats"], 1)
        age = result["source_present_to_observed_ms"]
        self.assertEqual(age["n"], 14)
        self.assertAlmostEqual(age["p50"], 15)
        self.assertAlmostEqual(age["p95"], 25)

    def test_reject_missing_reversed_or_impossible_id(self):
        for value in (0, 16, 20, 60):
            self.trace["source_ids"][17] = value
            with self.assertRaises(ValueError):
                source_metrics(self.trace, self.times)

    def test_no_incomplete_or_installable_lab_result(self):
        def timing(n):
            return dict(n=n, p50=10, p95=12)
        sample = dict(presented_ids=50, input="WGC FP16", direct=True, depth=1,
                      preset="2x_320_384", parallel=False, concurrent=True, overlap=True,
                      buffer=True, live_qualified=False, npu_calls=100, warmup_calls=2,
                      zero_edit_identity_diffs=0, buffer_diffs=0, nonfinite_count=0, changed_pixels=512,
                      arrival_to_observed_ms=timing(34), submit_to_present_observed_ms=timing(34),
                      copy_ms=timing(50), qnn_ms=timing(50), rate_hz=50)
        validate(sample, True, 1, "buffer")
        for key, value in (("npu_calls", 99), ("live_qualified", True), ("buffer_diffs", 1),
                           ("overlap", False), ("changed_pixels", 0), ("qnn_ms", timing(49))):
            with self.assertRaises(ValueError):
                validate(dict(sample, **{key:value}), True, 1, "buffer")

    def test_host_candidate_needs_both_orders_and_preserved_source_rate(self):
        rows = {f"{i}-paired-buffer-{scene}": dict(scene=scene, live_qualified=False,
                sample_to_observed_ms={"p95": age}, source_present_hz=120,
                unique_hz=52, observed_interval_ms={"p95": 21})
                for i in (0, 1) for scene, age in (("busy", 70), ("shallow", 45))}
        def check():
            return compare_host(rows, ["busy", "shallow"], "buffer", "paired")["shallow"]
        self.assertTrue(check()["passed"])
        rows["1-paired-buffer-shallow"]["source_present_hz"] = 115
        self.assertFalse(check()["passed"])

    def test_game_arm_only_changes_phase_lock(self):
        control = RENDERER_TRIALS["dx12-direct-clock-overlap"]
        self.assertNotIn("--refresh-lock", control)
        self.assertEqual(RENDERER_TRIALS["dx12-direct-clock-phase-overlap"], [*control, "--refresh-lock"])
