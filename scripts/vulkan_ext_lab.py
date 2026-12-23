"""Vulkan QCOM extensions, tile-memory preemption, optical-flow contention & offscreen hybrid lab."""
from __future__ import annotations

import argparse
import hashlib
import json
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from scripts.graphics_lab import discover_vulkan_include
from scripts.preempt_lab import build_binaries as build_preempt_bins, run_pair
from scripts.run_universal_overlay import COMPILER
from scripts.soc_scope import cache, platform_key

HOME = ROOT / "results" / "vulkan_ext"


def compile_shaders(out_dir: Path) -> None:
    glslang = ROOT / "tooling" / "native_toolchain" / "vulkan_matrix" / "glslang.exe"
    if not glslang.is_file():
        raise RuntimeError("Bundled glslang.exe not found")
    for stem in (
        "qcom_box_filter",
        "qcom_block_sad",
        "qcom_scalar_sad",
        "tile_stage1",
        "tile_stage2",
        "tile_fused",
        "vk_hybrid_proxy",
        "vk_hybrid_reconstruct",
    ):
        control = stem == "qcom_scalar_sad"
        source = "qcom_block_sad" if control else stem
        subprocess.run(
            [
                str(glslang),
                *(["-DHEXEN_SAD_CONTROL"] if control else []),
                "-V",
                "--target-env",
                "vulkan1.3",
                "--vn",
                f"{stem}_spv",
                str(ROOT / "tests" / f"{source}.comp"),
                "-o",
                str(out_dir / f"{stem}_spv.hpp"),
            ],
            cwd=ROOT,
            check=True,
            capture_output=True,
            timeout=60,
        )


def build_probes(out_dir: Path, vk_include: Path, *, sad_only=False) -> dict[str, Path]:
    compile_shaders(out_dir)
    common = [
        str(COMPILER),
        "-std=c++17",
        "-O2",
        "-ffp-contract=off",
        "-static",
        "-D_WIN32_WINNT=0x0A00",
        "-Inative",
        "-Inative/third_party",
        f"-I{vk_include}",
        f"-I{out_dir}",
    ]
    targets = {}
    for name, src, libs in (
        ("qcom_ip", "native/vulkan_qcom_ip_probe.cpp", ["-ldxgi"]),
        ("tile_mem", "native/vulkan_tile_mem_probe.cpp", ["-ldxgi"]),
        ("flow", "native/vulkan_flow_probe.cpp", ["-luser32"]),
        ("hybrid", "native/vulkan_hybrid_replay.cpp", ["-ldxgi","-luser32"]),
    ):
        if sad_only and name!="qcom_ip":
            continue
        exe = out_dir / f"{name}.exe"
        subprocess.run([*common, str(ROOT / src), "-o", str(exe), *libs], cwd=ROOT, check=True, timeout=180)
        targets[name] = exe
    return targets


def _extract_json(text: str) -> dict:
    s = text.strip()
    if not s:
        raise ValueError("Empty probe output")
    idx = s.find("{")
    if idx < 0:
        raise ValueError(f"No JSON object in output: {s[:120]}")
    return json.loads(s[idx:])


def run_alongside(prod_cmd: list[str], ready_file: Path, cons_cmd: list[str], timeout: int = 45, prod_out: Path | None = None) -> tuple[dict, dict]:
    ready_file.unlink(missing_ok=True)
    if prod_out:
        prod_out.unlink(missing_ok=True)
    with subprocess.Popen(prod_cmd, cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True) as proc:
        t_limit = time.monotonic() + 20.0
        while not ready_file.is_file():
            if proc.poll() is not None:
                o, e = proc.communicate(timeout=5)
                raise RuntimeError(f"Producer failed early: {e or o}")
            if time.monotonic() > t_limit:
                proc.kill()
                raise RuntimeError("Producer ready timeout")
            time.sleep(0.03)
        time.sleep(0.25)
        raw_c = subprocess.check_output(cons_cmd, cwd=ROOT, timeout=timeout, text=True)
        raw_p, err_p = proc.communicate(timeout=timeout)
        if proc.returncode:
            raise RuntimeError(f"Producer exited {proc.returncode}: {err_p}")
    p_data = json.loads(prod_out.read_text(encoding="utf-8")) if (prod_out and prod_out.is_file()) else _extract_json(raw_p)
    return p_data, _extract_json(raw_c)


