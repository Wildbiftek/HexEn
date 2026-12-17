"""Weight-free checks for the second Dragonfly review."""
from unittest import TestCase
import numpy as np
from scripts import dragonfly_handoffs as edges, dragonfly_keys as keys
from scripts import dragonfly_overlap, dragonfly_v81 as df, dragonfly_verify
try:
    from .test_dragonfly_v81 import _synthetic_attention_strip, _eval_graph_numpy
except ImportError:
    from test_dragonfly_v81 import _synthetic_attention_strip, _eval_graph_numpy


class DragonflyFollowup(TestCase):
    def test_crouton_offsets_and_transpose(self):
        for bits, lanes in [(8, 4), (16, 2)]:
            atom = df.crouton_tile_shape(bits)
            self.assertEqual(atom["tile_shape"], (16, 32, lanes))
            self.assertEqual(np.prod(atom["tile_shape"])*bits//8, 2048)
        x = np.arange(6*1024, dtype=np.uint16).reshape(2, 3, 32, 32)
        packed = df._crouton_pack_u16(x)
        for y, d in [(0, 0), (1, 0), (18, 7), (31, 31)]:
            offset = ((y//2)*32+d)*2 + y%2
            self.assertEqual(packed[1, 2].ravel()[offset], x[1, 2, y, d])
        t = df._crouton_transpose_u16_butterfly(packed)
        np.testing.assert_array_equal(df._crouton_unpack_u16(t), x.swapaxes(-1, -2))
        with self.assertRaises(ValueError):
            df._crouton_transpose_u16_butterfly(x)

    def test_direct_k_indices_and_attention(self):
        for mode in ("key_inner", "key_rotate", "key_row"):
            r, c = (1 if mode == "key_row" else 3), 5
            x = np.arange(r*c*64*32).reshape(1, r*8, c*8, 32)
            expected = x.reshape(r, 8, c, 8, 32).transpose(0, 2, 4, 1, 3)
            out = x
            for shape, perm in keys.layout(r, c, mode):
                out = out.reshape(shape).transpose(perm)
            np.testing.assert_array_equal(out.reshape(expected.shape), expected)
            if mode == "key_row":
                continue
            ns, ts = _synthetic_attention_strip(r, c)
            ts[1][1] = "0"
            feed = {0: x % 13, 1: x % 239}
            score = ns[-1]["outputs"][0]
            control = _eval_graph_numpy(ns, ts, feed)[score]
            self.assertEqual(keys.pack(ns, ts, {}, mode), 1)
            np.testing.assert_array_equal(_eval_graph_numpy(ns, ts, feed)[score], control)

    def test_k_rejects_wrong_strip_and_encoding(self):
        with self.assertRaises(ValueError):
            keys.layout(2, 3, "key_row")
        ns, ts = _synthetic_attention_strip()
        ts[1][1] = "0"
        ts[1][4] = "0.01"
        with self.assertRaises(ValueError):
            keys.pack(ns, ts, {}, "key_rotate")

    def test_worker_interval_boundaries(self):
        spans = {0: [(3, 5), (0, 4), (1, 2)], 1: [(4, 8)], 2: [(2, 5), (5, 7)]}
        kinds = {0: "HVX", 1: "HVX", 2: "HMX"}
        idle, busy = dragonfly_overlap.histogram(spans, kinds, 10)
        self.assertEqual(idle, [2, 3] + [0]*7)
        self.assertEqual(busy, [0, 4, 1] + [0]*6)
        with self.assertRaises(ValueError):
            dragonfly_overlap.histogram(spans, kinds, 7)

    def test_cross_stage_consumers(self):
        names = ["input", "b00_end", "pool0_pool", "b29_end", "m30_skc", "b30_end"]
        ts = [[n, role, bits, "0", ".1", "0", "4", "1", "8", "8", "32", "-"]
              for n, role, bits in zip(names, "100002", ["16"]*3+["8", "8", "16"])]
        ns = [dict(name=names[i], type=kind, inputs=inputs, outputs=[i]) for i, (kind, inputs)
              in enumerate(zip(["Op", "PoolAvg2d", "Op", "Convert", "Op"],
                               [[0], [1], [2], [1], [3, 4]]), 1)]
        for mode, published, consumed in [("wide", {1}, {1, 3}), ("compact", {2, 4}, {3, 4})]:
            parts = edges.split(ns.copy(), ts, mode)
            self.assertEqual(len(parts), 3)
            self.assertEqual({i for i, role in parts[0][1].items() if role=="2"}, published)
            self.assertEqual({i for i, role in parts[2][1].items() if role=="1"}, consumed)
        ns[-1]["inputs"].append(1)
        with self.assertRaises(ValueError):
            edges.split(ns, ts, "compact")

    def test_playback_requires_all_affected_modes(self):
        stats = {name: dict(wins=3, reduction_pct=1, control={"qnn":{"p95":21}},
                            trial={"qnn":{"p95":21}})
                 for name in ("1x_640", "2x_384_640", "2x_512_640")}
        self.assertEqual(dragonfly_verify.check_playback(stats), [])
        stats["2x_384_640"]["wins"] = 2
        stats["1x_640"]["trial"]["qnn"]["p95"] = 21.1
        stats["2x_512_640"]["reduction_pct"] = .99
        self.assertEqual(len(dragonfly_verify.check_playback(stats)), 3)
        del stats["1x_640"]
        with self.assertRaises(ValueError):
            dragonfly_verify.check_playback(stats)
