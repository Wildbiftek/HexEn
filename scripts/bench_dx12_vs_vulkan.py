"""Repeatable Hardware Benchmark Runner: Vulkan 1.4 Apex + Zero-Copy ION Lift & DX12 vs Vulkan.

Reproduces the published Adreno X2-90 + Hexagon V81 Vulkan 1.4 Apex and Zero-Copy ION
verification tables (tests/vulkan_apex_bench.cpp & tests/vulkan_apex_ion_bench.cpp) on
demand, and provides a mirrored DX12 Overlap vs Vulkan Apex comparison harness.
"""
from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parent.parent
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from nrprobe.dependency_check import resolve_runtime_sdk, sdk_htp_environment
from scripts import async_vulkan as avk
from scripts import run_universal_overlay as ruo


def _build_vk_obj(cc: str, common: list[str], out_obj: Path) -> None:
    subprocess.run([cc, *common, "-c", "native/vulkan_apex.cpp", "-o", str(out_obj)], cwd=ROOT, check=True)


def run_vulkan_apex_suite(run_ion: bool = True) -> dict:
    vk_inc = avk.discover_vulkan_include()
    if not vk_inc or not vk_inc.is_dir():
        raise RuntimeError("Vulkan headers unavailable")
    spv_dir = ruo.OUT_DIR / "vk_apex_spv"
    spv_dir.mkdir(parents=True, exist_ok=True)
    if not (spv_dir / "vkApexReconstruct.hpp").is_file():
        avk.apex_shaders(spv_dir)

    base = ruo.overlay_compile_command(ruo.COMPILER, Path("tests/vulkan_apex_bench.cpp"), Path("dummy.exe"))
    inc_flags = [a for a in base if a.startswith("-I") or a.startswith("-march=")]
    cc = str(ruo.COMPILER)
    common = [
        "-std=c++17", "-O2", "-DUNICODE", "-D_UNICODE",
        "-DHEXEN_ASYNC_VK", "-DHEXEN_VK_APEX",
        *inc_flags, f"-I{vk_inc}", f"-I{spv_dir}",
    ]
    libs = ["-ld3d11", "-ld3d12", "-ldxgi", "-luser32", "-lgdi32", "-lole32", "-luuid", "-ladvapi32"]

    sdk_lib, _ = resolve_runtime_sdk()
    env = sdk_htp_environment(sdk_lib) if sdk_lib else dict(os.environ)
    if sdk_lib:
        env["QAIRT_SDK_ROOT"] = str(sdk_lib.parent.parent)

    results: dict[str, str] = {}
    with tempfile.TemporaryDirectory() as td:
        tdp = Path(td)
        vk_obj = tdp / "vulkan_apex.o"
        _build_vk_obj(cc, common, vk_obj)

        bench_exe = tdp / "vulkan_apex_bench.exe"
        subprocess.run(
            [cc, *common, "-static", "tests/vulkan_apex_bench.cpp", str(vk_obj), "-o", str(bench_exe), *libs],
            cwd=ROOT, check=True,
        )
        p1 = subprocess.run([str(bench_exe)], cwd=ROOT, env=env, capture_output=True, text=True, check=True)
        print(p1.stdout)
        results["vulkan_apex_bench"] = p1.stdout

        if run_ion and (ROOT / "models" / "dlss5_presetb_unified" / "unified_manifest.json").is_file():
            ion_exe = tdp / "vulkan_apex_ion_bench.exe"
            subprocess.run(
                [cc, *common, "-static", "tests/vulkan_apex_ion_bench.cpp", str(vk_obj), "-o", str(ion_exe), *libs],
                cwd=ROOT, check=True,
            )
            p2 = subprocess.run([str(ion_exe)], cwd=ROOT, env=env, capture_output=True, text=True, check=True)
            print(p2.stdout)
            results["vulkan_apex_ion_bench"] = p2.stdout
    return results


def build_live_game_commands(title: str, preset: str, seconds: int, rounds: int,
                             bundle: Path, out_dir: Path, compare_preset: str | None = None) -> list[dict]:
    """Generate mirrored (ABBA) live-game benchmark command descriptors for DX12 Overlap vs Vulkan Apex."""
    exe = ROOT / "results" / "universal_hexagon_overlay" / "universal_hexagon_overlay.exe"
    arms: list[tuple[str, list[str]]] = []
    if compare_preset:
        arms = [
            (f"dx12_{preset}", ["--renderer", "dx12", "--preset", preset]),
            (f"dx12_{compare_preset}", ["--renderer", "dx12", "--preset", compare_preset]),
        ]
    else:
        arms = [
            (f"dx12_{preset}", ["--renderer", "dx12", "--preset", preset]),
            (f"vulkan_{preset}", ["--renderer", "vulkan", "--preset", preset]),
        ]
    plan: list[dict] = []
    for r in range(1, rounds + 1):
        ordered = arms if (r % 2 == 1) else list(reversed(arms))
        for label, extra in ordered:
            log_path = out_dir / f"r{r}_{label}.json"
            cmd = [
                str(exe),
                "--config", str(bundle),
                "--title", title,
                "--no-prefs", "--async", "--capture-clock",
                "--warmup-seconds", "3",
                "--session-seconds", str(seconds),
                "--session-log", str(log_path),
                *extra,
            ]
            plan.append({"round": r, "arm": label, "log": str(log_path), "cmd": cmd})
    return plan


def main() -> int:
    ap = argparse.ArgumentParser(description="Repeatable Vulkan 1.4 Apex & DX12-vs-Vulkan Benchmark Runner")
    ap.add_argument("--no-ion", action="store_true", help="Skip Hexagon V81 ION lift bench")
    ap.add_argument("--live-plan", action="store_true", help="Print mirrored live-game commands without running")
    ap.add_argument("--title", default="Clair Obscur", help="Game window title for --live-plan")
    ap.add_argument("--preset", default="1x_640")
    ap.add_argument("--compare-preset", default=None, help="If set, compare two presets on DX12 instead of DX12 vs Vulkan")
    ap.add_argument("--seconds", type=int, default=30)
    ap.add_argument("--rounds", type=int, default=2)
    ap.add_argument("--out", type=Path, default=ROOT / "results" / "probes" / "dx12_vs_vulkan" / "hardware_suite.json")
    args = ap.parse_args()

    if args.live_plan:
        plan = build_live_game_commands(
            args.title, args.preset, args.seconds, args.rounds,
            ROOT / "models" / "dlss5_presetb_unified", args.out.parent, args.compare_preset,
        )
        print(json.dumps(plan, indent=2))
        return 0

    res = run_vulkan_apex_suite(run_ion=not args.no_ion)
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text(json.dumps(res, indent=2), encoding="utf-8")
    print(f"[bench_dx12_vs_vulkan] Saved hardware report -> {args.out}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
