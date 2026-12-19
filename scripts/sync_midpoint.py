"""Offline, generated full-frame interpolation against held-out Sync images.

Run on Windows ARM64 with the local Preset A bundle. No game, model export,
external inference service or real-time presentation. Keep only metrics.
"""
import json
from pathlib import Path
import struct
import subprocess
import tempfile
import time

import numpy as np

from scripts import fidelity_control as control
from scripts.effect_replay import H, W, scene
from scripts.run_universal_overlay import COMPILER, build_overlay, resolve_runtime_sdk, sdk_htp_environment

ROOT = Path(__file__).resolve().parents[1]
HOME = ROOT / "results" / "sync-midpoint"
HEADER = struct.Struct("<5dB")


def build_probe(out):
    exe = out / "midpoint.exe"
    subprocess.run([COMPILER, "-std=c++17", "-O3", "-march=armv8.6-a+fp16", "-static",
                    ROOT / "native/sync_midpoint_probe.cpp", "-o", exe], check=True, timeout=90)
    return exe


def sync_frames(work, player, bundle, env, seed):
    frames = []
    for i in range(35):
        src = work / f"input-{i}"
        scene(i, seed).tofile(src)
        frames.append(dict(in_bgra=str(src), out_bgra=str(work / f"frame-{i}")))
    spec, report = work / "spec.json", work / "report.json"
    job = dict(name="sync", preset="2x_320_384", boost=1.35, native_mode=True,
               temporal=0., surface_lock=1, async_cadence_fps=0., frames=frames)
    spec.write_text(json.dumps(dict(width=W, height=H, jobs=[job], report_json=str(report))))
    subprocess.run([player, "--config", bundle, "--render-batch", spec, "--threads", "8"],
                   env=env, stdout=subprocess.DEVNULL, timeout=120, check=True)
    rows = json.loads(report.read_bytes())["jobs"][0]["frames"]
    if len(rows)!=len(frames) or any(r["edit_src_idx"]!=i or r["npu_calls"]!=2 for i,r in enumerate(rows)):
        raise ValueError("Expected an independent, two-pass Sync result at every index")
    return float(np.median([r["processing_ms"] for r in rows[5:]]))


def run_pair(proc, a, b):
    if a.shape!=b.shape or a.dtype!=np.uint8 or b.dtype!=np.uint8 or a.shape not in (
            (H,W,4), (H*3,W*3,4)):
        raise ValueError("Expected matching generated BGRA8 frames")
    proc.stdin.write(a.tobytes())
    proc.stdin.write(b.tobytes())
    proc.stdin.flush()
    *ms, emitted = HEADER.unpack(proc.stdout.read(HEADER.size))
    output = np.frombuffer(proc.stdout.read(a.nbytes), np.uint8).reshape(a.shape)
    if not emitted and not np.array_equal(output,a):
        raise ValueError("Rejected midpoint must hold the left endpoint")
    return output, bool(emitted), ms


def scores(output, reference):
    delta = np.abs(output[...,:3].astype(np.float32)-reference[...,:3])
    return dict(mae=float(delta.mean()), hud=float(delta[63:73,95:335].mean()),
                foreground=float(delta[154:397,245:515].mean()))


def compare(exe, work, scale):
    def load(i):
        frame = np.fromfile(work/f"frame-{i}",np.uint8).reshape(H,W,4)
        # Replicate only for a bandwidth and throughput check, never a quality claim.
        return frame if scale==1 else frame.repeat(scale,0).repeat(scale,1)
    rows = []
    with subprocess.Popen([exe, str(scale)], stdin=subprocess.PIPE, stdout=subprocess.PIPE) as proc:
        try:
            static = load(0)
            same, ok, _ = run_pair(proc, static, static)
            if not ok or not np.array_equal(same, static):
                raise ValueError("Identical frames changed")
            for i in range(5,34,2):
                a,b = load(i-1),load(i+1)
                output, emitted, ms = run_pair(proc,a,b)
                row = dict(index=i, emitted=emitted, ms=ms)
                if scale==1:
                    ref = load(i)
                    row.update(left=scores(a,ref), blend=scores((a.astype(np.float32)+b)*.5,ref),
                               motion=scores(output,ref))
                rows.append(row)
        finally:
            proc.stdin.close()
        if proc.wait(timeout=10):
            raise ValueError("Midpoint probe failed")
    return rows


def main():
    bundle = control.bundle("a")
    env = sdk_htp_environment(resolve_runtime_sdk(bundle_dir=bundle)[0])
    player = build_overlay()
    out = HOME / str(time.time_ns())
    out.mkdir(parents=True)
    print(out.name,flush=True)
    probe = build_probe(out)
    with control.device(), tempfile.TemporaryDirectory(dir=out) as tmp:
        work = Path(tmp)
        for seed in (11, 29):
            timing = sync_frames(work,player,bundle,env,seed)
            for scale in (1,3):
                rows = compare(probe,work,scale)
                result = dict(seed=seed, scale=scale, sync_ms=timing, pairs=rows)
                (out / f"{seed}-{scale}.json").write_text(json.dumps(result,indent=2))
                valid = [r for r in rows if r["index"]!=23 and r["emitted"]]
                print(seed,scale,len(valid),"emitted of 14, cut held",
                      not next(r for r in rows if r["index"]==23)["emitted"],
                      "p50/p95 ms", np.percentile([t for r in valid for t in r["ms"]],[50,95])
                      if valid else "unavailable",flush=True)


if __name__=="__main__":
    main()
