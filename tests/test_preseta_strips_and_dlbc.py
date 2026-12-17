"""Unit tests for attention strip sizing, DLBC policy, and async 2x proxy guard."""
from __future__ import annotations

from pathlib import Path
import tempfile
import unittest
import numpy as np

from scripts import export_teacher_v35_preseta as v35a
from scripts import export_teacher_v35_exact as v35

ROOT = Path(__file__).resolve().parent.parent


def _synthetic_c32_block_weights() -> dict:
    rng = np.random.default_rng(7)
    return {
        "ffn_scale": np.ones(32, dtype=np.float32),
        "attn_scale": np.ones(32, dtype=np.float32),
        "w1": rng.standard_normal((32, 128)).astype(np.float32) * 0.05,
        "w2": rng.standard_normal((128, 32)).astype(np.float32) * 0.05,
        "wq": rng.standard_normal((32, 32)).astype(np.float32) * 0.05,
        "wk": rng.standard_normal((32, 32)).astype(np.float32) * 0.05,
        "wv": rng.standard_normal((32, 32)).astype(np.float32) * 0.05,
        "wproj": rng.standard_normal((32, 32)).astype(np.float32) * 0.05,
        "temp": np.array([12.0], dtype=np.float32),
        "prior": np.zeros((1, 64, 64), dtype=np.float32),
    }


def _synthetic_ranges(bi: int) -> dict[str, list[float]]:
    r: dict[str, list[float]] = {"b0_in": [-1.0, 1.0]}
    nm = f"b{bi:02d}"
    for suf in (
        "fskip", "w1_c", "act_sig", "act_sw", "w2_c", "fadd", "askip",
        "q_c", "k_c", "v_c", "qn0", "kn0", "lg0", "at0", "proj_c", "end",
    ):
        r[f"{nm}_{suf}"] = [-1.0, 1.0]
    return r


