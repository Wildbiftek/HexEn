"""Two-process GPU preemption / observed service delay, priority, and headroom lab."""
from __future__ import annotations

import argparse
import hashlib
import json
import math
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
    shaders = (
        ("producer.comp", "producer_spv.hpp", "kernel"),
        ("lpac_matched_cs.comp", "lpac_matched_cs_spv.hpp", "kLpacMatchedCsSpv"),
        ("lpac_bw_cs.comp", "lpac_bw_cs_spv.hpp", "kLpacBwCsSpv"),
        ("lpac_gfx.vert", "lpac_gfx_vert_spv.hpp", "kLpacGfxVertSpv"),
        ("lpac_gfx.frag", "lpac_gfx_frag_spv.hpp", "kLpacGfxFragSpv"),
    )
    for src_name, hdr_name, vn in shaders:
        src = ROOT / "tests" / src_name
        if not src.is_file():
            if src_name == "producer.comp":
                return None
            continue
        subprocess.run(
            [str(glslang), "-V", "--target-env", "vulkan1.2", "--vn", vn, str(src), "-o", str(out_dir / hdr_name)],
            cwd=ROOT, check=True, capture_output=True, timeout=60,
        )
    return out_dir / "producer_spv.hpp"


def build_hybrid_replay(out_dir: Path, vk_include: Path | None) -> Path | None:
    if not vk_include:
        return None
    glslang = ROOT / "tooling" / "native_toolchain" / "vulkan_matrix" / "glslang.exe"
    if not glslang.is_file() or not (vk_include / "vulkan" / "vulkan.h").is_file():
        return None
    for stem in ("vk_hybrid_proxy", "vk_hybrid_reconstruct"):
        src = ROOT / "tests" / f"{stem}.comp"
        if not src.is_file():
            return None
        subprocess.run(
            [str(glslang), "-V", "--target-env", "vulkan1.3", "--vn", f"{stem}_spv",
             str(src), "-o", str(out_dir / f"{stem}_spv.hpp")],
            cwd=ROOT, check=True, capture_output=True, timeout=60,
        )
    exe = out_dir / "vulkan_hybrid_replay.exe"
    subprocess.run(
        [str(COMPILER), "-std=c++17", "-O2", "-ffp-contract=off", "-static", "-D_WIN32_WINNT=0x0A00",
         "-Inative", "-Inative/third_party", f"-I{vk_include}", f"-I{out_dir}",
         str(ROOT / "native" / "vulkan_hybrid_replay.cpp"), "-o", str(exe), "-ldxgi", "-luser32"],
        cwd=ROOT, check=True, timeout=180,
    )
    return exe


def build_binaries(out_dir: Path, vk_include: Path | None) -> tuple[Path, Path, bool]:
    spv_h = build_vulkan_spv_header(out_dir, vk_include)
    use_vk = bool(spv_h and vk_include)
    lpac_ok = use_vk and all(
        (out_dir / f).is_file()
        for f in ("lpac_matched_cs_spv.hpp", "lpac_bw_cs_spv.hpp", "lpac_gfx_vert_spv.hpp", "lpac_gfx_frag_spv.hpp")
    )
    common = [
        str(COMPILER), "-std=c++17", "-O2", "-ffp-contract=off", "-static",
        "-D_WIN32_WINNT=0x0A00", "-Inative", "-Inative/third_party",
    ]
    vk_flags = []
    if use_vk:
        vk_flags = ["-DHEXEN_HAS_VULKAN", f"-I{vk_include}", f"-I{out_dir}"]
        if lpac_ok:
            vk_flags.append("-DHEXEN_HAS_LPAC_SHADERS")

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


def _sample_window_energy(sampler, ep0_ms: float, ep1_ms: float) -> dict | None:
    if sampler is None:
        return None
    from scripts.benchmark_sustained_session import window_power
    snaps = sampler.snapshot_samples()
    strict = window_power(snaps, (ep0_ms, ep1_ms))
    soc_pts = [
        float((s.get("power_mw") or {}).get("SOC"))
        for s in snaps
        if ep0_ms - 450.0 <= float(s.get("ts", -1)) <= ep1_ms + 450.0
        and isinstance((s.get("power_mw") or {}).get("SOC"), (int, float))
    ]
    npu_pts = [
        float((s.get("power_mw") or {}).get("NPU"))
        for s in snaps
        if ep0_ms - 450.0 <= float(s.get("ts", -1)) <= ep1_ms + 450.0
        and isinstance((s.get("power_mw") or {}).get("NPU"), (int, float))
    ]
    return {
        "strict_rails": strict,
        "bracket_samples": len(soc_pts),
        "soc_mean_w": round((strict["SOC"]["mean_w"] if "SOC" in strict else statistics.mean(soc_pts) / 1000.0), 4)
        if ("SOC" in strict or soc_pts) else None,
        "npu_mean_w": round((strict["NPU"]["mean_w"] if "NPU" in strict else statistics.mean(npu_pts) / 1000.0), 4)
        if ("NPU" in strict or npu_pts) else None,
        "window_s": round((ep1_ms - ep0_ms) / 1000.0, 4),
    }


def run_pair(
    prod_exe: Path,
    cons_exe: Path,
    *,
    prod_mode: str | None,
    prod_priority: str = "default",
    prod_workload: str = "default",
    prod_chunks: int = 4,
    prod_depth: int = 2,
    prod_duty: float = 100.0,
    prod_trace_csv: Path | None = None,
    cons_api: str = "dx12",
    cons_queue: str = "direct",
    cons_priority: str = "normal",
    cons_work: str = "marker",
    in_proc: str = "none",
    cons_min_gap_ms: float | None = None,
    cons_max_gap_ms: float | None = None,
    cons_saturated: bool = False,
    cons_csv: Path | None = None,
    replay_exe: Path | None = None,
    replay_queue: str = "gfx",
    replay_priority: str = "medium",
    replay_stage: str = "both",
    sampler=None,
    seconds: float = 3.2,
    seed: int = 42,
    work_dir: Path,
    tag: str,
) -> dict:
    replay_json = work_dir / f"{tag}.replay.json"
    if replay_exe is not None:
        cons_cmd = [
            str(replay_exe),
            "--queue", replay_queue,
            "--priority", replay_priority,
            "--stage", replay_stage,
            "--seconds", f"{seconds:.2f}",
            "--seed", str(seed),
            "--out", str(replay_json),
        ]
        if cons_csv is not None:
            cons_cmd.extend(["--csv", str(cons_csv)])
    else:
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
        if cons_min_gap_ms is not None:
            cons_cmd.extend(["--min-gap-ms", f"{cons_min_gap_ms:.2f}"])
        if cons_max_gap_ms is not None:
            cons_cmd.extend(["--max-gap-ms", f"{cons_max_gap_ms:.2f}"])
        if cons_saturated:
            cons_cmd.append("--saturated")
        if cons_csv is not None:
            cons_cmd.extend(["--csv", str(cons_csv)])

    if prod_mode is None:
        ep0 = time.time() * 1000.0
        raw = subprocess.check_output(cons_cmd, cwd=ROOT, timeout=max(30, int(seconds) + 25))
        ep1 = time.time() * 1000.0
        cdata = json.loads(replay_json.read_text(encoding="utf-8")) if (replay_exe and replay_json.is_file()) else json.loads(raw)
        out = {"tag": tag, "producer": None, "consumer": cdata, "commands": {"consumer": cons_cmd}}
        energy = _sample_window_energy(sampler, ep0, ep1)
        if energy is not None:
            out["energy"] = energy
        return out

    ready_file = work_dir / f"{tag}.ready"
    prod_json = work_dir / f"{tag}.producer.json"
    ready_file.unlink(missing_ok=True)
    prod_json.unlink(missing_ok=True)
    prod_cmd = [
        str(prod_exe),
        "--mode", prod_mode,
        "--priority", prod_priority,
        "--workload", prod_workload,
        "--chunks", str(prod_chunks),
        "--depth", str(prod_depth),
        "--duty", f"{prod_duty:.1f}",
        "--seconds", f"{seconds + 1.5:.2f}",
        "--ready-file", str(ready_file),
        "--out", str(prod_json),
    ]
    if prod_trace_csv is not None:
        prod_cmd.extend(["--trace-csv", str(prod_trace_csv)])
    with subprocess.Popen(prod_cmd, cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True) as proc:
        t_wait = time.monotonic() + 20.0
        while not ready_file.is_file():
            if proc.poll() is not None:
                out_s, err_s = proc.communicate(timeout=5)
                if proc.returncode == 0 and prod_json.is_file():
                    pdata = json.loads(prod_json.read_text(encoding="utf-8"))
                    if pdata.get("priority_denied"):
                        return {
                            "tag": tag,
                            "producer": pdata,
                            "consumer": None,
                            "priority_denied": True,
                            "commands": {"producer": prod_cmd, "consumer": cons_cmd},
                        }
                raise RuntimeError(f"Producer failed for {tag}: {err_s or out_s}")
            if time.monotonic() > t_wait:
                proc.kill()
                raise RuntimeError(f"Producer ready timeout for {tag}")
            time.sleep(0.03)
        time.sleep(0.25)
        ep0 = time.time() * 1000.0
        raw_c = subprocess.check_output(cons_cmd, cwd=ROOT, timeout=max(30, int(seconds) + 25))
        ep1 = time.time() * 1000.0
        _, err_s = proc.communicate(timeout=max(20, int(seconds) + 20))
        if proc.returncode:
            raise RuntimeError(f"Producer exited {proc.returncode} for {tag}: {err_s}")
    cdata = json.loads(replay_json.read_text(encoding="utf-8")) if (replay_exe and replay_json.is_file()) else json.loads(raw_c)
    out = {
        "tag": tag,
        "producer": json.loads(prod_json.read_text(encoding="utf-8")),
        "consumer": cdata,
        "commands": {"producer": prod_cmd, "consumer": cons_cmd},
    }
    energy = _sample_window_energy(sampler, ep0, ep1)
    if energy is not None:
        out["energy"] = energy
    return out


