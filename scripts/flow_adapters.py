"""Local motion checkpoints. Import reviewed model definitions only from trusted sources."""

import json
import math
import sys

import torch
import torch.nn.functional as F
from flow_runtime import grid, resize, warp
from torch.nn.utils.fusion import fuse_conv_bn_eval


def midpoint(flow):
    # A backward endpoint field lives on B. Find its approximate midpoint coordinates.
    h, w = flow.shape[-2:]
    scale = flow.new_tensor([1 / (w - 1), 1 / (h - 1)]).view(1, 2, 1, 1)
    left = warp(flow * 0.5, -flow * scale, grid(h, w))
    return left, -left, torch.full_like(left[:, :1], 0.5)


def load_neu(src, h, w):
    if (src / "NeuFlow" / "offline.py").is_file():
        from NeuFlow.offline import NeuFlow
    else:
        from NeuFlow.neuflow import NeuFlow

    model = NeuFlow()
    buf = bytearray((src / "model.safetensors").read_bytes())
    size = int.from_bytes(buf[:8], "little")
    state = {}
    for k, t in json.loads(buf[8 : 8 + size]).items():
        if k == "__metadata__":
            continue
        a, b = t["data_offsets"]
        dtype = {"I64": torch.int64, "F32": torch.float32}[t["dtype"]]
        if not 0 <= a < b <= len(buf) - 8 - size:
            raise ValueError(k)
        state[k] = torch.frombuffer(
            buf, dtype=dtype, offset=8 + size + a, count=(b - a) // dtype.itemsize
        ).view(t["shape"])
    model.load_state_dict(state, strict=True)
    model.eval()
    model.init_bhwd(1, h, w, "cpu", amp=False)
    return model


def export_norm(model, home):
    """Host-only affine parameters in the same layer order as the native runner."""
    net = model.cross_attn_s16
    params = []
    for layer in net.layers:
        for norm in (layer.norm1, layer.norm2):
            params.extend((norm.weight, norm.bias))
    norm = net.norm
    scale = norm.weight / (norm.running_var + norm.eps).sqrt()
    params.extend((scale, norm.bias - norm.running_mean * scale))
    torch.cat(params).detach().contiguous().numpy().tofile(home / "norm.raw")


