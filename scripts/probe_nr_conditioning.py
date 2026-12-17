"""Live Hexagon V81 silicon probe for DLSS 5 conditioning lanes (Style/Tone/Structure) and White Point scaling.

Runs real quantized U16 tensors through `teacher_v35_unified_bench.exe --infer-graph g_384`
on compiled Preset B and Preset A unified bundles and reports:
  - U16 lift input saturation (% at 0 or 65535)
  - U16 head output saturation (% at 0 or 65535)
  - Mean/RMS signed neural edit magnitude & monotonicity vs neutral (style=0, tone=1, structure=1, wp=1.0)
  - Highlight clipping / dark-scene SNR behavior under White Point scaling
"""
from __future__ import annotations

import argparse
import json
import math
import os
import struct
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import Any

import numpy as np

ROOT = Path(__file__).resolve().parent.parent
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from nrprobe.dependency_check import resolve_runtime_sdk, sdk_htp_environment


def load_nrhyb002_lift(weights_path: Path) -> dict[str, Any]:
    raw = weights_path.read_bytes()
    magic = raw[:8]
    if magic != b"NRHYB002":
        raise ValueError(f"Expected NRHYB002, got {magic!r}")
    is_pure, grid_w, grid_h, field_w, field_h, core_h, core_w, in_scale, in_zp, out_scale, out_zp = struct.unpack_from(
        "<7ififi", raw, 8
    )
    off = 8 + struct.calcsize("<7ififi")
    lift = np.frombuffer(raw, dtype=np.float32, count=16 * 32, offset=off).reshape(16, 32).astype(np.float16)
    return {
        "is_pure": bool(is_pure),
        "grid_w": grid_w,
        "grid_h": grid_h,
        "field_w": field_w,
        "field_h": field_h,
        "in_scale": float(in_scale),
        "in_zp": int(in_zp),
        "out_scale": float(out_scale),
        "out_zp": int(out_zp),
        "lift": lift,
    }


def pcg_hash_u32(v: np.ndarray) -> np.ndarray:
    v = v.astype(np.uint32)
    shift = (v >> np.uint32(28)) + np.uint32(4)
    v = (v >> shift) ^ v
    return (v * np.uint32(0x108EF2D9)).astype(np.uint32)


def pcg_u(h: np.ndarray, a: int, b: int) -> np.ndarray:
    t = pcg_hash_u32(h * np.uint32(a) + np.uint32(b))
    val = ((t >> np.uint32(30)) ^ (t >> np.uint32(8))) + np.uint32(1)
    return val.astype(np.float32) * (1.0 / 16777216.0)


def precompute_noise(fh: int, fw: int, seed: int = 3108) -> np.ndarray:
    y, x = np.indices((fh, fw), dtype=np.uint32)
    base = (
        (x * np.uint32(0x8DA6B343))
        ^ np.uint32((seed * 0x9E3779B9) & 0xFFFFFFFF)
        ^ (y * np.uint32(0xD8163841))
        ^ np.uint32(0x243F6A88)
    )
    t = pcg_hash_u32(base)
    h = (t >> np.uint32(22)) ^ t
    two_pi = np.float32(6.28318530717958647692)
    a = pcg_u(h, 0x2C9277B5, 0xAC564B05)
    b = pcg_u(h, 0xFA6DC5F9, 0x4712A88E) * two_pi
    c = pcg_u(h, 0xCAA5B80D, 0x21DD796B)
    d = pcg_u(h, 0x83232C31, 0x3463E0AC) * two_pi
    ra = np.sqrt(-2.0 * np.log(a))
    rc = np.sqrt(-2.0 * np.log(c))
    out = np.stack([ra * np.cos(b), ra * np.sin(b), rc * np.cos(d)], axis=-1).astype(np.float16)
    return out


def reflect_idx(p: int, valid: int) -> int:
    if p >= valid:
        p = 2 * valid - p - 2
    p = p % (2 * valid)
    if p < 0:
        p += 2 * valid
    return p if p < valid else (2 * valid - 1 - p)


def load_proxy_from_frame(frame_path: Path | None, gw: int, gh: int) -> np.ndarray:
    if frame_path and frame_path.is_file():
        if frame_path.suffix.lower() == ".bgra":
            raw = np.frombuffer(frame_path.read_bytes(), dtype=np.uint8)
            if raw.size == 2880 * 1800 * 4:
                img = raw.reshape(1800, 2880, 4)
            elif raw.size == 1920 * 1080 * 4:
                img = raw.reshape(1080, 1920, 4)
            else:
                img = None
            if img is not None:
                rgb = img[..., [2, 1, 0]].astype(np.float32) / 255.0
                ys = np.linspace(0, rgb.shape[0] - 1, gh).astype(np.int32)
                xs = np.linspace(0, rgb.shape[1] - 1, gw).astype(np.int32)
                return rgb[np.ix_(ys, xs)].copy()
        else:
            from PIL import Image

            im = Image.open(frame_path).convert("RGB").resize((gw, gh), Image.BILINEAR)
            return np.asarray(im, dtype=np.float32) / 255.0
    # Deterministic synthetic scene with dark shadows, midtone textures, and bright highlights
    yy, xx = np.mgrid[0:gh, 0:gw].astype(np.float32)
    xn = xx / max(1.0, gw - 1.0)
    yn = yy / max(1.0, gh - 1.0)
    r = np.clip(0.08 + 0.85 * xn * (0.5 + 0.5 * np.sin(yn * 18.0)), 0.0, 1.0)
    g = np.clip(0.06 + 0.80 * yn * (0.6 + 0.4 * np.cos(xn * 22.0)), 0.0, 1.0)
    b = np.clip(0.10 + 0.78 * (0.5 * xn + 0.5 * yn), 0.0, 1.0)
    return np.stack([r, g, b], axis=-1).astype(np.float32)