def _run_producer_idle(
    prod_exe: Path,
    *,
    prod_mode: str,
    prod_priority: str = "default",
    prod_workload: str = "default",
    prod_chunks: int = 4,
    prod_depth: int = 2,
    seconds: float = 1.6,
    sampler=None,
    work_dir: Path,
    tag: str,
) -> dict:
    prod_json = work_dir / f"{tag}.producer.json"
    prod_cmd = [
        str(prod_exe),
        "--mode", prod_mode,
        "--priority", prod_priority,
        "--workload", prod_workload,
        "--chunks", str(prod_chunks),
        "--depth", str(prod_depth),
        "--duty", "100.0",
        "--seconds", f"{seconds:.2f}",
        "--out", str(prod_json),
    ]
    ep0 = time.time() * 1000.0
    subprocess.run(prod_cmd, cwd=ROOT, check=True, capture_output=True, text=True, timeout=max(30, int(seconds) + 25))
    ep1 = time.time() * 1000.0
    out = {"tag": tag, "producer": json.loads(prod_json.read_text(encoding="utf-8")), "consumer": None,
           "commands": {"producer": prod_cmd}}
    energy = _sample_window_energy(sampler, ep0, ep1)
    if energy is not None:
        out["energy"] = energy
    return out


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


def _t95_crit(df: int) -> float:
    table = {1: 12.706, 2: 4.303, 3: 3.182, 4: 2.776, 5: 2.571, 6: 2.447, 7: 2.365, 8: 2.306, 9: 2.262, 10: 2.228}
    return table.get(df, 2.093 if df <= 20 else 1.96)


def _sha256_file(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest() if path.is_file() else ""


def _lpac_shader_hashes(out_dir: Path) -> dict[str, str]:
    files = (
        "tests/producer.comp", "tests/lpac_matched_cs.comp", "tests/lpac_bw_cs.comp",
        "tests/lpac_gfx.vert", "tests/lpac_gfx.frag",
        "tests/vk_hybrid_proxy.comp", "tests/vk_hybrid_reconstruct.comp",
    )
    out = {f: _sha256_file(ROOT / f) for f in files}
    for spv in ("producer_spv.hpp", "lpac_matched_cs_spv.hpp", "lpac_bw_cs_spv.hpp",
                "lpac_gfx_vert_spv.hpp", "lpac_gfx_frag_spv.hpp",
                "vk_hybrid_proxy_spv.hpp", "vk_hybrid_reconstruct_spv.hpp"):
        if (out_dir / spv).is_file():
            out[spv] = _sha256_file(out_dir / spv)
    return out


def _git_commit_short() -> str:
    try:
        return subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=ROOT, text=True, timeout=10).strip()
    except Exception:
        return "unknown"


