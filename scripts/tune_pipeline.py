"""Calibrate HexEn with actual Sync/Async delivery, fidelity and power measurements."""
from __future__ import annotations

import argparse
from dataclasses import asdict, dataclass
import itertools
import json
import math
from pathlib import Path
import statistics
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
HOME = ROOT / "results" / "pipeline"
FIRST = ("first", "balanced", "dense")
BOTH = ("both", "mixed", "fast")


@dataclass(frozen=True)
class Arm:
    preset: str
    mode: str
    pair: str = "off"
    center: int = 60
    threads: int = 8
    motion: bool = False
    cap: int = 0
    deadline: int = 0

    def label(self):
        opts = [self.preset, self.mode, self.pair]
        if self.pair != "off":
            opts.append(str(self.center))
        if self.motion:
            opts.append("local")
        if self.cap:
            opts.append(f"cap{self.cap}")
        if self.deadline:
            opts.append(f"deadline{self.deadline}")
        return "-".join(opts + [f"{self.threads}t"])


def candidates(manifest, args):
    """Filter unsupported grid and execution combinations before loading QNN."""
    presets = {p["id"]: p for p in manifest["presets"] if not p.get("tile_ref")}
    graphs = {g["name"]: g["valid"] for g in manifest["graphs"]}
    singles = [graphs[p["pass1"]] for p in presets.values() if not p["is_2x"]]

    def leg(graph, steps, dense=False):
        w, h = graphs[graph]
        for step in range(steps):
            small = [(x,y) for x,y in singles if x < w and y < h]
            if not small:
                return False
            x,y = max(small, key=lambda g: g[0]*g[1])
            if dense and (step or x*5 < w*4 or y*5 < h*4):
                a,b = graphs[graph]
                return 4*x >= 3*a and 4*y >= 3*b
            if x*5 < w*4 or y*5 < h*4:
                return False
            w,h = x,y
        return True

    for pid in args.presets:
        if pid not in presets:
            raise ValueError(f"Missing real-time preset: {pid}")
        p = presets[pid]
        for mode in (["sync", "async"] if args.mode == "both" else [args.mode]):
            sync = mode == "sync"
            for pair in args.strategies:
                if pair != "off":
                    if p["is_2x"] == (pair == "single") or (not sync and pair not in FIRST):
                        continue
                    if not leg(p["pass1"], 1 if pair in ("single", "first", "both") else 2, pair == "dense"):
                        continue
                    if pair in BOTH and not leg(p["pass2"], 2 if pair == "fast" else 1):
                        continue
                for center,threads,motion,cap,deadline in itertools.product(
                        [60] if pair=="off" else args.centers, args.threads,
                        [False] if sync else {"on":[True],"off":[False],"both":[False,True]}[args.motion],
                        [0] if sync else args.caps, args.deadlines if sync else [0]):
                    if pair=="dense" and center>65:
                        continue
                    yield Arm(pid,mode,pair,center,threads,motion,cap,deadline)


