"""Non-identifying machine and runtime keys for local, opt-in scheduling trials."""
import ctypes as ct
import hashlib
import json
import math
import os
from pathlib import Path
import re
from statistics import median
import sys
import tempfile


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
            rate="draws_s" if "draws_s" in b else "dispatches_s"
            if rate in b:
                keys.extend((rate,"pulse_fps"))
            if any(not isinstance(r.get(k),(int,float)) or not math.isfinite(r[k]) or r[k]<=0
                   for r in (b,c) for k in keys):
                losses.add("incomplete metrics")
                continue
            if b["timeouts"]:
                losses.add("control timeout")
            if name != control and c["timeouts"]:
                losses.add("candidate timeout")
            if c["target_fps"]<.97*b["target_fps"] or c["target_p99_ms"]>1.10*b["target_p99_ms"]+1:
                losses.add("source pacing")
            if rate in b and c[rate]<.95*b[rate]:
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
    if study.get("cooperative_lists"):
        scope["cooperative_lists"]=True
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
            if cand in {"dxc16", "dxc32", "dxc-final"}:
                reasons.add("retired DXC comparison only")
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


def _check_platform(platform):
    if not isinstance(platform, dict) or platform.get("ac") not in (0, 1) or platform.get("primary_hz", 0) <= 1:
        raise ValueError("Incomplete platform record")


def _is_native_qualcomm_vk(dev):
    if not isinstance(dev, dict):
        return False
    drv_name = (dev.get("driver_properties") or {}).get("driver_name", "")
    if dev.get("icd_kind") == "translation_layer" or "Dozen" in drv_name or "Microsoft" in dev.get("name", ""):
        return False
    return dev.get("icd_kind") == "native_qualcomm" or dev.get("vendor") == 0x5143


def capability_report(folder):
    """Parse installed-driver DXGI/D3D12/Vulkan capabilities without conflating translation layers."""
    folder = Path(folder)
    cap = json.loads((folder / "capability_report.json").read_text(encoding="utf-8"))
    platform = cap.get("platform")
    _check_platform(platform)
    dxgi = cap.get("dxgi_d3d12")
    vk_all = cap.get("vulkan") or []
    if isinstance(vk_all, dict):
        vk_all = [vk_all]
    native_vk = [d for d in vk_all if _is_native_qualcomm_vk(d)]
    trans_vk = [d for d in vk_all if not _is_native_qualcomm_vk(d)]
    native = native_vk[0] if native_vk else None

    dxgi_preempt = (dxgi or {}).get("dxgi_preemption") or {}
    d3d12 = (dxgi or {}).get("d3d12") or {}
    adapter = (dxgi or {}).get("adapter") or {}

    vk_ext = (native or {}).get("advertised") or {}
    qcom_tile = (native or {}).get("qcom_tile_memory_heap") or {}
    qcom_ip = (native or {}).get("qcom_image_processing") or {}
    gprio = (native or {}).get("global_priority") or {}

    capabilities = {
        "adapter_name": adapter.get("name"),
        "luid": adapter.get("luid"),
        "dxgi_graphics_preemption": dxgi_preempt.get("graphics_name"),
        "dxgi_compute_preemption": dxgi_preempt.get("compute_name"),
        "d3d12_queues": d3d12.get("queues", []),
        "d3d12_dynamic_global_priority": d3d12.get("dynamic_global_priority"),
        "vulkan_native_present": native is not None,
        "vulkan_native": {
            "name": (native or {}).get("name"),
            "api_decoded": (native or {}).get("api_decoded"),
            "driver_version": (native or {}).get("driver"),
            "driver_properties": (native or {}).get("driver_properties"),
            "luid": (native or {}).get("luid"),
            "global_priority": gprio,
            "external_memory_host": (native or {}).get("external_memory_host"),
            "calibrated_timestamps": (native or {}).get("calibrated_timestamps"),
            "qcom_image_processing": qcom_ip,
            "qcom_tile_memory_heap": qcom_tile,
            "present_wait": bool(vk_ext.get("VK_KHR_present_wait")),
            "optical_flow": bool(vk_ext.get("VK_NV_optical_flow")),
        } if native else None,
        "vulkan_translation_layers": [
            {
                "name": d.get("name"),
                "luid": d.get("luid"),
                "driver_name": (d.get("driver_properties") or {}).get("driver_name"),
                "api_decoded": d.get("api_decoded"),
            }
            for d in trans_vk
        ],
        "optical_flow": cap.get("optical_flow"),
    }
    scope = {
        "schema": 1,
        "kind": "capability_report",
        "platform": platform,
        "luid": adapter.get("luid"),
        "dxgi_preemption": [dxgi_preempt.get("graphics_name"), dxgi_preempt.get("compute_name")],
        "native_vk_driver": (native or {}).get("driver"),
        "native_vk_api": (native or {}).get("api_decoded"),
        "translation_layer_count": len(trans_vk),
    }
    return {
        "schema": 1,
        "kind": "capability_report",
        "scope": scope,
        "key": fingerprint(scope),
        "capabilities": capabilities,
        "status": cap.get("status", {}),
        "installable": False,
        "live_qualified": False,
        "synthetic_only": True,
    }


