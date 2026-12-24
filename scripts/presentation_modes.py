"""Common capture and presentation controls for synthetic and foreground tests."""

# (readback slots, waitable swap chain frame limit)
MODES = {
    "immediate": ("0", 0),
    "single": ("1", 0),
    "ring": ("2", 0),
    "guarded": ("auto", 0),
    "paced": ("0", 1),
    "guarded1": ("auto", 1),
    "guarded2": ("auto", 2),
    "pool1": ("auto", 2),
    "budget1": ("auto", 2),
    "budget36": ("auto", 2),
    "stall1": ("auto", 2),
    "stall2": ("auto", 2),
    "overlap8": ("auto", 2),
    "overlap2": ("auto", 2),
    "catchup2": ("auto", 2),
    "wake2": ("auto", 2),
    "service2": ("auto", 2),
    "qos2": ("auto", 2),
    "mailbox2": ("auto", 2),
    "adapt2": ("auto", 2),
    "qos_adapt2": ("auto", 2),
    "qos_mailbox2": ("auto", 2),
    "adapt_mailbox2": ("auto", 2),
    "phase1_2": ("auto", 2),
    "watch2": ("auto", 2),
    "fresh_watch2": ("auto", 2),
    "fresh2": ("auto", 2),
    "join2": ("auto", 2),
    "join_watch2": ("auto", 2),
    "flow2": ("auto", 2),
    "flow_watch2": ("auto", 2),
    "meter2": ("auto", 2),
    "split2": ("auto", 2),
    "eco2": ("auto", 2),
    "isolated2": ("auto", 2),
    "priority2": ("auto", 2),
    "yield2": ("auto", 2),
    "handoff2": ("auto", 2),
    "handoff_probe2": ("auto", 2),
    "safe_handoff2": ("auto", 2),
    "split_handoff2": ("auto", 2),
    "slot_handoff2": ("auto", 2),
    "priority_probe2": ("auto", 2),
    "tail2": ("auto", 2),
    "copy2": ("auto", 2),
    "stall_queue1": ("auto", 1),
    "stall_late": ("auto", "late"),
    "window": ("auto", 2),
    "strips2": ("auto", 2),
    "stall32": ("auto", 2),
    "stall40": ("auto", 2),
    "fixed1": ("1", 2),
    "fixed2": ("1", 2),
    "trace1": ("1", 2),
    "trace2": ("1", 2),
    "late1": ("auto", "late"),
    "system1": ("auto", 2),
    "double1": ("2", 2),
    "pool3": ("auto", 2),
    "system": ("auto", 2),
    "late": ("auto", "late"),
    "whole": ("auto", 2),
    "refresh": ("auto", 2),
    "whole_refresh": ("auto", 2),
    "gap24": ("auto", 2),
    "budget24": ("auto", 2),
    "redraw_only": ("auto", 2),
    "gap32": ("auto", 2),
}

GATES = {"marker":0,"upload8":8,"upload16":16,"upload32":32,"pressure32":32,"present32":32,
         "backoff32":32,"guard32":32,"rescue32":32,"hybrid32":32,"probe32":32,"release32":32,
         "load32":32,"load_hold32":32,"load48":32}
LOAD_MODES = {"load32","load_hold32","load48"}
BACKOFF = {"backoff32","guard32","rescue32","hybrid32","probe32","release32"} | LOAD_MODES
MODES.update({name: ("auto", 2) for name in GATES})
PROBED = {"meter2","split2","eco2","priority_probe2","handoff_probe2"}
HANDOFF = {"handoff2","handoff_probe2","safe_handoff2","split_handoff2","slot_handoff2"}
SLOT_PROBES = {"watch2","fresh_watch2","join_watch2","flow_watch2"}
FLOW = {"flow2","flow_watch2"}
PHASE1_QOS = {"qos2", "qos_adapt2", "qos_mailbox2", "phase1_2"}
PHASE1_MAILBOX = {"mailbox2", "qos_mailbox2", "adapt_mailbox2", "phase1_2"}
PHASE1_ADAPT = {"adapt2", "qos_adapt2", "adapt_mailbox2", "phase1_2"}
PHASE1 = PHASE1_QOS | PHASE1_MAILBOX | PHASE1_ADAPT
SERVICE = {"service2","tail2","copy2","isolated2","priority2","yield2","fresh2","join2"} | PROBED | HANDOFF | SLOT_PROBES | FLOW | PHASE1
WAKE = {"wake2"} | SERVICE
OVERLAP = {"overlap8":8,"overlap2":2,"catchup2":2,**dict.fromkeys(WAKE,2)}
STALLS = {**dict.fromkeys(GATES,36),**dict.fromkeys(OVERLAP,36),"stall1":36,"stall2":36,"strips2":36,"stall32":32,"stall40":40,
          "stall_queue1":36,"stall_late":36,"window":36,"redraw_only":36}
