"""Compare local player builds or presentation modes with PresentMon. No images saved."""
import argparse
from bisect import bisect_right
from contextlib import contextmanager
import csv
import ctypes as ct
import json
import math
import os
from pathlib import Path
import subprocess
import time

from scripts import fidelity_control as fc, run_universal_overlay as overlay
from scripts.presentation_modes import RENDERER_TRIALS, verify_renderer, MODES, PROBED, SLOT_PROBES, readback_args, trial_order, verify
from scripts.qnn_game_trace import GameTrace
from scripts.presentation_modes import passthrough_control
from scripts.gpu_clock import clock_samples
from scripts.readback_trace import samples, summarize
from scripts.tune_npu_strips import ROOT, digest, read, require, save

OPAQUE_TRIALS = {"quality-flush": "--opaque-flush", "quality-immediate": "--opaque-immediate"}
SCANOUT_TESTS = {"hybrid-scanout", "hybrid-opaque"}


def check_covered_source(renderer, source):
    """An occluded source may report only startup and shutdown to PresentMon."""
    if renderer.get("status") != "measured":
        return renderer
    if source.get("coverage", 0) < .8:
        return dict(status="unavailable", reason="Incomplete foreground source event history",
                    presents=renderer["presents"], worst_gap_ms=renderer["worst_gap_ms"])
    return renderer


def matched_game_metrics(full_renderer, displays, session=None):
    """Compare trimmed-window game FPS (+1s..-3s) with whole-session game FPS and overlay FPS."""
    _ = session
    window_game_fps = (displays or {}).get("source", {}).get("submitted", {}).get("fps")
    window_game_coverage = (displays or {}).get("source", {}).get("coverage")
    full_session_game_fps = (full_renderer or {}).get("fps")
    startup_fps_delta = (
        float(full_session_game_fps) - float(window_game_fps)
        if isinstance(full_session_game_fps, (int, float)) and isinstance(window_game_fps, (int, float))
        else None
    )
    overlay_displayed_fps = (displays or {}).get("overlay", {}).get("displayed", {}).get("fps")
    overlay_exceeds_game_fps = bool(
        overlay_displayed_fps is not None and window_game_fps is not None
        and overlay_displayed_fps > window_game_fps + 0.25
    )
    overlay_exceeds_full_game_fps = bool(
        overlay_displayed_fps is not None and full_session_game_fps is not None
        and overlay_displayed_fps > full_session_game_fps + 0.25
    )
    anomalies = []
    if overlay_exceeds_game_fps:
        anomalies.append("overlay_fps_exceeds_window_game_fps")
    if overlay_exceeds_full_game_fps:
        anomalies.append("overlay_fps_exceeds_full_game_fps")
    return dict(
        window_game_fps=window_game_fps,
        window_game_coverage=window_game_coverage,
        full_session_game_fps=full_session_game_fps,
        startup_fps_delta=startup_fps_delta,
        overlay_displayed_fps=overlay_displayed_fps,
        overlay_exceeds_game_fps=overlay_exceeds_game_fps,
        overlay_exceeds_full_game_fps=overlay_exceeds_full_game_fps,
        anomalies=anomalies,
    )


@contextmanager
def power_samples(root, enabled):
    """One sensor stream across reversed rounds, including gaps between arms."""
    if not enabled:
        yield None
        return
    from scripts.benchmark_sustained_session import TelemetrySampler
    sampler = TelemetrySampler(native_exe=overlay.EXE_PATH)
    try:
        sampler.start()
        yield sampler
    finally:
        sampler.stop()
        save(root / "power.json", sampler.snapshot_samples())


def hags_registry_state():
    """Read HKLM GraphicsDrivers HwSchMode without modifying registry state."""
    try:
        import winreg
        with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, r"SYSTEM\CurrentControlSet\Control\GraphicsDrivers") as key:
            val, _ = winreg.QueryValueEx(key, "HwSchMode")
        raw = int(val)
        status = {1: "disabled", 2: "enabled"}.get(raw, "unknown")
        return dict(present=True, raw_dword=raw, status=status)
    except FileNotFoundError:
        return dict(present=False, raw_dword=None, status="default_or_unset")
    except OSError as error:
        return dict(present=False, raw_dword=None, status="unavailable", error=str(error))


