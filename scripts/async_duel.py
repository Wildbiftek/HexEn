"""Run the actual Async player with generated or foreground content, saving numeric telemetry only."""
import argparse
from contextlib import contextmanager, nullcontext
import ctypes
import hashlib
import json
import subprocess
import time
from scripts.async_vulkan import ROOT, PLAYER, OUT
from scripts import fidelity_control as fc
from scripts.pace_dx11 import fixture, graphics_producer, graphics_window
from scripts.pace_game import power_samples, save_energy, foreground, focused_target
from scripts.qnn_game_trace import GameTrace, build_client
from scripts.motion_shadow import SHADOW_MODES, shadow_stats
from scripts.async_schedules import (camera_stats, FILL_PHASES, duel_jobs, randomized_blocks, DX12_MODES, DX12_TRIALS, BRIDGE, WGC_TRIALS, PRESENT_MODES, PACK_MODES, INPUT_LANES, ZERO_GPU, ON12_MODES, THREE_BUFFERS, ZERO_MODES, CAPTURE_AHEAD, CAPTURE_MODES, CADENCE_MODES, LATE_MODES, PACING_MODES, BATCH_MODES, CLOCK_MODES, TRIM_MODES,
                                     check_cadence, pacing_stats)

COOP_TRIALS={
    "cap5":("--align-cap-ms","5.0"),
    "idskip":("--identity-align-skip",),
    "uma":("--dx12-uma-proxy",),
    "ring":("--dx12-grid-ring",),
    "host-grid":("--dx12-host-grid",),
    "discard":("--dx12-discard",),
    "host-grid-discard":("--dx12-host-grid","--dx12-discard"),
    "area":("--dx12-area-proxy",),
    "4tap":("--no-dx12-area-proxy",),
    "wide8":("--dx12-wide-refine",),
    "area-wide8":("--dx12-area-proxy","--dx12-wide-refine"),
    "slack":("--slack-eco",),
    "slipstream":("--pass1-slipstream",),
    "p1-combo":("--dx12-uma-proxy","--dx12-host-grid","--identity-align-skip","--slack-eco"),
}

PICKUP_MODES=("pickup","second","compute",*(m for m in LATE_MODES if m not in CADENCE_MODES))


def check_proxy_lab(session, high, join):
    """Reject fallback before scoring either of the two isolated controls."""
    lab=session.get("proxy_lab") or {}
    if (high and join) or lab.get("priority",0)!=(100 if high else 0):
        raise ValueError("Unexpected compute queue priority")
    draws=lab.get("draws",0)
    if (draws>0)!=join or not 0<=lab.get("waits",0)<=draws+lab.get("cancels",0):
        raise ValueError("Unexpected DXGI proxy join")


def check_fenced_fills(slip):
    """A prepared back buffer is not evidence of either a Present or a display."""
    confirmed=slip["confirmed_fills"]
    if (len(slip["calls"])>confirmed+slip.get("standard_fills",0) or
            not 0<=confirmed<=slip["prepared_fills"]<=slip["protected_reals"]):
        raise ValueError("Unexpected protected Framewarp counts")


