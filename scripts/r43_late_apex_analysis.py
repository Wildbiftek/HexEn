"""HexEn r43 Step 2a/2b offline short-queue predictor, budget-sweep & GPU-latch analyzer.

Reads one or more session JSONs recorded with `--vk-late-apex shadow` (containing
`late_apex_shadow.per_frame_rows`) and reports:
  1. Short-queue (<10 ms) prevalence and exact AUC / accuracy / TPR / FPR for each
     causal predictor available at submit time (`prev_s2g_1`, `min/mean/median(last4_s2g)`,
     `short_count(last4 < 10 ms)`, `prev_game_present_gap_ms`, and alternation `-prev_s2g_1`).
  2. Counterfactual GPU-side late-latch own-frame catch rates at 0, 2, and 4 ms margins.
  3. Offline budget sweep simulation across wait caps (8, 12, 16, 28 ms) estimating
     net added picture delay vs own-frame catch rate.
"""
from __future__ import annotations

import argparse
import json
import math
from pathlib import Path
from typing import Any


def _roc_auc(scores: list[float], labels: list[int]) -> float | None:
    """Exact rank-based ROC AUC (handles ties via average rank). Higher score predicts label==1."""
    n = len(scores)
    n_pos = sum(labels)
    n_neg = n - n_pos
    if n < 4 or n_pos == 0 or n_neg == 0:
        return None
    order = sorted(range(n), key=lambda i: scores[i])
    ranks = [0.0] * n
    i = 0
    while i < n:
        j = i
        while j + 1 < n and scores[order[j + 1]] == scores[order[i]]:
            j += 1
        avg_rank = 0.5 * (i + j) + 1.0
        for k in range(i, j + 1):
            ranks[order[k]] = avg_rank
        i = j + 1
    sum_pos = sum(ranks[idx] for idx in range(n) if labels[idx] == 1)
    return (sum_pos - n_pos * (n_pos + 1) * 0.5) / (n_pos * n_neg)


def _best_youden_threshold(scores: list[float], labels: list[int], *, higher_predicts_pos: bool) -> dict[str, Any]:
    """Find threshold maximizing Youden's J = TPR - FPR (simple 1-feature decision stump)."""
    n = len(scores)
    n_pos = sum(labels)
    n_neg = n - n_pos
    if n < 4 or n_pos == 0 or n_neg == 0:
        return {"threshold": None, "tpr": None, "fpr": None, "accuracy": None, "youden_j": None}
    uniq = sorted(set(scores))
    best = None
    for thr in uniq:
        tp = fp = tn = fn = 0
        for s, y in zip(scores, labels):
            pred = (s >= thr) if higher_predicts_pos else (s <= thr)
            if pred and y == 1:
                tp += 1
            elif pred and y == 0:
                fp += 1
            elif not pred and y == 0:
                tn += 1
            else:
                fn += 1
        tpr = tp / n_pos
        fpr = fp / n_neg
        j = tpr - fpr
        acc = (tp + tn) / n
        if best is None or j > best["youden_j"]:
            best = {
                "threshold": round(thr, 3),
                "direction": ">=" if higher_predicts_pos else "<=",
                "tpr": round(tpr, 4),
                "fpr": round(fpr, 4),
                "accuracy": round(acc, 4),
                "youden_j": round(j, 4),
            }
    return best or {}


