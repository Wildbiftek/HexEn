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
# r43 Step 1b: picture_delay_mean_ms (<= +3 ms) and picture_delay_p95_ms (<= +5 ms),
# measured from captured_source_ms -> on screen, are mandatory primary metrics in async & sync.
PRIMARY_METRICS: dict[str, tuple[str, ...]] = {
    "async": (
        "fresh_s",
        "confirmed_age_p95_ms",
        "age_p95_ms",
        "picture_delay_mean_ms",
        "picture_delay_p95_ms",
        "gap_p95_ms",
        "confirmed_displayed_fps",
        "game_fps",
        "joules_per_confirmed_display",
    ),
    "sync": (
        "fresh_s",
        "confirmed_age_p95_ms",
        "age_p95_ms",
        "picture_delay_mean_ms",
        "picture_delay_p95_ms",
        "gap_p95_ms",
        "confirmed_displayed_fps",
        "game_fps",
        "joules_per_confirmed_display",
    ),
}

# Picture-quality gate metrics: ALL THREE must pass when picture validation is required,
# and any statistically established regression on ANY of the three blocks promotion.
PICTURE_METRICS: tuple[str, ...] = (
    "mme_bad_pct",
    "mme_bad_moving_pct",
    "mme_bad_still_pct",
)

PROMOTION_MIN_BLOCKS: int = 6

VALID_VERDICTS: tuple[str, ...] = (
    "IMPROVED",
    "NO MEANINGFUL LOSS",
    "REGRESSED",
    "INCONCLUSIVE",
    "INVALID",
    "NOT APPLICABLE",
)

