"""A3: Replay saved power & governor logs through ThermalPacingGovernor."""
from __future__ import annotations

import argparse
import json
from pathlib import Path
from typing import Any


class PyThermalGovernor:
    """Exact mirror of native/thermal_pacing.hpp::ThermalPacingGovernor."""

    def __init__(
        self,
        warm_on: float = 37.0,
        warm_off: float = 33.0,
        hot_on: float = 48.0,
        hot_off: float = 43.0,
        dwell_ms: float = 3000.0,
        streak_n: int = 2,
    ) -> None:
        self.warm_on = warm_on
        self.warm_off = warm_off
        self.hot_on = hot_on
        self.hot_off = hot_off
        self.dwell_ms = dwell_ms
        self.streak_n = streak_n
        self.state = 0  # 0=Cool, 1=Warm, 2=Hot
        self.last_transition_ms = -1e9
        self.hot_streak = 0
        self.cool_streak = 0

    def step(self, now_ms: float, soc_watts: float, ac_status: int, creep: float = 1.0) -> int:
        on_battery = (ac_status == 0)
        has_watts = (soc_watts > 0.5)
        want_hot = (has_watts and (soc_watts >= (28.0 if on_battery else self.hot_on))) or (creep >= 1.18)
        want_warm = want_hot or on_battery or (has_watts and soc_watts >= self.warm_on) or (creep >= 1.10)
        can_leave_hot = ((not has_watts) or soc_watts < (24.0 if on_battery else self.hot_off)) and (creep < 1.10)
        can_leave_warm = (not on_battery) and ((not has_watts) or soc_watts < self.warm_off) and (creep < 1.06)

        if want_hot:
            self.hot_streak += 1
            self.cool_streak = 0
        else:
            self.hot_streak = 0
            if (self.state == 2 and can_leave_hot) or (self.state == 1 and can_leave_warm):
                self.cool_streak += 1
            else:
                self.cool_streak = 0

        if (now_ms - self.last_transition_ms) >= self.dwell_ms:
            if self.state != 2 and self.hot_streak >= self.streak_n:
                self.state = 2
                self.last_transition_ms = now_ms
                self.cool_streak = 0
            elif self.state == 0 and want_warm:
                self.state = 1
                self.last_transition_ms = now_ms
                self.cool_streak = 0
            elif self.state == 2 and self.cool_streak >= self.streak_n:
                self.state = 1
                self.last_transition_ms = now_ms
                self.cool_streak = 0
            elif self.state == 1 and self.cool_streak >= self.streak_n:
                self.state = 0
                self.last_transition_ms = now_ms
                self.cool_streak = 0
        return self.state


