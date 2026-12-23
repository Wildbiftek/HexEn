"""Routes shared by the source-only Async Vulkan runner and trace reader."""
from scripts.motion_shadow import SHADOW_MODES

CADENCE_MODES={"half-base":"half","half-select":"half","half-shadow":"half",
               "adaptive-base":"adaptive-half","adaptive-select":"adaptive-half","adaptive-shadow":"adaptive-half"}

# Tuple order is presentation budget, inference admission.
PACING_MODES={"smooth":(True,False),"admit":(False,True),"paced":(True,True),
              "trim":(True,True),"merge":(False,True),"merge-eco":(False,True)}
TRIM_MODES=("trim","merge","merge-eco")
DX12_TRIALS={
    "dx12-uma":("--dx12-uma-proxy",),
    "dx12-ring":("--dx12-grid-ring",),
    "dx12-host-grid":("--dx12-host-grid",),
    "dx12-discard":("--dx12-discard",),
    "dx12-host-grid-discard":("--dx12-host-grid","--dx12-discard"),
    "dx12-area":("--dx12-area-proxy",),
    "dx12-4tap":("--no-dx12-area-proxy",),
    "dx12-wide8":("--dx12-wide-refine",),
    "dx12-area-wide8":("--dx12-area-proxy","--dx12-wide-refine"),
    "dx12-idskip":("--identity-align-skip",),
    "dx12-slack":("--slack-eco",),
    "dx12-slipstream":("--pass1-slipstream",),
    "dx12-p1-combo":("--dx12-uma-proxy","--dx12-host-grid","--identity-align-skip","--slack-eco"),
}
DX12_MODES=("dx12","dx12-three",*DX12_TRIALS)
ZERO_TIMED=("zero-gfx-time","zero-second-time","zero-compute-time","zero-compute-on12-time")
AUTO_MODES=("zero-auto","zero-auto-admit","zero-auto-pack","zero-auto-on12")
PACK_MODES=("pack","packed-hpm","zero-auto-pack")
PACING_MODES.update({"zero-auto-admit":(False,True),"zero-compute-admit":(False,True)})
PRESENT_MODES={"zero-compute-predict":(True,False),"zero-compute-refresh":(False,True),
               "zero-compute-sync":(True,True)}
# Lab-only controls. Compare pre with compute, then phase/one/mailbox
# with pre, and paired with graphics pre. Never infer policy from a suffix.
WGC_TRIALS={
    "zero-compute-lean":("lean",),
    "zero-compute-scan":("scan",),
    "zero-compute-fuse":("fuse",),
    "zero-compute-pack":(),
    "zero-compute-ring":("ring",),
    "zero-compute-tiled":("ring","tiled"),
    "zero-compute-host":("ring","tiled","host"),
    "zero-compute-host-skipsem":("ring","tiled","host","skip-ready-sem"),
    "zero-compute-host-highc":("ring","tiled","host","high-compute"),
    "zero-compute-host-lowc":("ring","tiled","host","low-compute"),
    "zero-compute-host-p2":("ring","tiled","host","fuse","skip-ready-sem","high-compute"),
    "zero-compute-pulse-fuse-host":("pre","pulse","fuse","ring","tiled","host"),
    "zero-compute-elapsed":("elapsed",),
    "zero-compute-pulse-elapsed":("pre","pulse","elapsed"),
    "zero-compute-pre":("pre",),
    "zero-compute-phase":("pre",),
    "zero-compute-pulse":("pre","pulse"),
    "zero-compute-pulse-fuse":("pre","pulse","fuse"),
    "zero-compute-pre-fuse":("pre","fuse"),
    "zero-compute-light":("pre","fuse"),
    "zero-compute-one":("pre","one"),
    "zero-compute-mailbox":("pre","mailbox"),
    "zero-gfx-pre":("pre",),
    "zero-gfx-paired":("pre",),
    "zero-gfx-high":("pre","high"),
    "zero-gfx-host":("ring","tiled","host"),
    "zero-gfx-host-skipsem":("ring","tiled","host","skip-ready-sem"),
    "zero-gfx-host-piggy":("ring","tiled","host","skip-ready-sem","piggyback-proxy"),
    "zero-gfx-host-demand":("ring","tiled","host","skip-ready-sem","demand-proxy"),
}
PRESENT_MODES["zero-compute-phase"]=(False,True)
PRESENT_MODES["zero-compute-pulse"]=(False,True)
PRESENT_MODES["zero-compute-pulse-fuse"]=(False,True)
PRESENT_MODES["zero-compute-pulse-fuse-host"]=(False,True)
PRESENT_MODES["zero-compute-pulse-elapsed"]=(False,True)
ZERO_TIMED+=tuple(m for m,flags in WGC_TRIALS.items() if "elapsed" in flags)
for base in ("zero-compute-pre","zero-compute-lean","zero-compute-phase","zero-compute-ring","zero-compute-tiled","zero-compute-pulse","zero-compute-host","zero-compute-host-skipsem","zero-gfx-host-skipsem","zero-gfx-host-piggy","zero-gfx-host-demand"):
    timed=base+"-time"
    WGC_TRIALS[timed]=WGC_TRIALS[base]
    ZERO_TIMED+=(timed,)
    if base in PRESENT_MODES:
        PRESENT_MODES[timed]=PRESENT_MODES[base]
