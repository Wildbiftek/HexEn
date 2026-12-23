"""Calibrate HexEn with actual Sync/Async delivery, fidelity and power measurements."""
from __future__ import annotations

import argparse
from contextlib import contextmanager
from dataclasses import asdict, dataclass
import itertools
import json
import math
from pathlib import Path
import statistics
import subprocess
import sys
import tempfile
import threading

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
    slack_eco: bool = False
    thermal_cadence: bool = False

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
        if self.slack_eco:
            opts.append("slack")
        if self.thermal_cadence:
            opts.append("cadence")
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
                slack_mode = getattr(args, "slack_eco", "off")
                slack_opts = [False] if sync else {"off": [False], "on": [True], "both": [False, True]}[slack_mode]
                cadence_mode = getattr(args, "thermal_cadence", "off")
                cadence_opts = [False] if sync else {"off": [False], "on": [True], "both": [False, True]}[cadence_mode]
                for center,threads,motion,cap,deadline,slack_eco,thermal_cadence in itertools.product(
                        [60] if pair=="off" else args.centers, args.threads,
                        [False] if sync else {"on":[True],"off":[False],"both":[False,True]}[args.motion],
                        [0] if sync else args.caps, args.deadlines if sync else [0], slack_opts, cadence_opts):
                    if pair=="dense" and center>65:
                        continue
                    yield Arm(pid,mode,pair,center,threads,motion,cap,deadline,slack_eco,thermal_cadence)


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
    cmd.append("--temporal-reprojection" if args.reproject else "--no-temporal-reprojection")
    cmd += ["--npu-deadline-hz",str(arm.deadline)] if arm.deadline else ["--no-npu-deadline"]
    if arm.slack_eco:
        cmd.append("--slack-eco")
    if arm.thermal_cadence:
        cmd.append("--thermal-cadence")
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
            or bool(data.get("slack_eco", False)) != arm.slack_eco
            or bool(data.get("thermal_cadence", False)) != arm.thermal_cadence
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
                qpc_window=data.get("qpc_window"), qpc_frequency=data.get("qpc_frequency"),
                cpu=data["process_cpu"]["ms_per_fresh_effect"],rails=rails,**data["fidelity"])


def comparable_rail(runs, requested):
    """Use one sensor and one rail across every arm and round. Never silently substitute NPU for explicit SOC."""
    order = ["SOC", "NPU"] if requested == "auto" else [requested]
    for name in order:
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


def pareto_frontier(rows, *, use_rail=True):
    """Compute Pareto dominance across (error, age, mj[, -fresh]) among qualified candidates."""
    eligible = [r for r in rows if r.get("eligible")]
    def _obj_vec(r):
        vals = [float(r["error"]), float(r["age"])]
        if use_rail and r.get("mj") is not None:
            vals.append(float(r["mj"]))
        else:
            vals.append(-float(r["fresh"]))
        return vals
    for r in rows:
        if not r.get("eligible"):
            r["pareto_optimal"] = False
            r["dominated_by"] = []
            continue
        rv = _obj_vec(r)
        dom_by = []
        for other in eligible:
            if other is r:
                continue
            ov = _obj_vec(other)
            if all(a <= b + 1e-12 for a, b in zip(ov, rv)) and any(a < b - 1e-9 for a, b in zip(ov, rv)):
                dom_by.append(Arm(**other["arm"]).label())
        r["pareto_optimal"] = not dom_by
        r["dominated_by"] = sorted(dict.fromkeys(dom_by))
    return [r for r in rows if r.get("pareto_optimal")]


def _pick_stock_baseline(row, good):
    arm = row["arm"]
    same_family = [
        x for x in good
        if x["arm"]["pair"] == "off"
        and x["arm"]["preset"] == arm["preset"]
        and x["arm"]["mode"] == arm["mode"]
        and x["arm"]["threads"] == arm["threads"]
        and x["arm"]["motion"] == arm["motion"]
        and x["arm"].get("deadline", 0) == arm.get("deadline", 0)
        and x["arm"].get("cap", 0) == arm.get("cap", 0)
        and bool(x["arm"].get("slack_eco", False)) == bool(arm.get("slack_eco", False))
        and bool(x["arm"].get("thermal_cadence", False)) == bool(arm.get("thermal_cadence", False))
    ]
    if same_family:
        return min(same_family, key=lambda x: (x["error"], x["age"]))
    return None


