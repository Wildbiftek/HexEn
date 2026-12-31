"""Foreground-guarded rotating idle-camera macro for repeatable live HexEn motion benchmarks.

Generates smooth, repeatable relative horizontal camera rotation via Win32 SendInput
(MOUSEEVENTF_MOVE, dy=0, zero clicks, zero absolute cursor teleports) strictly while the
target game HWND is the active foreground window.

Modes:
  off        Disabled (no input sent).
  orbit      Continuous constant-speed 360-degree horizontal camera rotation (+dx per tick).
  sweep      Symmetric back-and-forth horizontal sweep (+dx for sweep_half_s, -dx for
             sweep_half_s), maintaining zero net heading drift across arms while exercising
             both steady panning and direction reversals.
  var_speed  Deterministic tick-driven variable-speed sweep (smooth 0.4x..1.6x ramps,
             direction reversals, and short stops; exact zero net drift per 8 s cycle).

Standalone preview (5 s dry test inside an open game):
  python scripts/camera_macro.py --title "Kingdom Come" --mode orbit --dx 6 --hz 60 --seconds 5
"""
from __future__ import annotations

import argparse
import ctypes as ct
import ctypes.wintypes as wt
from dataclasses import dataclass
import math
import sys
import threading
import time
from typing import Callable

INPUT_MOUSE = 0
MOUSEEVENTF_MOVE = 0x0001
HEXEN_EXTRA_INFO = 0x4845584E  # 'HEXN'


class MOUSEINPUT(ct.Structure):
    _fields_ = [
        ("dx", wt.LONG),
        ("dy", wt.LONG),
        ("mouseData", wt.DWORD),
        ("dwFlags", wt.DWORD),
        ("time", wt.DWORD),
        ("dwExtraInfo", ct.c_size_t),
    ]


class KEYBDINPUT(ct.Structure):
    _fields_ = [
        ("wVk", wt.WORD),
        ("wScan", wt.WORD),
        ("dwFlags", wt.DWORD),
        ("time", wt.DWORD),
        ("dwExtraInfo", ct.c_size_t),
    ]


class HARDWAREINPUT(ct.Structure):
    _fields_ = [
        ("uMsg", wt.DWORD),
        ("wParamL", wt.WORD),
        ("wParamH", wt.WORD),
    ]


class _INPUT_UNION(ct.Union):
    _fields_ = [
        ("mi", MOUSEINPUT),
        ("ki", KEYBDINPUT),
        ("hi", HARDWAREINPUT),
    ]


class INPUT(ct.Structure):
    _anonymous_ = ("_u",)
    _fields_ = [
        ("type", wt.DWORD),
        ("_u", _INPUT_UNION),
    ]


@dataclass(frozen=True)
class CameraMacroConfig:
    mode: str = "off"          # "off" | "orbit" | "sweep" | "var_speed"
    dx: int = 6                # relative mouse pixels per tick (horizontal yaw)
    hz: float = 60.0           # tick frequency in Hz
    sweep_half_s: float = 2.5  # seconds per half-cycle in "sweep" mode
    require_foreground: bool = True

    def active(self) -> bool:
        return self.mode in ("orbit", "sweep", "var_speed") and self.dx != 0 and self.hz > 0.0


def _var_speed_cum_units(pos_in_cycle: int, n_cycle: int) -> float:
    """Exact closed-form cumulative speed integral within one 8 s var_speed cycle.

    Schedule (exact zero net drift per cycle):
      [0.00, 0.35): forward smooth ramp 0.4x -> 1.6x -> 0.4x
      [0.35, 0.50): short stop (0.0x)
      [0.50, 0.85): reverse smooth ramp -0.4x -> -1.6x -> -0.4x
      [0.85, 1.00): short stop (0.0x)
    """
    p1 = max(4, int(round(0.35 * n_cycle)))
    p2 = max(p1 + 2, int(round(0.50 * n_cycle)))
    p3 = min(n_cycle, p2 + p1)
    t = max(0, min(n_cycle, int(pos_in_cycle)))

    def ramp_integral(k: int, span: int) -> float:
        return float(k) - 0.6 * (float(span) / (2.0 * math.pi)) * math.sin(2.0 * math.pi * float(k) / float(span))

    if t <= p1:
        return ramp_integral(t, p1)
    if t <= p2:
        return float(p1)
    if t <= p3:
        return float(p1) - ramp_integral(t - p2, p1)
    return 0.0