PACK_MODES+=tuple(m for m,flags in WGC_TRIALS.items() if "ring" in flags or m in ("zero-compute-pack","zero-compute-light"))
ZERO_GPU=tuple(dict.fromkeys((*WGC_TRIALS,*PRESENT_MODES,"zero-gfx","zero-second","zero-compute",
                              "zero-compute-admit","zero-compute-on12",*ZERO_TIMED,*AUTO_MODES)))
INPUT_LANES={"second":1,"compute":2,**{mode:lane for mode in ZERO_GPU
              for lane,queue in ((1,"second"),(2,"compute"),(3,"auto")) if mode.startswith("zero-"+queue)}}
BRIDGE={
    "zero-dx12":(),
    "zero-dx12-direct":("dx-direct",),
    "zero-dx12-direct-time":("dx-direct","dx-time"),
    "zero-dx12-uma":("dx-uma",),
    "zero-dx12-uma-time":("dx-uma","dx-time"),
    "zero-dx12-uma-pack":("dx-uma","fuse"),
    "zero-dx12-uma-host":("dx-uma","ring","tiled","host","fuse"),
    "zero-dx12-uma-host-wake":("dx-uma","ring","tiled","host","fuse","dx-wake"),
    "zero-dx12-uma-compact-host":("dx-uma","dx-compact","ring","tiled","host","fuse"),
    "zero-dx12-time":("dx-time",),
    "zero-dx12-wake":("dx-wake",),
    "zero-dx12-pre":("pre",),
    "zero-dx12-forecast":("pre","forecast"),
    "zero-dx12-pack":("fuse",),
}
# Separate from Vulkan proxy lanes. D3D12 owns the input pass.
PRESENT_MODES["zero-dx12-forecast"]=(False,True)
PACK_MODES+=("zero-dx12-pack","zero-dx12-uma-pack","zero-dx12-uma-host","zero-dx12-uma-host-wake","zero-dx12-uma-compact-host")
ZERO_CAPTURE=("zero","zero-two","zero-on12",*BRIDGE)
ZERO_MODES=(*ZERO_CAPTURE,*ZERO_GPU)
THREE_BUFFERS=("dx12-three","zero","zero-on12",*BRIDGE,"capture-three",*ZERO_GPU)
ON12_MODES=("capture-on12","zero-on12","zero-auto-on12","zero-compute-on12","zero-compute-on12-time")
CAPTURE_AHEAD=(*ZERO_CAPTURE,"capture-three","capture-on12","capture-hint","capture-ahead","capture-ahead-eco","capture-split","capture-split-eco")
CAPTURE_MODES=("capture","capture-eco",*CAPTURE_AHEAD)
BATCH_MODES=("batch","batch-clocks","zero-gfx-paired","zero-gfx-high")
CLOCK_MODES=("clocks","batch-clocks",*ZERO_TIMED)
LATE_MODES=("select",*ZERO_GPU,*CAPTURE_MODES,"clocks",*(m for m in BATCH_MODES if m not in ZERO_GPU),*(m for m in PACING_MODES if m not in ZERO_GPU),"hpm","pack","packed-hpm",*SHADOW_MODES,"half-select","adaptive-select")


