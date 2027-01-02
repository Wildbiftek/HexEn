"""HexEn r43 Step 3: Build & run capture-driven Windows Vulkan presenter probe with PresentMon."""
from __future__ import annotations

import argparse
import json
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from scripts import display_confirm as dc
from scripts import run_universal_overlay as overlay
import ctypes as ct
import ctypes.wintypes as wt
import time


def focus_capture_window(substr: str) -> None:
    if not substr:
        return
    try:
        from scripts import bench_r32_live_ac as b
        hwnd, _, _, _, _ = b.find_game_window(substr)
        ct.windll.user32.SwitchToThisWindow(wt.HWND(hwnd), True)
        time.sleep(0.4)
    except Exception:
        pass


OUT_DIR = ROOT / "results" / "r43_step3"
SDK_DIR = ROOT / "results" / "comp_sdk"
GLSLANG = ROOT / "tooling" / "native_toolchain" / "vulkan_matrix" / "glslang.exe"


def build_probe() -> Path:
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    spv_dir = OUT_DIR / "spv"
    spv_dir.mkdir(parents=True, exist_ok=True)
    frag_src = ROOT / "tests" / "vk_win_presenter_load.frag"
    frag_hpp = spv_dir / "vkWinPresenterLoadFrag.hpp"
    if not frag_hpp.is_file() or frag_src.stat().st_mtime_ns > frag_hpp.stat().st_mtime_ns:
        subprocess.run(
            [str(GLSLANG), "-V", "--target-env", "vulkan1.4", "--vn", "vkWinPresenterLoadFrag_spv",
             "-o", str(frag_hpp), str(frag_src)],
            check=True, cwd=ROOT,
        )

    vk_flags, _ = overlay._prepare_vulkan_apex_build(overlay.COMPILER, ROOT / "results" / "universal_hexagon_overlay")
    vk_inc = [f for f in vk_flags if f.startswith("-I")]

    exe = OUT_DIR / "vk_win_presenter_probe.exe"
    src = ROOT / "tests" / "vk_win_presenter_probe.cpp"
    deps = [src, frag_hpp, ROOT / "native" / "composition_queue.hpp", ROOT / "native" / "wgc_capture.hpp", ROOT / "native" / "vk_clock.hpp"]
    if not exe.is_file() or any(d.stat().st_mtime_ns > exe.stat().st_mtime_ns for d in deps if d.exists()):
        cmd = [
            str(overlay.COMPILER), "-std=c++20", "-O2", "-static", "-D_WIN32_WINNT=0x0A00",
            f"-I{ROOT / 'native'}",
            f"-I{overlay.THIRD_PARTY_HEADERS}",
            f"-I{spv_dir}",
            *vk_inc,
        ]
        if (SDK_DIR / "Presentation.h").is_file():
            cmd.append(f"-I{SDK_DIR}")
        cmd += [
            str(src), "-o", str(exe),
            "-ld3d11", "-ld3d12", "-ldxgi", "-ld3dcompiler", "-ldcomp",
            "-lruntimeobject", "-lole32", "-luser32", "-lgdi32",
        ]
        subprocess.run(cmd, check=True, cwd=ROOT, timeout=120)
    return exe