def summarize(runs, args):
    """Rank qualified candidates under selected objective with Pareto frontier & stock noise-tie guard."""
    groups = {}
    for run in runs:
        groups.setdefault(Arm(**run["arm"]),[]).append(run)
    if len({(r["key"],r["ac"]) for r in runs})!=1:
        raise ValueError("Model, runtime or AC state changed during calibration")
    objective = getattr(args, "objective", "balanced") or "balanced"
    noise_pct = float(getattr(args, "energy_noise_pct", 3.0) or 0.0)
    rail = comparable_rail(runs,args.rail)
    # Displayed work and produced work are different denominators. If any
    # arm lacks reliable display IDs, score the whole cohort on output.
    def matched_display(run):
        rr = run["rails"][rail]
        value = rr.get("displayed_fresh_per_j")
        return ((rr.get("display_attribution") or run.get("display_attribution")) == "matched_display_id"
                and isinstance(value, (float, int)) and math.isfinite(value) and value > 0)
    matched = bool(rail) and all(matched_display(run) for run in runs)
    rows = []
    for arm,group in groups.items():
        keys = ["fps","age","fresh","reject","qnn","center","rim","temporal","cpu"]
        if any(not r["fresh"] or not r["cpu"] or not r["age"] for r in group):
            continue
        if not all(math.isfinite(r[k]) and r[k] >= 0 for r in group for k in keys):
            raise ValueError("Invalid measurements")
        row = {k: statistics.median(r[k] for r in group) for k in keys}
        rail_source = group[0]["rails"][rail]["source"] if rail else None
        mj_val = statistics.median(r["rails"][rail]["gross_mj_per_fresh"] for r in group) if rail else None
        dfpj_vals = [r["rails"][rail]["displayed_fresh_per_j"] for r in group] if matched else []
        fresh_per_j = round(1000.0 / mj_val, 4) if (mj_val and mj_val > 0) else None
        disp_fresh_per_j = round(statistics.median(dfpj_vals), 4) if dfpj_vals else fresh_per_j
        disp_attr = "matched_display_id" if matched else ("fresh_output_proxy" if rail else "unavailable")

        inc_vals = [r["incremental"]["incremental_mj_per_fresh"] for r in group
                    if isinstance(r.get("incremental"), dict) and r["incremental"].get("incremental_mj_per_fresh") is not None]
        inc_rel = all(r["incremental"].get("reliable") for r in group if isinstance(r.get("incremental"), dict))
        inc_reasons = sorted({rs for r in group if isinstance(r.get("incremental"), dict)
                              for rs in r["incremental"].get("unreliable_reasons", [])})
        inc_mj = round(statistics.median(inc_vals), 4) if len(inc_vals) == len(group) and inc_vals else None

        row.update(
            arm=asdict(arm),
            work=group[0]["work"],
            rounds=len(group),
            rail=rail,
            rail_source=rail_source,
            rail_warning=("Using NPU rail fallback because SOC rail was unavailable" if (args.rail == "auto" and rail == "NPU") else None),
            mj=mj_val,
            fresh_per_j=fresh_per_j,
            displayed_fresh_per_j=disp_fresh_per_j,
            display_attribution=disp_attr,
            incremental_mj=inc_mj,
            incremental_reliable=inc_rel if inc_mj is not None else False,
            incremental_reasons=inc_reasons,
            objective=objective,
        )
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
    pareto_frontier(rows, use_rail=bool(rail))
    for r in rows:
        def relative(k):
            return r[k]/max(.001,min(x[k] for x in good))
        r["score"] = None
        r["within_noise_of_stock"] = False
        if r["eligible"]:
            if objective == "performance":
                r["score"] = (.35*relative("age") + .30*relative("qnn") + .20*relative("error")
                              + .10*relative("cpu") + (.05*relative("mj") if rail else 0))
            elif objective == "efficiency":
                if rail and r.get("displayed_fresh_per_j") and r["displayed_fresh_per_j"] > 0:
                    best_dfpj = max(x["displayed_fresh_per_j"] for x in good if x.get("displayed_fresh_per_j"))
                    r["score"] = (.55*(best_dfpj / r["displayed_fresh_per_j"])
                                  + .25*relative("error") + .20*relative("age"))
                else:
                    r["score"] = (.40*relative("error") + .30*relative("age")
                                  + .20*max(x["fresh"] for x in good)/r["fresh"] + .10*relative("cpu"))
            else:  # balanced
                r["score"] = (.40*relative("error") + .20*relative("age") + .10*relative("cpu")
                              + .10*max(x["fresh"] for x in good)/r["fresh"]
                              + (.20*relative("mj") if rail else 0))
    # Stock may appear last in a reversed comparison. Finish scoring all
    # arms before applying the paired noise guard.
    for r in rows:
        if r["eligible"]:
            stock_ref = _pick_stock_baseline(r, good) if r["arm"]["pair"] != "off" and rail and noise_pct > 0 else None
            if stock_ref and stock_ref["mj"] and r["mj"]:
                gain_pct = 100.0 * (stock_ref["mj"] - r["mj"]) / stock_ref["mj"]
                if -noise_pct <= gain_pct < noise_pct and r["error"] >= stock_ref["error"] - 1e-4:
                    r["within_noise_of_stock"] = True
                    r["score"] = max(r["score"], stock_ref["score"] + 0.02)
        r["tradeoff"] = {
            "objective": objective,
            "rail": rail,
            "rail_source": r.get("rail_source"),
            "gross_mj_per_fresh": r.get("mj"),
            "incremental_mj_per_fresh": r.get("incremental_mj"),
            "incremental_reliable": r.get("incremental_reliable"),
            "fresh_per_j": r.get("fresh_per_j"),
            "displayed_fresh_per_j": r.get("displayed_fresh_per_j"),
            "display_attribution": r.get("display_attribution"),
            "age_p95_ms": r.get("age"),
            "error": r.get("error"),
            "qnn_ms": r.get("qnn"),
            "pareto_optimal": r.get("pareto_optimal"),
            "dominated_by": r.get("dominated_by"),
            "within_noise_of_stock": r.get("within_noise_of_stock"),
        }
    return sorted(rows,key=lambda r:(not r["eligible"], r.get("within_noise_of_stock", False), r["score"] or 0, r["error"]))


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


