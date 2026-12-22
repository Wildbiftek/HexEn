"""Synthetic renderer gates. No weights, display or administrator access required."""
import json
import unittest

from scripts.dx12_packets import packet_metrics, render_packet
from scripts.dx12_residence import post_submit, stages
from scripts.pace_dx11 import graphics_window
from scripts.pace_game import hybrid_grid, verify_quality
from scripts.presentation_modes import check_retired_renderers, verify_final_draw
from scripts.renderer_report import drop_phases, record_final_draw, routing_metrics
from scripts.soc_scope import rank


class DisplayQualification(unittest.TestCase):
    def test_retired_controls_are_explicit(self):
        from unittest.mock import Mock
        parser = Mock()
        for arm in ("final", "resolve"):
            arms = [f"dx12-direct-clock-{arm}-overlap"]
            check_retired_renderers(parser, arms, True)
            parser.error.assert_not_called()
            check_retired_renderers(parser, arms, False)
            parser.error.assert_called_once()
            parser.reset_mock()
        check_retired_renderers(parser, ["dx12-direct-clock-adaptive-final-overlap"], False)
        parser.error.assert_not_called()

    def test_drop_phases_keep_full_window(self):
        rows = [dict(present_start_qpc=t, qpc_frequency=10, dropped="1")
                for t in (9, 10, 20, 29, 30, 40)]
        history = dict(qpc_window=[10,40], qpc_frequency=10, overlay=dict(dropped=4))
        burst = dict(start=20, end=30, frequency=10)
        self.assertEqual(drop_phases(rows, history, burst),
                         dict(drops_before=1, drops_during=2, drops_after=1))
        with self.assertRaises(ValueError):
            drop_phases(rows[:-2], history, burst)

    def test_routing_never_infers_display(self):
        history = dict(source=dict(coverage=1, submitted=dict(fps=120, intervals=dict(p99=10))))
        h = dict(dx12_queue_ms=[[10, -1, -1, 11, 14, 15, 16, 18, 20, 17]])
        metrics = routing_metrics(history, h)
        self.assertEqual(metrics["reconstruction_p50_ms"], 2)
        self.assertNotIn("displayed_fps", metrics)
        with self.assertRaises(ValueError):
            routing_metrics(history, {})
        history["source"]["coverage"] = .2
        with self.assertRaises(ValueError):
            routing_metrics(history, h)

    def test_selector_reports_each_order_including_fallback(self):
        total = {}
        for key, n in (("forward", 95), ("reverse", 0)):
            draw = dict(standard=100-n, specialized=n, entries=int(n > 0), exits=0)
            verify_final_draw(dict(frames=100, final_draw=draw), True)
            self.assertEqual(record_final_draw(total, key, draw), n/100)
        usage = total["final_draw"]
        self.assertFalse(usage["active_every_run"])
        self.assertEqual([r["specialized"] for r in usage["runs"]], [95, 0])

    def test_selector_rejects_missing_and_impossible_telemetry(self):
        verify_final_draw(dict(frames=100), False)
        draw = dict(standard=50, specialized=50, entries=1, exits=1)
        for invalid in (None, {}, dict(draw, standard=-1), dict(draw, standard=51),
                        dict(draw, exits=2), dict(draw, entries=0, exits=0), dict(draw, exits=True)):
            with self.assertRaises(ValueError):
                verify_final_draw(dict(frames=100, final_draw=invalid), True)

    def test_render_packet_requires_unique_enclosing_dma(self):
        frame = [10, -1, -1, 11, 19, 20, 0, 21, 22, 12, 9, 14]
        # Two packets in the CPU bracket. Only the first covers both GPU timestamps.
        packets = [(11.1, 16, 23, 0), (11.2, 15, 20, 0)]
        ticks = [11.1, 11.2]
        result = render_packet(frame, packets, ticks)
        self.assertAlmostEqual(result["queue_to_dispatch"], 4.9)
        self.assertEqual(result["first_to_last"], 3)
        self.assertFalse(packet_metrics([result], 2)["qualified"])
        self.assertTrue(packet_metrics([result]*19, 20)["qualified"])
        packets[1] = (11.2, 15, 22, 0)
        self.assertIsNone(render_packet(frame, packets, ticks))
        self.assertIsNone(render_packet(frame[:6]+[11.5]+frame[7:], packets[:1], ticks[:1]))

    def test_graphics_window_matches_clock_and_work(self):
        data = dict(api="dx12", mode="dx12-gfx", chunks=4, units_per_batch=32, depth=2,
                    target_duty_pct=100, checksum=456, start_qpc=100, end_qpc=5100,
                    hz=1000, batches=125)

        def parse(**changes):
            raw = b"READY 10 100 1000\r\n" + json.dumps(dict(data, **changes)).encode()
            return graphics_window(raw, 4)

        self.assertEqual(parse(), (100, 5100, 1000, 125, 456))
        raw = b"READY 10 100 1000\n" + json.dumps(dict(data, cooperative=True, lists_per_batch=32)).encode()
        self.assertEqual(graphics_window(raw, 4, True), parse())
        with self.assertRaises(ValueError):
            graphics_window(raw, 4)
        for mismatch in (dict(chunks=1), dict(checksum=0), dict(start_qpc=200),
                         dict(hz=1200), dict(units_per_batch=16), dict(mode="dx12-copy")):
            with self.assertRaises(ValueError):
                parse(**mismatch)

    def test_single_pass_quality_requires_hybrid(self):
        for preset in ("1x_384", "1x_448", "2x_384", "2x_320_384"):
            self.assertTrue(hybrid_grid(preset))
            info=dict(overall=dict(overlay_presents_ok=90),config=dict(native_mode=True,
                      preset=preset,hdr_active=True),effect_rate="full",effect_prediction=False,
                      neural_variant=0,capture=dict(actual="Window WGC"),presentation="Auto",
                      opaque_fallbacks=0,opaque_frames=90,hybrid=dict(frames=90,cpu_frames=0))
            verify_quality(info,False)
            with self.assertRaises(ValueError):
                verify_quality(dict(info,hybrid=dict(frames=0,cpu_frames=90)),False)
        for preset in ("1x_4k_ref","2x_4k_ref","1x_448_fov",""):
            self.assertFalse(hybrid_grid(preset))

    def test_split_queue_clock(self):
        row=[10,-1,-1,11,14,15,16,18,31,17,16.5,29,24]
        measured=stages(row,True)
        self.assertEqual(measured["reconstruction"],6)
        self.assertEqual(measured["resolve_wait"],5)
        self.assertEqual(measured["final_copy"],2)
        parts=post_submit(row,17,1,15,18)
        self.assertEqual(sum(parts.values()),18)
        self.assertEqual(parts["final_copy"],2)
        for times in ([16.5,22,24],[18,29,24],[16.5,29,17],[16.5,32,24]):
            with self.assertRaises(ValueError):
                stages(row[:10]+times,True)

    def test_rival_throughput(self):
        samples=[dict(scene=name,trial=i,ready_ms=40 if name=="control" else 30,
                      fresh=40,age_ms=35,soc_w=29,displayed_fps=50,target_fps=50,target_p99_ms=26,
                      gap_p99_ms=30,timeouts=0,dropped=0,pulse_fps=45,draws_s=1700)
                 for i in range(2) for name in ("control","split")]
        report=dict(samples=samples,common_mode=True,summary={"control":{},"split":{}})
        self.assertEqual(rank(report,"control")["winner"],"split")
        samples[0]["timeouts"] = 1
        blocked = rank(report, "control")
        self.assertIsNone(blocked["winner"])
        self.assertEqual(blocked["rejections"]["split"], ["control timeout"])
        samples[0]["timeouts"] = 0
        samples[-1]["timeouts"] = 1
        self.assertEqual(rank(report, "control")["rejections"]["split"], ["candidate timeout"])
        samples[-1]["timeouts"] = 0
        samples[-1]["draws_s"]=1500
        self.assertIsNone(rank(report,"control")["winner"])
