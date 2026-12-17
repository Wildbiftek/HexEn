"""Synthetic unit tests for Dragonfly V81 diagnostics, cost model, FFN columns, K^T, and A640 O3 edges."""
from __future__ import annotations

from copy import deepcopy
import json
from pathlib import Path
import tempfile
import unittest

import numpy as np

from scripts import dragonfly_study as study
from scripts import dragonfly_v81 as df
from scripts import npu_ffn as ffn
from scripts import v81_trace as vt


def _synthetic_qhas_blob() -> bytes:
    """Build a minimal QHAS Schema 1 payload covering Q*K^T bounce, Softmax_Crouton, P*V, and HVX waves."""
    instances = [
        # K pack -> ForceFormat_Crouton
        dict(tid=1, start_cycle=0, cycles=25000, num_dominant_path_cycles=4000,
             qnn_op="b00_h0s0_kr2", qnn_op_type="Reshape", htp_op="q::ForceFormat_Crouton",
             dims=[1, 64, 64, 32], vtcm_read=458752, vtcm_write=458752),
        # Q*K^T MatMul with ForceFormat_Flat + Transpose.2D + ForceFormat_Crouton + HMX
        dict(tid=1, start_cycle=25000, cycles=32000, num_dominant_path_cycles=6000,
             qnn_op="b00_h0s0_sc", qnn_op_type="MatMul", htp_op="q::ForceFormat_Flat",
             dims=[1, 16, 520, 32], vtcm_read=458752, vtcm_write=458752),
        dict(tid=2, start_cycle=25000, cycles=126000, num_dominant_path_cycles=22000,
             qnn_op="b00_h0s0_sc", qnn_op_type="MatMul", htp_op="q::Transpose.2D",
             dims=[1, 16, 520, 32], vtcm_read=3670016, vtcm_write=3670016),
        dict(tid=3, start_cycle=50000, cycles=117000, num_dominant_path_cycles=18000,
             qnn_op="b00_h0s0_sc", qnn_op_type="MatMul", htp_op="q::ForceFormat_Crouton",
             dims=[1, 64, 64, 32], vtcm_read=3670016, vtcm_write=3670016),
        dict(tid=10, start_cycle=120000, cycles=24000, num_dominant_path_cycles=24000,
             qnn_op="b00_h0s0_sc", qnn_op_type="MatMul", htp_op="q::ConvLayer_s1.opt",
             dims=[1, 64, 64, 64], vtcm_read=1146880, vtcm_write=917504),
        # Softmax in Crouton + P*V without ForceFormat bounce
        dict(tid=1, start_cycle=144000, cycles=40000, num_dominant_path_cycles=15000,
             qnn_op="b00_h0s0_pr", qnn_op_type="Softmax", htp_op="q::Softmax_Crouton",
             dims=[1, 64, 64, 64], vtcm_read=917504, vtcm_write=917504),
        dict(tid=10, start_cycle=184000, cycles=21000, num_dominant_path_cycles=21000,
             qnn_op="b00_h0s0_at", qnn_op_type="MatMul", htp_op="q::ConvLayer_s1.opt",
             dims=[1, 64, 64, 32], vtcm_read=1605632, vtcm_write=458752),
        # DMA-only window
        dict(tid=20, start_cycle=205000, cycles=15000, num_dominant_path_cycles=15000,
             qnn_op="Input", qnn_op_type="Input", htp_op="q::*InputSlice",
             dims=[1, 24, 512, 32], dram_read=7340032, vtcm_write=7340032),
    ]
    payload = {
        "model_id": "g_512",
        "htp_overall_summary": {"data": [{
            "timeline_cycles": 220000,
            "htp_nodes": len(instances),
            "total_dram_read": 7340032,
            "total_dram_write": 917504,
            "htp_resources": {"data": [
                {"tid": 1, "type": "HVX", "utilization": 50.0},
                {"tid": 2, "type": "HVX", "utilization": 50.0},
                {"tid": 3, "type": "HVX", "utilization": 50.0},
                {"tid": 10, "type": "HMX", "utilization": 20.0},
                {"tid": 20, "type": "DMA", "utilization": 10.0},
            ]},
        }]},
        "htp_op_types": {"data": [{"op": "q::ConvLayer_s1.opt"}]},
        "qnn_op_types": {"data": [{"op": "MatMul", "percent_dominant_path_cycles_htp_0": 50.0}]},
        "htp_op_instances": {"data": instances},
    }
    return json.dumps(payload).encode("utf-8")