GAPS = {"gap24":24,"gap32":32,"budget24":24,"budget1":24,"budget36":36,**STALLS}
BUFFERS = {"pool1":1,"pool3":3,"double1":1,"late1":1,"system1":1,"fixed1":1,"trace1":1,
           "budget1":1,"budget36":1,"stall1":1}

def readback_args(arm, profile=False):
    args = ["--readback-profile"] if profile else []
    if arm in ("trace1","trace2"):
        if profile:
            raise ValueError("Use queue tracing separately from GPU timestamps")
        args.append("--readback-trace")
    if arm in BUFFERS:
        args.extend(["--wgc-buffers",str(BUFFERS[arm])])
    if arm in ("system","system1"):
        args.extend(["--wgc-interval","system"])
    if arm in ("whole", "whole_refresh"):
        args.append("--readback-whole")
    if arm in ("refresh", "whole_refresh"):
        args.append("--readback-refresh")
    if arm == "strips2":
        args.append("--balance-compose")
    if arm == "window":
        args.append("--refresh-window")
    if arm == "redraw_only":
        args.append("--redraw-only")
    if arm in OVERLAP:
        args.append("--admission-overlap-"+str(OVERLAP[arm]))
    if arm=="catchup2":
        args.append("--catchup-redraw")
    if arm in WAKE:
        args.append("--cooldown-wake")
    if arm in SERVICE:
        args.append("--service-budget")
    if arm in SLOT_PROBES:
        args.append("--slot-probe")
    if arm in FLOW:
        args.append("--overlap-inference")
    if arm in PHASE1_QOS:
        args.append("--display-qos")
    if arm in PHASE1_MAILBOX:
        args.append("--present-mailbox")
    if arm in PHASE1_ADAPT:
        args.append("--adaptive-stall")
    if arm in ("fresh2","fresh_watch2","join2","join_watch2"):
        args.append("--fresh-first")
    if arm in ("join2","join_watch2"):
        args.append("--join-after-redraw")
    if arm in PROBED:
        args.append("--completion-probe")
    if arm in ("split2","isolated2","priority2","priority_probe2","yield2","split_handoff2","slot_handoff2"):
        args.append("--split-present")
    if arm=="yield2":
        args.append("--yield-present")
    if arm in HANDOFF:
        args.append("--copy-handoff")
    if arm=="safe_handoff2":
        args.append("--guard-handoff")
    if arm=="slot_handoff2":
        args.append("--slot-redraw")
    if arm in ("priority2","priority_probe2"):
        args.append("--capture-priority")
    if arm=="eco2":
        args.append("--power-redraw")
    if arm=="tail2":
        args.append("--balance-tail")
    if arm=="copy2":
        args.append("--prefer-copy")
    if arm in GATES:
        args.extend(["--capture-gate-ms",str(GATES[arm])])
        if arm=="pressure32" or arm in BACKOFF:
            args.append("--gate-pressure")
        if arm in BACKOFF:
            args.append("--gate-backoff")
        if arm in LOAD_MODES:
            args.append("--gate-load")
        if arm=="load_hold32":
            args.append("--gate-load-hold")
        if arm=="load48":
            args.append("--gate-load-extend")
        if arm=="guard32":
            args.append("--gate-guard")
        if arm in ("rescue32","probe32","release32"):
            args.append("--gate-rescue")
        if arm=="release32":
            args.append("--gate-release")
        if arm=="probe32":
            args.append("--gate-probe")
        if arm=="hybrid32":
            args.append("--gate-hybrid")
        if arm=="present32":
            args.append("--gate-after-present")
    if arm in GAPS and STALLS.get(arm)!=36:
        args.extend(["--readback-refresh-ms",str(GAPS[arm])])
    if arm in STALLS:
        args.append("--readback-stall")
    if arm in ("budget24","budget1","budget36"):
        args.append("--readback-budget")
    return args


