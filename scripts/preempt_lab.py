"""Two-process GPU preemption / observed service delay, priority, and headroom lab."""
from __future__ import annotations

import argparse
import hashlib
import json
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from scripts.graphics_lab import discover_vulkan_include
from scripts.run_universal_overlay import COMPILER
from scripts.soc_scope import cache, platform_key

HOME = ROOT / "results" / "scheduling"


def build_vulkan_spv_header(out_dir: Path, include: Path | None) -> Path | None:
    if not include:
        return None
    glslang = Path(ROOT / "tooling" / "native_toolchain" / "vulkan_matrix" / "glslang.exe")
    if not glslang.is_file() or not (include / "vulkan" / "vulkan.h").is_file():
        return None
    spv_h = out_dir / "producer_spv.hpp"
    subprocess.run(
        [str(glslang), "-V", "--target-env", "vulkan1.2", "--vn", "kernel",
         str(ROOT / "tests" / "producer.comp"), "-o", str(spv_h)],
        cwd=ROOT, check=True, capture_output=True, timeout=60,
    )
    return spv_h


def build_binaries(out_dir: Path, vk_include: Path | None) -> tuple[Path, Path, bool]:
    spv_h = build_vulkan_spv_header(out_dir, vk_include)
    use_vk = bool(spv_h and vk_include)
    common = [
        str(COMPILER), "-std=c++17", "-O2", "-ffp-contract=off", "-static",
        "-D_WIN32_WINNT=0x0A00", "-Inative", "-Inative/third_party",
    ]
    vk_flags = ["-DHEXEN_HAS_VULKAN", f"-I{vk_include}", f"-I{out_dir}"] if use_vk else []

    prod = out_dir / "preempt_producer.exe"
    cons = out_dir / "preempt_consumer.exe"
    subprocess.run(
        [*common, *vk_flags, str(ROOT / "tests" / "preempt_producer.cpp"), "-o", str(prod),
         "-ld3d12", "-ldxgi", "-ld3dcompiler"],
        cwd=ROOT, check=True, timeout=180,
    )
    subprocess.run(
        [*common, *vk_flags, str(ROOT / "tests" / "preempt_consumer.cpp"), "-o", str(cons),
         "-ld3d12", "-ldxgi", "-ld3dcompiler"],
        cwd=ROOT, check=True, timeout=180,
    )
    return prod, cons, use_vk


def run_pair(
    prod_exe: Path,
    cons_exe: Path,
    *,
    prod_mode: str | None,
    prod_chunks: int = 4,
    prod_depth: int = 2,
    prod_duty: float = 100.0,
    cons_api: str = "dx12",
    cons_queue: str = "direct",
    cons_priority: str = "normal",
    cons_work: str = "marker",
    in_proc: str = "none",
    seconds: float = 3.2,
    seed: int = 42,
    work_dir: Path,
    tag: str,
) -> dict:
    cons_cmd = [
        str(cons_exe),
        "--api", cons_api,
        "--queue", cons_queue,
        "--priority", cons_priority,
        "--work", cons_work,
        "--in-process-load", in_proc,
        "--seed", str(seed),
        "--seconds", f"{seconds:.2f}",
    ]
    if prod_mode is None:
        raw = subprocess.check_output(cons_cmd, cwd=ROOT, timeout=max(30, int(seconds) + 25))
        return {"tag": tag, "producer": None, "consumer": json.loads(raw)}

    ready_file = work_dir / f"{tag}.ready"
    prod_json = work_dir / f"{tag}.producer.json"
    ready_file.unlink(missing_ok=True)
    prod_json.unlink(missing_ok=True)
    prod_cmd = [
        str(prod_exe),
        "--mode", prod_mode,
        "--chunks", str(prod_chunks),
        "--depth", str(prod_depth),
        "--duty", f"{prod_duty:.1f}",
        "--seconds", f"{seconds + 1.5:.2f}",
        "--ready-file", str(ready_file),
        "--out", str(prod_json),
    ]
    with subprocess.Popen(prod_cmd, cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True) as proc:
        t_wait = time.monotonic() + 20.0
        while not ready_file.is_file():
            if proc.poll() is not None:
                out_s, err_s = proc.communicate(timeout=5)
                raise RuntimeError(f"Producer failed for {tag}: {err_s or out_s}")
            if time.monotonic() > t_wait:
                proc.kill()
                raise RuntimeError(f"Producer ready timeout for {tag}")
            time.sleep(0.03)
        time.sleep(0.25)
        raw_c = subprocess.check_output(cons_cmd, cwd=ROOT, timeout=max(30, int(seconds) + 25))
        _, err_s = proc.communicate(timeout=max(20, int(seconds) + 20))
        if proc.returncode:
            raise RuntimeError(f"Producer exited {proc.returncode} for {tag}: {err_s}")
    return {
        "tag": tag,
        "producer": json.loads(prod_json.read_text(encoding="utf-8")),
        "consumer": json.loads(raw_c),
    }