def _synthetic_u8_ffn_graph(h: int = 16, w: int = 512):
    """Build a synthetic 1x1 U8 FFN graph matching Preset B b00/b30 (Gelu + Convert)."""
    nodes, ts = [], []

    def tensor(name, role, bits, dims, scale="0.05", zp="128"):
        ts.append([name, role, str(bits), "0", scale, zp, str(len(dims)), *map(str, dims), "-"])
        return len(ts) - 1

    def op(name, kind, inputs, bits, dims, params=None):
        tid = tensor(name, "0", bits, dims)
        nodes.append(dict(name=name, type=kind, inputs=inputs, outputs=[tid], params=params or []))
        return tid

    x_in = tensor("b0_in", "1", 16, (1, h, w, 32))
    xin = op("b00_xin", "Convert", [x_in], 8, (1, h, w, 32))
    fsc = tensor("b00_fsc", "3", 16, (1, 1, 1, 32))
    fskip = op("b00_fskip", "ElementWiseMultiply", [x_in, fsc], 16, (1, h, w, 32))
    w1_w = tensor("b00_w1_w", "3", 8, (1, 1, 32, 128))
    w1_b = tensor("b00_w1_b", "3", 32, (128,))
    c_params = [
        dict(name="stride", values=[1, 1], shape=[2], kind="tensor_u32"),
        dict(name="pad_amount", values=[0, 0, 0, 0], shape=[2, 2], kind="tensor_u32"),
        dict(name="group", value=1, kind="uint"),
    ]
    w1 = op("b00_w1_c", "Conv2d", [xin, w1_w, w1_b], 8, (1, h, w, 128), c_params)
    act = op("b00_act_gelu", "Gelu", [w1], 8, (1, h, w, 128))
    w2_w = tensor("b00_w2_w", "3", 8, (1, 1, 128, 32))
    w2_b = tensor("b00_w2_b", "3", 32, (32,))
    w2 = op("b00_w2_c", "Conv2d", [act, w2_w, w2_b], 8, (1, h, w, 32), c_params)
    w2u16 = op("b00_w2u16", "Convert", [w2], 16, (1, h, w, 32))
    fadd = op("b00_fadd", "ElementWiseAdd", [w2u16, fskip], 16, (1, h, w, 32))
    out = op("b00_out", "Convert", [fadd], 16, (1, h, w, 32))
    ts[out][1] = "2"
    return nodes, ts


def _synthetic_attention_strip(r_win: int = 2, c_win: int = 4):
    """Build one synthetic window-attention strip (Q/K/V pack + Q*K^T with transpose_in1=True)."""
    h, w = r_win * 8, c_win * 8
    nodes, ts = [], []

    def tensor(name, role, dims, zp="128"):
        ts.append([name, role, "8", "0", "0.05", zp, str(len(dims)), *map(str, dims), "-"])
        return len(ts) - 1

    def op(name, kind, inputs, dims, params=None, zp="128"):
        tid = tensor(name, "0", dims, zp=zp)
        nodes.append(dict(name=name, type=kind, inputs=inputs, outputs=[tid], params=params or []))
        return tid

    q_in = tensor("b00_h0s0_qs", "1", (1, h, w, 32))
    k_in = tensor("b00_h0s0_ks", "1", (1, h, w, 32))
    p_perm = [dict(name="perm", values=[0, 2, 1, 3], shape=[4], kind="tensor_u32")]
    qr1 = op("b00_h0s0_qr1", "Reshape", [q_in], (r_win, 8, c_win, 256))
    qt1 = op("b00_h0s0_qt1", "Transpose", [qr1], (r_win, c_win, 8, 256), p_perm)
    qr2 = op("b00_h0s0_qr2", "Reshape", [qt1], (1, r_win * c_win, 64, 32))
    kr1 = op("b00_h0s0_kr1", "Reshape", [k_in], (r_win, 8, c_win, 256))
    kt1 = op("b00_h0s0_kt1", "Transpose", [kr1], (r_win, c_win, 8, 256), p_perm)
    kr2 = op("b00_h0s0_kr2", "Reshape", [kt1], (1, r_win * c_win, 64, 32))
    sc = op(
        "b00_h0s0_sc",
        "MatMul",
        [qr2, kr2],
        (1, r_win * c_win, 64, 64),
        [dict(name="transpose_in1", value=True, kind="bool")],
    )
    ts[sc][1] = "2"
    return nodes, ts


