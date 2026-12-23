"""Offline A1/A2 analysis of real-game display gaps, per-rail power, and release-pacing simulation."""
from __future__ import annotations

import argparse
from bisect import bisect_right
from collections import Counter
import csv
import json
import math
from pathlib import Path
from statistics import median
from typing import Any


PACE_GAME_ROOT = Path("results/pace-game")
CANDIDATE_RUNS = (
    "1797906672857450000",
    "1797984038239268400",
    "1797984402479362600",
    "1797984961588884200",
    "1797985155396074000",
    "1797985361537927600",
    "1797985467001375400",
)


def pct(vals: list[float], p: float) -> float:
    if not vals:
        return math.nan
    s = sorted(vals)
    idx = max(0, min(len(s) - 1, math.ceil(p * len(s)) - 1))
    return float(s[idx])


def summary_stats(vals: list[float]) -> dict[str, Any]:
    if not vals:
        return {"n": 0}
    s = sorted(vals)
    return {
        "n": len(s),
        "mean": round(sum(s) / len(s), 4),
        "p50": round(pct(s, 0.50), 4),
        "p95": round(pct(s, 0.95), 4),
        "p99": round(pct(s, 0.99), 4),
        "max": round(s[-1], 4),
    }


def _match_overlay_rows(session: dict[str, Any], csv_path: Path, disp_path: Path) -> tuple[list[dict[str, Any]], dict[str, Any]]:
    hz = int(session["qpc_frequency"])
    h = session.get("hybrid", {})
    calls = h.get("api_calls") or []
    cap_clock = h.get("capture_clock_ms") or []
    eff_clock = h.get("effect_clock_ms") or []
    if not calls or len(calls) != len(cap_clock) or len(calls) != len(eff_clock):
        return [], {"skip_reason": f"mismatched_or_missing_clocks(api={len(calls)},cap={len(cap_clock)},eff={len(eff_clock)})"}

    if disp_path.exists():
        dj = json.loads(disp_path.read_text(encoding="utf-8"))
        lo, hi = dj.get("qpc_window") or session["qpc_window"]
        ov_cov = float(((dj.get("overlay") or {}).get("coverage")) or 0.0)
        if ov_cov < 0.95:
            return [], {"skip_reason": f"low_overlay_coverage({ov_cov:.3f})"}
    else:
        lo, hi = session["qpc_window"]

    starts = [int(a) for a, _ in calls]
    eligible = {i for i, a in enumerate(starts) if lo <= a < hi}
    if len(eligible) < 20:
        return [], {"skip_reason": f"too_few_eligible({len(eligible)})"}

    with csv_path.open(encoding="utf-8-sig", newline="") as f:
        events = list(csv.DictReader(f))

    streams: dict[str, dict[int, dict[str, str]]] = {}
    for e in events:
        t = int(e["present_start_qpc"])
        i = bisect_right(starts, t) - 1
        if i not in eligible or t > int(calls[i][1]):
            continue
        sc = e["swap_chain_index"]
        streams.setdefault(sc, {})
        if i in streams[sc]:
            return [], {"skip_reason": "duplicate_present_in_call"}
        streams[sc][i] = e

    valid_streams = [s for s in streams.values() if len(s) >= 0.95 * len(eligible)]
    if len(valid_streams) != 1:
        counts = {k: len(v) for k, v in streams.items()}
        return [], {"skip_reason": f"stream_coverage_mismatch(found={len(valid_streams)},elig={len(eligible)},streams={counts})"}
    stream = valid_streams[0]

    records: list[dict[str, Any]] = []
    dropped = 0
    for i in sorted(stream):
        e = stream[i]
        if e["dropped"] == "1":
            dropped += 1
            continue
        if not e["until_displayed_ms"] or not e["render_present_ms"]:
            continue
        cb_ms, drain_b, drain_e, pres_ms = cap_clock[i]
        eff_row = eff_clock[i]
        p_qpc_ms = int(e["present_start_qpc"]) * 1000.0 / hz
        until_disp = float(e["until_displayed_ms"])
        render_ms = float(e["render_present_ms"])
        disp_ms = p_qpc_ms + until_disp
        ready_ms = p_qpc_ms + render_ms
        if not (0 < cb_ms <= drain_b <= drain_e <= p_qpc_ms + 1.0):
            continue
        records.append({
            "idx": i,
            "present_mode": e["present_mode"],
            "callback_ms": float(cb_ms),
            "drain_begin_ms": float(drain_b),
            "drain_end_ms": float(drain_e),
            "present_at_ms": float(p_qpc_ms),
            "until_displayed_ms": until_disp,
            "render_present_ms": render_ms,
            "ready_ms": ready_ms,
            "disp_ms": disp_ms,
            "cap_to_drain_ms": float(drain_b - cb_ms),
            "cap_to_present_ms": float(p_qpc_ms - cb_ms),
            "cap_to_ready_ms": float(ready_ms - cb_ms),
            "accepted_effect": bool(eff_row[9]) if len(eff_row) > 9 else False,
            "eff_cap_wait_ms": float(eff_row[11]) if len(eff_row) > 11 else 0.0,
        })
    if len(records) < 30:
        return [], {"skip_reason": f"too_few_matched_records({len(records)})"}
    return records, {"matched": len(records), "eligible": len(eligible), "dropped": dropped}