def step_dx(mode: str, tick_idx: int, dx: int, hz: float, sweep_half_s: float = 2.5) -> int:
    """Compute signed relative horizontal mouse delta purely from `tick_idx`."""
    if mode == "orbit":
        return int(dx)
    if mode == "sweep":
        half_ticks = max(1, int(round(max(1.0, float(hz)) * max(0.25, float(sweep_half_s)))))
        return int(dx) if ((tick_idx // half_ticks) % 2 == 0) else -int(dx)
    if mode == "var_speed":
        n_cycle = max(16, int(round(max(1.0, float(hz)) * 8.0)))
        m = int(tick_idx) % n_cycle
        c0 = _var_speed_cum_units(m, n_cycle) * float(dx)
        c1 = _var_speed_cum_units(m + 1, n_cycle) * float(dx)
        return int(round(c1) - round(c0))
    return 0


def win32_send_mouse_dx(dx: int) -> bool:
    """Inject a single relative horizontal mouse move (dy=0, no buttons)."""
    inp = INPUT()
    inp.type = INPUT_MOUSE
    inp.mi.dx = int(dx)
    inp.mi.dy = 0
    inp.mi.mouseData = 0
    inp.mi.dwFlags = MOUSEEVENTF_MOVE
    inp.mi.time = 0
    inp.mi.dwExtraInfo = HEXEN_EXTRA_INFO
    sent = ct.windll.user32.SendInput(1, ct.byref(inp), ct.sizeof(INPUT))
    return int(sent) == 1


def win32_foreground_hwnd() -> int:
    return int(ct.windll.user32.GetForegroundWindow() or 0)


class CameraMacroRunner:
    """Background thread emitting foreground-guarded horizontal camera rotation."""

    def __init__(
        self,
        hwnd: int,
        cfg: CameraMacroConfig,
        *,
        send_fn: Callable[[int], bool] | None = None,
        foreground_fn: Callable[[], int] | None = None,
    ) -> None:
        self.hwnd = int(hwnd)
        self.cfg = cfg
        self._send_fn = send_fn or win32_send_mouse_dx
        self._fg_fn = foreground_fn or win32_foreground_hwnd
        self._stop = threading.Event()
        self._thread: threading.Thread | None = None
        self._start_t = 0.0
        self._end_t = 0.0
        self._ticks_total = 0
        self._ticks_sent = 0
        self._ticks_paused = 0
        self._send_errors = 0
        self._net_dx = 0

    def start(self) -> None:
        if not self.cfg.active() or self._thread is not None:
            return
        self._stop.clear()
        self._start_t = time.perf_counter()
        self._thread = threading.Thread(target=self._run, name="hexen-camera-macro", daemon=True)
        self._thread.start()

    def stop(self) -> dict:
        if self._thread is not None:
            self._stop.set()
            self._thread.join(timeout=2.0)
            self._thread = None
        self._end_t = time.perf_counter()
        return self.stats()

    def __enter__(self) -> "CameraMacroRunner":
        self.start()
        return self

    def __exit__(self, exc_type, exc, tb) -> None:
        self.stop()

    def _run(self) -> None:
        period = 1.0 / max(1.0, float(self.cfg.hz))
        next_t = time.perf_counter()
        tick = 0
        while not self._stop.is_set():
            now = time.perf_counter()
            wait = next_t - now
            if wait > 0.0:
                if self._stop.wait(min(wait, 0.05)):
                    break
                continue
            # Catch up cleanly if the scheduler delayed >3 ticks without bursting mouse input.
            if now - next_t > period * 3.0:
                next_t = now
            next_t += period
            self._ticks_total += 1

            if self.cfg.require_foreground and self.hwnd > 0:
                try:
                    fg = int(self._fg_fn())
                except Exception:
                    fg = 0
                if fg != self.hwnd:
                    self._ticks_paused += 1
                    continue

            delta = step_dx(self.cfg.mode, tick, self.cfg.dx, self.cfg.hz, self.cfg.sweep_half_s)
            tick += 1
            if delta == 0:
                continue
            try:
                ok = bool(self._send_fn(delta))
            except Exception:
                ok = False
            if ok:
                self._ticks_sent += 1
                self._net_dx += delta
            else:
                self._send_errors += 1

    def stats(self) -> dict:
        dur = max(0.0, (self._end_t or time.perf_counter()) - self._start_t) if self._start_t > 0.0 else 0.0
        active_pct = (100.0 * self._ticks_sent / self._ticks_total) if self._ticks_total > 0 else 0.0
        focused_ticks = max(0, self._ticks_total - self._ticks_paused)
        focused_pct = (100.0 * focused_ticks / self._ticks_total) if self._ticks_total > 0 else 0.0
        return {
            "mode": self.cfg.mode,
            "dx": int(self.cfg.dx),
            "hz": float(self.cfg.hz),
            "sweep_half_s": float(self.cfg.sweep_half_s) if self.cfg.mode == "sweep" else None,
            "duration_s": round(dur, 2),
            "ticks_total": int(self._ticks_total),
            "ticks_sent": int(self._ticks_sent),
            "ticks_paused_unfocused": int(self._ticks_paused),
            "send_errors": int(self._send_errors),
            "net_dx": int(self._net_dx),
            "active_pct": round(active_pct, 1),
            "focused_pct": round(focused_pct, 1),
        }


def _find_window(needle: str) -> tuple[int, str]:
    u32 = ct.windll.user32
    found: list[tuple[int, int, str]] = []
    low = needle.lower()

    @ct.WINFUNCTYPE(wt.BOOL, wt.HWND, wt.LPARAM)
    def cb(hwnd, _):
        if u32.IsWindowVisible(hwnd):
            buf = ct.create_unicode_buffer(256)
            u32.GetWindowTextW(hwnd, buf, 256)
            if low in buf.value.lower():
                r = wt.RECT()
                u32.GetWindowRect(hwnd, ct.byref(r))
                found.append((int(hwnd), int((r.right - r.left) * (r.bottom - r.top)), buf.value))
        return True

    u32.EnumWindows(cb, 0)
    if not found:
        raise RuntimeError(f"Could not find visible window matching {needle!r}")
    found.sort(key=lambda x: x[1], reverse=True)
    return found[0][0], found[0][2]


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--title", required=True, help="Game window title substring (e.g. 'Kingdom Come' or 'Clair Obscur')")
    ap.add_argument("--mode", choices=["orbit", "sweep", "var_speed"], default="orbit",
                    help="Camera rotation pattern: orbit (steady 360 deg), sweep (back-and-forth), or var_speed (0.4x..1.6x + stops)")
    ap.add_argument("--dx", type=int, default=6, help="Relative mouse pixels per tick (default: 6)")
    ap.add_argument("--hz", type=float, default=60.0, help="Macro tick rate in Hz (default: 60)")
    ap.add_argument("--sweep-half-s", type=float, default=2.5, help="Half-cycle seconds for sweep mode (default: 2.5)")
    ap.add_argument("--seconds", type=float, default=5.0, help="Preview duration in seconds (default: 5)")
    args = ap.parse_args()

    hwnd, title = _find_window(args.title)
    print(f"Target: {title!r} (HWND={hwnd}) | mode={args.mode} dx={args.dx} hz={args.hz} ({args.dx * args.hz:.0f} px/s)", flush=True)
    ct.windll.user32.SwitchToThisWindow(wt.HWND(hwnd), True)
    time.sleep(0.6)
    cfg = CameraMacroConfig(mode=args.mode, dx=args.dx, hz=args.hz, sweep_half_s=args.sweep_half_s)
    runner = CameraMacroRunner(hwnd, cfg)
    runner.start()
    try:
        time.sleep(max(0.5, float(args.seconds)))
    finally:
        st = runner.stop()
    print(f"Done: {st}", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
