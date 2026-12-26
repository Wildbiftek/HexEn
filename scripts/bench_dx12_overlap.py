"""Mirrored-ABBA Offscreen Contention Benchmark for DX12 Overlap (2880x1800 HDR 1x_640).

Compares DX12 Overlap best-practice configurations (BeginRenderPass DISCARD, host_grid L0,
defer_join, high_proxy, and flow cost) standalone and alongside 100% rival dx12-gfx load
(preempt_producer --mode dx12-gfx --chunks 4 --depth 2 --duty 100).
"""
from __future__ import annotations

import argparse
import json
from pathlib import Path
import statistics
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parent.parent
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from scripts.run_universal_overlay import COMPILER, QNN_INCLUDE


def _desktop_lock_label() -> str:
    try:
        import ctypes
        u = ctypes.windll.user32
        hw = u.GetForegroundWindow()
        buf = ctypes.create_unicode_buffer(256)
        u.GetWindowTextW(hw, buf, 256)
        return "locked" if ("Lock Screen" in buf.value or hw == 0) else "unlocked"
    except Exception:
        return "unknown"


def compile_harnesses(build_dir: Path) -> tuple[Path, Path]:
    cc = str(COMPILER)
    bench = build_dir / "dx12_overlap_bench.exe"
    subprocess.run([
        cc, "-std=c++17", "-O2", "-ffp-contract=off", "-static", "-D_WIN32_WINNT=0x0A00",
        "-march=armv8.6-a+fp16+dotprod+i8mm", "-Inative", "-Inative/third_party", f"-I{QNN_INCLUDE}",
        "tests/dx12_overlap_bench.cpp", "-o", str(bench),
        "-ldxgi", "-ld3d11", "-ld3d12", "-ld3dcompiler", "-luser32",
    ], cwd=ROOT, check=True)
    prod = build_dir / "preempt_producer.exe"
    subprocess.run([
        cc, "-std=c++17", "-O2", "-ffp-contract=off", "-static", "-D_WIN32_WINNT=0x0A00",
        "-Inative", "-Inative/third_party", "tests/preempt_producer.cpp", "-o", str(prod),
        "-ld3d12", "-ldxgi", "-ld3dcompiler",
    ], cwd=ROOT, check=True)
    return bench, prod


def run_solo_producer(prod_exe: Path, seconds: float, work_dir: Path) -> dict:
    out_json = work_dir / f"solo_prod_{time.time_ns()}.json"
    subprocess.run(
        [str(prod_exe), "--mode", "dx12-gfx", "--chunks", "4", "--depth", "2",
         "--duty", "100", "--seconds", f"{seconds:.1f}", "--out", str(out_json)],
        cwd=ROOT, check=True, capture_output=True, text=True,
    )
    return json.loads(out_json.read_text(encoding="utf-8"))


def run_arm(bench_exe: Path, prod_exe: Path | None, name: str, args: list[str],
            contended: bool, prod_seconds: float, work_dir: Path) -> dict:
    prod_proc = None
    prod_out = work_dir / f"prod_{name}_{time.time_ns()}.json"
    ready_file = work_dir / f"ready_{name}_{time.time_ns()}.txt"
    try:
        if contended and prod_exe is not None:
            prod_proc = subprocess.Popen(
                [str(prod_exe), "--mode", "dx12-gfx", "--chunks", "4", "--depth", "2",
                 "--duty", "100", "--seconds", f"{prod_seconds:.1f}",
                 "--ready-file", str(ready_file), "--out", str(prod_out)],
                cwd=ROOT, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True,
            )
            t_wait = time.monotonic() + 10.0
            while not ready_file.is_file() and time.monotonic() < t_wait:
                if prod_proc.poll() is not None:
                    raise RuntimeError(f"preempt_producer exited early: {prod_proc.stderr.read()}")
                time.sleep(0.02)
            time.sleep(0.20)
        p = subprocess.run([str(bench_exe), "--name", name, *args],
                           cwd=ROOT, check=True, capture_output=True, text=True, timeout=60)
        lines = [ln.strip() for ln in p.stdout.splitlines() if ln.strip().startswith("{")]
        if not lines:
            raise RuntimeError(f"No JSON output from dx12_overlap_bench ({name}):\n{p.stdout}\n{p.stderr}")
        row = json.loads(lines[-1])
    finally:
        if prod_proc is not None:
            try:
                prod_proc.wait(timeout=max(5.0, prod_seconds + 4.0))
            except subprocess.TimeoutExpired:
                prod_proc.kill()
                prod_proc.wait()
    if contended and prod_out.is_file():
        pj = json.loads(prod_out.read_text(encoding="utf-8"))
        row["rival_batches_per_s"] = pj.get("batches_per_s", 0.0)
    return row