def save_energy(dest, session, sampler):
    from scripts.benchmark_sustained_session import correction_energy, window_power
    samples_list = sampler.snapshot_samples()
    if "overall" in session:
        result = correction_energy(session, samples_list)
    else:
        start, end = session["wall_window_epoch_ms"]
        wp = window_power(samples_list, (start, end))
        result = dict(
            fresh_corrections=0,
            display_attribution="unavailable",
            overlapping_rails_non_additive=True,
            rails={},
            window_power=wp,
            status="bypass" if wp else "unavailable",
        )
    save(dest.with_suffix(".energy.json"), result)
    return result


@contextmanager
def thermal_samples(root, enabled):
    """One Windows counter stream across arms, without machine names or paths."""
    if not enabled:
        yield
        return
    command = "$owner = Get-Process -Id " + str(os.getpid()) + r"""
if (!$owner) { exit 1 }
$counters = '\Thermal Zone Information(*)\High Precision Temperature',
            '\Thermal Zone Information(*)\% Passive Limit',
            '\Thermal Zone Information(*)\Throttle Reasons',
            '\Processor Information(_Total)\% Performance Limit',
            '\Processor Information(_Total)\Performance Limit Flags',
            '\Processor Information(_Total)\% Processor Performance'
Get-Counter -Counter $counters -SampleInterval 1 -Continuous -ErrorAction SilentlyContinue |
    ForEach-Object {
        if ($owner.HasExited) { exit }
        $row = @{qpc=[System.Diagnostics.Stopwatch]::GetTimestamp()}
        foreach ($sample in $_.CounterSamples) {
            if ($sample.Status -in 0,1) {
                $key = $sample.InstanceName + '/' + $sample.Path.Split('\')[-1]
                $row[$key] = $sample.CookedValue
            }
        }
        [Console]::WriteLine(($row | ConvertTo-Json -Compress))
    }
"""
    with (root/"thermal.jsonl").open("wb") as stream:
        with subprocess.Popen(["powershell.exe", "-NoProfile", "-NonInteractive", "-Command", command],
                              stdout=stream, creationflags=subprocess.CREATE_NO_WINDOW) as reader:
            try:
                yield
            finally:
                if reader.poll() is None:
                    reader.terminate()
                reader.wait(timeout=5)
    with (root/"thermal.jsonl").open("rb") as samples:
        first = samples.readline()
        require(first and len(json.loads(first)) > 1, "Missing Windows thermal counters")


def build_pulse():
    source = ROOT / "tests/gpu_pulse.cpp"
    target = ROOT / "results/pace-game" / (
        "pulse-" + digest(source)[:16] + "-" + digest(ROOT/"native/hexen_cooperative.hpp")[:16] + ".exe")
    target.parent.mkdir(exist_ok=True, parents=True)
    if not target.is_file():
        subprocess.run([overlay.COMPILER, "-O2", "-std=c++17", "-static", source, "-o", target,
                        "-ld3d11", "-ld3dcompiler_47"], check=True, timeout=120)
    return target


def foreground(hwnd, pid):
    user = ct.windll.user32
    owner = ct.c_ulong()
    handle = ct.c_void_p(hwnd)
    user.GetWindowThreadProcessId(handle, ct.byref(owner))
    return (hwnd and owner.value == pid and user.GetForegroundWindow() == hwnd
            and not user.IsIconic(handle) and user.IsWindowVisible(handle))


def tick():
    n = ct.c_longlong()
    ct.windll.kernel32.QueryPerformanceCounter(ct.byref(n))
    return n.value


def focused_target(pid, seconds):
    end = time.monotonic() + seconds
    while True:
        hwnd = ct.windll.user32.GetForegroundWindow()
        if foreground(hwnd, pid):
            return hwnd
        require(time.monotonic() < end, "Game must be in focus")
        time.sleep(.2)