# Directionality for EVERY reported metric: True = higher is better, False = lower is better.
METRIC_HIGHER_IS_BETTER: dict[str, bool] = {
    "fresh_s": True,
    "age_p50_ms": False,
    "age_p95_ms": False,
    "confirmed_age_p50_ms": False,
    "confirmed_age_p95_ms": False,
    "picture_delay_mean_ms": False,
    "picture_delay_p50_ms": False,
    "picture_delay_p95_ms": False,
    "source_to_pickup_mean_ms": False,
    "source_to_pickup_p50_ms": False,
    "source_to_pickup_p95_ms": False,
    "capture_to_on_screen_mean_ms": False,
    "capture_to_on_screen_p95_ms": False,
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
    "picture_delay_mean_ms": ("abs", 3.0),
    "picture_delay_p95_ms": ("abs", 5.0),
    "capture_to_on_screen_mean_ms": ("abs", 3.0),
    "capture_to_on_screen_p95_ms": ("abs", 5.0),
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
        return "INVALID"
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
    required: bool = True,
) -> dict[str, Any]:
    """Compute paired (B - A) differences across matching blocks with a 95% Student-t CI.

    r35 Step 6 + r41 Step 0: Verdicts use fixed pre-declared allowed-loss limits (NEVER waived
    by aa_sdc), distinguishing IMPROVED, NO MEANINGFUL LOSS, REGRESSED, INCONCLUSIVE, INVALID,
    and NOT APPLICABLE.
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
            "verdict": "INVALID" if required else "NOT APPLICABLE",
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
        else "INVALID"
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
    require_picture: bool = False,
    experiment_type: str | None = None,
    min_blocks: int = PROMOTION_MIN_BLOCKS,
    enforce_min_blocks: bool = False,
) -> dict[str, Any]:
    """Compare arm B against baseline arm A across ALL metrics using fixed non-inferiority limits.

    r41 Step 0 hardening:
    - Enforces ALL three picture-quality metrics (mme_bad_pct, mme_bad_moving_pct,
      mme_bad_still_pct): any statistically established regression on ANY of the three blocks
      promotion, and when require_picture=True (or experiment_type in ('picture', 'combined')),
      missing/insufficient/inconclusive picture metrics ALSO block promotion.
    - Never silently shrinks the mandatory primary denominator: every required primary metric
      must have >= 2 valid paired blocks and pass; missing/invalid primary metrics are reported
      explicitly and block promotion.
    - Clearly distinguishes speed-only experiments (picture_gate_verdict='NOT APPLICABLE',
      picture_validated=False) from picture-validated comparisons.
    """
    if experiment_type is not None:
        et = str(experiment_type).lower().strip()
        if et in ("picture", "combined"):
            require_picture = True
        elif et == "speed":
            require_picture = False
        else:
            raise ValueError(f"Unknown experiment_type: {experiment_type!r}")
    else:
        et = "combined" if require_picture else "speed"

    primary = PRIMARY_METRICS.get(mode, PRIMARY_METRICS["async"])
    metric_set = set(metrics)
    required_primary = [m for m in primary if m in metric_set]
    per_metric: dict[str, dict[str, Any]] = {}
    regressions: list[str] = []
    improvements: list[str] = []
    no_meaningful_loss: list[str] = []
    inconclusive: list[str] = []
    invalid_metrics: list[str] = []
    not_applicable: list[str] = []

    primary_measured = 0
    primary_passed = 0
    primary_missing: list[str] = []
    primary_invalid: list[str] = []

    for m in metrics:
        sdc = None
        if aa_noise and m in aa_noise:
            sdc = aa_noise[m].get("sdc_95")
        is_primary = m in primary
        is_req_picture = require_picture and (m in PICTURE_METRICS)
        entry = paired_metric_diff(
            rows_a, rows_b, m, aa_sdc=sdc, require_valid=require_valid,
            required=(is_primary or is_req_picture),
        )
        entry["is_primary"] = is_primary
        entry["is_picture_gate"] = m in PICTURE_METRICS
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
        elif v == "INVALID":
            invalid_metrics.append(m)
        elif v == "NOT APPLICABLE":
            not_applicable.append(m)

        if is_primary:
            if entry["n_pairs"] >= 2:
                primary_measured += 1
                if entry["passed"]:
                    primary_passed += 1
            else:
                primary_invalid.append(m)
                if entry["n_pairs"] == 0:
                    primary_missing.append(m)

    # Picture-quality gate: inspect ALL THREE metrics (overall, moving, stationary).
    picture_verdicts: dict[str, str] = {}
    picture_regressions: list[str] = []
    picture_inconclusive: list[str] = []
    picture_invalid: list[str] = []
    picture_measured = 0
    picture_passed = 0
    for pk in PICTURE_METRICS:
        entry = per_metric.get(pk)
        if not isinstance(entry, dict):
            picture_verdicts[pk] = "INVALID" if require_picture else "NOT APPLICABLE"
            if require_picture:
                picture_invalid.append(pk)
            continue
        pv = str(entry["verdict"])
        picture_verdicts[pk] = pv
        if entry.get("n_pairs", 0) >= 2:
            picture_measured += 1
            if entry.get("passed"):
                picture_passed += 1
            if pv == "REGRESSED":
                picture_regressions.append(pk)
            elif pv == "INCONCLUSIVE":
                picture_inconclusive.append(pk)
        elif require_picture:
            picture_invalid.append(pk)

    picture_regressed = bool(picture_regressions)
    picture_validated = (picture_measured == len(PICTURE_METRICS)) and (picture_passed == len(PICTURE_METRICS))
    if picture_regressed:
        picture_gate_verdict = "REGRESSED"
    elif require_picture and picture_invalid:
        picture_gate_verdict = "INVALID"
    elif require_picture and picture_inconclusive:
        picture_gate_verdict = "INCONCLUSIVE"
    elif picture_validated:
        picture_gate_verdict = "PASS"
    elif picture_measured > 0 and picture_inconclusive:
        picture_gate_verdict = "INCONCLUSIVE"
    elif picture_measured > 0:
        picture_gate_verdict = "INVALID"
    else:
        picture_gate_verdict = "NOT APPLICABLE"

    # Backward-compatible per-metric picture verdict shortcuts (None if NOT APPLICABLE).
    def _opt_pic(key: str) -> str | None:
        v = picture_verdicts.get(key)
        return None if v in (None, "NOT APPLICABLE") else v

    primary_required = len(required_primary)
    primary_pair_counts = [per_metric[m]["n_pairs"] for m in required_primary if m in per_metric]
    min_paired_blocks = min(primary_pair_counts) if primary_pair_counts else 0
    meets_min_blocks = (min_paired_blocks >= min_blocks) if primary_required > 0 else False

    speed_primary_ok = (
        primary_required > 0
        and primary_measured == primary_required
        and primary_passed == primary_required
    )
    picture_ok = (not picture_regressed) and (
        (not require_picture) or (picture_gate_verdict == "PASS")
    )
    coverage_ok = (not enforce_min_blocks) or meets_min_blocks
    all_primary_ok = speed_primary_ok and picture_ok and coverage_ok

    return {
        "mode": mode,
        "experiment_type": et,
        "require_picture": require_picture,
        "primary_metrics": required_primary,
        "primary_required": primary_required,
        "primary_measured": primary_measured,
        "primary_passed": primary_passed,
        "primary_missing": primary_missing,
        "primary_invalid": primary_invalid,
        "min_blocks_recommended": min_blocks,
        "min_paired_blocks": min_paired_blocks,
        "meets_min_blocks": meets_min_blocks,
        "metrics": per_metric,
        "improvements": improvements,
        "no_meaningful_loss": no_meaningful_loss,
        "regressions": regressions,
        "inconclusive": inconclusive,
        "invalid_metrics": invalid_metrics,
        "not_applicable": not_applicable,
        "picture_metrics": list(PICTURE_METRICS),
        "picture_verdicts": picture_verdicts,
        "picture_verdict": _opt_pic("mme_bad_moving_pct"),
        "picture_overall_verdict": _opt_pic("mme_bad_pct"),
        "picture_still_verdict": _opt_pic("mme_bad_still_pct"),
        "picture_regressions": picture_regressions,
        "picture_inconclusive": picture_inconclusive,
        "picture_invalid": picture_invalid,
        "picture_regressed": picture_regressed,
        "picture_validated": picture_validated,
        "picture_gate_verdict": picture_gate_verdict,
        "all_primary_passed": all_primary_ok,
    }


def format_comparison_table(
    label_a: str,
    label_b: str,
    comp: dict[str, Any],
) -> str:
    """Format every metric column (never hiding REGRESSED, INCONCLUSIVE, INVALID, or secondary metrics)."""
    lines = [
        f"Paired comparison ({comp['mode']}, type={comp.get('experiment_type', 'speed')}): {label_b} vs baseline {label_a}",
        f"{'Metric':<28} | {'Pri':<3} | {'N':>2} | {'Base med':>9} | {'Cand med':>9} | {'Mean diff':>9} | {'95% CI':<19} | {'Limit':>7} | Verdict",
        "-" * 120,
    ]
    for m, d in comp["metrics"].items():
        if d["n_pairs"] == 0 and d["a_med"] is None and d["verdict"] == "NOT APPLICABLE":
            continue
        pri = "*" if d.get("is_primary") else ("P" if d.get("is_picture_gate") else "")
        ci = f"[{d['ci95_low']:+.2f}, {d['ci95_high']:+.2f}]" if d["ci95_low"] is not None else "n/a"
        lim = f"{d['allowed_loss']:.2f}" if d.get("allowed_loss") is not None else "n/a"
        a_s = f"{d['a_med']:.2f}" if d["a_med"] is not None else "n/a"
        b_s = f"{d['b_med']:.2f}" if d["b_med"] is not None else "n/a"
        dm = f"{d['diff_mean']:+.2f}" if d["diff_mean"] is not None else "n/a"
        lines.append(
            f"{m:<28} | {pri:<3} | {d['n_pairs']:>2} | {a_s:>9} | {b_s:>9} | {dm:>9} | {ci:<19} | {lim:>7} | {d['verdict']}"
        )
    if comp.get("primary_invalid"):
        lines.append("MISSING / INVALID PRIMARY METRICS: " + ", ".join(comp["primary_invalid"]))
    if comp.get("regressions"):
        lines.append("REGRESSIONS DETECTED: " + ", ".join(comp["regressions"]))
    if comp.get("inconclusive"):
        lines.append("INCONCLUSIVE (NOT A PASS): " + ", ".join(comp["inconclusive"]))
    if comp.get("picture_regressed"):
        parts: list[str] = []
        for pk in PICTURE_METRICS:
            pm = comp["metrics"].get(pk) or {}
            if pm.get("verdict") == "REGRESSED":
                parts.append(
                    f"{pk} REGRESSED {pm.get('diff_mean', 0.0):+.2f}% "
                    f"[{pm.get('ci95_low', 0.0):+.2f}, {pm.get('ci95_high', 0.0):+.2f}]"
                )
        lines.append("PICTURE TRADE (DOES NOT PASS ON ITS OWN): " + "; ".join(parts))
    pg = comp.get("picture_gate_verdict", "NOT APPLICABLE")
    lines.append(f"PICTURE GATE: {pg} (validated={comp.get('picture_validated', False)})")
    if comp.get("primary_required", 0) > 0 and not comp.get("meets_min_blocks", True):
        lines.append(
            f"COVERAGE NOTE: min paired blocks={comp.get('min_paired_blocks', 0)} "
            f"< recommended promotion minimum ({comp.get('min_blocks_recommended', PROMOTION_MIN_BLOCKS)})"
        )
    if comp.get("all_primary_passed"):
        gate_label = "PASS"
    elif comp.get("primary_invalid") or (comp.get("require_picture") and pg == "INVALID"):
        gate_label = "FAIL (INVALID / MISSING REQUIRED METRICS)"
    elif comp.get("regressions") or comp.get("picture_regressed"):
        gate_label = "FAIL (REGRESSED)"
    else:
        gate_label = "FAIL / INCONCLUSIVE"
    lines.append(f"PRIMARY GATE: {gate_label}")
    return "\n".join(lines)
