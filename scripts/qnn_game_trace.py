"""Optional PresentMon counters matched to the captured game PID and overlay clock."""

import csv
import math
import os
from pathlib import Path
import subprocess
import tempfile


def percentiles(series):
    if not series:
        return None
    series.sort()
    return {label: round(series[math.ceil(len(series) * q) - 1], 4)
            for label, q in (("median", .5), ("p95", .95), ("p99", .99))}


class IncompleteGameClock(ValueError):
    """PresentMon producer events cannot establish a continuous cadence."""


def renderer_stats(path, pid, session):
    lo, hi = session["qpc_window"]
    freq = session["qpc_frequency"]
    duration = session["elapsed_s"]
    if (freq <= 0 or not 0 < lo < hi or not math.isfinite(duration)
            or abs((hi - lo) / freq - duration) > .25):
        raise ValueError("Invalid overlay clock window")
    first = previous = chain = None
    intervals, display, displayed_at = [], [], []
    dropped = 0
    with Path(path).open(encoding="utf-8-sig", newline="") as stream:
        for row in csv.DictReader(stream):
            if int(row["pid"]) != pid or int(row["qpc_frequency"]) != freq:
                raise ValueError("Inconsistent process or clock")
            tick = int(row["present_start_qpc"])
            if not lo <= tick <= hi:
                continue
            if row["dropped"] not in {"0", "1"}:
                raise ValueError("Invalid drop status")
            if previous is None:
                first, chain = tick, int(row["swap_chain_index"])
            else:
                if chain != int(row["swap_chain_index"]):
                    raise ValueError("Multiple active game swap chains")
                interval = 1000 * (tick - previous) / freq
                reported = float(row["between_presents_ms"])
                if interval <= 0 or not math.isfinite(reported) or abs(interval - reported) > .1:
                    raise IncompleteGameClock("Incomplete or unordered game frame stream")
                intervals.append(interval)
            previous = tick
            if row["dropped"] == "1":
                dropped += 1
            elif row["until_displayed_ms"]:
                delay = float(row["until_displayed_ms"])
                if not math.isfinite(delay) or delay < 0:
                    raise ValueError("Invalid display time")
                display.append(delay)
                displayed_at.append((tick-lo) / freq + delay * .001)
    if len(intervals) < 2:
        raise IncompleteGameClock("Insufficient game frames")
    span = previous - first
    if span < .80 * (hi - lo):
        raise IncompleteGameClock("Game presents cover under 80% of the session")
    # Submitted frames can exceed refresh. Do not present a partial series
    # of display timestamps as the game's displayed frame rate.
    shown_fps = None
    if len(displayed_at) >= 3 and len(displayed_at) + dropped == len(intervals) + 1:
        shown_span = max(displayed_at) - min(displayed_at)
        if shown_span >= .80 * duration:
            shown_fps = (len(displayed_at) - 1) / shown_span
    return dict(status="measured", pid=pid, presents=len(intervals) + 1, covered_s=span / freq,
                over_50_ms=sum(ms > 50 for ms in intervals), worst_gap_ms=round(max(intervals), 4),
                over_80_ms=sum(ms > 80 for ms in intervals), over_100_ms=sum(ms > 100 for ms in intervals),
                displayed_fps=shown_fps,
                fps=len(intervals) * freq / span, dropped=dropped,
                between_presents_ms=percentiles(intervals), present_to_display_ms=percentiles(display),
                displayed_samples=len(display))


def build_client(*, present_mode=False):
    from scripts.run_universal_overlay import ROOT, COMPILER

    compiler = COMPILER.with_name("x86_64-w64-mingw32-clang++.exe")
    sdk = Path("C:/Program Files/Intel/PresentMon/SDK")
    if not compiler.is_file() or not (sdk / "PresentMonAPI.h").is_file():
        raise FileNotFoundError("PresentMon SDK or LLVM-MinGW x64 cross-compiler missing")
    source = ROOT / "native/presentmon_service_client.cpp"
    target = ROOT / "results/qnn_sessions" / ("presentmon_mode.exe" if present_mode else "presentmon_service_client.exe")
    target.parent.mkdir(exist_ok=True, parents=True)
    if not target.exists() or target.stat().st_mtime_ns < source.stat().st_mtime_ns:
        with tempfile.TemporaryDirectory(dir=target.parent) as tmp:
            image = Path(tmp) / target.name
            subprocess.run([compiler, "-std=c++17", "-O2", "-static", "-D_WIN32_WINNT=0x0A00",
                            *(["-DHEXEN_PRESENT_MODE"] if present_mode else []),
                            "-I", sdk, source, "-o", image], check=True, timeout=120, cwd=ROOT)
            os.replace(image, target)
    return target


class GameTrace:
    def __init__(self, pid, path, *, present_mode=False):
        self.pid = pid
        self.present_mode = present_mode
        self.path = path
        self.proc = None
        self.reason = None

    def start(self, seconds):
        try:
            client = build_client(present_mode=True) if self.present_mode else build_client()
            with self.path.open("wb") as out:
                self.proc = subprocess.Popen(
                    [client, "--pid", str(self.pid), "--seconds", str(seconds + 60)],
                    stdout=out, stderr=subprocess.PIPE, stdin=subprocess.PIPE)
        except (OSError, subprocess.SubprocessError) as exc:
            self.reason = str(exc)

    def stop(self):
        if self.proc is None:
            return
        try:
            # communicate closes stdin and lets the client drain pending presents.
            _, err = self.proc.communicate(timeout=5)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.communicate()
            self.reason = "PresentMon did not finish"
            return
        if self.proc.returncode:
            self.reason = err.decode(errors="replace").strip()[-280:] or "No game frames"

    def summarize(self, session):
        if not self.reason:
            try:
                return renderer_stats(self.path, self.pid, session)
            except (OSError, KeyError, ValueError, TypeError, OverflowError, csv.Error) as exc:
                self.reason = str(exc)
        return dict(status="unavailable", reason=self.reason)
