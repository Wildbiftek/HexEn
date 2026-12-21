"""Non-identifying machine and runtime keys for local, opt-in scheduling trials."""
import ctypes as ct
import hashlib
import json
import sys
import math
from pathlib import Path
from statistics import median
import os


def platform_key():
    import winreg
    with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, r"HARDWARE\DESCRIPTION\System\CentralProcessor\0") as key:
        cpu=winreg.QueryValueEx(key,"ProcessorNameString")[0].strip()
    power=(ct.c_ubyte*12)()
    if not ct.windll.kernel32.GetSystemPowerStatus(power):
        raise OSError("Cannot determine power source")
    user=ct.WinDLL("user32")
    user.GetDC.restype=ct.c_void_p
    dc=ct.c_void_p(user.GetDC(None))
    try:
        hz=ct.windll.gdi32.GetDeviceCaps(dc,116)
    finally:
        user.ReleaseDC(None,dc)
    return dict(cpu=cpu,os_build=sys.getwindowsversion().build,
                ac=power[0],saver=power[3],primary_hz=hz)


def fingerprint(scope):
    return hashlib.sha256(json.dumps(scope,sort_keys=True,allow_nan=False,
                                    separators=(",",":")).encode()).hexdigest()


def rank(report, control):
    """Require the gain to survive order reversal and bound the other client's cost."""
    samples=report["samples"]
    if not report["common_mode"] or not report["summary"]:
        raise ValueError("No common displayed mode")
    groups={}
    for row in samples:
        rows=groups.setdefault(row["scene"],{})
        if row["trial"] in rows:
            raise ValueError("Duplicate measurement")
        rows[row["trial"]]=row
    base=groups[control]
    if len(base)<2 or len(base)%2 or set(base)!=set(range(len(base))):
        raise ValueError("Need mirrored controls")
    reasons={}
    scores=[]
    for name,rows in groups.items():
        if rows.keys()!=base.keys():
            raise ValueError("Unmatched candidate")
        losses=set()
        gains=[]
        for i,c in rows.items():
            b=base[i]
            keys=["ready_ms","target_fps","target_p99_ms","displayed_fps","gap_p99_ms",
                  "age_ms","fresh","soc_w"]
            if "dispatches_s" in b:
                keys.extend(("dispatches_s","pulse_fps"))
            if any(not isinstance(r.get(k),(int,float)) or not math.isfinite(r[k]) or r[k]<=0
                   for r in (b,c) for k in keys):
                losses.add("incomplete metrics")
                continue
            if c["timeouts"] or b["timeouts"]:
                losses.add("timeout")
            if c["target_fps"]<.97*b["target_fps"] or c["target_p99_ms"]>1.10*b["target_p99_ms"]+1:
                losses.add("source pacing")
            if "dispatches_s" in b and c["dispatches_s"]<.95*b["dispatches_s"]:
                losses.add("competing workload")
            if c["displayed_fps"]<.97*b["displayed_fps"] or c.get("pulse_fps",1)<.97*b.get("pulse_fps",1) or \
                    c["gap_p99_ms"]>1.10*b["gap_p99_ms"]+1 or c["dropped"]>b["dropped"]+2:
                losses.add("display cadence")
            if c["age_ms"]>1.1*b["age_ms"]+1 or c["fresh"]<.95*b["fresh"]:
                losses.add("freshness")
            if c["soc_w"]>1.08*b["soc_w"]:
                losses.add("power")
            gains.append(1-c["ready_ms"]/b["ready_ms"])
        if name!=control and gains and min(gains)<.05:
            losses.add("latency gain below 5% in at least one order")
        reasons[name]=sorted(losses)
        if not losses and name!=control:
            scores.append((min(gains),median(gains),name))
    return dict(winner=max(scores)[2] if scores else None,control=control,rejections=reasons)