def rollback_profile(key: str, home=HOME) -> Path:
    """Restore the .json.bak snapshot of an installed Auto profile atomically."""
    if not (isinstance(key, str) and key.isascii() and key.isdigit() and len(key) <= 20):
        raise ValueError("Invalid calibration profile key")
    bak = home / f"{key}.json.bak"
    dst = home / f"{key}.json"
    if not bak.is_file():
        raise FileNotFoundError(f"Missing backup profile: {bak}")
    payload = bak.read_bytes()
    json.loads(payload)
    with tempfile.TemporaryDirectory(dir=home) as tmp:
        staged = Path(tmp) / "restore"
        staged.write_bytes(payload)
        staged.replace(dst)
    return dst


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
    if settings.get("slack_eco", "off") != "off":
        raise ValueError("Slack-eco calibration is a replay experiment and cannot be installed")
    if settings.get("thermal_cadence", "off") != "off":
        raise ValueError("Thermal-cadence calibration is an opt-in experiment and cannot be installed")
    if settings.get("gpu_load") or report.get("installable") is False:
        raise ValueError("GPU-contended or non-installable calibration cannot be installed")
    if settings["seconds"] < 6 or settings["rounds"] < 2:
        raise ValueError("Installation requires at least two rounds of six seconds or longer")
    rows = []
    first_eligible = None
    for row in report["rows"]:
        if row["eligible"] and row["rounds"] == settings["rounds"]:
            if row["arm"].get("slack_eco"):
                raise ValueError("Slack-eco calibration is a replay experiment and cannot be installed")
            if row["arm"].get("thermal_cadence"):
                raise ValueError("Thermal-cadence calibration is an opt-in experiment and cannot be installed")
            limit = settings.get("max_qnn_ms")
            if limit is not None and not 0 < (row.get("worst_qnn_p95") or 0) <= limit <= 500:
                raise ValueError("Missing or over-budget QNN p95")
            if not row["rail"]:
                raise ValueError("No common power rail. Repeat with longer sampling windows")
            if first_eligible is None:
                first_eligible = row
            row_fields = {k: v for k, v in asdict(Arm(**row["arm"])).items() if k not in ("slack_eco", "thermal_cadence")}
            rows.append(dict(row_fields, age=row["age"]))
    if not 1 <= len(rows) <= 256:
        raise ValueError("Installation requires 1 to 256 qualified configurations")
    objective = report.get("objective") or settings.get("objective") or "balanced"
    rail_name = report.get("rail") or (first_eligible or {}).get("rail")
    tradeoff = report.get("tradeoff") or (first_eligible or {}).get("tradeoff") or {}
    profile = dict(version=1, key=key, ac=ac, rows=rows,
                   objective=objective, rail=rail_name, tradeoff=tradeoff,
                   **{k:settings[k] for k in ("boost","native","reproject","max_age","max_reject","hz")})
    if report.get("model_fingerprint"):
        profile["model_fingerprint"] = report["model_fingerprint"]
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
    p.add_argument("--slack-eco",choices=["off","on","both"],default="off",
                   help="Evaluate --slack-eco on Async arms (replay-only, never installs)")
    p.add_argument("--thermal-cadence",choices=["off","on","both"],default="off",
                   help="Evaluate --thermal-cadence integer frame stride on Async arms (opt-in lab, never installs)")
    p.add_argument("--gpu-load",action="store_true",
                   help="Run concurrent offscreen DX12 graphics load (preempt_producer) during replay calibration. Never installs.")
    p.add_argument("--gpu-load-chunks",type=int,default=4,
                   help="DX12 command-list groups per batch for --gpu-load (must divide 32: 1,2,4,8,16,32)")
    p.add_argument("--gpu-load-rate",type=int,default=0,
                   help="Producer batches/s cap for --gpu-load (0=uncapped 100%% duty, e.g. 45 for ~10-12%% headroom)")
    p.add_argument("--gpu-load-window",type=int,default=0,
                   help="Cooperative in-flight group window depth for --gpu-load (0=unbounded, 1..8, e.g. 2)")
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
    p.add_argument("--objective",choices=["performance","balanced","efficiency"],default="balanced",
                   help="Auto selection objective within quality, rate and pacing budgets")
    p.add_argument("--interleave-bypass",action="store_true",
                   help="Measure a matched bypass baseline each round for incremental SoC energy")
    p.add_argument("--energy-noise-pct",type=float,default=3.0,
                   help="Prefer stock control when energy difference lies inside this noise band")
    p.add_argument("--profile-home",type=Path,default=None,
                   help="Override profile output/install directory (keeps active results/pipeline untouched)")
    action = p.add_mutually_exclusive_group()
    action.add_argument("--screen-soc",type=Path,metavar="RUN_DIRECTORY",
                        help="Rank a mirrored producer or offscreen queue study and cache a machine-specific lab decision")
    action.add_argument("--screen-renderers",type=Path,metavar="RUN_DIRECTORY",
                        help="Audit a matched pace_dx11 renderer run. Never installs a graphics policy.")
    action.add_argument("--screen-display",type=Path,metavar="RUN_DIRECTORY",
                        help="Summarize a synthetic display_lab series without loading models or installing a profile")
    action.add_argument("--install",action="store_true",help="Use qualified measurements in Auto after restarting")
    action.add_argument("--install-report",type=Path,help="Install a previously validated report.json")
    action.add_argument("--rollback-profile",type=str,metavar="PROFILE_KEY",
                        help="Restore .json.bak of an Auto profile key")
    action.add_argument("--list",action="store_true")
    action.add_argument("--gpu-sched-lab",choices=["quick","full","replay","report","lpac","inframe"],
                        help="Run or summarize HexEn's integrated GPU scheduling, bridge, LPAC, in-frame, and Vulkan qualification lab")
    p.add_argument("--lpac-mode",choices=["dry-run","quick","full","resume","trace","replay","explain"],
                   default="quick",help="Sub-mode for --gpu-sched-lab lpac")
    p.add_argument("--lpac-dir",type=Path,default=None,
                   help="Existing LPAC run directory for --lpac-mode resume or explain")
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
            hags = (caps.get("d3d12_hags") or {}).get("status")
            qgrp = (caps.get("d3d12_queue_groupings") or {}).get("compute_queues_per_3d_queue")
            dynp = (caps.get("d3d12_dynamic_global_priority") or {}).get("any_elevated_non_realtime_applied")
            extra = [f"{k}={v}" for k, v in (("hags", hags), ("qgrp", qgrp), ("dynprio", dynp)) if v is not None]
            if extra:
                detail += " " + " ".join(extra)
        elif kind == "vk_contention_report":
            host_xfer = data.get("d3d11_external_host_transfer")
            dozen_diag = "vk-dozen-async" in (data.get("pdh_engines") or {})
            detail = f"d3d11_host_xfer={host_xfer} dozen_diag={dozen_diag}"
        elif kind == "inframe_report":
            off = data.get("offscreen") or {}
            detail = (
                f"groups={data.get('groups')} verify_ok={data.get('verify_ok')} "
                f"all_go={data.get('all_go')} worst_added_p95={off.get('worst_added_frame_p95_ms')}ms"
            )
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
        elif kind == "lpac_report":
            sl = data.get("shortlist") or []
            etw = data.get("etw_status", "-")
            detail = f"routing={data.get('routing_verdict', '-')} shortlist={','.join(sl) or 'none'} etw={etw}"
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
    print("  2. python -B -m scripts.pace_game --pid <GamePID> --bundle models/dlss5_presetb_unified --display-events --measure-energy --thermal-samples --rounds 2 --seconds 17 --arms off dx12-direct-clock-blit dx12-direct-clock-overlap")
    print("  3. python -B -m scripts.pace_game --pid <GamePID> --bundle models/dlss5_presetb_unified --display-events --measure-energy --thermal-samples --rounds 2 --seconds 17 --arms dx12-direct-clock-overlap dx12-direct-clock-adaptive dx12-direct-clock-predict")
    print("  4. python -B -m scripts.display_lab --seconds 15 --rounds 2 --trace --gpu-time")
    print("  5. python -B -m scripts.collect_scheduler --elevate")
    print("  6. .\\HexEn.ps1 --tune-pipeline --gpu-sched-lab report")


