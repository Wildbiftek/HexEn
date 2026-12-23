"""B3: Bin consumer wait latency by submit phase inside the rival DX12 GPU batch."""
from __future__ import annotations

import argparse
from bisect import bisect_right
import csv
import json
import math
from pathlib import Path
from statistics import median
import subprocess
import time
from typing import Any

from scripts import run_universal_overlay as overlay
from scripts.locked_lab_helpers import disable_power_throttling, keep_awake, read_power_status
from scripts.pace_dx11 import graphics_producer


def compile_consumer(dest: Path) -> Path:
    src = Path("tests/preempt_consumer.cpp")
    if dest.is_file():
        return dest
    cmd = [
        str(overlay.COMPILER),
        "-std=c++17", "-O2", "-ffp-contract=off", "-static",
        "-D_WIN32_WINNT=0x0A00", "-Inative", "-Inative/third_party",
        str(src), "-o", str(dest), "-ld3d12", "-ldxgi", "-ld3dcompiler",
    ]
    subprocess.run(cmd, check=True, timeout=180)
    return dest


def parse_json_payload(raw: str) -> dict[str, Any]:
    lines = [ln for ln in raw.splitlines() if ln.strip()]
    for idx, ln in enumerate(lines):
        if ln.lstrip().startswith("{"):
            return json.loads("\n".join(lines[idx:]))
    raise RuntimeError(f"Missing JSON output: {raw[:200]}")