def screen(folder):
    from scripts.renderer_report import producer_report,load
    study=load(folder/"producer.json")
    result=producer_report(folder)
    system=study.get("platform")
    if not system or system["ac"] not in (0,1) or system["primary_hz"]<=1:
        raise ValueError("Repeat study with the platform recorder enabled")
    first=study["samples"][0]
    control=first["scene"]
    info=load(folder/("0-"+control+".json"))
    scope=dict(schema=1,platform=system,hardware=info["hardware"],
               resolution=info["resolution"],capture=info["capture"]["actual"],
               config=info["config"],pipeline_key=info["pipeline_key"],
               candidates=sorted(result["summary"]),workload=control,vulkan=result["vulkan_key"],lane=study.get("vulkan"),
               player=study["player"],producer=study["fixture"],pulse=study.get("pulse_exe"),
               queue_trial=study.get("queue_trial"),seconds=study["seconds"],traced=study["traced"],modes=sorted(result["samples"][0]["modes"]))
    decision=rank(result,control)
    return dict(scope=scope,key=fingerprint(scope),**decision,metrics=result["summary"],
                installable=False,rounds=study["rounds"],seconds=study["seconds"])


def lane_report(folder):
    """Compare within a family and keep the outcome specific to this producer."""
    from scripts.vulkan_producer import GROUPS, SYNC_GROUPS, identity
    data=json.loads((folder/"comparison.json").read_text())
    platform=data["platform"]
    if platform["ac"] not in (0,1) or platform["primary_hz"]<=1:
        raise ValueError("Incomplete platform record")
    groups={"dx11":("shader","shader-pair","shader-one"),
            "main":GROUPS[:4],"async":GROUPS[4:]}
    if data.get("sync_study"):
        groups={"main":SYNC_GROUPS[:4],"async":SYNC_GROUPS[4:]}
    metrics={}
    winners={}
    rejections={}
    families={}
    order=[tag for names in groups.values() for tag in names]
    windows={}
    clock=None
    diagnostics={}
    for lane,names in groups.items():
        scores=[]
        for tag in names:
            runs=[]
            for i in range(2):
                row=json.loads((folder/f"{i}-{tag}.json").read_text())
                hz=row["hz"]
                elapsed=row["end"]-row["start"]
                if clock is None:
                    clock=hz
                if (not hz==clock or not (hz>0 and 5*hz<=elapsed<=6*hz)
                        or type(row["batches"]) is not int or row["batches"]<=0):
                    raise ValueError("Incomplete producer window")
                windows[i,tag]=(row["start"],row["end"])
                vk=row["vulkan"]
                if tag in GROUPS+SYNC_GROUPS:
                    record=identity(tag,[vk[k] for k in ("device","driver","family","flags","checksum")])
                    key=[record[k] for k in ("device","driver","checksum")]
                    queue=[record["family"],record["flags"]]
                    if key!=data["vulkan_key"] or queue!=families.setdefault(lane,queue):
                        raise ValueError("Mismatched Vulkan evidence")
                elif vk is not None:
                    raise ValueError("Unexpected Vulkan pressure")
                values={}
                for name in ("direct","compute","copy"):
                    dist=row["busy"][name]
                    if (dist["n"]!=row["busy"]["direct"]["n"] or dist["n"]<20
                            or not 0<dist["p95"]<=dist["p99"]<math.inf):
                        raise ValueError("Incomplete lane measurement")
                    values[name]=dist["p95"]
                values["direct_p99"]=row["busy"]["direct"]["p99"]
                values["dispatches_s"]=4*row["batches"]*hz/elapsed
                runs.append(values)
            diagnostics[tag]=runs
            metrics[tag]={k:median(s[k] for s in runs) for k in runs[0]}
            if tag==names[0]:
                baseline=runs
                continue
            reasons=set()
            gains=[]
            for base,trial in zip(baseline,runs):
                gains.append(1-trial["direct"]/base["direct"])
                if trial["dispatches_s"]<.95*base["dispatches_s"]:
                    reasons.add("producer throughput")
                if any(trial[k]>1.10*base[k]+1 for k in ("compute","copy")):
                    reasons.add("other lanes")
            if min(gains)<.05:
                reasons.add("direct gain below 5% in at least one order")
            rejections[tag]=sorted(reasons)
            if not reasons:
                scores.append((min(gains),median(gains),tag))
        winners[lane]=max(scores)[2] if scores else None
    sequence=[windows[i,k] for i,seq in enumerate((order,order[::-1])) for k in seq]
    if any(a[1]>=b[0] for a,b in zip(sequence,sequence[1:])):
        raise ValueError("Expected consecutive mirrored windows")
    scope=dict(schema=1,platform=platform,vulkan=data["vulkan_key"],families=families,
               workload="offscreen-dx12-64k",binaries=data.get("binaries"),candidates=sorted(metrics))
    return dict(scope=scope,key=fingerprint(scope),winner=winners,metrics=metrics,
                trials=diagnostics,rejections=rejections,installable=False,rounds=2)