def verify_submission(session, arm):
    admission=session["live_stages_ms"]["admission"]
    require(session["present_queue"]==2 and admission["attached"] and not admission["fallback"]
            and not admission["timeouts"] and session["present_sync_interval"]==int(arm!="quality-immediate")
            and session.get("opaque_flush", False)==(arm=="quality-flush")
            and session.get("opaque_immediate", False)==(arm=="quality-immediate"),
            "Unexpected submission path or presentation timeout")


def hybrid_grid(preset):
    """Generalized Hybrid supports ordinary unified single and paired grids."""
    import re
    return bool(re.fullmatch(r"(?:1x_\d+|2x_\d+(?:_\d+)?)", preset))


def verify_player_framewarp(session):
    """A power hold is a valid observation. A renderer fallback is not."""
    slip = session["hybrid"]["slip"]
    require(session.get("framewarp_player") and session.get("dx12_grid_ring")
            and session["config"]["hdr_active"] and session["capture"]["actual"] == "Window WGC"
            and session.get("overlap_frames", 0) > 0 and not session["dx12_failed"]
            and slip["sizes"] and (sum(slip["window"]) or slip.get("bypassed")),
            "Framewarp Auto did not engage on the normal DX12 route")


def redraw_opportunities(session, present_rows=()):
    """Split early publication from usable redraws, without submitting work."""
    shadow = session.get("hybrid", {}).get("overlap_redraw_shadow")
    if not shadow or not shadow["frames"]:
        return None
    count = shadow["frames"]
    early, ready = shadow["earlier_refresh"], shadow["earlier_refresh_ready"]
    require(0 <= ready <= early <= shadow["own_published"] <= count
            and ready <= shadow["draw_retired"] <= shadow["own_published"]
            and ready <= shadow["slot_free"] <= count, "Invalid redraw counts")
    result = dict(frames=count, earlier=early, ready=ready, earlier_pct=100*early/count,
                  ready_pct=100*ready/count, draw_retired=shadow["draw_retired"],
                  slot_free=shadow["slot_free"])
    # The player caps event history. Never divide a partial replay by the
    # full run length. The counters above remain valid on long sessions.
    if len(shadow.get("events", ())) != count:
        return result
    # Match the end of Present to the immediate post-Present CPU stamp.
    # Render completion is a proxy for fence retirement, never display proof.
    renders = []
    for row in present_rows:
        if (row["present_mode"] != "8" or row["dropped"] != "0"
                or not row["in_present_ms"] or not row["render_present_ms"]
                or int(row["qpc_frequency"]) != session["qpc_frequency"]):
            continue
        start = int(row["present_start_qpc"]) * 1000 / session["qpc_frequency"]
        latency = float(row["render_present_ms"])
        if 0 <= latency < 1000:
            renders.append((start + float(row["in_present_ms"]), start + latency))
    renders.sort()
    ends = [end for end, _ in renders]
    used = set()
    agreement = 0
    free, pending = [], []
    for at, _, published, slot, first, period, arrival, retired, available in shadow["events"]:
        if not (0 < published < arrival and available and 0 < slot and first > 0 and period > 0):
            continue
        # Last refresh strictly before the one that could use the new capture.
        ticks = math.ceil((arrival-first)/period)
        if ticks <= 0:
            continue
        deadline = first + (ticks-1)*period
        slack = deadline - max(slot, published)
        if slack >= 0:
            free.append((slack, retired))
            lo, hi = bisect_right(ends, at-1), bisect_right(ends, at+.002)
            if hi-lo != 1 or lo in used or retired not in (0, 1):
                continue
            used.add(lo)
            completion = renders[lo][1]
            agreement += (completion <= published) == bool(retired)
            if not retired:
                pending.append(deadline - max(slot, published, completion))
    # A sensitivity analysis, not a measured GPU cost or retirement time.
    result["room_ms"] = {
        str(cost): dict(ready=sum(r == 1 and s >= cost for s,r in free),
                        pending=sum(r == 0 and s >= cost for s,r in free))
        for cost in (0, 2, 4, 6, 8)
    }
    if used:
        result["completion_estimate"] = dict(
            matched=len(used), agreement=agreement, pending=len(pending),
            pending_room_ms={str(cost): sum(s >= cost for s in pending) for cost in (0, 2, 4, 6, 8)})
    return result


