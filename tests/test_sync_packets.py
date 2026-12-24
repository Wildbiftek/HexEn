import unittest

from scripts.sync_packets import block_cost, competition, interval_gaps, packet_match, refresh_policy


class SchedulerTests(unittest.TestCase):
    def test_assignment_requires_one_bracketing_packet(self):
        p = dict(dispatch=10, stop=13)
        self.assertIs(packet_match([p], [8], 7, 9, 10, 12), p)
        self.assertIsNone(packet_match([p, p], [8, 9], 7, 9, 10, 12))
        self.assertIsNone(packet_match([p], [8], 7, 9, 10, 14))
        self.assertIsNone(packet_match([p], [6], 7, 9, 10, 12))

    def test_competing_preemptions_and_concurrent_contexts(self):
        # The first packet resumes after a 2 ms hole. A second packet
        # partially covers the hole. The last one finishes after dispatch.
        spans = [(2, 7, 1, 1), (6, 8, 5.5, 2), (9, 11, 1, 1), (10, 16, 10, 3)]
        result = competition(spans, [2, 6, 9, 10], 6, dict(eligible=4),
                             dict(queued=5, dispatch=12))
        self.assertEqual(result["game"], 6)
        self.assertEqual(result["older"], 4)
        self.assertEqual(result["newer"], 4)
        self.assertEqual(result["underway"], 2)
        self.assertTrue(result["passed"])
        self.assertTrue(result["active_at_ready"])

    def test_gaps_clip_overlapping_dma(self):
        spans = [(1, 6, 0, 1), (3, 4, 1, 2), (9, 12, 5, 1), (18, 19, 6, 3)]
        self.assertEqual(list(interval_gaps(spans, 2, 10)), [(6, 9)])
        self.assertEqual(list(interval_gaps(spans, 2, 16)), [(6, 9), (12, 16)])

    def test_complete_quartets_only(self):
        frames = [dict(arm="0-phase", index=i, delay=d, eligible=20*i, shown=20*i+10+d)
                  for i,d in enumerate([6, 0, 1, 3, 3, 1])]
        report = block_cost(frames)
        self.assertEqual(report["3"]["blocks"], 1)
        self.assertEqual(report["3"]["interval_ms"], [3, 3])
        frames[-1]["delay"] = 3
        with self.assertRaises(ValueError):
            block_cost(frames)

    def test_reverse_pass_cannot_change_phase_policy(self):
        frames = [dict(arm=str(i)+"-"+name, delay=d, period=8, left=9+k*2,
                       eligible=20, shown=30+(d if i>=2 else -d))
                  for i,name in enumerate(["phase", "phase-isolate","phase-isolate","phase"])
                  for k in range(4) for d in [0, 1]]
        self.assertIsNone(refresh_policy(frames))
        result = refresh_policy(frames[::-1], minimum=2)
        self.assertEqual(result["delay_ms"], [1]*4)
        self.assertEqual(result["train_delta_ms"], -1)
        self.assertEqual(result["reverse_delta_ms"], 1)