def analyze_shadow_rows(rows: list[list[Any]], *, short_threshold_ms: float = 10.0) -> dict[str, Any]:
    """Analyze `late_apex_shadow.per_frame_rows.rows`."""
    parsed: list[dict[str, Any]] = []
    for r in rows:
        if not isinstance(r, (list, tuple)) or len(r) < 11:
            continue
        c2s, s2g, g2e, own_rel, own_bgs, p1, p2, p3, p4, ggap, law = r[:11]
        if s2g is None or not math.isfinite(float(s2g)):
            continue
        parsed.append({
            "c2s": float(c2s or 0.0),
            "s2g": float(s2g),
            "g2e": float(g2e or 0.0),
            "own_rel": float(own_rel) if own_rel is not None else None,
            "own_bgs": float(own_bgs) if own_bgs is not None else None,
            "last4": [float(x) for x in (p1, p2, p3, p4) if x is not None and math.isfinite(float(x))],
            "prev_s2g_1": float(p1) if p1 is not None else None,
            "game_gap": float(ggap) if ggap is not None else None,
            "la_wait": float(law or 0.0),
            "is_short": 1 if float(s2g) < short_threshold_ms else 0,
        })

    n = len(parsed)
    if n == 0:
        return {"n": 0, "short_queue_pct": 0.0, "predictors": {}, "gpu_latch": {}, "budget_sweep": []}

    n_short = sum(x["is_short"] for x in parsed)

    # Candidate features predicting short queue (s2g < 10 ms)
    feature_defs = {
        "prev_s2g_1_low": (lambda x: -x["prev_s2g_1"] if x["prev_s2g_1"] is not None else None, False),
        "prev_s2g_1_high_alternation": (lambda x: x["prev_s2g_1"] if x["prev_s2g_1"] is not None else None, True),
        "last4_min_low": (lambda x: -min(x["last4"]) if len(x["last4"]) >= 2 else None, False),
        "last4_mean_low": (lambda x: -(sum(x["last4"]) / len(x["last4"])) if len(x["last4"]) >= 2 else None, False),
        "last4_short_count": (lambda x: float(sum(1 for v in x["last4"] if v < short_threshold_ms)) if len(x["last4"]) >= 2 else None, True),
        "prev_game_present_gap_high": (lambda x: x["game_gap"] if x["game_gap"] is not None else None, True),
        "prev_game_present_gap_low": (lambda x: -x["game_gap"] if x["game_gap"] is not None else None, False),
    }

    predictors: dict[str, Any] = {}
    for name, (fn, higher_pos) in feature_defs.items():
        raw_scores: list[float] = []
        auc_scores: list[float] = []
        labels: list[int] = []
        for x in parsed:
            val = fn(x)
            if val is None:
                continue
            auc_scores.append(val)
            raw_scores.append(val if higher_pos else -val)
            labels.append(x["is_short"])
        auc = _roc_auc(auc_scores, labels)
        stump = _best_youden_threshold(raw_scores, labels, higher_predicts_pos=higher_pos)
        predictors[name] = {
            "n": len(labels),
            "roc_auc": round(auc, 4) if auc is not None else None,
            **stump,
        }

    # Counterfactual GPU-side late-latch rates (0, 2, 4 ms margins before gpu_start)
    bgs_vals = [x["own_bgs"] for x in parsed if x["own_bgs"] is not None]
    gpu_latch = {
        "n_with_own_corr": len(bgs_vals),
        "pct_0ms": round(100.0 * sum(1 for v in bgs_vals if v >= 0.0) / max(1, n), 2),
        "pct_2ms": round(100.0 * sum(1 for v in bgs_vals if v >= 2.0) / max(1, n), 2),
        "pct_4ms": round(100.0 * sum(1 for v in bgs_vals if v >= 4.0) / max(1, n), 2),
    }

    # Offline budget sweep simulation (assuming linear absorption up to s2g, zero absorption past s2g):
    # If we wait W = min(budget, max(0, own_rel - c2s)), raw added delay on frame i is max(0, W - s2g).
    # (Lower bound on added delay; real GPU preemption/re-queueing adds on top — confirm live!)
    budget_sweep: list[dict[str, Any]] = []
    for cap in (8.0, 12.0, 16.0, 28.0):
        catches = 0
        added_delays: list[float] = []
        waits: list[float] = []
        for x in parsed:
            if x["own_rel"] is None:
                added_delays.append(0.0)
                waits.append(0.0)
                continue
            need = max(0.0, x["own_rel"] - x["c2s"])
            if need <= cap:
                w = need
                catches += 1
            else:
                w = 0.0  # policy ETA gate skips when unreachable (or caps at budget)
            waits.append(w)
            added_delays.append(max(0.0, w - x["s2g"]))
        budget_sweep.append({
            "budget_ms": cap,
            "own_catch_pct": round(100.0 * catches / max(1, n), 2),
            "mean_wait_ms": round(sum(waits) / max(1, n), 2),
            "lower_bound_added_delay_ms": round(sum(added_delays) / max(1, n), 2),
        })

    return {
        "n": n,
        "short_threshold_ms": short_threshold_ms,
        "short_queue_n": n_short,
        "short_queue_pct": round(100.0 * n_short / n, 2),
        "s2g_mean_ms": round(sum(x["s2g"] for x in parsed) / n, 2),
        "predictors": predictors,
        "gpu_latch": gpu_latch,
        "budget_sweep": budget_sweep,
    }


def load_rows_from_files(paths: list[Path]) -> list[list[Any]]:
    all_rows: list[list[Any]] = []
    for p in paths:
        data = json.loads(p.read_text(encoding="utf-8"))
        la = data.get("late_apex_shadow") or {}
        pf = la.get("per_frame_rows") or {}
        rows = pf.get("rows") or []
        all_rows.extend(rows)
    return all_rows


def main() -> int:
    ap = argparse.ArgumentParser(description="Analyze r43 Step 2a Late Apex shadow JSONs.")
    ap.add_argument("files", nargs="+", type=Path, help="Session JSON files from --vk-late-apex shadow")
    ap.add_argument("--short-ms", type=float, default=10.0)
    ap.add_argument("--json", type=Path, default=None)
    args = ap.parse_args()
    rows = load_rows_from_files(args.files)
    res = analyze_shadow_rows(rows, short_threshold_ms=args.short_ms)
    if args.json:
        args.json.write_text(json.dumps(res, indent=2), encoding="utf-8")
    print(f"Analyzed {res['n']} draws | short(<{args.short_ms:.0f} ms)={res['short_queue_pct']:.1f}% | s2g_mean={res['s2g_mean_ms']:.2f} ms")
    print(f"GPU-side latch own-frame shares: >=0ms {res['gpu_latch'].get('pct_0ms')}% | >=2ms {res['gpu_latch'].get('pct_2ms')}% | >=4ms {res['gpu_latch'].get('pct_4ms')}%")
    print("Predictors for short queue (sorted by ROC AUC):")
    for k, v in sorted(res["predictors"].items(), key=lambda kv: -(kv[1].get("roc_auc") or 0.0)):
        print(f"  {k:<30s}: AUC={v.get('roc_auc')}  thr={v.get('direction')}{v.get('threshold')}  TPR={v.get('tpr')}  FPR={v.get('fpr')}  acc={v.get('accuracy')}")
    print("Budget sweep lower-bound simulation:")
    for b in res["budget_sweep"]:
        print(f"  budget={b['budget_ms']:4.0f} ms -> own_catch={b['own_catch_pct']:5.1f}%  mean_wait={b['mean_wait_ms']:5.2f} ms  lb_added_delay={b['lower_bound_added_delay_ms']:5.2f} ms")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