def _pct_reduction(base_val, cand_val):
    if not isinstance(base_val, (int, float)) or not isinstance(cand_val, (int, float)) or base_val <= 0:
        return None
    return round((1.0 - cand_val / base_val) * 100.0, 2)


def preempt_report(folder):
    """Analyze two-process preemption, priority scope, and headroom sweep trials (never installable)."""
    folder = Path(folder)
    study = json.loads((folder / "preempt_study.json").read_text(encoding="utf-8"))
    platform = study.get("platform")
    _check_platform(platform)
    rounds = int(study.get("rounds", 0))
    if rounds < 2 or rounds % 2:
        raise ValueError("Need even mirrored rounds >= 2")
    if not study.get("binaries") or not study.get("summary"):
        raise ValueError("Incomplete preempt study")

    summary = study["summary"]
    gran = summary.get("granularity", {})
    prio = summary.get("priority", {})
    head = summary.get("headroom", {})

    gran_cmp = {}
    for base_k, cand_k in (
        ("xproc_gfx_c1_d2", "xproc_gfx_c4_d2"),
        ("xproc_gfx_c1_d2", "xproc_gfx_c16_d2"),
        ("xproc_gfx_c4_d1", "xproc_gfx_c4_d2"),
        ("xproc_gfx_c4_d4", "xproc_gfx_c4_d2"),
        ("inproc_gfx_c4", "xproc_gfx_c4_d2"),
        ("xproc_cs_c1_d2", "xproc_cs_c4_d2"),
        ("xproc_cs_c1_d2", "xproc_cs_c16_d2"),
        ("xproc_copy_c1_d2", "xproc_copy_c16_d2"),
        ("xproc_vkgfx_c1_d2", "xproc_vkgfx_c4_d2"),
    ):
        if base_k in gran and cand_k in gran:
            b, c = gran[base_k], gran[cand_k]
            gran_cmp[f"{cand_k}_vs_{base_k}"] = {
                "base_p95_ms": b.get("service_delay_p95_ms"),
                "cand_p95_ms": c.get("service_delay_p95_ms"),
                "p95_reduction_pct": _pct_reduction(b.get("service_delay_p95_ms"), c.get("service_delay_p95_ms")),
                "base_p99_ms": b.get("service_delay_p99_ms"),
                "cand_p99_ms": c.get("service_delay_p99_ms"),
                "miss_120hz_1x_delta_pct": round(
                    (c.get("miss_120hz_1x_pct") or 0.0) - (b.get("miss_120hz_1x_pct") or 0.0), 2
                ),
            }

    prio_cmp = {}
    for pair_name, base_k, cand_k in (
        ("dx12_direct_high_marker", "gfx_load_dx12_direct_normal_marker", "gfx_load_dx12_direct_high_marker"),
        ("dx12_compute_high_marker", "gfx_load_dx12_compute_normal_marker", "gfx_load_dx12_compute_high_marker"),
        ("dx12_direct_high_hybrid", "gfx_load_dx12_direct_normal_hybrid", "gfx_load_dx12_direct_high_hybrid"),
        ("vk_gfx_global_high_dx12_load", "gfx_load_vk_gfx_medium_marker", "gfx_load_vk_gfx_high_marker"),
        ("vk_async_global_high_dx12_load", "gfx_load_vk_async_medium_marker", "gfx_load_vk_async_high_marker"),
        ("vk_gfx_global_high_vk_load", "vk_load_vk_gfx_medium_marker", "vk_load_vk_gfx_high_marker"),
    ):
        if base_k in prio and cand_k in prio:
            b, c = prio[base_k], prio[cand_k]
            reasons = []
            if c.get("priority_denied"):
                reasons.append("priority_denied")
            if c.get("priority_silent_ignore"):
                reasons.append("priority_silent_ignore")
            if c.get("timeouts", 0) or b.get("timeouts", 0):
                reasons.append("timeout")
            bbps, cbps = b.get("producer_batches_s"), c.get("producer_batches_s")
            if bbps and cbps and cbps < 0.95 * bbps:
                reasons.append("producer_starvation")
            prio_cmp[pair_name] = {
                "base_p95_ms": b.get("service_delay_p95_ms"),
                "cand_p95_ms": c.get("service_delay_p95_ms"),
                "p95_reduction_pct": _pct_reduction(b.get("service_delay_p95_ms"), c.get("service_delay_p95_ms")),
                "base_p99_ms": b.get("service_delay_p99_ms"),
                "cand_p99_ms": c.get("service_delay_p99_ms"),
                "producer_throughput_ratio": round(cbps / bbps, 4) if (bbps and cbps) else None,
                "rejections": reasons,
                "qualified_elevated_lab_win": (not reasons) and (
                    (_pct_reduction(b.get("service_delay_p95_ms"), c.get("service_delay_p95_ms")) or 0.0) >= 5.0
                ),
            }

    head_cmp = {}
    for fam, ctrl_k, cands in (
        ("gfx_hybrid", "head_gfx_duty100", ("head_gfx_duty95", "head_gfx_duty90", "head_gfx_duty80")),
        ("cs_hybrid", "head_cs_duty100", ("head_cs_duty90", "head_cs_duty80")),
    ):
        if ctrl_k in head:
            b = head[ctrl_k]
            head_cmp[fam] = {
                "control_p95_ms": b.get("service_delay_p95_ms"),
                "control_p99_ms": b.get("service_delay_p99_ms"),
                "steps": {
                    ck: {
                        "p95_ms": head[ck].get("service_delay_p95_ms"),
                        "p99_ms": head[ck].get("service_delay_p99_ms"),
                        "miss_120hz_1x_pct": head[ck].get("miss_120hz_1x_pct"),
                        "producer_duty_pct": head[ck].get("producer_duty_pct"),
                        "producer_batches_s": head[ck].get("producer_batches_s"),
                        "p95_reduction_pct": _pct_reduction(
                            b.get("service_delay_p95_ms"), head[ck].get("service_delay_p95_ms")
                        ),
                    }
                    for ck in cands if ck in head
                },
            }

    all_arms = sorted({k for section in summary.values() for k in section})
    scope = {
        "schema": 1,
        "kind": "preempt_report",
        "platform": platform,
        "use_vk": bool(study.get("use_vk")),
        "vk_icd_info": study.get("vk_icd_info"),
        "rounds": rounds,
        "seconds": study.get("seconds"),
        "binaries": study["binaries"],
        "arms": all_arms,
    }
    return {
        "schema": 1,
        "kind": "preempt_report",
        "scope": scope,
        "key": fingerprint(scope),
        "summary": summary,
        "comparisons": {
            "granularity": gran_cmp,
            "priority": prio_cmp,
            "headroom": head_cmp,
        },
        "installable": False,
        "live_qualified": False,
        "synthetic_only": True,
        "elevated_priority": True,
        "headroom_cap": True,
        "non_installable_reasons": ["synthetic_only", "elevated_priority", "headroom_cap"],
        "rounds": rounds,
    }