def pacing_stats(session,mode):
    if (session.get("vk_capture",False)!=(mode in CAPTURE_MODES)
            or session.get("vk_ahead",False)!=(mode in CAPTURE_AHEAD or mode in ZERO_GPU)
            or session.get("vk_on12",False)!=(mode in ON12_MODES)
            or session.get("vk_zero",False)!=(mode in ZERO_MODES)
            or session.get("vk_hint",False)!=(mode=="capture-hint")
            or session.get("vk_split_input",False)!=mode.startswith("capture-split")):
        raise ValueError("Wrong capture proxy route")
    if session.get("vk_dx_compute",False)!=(mode in BRIDGE):
        raise ValueError("Wrong DX12 compute bridge")
    flags=WGC_TRIALS.get(mode,BRIDGE.get(mode,()))
    for name in ("forecast","dx-wake","dx-direct","dx-time","dx-uma","dx-compact"):
        if session.get("vk_"+name.replace("-","_"),False)!=(name in flags):
            raise ValueError("Wrong bridge policy")
    for name in ("pre","one","mailbox","lean","scan","fuse","ring","tiled","high","pulse","elapsed","host","skip-ready-sem","high-compute","low-compute","piggyback-proxy","demand-proxy"):
        if session.get("vk_"+name.replace("-","_"),False)!=(name in flags):
            raise ValueError("Unexpected Vulkan trial "+name)
    if bool(session.get("hybrid",{}).get("vk_elapsed_ms"))!=("elapsed" in flags):
        raise ValueError("Wrong elapsed query path")
    if "ring" in flags:
        gate=session["hybrid"]["vk_gate"]
        if (gate["grid_writes"]<=0 or gate["grid_reuse"]<0 or
                (gate.get("host_ms",0)>0)!=("host" in flags) or
                gate["grid_upload"]!=(gate["grid_writes"] if "tiled" in flags else 0)):
            raise ValueError("Unexpected correction uploads")
    if "pre" in flags:
        gate=session["hybrid"]["vk_gate"]
        if (gate["calls"]<=0 or gate["wait_ms"]<0 or gate["drained"]<=0 or
                len(gate["age"])+gate["invalid"]!=gate["drained"] or gate["skipped"]<0):
            raise ValueError("Missing pre-capture observations")
    predictive,refresh=PRESENT_MODES.get(mode,(False,False))
    if (session.get("vk_predict_present",False),session.get("vk_refresh",False))!=(predictive,refresh):
        raise ValueError("Wrong final pass pacing")
    if mode in PRESENT_MODES:
        stats=session["hybrid"]["vk_present"]
        if not (0<=stats["timeouts"]<=stats["busy"]<=stats["opportunities"]<=session["hybrid"]["vulkan_frames"]
                and 0<=stats["synced"]<=stats["opportunities"] and stats["wait_ms"]>=0 and stats["sleep_ms"]>=0
                and (predictive or "pulse" in flags or "forecast" in flags or not stats["busy"])
                and (stats["samples"]>0 and 4<=stats["period_ms"]<=21 if refresh else
                     not stats["samples"] and not stats["synced"])):
            raise ValueError("Invalid presentation schedule or no valid refresh clock")
    buffers=session.get("live_stages_ms",{}).get("capture_buffers")
    if mode in THREE_BUFFERS and (buffers!=3 or session.get("wgc_buffers")!=3):
        raise ValueError("Missing three-buffer window pool")
    if mode=="capture-three":
        h=session["hybrid"]
        if (not h["vulkan_frames"] or h.get("vk_direct",{}).get("frames")
                or (not session["hybrid_check"] and h["local_copies"]!=h["vulkan_frames"])):
            raise ValueError("Incomplete copied WGC control")
    if mode in ZERO_MODES:
        h=session["hybrid"]
        direct=h["vk_direct"]
        if mode in AUTO_MODES or (mode in ZERO_GPU and "lanes" in direct):
            lanes=direct["lanes"]
            if (not 0<=direct.get("superseded",0)<=direct["frames"]
                    or (direct.get("superseded") and mode not in PACING_MODES)
                    or len(lanes)!=3 or min(lanes)<0 or sum(lanes)!=direct["frames"]
                    or not 0<=direct["switches"]<direct["frames"]
                    or (mode not in AUTO_MODES and (direct["switches"] or
                        lanes[INPUT_LANES.get(mode,0)]!=direct["frames"]))):
                raise ValueError("Wrong direct queue counters")
        if (not 0<direct["imports"]<=direct["frames"] or buffers!=session["wgc_buffers"]
                or buffers!=(2 if mode=="zero-two" else 3) or not 0<direct["peak"]<=buffers
                or session["vk_lane"]!=INPUT_LANES.get(mode,0)
                or not h["vulkan_frames"]==direct["frames"]==direct["released"]
                or (not session["hybrid_check"] and h["local_copies"])):
            raise ValueError("Incomplete zero-copy handoff")
    if session.get("vk_batch",False)!=(mode in BATCH_MODES):
        raise ValueError("Wrong Vulkan batch route")
    smooth,admit=PACING_MODES.get(mode,(False,False))
    if session.get("vk_trim",False)!=(mode in TRIM_MODES):
        raise ValueError("Wrong Vulkan trim route")
    if (session.get("vk_smooth",False),session.get("vk_admit",False))!=(smooth,admit):
        raise ValueError("Wrong Vulkan pacing route")
    if not (smooth or admit):
        return None
    counters=session["hybrid"]["vk_pacing"]
    gate=session["async_handoff"]["vk_admission"]
    busy=counters.get("gpu_busy",0)
    if not (gate["replaced"]>=0 and gate["released"]>=0
            and 0<=busy<=counters["bounded"]-counters["borrowed"] and (mode=="trim" or not busy)
            and 0<=counters["forced"]<=counters["borrowed"]<=counters["bounded"]<=session["hybrid"]["vulkan_frames"]
            and 0<=gate["replaced"]+gate["released"]<=gate["holds"] and gate["held_ms"]>=0
            and (smooth or not counters["bounded"]) and (admit or not gate["holds"])):
        raise ValueError("Invalid admission counters")
    return {**counters,**gate}


def check_cadence(session,mode):
    if mode in CADENCE_MODES:
        if (session.get("effect_rate")!=CADENCE_MODES[mode] or session.get("vk_pickup")
                or session.get("vk_select")!=(mode in LATE_MODES)
                or not session["hybrid"]["deferred"]):
            raise ValueError("Expected capture-thread cadence with deferred neural work")
    elif session.get("effect_rate","full")!="full":
        raise ValueError("Unexpected reduced cadence")

def duel_jobs(plan):
    """One forward pass. Keep producer window changes distinct in the report."""
    limit=plan.get("window",0)
    sweep=plan.get("compare_unbounded",False)
    if sweep and (not limit or not plan.get("groups")):
        raise ValueError("Window control needs groups and a positive depth")
    for group in plan.get("groups") or [None]:
        for window in ((0,limit) if sweep else (limit,)):
            suffix=f"-g{group}" if group else ""
            if sweep:
                suffix+=f"-w{window}"
            for mode in plan["modes"]:
                yield mode,group,window,mode+suffix
