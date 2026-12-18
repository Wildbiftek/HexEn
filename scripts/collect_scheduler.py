"""Run the isolated, time-limited HexEn scheduler collector on Windows."""
import argparse
import ctypes as ct
import os
from pathlib import Path
import subprocess
import uuid
from ctypes import wintypes as wt

ROOT = Path(__file__).resolve().parents[1]
HOME = ROOT / "results" / "scheduler"


def build():
    from scripts.run_universal_overlay import COMPILER
    HOME.mkdir(parents=True, exist_ok=True)
    target = HOME / "hexen_scheduler.exe"
    subprocess.run([COMPILER, "-std=c++17", "-O2", "-static", "-municode", "-D_WIN32_WINNT=0x0A00",
                    ROOT / "native" / "scheduler_probe.cpp", "-o", target, "-ladvapi32"], check=True)
    return target


def collect(target, output, elevate):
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
        code = shell.ShellExecuteW(None, "runas" if elevate else "open", str(target), token, str(HOME), 0)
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
            if ct.get_last_error() != 109:
                raise ct.WinError(ct.get_last_error())
    finally:
        kernel.CloseHandle(handle)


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
