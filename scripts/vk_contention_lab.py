"""Pure-Vulkan contention probes: VK_EXT_host_image_copy readback & Dozen Family 1 WDDM Node 4 diagnostic."""
from __future__ import annotations

import argparse
import ctypes as ct
import json
import statistics
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from scripts.graphics_lab import discover_vulkan_include
from scripts.preempt_lab import _sample_window_energy, build_binaries, run_pair
from scripts import run_universal_overlay as overlay
from scripts.soc_scope import cache, platform_key

HOME = ROOT / "results" / "scheduling"


def build_host_read_probe(out_dir: Path, vk_include: Path) -> Path:
    exe = out_dir / "vulkan_host_read_probe.exe"
    subprocess.run(
        [
            str(overlay.COMPILER),
            "-std=c++17",
            "-march=armv8.6-a+fp16+dotprod+i8mm",
            "-O2",
            "-ffp-contract=off",
            "-static",
            "-D_WIN32_WINNT=0x0A00",
            "-Inative",
            "-Inative/third_party",
            f"-I{vk_include}",
            str(ROOT / "native" / "vulkan_host_read_probe.cpp"),
            "-o",
            str(exe),
            "-ld3d11",
            "-ldxgi",
        ],
        cwd=ROOT,
        check=True,
        timeout=180,
    )
    return exe


class _PdhItem(ct.Structure):
    _fields_ = [("instance", ct.c_wchar_p), ("status", ct.c_ulong), ("ticks", ct.c_longlong)]


def _sample_pdh(pdh, query, counter, pid: int) -> dict[str, int]:
    if pdh.PdhCollectQueryData(query):
        return {}
    size, count = ct.c_ulong(), ct.c_ulong()
    pdh.PdhGetFormattedCounterArrayW(counter, 0x400, ct.byref(size), ct.byref(count), None)
    if not size.value:
        return {}
    buf = ct.create_string_buffer(size.value)
    if pdh.PdhGetFormattedCounterArrayW(counter, 0x400, ct.byref(size), ct.byref(count), buf):
        return {}
    rows = ct.cast(buf, ct.POINTER(_PdhItem))
    prefix = f"pid_{pid}_"
    return {
        rows[i].instance[len(prefix):]: int(rows[i].ticks)
        for i in range(count.value)
        if rows[i].status in (0, 1) and rows[i].instance and rows[i].instance.startswith(prefix)
    }


def probe_pdh_engines(prod_exe: Path) -> dict[str, dict]:
    pdh = ct.WinDLL("pdh")
    query, counter = ct.c_void_p(), ct.c_void_p()
    if pdh.PdhOpenQueryW(None, 0, ct.byref(query)):
        raise RuntimeError("PdhOpenQueryW failed")
    out: dict[str, dict] = {}
    specs = [
        ("dx12-gfx", ["--mode", "dx12-gfx", "--workload", "gfx_draw", "--chunks", "4", "--depth", "2", "--seconds", "3.2"]),
        ("dx12-compute", ["--mode", "dx12-compute", "--workload", "matched_cs", "--chunks", "4", "--depth", "2", "--seconds", "3.2"]),
        ("vk-async", ["--mode", "vk-async", "--workload", "matched_cs", "--priority", "default", "--chunks", "4", "--depth", "2", "--seconds", "3.2"]),
        ("vk-dozen-async", ["--allow-dozen-diagnostic", "--mode", "vk-dozen-async", "--workload", "matched_cs", "--priority", "default", "--chunks", "4", "--depth", "2", "--seconds", "3.2"]),
    ]
    try:
        if pdh.PdhAddEnglishCounterW(query, r"\GPU Engine(*)\Running Time", 0, ct.byref(counter)):
            raise RuntimeError("PdhAddEnglishCounterW GPU Engine failed")
        for label, cmd_args in specs:
            readings: dict[str, list[int]] = {}
            with subprocess.Popen(
                [str(prod_exe), *cmd_args],
                cwd=ROOT,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                creationflags=subprocess.CREATE_NO_WINDOW,
            ) as proc:
                for _ in range(9):
                    time.sleep(0.32)
                    for k, v in _sample_pdh(pdh, query, counter, proc.pid).items():
                        readings.setdefault(k, []).append(v)
                raw, err = proc.communicate(timeout=30)
                if proc.returncode:
                    out[label] = {"error": (err or raw).decode("utf-8", errors="ignore").strip(), "installable": False}
                    continue
            text = raw.decode("utf-8", errors="ignore")
            stats = json.loads(text[text.find("{"):])
            ms = {k: round((v[-1] - v[0]) / 10000.0, 2) for k, v in readings.items() if len(v) >= 2 and v[-1] > v[0]}
            out[label] = {
                "running_ms": ms,
                "family": stats.get("family"),
                "vk_icd": (stats.get("vk_audit") or {}).get("icd", {}).get("device_name"),
                "diagnostic_dozen": bool(stats.get("diagnostic_dozen", False)),
                "installable": False,
            }
    finally:
        pdh.PdhCloseQuery(query)
    return out


