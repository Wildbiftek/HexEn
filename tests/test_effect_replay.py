"""Keep frame-offer comparisons deterministic and independent of QNN."""
import unittest
import numpy as np
from scripts.effect_replay import trial_masks


class RateMasks(unittest.TestCase):
    def test_ratio_and_bootstrap(self):
        inputs = [np.zeros((2, 3), dtype=np.int16)] * 48
        masks = trial_masks(inputs, 19)
        for label, rate in {"full":48, "3of4":36, "2of3":32, "1of2":24,
                            "1of3":16, "1of4":12, "jitter":32, "change":16}.items():
            with self.subTest(label=label):
                self.assertTrue(masks[label][0])
                self.assertEqual(sum(masks[label]), rate)
        self.assertEqual(masks, trial_masks(inputs, 19))
        self.assertNotEqual(masks["jitter"], trial_masks(inputs, 29)["jitter"])

    def test_change_mask_has_no_lookahead(self):
        frames = [np.array([x], dtype=np.int16) for x in (80, 83, 89, 90, 90, 90, 1, 1)]
        all_masks = trial_masks(frames, 47)
        self.assertEqual(all_masks["change"], [True, False, True, False, False, True, True, False])
        for count in range(1, len(frames)):
            self.assertEqual(all_masks["change"][:count], trial_masks(frames[:count], 47)["change"])