RENDERER_TRIALS = {arm: ["--presentation", arm.split("-")[0], *flags]
                   for arm, flags in (("dx11", []), ("dx12", ["--dx12-reference"]), ("dx12-split", ["--proxy-split"]),
                                      ("dx11-wake", ["--proxy-wake"]), ("dx12-wake", ["--proxy-wake"]))}
RENDERER_TRIALS["dx12-direct"] = ["--presentation", "dx12", "--direct-wgc"]
RENDERER_TRIALS["dx12-direct-split"] = [*RENDERER_TRIALS["dx12-direct"], "--proxy-split"]
RENDERER_TRIALS["dx12-direct-one"] = [*RENDERER_TRIALS["dx12-direct"], "--readback-stall", "--present-queue", "1"]
RENDERER_TRIALS["dx12-direct-wake"] = [*RENDERER_TRIALS["dx12-direct"], "--proxy-wake"]
RENDERER_TRIALS["dx12-direct-high"] = [*RENDERER_TRIALS["dx12-direct"], "--dx12-high"]
RENDERER_TRIALS["dx12-high"] = [*RENDERER_TRIALS["dx12"], "--dx12-high"]
RENDERER_TRIALS["dx12-direct-pool1"] = [*RENDERER_TRIALS["dx12-direct"], "--wgc-buffers", "1"]
RENDERER_TRIALS["dx12-direct-pool1-wake"] = [*RENDERER_TRIALS["dx12-direct-pool1"], "--proxy-wake"]
RENDERER_TRIALS["dx12-direct-high-wake"] = [*RENDERER_TRIALS["dx12-direct-high"], "--proxy-wake"]
for _route in ("dx12", "dx12-direct"):
    for _trial,_flags in (("clock",[]), ("clock-wake",["--proxy-wake"]),
                          ("stage",["--proxy-stage"]),
                          ("prime",["--proxy-prime"]), ("prime-split",["--proxy-prime","--proxy-split"])):
        RENDERER_TRIALS[f"{_route}-{_trial}"]=[*RENDERER_TRIALS[_route],"--capture-clock",*_flags]
    for _policy in ("paced", "rush"):
        RENDERER_TRIALS[f"{_route}-{_policy}"] = [*RENDERER_TRIALS[_route], f"--dx12-{_policy}"]


PASSTHROUGH = {"blit":"blits", "draw":"plain_draws", "proxy":"proxy_only"}


def passthrough_control(arm):
    return next((field for tag,field in PASSTHROUGH.items() if tag in arm.split("-")),None) if arm in RENDERER_TRIALS else None


for _tag in ("", "-blit", "-draw", "-proxy"):
    for _suffix in ("", "-isolated", "-isolated-high"):
        _flags = (["--dx12-"+_tag[1:]] if _tag else [])
        if _suffix:
            _flags.append("--dx12-isolate")
        if _suffix.endswith("-high"):
            _flags.append("--dx12-high")
        RENDERER_TRIALS["dx12-direct-clock"+_tag+_suffix] = [
            *RENDERER_TRIALS["dx12-direct"], "--capture-clock", *_flags]


RENDERER_TRIALS["dx12-direct-clock-hwnd"] = [*RENDERER_TRIALS["dx12-direct-clock"], "--dx12-hwnd"]
for _variant in ("split","compute","adaptive","backoff","predict","overlap"):
    RENDERER_TRIALS["dx12-direct-clock-"+_variant] = [
        *RENDERER_TRIALS["dx12-direct-clock"], "--proxy-split" if _variant=="split" else "--dx12-"+_variant]

