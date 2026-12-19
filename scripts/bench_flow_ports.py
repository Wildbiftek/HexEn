"""Generated-frame lab for pretrained motion ports. Run from a source checkout."""

import argparse
import subprocess
import time
from pathlib import Path

import numpy as np

from nrprobe.dependency_check import detect_host_htp_arch
from scripts import fidelity_control as fc
from scripts.bench_motion_htp import fractional
from scripts.effect_replay import scene
from scripts.flow_graph import lower
from scripts.run_universal_overlay import COMPILER, build_overlay, overlay_compile_command
from scripts.tune_npu_strips import invoke, read, require, save


def bridge(root, sdk):
    out = root / "flow.dll"
    source = fc.ROOT / "native" / "teacher_v35_unified_bench.cpp"
    if not out.is_file() or out.stat().st_mtime < max(
        *(
            source.with_name(n).stat().st_mtime
            for n in (source.name, "flow_lab.hpp", "neuflow_trial.hpp", "motion_sme.S")
        )
    ):
        subprocess.run(
            [
                COMPILER,
                "-shared",
                "-O3",
                "-static",
                "-std=c++17",
                "-DHEXEN_FLOW_LAB",
                "-D_WIN32_WINNT=0x0A00",
                "-march=armv8.6-a+fp16+dotprod+i8mm",
                "-Inative",
                "-Inative/third_party",
                "-I" + str(sdk.parent.parent / "include/QNN"),
                source,
                source.with_name("motion_sme.S"),
                "-o",
                out,
                "-lbcrypt",
                "-lversion",
                "-ladvapi32",
            ],
            check=True,
        )
    return out


def turn(t, rate):
    """Rigid camera rotation, a moving foreground object and a stationary marker."""
    y, x = np.mgrid[-300:300, -480:480].astype(np.float32)
    angle = t * rate
    u = x * np.cos(angle) + y * np.sin(angle)
    v = y * np.cos(angle) - x * np.sin(angle)
    value = (
        116
        + 28 * np.sin(u * 0.082 + v * 0.097)
        + 33 * np.sin(0.17 * v) * np.cos(0.13 * u)
        + 17 * np.cos(0.31 * u - 0.26 * v)
    )
    pic = np.stack([value + 26 * np.cos(0.13 * v), value + 23, value - 10, np.full_like(x, 255)], -1)
    z = x - 20 * t
    region = (abs(z) < 68) & (abs(y - 70) < 91)
    pic[region, :3] = np.stack(
        [62 + 21 * np.sin(0.19 * z), 81 + 31 * np.cos(0.13 * y), 195 + 28 * np.cos(0.21 * z)], -1
    )[region]
    pic[296:304, 479:481, :3] = 255
    return np.clip(pic, 0, 255).astype("u1")


def challenge(t, angle, dx):
    """Different texture and occlusion geometry. Deliberately include combined motions."""
    y, x = np.mgrid[-300:300, -480:480].astype(np.float32)
    u = (x + t * dx) * np.cos(angle * t) + y * np.sin(angle * t)
    v = y * np.cos(angle * t) - (x + t * dx) * np.sin(angle * t)
    values = (
        117
        + 29 * np.sin(0.109 * u) * np.cos(0.16 * v)
        + 31 * np.cos(0.039 * u - 0.077 * v)
        + 22 * np.sin(0.19 * u + 0.091 * v)
    )
    rgb = np.stack([values - 21, values + 17, values + 32 * np.sin(0.135 * u), np.full_like(x, 255)], -1)
    obj = (x + 126 - 9 * t) ** 2 + (y - 57 + 3 * t) ** 2 < 91**2
    rgb[obj, :3] = np.stack(
        [188 + 27 * np.sin(0.2 * (x - 9 * t)), 104 + 36 * np.cos(0.27 * (y + 3 * t)), 67 + 0.02 * x], -1
    )[obj]
    rgb[40:46, 620:791, :3] = 230
    return rgb.astype("u1")


