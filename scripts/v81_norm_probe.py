"""Weight-free U16 normalization reference for a prospective native V81 kernel.

Compare the same vectors in multiple legal row layouts on the installed HTP.
No plugin loading. Only the standard QNN compiler and runtime are used.
"""
from pathlib import Path
import tempfile
import numpy as np

from scripts import dragonfly_v81 as df, fidelity_control as fc
from scripts.tune_npu_strips import ROOT, invoke, read, require, save


def graph(rows, cols):
    shape = ["4", "1", str(rows), str(cols), "32", "-"]
    ts = [["vectors", "1", "16", "0", "0.0015", "32912", *shape],
          ["normalized", "2", "16", "0", "0.000031", "32768", *shape]]
    nodes = [dict(name="q_norm", type="L2Norm", inputs=[0], outputs=[1],
                  params=[dict(name="axis", value=3, kind="uint"),
                          dict(name="epsilon", value=1e-6, kind="float")])]
    require(df.lint_graph(nodes, ts)["ok"], "Invalid norm graph")
    return nodes, ts


def vectors(count):
    x = np.random.default_rng(12).integers(-2048, 2049, (count, 32), dtype=np.int32)
    x[:4] = 0
    x[1, 0], x[2, 1], x[3, 2] = 1, -1, 30000
    x[4] = np.arange(-16, 16)
    return (x + 32912).astype("<u2")


def reference(raw):
    x = (raw.astype(np.float64) - 32912) * .0015
    norm = np.maximum(np.linalg.norm(x, axis=-1, keepdims=True), 1e-6)
    return np.clip(np.rint(x / norm / .000031) + 32768, 0, 65535).astype("<u2")


def two_step_reference(raw):
    """Approximate FP32 inverse square root for comparison only, never for playback."""
    centered = raw.astype(np.int64) - 32912
    sums = np.maximum((centered * centered).sum(axis=-1), 1).astype(np.float32)
    inv = (np.uint32(0x5f375a86) - (sums.view(np.uint32) >> 1)).view(np.float32)
    for _ in range(2):
        inv *= np.float32(1.5) - np.float32(.5) * sums * inv * inv
    gain = inv * (np.float32(1) / np.float32(.000031))
    codes = np.trunc(centered.astype(np.float32) * gain[..., None])
    return np.clip(codes + 32768, 0, 65535).astype("<u2")


def run(home):
    exe, env, _ = fc.tools()
    cfg = dict(format="dlss5_hexagon_unified_v1", preset="preset-a", share_mode="same_name",
               context_options=dict(weight_sharing=False),
               graph_options=dict(vtcm_mb=8, opt_level=3, rpc_polling_us=1000, dcvs_burst=True,
                                  sleep_latency_us=10, hmx_timeout_us=30000, zero_copy_ion=True),
               graphs=[], bench_chains=[])
    cases = {}
    for width, height, feature_width in ((448, 16, 28), (512, 20, 32)):
        count = height * feature_width * 8
        for cols in (8, 1, 2, 4, 16, 32, 64, feature_width * 8):
            name = f"norm_{width}_{cols}"
            path = home / "graphs" / name
            path.mkdir(parents=True)
            nodes, ts = graph(count // cols, cols)
            save(path / "graph.json", nodes)
            save(path / "axis_scales.json", {})
            (path / "tensors.txt").write_text("".join(" ".join(t)+"\n" for t in ts), encoding="ascii")
            cfg["graphs"].append(dict(name=name, graph="graphs/"+name,
                                      graph_options=dict(dlbc=True, opt_level=3)))
            cases[name] = (width, count)
    save(home / "session.json", cfg)
    invoke(exe, home, ["--compile-multi"], home/"compile.log", env)
    invoke(exe, home, ["--bench-multi", "128"], home/"bench.log", env)
    bench = read(home / "bench.json")
    require(bench["fixed_power_applied"] and bench["zero_copy_ion"], "Power/ION unavailable")
    save(home / "manifest.json", {"frames": [{"in": "input.raw", "out": "output.raw"}]})
    baseline, results = {}, {}
    for name, (width, count) in cases.items():
        x = vectors(count)
        x.tofile(home / "input.raw")
        (home / "output.raw").unlink(missing_ok=True)
        invoke(exe, home, ["--infer-graph", name, home], home/"infer.log", env)
        y = np.fromfile(home/"output.raw", "<u2").reshape(x.shape)
        err = np.abs(y.astype(np.int32) - reference(x))
        centered = x.astype(np.float64) - 32912
        denom = np.maximum(np.linalg.norm(centered, axis=-1, keepdims=True), 1e-6)
        trunc = np.trunc(centered / denom / .000031) + 32768
        results[name] = dict(median_us=1000*bench["graphs"][name]["qnn_ms"]["median"],
                             two_step_mismatches=int(np.count_nonzero(two_step_reference(x) != y)),
                             baseline_equal=bool(np.array_equal(y, baseline.setdefault(width, y))),
                             truncated_mismatches=int(np.count_nonzero(trunc != y)),
                             ref_mismatches=int(np.count_nonzero(err)), max_lsb=int(err.max()),
                             typical_max_lsb=int(err[5:].max()), vectors=count)
    return results


if __name__ == "__main__":
    out = ROOT / "results/v81_norm_probe"
    out.mkdir(exist_ok=True, parents=True)
    with fc.device(), tempfile.TemporaryDirectory(dir=out) as tmp:
        data = run(Path(tmp))
        save(out / "report.json", data)
        for k, v in data.items():
            print(k, v)
        require(all(v["baseline_equal"] for v in data.values()), "Row geometry changed U16 output")