for _variant,_extra in (("phase",["--refresh-lock"]),("adaptive-final",["--dx12-adaptive-final"]),
                        ("qos",["--display-qos"]),("thermal",["--thermal-cadence"]),
                        ("final",["--dx12-final-shader"]),("pack",["--dx12-pack"]),("resolve",["--dx12-resolve"]),("fixed",["--dx12-fixed"]),
                        ("area",["--dx12-area-proxy"]),("4tap",["--no-dx12-area-proxy"]),("wide8",["--dx12-wide-refine"]),("area-wide8",["--dx12-area-proxy","--dx12-wide-refine"]),
                        ("one",["--readback-stall","--present-queue","1"]),
                        ("isolated-high",["--dx12-isolate","--dx12-high"])):
    RENDERER_TRIALS["dx12-direct-clock-"+_variant+"-overlap"] = [
        *RENDERER_TRIALS["dx12-direct-clock-overlap"], *_extra]

for _base in ("dx12-direct-clock", "dx12-direct-clock-isolated"):
    for _tail, _options in (("-above", ["--dx12-above"]),
                            ("-zero", ["--opaque-immediate"]),
                            ("-one", ["--readback-stall", "--present-queue", "1"]),
                            ("-zero-one", ["--opaque-immediate", "--readback-stall", "--present-queue", "1"])):
        RENDERER_TRIALS[_base+_tail] = [*RENDERER_TRIALS[_base], *_options]


RETIRED_RENDERERS = frozenset({
    "dx12-direct-clock-resolve-overlap",
    "dx12-direct-clock-final-overlap",
})


def check_retired_renderers(parser, arms, include_retired):
    if not include_retired and RETIRED_RENDERERS.intersection(arms or ()):
        parser.error("Full compute resolve and forced final draw are retired. "
                     "Add --include-retired only to reproduce historical comparisons.")


def verify_final_draw(h, adaptive):
    """Legacy fixed trials predate telemetry. Adaptive trials must prove routing."""
    if not adaptive and "final_draw" not in h:
        return
    draw = h.get("final_draw")
    fields = ("standard", "specialized", "entries", "exits")
    if not isinstance(draw, dict) or any(type(draw.get(k)) is not int or draw[k] < 0 for k in fields):
        raise ValueError("Missing or invalid final draw counters")
    if (not 0 < draw["standard"] + draw["specialized"] <= h["frames"]
            or draw["exits"] > draw["entries"]
            or (not adaptive and (draw["standard"] or draw["entries"]))
            or (adaptive and draw["specialized"] and not draw["entries"])):
        raise ValueError("Inconsistent final draw counters")