def run_gpu_sched_lab(mode: str, graphics_home: Path | None = None, *, lpac_mode: str = "quick", lpac_dir: Path | None = None):
    soc_dir = ROOT / "results" / "soc"
    home = graphics_home or HOME
    py = [sys.executable, "-B", "-m"]
    if mode == "report":
        _summarize_soc_cache(soc_dir, home)
        return
    if mode == "lpac":
        cmd = [*py, "scripts.preempt_lab", "--auto-vulkan", "--lpac", lpac_mode]
        if lpac_dir is not None:
            cmd.extend(["--lpac-dir", str(lpac_dir)])
        subprocess.run(cmd, cwd=ROOT, check=True)
        if lpac_mode != "dry-run":
            _summarize_soc_cache(soc_dir, home)
        return
    if mode == "inframe":
        subprocess.run([*py, "scripts.inframe_lab", "--cache"], cwd=ROOT, check=True)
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


def _build_gpu_load_cmd(prod_exe: Path, args, duration_s: float) -> list[str]:
    prod_secs = min(60, max(4, int(math.ceil(duration_s)) + 6))
    cmd = [
        str(prod_exe),
        "--mode",
        "dx12-gfx",
        "--depth",
        "2",
        "--chunks",
        str(args.gpu_load_chunks),
        "--seconds",
        str(prod_secs),
    ]
    if args.gpu_load_rate > 0 or args.gpu_load_window > 0:
        cmd.extend([
            "--cooperative",
            "--window",
            str(args.gpu_load_window),
            "--rate",
            str(args.gpu_load_rate),
        ])
    return cmd