def check_camera_votes(mode,session):
    """Compare the candidate and legacy histograms on the same scored inputs."""
    slip=session["hybrid"]["slip"]
    args=DX12_TRIALS[mode]
    phase="--dx12-warp-phase" in args
    fuse="--dx12-warp-separate" not in args and "--dx12-warp-shadow" not in args
    reverse="--dx12-warp-parallax" in args
    tracks="--dx12-warp-tracks" in args
    layers="--dx12-warp-layers" in args or reverse
    if ("--dx12-warp-audit" in args)!=session.get("warp_audit",False):
        raise ValueError("Wrong opportunity diagnostic")
    perspective="--dx12-warp-perspective" in args
    if perspective!=session.get("warp_perspective",False):
        raise ValueError("Wrong perspective trial")
    depth="--dx12-warp-depth" in args
    if depth!=session.get("warp_depth",False):
        raise ValueError("Wrong depth trial")
    observer=session.get("warp_audit",False)
    if ((not perspective or observer) and any(slip.get("lens",[])) or
            (not perspective or not observer) and any(slip.get("observer_lens",[])) or
            perspective and not {"lens","observer_lens","lens_indices","lens_calls"}<=slip.keys()):
        raise ValueError("Mixed live and observer perspective state")
    if (depth and not {"live_scaled","scaled","depth_calls","depth_tags"}<=slip.keys() or
            (not depth or observer) and (any(slip.get("live_scaled",[])) or slip.get("depth_calls")) or
            (not depth or not observer) and slip.get("depth_tags") or
            depth and observer and len(slip["depth_tags"])!=slip["scaled"][-1]):
        raise ValueError("Mixed live and observer depth state")
    retry="--dx12-warp-retry" in args
    relief="--dx12-warp-relief" in args
    attempts=slip.get("confirmation_retries",0)
    if (retry!=session.get("warp_retry",False) or relief!=session.get("warp_relief",False)
            or (attempts and not retry) or not 0<=slip.get("retry_matches",0)<=attempts<=slip.get("prepared_fills",0)):
        raise ValueError("Wrong protected confirmation policy")
    if relief:
        h=session["hybrid"]
        check="--dx12-warp-transfer-check" in args
        if (session.get("warp_transfer")!=(2 if check else 1)
                or not 0<=h["low_restores"]<=h["low_swaps"]<=h["offers"]
                or bool(h["low_checks"])!=check or (check and not h["low_swaps"])):
            raise ValueError("Invalid power-hold handoff")
    accel="--dx12-warp-accel" in args
    poll="--dx12-warp-poll" in args
    counts=session.get("poll_counts",[0]*4)
    if (accel!=session.get("warp_accel",False) or poll!=session.get("warp_poll",False)
            or len(counts)!=4 or any(type(i)!=int or i<0 for i in counts) or counts[3]
            or bool(sum(counts[:2]))!=poll or counts[2]>sum(counts[:2])
            or (accel and "acceleration" not in slip)
            or (not accel and any(slip.get("acceleration",[])))):
        raise ValueError("Unexpected acceleration or polling state")
    if (tracks!=session.get("warp_tracks",False) or
            ("--dx12-warp-fixed" in args)!=session.get("warp_fixed",False) or
            bool({"--dx12-warp-cap","--dx12-warp-fixed"}.intersection(args))!=session.get("warp_cap",False) or
            bool({"--dx12-warp-nominal","--dx12-warp-cap","--dx12-warp-fixed"}.intersection(args))!=session.get("warp_nominal",False)):
        raise ValueError("Unexpected track or power policy")
    if (session.get("warp_ring",False)!=("--dx12-warp-ring" in args) or
            (session.get("warp_ring") and slip.get("protected_slots")) or
            session.get("warp_parallax",False)!=reverse or
            session.get("warp_layers",False)!=layers or session.get("warp_phase")!=phase or session.get("warp_fuse")!=fuse or
            session.get("warp_seed",False)!=("--dx12-warp-seed" in args)):
        raise ValueError("Unexpected camera configuration")
    n=slip["samples"]
    camera_stats(slip)
    if tracks and slip["tracks"][-1]+sum(slip.get("acceleration",[])[-2:])+slip.get("lens",[0])[-1]+slip.get("live_scaled",[0])[-1]!=slip["layer_fields"]:
        raise ValueError("Unattributed recovered field")
    old,new=slip["base_votes"],slip["votes"]
    if (len(old)!=16 or len(new)!=16 or sum(old)!=n or sum(new)!=n or
            any(x<0 for x in old+new) or
            any(new[i]<old[i] for i in range(10,16)) or
            any(new[i]>old[i] for i in range(10)) or
            not 0<=sum(new[10:])<=slip["comparable"]<=n or
            not 0<=slip.get("seeded_accepted",0)<=slip.get("seeded",0)<=slip["comparable"] or
            not 0<=slip["phase_matches"]<=(15*n if phase else 0) or
            not 0<=slip["fused_guides"]<=(n if fuse or "--dx12-warp-shadow" in args else 0) or
            not 0<=slip.get("inverse_valid",0)<=slip.get("inverse_checks",0)<=(15*n if reverse else 0) or
            not 0<=slip.get("reverse_fields",0)<=(slip.get("layer_fields",0) if reverse else 0) or
            3*slip.get("reverse_fields",0)>slip.get("inverse_valid",0) or
            (layers and not sum(new[10:])<=slip["stable_fields"]<=slip["comparable"]) or
            slip.get("layer_fields",0)!=(sum(new[10:])-sum(old[10:]) if layers or tracks else 0) or
            (not phase and not layers and not tracks and old!=new)):
        raise ValueError("Inconsistent Framewarp motion counts")


def proxy_lab(mode):
    return mode.startswith(("dx12-slip-camera-lab-", "dx12-framewarp-lab-"))


def executable(mode):
    if proxy_lab(mode):
        return ROOT/"results"/"sync-surface"/"surface.exe"
    if mode in PICKUP_MODES or mode in CADENCE_MODES:
        mode="prime"
    if mode in ("fragment","ahead","prime"):
        return OUT/mode/PLAYER.name
    return OUT/"typed"/PLAYER.name if mode.startswith("typed") else PLAYER