def _eval_graph_numpy(nodes, ts, feed: dict[int, np.ndarray]) -> dict[int, np.ndarray]:
    vals = dict(feed)
    for op in nodes:
        ins = [vals[i] for i in op["inputs"]]
        kind = op["type"]
        out = op["outputs"][0]
        dims = tuple(map(int, ts[out][7:-1]))
        if kind == "Reshape":
            vals[out] = ins[0].reshape(dims)
        elif kind == "Transpose":
            perm = next(p["values"] for p in op["params"] if p["name"] == "perm")
            vals[out] = np.transpose(ins[0], perm)
        elif kind == "MatMul":
            tb = any(p["name"] == "transpose_in1" and p.get("value") for p in op["params"])
            b = np.swapaxes(ins[1], -1, -2) if tb else ins[1]
            vals[out] = np.matmul(ins[0], b)
        elif kind == "StridedSlice":
            r = op["params"][0]["values"]
            sl = tuple(slice(r[k], r[k + 1], r[k + 2]) for k in range(0, len(r), 3))
            vals[out] = ins[0][sl]
        elif kind == "Concat":
            axis = op["params"][0]["value"]
            vals[out] = np.concatenate(ins, axis=axis)
        elif kind == "Conv2d":
            vals[out] = np.matmul(ins[0], ins[1][0, 0]) + ins[2]
        elif kind == "Gelu":
            x = ins[0]
            vals[out] = 0.5 * x * (1.0 + np.tanh(np.sqrt(2.0 / np.pi) * (x + 0.044715 * x**3)))
        elif kind == "ElementWiseAdd":
            vals[out] = ins[0] + ins[1]
        elif kind == "ElementWiseMultiply":
            vals[out] = ins[0] * ins[1]
        elif kind == "Convert":
            vals[out] = ins[0]
        else:
            raise AssertionError(f"Unexpected op {kind}")
    return vals