def run_contended_host_read(probe_exe: Path, prod_exe: Path, out_dir: Path, iters: int) -> tuple[dict, dict]:
    idle_json = out_dir / "host_read_idle.json"
    subprocess.run(
        [str(probe_exe), "--iters", str(iters), "--warmup", "8", "--out", str(idle_json)],
        cwd=ROOT, check=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=60,
    )
    idle = json.loads(idle_json.read_text(encoding="utf-8"))

    from scripts.benchmark_sustained_session import TelemetrySampler
    sampler = TelemetrySampler(native_exe=overlay.EXE_PATH if overlay.EXE_PATH.is_file() else None)
    sampler.start()
    cont_json = out_dir / "host_read_contended.json"
    prod_json = out_dir / "host_read_prod.json"
    ready = out_dir / "host_read_prod.ready"
    ready.unlink(missing_ok=True)
    ep0 = time.time_ns() / 1e6
    ep1 = ep0
    try:
        with subprocess.Popen(
            [str(prod_exe), "--mode", "dx12-gfx", "--workload", "gfx_draw", "--chunks", "4", "--depth", "2",
             "--seconds", "8.0", "--ready-file", str(ready), "--out", str(prod_json)],
            cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.PIPE, creationflags=subprocess.CREATE_NO_WINDOW,
        ) as proc:
            deadline = time.monotonic() + 15.0
            while not ready.is_file():
                if proc.poll() is not None or time.monotonic() > deadline:
                    raise RuntimeError("Contention producer failed to signal ready")
                time.sleep(0.03)
            time.sleep(0.25)
            ep0 = time.time_ns() / 1e6
            subprocess.run(
                [str(probe_exe), "--iters", str(iters), "--warmup", "8", "--out", str(cont_json)],
                cwd=ROOT, check=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=60,
            )
            ep1 = time.time_ns() / 1e6
            proc.communicate(timeout=30)
            if proc.returncode:
                raise RuntimeError(f"Contention producer exited {proc.returncode}")
    finally:
        sampler.stop()
    cont = json.loads(cont_json.read_text(encoding="utf-8"))
    cont["producer"] = json.loads(prod_json.read_text(encoding="utf-8"))
    cont["power"] = _sample_window_energy(sampler, ep0, ep1)
    return idle, cont


