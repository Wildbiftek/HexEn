import unittest

import numpy as np

from scripts import motion_htp as flow
from scripts.bench_motion_htp import verify


class MotionTests(unittest.TestCase):
    def test_features(self):
        costs = np.zeros((2, 25), np.float32)
        costs[1, 12] = .25
        x = flow.encode(costs, np.array([True, False]))
        self.assertTrue(np.isfinite(x).all())
        self.assertEqual(np.count_nonzero(x[0]), 1)
        self.assertEqual(x[0, 28], 1)
        self.assertEqual(x[1, 12], 1)
        self.assertEqual(list(x[1, 25:]), [0, 1, 1, 0, 0, 0, 0])
        self.assertEqual(1 / flow.INPUT, 32768)
        self.assertEqual(1 / flow.OUTPUT, 8192)

    def test_deterministic_examples_and_confidence(self):
        x, y = flow.examples(17, 513)
        self.assertEqual(x.shape, (513, 32))
        self.assertEqual(y.shape, (513, 4))
        self.assertTrue(((x >= 0) & (x <= 1)).all())
        self.assertEqual(set(x[:, 28]), {0, 1})
        self.assertTrue((y[:, 3] <= y[:, 2]).all())
        self.assertTrue((y[:, 2] == 0).any())
        for a, b in zip((x, y), flow.examples(17, 513)):
            np.testing.assert_array_equal(a, b)

    def test_reject_missing_execution(self):
        ok = dict(backend="QnnHtp", arch=81, ion=True, failed=False, delivered=1, executed=1)
        verify(ok)
        for k, v in dict(backend="CPU", arch=73, ion=False, failed=True, delivered=0, executed=0).items():
            with self.subTest(key=k), self.assertRaises(ValueError):
                verify({**ok, k:v})