def _agg_arms(trials: list[dict]) -> dict:
    by_label: dict[str, list[dict]] = {}
    for t in trials:
        by_label.setdefault(t["label"], []).append(t)
    summary = {}
    for label, rows in by_label.items():
        svc_p50, svc_p95, svc_p99, svc_max = [], [], [], []
        exec_p50, wait_p95, wait_p99 = [], [], []
        m120_1, m120_2, m60_1, m60_2 = [], [], [], []
        prod_bps, prod_duty = [], []
        denied = any(r["consumer"].get("priority_denied") for r in rows)
        timeouts_total = sum(int(r["consumer"].get("timeouts", 0)) for r in rows)
        req_prio = rows[0]["consumer"].get("requested_priority_raw") if rows else None
        act_prio = rows[0]["consumer"].get("actual_priority_raw") if rows else None
        silent_ignore = any(
            r["consumer"].get("requested_priority_raw") != r["consumer"].get("actual_priority_raw")
            for r in rows
            if "requested_priority_raw" in r["consumer"] and "actual_priority_raw" in r["consumer"]
        )
        for r in rows:
            c = r["consumer"]
            if c.get("valid_samples", 0) > 0:
                sd = c["observed_service_delay_ms"]
                svc_p50.append(sd["p50"])
                svc_p95.append(sd["p95"])
                svc_p99.append(sd["p99"])
                svc_max.append(sd["max"])
                exec_p50.append(c["gpu_exec_ms"]["p50"])
                wait_p95.append(c["cpu_fence_wait_ms"]["p95"])
                wait_p99.append(c["cpu_fence_wait_ms"]["p99"])
                m120_1.append(c["miss_120hz_1x_pct"])
                m120_2.append(c["miss_120hz_2x_pct"])
                m60_1.append(c["miss_60hz_1x_pct"])
                m60_2.append(c["miss_60hz_2x_pct"])
            p = r.get("producer")
            if p:
                prod_bps.append(p["batches_per_s"])
                prod_duty.append(p["achieved_duty_pct"])
        med = lambda xs: round(statistics.median(xs), 4) if xs else None
        summary[label] = {
            "rounds": len(rows),
            "priority_denied": denied,
            "priority_silent_ignore": silent_ignore,
            "requested_priority_raw": req_prio,
            "actual_priority_raw": act_prio,
            "timeouts": timeouts_total,
            "service_delay_p50_ms": med(svc_p50),
            "service_delay_p95_ms": med(svc_p95),
            "service_delay_p99_ms": med(svc_p99),
            "service_delay_max_ms": round(max(svc_max), 4) if svc_max else None,
            "gpu_exec_p50_ms": med(exec_p50),
            "fence_wait_p95_ms": med(wait_p95),
            "fence_wait_p99_ms": med(wait_p99),
            "miss_120hz_1x_pct": med(m120_1),
            "miss_120hz_2x_pct": med(m120_2),
            "miss_60hz_1x_pct": med(m60_1),
            "miss_60hz_2x_pct": med(m60_2),
            "producer_batches_s": med(prod_bps),
            "producer_duty_pct": med(prod_duty),
            "installable": False,
        }
    return summary


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--vulkan-include", type=Path, default=None)
    parser.add_argument("--auto-vulkan", action="store_true")
    parser.add_argument("--seconds", type=float, default=3.0)
    parser.add_argument("--rounds", type=int, default=2)
    parser.add_argument("--smoke", action="store_true")
    args = parser.parse_args()

    vk_inc = args.vulkan_include.resolve() if args.vulkan_include else (discover_vulkan_include() if args.auto_vulkan else None)
    run_dir = HOME / str(time.time_ns())
    run_dir.mkdir(parents=True)
    prod_exe, cons_exe, use_vk = build_binaries(run_dir, vk_inc)

    if args.smoke:
        s1 = run_pair(prod_exe, cons_exe, prod_mode=None, cons_api="dx12", cons_queue="direct",
                      cons_work="marker", seconds=0.8, seed=7, work_dir=run_dir, tag="smoke_idle")
        s2 = run_pair(prod_exe, cons_exe, prod_mode="dx12-gfx", prod_chunks=4, cons_api="dx12",
                      cons_queue="direct", cons_work="hybrid_draw", seconds=1.0, seed=7,
                      work_dir=run_dir, tag="smoke_gfx_hyb")
        s3 = run_pair(prod_exe, cons_exe, prod_mode="dx12-compute", prod_chunks=4, cons_api="dx12",
                      cons_queue="compute", cons_work="tiny_xfer", seconds=0.8, seed=7,
                      work_dir=run_dir, tag="smoke_cs")
        out = {"smoke": [s1, s2, s3], "use_vk": use_vk}
        if use_vk:
            s4 = run_pair(prod_exe, cons_exe, prod_mode="dx12-gfx", prod_chunks=4, cons_api="vk",
                          cons_queue="vk-gfx", cons_priority="vk-high", cons_work="marker",
                          seconds=0.8, seed=7, work_dir=run_dir, tag="smoke_vk_high")
            out["smoke"].append(s4)
        print(json.dumps(out, indent=2))
        return 0

    platform = platform_key()
    sec = args.seconds

    # 1. Idle baseline
    idle_trials = []
    for name, api, q, wk in (
        ("idle_dx12_marker", "dx12", "direct", "marker"),
        ("idle_dx12_hybrid", "dx12", "direct", "hybrid_draw"),
        *(
            [("idle_vk_gfx_marker", "vk", "vk-gfx", "marker"),
             ("idle_vk_async_marker", "vk", "vk-async", "marker")]
            if use_vk else []
        ),
    ):
        r = run_pair(prod_exe, cons_exe, prod_mode=None, cons_api=api, cons_queue=q,
                     cons_work=wk, seconds=min(2.0, sec), seed=101, work_dir=run_dir, tag=name)
        r["label"] = name
        idle_trials.append(r)

    # 2. Granularity & process-layout suite (cross-process vs in-process, chunks 1/4/16, depth 1/2/4)
    gran_specs = [
        ("inproc_gfx_c4", dict(prod_mode=None, cons_api="dx12", cons_queue="direct", cons_work="marker", in_proc="dx12-gfx")),
        ("xproc_gfx_c1_d2", dict(prod_mode="dx12-gfx", prod_chunks=1, prod_depth=2, cons_api="dx12", cons_queue="direct", cons_work="marker")),
        ("xproc_gfx_c4_d2", dict(prod_mode="dx12-gfx", prod_chunks=4, prod_depth=2, cons_api="dx12", cons_queue="direct", cons_work="marker")),
        ("xproc_gfx_c16_d2", dict(prod_mode="dx12-gfx", prod_chunks=16, prod_depth=2, cons_api="dx12", cons_queue="direct", cons_work="marker")),
        ("xproc_gfx_c4_d1", dict(prod_mode="dx12-gfx", prod_chunks=4, prod_depth=1, cons_api="dx12", cons_queue="direct", cons_work="marker")),
        ("xproc_gfx_c4_d4", dict(prod_mode="dx12-gfx", prod_chunks=4, prod_depth=4, cons_api="dx12", cons_queue="direct", cons_work="marker")),
        ("xproc_cs_c1_d2", dict(prod_mode="dx12-compute", prod_chunks=1, prod_depth=2, cons_api="dx12", cons_queue="direct", cons_work="marker")),
        ("xproc_cs_c4_d2", dict(prod_mode="dx12-compute", prod_chunks=4, prod_depth=2, cons_api="dx12", cons_queue="direct", cons_work="marker")),
        ("xproc_cs_c16_d2", dict(prod_mode="dx12-compute", prod_chunks=16, prod_depth=2, cons_api="dx12", cons_queue="direct", cons_work="marker")),
        ("xproc_copy_c1_d2", dict(prod_mode="dx12-copy", prod_chunks=1, prod_depth=2, cons_api="dx12", cons_queue="direct", cons_work="marker")),
        ("xproc_copy_c16_d2", dict(prod_mode="dx12-copy", prod_chunks=16, prod_depth=2, cons_api="dx12", cons_queue="direct", cons_work="marker")),
    ]
    if use_vk:
        gran_specs.extend([
            ("xproc_vkgfx_c1_d2", dict(prod_mode="vk-gfx", prod_chunks=1, prod_depth=2, cons_api="dx12", cons_queue="direct", cons_work="marker")),
            ("xproc_vkgfx_c4_d2", dict(prod_mode="vk-gfx", prod_chunks=4, prod_depth=2, cons_api="dx12", cons_queue="direct", cons_work="marker")),
        ])
    gran_trials = []
    for rnd in range(args.rounds):
        order = gran_specs if rnd % 2 == 0 else list(reversed(gran_specs))
        for label, kw in order:
            r = run_pair(prod_exe, cons_exe, seconds=sec, seed=200 + rnd, work_dir=run_dir,
                         tag=f"gran_r{rnd}_{label}", **kw)
            r["label"] = label
            r["round"] = rnd
            gran_trials.append(r)

    # 3. Priority sweep under matched dx12-gfx c4 & dx12-compute c4 (marker + hybrid_draw)
    prio_specs = [
        ("gfx_load_dx12_direct_normal_marker", dict(prod_mode="dx12-gfx", prod_chunks=4, cons_api="dx12", cons_queue="direct", cons_priority="normal", cons_work="marker")),
        ("gfx_load_dx12_direct_high_marker", dict(prod_mode="dx12-gfx", prod_chunks=4, cons_api="dx12", cons_queue="direct", cons_priority="high", cons_work="marker")),
        ("gfx_load_dx12_compute_normal_marker", dict(prod_mode="dx12-gfx", prod_chunks=4, cons_api="dx12", cons_queue="compute", cons_priority="normal", cons_work="marker")),
        ("gfx_load_dx12_compute_high_marker", dict(prod_mode="dx12-gfx", prod_chunks=4, cons_api="dx12", cons_queue="compute", cons_priority="high", cons_work="marker")),
        ("gfx_load_dx12_direct_normal_hybrid", dict(prod_mode="dx12-gfx", prod_chunks=4, cons_api="dx12", cons_queue="direct", cons_priority="normal", cons_work="hybrid_draw")),
        ("gfx_load_dx12_direct_high_hybrid", dict(prod_mode="dx12-gfx", prod_chunks=4, cons_api="dx12", cons_queue="direct", cons_priority="high", cons_work="hybrid_draw")),
    ]
    if use_vk:
        prio_specs.extend([
            ("gfx_load_vk_gfx_medium_marker", dict(prod_mode="dx12-gfx", prod_chunks=4, cons_api="vk", cons_queue="vk-gfx", cons_priority="vk-medium", cons_work="marker")),
            ("gfx_load_vk_gfx_high_marker", dict(prod_mode="dx12-gfx", prod_chunks=4, cons_api="vk", cons_queue="vk-gfx", cons_priority="vk-high", cons_work="marker")),
            ("gfx_load_vk_async_medium_marker", dict(prod_mode="dx12-gfx", prod_chunks=4, cons_api="vk", cons_queue="vk-async", cons_priority="vk-medium", cons_work="marker")),
            ("gfx_load_vk_async_high_marker", dict(prod_mode="dx12-gfx", prod_chunks=4, cons_api="vk", cons_queue="vk-async", cons_priority="vk-high", cons_work="marker")),
            ("vk_load_vk_gfx_medium_marker", dict(prod_mode="vk-gfx", prod_chunks=1, cons_api="vk", cons_queue="vk-gfx", cons_priority="vk-medium", cons_work="marker")),
            ("vk_load_vk_gfx_high_marker", dict(prod_mode="vk-gfx", prod_chunks=1, cons_api="vk", cons_queue="vk-gfx", cons_priority="vk-high", cons_work="marker")),
        ])
    prio_trials = []
    for rnd in range(args.rounds):
        order = prio_specs if rnd % 2 == 0 else list(reversed(prio_specs))
        for label, kw in order:
            r = run_pair(prod_exe, cons_exe, seconds=sec, seed=300 + rnd, work_dir=run_dir,
                         tag=f"prio_r{rnd}_{label}", **kw)
            r["label"] = label
            r["round"] = rnd
            prio_trials.append(r)

    # 4. Headroom sweep on dx12-gfx c4 & dx12-compute c4 with hybrid_draw
    head_specs = [
        ("head_gfx_duty100", dict(prod_mode="dx12-gfx", prod_chunks=4, prod_duty=100.0, cons_api="dx12", cons_queue="direct", cons_work="hybrid_draw")),
        ("head_gfx_duty95", dict(prod_mode="dx12-gfx", prod_chunks=4, prod_duty=95.0, cons_api="dx12", cons_queue="direct", cons_work="hybrid_draw")),
        ("head_gfx_duty90", dict(prod_mode="dx12-gfx", prod_chunks=4, prod_duty=90.0, cons_api="dx12", cons_queue="direct", cons_work="hybrid_draw")),
        ("head_gfx_duty80", dict(prod_mode="dx12-gfx", prod_chunks=4, prod_duty=80.0, cons_api="dx12", cons_queue="direct", cons_work="hybrid_draw")),
        ("head_cs_duty100", dict(prod_mode="dx12-compute", prod_chunks=4, prod_duty=100.0, cons_api="dx12", cons_queue="direct", cons_work="hybrid_draw")),
        ("head_cs_duty90", dict(prod_mode="dx12-compute", prod_chunks=4, prod_duty=90.0, cons_api="dx12", cons_queue="direct", cons_work="hybrid_draw")),
        ("head_cs_duty80", dict(prod_mode="dx12-compute", prod_chunks=4, prod_duty=80.0, cons_api="dx12", cons_queue="direct", cons_work="hybrid_draw")),
    ]
    head_trials = []
    for rnd in range(args.rounds):
        order = head_specs if rnd % 2 == 0 else list(reversed(head_specs))
        for label, kw in order:
            r = run_pair(prod_exe, cons_exe, seconds=sec, seed=400 + rnd, work_dir=run_dir,
                         tag=f"head_r{rnd}_{label}", **kw)
            r["label"] = label
            r["round"] = rnd
            head_trials.append(r)

    if platform_key() != platform:
        raise RuntimeError("Platform power/display state changed mid-study")

    vk_icd_info = None
    for row in (*idle_trials, *gran_trials, *prio_trials, *head_trials):
        info = (row.get("consumer") or {}).get("vk_icd_info")
        if info:
            vk_icd_info = info
            break

    study = {
        "schema": 1,
        "scope": "Synthetic offscreen preemption, priority, and headroom study (never installable into Auto)",
        "installable": False,
        "synthetic_only": True,
        "platform": platform,
        "use_vk": use_vk,
        "vk_icd_info": vk_icd_info,
        "rounds": args.rounds,
        "seconds": sec,
        "binaries": {
            "producer_sha256": hashlib.sha256(prod_exe.read_bytes()).hexdigest(),
            "consumer_sha256": hashlib.sha256(cons_exe.read_bytes()).hexdigest(),
        },
        "summary": {
            "idle": _agg_arms(idle_trials),
            "granularity": _agg_arms(gran_trials),
            "priority": _agg_arms(prio_trials),
            "headroom": _agg_arms(head_trials),
        },
        "raw": {
            "idle": idle_trials,
            "granularity": gran_trials,
            "priority": prio_trials,
            "headroom": head_trials,
        },
    }
    report_path = run_dir / "preempt_study.json"
    report_path.write_text(json.dumps(study, indent=2) + "\n", encoding="utf-8")
    cached = cache(run_dir)
    print(f"RUN_DIR={run_dir.relative_to(ROOT)}", flush=True)
    print(f"SOC_KEY={cached['key']}", flush=True)
    print(json.dumps(study["summary"], indent=2), flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
