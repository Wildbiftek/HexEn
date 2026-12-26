"""Offscreen Locked-Safe Mirrored-ABBA Contention Benchmark for Vulkan 1.4 Apex.

Builds preempt_producer.exe (DX12 3D rival load on Node 0) and vk_apex_contention_bench.exe,
then runs mirrored ABBA comparisons (unloaded + 100% rival dx12-gfx contention) measuring:
  - Vulkan Apex sustained FPS, frame wall p50/p95, proxy service wait p50/p95
  - Adreno hardware GPU timestamps (proxy, ION lift, flow, reconstruct, flow_steps, total)
  - Rival dx12-gfx batches/s retention % (proves 0 producer starvation!)
  - Bright-scene HUD Guard GPU cost at 2880x1800 HDR
"""
from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import statistics
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parent.parent
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from scripts import async_vulkan as avk
from scripts import run_universal_overlay as ruo


def _desktop_lock_label() -> str:
    try:
        import ctypes
        u = ctypes.windll.user32
        hd = u.OpenInputDesktop(0, False, 1)
        if hd == 0:
            return "locked"
        u.CloseDesktop(hd)
        hw = u.GetForegroundWindow()
        buf = ctypes.create_unicode_buffer(256)
        u.GetWindowTextW(hw, buf, 256)
        return f"unlocked ({buf.value})" if buf.value else "unlocked"
    except Exception:
        return "unknown"


def compile_harnesses(build_dir: Path) -> tuple[Path, Path]:
    vk_inc = avk.discover_vulkan_include()
    if not vk_inc or not vk_inc.is_dir():
        raise RuntimeError("Vulkan headers unavailable")
    spv_dir = ruo.OUT_DIR / "vk_apex_spv"
    spv_dir.mkdir(parents=True, exist_ok=True)
    avk.apex_shaders(spv_dir)

    cc = str(ruo.COMPILER)
    base = ruo.overlay_compile_command(ruo.COMPILER, Path("tests/vk_apex_contention_bench.cpp"), Path("dummy.exe"))
    inc_flags = [a for a in base if a.startswith("-I") or a.startswith("-march=")]
    common = [
        "-std=c++17", "-O2", "-DUNICODE", "-D_UNICODE",
        "-DHEXEN_ASYNC_VK", "-DHEXEN_VK_APEX",
        *inc_flags, f"-I{vk_inc}", f"-I{spv_dir}",
    ]
    libs = ["-ld3d11", "-ld3d12", "-ldxgi", "-luser32", "-lgdi32", "-lole32", "-luuid", "-ladvapi32"]

    vk_obj = build_dir / "vulkan_apex.o"
    subprocess.run([cc, *common, "-c", "native/vulkan_apex.cpp", "-o", str(vk_obj)], cwd=ROOT, check=True)

    bench_exe = build_dir / "vk_apex_contention_bench.exe"
    subprocess.run(
        [cc, *common, "-static", "tests/vk_apex_contention_bench.cpp", str(vk_obj), "-o", str(bench_exe), *libs],
        cwd=ROOT, check=True,
    )

    prod_exe = build_dir / "preempt_producer.exe"
    subprocess.run(
        [cc, "-std=c++17", "-O2", "-ffp-contract=off", "-static", "-D_WIN32_WINNT=0x0A00",
         "-Inative", "-Inative/third_party", "tests/preempt_producer.cpp", "-o", str(prod_exe),
         "-ld3d12", "-ldxgi", "-ld3dcompiler"],
        cwd=ROOT, check=True,
    )
    return bench_exe, prod_exe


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
            time.sleep(0.20)  # Let rival Node-0 queue saturate fully

        p = subprocess.run(
            [str(bench_exe), "--name", name, *args],
            cwd=ROOT, check=True, capture_output=True, text=True, timeout=60,
        )
        lines = [ln.strip() for ln in p.stdout.splitlines() if ln.strip().startswith("{")]
        if not lines:
            raise RuntimeError(f"No JSON output from bench ({name}):\n{p.stdout}\n{p.stderr}")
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
        row["rival_achieved_duty_pct"] = pj.get("achieved_duty_pct", 0.0)
    return row