@contextmanager
def _gpu_load_context(prod_exe: Path | None, args, duration_s: float):
    """Run offscreen DX12 contention across one replay measurement when --gpu-load is enabled."""
    if not getattr(args, "gpu_load", False) or prod_exe is None:
        yield None
        return
    cmd = _build_gpu_load_cmd(prod_exe, args, duration_s)
    info: dict[str, object] = {}
    with subprocess.Popen(
        cmd,
        cwd=ROOT,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0),
    ) as proc:
        ready_line = b""
        ready_timer = threading.Timer(20.0, proc.kill)
        ready_timer.daemon = True
        ready_timer.start()
        try:
            assert proc.stdout is not None
            ready_line = proc.stdout.readline()
        finally:
            ready_timer.cancel()
        parts = ready_line.split()
        if len(parts) != 4 or parts[0] != b"READY":
            rest = b""
            try:
                rest, _ = proc.communicate(timeout=3)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
            detail = (ready_line + rest).decode("utf-8", errors="replace").strip()
            raise RuntimeError(f"GPU contention producer failed before READY: {detail}")
        try:
            yield info
        except BaseException:
            if proc.poll() is None:
                proc.kill()
                proc.wait()
            raise
        raw_out, _ = proc.communicate(timeout=max(20, int(math.ceil(duration_s)) + 20))
        if proc.returncode:
            detail = raw_out.decode("utf-8", errors="replace").strip()
            raise RuntimeError(f"GPU contention producer exited {proc.returncode}: {detail}")
        payload = json.loads(raw_out)
        if int(payload.get("timeouts", 0)) != 0 or int(payload.get("batches", 0)) <= 0:
            raise RuntimeError(
                f"GPU contention producer invalid run: timeouts={payload.get('timeouts')} batches={payload.get('batches')}"
            )
        info.update({
            "mode": payload.get("mode"),
            "chunks": payload.get("chunks"),
            "rate": payload.get("rate", 0),
            "window": payload.get("window", 0),
            "cooperative": bool(payload.get("cooperative", False)),
            "batches": int(payload.get("batches", 0)),
            "batches_per_s": float(payload.get("batches_per_s", 0.0)),
            "achieved_duty_pct": float(payload.get("achieved_duty_pct", 0.0)),
            "timeouts": int(payload.get("timeouts", 0)),
            "checksum": payload.get("checksum"),
            "checksum_verified": bool(payload.get("checksum_verified", False)),
            "start_qpc": int(payload.get("start_qpc", 0)),
            "end_qpc": int(payload.get("end_qpc", 0)),
            "hz": int(payload.get("hz", 0)),
        })