def _estimate_refresh_grid(disp_times: list[float], nominal_T: float = 1000.0 / 120.0) -> tuple[float, float, float]:
    """Fit phase t0 (mod T) from observed display scanout timestamps via circular mean."""
    two_pi_over_T = 2.0 * math.pi / nominal_T
    sx = sum(math.cos(t * two_pi_over_T) for t in disp_times)
    sy = sum(math.sin(t * two_pi_over_T) for t in disp_times)
    phase = math.atan2(sy, sx) / two_pi_over_T
    if phase < 0:
        phase += nominal_T
    residuals = []
    for t in disp_times:
        k = round((t - phase) / nominal_T)
        residuals.append(abs(t - (phase + k * nominal_T)))
    return nominal_T, phase, median(residuals)


def _snap_next_vblank(t_ready: float, phase: float, period: float) -> float:
    k = math.ceil((t_ready - phase - 1e-6) / period)
    return phase + k * period


def analyze_arm_a1(records: list[dict[str, Any]]) -> dict[str, Any]:
    gaps = [records[i]["disp_ms"] - records[i - 1]["disp_ms"] for i in range(1, len(records))]
    ready_gaps = [records[i]["ready_ms"] - records[i - 1]["ready_ms"] for i in range(1, len(records))]
    cb_gaps = [records[i]["callback_ms"] - records[i - 1]["callback_ms"] for i in range(1, len(records))]
    med_gap = median(gaps)
    med_cb_gap = median(cb_gaps)
    med_cap_to_pres = median(r["cap_to_present_ms"] for r in records)
    med_render = median(r["render_present_ms"] for r in records)
    med_vblank_slack = median(r["until_displayed_ms"] - r["render_present_ms"] for r in records)

    threshold = 1.5 * med_gap
    causes = Counter()
    long_gap_examples: list[dict[str, Any]] = []
    for i in range(1, len(records)):
        g = gaps[i - 1]
        if g <= threshold:
            continue
        prev = records[i - 1]
        cur = records[i]
        d_cb = cb_gaps[i - 1]
        # Exact telescoping decomposition of (disp[i] - disp[i-1]) - med_cb_gap:
        comp_cb = d_cb - med_cb_gap
        comp_slot = cur["cap_to_present_ms"] - prev["cap_to_present_ms"]
        comp_gpu = cur["render_present_ms"] - prev["render_present_ms"]
        comp_vblank = (cur["until_displayed_ms"] - cur["render_present_ms"]) - (
            prev["until_displayed_ms"] - prev["render_present_ms"]
        )
        scores = {
            "no_new_game_frame": comp_cb,
            "late_capture_or_no_slot": comp_slot,
            "waiting_behind_game_gpu": comp_gpu,
            "missed_refresh_quantization": comp_vblank,
        }
        best_cause, best_val = max(scores.items(), key=lambda kv: kv[1])
        cause = best_cause if best_val >= 4.0 else "unknown"
        causes[cause] += 1
        if len(long_gap_examples) < 5:
            long_gap_examples.append({
                "idx": cur["idx"],
                "gap_ms": round(g, 2),
                "ready_gap_ms": round(ready_gaps[i - 1], 2),
                "comp_cb_ms": round(comp_cb, 2),
                "comp_slot_ms": round(comp_slot, 2),
                "comp_gpu_ms": round(comp_gpu, 2),
                "comp_vblank_ms": round(comp_vblank, 2),
                "cause": cause,
            })

    disp_stats = summary_stats(gaps)
    ready_stats = summary_stats(ready_gaps)
    quant_delta_p95 = round(disp_stats["p95"] - ready_stats["p95"], 4)
    quant_delta_p99 = round(disp_stats["p99"] - ready_stats["p99"], 4)

    return {
        "n_intervals": len(gaps),
        "median_gap_ms": round(med_gap, 4),
        "threshold_1_5x_ms": round(threshold, 4),
        "long_gaps_count": int(sum(causes.values())),
        "causes": dict(causes),
        "displayed_gaps_ms": disp_stats,
        "continuous_ready_gaps_ms": ready_stats,
        "quantization_p95_overhead_ms": quant_delta_p95,
        "quantization_p99_overhead_ms": quant_delta_p99,
        "medians": {
            "callback_interval_ms": round(med_cb_gap, 3),
            "cap_to_drain_ms": round(median(r["cap_to_drain_ms"] for r in records), 3),
            "cap_to_present_ms": round(med_cap_to_pres, 3),
            "render_present_ms": round(med_render, 3),
            "until_displayed_ms": round(median(r["until_displayed_ms"] for r in records), 3),
            "vblank_slack_ms": round(med_vblank_slack, 3),
        },
        "examples": long_gap_examples,
    }