@contextmanager
def generated_source(target, path, args):
    addon=getattr(args,"addon",None)
    cmd=([target,str(args.calls),str(args.loops),str(args.seconds+20)] if addon else
         [target,"focus-probe" if getattr(args,"focus_probe",False) else "timed-probe",
          "2880","1800","0","0",str(args.source_interval),"1",str(args.load)])
    if not addon and getattr(args, "source_lifetime", None):
        cmd.append(str(args.source_lifetime))
    if addon and args.plain:
        cmd.append("plain")
    with subprocess.Popen(cmd,stdout=subprocess.PIPE,text=True,cwd=target.parent if addon else None) as card:
        hwnd = 0
        try:
            hwnd = int(card.stdout.readline())
            time.sleep(1.5 if addon else .45)
            if addon and not foreground(hwnd,card.pid):
                user=ctypes.WinDLL("user32")
                owner=ctypes.c_ulong()
                user.GetWindowThreadProcessId(ctypes.c_void_p(hwnd),ctypes.byref(owner))
                if card.poll() is not None or owner.value!=card.pid:
                    raise RuntimeError("Synthetic DX12 window closed during startup")
                user.SetForegroundWindow(ctypes.c_void_p(hwnd))
                deadline=time.monotonic()+6
                while not foreground(hwnd,card.pid):
                    if time.monotonic()>deadline:
                        raise RuntimeError("Generated DX12 window could not gain focus")
                    time.sleep(.1)
            yield hwnd, card
        finally:
            if hwnd and card.poll() is None:
                ctypes.windll.user32.PostMessageW(ctypes.c_void_p(hwnd),0x10,0,0)
            try:
                raw,_=card.communicate(timeout=8)
            except subprocess.TimeoutExpired:
                card.kill()
                card.wait()
                raise
    if card.returncode:
        raise RuntimeError("Producer failure")
    path.with_suffix(".source.txt").write_text(raw,encoding="ascii")


@contextmanager
def game_source(path, args):
    # Only a selected foreground process. Never resize, close or activate it.
    hwnd=focused_target(args.pid,30)
    trace=GameTrace(args.pid,path.with_suffix(".game.csv"),present_mode=True)
    try:
        trace.start(args.seconds+5)
        time.sleep(.6)
        if not foreground(hwnd,args.pid):
            raise RuntimeError("Focus lost during startup")
        yield hwnd,None
    finally:
        trace.stop()
    if trace.reason or not foreground(hwnd,args.pid):
        raise RuntimeError("Incomplete game trace or focus loss")


@contextmanager
def graphics_load(path, args):
    """A separate process keeps rendering even when the captured producer slows."""
    if not args.graphics:
        yield
        return
    if args.pid:
        raise ValueError("Offscreen load is synthetic-only")
    cmd=[graphics_producer(),"--mode","dx12-gfx","--depth","2",
         "--chunks",str(args.graphics),"--seconds",str(args.seconds+4)]
    if args.groups:
        cmd.extend(["--cooperative","--window",str(args.window),"--rate",str(args.rate)])
    with subprocess.Popen(cmd,stdout=subprocess.PIPE,creationflags=subprocess.CREATE_NO_WINDOW) as gpu:
        try:
            yield
            raw,_=gpu.communicate(timeout=8)
            if gpu.returncode:
                raise RuntimeError("Graphics load failed")
        finally:
            if gpu.poll() is None:
                gpu.kill()
    begin,end,hz,batches,checksum=graphics_window(raw,args.graphics,bool(args.groups))
    producer=json.loads(raw.split(b"\n",1)[1])
    if producer.get("window",0)!=args.window or producer.get("rate",0)!=args.rate:
        raise ValueError("Wrong cooperative window")
    session=json.loads(path.read_bytes())
    lo,hi=session["qpc_window"]
    if not (hz==session["qpc_frequency"] and begin<=lo+hz and end>=hi-hz and batches>0):
        raise ValueError("Graphics load did not cover the scored interval")
    path.with_suffix(".load.json").write_text(json.dumps(dict(start=begin,end=end,hz=hz,
        batches=batches,checksum=checksum,window=args.window,rate=args.rate,chunks=args.graphics,cooperative=bool(args.groups))),encoding="utf8")


def check_camera_fixture(history,load,names=("original_camera","camera")):
    """Check the generated card only. Skipped captures can span multiple shifts."""
    for name in names:
        rows=[row for row in history[name] if row[1]==3]
        estimates=[(row[6],row[7]) for row in rows if row[-1]]
        if not rows:
            raise ValueError("No fully enhanced camera triplet")
        if load in (11,14):
            if estimates:
                raise ValueError("Static card or local patch triggered camera motion")
        elif load in (17,18):
            shift=-40 if load==17 else 64
            if not any(abs(x-shift)<=2 and abs(y)<=2 for x,y in estimates):
                raise ValueError("Failed to recover known camera motion on "+name)
            if any(abs(y)>2 or not any(abs(x-n*shift)<=2 for n in (1,2,3)) for x,y in estimates):
                raise ValueError("False wide camera motion on "+name)