def pack_u16_input(
    proxy: np.ndarray,
    meta: dict[str, Any],
    noise: np.ndarray,
    *,
    style: float = 0.0,
    tone: float = 1.0,
    structure: float = 1.0,
    white_point: float = 1.0,
) -> np.ndarray:
    gh, gw = meta["grid_h"], meta["grid_w"]
    fh, fw = meta["field_h"], meta["field_w"]
    ry = np.array([reflect_idx(y, gh) for y in range(fh)], dtype=np.int32)
    rx = np.array([reflect_idx(x, gw) for x in range(fw)], dtype=np.int32)
    p = proxy[np.ix_(ry, rx)]
    if abs(white_point - 1.0) >= 1e-4:
        p = np.clip(p / np.float32(white_point), 0.0, 1.0)
    c = ((p - np.float32(0.5)) * np.float32(0.125)).astype(np.float16)

    f16 = np.zeros((fh, fw, 16), dtype=np.float16)
    f16[..., 0:3] = noise
    f16[..., 3] = np.float16(1.0)
    f16[..., 4:7] = c
    f16[..., 7:10] = c
    f16[..., 10] = np.float16(style)
    f16[..., 11] = np.float16(tone)
    f16[..., 12] = np.float16(structure)
    f16[..., 13] = np.float16(-1.0)
    f16[..., 14] = np.float16(-1.0)
    f16[..., 15] = np.float16(0.0)

    x32 = (f16.astype(np.float32) @ meta["lift"].astype(np.float32)).astype(np.float16).astype(np.float32)
    q = np.clip(np.rint(x32 / meta["in_scale"] + meta["in_zp"]), 0, 65535).astype(np.uint16)
    return q