def build_inputs(root, holdout=False):
    rows = []

    def case(tag, images):
        i = len(rows)
        for j, x in enumerate(images):
            np.ascontiguousarray(x).tofile(root / f"{i}-{j}.bgra")
        rows.append(tag)

    for i in (3, 9, 15, 19, 27, 33):
        for fn in (scene, fractional):
            case("calibrate", [fn(t, 43) for t in [i - 1, i + 1, i]])
    for fn in (scene, fractional):
        for i in (5, 9, 13, 17, 21, 27, 31, 33):
            case(fn.__name__, [fn(t, 11) for t in (i - 1, i + 1, i)])
    y, x = np.mgrid[:600, :966].astype(np.float32)
    v = (
        105
        + 25 * np.sin(x * 0.104 + y * 0.07)
        + 28 * np.cos(x * 0.19 - y * 0.14)
        + 19 * np.sin(x * 0.51 + y * 0.11)
    )
    rgb = np.stack([v - 14, v, v + 24, np.full_like(v, 255)], -1).astype("u1")

    def shift(t):
        i = int(t)
        if i == t:
            return rgb[:, i : i + 960]
        return ((1 + i - t) * rgb[:, i : i + 960] + (t - i) * rgb[:, i + 1 : i + 961]).astype("u1")

    for t in (4.5, 5, 6):
        for a, b in [(0, t), (t, 0)]:
            case("pan" + str(t), [shift(a), shift(b), shift(t / 2)])
    for rate in (0.017, -0.032):
        for t in (-4, -1, 2, 5):
            case("turn", [turn(t + j, rate) for j in (-1, 1, 0)])
    if holdout:
        for tag, rates, dx in (
            ("roll", (0.009, -0.012, 0.022, -0.027, 0.035, -0.038), 0),
            ("combined", (0.013, -0.02, 0.03, -0.036), 4),
            ("translation", (0, 0, 0, 0), 3),
        ):
            for i, rate in enumerate(rates):
                t = i - 2
                case(
                    tag, [challenge(t + j, rate, dx + i if tag == "translation" else dx) for j in (-1, 1, 0)]
                )
    save(root / "cases.json", rows)


def native(root):
    frames = []
    tags = read(root / "cases.json")
    for i, tag in enumerate(tags):
        for j in range(2):
            frames.append(dict(in_bgra=str(root / f"{i}-{j}.bgra"), out_bgra=str(root / f"out-{j}.bgra")))
            if j == 1:
                frames[-1]["out_bgra"] = str(root / f"mid-{i}.bgra")
    log = root / "timing.json"
    save(root / "spec.json", dict(width=960, height=600, frames=frames, report_json=str(log)))
    subprocess.run([build_overlay(), "--frame-gen-only", "--render-batch", root / "spec.json"], check=True)
    data = []
    for i, (tag, r) in enumerate(zip(tags, read(log)["frames"][1::2], strict=True)):
        if tag == "calibrate":
            continue
        require(r["emitted"], f"Missing native midpoint {i}")

        def rgb(path):
            return np.fromfile(root / path, np.uint8).reshape(600, 960, 4)[:, :, :3].astype(float)

        data.append(
            dict(tag=tag, ms=r["ms"], mae=float(abs(rgb(f"mid-{i}.bgra") - rgb(f"{i}-2.bgra")).mean()))
        )
    save(root / "native.json", data)


def rife_weights(path, home):
    import onnx

    model = onnx.load(path, load_external_data=False)
    require(
        all(t.data_location != onnx.TensorProto.EXTERNAL for t in model.graph.initializer),
        "Expected a self-contained ONNX graph",
    )
    # The standard export keeps both displacement fields and mask internal.
    # Expose them for the independent ONNX Runtime parity test only.
    names = ["/flownet/Concat_10_output_0", "/flownet/Concat_11_output_0", "/flownet/Sigmoid_output_0"]
    if len(model.graph.output) == 1:
        tensors = {out for node in model.graph.node for out in node.output}
        require(set(names) <= tensors, "Unrecognized RIFE output tensors")
        for name in names:
            model.graph.output.append(
                onnx.helper.make_tensor_value_info(
                    name, model.graph.output[0].type.tensor_type.elem_type, None
                )
            )
        path = home / "reference.onnx"
        onnx.save(model, path)
    require([x.name for x in model.graph.output][1:] == names, "Unexpected flow output order")
    w = {t.name: onnx.numpy_helper.to_array(t) for t in model.graph.initializer}
    blocks = [n for n in model.graph.node if n.op_type in ("Conv", "ConvTranspose")]
    require(len(blocks) == 52, "Expected 4.22 Lite flow export")
    arrays = {}
    for i, node in enumerate(blocks[:8:2] + blocks[8:]):
        for key, inp in zip(("w", "b"), node.input[1:], strict=True):
            arrays[key + str(i)] = w[inp].astype("f")
    np.savez(home / "rife.npz", **arrays)
    return path.resolve()