def run(target, env, path, args, mode, power, shared=None):
    source=nullcontext(shared) if shared else (game_source(path,args) if args.pid else generated_source(target,path,args))
    with source as (hwnd, card):
        exe=executable(mode)
        cmd = [exe,"--config",fc.bundle("b"),"--hwnd",str(hwnd),"--always-visible","--no-prefs",
               "--hide-menu","--no-auto-preset","--threads","4" if mode in ("dx12-framewarp-compact","dx12-framewarp-tracks-compact") else "8","--async","--native","--local-motion",
               "--capture","wgc","--preset",args.preset,"--session-seconds",str(args.seconds),
               "--session-log",path,"--share-cpu","--presentation","dx12" if mode in DX12_MODES else "vulkan","--hdr","on"]
        cmd.append("--async-events")
        if getattr(args,"display_audit",False):
            cmd.append("--async-display-audit")
        if getattr(args,"addon",None):
            cmd.extend(["--cooperative-rendering",args.addon.split("-")[0]])
            if args.addon.endswith("-eco"):
                cmd.extend(["--rpc-polling-us","250"])
            if args.addon.endswith("-phase"):
                cmd.append("--refresh-lock")
            if "-" in args.addon:
                cmd.extend(COOP_TRIALS.get(args.addon.split("-",1)[1],()))
        if mode in DX12_TRIALS:
            cmd.extend(DX12_TRIALS[mode])
        if mode in THREE_BUFFERS:
            cmd.extend(["--wgc-buffers","3"])
        if mode in PICKUP_MODES:
            cmd.append("--vk-pickup")
            if mode in LATE_MODES:
                cmd.append("--vk-select")
                smooth,admit=PACING_MODES.get(mode,(False,False))
                if mode in ZERO_MODES:
                    cmd.append("--vk-zero-copy")
                cmd.extend("--vk-"+option for option in WGC_TRIALS.get(mode,()))
                predict,refresh=PRESENT_MODES.get(mode,(False,False))
                if predict:
                    cmd.append("--vk-predict-present")
                if refresh:
                    cmd.append("--vk-refresh")
                if mode in ZERO_GPU:
                    cmd.append("--vk-capture-ahead")
                    if mode in INPUT_LANES:
                        cmd.extend(["--vk-lane",mode.split("-")[1]])
                if mode in ON12_MODES:
                    cmd.append("--vk-capture-on12")
                if mode in BRIDGE:
                    cmd.append("--vk-dx-compute")
                    cmd.extend("--vk-"+name for name in BRIDGE[mode])
                if mode in CAPTURE_MODES:
                    cmd.append("--vk-capture-proxy")
                    if mode=="capture-hint":
                        cmd.append("--vk-capture-hint")
                    if mode.startswith("capture-split"):
                        cmd.append("--vk-capture-split")
                    if mode in CAPTURE_AHEAD:
                        cmd.append("--vk-capture-ahead")
                if mode in BATCH_MODES:
                    cmd.append("--vk-batch")
                if mode in CLOCK_MODES:
                    cmd.append("--vk-clocks")
                if mode in TRIM_MODES:
                    cmd.append("--vk-trim")
                if smooth:
                    cmd.append("--vk-smooth")
                if admit:
                    cmd.append("--vk-admit")
                if mode in PACK_MODES:
                    cmd.append("--vk-pack")
                if mode in ("hpm","packed-hpm"):
                    cmd.append("--vk-hpm")
            elif mode!="pickup":
                cmd.extend(["--vk-lane",mode])
        if mode in CADENCE_MODES:
            cmd.extend(["--effect-rate",CADENCE_MODES[mode]])
            if mode in LATE_MODES:
                cmd.append("--vk-select")
        if mode in SHADOW_MODES:
            cmd.extend(["--vk-shadow",SHADOW_MODES[mode]])
            if mode.startswith("shadow-window"):
                cmd.append("--vk-window")
        if mode.endswith("-eco"):
            cmd.extend(["--rpc-polling-us","250"])
        if args.verify:
            cmd.append("--vk-verify")
            if {"warp-guided","warp-field"}.intersection(WGC_TRIALS.get(mode,())) and args.load in (17,18):
                cmd.append("--vk-warp-test-left40" if args.load==17 else "--vk-warp-test-right64")
        if "staged" in mode:
            cmd.append("--vk-staged")
        if "late" in mode.split("-"):
            cmd.append("--vk-late")
        with graphics_load(path,args), path.with_suffix(".log").open("wb") as log, subprocess.Popen(
                cmd, cwd=ROOT, env=env, stdout=log,stderr=subprocess.STDOUT) as player:
            trace = GameTrace(player.pid,path.with_suffix(".csv"),present_mode=True)
            try:
                trace.start(args.seconds)
                if args.resize:
                    # Move only our own generated producer. No desktop or game control.
                    user=ctypes.WinDLL("user32")
                    owner=ctypes.c_ulong()
                    for delay,w,h in ((5,1920,1200),(3,2880,1800)):
                        time.sleep(delay)
                        user.GetWindowThreadProcessId(ctypes.c_void_p(hwnd),ctypes.byref(owner))
                        if card.poll() is not None or owner.value!=card.pid:
                            raise RuntimeError("Fixture no longer present")
                        if not user.SetWindowPos(ctypes.c_void_p(hwnd),0,0,0,w,h,0x14):
                            raise RuntimeError("Fixture resize failed")
                if args.pid or getattr(args,"addon",None):
                    deadline=time.monotonic()+args.seconds+45
                    while player.poll() is None:
                        if not foreground(hwnd,args.pid or card.pid) or time.monotonic()>deadline:
                            raise RuntimeError("Focus lost or player timed out")
                        time.sleep(.05)
                if player.wait(timeout=args.seconds+45):
                    raise RuntimeError(f"Player failed ({player.returncode:#x}), see {path.stem}.log")
            finally:
                if player.poll() is None:
                    player.kill()
                trace.stop()
    session=json.loads(path.read_bytes())
    save_energy(path,session,power)
    if proxy_lab(mode):
        check_proxy_lab(session,"--lab-proxy-high" in cmd,"--lab-draw-join" in cmd)
        phase=next((i for i,name in enumerate(FILL_PHASES,1) if f"--lab-phase-{name}" in cmd),0)
        if (session.get("proxy_lab") or {}).get("phase",0)!=phase:
            raise ValueError("Unexpected Framewarp phase")
    h=session["hybrid"]
    o=session["overall"]
    count=session["overlap_frames"] if mode in DX12_MODES else h["vulkan_frames"]
    if (not count or count!=h["frames"] or h["cpu_frames"] or h["vulkan_failed"]
            or not session["config"]["hdr_active"] or not o["fresh_corrections"]
            or session["capture"]["actual"]!="Window WGC" or session["dx12_failed"]
            or not session["config"]["local_motion"] or not h["gpu_refinements"]
            or args.preset!=session["config"]["preset"]
            or (mode.endswith("-eco") and (session["config"]["rpc_polling_us"]!=250
                or session["config"]["use_preset_polling"]))):
        raise ValueError("Unqualified path in "+path.stem)
    if mode.startswith("dx12-framewarp") and not (session.get("framewarp_player") and h["slip"]["sizes"] and
            (sum(h["slip"]["window"]) or h["slip"].get("bypassed")) and session.get("dx12_grid_ring")):
        raise ValueError("Player Framewarp did not run")
    if mode in ("dx12-framewarp-transfer","dx12-framewarp-combined","dx12-framewarp-transfer-check"):
        audit=mode.endswith("-check")
        if (session.get("warp_transfer")!=(2 if audit else 1) or not h.get("low_swaps") or
                not 0<=h["low_restores"]<=h["low_swaps"]<=h["offers"] or
                bool(h["low_checks"])!=audit):
            raise ValueError("Invalid low-grid handoff")
        check_camera_votes(mode,session)
    if mode.startswith("dx12-framewarp-tracks") or mode in (
            "dx12-framewarp-compact","dx12-framewarp-nominal","dx12-framewarp","dx12-framewarp-ring",
            "dx12-framewarp-layers","dx12-framewarp-parallax","dx12-framewarp-camera","dx12-framewarp-phase",
            "dx12-framewarp-separate","dx12-framewarp-seed"):
        check_camera_votes(mode,session)
    if mode=="dx12-framewarp-trim" and not h.get("skipped_proxy_bytes"):
        raise ValueError("No padding saved in trimmed readback")
    if mode=="dx12-framewarp-uma" and not session.get("dx12_uma_proxy"):
        raise ValueError("Expected shared Framewarp input")
    if mode=="dx12-framewarp-lab-fence" or (mode.startswith("dx12-framewarp") and not proxy_lab(mode)):
        check_fenced_fills(h["slip"])
    if mode.startswith("dx12-slip-"):
        slip=h["slip"]
        if mode in ("dx12-slip-camera-shadow","dx12-slip-camera-tracks-shadow","dx12-slip-camera-accel-shadow"):
            if "--dx12-warp-tracks" in DX12_TRIALS[mode]:
                check_camera_votes(mode,session)
            camera_stats(slip,shadow=True)
        if mode in ("dx12-slip-camera-shadow","dx12-slip-camera-tracks-shadow","dx12-slip-camera-accel-shadow") and slip["samples"]!=h["mapped"]:
            raise ValueError(f"Incomplete camera observation in {path.stem}")
        opportunities=sum(slip.get("window",[])) if "--dx12-warp-forecast" in DX12_TRIALS[mode] else 0
        if session.get("ground") and slip.get("governor"):
            opportunities+=slip["governor"][0]  # Power veto before taking a lease.
        if not slip["samples"]+slip["backoff"]+opportunities or (mode.endswith("shadow") and slip["calls"]):
            raise ValueError("Inactive DX12 experiment or unexpected shadow present")
        print("Slipstream",slip["samples"],slip["supported"],len(slip["calls"]),
              "packed",slip["fused"],"backoff",slip["backoff"],flush=True)
    if mode in PICKUP_MODES:
        if (session.get("vk_select",False)!=(mode in LATE_MODES)
                or session.get("vk_hpm",False)!=(mode in ("hpm","packed-hpm"))
                or session.get("vk_pack",False)!=(mode in PACK_MODES)
                or bool(h.get("direct_bytes"))!=(mode in PACK_MODES)):
            raise ValueError("Unexpected correction selection or tile memory")
        if session["vk_lane"]!=(INPUT_LANES.get(mode,0)):
            raise ValueError("Wrong Vulkan input queue")
        pickup=session["async_handoff"]["vk_pickup"]
        print("worker pickup",pickup["accepted"],pickup["duplicates"],pickup["stale"],flush=True)
        if not pickup["accepted"] or pickup["accepted"]!=h["offers"] or h["early_offers"]:
            raise ValueError("Expected all neural inputs from the Vulkan worker")
    if bool(h.get("vk_clocks"))!=(mode in CLOCK_MODES):
        raise ValueError("Unexpected GPU timestamp path")
    pacing_stats(session,mode)
    check_cadence(session,mode)
    if session.get("vk_field_compare"):
        from scripts.async_duel_report import field_comparison
        print("matched fields",field_comparison(h["vk_warp"]),flush=True)
    if session.get("vk_warp_guided"):
        from scripts.async_duel_report import camera_guidance
        history=h["vk_warp"]
        print("camera guidance",dict(camera_guidance(history)),flush=True)
        if not args.pid and not getattr(args,"addon",None) and args.load in (11,14,17,18):
            check_camera_fixture(history,args.load,("camera",))
    if session.get("vk_warp_pair"):
        from scripts.async_duel_report import paired_motion
        history=h["vk_warp"]
        print("paired motion",dict(paired_motion(history)["totals"]),flush=True)
        if not args.pid and not getattr(args,"addon",None) and args.load in (11,14,17,18):
            check_camera_fixture(history,args.load)
    stats=shadow_stats(session,mode)
    if stats:
        print("shadow",stats,flush=True)
    if args.resize and mode.startswith("dx12-framewarp"):
        layouts=h["slip"]["layouts"]
        if (len(layouts)<3 or layouts[0]!=[2880,1800,1] or layouts[-1]!=layouts[0]
                or [1920,1200,0] not in layouts[1:-1]):
            raise ValueError(f"Missing Framewarp fallback or reactivation {layouts}")
    elif args.resize and mode.startswith("dx12-slip-"):
        sizes=h["slip"]["sizes"]
        if len(sizes)<3 or sizes[0]!=sizes[-1] or [1920,1200] not in sizes[1:-1]:
            raise ValueError(f"Incomplete DX12 resize sequence {sizes}")
    elif args.resize and h["vulkan_rebuilds"]<3:
        raise ValueError("Did not recreate both extents")
    if args.verify:
        if session.get("vk_warp_queue")==3:
            warp=h["vk_warp"]
            if not warp["audits"] or warp["audits"]!=len(warp["predictions"]) or warp["avoided"]:
                raise ValueError("Missing sparse motion oracle or unexpected indirect skip")
            print("motion checks",warp["audits"],flush=True)
            if session.get("vk_warp_predict") in (1,4):
                from scripts.async_duel_report import motion_admission
                score=motion_admission(warp,session["vk_warp_predict"])
                print("motion observer",score,flush=True)
                if args.load in (10,11,13,14,15) and (score["miss"] or score["unknown"] or
                        (args.load in (10,13,14) and not score["pass"]) or
                        (args.load==11 and not score["reject"])):
                    raise ValueError("Motion observer failed the generated reference")
        wide_pan=args.load in (17,18) and (session.get("vk_warp_guided") or session.get("vk_warp_field"))
        if (args.load==10 or wide_pan) and session.get("vk_warp") and args.source_interval>=3:
            warp=h["vk_warp"]
            n=warp["pan_samples"]
            if n<10000 or not warp["pan_held"] or warp["pan_predicted"]>=.25*warp["pan_held"]:
                raise ValueError("Insufficient improvement over hold on the known pan")
            if session.get("vk_field_compare"):
                print("compact pan MAE",n,warp["compact_pan_error"]/(8192*n))
            print("warp pan MAE",n,warp["pan_held"]/(8192*n),warp["pan_predicted"]/(8192*n))
            if session.get("vk_history_target") and not warp.get("history_checks"):
                raise ValueError("No full-frame history comparisons")
        if (mode in ZERO_GPU or mode in BRIDGE) and h["local_copies"]!=h["vk_checks"]:
            raise ValueError("Unexpected full-frame copy beyond reference checks")
        print("output check",h["vk_checks"],h["vk_channels"],h["vk_differences"],h["vk_max_abs"],flush=True)
        if h["vk_checks"]<2 or h["vk_differences"]:
            raise ValueError("Output parity failed")
        print("proxy check",h["checked_pairs"],h["samples"],h["different"],h["max_abs_error"],flush=True)
        tolerance=.004 if session.get("vk_field_box") else .002
        if not h["samples"] or h["max_abs_error"]>tolerance or ((mode in ZERO_GPU or mode in BRIDGE) and h["different"]):
            raise ValueError("Proxy mismatch")
    print(path.stem,h["vulkan_frames"],session["overlap_frames"],h["early_offers"],
          o["fresh_corrections_per_s"],o["fresh_age_p95_ms"],flush=True)


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--modes",nargs="+",choices=["vulkan","fragment","ahead","prime",*PICKUP_MODES,*CADENCE_MODES,"vulkan-eco",*DX12_MODES,"typed","typed-eco","staged","staged-late","shared-late"],default=["dx12","vulkan"])
    parser.add_argument("--seconds",type=int,default=15,choices=range(4,101))
    parser.add_argument("--load",type=int,default=3,choices=(1,2,3,5,7,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25),
                        help="10–19 select pan, static, odd-pixel pan, varying intervals, local patch, stop-start patch, 12-, 40- reverse 64-pixel pans and layered 5/12-pixel parallax. 20 inserts a 3+1 refresh delay once per second. 21 moves 3.5 middle-guide samples per frame. 22 tests stepped 5/12 px motion layers. 23 accelerates both layers independently. 24 samples yaw, roll and zoom under a fixed HUD. 25 adds two local depth changes")
    parser.add_argument("--source-interval",type=int,default=1,choices=(1,2,3,4),
                        help="Generated DX11 producer refresh intervals per Present")
    parser.add_argument("--graphics",type=int,choices=(1,4,16),help="Add independent DX12 draws to the generated window test")
    parser.add_argument("--compare-unbounded",action="store_true",help="Pair each group count with the whole-batch control")
    parser.add_argument("--window",type=int,choices=range(9),default=0,help="Bound in-flight producer groups (0 leaves whole batches queued)")
    parser.add_argument("--rate",type=int,choices=range(241),default=0,metavar="HZ",help="Fixed synthetic batches per second (0 saturates)")
    parser.add_argument("--groups",type=int,choices=(1,2,4,8,16,32),nargs="+",
                        help="Submit the same 32 DX12 lists in different group counts, synthetic only")
    parser.add_argument("--preset",default="2x_320_384")
    parser.add_argument("--pid",type=int,help="Optional foreground game process instead of the generated window")
    parser.add_argument("--scheduler",action="store_true",
                        help="Request one Windows GPU-only ETW session for this player and foreground PID (150 s)")
    parser.add_argument("--display-audit",action="store_true",help="Cross-check real and fill presents with DXGI display IDs")
    parser.add_argument("--focus-probe",action="store_true",help="Use a focusable generated window for a continuous comparison")
    parser.add_argument("--continuous",action=argparse.BooleanOptionalAction,default=None,
                        help="Keep one generated window visible between runs (default for bounded Framewarp comparisons)")
    parser.add_argument("--once",action="store_true")
    parser.add_argument("--randomize",action="store_true",
                        help="Two randomized, position-balanced blocks of three schedules")
    parser.add_argument("--verify",action="store_true")
    parser.add_argument("--warmup-seconds",type=int,choices=(4,),default=None,
                        help="Predeclare four seconds for display-mode stabilization. Keep full traces.")
    parser.add_argument("--resize",action="store_true")
    args=parser.parse_args()
    flags={flag for mode in args.modes for flag in DX12_TRIALS.get(mode,())}
    if not args.display_audit and flags.intersection(("--dx12-warp-audit","--dx12-warp-retry","--dx12-warp-relief","--dx12-warp-perspective")):
        parser.error("Framewarp scheduling trials require --display-audit")
    if args.resize and "--dx12-warp-audit" in flags:
        parser.error("The opportunity observer needs a continuous eligible capture size")
    if args.pid and "--dx12-warp-relief" in flags and "--dx12-warp-transfer-check" in flags:
        parser.error("Validate power-hold transfers with generated inputs")
    if args.warmup_seconds and args.seconds<13:
        parser.error("Four-second display warmup needs at least 13 seconds per trial")
    if args.load==20 and (args.source_interval!=2 or args.groups or args.pid):
        parser.error("Load 20 requires a generated --source-interval 2 window")
    if args.scheduler:
        if not args.pid or "zero-compute-host-time" not in args.modes:
            parser.error("Scheduler correlation requires a game PID and zero-compute-host-time")
        if (args.seconds+5)*len(args.modes)*(1 if args.once else 2)>120:
            parser.error("Shorten the comparison to fit the bounded scheduler trace")
    if args.pid and ("zero-gfx-high" in args.modes or any("high-compute" in WGC_TRIALS.get(m, ()) for m in args.modes)):
        parser.error("High priority is restricted to generated tests")
    if any(SHADOW_MODES.get(m)=="fixtures" for m in args.modes) and not args.verify:
        parser.error("Use --verify for generated shadow fixtures")
    if args.pid is not None and (args.pid<=0 or args.resize or args.verify or args.graphics or args.load!=3 or args.source_interval!=1):
        parser.error("Game runs are timing-only and cannot resize, verify pixels or add load")
    if args.compare_unbounded and not args.window:
        parser.error("Choose a positive --window to compare")
    if (args.window or args.rate) and not args.groups:
        parser.error("Producer limits require --groups")
    if args.groups and (args.graphics or args.pid or args.verify or args.resize or len(set(args.groups))!=len(args.groups)):
        parser.error("Use distinct cooperative groups in generated timing runs only")
    if (args.graphics or args.groups) and not 10<=args.seconds<=50:
        parser.error("Graphics pressure requires 10 to 50 seconds")
    if args.resize and args.seconds<13:
        parser.error("Use at least 13 seconds for resize tests")
    if any(m in DX12_MODES and (args.verify or (args.resize and not m.startswith("dx12-framewarp") and not m.startswith("dx12-slip-")))
           for m in args.modes):
        parser.error("Vulkan proxy verification requires Vulkan-only runs")
    if len({CADENCE_MODES.get(m,"full") for m in args.modes})>1:
        parser.error("Compare a single effect cadence per run")
    if len(set(args.modes))!=len(args.modes):
        parser.error("Duplicate modes")
    if any(proxy_lab(m) for m in args.modes) and (args.pid or args.seconds>90):
        parser.error("Proxy lab trials require bounded generated inputs")
    if args.randomize:
        if args.once or args.groups or args.scheduler or len(args.modes)!=3:
            parser.error("Randomization requires three modes, two passes and no groups or scheduler trace")
        import secrets
        args.order_seed=secrets.randbits(48)
        args.block_order=randomized_blocks(args.modes,args.order_seed)
    if args.display_audit and (args.seconds>90 or not set(args.modes).issubset(DX12_MODES)):
        parser.error("Display audit requires short DX12 sessions")
    count=len(list(duel_jobs(vars(args))))*(1 if args.once else 2)
    lifetime=20+count*(args.seconds+9)
    if args.continuous is None:
        args.continuous=(not (args.pid or args.verify or args.resize or args.scheduler or getattr(args,"addon",None))
                         and count>1 and lifetime<=360 and any(m.startswith("dx12-framewarp") for m in args.modes))
    if args.focus_probe and not args.continuous:
        parser.error("A focused source requires --continuous")
    if args.continuous:
        if args.pid or args.verify or args.resize or args.scheduler or getattr(args,"addon",None):
            parser.error("Continuous source requires standalone generated timing runs")
        args.source_lifetime=lifetime
        if args.source_lifetime>360:
            parser.error("Shorten the comparison to fit the generated window lifetime")
    out=OUT/str(time.time_ns())
    out.mkdir(parents=True)
    builds = {name: hashlib.sha256(executable(name).read_bytes()).hexdigest() for name in args.modes}
    (out/"plan.json").write_text(json.dumps(dict(vars(args), player_sha256=builds)),encoding="utf8")
    print(out.relative_to(ROOT),flush=True)
    target=None if args.pid else fixture()
    build_client(present_mode=True)
    env=fc.sdk_htp_environment(fc.resolve_runtime_sdk()[0])
    if args.resize:
        ctypes.windll.user32.SetProcessDpiAwarenessContext(ctypes.c_void_p(-4))
    scheduler=nullcontext()
    if args.scheduler:
        from scripts.collect_scheduler import live_gpu
        scheduler=live_gpu(out/"scheduler.csv",args.pid,async_player=True)
    jobs=list(duel_jobs(vars(args)))
    if args.groups:
        graphics_producer()
    fixture_context=generated_source(target,out/"continuous",args) if args.continuous else nullcontext()
    with fc.device(),scheduler,power_samples(out,True) as power,fixture_context as shared:
        for i in range(1 if args.once else 2):
            block=jobs[::-1 if i else 1]
            if args.randomize:
                block=sorted(jobs,key=lambda job:args.block_order[i].index(job[0]))
            for mode,group,window,label in block:
                args.window=window
                if group:
                    args.graphics=group
                if hashlib.sha256(executable(mode).read_bytes()).hexdigest()!=builds[mode]:
                    raise ValueError("Player changed during comparison")
                run(target,env,out/f"{i}-{label}.json",args,mode,power,shared)


if __name__=="__main__":
    main()