class Neu:
    def __init__(self, g, m, levels):
        self.m = m
        self.g = g
        self.levels = levels
        self.check = True
        self.layers = {}
        for block in m.modules():
            if hasattr(block, "norm1") and hasattr(block, "conv1"):
                self.layers[block] = (
                    fuse_conv_bn_eval(block.conv1, block.norm1),
                    fuse_conv_bn_eval(block.conv2, block.norm2),
                )
        for merge in (m.merge_s8, m.context_merge_s8):
            self.layers[merge] = fuse_conv_bn_eval(merge[2], merge[3])

    def pair(self, x, block):
        for layer in self.layers[block]:
            if layer.in_channels == 3 and layer.kernel_size[0] >= 6:
                w = layer.weight
                scale = w.abs().amax((1, 2, 3), keepdim=True).clamp_min(1.0e-7) / 127
                coarse = torch.round(w / scale) * scale
                args = (layer.stride[0], layer.padding[0])
                base = self.g.conv(x, coarse, layer.bias, *args)
                detail = self.g.conv(x, w - coarse, None, *args)
                x = self.g.act(self.g.add(base, detail))
            else:
                x = self.g.act(self.g.module(x, layer))
        return x

    def backbone(self, x):
        g = self.g
        m = self.m.backbone
        half = g.pool(x)
        quarter = g.pool(half)
        low = self.pair(g.cat(self.pair(half, m.block_8_1), self.pair(quarter, m.block_8_2)), m.block_cat_8)
        high = self.pair(
            g.cat(self.pair(g.pool(quarter), m.block_16_1), self.pair(low, m.block_8_16)), m.block_cat_16
        )
        return low, high

    def transform(self, x):
        g = self.g
        net = self.m.cross_attn_s16
        shape = x.shape
        channels = shape[1]
        x = x.flatten(2).unsqueeze(2)

        def project(t, layer, s=1):
            bias = layer.bias / s if layer.bias is not None else None
            return g.conv(t, layer.weight[:, :, None, None] / s, bias, pad=0)

        def norm(t, n):
            return n(t.permute(0, 2, 3, 1)).permute(0, 3, 1, 2)

        for i, layer in enumerate(net.layers):

            def attend(t):
                q = project(g.cut(t, 0, channels), layer.q_proj, math.sqrt(channels))
                other = g.cut(t, channels, channels)
                k = project(other, layer.k_proj)
                v = project(other, layer.v_proj)
                return project(g.attention(q, k, v), layer.merge)

            out = g.block(f"att{i}", torch.cat([x, x.flip(0)], 1), attend)
            inp = torch.cat([x, norm(out, layer.norm1)], 1)
            u = g.block(f"expand{i}", inp, lambda t: project(t, layer.mlp[0]))
            v = g.block(f"reduce{i}", F.gelu(u), lambda t: project(t, layer.mlp[2]))
            x = x + norm(v, layer.norm2)
        return net.norm(x.reshape(shape))

    def refine(self, scale, feat, ctx, flow, n):
        m, g = self.m, self.g
        query = getattr(m, f"corr_block_s{scale}")
        state = getattr(m, f"init_iter_context_s{scale}")
        block = getattr(m, f"refine_s{scale}")
        corr = query.init_corr_pyr(*feat.chunk(2))

        def update(t):
            for layer in (block.conv1, block.conv2, *block.conv_layers):
                t = g.act(g.module(t, layer.conv))
            return g.module(t, block.conv3)

        for _ in range(n):
            inp = torch.cat([query(corr, flow), ctx, state, flow, block.radius_emb], 1)
            out = g.block(f"iter{scale}", inp, update)
            state = out[:, 2:].clamp(-4, 4)
            flow = flow + out[:, :2]
        return flow

    def __call__(self, a, b):
        m, g = self.m, self.g
        x, y = b.flip(1), a.flip(1)
        low, high = g.block("backbone", torch.cat([x, y]), self.backbone, True)
        high = self.transform(torch.cat([high, m.backbone.pos_s16], 1))
        f16, c16 = m.split_features(high, 64, 128)
        f8, c8 = m.split_features(low, 64, 128)
        flow = m.matching_s16.global_correlation_softmax(*f16.chunk(2))
        flow = self.refine(16, f16, c16, flow, 1)

        def double(t):
            return F.interpolate(t, scale_factor=2, mode="nearest")

        def merge(name, layer, low, high):
            inp = torch.cat([low, double(high)], 1)
            z = g.block(name + "1", inp, lambda t: g.module(t, layer[0]))
            return g.block(name + "2", F.gelu(z), lambda t: g.module(t, self.layers[layer]))

        f = merge("feat", m.merge_s8, f8, f16)
        c = merge("ctx", m.context_merge_s8, c8, c16)
        flow = self.refine(8, f, c, double(flow) * 2, self.levels)
        hint = g.block("hint", x, lambda t: self.pair(t, m.conv_s8), True)

        def weights(t):
            up = m.upsample_s8
            for layer in (up.conv1, up.conv2):
                t = g.act(g.module(t, layer), 0)
            return g.module(t, up.conv3)

        logits = g.block("up", torch.cat([flow, hint], 1), weights)
        h, w = flow.shape[-2:]
        mask = logits.reshape(1, 1, 9, 8, 8, h, w).softmax(2)
        hood = F.unfold(flow, 3, padding=1).reshape(1, 2, 9, 1, 1, h, w)
        dense = (mask * hood).sum(2).permute(0, 1, 4, 2, 5, 3).reshape(1, 2, 8 * h, 8 * w) * 8
        if self.check and not g.device:
            ref = m(x * 255, y * 255, iters_s8=self.levels)[-1]
            print("NeuFlow check", float((ref - dense).abs().max()), flush=True)
            torch.testing.assert_close(ref, dense, atol=0.03, rtol=0.001)
            self.check = False
        return midpoint(dense)


def load(model, g, src, h, w, levels):
    sys.path.insert(0, str(src))
    if model == "neu":
        net = load_neu(src, h, w)
        if w == 384:
            export_norm(net, g.home)
        return Neu(g, net, levels)
    cls, checkpoint = {"fast": (Fast, "fastflownet_ft_mix.pth"), "ifr": (Ifr, "IFRNet_S_Vimeo90K.pth")}[model]
    return cls(g, torch.load(src / checkpoint, map_location="cpu", weights_only=True))


class Checkpoint:
    def __init__(self, g, state):
        self.g = g
        self.state = state

    def args(self, name):
        return self.state[name + ".weight"], self.state[name + ".bias"]

    def transpose(self, x, name):
        return self.g.deconv(x, *self.args(name))