def run_dozen_vs_native(prod_exe: Path, cons_exe: Path, out_dir: Path, seconds: float) -> dict:
    from scripts.benchmark_sustained_session import TelemetrySampler
    arms = [
        ("vk_async_native", "vk", "vk-async", "default", False),
        ("vk_dozen_async_diag", "vk", "vk-dozen-async", "default", True),
        ("dx12_compute_ctrl", "dx12", "compute", "normal", False),
    ]
    raw_rows = []
    sampler = TelemetrySampler(native_exe=overlay.EXE_PATH if overlay.EXE_PATH.is_file() else None)
    sampler.start()
    try:
        for rnd in range(2):
            seq = arms if rnd % 2 == 0 else list(reversed(arms))
            for lbl, api, q, prio, allow_doz in seq:
                tag = f"{lbl}_r{rnd}"
                cons_extra = ["--allow-dozen-diagnostic"] if allow_doz else []
                cons_args = [
                    "--api", api, "--queue", q, "--priority", prio, "--work", "small_compute",
                    "--seconds", f"{seconds:.2f}", "--seed", str(100 + rnd), *cons_extra,
                ]
                ready = out_dir / f"{tag}.ready"
                p_out = out_dir / f"{tag}_prod.json"
                p_cmd = [
                    str(prod_exe), "--mode", "dx12-gfx", "--workload", "gfx_draw", "--chunks", "4", "--depth", "2",
                    "--seconds", f"{seconds + 1.5:.2f}", "--ready-file", str(ready), "--out", str(p_out),
                ]
                ready.unlink(missing_ok=True)
                with subprocess.Popen(p_cmd, cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                      creationflags=subprocess.CREATE_NO_WINDOW) as proc:
                    lim = time.monotonic() + 15.0
                    while not ready.is_file():
                        if proc.poll() is not None or time.monotonic() > lim:
                            raise RuntimeError(f"{tag} producer ready timeout")
                        time.sleep(0.03)
                    time.sleep(0.25)
                    ep0 = time.time_ns() / 1e6
                    c_raw = subprocess.check_output([str(cons_exe), *cons_args], cwd=ROOT, text=True, timeout=45)
                    ep1 = time.time_ns() / 1e6
                    _, err_p = proc.communicate(timeout=30)
                    if proc.returncode:
                        raise RuntimeError(f"{tag} producer failed: {err_p.decode('utf-8', errors='ignore')}")
                c_res = json.loads(c_raw[c_raw.find("{"):])
                p_res = json.loads(p_out.read_text(encoding="utf-8"))
                pwr = _sample_window_energy(sampler, ep0, ep1)
                raw_rows.append({
                    "arm": lbl,
                    "round": rnd,
                    "diagnostic_dozen": allow_doz,
                    "installable": False,
                    "producer_batches_s": p_res.get("batches_per_s"),
                    "svc_p50_ms": (c_res.get("observed_service_delay_ms") or {}).get("p50"),
                    "svc_p95_ms": (c_res.get("observed_service_delay_ms") or {}).get("p95"),
                    "svc_p99_ms": (c_res.get("observed_service_delay_ms") or {}).get("p99"),
                    "gpu_exec_p50_ms": (c_res.get("gpu_exec_ms") or {}).get("p50"),
                    "clock_source": c_res.get("clock_source"),
                    "preflight_verified": c_res.get("preflight_verified"),
                    "power": pwr,
                    "vk_icd": (c_res.get("vk_icd_info") or {}).get("device_name"),
                    "family": c_res.get("family"),
                })
    finally:
        sampler.stop()

    paired = {}
    for lbl, *_ in arms:
        rows = [r for r in raw_rows if r["arm"] == lbl]
        paired[lbl] = {
            "rounds": len(rows),
            "diagnostic_dozen": rows[0]["diagnostic_dozen"],
            "installable": False,
            "vk_icd": rows[0]["vk_icd"],
            "family": rows[0]["family"],
            "clock_source": rows[0]["clock_source"],
            "svc_p50_mean_ms": round(statistics.mean(r["svc_p50_ms"] for r in rows), 4),
            "svc_p95_mean_ms": round(statistics.mean(r["svc_p95_ms"] for r in rows), 4),
            "svc_p99_mean_ms": round(statistics.mean(r["svc_p99_ms"] for r in rows), 4),
            "prod_batches_s_mean": round(statistics.mean(r["producer_batches_s"] for r in rows), 3),
            "soc_w_mean": round(statistics.mean(r["power"]["soc_mean_w"] for r in rows if r["power"] and r["power"].get("soc_mean_w")), 3),
        }
    return {"raw": raw_rows, "paired_summary": paired, "pdh_engines": probe_pdh_engines(prod_exe)}


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--iters", type=int, default=60)
    parser.add_argument("--seconds", type=float, default=2.5)
    parser.add_argument("--vulkan-include", type=Path, default=None)
    args = parser.parse_args()

    vk_inc = args.vulkan_include.resolve() if args.vulkan_include else discover_vulkan_include()
    if not vk_inc or not (vk_inc / "vulkan" / "vulkan.h").is_file():
        raise RuntimeError("Vulkan-Headers not found")

    run_dir = HOME / f"vk_contention_{time.time_ns()}"
    run_dir.mkdir(parents=True, exist_ok=True)
    print(run_dir.relative_to(ROOT), flush=True)

    probe_exe = build_host_read_probe(run_dir, vk_inc)
    prod_exe, cons_exe, use_vk = build_binaries(run_dir, vk_inc)
    if not use_vk:
        raise RuntimeError("Vulkan build failed")

    idle, contended = run_contended_host_read(probe_exe, prod_exe, run_dir, args.iters)
    dozen_vs_native = run_dozen_vs_native(prod_exe, cons_exe, run_dir, args.seconds)

    study = {
        "schema": 1,
        "installable": False,
        "platform": platform_key(),
        "native_vk_icd": idle.get("vk_icd"),
        "host_read_idle": idle,
        "host_read_contended": contended,
        "dozen_vs_native": dozen_vs_native,
    }
    (run_dir / "vk_contention_study.json").write_text(json.dumps(study, indent=2) + "\n", encoding="utf-8")
    cached = cache(run_dir)
    print("SOC_KEY=" + cached["key"], flush=True)
    print(json.dumps({
        "d3d11_external_host_transfer": study["host_read_idle"]["d3d11_external_host_transfer"],
        "d3d11_external_benchmark": study["host_read_idle"]["d3d11_external_benchmark"],
        "local_optimal_benchmark": study["host_read_idle"]["local_optimal_benchmark"],
        "pdh_engines": dozen_vs_native["pdh_engines"],
        "paired_summary": dozen_vs_native["paired_summary"],
    }, indent=2), flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