def synthetic(folder, seed, stress):
    """An independently moving foreground, shadows, thin edges and a reversing pan."""
    import numpy as np
    rng = np.random.default_rng(seed)

    def texture(h, w):
        a = np.empty((h,w,4), np.uint8)
        a[:,:,:3] = 0
        a[:,:,3] = 255
        for k,level in ([(96,84),(24,84),(8,84)] if stress else [(192,145),(64,72),(12,34)]):
            tile = rng.integers(0,level,(h//k+1,w//k+1,3),dtype=np.uint8)
            a[:,:,:3] += tile.repeat(k,0).repeat(k,1)[:h,:w]
        if not stress:
            for axis in (0, 1):
                for shift in (1, 2, 4, 8):
                    a[:] = (a.astype(np.uint16) + np.roll(a, shift, axis)) // 2
        return a

    back = texture(1800,3200)
    back[840:1350,::39,:3] = 235
    back[:720,:,:3] //= 2
    obj = texture(612,712)
    files = []
    for i in range(24):
        x = (6 if stress else 3)*i
        frame = back[:,x:x+2880].copy()
        left = 935+x if seed%2 else 1130+x//2
        frame[535:1147,left:left+712] = obj
        f = folder/f"frame{i}.bgra"
        frame.tofile(f)
        files.append(f)
    return files + files[-2:0:-1]


def prepare(folder, args, launch):
    import numpy as np
    if args.frames_list:
        base = args.frames_list.resolve()
        frames = [(base.parent/line.strip()).resolve() for line in
                  base.read_text(encoding="utf-8-sig").splitlines() if line.strip()]
    else:
        frames = synthetic(folder,args.seed,args.stress)
    if not 2 <= len(frames) <= 96 or any(p.stat().st_size != 2880*1800*4 for p in frames):
        raise ValueError("Supply 2 to 96 raw 2880x1800 BGRA frames")
    listing = folder/"frames.txt"
    listing.write_text("\n".join(map(str,frames)),encoding="utf8")
    outputs = {p:folder/f"out{i}.bgra" for i,p in enumerate(dict.fromkeys(frames))}
    spec = folder/"reference.json"
    spec.write_text(json.dumps({"jobs":[dict(preset=args.reference,boost=args.boost,
        native_mode=args.native,temporal=0,frames=[dict(in_bgra=str(p),out_bgra=str(q))
                                                 for p,q in outputs.items()])]}),encoding="utf8")
    launch(["--render-batch",spec,"--threads","8"])
    pixels = {}
    for src,f in outputs.items():
        pixels[src] = np.fromfile(f,dtype=np.uint8).reshape(1800,2880,4)[10::20,10::20,:3].tobytes()
        f.unlink()
    reference = folder/"reference.bgra"
    reference.write_bytes(b"".join(pixels[p] for p in frames))
    return listing,reference


def measure(arm, args, listing, reference, launch, sampler, pan_mode=None):
    from scripts.benchmark_sustained_session import correction_energy
    report = listing.parent/"session.json"
    cmd = ["--bench-sustained-replay",listing,"--replay-reference",reference,
           "--preset",arm.preset,"--threads",str(arm.threads),"--"+arm.mode,
           "--native" if args.native else "--fast","--boost",str(args.boost),
           "--session-log",report,"--session-seconds",str(args.seconds),
           "--warmup-seconds",str(args.warmup),"--replay-hz",str(args.hz),"--no-synth-pan",
           "--replay-foveation",arm.pair,"--replay-center",str(arm.center),
           "--max-npu-hz",str(arm.cap),"--local-motion" if arm.motion else "--no-local-motion"]
    history=pan_mode if args.compare_history else None
    if history:
        cmd.extend(["--neural-history-a",history,"--neural-history-b",history,
                    "--neural-strength",str(args.history_strength)])
    elif pan_mode == "predictive":
        cmd.append("--predict-cadence")
    elif pan_mode == "cadence":
        cmd.append("--fresh-cadence")
    elif pan_mode and pan_mode != "auto":
        cmd.extend(["--replay-pan-mode", pan_mode])
    elif args.pan_recovery:
        cmd.append("--replay-pan-recovery")
    if args.reproject:
        cmd.append("--temporal-reprojection")
    cmd += ["--npu-deadline-hz",str(arm.deadline)] if arm.deadline else ["--no-npu-deadline"]
    launch(cmd)
    data = json.loads(report.read_bytes())
    report.unlink()
    cfg,metrics = data["config"],data["overall"]
    if (cfg["preset"] != arm.preset or cfg["sync_mode"] != (arm.mode=="sync")
            or not math.isclose(cfg["boost"],args.boost,abs_tol=1e-6)
            or cfg["foveation"]["pair"]!=("off" if arm.pair=="single" else arm.pair)
            or cfg["local_motion"]!=arm.motion or cfg["npu_deadline_hz"]!=arm.deadline
            or bool(cfg["foveated_preset"]) != (arm.pair!="off")
            or cfg["max_npu_hz"]!=arm.cap or cfg["temporal_reprojection"]!=args.reproject
            or cfg["native_mode"]!=args.native or cfg["foveation"]["width"]!=arm.center
            or data["fidelity"]["samples"]!=metrics["overlay_presents_ok"]):
        raise ValueError("Replay settings or sample counts differed from request")
    expected = "off" if args.compare_cadence or history else pan_mode or ("legacy" if args.pan_recovery else "off")
    if history and data.get("neural_variant")!=int(history[1:]):
        raise ValueError("Wrong neural history policy")
    handoff = data.get("async_handoff") or {}
    if args.compare_cadence and cfg.get("pair_policy") != pan_mode:
        raise ValueError("Requested cadence policy did not run")
    actual = (data.get("async_handoff") or {}).get("pan_mode", "off")
    if actual != expected:
        raise ValueError("Replay pan recovery setting changed")
    rails = correction_energy(data,sampler.snapshot_samples())["rails"]
    ac = (data.get("power_source") or {}).get("ac_line_status", 255)
    if any(r.get("ac") is not None and r["ac"] != ac for r in rails.values()):
        raise ValueError("Power source changed during measurement")
    return dict(arm=asdict(arm), pan_mode=actual, cadence=cfg.get("pair_policy"),
                history=history,history_stats=handoff.get("input_history"),
                fresh_age=metrics.get("fresh_age_p95_ms"), pickup=handoff.get("pickup_ms_p95"), waits=handoff.get("pair_waits"), hits=handoff.get("pair_hits"),
                wait_ms=handoff.get("pair_wait_ms"), key=data["pipeline_key"], work=cfg["foveated_preset"] or arm.preset,
                ac=ac, rejection_counts=data["live_stages_ms"]["rejections"],
                oldest=data["live_stages_ms"].get("oldest_5pct_mean"),
                fps=metrics["game_fps_avg"],fresh=metrics["fresh_corrections_per_s"],
                age=metrics["correction_age_p95_ms"],qnn=metrics["qnn_ms_med"],qnn_p95=metrics["qnn_ms_p95"],
                reject=metrics["suppressed_edits"]/metrics["overlay_presents_ok"],
                cpu=data["process_cpu"]["ms_per_fresh_effect"],rails=rails,**data["fidelity"])


def comparable_rail(runs, requested):
    """Use one sensor and one rail across every arm and round."""
    for name in (["SOC", "NPU"] if requested == "auto" else [requested]):
        readings = [(r.get("rails", {}).get(name) or {}) for r in runs]
        sources = {v.get("source") for v in readings}
        if len(sources) != 1 or not all(sources):
            continue
        costs = [v.get("gross_mj_per_fresh") for v in readings]
        if all(isinstance(m, (float,int)) and math.isfinite(m) and m > 0 for m in costs):
            return name
    return None


def delivery_limits(group, args):
    """One slow round can disqualify an otherwise fast average."""
    reasons = []
    for k, label, limit, upper in (("age","age p95 (ms)",args.max_age,True),
                                   ("fresh","fresh/s",args.min_fresh,False),
                                   ("reject","suppression",args.max_reject,True),
                                   ("fps","FPS",args.min_fps,False)):
        worst = (max if upper else min)(r[k] for r in group)
        if (worst>limit if upper else worst<limit):
            fmt = ".2%" if k=="reject" else ".3f"
            reasons.append(f"{label} {worst:{fmt}} {'>' if upper else '<'} {limit:{fmt}}")
    return reasons


def summarize(runs, args):
    """Only rank comparable power measurements. No missing value becomes a zero."""
    groups = {}
    for run in runs:
        groups.setdefault(Arm(**run["arm"]),[]).append(run)
    if len({(r["key"],r["ac"]) for r in runs})!=1:
        raise ValueError("Model, runtime or AC state changed during calibration")
    rail = comparable_rail(runs,args.rail)
    rows = []
    for arm,group in groups.items():
        keys = ["fps","age","fresh","reject","qnn","center","rim","temporal","cpu"]
        if any(not r["fresh"] or not r["cpu"] or not r["age"] for r in group):
            continue
        if not all(math.isfinite(r[k]) and r[k] >= 0 for r in group for k in keys):
            raise ValueError("Invalid measurements")
        row = {k: statistics.median(r[k] for r in group) for k in keys}
        row.update(arm=asdict(arm),work=group[0]["work"],rounds=len(group),rail=rail,
                   mj=statistics.median(r["rails"][rail]["gross_mj_per_fresh"] for r in group) if rail else None)
        # A fixed error region prevents a smaller protected area from gaming the metric.
        row["error"] = .50*row["center"] + .25*row["rim"] + .25*row["temporal"]
        # Apply the graph budget before ranking. A fast median must not hide
        # a slow round, and reused corrections cannot prove an execution time.
        tails = [r.get("qnn_p95") for r in group]
        row["worst_qnn_p95"] = max(tails) if all(
            isinstance(t, (int,float)) and math.isfinite(t) and t>0 for t in tails) else None
        row["reasons"] = reasons = []
        if args.max_qnn_ms is not None:
            if row["worst_qnn_p95"] is None:
                reasons.append("missing QNN p95")
            elif row["worst_qnn_p95"] > args.max_qnn_ms:
                reasons.append(f'QNN p95 {row["worst_qnn_p95"]:.2f} ms > {args.max_qnn_ms:g}')
        reasons.extend(delivery_limits(group,args))
        row["eligible"] = not reasons
        rows.append(row)
    good = [r for r in rows if r["eligible"]]
    if good:
        limit = min(r["error"] for r in good)+args.tolerance
        for r in rows:
            if r["eligible"] and r["error"]>limit:
                r["reasons"].append(f'error {r["error"]:.4f} > {limit:.4f}')
                r["eligible"] = False
        good = [r for r in rows if r["eligible"]]
    for r in rows:
        def relative(k):
            return r[k]/max(.001,min(x[k] for x in good))
        r["score"]=None
        if r["eligible"]:
            r["score"] = (.40*relative("error") + .20*relative("age") + .10*relative("cpu")
                          + .10*max(x["fresh"] for x in good)/r["fresh"]
                          + (.20*relative("mj") if rail else 0))
    return sorted(rows,key=lambda r:(not r["eligible"],r["score"] or 0,r["error"]))


def tiered_rows(runs, args):
    """Rank the primary target first. A stricter age tier gets its own fidelity gate."""
    rows = summarize(runs, args)
    if not rows or not rows[0]["eligible"]:
        return rows
    selected = {Arm(**r["arm"]) for r in rows if r["eligible"]}
    for budget in args.fallback_age:
        tier = summarize(runs, argparse.Namespace(**{**vars(args), "max_age": budget}))
        for row in tier:
            arm = Arm(**row["arm"])
            if row["eligible"] and arm not in selected:
                row["fallback_age"] = budget
                rows.append(row)
                selected.add(arm)
    return ([r for r in rows if r["eligible"]] +
            [r for r in rows if Arm(**r["arm"]) not in selected])


def install(report, home=HOME):
    """Install only measured choices. Manual preferences stay separate."""
    key, ac, settings = report["key"], report["ac"], report["settings"]
    if not (isinstance(key,str) and key.isascii() and key.isdigit() and len(key)<=20 and ac in (0,1)):
        raise ValueError("Missing calibration identity or power source")
    if settings.get("compare_history"):
        raise ValueError("History comparisons cannot be installed")
    if settings.get("compare_cadence"):
        raise ValueError("Cadence comparisons cannot be installed")
    if settings.get("pan_recovery") or settings.get("compare_pans"):
        raise ValueError("Pan recovery is a replay experiment and cannot be installed")
    if settings["seconds"] < 6 or settings["rounds"] < 2:
        raise ValueError("Installation requires at least two rounds of six seconds or longer")
    rows = []
    for row in report["rows"]:
        if row["eligible"] and row["rounds"] == settings["rounds"]:
            limit = settings.get("max_qnn_ms")
            if limit is not None and not 0 < (row.get("worst_qnn_p95") or 0) <= limit <= 500:
                raise ValueError("Missing or over-budget QNN p95")
            if not row["rail"]:
                raise ValueError("No common power rail. Repeat with longer sampling windows")
            rows.append(dict(asdict(Arm(**row["arm"])), age=row["age"]))
    if not 1 <= len(rows) <= 256:
        raise ValueError("Installation requires 1 to 256 qualified configurations")
    profile = dict(version=1, key=key, ac=ac, rows=rows,
                   **{k:settings[k] for k in ("boost","native","reproject","max_age","max_reject","hz")})
    home.mkdir(parents=True, exist_ok=True)
    destination = home/f"{key}.json"
    with tempfile.TemporaryDirectory(dir=home) as tmp:
        draft = Path(tmp)/"profile"
        draft.write_text(json.dumps(profile, indent=2, allow_nan=False),encoding="utf8")
        if destination.exists():
            backup = Path(tmp)/"backup"
            backup.write_bytes(destination.read_bytes())
            backup.replace(destination.with_suffix(".json.bak"))
        draft.replace(destination)
    print(f"Installed {destination.name}. Restart HexEn and enable Auto.")


def parser():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("--bundle",type=Path,default=ROOT/"models/dlss5_presetb_unified")
    p.add_argument("--reference",default="2x_512")
    p.add_argument("--presets",nargs="+",default=["2x_384_512","2x_512"])
    p.add_argument("--mode",choices=["sync","async","both"],default="async")
    p.add_argument("--strategies",nargs="+",choices=["off","single",*FIRST,*BOTH],default=["off","balanced"])
    p.add_argument("--centers",nargs="+",type=int,default=[60])
    p.add_argument("--threads",nargs="+",type=int,default=[8])
    p.add_argument("--motion",choices=["on","off","both"],default="on")
    p.add_argument("--caps",nargs="+",type=int,default=[0])
    p.add_argument("--deadlines",nargs="+",type=int,default=[60])
    p.add_argument("--hz",type=int,default=120)
    p.add_argument("--boost",type=float,default=1.)
    p.add_argument("--native",action="store_true")
    p.add_argument("--reproject",action="store_true")
    p.add_argument("--frames-list",type=Path)
    p.add_argument("--compare-history",nargs="+",choices=[f"T{i}" for i in range(7)],
                   help="Compare these neural inputs against T0. Never installs.")
    p.add_argument("--history-strength",type=float,default=.5)
    p.add_argument("--include-predictive", action="store_true",
                   help="Include bounded predictive timing as a third arm in --compare-cadence.")
    p.add_argument("--compare-cadence", action="store_true",
                   help="Compare automatic timing with --fresh-cadence on the same Async inputs. Never installs.")
    p.add_argument("--compare-pans", action="store_true",
                   help="Replay r8, scaled matching, confidence weighting and both together. Never installs.")
    p.add_argument("--pan-recovery", action="store_true", help="Replay-only pan verification experiment with Local motion")
    p.add_argument("--stress",action="store_true",help="Pan over hard random edges to exercise cut rejection")
    p.add_argument("--seed",type=int,default=25)
    p.add_argument("--rounds",type=int,default=2)
    p.add_argument("--seconds",type=int,default=11)
    p.add_argument("--warmup",type=int,default=2)
    p.add_argument("--max-age",type=float,default=65.)
    p.add_argument("--max-qnn-ms",type=float,help="Require total executed QNN p95 within this budget in every round")
    p.add_argument("--fallback-age", type=float, nargs="+", default=[],
                   help="Optional descending p95 age budgets. Rank lower fidelity tiers separately.")
    p.add_argument("--min-fresh",type=float,default=30.)
    p.add_argument("--min-fps",type=float)
    p.add_argument("--max-reject",type=float,default=.05)
    p.add_argument("--tolerance",type=float,default=.25)
    p.add_argument("--rail",choices=["auto","NPU","SOC"],default="auto")
    action = p.add_mutually_exclusive_group()
    action.add_argument("--screen-soc",type=Path,metavar="RUN_DIRECTORY",
                        help="Rank a mirrored producer or offscreen queue study and cache a machine-specific lab decision")
    action.add_argument("--screen-renderers",type=Path,metavar="RUN_DIRECTORY",
                        help="Audit a matched pace_dx11 renderer run. Never installs a graphics policy.")
    action.add_argument("--screen-display",type=Path,metavar="RUN_DIRECTORY",
                        help="Summarize a synthetic display_lab series without loading models or installing a profile")
    action.add_argument("--install",action="store_true",help="Use qualified measurements in Auto after restarting")
    action.add_argument("--install-report",type=Path,help="Install a previously validated report.json")
    action.add_argument("--list",action="store_true")
    action.add_argument("--gpu-sched-lab",choices=["quick","full","replay","report"],
                        help="Run or summarize HexEn's integrated GPU scheduling, bridge, and Vulkan qualification lab")
    action.add_argument("--graphics-install",type=Path,metavar="REPORT_JSON",
                        help="Install a live-qualified companion graphics scheduling profile without altering Auto")
    action.add_argument("--graphics-rollback",type=str,metavar="PROFILE_KEY",
                        help="Restore the .bak snapshot of an installed companion graphics scheduling profile")
    p.add_argument("--graphics-home",type=Path,default=None,
                   help="Override directory for companion graphics scheduling profiles")
    return p


PAN_MODES = ("legacy", "scaled", "blend", "combined")
CADENCE_MODES = ("auto", "cadence")


def cadence_modes(args):
    return CADENCE_MODES + (("predictive",) if args.include_predictive else ())


def matched_groups(runs, args, policies, field):
    if len({(r["key"], r["ac"]) for r in runs}) != 1:
        raise ValueError("Model, runtime or AC state changed during the comparison")
    by_arm = {}
    for r in runs:
        arm = Arm(**r["arm"])
        by_arm.setdefault(arm, {}).setdefault(r[field], []).append(r)
    rows = []
    for arm, modes in by_arm.items():
        if set(modes) != set(policies) or any(len(g) != args.rounds for g in modes.values()):
            raise ValueError("Missing matched comparison results")
        if len({r["work"] for group in modes.values() for r in group}) != 1:
            raise ValueError("Working grids changed during comparison")
        for mode in policies:
            group = modes[mode]
            if {r["round"] for r in group} != set(range(1, args.rounds + 1)):
                raise ValueError("Missing or duplicate comparison rounds")
            rows.append((arm, mode, group))
    return rows


def history_modes(args):
    return tuple(dict.fromkeys(("T0", *args.compare_history)))


def history_rows(runs,args):
    rows=[]
    for arm,mode,group in matched_groups(runs,args,history_modes(args),"history"):
        keys=("age","fresh","qnn","center","rim","temporal","reject","fps","cpu")
        if not all(isinstance(r[k],(float,int)) and math.isfinite(r[k]) and r[k]>=0 for r in group for k in keys):
            raise ValueError("Invalid history measurement")
        row={k:statistics.mean(r[k] for r in group) for k in keys}
        stats=[r.get("history_stats") or {} for r in group]
        row.update(arm=asdict(arm),policy=mode,work=group[0]["work"],
                   limits=delivery_limits(group,args),active=sum(s.get("conditioned",0) for s in stats))
        if arm.mode=="async" and mode!="T0" and not all(s.get("conditioned",0) for s in stats):
            raise ValueError("No usable input history in one or more rounds")
        rows.append(row)
    return rows


def history_table(report):
    lines=["# Neural history comparison","",
           "Matched replays. Age is mean per-run p95. CPU is process ms per fresh correction. "
           "Temporal error uses the tuner's spatial reference. Check the motion lab separately.","",
           "| Preset | Grid | Mode | QNN ms | Age ms | Fresh/s | Rejected | CPU | Center | Rim | Temporal |",
           "|---|---|---|---:|---:|---:|---:|---:|---:|---:|---:|"]
    for row in report["comparison"]:
        labels=[Arm(**row["arm"]).label(),row["work"],row["policy"]]
        lines.append("| "+" | ".join(labels+[f"{row[k]:.4f}" for k in
            ("qnn","age","fresh","reject","cpu","center","rim","temporal")])+" |")
    return "\n".join(lines)+"\n"


def comparison_rows(runs, args):
    rows = []
    if args.compare_history:
        return history_rows(runs,args)
    policies, field = (cadence_modes(args), "cadence") if args.compare_cadence else (PAN_MODES, "pan_mode")
    rail = comparable_rail(runs,args.rail) if args.compare_cadence else None
    for arm, mode, group in matched_groups(runs, args, policies, field):
        metrics = ("fps","age","fresh","reject","center","rim","temporal","qnn")
        if args.compare_cadence:
            metrics += ("pickup","fresh_age")
        if any(r[k] is None or not math.isfinite(r[k]) or r[k]<0 for r in group for k in metrics):
            raise ValueError("Invalid comparison metric")
        row = {k: statistics.mean(r[k] for r in group) for k in metrics}
        row.update(arm=asdict(arm), policy=mode, work=group[0]["work"],
                   error=.5*row["center"]+.25*(row["rim"]+row["temporal"]),
                   worst_rejection=max(r["reject"] for r in group))
        if args.compare_cadence:
            for k in ("waits","hits","wait_ms"):
                row[k] = sum(r[k] for r in group)
            if not 0 <= row["hits"] <= row["waits"]:
                raise ValueError("Invalid producer wait counts")
            tails=[r.get("oldest") for r in group]
            if all(tails):
                fields=("prepare","pending","producer","ready","display_and_reuse")
                for tail in tails:
                    if not (tail["tail"]>0 and tail["tail"]==(tail["samples"]+19)//20 and
                            all(math.isfinite(tail[k]) and tail[k]>=0 for k in fields) and
                            math.isclose(sum(tail[k] for k in fields),tail["age"],abs_tol=1e-4)):
                        raise ValueError("Invalid correction timing breakdown")
                row["oldest"]={k:statistics.mean(t[k] for t in tails) for k in (*fields,"age")}
            row["worst_age"] = max(r["age"] for r in group)
            row["delivery_limits"] = delivery_limits(group,args)
            row["rail"] = rail
            row["mj"] = statistics.median(
                r["rails"][rail]["gross_mj_per_fresh"] for r in group) if rail else None
        else:
            recovered = sum(r["rejection_counts"]["recovered"] for r in group)
            weighted = sum(r["rejection_counts"]["weight_sum"] for r in group)
            if not 0 <= weighted <= recovered:
                raise ValueError("Invalid recovery weight")
            row.update(recovered=recovered, mean_weight=weighted/recovered if recovered else None)
        rows.append(row)
    return rows


def cadence_table(report):
    lines = ["# Async input timing", "",
             "Each row averages per-run values. Age and pickup use p95 milliseconds. "
             "First use measures p95 age at the first accepted presentation. "
             "QNN uses median milliseconds. Hits count waits that obtained a newer input. "
             "No settings were installed.", "",
             "| Preset and options | Grids | Policy | QNN | Pickup | First use | Age | Worst age | Fresh/s | Suppressed | Error | Hits / waits |",
             "|---|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|"]
    for r in report["comparison"]:
        lines.append(f'| {Arm(**r["arm"]).label()} | {r["work"]} | {r["policy"]} | {r["qnn"]:.2f} | '
                     f'{r["pickup"]:.2f} | {r["fresh_age"]:.2f} | {r["age"]:.2f} | {r["worst_age"]:.2f} | {r["fresh"]:.2f} | '
                     f'{r["reject"]:.1%} | {r["error"]:.3f} | {r["hits"]} / {r["waits"]} |')
    lines.extend(["", "## Delivery and energy", "",
                  "Delivery checks age, fresh corrections, suppression and FPS in every round. "
                  "Energy shows median gross millijoules per fresh correction from one common sensor. "
                  "A dash indicates incomparable or missing readings. This comparison does not install a policy.", "",
                  "| Preset and options | Policy | Rail | mJ / fresh | Delivery |",
                  "|---|---|---|---:|---|"])
    for r in report["comparison"]:
        cost = "-" if r.get("mj") is None else f'{r["mj"]:.1f}'
        verdict = ", ".join(r["delivery_limits"]) or "Pass"
        lines.append(f'| {Arm(**r["arm"]).label()} | {r["policy"]} | {r["rail"] or "-"} | {cost} | {verdict} |')
    if any("oldest" in r for r in report["comparison"]):
        lines.extend(["", "## Oldest 5% of accepted corrections", "",
                      "Mean times in ms for each run's oldest deliveries. Each row follows the same "
                      "corrections from input through composition, including reuse. Replay excludes Windows presentation.", "",
                      "| Preset and options | Policy | Prepare | Pending | Producer | Ready | Display + reuse | Total |",
                      "|---|---|---:|---:|---:|---:|---:|---:|"])
        for r in report["comparison"]:
            if "oldest" not in r:
                continue
            times=[f'{r["oldest"][k]:.2f}' for k in ("prepare","pending","producer","ready","display_and_reuse","age")]
            lines.append("| " + " | ".join([Arm(**r["arm"]).label(),r["policy"],*times]) + " |")
    return "\n".join(lines)+"\n"


def pan_table(report):
    settings = report["settings"]
    header = (f'{settings["hz"]} Hz · {settings["rounds"]} rounds · '
              f'{settings["seconds"]} s per run · {settings["reference"]} reference')
    lines = ["# Pan recovery comparison", "", header, "",
             "Each row averages per-run values. Age is the mean of p95 correction ages. "
             "Weight is the fraction of the neural correction retained on recovered frames only. "
             "A dash means no recoveries. Smaller error is better. These trials cannot install a profile.", "",
             "| Preset and options | Grids | Policy | Fresh/s | Age ms | Suppressed | Worst run | Recovered | Weight | Error | Temporal |",
             "|---|---|---|---:|---:|---:|---:|---:|---:|---:|---:|"]
    for r in report["comparison"]:
        weight = "-" if r["mean_weight"] is None else f'{r["mean_weight"]:.1%}'
        label = Arm(**r["arm"]).label()
        lines.append(f'| {label} | {r["work"]} | {r["policy"]} | {r["fresh"]:.2f} | {r["age"]:.2f} | '
                     f'{r["reject"]:.1%} | {r["worst_rejection"]:.1%} | {r["recovered"]} | {weight} | '
                     f'{r["error"]:.3f} | {r["temporal"]:.3f} |')
    lines += ["", "Legacy runs the r8 experiment. Scaled adjusts the search and sampling for the grid. "
              "Blend weights verified r8 matches by confidence. Combined applies both changes. "
              "Use the fixed-cadence comparison to isolate scheduling effects.", ""]
    return "\n".join(lines)


def screen_renderers(folder):
    """Screen submission and freshness only. These clocks cannot establish scanout latency."""
    report=json.loads((folder/"summary.json").read_bytes())
    arms=report["samples"]
    from scripts.presentation_modes import RENDERER_TRIALS, verify_renderer
    allowed=set(RENDERER_TRIALS)
    if not 2<=len(arms) or not set(arms)<=allowed or not {"dx11","dx11-wake"}.intersection(arms):
        raise ValueError("Include a DX11 control and only renderer arms")
    counts={len(samples) for samples in arms.values()}
    if len(counts)!=1 or min(counts)<2 or len({report["players"][key] for key in arms})!=1:
        raise ValueError("Need matched repeated runs of one executable")
    common=None
    rows={}
    for arm,samples in arms.items():
        for i,row in enumerate(samples):
            record=json.loads((folder/f"{i}-{arm}.json").read_bytes())
            h=record["hybrid"]
            verify_renderer(record,arm)
            gate=record["live_stages_ms"]["admission"]
            if gate["timeouts"] or gate["fallback"]:
                raise ValueError(f"Presentation failure for {arm} round {i}")
            if (row["frames"]!=h["frames"] or record["capture"]["retries"]):
                raise ValueError(f"Unqualified or mixed renderer for {arm} round {i}")
            scope=(record["hardware"],record["resolution"],record["config"],record["pipeline_key"],
                   record["capture"]["actual"],record["effect_rate"],record.get("camera_fov",0),
                   len((h.get("dx12_queue_ms") or [[]])[0]),record.get("capture_clock",False))
            if common is not None and scope!=common:
                raise ValueError("Mismatched device, bundle, scene settings or motion")
            common=scope
        fields=("target_p99","overlay_gap_p95_ms","overlay_gap_p99_ms","correction_age_p95_ms",
                "fresh_corrections_per_s","cpu_cores","dx12_busy","early_offers")
        rows[arm]={k:round(statistics.median(s[k] for s in samples),3) for k in fields}
        rows[arm]["worst_p99_ms"]=round(max(s["overlay_gap_p99_ms"] for s in samples),3)
    return dict(scene=report["scene"],panel=report.get("panel","hidden"),pulse=report.get("pulse",0),
                shader=report.get("shader",0),family=report.get("family"),rounds=min(counts),
                seconds=report["seconds"],hardware=common[0],
                size=common[1],preset=common[2]["preset"],pipeline_key=common[3],median=rows,
                installable=False,scope="Synthetic target and overlay submissions only")


def _summarize_soc_cache(soc_dir: Path, graphics_home: Path):
    rows = []
    if soc_dir.is_dir():
        for p in sorted(soc_dir.glob("*.json")):
            try:
                data = json.loads(p.read_text(encoding="utf-8"))
            except (OSError, ValueError):
                continue
            rows.append((p.stem, data))
    print("HexEn GPU Scheduling & Vulkan Qualification Lab")
    print(f"SoC cache directory: {soc_dir}")
    print(f"Cached reports found: {len(rows)}")
    for stem, data in rows:
        kind = data.get("kind") or ("queue_lanes" if "summary" in data and "dx11" in str(data) else "soc_study")
        inst = data.get("installable", False)
        plat = data.get("platform") or (data.get("scope") or {}).get("platform") or {}
        os_build = plat.get("os_build", "-")
        hz = plat.get("primary_hz", "-")
        ac = plat.get("ac", "-")
        detail = ""
        if kind == "capability_report":
            caps = data.get("capabilities") or {}
            vk = caps.get("vulkan_native") or {}
            tl = caps.get("vulkan_translation_layers") or []
            detail = f"vk_native={vk.get('api_decoded', 'none')} translation_layers={len(tl)}"
        elif kind == "preempt_report":
            cmp_p = (data.get("comparisons") or {}).get("priority") or {}
            detail = f"priority_arms={len(cmp_p)} elevated_lab={data.get('elevated_priority', False)}"
        elif kind == "bridge_report":
            edges = data.get("edges") or {}
            zc = [k for k, v in edges.items() if isinstance(v, dict) and v.get("verified_zero_copy")]
            detail = f"verified_zero_copy={','.join(zc) or 'none'}"
        elif kind == "vulkan_ext_report":
            ext = data.get("extensions") or {}
            ip_ok = ((ext.get("qcom_image_processing") or {}).get("box_filter") or {}).get("numerically_validated")
            tradeoff = ext.get("tile_memory_preemption_tradeoff")
            flow_gfx = ((((ext.get("optical_flow_contention") or {}).get("under_dx12_gfx_c4") or {}).get("flow") or {}).get("roundtrip_p95_ms"))
            hyb = ext.get("hybrid_replay") or {}
            vkh = (((hyb.get("vk_high_under_gfx") or {}).get("observed_service_delay_ms") or {}).get("p95"))
            dx = (((hyb.get("dx12_normal_under_gfx") or {}).get("observed_service_delay_ms") or {}).get("p95"))
            detail = f"box_ok={ip_ok} tile_tradeoff={tradeoff} flow_gfx_p95={flow_gfx} hyb_vk_high_p95={vkh} hyb_dx12_p95={dx}"
        elif data.get("winner"):
            w = data["winner"]
            detail = f"lab_winner={w.get('label', w.get('arm', '-'))}"
        print(f"  - [{kind}] {stem[:12]}.. os={os_build} hz={hz} ac={ac} installable={inst} {detail}".rstrip())
    installed = []
    if graphics_home.is_dir():
        for p in sorted(graphics_home.glob("*.json")):
            try:
                prof = json.loads(p.read_text(encoding="utf-8"))
            except (OSError, ValueError):
                continue
            if "policy" in prof and "scope" in prof:
                installed.append(p.name)
    print(f"Companion graphics profiles ({graphics_home}): {installed or 'none installed (default Auto untouched)'}")
    print("Unlocked-desktop live verification commands (run manually when display is unlocked):")
    print("  1. python -B -m scripts.graphics_lab --panel --wgc --auto-vulkan --cache")
    print("  2. python -B -m scripts.pace_game --pid <GamePID> --bundle models/dlss5_presetb_unified --display-events --measure-energy --thermal-samples --rounds 2 --seconds 17 --arms dx12-direct-clock-overlap dx12-direct-clock-adaptive dx12-direct-clock-predict")
    print("  3. python -B -m scripts.display_lab --seconds 15 --rounds 2 --trace --gpu-time")
    print("  4. python -B -m scripts.collect_scheduler --elevate")
    print("  5. .\\HexEn.ps1 --tune-pipeline --gpu-sched-lab report")


def run_gpu_sched_lab(mode: str, graphics_home: Path | None = None):
    soc_dir = ROOT / "results" / "soc"
    home = graphics_home or HOME
    py = [sys.executable, "-B", "-m"]
    if mode == "report":
        _summarize_soc_cache(soc_dir, home)
        return
    if mode == "replay":
        cmds = [
            py + ["scripts.graphics_lab", "--panel", "--auto-vulkan", "--cache"],
            py + ["scripts.queue_lanes", "--auto"],
            py + ["scripts.display_lab", "--replay"],
        ]
    elif mode == "quick":
        cmds = [
            py + ["scripts.graphics_lab", "--panel", "--auto-vulkan", "--cache"],
            py + ["scripts.preempt_lab", "--seconds", "1.5", "--rounds", "1"],
            py + ["scripts.gpu_htp_bridge_lab", "--warmup", "1", "--rounds", "6"],
            py + ["scripts.vulkan_ext_lab", "--seconds", "1.5"],
        ]
    else:  # full
        cmds = [
            py + ["scripts.graphics_lab", "--panel", "--auto-vulkan", "--cache"],
            py + ["scripts.queue_lanes", "--auto"],
            py + ["scripts.preempt_lab", "--seconds", "2.5", "--rounds", "2"],
            py + ["scripts.gpu_htp_bridge_lab"],
            py + ["scripts.vulkan_ext_lab", "--seconds", "2.0"],
            py + ["scripts.display_lab", "--replay"],
        ]
    for cmd in cmds:
        subprocess.run(cmd, cwd=ROOT, check=True)
    _summarize_soc_cache(soc_dir, home)


def main():
    args=parser().parse_args()
    if args.screen_soc:
        from scripts.soc_scope import cache
        print(json.dumps(cache(args.screen_soc),indent=2,allow_nan=False))
        return
    if args.screen_renderers:
        print(json.dumps(screen_renderers(args.screen_renderers),indent=2,allow_nan=False))
        return
    if args.screen_display:
        from scripts.display_report import analyze
        print(json.dumps(analyze(args.screen_display),indent=2,allow_nan=False))
        return
    if args.gpu_sched_lab:
        run_gpu_sched_lab(args.gpu_sched_lab, graphics_home=args.graphics_home)
        return
    if args.graphics_install:
        from scripts.soc_scope import install_graphics_profile
        dest = install_graphics_profile(json.loads(args.graphics_install.read_bytes()),
                                        home=args.graphics_home or HOME)
        print(f"Installed companion graphics profile {dest.name} (Auto default unchanged).")
        return
    if args.graphics_rollback:
        from scripts.soc_scope import rollback_graphics_profile
        dest = rollback_graphics_profile(args.graphics_rollback, home=args.graphics_home or HOME)
        print(f"Rolled back companion graphics profile {dest.name}.")
        return
    if args.compare_history and (args.compare_cadence or args.compare_pans or args.pan_recovery or
                                 args.install or args.install_report or args.max_qnn_ms is not None or
                                 not 0<args.history_strength<=1 or len(history_modes(args))<2):
        raise ValueError("Choose a separate history comparison with at least one active variant and no installation")
    if args.include_predictive and not args.compare_cadence:
        raise ValueError("--include-predictive requires --compare-cadence")
    if args.compare_cadence and (args.pan_recovery or args.compare_pans or args.install or args.install_report
                                 or args.mode!="async" or args.motion!="on" or any(args.caps)):
        raise ValueError("Cadence comparison requires uncapped Async Local motion and cannot be installed")
    if args.pan_recovery and args.compare_pans:
        raise ValueError("Choose one pan experiment")
    if (args.pan_recovery or args.compare_pans) and (args.install or args.install_report or args.mode!="async" or args.motion!="on"):
        raise ValueError("Pan recovery requires Async Local motion and cannot be installed")
    if args.install_report:
        install(json.loads(args.install_report.read_bytes()))
        return
    if args.max_qnn_ms is not None and (not 0 < args.max_qnn_ms <= 500 or args.compare_cadence or args.compare_pans):
        raise ValueError("Use a QNN budget in (0, 500] ms on a ranked calibration")
    if args.min_fps is None:
        args.min_fps=args.hz*.95
    if (not (0<args.max_age<=500 and 0<=args.max_reject<=1 and 0<args.min_fps<=args.hz
             and 0<args.min_fresh<=args.hz and 0<=args.tolerance<=255)
            or args.rounds<1 or args.seconds<2 or not 1<=args.warmup<=60 or not 15<=args.hz<=240
            or not .25<=args.boost<=3 or any(not 20<=s<=75 for s in args.centers)
            or any(not 4<=t<=8 for t in args.threads) or any(not 0<=v<=240 for v in args.caps)
            or any(d and not 15<=d<=240 for d in args.deadlines)):
        raise ValueError("Invalid search bounds")
    if any(not 0 < b < a for a,b in zip([args.max_age, *args.fallback_age], args.fallback_age)):
        raise ValueError("Fallback ages must decrease below the primary budget")
    args.bundle=args.bundle.resolve()
    manifest=json.loads((args.bundle/"unified_manifest.json").read_bytes())
    if args.reference not in {p["id"] for p in manifest["presets"] if not p.get("tile_ref")}:
        raise ValueError("Reference must name a real-time preset in this bundle")
    arms=list(dict.fromkeys(candidates(manifest,args)))
    if not arms:
        raise ValueError("No compatible configurations")
    if args.list:
        for a in arms:
            print(a.label())
        return
    from scripts.run_universal_overlay import build_overlay, resolve_runtime_sdk, sdk_htp_environment
    from scripts.benchmark_sustained_session import TelemetrySampler
    exe=build_overlay()
    sdk,_=resolve_runtime_sdk()
    env=sdk_htp_environment(sdk) if sdk else None
    HOME.mkdir(exist_ok=True,parents=True)
    folder=Path(tempfile.mkdtemp(prefix="run-",dir=HOME))
    modes = (history_modes(args) if args.compare_history else cadence_modes(args)
             if args.compare_cadence else PAN_MODES if args.compare_pans else (None,))
    per_round = len(arms)*len(modes)
    print(f"{folder.relative_to(ROOT)}: {per_round} candidates x {args.rounds} rounds",flush=True)
    def launch(cmd):
        with (folder/"last.log").open("w") as log:
            subprocess.run([exe,"--config",args.bundle,*cmd],cwd=ROOT,check=True,env=env,
                           timeout=max(180,args.warmup+args.seconds+45),stdout=log,stderr=subprocess.STDOUT)
    sampler=TelemetrySampler(native_exe=exe)
    runs=[]
    with tempfile.TemporaryDirectory(dir=folder) as tmp:
        listing,ref=prepare(Path(tmp),args,launch)
        sampler.start()
        try:
            sampler.wait_for_first_sample()
            plan = list(itertools.product(arms, modes))
            for n in range(args.rounds):
                for arm,mode in (plan if n%2==0 else reversed(plan)):
                    r=measure(arm,args,listing,ref,launch,sampler,mode)
                    r["round"]=n+1
                    runs.append(r)
                    (folder/"runs.json").write_text(json.dumps(runs,indent=2,allow_nan=False))
                    print(arm.label(),mode or r["pan_mode"],round(r["fresh"],2),round(r["age"],2),
                          f'{r["reject"]:.1%} suppressed',
                          {k:int(v["gross_mj_per_fresh"]) for k,v in r["rails"].items()},flush=True)
        finally:
            sampler.stop()
    if args.compare_history or args.compare_pans or args.compare_cadence:
        report=dict(key=runs[0]["key"], ac=runs[0]["ac"], comparison=comparison_rows(runs,args),
                    settings={k:v for k,v in vars(args).items() if k not in ("bundle","frames_list")})
        (folder/"comparison.json").write_text(json.dumps(report,indent=2,allow_nan=False))
        table=history_table if args.compare_history else cadence_table if args.compare_cadence else pan_table
        (folder/"comparison.md").write_text(table(report),encoding="utf8")
        print("Measurement only. See comparison.md for results.")
        return
    rows=tiered_rows(runs,args)
    report=dict(key=runs[0]["key"],ac=runs[0]["ac"],rows=rows,
                settings={k:v for k,v in vars(args).items() if k not in ("bundle","frames_list")})
    (folder/"report.json").write_text(json.dumps(report,indent=2,allow_nan=False))
    if args.max_qnn_ms is not None:
        print(f"QNN p95 limit {args.max_qnn_ms:g} ms per round, including both passes")
        for row in rows:
            tail = row["worst_qnn_p95"]
            timing = f"{tail:.2f} ms" if tail is not None else "unavailable"
            print(Arm(**row["arm"]).label(), row["work"], "worst p95", timing,
                  "within budget" if tail is not None and tail <= args.max_qnn_ms else "excluded")
    for row in rows:
        if row["reasons"]:
            print(Arm(**row["arm"]).label(), "excluded by", ", ".join(row["reasons"]))
    if not rows or not rows[0]["eligible"]:
        print("No eligible result")
        return 2
    for row in rows:
        energy = f"{row['mj']:.1f} mJ" if row["rail"] else "energy unavailable"
        status = f"fallback {row['fallback_age']:g} ms" if "fallback_age" in row else (
            "pass" if row["eligible"] else "excluded")
        print(Arm(**row["arm"]).label(), status,
              f"{row['fresh']:.2f} fresh/s, p95 {row['age']:.2f} ms, error {row['error']:.3f}, {energy}")
    print("Best measured configuration:",Arm(**rows[0]["arm"]).label(),rows[0]["rail"] or "energy unavailable")
    if args.install:
        install(report)


if __name__=="__main__":
    try:
        sys.exit(main())
    except (OSError, ValueError, subprocess.SubprocessError) as exc:
        sys.exit(f"Calibration failed. {exc}")