def verify_renderer(info, arm):
    h = info["hybrid"]
    backend = arm.split("-")[0]
    # A queue timeout is a measured failure. Keep the slow run in the
    # comparison, flag it in the summary and never retry it as a focus loss.
    gate = info["live_stages_ms"]["admission"]
    depth = 1 if arm.endswith(("-one","-one-overlap")) else 2
    buffers = 1 if "-pool1" in arm else 2
    if info["live_stages_ms"].get("capture_buffers",2)!=buffers or info.get("wgc_buffers",2)!=buffers:
        raise ValueError("Unexpected WGC pool depth")
    immediate = "-zero" in arm
    if not (info["present_queue"] == depth and gate["attached"] and info["present_sync_interval"] == int(not immediate) and
            bool(info.get("opaque_immediate")) == immediate and not info.get("opaque_flush")):
        raise ValueError("Wrong renderer queue")
    direct = "-direct" in arm
    isolated = "-isolated" in arm
    if info.get("gpu_above",False) != arm.endswith("-above"):
        raise ValueError("Unexpected WDDM scheduling class")
    overlap=arm.endswith("-overlap")
    if arm in ("dx12-direct-clock-overlap", "dx12-direct-clock-qos-overlap",
               "dx12-direct-clock-thermal-overlap"):
        for tag, field in (("qos", "display_qos"), ("thermal", "thermal_cadence")):
            if bool(info.get(field, False)) != arm.endswith(f"-{tag}-overlap"):
                raise ValueError(f"Unexpected Overlap {field} setting")
    if arm.endswith("-phase-overlap") and not info.get("refresh_lock"):
        raise ValueError("Requested Phase Lock was not enabled")
    if info.get("all_slot_waits",False)!=overlap:
        raise ValueError("Unexpected slot overlap policy")
    predict=overlap or arm.endswith("-predict")
    backoff=predict or arm.endswith("-backoff")
    adaptive=backoff or arm.endswith("-adaptive")
    if info.get("predictive",False)!=predict or info.get("long_backoff",False)!=backoff:
        raise ValueError("Unexpected admission policy")
    if info.get("final_shader",False)!=arm.endswith("-final-overlap"):
        raise ValueError("Wrong final draw shader")
    if info.get("adaptive_final",False)!=arm.endswith("-adaptive-final-overlap"):
        raise ValueError("Wrong final draw policy")
    expect_area = overlap and not arm.endswith(("-resolve-overlap", "-4tap-overlap"))
    if "dx12_area_proxy" in info:
        if bool(info["dx12_area_proxy"]) != expect_area:
            raise ValueError("Unexpected DX12 area-proxy state")
    elif arm.endswith(("-area-overlap", "-area-wide8-overlap", "-4tap-overlap")):
        raise ValueError("Missing DX12 area-proxy telemetry")
    if bool(info.get("dx12_wide_refine",False))!=arm.endswith(("-wide8-overlap","-area-wide8-overlap")):
        raise ValueError("Unexpected DX12 wide refineMotion state")
    if arm.endswith("-final-overlap"):
        verify_final_draw(h, info.get("adaptive_final", False))
    if info.get("pack_graphics",False)!=arm.endswith("-pack-overlap"):
        raise ValueError("Unexpected graphics submission policy")
    fixed=arm.endswith(("-resolve-overlap","-fixed-overlap"))
    if info.get("resolve_compute",False)!=arm.endswith("-resolve-overlap"):
        raise ValueError("Unexpected reconstruction queue")
    if info.get("adaptive_proxy",False)!=(adaptive and not fixed):
        raise ValueError("Unexpected adaptive proxy mode")
    if adaptive:
        stats=h["balance"]
        if backoff and (stats["max_hold"] not in (0,36,72,144) or
                        not 0<=stats["extensions"]<=gate["timeouts"]):
            raise ValueError("Inconsistent timeout backoff")
        if backoff and not predict and stats["forecasts"]:
            raise ValueError("Unexpected slot forecast")
        if predict and (not stats["forecasts"] or
                not 0<=stats["hits"]<=stats["pressure"]<=stats["forecasts"] or
                not stats["hits"]<=stats["late_slots"]<=stats["forecasts"] or
                not 0<=stats["withheld"]<=gate["timeouts"] or
                not 0<=h["slot_offers"]<=h["slot_prepared"]<=h["slot_wakes"]<=h["slot_checks"]<=stats["forecasts" if overlap else "pressure"]):
            raise ValueError("Inconsistent predictive admission")
        if not fixed and (stats["unavailable"] or stats["graphics"]+stats["compute"]!=h["direct_inputs"] or
                not stats["graphics"] or len(stats["observations"])!=2 or
                any(not 0<=n<=stats[k] for n,k in zip(stats["observations"],("graphics","compute"))) or
                stats["kept"]+stats["rejected"]>stats["trials"] or
                stats.get("timeout_exits",0)>gate["timeouts"]):
            raise ValueError("Incomplete adaptive proxy run")
    if (h.get("isolated_queue",False)!=isolated or
            (isolated and h.get("capture_queue_priority")!=0)):
        raise ValueError("Unexpected 11on12 queue topology")
    control=passthrough_control(arm)
    if any(h.get(field,0)!=(h["frames"] if field==control else 0) for field in PASSTHROUGH.values()):
        raise ValueError("Mixed or missing passthrough draws")
    if control:
        if (h["unedited"]!=h["frames"] or h["mapped"] or h["offers"] or h["gpu_refinements"] or
                h["submitted"]!=(h["frames"] if control=="proxy_only" else 0) or
                info["counters"]["npu_calls"] or info["overall"]["fresh_corrections"] or info["overall"]["qnn_ms_med"]):
            raise ValueError("Unexpected work in passthrough")
    elif h["frames"]<=h["unedited"] or not h["gpu_refinements"]:
        raise ValueError("Missing reconstruction")
    stage = arm.endswith("-stage")
    prime = "-prime" in arm or stage
    clock = prime or "-clock" in arm
    if info.get("proxy_prime",False)!=prime or info.get("capture_clock",False)!=clock:
        raise ValueError("Unexpected capture timing or preparation policy")
    if clock and len(h.get("capture_clock_ms",[])) < .95 * h["frames"]:
        raise ValueError("Missing capture readiness clocks")
    if prime and not (h.get("slot_checks",0)>0 and
                      0<=h["slot_offers"]<=h["slot_prepared"]<=h["slot_wakes"]<=h["slot_checks"]):
        raise ValueError("Missing or inconsistent proxy preparation counters")
    if info.get("proxy_stage",False)!=stage or (stage and
            (h["early_offers"] or not 0<=h["staged_used"]<=h["staged_pairs"]<=h["early_wakes"])):
        raise ValueError("Unexpected staged proxy handoff")
    policy = arm.rsplit("-",1)[-1] if arm.endswith(("-paced","-rush")) else "off"
    counters = h.get("submission", {})
    if info.get("dx12_schedule","off") != policy:
        raise ValueError("Unexpected DX12 submission schedule")
    if policy != "off":
        if (not 0 < counters.get("checks",0) <= h["frames"] or
                not 0 <= counters["pending"] <= counters["checks"] or
                not 0 <= counters["delayed"] + counters["splits"] <= counters["hot"] <= counters["checks"] or
                counters["splits" if policy=="paced" else "delayed"]):
            raise ValueError("Missing or inconsistent submission scheduling")
    if not (h.get("dx12_priority",0) == (100 if "-high" in arm else 0) and
            info.get("direct_wgc", False) == direct and
            (not direct or (h["direct_inputs"] >= h["frames"] and not h["dx12_input_bytes"] and not h["local_copies"])) and
            info["hybrid_early"] == (prime or adaptive or arm.endswith(("-wake", "-split","-compute"))) and
            info.get("split_proxy", False) == (adaptive or arm.endswith(("-split","-compute"))) and
            info.get("compute_proxy", False) == (fixed or arm.endswith("-compute")) and
            info.get("hwnd_flip", False) == arm.endswith("-hwnd") and
            info["presentation"] == backend.upper() and not info["dx12_failed"] and
            h["frames"] >= 20 and not h["cpu_frames"] and
            h["dx12_frames"] == (h["frames"] if backend == "dx12" else 0) and
            info["opaque_frames"] == info["overall"]["overlay_presents_ok"] and not info["opaque_fallbacks"] and
            info["config"]["native_mode"] and info["config"]["hdr_active"] and
            info["capture"]["actual"] == "Window WGC" and info["effect_rate"] == "full"):
        raise ValueError("Renderer comparison fell back or missed reconstruction")


