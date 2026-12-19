"""ARM64 PyTorch calibration and persistent V81 calls for motion experiments."""

import ctypes as c
import json
import time
import traceback

import numpy as np
import torch
import torch.nn.functional as F


def grid(h, w):
    return torch.stack(torch.meshgrid(torch.linspace(-1, 1, w), torch.linspace(-1, 1, h), indexing="xy"), -1)[
        None
    ]


def resize(t, size):
    return F.interpolate(t, size=size, mode="bilinear", align_corners=False)


def warp(t, flow, base):
    return F.grid_sample(t, base + flow.permute(0, 2, 3, 1), padding_mode="border", align_corners=True)


class Trace:
    """Record only graph-local NHWC ops. Recurrent passes share weights and calibration."""

    def __init__(self, home):
        self.home = home
        self.stages = {}
        self.active = False
        self.device = None
        self.times = []

    def block(self, name, x, fn, unit=False):
        if self.device:
            result = self.execute(name, x)
            if getattr(self, "audit", False):
                expected = fn(x)

                def items(a):
                    return a if isinstance(a, tuple) else (a,)

                for a, b in zip(items(result), items(expected), strict=True):
                    print(
                        "audit",
                        name,
                        float((a - b).abs().mean()),
                        float(b.abs().mean()),
                        float(a.abs().max()),
                        float(b.abs().max()),
                        flush=True,
                    )
            return result
        if not self.active:
            return fn(x)
        self.name = name
        self.steps = self.stages.setdefault(name, [])
        self.first = not self.steps
        self.ids = {}
        self.keep = []
        self.op("input", x, [], unit=unit)
        y = fn(x)
        if len(self.keep) != len(self.steps):
            raise ValueError("Unstable partition")
        for value in y if isinstance(y, tuple) else (y,):
            self.steps[self.ids[id(value)]]["output"] = True
        self.keep.clear()
        return y

    def op(self, kind, y, xs, **attrs):
        if self.active:
            i = len(self.keep)
            shape = [1, *y.shape[2:], y.shape[1]]
            src = [self.ids[id(x)] for x in xs]
            if self.first:
                self.steps.append(dict(op=kind, src=src, dims=shape, peak=0, **attrs))
            step = self.steps[i]
            if step["op"] != kind or step["dims"] != shape or step["src"] != src:
                raise ValueError("Partition shape or operands changed")
            if "bound" in attrs:
                step["bound"] = max(step["bound"], attrs["bound"])
            step["peak"] = max(step["peak"], float(y.abs().max()))
            self.keep.append(y)
            self.ids[id(y)] = i
        return y

    def conv(self, x, w, b=None, stride=1, pad=1):
        if self.active and self.first:
            root = self.home / self.name
            root.mkdir(exist_ok=True)
            i = len(self.keep)
            w.permute(2, 3, 1, 0).contiguous().numpy().tofile(root / f"{i}w.raw")
            (b if b is not None else torch.zeros(len(w))).numpy().tofile(root / f"{i}b.raw")
        return self.op(
            "conv",
            F.conv2d(x, w, b, stride, pad),
            [x],
            shape=[*w.shape[2:], w.shape[1], w.shape[0]],
            stride=stride,
            pad=pad,
        )

    def module(self, x, m):
        return self.conv(x, m.weight, m.bias, m.stride[0], m.padding[0])

    def act(self, x, alpha=0.1):
        return self.op("act", F.leaky_relu(x, alpha), [x], alpha=alpha)

    def prelu(self, x, slope):
        if not self.active:
            return F.prelu(x, slope)
        # V81 mishandled varying signed U16 slopes. Apply channel diagonals
        # as 1x1 filters with independent output scales instead.
        pos = self.act(x, 0)
        neg = self.add(x, self.conv(pos, -torch.eye(len(slope))[:, :, None, None], pad=0))
        return self.add(pos, self.conv(neg, torch.diag(slope)[:, :, None, None], pad=0))

    def cat(self, *xs):
        return self.op("cat", torch.cat(xs, 1), xs)

    def cut(self, x, start, count):
        return self.op("cut", x[:, start : start + count], [x], start=start)

    def attention(self, q, k, v):
        # One batch, one head, L tokens. The compiler sees [1,1,L,C].
        def mat(t):
            return t.permute(0, 2, 3, 1)

        logits = mat(q) @ mat(k).transpose(-1, -2)
        out = (logits.softmax(-1) @ mat(v)).permute(0, 3, 1, 2)
        return self.op("attention", out, [q, k, v], bound=float(logits.abs().max()))

    def pool(self, x):
        return self.op("pool", F.avg_pool2d(x, 2), [x])

    def up(self, x, nearest=True):
        y = F.interpolate(x, scale_factor=2, mode="nearest" if nearest else "bilinear")
        return self.op("up", y, [x], nearest=nearest)

    def add(self, x, y):
        return self.op("add", x + y, [x, y])

    def shuffle(self, x):
        return self.op("shuffle", F.pixel_shuffle(x, 2), [x])

    def deconv(self, x, w, b):
        # Exact 4x4 stride-2 transpose convolution via four 3x3 polyphase filters.
        if not self.active:
            return F.conv_transpose2d(x, w, b, stride=2, padding=1)
        ni, no, _, _ = w.shape
        kernel = w.new_zeros(no, 2, 2, ni, 3, 3)
        for j in range(4):
            for i in range(4):
                kernel[:, (j + 1) % 2, (i + 1) % 2, :, 2 - (j + 1) // 2, 2 - (i + 1) // 2] = w[:, :, j, i].T
        y = self.shuffle(self.conv(x, kernel.reshape(no * 4, ni, 3, 3), b.repeat_interleave(4)))
        if self.first:
            torch.testing.assert_close(
                y, F.conv_transpose2d(x, w, b, stride=2, padding=1), rtol=0.0002, atol=0.0003
            )
        return y

    def execute(self, name, x):
        spec = self.meta[name]
        outputs = [[] for _ in spec["outputs"]]
        for frame in x.split(1):
            st = spec["inputs"][0]
            value = frame.permute(0, 2, 3, 1).contiguous().numpy()
            if list(value.shape) != st["shape"]:
                raise ValueError(f"{name} shape mismatch")
            data = np.clip(np.rint(value / st["scale"]) + st["zp"], 0, 65535).astype("<u2")
            arrays = [data] + [np.empty(u["shape"], dtype="<u2") for u in spec["outputs"]]
            n = len(arrays)
            ms = self.device(
                self.ctx,
                name.encode(),
                (c.c_void_p * n)(*[a.ctypes.data for a in arrays]),
                (c.c_size_t * n)(*[a.nbytes for a in arrays]),
                n,
            )
            if ms < 0:
                raise RuntimeError(f"HTP {name} failed: {ms}")
            self.times.append((name, ms))
            for dest, out, result in zip(outputs, arrays[1:], spec["outputs"]):
                dest.append(
                    torch.from_numpy((out.astype("f") - result["zp"]) * np.float32(result["scale"])).permute(
                        0, 3, 1, 2
                    )
                )
        values = tuple(a[0] if len(a) == 1 else torch.cat(a) for a in outputs)
        return values[0] if len(values) == 1 else values

    def session(self, dll, fn):
        self.meta = json.loads((self.home / "layout.json").read_text())
        self.lib = lib = c.CDLL(str(dll.resolve()))
        execute = c.CFUNCTYPE(
            c.c_double, c.c_void_p, c.c_char_p, c.POINTER(c.c_void_p), c.POINTER(c.c_size_t), c.c_size_t
        )
        trial = c.CFUNCTYPE(c.c_int, c.c_void_p, execute)

        @trial
        def run(ctx, invoke):
            self.ctx = ctx
            self.device = invoke
            try:
                fn()
                return 0
            except BaseException:
                traceback.print_exc()
                return 1
            finally:
                self.device = None

        lib.flow_trial.argtypes = [c.c_wchar_p, trial]
        lib.flow_trial.restype = c.c_int
        if lib.flow_trial(str(self.home), run):
            raise RuntimeError("V81 motion session failed")


class Rife:
    def __init__(self, g, h, w, levels=4):
        self.g = g
        self.size = (h, w)
        self.base = grid(h, w)
        self.norm = torch.tensor([2 / (w - 1), 2 / (h - 1)]).view(1, 2, 1, 1)
        arrays = np.load(g.home / "rife.npz", allow_pickle=False)
        self.weights = [
            (torch.from_numpy(arrays[f"w{i}"]), torch.from_numpy(arrays[f"b{i}"])) for i in range(48)
        ]
        self.levels = levels

    def encode(self, x):
        for i in range(3):
            x = self.g.act(self.g.conv(x, *self.weights[i], 2 if i == 0 else 1), 0.2)
        return self.g.deconv(x, *self.weights[3])

    def step(self, x, level):
        i = 4 + 11 * level
        for k in range(2):
            x = self.g.act(self.g.conv(x, *self.weights[i + k], 2), 0.2)
        for k in range(2, 10):
            x = self.g.act(self.g.add(self.g.conv(x, *self.weights[i + k]), x), 0.2)
        return self.g.shuffle(self.g.deconv(x, *self.weights[i + 10]))

    def __call__(self, a, b):
        fa = self.g.block("enc", a, self.encode, True)
        fb = self.g.block("enc", b, self.encode, True)
        mid = torch.full_like(a[:, :1], 0.5)
        x = torch.cat((a, b, fa, fb, mid), 1)
        flow = None
        y = None
        for level in range(self.levels):
            scale = 8 >> level
            size = tuple(i // scale for i in self.size)
            if level:
                left = warp(torch.cat((a, fa), 1), flow[:, :2] * self.norm, self.base)
                right = warp(torch.cat((b, fb), 1), flow[:, 2:] * self.norm, self.base)
                x = torch.cat((left[:, :3], right[:, :3], left[:, 3:], right[:, 3:], mid, y[:, 4:]), 1)
            x = resize(x, size)
            if level:
                x = torch.cat((x, resize(flow, size) / scale), 1)
            y = resize(self.g.block("level" + str(level), x, lambda z: self.step(z, level)), self.size)
            delta = y[:, :4] * scale
            flow = delta if flow is None else flow + delta
        return flow[:, :2], flow[:, 2:], torch.sigmoid(y[:, 4:5])


class Renderer:
    """Measure native warp on the paired fields, and the complete RIFE path from BGRA."""

    def __init__(self, g, w, levels):
        self.g = g
        self.levels = levels
        lib = self.lib = g.lib
        ptr = c.c_void_p
        lib.flow_roll.argtypes = [ptr, ptr]
        lib.flow_roll.restype = c.c_float
        lib.flow_rotate.argtypes = [ptr, c.c_float, ptr, ptr, ptr]
        lib.flow_rotate.restype = c.c_int
        lib.flow_create.argtypes = [c.c_int]
        lib.flow_create.restype = ptr
        lib.flow_render.argtypes = [ptr, ptr, ptr, ptr, c.c_int, ptr, ptr, ptr, ptr]
        lib.flow_render.restype = c.c_double
        lib.flow_close.argtypes = [ptr]
        lib.flow_close.restype = None
        names = ["enc"] + [f"level{i}" for i in range(levels)] if levels else []
        if levels == -1:
            names = ["encoder", "decode4", "decode3", "decode2", "decode1"]
        self.scales = np.array(
            [(s["scale"], s["zp"]) for name in names for k in ("inputs", "outputs") for s in g.meta[name][k]],
            np.float32,
        )
        if self.scales.size != (26 if levels == -1 else 4 * len(names)):
            raise ValueError("Unexpected graph layout")
        self.w = w
        self.out = np.empty((600, 960, 4), "u1")
        self.handle = lib.flow_create(w)
        if not self.handle:
            raise RuntimeError("Native pool unavailable")

    def close(self):
        self.lib.flow_close(self.handle)
        self.handle = None

    def measure(self, i, field, ref):
        g = self.g

        def read(j):
            return np.fromfile(g.home.parent / f"{i}-{j}.bgra", "u1").reshape(600, 960, 4)

        a, b, target = [read(j) for j in range(3)]
        if field.shape != (1, 5, self.w * 2 // 3, self.w) or not np.isfinite(field).all():
            raise ValueError("Unexpected field")
        packed = np.ascontiguousarray(field[0].transpose(1, 2, 0), dtype=np.float32)
        start = time.perf_counter()
        roll = self.lib.flow_roll(a.ctypes.data, b.ctypes.data)
        roll_ms = (time.perf_counter() - start) * 1000
        start = time.perf_counter()
        ms = self.lib.flow_render(
            self.handle,
            g.ctx,
            g.device,
            self.scales.ctypes.data,
            self.levels,
            a.ctypes.data,
            b.ctypes.data,
            packed.ctypes.data,
            self.out.ctypes.data,
        )
        total = 1000 * (time.perf_counter() - start)
        if ms < 0 or not np.isfinite(packed).all():
            raise RuntimeError("Native path failed")
        image = self.out[:, :, :3].astype("f")
        mae = float(abs(image - target[:, :, :3]).mean())
        delta = float(abs(image[:, :, ::-1] - ref[0].permute(1, 2, 0).numpy() * 255).mean())
        drift = float(abs(packed[:, :, :4] - field[0, :4].transpose(1, 2, 0)).mean())
        row = dict(
            roll=roll,
            roll_ms=roll_ms,
            native_ms=total,
            native_htp_ms=ms,
            native_mae=mae,
            warp_diff=delta,
            field_diff=drift,
        )
        if roll:
            start = time.perf_counter()
            status = self.lib.flow_rotate(
                self.handle, roll, a.ctypes.data, b.ctypes.data, self.out.ctypes.data
            )
            row["rotate_ms"] = (time.perf_counter() - start) * 1000
            if status:
                raise RuntimeError("Analytic warp failed")
            row["rotate_mae"] = float(abs(self.out[:, :, :3].astype("f") - target[:, :, :3]).mean())
        return row
