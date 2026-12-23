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
    flow = cap.get("optical_flow") or {}
    flow_status = (cap.get("status") or {}).get("vulkan_flow_probe")
    # The extension, a valid session and validated translations are independent.
    flow_pass = (bool(vk_ext.get("VK_NV_optical_flow")) and flow_status == 0 and
                 flow.get("driver") is not None and flow.get("driver")==native.get("driver")
                 and flow.get("translation_passed") is True and not flow.get("failed_stage"))
    qcom_tile = (native or {}).get("qcom_tile_memory_heap") or {}
    qcom_ip = (native or {}).get("qcom_image_processing") or {}
    gprio = (native or {}).get("global_priority") or {}

    capabilities = {
        "adapter_name": adapter.get("name"),
        "luid": adapter.get("luid"),
        "dxgi_graphics_preemption": dxgi_preempt.get("graphics_name"),
        "dxgi_compute_preemption": dxgi_preempt.get("compute_name"),
        "d3d12_queues": d3d12.get("queues", []),
        "d3d12_hags": d3d12.get("hags"),
        "d3d12_queue_groupings": d3d12.get("hardware_scheduling_queue_groupings"),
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
            "optical_flow_translation_verified": flow_pass,
            "optical_flow_probe_status": flow_status,
            "optical_flow_failed_stage": flow.get("failed_stage"),
            "fifo_latest_ready_feature": bool(native.get("fifo_latest_ready_feature")),
            "buffer_marker_advertised": bool(vk_ext.get("VK_AMD_buffer_marker")),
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


def _clean_priority_label(raw):
    if raw in (None, "", "unknown"):
        return "unknown"
    return str(raw).lower()


def lpac_report(folder):
    """Gate synthetic/offline LPAC scheduling findings without allowing Auto promotion."""
    folder = Path(folder)
    study = json.loads((folder / "lpac_study.json").read_text(encoding="utf-8"))
    platform = study.get("platform")
    _check_platform(platform)
    icd = study.get("vk_icd_info") or {}
    if study.get("use_vk"):
        if not icd or not _is_native_qualcomm_vk(
            {"icd_kind": icd.get("icd_kind"), "vendor": icd.get("vendor_id"),
             "name": icd.get("device_name", ""),
             "driver_properties": {"driver_name": icd.get("driver_name", "")}}
        ):
            raise ValueError("lpac_study requires verified native Qualcomm ICD")

    trace_info = study.get("trace") or {}
    trace_cohort = "traced" if trace_info.get("etw_available") else "untraced"
    etw_status = trace_info.get("attribution_status") or ("unresolved_no_etw" if trace_cohort == "untraced" else "correlated")

    aa = study.get("aa_control") or {}
    aa_band_pct = abs(float(aa.get("max_abs_delta_pct") or 0.0))
    thresh_pct = max(5.0, aa_band_pct)

    summary = study.get("summary") or {}
    comparisons = study.get("comparisons") or {}
    dispositions = {}
    shortlist = []

    for arm_name, arm in summary.items():
        prio = _clean_priority_label(arm.get("requested_priority"))
        dispositions[arm_name] = {
            "requested_priority": prio,
            "disposition": "legacy_unknown_priority" if prio == "unknown" else "baseline_or_control",
            "rejections": ["legacy_unknown_priority"] if prio == "unknown" else [],
            "installable": False,
        }

    for cmp_name, c in comparisons.items():
        cand_key = c.get("cand_key")
        prio = _clean_priority_label(c.get("cand_priority"))
        reasons = []
        if prio == "unknown":
            reasons.append("legacy_unknown_priority")
        if prio == "high":
            reasons.append("elevated_priority_blocked")
        if c.get("priority_denied"):
            reasons.append("priority_denied")
        if c.get("priority_silent_ignore"):
            reasons.append("priority_silent_ignore")
        if int(c.get("timeouts", 0)) > 0:
            reasons.append("timeout")
        if c.get("device_lost"):
            reasons.append("device_lost")
        if c.get("parity_failed"):
            reasons.append("parity_failure")

        cons_ret = c.get("consumer_throughput_retention_pct")
        prod_ret = c.get("producer_throughput_retention_pct")
        cons_ratio = c.get("consumer_vs_ctrl_ratio")
        prod_ratio = c.get("producer_vs_ctrl_ratio")
        red_pct = c.get("p95_reduction_pct")
        round_reds = [float(x) for x in (c.get("round_reduction_pcts") or []) if isinstance(x, (int, float))]

        starved = False
        if isinstance(red_pct, (int, float)) and red_pct >= 5.0:
            if (isinstance(prod_ret, (int, float)) and prod_ret < 95.0) or \
               (isinstance(prod_ratio, (int, float)) and prod_ratio < 0.95) or \
               (isinstance(cons_ratio, (int, float)) and cons_ratio < 0.95):
                starved = True
                reasons.append("starvation")
        if not starved:
            if isinstance(prod_ret, (int, float)) and prod_ret < 95.0:
                reasons.append("producer_idle_retention_below_95pct")
            for rk, rval in (("consumer_vs_ctrl", cons_ratio), ("producer_vs_ctrl", prod_ratio)):
                if isinstance(rval, (int, float)) and rval < 0.95:
                    reasons.append(f"{rk}_below_95pct")

        if not round_reds or min(round_reds) < thresh_pct:
            reasons.append("p95_gain_below_5pct_or_aa_noise_in_some_order")

        bp99, cp99 = c.get("base_p99_ms"), c.get("cand_p99_ms")
        if isinstance(bp99, (int, float)) and isinstance(cp99, (int, float)) and cp99 > (1.10 * bp99 + 1.0):
            reasons.append("material_p99_regression")

        if "starvation" in reasons:
            disp = "starvation"
        elif "elevated_priority_blocked" in reasons:
            disp = "elevated_blocked"
        elif not reasons and prio == "low":
            disp = "shortlist_candidate"
            shortlist.append(cmp_name)
        elif not reasons:
            disp = "control_pass"
        else:
            disp = "rejected"

        dispositions[cmp_name] = {
            "cand_key": cand_key,
            "requested_priority": prio,
            "p95_reduction_pct": red_pct,
            "round_reduction_pcts": round_reds,
            "consumer_retention_pct": cons_ret,
            "producer_retention_pct": prod_ret,
            "starvation": starved,
            "disposition": disp,
            "rejections": sorted(set(reasons)),
            "installable": False,
        }

    # Separate routing diagnosis from performance-gate verdict
    def _cmp(k):
        return comparisons.get(k) or {}

    crit_keys = (
        "crit_gfx_to_async_low_vs_med",
        "crit_async_to_gfx_low_vs_med",
        "crit_cs_to_async_low_vs_med",
        "crit_async_to_cs_low_vs_med",
    )
    def _consistent_shift(comp):
        ci = comp.get("ci95_diff_ms")
        if isinstance(ci, list) and len(ci) == 2 and (ci[0] > 0 or ci[1] < 0):
            return True
        rr = [float(x) for x in (comp.get("round_reduction_pcts") or []) if isinstance(x, (int, float))]
        if len(rr) >= 2 and (all(x > 0 for x in rr) or all(x < 0 for x in rr)) and min(abs(x) for x in rr) >= thresh_pct:
            return True
        return False

    crit_any_starved = any(dispositions.get(k, {}).get("starvation") for k in crit_keys if k in dispositions)
    gfx_low = _cmp("crit_gfx_to_async_low_vs_med")
    gfx_low_helps = (
        bool(gfx_low)
        and min(gfx_low.get("round_reduction_pcts") or [0.0]) >= thresh_pct
        and (gfx_low.get("producer_throughput_retention_pct") or 100.0) >= 95.0
        and (gfx_low.get("consumer_vs_ctrl_ratio") or 1.0) >= 0.95
    )
    vkgfx_ctrl_same = (
        bool(_cmp("ctrl_gfx_to_vkgfx_low_vs_med"))
        and min(_cmp("ctrl_gfx_to_vkgfx_low_vs_med").get("round_reduction_pcts") or [0.0]) >= thresh_pct
    )
    async_to_gfx_ok = (_cmp("crit_async_to_gfx_low_vs_med").get("producer_throughput_retention_pct") or 100.0) >= 95.0
    cs_contention_shifted = any(
        _consistent_shift(_cmp(k))
        for k in ("crit_cs_to_async_low_vs_med", "crit_async_to_cs_low_vs_med")
        if k in comparisons
    )

    if trace_info.get("attribution_status") == "distinct_wddm_nodes_observed" and not crit_any_starved:
        routing_verdict = "lpac_like_distinct_wddm_nodes"
    elif crit_any_starved:
        routing_verdict = "starvation_artifact"
    elif gfx_low_helps and async_to_gfx_ok and cs_contention_shifted and not vkgfx_ctrl_same:
        routing_verdict = "lpac_like_independent_compute"
    elif vkgfx_ctrl_same and gfx_low_helps:
        routing_verdict = "ordinary_priority_effect"
    elif not any(_consistent_shift(_cmp(k)) for k in crit_keys if k in comparisons):
        routing_verdict = "no_routing_change_detected"
    else:
        routing_verdict = "partial_or_workload_dependent_effect"

    audit_info = study.get("vk_family_audit") or {}
    scope = {
        "schema": 1,
        "kind": "lpac_report",
        "platform": platform,
        "vk_icd_info": {k: icd.get(k) for k in ("device_name", "vendor_id", "device_id", "driver_id",
                                                  "driver_name", "driver_version", "driver_info",
                                                  "api_decoded", "device_uuid", "luid", "icd_kind")},
        "family_index": audit_info.get("async_family"),
        "family_flags": audit_info.get("async_flags"),
        "exact_compute_transfer_no_gfx": audit_info.get("exact_compute_transfer_no_gfx"),
        "local_priority": 0.5,
        "priorities_tested": study.get("priorities_tested") or [],
        "shader_hashes": study.get("shader_hashes") or {},
        "binaries": study.get("binaries") or {},
        "workload_set": study.get("workloads") or [],
        "chunk_depth_grid": study.get("chunk_depth_grid") or [],
        "trace_cohort": trace_cohort,
    }
    return {
        "schema": 1,
        "kind": "lpac_report",
        "scope": scope,
        "key": fingerprint(scope),
        "routing_verdict": routing_verdict,
        "etw_status": etw_status,
        "aa_band_pct": aa_band_pct,
        "shortlist": sorted(shortlist),
        "dispositions": dispositions,
        "comparisons": comparisons,
        "trace": trace_info,
        "replay_summary": study.get("replay_summary") or {},
        "r19_reproduction": study.get("r19_reproduction") or {},
        "installable": False,
        "live_qualified": False,
        "synthetic_only": True,
        "elevated_priority_blocked": True,
        "promotion_allowed": False,
        "developer_recommendation": (
            f"Routing verdict: {routing_verdict}; synthetic shortlist: {', '.join(shortlist) or 'none'}. "
            "Do not promote to Auto without a verified live game + Display/PresentMon + energy qualification pass."
        ),
    }


def vk_contention_report(folder):
    """Build a non-installable SoC scope report from scripts/vk_contention_lab.py."""
    folder = Path(folder)
    study = json.loads((folder / "vk_contention_study.json").read_text(encoding="utf-8"))
    platform = study.get("platform") or platform_key()
    icd = study.get("native_vk_icd") or {}
    host_probe = study.get("host_read_idle") or {}
    node_probe = study.get("dozen_vs_native") or {}
    scope = {
        "schema": 1,
        "kind": "vk_contention_report",
        "platform": platform,
        "vk_icd_info": {k: icd.get(k) for k in ("device_name", "vendor_id", "device_id", "driver_id",
                                                  "driver_name", "driver_version", "driver_info",
                                                  "api_decoded", "device_uuid", "luid", "icd_kind")},
        "d3d11_external_host_transfer": bool(host_probe.get("d3d11_external_host_transfer")),
        "dozen_diagnostic_modes": sorted((node_probe.get("pdh_engines") or {}).keys()),
    }
    return {
        "schema": 1,
        "kind": "vk_contention_report",
        "scope": scope,
        "key": fingerprint(scope),
        "d3d11_external_host_transfer": bool(host_probe.get("d3d11_external_host_transfer")),
        "host_read_summary": {
            "idle": host_probe.get("d3d11_external_benchmark"),
            "local_control": host_probe.get("local_optimal_benchmark"),
            "contended": (study.get("host_read_contended") or {}).get("d3d11_external_benchmark"),
        },
        "pdh_engines": node_probe.get("pdh_engines") or {},
        "node_contention_pairs": node_probe.get("paired_summary") or {},
        "installable": False,
        "live_qualified": False,
        "synthetic_only": True,
        "promotion_allowed": False,
        "developer_recommendation": (
            f"vkCopyImageToMemory(D3D11)={bool(host_probe.get('d3d11_external_host_transfer'))}; "
            "Dozen Family 1 diagnostic only (Node 4 comparison). Keep DX12 Overlap as shipping Auto default."
        ),
    }


def _summarize_inframe_series(series):
    """Extract compact Go/No-Go metrics from one Item 3a in-frame series."""
    if not isinstance(series, dict):
        raise ValueError("Missing in-frame series dictionary")
    gates = series.get("round_gates") or {}
    if not isinstance(gates, dict):
        raise ValueError("Invalid round_gates in in-frame series")
    frame_vals = [float(g["added_frame_p95_ms"]) for g in gates.values() if g.get("added_frame_p95_ms") is not None]
    gpu_vals = [float(g["added_total_gpu_p95_ms"]) for g in gates.values() if g.get("added_total_gpu_p95_ms") is not None]
    rec_vals = [float(g["reconstruct_gpu_p95_ms"]) for g in gates.values() if g.get("reconstruct_gpu_p95_ms") is not None]
    timeouts = sum(int(g.get("timeouts", 0)) for g in gates.values())
    return {
        "all_rounds_go": bool(series.get("all_rounds_go")),
        "rounds": len(gates),
        "worst_added_frame_p95_ms": round(max(frame_vals), 4) if frame_vals else None,
        "worst_added_gpu_p95_ms": round(max(gpu_vals), 4) if gpu_vals else None,
        "max_reconstruct_gpu_p95_ms": round(max(rec_vals), 4) if rec_vals else None,
        "total_timeouts": timeouts,
    }


def inframe_report(folder):
    """Build a non-installable SoC scope report from scripts/inframe_lab.py (Item 3a)."""
    folder = Path(folder)
    study = json.loads((folder / "summary.json").read_text(encoding="utf-8"))
    if not isinstance(study, dict) or study.get("item") != "3a_inframe_dx12_fixture":
        raise ValueError("Not an Item 3a inframe_lab summary.json")
    offscreen_raw = study.get("offscreen_series")
    if not isinstance(offscreen_raw, dict):
        raise ValueError("Missing offscreen_series in Item 3a summary.json")
    platform = study.get("platform") or platform_key()
    _check_platform(platform)
    offscreen = _summarize_inframe_series(offscreen_raw)
    windowed_raw = study.get("windowed_series")
    windowed = _summarize_inframe_series(windowed_raw) if isinstance(windowed_raw, dict) else None
    verify_ok = bool((study.get("verify") or {}).get("verify_ok"))
    all_go = bool(verify_ok and offscreen["all_rounds_go"] and (windowed is None or windowed["all_rounds_go"]))
    scope = {
        "schema": 1,
        "kind": "inframe_report",
        "platform": platform,
        "item": study["item"],
        "groups": study.get("groups"),
        "loops": study.get("loops"),
        "seconds": study.get("seconds"),
        "has_windowed": windowed is not None,
    }
    return {
        "schema": 1,
        "kind": "inframe_report",
        "scope": scope,
        "key": fingerprint(scope),
        "verify_ok": verify_ok,
        "groups": study.get("groups"),
        "loops": study.get("loops"),
        "seconds": study.get("seconds"),
        "offscreen": offscreen,
        "windowed": windowed,
        "all_go": all_go,
        "installable": False,
        "live_qualified": False,
        "synthetic_only": True,
        "promotion_allowed": False,
        "developer_recommendation": (
            f"Item 3a in-frame fixture (groups={study.get('groups')}): verify_ok={verify_ok}, "
            f"all_go={all_go}, offscreen_worst_added_p95={offscreen['worst_added_frame_p95_ms']} ms. "
            "Lab fixture only; keeps shipping DX12 Overlap Auto default untouched."
        ),
    }


def cache(folder):
    """Keep lab choices separate from the player's live calibration."""
    folder = Path(folder)
    if (folder/"vk_contention_study.json").exists():
        result=vk_contention_report(folder)
    elif (folder/"lpac_study.json").exists():
        result=lpac_report(folder)
    elif (folder/"hybrid_study.json").exists():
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
    elif not (folder/"producer.json").exists() and (folder/"summary.json").exists():
        try:
            summary_doc = json.loads((folder/"summary.json").read_text(encoding="utf-8"))
        except (OSError, ValueError):
            summary_doc = None
        if isinstance(summary_doc, dict) and summary_doc.get("item") == "3a_inframe_dx12_fixture":
            result = inframe_report(folder)
        else:
            result = screen(folder)
    else:
        result=screen(folder)
    home=Path(__file__).resolve().parents[1]/"results"/"soc"
    home.mkdir(exist_ok=True,parents=True)
    target=home/(result["key"]+".json")
    temp=target.with_suffix(f".{os.getpid()}.tmp")
    temp.write_text(json.dumps(result,indent=2,allow_nan=False)+"\n",encoding="utf8")
    os.replace(temp,target)
    return result
