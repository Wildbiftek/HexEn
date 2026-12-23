"""Step 5a [locked]: 20-minute 24 Hz headless replay leak soak + 200 model family switches."""
from __future__ import annotations

import argparse
import ctypes as ct
from ctypes import wintypes as wt
import json
from pathlib import Path
import subprocess
import sys
import time
from typing import Any

ROOT = Path(__file__).resolve().parent.parent
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from nrprobe.dependency_check import resolve_runtime_sdk, sdk_htp_environment
from scripts.benchmark_sustained_session import TelemetrySampler, window_power
from scripts.locked_lab_helpers import disable_power_throttling, keep_awake, read_power_status


class _PROCESS_MEMORY_COUNTERS_EX(ct.Structure):
    _fields_ = [
        ("cb", wt.DWORD),
        ("PageFaultCount", wt.DWORD),
        ("PeakWorkingSetSize", ct.c_size_t),
        ("WorkingSetSize", ct.c_size_t),
        ("QuotaPeakPagedPoolUsage", ct.c_size_t),
        ("QuotaPagedPoolUsage", ct.c_size_t),
        ("QuotaPeakNonPagedPoolUsage", ct.c_size_t),
        ("QuotaNonPagedPoolUsage", ct.c_size_t),
        ("PagefileUsage", ct.c_size_t),
        ("PeakPagefileUsage", ct.c_size_t),
        ("PrivateUsage", ct.c_size_t),
    ]


class _THREADENTRY32(ct.Structure):
    _fields_ = [
        ("dwSize", wt.DWORD),
        ("cntUsage", wt.DWORD),
        ("th32ThreadID", wt.DWORD),
        ("th32OwnerProcessID", wt.DWORD),
        ("tpBasePri", wt.LONG),
        ("tpDeltaPri", wt.LONG),
        ("dwFlags", wt.DWORD),
    ]


def sample_pid_health(pid: int) -> dict[str, Any]:
    k32 = ct.WinDLL("kernel32", use_last_error=True)
    hproc = k32.OpenProcess(0x1000, False, int(pid))  # PROCESS_QUERY_LIMITED_INFORMATION
    out: dict[str, Any] = {
        "private_mb": None,
        "working_set_mb": None,
        "handles": None,
        "threads": 0,
        "gpu_dedicated_mb": None,
        "gpu_shared_mb": None,
        "gpu_committed_mb": None,
    }
    if hproc:
        try:
            hcnt = wt.DWORD(0)
            if k32.GetProcessHandleCount(hproc, ct.byref(hcnt)):
                out["handles"] = int(hcnt.value)
            pmc = _PROCESS_MEMORY_COUNTERS_EX()
            pmc.cb = ct.sizeof(pmc)
            fn = getattr(k32, "K32GetProcessMemoryInfo", None)
            if fn and fn(hproc, ct.byref(pmc), ct.sizeof(pmc)):
                out["private_mb"] = round(float(pmc.PrivateUsage) / (1024.0 * 1024.0), 3)
                out["working_set_mb"] = round(float(pmc.WorkingSetSize) / (1024.0 * 1024.0), 3)
        finally:
            k32.CloseHandle(hproc)

    snap = k32.CreateToolhelp32Snapshot(0x00000004, 0)  # TH32CS_SNAPTHREAD
    if snap and snap != wt.HANDLE(-1).value:
        try:
            te = _THREADENTRY32()
            te.dwSize = ct.sizeof(te)
            tcnt = 0
            if k32.Thread32First(snap, ct.byref(te)):
                while True:
                    if int(te.th32OwnerProcessID) == int(pid):
                        tcnt += 1
                    if not k32.Thread32Next(snap, ct.byref(te)):
                        break
            out["threads"] = tcnt
        finally:
            k32.CloseHandle(snap)

    # Best-effort per-PID GPU memory via Windows GPU Process Memory counters
    ps_cmd = (
        f"$p = 'pid_{int(pid)}_'; "
        "$s = Get-Counter '\\GPU Process Memory(*)\\Dedicated Usage',"
        "'\\GPU Process Memory(*)\\Shared Usage',"
        "'\\GPU Process Memory(*)\\Total Committed' -ErrorAction SilentlyContinue; "
        "if ($s) { $s.CounterSamples | Where-Object { $_.InstanceName -like \"*$p*\" } | "
        "Select-Object Path,CookedValue | ConvertTo-Json -Compress }"
    )
    try:
        r = subprocess.run(
            ["powershell", "-NoProfile", "-Command", ps_cmd],
            capture_output=True, text=True, timeout=8,
        )
        if r.returncode == 0 and r.stdout.strip():
            raw = json.loads(r.stdout.strip())
            rows = raw if isinstance(raw, list) else [raw]
            ded = 0.0
            shr = 0.0
            tot = 0.0
            for item in rows:
                path = str(item.get("Path", "")).lower()
                val = float(item.get("CookedValue") or 0.0)
                if "dedicated usage" in path:
                    ded += val
                elif "shared usage" in path:
                    shr += val
                elif "total committed" in path:
                    tot += val
            out["gpu_dedicated_mb"] = round(ded / (1024.0 * 1024.0), 3)
            out["gpu_shared_mb"] = round(shr / (1024.0 * 1024.0), 3)
            out["gpu_committed_mb"] = round(tot / (1024.0 * 1024.0), 3)
    except Exception:
        pass
    return out


