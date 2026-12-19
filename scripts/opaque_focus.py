"""Opt-in live Alt+Tab test on two generated windows. Never target a game."""
import argparse
import ctypes as ct
import subprocess
import time
from contextlib import contextmanager, ExitStack

from scripts import fidelity_control as fc, run_universal_overlay as overlay
from scripts.pace_dx11 import fixture
from scripts.tune_npu_strips import require, read, save


def until(predicate, timeout, message):
    start = time.perf_counter()
    while not predicate():
        require(time.perf_counter()-start < timeout, message)
        time.sleep(.005)
    return round(1000*(time.perf_counter()-start), 2)


def owner(ui, hwnd):
    pid = ct.c_ulong()
    ui.GetWindowThreadProcessId(ct.c_void_p(hwnd), ct.byref(pid))
    return pid.value


@contextmanager
def card(ui, exe, role):
    proc = subprocess.Popen([exe, role], stdout=subprocess.PIPE, text=True)
    try:
        hwnd = int(proc.stdout.readline())
        require(owner(ui, hwnd) == proc.pid, "Fixture not available")
        until(lambda: ui.GetForegroundWindow() == hwnd, 2, "Test window did not receive focus")
        yield hwnd, proc.pid
    finally:
        if proc.poll() is None:
            proc.terminate()
        proc.communicate(timeout=5)


def switch(ui, current, other):
    # Send only one complete shortcut while the expected fixture owns focus.
    # No retries, global input hooks, or arbitrary target window selection.
    require(all(owner(ui, h) == pid and ui.IsWindowVisible(ct.c_void_p(h))
                for h, pid in (current, other)), "Test pair was closed")
    require(not any(ui.GetAsyncKeyState(k) & 0x8000 for k in (9,16,17,18,91,92)), "Modifier held")
    require(ui.GetForegroundWindow() == current[0], "Unexpected foreground window")
    class Key(ct.Structure):
        _fields_ = [("kind",ct.c_uint),("pad",ct.c_uint),("vk",ct.c_ushort),
                    ("scan",ct.c_ushort),("flags",ct.c_uint),("tail",ct.c_ubyte*24)]
    # sizeof(INPUT) on Windows ARM64, including the MOUSEINPUT union.
    keys = (Key*4)(Key(kind=1,vk=18), Key(kind=1,vk=9),
                   Key(kind=1,vk=9,flags=2), Key(kind=1,vk=18,flags=2))
    require(ui.SendInput(4, keys, ct.sizeof(Key)) == 4, "Alt+Tab unavailable")
    until(lambda: ui.GetForegroundWindow() == other[0], 2, "Alt+Tab left the test pair")


def run(cpu=False):
    ui = ct.WinDLL("user32")
    ui.GetForegroundWindow.restype = ui.FindWindowExW.restype = ct.c_void_p
    path = fc.ROOT / "results" / "opaque" / str(time.time_ns())
    path.mkdir(parents=True)
    print(path.name, flush=True)
    env = fc.sdk_htp_environment(fc.resolve_runtime_sdk()[0])
    exe = fixture()
    with fc.device(), ExitStack() as active:
        away = active.enter_context(card(ui, exe, "away"))
        target = active.enter_context(card(ui, exe, "focus"))
        dest = path / "session.json"
        cmd = [overlay.EXE_PATH,"--config",fc.bundle("b"),"--hwnd",str(target[0]),"--no-prefs",
               "--hide-menu","--no-auto-preset","--threads","8","--async","--local-motion",
               "--capture","wgc","--preset","1x_448" if cpu else "2x_320_384",
               "--session-seconds","14","--session-log",dest,"--presentation-probe"]
        timings = []
        with (path/"player.log").open("wb") as stream:
            player = subprocess.Popen(cmd, cwd=fc.ROOT, env=env, stdout=stream, stderr=subprocess.STDOUT)
            try:
                def visible():
                    hwnd = None
                    while True:
                        hwnd = ui.FindWindowExW(None, ct.c_void_p(hwnd), "UniversalHexagonClickThroughOverlay", None)
                        if not hwnd:
                            return False
                        if owner(ui, hwnd) == player.pid:
                            return bool(ui.IsWindowVisible(ct.c_void_p(hwnd)))
                until(visible, 9, "Missing player overlay")
                for delay in (.8, .35, 1.1):
                    time.sleep(1)
                    switch(ui, target, away)
                    hide = until(lambda: not visible(), 1, "Overlay remained over other app")
                    time.sleep(delay)
                    require(not visible(), "Overlay resurfaced while away")
                    switch(ui, away, target)
                    show = until(visible, 2, "Overlay did not recover")
                    timings.append(dict(hide_ms=hide, show_ms=show))
                    save(path/"transitions.json", timings)
                require(player.wait(timeout=18)==0, "Player failed")
            finally:
                if player.poll() is None:
                    player.terminate()
                    player.wait(timeout=5)
        s = read(dest)
        require(s["presentation"]=="Auto" and s["opaque_frames"]>50 and not s["opaque_fallbacks"]
                and (bool(s["hybrid"]["frames"])!=cpu)
                and s["capture"]["actual"]=="Window WGC", "Opaque route not maintained")
        print(timings, s["opaque_frames"], flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--switch-test-windows", action="store_true", required=True)
    parser.add_argument("--cpu",action="store_true",help="Exercise automatic opaque CPU composition on 448")
    run(parser.parse_args().cpu)
