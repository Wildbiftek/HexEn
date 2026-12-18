"""Unit tests for llama.cpp distilled-inspired HexEn V81 IR, cost model, and graph transforms."""
from __future__ import annotations

import copy
import unittest

from scripts import distilled_transforms as dt, dragonfly_v81 as df


def _make_tensor(name: str, role: int, bits: int, dims: list[int], scale: float = 0.01, zp: int = 128) -> list[str]:
    return [name, str(role), str(bits), "0", str(scale), str(zp), str(len(dims)), *[str(d) for d in dims], "-"]


def _synthetic_swin_vit_graph(bits: int = 8) -> tuple[list[dict], list[list[str]]]:
    """Minimal valid DAG exercising per-head Swin K, ViT K, Q/V window pack/unpack, and 2-head StridedSlice fan."""
    ts = [
        _make_tensor("x_in", 1, bits, [1, 16, 16, 64]),            # 0
        _make_tensor("h0_q", 0, bits, [1, 16, 16, 32]),            # 1
        _make_tensor("h1_q", 0, bits, [1, 16, 16, 32]),            # 2
        _make_tensor("h0_qr1", 0, bits, [2, 8, 2, 256]),           # 3
        _make_tensor("h0_qt1", 0, bits, [2, 2, 8, 256]),           # 4
        _make_tensor("h0_qr2", 0, bits, [1, 4, 64, 32]),           # 5
        _make_tensor("h0_kr1", 0, bits, [2, 8, 2, 256]),           # 6
        _make_tensor("h0_kt1", 0, bits, [2, 2, 8, 256]),           # 7
        _make_tensor("h0_kr2", 0, bits, [1, 4, 64, 32]),           # 8
        _make_tensor("h0_sc", 0, bits, [1, 4, 64, 64]),            # 9
        _make_tensor("h0_at", 0, bits, [1, 4, 64, 32]),            # 10
        _make_tensor("h0_ur1", 0, bits, [2, 2, 8, 256]),           # 11
        _make_tensor("h0_ut1", 0, bits, [2, 8, 2, 256]),           # 12
        _make_tensor("h0_ur2", 0, bits, [1, 16, 16, 32]),          # 13
        # ViT block: [1, 8, 8, 1024] -> [1, 64, 32, 32] -> Transpose([0,2,1,3]) -> L2Norm(3) -> MatMul(t1=True)
        _make_tensor("vit_in", 0, bits, [1, 8, 8, 1024]),          # 14
        _make_tensor("vit_qr", 0, bits, [1, 64, 32, 32]),          # 15
        _make_tensor("vit_qt", 0, bits, [1, 32, 64, 32]),          # 16
        _make_tensor("vit_kr", 0, bits, [1, 64, 32, 32]),          # 17
        _make_tensor("vit_kt", 0, bits, [1, 32, 64, 32]),          # 18
        _make_tensor("vit_kn", 0, bits, [1, 32, 64, 32], scale=0.006),  # 19
        _make_tensor("vit_sc", 2, bits, [1, 32, 64, 64]),          # 20 (graph output)
    ]
    nodes = [
        {"name": "qs0", "type": "StridedSlice", "inputs": [0], "outputs": [1],
         "params": [{"name": "ranges", "kind": "tensor_i32", "shape": [4, 3], "values": [0, 1, 1, 0, 16, 1, 0, 16, 1, 0, 32, 1]},
                    {"name": "begin_mask", "kind": "u32", "value": 0},
                    {"name": "end_mask", "kind": "u32", "value": 0},
                    {"name": "shrink_axes", "kind": "u32", "value": 0}]},
        {"name": "qs1", "type": "StridedSlice", "inputs": [0], "outputs": [2],
         "params": [{"name": "ranges", "kind": "tensor_i32", "shape": [4, 3], "values": [0, 1, 1, 0, 16, 1, 0, 16, 1, 32, 64, 1]},
                    {"name": "begin_mask", "kind": "u32", "value": 0},
                    {"name": "end_mask", "kind": "u32", "value": 0},
                    {"name": "shrink_axes", "kind": "u32", "value": 0}]},
        {"name": "h0_qr1", "type": "Reshape", "inputs": [1], "outputs": [3], "params": []},
        {"name": "h0_qt1", "type": "Transpose", "inputs": [3], "outputs": [4],
         "params": [{"name": "perm", "kind": "tensor_u32", "shape": [4], "values": [0, 2, 1, 3]}]},
        {"name": "h0_qr2", "type": "Reshape", "inputs": [4], "outputs": [5], "params": []},
        {"name": "h0_kr1", "type": "Reshape", "inputs": [2], "outputs": [6], "params": []},
        {"name": "h0_kt1", "type": "Transpose", "inputs": [6], "outputs": [7],
         "params": [{"name": "perm", "kind": "tensor_u32", "shape": [4], "values": [0, 2, 1, 3]}]},
        {"name": "h0_kr2", "type": "Reshape", "inputs": [7], "outputs": [8], "params": []},
        {"name": "h0_sc", "type": "MatMul", "inputs": [5, 8], "outputs": [9],
         "params": [{"name": "transpose_in0", "kind": "bool", "value": False},
                    {"name": "transpose_in1", "kind": "bool", "value": True}]},
        {"name": "h0_at", "type": "MatMul", "inputs": [9, 5], "outputs": [10],
         "params": [{"name": "transpose_in0", "kind": "bool", "value": False},
                    {"name": "transpose_in1", "kind": "bool", "value": False}]},
        {"name": "h0_ur1", "type": "Reshape", "inputs": [10], "outputs": [11], "params": []},
        {"name": "h0_ut1", "type": "Transpose", "inputs": [11], "outputs": [12],
         "params": [{"name": "perm", "kind": "tensor_u32", "shape": [4], "values": [0, 2, 1, 3]}]},
        {"name": "h0_ur2", "type": "Reshape", "inputs": [12], "outputs": [13], "params": []},
        {"name": "to_vit", "type": "Reshape", "inputs": [13], "outputs": [14], "params": []},
        {"name": "vit_qr", "type": "Reshape", "inputs": [14], "outputs": [15], "params": []},
        {"name": "vit_qt", "type": "Transpose", "inputs": [15], "outputs": [16],
         "params": [{"name": "perm", "kind": "tensor_u32", "shape": [4], "values": [0, 2, 1, 3]}]},
        {"name": "vit_kr", "type": "Reshape", "inputs": [14], "outputs": [17], "params": []},
        {"name": "vit_kt", "type": "Transpose", "inputs": [17], "outputs": [18],
         "params": [{"name": "perm", "kind": "tensor_u32", "shape": [4], "values": [0, 2, 1, 3]}]},
        {"name": "vit_kn", "type": "L2Norm", "inputs": [18], "outputs": [19],
         "params": [{"name": "axis", "kind": "u32", "value": 3}, {"name": "epsilon", "kind": "float", "value": 1e-6}]},
        {"name": "vit_sc", "type": "MatMul", "inputs": [16, 19], "outputs": [20],
         "params": [{"name": "transpose_in0", "kind": "bool", "value": False},
                    {"name": "transpose_in1", "kind": "bool", "value": True}]},
    ]
    return nodes, ts