class TestDragonflyV81(unittest.TestCase):
    def test_v81_trace_dragonfly_attribution_and_waves(self):
        blob = _synthetic_qhas_blob()
        summary, _ = vt.aggregate(blob, "g_512")
        self.assertIn("dragonfly", summary)
        df_s = summary["dragonfly"]
        roles = df_s["crouton_roles"]
        self.assertEqual(roles["k_pack"]["force_crouton"]["work"], 25000)
        self.assertEqual(roles["qk_matmul"]["force_flat"]["work"], 32000)
        self.assertEqual(roles["qk_matmul"]["transpose_2d"]["work"], 126000)
        self.assertEqual(roles["qk_matmul"]["force_crouton"]["work"], 117000)
        self.assertNotIn("force_flat", roles["pv_matmul"])
        self.assertNotIn("transpose_2d", roles["pv_matmul"])
        # Sub-row split detection (width=520 is not a multiple of 32)
        waves = df_s["hvx_waves"]
        self.assertGreater(waves["subrow_split_work_cycles"], 0)
        self.assertLess(waves["weighted_wave_efficiency"], 1.0)
        # Stall breakdown sums to 100%
        stalls = df_s["stall_breakdown"]
        total_pct = (
            stalls["HVX_only_pct"]
            + stalls["HMX_only_pct"]
            + stalls["HVX_HMX_overlap_pct"]
            + stalls["DMA_only_pct"]
            + stalls["idle_pct"]
        )
        self.assertAlmostEqual(total_pct, 100.0, places=5)
        self.assertGreater(stalls["HVX_HMX_overlap_pct"], 0.0)
        self.assertGreater(stalls["DMA_only_pct"], 0.0)

    def test_width_proxy_charges_only_qualifying_instances(self):
        data = json.loads(_synthetic_qhas_blob())
        ops = data["htp_op_instances"]["data"]
        # Add an aligned record to an otherwise misaligned implementation group.
        ops.append(dict(ops[1], start_cycle=170000, cycles=12000, dims=[1, 16, 512, 32]))
        data["htp_overall_summary"]["data"][0]["htp_nodes"] = len(ops)
        summary, _ = vt.aggregate(json.dumps(data).encode("utf8"), "g_512")
        waves = summary["dragonfly"]["hvx_waves"]
        total = sum(op["cycles"] for op in ops if op["tid"] in (1,2,3))
        self.assertAlmostEqual(waves["width_proxy_work_pct"], 100*158000/total)
        self.assertLess(waves["width_proxy_work_pct"], waves["subrow_split_work_pct"])
        self.assertEqual(vt._classify_role("b00_h0s0_k1_Transpose", "Transpose"), "k_pack")

    def test_dragonfly_hardware_rules_and_k0_k6_reference(self):
        self.assertEqual(df.crouton_tile_shape(16)["shuffle_passes"], 1)
        self.assertEqual(df.crouton_tile_shape(8)["shuffle_passes"], 2)
        self.assertTrue(df.hmx_deep_eligible(128))
        self.assertTrue(df.hmx_deep_eligible(64))
        self.assertFalse(df.hmx_deep_eligible(32))
        self.assertAlmostEqual(df.wave_efficiency(8), 1.0)
        self.assertAlmostEqual(df.wave_efficiency(9), 9 / 16)

        rng = np.random.default_rng(7)
        q_in = rng.standard_normal((1, 16, 24, 32)).astype(np.float32)
        k_in = rng.standard_normal((1, 16, 24, 32)).astype(np.float32)
        v_in = rng.standard_normal((1, 16, 24, 32)).astype(np.float32)
        bias = rng.standard_normal((1, 1, 64, 64)).astype(np.float32) * 0.1
        ref = df.k0_k6_reference(q_in, k_in, v_in, bias)
        self.assertTrue(ref["k3_crouton_transpose_exact"])
        self.assertEqual(ref["windows"], 6)
        self.assertEqual(ref["output"].shape, (1, 16, 24, 32))

        floor_u16 = df.k0_k6_cycle_floor(16, 128)
        floor_u8 = df.k0_k6_cycle_floor(8, 128)
        self.assertLess(floor_u8["fused_timeline_floor_cycles"], floor_u16["fused_timeline_floor_cycles"])

    def test_udma_65535_stride_detector_and_ffn_column_tiling_exactness(self):
        orig_n, orig_t = _synthetic_u8_ffn_graph(h=16, w=512)
        before = df.score_graph(orig_n, orig_t)
        # 512 * 128 * 1 B = 65,536 B > 65,535 B (2 tensors: w1_c and act_gelu)
        self.assertEqual(before["udma_stride_overflows"]["count"], 2)

        tiled_n, tiled_t = deepcopy(orig_n), deepcopy(orig_t)
        ffn.transform(tiled_n, tiled_t, {"columns": {"b00": 256}})
        after = df.score_graph(tiled_n, tiled_t)
        # 256 * 128 * 1 B = 32,768 B <= 65,535 B (overflow cleared!)
        self.assertEqual(after["udma_stride_overflows"]["count"], 0)

        # Numerical exactness on random inputs & weights
        rng = np.random.default_rng(19)
        feed = {}
        for tid, t in enumerate(orig_t):
            if t[1] in ("1", "3"):
                feed[tid] = rng.standard_normal(tuple(map(int, t[7:-1]))).astype(np.float32) * 0.25
        y_orig = _eval_graph_numpy(orig_n, orig_t, feed)[orig_n[-1]["outputs"][0]]
        y_tiled = _eval_graph_numpy(tiled_n, tiled_t, feed)[tiled_n[-1]["outputs"][0]]
        np.testing.assert_allclose(y_tiled, y_orig, rtol=0, atol=1e-6)

    def test_kt_notrans_4d_and_5d_exact_equivalence(self):
        orig_n, orig_t = _synthetic_attention_strip(r_win=2, c_win=3)
        rng = np.random.default_rng(99)
        feed = {
            0: rng.integers(0, 256, size=(1, 16, 24, 32)).astype(np.float32),
            1: rng.integers(0, 256, size=(1, 16, 24, 32)).astype(np.float32),
        }
        ref_out = _eval_graph_numpy(orig_n, orig_t, feed)[orig_n[-1]["outputs"][0]]

        for mode in ("4d", "5d"):
            n, t = deepcopy(orig_n), deepcopy(orig_t)
            rewritten = study.apply_kt_notrans(n, t, mode=mode)
            self.assertEqual(rewritten, 1)
            sc_op = next(op for op in n if op["name"] == "b00_h0s0_sc")
            self.assertFalse(sc_op["params"][0]["value"])
            if mode == "5d":
                self.assertEqual(len(n), len(orig_n))  # zero added nodes
            out = _eval_graph_numpy(n, t, feed)[sc_op["outputs"][0]]
            np.testing.assert_array_equal(out, ref_out)

    def test_a640_o3edges_forbids_monolith(self):
        with tempfile.TemporaryDirectory() as td:
            with self.assertRaises(ValueError):
                study.build_a640_o3edges_session(Path(td), {}, "whole", (), Path(td))

    def test_v81_graph_linter_catches_errors_and_warnings(self):
        # Clean 4D attention strip passes with zero errors
        orig_n, orig_t = _synthetic_attention_strip(r_win=2, c_win=3)
        clean_rep = df.lint_graph(orig_n, orig_t, opt_level=3)
        self.assertTrue(clean_rep["ok"])
        self.assertEqual(clean_rep["error_count"], 0)

        # Rank-5 Transpose triggers ERR_RANK5_TRANSPOSE
        n5, t5 = deepcopy(orig_n), deepcopy(orig_t)
        study.apply_kt_notrans(n5, t5, mode="5d")
        rep5 = df.lint_graph(n5, t5, opt_level=3)
        self.assertFalse(rep5["ok"])
        self.assertTrue(any(f["code"] == "ERR_RANK5_TRANSPOSE" for f in rep5["findings"]))

        # Monolithic A640 O=3 triggers ERR_MONOLITH_A640_O3
        rep_mono = df.lint_graph(orig_n, orig_t, opt_level=3, is_monolith_a640=True)
        self.assertFalse(rep_mono["ok"])
        self.assertTrue(any(f["code"] == "ERR_MONOLITH_A640_O3" for f in rep_mono["findings"]))

        # UDMA 65,535 B stride + duplicate Convert warnings
        fn, ft = _synthetic_u8_ffn_graph(h=16, w=512)
        dup_tid = len(ft)
        ft.append(["b00_xin_dup", *ft[1][1:]])
        fn.insert(1, dict(name="b00_xin_dup", type="Convert", inputs=[0], outputs=[dup_tid], params=[]))
        rep_w = df.lint_graph(fn, ft, opt_level=3)
        self.assertTrue(rep_w["ok"])
        codes = {f["code"] for f in rep_w["findings"]}
        self.assertIn("WARN_UDMA_16BIT_STRIDE", codes)
        self.assertIn("WARN_DUPLICATE_CONVERT", codes)

    def test_a448_default_schedule_and_partitioned_attention_stage(self):
        from scripts import attention_modes as am
        from scripts.convert_dlss5_weights import build_presets_for_graphs
        from scripts.verify_project_health import check_attention_bundle

        self.assertEqual(am.STOCK_SCHEDULES.get("a448"), "e2d4")

        # Synthetic stock bundle with partitioned g_640 stages + monolithic graphs/g_640 preserved
        def mini_global_graph(first=31, bits=16):
            def tensor(name, role="0"):
                return [name, role, str(bits), "0", "0.125", "4", "4", "1", "32", "64", "64", "-"]
            ts = [tensor("input", "1")]
            ops = []
            for k in range(first, first + 8):
                tag = f"b{k:02d}"
                i = len(ts)
                ops.append(dict(name=tag + "_sc", type="MatMul", inputs=[i - 1, i - 1], outputs=[i]))
                ops.append(dict(name=tag + "_pr", type="Softmax", inputs=[i], outputs=[i + 1],
                                params=[dict(name="axis", value=3), dict(name="beta", value=1.0)]))
                ts.extend([tensor(tag + "_sc"), tensor(tag + "_pr")])
            ops.append(dict(name="b70_h0s0_pr", type="Softmax", inputs=[len(ts) - 1], outputs=[len(ts)]))
            ts.append(tensor("out", "2"))
            return ops, ts

        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            src = root / "stock"
            ops, tensors = mini_global_graph()
            resolutions = ["384", "640"]
            presets = build_presets_for_graphs(resolutions)
            for gname in ("g_384", "g_640", "g_640_p0", "g_640_p1"):
                folder = src / "graphs" / gname
                folder.mkdir(parents=True)
                am.save(folder / "graph.json", ops)
                (folder / "tensors.txt").write_text("".join(" ".join(t) + "\n" for t in tensors))
            for key in resolutions:
                (src / f"weights_g_{key}.bin").write_bytes(key.encode())
            manifest_graphs = [
                dict(name="g_384", res_key="384", nodes=len(ops), weights_file="weights_g_384.bin"),
                dict(name="g_640", res_key="640", nodes=len(ops), weights_file="weights_g_640.bin",
                     partition_graphs=["g_640_p0", "g_640_p1"], schedule="partition-tune_light_4600_o3edges"),
            ]
            session_graphs = [
                dict(name="g_384", graph="graphs/g_384", graph_options=dict(dlbc=True, opt_level=3)),
                dict(name="g_640_p0", graph="graphs/g_640_p0", graph_options=dict(dlbc=True, opt_level=3)),
                dict(name="g_640_p1", graph="graphs/g_640_p1", graph_options=dict(dlbc=True, opt_level=2)),
            ]
            am.save(src / "session.json", dict(preset="preset-a", graphs=session_graphs, graph_options={},
                                               bench_chains=[["g_384", "g_640"]]))
            am.save(src / "unified_manifest.json", dict(preset="preset-a", graphs=manifest_graphs,
                                                        presets=presets, default_preset="1x_384"))

            dst_stock = root / "rebuilt_stock"
            am.stage(src, dst_stock, "stock", None, root / "sdk")
            st_sess = am.read(dst_stock / "session.json")
            self.assertEqual([g["name"] for g in st_sess["graphs"]], ["g_384", "g_640_p0", "g_640_p1"])

            dst_narrow = root / "rebuilt_narrow"
            am.stage(src, dst_narrow, "narrow", None, root / "sdk")
            nm = am.read(dst_narrow / "unified_manifest.json")
            ns = am.read(dst_narrow / "session.json")
            check_attention_bundle(dst_narrow, nm, ns)
            self.assertNotIn("partition_graphs", next(g for g in nm["graphs"] if g["name"] == "g_640"))

    def test_handoff_report_contains_no_personal_paths(self):
        from scripts import build_portable_dist as dist
        from scripts import handoff_report as hr

        state = hr.collect_handoff_state()
        md = hr.render_markdown(state)
        self.assertIn("# HexEn Implementer Handoff Snapshot", md)
        self.assertIsNone(dist.PERSONAL_PATH_RE.search(md))
        self.assertIsNone(dist.PERSONAL_PATH_RE.search(json.dumps(state)))


if __name__ == "__main__":
    unittest.main()