def replay_series(samples: list[tuple[float, float, int, float]], **gov_kw: Any) -> dict[str, Any]:
    gov = PyThermalGovernor(**gov_kw)
    states: list[int] = []
    transitions = 0
    prev = gov.state
    next_eval = -1e9
    evals = 0
    for ts_ms, watts, ac, creep in samples:
        if next_eval < 0 or (ts_ms - next_eval) >= 2000.0:
            next_eval = ts_ms
            s = gov.step(ts_ms, watts, ac, creep)
            evals += 1
            if s != prev:
                transitions += 1
                prev = s
        states.append(gov.state)
    dur_min = (samples[-1][0] - samples[0][0]) / 60000.0 if len(samples) >= 2 else 0.0
    n = max(1, len(states))
    return {
        "evals": evals,
        "duration_s": round(dur_min * 60.0, 2),
        "transitions": transitions,
        "transitions_per_min": round(transitions / dur_min, 3) if dur_min > 0 else 0.0,
        "pct_cool": round(100.0 * sum(s == 0 for s in states) / n, 2),
        "pct_warm": round(100.0 * sum(s == 1 for s in states) / n, 2),
        "pct_hot": round(100.0 * sum(s == 2 for s in states) / n, 2),
    }


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--out", type=Path, required=True)
    args = ap.parse_args()

    power_dirs = sorted(Path("results/pace-game").glob("*/power.json"))
    presets = {
        "current (37/33, 48/43)": dict(warm_on=37.0, warm_off=33.0, hot_on=48.0, hot_off=43.0),
        "candidate_soC45_52 (45/42, 52/48)": dict(warm_on=45.0, warm_off=42.0, hot_on=52.0, hot_off=48.0),
        "candidate_soC48_54 (48/44, 54/50)": dict(warm_on=48.0, warm_off=44.0, hot_on=54.0, hot_off=50.0),
    }

    agg: dict[str, dict[str, Any]] = {k: {"runs": 0, "total_transitions": 0, "total_min": 0.0, "warm_runs": 0, "hot_runs": 0, "max_trans_per_min": 0.0} for k in presets}
    per_run: list[dict[str, Any]] = []

    for pz in power_dirs:
        rows = json.loads(pz.read_text(encoding="utf-8"))
        samples = []
        for r in rows:
            pm = r.get("power_mw") or {}
            if "SOC" not in pm:
                continue
            ac = 1 if r.get("ac", True) else 0
            samples.append((float(r["ts"]), float(pm["SOC"]) / 1000.0, ac, 1.0))
        if len(samples) < 5:
            continue
        watts_list = [s[1] for s in samples]
        rec: dict[str, Any] = {
            "run_id": pz.parent.name,
            "samples": len(samples),
            "soc_w_min": round(min(watts_list), 2),
            "soc_w_med": round(sorted(watts_list)[len(watts_list) // 2], 2),
            "soc_w_max": round(max(watts_list), 2),
            "policies": {},
        }
        for pname, kw in presets.items():
            res = replay_series(samples, **kw)
            rec["policies"][pname] = res
            a = agg[pname]
            a["runs"] += 1
            a["total_transitions"] += res["transitions"]
            a["total_min"] += res["duration_s"] / 60.0
            a["warm_runs"] += 1 if res["pct_warm"] > 0 else 0
            a["hot_runs"] += 1 if res["pct_hot"] > 0 else 0
            a["max_trans_per_min"] = max(a["max_trans_per_min"], res["transitions_per_min"])
        per_run.append(rec)

    # Also inspect exact recorded hybrid.governor_clock from the recent runs
    gov_clock_records = []
    for js in sorted(Path("results/pace-game").glob("*/*.json")):
        if js.name.endswith((".energy.json", ".display.json")) or js.name in ("power.json", "rejected.json", "renderer_run.json", "summary.json"):
            continue
        d = json.loads(js.read_text(encoding="utf-8"))
        gc = (d.get("hybrid") or {}).get("governor_clock") or []
        if not gc:
            continue
        valid_gc = [row for row in gc if row[5] > 0]
        if not valid_gc:
            continue
        # Replay with recorded QNN creep + recorded watts
        samples_gc = []
        for row in valid_gc:
            tp_ms, _, _, cold_qnn, ema_qnn, watts, ac, _, _, _, b_samples = row[:11]
            creep = (ema_qnn / cold_qnn) if (cold_qnn > 1.0 and b_samples >= 12) else 1.0
            samples_gc.append((float(tp_ms), float(watts), int(ac), float(creep)))
        gov_clock_records.append({
            "run_arm": f"{js.parent.name}/{js.stem}",
            "rows": len(gc),
            "recorded_caps_hz": sorted({float(r[8]) for r in valid_gc}),
            "soc_w_range": [round(min(r[5] for r in valid_gc), 2), round(max(r[5] for r in valid_gc), 2)],
            "replay": {k: replay_series(samples_gc, **kw) for k, kw in presets.items()},
        })

    summary = {}
    for pname, a in agg.items():
        summary[pname] = {
            "runs": a["runs"],
            "overall_transitions_per_min": round(a["total_transitions"] / max(1e-6, a["total_min"]), 3),
            "max_run_transitions_per_min": round(a["max_trans_per_min"], 3),
            "runs_entering_warm": a["warm_runs"],
            "runs_entering_hot": a["hot_runs"],
            "warm_run_pct": round(100.0 * a["warm_runs"] / max(1, a["runs"]), 1),
            "hot_run_pct": round(100.0 * a["hot_runs"] / max(1, a["runs"]), 1),
        }

    out = {"summary": summary, "power_json_runs": per_run, "governor_clock_arms": gov_clock_records}
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text(json.dumps(out, indent=2), encoding="utf-8")
    print(json.dumps({"summary": summary, "gov_arms": len(gov_clock_records)}, indent=2))


if __name__ == "__main__":
    main()
