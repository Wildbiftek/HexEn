"""ARM-only inference child. No screen, network or game access."""

import json
import sys
from pathlib import Path
from time import perf_counter

import numpy as np


def main():
    import torch
    import torch.nn.functional as F

    sys.path.insert(0, str(Path(__file__).resolve().parent))
    from flow_runtime import Renderer, Rife, Trace, grid, resize, warp

    torch.set_num_threads(4)
    torch.set_num_interop_threads(1)
    torch.set_grad_enabled(False)
    home, model, src, width, levels, mode = sys.argv[1:]
    home = Path(home)
    root = home.parent
    src = Path(src)
    w = int(width)
    height = w * 5 // 8
    h = (height + 31) // 32 * 32
    if model == "fast":
        h = (height + 63) // 64 * 64
    g = Trace(home)
    if model == "rife":
        engine = Rife(g, h, w, int(levels))
        if mode == "prepare" and int(levels) == 4:
            import onnxruntime as ort

            opts = ort.SessionOptions()
            opts.intra_op_num_threads = 4
            opts.add_session_config_entry("session.intra_op.allow_spinning", "0")
            net = ort.InferenceSession(str(src), opts, providers=["CPUExecutionProvider"])
    else:
        from flow_adapters import load

        engine = load(model, g, src, h, w, int(levels))
    shape = grid(600, 960)
    unit = torch.tensor([2 / (w - 1), 2 / (height - 1)]).view(1, 2, 1, 1)

    def image(i, j):
        frame = np.fromfile(root / f"{i}-{j}.bgra", "u1").reshape(600, 960, 4)
        return torch.from_numpy(frame[:, :, 2::-1].copy()).permute(2, 0, 1)[None].float() / 255

    def prep(x):
        return F.pad(resize(x, (height, w)), (0, 0, 0, h - height), mode="replicate").contiguous()

    def upscale(x):
        return resize(x[:, :, :height], (600, 960))

    def run(renderer=None):
        data = []
        for i, tag in enumerate(json.loads((root / "cases.json").read_text())):
            if tag == "calibrate" and mode == "device" and i > 1:
                continue
            a, b, t = [image(i, j) for j in range(3)]
            g.active = mode == "prepare" and tag == "calibrate"
            g.times.clear()
            g.audit = i == 0
            start = perf_counter()
            x, y = prep(a), prep(b)
            begin = perf_counter()
            left, right, m = engine(x, y)
            step = perf_counter()
            d1, d2 = upscale(left * unit), upscale(right * unit)
            pa, pb = warp(a, d1, shape), warp(b, d2, shape)
            mask = upscale(m)
            base = (a - b).abs().mean(1, True)
            accept = (base > 2 / 255) & ((pa - pb).abs().mean(1, True) < base + 4 / 255)
            out = torch.where(accept, pa * mask + pb * (1 - mask), (a + b) * 0.5)
            finish = perf_counter()
            if model == "rife" and mode == "prepare" and int(levels) == 4 and i in (0, 12, 21, 30):
                feeds = dict(
                    img0=x.numpy(),
                    img1=y.numpy(),
                    timestep=np.full((1, 1, 1, 1), 0.5, np.float32),
                    tenFlow_div=np.array([(w - 1) * 0.5, (h - 1) * 0.5], np.float32),
                    backwarp_tenGrid=grid(h, w).permute(0, 3, 1, 2).contiguous().numpy(),
                )
                _, ll, rr, mm = net.run(None, feeds)
                drift = max(
                    abs(ll - left.numpy() * np.array([2 / (w - 1), 2 / (h - 1)]).reshape(1, 2, 1, 1)).max(),
                    abs(rr - right.numpy() * np.array([2 / (w - 1), 2 / (h - 1)]).reshape(1, 2, 1, 1)).max(),
                    abs(mm - m.numpy()).max(),
                )
                print("ONNX check", i, drift, flush=True)
                if drift > 0.002:
                    raise ValueError("RIFE adapter mismatch")
            if tag == "calibrate":
                continue
            mae = (out - t).abs().mean().item() * 255
            field = torch.cat((left, right, m), 1).numpy()
            path = home / f"float{i}.raw"
            row = dict(tag=tag, mae=mae, ms=1000 * (finish - start), model_ms=1000 * (step - begin))
            if mode == "device":
                if not g.times or not np.isfinite(field).all():
                    raise ValueError("No valid HTP output")
                row.update(renderer.measure(i, field, out))
                ref = np.fromfile(path, "<f4").reshape(field.shape)
                diff = np.abs(ref - field)
                row.update(
                    steps=list(g.times),
                    htp_ms=sum(v for k, v in g.times),
                    flow_error=float(diff[:, :4].mean()),
                    mask_error=float(diff[:, 4].mean()),
                )
            else:
                field.tofile(path)
            data.append(row)
        if mode == "prepare":
            (home / "stages.json").write_text(json.dumps(g.stages))
        (home / f"{mode}.json").write_text(json.dumps(data, indent=2))
        print(
            mode,
            {
                k: round(float(np.median([r[k] for r in data])), 4)
                for k in (
                    "ms",
                    "model_ms",
                    "htp_ms",
                    "flow_error",
                    "mask_error",
                    "native_ms",
                    "native_htp_ms",
                    "native_mae",
                    "warp_diff",
                    "field_diff",
                )
                if k in data[0]
            },
            {
                k: round(float(np.mean([r["mae"] for r in data if r["tag"] == k])), 4)
                for k in sorted({r["tag"] for r in data})
            },
            flush=True,
        )

    if mode == "prepare":
        run()
    else:

        def device():
            renderer = Renderer(g, w, int(levels) if model == "rife" else -1 if model == "ifr" else 0)
            try:
                run(renderer)
            finally:
                renderer.close()

        g.session(root / "flow.dll", device)


if __name__ == "__main__":
    main()