def main() -> int:
    ap = argparse.ArgumentParser(description="Mirrored-ABBA Offscreen Contention Bench for Vulkan 1.4 Apex")
    ap.add_argument("--iters", type=int, default=90)
    ap.add_argument("--rounds", type=int, default=2, help="Mirrored ABBA rounds (2 = A..Z then Z..A)")
    ap.add_argument("--mode", choices=["uncapped", "paced60", "depth1"], default="uncapped")
    ap.add_argument("--out", type=Path, default=ROOT / "results" / "probes" / "vk_contention_exp" / "abba_matrix.json")
    args = ap.parse_args()

    lock_state = _desktop_lock_label()
    print(f"[bench_vk_contention] Desktop state: {lock_state}")

    with tempfile.TemporaryDirectory() as td:
        tdp = Path(td)
        bench_exe, prod_exe = compile_harnesses(tdp)

        # 1. Measure solo rival dx12-gfx baseline (before + after)
        solo0 = run_solo_producer(prod_exe, 3.0, tdp)
        solo_bps0 = float(solo0["batches_per_s"])
        print(f"[solo dx12-gfx pre]  batches/s={solo_bps0:.2f} duty={solo0['achieved_duty_pct']:.1f}%")

        # 2. Bright-scene HUD Guard GPU cost probe (unloaded, depth=1)
        hud_arms = [
            ("normal_hud_on",  ["--scene", "normal", "--hud-guard", "1", "--run-flow", "1", "--ion-lift", "0", "--depth", "1", "--iters", "60"]),
            ("normal_hud_off", ["--scene", "normal", "--hud-guard", "0", "--run-flow", "1", "--ion-lift", "0", "--depth", "1", "--iters", "60"]),
            ("bright_hud_on",  ["--scene", "bright", "--hud-guard", "1", "--run-flow", "1", "--ion-lift", "0", "--depth", "1", "--iters", "60"]),
            ("bright_hud_off", ["--scene", "bright", "--hud-guard", "0", "--run-flow", "1", "--ion-lift", "0", "--depth", "1", "--iters", "60"]),
            ("bright_noflow",  ["--scene", "bright", "--hud-guard", "1", "--run-flow", "0", "--ion-lift", "0", "--depth", "1", "--iters", "60"]),
        ]
        hud_rows = []
        print("\n=== PART 1: BRIGHT-SCENE HUD GUARD & FLOW GPU COST (2880x1800 HDR, unloaded, locked) ===")
        for name, extra in hud_arms:
            r = run_arm(bench_exe, None, name, extra, False, 0.0, tdp)
            hud_rows.append(r)
            print(f"  {name:16s} | Prx={r['proxy_gpu_p50_ms']:.3f} Flw={r['flow_gpu_p50_ms']:.3f} "
                  f"Rec50={r['recon_gpu_p50_ms']:.3f} Rec95={r['recon_gpu_p95_ms']:.3f} Tot50={r['total_gpu_p50_ms']:.3f}")

        # 3. Contended ABBA Matrix (2880x1800 HDR, 1x_640, 100% rival dx12-gfx!)
        mode_args = []
        prod_s = 4.5
        if args.mode == "paced60":
            mode_args = ["--depth", "2", "--pace-ms", "16.667", "--iters", str(args.iters)]
            prod_s = max(4.5, (args.iters + 20) * 0.018 + 2.0)
        elif args.mode == "depth1":
            mode_args = ["--depth", "1", "--iters", str(args.iters)]
            prod_s = 5.5
        else:
            mode_args = ["--depth", "2", "--iters", str(args.iters)]

        contended_arms = [
            ("split_ion_med",        ["--lane", "2", "--single-submit", "0", "--compact-gmem", "0", "--high-prio", "0", "--ion-lift", "1", *mode_args]),
            ("split_ion_high",       ["--lane", "2", "--single-submit", "0", "--compact-gmem", "0", "--high-prio", "1", "--ion-lift", "1", *mode_args]),
            ("split_cpu_med",        ["--lane", "2", "--single-submit", "0", "--compact-gmem", "0", "--high-prio", "0", "--ion-lift", "0", *mode_args]),
            ("split_cpu_high",       ["--lane", "2", "--single-submit", "0", "--compact-gmem", "0", "--high-prio", "1", "--ion-lift", "0", *mode_args]),
            ("single_gmem_ion_med",  ["--lane", "0", "--single-submit", "1", "--compact-gmem", "1", "--high-prio", "0", "--ion-lift", "1", *mode_args]),
            ("single_gmem_ion_high", ["--lane", "0", "--single-submit", "1", "--compact-gmem", "1", "--high-prio", "1", "--ion-lift", "1", *mode_args]),
            ("single_gmem_cpu_high", ["--lane", "0", "--single-submit", "1", "--compact-gmem", "1", "--high-prio", "1", "--ion-lift", "0", *mode_args]),
            ("single_dev_cpu_high",  ["--lane", "0", "--single-submit", "1", "--compact-gmem", "0", "--high-prio", "1", "--ion-lift", "0", *mode_args]),
            ("dyn_single_cpu_high",  ["--lane", "2", "--single-submit", "0", "--dyn-single", "1", "--compact-gmem", "0", "--high-prio", "1", "--ion-lift", "0", *mode_args]),
        ]

        # Also quick unloaded reference for key arms
        unloaded_rows = {}
        print("\n=== PART 2: UNLOADED REFERENCE (2880x1800 HDR, 1x_640, depth=2, locked) ===")
        for name, extra in contended_arms[:8]:
            r = run_arm(bench_exe, None, name, extra, False, 0.0, tdp)
            unloaded_rows[name] = r
            print(f"  {name:20s} | FPS={r['fps']:6.1f} | PrxSvc50={r['proxy_svc_p50_ms']:5.2f} | "
                  f"GPU50={r['total_gpu_p50_ms']:5.3f} (Rec={r['recon_gpu_p50_ms']:.3f} Ion={r['ion_gpu_p50_ms']:.3f}) | hi={int(r['high_prio_active'])}")

        all_contended: list[dict] = []
        print(f"\n=== PART 3: 100% RIVAL DX12-GFX CONTENTION ({args.rounds} MIRRORED ROUNDS, locked) ===")
        for rnd in range(1, args.rounds + 1):
            order = contended_arms if (rnd % 2 == 1) else list(reversed(contended_arms))
            print(f"--- Round {rnd} ({'forward' if rnd % 2 == 1 else 'reverse'}) ---")
            for name, extra in order:
                r = run_arm(bench_exe, prod_exe, name, extra, True, prod_s, tdp)
                r["round"] = rnd
                all_contended.append(r)
                print(f"  {name:20s} | FPS={r['fps']:6.1f} | late={r.get('late_frames',0):3d} | Wall50={r['wall_frame_p50_ms']:5.2f} p95={r['wall_frame_p95_ms']:5.2f} | "
                      f"PrxSvc50={r['proxy_svc_p50_ms']:5.2f} p95={r['proxy_svc_p95_ms']:5.2f} | "
                      f"GPU50={r['total_gpu_p50_ms']:5.3f} | rival={r.get('rival_batches_per_s', 0):.1f}/s | hi={int(r['high_prio_active'])}")

        solo1 = run_solo_producer(prod_exe, 3.0, tdp)
        solo_bps1 = float(solo1["batches_per_s"])
        solo_bps = 0.5 * (solo_bps0 + solo_bps1)
        print(f"[solo dx12-gfx post] batches/s={solo_bps1:.2f} (mean solo={solo_bps:.2f})")

        # Aggregate mirrored means
        by_arm: dict[str, list[dict]] = {}
        for r in all_contended:
            by_arm.setdefault(r["name"], []).append(r)

        summary = []
        print(f"\n=== MIRRORED ABBA SUMMARY ({args.mode}, 100% RIVAL DX12-GFX, 2880x1800 HDR 1x_640, locked) ===")
        print(f"{'Arm':20s} | {'FPS':>6s} | {'Late':>4s} | {'Wall50':>6s} | {'Wall95':>6s} | {'PrxS50':>6s} | {'PrxS95':>6s} | {'GPU50':>6s} | {'Rival%':>6s} | {'Hi':>2s}")
        print("-" * 95)
        for name, _ in contended_arms:
            rs = by_arm[name]
            agg = {
                "name": name,
                "fps": statistics.mean(x["fps"] for x in rs),
                "late_frames": statistics.mean(x.get("late_frames", 0) for x in rs),
                "wall_p50_ms": statistics.mean(x["wall_frame_p50_ms"] for x in rs),
                "wall_p95_ms": statistics.mean(x["wall_frame_p95_ms"] for x in rs),
                "prx_svc_p50_ms": statistics.mean(x["proxy_svc_p50_ms"] for x in rs),
                "prx_svc_p95_ms": statistics.mean(x["proxy_svc_p95_ms"] for x in rs),
                "gpu_p50_ms": statistics.mean(x["total_gpu_p50_ms"] for x in rs),
                "recon_p50_ms": statistics.mean(x["recon_gpu_p50_ms"] for x in rs),
                "ion_p50_ms": statistics.mean(x["ion_gpu_p50_ms"] for x in rs),
                "rival_bps": statistics.mean(x.get("rival_batches_per_s", 0.0) for x in rs),
                "rival_pct": 100.0 * statistics.mean(x.get("rival_batches_per_s", 0.0) for x in rs) / max(1e-6, solo_bps),
                "high_prio_active": all(x["high_prio_active"] for x in rs),
            }
            summary.append(agg)
            print(f"{name:20s} | {agg['fps']:6.1f} | {agg['late_frames']:4.1f} | {agg['wall_p50_ms']:6.2f} | {agg['wall_p95_ms']:6.2f} | "
                  f"{agg['prx_svc_p50_ms']:6.2f} | {agg['prx_svc_p95_ms']:6.2f} | {agg['gpu_p50_ms']:6.3f} | "
                  f"{agg['rival_pct']:5.1f}% | {int(agg['high_prio_active']):2d}")

        payload = {
            "desktop_state": lock_state,
            "solo_dx12_pre": solo0,
            "solo_dx12_post": solo1,
            "solo_dx12_mean_bps": solo_bps,
            "hud_guard_probe": hud_rows,
            "unloaded": unloaded_rows,
            "contended_raw": all_contended,
            "contended_summary": summary,
        }
        args.out.parent.mkdir(parents=True, exist_ok=True)
        args.out.write_text(json.dumps(payload, indent=2), encoding="utf-8")
        print(f"\n[bench_vk_contention] Saved -> {args.out}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
