"""Shared, developer-only experiment records for the strip and GGUF tuners."""
from __future__ import annotations
import hashlib
import json
from pathlib import Path
from datetime import datetime, timezone
import platform
import shutil
import subprocess

ROOT = Path(__file__).resolve().parents[1]


def identity(value):
    return hashlib.sha256(json.dumps(value, sort_keys=True, separators=(",", ":"),
                                     allow_nan=False).encode()).hexdigest()


def hashes(paths):
    result = {}
    for p in paths:
        with p.open("rb") as f:
            result[p.name] = hashlib.file_digest(f, "sha256").hexdigest()
    return result


def device():
    import winreg
    with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, r"HARDWARE\DESCRIPTION\System\CentralProcessor\0") as key:
        cpu = winreg.QueryValueEx(key, "ProcessorNameString")[0].strip()
    from nrprobe.dependency_check import _driver_store_root, _scan_registry_driver_class, GUID_COMPUTE_ACCEL_CLASS
    root = _driver_store_root()
    drivers = sorted([*root.glob("qcnspmcdm*/HTP/QnnHtpV81StubDrv.dll"),
                      *root.glob("qcnspmcdm*/libcdsprpc.dll")])
    versions = _scan_registry_driver_class(GUID_COMPUTE_ACCEL_CLASS, ("hexagon", "qualcomm"))
    return dict(cpu=cpu, os=platform.version(), drivers=[hashes([p]) for p in drivers],
                npu=sorted(d["version"] for d in versions))


class Store:
    """Atomic per-candidate checkpoints. Include fixtures and run settings in the key."""
    def __init__(self, root, common):
        self.root = Path(root)
        self.common = common

    def record(self, variant):
        spec = dict(self.common, variant=variant)
        key = identity(spec)
        path = self.root/key/"record.json"
        if path.exists():
            data = json.loads(path.read_bytes())
            if identity(data["spec"]) != key:
                raise ValueError("Cache identity mismatch")
            return data
        return dict(spec=spec, key=key, status="pending", rounds=[])

    def save(self, row):
        if identity(row["spec"]) != row["key"]:
            raise ValueError("Changed candidate identity")
        folder = self.root/row["key"]
        folder.mkdir(parents=True, exist_ok=True)
        row["updated"] = datetime.now(timezone.utc).isoformat()
        tmp = folder/"record.tmp"
        tmp.write_text(json.dumps(row, indent=2, allow_nan=False)+"\n", encoding="utf8")
        tmp.replace(folder/"record.json")

    def fail(self, row, exc):
        row.update(status="failed", reason=f"{type(exc).__name__}: {exc}")
        self.save(row)


class HostPeak:
    """Sample process peak working set. No dependency on psutil for ordinary users."""
    def __enter__(self):
        self.peak = None
        self.worker = None
        try:
            import psutil
        except ImportError:
            return self
        import threading
        self.stop = threading.Event()
        def sample():
            parent = psutil.Process()
            while not self.stop.wait(.25):
                try:
                    for child in parent.children():
                        if child.name().lower() in ("teacher_v35_unified_bench.exe","geniex_ggml_probe.exe"):
                            info = child.memory_info()
                            self.peak = max(self.peak or 0,getattr(info,"peak_wset",info.rss))
                except (OSError,psutil.Error):
                    continue
        self.worker = threading.Thread(target=sample,daemon=True)
        self.worker.start()
        return self

    def __exit__(self,*exc):
        if self.worker:
            self.stop.set()
            self.worker.join()


def compiler_key(source, exe):
    files = ("npu_windows.py", "npu_ffn.py", "tune_npu_strips.py",
             "distill_pgo.py", "distilled_transforms.py", "dragonfly_study.py", "dragonfly_v81.py")
    return identity([source, hashes([exe] + [ROOT / "scripts" / name for name in files])])


AUTO_ENERGY_RUNS = {
    "b384": 1400, "b448": 1050, "b512": 850, "b640": 550,
    "a384": 400, "a448": 320, "a512": 240, "a640": 100,
}


def detect_device_arch(dev_info=None):
    info = dev_info if dev_info is not None else device()
    drivers = info.get("drivers") or []
    if any("QnnHtpV81StubDrv.dll" in entry for entry in drivers if isinstance(entry, dict)):
        return "v81"
    return "v73"


def resolve_target_arch(requested="auto", dev_info=None, *, allow_mismatch=False):
    from scripts import dragonfly_v81 as df
    detected = detect_device_arch(dev_info)
    arch = detected if requested == "auto" else str(requested)
    if requested != "auto" and arch != detected and not allow_mismatch:
        raise ValueError(f"Requested --arch {arch} does not match detected hardware {detected}")
    return arch, (df.V81_TARGET if arch == "v81" else df.V73_TARGET)


def open_native_sampler(wait_s=5.0, prime_s=2.5):
    import time
    from scripts.benchmark_sustained_session import TelemetrySampler
    from scripts.run_universal_overlay import build_overlay
    try:
        overlay_exe = build_overlay()
    except Exception as exc:
        return None, f"overlay_build_failed: {exc}"
    sampler = TelemetrySampler(native_exe=overlay_exe)
    sampler.start()
    if not sampler.wait_for_first_sample(timeout_s=wait_s):
        sampler.stop()
        return None, "PDH power stream produced no samples"
    deadline = time.monotonic() + prime_s
    while time.monotonic() < deadline:
        snaps = sampler.snapshot_samples()
        if any(k in (s.get("power_mw") or {}) for s in snaps for k in ("SOC", "NPU")):
            return sampler, None
        time.sleep(0.15)
    sampler.stop()
    return None, "PDH power rails (SOC/NPU) unavailable"


def _dir_bytes(path: Path) -> int:
    if not path.exists():
        return 0
    return sum(p.stat().st_size for p in path.rglob("*") if p.is_file())


def build_trial(root, target, bundle, key, plan, exe, env, *, retry_failed=False, cache_name="build", cache_extra=None):
    from scripts import tune_npu_strips as q
    cache = Store(root/target/cache_name, dict(backend="qnn", source=key, target=target, **(cache_extra or {})))
    row = cache.record(plan)
    home = cache.root/row["key"]
    if row["status"] == "failed":
        if not retry_failed:
            raise RuntimeError(row["reason"])
        shutil.rmtree(home/"ctx", ignore_errors=True)
        row = dict(spec=row["spec"], key=row["key"], status="pending", rounds=[])
        cache.save(row)
    try:
        if row["status"]=="compiled":
            info = q.compile_trial(bundle,target,home/"ctx",key,plan,exe,env)
            info["compile_peak_bytes"] = row["info"].get("compile_peak_bytes")
        else:
            with HostPeak() as peak:
                info = q.compile_trial(bundle,target,home/"ctx",key,plan,exe,env)
            # With --jobs > 1 this includes the largest concurrent child.
            info["compile_peak_bytes"] = peak.peak
        row.update(status="compiled", info=info)
        cache.save(row)
        return home/"ctx",info
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as exc:
        cache.fail(row,exc)
        raise