def probe_bundle(bundle_dir: Path, bench_exe: Path, frame_path: Path | None, graph: str = "g_384") -> dict[str, Any]:
    um = json.loads((bundle_dir / "unified_manifest.json").read_text(encoding="utf-8"))
    ginfo = next(g for g in um["graphs"] if g["name"] == graph)
    weights_path = bundle_dir / ginfo.get("weights_file", ginfo.get("weights", ""))
    meta = load_nrhyb002_lift(weights_path)
    noise = precompute_noise(meta["field_h"], meta["field_w"], 3108)
    base_proxy = load_proxy_from_frame(frame_path, meta["grid_w"], meta["grid_h"])
    dark_proxy = np.clip(base_proxy * 0.42, 0.0, 1.0)
    bright_proxy = np.clip(0.30 + base_proxy * 0.72, 0.0, 1.0)

    cases: list[dict[str, Any]] = [
        {"name": "neutral", "scene": "base", "style": 0.0, "tone": 1.0, "structure": 1.0, "wp": 1.0},
        {"name": "tone_0.65", "scene": "base", "style": 0.0, "tone": 0.65, "structure": 1.0, "wp": 1.0},
        {"name": "tone_0.85", "scene": "base", "style": 0.0, "tone": 0.85, "structure": 1.0, "wp": 1.0},
        {"name": "tone_1.15", "scene": "base", "style": 0.0, "tone": 1.15, "structure": 1.0, "wp": 1.0},
        {"name": "struct_0.65", "scene": "base", "style": 0.0, "tone": 1.0, "structure": 0.65, "wp": 1.0},
        {"name": "struct_0.85", "scene": "base", "style": 0.0, "tone": 1.0, "structure": 0.85, "wp": 1.0},
        {"name": "struct_1.15", "scene": "base", "style": 0.0, "tone": 1.0, "structure": 1.15, "wp": 1.0},
        {"name": "style_-0.25", "scene": "base", "style": -0.25, "tone": 1.0, "structure": 1.0, "wp": 1.0},
        {"name": "style_+0.25", "scene": "base", "style": 0.25, "tone": 1.0, "structure": 1.0, "wp": 1.0},
        {"name": "dark_wp_1.00", "scene": "dark", "style": 0.0, "tone": 1.0, "structure": 1.0, "wp": 1.0},
        {"name": "dark_wp_0.80", "scene": "dark", "style": 0.0, "tone": 1.0, "structure": 1.0, "wp": 0.80},
        {"name": "bright_wp_1.00", "scene": "bright", "style": 0.0, "tone": 1.0, "structure": 1.0, "wp": 1.0},
        {"name": "bright_wp_1.25", "scene": "bright", "style": 0.0, "tone": 1.0, "structure": 1.0, "wp": 1.25},
    ]
    scenes = {"base": base_proxy, "dark": dark_proxy, "bright": bright_proxy}

    sdk_dir, _ = resolve_runtime_sdk()
    env = sdk_htp_environment(sdk_dir)

    with tempfile.TemporaryDirectory() as td:
        io_dir = Path(td)
        frames_mf = []
        in_stats: dict[str, dict[str, float]] = {}
        for idx, c in enumerate(cases):
            q = pack_u16_input(
                scenes[c["scene"]],
                meta,
                noise,
                style=c["style"],
                tone=c["tone"],
                structure=c["structure"],
                white_point=c["wp"],
            )
            in_name = f"in_{idx:02d}.raw"
            out_name = f"out_{idx:02d}.raw"
            (io_dir / in_name).write_bytes(q.tobytes())
            frames_mf.append({"in": in_name, "out": out_name})
            in_stats[c["name"]] = {
                "in_sat_lo_pct": float(np.mean(q == 0) * 100.0),
                "in_sat_hi_pct": float(np.mean(q == 65535) * 100.0),
            }
        (io_dir / "manifest.json").write_text(json.dumps({"frames": frames_mf}, indent=2), encoding="utf-8")

        subprocess.run(
            [str(bench_exe), str(bundle_dir), "--infer-graph", graph, str(io_dir)],
            cwd=str(ROOT),
            env=env,
            check=True,
            capture_output=True,
            text=True,
        )

        gh, gw = meta["grid_h"], meta["grid_w"]
        fh, fw = meta["field_h"], meta["field_w"]
        results: dict[str, Any] = {}
        neutral_h = None
        for idx, c in enumerate(cases):
            qout = np.frombuffer((io_dir / f"out_{idx:02d}.raw").read_bytes(), dtype=np.uint16).reshape(fh, fw, 4)
            h_full = (qout.astype(np.float32) - meta["out_zp"]) * meta["out_scale"]
            h_rgb = h_full[:gh, :gw, :3] * 0.25
            p = scenes[c["scene"]]
            wp = float(c["wp"])
            if abs(wp - 1.0) < 1e-4:
                edit = np.clip(p + h_rgb, 0.0, 1.0) - p
            else:
                pn = np.clip(p / wp, 0.0, 1.0)
                edit = wp * (np.clip(pn + h_rgb, 0.0, 1.0) - pn)
            rec = {
                **in_stats[c["name"]],
                "out_sat_lo_pct": float(np.mean(qout == 0) * 100.0),
                "out_sat_hi_pct": float(np.mean(qout == 65535) * 100.0),
                "raw_delta_rms_255": float(np.sqrt(np.mean((h_rgb * 255.0) ** 2))),
                "edit_rms_255": float(np.sqrt(np.mean((edit * 255.0) ** 2))),
                "edit_mean_rgb_255": [float(x) for x in np.mean(edit * 255.0, axis=(0, 1))],
                "clipped_hi_pct": float(np.mean((p + h_rgb) >= 1.0) * 100.0) if abs(wp - 1.0) < 1e-4 else float(np.mean((np.clip(p / wp, 0.0, 1.0) + h_rgb) >= 1.0) * 100.0),
            }
            if c["name"] == "neutral":
                neutral_h = h_rgb
                rec["diff_from_neutral_rms_255"] = 0.0
            elif c["scene"] == "base" and neutral_h is not None:
                rec["diff_from_neutral_rms_255"] = float(np.sqrt(np.mean(((h_rgb - neutral_h) * 255.0) ** 2)))
            results[c["name"]] = rec
        return {"bundle": bundle_dir.name, "graph": graph, "cases": results}


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--bench-exe", type=Path, default=ROOT / "results" / "teacher_hexagon_v35" / "teacher_v35_unified_bench.exe")
    ap.add_argument("--frame", type=Path, default=ROOT / "results" / "probes" / "exp2_async_zerocopy" / "sustained_ab" / "replay_frames" / "rf_00.bgra")
    ap.add_argument("--out", type=Path, default=ROOT / "results" / "probes" / "visual_quality_pass" / "nr_conditioning_probe.json")
    args = ap.parse_args()

    out: dict[str, Any] = {"frame": args.frame.name if args.frame.is_file() else "synthetic", "bundles": {}}
    for name in ("dlss5_presetb_unified", "dlss5_preseta_unified"):
        bdir = ROOT / "models" / name
        if (bdir / "context" / "context.bin").is_file():
            out["bundles"][name] = probe_bundle(bdir, args.bench_exe, args.frame if args.frame.is_file() else None)
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text(json.dumps(out, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(out, indent=2))


if __name__ == "__main__":
    main()
