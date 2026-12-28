"""Paired interleaved-block benchmark scheduling and noise-calibrated statistics.

Implements HexEn r33 Step 1e requirements:
- Interleaved paired schedules with >= 6 blocks per comparison (balanced order per block).
- Exact paired block differences with Student-t 95% confidence intervals.
- A/A smallest detectable change (SDC) calibration before any A/B decision.
- Pre-declared primary metrics per mode (Async / Sync).
- Full-column reporting that always surfaces regressions alongside improvements.
"""
from __future__ import annotations

import math
import statistics
from typing import Any


# Two-tailed 95% Student-t critical values (alpha = 0.05) for df = 1..30.
_T_CRIT_95: dict[int, float] = {
    1: 12.706, 2: 4.303, 3: 3.182, 4: 2.776, 5: 2.571,
    6: 2.447, 7: 2.365, 8: 2.306, 9: 2.262, 10: 2.228,
    11: 2.201, 12: 2.179, 13: 2.160, 14: 2.145, 15: 2.131,
    16: 2.120, 17: 2.110, 18: 2.101, 19: 2.093, 20: 2.086,
    21: 2.080, 22: 2.074, 23: 2.069, 24: 2.064, 25: 2.060,
    26: 2.056, 27: 2.052, 28: 2.048, 29: 2.045, 30: 2.042,
}


def t_crit_95(df: int) -> float:
    if df <= 0:
        return math.nan
    if df <= 30:
        return _T_CRIT_95[df]
    return 1.960


# Pre-declared primary metrics per mode (chosen BEFORE any A/B evaluation).
PRIMARY_METRICS: dict[str, tuple[str, ...]] = {
    "async": (
        "fresh_s",
        "confirmed_age_p95_ms",
        "age_p95_ms",
        "gap_p95_ms",
        "confirmed_displayed_fps",
        "game_fps",
        "joules_per_confirmed_display",
    ),
    "sync": (
        "fresh_s",
        "confirmed_age_p95_ms",
        "age_p95_ms",
        "gap_p95_ms",
        "confirmed_displayed_fps",
        "game_fps",
        "joules_per_confirmed_display",
    ),
}

# Directionality for EVERY reported metric: True = higher is better, False = lower is better.
METRIC_HIGHER_IS_BETTER: dict[str, bool] = {
    "fresh_s": True,
    "age_p50_ms": False,
    "age_p95_ms": False,
    "confirmed_age_p50_ms": False,
    "confirmed_age_p95_ms": False,
    "real_confirmed_age_p95_ms": False,
    "real_ptd_p95_ms": False,
    "gap_p95_ms": False,
    "confirmed_displayed_fps": True,
    "dropped_pct": False,
    "game_fps": True,
    "soc_w": False,
    "gpu_w": False,
    "npu_w": False,
    "joules_per_fresh": False,
    "joules_per_confirmed_display": False,
    "npu_pickup_p50_ms": False,
    "npu_pickup_p95_ms": False,
    "pace_wait_p50_ms": False,
    "pace_wait_p95_ms": False,
    "vk_dx12_service_p50_ms": False,
    "vk_dx12_service_p95_ms": False,
    "dx12_late_draw_rate_pct": False,
    "dx12_wait_p95_ms": False,
    "dx12_wait_max_ms": False,
    "present_wait_p95_ms": False,
    "acquire_p95_ms": False,
}

ALL_REPORT_METRICS: tuple[str, ...] = tuple(METRIC_HIGHER_IS_BETTER.keys())