def verify_quality(session, compatible):
    """Check the player actually used the selected route throughout the comparison."""
    frames = session["overall"]["overlay_presents_ok"]
    require(session["effect_rate"]=="full" and not session["effect_prediction"]
            and session["neural_variant"]==0 and session["config"]["native_mode"]
            and session["config"]["hdr_active"] and session["capture"]["actual"]=="Window WGC"
            and session["presentation"]==("Compatible" if compatible else "Auto")
            and not session["opaque_fallbacks"] and frames>=20
            and session["opaque_frames"]==(0 if compatible else frames),
            "Unexpected HDR Quality route")
    gpu = not compatible and hybrid_grid(session["config"]["preset"])
    h = session["hybrid"]
    require((h["frames"]>=frames and not h["cpu_frames"]) if gpu else not h["frames"],
            "Unexpected Quality compositor")


def measure_arm(args, root, key, arm, env, rejected):
    # Only retry interrupted or invalid measurements, never a slow result.
    for attempt in range(args.retries + 1):
        trial = key if not attempt else f"{key}-retry{attempt}"
        hwnd = focused_target(args.pid, args.wait_focus)
        try:
            return run(args, root, trial, arm, hwnd, env)
        except ValueError as error:
            if str(error) not in ("Game left foreground during startup", "Focus lost during measurement",
                                   "Requested presentation path was not active"):
                raise
            rejected.append(dict(key=trial, arm=arm, reason=str(error)))
            save(root / "rejected.json", rejected)
            print(f"Rejected {trial}: {error}", flush=True)
            if attempt == args.retries:
                raise