def trial_order(arms, index):
    """Mirror each pair, then rotate by two to spread warm-up and late slowdown."""
    offset = (2 * (index // 2)) % len(arms)
    order = arms[offset:] + arms[:offset]
    return order[::-1] if index % 2 else order


def verify(session, depth, queue, arm=None, profile=False, *, study_timeouts=False):
    stages = session["live_stages_ms"]
    ring = stages["ring"]
    slots = -1 if depth == "auto" else int(depth)
    active = not session["config"]["sync_mode"] and slots != 0
    if (session["readback_depth"] != slots or ring["fallback"]
            or ring["peak"] > (2 if slots == -1 else slots)
            or (ring["consumed"] <= 4 if active else ring["submitted"] != 0)):
        raise ValueError("Requested readback path was not active")
    gate = stages["admission"]
    # Admission studies deliberately measure recovered timeouts. Never allow
    # a missing handle, a different queue or an unrecovered failure.
    recovered = (study_timeouts and arm in {"stall2", *OVERLAP} and
                 gate["fallback"] == gate["timeouts"] == gate.get("recovered", 0))
    if (session["present_queue"] != (-1 if queue == "late" else queue)
            or ((gate["fallback"] or gate["timeouts"]) and not recovered)
            or (queue and (not gate["attached"] or gate["waits"] < 5 or "admission_wait" not in stages))
            or (not queue and (gate["attached"] or gate["waits"]))):
        raise ValueError("Requested presentation path was not active")
    if arm:
        flags=readback_args(arm, profile)
        for flag in ("--completion-probe","--split-present","--power-redraw","--capture-priority",
                     "--yield-present","--copy-handoff","--guard-handoff","--slot-redraw",
                     "--slot-probe","--fresh-first","--join-after-redraw","--overlap-inference",
                     "--display-qos","--present-mailbox","--adaptive-stall"):
            if bool(session.get(flag[2:].replace("-", "_"))) != (flag in flags):
                raise ValueError(f"Unexpected state of {flag}")
        if arm in SLOT_PROBES and len(stages.get("slot_timing",{}).get("rows",[])) < 5:
            raise ValueError("Missing presentation slot samples")
        checks = gate.get("immediate_checks",0)
        if not 0 <= gate.get("immediate_busy",0) <= checks or bool(checks)!=(arm in FLOW):
            raise ValueError("Invalid immediate presentation checks")
        if arm in FLOW and (gate.get("joins") or session.get("async_handoff",{}).get("elastic_sync_attempts")):
            raise ValueError("Unexpected inference wait")
        if not 0 <= gate.get("join_hits",0) <= gate.get("joins",0) or (
                gate.get("joins",0) and "--join-after-redraw" not in flags):
            raise ValueError("Invalid post-redraw join counters")
        if not 0 <= ring.get("handoffs",0) <= (ring["submitted"] if "--copy-handoff" in flags else 0):
            raise ValueError("Unexpected copy handoffs")
        if arm in PROBED and len(stages.get("completion_probe",{}).get("events",[])) < 5:
            raise ValueError("Missing completion samples")
        if session.get("admission_budget",0)!=OVERLAP.get(arm,0):
            raise ValueError("Incorrect presentation admission budget")
        if bool(session.get("catchup_redraw")) != (arm=="catchup2"):
            raise ValueError("Incorrect catch-up redraw policy")
        if bool(session.get("cooldown_wake")) != (arm in WAKE):
            raise ValueError("Incorrect cooldown wake policy")
        if bool(session.get("service_budget")) != (arm in SERVICE) or bool(session.get("balance_tail")) != (arm=="tail2"):
            raise ValueError("Incorrect post-redraw policy")
        if bool(session.get("prefer_copy")) != (arm=="copy2"):
            raise ValueError("Incorrect pending copy policy")
        if session.get("gate_ms",-1)!=GATES.get(arm,-1) or ring.get("gate_failures"):
            raise ValueError("Incorrect capture gate")
        if bool(session.get("gate_pressure")) != ("--gate-pressure" in flags):
            raise ValueError("Unexpected pressure policy")
        if bool(session.get("redraw_only")) != (arm=="redraw_only"):
            raise ValueError("Unexpected independent redraw policy")
        if arm=="redraw_only" and (ring.get("gate_issued") or ring.get("gate_waits")):
            raise ValueError("Unexpected upload marker in redraw-only run")
        if bool(session.get("gate_backoff")) != ("--gate-backoff" in flags):
            raise ValueError("Unexpected capture backoff")
        if bool(session.get("gate_guard")) != (arm=="guard32"):
            raise ValueError("Unexpected capture guard")
        if arm=="guard32" and not ring.get("gate_clipped"):
            raise ValueError("Capture guard was inactive")
        if bool(session.get("gate_probe")) != (arm=="probe32"):
            raise ValueError("Unexpected redraw study policy")
        if bool(session.get("gate_release")) != (arm=="release32"):
            raise ValueError("Unexpected recovery release policy")
        if bool(session.get("gate_rescue")) != (arm in ("rescue32","probe32","release32")):
            raise ValueError("Unexpected late redraw policy")
        if bool(session.get("gate_hybrid")) != (arm=="hybrid32"):
            raise ValueError("Unexpected hybrid gate policy")
        if bool(session.get("gate_load")) != (arm in LOAD_MODES):
            raise ValueError("Unexpected sustained load policy")
        if bool(session.get("gate_load_hold")) != (arm=="load_hold32"):
            raise ValueError("Unexpected severe stall recovery")
        if bool(session.get("gate_load_extend")) != (arm=="load48"):
            raise ValueError("Unexpected heavy-load redraw deadline")
        if bool(session.get("gate_after_present")) != (arm=="present32"):
            raise ValueError("Unexpected capture gate placement")
        if arm in GATES:
            if "request_to_map" not in stages or "request_age" not in stages:
                raise ValueError("No capture timing samples")
            if arm in LOAD_MODES:
                # An entire session can be too congested to issue a marker.
                n=ring.get("load_samples",0)
                if (n<24 or ring["load_moderate"]+ring["load_heavy"]>n or
                        (ring["gate_issued"] and not ring["load_moderate"]) or
                        ring["gate_waits"] and not ring["gate_issued"]):
                    raise ValueError("Inconsistent load accounting")
            elif bool(ring.get("gate_waits")) != bool(GATES[arm]) or not ring.get("gate_issued"):
                raise ValueError("No capture gate samples")
            expected = session["overall"]["overlay_presents_ok"] - session["overall"]["suppressed_edits"]
            if (stages["request_to_map"]["n"] != stages["samples"] or expected < 5
                    or stages["request_age"]["n"] != expected):
                raise ValueError("Capture timing does not cover the complete run")
        if bool(session.get("refresh_window")) != ("--refresh-window" in flags):
            raise ValueError("Unexpected refresh window")
        if bool(session.get("balance_compose")) != (arm == "strips2"):
            raise ValueError("Unexpected composition scheduling")
        if arm == "strips2" and not session.get("effective_share_cpu"):
            raise ValueError("Balanced composition requires Share CPU")
        if bool(session.get("refresh_stall"))!=("--readback-stall" in flags):
            raise ValueError("Unexpected stall scheduling")
        if arm in STALLS:
            flags.append("--readback-budget")
            if queue != "late" and ring.get("refreshes",0)>4 and not ring.get("deferred_admissions"):
                raise ValueError("No deferred admission after stalled readback")
        trace="--readback-trace" in flags
        if bool(session.get("readback_trace"))!=trace or ring.get("trace_failures"):
            raise ValueError("Unexpected or failed readback trace")
        if trace and len(stages.get("queue_trace",{}).get("rows",[]))<20:
            raise ValueError("Insufficient queue timing samples")
        buffers=BUFFERS.get(arm,2)
        actual=stages.get("capture_buffers",0)
        if (session.get("wgc_buffers",2)!=buffers or
                ((buffers!=2 or actual) and actual!=buffers)):
            raise ValueError("Requested WGC frame pool was not active")
        if arm in ("system","system1") and (session.get("wgc_interval_policy")!=0 or
                stages.get("interval_after",-1)<=0 or stages["interval_after"]!=stages.get("interval_before")):
            raise ValueError("System WGC interval was not active")
        if session.get("refresh_after_ms",0)!=GAPS.get(arm,0):
            raise ValueError("Unexpected refresh delay")
        if arm in GAPS:
            flags.append("--readback-refresh")
        for flag in ("--readback-profile", "--readback-whole", "--readback-refresh", "--readback-budget"):
            if bool(session.get(flag[2:].replace("-", "_"))) != (flag in flags):
                raise ValueError(f"Unexpected state of {flag}")
        if "--readback-whole" in flags and not ring.get("whole_copies"):
            raise ValueError("Full-surface copy was ineligible for this capture")
        if ring.get("proxy_mismatches") or (profile and ring.get("proxy_checks",0)!=ring.get("proxy_reuses",0)):
            raise ValueError("Retained image failed the proxy comparison")
