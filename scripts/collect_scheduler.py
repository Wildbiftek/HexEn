"""Run the isolated, time-limited HexEn scheduler collector on Windows."""
import argparse
import ctypes as ct
import os
import shutil
from pathlib import Path
import subprocess
import uuid
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
import threading
from ctypes import wintypes as wt

ROOT = Path(__file__).resolve().parents[1]
HOME = ROOT / "results" / "scheduler"


def is_elevated() -> bool:
    if os.name != "nt":
        return False
    try:
        return bool(ct.WinDLL("shell32").IsUserAnAdmin())
    except Exception:
        return False


def build(fixtures=None, *, async_player=False, lpac_pair=False, dxgi_clock=False):
    from scripts.run_universal_overlay import COMPILER
    if sum(bool(x) for x in (fixtures, async_player, lpac_pair, dxgi_clock)) > 1:
        raise ValueError("Choose a single collector")
    HOME.mkdir(parents=True, exist_ok=True)
    target = HOME / ("hexen_fixture_gpu.exe" if fixtures else "hexen_scheduler.exe")
    flags = []
    libs = ["-ladvapi32"]
    if dxgi_clock:
        target = HOME / "hexen_present_clock.exe"
        flags.append("-DHEXEN_DXGI_CLOCK")
    elif async_player:
        target = HOME / "hexen_async_gpu.exe"
        flags.append("-DHEXEN_ASYNC_PLAYER")
    elif lpac_pair:
        target = HOME / "hexen_lpac_gpu.exe"
        flags.append("-DHEXEN_LPAC_PAIR")
        libs.append("-ltdh")
    if fixtures:
        import re
        for name, path in zip(("card", "pulse"), fixtures, strict=True):
            if not re.fullmatch(name+r"-[0-9a-f]{16}(?:-[0-9a-f]{16})?\.exe", path.name):
                raise ValueError("Unexpected fixture")
            flags.append(f'-DHEXEN_{name.upper()}=L"{path.name}"')
    subprocess.run([COMPILER, "-std=c++17", "-O2", "-static", "-municode", "-D_WIN32_WINNT=0x0A00",
                    *flags, ROOT / "native" / "scheduler_probe.cpp", "-o", target, *libs], check=True)
    return target


def collect(target, output, elevate, ready=None, extra_args=()):
    kernel = ct.WinDLL("kernel32", use_last_error=True)
    shell = ct.WinDLL("shell32", use_last_error=True)
    kernel.CreateNamedPipeW.restype = wt.HANDLE
    shell.ShellExecuteW.restype = wt.HINSTANCE
    token = uuid.uuid4().hex
    pipe = kernel.CreateNamedPipeW(r"\\.\pipe\HexEnTiming-" + token, 1 | 0x80000, 8, 1, 0, 65536, 0, None)
    if pipe == wt.HANDLE(-1).value:
        raise ct.WinError(ct.get_last_error())
    handle = wt.HANDLE(pipe)
    try:
        # Only the separately compiled native ETW reader requests elevation.
        params = " ".join([token, *(str(x) for x in extra_args)])
        code = shell.ShellExecuteW(None, "runas" if elevate else "open", str(target), params, str(HOME), 0)
        if not code or code <= 32:
            raise RuntimeError(f"Scheduler probe launch failed ({code})")
        if not kernel.ConnectNamedPipe(handle, None) and ct.get_last_error() != 535:
            raise ct.WinError(ct.get_last_error())
        buf = ct.create_string_buffer(65536)
        n = wt.DWORD()
        with output.open("xb") as stream:
            while kernel.ReadFile(handle, buf, len(buf), ct.byref(n), None):
                if not n.value:
                    break
                data = buf.raw[:n.value]
                if stream.tell() == 0:
                    print(data.splitlines()[0].decode(), flush=True)
                stream.write(data)
                stream.flush()
                if ready is not None:
                    ready.set()
            if ct.get_last_error() != 109:
                raise ct.WinError(ct.get_last_error())
    finally:
        kernel.CloseHandle(handle)


@contextmanager
def synthetic_gpu(output, card, pulse):
    """One short GPU-only ETW session across a bounded synthetic series."""
    exe = build((card, pulse))
    ready = threading.Event()
    with ThreadPoolExecutor(max_workers=1) as pool:
        reader = pool.submit(collect, exe, output, True, ready)
        while not ready.wait(.2):
            if reader.done():
                reader.result()
                raise RuntimeError("Missing scheduler header")
        with output.open("rb") as stream:
            if not stream.readline().endswith(b",50,0\n"):
                raise RuntimeError("GPU scheduler unavailable")
        yield
        reader.result()
        with output.open("rb") as stream:
            last = None
            for last in stream:
                pass
            if last != b"end,0,0,0,0,0\n":
                raise RuntimeError("Incomplete scheduler trace")