class TestLlamaDistilledTools(unittest.TestCase):
    def test_tensor_lifetime_ir_and_arena_coloring(self):
        ns, ts = _synthetic_swin_vit_graph(bits=16)
        ir = df.build_tensor_lifetime_ir(ns, ts)
        self.assertEqual(ir["op_count"], len(ns))
        self.assertGreater(ir["tensor_count"], 10)
        arena = ir["arena"]
        self.assertGreaterEqual(arena["colored_arena_bytes"], arena["peak_simultaneous_bytes"])
        self.assertGreater(arena["reuse_ratio"], 1.0)
        self.assertGreaterEqual(arena["fragmentation_pct"], 0.0)

    def test_resource_dag_cost_model_monolithic_and_partitioned(self):
        ns, ts = _synthetic_swin_vit_graph(bits=16)
        # Add a non-trivial Conv2d so compute dominates fixed dispatch latency
        w_tid = len(ts)
        ts.append(_make_tensor("conv_w", 3, 8, [3, 3, 64, 128]))
        c_tid = len(ts)
        ts.append(_make_tensor("conv_out", 0, 16, [1, 128, 128, 128]))
        big_in = len(ts)
        ts.append(_make_tensor("big_x", 0, 16, [1, 128, 128, 64]))
        ns = list(ns) + [
            {"name": "c0", "type": "Conv2d", "inputs": [big_in, w_tid], "outputs": [c_tid], "params": []},
        ]
        cm_o3 = df.predict_resource_dag_cost(ns, ts, opt_level=3)
        cm_o2 = df.predict_resource_dag_cost(ns, ts, opt_level=2)
        self.assertGreater(cm_o3["predicted_ms"], 0.0)
        self.assertLessEqual(cm_o3["ideal_lower_bound_ms"], cm_o3["predicted_ms"])
        self.assertGreater(cm_o2["predicted_ms"], cm_o3["predicted_ms"])
        # Multi-stage partitioned mode returns stage_count and positive predicted_ms
        cm_part = df.predict_resource_dag_cost([], [], stages=[(ns, ts, 3), (ns, ts, 3)])
        self.assertEqual(cm_part["stage_count"], 2)
        self.assertGreater(cm_part["predicted_ms"], cm_o3["predicted_ms"])
        # V73 (4 HVX) must predict slower HVX work than V81 (8 HVX)
        cm_v73 = df.predict_resource_dag_cost(ns, ts, opt_level=3, target=df.V73_TARGET)
        self.assertGreater(cm_v73["hvx_ms"], cm_o3["hvx_ms"])

    def test_kt_crd_and_vit_kt_fused_eliminate_all_transpose_in1(self):
        ns, ts = _synthetic_swin_vit_graph(bits=8)
        r_kt = dt.apply_kt_crd(ns, ts)
        r_vit = dt.apply_vit_kt_fused(ns, ts)
        self.assertEqual(r_kt["total_matmul_flipped"], 1)
        self.assertEqual(r_vit["vit_sites_fused"], 1)
        # Verify zero remaining MatMul(transpose_in1=True) and zero rank-5 Transposes
        for op in ns:
            if op["type"] == "MatMul":
                t1 = next((p["value"] for p in op["params"] if p["name"] == "transpose_in1"), False)
                self.assertFalse(t1)
        lint = df.lint_graph(ns, ts, opt_level=3)
        self.assertTrue(lint["ok"], lint["findings"])
        self.assertEqual(lint["score"]["rank5_transposes"], 0)
        # Verify SpaceToDepth(CRD, mode=1) exists and ViT Transpose has perm=[0,2,3,1]
        s2ds = [n for n in ns if n["type"] == "SpaceToDepth"]
        self.assertEqual(len(s2ds), 1)
        self.assertEqual(next(p["value"] for p in s2ds[0]["params"] if p["name"] == "mode"), 1)
        vit_t = [n for n in ns if n["type"] == "Transpose" and n["name"].startswith("vit_")]
        self.assertEqual(len(vit_t), 2)
        self.assertTrue(any(p.get("values") == [0, 2, 3, 1] for n in vit_t for p in n["params"]))

    def test_s2d_qv_d2s_and_split_heads(self):
        ns, ts = _synthetic_swin_vit_graph(bits=16)
        r_sp = dt.apply_split_heads(ns, ts)
        self.assertEqual(r_sp["split_ops_inserted"], 1)
        self.assertEqual(r_sp["strided_slices_eliminated"], 2)
        r_s2d = dt.apply_s2d_qv_d2s(ns, ts)
        self.assertEqual(r_s2d["pack_s2d_dcr_sites"], 2)
        self.assertEqual(r_s2d["unpack_d2s_dcr_sites"], 1)
        self.assertTrue(any(n["type"] == "DepthToSpace" for n in ns))
        self.assertTrue(df.lint_graph(ns, ts, opt_level=3)["ok"])

    def test_b_direct_u16_epilogue_removes_sole_consumer_convert(self):
        ts = [
            _make_tensor("x", 1, 8, [1, 8, 8, 32]),
            _make_tensor("w", 3, 8, [1, 1, 32, 32]),
            _make_tensor("c_u8", 0, 8, [1, 8, 8, 32]),
            _make_tensor("c_u16", 2, 16, [1, 8, 8, 32]),
        ]
        ns = [
            {"name": "b00_proj", "type": "Conv2d", "inputs": [0, 1], "outputs": [2], "params": []},
            {"name": "b00_proju16", "type": "Convert", "inputs": [2], "outputs": [3], "params": []},
        ]
        info = dt.apply_b_direct_u16_epilogue(ns, ts)
        self.assertEqual(info["direct_u16_convs"], 1)
        self.assertEqual(len(ns), 1)
        self.assertEqual(ns[0]["outputs"], [3])

    def test_promoted_all_o3_partition_defaults_and_recommender(self):
        from scripts import attention_modes as am
        self.assertEqual(am.A640_ALL_O3_CUTS, (0, 4, 8, 34, 61, 65, 69))
        self.assertEqual(am.A640_ALL_O3_MAX_STAGE_NODES, 3000)
        self.assertEqual(am.B640_3STAGE_CUTS, (0, 29))

        # Large >6000-node Preset A graph at opt_level=3 recommends All-O=3 ViT sub-partition
        ts = [_make_tensor("b0_in", 1, 16, [1, 360, 640, 32])]
        ns = []
        prev = 0
        for i in range(6050):
            nxt = len(ts)
            ts.append(_make_tensor(f"t{i}", 0 if i < 6049 else 2, 16, [1, 8, 8, 32]))
            name = "b70_end" if i == 6049 else f"b{min(i // 85, 70):02d}_op{i}"
            ns.append({"name": name, "type": "Convert", "inputs": [prev], "outputs": [nxt], "params": []})
            prev = nxt
        rec_o3 = df.recommend_partition_plan(ns, ts, opt_level=3)
        self.assertEqual(rec_o3["strategy"], "all_o3_vit_subpartition")
        self.assertEqual(rec_o3["recommended_cuts"], [0, 4, 8, 34, 61, 65, 69])
        self.assertEqual(rec_o3["o3_max_stage_nodes"], 3000)

        rec_o2 = df.recommend_partition_plan(ns, ts, opt_level=2)
        self.assertEqual(rec_o2["strategy"], "heterogeneous_o3_edges_o2_core")
        self.assertEqual(rec_o2["recommended_cuts"], [0, 4, 8, 61, 65, 69])

        self.assertEqual(df.recommend_partition_plan(ns, ts, target=df.V73_TARGET)["recommended_cuts"],
                         rec_o2["recommended_cuts"])
        for w, h in ((448, 256), (512, 288)):
            ts[0] = _make_tensor("b0_in", 1, 16, [1, h, w, 32])
            self.assertEqual(df.recommend_partition_plan(ns, ts)["strategy"], "monolithic_o3")

    def test_schedule_boundaries(self):
        from scripts import attention_modes as am
        self.assertTrue(am.v81_640_schedule("v81", "unified", 4, 8, 8))
        for target in [("v73", "unified", 4, 8, 8), ("v81", "hq", 8, 8, 8),
                       ("v81", "unified", 4, 4, 8), ("v81", "unified", 4, 8, 4)]:
            self.assertFalse(am.v81_640_schedule(*target))
        for arch in ("v73", "v81"):
            for preset, width, level in (("preset-b", 640, 3), ("preset-a", 640, 2), ("preset-b", 960, 2)):
                self.assertEqual(am.monolithic_options(preset, str(width), arch),
                                 {"opt_level": level, "dlbc": arch == "v81"})

    def test_paired_hash_cannot_hide_bad_first_round(self):
        from contextlib import nullcontext
        from pathlib import Path
        from unittest.mock import patch
        def report(digest):
            return {"zero_copy_ion": True, "fixed_power_applied": True,
                    "graphs": {"g": {"qnn_ms": {"median": 1., "p95": 1.}, "out_sha256": digest}}}
        with patch("scripts.fidelity_control.device", nullcontext), patch.object(dt.q, "invoke"), \
                patch.object(dt.q, "read", side_effect=list(map(report, ("x", "y", "x", "x")))):
            result = dt.paired_bench_variants(Path("a"), {"trial": Path("b")}, "g", (None,)*3, rounds=2)
        self.assertFalse(result["arms"]["trial"]["byte_exact_vs_base"])
        self.assertEqual(result["arms"]["trial"]["round_hashes"], ["y", "x"])

    def test_qk_rows_keep_vector_math(self):
        import numpy as np
        nodes = [dict(name="b15_" + name, type=kind, inputs=[i], outputs=[i+1],
                      params=[dict(name="axis", value=3)] if i == 1 else [])
                 for i, (name, kind) in enumerate([("q4r","Reshape"), ("qn4","L2Norm"), ("qnr","Reshape")])]
        a, b = [1,16,28,256], [1,448,8,32]
        src = [_make_tensor(str(i), 0, 16, shape, .01 if i < 2 else .001)
               for i, shape in enumerate((a,b,b,a))]
        x = np.random.default_rng(12).standard_normal(a, dtype=np.float32)
        def norm(shape):
            t = x.reshape(shape)
            return (t / np.linalg.norm(t, axis=-1, keepdims=True)).reshape(a)
        for cols in (0, 64):
            ts = copy.deepcopy(src)
            dt.reframe_qk(nodes, ts, cols)
            self.assertEqual([t[:7] for t in ts], [t[:7] for t in src])
            np.testing.assert_array_equal(norm(b), norm(dt._dims(ts[1])))
        with self.assertRaises(ValueError):
            dt.reframe_qk(nodes, src, 63)


if __name__ == "__main__":
    unittest.main()