def _attach_gpu_coverage(info: dict[str, object], qpc_window, qpc_frequency) -> None:
    if isinstance(qpc_window, (list, tuple)) and len(qpc_window) == 2 and qpc_frequency:
        lo, hi = int(qpc_window[0]), int(qpc_window[1])
        hz = int(qpc_frequency)
        info["covered_window"] = bool(
            hz == int(info.get("hz", 0))
            and int(info.get("start_qpc", 0)) <= lo + hz
            and int(info.get("end_qpc", 0)) >= hi - hz
        )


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
        run_gpu_sched_lab(args.gpu_sched_lab, graphics_home=args.graphics_home,
                          lpac_mode=args.lpac_mode, lpac_dir=args.lpac_dir)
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
    if args.rollback_profile:
        home = args.profile_home.resolve() if args.profile_home else HOME
        dest = rollback_profile(args.rollback_profile, home=home)
        print(f"Rolled back Auto profile {dest.name}.")
        return 0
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
        home = args.profile_home.resolve() if args.profile_home else HOME
        install(json.loads(args.install_report.read_bytes()), home=home)
        return
    if args.slack_eco != "off":
        if args.install:
            raise ValueError("Slack-eco calibration is a replay experiment and cannot be installed")
        if args.mode == "sync":
            raise ValueError("--slack-eco requires --mode async or --mode both")
    if args.gpu_load:
        if args.install:
            raise ValueError("GPU-contended calibration is a lab study and cannot be installed")
        if args.gpu_load_chunks not in (1, 2, 4, 8, 16, 32):
            raise ValueError("--gpu-load-chunks must divide 32 (1, 2, 4, 8, 16, 32)")
        if not 0 <= args.gpu_load_rate <= 240:
            raise ValueError("--gpu-load-rate must be in [0, 240]")
        if not 0 <= args.gpu_load_window <= 8:
            raise ValueError("--gpu-load-window must be in [0, 8]")
        if args.warmup + args.seconds > 54:
            raise ValueError("--gpu-load supports warmup + seconds <= 54")
    if args.max_qnn_ms is not None and (not 0 < args.max_qnn_ms <= 500 or args.compare_cadence or args.compare_pans):
        raise ValueError("Use a QNN budget in (0, 500] ms on a ranked calibration")
    if args.min_fps is None:
        args.min_fps=args.hz*.95
    if (not (0<args.max_age<=500 and 0<=args.max_reject<=1 and 0<args.min_fps<=args.hz
             and 0<args.min_fresh<=args.hz and 0<=args.tolerance<=255 and args.energy_noise_pct>=0)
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
    from scripts.benchmark_sustained_session import TelemetrySampler, incremental_soc_energy
    import hashlib
    exe=build_overlay()
    sdk,_=resolve_runtime_sdk()
    env=sdk_htp_environment(sdk) if sdk else None
    profile_home = args.profile_home.resolve() if args.profile_home else HOME
    profile_home.mkdir(exist_ok=True,parents=True)
    folder=Path(tempfile.mkdtemp(prefix="run-",dir=profile_home))
    modes = (history_modes(args) if args.compare_history else cadence_modes(args)
             if args.compare_cadence else PAN_MODES if args.compare_pans else (None,))
    per_round = len(arms)*len(modes)
    print(f"{folder.relative_to(ROOT) if folder.is_relative_to(ROOT) else folder}: {per_round} candidates x {args.rounds} rounds (objective={args.objective})",flush=True)
    def launch(cmd):
        with (folder/"last.log").open("w") as log:
            subprocess.run([exe,"--config",args.bundle,*cmd],cwd=ROOT,check=True,env=env,
                           timeout=max(180,args.warmup+args.seconds+45),stdout=log,stderr=subprocess.STDOUT)
    def measure_bypass(listing_path, preset_id, round_idx, snaps_fn):
        b_report = listing_path.parent / f"bypass_r{round_idx+1}.json"
        b_cmd = [
            "--bench-sustained-replay", listing_path,
            "--preset", preset_id,
            "--threads", str(args.threads[0]),
            "--async", "--start-off",
            "--native" if args.native else "--fast",
            "--boost", str(args.boost),
            "--session-log", b_report,
            "--session-seconds", str(args.seconds),
            "--warmup-seconds", str(args.warmup),
            "--replay-hz", str(args.hz),
            "--no-synth-pan",
        ]
        launch(b_cmd)
        b_data = json.loads(b_report.read_bytes())
        b_report.unlink()
        if (b_data.get("counters") or {}).get("npu_calls", 0) != 0:
            raise ValueError("Bypass baseline executed NPU calls")
        from scripts.benchmark_sustained_session import window_power
        b_data["correction_energy"] = {"window_power": window_power(snaps_fn(), b_data["wall_window_epoch_ms"])}
        return b_data

    prod_exe = None
    if args.gpu_load:
        from scripts.pace_dx11 import graphics_producer
        prod_exe = graphics_producer()
    sampler=TelemetrySampler(native_exe=exe)
    runs=[]
    bypass_runs=[]
    load_duration_s = float(args.warmup + args.seconds)
    with tempfile.TemporaryDirectory(dir=folder) as tmp:
        listing,ref=prepare(Path(tmp),args,launch)
        sampler.start()
        try:
            sampler.wait_for_first_sample()
            plan = list(itertools.product(arms, modes))
            for n in range(args.rounds):
                b_data = None
                if args.interleave_bypass and n % 2 == 0:
                    with _gpu_load_context(prod_exe, args, load_duration_s) as gpu_info:
                        b_data = measure_bypass(listing, arms[0].preset, n, sampler.snapshot_samples)
                    b_entry = dict(round=n+1, elapsed_s=b_data.get("elapsed_s"),
                                   window_power=b_data["correction_energy"]["window_power"],
                                   npu_calls=b_data["counters"]["npu_calls"])
                    if gpu_info is not None:
                        _attach_gpu_coverage(gpu_info, b_data.get("qpc_window"), b_data.get("qpc_frequency"))
                        b_entry["gpu_load"] = dict(gpu_info)
                    bypass_runs.append(b_entry)
                round_runs = []
                for arm,mode in (plan if n%2==0 else reversed(plan)):
                    with _gpu_load_context(prod_exe, args, load_duration_s) as gpu_info:
                        r=measure(arm,args,listing,ref,launch,sampler,mode)
                    if gpu_info is not None:
                        _attach_gpu_coverage(gpu_info, r.get("qpc_window"), r.get("qpc_frequency"))
                        r["gpu_load"] = dict(gpu_info)
                    r["round"]=n+1
                    round_runs.append(r)
                    runs.append(r)
                    (folder/"runs.json").write_text(json.dumps(runs,indent=2,allow_nan=False))
                    print(arm.label(),mode or r["pan_mode"],round(r["fresh"],2),round(r["age"],2),
                          f'{r["reject"]:.1%} suppressed',
                          {k:int(v["gross_mj_per_fresh"]) for k,v in r["rails"].items()},flush=True)
                if args.interleave_bypass and n % 2 == 1:
                    with _gpu_load_context(prod_exe, args, load_duration_s) as gpu_info:
                        b_data = measure_bypass(listing, arms[0].preset, n, sampler.snapshot_samples)
                    b_entry = dict(round=n+1, elapsed_s=b_data.get("elapsed_s"),
                                   window_power=b_data["correction_energy"]["window_power"],
                                   npu_calls=b_data["counters"]["npu_calls"])
                    if gpu_info is not None:
                        _attach_gpu_coverage(gpu_info, b_data.get("qpc_window"), b_data.get("qpc_frequency"))
                        b_entry["gpu_load"] = dict(gpu_info)
                    bypass_runs.append(b_entry)
                if b_data is not None:
                    rail_inc = "SOC" if args.rail in ("auto", "SOC") else args.rail
                    for rr in round_runs:
                        fake_active = {
                            "resolution": rr.get("resolution") or [2880, 1800],
                            "elapsed_s": args.seconds,
                            "wall_window_epoch_ms": [0, int(args.seconds * 1000)],
                            "overall": {"fresh_corrections": max(1.0, rr["fresh"] * args.seconds), "game_fps_avg": rr["fps"]},
                            "correction_energy": {"window_power": rr["rails"]},
                        }
                        if "SOC" not in rr["rails"] and args.rail == "auto" and "NPU" in rr["rails"]:
                            eff_r = "NPU"
                        else:
                            eff_r = rail_inc
                        rr["incremental"] = incremental_soc_energy(fake_active, None, b_data, None, rail=eff_r)
                    (folder/"runs.json").write_text(json.dumps(runs,indent=2,allow_nan=False))
        finally:
            sampler.stop()
    if args.compare_history or args.compare_pans or args.compare_cadence:
        report=dict(key=runs[0]["key"], ac=runs[0]["ac"], comparison=comparison_rows(runs,args),
                    settings={k:v for k,v in vars(args).items() if k not in ("bundle","frames_list","profile_home")})
        (folder/"comparison.json").write_text(json.dumps(report,indent=2,allow_nan=False))
        table=history_table if args.compare_history else cadence_table if args.compare_cadence else pan_table
        (folder/"comparison.md").write_text(table(report),encoding="utf8")
        print("Measurement only. See comparison.md for results.")
        return
    rows=tiered_rows(runs,args)
    ctx_bin = args.bundle/"context/context.bin"
    model_fp = hashlib.sha256(ctx_bin.read_bytes()).hexdigest()[:16] if ctx_bin.is_file() else None
    top_row = rows[0] if rows else {}
    report=dict(key=runs[0]["key"],ac=runs[0]["ac"],rows=rows,
                objective=args.objective,
                rail=top_row.get("rail"),
                tradeoff=top_row.get("tradeoff") or {},
                bypass_runs=bypass_runs,
                **({"installable": False} if (args.gpu_load or args.slack_eco != "off" or args.thermal_cadence != "off") else {}),
                **({"gpu_load_config": {"chunks": args.gpu_load_chunks, "rate": args.gpu_load_rate, "window": args.gpu_load_window}} if args.gpu_load else {}),
                **({"model_fingerprint": model_fp} if model_fp else {}),
                settings={k:v for k,v in vars(args).items() if k not in ("bundle","frames_list","profile_home")})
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
        pareto_tag = " [Pareto]" if row.get("pareto_optimal") else ""
        status = f"fallback {row['fallback_age']:g} ms" if "fallback_age" in row else (
            "pass" if row["eligible"] else "excluded")
        print(Arm(**row["arm"]).label(), status + pareto_tag,
              f"{row['fresh']:.2f} fresh/s, p95 {row['age']:.2f} ms, error {row['error']:.3f}, {energy}")
    print("Best measured configuration:",Arm(**rows[0]["arm"]).label(),f"objective={args.objective}",rows[0]["rail"] or "energy unavailable")
    if args.install:
        install(report, home=profile_home)


if __name__=="__main__":
    try:
        sys.exit(main())
    except (OSError, ValueError, subprocess.SubprocessError) as exc:
        sys.exit(f"Calibration failed. {exc}")
