"""Paired interleaved-block benchmark scheduling and fixed-limit non-inferiority statistics.

Implements HexEn r33 Step 1e + r35 Step 6 requirements:
- Interleaved paired schedules with >= 6 blocks per comparison (balanced order per block).
- Exact paired block differences with Student-t 95% confidence intervals.
- Fixed pre-declared allowed-loss limits (no regression waivers from high A/A noise floors).
- A/A runs used strictly for block-count sizing (recommended_blocks_from_aa).
- Verdicts evaluated in strict order: IMPROVED -> NO MEANINGFUL LOSS -> REGRESSED -> INCONCLUSIVE.
- INCONCLUSIVE is NEVER reported as a pass.
- Full-column reporting that always surfaces every REGRESSED and INCONCLUSIVE metric.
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
    "gap_p99_ms": False,
    "long_gap_share_pct": False,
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
    "mme_bad_pct": False,
    "mme_bad_moving_pct": False,
    "mme_bad_still_pct": False,
    "mme_gave_up_pct": False,
}

ALL_REPORT_METRICS: tuple[str, ...] = tuple(METRIC_HIGHER_IS_BETTER.keys())

# r35 Step 6 + r37 Step 1: Fixed allowed-loss limits declared BEFORE any benchmark run.
# Tuple format: ("pct", fraction_of_baseline_med) or ("abs", absolute_units).
ALLOWED_LOSS_SPEC: dict[str, tuple[str, float]] = {
    "game_fps": ("pct", 0.03),
    "gap_p95_ms": ("abs", 3.0),
    "age_p95_ms": ("abs", 5.0),
    "confirmed_age_p95_ms": ("abs", 5.0),
    "real_confirmed_age_p95_ms": ("abs", 5.0),
    "joules_per_confirmed_display": ("pct", 0.03),
    "joules_per_fresh": ("pct", 0.03),
    "confirmed_displayed_fps": ("pct", 0.03),
    "fresh_s": ("pct", 0.03),
    # r37/r38/r40 picture-matching gate: gate on overall bad %, bad-moving %, and bad-still %.
    # >0.5 pp overall, >1.0 pp moving, or >0.1 pp still worsening is REGRESSED.
    "mme_bad_pct": ("abs", 0.5),
    "mme_bad_moving_pct": ("abs", 1.0),
    "mme_bad_still_pct": ("abs", 0.1),
    "mme_gave_up_pct": ("abs", 1.0),
}


def allowed_loss_limit(metric: str, baseline_med: float | None) -> float | None:
    """Return the fixed positive allowed-loss threshold for `metric`, or None if unspecified."""
    spec = ALLOWED_LOSS_SPEC.get(metric)
    if spec is None:
        return None
    kind, val = spec
    if kind == "abs":
        return float(val)
    if kind == "pct":
        if baseline_med is None or not math.isfinite(float(baseline_med)) or abs(float(baseline_med)) <= 1e-9:
            return None
        return abs(float(baseline_med)) * float(val)
    return None


def classify_ci_verdict(
    ci_lo: float,
    ci_hi: float,
    *,
    higher_is_better: bool,
    allowed_loss: float | None,
) -> str:
    """Classify a paired 95% CI [ci_lo, ci_hi] using r35 Step 6 fixed-limit rules.

    Checked strictly in this order:
      1. IMPROVED:           whole interval is on the good side of zero.
      2. NO MEANINGFUL LOSS: bad end of the interval is within `allowed_loss`.
      3. REGRESSED:          whole interval is on the bad side of zero.
      4. INCONCLUSIVE:       anything else (never a pass!).
    """
    if not (math.isfinite(ci_lo) and math.isfinite(ci_hi)):
        return "INSUFFICIENT_PAIRS"
    if higher_is_better:
        if ci_lo > 0.0:
            return "IMPROVED"
        if allowed_loss is not None and math.isfinite(allowed_loss) and ci_lo >= -float(allowed_loss):
            return "NO MEANINGFUL LOSS"
        if ci_hi < 0.0:
            return "REGRESSED"
        return "INCONCLUSIVE"
    else:
        if ci_hi < 0.0:
            return "IMPROVED"
        if allowed_loss is not None and math.isfinite(allowed_loss) and ci_hi <= float(allowed_loss):
            return "NO MEANINGFUL LOSS"
        if ci_lo > 0.0:
            return "REGRESSED"
        return "INCONCLUSIVE"


def is_pass_verdict(verdict: str) -> bool:
    """Only IMPROVED and NO MEANINGFUL LOSS count as a pass; INCONCLUSIVE never passes."""
    return verdict in ("IMPROVED", "NO MEANINGFUL LOSS")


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
    allowed_loss: float | None = None,
    require_valid: bool = True,
) -> dict[str, Any]:
    """Compute paired (B - A) differences across matching blocks with a 95% Student-t CI.

    r35 Step 6: Verdicts use fixed pre-declared allowed-loss limits (NEVER waived by aa_sdc).
    """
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
            "allowed_loss": None,
            "aa_sdc": aa_sdc,
            "verdict": "UNAVAILABLE",
            "passed": False,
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

    eff_limit = (
        float(allowed_loss)
        if (allowed_loss is not None and math.isfinite(allowed_loss))
        else allowed_loss_limit(metric, a_med)
    )
    verdict = (
        classify_ci_verdict(ci_lo, ci_hi, higher_is_better=higher_better, allowed_loss=eff_limit)
        if n >= 2
        else "INSUFFICIENT_PAIRS"
    )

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
        "allowed_loss": round(eff_limit, 3) if eff_limit is not None else None,
        "aa_sdc": round(float(aa_sdc), 3) if aa_sdc is not None else None,
        "verdict": verdict,
        "passed": is_pass_verdict(verdict),
    }


def summarize_aa_noise(
    rows_a: list[dict[str, Any]],
    rows_b: list[dict[str, Any]],
    *,
    metrics: tuple[str, ...] = ALL_REPORT_METRICS,
    require_valid: bool = True,
) -> dict[str, dict[str, Any]]:
    """Measure per-metric A/A variance strictly for block-count sizing (never to waive regressions)."""
    out: dict[str, dict[str, Any]] = {}
    for m in metrics:
        p = paired_metric_diff(rows_a, rows_b, m, require_valid=require_valid)
        sdc: float | None = None
        if p["ci95_low"] is not None and p["ci95_high"] is not None:
            sdc = round(max(abs(p["ci95_low"]), abs(p["ci95_high"])), 3)
        p["sdc_95"] = sdc
        out[m] = p
    return out


def recommended_blocks_from_aa(
    aa_noise: dict[str, dict[str, Any]],
    *,
    mode: str = "async",
    min_blocks: int = 6,
    max_blocks: int = 30,
) -> dict[str, dict[str, Any]]:
    """Compute minimum paired blocks N needed for each primary metric's A/A 95% half-width
    (t_{0.975, N-1} * sd / sqrt(N)) to fit inside its fixed allowed_loss limit.
    """
    primary = PRIMARY_METRICS.get(mode, PRIMARY_METRICS["async"])
    out: dict[str, dict[str, Any]] = {}
    for m in primary:
        entry = aa_noise.get(m)
        if not isinstance(entry, dict) or entry.get("diff_sd") is None:
            continue
        limit = entry.get("allowed_loss")
        if limit is None:
            limit = allowed_loss_limit(m, entry.get("a_med"))
        if limit is None or limit <= 0.0:
            continue
        sd = float(entry["diff_sd"])
        rec_n = max_blocks
        for n in range(max(2, min_blocks), max_blocks + 1):
            hw = t_crit_95(n - 1) * (sd / math.sqrt(n))
            if hw <= float(limit):
                rec_n = n
                break
        else:
            rec_n = max_blocks + 1  # needs > max_blocks
        out[m] = {
            "diff_sd": round(sd, 3),
            "allowed_loss": round(float(limit), 3),
            "recommended_blocks": rec_n,
            "fits_in_min_blocks": rec_n <= min_blocks,
        }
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
    """Compare arm B against baseline arm A across ALL metrics using fixed non-inferiority limits,
    explicitly listing every REGRESSED and INCONCLUSIVE metric.
    """
    primary = PRIMARY_METRICS.get(mode, PRIMARY_METRICS["async"])
    per_metric: dict[str, dict[str, Any]] = {}
    regressions: list[str] = []
    improvements: list[str] = []
    no_meaningful_loss: list[str] = []
    inconclusive: list[str] = []
    primary_measured = 0
    primary_passed = 0
    for m in metrics:
        sdc = None
        if aa_noise and m in aa_noise:
            sdc = aa_noise[m].get("sdc_95")
        entry = paired_metric_diff(rows_a, rows_b, m, aa_sdc=sdc, require_valid=require_valid)
        entry["is_primary"] = m in primary
        per_metric[m] = entry
        v = entry["verdict"]
        if v == "REGRESSED":
            regressions.append(m)
        elif v == "IMPROVED":
            improvements.append(m)
        elif v == "NO MEANINGFUL LOSS":
            no_meaningful_loss.append(m)
        elif v == "INCONCLUSIVE":
            inconclusive.append(m)
        if entry["is_primary"] and entry["n_pairs"] > 0:
            primary_measured += 1
            if entry["passed"]:
                primary_passed += 1
    pic_mov_entry = per_metric.get("mme_bad_moving_pct")
    pic_all_entry = per_metric.get("mme_bad_pct")
    picture_verdict: str | None = None
    picture_overall_verdict: str | None = None
    picture_regressed = False
    if isinstance(pic_mov_entry, dict) and pic_mov_entry.get("n_pairs", 0) >= 2:
        picture_verdict = str(pic_mov_entry["verdict"])
        if picture_verdict == "REGRESSED":
            picture_regressed = True
    if isinstance(pic_all_entry, dict) and pic_all_entry.get("n_pairs", 0) >= 2:
        picture_overall_verdict = str(pic_all_entry["verdict"])
        if picture_overall_verdict == "REGRESSED":
            picture_regressed = True
    all_primary_ok = (primary_measured > 0 and primary_passed == primary_measured) and not picture_regressed
    return {
        "mode": mode,
        "primary_metrics": list(primary),
        "metrics": per_metric,
        "improvements": improvements,
        "no_meaningful_loss": no_meaningful_loss,
        "regressions": regressions,
        "inconclusive": inconclusive,
        "picture_verdict": picture_verdict,
        "picture_overall_verdict": picture_overall_verdict,
        "picture_regressed": picture_regressed,
        "all_primary_passed": all_primary_ok,
    }


def format_comparison_table(
    label_a: str,
    label_b: str,
    comp: dict[str, Any],
) -> str:
    """Format every metric column (never hiding REGRESSED, INCONCLUSIVE, or secondary metrics)."""
    lines = [
        f"Paired comparison ({comp['mode']}): {label_b} vs baseline {label_a}",
        f"{'Metric':<28} | {'Pri':<3} | {'N':>2} | {'Base med':>9} | {'Cand med':>9} | {'Mean diff':>9} | {'95% CI':<19} | {'Limit':>7} | Verdict",
        "-" * 120,
    ]
    for m, d in comp["metrics"].items():
        if d["n_pairs"] == 0 and d["a_med"] is None:
            continue
        pri = "*" if d.get("is_primary") else ""
        ci = f"[{d['ci95_low']:+.2f}, {d['ci95_high']:+.2f}]" if d["ci95_low"] is not None else "n/a"
        lim = f"{d['allowed_loss']:.2f}" if d.get("allowed_loss") is not None else "n/a"
        a_s = f"{d['a_med']:.2f}" if d["a_med"] is not None else "n/a"
        b_s = f"{d['b_med']:.2f}" if d["b_med"] is not None else "n/a"
        dm = f"{d['diff_mean']:+.2f}" if d["diff_mean"] is not None else "n/a"
        lines.append(
            f"{m:<28} | {pri:<3} | {d['n_pairs']:>2} | {a_s:>9} | {b_s:>9} | {dm:>9} | {ci:<19} | {lim:>7} | {d['verdict']}"
        )
    if comp.get("regressions"):
        lines.append("REGRESSIONS DETECTED: " + ", ".join(comp["regressions"]))
    if comp.get("inconclusive"):
        lines.append("INCONCLUSIVE (NOT A PASS): " + ", ".join(comp["inconclusive"]))
    if comp.get("picture_regressed"):
        parts: list[str] = []
        for pk in ("mme_bad_pct", "mme_bad_moving_pct"):
            pm = comp["metrics"].get(pk) or {}
            if pm.get("verdict") == "REGRESSED":
                parts.append(
                    f"{pk} REGRESSED {pm.get('diff_mean', 0.0):+.2f}% "
                    f"[{pm.get('ci95_low', 0.0):+.2f}, {pm.get('ci95_high', 0.0):+.2f}]"
                )
        lines.append("PICTURE TRADE (DOES NOT PASS ON ITS OWN): " + "; ".join(parts))
    lines.append(f"PRIMARY GATE: {'PASS' if comp.get('all_primary_passed') else 'FAIL / INCONCLUSIVE'}")
    return "\n".join(lines)