def simulate_arm_a2(records: list[dict[str, Any]], window_n: int = 40) -> dict[str, Any]:
    T, phase, grid_med_err = _estimate_refresh_grid([r["disp_ms"] for r in records])
    rec_gaps = [records[i]["disp_ms"] - records[i - 1]["disp_ms"] for i in range(1, len(records))]
    rec_stats = summary_stats(rec_gaps)

    # Estimate minimum DWM latch margin observed in immediate path (quantile 10% of until_displayed - render)
    slacks = sorted(max(0.0, r["until_displayed_ms"] - r["render_present_ms"]) for r in records)
    # Wait: if present + render finishes epsilon before vblank, DWM either catches that vblank or next.
    # Calibrate margin from best-fit small constant margin in [0.0, 2.0] ms against recorded disp_ms.
    best_margin = 0.0
    best_err = 1e9
    for cand_m in (0.0, 0.25, 0.5, 0.75, 1.0, 1.5, 2.0):
        errs = [abs(_snap_next_vblank(r["ready_ms"] + cand_m, phase, T) - r["disp_ms"]) for r in records]
        me = sum(errs) / len(errs)
        if me < best_err:
            best_err = me
            best_margin = cand_m

    sim_imm_times = [_snap_next_vblank(r["ready_ms"] + best_margin, phase, T) for r in records]
    # Keep monotonic non-overlapping displays per physical refresh where immediate timestamps step
    for i in range(1, len(sim_imm_times)):
        if sim_imm_times[i] < sim_imm_times[i - 1] + T * 0.5:
            sim_imm_times[i] = sim_imm_times[i - 1] + T
    sim_imm_gaps = [sim_imm_times[i] - sim_imm_times[i - 1] for i in range(1, len(sim_imm_times))]
    sim_imm_stats = summary_stats(sim_imm_gaps)

    rel_p50_err = abs(sim_imm_stats["p50"] - rec_stats["p50"]) / max(1e-6, rec_stats["p50"])
    rel_p95_err = abs(sim_imm_stats["p95"] - rec_stats["p95"]) / max(1e-6, rec_stats["p95"])
    rel_p99_err = abs(sim_imm_stats["p99"] - rec_stats["p99"]) / max(1e-6, rec_stats["p99"])
    reproduced_ok = max(rel_p50_err, rel_p95_err, rel_p99_err) <= 0.10

    sims: dict[str, Any] = {}
    for q_pct in (0.80, 0.90):
        key = f"rolling_p{int(round(q_pct * 100))}"
        hist: list[float] = []
        paced_times: list[float] = []
        added_delays: list[float] = []
        for idx, r in enumerate(records):
            if len(hist) >= 10:
                d_val = pct(hist[-window_n:], q_pct)
                target_t = max(r["ready_ms"] + best_margin, r["callback_ms"] + d_val + best_margin)
            else:
                target_t = r["ready_ms"] + best_margin
            t_disp = _snap_next_vblank(target_t, phase, T)
            if paced_times and t_disp < paced_times[-1] + T * 0.5:
                t_disp = paced_times[-1] + T
            paced_times.append(t_disp)
            added_delays.append(max(0.0, t_disp - sim_imm_times[idx]))
            hist.append(r["cap_to_ready_ms"])

        # Score steady window after warmup (skip first 15 frames)
        w0 = min(15, len(records) // 4)
        p_gaps = [paced_times[i] - paced_times[i - 1] for i in range(w0 + 1, len(paced_times))]
        b_gaps = [sim_imm_times[i] - sim_imm_times[i - 1] for i in range(w0 + 1, len(sim_imm_times))]
        cb_steps = [records[i]["callback_ms"] - records[i - 1]["callback_ms"] for i in range(w0 + 1, len(records))]
        imm_step_err = [abs(b_gaps[k] - cb_steps[k]) for k in range(len(b_gaps))]
        paced_step_err = [abs(p_gaps[k] - cb_steps[k]) for k in range(len(p_gaps))]
        delay_slice = added_delays[w0:]
        b_st = summary_stats(b_gaps)
        p_st = summary_stats(p_gaps)
        p95_change_pct = round(100.0 * (p_st["p95"] - b_st["p95"]) / max(1e-6, b_st["p95"]), 2)
        sims[key] = {
            "baseline_post_warmup": b_st,
            "paced": p_st,
            "gap_p95_change_pct": p95_change_pct,
            "added_delay_ms": summary_stats(delay_slice),
            "step_error_abs_ms_baseline": summary_stats(imm_step_err),
            "step_error_abs_ms_paced": summary_stats(paced_step_err),
        }

    return {
        "grid_period_ms": round(T, 5),
        "grid_fit_med_residual_ms": round(grid_med_err, 4),
        "best_margin_ms": best_margin,
        "mean_point_err_ms": round(best_err, 4),
        "recorded_gaps_ms": rec_stats,
        "reproduced_imm_gaps_ms": sim_imm_stats,
        "reproduced_rel_err": {
            "p50": round(rel_p50_err, 4),
            "p95": round(rel_p95_err, 4),
            "p99": round(rel_p99_err, 4),
        },
        "reproduced_within_10pct": reproduced_ok,
        "simulations": sims,
    }


def collect_energy_comparison(run_dir: Path) -> list[dict[str, Any]]:
    rows: list[dict[str, Any]] = []
    for en_path in sorted(run_dir.glob("*.energy.json")):
        stem = en_path.name[:-len(".energy.json")]
        data = json.loads(en_path.read_text(encoding="utf-8"))
        # For off/blit (fresh_corrections == 0), window_power holds PDH rails while rails is {}.
        rails = data.get("window_power") or data.get("rails") or {}
        row: dict[str, Any] = {
            "arm_key": stem,
            "status": data.get("status"),
            "fresh_corrections": data.get("fresh_corrections"),
        }
        for rname in ("GPU", "CPU", "NPU", "SOC", "SYSTEM", "CPU_CLUSTER_0", "CPU_CLUSTER_1", "CPU_CLUSTER_2", "MEMORY", "INFRA"):
            if rname in rails and "mean_w" in rails[rname]:
                row[f"{rname}_w"] = round(float(rails[rname]["mean_w"]), 3)
        if "CPU_w" not in row and all(f"{c}_w" in row for c in ("CPU_CLUSTER_0", "CPU_CLUSTER_1", "CPU_CLUSTER_2")):
            row["CPU_w"] = round(row["CPU_CLUSTER_0_w"] + row["CPU_CLUSTER_1_w"] + row["CPU_CLUSTER_2_w"], 3)
        rows.append(row)
    return rows


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--out", type=Path, required=True)
    args = ap.parse_args()

    out: dict[str, Any] = {"runs": {}, "a2_summary": {}, "a1_totals": Counter()}
    a2_eligible_runs: dict[str, list[dict[str, Any]]] = {"rolling_p80": [], "rolling_p90": []}

    for run_id in CANDIDATE_RUNS:
        run_dir = PACE_GAME_ROOT / run_id
        if not run_dir.is_dir():
            continue
        arms_out: dict[str, Any] = {}
        skipped: dict[str, Any] = {}
        for js_path in sorted(run_dir.glob("*.json")):
            if js_path.name.endswith((".energy.json", ".display.json")) or js_path.name in (
                "power.json", "rejected.json", "renderer_run.json", "summary.json"
            ):
                continue
            ov_csv = js_path.with_suffix(".overlay.csv")
            if not ov_csv.exists():
                continue
            session = json.loads(js_path.read_text(encoding="utf-8"))
            records, meta = _match_overlay_rows(session, ov_csv, js_path.with_suffix(".display.json"))
            if not records:
                skipped[js_path.stem] = meta
                continue
            a1 = analyze_arm_a1(records)
            a2 = simulate_arm_a2(records)
            for k, v in a1["causes"].items():
                out["a1_totals"][k] += v
            arms_out[js_path.stem] = {"meta": meta, "a1": a1, "a2": a2}

        energy_rows = collect_energy_comparison(run_dir)
        out["runs"][run_id] = {
            "arms": arms_out,
            "skipped_arms": skipped,
            "energy": energy_rows,
        }

        # Aggregate default overlap arm per run for A2 decision check
        overlap_arms = [v for k, v in arms_out.items() if "direct-clock-overlap" in k and "area" not in k and "wide8" not in k and "phase" not in k]
        if not overlap_arms:
            overlap_arms = list(arms_out.values())
        for qk in ("rolling_p80", "rolling_p90"):
            repro = [a["a2"] for a in overlap_arms if a["a2"]["reproduced_within_10pct"]]
            if repro:
                med_gain = median(a["simulations"][qk]["gap_p95_change_pct"] for a in repro)
                med_add = median(a["simulations"][qk]["added_delay_ms"]["p50"] for a in repro)
                a2_eligible_runs[qk].append({
                    "run_id": run_id,
                    "arms": len(repro),
                    "med_gap_p95_change_pct": round(med_gain, 2),
                    "med_added_delay_p50_ms": round(med_add, 3),
                    "passes_run_gate": (med_gain <= -15.0 and med_add <= 8.3),
                })

    out["a1_totals"] = dict(out["a1_totals"])
    out["a2_summary"] = {
        qk: {
            "runs": rows,
            "runs_passing_gate": sum(1 for r in rows if r["passes_run_gate"]),
            "overall_go": sum(1 for r in rows if r["passes_run_gate"]) >= 3,
        }
        for qk, rows in a2_eligible_runs.items()
    }
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text(json.dumps(out, indent=2), encoding="utf-8")
    print(json.dumps({
        "a1_totals": out["a1_totals"],
        "a2_summary": out["a2_summary"],
    }, indent=2))


if __name__ == "__main__":
    main()