def summarize(baseline, device, model):
    """Summarize paired output. The route is a replay, not a live scheduling result."""
    rows = []
    for a, b in zip(baseline, device, strict=True):
        require(a["tag"] == b["tag"], "Native/model pairs misaligned")
        require(b["htp_ms"] > 0 and b["steps"], "Missing hardware measurements")
        name = b["tag"]
        if name.startswith("pan"):
            name = "pan"
        selected = bool(b["roll"])
        row = dict(
            tag=name,
            selected=selected,
            matcher_ms=a["ms"],
            htp_ms=b["htp_ms"],
            gate_ms=b["roll_ms"],
            model_ms=b["model_ms"],
            native=a["mae"],
            learned=b["native_mae"],
            routed=b["native_mae"] if selected else a["mae"],
            rigid=b["rotate_mae"] if selected else a["mae"],
            drift=b["flow_error"],
            render_diff=b["warp_diff"],
        )
        if model in ("ifr", "rife"):
            row.update(cpp_ms=b["native_ms"], cpp_htp_ms=b["native_htp_ms"])
        require(all(np.isfinite(v) for k, v in row.items() if k != "tag"), "Non-finite measurement")
        rows.append(row)
    require(bool(rows), "No measurement pairs")

    def stats(part):
        out = dict(count=len(part), selected=sum(x["selected"] for x in part))
        for key in part[0].keys() - {"tag", "selected"}:
            values = [x[key] for x in part]
            if key in ("learned", "native", "routed", "rigid"):
                out[key] = float(np.mean(values))
            else:
                out[key] = float(np.median(values))
                out[key + "_p95"] = float(np.percentile(values, 95))
        return out

    groups = {t: [r for r in rows if r["tag"] == t] for t in sorted({r["tag"] for r in rows})}
    groups["screen"] = [r for r in rows if r["tag"] in ("turn", "scene", "fractional", "pan")]
    groups["holdout"] = [r for r in rows if r["tag"] in ("roll", "combined", "translation")]
    return {name: stats(part) for name, part in groups.items() if part}


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("model", choices=["rife", "neu", "fast", "ifr"])
    p.add_argument("--arm-python", type=Path, required=True)
    p.add_argument(
        "--source", type=Path, required=True, help="Trusted local model export or source directory"
    )
    p.add_argument("--width", type=int, choices=[192, 384], default=192)
    p.add_argument("--levels", type=int, help="RIFE stages (1-4) or NeuFlow fine iterations (1-8)")
    p.add_argument("--cpu-only", action="store_true")
    p.add_argument(
        "--holdout", action="store_true", help="Add 14 independent rotation and translation comparisons"
    )
    p.add_argument(
        "--native-neu",
        action="store_true",
        help="Build the separate trial player and compare NEON, SME and packed SME on V81",
    )
    args = p.parse_args()
    if args.native_neu and (
        args.model != "neu" or args.width != 384 or args.levels not in (None, 8) or args.cpu_only
    ):
        p.error("--native-neu requires neu, --width 384, eight updates and a V81 device")
    with fc.device():
        benchmark(p, args)


def benchmark(p, args):
    limit = {"rife": 4, "neu": 8}.get(args.model)
    if args.levels is not None and (not limit or not 1 <= args.levels <= limit):
        p.error("Levels must be 1-4 for RIFE or 1-8 for NeuFlow")
    if args.levels is None:
        args.levels = limit or 1
    root = fc.ROOT / "results" / "flow-lab" / ("validation" if args.holdout else "turn")
    root.mkdir(parents=True, exist_ok=True)
    build_inputs(root, args.holdout)
    home = root / str(time.time_ns())
    home.mkdir()
    print(home.name, flush=True)
    save(home / "config.json", dict(model=args.model, width=args.width, levels=args.levels))
    native(root)
    save(home / "baseline.json", read(root / "native.json"))
    source = rife_weights(args.source, home) if args.model == "rife" else args.source.resolve()
    cmd = [
        args.arm_python.resolve(),
        "-B",
        Path(__file__).with_name("flow_trial.py"),
        home,
        args.model,
        source,
        str(args.width),
        str(args.levels),
    ]
    subprocess.run([*cmd, "prepare"], check=True, timeout=360)
    if args.cpu_only:
        return
    require(detect_host_htp_arch() == "v81", "Local V81 required")
    lower(home)
    exe, env, lib = fc.tools()
    dll = bridge(root, lib)
    invoke(exe, home, ["--compile-multi"], home / "compile.log", env)
    invoke(exe, home, ["--bench-multi", "80"], home / "bench.log", env)
    info = read(home / "bench.json")
    require(info["fixed_power_applied"] and info["zero_copy_ion"], "No HTP vote or ION")
    print("medians", {k: round(v["qnn_ms"]["median"], 4) for k, v in info["graphs"].items()}, flush=True)
    subprocess.run([*cmd, "device"], env=env, check=True, timeout=360)
    report = summarize(read(home / "baseline.json"), read(home / "device.json"), args.model)
    save(home / "summary.json", report)
    if args.native_neu:
        subprocess.run(
            [
                args.arm_python.resolve(),
                "-B",
                Path(__file__).with_name("bench_neu_native.py"),
                home,
                "neon",
                "sme",
                "packed",
                "dual",
                "dual",
                "packed",
                "sme",
                "neon",
            ],
            env=env,
            check=True,
            timeout=360,
        )
        command = overlay_compile_command(
            COMPILER, fc.ROOT / "native" / "universal_hexagon_overlay.cpp", root / "neu_trial.exe"
        )
        subprocess.run([*command, "-DHEXEN_NEU_TRIAL", dll], cwd=fc.ROOT, check=True, timeout=240)
    for key in ("screen", "holdout"):
        if key in report:
            print(key, report[key])


if __name__ == "__main__":
    main()
