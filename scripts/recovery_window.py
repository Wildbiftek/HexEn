"""Exercise the normal Auto player with a generated, resizable HDR window."""
import argparse
import ctypes
import json
import subprocess
import time

from scripts.async_duel import ROOT, fc, fixture, generated_source
from scripts.run_universal_overlay import EXE_PATH


def check_session(session, fault):
    """Verify the final state separately from notification and fault coverage."""
    ov = session["overlap_recovery"]
    npu = session["npu_recovery"]
    counts = session["renderer_counts"]
    # The aggregate final window spans up to a minute and can conceal a
    # stalled last 30 seconds. Ignore only a partial closing second.
    tail = next((b for b in reversed(session["buckets"]) if b["duration_s"] >= 1), None)
    if not (ov and npu and ov["overlap_ever_succeeded"] and counts["dx12"] > 0
            and session["config"]["hdr_active"] and session["capture"]["actual"] == "Window WGC"
            and not (ov["overlap_suspended"] or ov["session_dx12_disabled"] or session["dx12_failed"])
            and not (npu["degraded_passthrough"] or npu["status_message"])
            and tail and tail["overlay_presents_ok"] and tail["fresh_corrections"]):
        raise ValueError("No healthy final HDR Overlap window with fresh corrections")
    if fault == "npu" and npu["rebuilds_succeeded"] != 1:
        raise ValueError("Missing single NPU rebuild")
    if fault == "slot" and not ov["total_faults"]:
        raise ValueError("Missing injected slot fault")
    return dict(renderers=counts, notifications=ov["unlock_events"], resets=ov["unlock_resume_resets"],
                rebuilds=npu["rebuilds_succeeded"], final_fresh=tail["fresh_corrections"],
                buckets=[(b["window_end_s"], b["overlay_presents_ok"], b["fresh_corrections"])
                         for b in session["buckets"]])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--seconds", type=int, default=20)
    parser.add_argument("--interactive", action="store_true", help="Allow Alt+Tab to the generated window")
    parser.add_argument("--fault", choices=("none", "slot", "npu"), default="none")
    args = parser.parse_args()
    if not 15 <= args.seconds <= 300:
        parser.error("Use 15 to 300 seconds")
    args.focus_probe, args.source_interval, args.load = args.interactive, 4, 19
    args.source_lifetime = args.seconds + 60
    dest = ROOT / "results" / "recovery-window" / str(time.time_ns()) / "session.json"
    dest.parent.mkdir(parents=True)
    print(dest.relative_to(ROOT), flush=True)
    env = fc.sdk_htp_environment(fc.resolve_runtime_sdk()[0])
    user = ctypes.WinDLL("user32")
    user.SetProcessDpiAwarenessContext(ctypes.c_void_p(-4))
    with fc.device(), generated_source(fixture(), dest, args) as (hwnd, card):
        cmd = [EXE_PATH, "--config", fc.bundle("b"), "--hwnd", str(hwnd),
               "--no-prefs", "--hide-menu", "--async", "--native", "--share-cpu",
               "--local-motion", "--capture", "wgc", "--no-auto-preset", "--threads", "8",
               "--preset", "2x_320_384", "--overlap-recovery", "--npu-recovery",
               "--session-seconds", str(args.seconds), "--session-log", dest]
        if not args.interactive:
            cmd.append("--always-visible")
        if args.fault == "npu":
            cmd.extend(["--inject-npu-fail", "5"])
        if args.fault == "slot":
            # The normal 30-second delay exceeds a short fault run. Accelerate
            # only this opt-in injection and give the player a real quiet moment.
            cmd.extend(["--inject-overlap-fault", "slot_stall:1", "--overlap-retry-base-ms", "500"])
        with dest.with_suffix(".log").open("wb") as log, subprocess.Popen(
                cmd, cwd=ROOT, env=env, stdout=log, stderr=subprocess.STDOUT) as player:
            try:
                for delay, w, h in ((.28, 1920, 1200), (.24, 2880, 1800)):
                    time.sleep(min(6, delay * args.seconds))
                    owner = ctypes.c_ulong()
                    user.GetWindowThreadProcessId(ctypes.c_void_p(hwnd), ctypes.byref(owner))
                    if card.poll() is not None or owner.value != card.pid:
                        raise RuntimeError("Fixture no longer present")
                    if args.fault == "slot" and w == 1920:
                        user.ShowWindowAsync(ctypes.c_void_p(hwnd), 6)  # SW_MINIMIZE
                        time.sleep(.8)
                        user.ShowWindowAsync(ctypes.c_void_p(hwnd), 4)  # SW_SHOWNOACTIVATE
                    if not user.SetWindowPos(ctypes.c_void_p(hwnd), 0, 0, 0, w, h, 0x14):
                        raise RuntimeError("Fixture resize failed")
                if player.wait(timeout=args.seconds + 45):
                    raise RuntimeError("Recovery player failed")
                if card.poll() is not None:
                    raise RuntimeError("Generated source exited before the player finished")
            finally:
                if player.poll() is None:
                    player.terminate()
    print(json.dumps(check_session(json.loads(dest.read_bytes()), args.fault)))


if __name__ == "__main__":
    main()