def bridge_report(folder):
    """Analyze DroidDeck-style GPU-HTP shared memory & explicit handoff probe results."""
    folder = Path(folder)
    study = json.loads((folder / "bridge_study.json").read_text(encoding="utf-8"))
    platform = study.get("platform")
    _check_platform(platform)
    for req_k in ("qairt_version", "fastrpc_heap_id", "tensor_layout", "allocator_version"):
        if not study.get(req_k) and study.get(req_k) != 0:
            raise ValueError(f"Missing bridge version field: {req_k}")
    modes = study.get("modes") or {}
    if "raw" not in modes:
        raise ValueError("Missing raw baseline mode in bridge_study.json")

    edges = {}
    rejections = {}
    for name, m in modes.items():
        reasons = []
        if not isinstance(m, dict):
            raise ValueError(f"Invalid bridge mode entry: {name}")
        if m.get("supported"):
            if m.get("u16_diff_count", 0) != 0:
                reasons.append("u16_parity_mismatch")
            if not m.get("canary_intact", True):
                reasons.append("canary_corrupted")
            if not m.get("wraparound_ok", True):
                reasons.append("wraparound_failed")
        else:
            reasons.append(m.get("error") or "unsupported")
        zero_copy = bool(
            m.get("supported")
            and m.get("same_backing_allocation")
            and m.get("no_intermediate_copy")
            and not reasons
        )
        edges[name] = {
            "direction": m.get("direction", "none"),
            "supported": bool(m.get("supported")),
            "verified_zero_copy": zero_copy,
            "remaining_copies": m.get("remaining_copies"),
            "exec_p50_ms": m.get("exec_p50_ms"),
            "exec_p95_ms": m.get("exec_p95_ms"),
            "host_copy_us": m.get("host_copy_us"),
            "cold_reg_ms": m.get("cold_reg_ms"),
            "u16_diff_count": m.get("u16_diff_count"),
            "qnn_error": m.get("qnn_error"),
            "vk_result": m.get("vk_result"),
        }
        if reasons:
            rejections[name] = reasons

    scope = {
        "schema": 1,
        "kind": "bridge_report",
        "platform": platform,
        "qairt_version": study["qairt_version"],
        "fastrpc_heap_id": study["fastrpc_heap_id"],
        "tensor_layout": study["tensor_layout"],
        "allocator_version": study["allocator_version"],
        "model": study.get("model"),
        "vk_icd_info": study.get("vk_icd_info"),
    }
    return {
        "schema": 1,
        "kind": "bridge_report",
        "scope": scope,
        "key": fingerprint(scope),
        "edges": edges,
        "rejections": rejections,
        "installable": False,
        "live_qualified": False,
        "synthetic_only": True,
    }


