import unittest

from scripts.composition_lab import TAG, analyze, presentation


def records():
    return dict(ids=[[5, 11], [7, 12], [9, 13]],
                frames=[], instances=[], status=[[11, 0, 0], [12, 0, 0], [13, 0, 0]],
                flips=[[n, TAG, 0, 100000*n, 100000] for n in (11, 12, 13)])


class CompositionTests(unittest.TestCase):
    def test_short_interior_trace_cannot_certify_covered_source(self):
        from scripts.pace_game import check_covered_source
        game = dict(status="measured", fps=6, presents=360, worst_gap_ms=45000)
        missing = check_covered_source(game, dict(coverage=.2))
        self.assertEqual(missing["status"], "unavailable")
        self.assertNotIn("fps", missing)
        self.assertEqual(missing["worst_gap_ms"], 45000)
        self.assertEqual(check_covered_source(game, dict(coverage=.99)), game)

    def test_interrupt_time_and_window(self):
        a = analyze(dict(composition=records(), qpc_window=[15, 40],
                         frames=[[5, 0, 0, 10, 0, 0, True], [7, 0, 0, 20, 0, 0, True],
                                 [9, 0, 0, 30, 0, 0, True]]))
        self.assertEqual(a["route"], "independent_flip")
        self.assertEqual(a["presents"], 2)
        self.assertEqual(a["display"]["fps"], 100)
        self.assertEqual(a["adjacent_flip_ms"]["p99"], 10)

    def test_queue_and_missing_statistics_are_inconclusive(self):
        c = records()
        c["flips"][1][1] = 123
        a = presentation(c)
        self.assertEqual(a["unobserved"], 1)
        self.assertIsNone(a["display"])
        self.assertIsNone(a["adjacent_flip_ms"])
        c["flips"].clear()
        self.assertEqual(presentation(c)["route"], "unknown")

    def test_mixed_and_repeated_observations(self):
        c = records()
        c["flips"] = []
        c["frames"] = [[11, TAG, 1, 46], [12, TAG, 1, 47], [13, TAG, 1, 48]]
        c["instances"] = [[11, 0, 46], [11, 0, 46], [12, 1, 47], [13, 2, 48], [13, 1, 49]]
        a = presentation(c)
        self.assertEqual(a["route"], "mixed")
        self.assertEqual((a["composed"], a["scanout"], a["unobserved"]), (1, 1, 1))
        self.assertIsNone(a["display"])

    def test_reject_bad_correlations(self):
        c = records()
        with self.assertRaises(ValueError):
            presentation(c, {1, 2})
        c["ids"].append([10, 13])
        with self.assertRaises(ValueError):
            presentation(c)