def confirmation(report, lane, platform, producer_digest):
    """Pick an eligible challenger for a display duel. The live trial must qualify on its own."""
    scope=report["scope"]
    binary="dx11" if lane=="dx11" else "vk"
    if (platform!=scope["platform"] or not scope.get("binaries")
            or scope["binaries"].get(binary)!=producer_digest):
        raise ValueError("Repeat the queue comparison on this platform and producer build")
    choice=report["winner"].get(lane)
    if not choice or (lane!="dx11" and "vk-"+lane+"-fence" not in scope["candidates"]):
        raise ValueError("No eligible queue challenger for this family")
    return choice


def hybrid_report(folder):
    """Compare Adreno hybrid GPU shader/UMA candidates across mirrored rounds."""
    data=json.loads((folder/"hybrid_study.json").read_text())
    platform=data["platform"]
    if platform["ac"] not in (0,1) or platform["primary_hz"]<=1:
        raise ValueError("Incomplete platform record")
    order=list(data["order"])
    families=data["families"]
    exact_arms=set(data.get("exact_arms",()))
    rounds=int(data["rounds"])
    if rounds<2 or rounds%2:
        raise ValueError("Need even mirrored rounds")
    windows=[]
    clock=None
    trials={}
    metrics={}
    caps=None
    for i in range(rounds):
        seq=order[::-1] if i%2 else order
        for arm in seq:
            row=json.loads((folder/f"{i}-{arm}.json").read_text())
            hz=row["hz"]
            if clock is None:
                clock=hz
            if hz!=clock or hz<=0 or row["end"]<=row["start"]:
                raise ValueError("Incomplete hybrid measurement window")
            windows.append((row["start"],row["end"]))
            caps=caps or row["caps"]
            p=row["parity"]
            m=row["metrics"]
            entry=dict(
                reconstruct_p50=m["reconstruct_ms"]["p50"],
                reconstruct_p95=m["reconstruct_ms"]["p95"],
                refine_p50=m["refine_motion_ms"]["p50"],
                refine_p95=m["refine_motion_ms"]["p95"],
                upload_mean=m["upload_ms"]["mean"],
                upload_p50=m["upload_ms"]["p50"],
                total_gpu_p50=m["total_gpu_ms"]["p50"],
                poll_unpack_p50=m["poll_unpack_us"]["p50"],
                pack_upload_mean=m["pack_upload_us"]["mean"],
                pack_upload_p50=m["pack_upload_us"]["p50"],
                host_xfer_p50=m["poll_unpack_us"]["p50"]+m["pack_upload_us"]["p50"],
                identity_diffs=p["zero_edit_identity_diffs"],
                nonfinite=p["nonfinite_count"],
                max_abs_err=p["reconstruct_max_abs_err"],
                mean_abs_err=p["reconstruct_mean_abs_err"],
                flow_exact_pct=p["flow_exact_match_pct"],
                flow_max_err=p["flow_max_abs_err"],
                readback_diffs=p["readback_diff_bytes"],
                dispatches_s=row.get("pulse_dispatches_s"),
            )
            trials.setdefault(arm,[]).append(entry)
    if any(a[1]>=b[0] for a,b in zip(windows,windows[1:])):
        raise ValueError("Expected consecutive mirrored windows")
    for arm,runs in trials.items():
        metrics[arm]={k:(median(s[k] for s in runs if s[k] is not None)
                         if any(s[k] is not None for s in runs) else None)
                      for k in runs[0]}
    winners={}
    rejections={}
    spec=dict(
        reconstruct=("reconstruct_p50",lambda b,t:t["reconstruct_p95"]>1.10*b["reconstruct_p95"]+0.05),
        refine=("refine_p50",lambda b,t:t["refine_p95"]>1.10*b["refine_p95"]+0.05),
        dx12_upload=("upload_mean",lambda b,t:t["pack_upload_mean"]>1.10*b["pack_upload_mean"]+15.0
                     or t["reconstruct_p50"]>1.10*b["reconstruct_p50"]+0.05),
        dx12_uma=("host_xfer_p50",lambda b,t:t["upload_p50"]>1.10*b["upload_p50"]+0.05
                  or t["reconstruct_p50"]>1.10*b["reconstruct_p50"]+0.05),
        dx11_upload=("upload_p50",lambda b,t:t["total_gpu_p50"]>1.10*b["total_gpu_p50"]+0.05
                     or t["pack_upload_p50"]>1.10*b["pack_upload_p50"]+25.0),
    )
    for fam,pair in families.items():
        ctrl=pair["control"]
        target_key,regressed=spec[fam]
        scores=[]
        base_runs=trials[ctrl]
        for cand in pair["candidates"]:
            cand_runs=trials[cand]
            reasons=set()
            gains=[]
            for b,t in zip(base_runs,cand_runs):
                if t["identity_diffs"] or t["nonfinite"] or t["readback_diffs"]:
                    reasons.add("pixel or readback integrity")
                if cand in exact_arms and (t["max_abs_err"]>0 or t["flow_max_err"]>0):
                    reasons.add("exact equivalence violated")
                elif cand in ("min16float","fp32_relaxed") and t["max_abs_err"]>0.004:
                    reasons.add("precision delta above 0.004")
                elif cand=="refine_coarse_fine" and t["flow_exact_pct"]<90.0:
                    reasons.add("flow exact match below 90%")
                if b["dispatches_s"] and t["dispatches_s"] and t["dispatches_s"]<.90*b["dispatches_s"]:
                    reasons.add("contention throughput")
                if regressed(b,t):
                    reasons.add("other stage regression")
                bv,tv=b[target_key],t[target_key]
                gains.append((1.0-tv/bv) if bv>0 else 0.0)
            if min(gains)<.05:
                reasons.add(f"{target_key} gain below 5% in at least one order")
            rejections[f"{fam}:{cand}"]=sorted(reasons)
            if not reasons:
                scores.append((min(gains),median(gains),cand))
        winners[fam]=max(scores)[2] if scores else None
    scope=dict(schema=1,platform=platform,caps=caps,contention=bool(data.get("contention")),
               workload="offscreen-hybrid-2880x1800",binaries=data.get("binaries"),
               candidates=sorted(metrics))
    return dict(scope=scope,key=fingerprint(scope),winner=winners,metrics=metrics,
                trials=trials,rejections=rejections,installable=False,rounds=rounds)


def cache(folder):
    """Keep lab choices separate from the player's live calibration."""
    if (folder/"hybrid_study.json").exists():
        result=hybrid_report(folder)
    elif (folder/"comparison.json").exists():
        result=lane_report(folder)
    else:
        result=screen(folder)
    home=Path(__file__).resolve().parents[1]/"results"/"soc"
    home.mkdir(exist_ok=True,parents=True)
    target=home/(result["key"]+".json")
    temp=target.with_suffix(f".{os.getpid()}.tmp")
    temp.write_text(json.dumps(result,indent=2,allow_nan=False)+"\n",encoding="utf8")
    os.replace(temp,target)
    return result