def vulkan_ext_report(folder):
    """Analyze Vulkan vendor extension & preemption interaction study results."""
    folder = Path(folder)
    study = json.loads((folder / "vulkan_ext_study.json").read_text(encoding="utf-8"))
    platform = study.get("platform")
    _check_platform(platform)
    icd = study.get("vk_icd_info") or {}
    if not icd or not _is_native_qualcomm_vk(
        {"icd_kind": icd.get("icd_kind"), "vendor": icd.get("vendor_id"),
         "name": icd.get("device_name", ""), "driver_properties": {"driver_name": icd.get("driver_name", "")}}
    ):
        raise ValueError("vulkan_ext_study requires verified native Qualcomm ICD")

    tile = study.get("tile_memory") or {}
    preempt_tradeoff = False
    base_p99 = tile.get("preempt_baseline_p99_ms")
    tile_p99 = tile.get("preempt_tile_worst_p99_ms")
    if isinstance(base_p99, (int, float)) and isinstance(tile_p99, (int, float)):
        preempt_tradeoff = tile_p99 > (1.10 * base_p99 + 1.0)

    scope = {
        "schema": 1,
        "kind": "vulkan_ext_report",
        "platform": platform,
        "vk_icd_info": icd,
        "binaries": study.get("binaries", {}),
    }
    return {
        "schema": 1,
        "kind": "vulkan_ext_report",
        "scope": scope,
        "key": fingerprint(scope),
        "extensions": {
            "qcom_image_processing": study.get("image_processing"),
            "qcom_tile_memory_heap": tile,
            "tile_memory_preemption_tradeoff": preempt_tradeoff,
            "optical_flow_contention": study.get("optical_flow_contention"),
            "hybrid_replay": study.get("hybrid_replay"),
        },
        "installable": False,
        "live_qualified": False,
        "synthetic_only": True,
    }


GRAPHICS_REQUIRED_SCOPE = (
    "title",
    "capture_route",
    "dimensions",
    "refresh_hz",
    "hdr",
    "adapter_luid",
    "icd",
    "driver",
    "renderer",
    "schedule",
    "ac",
    "model_passes",
    "motion",
    "cadence",
    "qairt_version",
    "fastrpc_version",
    "allocator_version",
    "tensor_layout",
)


def graphics_profile_key(scope):
    if not isinstance(scope, dict):
        raise ValueError("Graphics scope must be a mapping")
    missing = [k for k in GRAPHICS_REQUIRED_SCOPE if k not in scope or scope[k] in ("", None)]
    if missing:
        raise ValueError(f"Missing graphics profile scope keys: {', '.join(missing)}")
    if scope["ac"] not in (0, 1):
        raise ValueError("Invalid AC power state")
    if int(scope["refresh_hz"]) <= 1:
        raise ValueError("Invalid refresh rate")
    return fingerprint({k: scope[k] for k in GRAPHICS_REQUIRED_SCOPE})


