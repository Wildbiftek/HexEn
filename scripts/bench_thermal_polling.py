"""Step 4b: Measure QNN execution latency across RPC polling settings (default, 250 us, 0 us) [locked]
and simulate whether Warm (250 us) / Hot (0 us) polling reductions feed back into ThermalPacingGovernor.
"""
from __future__ import annotations

import argparse
import json
from pathlib import Path
import statistics
import subprocess
import sys
import time
from typing import Any

ROOT = Path(__file__).resolve().parent.parent
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from nrprobe.dependency_check import resolve_runtime_sdk, sdk_htp_environment
from scripts.locked_lab_helpers import disable_power_throttling, keep_awake


def simulate_governor_feedback(
    qnn_by_poll_samples: dict[str, list[float]],
    watts: float,
    ac_status: int = 1,
    total_s: float = 60.0,
    rate_hz: float = 24.0,
    require_watts_for_hot: bool = False,
) -> dict[str, Any]:
    """Exact port of ThermalPacingGovernor::observe_qnn + evaluate across dynamic poll transitions."""
    state = 0  # 0=Cool, 1=Warm, 2=Hot
    last_transition_ms = -1e9
    baseline_samples = 0
    cold_qnn_ms = 0.0
    ema_qnn_ms = 0.0
    hot_streak = 0
    cool_streak = 0

    poll_map = {0: "default", 1: "250us", 2: "0us"}
    sample_idx = {k: 0 for k in qnn_by_poll_samples}
    state_samples = {0: 0, 1: 0, 2: 0}
    transitions: list[dict[str, Any]] = []

    dt_ms = 1000.0 / max(1.0, rate_hz)
    steps = int(total_s * rate_hz)
    next_eval_ms = 2000.0
    max_creep = 1.0

    for step in range(steps):
        t_ms = (step + 1) * dt_ms
        regime = poll_map[state]
        arr = qnn_by_poll_samples[regime]
        qnn_ms = float(arr[sample_idx[regime] % len(arr)])
        sample_idx[regime] += 1

        if baseline_samples < 12:
            baseline_samples += 1
            if cold_qnn_ms <= 0.0 or qnn_ms < cold_qnn_ms:
                cold_qnn_ms = qnn_ms
            ema_qnn_ms = qnn_ms if ema_qnn_ms <= 0.0 else (0.75 * ema_qnn_ms + 0.25 * qnn_ms)
        else:
            ema_qnn_ms = 0.85 * ema_qnn_ms + 0.15 * qnn_ms

        state_samples[state] += 1

        if t_ms >= next_eval_ms:
            next_eval_ms += 2000.0
            on_battery = (ac_status == 0)
            has_watts = (watts > 0.5)
            creep = (ema_qnn_ms / cold_qnn_ms) if (cold_qnn_ms > 1.0 and baseline_samples >= 12) else 1.0
            max_creep = max(max_creep, creep)

            w_hot = has_watts and (watts >= (28.0 if on_battery else 48.0))
            if require_watts_for_hot:
                # Proposed fix: never enter Hot on creep alone unless watts are elevated (>= Warm threshold)
                w_elev = has_watts and (watts >= (20.0 if on_battery else 37.0))
                want_hot = w_hot or (w_elev and creep >= 1.18)
            else:
                want_hot = w_hot or (creep >= 1.18)
            want_warm = want_hot or on_battery or (has_watts and watts >= 37.0) or (creep >= 1.10)
            can_leave_hot = ((not has_watts) or watts < (24.0 if on_battery else 43.0)) and (creep < 1.10)
            can_leave_warm = (not on_battery) and ((not has_watts) or watts < 33.0) and (creep < 1.06)

            if want_hot:
                hot_streak += 1
                cool_streak = 0
            else:
                hot_streak = 0
                if (state == 2 and can_leave_hot) or (state == 1 and can_leave_warm):
                    cool_streak += 1
                else:
                    cool_streak = 0

            prev_state = state
            if (t_ms - last_transition_ms) >= 3000.0:
                if state != 2 and hot_streak >= 2:
                    state = 2
                    last_transition_ms = t_ms
                    cool_streak = 0
                elif state == 0 and want_warm:
                    state = 1
                    last_transition_ms = t_ms
                    cool_streak = 0
                elif state == 2 and cool_streak >= 2:
                    state = 1
                    last_transition_ms = t_ms
                    cool_streak = 0
                elif state == 1 and cool_streak >= 2:
                    state = 0
                    last_transition_ms = t_ms
                    cool_streak = 0
            if state != prev_state:
                transitions.append({
                    "t_s": round(t_ms * 0.001, 2),
                    "from": prev_state,
                    "to": state,
                    "cold_qnn_ms": round(cold_qnn_ms, 3),
                    "ema_qnn_ms": round(ema_qnn_ms, 3),
                    "creep": round(creep, 4),
                    "watts": watts,
                })

    return {
        "watts": watts,
        "require_watts_for_hot": require_watts_for_hot,
        "cold_qnn_ms": round(cold_qnn_ms, 3),
        "final_ema_qnn_ms": round(ema_qnn_ms, 3),
        "max_creep": round(max_creep, 4),
        "final_state": state,
        "transitions": transitions,
        "pct_cool": round(100.0 * state_samples[0] / max(1, steps), 1),
        "pct_warm": round(100.0 * state_samples[1] / max(1, steps), 1),
        "pct_hot": round(100.0 * state_samples[2] / max(1, steps), 1),
    }