@contextmanager
def live_gpu(output, game_pid, include_dwm=False, elevate=True, *, async_player=False):
    """Bounded opt-in GPU-only ETW DxgKrnl session correlating HexEn and one target PID."""
    pid_int = int(game_pid)
    if pid_int <= 0:
        raise ValueError("Invalid target game PID")
    if async_player and include_dwm:
        raise ValueError("Async tracing excludes DWM")
    exe = build(async_player=async_player)
    extra = (str(pid_int), "dwm") if include_dwm else (str(pid_int),)
    ready = threading.Event()
    with ThreadPoolExecutor(max_workers=1) as pool:
        reader = pool.submit(collect, exe, output, elevate, ready, extra)
        while not ready.wait(.2):
            if reader.done():
                reader.result()
                raise RuntimeError("Missing scheduler header")
        with output.open("rb") as stream:
            if not stream.readline().endswith(b",50,0\n"):
                raise RuntimeError("GPU scheduler unavailable")
        yield
        reader.result()
        with output.open("rb") as stream:
            last = None
            for last in stream:
                pass
        if not last or not last.endswith(b"end,0,0,0,0,0\n"):
            raise RuntimeError("Incomplete live scheduler trace")


@contextmanager
def lpac_gpu(output: Path, pid1: int, pid2: int = 0, *, elevate: bool = False):
    """Bounded GPU-only ETW session correlating up to two LPAC test PIDs."""
    p1 = int(pid1)
    p2 = int(pid2)
    if p1 <= 0 or p2 < 0:
        raise ValueError("Invalid target LPAC PID")
    exe = build(lpac_pair=True)
    extra = (str(p1), str(p2)) if p2 > 0 else (str(p1),)
    ready = threading.Event()
    with ThreadPoolExecutor(max_workers=1) as pool:
        reader = pool.submit(collect, exe, output, elevate, ready, extra)
        while not ready.wait(.2):
            if reader.done():
                reader.result()
                raise RuntimeError("Missing LPAC scheduler header")
        with output.open("rb") as stream:
            hdr = stream.readline()
        if hdr.endswith(b",50,5\n"):
            reader.result()
            raise PermissionError("DxgKrnl ETW requires an elevated session (ERROR_ACCESS_DENIED)")
        if not hdr.endswith(b",50,0\n"):
            reader.result()
            raise RuntimeError(f"GPU scheduler unavailable ({hdr.decode(errors='replace').strip()})")
        yield
        reader.result()
        with output.open("rb") as stream:
            last = None
            for last in stream:
                pass
            if last != b"end,0,0,0,0,0\n":
                raise RuntimeError("Incomplete LPAC scheduler trace")


def gpuview_etl_plan(out_etl: Path, instance_name: str = "HexEnLPAC") -> dict:
    """Inspect Windows Performance Toolkit availability and return safe WPR/GPUView commands."""
    wpr = shutil.which("wpr.exe")
    gpuview = shutil.which("GPUView.exe")
    wpa = shutil.which("wpa.exe")
    elevated = is_elevated()
    reason = "ready" if (wpr and elevated) else ("wpr_missing" if not wpr else "elevation_required")
    return {
        "captured": False,
        "reason": reason,
        "elevated": elevated,
        "etl_path": str(out_etl),
        "instance_name": instance_name,
        "wpr_path": wpr,
        "gpuview_installed": bool(gpuview),
        "gpuview_path": gpuview,
        "wpa_installed": bool(wpa),
        "commands": {
            "start": f"wpr.exe -start GPU -filemode -instancename {instance_name}",
            "stop": f'wpr.exe -stop "{out_etl}" -instancename {instance_name}',
            "cancel": f"wpr.exe -cancel -instancename {instance_name}",
            "inspect": f'GPUView.exe "{out_etl}"' if gpuview else f'wpa.exe "{out_etl}"' if wpa else f'wpr.exe -status {instance_name}',
        },
    }


@contextmanager
def gpuview_etl(out_etl: Path, instance_name: str = "HexEnLPAC"):
    """Capture a bounded GPUView-compatible WPR ETL when elevated; otherwise return structured plan."""
    plan = gpuview_etl_plan(out_etl, instance_name=instance_name)
    if plan["reason"] != "ready":
        yield plan
        return
    out_etl = Path(out_etl)
    out_etl.parent.mkdir(parents=True, exist_ok=True)
    started = False
    try:
        subprocess.run(["wpr.exe", "-start", "GPU", "-filemode", "-instancename", instance_name],
                       check=True, capture_output=True, text=True, timeout=30)
        started = True
        yield plan
    except Exception:
        if started:
            subprocess.run(["wpr.exe", "-cancel", "-instancename", instance_name],
                           capture_output=True, text=True, timeout=20)
        raise
    else:
        if started:
            subprocess.run(["wpr.exe", "-stop", str(out_etl), "-instancename", instance_name],
                           check=True, capture_output=True, text=True, timeout=60)
            plan["captured"] = out_etl.is_file()
            plan["reason"] = "captured" if plan["captured"] else "stop_missing_file"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--elevate", action="store_true", help="Request Windows approval for the ETW collector only")
    args = parser.parse_args()
    if os.name != "nt":
        parser.error("Requires Windows")
    exe = build()
    output = HOME / (uuid.uuid4().hex + ".csv")
    print(output.name, flush=True)
    collect(exe, output, args.elevate)
    with output.open("rb") as f:
        first = f.readline()
        last = first
        for last in f:
            pass
    print(last.decode().strip(), flush=True)
    if not first.endswith(b",0,0\n") or last != b"end,0,0,0,0,0\n":
        raise SystemExit("Incomplete or unavailable scheduler trace")


if __name__ == "__main__":
    main()