class Ifr(Checkpoint):
    """Obtain the two midpoint fields and occlusion mask, omitting the RGB residual."""

    def layer(self, x, name, stride=1):
        return self.g.prelu(self.g.conv(x, *self.args(name + ".0"), stride), self.state[name + ".1.weight"])

    def encoder(self, x):
        levels = []
        for i in range(1, 5):
            prefix = f"encoder.pyramid{i}"
            x = self.layer(self.layer(x, prefix + ".0", 2), prefix + ".1")
            levels.append(x)
        return tuple(levels)

    def decoder(self, x, i):
        g = self.g
        p = f"decoder{i}.convblock"
        x = self.layer(x, p + ".0")
        t = x
        n = x.shape[1] - 24
        for k in (1, 3):
            t = self.layer(t, p + f".1.conv{k}")
            side = self.layer(g.cut(t, n, 24), p + f".1.conv{k + 1}")
            t = g.cat(g.cut(t, 0, n), side)
        t = g.add(x, g.conv(t, *self.args(p + ".1.conv5")))
        t = g.prelu(t, self.state[p + ".1.prelu.weight"])
        return self.transpose(t, p + ".2")

    def __call__(self, a, b):
        pair = torch.cat([a, b])
        pyramid = self.g.block("encoder", pair - pair.mean(), self.encoder)
        flow = out = None
        for i in (4, 3, 2, 1):
            x, y = pyramid[i - 1].chunk(2)
            h, w = x.shape[-2:]
            if i == 4:
                inp = torch.cat([x, y, torch.full_like(x[:, :1], 0.5)], 1)
            else:
                base = grid(h, w)
                unit = x.new_tensor([2 / (w - 1), 2 / (h - 1)]).view(1, 2, 1, 1)
                inp = torch.cat(
                    [out[:, 4:], warp(x, flow[:, :2] * unit, base), warp(y, flow[:, 2:] * unit, base), flow],
                    1,
                )
            out = self.g.block(f"decode{i}", inp, lambda z: self.decoder(z, i))
            flow = out[:, :4] if i == 4 else out[:, :4] + resize(flow, (2 * h, 2 * w)) * 2
        return flow[:, :2], flow[:, 2:], out[:, 4:5].sigmoid()


class Fast(Checkpoint):
    """Expand each three-group filter once, folding its output shuffle into the weights."""

    def __init__(self, g, state):
        super().__init__(g, state)
        for i in range(2, 7):
            for j in (2, 3, 4):
                key = f"decoder{i}.conv{j}.0"
                w, b = self.args(key)
                dense = torch.zeros(96, 96, 3, 3)
                for k in range(3):
                    s = slice(32 * k, 32 * k + 32)
                    dense[s, s] = w[s]
                order = torch.arange(96).view(3, 32).T.reshape(-1)
                self.state[key + ".weight"] = dense[order]
                self.state[key + ".bias"] = b[order]
        self.offsets = [
            divmod(i, 9)
            for i in range(81)
            if (i % 9 - 4) ** 2 + (i // 9 - 4) ** 2 <= 5 or (i % 9 + i // 9) % 2 == 0
        ]
        if len(self.offsets) != 53:
            raise ValueError("Invalid sparse correlation window")

    def layer(self, x, key, stride=1):
        return self.g.act(self.g.conv(x, *self.args(key + ".0"), stride))

    def pyramid(self, x):
        features = []
        for i in range(1, 4):
            for j in range(1, 3 if i == 1 else 4):
                x = self.layer(x, f"pconv{i}_{j}", 2 if j == 1 else 1)
            if i >= 2:
                features.append(x)
        for _ in range(3):
            x = self.g.pool(x)
            features.append(x)
        return tuple(features)

    def decoder(self, t, i):
        g = self.g
        width = 32 if i == 2 else 64
        hint = self.layer(g.cut(t, 53, width), f"rconv{i}")
        flow = g.cut(t, 53 + width, 2)
        x = g.cat(g.cut(t, 0, 53), hint, flow)
        for k in range(1, 7):
            x = self.layer(x, f"decoder{i}.conv{k}")
        delta = g.conv(x, *self.args(f"decoder{i}.conv7"))
        out = g.add(delta, flow)
        return self.transpose(out, f"up{i}") if i > 2 else out

    def __call__(self, a, b):
        pair = torch.cat([b, a]).flip(1)
        features = self.g.block("encoder", pair - pair.mean((0, 2, 3), keepdim=True), self.pyramid)
        for i in range(6, 1, -1):
            x, y = features[i - 2].chunk(2)
            h, w = x.shape[-2:]
            if i == 6:
                flow = torch.zeros_like(x[:, :2])
            else:
                scale = x.new_tensor([2 / (w - 1), 2 / (h - 1)]).view(1, 2, 1, 1) * 20 / (2**i)
                y = F.grid_sample(y, grid(h, w) + (flow * scale).permute(0, 2, 3, 1), align_corners=True)
            pad = F.pad(y, (4, 4, 4, 4))
            corr = torch.cat(
                [(x * pad[:, :, j : j + h, k : k + w]).mean(1, True) for j, k in self.offsets], 1
            )
            inp = torch.cat([corr, x, flow], 1)
            flow = self.g.block(f"decoder{i}", inp, lambda t: self.decoder(t, i))
        return midpoint(20 * resize(flow, a.shape[-2:]))
