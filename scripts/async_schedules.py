"""Routes shared by the source-only Async Vulkan runner and trace reader."""
import math

from scripts.motion_shadow import SHADOW_MODES

def camera_stats(slip,shadow=False):
    """Classify only comparable pairs. Legacy trials may predate the audit."""
    if not any(k in slip for k in ("region_loss","intervals","clock_probe")):
        return {}
    bins=slip.get("region_loss",[])
    pairs=slip.get("intervals",[])
    if (len(bins)!=12 or len(pairs)!=5 or any(type(x)!=int or x<0 for x in bins+pairs)
            or sum(pairs)!=slip["samples"] or pairs[-1]!=slip["comparable"]
            or sum(bins)!=15*pairs[-1] or bins[-1]!=slip["stable"]):
        raise ValueError("Inconsistent motion survival counts")
    out=dict(history=dict(zip(("reset","gap","priming","irregular","comparable"),pairs)),
             regions=dict(zip(("stationary","flat","residual","weak","ambiguous","tiny","edge",
                               "no_prior","reversal","scale_switch","velocity_mismatch","stable"),bins)))
    if "tracks" in slip:
        tracks=slip["tracks"]
        if len(tracks)!=7 or any(type(x)!=int or x<0 for x in tracks):
            raise ValueError("Invalid track counts")
        dual,regions,mature,clusters,checks,passed,recovered=tracks
        if not (dual<=15*slip["samples"] and 10*mature<=regions<=15*pairs[-1]
                and recovered<=clusters<=mature<=pairs[-1] and 10*clusters<=checks<=15*clusters
                and 10*recovered<=passed<=checks and recovered<=slip["layer_fields"]):
            raise ValueError("Inconsistent track support")
        out["tracks"]=dict(dual=dual,regions=regions,mature=mature,clusters=clusters,
                           checks=checks,passed=passed,recovered=recovered)
    if "acceleration" in slip:
        a=slip["acceleration"]
        if "tracks" not in slip or len(a)!=8 or any(type(x)!=int or x<0 for x in a):
            raise ValueError("Invalid acceleration counters")
        triples,mt,ut,spatial,checks,passed,timed,fixed=a
        wins=timed+fixed
        if not (wins<=spatial<=triples<=pairs[-1] and max(mt,ut)<=15*triples and
                10*spatial<=mt+ut and 10*spatial<=checks<=15*spatial and
                10*wins<=passed<=checks and wins+recovered<=slip["layer_fields"]):
            raise ValueError("Inconsistent acceleration support")
        out["acceleration"]=dict(triples=triples,measured=mt,uniform=ut,spatial=spatial,
                                 checks=checks,passed=passed,timed=timed,fixed=fixed)
    for key in ("lens","observer_lens"):
        if key not in slip:
            continue
        values=slip[key]
        if len(values)!=7 or any(type(x)!=int or x<0 for x in values):
            raise ValueError("Invalid perspective counts")
        eligible,fit,search,matched,reused,verified,won=values
        if not (won<=fit<=eligible and 10*fit<=search+reused<=15*fit and matched<=search and
                matched<=verified<=matched+reused and verified>=10*won and
                (key!="lens" or eligible<=pairs[-1]) and
                (key!="observer_lens" or won==len(slip.get("lens_indices",[])))):
            raise ValueError("Inconsistent perspective results")
        out[key]=dict(eligible=eligible,fit=fit,search=search,matched=matched,reused=reused,verified=verified,won=won)
    if "live_scaled" in slip:
        counts=slip["live_scaled"]
        if len(counts)!=4 or any(type(x)!=int or x<0 for x in counts):
            raise ValueError("Invalid depth counts")
        candidates,searched,passed,wins=counts
        lens=out["lens"]
        if not (wins<=candidates<=lens["eligible"]-lens["fit"] and passed<=searched<=15*candidates):
            raise ValueError("Inconsistent depth results")
        out["live_depth"]=dict(candidates=candidates,searched=searched,passed=passed,verified=wins)
    if "scaled" in slip:
        rigid,scaled,checks=slip["rigid_peak"],slip["scaled_peak"],slip["scaled"]
        if (len(rigid)!=16 or len(scaled)!=16 or len(checks)!=4 or
                any(type(x)!=int or x<0 for x in rigid+scaled+checks)):
            raise ValueError("Invalid perspective observer histograms")
        candidates,searched,passed,wins=checks
        fit=out["observer_lens"]["fit"]
        if (sum(rigid)!=out["observer_lens"]["eligible"] or sum(rigid[10:])<fit or
                sum(scaled)+fit!=sum(rigid) or not wins<=candidates<=sum(scaled[10:]) or
                not passed<=searched<=15*candidates):
            raise ValueError("Inconsistent perspective observer histograms")
        out["depth_probe"]=dict(rigid=rigid,scaled=scaled,candidates=candidates,verified=wins)
    if "clock_probe" in slip and shadow:
        c=slip["clock_probe"]
        if len(c)!=10 or any(type(x)!=int or x<0 for x in c):
            raise ValueError("Invalid clock counters")
        n,t,e,b,gain,loss,cluster,verified,skew,skew_gain=c
        if (n!=pairs[-1] or t!=sum(slip["base_votes"][10:]) or not b<=min(t,e)
                or t+e-b>n or gain>15*n-bins[-1] or loss>bins[-1] or skew>n
                or not verified<=cluster<=skew_gain<=min(e-b,skew)):
            raise ValueError("Inconsistent paired clock comparison")
        out["clock"]=dict(timed_only=t-b,equal_only=e-b,both=b,neither=n-t-e+b,
                          recovered_regions=gain,lost_regions=loss,clusters=cluster,verified=verified,
                          uneven=skew,uneven_gains=skew_gain)
    return out