def run(args, root, key, arm, hwnd, env):
    pulse = None
    paired = getattr(args, "display_events", False)
    trace = GameTrace(args.pid, root / (key+".csv"), present_mode=True) if paired else GameTrace(args.pid, root / (key+".csv"))
    plane = None
    dest = root / (key+".json")
    cmd = None
    if arm != "off":
        old = arm == "baseline"
        player = getattr(args, "lab_player", overlay.EXE_PATH)
        cmd = [args.baseline if old else player, "--config", fc.bundle("b") if old else args.bundle,
               "--hwnd", str(hwnd), "--always-visible", "--no-prefs", "--hide-menu", "--no-auto-preset",
               "--threads", "8", "--async", "--local-motion", "--capture", "dxgi" if arm=="dxgi" else "auto", "--native",
               "--preset", args.preset, "--session-seconds", str(args.seconds), "--session-log", dest]
        if arm == "adaptive":
            cmd.append("--adaptive-share-cpu")
        if getattr(args, "presentation_probe", False) and not old:
            cmd.append("--presentation-probe")
        # Keep named historical controls comparable after the automatic
        # presenter became the default. The baseline can be an older player.
        if arm == "current-framewarp":
            # Timed sessions need an explicit override for the normal player route.
            cmd.append("--framewarp-auto")
        elif arm in RENDERER_TRIALS:
            cmd.extend(RENDERER_TRIALS[arm])
            if getattr(args,"dx12_queue_trace",False):
                cmd.append("--dx12-dispatch-probe" if args.dx12_dispatch_probe else "--dx12-queue-trace")
        elif arm in OPAQUE_TRIALS:
            cmd.append(OPAQUE_TRIALS[arm])
        elif not old and arm not in ("current","quality") and not arm.startswith("hybrid"):
            cmd+=["--presentation","compatible"]
        if arm.startswith("hybrid"):
            cmd.append("--hybrid")
            if arm in SCANOUT_TESTS:
                cmd.append("--scanout" if arm=="hybrid-scanout" else "--opaque-dxgi")
            if arm=="hybrid-early":
                cmd.append("--hybrid-early")
            if arm=="hybrid-one":
                cmd.extend(["--readback-stall","--present-queue","1"])
            if arm=="hybrid-mailbox":
                cmd.append("--present-mailbox")
            if arm=="hybrid-raw":
                cmd.append("--no-regional-motion")
        if args.audit_pan:
            cmd.append("--audit-pan")
        if arm in MODES:
            depth, queue = MODES[arm]
            cmd.extend(["--readback-depth", depth, "--present-queue", str(queue)])
            cmd.extend(readback_args(arm,args.readback_profile))
    trace.start(args.seconds)
    try:
        time.sleep(.6)
        require(trace.proc and trace.proc.poll() is None, "PresentMon failed to start")
        require(foreground(hwnd,args.pid), "Game left foreground during startup")
        wall_start_ms = time.time() * 1000.0
        start = tick()
        with (root / (key+".log")).open("wb") as out:
            proc = subprocess.Popen(cmd, cwd=ROOT, env=env, stdout=out, stderr=subprocess.STDOUT) if cmd else None
            deadline = time.monotonic()+args.seconds
            pulse_at = time.monotonic()+8
            try:
                if paired and proc:
                    plane=GameTrace(proc.pid, root / (key+".overlay.csv"), present_mode=True)
                    plane.start(args.seconds+4)
                while (proc.poll() is None if proc else time.monotonic() < deadline):
                    require(foreground(hwnd,args.pid), "Focus lost during measurement")
                    require(time.monotonic() < deadline+50, "Overlay timeout")
                    if args.gpu_pulse and pulse is None and time.monotonic() >= pulse_at:
                        pulse = subprocess.Popen([args.pulse_exe, str(args.gpu_pulse)],
                                                 stdout=subprocess.PIPE, creationflags=subprocess.CREATE_NO_WINDOW)
                    time.sleep(.05)
            finally:
                if pulse is not None and pulse.poll() is None:
                    pulse.terminate()
                    pulse.wait(timeout=5)
                if proc and proc.poll() is None:
                    proc.terminate()
                    proc.wait(timeout=5)
        end = tick()
        wall_end_ms = time.time() * 1000.0
        # The service can take several seconds to deliver the final batch.
        # Focus after the measured window has closed cannot change that data.
        require(foreground(hwnd,args.pid), "Focus lost during measurement")
    finally:
        if plane:
            plane.stop()
        trace.stop()
    admission_failure = False
    energy = None
    if cmd:
        require(proc.returncode == 0, "Overlay failed")
        session = read(dest)
        if getattr(args, "power", None):
            energy = save_energy(dest, session, args.power)
        require(session["config"]["enabled"] and session["config"]["preset"] == args.preset
                and not session["config"]["sync_mode"] and session["config"]["local_motion"]
                and (session["counters"]["npu_calls"] == 0 if passthrough_control(arm)
                     else session["counters"]["npu_calls"] > 4), "Invalid overlay run")
        if arm == "current-framewarp":
            verify_player_framewarp(session)
        if arm in MODES:
            try:
                verify(session, *MODES[arm], arm, args.readback_profile)
            except ValueError as error:
                # Preserve all arms in a controlled stress test, including failures.
                # The strict comparison still rejects any admission fallback.
                if not args.gpu_pulse or str(error)!="Requested presentation path was not active":
                    raise
                admission_failure = True
        if args.audit_pan:
            require(session["live_stages_ms"].get("pan_audit"), "Missing pan measurements")
    else:
        freq = ct.c_longlong()
        ct.windll.kernel32.QueryPerformanceFrequency(ct.byref(freq))
        session = dict(qpc_window=[start,end], qpc_frequency=freq.value, elapsed_s=(end-start)/freq.value,
                       wall_window_epoch_ms=[wall_start_ms, wall_end_ms])
        save(dest,session)
        if getattr(args, "power", None):
            energy = save_energy(dest, session, args.power)
    game = trace.summarize(session)
    managed = arm=="hybrid-scanout"
    composition = None
    if managed:
        from scripts.composition_lab import analyze
        composition = analyze(session)
        require(composition["presents"]==session["overall"]["overlay_presents_ok"],
                "Missing presentation-manager submissions")
    matched = None
    if paired:
        from scripts.display_lab import trace_summary
        lo,hi=session["qpc_window"]
        hz=session["qpc_frequency"]
        window=dict(qpc_window=[lo+hz,hi-3*hz],qpc_frequency=hz)
        displays=dict(source=trace_summary(trace,window),**window)
        if arm in SCANOUT_TESTS or session.get("opaque_frames",0):
            game=check_covered_source(game, displays["source"])
        if managed:
            displays["whole_session_composition"]=composition
        if plane:
            displays["overlay"]=trace_summary(plane,window)
            if getattr(args, "presentation_probe", False) and not old and not plane.reason:
                from scripts.presentation_audit import from_csv
                try:
                    displays["audit"]=from_csv(session, plane.path, window["qpc_window"], plane.pid)
                except (ValueError, KeyError, OSError) as error:
                    displays["audit"]=dict(unavailable=str(error))
        matched = matched_game_metrics(game, displays, session)
        displays["matched_game"] = matched
        if matched["anomalies"]:
            print(f"Warning {key}: {matched['anomalies']}", flush=True)
        save(root/(key+".display.json"),displays)
    if not paired and session.get("opaque_frames",0):
        game=check_covered_source(game,{})
    if arm in RENDERER_TRIALS:
        verify_renderer(session, arm)
        gate = session["live_stages_ms"]["admission"]
        admission_failure = bool(gate["fallback"] or gate["timeouts"])
    if arm in ("quality","compatible",*OPAQUE_TRIALS):
        verify_quality(session,arm=="compatible")
        if arm!="compatible":
            verify_submission(session,arm)
    if arm.startswith("hybrid"):
        h=session["hybrid"]
        if arm=="hybrid-early":
            require(h["early_offers"]>0, "No early proxy handoffs")
        admission=session["live_stages_ms"]["admission"]
        require(not admission["timeouts"] and not admission["fallback"] and (managed or admission["attached"]),
                "Hybrid presentation timeout or fallback")
        if arm=="hybrid-opaque":
            require(session.get("opaque_frames",0)==session["overall"]["overlay_presents_ok"]
                    and not session["opaque_fallbacks"],"Opaque presentation fallback")
        require(session.get("opaque_dxgi",False)==(arm=="hybrid-opaque")
                and session["present_queue"]==(1 if arm=="hybrid-one" else 2)
                and session["present_sync_interval"]==int(arm!="hybrid-mailbox")
                and session["regional_motion"]==(arm!="hybrid-raw"), "Hybrid settings changed")
        require(h["frames"]>20 and h["frames"]>h["unedited"] and h["offers"]>5 and not h["cpu_frames"]
                and session["capture"]["actual"]=="Window WGC" and not session["hybrid_check"],
                "Hybrid inactive or interrupted: "+h["reason"])
    # Occluded game presents can vanish from PresentMon. Retain the independent
    # overlay measurements without filling in or certifying the game timings.
    if arm not in SCANOUT_TESTS and not session.get("opaque_frames",0):
        require(game["status"]=="measured", game.get("reason","No game timing"))
    if args.gpu_pulse:
        require(pulse is not None and pulse.returncode == 0, "Incomplete GPU pulse")
        first, last, frequency, batches = map(int, pulse.communicate()[0].split())
        lo, hi = session["qpc_window"]
        require(frequency==session["qpc_frequency"] and batches>=5 and
                lo+3*frequency < first < last < hi-3*frequency and
                5*frequency <= last-first <= 6*frequency, "Invalid GPU pulse timing")
        save(root / (key+".pulse.json"), dict(start=first, end=last, frequency=frequency,
                                             batches=batches, copies=args.gpu_pulse))
    stats = session.get("overall",{})
    power_rails = ((energy or {}).get("rails") or (energy or {}).get("window_power") or {})
    soc_w = (power_rails.get("SOC") or {}).get("mean_w")
    if (session.get("hybrid", {}).get("overlap_redraw_shadow", {}).get("frames")
            and plane and not plane.reason and plane.path.is_file()):
        with plane.path.open(encoding="utf-8-sig", newline="") as trace_file:
            redraw = redraw_opportunities(session, csv.DictReader(trace_file))
    else:
        redraw = redraw_opportunities(session)
    return dict(key=key, arm=arm, renderer=game, matched_game=matched, composition=composition,
                soc_w=soc_w, redraw=redraw,
                presentation=session.get("presentation"), effect_rate=session.get("effect_rate"),
                opaque_frames=session.get("opaque_frames"), gpu_frames=session.get("hybrid",{}).get("frames"),
                admission_failure=admission_failure, resolution=session.get("resolution"),
                queue=summarize(samples(session)) if session.get("readback_trace") else None,
                hdr=session.get("config",{}).get("hdr_active"),
                stages={k:session.get("live_stages_ms",{}).get(k) for k in
                        ("map","readback","pre_wait","request_to_map","pan_audit","gpu_copy","ring","compose","upload","present","admission","admission_wait",
                         "request_age","refresh_compose","refresh_upload","readback_future","readback_elapsed",
                         "capture_buffers","interval_after","drained_older")},
                capture=session.get("capture",{}).get("actual"), shared=session.get("effective_share_cpu"),
                thermal=session.get("thermal_state"), reduced=session.get("reduced_helper_decisions",0),
                overlay={k:stats.get(k) for k in ("overlay_gap_p99_ms","overlay_gaps_over_50ms",
                    "overlay_gap_max_ms","overlay_gaps_over_80ms","overlay_gaps_over_100ms",
                    "qnn_ms_med","fresh_corrections_per_s","correction_age_p95_ms","source_to_present_p95_ms",
                    "source_age_coverage","overlay_presents_ok","suppressed_edits")})


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--pid",type=int,required=True)
    ap.add_argument("--dx12-queue-trace",action="store_true",help="Collect calibrated DX12 and capture timings")
    ap.add_argument("--dx12-dispatch-probe",action="store_true",help="Add a source-independent marker to queue tracing")
    ap.add_argument("--gpu-clock", action="store_true", help="Log WDDM engine frequency by QPC")
    ap.add_argument("--thermal-samples",action="store_true",help="Collect thermal zone and processor limits once per second")
    ap.add_argument("--measure-energy",action="store_true",help="Record native power rails and per-session gross energy")
    ap.add_argument("--baseline",type=Path)
    ap.add_argument("--bundle",type=Path,required=True)
    ap.add_argument("--seconds",type=int,default=12)
    ap.add_argument("--rounds",type=int,default=2)
    ap.add_argument("--gpu-pulse",type=int,default=0,
                    help="Five seconds of offscreen GPU contention, 1-96 copies per batch")
    ap.add_argument("--retries",type=int,default=0,choices=range(4),
                    help="Retry focus loss or presentation fallback, preserving each rejected attempt")
    ap.add_argument("--wait-focus",type=int,default=0,help="Seconds to wait for the game before each run")
    ap.add_argument("--preset",default="2x_320_384")
    ap.add_argument("--readback-profile",action="store_true",help="Collect GPU timestamps and verify reused grids")
    ap.add_argument("--audit-pan",action="store_true",help="Count coherent horizontal shifts per second on live captures")
    ap.add_argument("--display-events",action="store_true",help="Record independent PresentMon histories for the game and overlay")
    ap.add_argument("--presentation-probe",action="store_true",help="Log DXGI presentation IDs and media statistics for each Async Present1")
    ap.add_argument("--arms",nargs="+",choices=("off","baseline","current","current-framewarp","quality",*RENDERER_TRIALS,*OPAQUE_TRIALS,"compatible","adaptive","dxgi","hybrid","hybrid-mailbox","hybrid-raw","hybrid-one","hybrid-early",*sorted(SCANOUT_TESTS),*MODES),
                    default=["off","baseline","current"])
    from scripts.presentation_modes import check_retired_renderers
    ap.add_argument("--include-retired", action="store_true", help="Allow historical renderer controls")
    args = ap.parse_args()
    check_retired_renderers(ap, args.arms, args.include_retired)
    if "current-framewarp" in args.arms and (args.presentation_probe or not args.display_events):
        ap.error("current-framewarp requires --display-events without --presentation-probe")
    args.dx12_queue_trace |= args.dx12_dispatch_probe
    if args.dx12_dispatch_probe and any(a.endswith(("-compute","-adaptive","-backoff","-predict","-overlap"))
                                         for a in args.arms):
        ap.error("Independent direct marker cannot precede a compute proxy")
    if args.dx12_queue_trace and not all(a.startswith("dx12") for a in args.arms):
        ap.error("Queue profiling requires DX12 arms")
    if (SCANOUT_TESTS | {"quality",*OPAQUE_TRIALS,*RENDERER_TRIALS}).intersection(args.arms) and not args.display_events:
        ap.error("Opaque presenters require --display-events to check covered-source timing")
    if "hybrid-scanout" in args.arms:
        from scripts.composition_lab import PLAYER
        if not PLAYER.is_file() or args.seconds>90:
            ap.error("Build scripts.composition_lab --build-player and use --display-events for 9-90 seconds")
        if args.presentation_probe and "hybrid-scanout" in args.arms:
            ap.error("The DXGI presentation probe cannot observe presentation-manager buffers")
        args.lab_player = PLAYER
    if args.display_events and args.seconds < 9:
        ap.error("Use at least nine seconds for the common display window")
    if SLOT_PROBES.intersection(args.arms) and not set(args.arms)<=SLOT_PROBES:
        ap.error("Compare slot observers only with other slot observers")
    if PROBED.intersection(args.arms) and not set(args.arms) <= PROBED:
        ap.error("Compare completion probes only with other instrumented schedules")
    if args.gpu_clock and not PROBED.intersection(args.arms):
        ap.error("Use an instrumented schedule with --gpu-clock")
    if args.gpu_pulse:
        require(1<=args.gpu_pulse<=96 and args.seconds>=19 and not args.retries and
                set(args.arms)<=set(MODES), "Pulse needs 1-96 copies, 19+ seconds, named modes and no retries")
        args.pulse_exe = build_pulse()
    require("baseline" not in args.arms or args.baseline, "Supply --baseline for the baseline arm")
    require(not args.audit_pan or not {"off","baseline"}.intersection(args.arms), "Pan audit needs the current player")
    require(args.pid>0 and 4<=args.seconds<=3600 and args.rounds>0 and args.wait_focus>=0 and len(set(args.arms))==len(args.arms),
            "Use a game PID, 4–3600 seconds, positive rounds and distinct arms")
    root = ROOT/"results/pace-game"/str(time.time_ns())
    root.mkdir(parents=True)
    print(root.name,flush=True)
    env=fc.sdk_htp_environment(fc.resolve_runtime_sdk()[0])
    if set(args.arms).intersection(RENDERER_TRIALS) or args.display_events:
        save(root/"renderer_run.json", dict(player=digest(overlay.EXE_PATH), arms=args.arms,
                                           rounds=args.rounds, seconds=args.seconds,
                                           hags=hags_registry_state()))
    rows, rejected=[], []
    with fc.device(), thermal_samples(root,args.thermal_samples), clock_samples(root/"clock.json", args.gpu_clock), \
            power_samples(root,args.measure_energy) as power:
        args.power=power
        ct.windll.user32.GetForegroundWindow.restype=ct.c_void_p
        for i in range(args.rounds):
            for arm in trial_order(args.arms,i):
                key=f"{i}-{arm}"
                row=measure_arm(args,root,key,arm,env,rejected)
                rows.append(row)
                save(root/"summary.json",rows)
                print(key,json.dumps(row),flush=True)


if __name__=="__main__":
    main()
