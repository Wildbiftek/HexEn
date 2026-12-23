"""Item 3a: Build and run the standalone x64 D3D12 in-frame reconstruction fixture."""
from __future__ import annotations

import argparse
import json
from pathlib import Path
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parent.parent
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from scripts.benchmark_sustained_session import TelemetrySampler, window_power
from scripts.run_universal_overlay import COMPILER, EXE_PATH
from scripts.soc_scope import cache as cache_soc, platform_key


def evaluate_item3a_gate(
    baseline: dict,
    inline: dict,
    *,
    max_added_p95_ms: float = 3.0,
) -> dict[str, object]:
    """Evaluate mirrored Item 3a in-frame overhead against the 3.0 ms p95 Go gate."""
    b_p95 = float(baseline["frame_interval_ms"]["p95"])
    i_p95 = float(inline["frame_interval_ms"]["p95"])
    added_frame_p95 = i_p95 - b_p95
    b_gpu_p95 = float(baseline["total_gpu_ms"]["p95"])
    i_gpu_p95 = float(inline["total_gpu_ms"]["p95"])
    added_gpu_p95 = i_gpu_p95 - b_gpu_p95
    rec_gpu_p95 = float(inline["reconstruct_gpu_ms"]["p95"])
    gap_rec_p95 = float(inline["inline_gap_plus_rec_ms"]["p95"])
    timeouts = int(baseline.get("timeouts", 0)) + int(inline.get("timeouts", 0))
    go = (
        timeouts == 0
        and added_frame_p95 <= max_added_p95_ms
        and gap_rec_p95 <= max_added_p95_ms
        and added_gpu_p95 <= max_added_p95_ms
    )
    return {
        "go": go,
        "added_frame_p95_ms": round(added_frame_p95, 4),
        "added_total_gpu_p95_ms": round(added_gpu_p95, 4),
        "reconstruct_gpu_p95_ms": round(rec_gpu_p95, 4),
        "inline_gap_plus_rec_p95_ms": round(gap_rec_p95, 4),
        "timeouts": timeouts,
        "gate_max_added_p95_ms": max_added_p95_ms,
        "installable": False,
    }


def build_fixture(out_dir: Path) -> Path:
    cxx = COMPILER.with_name("x86_64-w64-mingw32-clang++.exe")
    if not cxx.is_file():
        raise FileNotFoundError(f"x64 cross-compiler not found: {cxx}")
    out_dir.mkdir(parents=True, exist_ok=True)
    exe = out_dir / "inframe_dx12_fixture.exe"
    subprocess.run(
        [
            str(cxx),
            "-std=c++17",
            "-O3",
            "-ffp-contract=off",
            "-static",
            "-D_WIN32_WINNT=0x0A00",
            "-Inative",
            "-Inative/third_party",
            "tests/inframe_dx12_fixture.cpp",
            "-o",
            str(exe),
            "-ld3d12",
            "-ldxgi",
            "-ld3dcompiler",
        ],
        cwd=ROOT,
        check=True,
        timeout=180,
    )
    return exe


def _run_arm(exe: Path, mode: str, groups: int, loops: int, seconds: int, offscreen: bool, sampler) -> dict:
    cmd = [
        str(exe),
        "--mode",
        mode,
        "--groups",
        str(groups),
        "--loops",
        str(loops),
        "--seconds",
        str(seconds),
    ]
    if offscreen:
        cmd.append("--offscreen")
    t0_ms = time.time() * 1000.0
    raw = subprocess.check_output(cmd, cwd=exe.parent, timeout=seconds + 30)
    t1_ms = time.time() * 1000.0
    res = json.loads(raw)
    if sampler is not None:
        wp = window_power(sampler.snapshot_samples(), (t0_ms, t1_ms))
        res["power_rails"] = {
            k: {"mean_w": v.get("mean_w"), "energy_j": v.get("energy_j")}
            for k, v in wp.items()
        }
    return res


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--groups", type=int, default=8)
    ap.add_argument("--loops", type=int, default=320)
    ap.add_argument("--seconds", type=int, default=12)
    ap.add_argument("--rounds", type=int, default=2)
    ap.add_argument("--windowed", action="store_true", help="Also run mirrored windowed Present(0,0) rounds")
    ap.add_argument("--cache", action="store_true", help="Cache non-installable Item 3a report into results/soc/")
    args = ap.parse_args(argv)
    if args.rounds < 2 or args.rounds % 2:
        ap.error("--rounds must be an even integer >= 2")

    out = ROOT / "results" / "inframe" / str(time.time_ns())
    exe = build_fixture(out)
    verify = json.loads(
        subprocess.check_output([str(exe), "--verify", "--groups", str(args.groups), "--loops", "32"], cwd=out, timeout=45)
    )
    if not verify.get("verify_ok"):
        raise RuntimeError(f"Item 3a verify failed: {verify}")

    def run_series(offscreen: bool) -> dict:
        runs = []
        sampler = TelemetrySampler(native_exe=EXE_PATH)
        sampler.start()
        try:
            for r in range(args.rounds):
                order = ("inline", "baseline") if (r % 2) else ("baseline", "inline")
                for mode in order:
                    row = _run_arm(exe, mode, args.groups, args.loops, args.seconds, offscreen, sampler)
                    row["round"] = r
                    row["order"] = "reverse" if (r % 2) else "forward"
                    runs.append(row)
                    print(
                        f"[{'offscreen' if offscreen else 'windowed'} r{r} {mode}] "
                        f"fps={row['fps']:.2f} "
                        f"frame_p50/p95/p99={row['frame_interval_ms']['p50']:.2f}/"
                        f"{row['frame_interval_ms']['p95']:.2f}/{row['frame_interval_ms']['p99']:.2f} "
                        f"gpu_p95={row['total_gpu_ms']['p95']:.3f} "
                        f"soc_w={row.get('power_rails', {}).get('SOC', {}).get('mean_w')}",
                        flush=True,
                    )
        finally:
            sampler.stop()

        by_round = {}
        for row in runs:
            by_round.setdefault(row["round"], {})[row["mode"]] = row
        gates = {
            f"round_{r}": evaluate_item3a_gate(by_round[r]["baseline"], by_round[r]["inline"])
            for r in sorted(by_round)
        }
        return {
            "offscreen": offscreen,
            "runs": runs,
            "round_gates": gates,
            "all_rounds_go": all(g["go"] for g in gates.values()),
        }

    report = {
        "schema": 1,
        "item": "3a_inframe_dx12_fixture",
        "installable": False,
        "platform": platform_key(),
        "groups": args.groups,
        "loops": args.loops,
        "seconds": args.seconds,
        "verify": verify,
        "offscreen_series": run_series(True),
        "windowed_series": run_series(False) if args.windowed else None,
    }
    out_file = out / "summary.json"
    out_file.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(f"REPORT={out_file.relative_to(ROOT)}", flush=True)
    if args.cache:
        cached = cache_soc(out)
        print(f"SOC_KEY={cached['key']}", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
