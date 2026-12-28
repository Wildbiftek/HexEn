"""Live Unlocked Mode-8 Head-to-Head Benchmark: Optimized DX12 Overlap vs Vulkan 1.4 Apex.

Runs the real shipping universal_hexagon_overlay.exe against the 2880x1800 60 FPS HDR
x64 DX11 borderless stand-in (tests/dx11_capture.cpp) with real Hexagon V81 1x_640 NPU
inference and real SoC/GPU/NPU power telemetry, in mirrored ABBA order, both:
  - Contended: alongside 100% rival 3D DX12 load (preempt_producer --mode dx12-gfx)
  - Unloaded : 60 FPS HDR stand-in alone
"""
from __future__ import annotations

import argparse
import ctypes as ct
import json
from pathlib import Path
import statistics
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parent.parent
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from scripts import fidelity_control as fc
from scripts import pace_dx11
from scripts import run_universal_overlay as ruo
from scripts.benchmark_sustained_session import TelemetrySampler, window_power


CONTENDED_ARMS: list[tuple[str, str, list[str]]] = [
    ("dx12_legacy", "dx12", ["--presentation", "dx12", "--no-framewarp", "--no-dx12-compute-flow", "--no-dx12-render-pass"]),
    ("dx12_opt", "dx12", ["--presentation", "dx12", "--no-framewarp"]),
    ("dx12_opt_dj", "dx12", ["--presentation", "dx12", "--no-framewarp", "--dx12-defer-join", "--dx12-host-grid"]),
    ("vk_default", "vk", ["--presentation", "vulkan", "--no-vk-adaptive-contention"]),
    ("vk_high", "vk", ["--presentation", "vulkan", "--vk-high", "--no-vk-adaptive-contention"]),
    ("vk_high_adapt", "vk", ["--presentation", "vulkan", "--vk-high", "--vk-adaptive-contention"]),
    ("vk_gmem_high", "vk", ["--presentation", "vulkan", "--vk-piggyback-proxy", "--vk-high"]),
]

DUEL_ARMS: list[tuple[str, str, list[str]]] = [
    ("dx12_legacy", "dx12", ["--presentation", "dx12", "--no-framewarp", "--no-dx12-compute-flow", "--no-dx12-render-pass"]),
    ("dx12_opt", "dx12", ["--presentation", "dx12", "--no-framewarp"]),
    ("dx12_opt_dj", "dx12", ["--presentation", "dx12", "--no-framewarp", "--dx12-defer-join", "--dx12-host-grid"]),
    ("vk_adapt", "vk", ["--presentation", "vulkan", "--vk-adaptive-contention"]),
    ("vk_high_adapt", "vk", ["--presentation", "vulkan", "--vk-high", "--vk-adaptive-contention"]),
]

UNLOADED_ARMS: list[tuple[str, str, list[str]]] = [
    ("dx12_legacy", "dx12", ["--presentation", "dx12", "--no-framewarp", "--no-dx12-compute-flow", "--no-dx12-render-pass"]),
    ("dx12_opt", "dx12", ["--presentation", "dx12", "--no-framewarp"]),
    ("vk_default", "vk", ["--presentation", "vulkan", "--no-vk-adaptive-contention"]),
    ("vk_high_adapt", "vk", ["--presentation", "vulkan", "--vk-high", "--vk-adaptive-contention"]),
    ("vk_gmem_high", "vk", ["--presentation", "vulkan", "--vk-piggyback-proxy", "--vk-high"]),
]

R34_40PLUS_ARMS: list[tuple[str, str, list[str]]] = [
    ("vk_off_t2", "vk", ["--presentation", "vulkan", "--vk-dx12-input", "off", "--vk-adaptive-contention"]),
    ("vk_auto_dx12", "vk", ["--presentation", "vulkan", "--vk-dx12-input", "auto", "--vk-adaptive-contention"]),
    ("dx12_overlap", "dx12", ["--presentation", "dx12", "--no-framewarp"]),
]