def qualify_sad(exe: Path, out: Path, seconds: int=0) -> dict:
    """Offscreen integer-shift qualification. Never select a live motion provider."""
    from scripts.pace_game import power_samples
    from scripts.benchmark_sustained_session import window_power
    result = {"live_qualified": False, "runs": []}
    with power_samples(out, bool(seconds)) as sampler:
        for identity, scalar in ((True,False),(True,True),(False,False),(False,True),
                                 (False,True),(False,False)):
            cmd = [str(exe)]
            if identity:
                cmd.append("--identity")
            if scalar:
                cmd.append("--scalar-sad")
            sustained = seconds and not identity
            if sustained:
                cmd.extend(["--search-seconds",str(seconds)])
            start = time.time_ns()//1_000_000
            sad = json.loads(subprocess.check_output(cmd,timeout=60))["block_match_sad"]
            shift = [0,0] if identity else [4,-2]
            if (not sad.get("numerically_validated") or sad["wrong_blocks"] or sad["true_shift"]!=shift
                    or sad["argmin_shift"]!=",".join(map(str,shift)) or sad["search_candidates"]!=81
                    or sad["method"]!=("texelFetch" if scalar else "textureBlockMatchSADQCOM")):
                raise RuntimeError(f"Invalid SAD output for {cmd}")
            row = dict(sad=sad, start_ms=start)
            if sustained:
                window = (start+1500,start+1000*seconds-1500)
                samples = sampler.snapshot_samples()
                points = [s["ts"] for s in samples if window[0]<=s["ts"]<=window[1]
                          and {"SOC","GPU"}<=s["power_mw"].keys()]
                if len(points)<4 or points[-1]-points[0]<(seconds-5.2)*1000:
                    raise RuntimeError("Insufficient energy samples")
                power = window_power(samples,(points[0],points[-1]))
                row["power_interval_ms"] = [points[0],points[-1]]
                if any(k not in power for k in ("SOC","GPU")):
                    raise RuntimeError("Incomplete SAD power readings")
                rate = sad["search_ms"]["n"]/sad["search_seconds"]
                row.update(searches_per_s=rate, watts={k:power[k]["mean_w"] for k in ("SOC","GPU")},
                           estimated_soc_mj_per_search=1000*power["SOC"]["mean_w"]/rate)
                time.sleep(.7)
            result["runs"].append(row)
    (out/"sad.json").write_text(json.dumps(result,indent=2),encoding="utf8")
    return result