def main() -> int:
    ap = argparse.ArgumentParser(description="Mirrored-ABBA Offscreen DX12 Overlap Bench (2880x1800 HDR 1x_640)")
    ap.add_argument("--iters", type=int, default=80)
    ap.add_argument("--rounds", type=int, default=2)
    ap.add_argument("--mode", choices=["depth1", "uncapped", "paced60"], default="depth1")
    ap.add_argument("--out", type=Path, default=ROOT / "results" / "probes" / "dx12_opt" / "dx12_abba.json")
    args = ap.parse_args()

    lock_state = _desktop_lock_label()
    print(f"[bench_dx12_overlap] Desktop state: {lock_state}")

    with tempfile.TemporaryDirectory() as td:
        tdp = Path(td)
        bench, prod = compile_harnesses(tdp)

        solo0 = run_solo_producer(prod, 3.0, tdp)
        solo_bps0 = float(solo0["batches_per_s"])
        print(f"[solo dx12-gfx pre]  batches/s={solo_bps0:.2f}")

        if args.mode == "depth1":
            margs = ["--depth", "1", "--iters", str(args.iters)]
            prod_s = 5.5
        elif args.mode == "paced60":
            margs = ["--depth", "2", "--pace-ms", "16.667", "--iters", str(args.iters)]
            prod_s = max(4.5, (args.iters + 20) * 0.018 + 2.0)
        else:
            margs = ["--depth", "2", "--iters", str(args.iters)]
            prod_s = 4.5

        arms = [
            ("dx12_legacy_om",      ["--render-pass", "0", "--host-grid", "0", "--defer-join", "0", "--compute-flow", "0", *margs]),
            ("dx12_renderpass",     ["--render-pass", "1", "--host-grid", "0", "--defer-join", "0", "--compute-flow", "0", *margs]),
            ("dx12_rp_csflow",      ["--render-pass", "1", "--host-grid", "0", "--defer-join", "0", "--compute-flow", "1", *margs]),
            ("dx12_rp_hostgrid",    ["--render-pass", "1", "--host-grid", "1", "--defer-join", "0", "--compute-flow", "0", *margs]),
            ("dx12_rp_deferjoin",   ["--render-pass", "1", "--host-grid", "0", "--defer-join", "1", "--compute-flow", "0", *margs]),
            ("dx12_rp_csflw_defer", ["--render-pass", "1", "--host-grid", "0", "--defer-join", "1", "--compute-flow", "1", *margs]),
            ("dx12_all_opt",        ["--render-pass", "1", "--host-grid", "1", "--defer-join", "1", "--compute-flow", "1", *margs]),
            ("dx12_all_opt_hiprx",  ["--render-pass", "1", "--host-grid", "1", "--defer-join", "1", "--compute-flow", "1", "--high-proxy", "1", *margs]),
            ("dx12_noflow_diag",    ["--render-pass", "1", "--host-grid", "1", "--defer-join", "1", "--run-flow", "0", *margs]),
        ]

        print(f"\n=== UNLOADED REFERENCE (2880x1800 HDR 1x_640, {args.mode}, {lock_state}) ===")
        unloaded = {}
        for name, extra in arms:
            r = run_arm(bench, None, name, extra, False, 0.0, tdp)
            unloaded[name] = r
            print(f"  {name:20s} | tier={r['render_passes_tier']} | FPS={r['fps']:6.1f} | "
                  f"Prx={r['proxy_gpu_p50_ms']:.3f} Drw={r['draw_gpu_p50_ms']:.3f} Tot={r['total_gpu_p50_ms']:.3f} | "
                  f"sub_us={r['cpu_submit_p50_us']:5.1f} | defW={r['deferred_waits']}/{r['deferred_draws']}")

        all_c = []
        print(f"\n=== 100% RIVAL DX12-GFX CONTENTION ({args.mode}, {args.rounds} MIRRORED ROUNDS, {lock_state}) ===")
        for rnd in range(1, args.rounds + 1):
            order = arms if (rnd % 2 == 1) else list(reversed(arms))
            print(f"--- Round {rnd} ({'forward' if rnd % 2 == 1 else 'reverse'}) ---")
            for name, extra in order:
                r = run_arm(bench, prod, name, extra, True, prod_s, tdp)
                r["round"] = rnd
                all_c.append(r)
                print(f"  {name:20s} | FPS={r['fps']:6.1f} | Wall50={r['wall_p50_ms']:5.2f} p95={r['wall_p95_ms']:5.2f} | "
                      f"Prx={r['proxy_gpu_p50_ms']:.3f} Drw={r['draw_gpu_p50_ms']:.3f} | sub_us={r['cpu_submit_p50_us']:5.1f} | "
                      f"rival={r.get('rival_batches_per_s', 0):.1f}/s | defW={r['deferred_waits']}/{r['deferred_draws']}")

        solo1 = run_solo_producer(prod, 3.0, tdp)
        solo_bps = 0.5 * (solo_bps0 + float(solo1["batches_per_s"]))
        print(f"[solo dx12-gfx post] batches/s={solo1['batches_per_s']:.2f} (mean={solo_bps:.2f})")

        by_arm: dict[str, list[dict]] = {}
        for r in all_c:
            by_arm.setdefault(r["name"], []).append(r)

        print(f"\n=== MIRRORED ABBA SUMMARY ({args.mode}, 100% RIVAL DX12-GFX, 2880x1800 HDR 1x_640, {lock_state}) ===")
        print(f"{'Arm':20s} | {'FPS':>6s} | {'Wall50':>6s} | {'Wall95':>6s} | {'Prx50':>6s} | {'Drw50':>6s} | {'SubUs':>6s} | {'Rival%':>6s}")
        print("-" * 82)
        summary = []
        for name, _ in arms:
            rs = by_arm[name]
            agg = {
                "name": name,
                "fps": statistics.mean(x["fps"] for x in rs),
                "wall_p50_ms": statistics.mean(x["wall_p50_ms"] for x in rs),
                "wall_p95_ms": statistics.mean(x["wall_p95_ms"] for x in rs),
                "proxy_gpu_p50_ms": statistics.mean(x["proxy_gpu_p50_ms"] for x in rs),
                "draw_gpu_p50_ms": statistics.mean(x["draw_gpu_p50_ms"] for x in rs),
                "cpu_submit_p50_us": statistics.mean(x["cpu_submit_p50_us"] for x in rs),
                "rival_pct": 100.0 * statistics.mean(x.get("rival_batches_per_s", 0.0) for x in rs) / max(1e-6, solo_bps),
            }
            summary.append(agg)
            print(f"{name:20s} | {agg['fps']:6.1f} | {agg['wall_p50_ms']:6.2f} | {agg['wall_p95_ms']:6.2f} | "
                  f"{agg['proxy_gpu_p50_ms']:6.3f} | {agg['draw_gpu_p50_ms']:6.3f} | {agg['cpu_submit_p50_us']:6.1f} | {agg['rival_pct']:5.1f}%")

        args.out.parent.mkdir(parents=True, exist_ok=True)
        args.out.write_text(json.dumps({
            "desktop_state": lock_state,
            "mode": args.mode,
            "solo_dx12_mean_bps": solo_bps,
            "unloaded": unloaded,
            "contended_raw": all_c,
            "contended_summary": summary,
        }, indent=2), encoding="utf-8")
        print(f"\n[bench_dx12_overlap] Saved -> {args.out}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