class TestPresetBShortStrips(unittest.TestCase):
    def _build(self, block, h, w, short):
        with tempfile.TemporaryDirectory() as td:
            b = v35.TeacherV35Builder(
                Path(td), _synthetic_ranges(block), ffn_u16_blocks={1, 2},
                attn_u16_blocks=set(), skip_u8_blocks={30},
                act_map={block: "sigmul" if block == 2 else "gelu"},
                short_320_strips=short,
            )
            x = b.add_act("b0_in", [1, h, w, 32], role=1)
            b.add_presetb_block_v35(block, x, "b0_in", h, w, 32, int(block != 0),
                                    _synthetic_c32_block_weights(), role=2)
            return b

    def test_short_strips_cover_shifted_tail_and_keep_batch_one(self):
        for block, height, width in ((0, 192, 320), (30, 200, 328)):
            with self.subTest(block=block):
                base = self._build(block, 192, 320, False)
                short = self._build(block, 192, 320, True)
                self.assertEqual(base.mac_count, short.mac_count)
                self.assertEqual(sum(n["name"].endswith("_qs") for n in base.nodes),
                                 6 if block == 0 else 7)
                rows = [(a, min(a+16, height)) for a in range(0, height, 16)]
                for tag in ("qs", "ks", "vs"):
                    slices = [n["params"][0]["values"] for n in short.nodes
                              if n["name"].endswith("_" + tag)]
                    self.assertEqual(slices, [[0, 1, 1, a, z, 1, 0, width, 1, 0, 32, 1]
                                              for a, z in rows])
                scores = [short.tensors[n["outputs"][0]]["shape"] for n in short.nodes
                          if n["name"].endswith("_sc")]
                self.assertEqual(scores, [[1, (z-a)*width//64, 64, 64] for a, z in rows])
                cat = next(n for n in short.nodes if n["name"].endswith("_scat0"))
                self.assertEqual(cat["inputs"], [n["outputs"][0] for n in short.nodes
                                                 if n["name"].endswith("_u3")])

    def test_other_c32_grids_unchanged(self):
        for block, height, width in ((2, 96, 160), (30, 224, 384)):
            base = self._build(block, height, width, False)
            short = self._build(block, height, width, True)
            self.assertEqual(base.nodes, short.nodes)
            self.assertEqual(base.tensors, short.tensors)


class TestPresetAStripsAndPolicies(unittest.TestCase):
    def _build_single_c32(self, bi: int, phase: int, **strip_kw) -> list[dict]:
        w = _synthetic_c32_block_weights()
        ranges = _synthetic_ranges(bi)
        with tempfile.TemporaryDirectory() as td:
            b = v35a.TeacherV35PresetABuilder(
                Path(td),
                ranges,
                ffn_u16_blocks={bi},
                attn_u16_blocks={bi},
                skip_u8_blocks=set(),
                act_map={bi: "sigmul"},
                **strip_kw,
            )
            x_in = b.add_act("b0_in", [1, 288, 512, 32], role=1)
            b.add_preseta_block(bi, x_in, "b0_in", 288, 512, 32, phase, w, role=2)
            return b.nodes

    def test_default_coarse384_reduces_512_strip_fragmentation(self) -> None:
        # b00 (phase 0, nh=36, nw=64): default 384 -> 6 strips vs legacy 192 -> 12 strips
        nodes_def_b0 = self._build_single_c32(0, phase=0)
        nodes_leg_b0 = self._build_single_c32(0, phase=0, c32_strip_max_win=192, balanced_strips=False)
        sc_def_b0 = sum(1 for n in nodes_def_b0 if n["type"] == "MatMul" and "_sc" in n["name"])
        sc_leg_b0 = sum(1 for n in nodes_leg_b0 if n["type"] == "MatMul" and "_sc" in n["name"])
        self.assertEqual(sc_def_b0, 6)
        self.assertEqual(sc_leg_b0, 12)
        self.assertLess(len(nodes_def_b0), len(nodes_leg_b0))

        # b70 (phase 1, shifted prime nh=37, nw=65): default 384+balanced -> 8 strips vs legacy 192 -> 19 strips
        nodes_def_b70 = self._build_single_c32(70, phase=1)
        nodes_leg_b70 = self._build_single_c32(70, phase=1, c32_strip_max_win=192, balanced_strips=False)
        sc_def_b70 = sum(1 for n in nodes_def_b70 if n["type"] == "MatMul" and "_sc" in n["name"])
        sc_leg_b70 = sum(1 for n in nodes_leg_b70 if n["type"] == "MatMul" and "_sc" in n["name"])
        self.assertEqual(sc_def_b70, 8)
        self.assertEqual(sc_leg_b70, 19)

    def test_decoder_strip_override_targets_only_decoder_blocks(self) -> None:
        nodes_enc = self._build_single_c32(0, phase=0, c32_strip_max_win=384, c32_dec_strip_max_win=192, balanced_strips=False)
        nodes_dec = self._build_single_c32(66, phase=0, c32_strip_max_win=384, c32_dec_strip_max_win=192, balanced_strips=False)
        sc_enc = sum(1 for n in nodes_enc if n["type"] == "MatMul" and "_sc" in n["name"])
        sc_dec = sum(1 for n in nodes_dec if n["type"] == "MatMul" and "_sc" in n["name"])
        self.assertEqual(sc_enc, 6)
        self.assertEqual(sc_dec, 12)

    def test_converter_dlbc_policy_keeps_320_disabled(self) -> None:
        src = (ROOT / "scripts" / "convert_dlss5_weights.py").read_text(encoding="utf-8")
        self.assertIn('dlbc_on = (not is_v73) and (rk not in ("288", "320"))', src)

    def test_async_same_res_2x_uses_untouched_local_p1_not_s1_proxy(self) -> None:
        src = (ROOT / "native" / "universal_hexagon_overlay.cpp").read_text(encoding="utf-8")
        worker = src.split("void start_unified(", 1)[1].split("void flush()", 1)[0]
        self.assertTrue("auto& baseline = mixed ? local_p2 : local_p1;" in worker)
        self.assertTrue("e2.decode_pass2_total_edit_into(S2, baseline, out2" in worker)
        self.assertTrue("wip->proxy.swap(baseline);" in worker)
        self.assertFalse("baseline = S1.proxy" in worker)


if __name__ == "__main__":
    unittest.main()
