"""Weight-free checks for global attention selection and Swin packing."""
from copy import deepcopy
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import numpy as np

from scripts import attention_modes as am, run_universal_overlay as overlay
from scripts.convert_dlss5_weights import build_presets_for_graphs
from scripts.verify_project_health import check_attention_bundle


def graph(first, bits):
    def tensor(name, role="0"):
        return [name, role, str(bits), "0", "0.125", "4", "4", "1", "32", "64", "64", "-"]

    ts = [tensor("input", "1")]
    ops = []
    for k in range(first, first + 8):
        tag = f"b{k:02d}"
        i = len(ts)
        ops.append(dict(name=tag + "_sc", type="MatMul", inputs=[i-1, i-1], outputs=[i]))
        ops.append(dict(name=tag + "_pr", type="Softmax", inputs=[i], outputs=[i+1],
                        params=[dict(name="axis", value=3), dict(name="beta", value=1.0)]))
        ts.extend([tensor(tag + "_sc"), tensor(tag + "_pr")])
    ops.append(dict(name="b70_h0s0_pr", type="Softmax", inputs=[len(ts)-1], outputs=[len(ts)]))
    ts.append(tensor("out", "2"))
    return ops, ts


class AttentionModeTests(unittest.TestCase):
    def test_clipped_rebuild_after_strip_temporaries(self):
        ops, ts = graph(31, 16)
        expected = deepcopy((ops, ts))
        am.transform(*expected, "preset-a", "clipped", 2)
        last = len(ts)-1
        ts[1], ts[last] = ts[last], ts[1]
        for op in ops:
            for key in ("inputs", "outputs"):
                op[key] = [last if i == 1 else 1 if i == last else i for i in op[key]]
        am.transform(ops, ts, "preset-a", "clipped", 2)
        self.assertEqual((ops, ts), expected)

    def test_both_global_encodings_preserve_window_and_io(self):
        for family, first, bits in (("preset-b", 11, 8), ("preset-a", 31, 16)):
            for mode in am.MODES:
                ops, ts = graph(first, bits)
                before, old_ts = deepcopy((ops, ts))
                am.transform(ops, ts, family, mode, 3)
                self.assertEqual(ts[0], old_ts[0])
                self.assertEqual(ts[-1], old_ts[-1])
                self.assertEqual(ops[-1]["inputs"], before[-1]["inputs"])
                self.assertEqual(ops[-1]["outputs"], [len(ts)-1])
                available = {0}
                for op in ops:
                    self.assertTrue(set(op["inputs"]) <= available)
                    self.assertFalse(available.intersection(op["outputs"]))
                    available.update(op["outputs"])
                self.assertEqual(available, set(range(len(ts))))
                if mode == "stock":
                    self.assertEqual((ops, ts), (before, old_ts))
                elif mode == "clipped":
                    self.assertEqual(len(ops), len(before)+8)
                    for i in range(8):
                        matmul, clamp, norm = ops[3*i:3*i+3]
                        self.assertEqual(clamp["type"], "ReluMinMax")
                        self.assertEqual(clamp["inputs"], matmul["outputs"])
                        self.assertEqual(norm["inputs"], clamp["outputs"])
                        self.assertEqual([p["value"] for p in clamp["params"]], [-3, 3])
                        self.assertEqual(ts[clamp["outputs"][0]][1:], ts[clamp["inputs"][0]][1:])
                else:
                    self.assertEqual(ops, before)
                    for i in range(1, 17, 2):
                        self.assertAlmostEqual(float(ts[i][4]) * int(ts[i][5]), 3)
                        self.assertEqual(ts[i+1], old_ts[i+1])

    def test_invalid_layout_rejected_before_modification(self):
        ops, ts = graph(31, 16)
        ops[-2]["params"][1]["value"] = 2
        original = deepcopy((ops, ts))
        for mode in am.MODES[1:]:
            with self.assertRaises(ValueError):
                am.transform(ops, ts, "preset-a", mode, 3)
            self.assertEqual((ops, ts), original)

    def test_rebuild_subset_keeps_the_source_and_filters_chains(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            src = root / "stock"
            ops, tensors = graph(31, 16)
            resolutions = ["320", "384", "512"]
            presets = build_presets_for_graphs(resolutions)
            graphs, specs = [], []
            for key in resolutions:
                name = "g_" + key
                folder = src / "graphs" / name
                folder.mkdir(parents=True)
                am.save(folder / "graph.json", ops)
                (folder / "tensors.txt").write_text("".join(" ".join(t) + "\n" for t in tensors))
                weights = f"weights_{name}.bin"
                (src / weights).write_bytes(key.encode())
                graphs.append(dict(name=name, res_key=key, nodes=len(ops), weights_file=weights))
                specs.append(dict(name=name, graph=f"graphs/{name}", graph_options=dict(opt_level=3)))
            am.save(src / "session.json", dict(preset="preset-a", graphs=specs, graph_options={},
                    bench_chains=[[p["pass1"], p["pass2"]] for p in presets if p["is_2x"]]))
            am.save(src / "unified_manifest.json", dict(preset="preset-a", graphs=graphs, presets=presets,
                                                       default_preset="1x_512"))
            for mode in ("clipped", "narrow"):
                dst = root / mode
                am.stage(src, dst, mode, {"320", "384"}, root / "sdk")
                manifest = am.read(dst / "unified_manifest.json")
                session = am.read(dst / "session.json")
                check_attention_bundle(dst, manifest, session)
                self.assertEqual(len(session["bench_chains"]), 3)
                self.assertEqual(session["graph_options"]["rpc_polling_us"], 1000)
                self.assertEqual(manifest["default_preset"], "1x_320")
                self.assertEqual((dst / "cpu_front_back_weights.bin").read_bytes(), b"320")
                self.assertFalse((dst / "graphs/g_512").exists())
                self.assertEqual(am.load_graph(src / "graphs/g_320"), (ops, tensors))
                with self.assertRaises(ValueError):
                    am.stage(dst, root / "repeat", mode, None, root / "sdk")
                manifest["presets"].pop()
                with self.assertRaises(AssertionError):
                    check_attention_bundle(dst, manifest, session)

    def test_launch_variant(self):
        with tempfile.TemporaryDirectory() as tmp, patch.object(am, "ROOT", Path(tmp)), \
                patch.object(overlay, "build_overlay", return_value="test"), \
                patch.object(overlay, "_run_overlay", return_value=0) as run:
            folder = am.variant_path("unified", "narrow")
            (folder / "context").mkdir(parents=True)
            (folder / "context/context.bin").touch()
            am.save(folder / "unified_manifest.json", dict(attention="narrow", presets=[dict(id="1x_320")]))
            with patch("sys.argv", ["overlay", "--skip-dep-check", "--sync", "--attention", "narrow",
                                    "--preset", "1x_320"]):
                self.assertEqual(overlay.main(), 0)
            cmd = run.call_args.args[0]
            self.assertEqual(cmd[cmd.index("--config")+1], str(folder))
            self.assertIn("--explicit-family", cmd)
            with self.assertRaises(ValueError):
                am.validate_selection(folder, "clipped", None)
            with self.assertRaises(ValueError):
                am.validate_selection(folder, "narrow", "1x_640")

    def test_window_permutation_commutes_with_projection(self):
        rng = np.random.default_rng(15)
        for rows, nw in ((4, 48), (6, 64)):
            x = rng.normal(size=(rows, 8, nw, 8, 32)).astype("f")
            w = rng.normal(size=(32, 32)).astype("f")
            def pack(data):
                return data.transpose(0, 2, 1, 3, 4).reshape(1, rows*nw, 64, 32)
            # Fix reduction order explicitly. BLAS may select different
            # accumulation paths for different row positions or strides.
            def project(data):
                result = np.zeros_like(data)
                for i in range(32):
                    result += data[..., i:i+1] * w[i]
                return result
            np.testing.assert_array_equal(pack(project(x)), project(pack(x)))
            direct_k = x.transpose(0, 2, 4, 1, 3).reshape(1, rows*nw, 32, 64)
            np.testing.assert_array_equal(direct_k, pack(x).swapaxes(-1, -2))