def _run_arm(
    exe: Path,
    bundle: Path,
    frames_list: Path,
    preset: str,
    hz: int,
    poll_label: str,
    poll_us: int | None,
    out_json: Path,
    seconds: int,
    env: dict[str, str],
) -> dict[str, Any]:
    cmd = [
        str(exe),
        "--config", str(bundle),
        "--threads", "8",
        "--preset", preset,
        "--async",
        "--native",
        "--local-motion",
        "--no-synth-pan",
        "--no-thermal-guard",
        "--warmup-seconds", "2",
        "--session-seconds", str(seconds),
        "--replay-hz", str(hz),
        "--bench-sustained-replay", str(frames_list),
        "--session-log", str(out_json),
    ]
    if poll_us is not None:
        cmd.extend(["--rpc-polling-us", str(poll_us)])

    proc = subprocess.Popen(cmd, cwd=str(ROOT), env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    disable_power_throttling(proc.pid)
    stdout, _ = proc.communicate(timeout=seconds + 90)
    if proc.returncode != 0 or not out_json.is_file():
        raise RuntimeError(f"Replay arm failed ({preset} {hz}Hz {poll_label}): rc={proc.returncode}\n{stdout[-800:]}")
    data = json.loads(out_json.read_text(encoding="utf-8"))
    ov = data.get("overall") or {}
    ah = data.get("async_handoff") or {}
    pa = data.get("power_audit") or {}
    cnt = data.get("counters") or {}
    return {
        "preset": preset,
        "hz": hz,
        "poll_label": poll_label,
        "requested_poll_us": poll_us,
        "actual_poll_us": pa.get("current_rpc_polling_us"),
        "npu_calls": cnt.get("npu_calls"),
        "fresh_corrections_per_s": ov.get("fresh_corrections_per_s"),
        "qnn_ms_med": ov.get("qnn_ms_med"),
        "qnn_ms_p95": ov.get("qnn_ms_p95"),
        "executed_qnn_samples": ah.get("executed_qnn_samples"),
    }


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--out-dir", type=Path, required=True)
    ap.add_argument("--rounds", type=int, default=3)
    ap.add_argument("--seconds", type=int, default=6)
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

    polls: list[tuple[str, int | None]] = [("default", None), ("250us", 250), ("0us", 0)]
    combos: list[tuple[str, int]] = [
        ("2x_320_384", 24),
        ("2x_320_384", 60),
        ("1x_384", 24),
        ("1x_384", 60),
    ]

    all_runs: list[dict[str, Any]] = []
    t0 = time.monotonic()
    with keep_awake():
        for preset, hz in combos:
            for rnd in range(args.rounds):
                order = polls if (rnd % 2 == 0) else list(reversed(polls))
                for poll_label, poll_us in order:
                    out_json = out_dir / "runs" / f"{preset}_{hz}hz_{poll_label}_r{rnd}.json"
                    rec = _run_arm(
                        args.exe.resolve(), args.bundle.resolve(), args.frames.resolve(),
                        preset, hz, poll_label, poll_us, out_json, args.seconds, env,
                    )
                    rec["round"] = rnd
                    rec["locked"] = True
                    all_runs.append(rec)
                    print(f"[4b locked] {preset} {hz}Hz {poll_label:>7s} r{rnd}: poll={rec['actual_poll_us']}us qnn_med={rec['qnn_ms_med']:.3f} p95={rec['qnn_ms_p95']:.3f}", flush=True)

    summary: dict[str, Any] = {
        "locked": True,
        "rounds": args.rounds,
        "seconds_per_arm": args.seconds,
        "elapsed_s": round(time.monotonic() - t0, 2),
        "conditions": {},
        "governor_feedback_replay": {},
        "runs": all_runs,
    }

    for preset, hz in combos:
        ckey = f"{preset}_{hz}hz"
        summary["conditions"][ckey] = {}
        poll_meds: dict[str, float] = {}
        for poll_label, _ in polls:
            grp = [r for r in all_runs if r["preset"] == preset and r["hz"] == hz and r["poll_label"] == poll_label]
            meds = [float(r["qnn_ms_med"]) for r in grp]
            p95s = [float(r["qnn_ms_p95"]) for r in grp]
            m_med = statistics.median(meds)
            poll_meds[poll_label] = m_med
            summary["conditions"][ckey][poll_label] = {
                "actual_poll_us": grp[0]["actual_poll_us"],
                "qnn_ms_med": round(m_med, 4),
                "qnn_ms_med_spread": round(max(meds) - min(meds), 4),
                "qnn_ms_p95": round(statistics.median(p95s), 4),
                "qnn_ms_p95_spread": round(max(p95s) - min(p95s), 4),
                "meds_per_round": [round(x, 4) for x in meds],
            }
        base_m = poll_meds["default"]
        summary["conditions"][ckey]["deltas_vs_default_ms"] = {
            "250us": round(poll_meds["250us"] - base_m, 4),
            "0us": round(poll_meds["0us"] - base_m, 4),
        }

        # Replay measured median/spread as representative samples at 25 W (below 37/48 W thresholds) & 45 W (in Warm band)
        qnn_samples = {
            pl: [float(r["qnn_ms_med"]) for r in all_runs if r["preset"] == preset and r["hz"] == hz and r["poll_label"] == pl]
            for pl, _ in polls
        }
        summary["governor_feedback_replay"][ckey] = {
            "ac_25w_current": simulate_governor_feedback(qnn_samples, watts=25.0, rate_hz=float(hz), require_watts_for_hot=False),
            "ac_45w_current": simulate_governor_feedback(qnn_samples, watts=45.0, rate_hz=float(hz), require_watts_for_hot=False),
            "ac_25w_fixed": simulate_governor_feedback(qnn_samples, watts=25.0, rate_hz=float(hz), require_watts_for_hot=True),
            "ac_45w_fixed": simulate_governor_feedback(qnn_samples, watts=45.0, rate_hz=float(hz), require_watts_for_hot=True),
        }

    out_summary = out_dir / "step4b_polling_feedback.json"
    out_summary.write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")
    print(json.dumps({"conditions": summary["conditions"], "governor_feedback_replay": summary["governor_feedback_replay"]}, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