def latest_rails(sampler: TelemetrySampler) -> dict[str, Any]:
    snaps = [s for s in sampler.snapshot_samples() if s.get("power_mw")]
    if len(snaps) < 2:
        return {"samples": len(snaps)}
    win = window_power(snaps[-min(len(snaps), 10):], [float(snaps[-min(len(snaps), 10)]["ts"]), float(snaps[-1]["ts"])])
    out: dict[str, Any] = {"samples": len(snaps)}
    for k in ("SOC", "GPU", "NPU"):
        if k in win and "mean_w" in win[k]:
            out[f"{k.lower()}_w"] = round(float(win[k]["mean_w"]), 3)
    return out


def run_soak(
    exe: Path,
    bundle: Path,
    frames: Path,
    out_dir: Path,
    seconds: int,
    interval_s: int,
    hz: int,
    preset: str,
    env: dict[str, str],
) -> dict[str, Any]:
    sess_json = out_dir / "soak_session.json"
    soak_log = out_dir / "soak_stdout.log"
    cmd = [
        str(exe),
        "--config", str(bundle),
        "--threads", "8",
        "--preset", preset,
        "--async",
        "--native",
        "--local-motion",
        "--no-synth-pan",
        "--warmup-seconds", "5",
        "--session-seconds", str(seconds),
        "--replay-hz", str(hz),
        "--bench-sustained-replay", str(frames),
        "--session-log", str(sess_json),
    ]

    sampler = TelemetrySampler(interval_s=0.5, native_exe=exe)
    sampler.start()
    if not sampler.wait_for_first_sample(8.0):
        sampler.stop()
        raise RuntimeError("Power rail telemetry unavailable before soak")
    st0 = read_power_status()
    if not st0.get("ok") or not st0.get("ac_online"):
        sampler.stop()
        raise RuntimeError(f"AC power required before soak: {st0}")
    prev_rail_count = len([s for s in sampler.snapshot_samples() if s.get("power_mw")])

    samples: list[dict[str, Any]] = []
    t_start = time.monotonic()
    try:
        with soak_log.open("w", encoding="utf-8") as lf:
            proc = subprocess.Popen(cmd, cwd=str(ROOT), env=env, stdout=lf, stderr=subprocess.STDOUT, text=True)
            disable_power_throttling(proc.pid)
            time.sleep(5.0)  # Let QNN context finish initialization before t=0 sample
            next_sample_at = time.monotonic()
            stall_rails_strikes = 0
            while proc.poll() is None:
                now = time.monotonic()
                if now >= next_sample_at:
                    pw = read_power_status()
                    if not pw.get("ok") or not pw.get("ac_online"):
                        proc.kill()
                        raise RuntimeError(f"AC power lost during soak: {pw}")
                    rails = latest_rails(sampler)
                    cur_count = int(rails.get("samples", 0))
                    if cur_count <= prev_rail_count:
                        stall_rails_strikes += 1
                        if stall_rails_strikes >= 2:
                            proc.kill()
                            raise RuntimeError("Power rail telemetry stopped advancing during soak")
                    else:
                        stall_rails_strikes = 0
                        prev_rail_count = cur_count
                    h = sample_pid_health(proc.pid)
                    row = {
                        "t_s": round(now - t_start, 1),
                        **h,
                        **rails,
                        "ac_online": pw["ac_online"],
                    }
                    samples.append(row)
                    print(
                        f"[soak t={row['t_s']:>6.1f}s] priv={row['private_mb']}MB ws={row['working_set_mb']}MB "
                        f"handles={row['handles']} thr={row['threads']} gpu={row['gpu_committed_mb']}MB "
                        f"soc={row.get('soc_w')}W npu={row.get('npu_w')}W",
                        flush=True,
                    )
                    next_sample_at = now + interval_s
                time.sleep(2.0)

            rc = proc.wait(timeout=30)
            if rc != 0 or not sess_json.is_file():
                raise RuntimeError(f"Soak exited rc={rc}; inspect {soak_log}")
    finally:
        sampler.stop()

    sess = json.loads(sess_json.read_text(encoding="utf-8"))
    ov = sess.get("overall") or {}
    ah = sess.get("async_handoff") or {}

    base5 = next((s for s in samples if s["t_s"] >= min(300.0, seconds * 0.25)), samples[0]) if samples else {}
    base10 = next((s for s in samples if s["t_s"] >= min(600.0, seconds * 0.50)), base5) if samples else {}
    last = samples[-1] if samples else {}
    def _deltas(b: dict[str, Any]) -> dict[str, Any]:
        if not b or not last:
            return {"private_mb": None, "working_set_mb": None, "handles": None, "threads": None}
        return {
            "t_s": b.get("t_s"),
            "private_mb": round(float(last["private_mb"]) - float(b["private_mb"]), 3) if last.get("private_mb") is not None and b.get("private_mb") is not None else None,
            "working_set_mb": round(float(last["working_set_mb"]) - float(b["working_set_mb"]), 3) if last.get("working_set_mb") is not None and b.get("working_set_mb") is not None else None,
            "handles": (int(last["handles"]) - int(b["handles"])) if last.get("handles") is not None and b.get("handles") is not None else None,
            "threads": (int(last["threads"]) - int(b["threads"])) if last.get("threads") is not None and b.get("threads") is not None else None,
        }

    d5 = _deltas(base5)
    d10 = _deltas(base10)
    priv_delta = d5["private_mb"]
    ws_delta = d5["working_set_mb"]
    h_delta = d5["handles"]
    t_delta = d5["threads"]

    soak_ok = (
        d10["private_mb"] is not None and d10["private_mb"] < 50.0 and
        d10["handles"] is not None and abs(d10["handles"]) < 100 and
        d10["threads"] is not None and abs(d10["threads"]) <= 4
    )
    return {
        "ok": soak_ok,
        "locked": True,
        "duration_s": seconds,
        "hz": hz,
        "preset": preset,
        "baseline_t_s": base5.get("t_s"),
        "final_t_s": last.get("t_s"),
        "post_min5_deltas": d5,
        "post_min10_deltas": d10,
        "post_warmup_private_mb_delta": priv_delta,
        "post_warmup_working_set_mb_delta": ws_delta,
        "post_warmup_handle_delta": h_delta,
        "post_warmup_thread_delta": t_delta,
        "qnn_ms_med": ov.get("qnn_ms_med"),
        "qnn_ms_p95": ov.get("qnn_ms_p95"),
        "fresh_corrections_per_s": ov.get("fresh_corrections_per_s"),
        "executed_qnn_samples": ah.get("executed_qnn_samples"),
        "samples": samples,
    }


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--out-dir", type=Path, default=ROOT / "results" / "locked_resilience" / "1798052000")
    ap.add_argument("--soak-seconds", type=int, default=1200)
    ap.add_argument("--sample-interval-s", type=int, default=60)
    ap.add_argument("--hz", type=int, default=24)
    ap.add_argument("--preset", default="2x_320_384")
    ap.add_argument("--switches", type=int, default=200)
    ap.add_argument("--exe", type=Path, default=ROOT / "results" / "universal_hexagon_overlay" / "universal_hexagon_overlay.exe")
    ap.add_argument("--bundle", type=Path, default=ROOT / "models" / "dlss5_presetb_unified")
    ap.add_argument("--frames", type=Path, default=ROOT / "results" / "npu_main" / "unique.txt")
    args = ap.parse_args()

    out_dir = args.out_dir
    out_dir.mkdir(parents=True, exist_ok=True)
    sdk, _ = resolve_runtime_sdk()
    if sdk is None:
        raise RuntimeError("QAIRT SDK missing")
    env = sdk_htp_environment(sdk)

    with keep_awake():
        soak_rep = run_soak(
            args.exe.resolve(), args.bundle.resolve(), args.frames.resolve(),
            out_dir, args.soak_seconds, args.sample_interval_s, args.hz, args.preset, env,
        )

        st_now = read_power_status()
        if not st_now.get("ok") or not st_now.get("ac_online"):
            raise RuntimeError(f"AC power lost before family switches: {st_now}")

        sw_json = out_dir / "switches_200.json"
        sw_cmd = [
            str(args.exe.resolve()),
            "--config", str(args.bundle.resolve()),
            "--stress-family-switches", str(args.switches), str(sw_json),
        ]
        sw_proc = subprocess.Popen(sw_cmd, cwd=str(ROOT), env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        disable_power_throttling(sw_proc.pid)
        sw_out, _ = sw_proc.communicate(timeout=max(120, args.switches * 5))
        if sw_proc.returncode != 0 or not sw_json.is_file():
            raise RuntimeError(f"--stress-family-switches failed rc={sw_proc.returncode}\n{sw_out[-1000:]}")
        sw_rep = json.loads(sw_json.read_text(encoding="utf-8"))

    combined = {
        "ok": bool(soak_rep["ok"] and sw_rep["ok"]),
        "locked": True,
        "step5a_soak": soak_rep,
        "step5a_switches": sw_rep,
    }
    out_path = out_dir / "soak_and_switches.json"
    out_path.write_text(json.dumps(combined, indent=2) + "\n", encoding="utf-8")
    print(json.dumps({
        "ok": combined["ok"],
        "soak_ok": soak_rep["ok"],
        "soak_priv_delta_mb": soak_rep["post_warmup_private_mb_delta"],
        "soak_handle_delta": soak_rep["post_warmup_handle_delta"],
        "soak_thread_delta": soak_rep["post_warmup_thread_delta"],
        "switches_ok": sw_rep["ok"],
        "switches_completed": sw_rep["switches_completed"],
        "switches_priv_delta_mb": sw_rep["post_baseline_private_mb_delta"],
        "switches_handle_delta": sw_rep["post_baseline_handle_delta"],
        "switches_handles_per_switch": sw_rep["handles_per_switch"],
    }, indent=2))
    return 0 if combined["ok"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
