"""B1: Locked GPU-load throughput, WDDM clock, per-rail power & 20-minute thermal soak harness."""
from __future__ import annotations

import argparse
import json
import math
import os
from pathlib import Path
from statistics import median
import subprocess
import tempfile
import time
from typing import Any

import numpy as np

from scripts import fidelity_control as c, run_universal_overlay as overlay
from scripts.benchmark_sustained_session import TelemetrySampler, window_power
from scripts.fidelity_control import q
from scripts.gpu_clock import clock_samples
from scripts.locked_lab_helpers import disable_power_throttling, keep_awake, read_power_status
from scripts.pace_dx11 import graphics_producer


def make_replay_frames(work: Path) -> Path:
    y, x = np.indices((1800, 2880), dtype=np.int32)
    pixels = np.empty((1800, 2880, 4), dtype=np.uint8)
    pixels[:, :, 3] = 255
    for i in range(3):
        pixels[:, :, i] = ((x // (21 + 5 * i) * 31 + y // 37 * 19 + ((x + 2 * y) % 125)) % 198 + 25).astype(np.uint8)
    files = []
    for i in range(16):
        p = work / f"{i}.bgra"
        np.roll(pixels, 6 * i, axis=1).tofile(p)
        files.append(str(p))
    listing = work / "frames.txt"
    listing.write_text("\n".join(files), encoding="utf-8")
    return listing


def parse_producer_stdout(raw: str) -> dict[str, Any]:
    lines = [ln for ln in raw.splitlines() if ln.strip()]
    for idx, ln in enumerate(lines):
        if ln.lstrip().startswith("{"):
            return json.loads("\n".join(lines[idx:]))
    raise RuntimeError(f"Unexpected producer output: {raw[:300]}")


def summarize_clock(clock_path: Path) -> dict[str, Any]:
    data = json.loads(clock_path.read_text(encoding="utf-8"))
    rows = data.get("rows") or []
    mhz = sorted(float(r[4]) / 1e6 for r in rows if float(r[4]) > 0)
    if not mhz:
        return {"n": 0}
    return {
        "n": len(mhz),
        "min_mhz": round(mhz[0], 2),
        "p50_mhz": round(mhz[len(mhz) // 2], 2),
        "mean_mhz": round(sum(mhz) / len(mhz), 2),
        "p95_mhz": round(mhz[max(0, math.ceil(0.95 * len(mhz)) - 1)], 2),
        "max_mhz": round(mhz[-1], 2),
    }


def summarize_rails(samples: list[dict[str, Any]], window_ms: tuple[float, float] | None = None) -> dict[str, Any]:
    if window_ms is not None:
        rails = window_power(samples, list(window_ms))
    else:
        ts_list = [float(s["ts"]) for s in samples if s.get("power_mw")]
        rails = window_power(samples, [ts_list[0], ts_list[-1]]) if len(ts_list) >= 2 else {}
    out: dict[str, Any] = {}
    for k in ("SOC", "GPU", "NPU", "MEMORY", "INFRA", "SYSTEM", "CPU_CLUSTER_0", "CPU_CLUSTER_1", "CPU_CLUSTER_2"):
        if k in rails and "mean_w" in rails[k]:
            out[f"{k}_w"] = round(float(rails[k]["mean_w"]), 3)
    if all(f"{c}_w" in out for c in ("CPU_CLUSTER_0", "CPU_CLUSTER_1", "CPU_CLUSTER_2")):
        out["CPU_w"] = round(out["CPU_CLUSTER_0_w"] + out["CPU_CLUSTER_1_w"] + out["CPU_CLUSTER_2_w"], 3)
    out["samples"] = len([s for s in samples if s.get("power_mw")])
    return out


def guard_hardware_health(sampler: TelemetrySampler, prev_sample_count: int) -> None:
    st = read_power_status()
    if not st.get("ok") or not st.get("ac_online"):
        raise RuntimeError(f"ABORT: AC power unavailable or disconnected: {st}")
    snaps = [s for s in sampler.snapshot_samples() if s.get("power_mw")]
    if len(snaps) <= prev_sample_count:
        raise RuntimeError("ABORT: Power rail telemetry stopped delivering new samples")


def run_mirrored_arm(
    arm: str,
    round_idx: int,
    seconds: int,
    preset: str,
    listing: Path,
    prod_exe: Path,
    player_exe: Path,
    env: dict[str, str],
    out_dir: Path,
) -> dict[str, Any]:
    tag = f"r{round_idx}_{arm}"
    clk_path = out_dir / f"{tag}.clock.json"
    sess_path = out_dir / f"{tag}.session.json"
    log_path = out_dir / f"{tag}.log"

    hz = 24 if arm in ("hex_24", "hex_24_eco") else 60
    eco = arm == "hex_24_eco"

    sampler = TelemetrySampler(interval_s=0.5, native_exe=player_exe)
    sampler.start()
    if not sampler.wait_for_first_sample(8.0):
        sampler.stop()
        raise RuntimeError(f"ABORT: Power telemetry unavailable before {tag}")
    t_epoch0 = time.time() * 1000.0

    prod_cmd = [
        str(prod_exe),
        "--mode", "dx12-gfx",
        "--chunks", "4",
        "--depth", "2",
        "--duty", "100",
        "--seconds", str(seconds),
    ]
    player_proc = None
    with clock_samples(clk_path, True, period=0.10):
        if arm != "load_only":
            cmd = [
                str(player_exe),
                "--config", str(c.bundle("b")),
                "--preset", preset,
                "--no-prefs",
                "--threads", "8",
                "--native",
                "--async",
                "--local-motion",
                "--bench-sustained-replay", str(listing),
                "--no-synth-pan",
                "--session-log", str(sess_path),
                "--session-seconds", str(max(2, seconds - 2)),
                "--warmup-seconds", "1",
                "--replay-hz", str(hz),
                "--no-share-cpu",
            ]
            if eco:
                cmd.append("--slack-eco")
            log_f = log_path.open("wb")
            player_proc = subprocess.Popen(cmd, env=env, cwd=c.ROOT, stdout=log_f, stderr=subprocess.STDOUT)
            disable_power_throttling(player_proc.pid)
        else:
            log_f = None

        t0 = time.time()
        t_prod0 = t0 * 1000.0
        prod_proc = subprocess.Popen(prod_cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        disable_power_throttling(prod_proc.pid)
        try:
            out_s, err_s = prod_proc.communicate(timeout=seconds + 30)
            t_prod1 = time.time() * 1000.0
            if player_proc is not None:
                prc = player_proc.wait(timeout=seconds + 30)
                if prc != 0:
                    raise RuntimeError(f"Headless HexEn exited {prc} on {tag}")
        finally:
            if log_f is not None:
                log_f.close()
            if player_proc is not None and player_proc.poll() is None:
                player_proc.kill()
            sampler.stop()

    if prod_proc.returncode != 0:
        raise RuntimeError(f"ABORT: preempt_producer failed ({prod_proc.returncode}): {err_s}")
    prod_json = parse_producer_stdout(out_s)
    if prod_json.get("timeouts", 0) > 0 or not prod_json.get("checksum_verified", False):
        raise RuntimeError(f"ABORT: Producer timeout or checksum mismatch on {tag}: {prod_json}")
    st_after = read_power_status()
    if not st_after.get("ac_online"):
        raise RuntimeError(f"ABORT: AC lost after {tag}")

    # Trim first/last 1.5s for steady window
    w_start = t_prod0 + 1500.0
    w_end = t_prod1 - 1000.0
    rails = summarize_rails(sampler.snapshot_samples(), (w_start, w_end))
    if "SOC_w" not in rails or "GPU_w" not in rails:
        raise RuntimeError(f"ABORT: Missing rails on {tag}: {rails}")

    row: dict[str, Any] = {
        "arm": arm,
        "round": round_idx,
        "label": "locked",
        "batches_per_s": round(float(prod_json["batches_per_s"]), 4),
        "realized_gpu_ms_p50": round(float(prod_json["realized_gpu_ms"]["p50"]), 4),
        "realized_gpu_ms_p95": round(float(prod_json["realized_gpu_ms"]["p95"]), 4),
        "gpu_clock": summarize_clock(clk_path),
        "rails": rails,
        "ac_online": True,
        "battery_pct": st_after.get("battery_percent"),
        "note": "headless replay composites on CPU and overstates Overlap CPU watts" if arm != "load_only" else "",
    }
    if arm != "load_only" and sess_path.exists():
        sj = json.loads(sess_path.read_text(encoding="utf-8"))
        o = sj.get("overall") or {}
        row["hexen"] = {
            "preset": preset,
            "fresh_per_s": round(float(o.get("fresh_corrections_per_s", 0.0)), 3),
            "qnn_ms_med": round(float(o.get("qnn_ms_med", 0.0)), 3),
            "qnn_ms_p95": round(float(o.get("qnn_ms_p95", 0.0)), 3),
            "compose_ms_p95": round(float(o.get("compose_ms_p95", 0.0)), 3),
        }
    return row


def run_20m_soak(
    tag: str,
    minutes: int,
    with_hexen: bool,
    preset: str,
    listing: Path | None,
    prod_exe: Path,
    player_exe: Path,
    env: dict[str, str],
    out_dir: Path,
) -> dict[str, Any]:
    soak_dir = out_dir / f"soak_{tag}"
    soak_dir.mkdir(parents=True, exist_ok=True)
    sampler = TelemetrySampler(interval_s=1.0, native_exe=player_exe)
    sampler.start()
    if not sampler.wait_for_first_sample(8.0):
        sampler.stop()
        raise RuntimeError(f"ABORT: No PDH telemetry before soak {tag}")

    player_proc = None
    sess_path = soak_dir / "hexen_session.json"
    log_path = soak_dir / "hexen.log"
    if with_hexen:
        assert listing is not None
        cmd = [
            str(player_exe),
            "--config", str(c.bundle("b")),
            "--preset", preset,
            "--no-prefs",
            "--threads", "8",
            "--native",
            "--async",
            "--local-motion",
            "--bench-sustained-replay", str(listing),
            "--no-synth-pan",
            "--session-log", str(sess_path),
            "--session-seconds", str(minutes * 60 + 35),
            "--warmup-seconds", "2",
            "--replay-hz", "60",
            "--no-share-cpu",
        ]
        log_f = log_path.open("wb")
        player_proc = subprocess.Popen(cmd, env=env, cwd=c.ROOT, stdout=log_f, stderr=subprocess.STDOUT)
        disable_power_throttling(player_proc.pid)
        time.sleep(2.5)
    else:
        log_f = None

    minute_rows: list[dict[str, Any]] = []
    prev_rail_count = len([s for s in sampler.snapshot_samples() if s.get("power_mw")])
    try:
        for m in range(minutes):
            st = read_power_status()
            if not st.get("ac_online"):
                raise RuntimeError(f"ABORT: AC dropped at minute {m} of soak {tag}")
            if player_proc is not None and player_proc.poll() is not None:
                raise RuntimeError(f"ABORT: HexEn exited early ({player_proc.returncode}) at minute {m} of soak {tag}")

            clk_path = soak_dir / f"m{m:02d}.clock.json"
            prod_cmd = [
                str(prod_exe),
                "--mode", "dx12-gfx",
                "--chunks", "4",
                "--depth", "2",
                "--duty", "100",
                "--seconds", "58",
            ]
            with clock_samples(clk_path, True, period=0.20):
                t0 = time.time() * 1000.0
                prod = subprocess.Popen(prod_cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
                disable_power_throttling(prod.pid)
                out_s, err_s = prod.communicate(timeout=90)
                t1 = time.time() * 1000.0

            if prod.returncode != 0:
                raise RuntimeError(f"ABORT: Producer failed at minute {m} of soak {tag}: {err_s}")
            pj = parse_producer_stdout(out_s)
            if pj.get("timeouts", 0) > 0 or not pj.get("checksum_verified", False):
                raise RuntimeError(f"ABORT: GPU timeout/checksum error at minute {m} of soak {tag}: {pj}")

            guard_hardware_health(sampler, prev_rail_count)
            snaps = sampler.snapshot_samples()
            prev_rail_count = len([s for s in snaps if s.get("power_mw")])
            rails = summarize_rails(snaps, (t0 + 1000.0, t1 - 500.0))
            clk_s = summarize_clock(clk_path)
            mrow = {
                "minute": m,
                "batches_per_s": round(float(pj["batches_per_s"]), 4),
                "realized_gpu_ms_p95": round(float(pj["realized_gpu_ms"]["p95"]), 4),
                "gpu_clock_p50_mhz": clk_s.get("p50_mhz"),
                "gpu_clock_mean_mhz": clk_s.get("mean_mhz"),
                "soc_w": rails.get("SOC_w"),
                "gpu_w": rails.get("GPU_w"),
                "npu_w": rails.get("NPU_w"),
                "cpu_w": rails.get("CPU_w"),
                "mem_w": rails.get("MEMORY_w"),
                "infra_w": rails.get("INFRA_w"),
                "sys_w": rails.get("SYSTEM_w"),
            }
            minute_rows.append(mrow)
            print(f"[soak {tag}] m={m:02d}/{minutes} batches/s={mrow['batches_per_s']} clk={mrow['gpu_clock_mean_mhz']}MHz soc={mrow['soc_w']}W gpu={mrow['gpu_w']}W npu={mrow['npu_w']}W cpu={mrow['cpu_w']}W", flush=True)
            (soak_dir / "progress.json").write_text(json.dumps(minute_rows, indent=2), encoding="utf-8")

        if player_proc is not None:
            player_proc.wait(timeout=150)
    finally:
        if player_proc is not None and player_proc.poll() is None:
            player_proc.terminate()
            try:
                player_proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                player_proc.kill()
        if log_f is not None:
            log_f.close()
        sampler.stop()

    res: dict[str, Any] = {
        "tag": tag,
        "label": "locked",
        "minutes": len(minute_rows),
        "rows": minute_rows,
        "batches_per_s_med": round(median(r["batches_per_s"] for r in minute_rows), 4),
        "batches_per_s_last5_med": round(median(r["batches_per_s"] for r in minute_rows[-5:]), 4),
        "clk_mean_first5_mhz": round(median(r["gpu_clock_mean_mhz"] for r in minute_rows[:5] if r["gpu_clock_mean_mhz"]), 2),
        "clk_mean_last5_mhz": round(median(r["gpu_clock_mean_mhz"] for r in minute_rows[-5:] if r["gpu_clock_mean_mhz"]), 2),
        "soc_w_med": round(median(r["soc_w"] for r in minute_rows if r["soc_w"]), 3),
        "note": "headless replay composites on CPU and overstates Overlap CPU watts" if with_hexen else "",
    }
    if with_hexen and sess_path.exists():
        sj = json.loads(sess_path.read_text(encoding="utf-8"))
        o = sj.get("overall") or {}
        res["hexen_overall"] = {
            "fresh_per_s": round(float(o.get("fresh_corrections_per_s", 0.0)), 3),
            "qnn_ms_med": round(float(o.get("qnn_ms_med", 0.0)), 3),
            "qnn_ms_p95": round(float(o.get("qnn_ms_p95", 0.0)), 3),
        }
    return res


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--out-dir", type=Path, required=True)
    ap.add_argument("--preset", default="2x_320_384")
    ap.add_argument("--rounds", type=int, default=3)
    ap.add_argument("--arm-seconds", type=int, default=40)
    ap.add_argument("--soak-minutes", type=int, default=20)
    ap.add_argument("--cooldown-seconds", type=int, default=90)
    ap.add_argument("--skip-mirrored", action="store_true")
    ap.add_argument("--skip-soak", action="store_true")
    args = ap.parse_args()

    args.out_dir.mkdir(parents=True, exist_ok=True)
    st0 = read_power_status()
    if not st0.get("ac_online"):
        raise RuntimeError(f"Refusing Part B1 on battery: {st0}")

    disable_power_throttling(os.getpid())
    prod_exe = graphics_producer()
    player_exe = overlay.EXE_PATH
    env = c.sdk_htp_environment(c.resolve_runtime_sdk()[0])
    arms = ["load_only", "hex_24", "hex_60", "hex_24_eco"]

    mirrored_rows: list[dict[str, Any]] = []
    soak_load: dict[str, Any] = {}
    soak_hex60: dict[str, Any] = {}

    with keep_awake(), c.device(), tempfile.TemporaryDirectory(dir=args.out_dir) as tmp:
        listing = make_replay_frames(Path(tmp))

        if not args.skip_mirrored:
            for r in range(args.rounds):
                for arm in q.order(arms, r):
                    row = run_mirrored_arm(arm, r, args.arm_seconds, args.preset, listing, prod_exe, player_exe, env, args.out_dir)
                    mirrored_rows.append(row)
                    print(f"[B1 r{r} {arm}] batches/s={row['batches_per_s']} clk={row['gpu_clock'].get('mean_mhz')}MHz soc={row['rails'].get('SOC_w')}W gpu={row['rails'].get('GPU_w')}W npu={row['rails'].get('NPU_w')}W cpu={row['rails'].get('CPU_w')}W", flush=True)
                    (args.out_dir / "mirrored_rows.json").write_text(json.dumps(mirrored_rows, indent=2), encoding="utf-8")

        if not args.skip_soak and args.soak_minutes > 0:
            soak_load = run_20m_soak("load_only", args.soak_minutes, False, args.preset, None, prod_exe, player_exe, env, args.out_dir)
            if args.cooldown_seconds > 0:
                print(f"[B1 cooldown {args.cooldown_seconds}s]...", flush=True)
                time.sleep(args.cooldown_seconds)
            soak_hex60 = run_20m_soak("load_hex60", args.soak_minutes, True, args.preset, listing, prod_exe, player_exe, env, args.out_dir)

    # Compute summary + B1->B2 trigger check
    summary_arms: dict[str, Any] = {}
    for arm in arms:
        rows = [r for r in mirrored_rows if r["arm"] == arm]
        if not rows:
            continue
        bs = [r["batches_per_s"] for r in rows]
        clks = [r["gpu_clock"]["mean_mhz"] for r in rows if "mean_mhz" in r["gpu_clock"]]
        summary_arms[arm] = {
            "n": len(rows),
            "batches_per_s_med": round(median(bs), 4),
            "batches_per_s_spread": round(max(bs) - min(bs), 4),
            "gpu_clock_mean_mhz_med": round(median(clks), 2) if clks else None,
            "soc_w_med": round(median(r["rails"]["SOC_w"] for r in rows), 3),
            "gpu_w_med": round(median(r["rails"]["GPU_w"] for r in rows), 3),
            "npu_w_med": round(median(r["rails"]["NPU_w"] for r in rows), 3),
            "cpu_w_med": round(median(r["rails"]["CPU_w"] for r in rows), 3),
            "qnn_p95_med": round(median(r["hexen"]["qnn_ms_p95"] for r in rows if "hexen" in r), 3) if arm != "load_only" else None,
        }

    b2_triggered = False
    trigger_reason = "no_trigger"
    if "load_only" in summary_arms and "hex_60" in summary_arms:
        base_b = summary_arms["load_only"]["batches_per_s_med"]
        spread_b = summary_arms["load_only"]["batches_per_s_spread"]
        hex_b = summary_arms["hex_60"]["batches_per_s_med"]
        pct_drop = 100.0 * (base_b - hex_b) / base_b
        clk_drop = (summary_arms["load_only"]["gpu_clock_mean_mhz_med"] or 0) - (summary_arms["hex_60"]["gpu_clock_mean_mhz_med"] or 0)
        if (base_b - hex_b) > spread_b and pct_drop > 3.0 and clk_drop > 15.0:
            b2_triggered = True
            trigger_reason = f"mirrored_drop_{pct_drop:.2f}pct_clk_-{clk_drop:.1f}MHz"
    if soak_load and soak_hex60:
        sb0 = soak_load["batches_per_s_last5_med"]
        sb1 = soak_hex60["batches_per_s_last5_med"]
        spct = 100.0 * (sb0 - sb1) / max(1e-6, sb0)
        sclk = (soak_load["clk_mean_last5_mhz"] or 0) - (soak_hex60["clk_mean_last5_mhz"] or 0)
        if spct > 3.0 and sclk > 15.0:
            b2_triggered = True
            trigger_reason += f"|soak_tail_drop_{spct:.2f}pct_clk_-{sclk:.1f}MHz"

    final = {
        "label": "locked",
        "preset": args.preset,
        "mirrored_arms": summary_arms,
        "mirrored_rows": mirrored_rows,
        "soak_load_only": soak_load,
        "soak_load_hex60": soak_hex60,
        "b2_triggered": b2_triggered,
        "trigger_reason": trigger_reason,
    }
    (args.out_dir / "b1_summary.json").write_text(json.dumps(final, indent=2), encoding="utf-8")
    print("B1 DONE:", json.dumps({"mirrored_arms": summary_arms, "b2_triggered": b2_triggered, "trigger_reason": trigger_reason}, indent=2), flush=True)


if __name__ == "__main__":
    main()