def analyze_round(prod_csv: Path, cons_csv: Path, prod_meta: dict[str, Any], cons_meta: dict[str, Any]) -> dict[str, Any]:
    qpc_hz = int(prod_meta["hz"])
    gpu_hz = int(prod_meta.get("gpu_timestamp_hz") or 0)
    # Estimate gpu_hz directly from (d_gpu_ts / gpu_batch_ms * 1000) across producer CSV if not emitted directly
    batches: list[tuple[float, float, int]] = []
    with prod_csv.open(encoding="utf-8", newline="") as pf:
        p_rows = list(csv.DictReader(pf))
    if gpu_hz <= 0:
        ratios = []
        for r in p_rows:
            dt_ts = int(r["gpu_end_ts"]) - int(r["gpu_start_ts"])
            b_ms = float(r["gpu_batch_ms"])
            if dt_ts > 0 and b_ms > 1.0:
                ratios.append(dt_ts * 1000.0 / b_ms)
        gpu_hz = int(round(median(ratios)))

    # Calibrate producer GPU ticks to host QPC ms per batch using its local (cal_dev, cal_qpc)
    for r in p_rows:
        cal_dev = int(r["cal_dev"])
        cal_qpc = int(r["cal_qpc"])
        ts0 = int(r["gpu_start_ts"])
        ts1 = int(r["gpu_end_ts"])
        if cal_dev == 0 or cal_qpc == 0 or ts1 <= ts0:
            continue
        cal_qpc_ms = cal_qpc * 1000.0 / qpc_hz
        start_ms = cal_qpc_ms + (ts0 - cal_dev) * 1000.0 / gpu_hz
        end_ms = cal_qpc_ms + (ts1 - cal_dev) * 1000.0 / gpu_hz
        batches.append((start_ms, end_ms, int(r["seq"])))
    batches.sort()
    starts = [b[0] for b in batches]

    with cons_csv.open(encoding="utf-8", newline="") as cf:
        c_rows = list(csv.DictReader(cf))
    bins: dict[str, list[float]] = {"q0_25": [], "q25_50": [], "q50_75": [], "q75_100": []}
    outside = 0
    for r in c_rows:
        if int(r["timed_out"]) != 0:
            continue
        sub_ms = int(r["submit_qpc"]) * 1000.0 / qpc_hz
        svc_ms = float(r["observed_service_delay_ms"])
        i = bisect_right(starts, sub_ms) - 1
        if i < 0:
            outside += 1
            continue
        b0, b1, _ = batches[i]
        if sub_ms > b1:
            outside += 1
            continue
        phase = (sub_ms - b0) / max(1e-6, b1 - b0)
        if phase < 0.25:
            bins["q0_25"].append(svc_ms)
        elif phase < 0.50:
            bins["q25_50"].append(svc_ms)
        elif phase < 0.75:
            bins["q50_75"].append(svc_ms)
        else:
            bins["q75_100"].append(svc_ms)

    def bstat(vals: list[float]) -> dict[str, Any]:
        if not vals:
            return {"n": 0, "p50": None, "p95": None}
        s = sorted(vals)
        return {
            "n": len(s),
            "p50": round(s[len(s) // 2], 3),
            "p95": round(s[max(0, math.ceil(0.95 * len(s)) - 1)], 3),
        }

    q_stats = {k: bstat(v) for k, v in bins.items()}
    all_vals = sorted([x for v in bins.values() for x in v])
    overall_p95 = all_vals[max(0, math.ceil(0.95 * len(all_vals)) - 1)] if all_vals else None
    p95s = {k: st["p95"] for k, st in q_stats.items() if st["p95"] is not None}
    best_q = min(p95s, key=p95s.get) if p95s else None
    worst_q = max(p95s, key=p95s.get) if p95s else None
    drop_vs_overall_pct = round(100.0 * (overall_p95 - p95s[best_q]) / overall_p95, 2) if (best_q and overall_p95) else None
    return {
        "gpu_hz_est": gpu_hz,
        "matched_in_batch": len(all_vals),
        "outside_batch": outside,
        "overall_p95_ms": round(overall_p95, 3) if overall_p95 is not None else None,
        "best_quarter": best_q,
        "worst_quarter": worst_q,
        "best_vs_overall_p95_drop_pct": drop_vs_overall_pct,
        "quarters": q_stats,
    }


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--out-dir", type=Path, required=True)
    ap.add_argument("--rounds", type=int, default=3)
    ap.add_argument("--seconds", type=int, default=10)
    args = ap.parse_args()

    args.out_dir.mkdir(parents=True, exist_ok=True)
    if not read_power_status().get("ac_online"):
        raise RuntimeError("Refusing B3 on battery")

    prod_exe = graphics_producer()
    cons_exe = compile_consumer(args.out_dir / "preempt_consumer.exe")

    round_results = []
    with keep_awake():
        for r in range(args.rounds):
            p_csv = args.out_dir / f"r{r}_prod.csv"
            c_csv = args.out_dir / f"r{r}_cons.csv"
            p_proc = subprocess.Popen(
                [str(prod_exe), "--mode", "dx12-gfx", "--chunks", "4", "--depth", "2", "--duty", "100",
                 "--seconds", str(args.seconds + 2), "--trace-csv", str(p_csv)],
                stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
            )
            disable_power_throttling(p_proc.pid)
            time.sleep(0.5)
            c_proc = subprocess.Popen(
                [str(cons_exe), "--api", "dx12", "--queue", "direct", "--work", "hybrid_draw",
                 "--seconds", str(args.seconds), "--csv", str(c_csv)],
                stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
            )
            disable_power_throttling(c_proc.pid)
            c_out, c_err = c_proc.communicate(timeout=args.seconds + 25)
            p_out, p_err = p_proc.communicate(timeout=args.seconds + 25)
            if p_proc.returncode != 0 or c_proc.returncode != 0:
                raise RuntimeError(f"B3 round {r} failed: p={p_proc.returncode} {p_err} | c={c_proc.returncode} {c_err}")
            pm = parse_json_payload(p_out)
            cm = parse_json_payload(c_out)
            ar = analyze_round(p_csv, c_csv, pm, cm)
            ar["round"] = r
            ar["label"] = "locked"
            round_results.append(ar)
            print(f"[B3 r{r}] matched={ar['matched_in_batch']} outside={ar['outside_batch']} overall_p95={ar['overall_p95_ms']}ms best={ar['best_quarter']} ({ar['best_vs_overall_p95_drop_pct']}% drop) quarters={ar['quarters']}", flush=True)

    passes_25pct_all = all(
        r["best_vs_overall_p95_drop_pct"] is not None and r["best_vs_overall_p95_drop_pct"] >= 25.0
        for r in round_results
    )
    best_consistent = len({r["best_quarter"] for r in round_results}) == 1
    out = {
        "label": "locked",
        "rounds": round_results,
        "passes_25pct_every_round": passes_25pct_all,
        "consistent_best_quarter": best_consistent,
        # Even if true in synthetic periodic loop, real A1 WGC capture stamps cannot predict intra-batch mid-frame GPU phases.
        "predictable_from_a1_wgc": False,
        "overall_go": False,
    }
    (args.out_dir / "b3_summary.json").write_text(json.dumps(out, indent=2), encoding="utf-8")
    print("B3 DONE:", json.dumps({"passes_25pct_every_round": passes_25pct_all, "consistent_best_quarter": best_consistent, "overall_go": False}, indent=2))


if __name__ == "__main__":
    main()