def _lpac_build_plan(mode: str, *, has_vk: bool, has_replay: bool) -> list[dict]:
    plan: list[dict] = []
    full_like = mode in ("full", "resume", "dry-run")

    def add(arm_id: str, section: str, round_idx: int, session_idx: int, label: str, kind: str,
            kw: dict, idle_prod: str | None = None, idle_cons: str | None = None) -> None:
        plan.append({
            "arm_id": arm_id, "section": section, "round": round_idx, "session": session_idx,
            "label": label, "kind": kind, "kw": kw, "idle_prod": idle_prod, "idle_cons": idle_cons,
        })

    # 1. r19 reproduction control (2 mirrored rounds)
    if mode != "replay" and has_vk:
        r19_pairs = [
            ("r19_dx12_compute_normal_marker", dict(prod_mode="dx12-gfx", prod_chunks=4, prod_depth=2,
                                                    cons_api="dx12", cons_queue="compute", cons_priority="normal", cons_work="marker")),
            ("r19_vk_async_medium_marker", dict(prod_mode="dx12-gfx", prod_chunks=4, prod_depth=2,
                                                cons_api="vk", cons_queue="vk-async", cons_priority="vk-medium", cons_work="marker")),
        ]
        for r in range(2):
            seq = r19_pairs if r % 2 == 0 else list(reversed(r19_pairs))
            for lbl, kw in seq:
                add(f"r19_r{r}_{lbl}", "r19_repro", r, 0, lbl, "pair", kw)

    # 2. Idle baselines (consumer + uncontended producer)
    if mode != "replay":
        cons_idles = [
            ("idle_cons_dx12_gfx", "dx12", "direct", "normal", False),
            ("idle_cons_dx12_compute", "dx12", "compute", "normal", False),
        ]
        if has_vk:
            vk_prios = ("default", "low", "medium", "high") if full_like else ("low", "medium")
            for q in ("vk-gfx", "vk-async"):
                for p in vk_prios:
                    cons_idles.append((f"idle_cons_{q}_{p}", "vk", q, p, False))
            if full_like:
                for lbl, api, q, p in (
                    ("idle_sat_dx12_gfx", "dx12", "direct", "normal"),
                    ("idle_sat_dx12_compute", "dx12", "compute", "normal"),
                    ("idle_sat_vk_async_low", "vk", "vk-async", "low"),
                    ("idle_sat_vk_async_medium", "vk", "vk-async", "medium"),
                ):
                    cons_idles.append((lbl, api, q, p, True))
        for lbl, api, q, p, sat in cons_idles:
            add(f"idle_{lbl}", "idle", 0, 0, lbl, "pair",
                dict(prod_mode=None, cons_api=api, cons_queue=q, cons_priority=p,
                     cons_work="small_compute", cons_saturated=sat))

        prod_idles = [
            ("idle_prod_dx12_gfx_draw", "dx12-gfx", "default", "gfx_draw"),
            ("idle_prod_dx12_gfx_cs", "dx12-gfx", "default", "matched_cs"),
            ("idle_prod_dx12_compute_cs", "dx12-compute", "default", "matched_cs"),
        ]
        if has_vk:
            vk_prios = ("default", "low", "medium", "high") if full_like else ("low", "medium")
            for p in vk_prios:
                prod_idles.append((f"idle_prod_vk_gfx_{p}_cs", "vk-gfx", p, "matched_cs"))
                prod_idles.append((f"idle_prod_vk_async_{p}_cs", "vk-async", p, "matched_cs"))
            prod_idles.append(("idle_prod_vk_gfx_medium_draw", "vk-gfx", "medium", "gfx_draw"))
            if full_like:
                prod_idles.extend([
                    ("idle_prod_dx12_gfx_bw", "dx12-gfx", "default", "bandwidth"),
                    ("idle_prod_dx12_gfx_copy", "dx12-gfx", "default", "copy"),
                    ("idle_prod_dx12_copy_copy", "dx12-copy", "default", "copy"),
                    ("idle_prod_vk_async_low_bw", "vk-async", "low", "bandwidth"),
                    ("idle_prod_vk_async_medium_bw", "vk-async", "medium", "bandwidth"),
                ])
        for lbl, pm, pp, pw in prod_idles:
            add(f"idle_{lbl}", "idle", 0, 0, lbl, "prod_idle",
                dict(prod_mode=pm, prod_priority=pp, prod_workload=pw, prod_chunks=4, prod_depth=2))

    # Replay idles needed whenever replay runs
    if mode in ("replay", "full", "resume", "dry-run") and has_replay:
        if mode == "replay":
            for lbl, pm, pp, pw in (
                ("idle_prod_dx12_gfx_draw", "dx12-gfx", "default", "gfx_draw"),
                ("idle_prod_dx12_compute_cs", "dx12-compute", "default", "matched_cs"),
            ):
                add(f"idle_{lbl}", "idle", 0, 0, lbl, "prod_idle",
                    dict(prod_mode=pm, prod_priority=pp, prod_workload=pw, prod_chunks=4, prod_depth=2))
        add("idle_cons_dx12_hybrid_draw", "idle", 0, 0, "idle_cons_dx12_hybrid_draw", "pair",
            dict(prod_mode=None, cons_api="dx12", cons_queue="direct", cons_work="hybrid_draw"))
        for q, p, st in (
            ("gfx", "medium", "both"), ("gfx", "low", "both"),
            ("async", "default", "both"), ("async", "low", "both"), ("async", "medium", "both"), ("async", "high", "both"),
            ("gfx", "medium", "proxy"), ("async", "low", "proxy"), ("async", "medium", "proxy"),
        ):
            lbl = f"idle_replay_{q}_{p}_{st}"
            add(f"idle_{lbl}", "idle", 0, 0, lbl, "replay",
                dict(prod_mode=None, replay_queue=q, replay_priority=p, replay_stage=st))

    # 3. A/A repeatability control (2 paired rounds)
    if mode != "replay" and has_vk:
        aa_pair = [
            ("aa_arm_a", dict(prod_mode="dx12-gfx", prod_workload="gfx_draw", prod_chunks=4, prod_depth=2,
                              cons_api="vk", cons_queue="vk-async", cons_priority="medium", cons_work="small_compute"),
             "idle_prod_dx12_gfx_draw", "idle_cons_vk-async_medium"),
            ("aa_arm_b", dict(prod_mode="dx12-gfx", prod_workload="gfx_draw", prod_chunks=4, prod_depth=2,
                              cons_api="vk", cons_queue="vk-async", cons_priority="medium", cons_work="small_compute"),
             "idle_prod_dx12_gfx_draw", "idle_cons_vk-async_medium"),
        ]
        for r in range(2):
            seq = aa_pair if r % 2 == 0 else list(reversed(aa_pair))
            for lbl, kw, ip, ic in seq:
                add(f"aa_r{r}_{lbl}", "aa_control", r, 0, lbl, "pair", kw, ip, ic)

    # 4. Core reciprocal matrix + controls
    def emit_mirrored(section: str, specs: list[tuple], rounds: int = 2, sessions: int = 1) -> None:
        idx = 0
        for s in range(sessions):
            for r in range(rounds // sessions if sessions > 1 else rounds):
                g_rnd = s * (rounds // sessions) + r if sessions > 1 else r
                order = specs if g_rnd % 2 == 0 else list(reversed(specs))
                for lbl, kind, kw, ip, ic in order:
                    add(f"{section}_r{g_rnd}_{idx:03d}_{lbl}", section, g_rnd, s, lbl, kind, kw, ip, ic)
                    idx += 1

    if mode != "replay" and has_vk:
        prios = ("default", "low", "medium", "high") if full_like else ("low", "medium")
        rec_specs = []
        for p in prios:
            rec_specs.extend([
                (f"scr_gfx_to_async_{p}", "pair",
                 dict(prod_mode="dx12-gfx", prod_workload="gfx_draw", prod_chunks=4, prod_depth=2,
                      cons_api="vk", cons_queue="vk-async", cons_priority=p, cons_work="small_compute"),
                 "idle_prod_dx12_gfx_draw", f"idle_cons_vk-async_{p}"),
                (f"scr_async_to_gfx_{p}", "pair",
                 dict(prod_mode="vk-async", prod_priority=p, prod_workload="matched_cs", prod_chunks=4, prod_depth=2,
                      cons_api="dx12", cons_queue="direct", cons_priority="normal", cons_work="small_compute"),
                 f"idle_prod_vk_async_{p}_cs", "idle_cons_dx12_gfx"),
                (f"scr_cs_to_async_{p}", "pair",
                 dict(prod_mode="dx12-compute", prod_workload="matched_cs", prod_chunks=4, prod_depth=2,
                      cons_api="vk", cons_queue="vk-async", cons_priority=p, cons_work="small_compute"),
                 "idle_prod_dx12_compute_cs", f"idle_cons_vk-async_{p}"),
                (f"scr_async_to_cs_{p}", "pair",
                 dict(prod_mode="vk-async", prod_priority=p, prod_workload="matched_cs", prod_chunks=4, prod_depth=2,
                      cons_api="dx12", cons_queue="compute", cons_priority="normal", cons_work="small_compute"),
                 f"idle_prod_vk_async_{p}_cs", "idle_cons_dx12_compute"),
                (f"scr_gfx_to_vkgfx_{p}", "pair",
                 dict(prod_mode="dx12-gfx", prod_workload="gfx_draw", prod_chunks=4, prod_depth=2,
                      cons_api="vk", cons_queue="vk-gfx", cons_priority=p, cons_work="small_compute"),
                 "idle_prod_dx12_gfx_draw", f"idle_cons_vk-gfx_{p}"),
                (f"scr_vkgfx_to_gfx_{p}", "pair",
                 dict(prod_mode="vk-gfx", prod_priority=p, prod_workload="matched_cs", prod_chunks=4, prod_depth=2,
                      cons_api="dx12", cons_queue="direct", cons_priority="normal", cons_work="small_compute"),
                 f"idle_prod_vk_gfx_{p}_cs", "idle_cons_dx12_gfx"),
            ])
        for p in ("low", "medium"):
            rec_specs.extend([
                (f"scr_vkgfx_to_async_{p}", "pair",
                 dict(prod_mode="vk-gfx", prod_priority="medium", prod_workload="gfx_draw", prod_chunks=4, prod_depth=2,
                      cons_api="vk", cons_queue="vk-async", cons_priority=p, cons_work="small_compute"),
                 "idle_prod_vk_gfx_medium_draw", f"idle_cons_vk-async_{p}"),
                (f"scr_async_to_vkgfx_{p}", "pair",
                 dict(prod_mode="vk-async", prod_priority=p, prod_workload="matched_cs", prod_chunks=4, prod_depth=2,
                      cons_api="vk", cons_queue="vk-gfx", cons_priority="medium", cons_work="small_compute"),
                 f"idle_prod_vk_async_{p}_cs", "idle_cons_vk-gfx_medium"),
                (f"scr_dx12_gfxcs_to_async_{p}", "pair",
                 dict(prod_mode="dx12-gfx", prod_workload="matched_cs", prod_chunks=4, prod_depth=2,
                      cons_api="vk", cons_queue="vk-async", cons_priority=p, cons_work="small_compute"),
                 "idle_prod_dx12_gfx_cs", f"idle_cons_vk-async_{p}"),
            ])
        rec_specs.extend([
            ("scr_dx12_gfx_to_gfx", "pair",
             dict(prod_mode="dx12-gfx", prod_workload="gfx_draw", prod_chunks=4, prod_depth=2,
                  cons_api="dx12", cons_queue="direct", cons_priority="normal", cons_work="small_compute"),
             "idle_prod_dx12_gfx_draw", "idle_cons_dx12_gfx"),
            ("scr_dx12_gfx_to_cs", "pair",
             dict(prod_mode="dx12-gfx", prod_workload="gfx_draw", prod_chunks=4, prod_depth=2,
                  cons_api="dx12", cons_queue="compute", cons_priority="normal", cons_work="small_compute"),
             "idle_prod_dx12_gfx_draw", "idle_cons_dx12_compute"),
            ("scr_dx12_cs_to_gfx", "pair",
             dict(prod_mode="dx12-compute", prod_workload="matched_cs", prod_chunks=4, prod_depth=2,
                  cons_api="dx12", cons_queue="direct", cons_priority="normal", cons_work="small_compute"),
             "idle_prod_dx12_compute_cs", "idle_cons_dx12_gfx"),
            ("scr_dx12_cs_to_cs", "pair",
             dict(prod_mode="dx12-compute", prod_workload="matched_cs", prod_chunks=4, prod_depth=2,
                  cons_api="dx12", cons_queue="compute", cons_priority="normal", cons_work="small_compute"),
             "idle_prod_dx12_compute_cs", "idle_cons_dx12_compute"),
        ])
        emit_mirrored("reciprocal", rec_specs, rounds=2)

    if full_like and has_vk:
        # 5. Workloads: bandwidth vs copy pressure
        wl_specs = []
        for p in ("low", "medium"):
            wl_specs.extend([
                (f"bw_gfx_to_async_{p}", "pair",
                 dict(prod_mode="dx12-gfx", prod_workload="bandwidth", prod_chunks=4, prod_depth=2,
                      cons_api="vk", cons_queue="vk-async", cons_priority=p, cons_work="small_compute"),
                 "idle_prod_dx12_gfx_bw", f"idle_cons_vk-async_{p}"),
                (f"bw_async_to_gfx_{p}", "pair",
                 dict(prod_mode="vk-async", prod_priority=p, prod_workload="bandwidth", prod_chunks=4, prod_depth=2,
                      cons_api="dx12", cons_queue="direct", cons_priority="normal", cons_work="small_compute"),
                 f"idle_prod_vk_async_{p}_bw", "idle_cons_dx12_gfx"),
                (f"copy_gfx_to_async_{p}", "pair",
                 dict(prod_mode="dx12-gfx", prod_workload="copy", prod_chunks=4, prod_depth=2,
                      cons_api="vk", cons_queue="vk-async", cons_priority=p, cons_work="small_compute"),
                 "idle_prod_dx12_gfx_copy", f"idle_cons_vk-async_{p}"),
                (f"copy_dx12copy_to_async_{p}", "pair",
                 dict(prod_mode="dx12-copy", prod_workload="copy", prod_chunks=4, prod_depth=2,
                      cons_api="vk", cons_queue="vk-async", cons_priority=p, cons_work="small_compute"),
                 "idle_prod_dx12_copy_copy", f"idle_cons_vk-async_{p}"),
            ])
        emit_mirrored("workloads", wl_specs, rounds=2)

        # 6. Saturated two-sided throughput runs
        sat_specs = []
        for p in ("low", "medium"):
            sat_specs.extend([
                (f"sat_gfx_to_async_{p}", "pair",
                 dict(prod_mode="dx12-gfx", prod_workload="gfx_draw", prod_chunks=4, prod_depth=2,
                      cons_api="vk", cons_queue="vk-async", cons_priority=p, cons_work="small_compute", cons_saturated=True),
                 "idle_prod_dx12_gfx_draw", f"idle_sat_vk_async_{p}"),
                (f"sat_async_to_gfx_{p}", "pair",
                 dict(prod_mode="vk-async", prod_priority=p, prod_workload="matched_cs", prod_chunks=4, prod_depth=2,
                      cons_api="dx12", cons_queue="direct", cons_priority="normal", cons_work="small_compute", cons_saturated=True),
                 f"idle_prod_vk_async_{p}_cs", "idle_sat_dx12_gfx"),
                (f"sat_cs_to_async_{p}", "pair",
                 dict(prod_mode="dx12-compute", prod_workload="matched_cs", prod_chunks=4, prod_depth=2,
                      cons_api="vk", cons_queue="vk-async", cons_priority=p, cons_work="small_compute", cons_saturated=True),
                 "idle_prod_dx12_compute_cs", f"idle_sat_vk_async_{p}"),
                (f"sat_async_to_cs_{p}", "pair",
                 dict(prod_mode="vk-async", prod_priority=p, prod_workload="matched_cs", prod_chunks=4, prod_depth=2,
                      cons_api="dx12", cons_queue="compute", cons_priority="normal", cons_work="small_compute", cons_saturated=True),
                 f"idle_prod_vk_async_{p}_cs", "idle_sat_dx12_compute"),
            ])
        emit_mirrored("saturated", sat_specs, rounds=2)

        # 7. Chunk / depth sweep
        cd_specs = []
        for ch, dp in ((1, 1), (4, 1), (4, 2), (16, 2)):
            for p in ("low", "medium"):
                cd_specs.extend([
                    (f"cd_c{ch}_d{dp}_gfx_to_async_{p}", "pair",
                     dict(prod_mode="dx12-gfx", prod_workload="gfx_draw", prod_chunks=ch, prod_depth=dp,
                          cons_api="vk", cons_queue="vk-async", cons_priority=p, cons_work="small_compute"),
                     "idle_prod_dx12_gfx_draw", f"idle_cons_vk-async_{p}"),
                    (f"cd_c{ch}_d{dp}_async_to_gfx_{p}", "pair",
                     dict(prod_mode="vk-async", prod_priority=p, prod_workload="matched_cs", prod_chunks=ch, prod_depth=dp,
                          cons_api="dx12", cons_queue="direct", cons_priority="normal", cons_work="small_compute"),
                     f"idle_prod_vk_async_{p}_cs", "idle_cons_dx12_gfx"),
                ])
        emit_mirrored("chunks_depth", cd_specs, rounds=2)

        # 8. 6-round 2-session confirmation on critical pairs + vk-gfx control
        conf_specs = []
        for p in ("low", "medium"):
            conf_specs.extend([
                (f"conf_gfx_to_async_{p}", "pair",
                 dict(prod_mode="dx12-gfx", prod_workload="gfx_draw", prod_chunks=4, prod_depth=2,
                      cons_api="vk", cons_queue="vk-async", cons_priority=p, cons_work="small_compute"),
                 "idle_prod_dx12_gfx_draw", f"idle_cons_vk-async_{p}"),
                (f"conf_async_to_gfx_{p}", "pair",
                 dict(prod_mode="vk-async", prod_priority=p, prod_workload="matched_cs", prod_chunks=4, prod_depth=2,
                      cons_api="dx12", cons_queue="direct", cons_priority="normal", cons_work="small_compute"),
                 f"idle_prod_vk_async_{p}_cs", "idle_cons_dx12_gfx"),
                (f"conf_cs_to_async_{p}", "pair",
                 dict(prod_mode="dx12-compute", prod_workload="matched_cs", prod_chunks=4, prod_depth=2,
                      cons_api="vk", cons_queue="vk-async", cons_priority=p, cons_work="small_compute"),
                 "idle_prod_dx12_compute_cs", f"idle_cons_vk-async_{p}"),
                (f"conf_async_to_cs_{p}", "pair",
                 dict(prod_mode="vk-async", prod_priority=p, prod_workload="matched_cs", prod_chunks=4, prod_depth=2,
                      cons_api="dx12", cons_queue="compute", cons_priority="normal", cons_work="small_compute"),
                 f"idle_prod_vk_async_{p}_cs", "idle_cons_dx12_compute"),
                (f"conf_gfx_to_vkgfx_{p}", "pair",
                 dict(prod_mode="dx12-gfx", prod_workload="gfx_draw", prod_chunks=4, prod_depth=2,
                      cons_api="vk", cons_queue="vk-gfx", cons_priority=p, cons_work="small_compute"),
                 "idle_prod_dx12_gfx_draw", f"idle_cons_vk-gfx_{p}"),
            ])
        emit_mirrored("confirmation", conf_specs, rounds=6, sessions=2)

    # 9. Real HexEn replay matrix (2880x1800 proxy + reconstruct)
    if mode in ("replay", "full", "resume", "dry-run") and has_replay:
        rep_specs = []
        for pname, pm, pw, ip in (
            ("gfx", "dx12-gfx", "gfx_draw", "idle_prod_dx12_gfx_draw"),
            ("cs", "dx12-compute", "matched_cs", "idle_prod_dx12_compute_cs"),
        ):
            for q, p in (("gfx", "medium"), ("gfx", "low"), ("async", "default"), ("async", "low"), ("async", "medium"), ("async", "high")):
                rep_specs.append((
                    f"rep_{pname}_both_{q}_{p}", "replay",
                    dict(prod_mode=pm, prod_workload=pw, prod_chunks=4, prod_depth=2,
                         replay_queue=q, replay_priority=p, replay_stage="both"),
                    ip, f"idle_replay_{q}_{p}_both",
                ))
            for q, p in (("gfx", "medium"), ("async", "low"), ("async", "medium")):
                rep_specs.append((
                    f"rep_{pname}_proxy_{q}_{p}", "replay",
                    dict(prod_mode=pm, prod_workload=pw, prod_chunks=4, prod_depth=2,
                         replay_queue=q, replay_priority=p, replay_stage="proxy"),
                    ip, f"idle_replay_{q}_{p}_proxy",
                ))
            rep_specs.append((
                f"rep_{pname}_dx12_hybrid", "pair",
                dict(prod_mode=pm, prod_workload=pw, prod_chunks=4, prod_depth=2,
                     cons_api="dx12", cons_queue="direct", cons_priority="normal", cons_work="hybrid_draw"),
                ip, "idle_cons_dx12_hybrid_draw",
            ))
        emit_mirrored("replay", rep_specs, rounds=2)

    return plan


def _agg_lpac_arms(trials: list[dict], idle_map: dict[str, dict]) -> dict[str, dict]:
    by_label: dict[str, list[dict]] = {}
    for t in trials:
        by_label.setdefault(t["label"], []).append(t)
    summary = {}
    med = lambda xs: round(statistics.median(xs), 4) if xs else None
    for lbl, rows in by_label.items():
        rows_sorted = sorted(rows, key=lambda r: (r.get("session", 0), r.get("round", 0)))
        per_round = []
        svc_p50, svc_p95, svc_p99, gexec_p50, wait_p95, wait_p99 = [], [], [], [], [], []
        cons_rates, prod_rates, soc_ws, npu_ws, drifts, cdevs = [], [], [], [], [], []
        denied = any(r.get("priority_denied") or (r.get("consumer") or {}).get("priority_denied")
                     or (r.get("producer") or {}).get("priority_denied") for r in rows_sorted)
        silent_ignore = False
        timeouts = 0
        dev_lost = False
        parity_fail = False
        vk_audit = None
        req_prio = None
        sample_cmd = rows_sorted[0].get("commands") if rows_sorted else None

        for r in rows_sorted:
            c = r.get("consumer") or {}
            p = r.get("producer") or {}
            e = r.get("energy") or {}
            timeouts += int(c.get("timeouts", 0)) + int(p.get("timeouts", 0))
            dev_lost = dev_lost or bool(c.get("device_lost") or p.get("device_lost"))
            if "preflight_verified" in c and not c["preflight_verified"]:
                parity_fail = True
            if "checksum_verified" in p and not p["checksum_verified"]:
                parity_fail = True
            if int(c.get("zero_edit_identity_diffs", 0)) > 0 or int(c.get("nonfinite_count", 0)) > 0:
                parity_fail = True
            if vk_audit is None:
                vk_audit = c.get("vk_audit") or p.get("vk_audit")
            if req_prio is None:
                req_prio = c.get("requested_priority") or p.get("requested_priority")
            if "requested_priority_raw" in c and "actual_priority_raw" in c:
                if c["requested_priority_raw"] != c["actual_priority_raw"]:
                    silent_ignore = True
            if "requested_priority_raw" in p and "actual_priority_raw" in p:
                if p["requested_priority_raw"] != p["actual_priority_raw"]:
                    silent_ignore = True

            sd = c.get("observed_service_delay_ms") or {}
            ge = c.get("gpu_exec_ms") or {}
            cw = c.get("cpu_fence_wait_ms") or {}
            cr = c.get("completed_probes_per_s")
            pr = p.get("batches_per_s")
            sw = e.get("soc_mean_w")
            nw = e.get("npu_mean_w")
            if isinstance(sd.get("p50"), (int, float)):
                svc_p50.append(sd["p50"])
                svc_p95.append(sd["p95"])
                svc_p99.append(sd["p99"])
                gexec_p50.append(ge["p50"])
                wait_p95.append(cw["p95"])
                wait_p99.append(cw["p99"])
            if isinstance(cr, (int, float)):
                cons_rates.append(cr)
            if isinstance(pr, (int, float)):
                prod_rates.append(pr)
            if isinstance(sw, (int, float)):
                soc_ws.append(sw)
            if isinstance(nw, (int, float)):
                npu_ws.append(nw)
            if isinstance(c.get("clock_drift_ms"), (int, float)):
                drifts.append(c["clock_drift_ms"])
            cd_stats = c.get("calibration_max_deviation_ms") or {}
            if isinstance(cd_stats.get("p95"), (int, float)):
                cdevs.append(cd_stats["p95"])
            per_round.append({
                "round": r.get("round", 0),
                "session": r.get("session", 0),
                "service_delay_p95_ms": sd.get("p95"),
                "service_delay_p99_ms": sd.get("p99"),
                "completed_probes_per_s": cr,
                "producer_batches_s": pr,
                "soc_mean_w": sw,
            })

        cr_med = med(cons_rates)
        pr_med = med(prod_rates)
        sw_med = med(soc_ws)
        ip_key = rows_sorted[0].get("idle_prod")
        ic_key = rows_sorted[0].get("idle_cons")
        ip_rate = (idle_map.get(ip_key) or {}).get("producer_batches_s") if ip_key else None
        ic_rate = (idle_map.get(ic_key) or {}).get("completed_probes_per_s") if ic_key else None
        prod_ret = round(100.0 * pr_med / ip_rate, 2) if (pr_med and ip_rate) else None
        cons_ret = round(100.0 * cr_med / ic_rate, 2) if (cr_med and ic_rate) else None
        j_per_probe = round(sw_med / cr_med, 4) if (sw_med and cr_med and cr_med > 0) else None
        summary[lbl] = {
            "section": rows_sorted[0].get("section"),
            "rounds": len(rows_sorted),
            "requested_priority": req_prio,
            "priority_denied": denied,
            "priority_silent_ignore": silent_ignore,
            "timeouts": timeouts,
            "device_lost": dev_lost,
            "parity_failed": parity_fail,
            "vk_audit": vk_audit,
            "service_delay_p50_ms": med(svc_p50),
            "service_delay_p95_ms": med(svc_p95),
            "service_delay_p99_ms": med(svc_p99),
            "gpu_exec_p50_ms": med(gexec_p50),
            "fence_wait_p95_ms": med(wait_p95),
            "fence_wait_p99_ms": med(wait_p99),
            "completed_probes_per_s": cr_med,
            "producer_batches_s": pr_med,
            "consumer_idle_retention_pct": cons_ret,
            "producer_idle_retention_pct": prod_ret,
            "soc_mean_w": sw_med,
            "npu_mean_w": med(npu_ws),
            "soc_joules_per_probe": j_per_probe,
            "clock_drift_ms": med(drifts),
            "calibration_max_dev_p95_ms": med(cdevs),
            "per_round": per_round,
            "commands": sample_cmd,
            "installable": False,
        }
    return summary


def _compare_lpac_pair(cand: dict, base: dict, cand_key: str, base_key: str) -> dict:
    bp95, cp95 = base.get("service_delay_p95_ms"), cand.get("service_delay_p95_ms")
    bp99, cp99 = base.get("service_delay_p99_ms"), cand.get("service_delay_p99_ms")
    red_pct = round((1.0 - cp95 / bp95) * 100.0, 2) if (bp95 and cp95 is not None and bp95 > 0) else None
    diff_ms = round(cp95 - bp95, 4) if (bp95 is not None and cp95 is not None) else None

    b_rnd = {(r["session"], r["round"]): r["service_delay_p95_ms"] for r in base.get("per_round", [])}
    c_rnd = {(r["session"], r["round"]): r["service_delay_p95_ms"] for r in cand.get("per_round", [])}
    common_keys = sorted(set(b_rnd) & set(c_rnd))
    round_diffs, round_reds = [], []
    for k in common_keys:
        bv, cv = b_rnd[k], c_rnd[k]
        if isinstance(bv, (int, float)) and isinstance(cv, (int, float)) and bv > 0:
            round_diffs.append(round(cv - bv, 4))
            round_reds.append(round((1.0 - cv / bv) * 100.0, 2))
    ci95 = None
    if len(round_diffs) >= 2:
        mean_d = statistics.mean(round_diffs)
        sd_d = statistics.stdev(round_diffs)
        half = _t95_crit(len(round_diffs) - 1) * sd_d / math.sqrt(len(round_diffs))
        ci95 = [round(mean_d - half, 4), round(mean_d + half, 4)]

    b_cr, c_cr = base.get("completed_probes_per_s"), cand.get("completed_probes_per_s")
    b_pr, c_pr = base.get("producer_batches_s"), cand.get("producer_batches_s")
    return {
        "cand_key": cand_key,
        "base_key": base_key,
        "cand_priority": cand.get("requested_priority"),
        "base_priority": base.get("requested_priority"),
        "rounds": len(common_keys),
        "base_p95_ms": bp95,
        "cand_p95_ms": cp95,
        "p95_diff_ms": diff_ms,
        "p95_reduction_pct": red_pct,
        "base_p99_ms": bp99,
        "cand_p99_ms": cp99,
        "round_diffs_ms": round_diffs,
        "round_reduction_pcts": round_reds,
        "ci95_diff_ms": ci95,
        "consumer_throughput_retention_pct": cand.get("consumer_idle_retention_pct"),
        "producer_throughput_retention_pct": cand.get("producer_idle_retention_pct"),
        "consumer_vs_ctrl_ratio": round(c_cr / b_cr, 4) if (b_cr and c_cr) else None,
        "producer_vs_ctrl_ratio": round(c_pr / b_pr, 4) if (b_pr and c_pr) else None,
        "base_soc_w": base.get("soc_mean_w"),
        "cand_soc_w": cand.get("soc_mean_w"),
        "base_j_per_probe": base.get("soc_joules_per_probe"),
        "cand_j_per_probe": cand.get("soc_joules_per_probe"),
        "priority_denied": bool(cand.get("priority_denied") or base.get("priority_denied")),
        "priority_silent_ignore": bool(cand.get("priority_silent_ignore") or base.get("priority_silent_ignore")),
        "timeouts": int(cand.get("timeouts", 0)) + int(base.get("timeouts", 0)),
        "device_lost": bool(cand.get("device_lost") or base.get("device_lost")),
        "parity_failed": bool(cand.get("parity_failed") or base.get("parity_failed")),
    }


def _build_lpac_comparisons(summary: dict[str, dict]) -> dict[str, dict]:
    comps: dict[str, dict] = {}
    # Use confirmation 6-round arms for primary critical verdicts when available
    for name, ck, bk in (
        ("crit_gfx_to_async_low_vs_med", "conf_gfx_to_async_low", "conf_gfx_to_async_medium"),
        ("crit_async_to_gfx_low_vs_med", "conf_async_to_gfx_low", "conf_async_to_gfx_medium"),
        ("crit_cs_to_async_low_vs_med", "conf_cs_to_async_low", "conf_cs_to_async_medium"),
        ("crit_async_to_cs_low_vs_med", "conf_async_to_cs_low", "conf_async_to_cs_medium"),
        ("ctrl_gfx_to_vkgfx_low_vs_med", "conf_gfx_to_vkgfx_low", "conf_gfx_to_vkgfx_medium"),
    ):
        scr_c = ck.replace("conf_", "scr_")
        scr_b = bk.replace("conf_", "scr_")
        use_c, use_b = (ck, bk) if (ck in summary and bk in summary) else (scr_c, scr_b)
        if use_c in summary and use_b in summary:
            comps[name] = _compare_lpac_pair(summary[use_c], summary[use_b], use_c, use_b)

    for k in sorted(summary):
        if k.endswith("_medium") or k.endswith("_both_async_medium") or k.endswith("_proxy_async_medium") or k.endswith("_both_gfx_medium") or k.endswith("_proxy_gfx_medium"):
            continue
        for suf_b, tag in (("default", "default_vs_med"), ("low", "low_vs_med"), ("high", "high_vs_med")):
            if k.endswith(f"_{suf_b}") and not k.startswith("idle_") and not k.startswith("aa_"):
                bk = k[: -len(suf_b)] + "medium"
                if bk in summary:
                    comps[f"{k}__{tag}"] = _compare_lpac_pair(summary[k], summary[bk], k, bk)
        # Replay DX12 comparison
        if k.startswith("rep_") and "_dx12_hybrid" not in k and ("_both_" in k):
            pname = k.split("_")[1]
            dx_k = f"rep_{pname}_dx12_hybrid"
            if dx_k in summary:
                comps[f"{k}__vs_dx12"] = _compare_lpac_pair(summary[k], summary[dx_k], k, dx_k)
    return comps


def _run_trace_cohort(run_dir: Path, prod_exe: Path, cons_exe: Path, seconds: float) -> dict:
    from scripts.collect_scheduler import gpuview_etl, gpuview_etl_plan, is_elevated, lpac_gpu
    from scripts.dx12_packets import correlate_lpac_pair

    trace_dir = run_dir / "trace"
    trace_dir.mkdir(parents=True, exist_ok=True)
    etl_path = trace_dir / "lpac_gpuview.etl"
    etl_plan = gpuview_etl_plan(etl_path)
    elevated = is_elevated()

    specs = [
        ("tr_gfx_to_async_low", dict(prod_mode="dx12-gfx", prod_workload="gfx_draw", prod_chunks=4, prod_depth=2,
                                     cons_api="vk", cons_queue="vk-async", cons_priority="low", cons_work="small_compute")),
        ("tr_gfx_to_async_med", dict(prod_mode="dx12-gfx", prod_workload="gfx_draw", prod_chunks=4, prod_depth=2,
                                     cons_api="vk", cons_queue="vk-async", cons_priority="medium", cons_work="small_compute")),
        ("tr_async_to_gfx_low", dict(prod_mode="vk-async", prod_priority="low", prod_workload="matched_cs", prod_chunks=4, prod_depth=2,
                                     cons_api="dx12", cons_queue="direct", cons_priority="normal", cons_work="small_compute")),
        ("tr_async_to_gfx_med", dict(prod_mode="vk-async", prod_priority="medium", prod_workload="matched_cs", prod_chunks=4, prod_depth=2,
                                     cons_api="dx12", cons_queue="direct", cons_priority="normal", cons_work="small_compute")),
        ("tr_cs_to_async_low", dict(prod_mode="dx12-compute", prod_workload="matched_cs", prod_chunks=4, prod_depth=2,
                                    cons_api="vk", cons_queue="vk-async", cons_priority="low", cons_work="small_compute")),
        ("tr_cs_to_async_med", dict(prod_mode="dx12-compute", prod_workload="matched_cs", prod_chunks=4, prod_depth=2,
                                    cons_api="vk", cons_queue="vk-async", cons_priority="medium", cons_work="small_compute")),
        ("tr_gfx_to_cs_ctrl", dict(prod_mode="dx12-gfx", prod_workload="gfx_draw", prod_chunks=4, prod_depth=2,
                                   cons_api="dx12", cons_queue="compute", cons_priority="normal", cons_work="small_compute")),
        ("tr_cs_to_gfx_ctrl", dict(prod_mode="dx12-compute", prod_workload="matched_cs", prod_chunks=4, prod_depth=2,
                                   cons_api="dx12", cons_queue="direct", cons_priority="normal", cons_work="small_compute")),
    ]

    arms_out = {}
    etw_any = False
    for idx, (tag, kw) in enumerate(specs):
        untraced = run_pair(prod_exe, cons_exe, seconds=seconds, seed=800 + idx, work_dir=trace_dir,
                            tag=f"untraced_{tag}", **kw)
        p_csv = trace_dir / f"{tag}.producer.csv"
        c_csv = trace_dir / f"{tag}.consumer.csv"
        etw_csv = trace_dir / f"{tag}.etw.csv"
        etw_err = None
        if elevated:
            # Start producer cleanly, read PIDs, attach ETW & WPR ETL (first arm only for WPR)
            ready_file = trace_dir / f"traced_{tag}.ready"
            prod_json = trace_dir / f"traced_{tag}.producer.json"
            ready_file.unlink(missing_ok=True)
            prod_cmd = [
                str(prod_exe), "--mode", kw["prod_mode"], "--priority", kw.get("prod_priority", "default"),
                "--workload", kw["prod_workload"], "--chunks", str(kw["prod_chunks"]), "--depth", str(kw["prod_depth"]),
                "--duty", "100.0", "--seconds", f"{seconds + 1.5:.2f}",
                "--ready-file", str(ready_file), "--out", str(prod_json), "--trace-csv", str(p_csv),
            ]
            with subprocess.Popen(prod_cmd, cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True) as proc:
                while not ready_file.is_file() and proc.poll() is None:
                    time.sleep(0.03)
                prod_pid = proc.pid
                with lpac_gpu(etw_csv, prod_pid, 0, elevate=False):
                    cons_res = run_pair(prod_exe, cons_exe, prod_mode=None, cons_api=kw["cons_api"],
                                        cons_queue=kw["cons_queue"], cons_priority=kw["cons_priority"],
                                        cons_work=kw["cons_work"], cons_csv=c_csv, seconds=seconds,
                                        seed=800 + idx, work_dir=trace_dir, tag=f"etw_{tag}")
                proc.communicate(timeout=max(20, int(seconds) + 20))
            traced = {"producer": json.loads(prod_json.read_text(encoding="utf-8")), "consumer": cons_res["consumer"]}
            etw_any = True
        else:
            traced = run_pair(prod_exe, cons_exe, prod_trace_csv=p_csv, cons_csv=c_csv,
                              seconds=seconds, seed=800 + idx, work_dir=trace_dir, tag=f"traced_{tag}", **kw)
            etw_err = etl_plan["reason"]

        cons_d = traced.get("consumer") or {}
        prod_d = traced.get("producer") or {}
        corr = correlate_lpac_pair(
            etw_csv if (etw_any and etw_csv.is_file()) else None,
            p_csv, c_csv, int(prod_d.get("pid", 0)), int(cons_d.get("pid", 0)),
            int(cons_d.get("hz", 10000000)), trace_info={"reason": etw_err},
        )
        untr_p95 = ((untraced.get("consumer") or {}).get("observed_service_delay_ms") or {}).get("p95")
        tr_p95 = (cons_d.get("observed_service_delay_ms") or {}).get("p95")
        arms_out[tag] = {
            "untraced_p95_ms": untr_p95,
            "traced_p95_ms": tr_p95,
            "trace_overhead_ms": round(tr_p95 - untr_p95, 4) if (untr_p95 is not None and tr_p95 is not None) else None,
            "producer_pid": prod_d.get("pid"),
            "consumer_pid": cons_d.get("pid"),
            "clock_drift_ms": cons_d.get("clock_drift_ms"),
            "calibration_max_dev_p95_ms": (cons_d.get("calibration_max_deviation_ms") or {}).get("p95"),
            "producer_csv": str(p_csv.relative_to(ROOT)),
            "consumer_csv": str(c_csv.relative_to(ROOT)),
            "correlation": corr,
        }

    # Optional elevated single WPR ETL capture instructions / execution
    wpr_res = dict(etl_plan)
    if elevated and specs:
        try:
            with gpuview_etl(etl_path) as wp:
                run_pair(prod_exe, cons_exe, seconds=1.2, seed=899, work_dir=trace_dir, tag="wpr_arm", **specs[0][1])
                wpr_res = dict(wp)
        except Exception as exc:
            wpr_res["error"] = str(exc)

    return {
        "etw_available": etw_any,
        "elevated": elevated,
        "attribution_status": "correlated" if etw_any else f"unresolved_{etl_plan['reason']}",
        "gpuview_etl": wpr_res,
        "elevated_trace_command": (
            'Start-Process powershell -Verb RunAs -ArgumentList '
            f'"-NoProfile -ExecutionPolicy Bypass -Command Set-Location \'{ROOT}\'; '
            '.\\.venv\\Scripts\\python.exe -B -m scripts.tune_pipeline --gpu-sched-lab lpac --lpac-mode trace"'
        ),
        "arms": arms_out,
    }


def _render_lpac_markdown(study: dict, cached: dict) -> str:
    lines = [
        "# HexEn Vulkan LPAC Investigation Comparison",
        "",
        f"- Commit: `{study.get('commit', 'unknown')}`",
        f"- Platform: `{json.dumps(study.get('platform'))}`",
        f"- Native ICD: `{(study.get('vk_icd_info') or {}).get('device_name')}` "
        f"(driver `{(study.get('vk_icd_info') or {}).get('driver_info')}` / `{(study.get('vk_icd_info') or {}).get('api_decoded')}`)",
        f"- Routing verdict (behavioral): **`{cached.get('routing_verdict')}`**",
        f"- ETW status: `{cached.get('etw_status')}` · Cohort: `{(cached.get('scope') or {}).get('trace_cohort')}` · "
        f"Installable: `{cached.get('installable')}`",
        f"- Synthetic shortlist (>=5% beyond A/A band {cached.get('aa_band_pct')}% in both orders, >=95% both-sides retention): "
        f"`{', '.join(cached.get('shortlist') or []) or 'none'}`",
        "",
        "## Critical Reciprocal LOW vs MEDIUM Summary",
        "",
        "| Pair | Base MED p95 (ms) | Cand LOW p95 (ms) | Delta (ms) | Reduction (%) | Per-round (%) | 95% CI (ms) | Cons Ret (%) | Prod Ret (%) | Disposition |",
        "|---|---:|---:|---:|---:|---|---|---:|---:|---|",
    ]
    comps = study.get("comparisons") or {}
    disps = cached.get("dispositions") or {}
    for k in ("crit_gfx_to_async_low_vs_med", "crit_async_to_gfx_low_vs_med",
              "crit_cs_to_async_low_vs_med", "crit_async_to_cs_low_vs_med",
              "ctrl_gfx_to_vkgfx_low_vs_med"):
        c = comps.get(k)
        if not c:
            continue
        d = disps.get(k) or {}
        ci = c.get("ci95_diff_ms")
        ci_s = f"[{ci[0]}, {ci[1]}]" if ci else "-"
        rr_s = ", ".join(str(x) for x in c.get("round_reduction_pcts", []))
        lines.append(
            f"| `{k}` | {c.get('base_p95_ms')} | {c.get('cand_p95_ms')} | {c.get('p95_diff_ms')} | "
            f"{c.get('p95_reduction_pct')} | `{rr_s}` | {ci_s} | "
            f"{c.get('consumer_throughput_retention_pct')} | {c.get('producer_throughput_retention_pct')} | "
            f"`{d.get('disposition', '-')}` |"
        )
    lines.extend(["", "## All Section Comparisons", "", "| Key | Base p95 | Cand p95 | Reduction % | Cons Ret % | Prod Ret % | SoC W (B/C) | Disposition |",
                  "|---|---:|---:|---:|---:|---:|---|---|"])
    for k, c in sorted(comps.items()):
        if k.startswith("crit_") or k.startswith("ctrl_"):
            continue
        d = disps.get(k) or {}
        sw_s = f"{c.get('base_soc_w')} / {c.get('cand_soc_w')}"
        lines.append(
            f"| `{k}` | {c.get('base_p95_ms')} | {c.get('cand_p95_ms')} | {c.get('p95_reduction_pct')} | "
            f"{c.get('consumer_throughput_retention_pct')} | {c.get('producer_throughput_retention_pct')} | "
            f"{sw_s} | `{d.get('disposition', '-')}` |"
        )
    return "\n".join(lines) + "\n"


def _write_lpac_outputs(run_dir: Path, study: dict) -> dict:
    summary = study["summary"]
    comps = _build_lpac_comparisons(summary)
    study["comparisons"] = comps
    (run_dir / "lpac_study.json").write_text(json.dumps(study, indent=2) + "\n", encoding="utf-8")
    matrix = {
        "schema": 1,
        "platform": study["platform"],
        "vk_icd_info": study.get("vk_icd_info"),
        "aa_control": study.get("aa_control"),
        "r19_reproduction": study.get("r19_reproduction"),
        "comparisons": comps,
        "replay_summary": study.get("replay_summary"),
        "trace": study.get("trace"),
        "installable": False,
    }
    (run_dir / "interference_matrix.json").write_text(json.dumps(matrix, indent=2) + "\n", encoding="utf-8")
    cached = cache(run_dir)
    md = _render_lpac_markdown(study, cached)
    (run_dir / "comparison.md").write_text(md, encoding="utf-8")
    return cached


def run_lpac_cli(mode: str, *, vk_inc: Path | None, lpac_dir: Path | None, seconds: float | None) -> int:
    sec = seconds if seconds is not None else (1.5 if mode in ("full", "resume") else 1.4)
    if mode == "explain":
        target_dir = lpac_dir
        if target_dir is None:
            cands = sorted(HOME.glob("lpac_*"), key=lambda p: p.stat().st_mtime, reverse=True)
            for p in cands:
                if (p / "lpac_study.json").is_file():
                    target_dir = p
                    break
        if target_dir is None or not (target_dir / "lpac_study.json").is_file():
            raise FileNotFoundError("No lpac_study.json found; run --lpac quick or --lpac full first")
        cached = cache(target_dir)
        print((target_dir / "comparison.md").read_text(encoding="utf-8") if (target_dir / "comparison.md").is_file()
              else json.dumps(cached, indent=2), flush=True)
        return 0

    if mode == "resume":
        if lpac_dir is None:
            cands = sorted(HOME.glob("lpac_*"), key=lambda p: p.stat().st_mtime, reverse=True)
            for p in cands:
                if (p / "manifest.json").is_file():
                    lpac_dir = p
                    break
        if lpac_dir is None or not (lpac_dir / "manifest.json").is_file():
            raise FileNotFoundError("No resumable manifest.json found; pass --lpac-dir")
        run_dir = lpac_dir.resolve()
        manifest = json.loads((run_dir / "manifest.json").read_text(encoding="utf-8"))
        plan = manifest["plan"]
        sec = float(manifest.get("seconds", sec))
        orig_mode = manifest.get("orig_mode", "full")
        prod_exe = run_dir / "preempt_producer.exe"
        cons_exe = run_dir / "preempt_consumer.exe"
        replay_exe = run_dir / "vulkan_hybrid_replay.exe"
        use_vk = bool(manifest.get("use_vk"))
        has_replay = replay_exe.is_file()
        if not prod_exe.is_file() or not cons_exe.is_file():
            prod_exe, cons_exe, use_vk = build_binaries(run_dir, vk_inc)
            replay_exe = build_hybrid_replay(run_dir, vk_inc) if use_vk else None
            has_replay = bool(replay_exe)
    else:
        run_dir = HOME / f"lpac_{time.time_ns()}"
        run_dir.mkdir(parents=True)
        (run_dir / "raw").mkdir(exist_ok=True)
        prod_exe, cons_exe, use_vk = build_binaries(run_dir, vk_inc)
        replay_exe = build_hybrid_replay(run_dir, vk_inc) if (use_vk and mode in ("dry-run", "full", "replay")) else None
        has_replay = bool(replay_exe)
        orig_mode = mode
        plan = [] if mode == "trace" else _lpac_build_plan(mode, has_vk=use_vk, has_replay=has_replay)

    platform = platform_key()
    manifest_data = {
        "schema": 1,
        "mode": mode,
        "orig_mode": orig_mode,
        "commit": _git_commit_short(),
        "platform": platform,
        "use_vk": use_vk,
        "has_replay": has_replay,
        "seconds": sec,
        "binaries": {
            "producer_sha256": _sha256_file(prod_exe),
            "consumer_sha256": _sha256_file(cons_exe),
            "hybrid_replay_sha256": _sha256_file(replay_exe) if replay_exe else "",
        },
        "shader_hashes": _lpac_shader_hashes(run_dir),
        "plan": plan,
    }
    (run_dir / "manifest.json").write_text(json.dumps(manifest_data, indent=2) + "\n", encoding="utf-8")

    if mode == "dry-run":
        print(f"RUN_DIR={run_dir.relative_to(ROOT)}", flush=True)
        print(f"USE_VK={use_vk} HAS_REPLAY={has_replay} PLANNED_ARMS={len(plan)}", flush=True)
        print(json.dumps({"binaries": manifest_data["binaries"], "shader_hashes": manifest_data["shader_hashes"],
                          "sections": sorted({a['section'] for a in plan})}, indent=2), flush=True)
        return 0

    if mode == "trace":
        tr_res = _run_trace_cohort(run_dir, prod_exe, cons_exe, sec)
        first_c = next(iter(tr_res["arms"].values()), {})
        study = {
            "schema": 1, "scope": "LPAC trace & ETW cohort", "installable": False, "synthetic_only": True,
            "commit": manifest_data["commit"], "platform": platform, "use_vk": use_vk,
            "vk_icd_info": None, "binaries": manifest_data["binaries"], "shader_hashes": manifest_data["shader_hashes"],
            "priorities_tested": ["low", "medium"], "workloads": ["gfx_draw", "matched_cs", "small_compute"],
            "chunk_depth_grid": [[4, 2]], "summary": {}, "comparisons": {},
            "trace": tr_res, "r19_reproduction": {}, "aa_control": {}, "replay_summary": {},
        }
        # Populate ICD info from untraced run if available
        u0 = run_dir / "trace" / "traced_tr_gfx_to_async_low.ready"
        (run_dir / "trace" / "trace_summary.json").write_text(json.dumps(tr_res, indent=2) + "\n", encoding="utf-8")
        # Extract vk_icd_info from one quick Vk audit probe JSON
        p_out = run_dir / "trace" / "untraced_tr_gfx_to_async_low.producer.json"
        if (run_dir / "trace").is_dir():
            for jf in (run_dir / "trace").glob("*tr_async_to_gfx_low.producer.json"):
                d = json.loads(jf.read_text(encoding="utf-8"))
                if (d.get("vk_audit") or {}).get("icd"):
                    study["vk_icd_info"] = d["vk_audit"]["icd"]
                    study["vk_family_audit"] = {
                        "async_family": d["vk_audit"].get("selected_family"),
                        "async_flags": d["vk_audit"].get("selected_flags"),
                        "exact_compute_transfer_no_gfx": d["vk_audit"].get("exact_compute_transfer_no_gfx"),
                    }
                    break
        cached = _write_lpac_outputs(run_dir, study)
        print(f"RUN_DIR={run_dir.relative_to(ROOT)}", flush=True)
        print(f"SOC_KEY={cached['key']}", flush=True)
        print(f"ETW_STATUS={cached['etw_status']} ATTRIBUTION={tr_res['attribution_status']}", flush=True)
        return 0

    from scripts.benchmark_sustained_session import TelemetrySampler
    sampler = TelemetrySampler(interval_s=0.45)
    sampler.start()
    sampler.wait_for_first_sample(timeout_s=8.0)

    raw_results: list[dict] = []
    prev_session = 0
    try:
        for i, item in enumerate(plan):
            arm_file = run_dir / "raw" / f"{item['arm_id']}.json"
            if arm_file.is_file():
                rec = json.loads(arm_file.read_text(encoding="utf-8"))
                raw_results.append(rec)
                continue
            if item["session"] > prev_session:
                time.sleep(3.0)
                prev_session = item["session"]
            if item["kind"] == "prod_idle":
                res = _run_producer_idle(prod_exe, seconds=sec, sampler=sampler, work_dir=run_dir,
                                         tag=item["arm_id"], **item["kw"])
            elif item["kind"] == "replay":
                res = run_pair(prod_exe, cons_exe, replay_exe=replay_exe, seconds=sec,
                               seed=500 + i, sampler=sampler, work_dir=run_dir, tag=item["arm_id"], **item["kw"])
            else:
                res = run_pair(prod_exe, cons_exe, seconds=sec, seed=500 + i,
                               sampler=sampler, work_dir=run_dir, tag=item["arm_id"], **item["kw"])
            rec = {**res, "arm_id": item["arm_id"], "section": item["section"], "round": item["round"],
                   "session": item["session"], "label": item["label"],
                   "idle_prod": item["idle_prod"], "idle_cons": item["idle_cons"]}
            arm_file.write_text(json.dumps(rec, indent=2) + "\n", encoding="utf-8")
            raw_results.append(rec)
            print(f"[{i + 1}/{len(plan)}] {item['arm_id']} p95="
                  f"{((rec.get('consumer') or {}).get('observed_service_delay_ms') or {}).get('p95')}", flush=True)
    finally:
        sampler.stop()

    if platform_key() != platform:
        raise RuntimeError("Platform power or display state changed during LPAC campaign")

    # Separate idle summary first so contention retention uses true uncontended baselines
    idle_rows = [r for r in raw_results if r["section"] == "idle"]
    idle_stats = _agg_lpac_arms(idle_rows, {})
    summary = _agg_lpac_arms(raw_results, idle_stats)

    aa_a = (summary.get("aa_arm_a") or {}).get("service_delay_p95_ms")
    aa_b = (summary.get("aa_arm_b") or {}).get("service_delay_p95_ms")
    aa_delta_pct = round(abs(aa_b - aa_a) / aa_a * 100.0, 2) if (aa_a and aa_b is not None and aa_a > 0) else 0.0

    r19_dx = (summary.get("r19_dx12_compute_normal_marker") or {}).get("service_delay_p95_ms")
    r19_vk = (summary.get("r19_vk_async_medium_marker") or {}).get("service_delay_p95_ms")
    r19_repro = {
        "dx12_compute_normal_marker_p95_ms": r19_dx,
        "dx12_historical_ref_ms": 0.19,
        "vk_async_medium_marker_p95_ms": r19_vk,
        "vk_historical_ref_ms": [9.0, 11.0],
        "reproduced_fast_dx12_compute": bool(isinstance(r19_dx, (int, float)) and r19_dx < 1.0),
    }

    vk_icd_info = None
    vk_fam_audit: dict = {}
    for r in raw_results:
        for side in (r.get("consumer") or {}, r.get("producer") or {}):
            va = side.get("vk_audit") or {}
            if not vk_icd_info and va.get("icd"):
                vk_icd_info = va["icd"]
            if va.get("want_compute_only") and "async_family" not in vk_fam_audit:
                vk_fam_audit["async_family"] = va.get("selected_family")
                vk_fam_audit["async_flags"] = va.get("selected_flags")
                vk_fam_audit["exact_compute_transfer_no_gfx"] = va.get("exact_compute_transfer_no_gfx")

    study = {
        "schema": 1,
        "scope": "Synthetic offscreen Vulkan LPAC investigation (never installable into Auto)",
        "installable": False,
        "synthetic_only": True,
        "commit": manifest_data["commit"],
        "platform": platform,
        "use_vk": use_vk,
        "vk_icd_info": vk_icd_info,
        "vk_family_audit": vk_fam_audit,
        "seconds": sec,
        "binaries": manifest_data["binaries"],
        "shader_hashes": manifest_data["shader_hashes"],
        "priorities_tested": sorted({str(v.get("requested_priority")) for v in summary.values() if v.get("requested_priority")}),
        "workloads": ["small_compute", "gfx_draw", "matched_cs", "bandwidth", "copy", "hybrid_replay"],
        "chunk_depth_grid": [[1, 1], [4, 1], [4, 2], [16, 2]],
        "r19_reproduction": r19_repro,
        "aa_control": {"aa_arm_a_p95_ms": aa_a, "aa_arm_b_p95_ms": aa_b, "max_abs_delta_pct": aa_delta_pct},
        "replay_summary": {k: v for k, v in summary.items() if k.startswith("rep_") or k.startswith("idle_replay_")},
        "trace": {"etw_available": False, "attribution_status": "not_captured_in_this_run"},
        "summary": summary,
    }
    cached = _write_lpac_outputs(run_dir, study)
    print(f"RUN_DIR={run_dir.relative_to(ROOT)}", flush=True)
    print(f"SOC_KEY={cached['key']}", flush=True)
    print(f"ROUTING_VERDICT={cached['routing_verdict']} SHORTLIST={cached['shortlist']} INSTALLABLE={cached['installable']}", flush=True)
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--vulkan-include", type=Path, default=None)
    parser.add_argument("--auto-vulkan", action="store_true")
    parser.add_argument("--seconds", type=float, default=None)
    parser.add_argument("--rounds", type=int, default=2)
    parser.add_argument("--smoke", action="store_true")
    parser.add_argument("--lpac", choices=["dry-run", "quick", "full", "resume", "trace", "replay", "explain"],
                        default=None, help="Run or inspect the Vulkan LPAC scheduling investigation")
    parser.add_argument("--lpac-dir", type=Path, default=None,
                        help="Existing LPAC directory for --lpac resume or --lpac explain")
    args = parser.parse_args()

    vk_inc = args.vulkan_include.resolve() if args.vulkan_include else (discover_vulkan_include() if args.auto_vulkan else None)
    if args.lpac is not None:
        return run_lpac_cli(args.lpac, vk_inc=vk_inc, lpac_dir=args.lpac_dir, seconds=args.seconds)
    args.seconds = 3.0 if args.seconds is None else args.seconds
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