def flow_study(flow, prod_exe, run_dir, sec, skip=False):
    """Never stress a driver that failed the isolated optical-flow trial."""
    if skip:
        return {"status":"skipped","live_qualified":False}
    probe = subprocess.run([str(flow), "--extended", "--isolate"], cwd=ROOT, timeout=60,
                           capture_output=True, text=True)
    (run_dir / "optical_diagnostic.log").write_text(probe.stderr,encoding="utf-8")
    if probe.returncode == 3:
        return {"status":"fence_failed","live_qualified":False,
                "diagnostic":json.loads(probe.stdout)}
    probe.check_returncode()
    flow_ext=json.loads(probe.stdout)
    if not flow_ext.get("translation_passed"):
        raise ValueError("Optical flow failed the translation fixtures")
    flow_idle = json.loads(subprocess.check_output([str(flow), "--contend-seconds", f"{sec:.2f}"], cwd=ROOT, timeout=60))
    ready_fg = run_dir / "flow_gfx.ready"
    p_flow_gfx, flow_gfx = run_alongside(
        [str(prod_exe), "--mode", "dx12-gfx", "--chunks", "4", "--depth", "2", "--seconds", f"{sec + 1.2:.2f}", "--ready-file", str(ready_fg)],
        ready_fg,
        [str(flow), "--contend-seconds", f"{sec:.2f}"],
    )
    ready_fc = run_dir / "flow_cs.ready"
    p_flow_cs, flow_cs = run_alongside(
        [str(prod_exe), "--mode", "dx12-compute", "--chunks", "4", "--depth", "2", "--seconds", f"{sec + 1.2:.2f}", "--ready-file", str(ready_fc)],
        ready_fc,
        [str(flow), "--contend-seconds", f"{sec:.2f}"],
    )

    return {
        "status":"completed", "live_qualified":False,
        "extended_fixtures": {
            "translation_passed": flow_ext.get("translation_passed"),
            "cases": flow_ext.get("cases", []),
        },
        "idle": flow_idle.get("contend"),
        "under_dx12_gfx_c4": {
            "flow": flow_gfx.get("contend"),
            "producer_batches_s": p_flow_gfx.get("batches_per_s"),
        },
        "under_dx12_compute_c4": {
            "flow": flow_cs.get("contend"),
            "producer_batches_s": p_flow_cs.get("batches_per_s"),
        },
    }