def desktop_state() -> tuple[bool, str]:
    u32 = ct.windll.user32
    hd = u32.OpenInputDesktop(0, False, 1)
    locked = (hd == 0)
    if hd:
        u32.CloseDesktop(hd)
    fg = u32.GetForegroundWindow()
    buf = ct.create_unicode_buffer(256)
    u32.GetWindowTextW(fg, buf, 256)
    return locked, buf.value


def run_single_arm(
    target_exe: Path,
    prod_exe: Path | None,
    overlay_exe: Path,
    env: dict[str, str],
    sampler: TelemetrySampler,
    work_dir: Path,
    tag: str,
    expect_api: str,
    extra_args: list[str],
    seconds: int,
    contended: bool,
    preset: str = "1x_640",
) -> dict:
    log_json = work_dir / f"{tag}.json"
    stderr_log = work_dir / f"{tag}.stderr.log"
    prod_json = work_dir / f"{tag}_prod.json"
    ready_file = work_dir / f"{tag}_prod.ready"
    ready_file.unlink(missing_ok=True)
    log_json.unlink(missing_ok=True)

    # 2880x1800 @ 60 FPS (interval=2 on 120Hz), RGBA16F HDR (linear=1), scrolling stress=1
    game_cmd = [str(target_exe), "timed-probe", "2880", "1800", "0", "0", "2", "1", "1", str(seconds + 35)]
    prod_proc = None
    hwnd = 0
    with subprocess.Popen(game_cmd, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True, cwd=ROOT) as game:
        try:
            line = game.stdout.readline().strip()
            if not line.isdigit():
                raise RuntimeError(f"DX11 stand-in did not print HWND (got {line!r})")
            hwnd = int(line)
            time.sleep(0.45)

            if contended and prod_exe is not None:
                prod_cmd = [
                    str(prod_exe), "--mode", "dx12-gfx", "--chunks", "4", "--depth", "2",
                    "--duty", "100", "--seconds", f"{seconds + 14.0:.1f}",
                    "--ready-file", str(ready_file), "--out", str(prod_json),
                ]
                prod_proc = subprocess.Popen(
                    prod_cmd, cwd=ROOT, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True,
                    creationflags=subprocess.CREATE_NO_WINDOW,
                )
                deadline = time.monotonic() + 12.0
                while not ready_file.is_file() and time.monotonic() < deadline:
                    if prod_proc.poll() is not None:
                        raise RuntimeError(f"preempt_producer exited early: {prod_proc.stderr.read()}")
                    time.sleep(0.025)
                time.sleep(0.25)

            ov_cmd = [
                str(overlay_exe),
                "--config", str(fc.bundle("b")),
                "--hwnd", str(hwnd),
                "--always-visible", "--no-prefs", "--hide-menu", "--no-auto-preset",
                "--threads", "8", "--async", "--local-motion", "--capture", "wgc",
                "--preset", preset, "--no-share-cpu",
                "--session-seconds", str(seconds),
                "--session-log", str(log_json),
                *extra_args,
            ]
            with stderr_log.open("wb") as errf:
                ov = subprocess.run(ov_cmd, cwd=ROOT, env=env, stdout=subprocess.DEVNULL, stderr=errf, timeout=seconds + 45)
            if ov.returncode != 0:
                tail = stderr_log.read_text(encoding="utf-8", errors="ignore")[-1200:]
                raise RuntimeError(f"overlay failed ({tag}) rc={ov.returncode}:\n{tail}")
        finally:
            if prod_proc is not None:
                try:
                    prod_proc.wait(timeout=18.0)
                except subprocess.TimeoutExpired:
                    prod_proc.kill()
                    prod_proc.wait()
            if hwnd and game.poll() is None:
                ct.windll.user32.PostMessageW(ct.c_void_p(hwnd), 0x0010, 0, 0)
            try:
                game.communicate(timeout=5.0)
            except subprocess.TimeoutExpired:
                game.kill()
                game.wait()

    # Wait briefly for power sampler to flush
    time.sleep(0.6)
    sess = json.loads(log_json.read_text(encoding="utf-8"))
    ov_all = sess.get("overall") or {}
    ah = sess.get("async_handoff") or {}
    hyb = sess.get("hybrid") or {}
    rc = sess.get("renderer_counts") or {}
    vk_dir = hyb.get("vk_direct") or {}
    vk_cont = sess.get("vk_contention_stats") or {}

    # Validate expected backend actually rendered with zero faults
    if expect_api == "dx12":
        if int(rc.get("dx12", 0)) <= 0:
            raise RuntimeError(f"{tag}: expected DX12 frames > 0, got renderer_counts={rc}")
    else:
        if int(vk_dir.get("frames", 0)) <= 0:
            raise RuntimeError(f"{tag}: expected Vulkan direct frames > 0, got vk_direct={vk_dir}")
        vk_rec = sess.get("vk_recovery") or {}
        if int(vk_rec.get("total_faults", 0)) != 0:
            raise RuntimeError(f"{tag}: Vulkan runtime fault occurred: {vk_rec}")

    dur = float(ov_all.get("duration_s") or 0.0)
    presents = int(ov_all.get("overlay_presents_ok") or 0)
    disp_fps = (presents / dur) if dur > 0 else 0.0

    # Extract steady-state GPU pass median if available in vk_dx_stages
    stages = hyb.get("vk_dx_stages") or []
    vk_gpu_med = None
    if stages and len(stages) > 10:
        totals = sorted(float(s[3]) for s in stages[6:] if len(s) >= 4 and float(s[3]) > 0.0)
        if totals:
            vk_gpu_med = totals[len(totals) // 2]

    rails = {}
    win = sess.get("wall_window_epoch_ms")
    if win and len(win) == 2:
        wp = window_power(sampler.snapshot_samples(), win)
        rails = {k: round(float(v["mean_w"]), 2) for k, v in wp.items() if isinstance(v, dict) and "mean_w" in v}

    rival_bps = None
    if contended and prod_json.is_file():
        pdata = json.loads(prod_json.read_text(encoding="utf-8"))
        rival_bps = pdata.get("batches_per_s")

    return {
        "tag": tag,
        "api": expect_api,
        "presentation": sess.get("presentation"),
        "dx12_compute_flow": sess.get("dx12_compute_flow"),
        "dx12_render_pass": sess.get("dx12_render_pass"),
        "dx12_defer_join": sess.get("dx12_defer_join"),
        "dx12_host_grid": sess.get("dx12_host_grid"),
        "vk_high": sess.get("vk_high"),
        "vk_piggyback_proxy": sess.get("vk_piggyback_proxy"),
        "vk_adaptive_contention": sess.get("vk_adaptive_contention"),
        "duration_s": round(dur, 2),
        "disp_fps": round(disp_fps, 2),
        "game_fps": round(float(ov_all.get("game_fps_avg") or 0.0), 2),
        "fresh_s": round(float(ov_all.get("fresh_corrections_per_s") or 0.0), 2),
        "fresh_total": int(ov_all.get("fresh_corrections") or 0),
        "gap_p50_ms": round(float(ov_all.get("overlay_gap_p50_ms") or 0.0), 2),
        "gap_p95_ms": round(float(ov_all.get("overlay_gap_p95_ms") or 0.0), 2),
        "gap_over25": int(ov_all.get("overlay_gaps_over_25ms") or 0),
        "age_p50_ms": round(float(ov_all.get("correction_age_p50_ms") or 0.0), 2),
        "age_p95_ms": round(float(ov_all.get("correction_age_p95_ms") or 0.0), 2),
        "qnn_p50_ms": round(float(ah.get("executed_qnn_ms_med") or 0.0), 2),
        "prod_cpu_ms": round(float(ah.get("producer_thread_cpu_ms_per_effect") or 0.0), 2),
        "ion_lifted": int(ah.get("vk_ion_lifted_frames") or 0),
        "published": int(ah.get("fresh_effects_published") or 0),
        "vk_proxy_early": int(vk_dir.get("proxy_early") or 0),
        "vk_proxy_piggy": int(vk_dir.get("proxy_piggybacked") or 0),
        "vk_gpu_p50_ms": round(vk_gpu_med, 3) if vk_gpu_med is not None else None,
        "vk_cont_tiers": [
            int(vk_cont.get("frames_tier0") or 0),
            int(vk_cont.get("frames_tier1") or 0),
            int(vk_cont.get("frames_tier2") or 0),
        ] if vk_cont else None,
        "vk_cont_up_down": [
            int(vk_cont.get("transitions_up") or 0),
            int(vk_cont.get("transitions_down") or 0),
        ] if vk_cont else None,
        "rival_bps": round(float(rival_bps), 2) if rival_bps is not None else None,
        "soc_w": rails.get("SOC"),
        "gpu_w": rails.get("GPU"),
        "npu_w": rails.get("NPU"),
        "sys_w": rails.get("SYSTEM"),
    }


def summarize_suite(rows: list[dict], arm_names: list[str]) -> list[dict]:
    out = []
    for name in arm_names:
        rs = [r for r in rows if r["arm"] == name]
        if not rs:
            continue
        def _mean(k: str) -> float | None:
            vals = [float(r[k]) for r in rs if r.get(k) is not None]
            return round(statistics.mean(vals), 2) if vals else None
        out.append({
            "arm": name,
            "rounds": len(rs),
            "disp_fps": _mean("disp_fps"),
            "disp_fps_rounds": [r["disp_fps"] for r in rs],
            "fresh_s": _mean("fresh_s"),
            "fresh_s_rounds": [r["fresh_s"] for r in rs],
            "gap_p95_ms": _mean("gap_p95_ms"),
            "age_p95_ms": _mean("age_p95_ms"),
            "prod_cpu_ms": _mean("prod_cpu_ms"),
            "qnn_p50_ms": _mean("qnn_p50_ms"),
            "ion_lifted": sum(r["ion_lifted"] for r in rs),
            "published": sum(r["published"] for r in rs),
            "vk_proxy_early": sum(r["vk_proxy_early"] for r in rs),
            "vk_proxy_piggy": sum(r["vk_proxy_piggy"] for r in rs),
            "vk_cont_tiers": [sum(r["vk_cont_tiers"][i] for r in rs) for i in range(3)] if rs[0].get("vk_cont_tiers") else None,
            "rival_bps": _mean("rival_bps"),
            "soc_w": _mean("soc_w"),
            "gpu_w": _mean("gpu_w"),
            "npu_w": _mean("npu_w"),
        })
    return out


def print_table(title: str, summary: list[dict]) -> None:
    print(f"\n=== {title} ===")
    hdr = f"{'Arm':16s} {'DispFPS':>8s} {'Fresh/s':>8s} {'Gap95':>8s} {'Age95':>8s} {'PrdCPU':>7s} {'ION%':>6s} {'Rival':>7s} {'SoC W':>6s} {'GPU W':>6s} {'Tiers/Piggy':>16s}"
    print(hdr)
    print("-" * len(hdr))
    for s in summary:
        ion_pct = (100.0 * s["ion_lifted"] / s["published"]) if s["published"] else 0.0
        extra = ""
        if s.get("vk_cont_tiers"):
            t0, t1, t2 = s["vk_cont_tiers"]
            extra = f"T{t0}/{t1}/{t2} P{s['vk_proxy_piggy']}"
        elif s.get("vk_proxy_piggy"):
            extra = f"Piggy={s['vk_proxy_piggy']}"
        rival_s = f"{s['rival_bps']:7.2f}" if s.get("rival_bps") is not None else "    n/a"
        soc_s = f"{s['soc_w']:6.2f}" if s.get("soc_w") is not None else "   n/a"
        gpu_s = f"{s['gpu_w']:6.2f}" if s.get("gpu_w") is not None else "   n/a"
        print(
            f"{s['arm']:16s} {s['disp_fps']:8.2f} {s['fresh_s']:8.2f} {s['gap_p95_ms']:7.2f}m {s['age_p95_ms']:7.2f}m "
            f"{s['prod_cpu_ms']:6.2f}m {ion_pct:5.1f}% {rival_s} {soc_s} {gpu_s} {extra:>16s}"
        )


def main() -> int:
    ap = argparse.ArgumentParser(description="Live Mode-8 DX12 Overlap vs Vulkan 1.4 Apex Mirrored ABBA")
    ap.add_argument("--suite", choices=("contended", "unloaded", "both", "duel", "r34_40plus"), default="both")
    ap.add_argument("--warmup-seconds", type=int, default=5, help="Throwaway thermal/DCVS warmup before Round 0")
    ap.add_argument("--seconds", type=int, default=9)
    ap.add_argument("--rounds", type=int, default=2)
    ap.add_argument("--preset", default="1x_640")
    ap.add_argument("--out", type=Path, default=ROOT / "results" / "probes" / "dx12_vs_vulkan" / "live_mode8_opt.json")
    args = ap.parse_args()

    locked, fg = desktop_state()
    state_label = "locked, AC" if locked else "unlocked, AC"
    print(f"[live-bench] desktop={state_label} (fg={fg!r}) preset={args.preset} seconds={args.seconds} rounds={args.rounds}", flush=True)
    if locked:
        raise RuntimeError("Desktop is locked; live Mode-8 WGC stand-in requires an unlocked desktop.")

    target_exe = pace_dx11.fixture()
    prod_exe = pace_dx11.graphics_producer()
    overlay_exe = ruo.EXE_PATH
    if not overlay_exe.is_file():
        raise RuntimeError(f"Missing overlay binary: {overlay_exe}")
    env = fc.sdk_htp_environment(fc.resolve_runtime_sdk()[0])

    work_dir = args.out.parent / f"live_run_{int(time.time())}"
    work_dir.mkdir(parents=True, exist_ok=True)

    sampler = TelemetrySampler(interval_s=0.5, native_exe=overlay_exe)
    sampler.start()
    sampler.wait_for_first_sample(timeout_s=6.0)

    report = {
        "desktop_state": state_label,
        "preset": args.preset,
        "seconds": args.seconds,
        "rounds": args.rounds,
        "suites": {},
    }
    try:
        suites_to_run = []
        if args.suite in ("contended", "both"):
            suites_to_run.append(("contended_100pct_dx12_gfx", True, CONTENDED_ARMS))
        if args.suite == "duel":
            suites_to_run.append(("warmed_contended_duel", True, DUEL_ARMS))
        if args.suite == "r34_40plus":
            suites_to_run.append(("r34_40plus_contended_60fps", True, R34_40PLUS_ARMS))
        if args.suite in ("unloaded", "both"):
            suites_to_run.append(("unloaded_60fps_hdr", False, UNLOADED_ARMS))

        for sname, is_cont, arm_list in suites_to_run:
            if args.warmup_seconds > 0 and is_cont:
                print(f"  -> warmup ({args.warmup_seconds}s) before {sname} ...", flush=True)
                run_single_arm(
                    target_exe, prod_exe, overlay_exe, env, sampler,
                    work_dir, f"{sname}_warmup", "dx12",
                    ["--presentation", "dx12", "--no-framewarp"], args.warmup_seconds, True, args.preset,
                )
            rows = []
            for rnd in range(args.rounds):
                seq = arm_list if (rnd % 2 == 0) else list(reversed(arm_list))
                for arm_name, expect_api, extra in seq:
                    tag = f"{sname}_r{rnd}_{arm_name}"
                    print(f"  -> running {tag} ...", flush=True)
                    row = run_single_arm(
                        target_exe, prod_exe if is_cont else None, overlay_exe, env, sampler,
                        work_dir, tag, expect_api, extra, args.seconds, is_cont, args.preset,
                    )
                    row["arm"] = arm_name
                    row["round"] = rnd
                    rows.append(row)
                    print(
                        f"     disp={row['disp_fps']:.2f} fresh={row['fresh_s']:.2f}/s gap95={row['gap_p95_ms']:.1f}ms "
                        f"age95={row['age_p95_ms']:.1f}ms ion={row['ion_lifted']}/{row['published']} "
                        f"rival={row['rival_bps']} soc={row['soc_w']}W tiers={row['vk_cont_tiers']} piggy={row['vk_proxy_piggy']}",
                        flush=True,
                    )
            summary = summarize_suite(rows, [a[0] for a in arm_list])
            report["suites"][sname] = {"summary": summary, "rows": rows}
            print_table(f"{sname} ({state_label}, mirrored x{args.rounds})", summary)
    finally:
        sampler.stop()

    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text(json.dumps(report, indent=2), encoding="utf-8")
    print(f"\n[live-bench] Saved -> {args.out}", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
