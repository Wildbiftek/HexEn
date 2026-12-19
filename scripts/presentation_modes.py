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
