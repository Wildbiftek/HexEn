"""Causal neural effect replay against per-source inference. Synthetic BGRA only."""
import argparse
import json
from pathlib import Path
import subprocess
import tempfile
import time

import numpy as np

from scripts import fidelity_control as control
from scripts.run_universal_overlay import build_overlay, resolve_runtime_sdk, sdk_htp_environment

W, H = 960, 600
HOME = Path(__file__).resolve().parents[1] / "results" / "effect-replay"


def scene(index, seed):
    """Textured translation, varying light, foreground reveal, fixed HUD and a hard cut."""
    y, x = np.mgrid[:H, :W].astype(np.float32)
    t = index % 24
    u = x + (3 if index < 24 else -5) * t + seed * 31
    v = y + (0 if index < 24 else t)
    z = (u * .033 + v * .018) if index < 24 else (v * .044 - u * .013 + 8)
    base = 103 + 32*np.sin(z) + 20*np.cos(.13*u)*np.cos(.08*v) + 12*np.cos(.31*v)
    light = (1 + .15*np.sin(t*.21)) + .24*np.exp(-((x-12*t-130)**2+(y-390)**2)/22000)
    bgr = np.stack([base+20*np.sin(v*.07), base+23, base-5+30*np.cos(u*.09)], -1)
    if index >= 24:
        bgr = 240-bgr[..., ::-1]
    pic = np.empty((H, W, 4), np.uint8)
    pic[..., :3] = np.clip(bgr*light[..., None], 0, 255)
    pic[..., 3] = 255
    if 8 <= t < 19:
        left = 145 + 14*t
        pic[154:397, left:left+92, :3] = [43, 85, 184]
        pic[164:389:12, left:left+65, :3] = [65, 137, 225]
    pic[65:71, 100:330, :3] = 238
    return pic


def measure(paths, reference, rows):
    errors, changes, times = [], [], []
    last = None
    for i, (path, ref, row) in enumerate(zip(paths, reference, rows, strict=True)):
        if i < 6:
            continue
        def load(p):
            return np.fromfile(p, np.uint8).reshape(H, W, 4)[..., :3].astype(np.int16)
        delta = load(path) - load(ref)
        errors.append(np.abs(delta).mean())
        if last is not None:
            changes.append(np.abs(delta-last).mean())
        last = delta
        times.append(row["prediction_ms"])
    return dict(mae=float(np.mean(errors)), temporal=float(np.mean(changes)),
                p95_prediction_ms=float(np.percentile(times, 95)), cut_mae=float(errors[24-6]),
                predicted=sum(r["predicted"] for r in rows[6:]),
                bypass=sum(r["suppressed_edit"] for r in rows[6:]),
                calls=sum(r["npu_calls"] for r in rows))


def trial_masks(frames, seed):
    """Deterministic phase, jitter and change-sensitive offers. No future observations."""
    n=len(frames)
    masks={"full":[True]*n}
    for num, den in ((3,4),(2,3),(1,2),(1,3),(1,4)):
        masks[f"{num}of{den}"]=[i*num%den<num for i in range(n)]
    rng=np.random.default_rng(seed)
    # Exactly two offers in each complete group of three. Always bootstrap.
    jitter=[True]*n
    for i in range(0,n-2,3):
        jitter[i+int(rng.integers(int(i==0),3))]=False
    masks["jitter"]=jitter
    offers=[]
    last=None
    for i, frame in enumerate(frames):
        if last is None or i-sent>=3 or np.abs(frame-last).mean()>=8:
            last=frame
            sent=i
            offers.append(True)
        else:
            offers.append(False)
    masks["change"]=offers
    return masks


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--family", choices=["a", "b"], default="a")
    p.add_argument("--preset", default="2x_320_384")
    p.add_argument("--rates",action="store_true",help="Compare offer schedules with the same correction algorithm")
    p.add_argument("--frames", type=int, choices=range(32, 49), default=48)
    p.add_argument("--seed", type=int, default=1)
    p.add_argument("--hz", type=int, choices=[30, 60, 120], default=60)
    p.add_argument("--latency", type=float, required=True, help="Simulated time to keyframe completion in ms")
    args = p.parse_args()
    if not 0 < args.latency <= 200:
        p.error("Provide a finite latency in (0, 200]")
    bundle = control.bundle(args.family)
    sdk, _ = resolve_runtime_sdk(bundle_dir=bundle)
    exe = build_overlay()
    out = HOME / str(time.time_ns())
    out.mkdir(parents=True)
    print(out.name, vars(args), flush=True)
    with control.device(), tempfile.TemporaryDirectory(dir=out) as tmp:
        work = Path(tmp)
        inputs, thumbnails = [], []
        for i in range(args.frames):
            path = work / f"input-{i}"
            pixels=scene(i,args.seed)
            pixels.tofile(path)
            thumbnails.append(pixels[6::12,6::12,:3].astype(np.int16))
            inputs.append(path)
        jobs, images = [], {}
        masks=trial_masks(thumbnails,args.seed) if args.rates else {}
        comparisons=(("reference",0,False),("r13",1,False),("full",1,False),
                ("half-warp",2,False),("half",2,True),("quarter-warp",4,False),("quarter",4,True))
        if args.rates:
            comparisons=[("reference",0,False)]+[(name,1,False) for name in masks]
        for name, divisor, prediction in comparisons:
            mask=masks.get(name,[True]*args.frames)
            images[name] = [work / f"{name}-{i}" for i in range(args.frames)]
            jobs.append(dict(name=name, preset=args.preset, boost=1.35, native_mode=True,
                             temporal=0., local_motion=True, surface_lock=1, source_fps=args.hz,
                             guarded_pan=True, refine_host=name!="r13" and args.family=="a" and
                             (not args.rates or args.preset in ("2x_320_384","1x_448")),
                             async_cadence_fps=args.hz/divisor if divisor else 0,
                             npu_latency_ms=args.latency, effect_prediction=prediction,
                             frames=[dict(in_bgra=str(a), out_bgra=str(b),offer=offer)
                                     for a, b, offer in zip(inputs, images[name], mask, strict=True)]))
        spec, report = work/"spec.json", work/"report.json"
        spec.write_text(json.dumps(dict(width=W, height=H, jobs=jobs, report_json=str(report))), encoding="utf8")
        with (out/"player.log").open("wb") as log:
            subprocess.run([exe, "--config", bundle, "--render-batch", spec, "--threads", "8"],
                           env=sdk_htp_environment(sdk), stdout=log, stderr=subprocess.STDOUT,
                           timeout=240, check=True)
        results = {}
        timelines = {}
        for case in json.loads(report.read_bytes())["jobs"]:
            name, rows = case["name"], case["frames"]
            if name == "reference":
                continue
            timelines[name] = [r["edit_src_idx"] for r in rows]
            if name in ("half","quarter") and timelines[name] != timelines[name+"-warp"]:
                raise RuntimeError("Prediction changed the delivery timeline")
            if args.rates and any(r["npu_calls"] and not give for r,give in zip(rows,masks[name],strict=True)):
                raise RuntimeError("Worker ran on a skipped input")
            results[name] = measure(images[name], images["reference"], rows)
            print(name, results[name], flush=True)
        (out/"scores.json").write_text(json.dumps(dict(config=vars(args), scores=results,
            timelines=timelines), indent=2, allow_nan=False), encoding="utf8")


if __name__ == "__main__":
    main()