def interleaved_blocks_schedule(
    specs: list[tuple[str, str, str, str, list[str], bool]],
    *,
    blocks: int = 6,
) -> list[tuple[str, str, str, str, str, list[str], bool, int]]:
    """Build an interleaved paired block schedule with balanced within-block ordering.

    Each input spec is (group, mode, presentation, preset, extra_args, expect_foveated).
    Returns (tag, group, mode, presentation, preset, extra_args, expect_foveated, block_idx).

    For 2 arms (A, B) with blocks=6: AB, BA, AB, BA, AB, BA.
    For k >= 3 arms: cyclic rotation + alternating reversal across blocks so every arm
    appears equally often early and late, canceling monotonic thermal/clock drift.
    """
    if blocks < 1:
        raise ValueError("blocks must be >= 1")
    n = len(specs)
    out: list[tuple[str, str, str, str, str, list[str], bool, int]] = []
    for b in range(blocks):
        if n == 2:
            order = [0, 1] if (b % 2 == 0) else [1, 0]
        else:
            shift = (b // 2) % max(1, n)
            rotated = [(i + shift) % n for i in range(n)]
            order = rotated if (b % 2 == 0) else list(reversed(rotated))
        for idx in order:
            grp, mode, pres, preset, extra, exp_fov = specs[idx]
            tag = f"{grp}_b{b + 1}"
            out.append((tag, grp, mode, pres, preset, list(extra), exp_fov, b + 1))
    return out


def _valid_row(row: dict[str, Any]) -> bool:
    val = row.get("validity")
    if isinstance(val, dict):
        return val.get("status") == "VALID"
    return not row.get("issues")


def _index_by_block(rows: list[dict[str, Any]]) -> dict[int, dict[str, Any]]:
    by_b: dict[int, dict[str, Any]] = {}
    for idx, r in enumerate(rows):
        b = int(r.get("block") or (idx + 1))
        by_b[b] = r
    return by_b


def paired_metric_diff(
    rows_a: list[dict[str, Any]],
    rows_b: list[dict[str, Any]],
    metric: str,
    *,
    aa_sdc: float | None = None,
    require_valid: bool = True,
) -> dict[str, Any]:
    """Compute paired (B - A) differences across matching blocks with a 95% Student-t CI."""
    map_a = _index_by_block(rows_a)
    map_b = _index_by_block(rows_b)
    common_blocks = sorted(set(map_a) & set(map_b))

    vals_a: list[float] = []
    vals_b: list[float] = []
    diffs: list[float] = []
    skipped_invalid = 0
    for b in common_blocks:
        ra, rb = map_a[b], map_b[b]
        if require_valid and (not _valid_row(ra) or not _valid_row(rb)):
            skipped_invalid += 1
            continue
        va, vb = ra.get(metric), rb.get(metric)
        if va is None or vb is None:
            continue
        fa, fb = float(va), float(vb)
        if not (math.isfinite(fa) and math.isfinite(fb)):
            continue
        vals_a.append(fa)
        vals_b.append(fb)
        diffs.append(fb - fa)

    n = len(diffs)
    higher_better = METRIC_HIGHER_IS_BETTER.get(metric, True)
    if n == 0:
        return {
            "metric": metric,
            "n_pairs": 0,
            "total_blocks": len(common_blocks),
            "skipped_invalid": skipped_invalid,
            "higher_is_better": higher_better,
            "a_med": None,
            "b_med": None,
            "diff_med": None,
            "diff_mean": None,
            "diff_sd": None,
            "ci95_low": None,
            "ci95_high": None,
            "half_width_95": None,
            "aa_sdc": aa_sdc,
            "verdict": "UNAVAILABLE",
        }

    a_med = round(statistics.median(vals_a), 3)
    b_med = round(statistics.median(vals_b), 3)
    d_med = round(statistics.median(diffs), 3)
    d_mean = sum(diffs) / n
    d_sd = statistics.stdev(diffs) if n >= 2 else 0.0
    if n >= 2:
        hw = t_crit_95(n - 1) * (d_sd / math.sqrt(n))
        ci_lo = d_mean - hw
        ci_hi = d_mean + hw
    else:
        hw = math.nan
        ci_lo = math.nan
        ci_hi = math.nan

    # Classification against 95% CI and optional A/A smallest detectable change (SDC).
    verdict = "INSUFFICIENT_PAIRS"
    if n >= 2 and math.isfinite(ci_lo) and math.isfinite(ci_hi):
        eff_limit = float(aa_sdc) if (aa_sdc is not None and math.isfinite(aa_sdc) and aa_sdc >= 0.0) else 0.0
        if higher_better:
            if ci_lo > 0.0 and d_mean > eff_limit:
                verdict = "IMPROVED"
            elif ci_hi < 0.0 and (-d_mean) > eff_limit:
                verdict = "REGRESSED"
            else:
                verdict = "WITHIN_NOISE"
        else:
            if ci_hi < 0.0 and (-d_mean) > eff_limit:
                verdict = "IMPROVED"
            elif ci_lo > 0.0 and d_mean > eff_limit:
                verdict = "REGRESSED"
            else:
                verdict = "WITHIN_NOISE"

    return {
        "metric": metric,
        "n_pairs": n,
        "total_blocks": len(common_blocks),
        "skipped_invalid": skipped_invalid,
        "higher_is_better": higher_better,
        "a_med": a_med,
        "b_med": b_med,
        "diff_med": d_med,
        "diff_mean": round(d_mean, 3),
        "diff_sd": round(d_sd, 3),
        "ci95_low": round(ci_lo, 3) if math.isfinite(ci_lo) else None,
        "ci95_high": round(ci_hi, 3) if math.isfinite(ci_hi) else None,
        "half_width_95": round(hw, 3) if math.isfinite(hw) else None,
        "aa_sdc": round(float(aa_sdc), 3) if aa_sdc is not None else None,
        "verdict": verdict,
    }


def summarize_aa_noise(
    rows_a: list[dict[str, Any]],
    rows_b: list[dict[str, Any]],
    *,
    metrics: tuple[str, ...] = ALL_REPORT_METRICS,
    require_valid: bool = True,
) -> dict[str, dict[str, Any]]:
    """Calibrate per-metric noise floor (Smallest Detectable Change) from an A/A run.

    SDC = max(|ci95_low|, |ci95_high|), i.e. |mean_bias| + t_{0.975, n-1} * sd / sqrt(n),
    so any A/B claim must clear both the A/B 95% CI and the empirical A/A noise bound.
    """
    out: dict[str, dict[str, Any]] = {}
    for m in metrics:
        p = paired_metric_diff(rows_a, rows_b, m, require_valid=require_valid)
        sdc: float | None = None
        if p["ci95_low"] is not None and p["ci95_high"] is not None:
            sdc = round(max(abs(p["ci95_low"]), abs(p["ci95_high"])), 3)
        p["sdc_95"] = sdc
        out[m] = p
    return out


def paired_comparison(
    rows_a: list[dict[str, Any]],
    rows_b: list[dict[str, Any]],
    *,
    mode: str = "async",
    metrics: tuple[str, ...] = ALL_REPORT_METRICS,
    aa_noise: dict[str, dict[str, Any]] | None = None,
    require_valid: bool = True,
) -> dict[str, Any]:
    """Compare arm B against baseline arm A across ALL metrics, highlighting primary metrics
    and explicitly listing every regression.
    """
    primary = PRIMARY_METRICS.get(mode, PRIMARY_METRICS["async"])
    per_metric: dict[str, dict[str, Any]] = {}
    regressions: list[str] = []
    improvements: list[str] = []
    for m in metrics:
        sdc = None
        if aa_noise and m in aa_noise:
            sdc = aa_noise[m].get("sdc_95")
        entry = paired_metric_diff(rows_a, rows_b, m, aa_sdc=sdc, require_valid=require_valid)
        entry["is_primary"] = m in primary
        per_metric[m] = entry
        if entry["verdict"] == "REGRESSED":
            regressions.append(m)
        elif entry["verdict"] == "IMPROVED":
            improvements.append(m)
    return {
        "mode": mode,
        "primary_metrics": list(primary),
        "metrics": per_metric,
        "improvements": improvements,
        "regressions": regressions,
    }


def format_comparison_table(
    label_a: str,
    label_b: str,
    comp: dict[str, Any],
) -> str:
    """Format every metric column (never hiding regressions or secondary metrics)."""
    lines = [
        f"Paired comparison ({comp['mode']}): {label_b} vs baseline {label_a}",
        f"{'Metric':<28} | {'Pri':<3} | {'N':>2} | {'Base med':>9} | {'Cand med':>9} | {'Mean diff':>9} | {'95% CI':<19} | {'A/A SDC':>7} | Verdict",
        "-" * 114,
    ]
    for m, d in comp["metrics"].items():
        if d["n_pairs"] == 0 and d["a_med"] is None:
            continue
        pri = "*" if d.get("is_primary") else ""
        ci = f"[{d['ci95_low']:+.2f}, {d['ci95_high']:+.2f}]" if d["ci95_low"] is not None else "n/a"
        sdc = f"{d['aa_sdc']:.2f}" if d["aa_sdc"] is not None else "n/a"
        a_s = f"{d['a_med']:.2f}" if d["a_med"] is not None else "n/a"
        b_s = f"{d['b_med']:.2f}" if d["b_med"] is not None else "n/a"
        dm = f"{d['diff_mean']:+.2f}" if d["diff_mean"] is not None else "n/a"
        lines.append(
            f"{m:<28} | {pri:<3} | {d['n_pairs']:>2} | {a_s:>9} | {b_s:>9} | {dm:>9} | {ci:<19} | {sdc:>7} | {d['verdict']}"
        )
    if comp["regressions"]:
        lines.append("REGRESSIONS DETECTED: " + ", ".join(comp["regressions"]))
    return "\n".join(lines)