def qualify_box(exe: Path, out: Path) -> dict:
    """Compare linear scRGB inputs before the proxy's nonlinear white mapping."""
    scores = {}
    for height in (192, 224, 256, 288, 360):
        result = subprocess.check_output([exe, "--box-height", str(height)], timeout=40)
        row = _extract_json(result.decode())["box_filter"]
        if (not row.get("dispatched") or row.get("dst_size") != [(8*height+2)//5, height]
                or row["timing_ms"]["n"] != 24 or row["timing_ms"]["p50"] <= 0):
            raise RuntimeError(f"Unverified box dispatch at height {height}")
        for key in ("box_mae", "box_max", "area_model_mae", "four_tap_mae"):
            if len(row[key]) != 3 or not all(0 <= value <= 6.0625 for value in row[key]):
                raise RuntimeError(f"Invalid {key} at height {height}")
        scores[str(height)] = row
    (out/"box.json").write_text(json.dumps(scores, indent=2, allow_nan=False), encoding="utf8")
    return scores


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--vulkan-include", type=Path, default=None)
    parser.add_argument("--seconds", type=float, default=2.0)
    parser.add_argument("--skip-flow", action="store_true",help="Skip optical flow on drivers with known fence failures")
    probe = parser.add_mutually_exclusive_group()
    probe.add_argument("--box-only", action="store_true", help="Measure QCOM downsampling against exact area and quarter-cell taps")
    probe.add_argument("--sad-only",action="store_true",help="Compare Qualcomm and scalar motion on generated shifts")
    parser.add_argument("--search-seconds",type=int,default=0,choices=range(8,31),
                        help="Include reverse-order SoC energy measurements in --sad-only")
    args = parser.parse_args()
    if args.search_seconds and not args.sad_only:
        parser.error("--search-seconds requires --sad-only")

    vk_inc = args.vulkan_include.resolve() if args.vulkan_include else discover_vulkan_include()
    if not vk_inc or not (vk_inc / "vulkan" / "vulkan.h").is_file():
        raise RuntimeError("Vulkan-Headers not found")

    run_dir = HOME / str(time.time_ns())
    run_dir.mkdir(parents=True)
    exes = build_probes(run_dir, vk_inc, sad_only=args.sad_only or args.box_only)
    if args.box_only:
        qualify_box(exes["qcom_ip"],run_dir)
        print(run_dir / "box.json")
        return 0
    if args.sad_only:
        qualify_sad(exes["qcom_ip"],run_dir,args.search_seconds)
        print(run_dir / "sad.json")
        return 0
    prod_exe, cons_exe, _ = build_preempt_bins(run_dir, vk_inc)
    platform = platform_key()
    sec = args.seconds

    # Obtain verified native Qualcomm ICD identity from graphics_lab / preempt consumer smoke
    id_probe = json.loads(
        subprocess.check_output(
            [str(cons_exe), "--api", "vk", "--queue", "vk-gfx", "--priority", "vk-medium", "--work", "marker", "--seconds", "0.6"],
            cwd=ROOT, timeout=30,
        )
    )
    vk_icd_info = id_probe["vk_icd_info"]

    # 1. VK_QCOM_image_processing / 2 / 3
    ip_json = json.loads(subprocess.check_output([str(exes["qcom_ip"])], cwd=ROOT, timeout=60))

    # 2. VK_QCOM_tile_memory_heap standalone parity + footprint sweep
    tm_bench = json.loads(subprocess.check_output([str(exes["tile_mem"]), "--mode", "bench"], cwd=ROOT, timeout=60))

    # 2B. Tile-memory vs DEVICE_LOCAL preemption interaction (both directions)
    preempt_interactions = {}
    for mb in (0, 8, 12):
        # Tile-mem or dev-local as producer -> DX12 direct marker as consumer
        ready = run_dir / f"tm_prod_{mb}.ready"
        p_out = run_dir / f"tm_prod_{mb}.json"
        prod_cmd = [str(exes["tile_mem"]), "--mode", "producer", "--tile-mb", str(mb), "--seconds", f"{sec + 1.2:.2f}",
                    "--ready-file", str(ready), "--out", str(p_out)]
        cons_cmd = [str(cons_exe), "--api", "dx12", "--queue", "direct", "--priority", "normal",
                    "--work", "marker", "--seconds", f"{sec:.2f}", "--seed", "77"]
        _, c_res = run_alongside(prod_cmd, ready, cons_cmd)
        p_res = json.loads(p_out.read_text(encoding="utf-8"))
        preempt_interactions[f"tile_prod_mb_{mb}"] = {
            "producer_iters_s": round(p_res["iters_per_s"], 3),
            "consumer_delay_p50_ms": round(c_res["observed_service_delay_ms"]["p50"], 4),
            "consumer_delay_p95_ms": round(c_res["observed_service_delay_ms"]["p95"], 4),
            "consumer_delay_p99_ms": round(c_res["observed_service_delay_ms"]["p99"], 4),
        }
        # DX12 gfx c4 as producer -> tile-mem as consumer
        ready2 = run_dir / f"tm_cons_{mb}.ready"
        p_out2 = run_dir / f"dx_prod_{mb}.json"
        prod_cmd2 = [str(prod_exe), "--mode", "dx12-gfx", "--chunks", "4", "--depth", "2",
                     "--seconds", f"{sec + 1.2:.2f}", "--ready-file", str(ready2), "--out", str(p_out2)]
        cons_cmd2 = [str(exes["tile_mem"]), "--mode", "consumer", "--tile-mb", str(mb), "--seconds", f"{sec:.2f}", "--seed", "77"]
        _, c_res2 = run_alongside(prod_cmd2, ready2, cons_cmd2, prod_out=p_out2)
        preempt_interactions[f"tile_cons_under_gfx_mb_{mb}"] = {
            "gpu_exec_p50_ms": round(c_res2["gpu_exec_ms"]["p50"], 4),
            "service_delay_p50_ms": round(c_res2["observed_service_delay_ms"]["p50"], 4),
            "service_delay_p95_ms": round(c_res2["observed_service_delay_ms"]["p95"], 4),
            "service_delay_p99_ms": round(c_res2["observed_service_delay_ms"]["p99"], 4),
        }

    # 3. VK_NV_optical_flow extended fixtures + idle vs dx12-gfx vs dx12-compute contention
    flow_result = flow_study(exes["flow"], prod_exe, run_dir, sec, args.skip_flow)

    # 4. Offscreen Vulkan hybrid replay: idle + under dx12-gfx c4 contention (VK MEDIUM vs HIGH vs DX12 hybrid control)
    hyb_idle = json.loads(subprocess.check_output([str(exes["hybrid"]), "--priority", "medium", "--seconds", f"{sec:.2f}"], cwd=ROOT, timeout=60))
    ready_hm = run_dir / "hyb_med.ready"
    _, hyb_med = run_alongside(
        [str(prod_exe), "--mode", "dx12-gfx", "--chunks", "4", "--depth", "2", "--seconds", f"{sec + 1.2:.2f}", "--ready-file", str(ready_hm)],
        ready_hm,
        [str(exes["hybrid"]), "--priority", "medium", "--seconds", f"{sec:.2f}", "--seed", "55"],
    )
    ready_hh = run_dir / "hyb_high.ready"
    _, hyb_high = run_alongside(
        [str(prod_exe), "--mode", "dx12-gfx", "--chunks", "4", "--depth", "2", "--seconds", f"{sec + 1.2:.2f}", "--ready-file", str(ready_hh)],
        ready_hh,
        [str(exes["hybrid"]), "--priority", "high", "--seconds", f"{sec:.2f}", "--seed", "55"],
    )
    hyb_dx12 = run_pair(
        prod_exe, cons_exe, prod_mode="dx12-gfx", prod_chunks=4, cons_api="dx12", cons_queue="direct",
        cons_priority="normal", cons_work="hybrid_draw", seconds=sec, seed=55, work_dir=run_dir, tag="dx12_hybrid_ctrl",
    )["consumer"]

    if platform_key() != platform:
        raise RuntimeError("Platform state changed mid-study")

    preempt_base_p99 = preempt_interactions["tile_prod_mb_0"]["consumer_delay_p99_ms"]
    preempt_tile_worst_p99 = max(
        preempt_interactions[f"tile_prod_mb_{mb}"]["consumer_delay_p99_ms"] for mb in (8, 12)
    )

    study = {
        "schema": 1,
        "scope": "Vulkan vendor extensions, tile-memory preemption, optical-flow contention & offscreen hybrid replay",
        "installable": False,
        "synthetic_only": True,
        "platform": platform,
        "vk_icd_info": vk_icd_info,
        "binaries": {k: hashlib.sha256(p.read_bytes()).hexdigest() for k, p in exes.items()},
        "image_processing": ip_json,
        "tile_memory": {
            "bench": tm_bench,
            "preemption_interaction": preempt_interactions,
            "preempt_baseline_p99_ms": preempt_base_p99,
            "preempt_tile_worst_p99_ms": preempt_tile_worst_p99,
        },
        "optical_flow_contention": flow_result,
        "hybrid_replay": {
            "vk_idle": hyb_idle,
            "vk_medium_under_gfx": hyb_med,
            "vk_high_under_gfx": hyb_high,
            "dx12_normal_under_gfx": hyb_dx12,
        },
    }
    (run_dir / "vulkan_ext_study.json").write_text(json.dumps(study, indent=2) + "\n", encoding="utf-8")
    cached = cache(run_dir)
    print(f"RUN_DIR={run_dir.relative_to(ROOT)}", flush=True)
    print(f"SOC_KEY={cached['key']}", flush=True)
    print(json.dumps({
        "ip_box": ip_json.get("box_filter"),
        "ip_sad": ip_json.get("block_match_sad"),
        "tile_bench_sweeps": tm_bench.get("sweeps"),
        "tile_fused_ms": tm_bench.get("fused_single_pass_ms"),
        "tile_preempt": preempt_interactions,
        "flow_status": flow_result["status"],
        "flow_idle": flow_result.get("idle"),
        "flow_gfx": flow_result.get("under_dx12_gfx_c4",{}).get("flow"),
        "flow_cs": flow_result.get("under_dx12_compute_c4",{}).get("flow"),
        "hyb_vk_idle": hyb_idle.get("gpu_exec_ms"),
        "hyb_vk_med_delay": hyb_med.get("observed_service_delay_ms"),
        "hyb_vk_high_delay": hyb_high.get("observed_service_delay_ms"),
        "hyb_dx12_delay": hyb_dx12.get("observed_service_delay_ms"),
    }, indent=2), flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
