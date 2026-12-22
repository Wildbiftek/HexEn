import unittest

from scripts.async_packets import bounds, describe, match_packet, measure


def dma(queued, start, stop):
    return dict(queued=queued, dispatch=start, stop=stop,
                preemptions=0, spans=[(start, stop, False)])


class DispatchCorrelation(unittest.TestCase):
    def test_unambiguous_cpu_and_gpu_brackets(self):
        items=[dma(9,15,19),dma(11,16,19),dma(13,15,20)]
        def match(end,first=16,last=18):
            return match_packet(items,[9,11,13],10,end,first,last,.01)
        self.assertIs(match(12),items[1])
        self.assertIsNone(match(13))
        self.assertIsNone(match(12,15))
        self.assertIsNone(match(12,last=19.1))
        self.assertIsNone(match(10.99))

    def test_packet_may_resume_but_marker_cannot_be_in_gap(self):
        item=dma(11,15,23)
        item.update(spans=[(15,16,True),(21,23,False)],preemptions=1)
        self.assertIs(match_packet([item],[11],10,12,15.5,22,.01),item)
        self.assertIsNone(match_packet([item],[11],10,12,17,22,.01))

    def test_ambiguous_draw_keeps_bounds_without_picking_a_packet(self):
        options=[measure(dma(11,d,27),10,25,26,18,[]) for d in (17,22)]
        result=bounds([options]*20,20)
        self.assertEqual(result["ambiguous"],20)
        self.assertTrue(result["qualified"])
        self.assertEqual(result["queue_to_dispatch"]["min"]["mean"],6)
        self.assertEqual(result["queue_to_dispatch"]["max"]["mean"],11)
        self.assertEqual(result["queue_after_dependency"]["max"]["mean"],4)
        self.assertFalse(bounds([],20)["qualified"])

    def test_competing_work_is_clipped_and_overlaps_count_once(self):
        row=measure(dma(11,20,27),10,25,26,16,[dma(8,9,18),dma(12,14,21),dma(19,23,28)])
        self.assertEqual(row["game_during_queue"],9)
        self.assertEqual(row["game_after_dispatch"],3)
        self.assertEqual(row["game_during_start"],13)
        self.assertEqual(row["queue_after_dependency"],4)
        self.assertEqual(row["submit_to_marker"],15)
        self.assertEqual(row["later_game_first"],1)
        self.assertTrue(describe([row]*19,20)["qualified"])
        self.assertFalse(describe([row]*18,20)["qualified"])


if __name__=="__main__":
    unittest.main()