def validate_graphics_report(report):
    """Hard gate blocking elevated priority, synthetic trials, headroom caps, or unverified routes from Auto."""
    if not isinstance(report, dict):
        raise ValueError("Invalid graphics report")
    if not report.get("installable"):
        raise ValueError("Report is marked non-installable")
    if report.get("synthetic_only"):
        raise ValueError("Synthetic offscreen reports cannot install into Auto")
    if report.get("elevated_priority"):
        raise ValueError("Elevated GPU priority experiments cannot install into Auto")
    if report.get("headroom_cap"):
        raise ValueError("FPS/scale headroom caps cannot install as equal-quality Auto policy")
    if not report.get("live_qualified"):
        raise ValueError("Graphics policy requires live game qualification")
    if int(report.get("rounds", 0)) < 2:
        raise ValueError("Installation requires at least 2 mirrored rounds")
    if report.get("priority_denied") or report.get("priority_silent_ignore"):
        raise ValueError("Denied or silently ignored priority cannot qualify")
    scope = report.get("scope") or {}
    if scope.get("icd_kind") == "translation_layer" or scope.get("elevated_priority"):
        raise ValueError("Translation layers and elevated priority are ineligible for Auto")
    if scope.get("requested_priority_raw") != scope.get("actual_priority_raw"):
        raise ValueError("Priority mismatch between requested and effective queue")
    key = graphics_profile_key(scope)
    metrics = report.get("metrics") or {}
    for mk in ("capture_ready_p95_ms", "display_gap_p99_ms", "fresh_corrections_s"):
        v = metrics.get(mk)
        if not isinstance(v, (int, float)) or not math.isfinite(v) or v <= 0:
            raise ValueError(f"Missing or non-finite required live metric: {mk}")
    if metrics.get("regression"):
        raise ValueError("Regressed candidate cannot install")
    return key


def install_graphics_profile(report, home=None):
    """Atomically install a qualified live companion graphics profile with backup."""
    key = validate_graphics_report(report)
    if home is None:
        home = Path(__file__).resolve().parents[1] / "results" / "pipeline"
    home = Path(home)
    home.mkdir(parents=True, exist_ok=True)
    destination = home / f"graphics_{key}.json"
    payload = {
        "version": 1,
        "key": key,
        "scope": {k: report["scope"][k] for k in GRAPHICS_REQUIRED_SCOPE},
        "policy": report.get("policy", {}),
        "metrics": report["metrics"],
        "rounds": int(report["rounds"]),
    }
    with tempfile.TemporaryDirectory(dir=home) as tmp:
        draft = Path(tmp) / "graphics_profile"
        draft.write_text(json.dumps(payload, indent=2, allow_nan=False) + "\n", encoding="utf-8")
        if destination.exists():
            backup = Path(tmp) / "graphics_backup"
            backup.write_bytes(destination.read_bytes())
            backup.replace(destination.with_suffix(".json.bak"))
        draft.replace(destination)
    return destination


def rollback_graphics_profile(key, home=None):
    """Atomically restore the backed-up companion graphics profile for `key`."""
    if not isinstance(key, str) or not re.fullmatch(r"[0-9a-f]{16,64}", key):
        raise ValueError("Invalid graphics profile key")
    if home is None:
        home = Path(__file__).resolve().parents[1] / "results" / "pipeline"
    home = Path(home)
    destination = home / f"graphics_{key}.json"
    backup = destination.with_suffix(".json.bak")
    if not backup.is_file():
        raise FileNotFoundError(f"No backup profile for {key}")
    with tempfile.TemporaryDirectory(dir=home) as tmp:
        staged = Path(tmp) / "restore"
        staged.write_bytes(backup.read_bytes())
        staged.replace(destination)
    return destination


def cache(folder):
    """Keep lab choices separate from the player's live calibration."""
    folder = Path(folder)
    if (folder/"hybrid_study.json").exists():
        result=hybrid_report(folder)
    elif (folder/"preempt_study.json").exists():
        result=preempt_report(folder)
    elif (folder/"bridge_study.json").exists():
        result=bridge_report(folder)
    elif (folder/"vulkan_ext_study.json").exists():
        result=vulkan_ext_report(folder)
    elif (folder/"capability_report.json").exists():
        result=capability_report(folder)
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