def run_case(
    exe: Path,
    tag: str,
    mode: str,
    *,
    seconds: float = 8.0,
    warmup: float = 1.5,
    pace_fps: float = 45.0,
    draw_load: int = 16,
    contend_loops: int = 0,
    capture_title: str = "",
    hdr: bool = True,
    extra_args: list[str] | None = None,
    use_presentmon: bool = True,
) -> dict:
    json_path = OUT_DIR / f"{tag}.json"
    pm_csv = OUT_DIR / f"{tag}_pm.csv"
    stderr_path = OUT_DIR / f"{tag}_stderr.txt"
    cmd = [
        str(exe),
        "--mode", mode,
        "--seconds", str(seconds),
        "--warmup", str(warmup),
        "--draw-load", str(draw_load),
        "--json", str(json_path),
    ]
    if hdr:
        cmd.append("--hdr")
    else:
        cmd.append("--sdr")
    if capture_title:
        cmd += ["--capture-title", capture_title]
    else:
        cmd += ["--pace-fps", str(pace_fps)]
    if contend_loops > 0:
        cmd += ["--contend-loops", str(contend_loops)]
    if extra_args:
        cmd += list(extra_args)

    pm_err = None
    if use_presentmon:
        with stderr_path.open("wb") as errf:
            proc = subprocess.Popen(cmd, cwd=ROOT, stdout=subprocess.PIPE, stderr=errf)
            pm = dc.OverlayDisplayTrace(proc.pid, pm_csv)
            pm.start(int(seconds + warmup + 15))
            out_bytes, _ = proc.communicate(timeout=int(seconds + warmup + 45))
            pm.stop()
            pm_err = pm.error
            rc = proc.returncode
    else:
        res = subprocess.run(cmd, cwd=ROOT, capture_output=True, timeout=int(seconds + warmup + 45))
        stderr_path.write_bytes(res.stderr)
        out_bytes = res.stdout
        rc = res.returncode

    stdout_txt = out_bytes.decode("utf-8", errors="replace").strip()
    if rc != 0:
        err_txt = stderr_path.read_text(encoding="utf-8", errors="replace")
        raise RuntimeError(f"Case {tag} ({mode}) failed rc={rc}: {err_txt}")

    data = json.loads(json_path.read_text(encoding="utf-8"))
    fss = data.get("frame_stage_split") or {}
    qwin = data.get("qpc_window")
    qfreq = data.get("qpc_frequency")

    pm_summary = None
    if use_presentmon and not pm_err and pm_csv.is_file() and qwin and qwin[0] > 0:
        pm_summary = dc.parse_presentmon_csv(
            pm_csv,
            qpc_window=(int(qwin[0]), int(qwin[1])),
            qpc_frequency=int(qfreq),
            expected_duration_s=seconds,
            stage_split_rows=fss.get("rows") or [],
        )
    return {
        "tag": tag,
        "mode": mode,
        "stdout": stdout_txt,
        "probe": data,
        "pm_err": pm_err,
        "presentmon": pm_summary,
    }


def summarize_case(res: dict) -> dict:
    p = res["probe"]
    pm = res["presentmon"] or {}
    sp = (pm.get("stage_split") or {}) if pm.get("status") == "measured" else {}
    pmodes = pm.get("present_modes") or {}
    total_pm = sum(pmodes.values()) if isinstance(pmodes, dict) else 0
    m8_cnt = pmodes.get("8", pmodes.get(8, 0)) if isinstance(pmodes, dict) else 0
    pm_iflip_pct = round(100.0 * m8_cnt / total_pm, 2) if total_pm > 0 else None
    cs = p.get("comp_summary") or {}
    return {
        "tag": res["tag"],
        "mode": res["mode"],
        "pm_status": pm.get("status", "none"),
        "pm_confirmed": pm.get("confirmed_displayed", 0),
        "pm_fps": pm.get("displayed_fps"),
        "pm_iflip_pct": pm_iflip_pct,
        "pm_matched_n": sp.get("matched_n", 0),
        "s2g_mean": (sp.get("submit_to_gpu_start_ms") or {}).get("mean"),
        "gpu_mean": (sp.get("gpu_start_to_end_ms") or {}).get("mean"),
        "e2hc_mean": (sp.get("gpu_end_to_host_complete_ms") or {}).get("mean"),
        "hc2pm_mean": (sp.get("host_complete_to_pm_gpu_ms") or {}).get("mean"),
        "e2pm_mean": (sp.get("gpu_end_to_pm_gpu_ms") or {}).get("mean"),
        "e2pm_over10": (sp.get("gpu_end_to_pm_gpu_ms") or {}).get("over10_pct"),
        "e2o_mean": (sp.get("gpu_end_to_on_screen_ms") or {}).get("mean"),
        "e2o_p95": (sp.get("gpu_end_to_on_screen_ms") or {}).get("p95"),
        "e2o_over10": (sp.get("gpu_end_to_on_screen_ms") or {}).get("over10_pct"),
        "comp_iflip_pct": cs.get("independent_flip_pct"),
        "comp_e2d_mean": cs.get("draw_end_to_displayed_mean_ms"),
        "comp_e2d_p95": cs.get("draw_end_to_displayed_p95_ms"),
        "comp_premature": cs.get("premature_displays"),
        "clock_kind": (p.get("clock_bridge") or {}).get("matched_kind"),
        "clock_err_ms": (p.get("clock_bridge") or {}).get("bracket_err_ms"),
        "clock_drift_ms": (p.get("clock_bridge") or {}).get("end_drift_ms"),
        "copy_gpu_ms": p.get("copy_gpu_ms_mean"),
        "pattern_verify": p.get("pattern_verify"),
        "validation_active": p.get("validation_active"),
    }