CADENCE_MODES={"half-base":"half","half-select":"half","half-shadow":"half",
               "adaptive-base":"adaptive-half","adaptive-select":"adaptive-half","adaptive-shadow":"adaptive-half"}

# Tuple order is presentation budget, inference admission.
PACING_MODES={"smooth":(True,False),"admit":(False,True),"paced":(True,True),
              "trim":(True,True),"merge":(False,True),"merge-eco":(False,True)}
TRIM_MODES=("trim","merge","merge-eco")
DX12_TRIALS={
    "dx12-framewarp":("--framewarp-auto",),
    "dx12-framewarp-nominal":("--framewarp-auto","--dx12-warp-nominal"),
    "dx12-framewarp-compact":("--framewarp-auto",),
    "dx12-framewarp-tracks-poll":("--framewarp-auto","--dx12-warp-tracks","--dx12-warp-poll"),
    "dx12-framewarp-tracks-depth":("--framewarp-auto","--dx12-warp-tracks","--dx12-warp-accel","--dx12-warp-perspective","--dx12-warp-depth"),
    "dx12-framewarp-tracks-depth-audit":("--framewarp-auto","--dx12-warp-tracks","--dx12-warp-accel","--dx12-warp-perspective","--dx12-warp-depth","--dx12-warp-audit"),
    "dx12-framewarp-tracks-perspective":("--framewarp-auto","--dx12-warp-tracks","--dx12-warp-accel","--dx12-warp-perspective"),
    "dx12-framewarp-tracks-perspective-audit":("--framewarp-auto","--dx12-warp-tracks","--dx12-warp-accel","--dx12-warp-perspective","--dx12-warp-audit"),
    "dx12-framewarp-tracks-retry":("--framewarp-auto","--dx12-warp-tracks","--dx12-warp-accel","--dx12-warp-retry"),
    "dx12-framewarp-tracks-retry-audit":("--framewarp-auto","--dx12-warp-tracks","--dx12-warp-accel","--dx12-warp-retry","--dx12-warp-audit"),
    "dx12-framewarp-tracks-relief":("--framewarp-auto","--dx12-warp-tracks","--dx12-warp-accel","--dx12-warp-poll","--dx12-warp-transfer","--dx12-warp-relief"),
    "dx12-framewarp-tracks-relief-check":("--framewarp-auto","--dx12-warp-tracks","--dx12-warp-accel","--dx12-warp-poll","--dx12-warp-transfer-check","--dx12-warp-relief"),
    "dx12-framewarp-tracks-relief-audit":("--framewarp-auto","--dx12-warp-tracks","--dx12-warp-accel","--dx12-warp-poll","--dx12-warp-transfer","--dx12-warp-relief","--dx12-warp-audit"),
    "dx12-framewarp-tracks-audit":("--framewarp-auto","--dx12-warp-tracks","--dx12-warp-accel","--dx12-warp-audit"),
    "dx12-framewarp-tracks-accel":("--framewarp-auto","--dx12-warp-tracks","--dx12-warp-accel"),
    "dx12-framewarp-tracks-both":("--framewarp-auto","--dx12-warp-tracks","--dx12-warp-accel","--dx12-warp-poll"),
    "dx12-slip-camera-accel-shadow":("--dx12-grid-ring","--dx12-warp-shadow","--dx12-warp-camera","--dx12-warp-tracks","--dx12-warp-accel"),
    "dx12-framewarp-tracks":("--framewarp-auto","--dx12-warp-tracks"),
    "dx12-framewarp-tracks-eco":("--framewarp-auto","--dx12-warp-tracks"),
    "dx12-framewarp-tracks-irq":("--framewarp-auto","--dx12-warp-tracks","--rpc-polling-us","0","--rpc-polling-pass2-us","0"),
    "dx12-framewarp-tracks-compact":("--framewarp-auto","--dx12-warp-tracks"),
    "dx12-framewarp-tracks-fixed":("--framewarp-auto","--dx12-warp-tracks","--dx12-warp-fixed"),
    "dx12-framewarp-tracks-cap":("--framewarp-auto","--dx12-warp-tracks","--dx12-warp-cap"),
    "dx12-framewarp-tracks-nominal":("--framewarp-auto","--dx12-warp-tracks","--dx12-warp-nominal"),
    "dx12-slip-camera-tracks-shadow":("--dx12-grid-ring","--dx12-warp-shadow","--dx12-warp-camera","--dx12-warp-tracks"),
    "dx12-framewarp-ring":("--framewarp-auto","--dx12-warp-ring"),
    "dx12-framewarp-transfer":("--framewarp-auto","--dx12-warp-transfer"),
    "dx12-framewarp-transfer-check":("--framewarp-auto","--dx12-warp-transfer-check"),
    "dx12-framewarp-combined":("--framewarp-auto","--dx12-warp-parallax","--dx12-warp-transfer"),
    "dx12-framewarp-parallax":("--framewarp-auto","--dx12-warp-parallax"),
    "dx12-framewarp-layers":("--framewarp-auto","--dx12-warp-layers"),
    "dx12-framewarp-separate":("--framewarp-auto","--dx12-warp-separate"),
    "dx12-framewarp-phase":("--framewarp-auto","--dx12-warp-phase","--dx12-warp-separate"),
    "dx12-framewarp-seed":("--framewarp-auto","--dx12-warp-phase","--dx12-warp-seed"),
    "dx12-framewarp-camera":("--framewarp-auto","--dx12-warp-phase"),
    "dx12-framewarp-trim":("--framewarp-auto","--dx12-trim-proxy"),
    "dx12-framewarp-uma":("--framewarp-auto","--dx12-uma-proxy"),
    "dx12-framewarp-owner":("--framewarp-auto","--dx12-quiet-worker"),
    "dx12-framewarp-timer":("--framewarp-auto","--dx12-quiet-present"),
    "dx12-framewarp-quiet":("--framewarp-auto","--dx12-quiet-worker","--dx12-quiet-present"),
    "dx12-framewarp-eco":("--framewarp-auto",),
    "dx12-framewarp-fit-eco":("--framewarp-auto","--dx12-grid-ring","--dx12-draw-fit"),
    "dx12-framewarp-fit":("--framewarp-auto","--dx12-grid-ring","--dx12-draw-fit"),
    "dx12-framewarp-fence-fit":("--framewarp-auto","--dx12-grid-ring","--dx12-fence-pack","--dx12-draw-fit"),
    "dx12-slip-camera-forecast-auto":("--dx12-grid-ring","--dx12-warp-fill","--dx12-warp-camera","--dx12-warp-early","--dx12-warp-adaptive","--dx12-warp-forecast","--soc-governor"),
    "dx12-slip-camera-adaptive-auto":("--dx12-grid-ring","--dx12-warp-fill","--dx12-warp-camera","--dx12-warp-early","--dx12-warp-adaptive","--soc-governor"),
    "dx12-slip-camera-early-auto":("--dx12-grid-ring","--dx12-warp-fill","--dx12-warp-camera","--dx12-warp-early","--soc-governor"),
    "dx12-slip-camera-auto":("--dx12-grid-ring","--dx12-warp-fill","--dx12-warp-camera","--soc-governor"),
    "dx12-slip-camera-shadow":("--dx12-grid-ring","--dx12-warp-shadow","--dx12-warp-camera"),
    "dx12-slip-uma":("--dx12-grid-ring","--dx12-warp-fill","--soc-governor","--dx12-uma-proxy"),
    "dx12-slip-shadow":("--dx12-grid-ring","--dx12-warp-shadow"),
    "dx12-slip-fill":("--dx12-grid-ring","--dx12-warp-fill"),
    "dx12-slip-auto":("--dx12-grid-ring","--dx12-warp-fill","--soc-governor"),
    "dx12-uma":("--dx12-uma-proxy",),
    "dx12-ring":("--dx12-grid-ring",),
    "dx12-fence":("--dx12-grid-ring","--dx12-fence-pack"),
    "dx12-fit":("--dx12-grid-ring","--dx12-draw-fit"),
    "dx12-fence-fit":("--dx12-grid-ring","--dx12-fence-pack","--dx12-draw-fit"),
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
DX12_TRIALS["dx12-slip-camera-reserve-auto"]=(*DX12_TRIALS["dx12-slip-camera-forecast-auto"],"--dx12-warp-reserve")
DX12_TRIALS["dx12-slip-camera-ground-auto"]=(*DX12_TRIALS["dx12-slip-camera-reserve-auto"],"--ground-effect")
DX12_TRIALS["dx12-slip-camera-cubic-auto"]=(*DX12_TRIALS["dx12-slip-camera-ground-auto"],"--dx12-warp-cubic")
DX12_TRIALS["dx12-slip-camera-clock-auto"]=(*DX12_TRIALS["dx12-slip-camera-ground-auto"],"--ground-clock")
# The harness applies the same 250 us FastRPC control as other -eco trials.
DX12_TRIALS["dx12-slip-camera-clock-eco"]=DX12_TRIALS["dx12-slip-camera-clock-auto"]
DX12_TRIALS["dx12-slip-camera-fresh-eco"]=(*DX12_TRIALS["dx12-slip-camera-clock-eco"],"--ground-fresh")
DX12_TRIALS["dx12-slip-camera-recover-eco"]=(*DX12_TRIALS["dx12-slip-camera-fresh-eco"],"--ground-recover")
DX12_TRIALS["dx12-slip-camera-lab-eco"]=DX12_TRIALS["dx12-slip-camera-recover-eco"]
FILL_PHASES=("lead","edge","hold","fence")
DX12_TRIALS["dx12-framewarp-lab-base"]=DX12_TRIALS["dx12-framewarp"]
for _phase in FILL_PHASES[3:]:
    DX12_TRIALS[f"dx12-framewarp-lab-{_phase}"]=("--framewarp-auto",f"--lab-phase-{_phase}")
for _phase in FILL_PHASES[:3]:
    DX12_TRIALS[f"dx12-slip-camera-lab-{_phase}-eco"]=(*DX12_TRIALS["dx12-slip-camera-lab-eco"],f"--lab-phase-{_phase}")
DX12_TRIALS["dx12-slip-camera-lab-join-eco"]=(*DX12_TRIALS["dx12-slip-camera-lab-eco"],"--lab-draw-join")
DX12_TRIALS["dx12-slip-camera-lab-high-eco"]=(*DX12_TRIALS["dx12-slip-camera-lab-eco"],"--lab-proxy-high")
DX12_TRIALS["dx12-slip-camera-recover-irq"]=(*DX12_TRIALS["dx12-slip-camera-recover-eco"],
    "--rpc-polling-us","0","--rpc-polling-pass2-us","0")
for _pickup in ("eco","irq"):
    DX12_TRIALS[f"dx12-slip-camera-room-{_pickup}"]=(*DX12_TRIALS[f"dx12-slip-camera-recover-{_pickup}"],"--ground-room")
DX12_TRIALS["dx12-slip-camera-room-uma-eco"]=(*DX12_TRIALS["dx12-slip-camera-room-eco"],"--dx12-uma-proxy")
DX12_TRIALS["dx12-slip-camera-advance-eco"]=(*DX12_TRIALS["dx12-slip-camera-room-uma-eco"],"--ground-advance")
DX12_TRIALS["dx12-slip-camera-guard-eco"]=(*DX12_TRIALS["dx12-slip-camera-room-uma-eco"],"--ground-guard")
DX12_TRIALS["dx12-slip-camera-taper-eco"]=(*DX12_TRIALS["dx12-slip-camera-recover-eco"],"--ground-taper")
DX12_TRIALS["dx12-slip-camera-steady-eco"]=(*DX12_TRIALS["dx12-slip-camera-taper-eco"],"--ground-steady")
DX12_TRIALS["dx12-slip-camera-steady-uma-eco"]=(*DX12_TRIALS["dx12-slip-camera-steady-eco"],"--dx12-uma-proxy")
DX12_TRIALS["dx12-slip-camera-coast-eco"]=(*DX12_TRIALS["dx12-slip-camera-recover-eco"],"--ground-coast")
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
    "zero-compute-warp-shadow":("ring","tiled","host","warp-shadow"),
    "zero-compute-warp-fill":("ring","tiled","host","warp-fill"),
    "zero-compute-target-shadow":("ring","tiled","host","warp-shadow","history-target"),
    "zero-compute-target-fill":("ring","tiled","host","warp-fill","history-target"),
    "zero-compute-variable-shadow":("ring","tiled","host","warp-shadow","history-target","variable"),
    "zero-compute-timed-fill":("ring","tiled","host","warp-fill","history-target","variable","warp-time"),
    "zero-compute-precheck-fill":("ring","tiled","host","warp-fill","history-target","variable","warp-precheck"),
    "zero-compute-queue-fill":("ring","tiled","host","warp-fill","history-target","variable","warp-queue"),
    "zero-compute-queue-shadow":("ring","tiled","host","warp-shadow","history-target","variable","warp-queue"),
    "zero-compute-variable-fill":("ring","tiled","host","warp-fill","history-target","variable"),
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
MOTION_POLICIES=("observe","gate","idle","consensus-observe","consensus","coordinated")
for suffix in MOTION_POLICIES:
    WGC_TRIALS[f"zero-compute-motion-{suffix}-fill"]=(*WGC_TRIALS["zero-compute-precheck-fill"],"motion-"+suffix)
WGC_TRIALS["zero-compute-motion-coordinated-patch-fill"]=(*WGC_TRIALS["zero-compute-motion-coordinated-fill"],"warp-patch")
for suffix in ("precheck","motion-consensus","motion-coordinated","motion-coordinated-patch"):
    WGC_TRIALS[f"zero-compute-{suffix}-stages-fill"]=(*WGC_TRIALS[f"zero-compute-{suffix}-fill"],"warp-stages")
DRAW_POLICIES=("observe","gate","budget-observe","budget-gate")
for suffix in DRAW_POLICIES:
    for markers in ("","-stages"):
        WGC_TRIALS[f"zero-compute-draw-{suffix}{markers}-fill"]=(
            *WGC_TRIALS[f"zero-compute-motion-coordinated{markers}-fill"],"warp-draw-"+suffix)
for suffix in ("motion-coordinated","draw-budget-observe","draw-budget-gate"):
    WGC_TRIALS[f"zero-compute-{suffix}-support-fill"]=(
        *WGC_TRIALS[f"zero-compute-{suffix}-stages-fill"],"warp-support")
WGC_TRIALS["zero-compute-capture-guide-fill"]=(
    *WGC_TRIALS["zero-compute-motion-coordinated-support-fill"],"warp-capture")
WGC_TRIALS["zero-compute-field-fill"]=(
    *WGC_TRIALS["zero-compute-capture-guide-fill"],"warp-field")
for policy in ("smart","lazy","compare","adaptive","cubic","box"):
    WGC_TRIALS[f"zero-compute-field-{policy}-fill"]=(
        *WGC_TRIALS["zero-compute-field-fill"],"field-"+policy)
for policy in ("compare","cubic"):
    WGC_TRIALS[f"zero-compute-field-adaptive-{policy}-fill"]=(
        *WGC_TRIALS["zero-compute-field-adaptive-fill"],"field-"+policy)
WGC_TRIALS["zero-compute-field-combined-fill"]=(
    *WGC_TRIALS["zero-compute-field-adaptive-cubic-fill"],"field-box")
for variant in ("field-combined","field-adaptive"):
    mode=f"zero-compute-{variant}-fill"
    WGC_TRIALS[mode+"-eco"]=WGC_TRIALS[mode]
for source in ("field","capture-guide"):
    WGC_TRIALS[f"zero-compute-{source}-latest-fill"]=(
        *WGC_TRIALS[f"zero-compute-{source}-fill"],"latest-ready")
WGC_TRIALS["zero-compute-camera-guide-fill"]=(
    *WGC_TRIALS["zero-compute-capture-guide-fill"],"warp-guided")
WGC_TRIALS["zero-compute-hierarchy-shadow-fill"]=(
    *WGC_TRIALS["zero-compute-motion-coordinated-support-fill"],"warp-hierarchy-shadow")
WGC_TRIALS["zero-compute-pair-shadow-fill"]=(
    *WGC_TRIALS["zero-compute-hierarchy-shadow-fill"],"warp-pair")
PROBE_POLICIES=("observe","gate","adaptive","early","early-observe")
for suffix in PROBE_POLICIES:
    for markers in ("","-stages"):
        WGC_TRIALS[f"zero-compute-probe-{suffix}{markers}-fill"]=(
            *WGC_TRIALS[f"zero-compute-motion-coordinated{markers}-fill"],"warp-probe-"+suffix)
WGC_TRIALS["zero-compute-precheck-fill-eco"]=WGC_TRIALS["zero-compute-precheck-fill"]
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
    expected=1 if "warp-shadow" in flags else 2 if "warp-fill" in flags else 0
    if session.get("vk_warp",0)!=expected:
        raise ValueError("Wrong framewarp mode")
    dual="history-target" in flags
    queue=3 if "warp-precheck" in flags else 2 if "warp-queue" in flags else 1 if "warp-time" in flags else 0
    predict=next((i for i,k in enumerate(MOTION_POLICIES,1) if "motion-"+k in flags),0)
    probe=next((i for i,k in enumerate(PROBE_POLICIES,1) if "warp-probe-"+k in flags),0)
    draw=next((i for i,k in enumerate(DRAW_POLICIES,1) if "warp-draw-"+k in flags),0)
    if session.get("vk_warp_draw",0)!=draw:
        raise ValueError("Wrong Framewarp real draw policy")
    if session.get("vk_warp_probe",0)!=probe:
        raise ValueError("Wrong Framewarp queue probe")
    if session.get("vk_warp_patch",False)!=("warp-patch" in flags):
        raise ValueError("Wrong Framewarp matching shader")
    if session.get("vk_latest_ready",False)!=("latest-ready" in flags):
        raise ValueError("Wrong Vulkan present mode")
    for policy in ("smart","lazy","compare","adaptive","cubic","box"):
        if session.get("vk_field_"+policy,False)!=(("field-"+policy) in flags):
            raise ValueError("Wrong regional field policy")
    if session.get("vk_warp_field",False)!=("warp-field" in flags):
        raise ValueError("Wrong regional matching path")
    if session.get("vk_warp_capture",False)!=("warp-capture" in flags):
        raise ValueError("Wrong Framewarp guide source")
    if session.get("vk_warp_guided",False)!=("warp-guided" in flags):
        raise ValueError("Wrong Framewarp camera guidance")
    if session.get("vk_warp_pair",False)!=("warp-pair" in flags):
        raise ValueError("Wrong Framewarp paired diagnostics")
    if session.get("vk_warp_hierarchy",False)!=("warp-hierarchy-shadow" in flags):
        raise ValueError("Wrong Framewarp hierarchy mode")
    if session.get("vk_warp_support",False)!=("warp-support" in flags):
        raise ValueError("Wrong Framewarp support diagnostics")
    if session.get("vk_warp_stages",False)!=("warp-stages" in flags):
        raise ValueError("Wrong Framewarp stage profiling mode")
    if session.get("vk_warp_predict",0)!=predict:
        raise ValueError("Wrong motion admission policy")
    if session.get("vk_warp_queue",0)!=queue:
        raise ValueError("Wrong Framewarp queue policy")
    if session.get("vk_variable",False)!=("variable" in flags):
        raise ValueError("Wrong Framewarp cadence")
    if session.get("vk_history_target",False)!=dual:
        raise ValueError("Wrong history attachment route")
    if expected:
        w=session["hybrid"]["vk_warp"]
        draws=w.get("history_draws",0)
        fields=w.get("capture_fields",0)
        deferred=w.get("field_deferred",0)
        chances=w.get("field_chances",fields)
        attempts=w.get("starts",0)
        if (not 0<=fields<=chances<=draws or not 0<=deferred<=attempts or
                (chances and "warp-field" not in flags) or ("field-lazy" in flags and fields) or
                ("warp-field" in flags and not attempts<=fields+deferred<=chances) or
                (not {"field-lazy","field-smart"}.intersection(flags) and (deferred or fields!=chances))):
            raise ValueError("Invalid capture field count")
        if w.get("capture_guides",0)!=(draws if "warp-capture" in flags else 0):
            raise ValueError("Capture guide count disagrees with enhanced history")
        if (w.get("motion_cooldown",0)<0 or (predict!=6 and w.get("motion_cooldown",0))
                or (predict not in (3,6) and w.get("idle_history",0))):
            raise ValueError("Wrong Framewarp history suppression")
        if ("warp-stages" in flags and len(w.get("stages",[]))!=len(w["timing"])) or (
                "warp-stages" not in flags and w.get("stages")):
            raise ValueError("Inconsistent Framewarp stage accounting")
        if ((w["copies"] if dual else draws) or draws+w["copies"]+w["skipped"]!=session["hybrid"]["vulkan_frames"]
                or not 0<=w.get("history_checks",0)<=draws):
            raise ValueError("Inconsistent framewarp history accounting")
        if queue==3:
            if not (0<=w.get("avoided",-1)<=w.get("prechecks",-1)<=w["starts"]
                    and 0<=w.get("audits",-1)<=len(w["predictions"])
                    and w["prechecks"]<=len(w["timing"])
                    and w["avoided"]+w["audits"]<=w["prechecks"]):
                raise ValueError("Incomplete Framewarp precheck accounting")
        if "variable" in flags:
            gates=w.get("gates",{})
            reasons=("clock","cadence","jitter","arrival","delay","fence","warmup","cooldown")
            if (any(gates.get(k,-1)<0 for k in reasons) or sum(gates[k] for k in reasons)+w.get("idle_history",0)+w.get("motion_cooldown",0)!=w["skipped"]
                    or len(w.get("plan",[]))!=w.get("starts") or len(w["predictions"])>w["starts"]):
                raise ValueError("Incomplete variable Framewarp accounting")
            for current,prior,gap,lead,target in w["plan"]:
                if not (0<current<=65 and prior>0 and max(prior,current)<=2*min(prior,current)+.25
                        and gap>0 and 0<lead<=1
                        and math.isclose(current*lead,target,abs_tol=1e-4)):
                    raise ValueError("Invalid variable Framewarp timing")
        if expected==1 and any(row[4] or row[5] for row in w["predictions"]):
            raise ValueError("Shadow presented a prediction")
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

def randomized_blocks(modes,seed):
    """Two blocks of three, each schedule in two positions, no adjacent repeats."""
    import random
    if len(modes)!=3 or len(set(modes))!=3:
        raise ValueError("Randomized comparison needs three distinct schedules")
    first=random.Random(seed).sample(list(modes),3)
    return [first,first[1:]+first[:1]]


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