# Unknown quantities stay unknown. Supply measured rates in operations/s or bytes/s.
PROFILES = {v: dict(arch=v, vtcm=None, alignment=None, reserve=None, rates={})
            for v in ("v73","v75","v79","v81","v85")}
PROFILES["v81"].update(vtcm=8<<20, alignment=128, reserve=2<<20, hvx_threads=8,
                       hmx_tile=32, qnn=("W4A16","W8A8","W8A16"),
                       ggml=("F16","F32","Q8_0"), operators="check each node on device")


def estimate(nodes, tensors, profile, *, detail=False):
    """Logical export-order intervals and aligned storage, not observed DMA or fusion."""
    from math import prod
    from collections import Counter, defaultdict
    if not profile.get("alignment"):
        raise ValueError("Supply a device alignment before estimating storage")
    align = profile["alignment"]
    dims = [tuple(map(int,t[7:-1])) for t in tensors]
    size = [((prod(d)*int(t[2])+7)//8+align-1)//align*align for d,t in zip(dims,tensors)]
    consumers = defaultdict(list)
    for j,n in enumerate(nodes):
        for i in n["inputs"]:
            consumers[i].append(j)
    live = {i:-1 for i,t in enumerate(tensors) if t[1]=="1"}
    regions = defaultdict(Counter)
    peak, allocated, pool = sum(size[i] for i in live),0,Counter()
    intervals = []
    limit = None if profile["vtcm"] is None else profile["vtcm"]-profile["reserve"]
    for j,n in enumerate(nodes):
        inputs, outputs, kind = n["inputs"],n["outputs"],n["type"]
        if any(i not in live and tensors[i][1]!="3" for i in inputs):
            raise ValueError("Unbound input in "+n["name"])
        region = regions[n["name"].split("_")[0]]
        read = sum(size[i] for i in inputs)
        write = sum(size[i] for i in outputs)
        weights = sum(size[i] for i in inputs if tensors[i][1]=="3")
        if kind == "StridedSlice":
            read = write
        gather = kind in ("Transpose","StridedSlice","Concat","Pad","Gather","Convert")
        view = kind == "Reshape"
        hmx = kind in ("Conv2d","MatMul")
        k = dims[inputs[0]][-1]
        work = sum(prod(dims[i]) for i in outputs)
        # Softmax and normalization costs are operation proxies only.
        ops = work*(2*k if hmx else {"Softmax":5,"L2Norm":4,"Sigmoid":4,"Gelu":6}.get(kind,1))
        scratch = profile.get("scratch",0)
        working = 2*(read+write-weights)+weights+scratch
        region.update(dispatches=1, read=0 if view else read, write=0 if view else write,
                      layout=read+write if gather else 0, aliasable=write if view else 0,
                      materialized=0 if view else write, static_read=weights,
                      halo=max(0,write-read) if kind=="Pad" else 0,
                      hmx=ops if hmx else 0, hvx=0 if hmx or view or gather else ops,
                      aligned_hmx=ops if hmx and k%profile.get("hmx_tile",32)==0 else 0,
                      risk_ops=int(limit is not None and working>limit))
        region["double_buffer_peak"] = max(region["double_buffer_peak"],working)
        for i in outputs:
            if i in live:
                raise ValueError("Duplicate producer")
            live[i] = j
            if pool[size[i]]:
                pool[size[i]] -= 1
            else:
                allocated += size[i]
        current = sum(size[i] for i in live)
        peak = max(peak,current)
        region["live_peak"] = max(region["live_peak"],current)
        for i in set(inputs):
            if i in live and consumers[i][-1]==j:
                begin = live.pop(i)
                if begin>=0:
                    pool[size[i]] += 1
                if detail:
                    intervals.append(dict(name=tensors[i][0],shape=dims[i],bytes=size[i],
                                          producer=begin,consumers=consumers[i],last=j))
    if any(tensors[i][1]!="2" for i in live):
        raise ValueError("Unexpected live intermediate")
    if detail:
        intervals.extend(dict(name=tensors[i][0],shape=dims[i],bytes=size[i],producer=start,
                              consumers=[],last=len(nodes)) for i,start in live.items())
    total = sum(regions.values(),Counter())
    traffic = total["read"]+total["write"]
    unique = sum(size[i] for i in consumers if tensors[i][1]=="3")
    rates = profile.get("rates",{})
    bound = None
    if all(rates.get(k,0)>0 for k in ("hmx","hvx","ddr")):
        bound = 1000*max(total["hmx"]/rates["hmx"],total["hvx"]/rates["hvx"],traffic/rates["ddr"])
    return dict(peak=peak, pool_bytes=allocated, static_bytes=unique,
                weight_reuse=total["static_read"]/max(1,unique),traffic=traffic,
                layout=total["layout"], risk_ops=total["risk_ops"],dispatches=len(nodes),
                intensity=(total["hmx"]+total["hvx"])/max(1,traffic), bound_ms=bound,
                regions=regions,intervals=intervals)

def beam(records, width):
    """Prefer measured latency while retaining distinct layouts, even missed gates."""
    ranked = sorted((r for r in records if r.get("median_ms") and r.get("exact")),
                    key=lambda r:r["median_ms"])
    selected, seen = [], set()
    for r in ranked:
        layout = identity(r["spec"]["variant"].get("windows",{}))
        if layout not in seen:
            selected.append(r)
            seen.add(layout)
    return (selected+[r for r in ranked if r not in selected])[:width]


def qnn_seeds(decoder):
    return [{"windows":{"b00":mode,decoder:mode}} for mode in ("field","strip")]


def neighbors(seed, decoder, heights, width):
    """Coordinates and pair interactions around a measured point."""
    for block in ("b00",decoder):
        if block in seed.get("windows",{}):
            yield dict(seed,windows={block:seed["windows"][block]})
        if not seed:
            continue  # already covered in the original strip-only sweep
        for step in (heights[block]-1, heights[block]+1, 384//(width//8+(block!="b00"))):
            if step>0 and step != heights[block] and step*(width//8+(block!="b00"))<=384:
                yield dict(seed,**{block:step})
    if decoder=="b30":
        for rows in (16,24,32):
            yield dict(seed,ffn=dict(tiles={decoder:rows},merge=True))
        yield dict(seed,ffn=dict(early_skip=True))
    else:
        yield dict(seed,ffn=dict(tiles={"b00":16}))


def shortlist(plans, seen, src, profile, count):
    from scripts import tune_npu_strips as q
    from copy import deepcopy
    nodes,tensors = q.load_graph(src)
    checked = set(seen)
    scores = []
    for plan in plans:
        key = identity(plan)
        if key in checked:
            continue
        checked.add(key)
        n,t = deepcopy(nodes), deepcopy(tensors)
        q.apply_plan(n,t,plan,src)
        stats = estimate(n,t,profile)
        cost = stats["traffic"]+stats["risk_ops"]*profile["alignment"]*4096+len(n)*16384
        scores.append((cost,key,plan))
    return [item[2] for item in sorted(scores)[:count]]


def evidence(base, row):
    """Summarize paired latency changes independently of the existing gates."""
    from statistics import median
    from math import comb
    def latency(r):
        return r["median_ms"] if "median_ms" in r else r["timing"]["median"]
    diffs = [100*(1-latency(b)/latency(a)) for a,b in zip(base,row,strict=True)]
    center = median(diffs)
    wins = sum(x>0 for x in diffs)
    n = len(diffs)
    return dict(pairs=n,wins=wins,median_pct=center,min_pct=min(diffs),
                mad_pct=median(abs(x-center) for x in diffs),
                sign_tail=sum(comb(n,i) for i in range(wins,n+1))/2**n)


def paired(store, rows, count, run, rank):
    """One checkpoint per arm. Restore a partial reversed round without redoing work."""
    from scripts.tune_npu_strips import order
    for i in range(count):
        for name in order(list(rows),i):
            row = rows[name]
            if len(row["rounds"]) > i or row["status"]=="failed":
                continue
            try:
                row["rounds"].append(run(name,i))
            except (RuntimeError, OSError, subprocess.SubprocessError, ValueError) as exc:
                if name=="stock" or isinstance(exc,PermissionError):
                    raise
                store.fail(row,exc)
                continue
            store.save(row)
    valid = {k:r for k,r in rows.items() if r["status"]!="failed"}
    pick = rank(valid)
    for name,row in valid.items():
        if name!="stock" and row.get("median_ms") is not None:
            row["paired"] = evidence(valid["stock"]["rounds"],row["rounds"])
        row["status"] = "control" if name=="stock" else "rejected" if row.get("rejected") else "screened"
        store.save(row)
    return pick


def qnn_round(args,target,bundle,info,key,plans,exe,env,common,*,sampler=None,obs_store=None,profile_evidence=None,proposal_meta=None,target_spec=None):
    from scripts import distill_pgo as pgo, dragonfly_v81 as df, tune_npu_strips as q
    import tempfile
    from concurrent.futures import ThreadPoolExecutor
    retry_failed = bool(getattr(args, "retry_failed", False))
    aa_enabled = bool(getattr(args, "aa_control", False))
    t_spec = target_spec or df.V81_TARGET
    opt = q.opt_level(target)
    arm_specs = {
        "stock": dict(run_variant={}, compile_plan={}, cache_name="build", cache_extra=None, is_aa=False),
    }
    if aa_enabled:
        arm_specs["aa_control"] = dict(
            run_variant={"aa_control": True}, compile_plan={}, cache_name="aa_build",
            cache_extra={"aa_control": True}, is_aa=True,
        )
    for p in plans:
        arm_specs[identity(p)[:12]] = dict(run_variant=p, compile_plan=p, cache_name="build", cache_extra=None, is_aa=False)
    group = dict(common, cohort=plans, aa_control=aa_enabled)
    cohort_id = identity(group)
    store = Store(args.output/target/"runs", group)
    rows = {lbl: store.record(spec["run_variant"]) for lbl, spec in arm_specs.items()}
    if retry_failed:
        for lbl, row in list(rows.items()):
            if row["status"] == "failed":
                rows[lbl] = dict(spec=row["spec"], key=row["key"], status="pending", rounds=[])
                store.save(rows[lbl])
    if all(r["status"]!="pending" for r in rows.values()):
        for label,row in rows.items():
            if row["status"]=="failed":
                continue
            spec = arm_specs[label]
            c_plan = spec["compile_plan"]
            c_extra = spec["cache_extra"] or {}
            cache = Store(args.output/target/spec["cache_name"], dict(backend="qnn", source=key, target=target, **c_extra))
            home = cache.root/cache.record(c_plan)["key"]/"ctx"
            q.require(q.read(home/"receipt.json")==q.receipt(home,key,c_plan),
                      "Changed compilation, refusing to reuse timings")
        return rows
    paths = {}
    max_disk_gb = getattr(args, "max_disk_gb", None)
    def compile_one(label):
        row = rows[label]
        if row["status"]=="failed":
            return
        spec = arm_specs[label]
        c_plan = spec["compile_plan"]
        c_extra = spec["cache_extra"] or {}
        cache = Store(args.output/target/spec["cache_name"], dict(backend="qnn", source=key, target=target, **c_extra))
        cached_row = cache.record(c_plan)
        if max_disk_gb is not None and cached_row["status"] != "compiled":
            if _dir_bytes(args.output) >= max_disk_gb * (1024 ** 3):
                raise RuntimeError(f"Exceeded --max-disk-gb={max_disk_gb:g} before compiling {label}")
        try:
            path,stats = build_trial(
                args.output, target, bundle, key, c_plan, exe, env,
                retry_failed=retry_failed, cache_name=spec["cache_name"], cache_extra=spec["cache_extra"],
            )
            src = path/"graph" if c_plan else bundle/"graphs"/info["name"]
            nodes_g, tensors_g = q.load_graph(src)
            stats["cost"] = estimate(nodes_g, tensors_g, common["profile"])
            stats["precompile"] = pgo.extract_precompile_features(nodes_g, tensors_g, target_spec=t_spec, opt_level=opt)
            stats["compile_plan"] = c_plan
            stats["plan_id"] = identity({"target": target, "plan": c_plan})
            stats["artifact_id"] = identity({"target": target, "source": key, "plan": c_plan, "arm": label})
            paths[label] = path
            row.update(stats)
            store.save(row)
        except (RuntimeError, ValueError, OSError, subprocess.SubprocessError) as exc:
            if label in ("stock", "aa_control"):
                raise
            store.fail(row,exc)
    with ThreadPoolExecutor(args.jobs) as pool:
        list(pool.map(compile_one,rows))
    with tempfile.TemporaryDirectory(dir=store.root) as tmp:
        folder = Path(tmp)
        inputs = []
        for j,b in enumerate(q.features(bundle,info,args.frames_list)):
            path = folder/f"{j}.in"
            path.write_bytes(b)
            inputs.append(path)
        expected = q.infer(exe,env,bundle,info,inputs,folder/"installed")
        for name,row in rows.items():
            if name not in paths:
                continue
            try:
                actual = q.infer(exe,env,paths[name],info,inputs,folder/name)
                row.update(exact=actual==expected, installed=expected, output=actual)
                if not row["exact"]:
                    row.update(status="pending" if args.time_rejected else "rejected",
                               rejected=["raw output mismatch"],track="approximate")
                    from scripts.distill_quality import raw_errors
                    row["error"] = raw_errors(folder/"installed",folder/name,len(inputs),info)
                    if name in ("stock", "aa_control"):
                        raise RuntimeError(f"Control arm {name} differs from installed output")
                store.save(row)
            except (RuntimeError,ValueError,OSError,subprocess.SubprocessError) as exc:
                if name in ("stock", "aa_control"):
                    raise
                store.fail(row,exc)
    active = {k:r for k,r in rows.items() if "exact" in r and (r["exact"] or args.time_rejected) and r["status"]!="failed"}
    own_sampler = False
    eff_sampler = sampler
    energy_reason = getattr(args, "_energy_unavailable_reason", None)
    if eff_sampler is None and active:
        eff_sampler, energy_reason = open_native_sampler()
        own_sampler = eff_sampler is not None
    def timed(label,i):
        with HostPeak() as peak:
            sample = q.measure(exe,env,paths[label],info["name"],common["runs"],i,eff_sampler)
        sample["host_peak_bytes"] = peak.peak
        return sample
    try:
        paired(store,active,args.rounds,timed,q.rank)
    finally:
        if own_sampler and eff_sampler is not None:
            eff_sampler.stop()

    if "aa_control" in rows and "stock" in rows and rows["stock"].get("rounds") and rows["aa_control"].get("rounds"):
        aa_row, st_row = rows["aa_control"], rows["stock"]
        if len(aa_row["rounds"]) == len(st_row["rounds"]):
            aa_ev = evidence(st_row["rounds"], aa_row["rounds"])
            if st_row.get("p95_ms") and aa_row.get("p95_ms"):
                aa_ev["p95_pct"] = 100.0 * (aa_row["p95_ms"] - st_row["p95_ms"]) / st_row["p95_ms"]
            if st_row.get("soc_mj") and aa_row.get("soc_mj"):
                aa_ev["soc_mj_pct"] = 100.0 * (aa_row["soc_mj"] - st_row["soc_mj"]) / st_row["soc_mj"]
            if st_row.get("npu_mj") and aa_row.get("npu_mj"):
                aa_ev["npu_mj_pct"] = 100.0 * (aa_row["npu_mj"] - st_row["npu_mj"]) / st_row["npu_mj"]
            aa_row["aa_delta"] = aa_ev
            store.save(aa_row)

    manifest_dir = args.output/target/"manifests"
    manifest_dir.mkdir(parents=True, exist_ok=True)
    obs_target = obs_store or pgo.ObservationStore(args.output)
    arch_tag = common.get("target_arch", f"v{t_spec.arch}")
    prof_id = (profile_evidence or {}).get("profile_id")
    for label, row in rows.items():
        if row["status"] == "pending":
            continue
        meta_arm = arm_specs[label]
        c_plan = meta_arm["compile_plan"]
        pmeta = (proposal_meta or {}).get(label) or {}
        if c_plan:
            m_obj = pgo.plan_to_manifest(
                c_plan, target,
                reason=pmeta.get("reason", "qnn_search candidate"),
                bottleneck=pmeta.get("bottleneck", ""),
                source_sha256=key,
                changed_premise=getattr(args, "changed_premise", "") or "",
                target_arch=arch_tag,
            )
            q.save(manifest_dir/f"{label}.json", m_obj)
        if row.get("soc_mj") is None and energy_reason:
            row["energy_unavailable_reason"] = energy_reason
            store.save(row)
        missing = []
        if row.get("soc_mj") is None:
            missing.append("soc_mj")
        if row.get("npu_mj") is None:
            missing.append("npu_mj")
        if not row.get("precompile"):
            missing.append("precompile_features")
        joined = pgo.join_profile_evidence(
            {"spill_bytes": row.get("spill_bytes"), "binary_bytes": row.get("binary_bytes"), "compile_s": row.get("compile_s")},
            bench_rounds=row.get("rounds"),
        )
        obs_target.append({
            "observation_id": identity({"pgo_run": row["key"], "target": target, "arm": label}),
            "provenance": "pgo_run",
            "target": target,
            "target_arch": arch_tag,
            "bundle_id": key,
            "cohort_id": cohort_id,
            "plan_id": row.get("plan_id") or identity({"target": target, "plan": c_plan}),
            "artifact_id": row.get("artifact_id") or identity({"target": target, "source": key, "plan": c_plan, "arm": label}),
            "profile_id": prof_id,
            "plan": pgo.canonical_plan(c_plan, info),
            "is_aa_control": meta_arm["is_aa"],
            "status": row.get("status"),
            "exact": row.get("exact"),
            "median_ms": row.get("median_ms"),
            "p95_ms": row.get("p95_ms"),
            "spill_bytes": row.get("spill_bytes"),
            "binary_bytes": row.get("binary_bytes"),
            "compile_s": row.get("compile_s"),
            "soc_mj": row.get("soc_mj"),
            "npu_mj": row.get("npu_mj"),
            "speedup_pct": row.get("speedup_pct"),
            "paired": row.get("paired"),
            "aa_delta": row.get("aa_delta"),
            "rejected": row.get("rejected") or [],
            "track": row.get("track"),
            "precompile": row.get("precompile") or row.get("cost") or {},
            "profile": profile_evidence if prof_id else joined,
            "incomplete_fields": missing,
            "reason": row.get("reason") or pmeta.get("reason"),
            "energy_unavailable_reason": row.get("energy_unavailable_reason"),
        })
    return rows


def _write_qnn_pgo_summary(out_dir: Path, target: str, history_rows: list[dict], profile_evidence, a640_audit=None) -> None:
    from scripts import tune_npu_strips as q
    dedup = {}
    for row in history_rows:
        dedup[row["key"]] = row
    all_rows = list(dedup.values())
    payload = {
        "target": target,
        "profile_id": (profile_evidence or {}).get("profile_id"),
        "a640_audit": a640_audit,
        "records": [
            {
                "key": r.get("key"),
                "plan": r.get("compile_plan", r.get("spec", {}).get("variant")),
                "status": r.get("status"),
                "exact": r.get("exact"),
                "median_ms": r.get("median_ms"),
                "p95_ms": r.get("p95_ms"),
                "spill_bytes": r.get("spill_bytes"),
                "binary_bytes": r.get("binary_bytes"),
                "compile_s": r.get("compile_s"),
                "soc_mj": r.get("soc_mj"),
                "npu_mj": r.get("npu_mj"),
                "speedup_pct": r.get("speedup_pct"),
                "paired": r.get("paired"),
                "aa_delta": r.get("aa_delta"),
                "rejected": r.get("rejected"),
                "reason": r.get("reason"),
                "energy_unavailable_reason": r.get("energy_unavailable_reason"),
            }
            for r in all_rows
        ],
    }
    q.save(out_dir/"pgo_summary.json", payload)
    lines = [f"# PGO QNN Search Summary · {target}", ""]
    if profile_evidence and profile_evidence.get("profile_id"):
        lines.append(f"- Optrace profile: `{profile_evidence['profile_id']}` (confidence={profile_evidence.get('confidence')})")
    if a640_audit:
        lines.append(f"- A640 Partition Audit: {a640_audit['stage_count']} stages, monolith O=3 forbidden, DAG predicted={a640_audit['dag_cost']['predicted_ms']:.3f} ms")
    lines.extend(["", "| Key | Plan | Status | Median ms | p95 ms | Spill MiB | SoC mJ | NPU mJ | Decision / Rejects |", "|---|---|---|---:|---:|---:|---:|---:|---|"])
    def fmt(v, d=3):
        return f"{v:.{d}f}" if isinstance(v, (int, float)) else "-"
    for r in payload["records"]:
        spill = f"{r['spill_bytes']/2**20:.3f}" if isinstance(r.get("spill_bytes"), (int, float)) else "-"
        note = ", ".join(r["rejected"]) if r.get("rejected") else (r.get("reason") or ("aa_control" if r["plan"] == {"aa_control": True} else r["status"]))
        if r.get("aa_delta"):
            note += f" (AA med={r['aa_delta'].get('median_pct', 0):+.2f}%)"
        lines.append(f"| `{str(r['key'])[:10]}` | `{r['plan']}` | {r['status']} | {fmt(r.get('median_ms'))} | {fmt(r.get('p95_ms'))} | {spill} | {fmt(r.get('soc_mj'))} | {fmt(r.get('npu_mj'))} | {note} |")
    (out_dir/"pgo_summary.md").write_text("\n".join(lines)+"\n", encoding="utf-8")


def qnn_search(args,target):
    import time
    from scripts import distill_pgo as pgo, tune_npu_strips as q
    from scripts.convert_dlss5_weights import ensure_unified_compiler
    from nrprobe.dependency_check import resolve_runtime_sdk,sdk_htp_environment
    _,width,decoder = q.TARGETS[target]
    bundle = ROOT/f"models/dlss5_preset{target[0]}_unified"
    info = q.graph_info(bundle,target)
    src_graph = bundle/"graphs"/info["name"]
    opt = q.opt_level(target)
    premise = str(getattr(args, "changed_premise", "") or "")
    dry_run = bool(getattr(args, "dry_run", False))
    explain = bool(getattr(args, "explain", False))
    dev_info = device()
    arch, target_spec = resolve_target_arch(getattr(args, "arch", "auto"), dev_info, allow_mismatch=dry_run)

    obs_store = pgo.ObservationStore(args.output)
    if getattr(args, "import_history", False) and not getattr(args, "_history_imported", False):
        imp = obs_store.import_legacy(distill_root=ROOT/"results/distill", profile_root=getattr(args, "profile_dir", None))
        args._history_imported = True
        print(f"[pgo] Imported legacy history: {imp}", flush=True)

    trace_dir = pgo._match_optrace_dir(getattr(args, "profile_dir", None), target)
    profile_evidence = pgo.join_profile_evidence(trace_folder=trace_dir) if trace_dir else None

    a640_audit = None
    if target == "a640":
        a640_audit = pgo.audit_a640_partitioned(bundle, target_spec=target_spec)
        (args.output/target).mkdir(parents=True, exist_ok=True)
        q.save(args.output/target/"a640_partition_audit.json", a640_audit)
        obs_store.append({
            "observation_id": identity({"a640_audit": a640_audit["partition_graphs"], "bundle": a640_audit["bundle"]}),
            "provenance": "partition_audit",
            "target": "a640",
            "target_arch": arch,
            "bundle_id": bundle.name,
            "cohort_id": None,
            "plan_id": None,
            "artifact_id": None,
            "profile_id": (profile_evidence or {}).get("profile_id"),
            "plan": {"partition": a640_audit["schedule"]},
            "status": "audited",
            "exact": True,
            "incomplete_fields": ["median_ms", "soc_mj", "npu_mj"],
            "a640_audit": a640_audit,
        })
        print(
            f"[pgo] a640 partitioned audit: {a640_audit['stage_count']} stages, "
            f"ION={a640_audit['ion_audit']['allocated_ion_bytes']/2**20:.2f} MiB, "
            f"DAG={a640_audit['dag_cost']['predicted_ms']:.2f} ms (monolith O=3 forbidden)",
            flush=True,
        )

    plan_manifest = getattr(args, "plan_manifest", None)
    use_ranker = bool(getattr(args, "use_ranker", False))
    explore_frac = float(getattr(args, "explore_frac", 0.25))
    rng_seed = int(getattr(args, "rng_seed", 3108))
    retry_failed = bool(getattr(args, "retry_failed", False))

    if plan_manifest:
        m_obj = q.read(plan_manifest)
        unpacked_plan, m_meta = pgo.manifest_to_plan(m_obj, target=target, opt_level=opt)
        if premise and not unpacked_plan.get("changed_premise"):
            unpacked_plan = pgo.canonical_plan({**unpacked_plan, "changed_premise": premise}, info)
        pgo.validate_plan_preconditions(unpacked_plan, target=target, opt_level=opt, changed_premise=premise)
        proposal_pack = {
            "target": target,
            "target_arch": arch,
            "profile_id": (profile_evidence or {}).get("profile_id"),
            "profile_confidence": (profile_evidence or {}).get("confidence", "unknown"),
            "ranker": {"active": False, "fallback_reason": "plan_manifest_override"},
            "candidates": [{
                "plan": unpacked_plan,
                "plan_id": identity({"target": target, "plan": unpacked_plan}),
                "kind": "manifest",
                "bottleneck": m_meta.get("bottleneck", "manifest"),
                "reason": m_meta.get("reason", "Loaded from replayable manifest"),
                "features": pgo.extract_precompile_features(*q.load_graph(src_graph), target_spec=target_spec, opt_level=opt),
            }],
        }
    elif args.seed:
        raw_seeds = [pgo.canonical_plan({**p, **({"changed_premise": premise} if premise else {})}, info) for p in q.read(args.seed)]
        valid_seeds = []
        for sp in list({identity(p): p for p in raw_seeds if p}.values()):
            pgo.validate_plan_preconditions(sp, target=target, opt_level=opt, changed_premise=premise)
            valid_seeds.append({
                "plan": sp,
                "plan_id": identity({"target": target, "plan": sp}),
                "kind": "seed",
                "bottleneck": "user_seed",
                "reason": "Explicit user seed",
                "features": pgo.extract_precompile_features(*q.load_graph(src_graph), target_spec=target_spec, opt_level=opt),
            })
        proposal_pack = {
            "target": target,
            "target_arch": arch,
            "profile_id": (profile_evidence or {}).get("profile_id"),
            "profile_confidence": (profile_evidence or {}).get("confidence", "unknown"),
            "ranker": {"active": False, "fallback_reason": "seed_override"},
            "candidates": valid_seeds[:args.budget],
        }
    else:
        proposal_pack = pgo.propose_candidates(
            target, src_graph, info,
            profile_evidence=profile_evidence,
            store=obs_store,
            budget=args.budget,
            beam_width=args.beam,
            explore_frac=explore_frac,
            rng_seed=rng_seed,
            use_ranker=use_ranker,
            retry_failed=retry_failed,
            changed_premise=premise,
            target_spec=target_spec,
        )

    if explain or dry_run:
        pm = (profile_evidence or {}).get("metrics") or {}
        rk = proposal_pack.get("ranker") or {}
        print(
            f"[pgo] target={target} arch={arch} O={opt} profile={proposal_pack.get('profile_id') or 'none'} "
            f"conf={proposal_pack.get('profile_confidence')} qk_tax={pm.get('profile_qk_layout_tax_pct')} "
            f"hvx_only={pm.get('profile_hvx_only_pct')} l2_workers={pm.get('profile_l2norm_mean_workers')}",
            flush=True,
        )
        print(f"[pgo] ranker={rk}", flush=True)
        for deferred in proposal_pack.get("deferred", []):
            print(f"[pgo] deferred {deferred['plan']} ({deferred['reason']})", flush=True)
        for idx_c, cand in enumerate(proposal_pack["candidates"], 1):
            sc = cand["features"]["scalars"]
            extra = f" ranker={cand['ranker_pred']}" if "ranker_pred" in cand else ""
            print(
                f"  [{idx_c}] ({cand['kind']}) bottleneck={cand['bottleneck']} plan={cand['plan']} "
                f"pred={sc['predicted_ms']:.2f}ms score={sc['dragonfly_composite_score']:.2f} "
                f"over_vtcm={sc['ir_over_vtcm_mib']:.2f}MiB{extra}\n"
                f"      reason: {cand['reason']}",
                flush=True,
            )
    if dry_run:
        (args.output/target).mkdir(parents=True, exist_ok=True)
        q.save(args.output/target/"pgo_dry_run.json", proposal_pack)
        return []

    lib = resolve_runtime_sdk(bundle_dir=bundle)[0]
    exe = ensure_unified_compiler(lib)
    env = sdk_htp_environment(lib)
    key = compiler_key(q.source_key(bundle,info,lib),exe)
    fixtures = []
    if args.frames_list:
        fixtures = [q.digest(args.frames_list.parent/line.strip()) for line in
                    args.frames_list.read_text(encoding="utf-8-sig").splitlines() if line.strip()]
    base_prof = dict(PROFILES.get(arch, PROFILES["v81"]))
    if not base_prof.get("alignment"):
        base_prof.update(vtcm=target_spec.vtcm_bytes, reserve=target_spec.vtcm_reserve_bytes,
                         alignment=128, hvx_threads=target_spec.hvx_workers)

    sampler, energy_err = open_native_sampler()
    args._energy_unavailable_reason = energy_err
    if energy_err:
        print(f"[pgo] Energy note: {energy_err} (continuing with timing-only / soc_mj=None)", flush=True)
    cohorts_file = args.output/target/"pgo_cohorts.json"
    saved_cohorts = None
    if getattr(args, "resume", False) and cohorts_file.is_file():
        try:
            cand_c = q.read(cohorts_file)
            if (cand_c.get("source") == key and cand_c.get("target_arch") == arch and
                    cand_c.get("aa_control") == bool(getattr(args, "aa_control", False)) and
                    cand_c.get("changed_premise", "") == premise and
                    (args.runs is None or cand_c.get("runs") == args.runs)):
                saved_cohorts = cand_c
        except (OSError, ValueError):
            saved_cohorts = None

    eff_runs = args.runs or (saved_cohorts["runs"] if saved_cohorts else (AUTO_ENERGY_RUNS[target] if sampler else 48))
    common = dict(backend="qnn", target=target, target_arch=arch, passes=1, source=key, device=dev_info,
                  profile=base_prof, runtime=lib.parents[1].name, fixtures=fixtures,
                  evaluator=hashes([Path(__file__), Path(__file__).with_name("distill_quality.py"), Path(__file__).with_name("distill_pgo.py")]),
                  runs=eff_runs, rounds=args.rounds, time_rejected=args.time_rejected,
                  schedule=info.get("schedule"), precision="installed", track="exact", changed_premise=premise)

    proposal_meta = {identity(c["plan"])[:12]: c for c in proposal_pack["candidates"]}
    if saved_cohorts and saved_cohorts.get("cohorts"):
        plans = saved_cohorts["cohorts"][0]
        cohort_idx = 1
    else:
        plans = [c["plan"] for c in proposal_pack["candidates"]][:min(args.budget, args.batch)]
        cohort_idx = 0
    seen = {identity({})}
    history = []
    executed_cohorts = []
    t_budget_start = getattr(args, "_search_t0", time.monotonic())
    max_minutes = getattr(args, "max_minutes", None)

    try:
        while plans:
            if max_minutes is not None and (time.monotonic() - t_budget_start) / 60.0 >= max_minutes:
                print(f"[pgo] Reached --max-minutes={max_minutes:g}; stopping before next cohort.", flush=True)
                break
            executed_cohorts.append(plans)
            if not saved_cohorts:
                cohorts_file.parent.mkdir(parents=True, exist_ok=True)
                q.save(cohorts_file, {
                    "source": key, "target": target, "target_arch": arch, "runs": eff_runs,
                    "aa_control": bool(getattr(args, "aa_control", False)),
                    "changed_premise": premise, "cohorts": executed_cohorts,
                })
            rows = qnn_round(
                args, target, bundle, info, key, plans, exe, env, common,
                sampler=sampler, obs_store=obs_store, profile_evidence=profile_evidence,
                proposal_meta=proposal_meta, target_spec=target_spec,
            )
            for label,row in rows.items():
                print(target,row["spec"]["variant"],row["status"],row.get("median_ms"),
                      row.get("p95_ms"),row.get("spill_bytes"),
                      f"soc={row.get('soc_mj')}",row.get("rejected",row.get("reason")),flush=True)
                if args.verify_render and row["status"]=="screened" and label not in ("stock", "aa_control"):
                    verify_screened(args,bundle,info,key,env,target,label,row,rows,common,plans)
                history.append(row)
            seen.update(map(identity,plans))
            left = args.budget-len(seen)+1
            if left<=0:
                break
            if saved_cohorts and cohort_idx < len(saved_cohorts.get("cohorts", [])):
                plans = [p for p in saved_cohorts["cohorts"][cohort_idx] if identity(p) not in seen][:left]
                cohort_idx += 1
                continue
            saved_cohorts = None
            if plan_manifest or args.seed:
                rem = [c["plan"] for c in proposal_pack["candidates"] if identity(c["plan"]) not in seen]
                plans = rem[:min(left, args.batch)]
                continue
            seen_ids = set(seen)
            nxt = pgo.propose_candidates(
                target, src_graph, info,
                profile_evidence=profile_evidence,
                store=obs_store,
                budget=min(left, args.batch),
                history=history,
                beam_width=args.beam,
                explore_frac=explore_frac,
                rng_seed=rng_seed + len(executed_cohorts),
                use_ranker=use_ranker,
                retry_failed=retry_failed,
                changed_premise=premise,
                target_spec=target_spec,
                seen_ids=seen_ids,
            )
            proposal_meta.update({identity(c["plan"])[:12]: c for c in nxt["candidates"]})
            plans = [c["plan"] for c in nxt["candidates"]][:min(left, args.batch)]
        _write_qnn_pgo_summary(args.output/target, target, history, profile_evidence, a640_audit=a640_audit)
    finally:
        if sampler is not None:
            sampler.stop()
    return history

def verify_screened(args,bundle,info,key,env,target,label,row,rows,common,plans):
    """Use the existing single-graph gate. Keep unverified manifests out of the cache."""
    from scripts import tune_npu_strips as q
    build = Store(args.output/target/"build",dict(backend="qnn",source=key,target=target))
    home = build.root/build.record(row["spec"]["variant"])["key"]/"ctx"
    store = Store(args.output/target/"runs",dict(common,cohort=plans,aa_control=bool(getattr(args,"aa_control",False))))
    if row.get("render",{}).get("exact"):
        return
    manifest = home/"unified_manifest.json"
    existed = manifest.exists()
    report = dict(timing_pick=label,complete=True,trials=rows,graph=info["name"])
    q.stage_winner(bundle,home,report)
    digest = q.digest(manifest)
    try:
        result = q.verify_rendered_winner(bundle,home,args.frames_list,env)
        row["render"] = result
        if not result["exact"]:
            row["status"] = "rejected"
            row["rejected"].append("render mismatch")
        else:
            print("Isolated trial passed rendering",home,flush=True)
        store.save(row)
    finally:
        if not existed and not row.get("render",{}).get("exact") and q.digest(manifest)==digest:
            manifest.unlink()


def ggml_plans():
    from scripts.gguf_autotune import CANDIDATES
    for label in ("HMX heads","Bias + softmax"):
        mode,fa = CANDIDATES[label]
        yield dict(attention=mode,fa=fa)
    for mode in ("direct","group","scale","strided","pack","half"):
        yield dict(attention=mode,fa=2)
    yield dict(attention="direct",fa=3)
    for mode in ("combined","selective"):
        yield dict(attention=mode,fa=2)


def ggml_search(args,target):
    from scripts import gguf_autotune as gg
    import numpy as np
    gx = gg.gx
    p,w = target[0],int(target[1:])
    name = f"full-{p}-{w}"
    gx.check_runtime(gx.RUNTIME,htp_only=True)
    files = [gx.OUT/(name+s) for s in (".gguf",".json","-input.f32","-qnn.f32")]
    files += [gx.build(),Path(__file__),Path(gg.full.__file__),Path(gg.__file__),Path(gx.__file__)]
    plans = list(ggml_plans())
    if args.seed:
        plans = json.loads(args.seed.read_bytes())
    plans = list({identity(v):v for v in plans if v!={"attention":"batch","fa":2}}.values())[:args.budget]
    if any(set(v)!={"attention","fa"} for v in plans):
        raise ValueError("GGML seeds require attention and fa only")
    store = Store(args.output/target/"ggml",dict(backend="hexagon",target=target,
                  profile=PROFILES["v81"],device=device(),passes=1,version=gx.VERSION,revision=gx.REV,
                  binaries=gx.FILES,files=hashes(files),runs=args.runs,rounds=args.rounds,
                  cohort=plans,lower=0,track="experimental"))
    rows = {"stock":store.record(dict(attention="batch",fa=2))}
    rows.update({plan["attention"]+str(plan["fa"]):store.record(plan) for plan in plans})
    if all(row["status"]!="pending" for row in rows.values()):
        return rows
    reference = store.root/rows["stock"]["key"]/"control.f32"
    def run(label,index):
        variant = rows[label]["spec"]["variant"]
        outputs = {}
        with HostPeak() as peak:
            report = gg.full.benchmark(p,w,"hexagon",args.runs,outputs=outputs,**variant)
        y = outputs[0]
        arm = report["trials"][0]
        if label=="stock" and index==0:
            reference.parent.mkdir(exist_ok=True,parents=True)
            y.tofile(reference)
            rows[label]["sha256"] = gx.sha(reference)
        if gx.sha(reference)!=rows["stock"]["sha256"]:
            raise ValueError("Changed reference output")
        ref = np.fromfile(reference,"<f4").reshape(-1,4)
        err = gg.full.compare(y,ref)
        err["p99_abs"] = np.percentile(np.abs(y-ref),99,axis=0).tolist()
        err["bit_exact"] = y.tobytes()==ref.tobytes()
        rows[label]["geometry"] = arm["geometry"]
        print(target,label,index,arm["resident_ms"],err["max_abs"],flush=True)
        return dict(timing=arm["resident_ms"],host_peak_bytes=peak.peak,error=err,qnn=report["vs_qnn"],
                    **{k:arm[k] for k in ("input_ms","output_ms","setup_ms","nodes","intermediate_bytes","persistent_bytes")})

    def rank(active):
        from statistics import median
        control = active["stock"]["rounds"]
        for label,row in active.items():
            samples = row["rounds"]
            row["median_ms"] = median(r["timing"]["median"] for r in samples)
            row["p95_ms"] = median(r["timing"]["p95"] for r in samples)
            row["exact"] = all(r["error"]["bit_exact"] for r in samples)
            row["rejected"] = reasons = []
            if max(r["error"]["max_abs"] for r in samples)>=gg.PEAK_LIMIT:
                reasons.append("peak error")
            if label=="stock":
                continue
            wins = sum(a["timing"]["median"]<b["timing"]["median"] for a,b in zip(samples,control))
            if wins*4<len(samples)*3 or row["median_ms"]>0.99*active["stock"]["median_ms"]:
                reasons.append("no consistent 1% gain")
            if row["p95_ms"]>active["stock"]["p95_ms"]:
                reasons.append("higher p95")
    paired(store,rows,args.rounds,run,rank)
    for label,row in rows.items():
        print(target,label,row["status"],row.get("median_ms"),row.get("rejected",row.get("reason")),flush=True)
    return rows


def main(argv=None):
    import argparse
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("backend",choices=("qnn","ggml"))
    ap.add_argument("--target",nargs="+",default=["b512","b640","a512"])
    ap.add_argument("--budget",type=int,default=3,help="Challengers per target")
    ap.add_argument("--batch",type=int,default=2,help="QNN candidates per alternating group")
    ap.add_argument("--jobs",type=int,default=1)
    ap.add_argument("--beam",type=int,default=2)
    ap.add_argument("--rounds",type=int,default=4)
    ap.add_argument("--runs",type=int)
    ap.add_argument("--seed",type=Path,help="JSON list of backend plans, without measurements")
    ap.add_argument("--frames-list",type=Path)
    ap.add_argument("--verify-render",action="store_true",help="Render exact QNN timing picks in isolation")
    ap.add_argument("--time-rejected",action="store_true",help="Also time approximate QNN results, always reject")
    ap.add_argument("--output",type=Path,default=ROOT/"results/distill")
    ap.add_argument("--profile-dir",type=Path,default=ROOT/"results/fidelity_v1/compiler-profile/runs")
    ap.add_argument("--import-history",action="store_true",help="Import compatible legacy distill and Optrace records")
    ap.add_argument("--dry-run",action="store_true",help="Generate and explain proposals without compiling or benchmarking")
    ap.add_argument("--explain",action="store_true",help="Print bottleneck reasons and ranker CV status")
    ap.add_argument("--resume",action="store_true",help="Resume completed cohorts without recompiling or re-timing")
    ap.add_argument("--retry-failed",action="store_true",help="Explicitly clear cached failures and retry")
    ap.add_argument("--aa-control",action="store_true",help="Include a second fresh equivalent stock arm for A/A noise")
    ap.add_argument("--use-ranker",action="store_true",help="Enable optional CV-gated Stage-1 Ridge ranker")
    ap.add_argument("--explore-frac",type=float,default=0.25)
    ap.add_argument("--rng-seed",type=int,default=3108)
    ap.add_argument("--max-minutes",type=float,help="Time budget for QNN search cohorts")
    ap.add_argument("--max-disk-gb",type=float,help="Disk budget under --output before starting new compiles")
    ap.add_argument("--arch",choices=("auto","v81","v73"),default="auto")
    ap.add_argument("--plan-manifest",type=Path,help="Replayable hexen.qnn_plan_manifest.v1 JSON override")
    ap.add_argument("--changed-premise",default="",help="Non-empty rationale required to retry historically rejected transforms")
    args = ap.parse_args(argv)
    import time
    args._search_t0 = time.monotonic()
    if args.backend == "ggml" and args.runs is None:
        args.runs = 6
    if min(args.batch,args.budget,args.jobs,args.beam)<1 or (args.runs is not None and args.runs<1) or args.rounds<2 or args.rounds%2:
        ap.error("Use positive budgets and an even number of alternating rounds")
    if args.explore_frac < 0 or args.explore_frac > 1:
        ap.error("--explore-frac must stay in [0, 1]")
    if args.max_minutes is not None and args.max_minutes <= 0:
        ap.error("--max-minutes must be positive")
    if args.max_disk_gb is not None and args.max_disk_gb <= 0:
        ap.error("--max-disk-gb must be positive")
    if args.verify_render and (args.backend!="qnn" or not args.frames_list):
        ap.error("--verify-render requires QNN and --frames-list")
    args.output = args.output.resolve()
    if args.output.is_relative_to(ROOT/"models"):
        ap.error("Keep experiments outside installed models")
    from scripts.gguf_autotune import lock_run
    args.output.mkdir(parents=True,exist_ok=True)
    with lock_run(args.output) as locked:
        if not locked:
            ap.error("Another search is already using this output")
        dispatch(args,ap)


def dispatch(args,ap):
    for target in dict.fromkeys(args.target):
        if args.backend=="qnn":
            if target not in ("b512","b640","a512","b384","b448","a640"):
                ap.error("Unsupported QNN target")
            qnn_search(args,target)
        else:
            if target not in {p+str(w) for p in "ab" for w in (320,384,448,512,640)}:
                ap.error("Unsupported GGUF grid")
            ggml_search(args,target)


if __name__=="__main__":
    main()