def main() -> int:
    ap = argparse.ArgumentParser(description="HexEn r43 Step 3 Windows presenter probe runner")
    ap.add_argument("--query-caps", action="store_true")
    ap.add_argument("--modes", nargs="+", default=["vkswapchain", "vk_hostwait_q0", "vk_hostwait_q1", "comp_cpu", "comp_gpu", "dxgi_direct_gpu", "dxgi_direct_cpu", "dx12"])
    ap.add_argument("--seconds", type=float, default=8.0)
    ap.add_argument("--warmup", type=float, default=1.5)
    ap.add_argument("--pace-fps", type=float, default=45.0)
    ap.add_argument("--draw-load", type=int, default=16)
    ap.add_argument("--contend-loops", type=int, default=0)
    ap.add_argument("--capture-title", default="")
    ap.add_argument("--sdr", action="store_true")
    ap.add_argument("--verify-pattern", action="store_true")
    ap.add_argument("--validate", action="store_true")
    ap.add_argument("--prefix", default="r43_s3")
    ap.add_argument("--out-summary", type=Path, default=None)
    args = ap.parse_args()

    exe = build_probe()
    print(f"[build] Ready: {exe}")

    if args.query_caps:
        cap_json = OUT_DIR / "caps.json"
        out = subprocess.check_output([str(exe), "--query-caps", "--json", str(cap_json)], cwd=ROOT, text=True)
        print(out)
        return 0

    rows = []
    for m in args.modes:
        extra = []
        actual_mode = m
        if m == "vkswapchain_nocomp_nopid":
            actual_mode = "vkswapchain"
            extra += ["--no-comp", "--no-pid"]
        if args.verify_pattern and actual_mode in ("comp_cpu", "dxgi_direct_gpu", "dxgi_direct_cpu"):
            extra.append("--verify-pattern")
        if args.validate and actual_mode in ("vkswapchain", "vk_hostwait_q0", "vk_hostwait_q1"):
            extra.append("--validate")
        tag = f"{args.prefix}_{m}"
        if args.capture_title:
            focus_capture_window(args.capture_title)
        try:
            res = run_case(
                exe, tag, actual_mode,
                seconds=args.seconds, warmup=args.warmup, pace_fps=args.pace_fps,
                draw_load=args.draw_load, contend_loops=args.contend_loops,
                capture_title=args.capture_title, hdr=not args.sdr,
                extra_args=extra, use_presentmon=True,
            )
            s = summarize_case(res)
            s["arm"] = m
            rows.append(s)
            print(f"  {m:<24s} | PM={s['pm_status']} n={s['pm_matched_n']} fps={s['pm_fps']} m8={s['pm_iflip_pct']}% "
                  f"| s2g={s['s2g_mean']} gpu={s['gpu_mean']} e2hc={s['e2hc_mean']} hc2pm={s['hc2pm_mean']} "
                  f"e2pm={s['e2pm_mean']}(>10={s['e2pm_over10']}%) | e2o={s['e2o_mean']}/{s['e2o_p95']}(>10={s['e2o_over10']}%) "
                  f"| comp_iflip={s['comp_iflip_pct']}% comp_e2d={s['comp_e2d_mean']}/{s['comp_e2d_p95']} "
                  f"clk={s['clock_kind']}±{s['clock_err_ms']} prem={s['comp_premature']} copy={s['copy_gpu_ms']} pat={s['pattern_verify']}")
        except Exception as exc:
            rows.append({"arm": m, "mode": actual_mode, "error": str(exc)})
            print(f"  {m:<24s} | ERROR: {exc}")

    if args.out_summary:
        args.out_summary.write_text(json.dumps(rows, indent=2), encoding="utf-8")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
