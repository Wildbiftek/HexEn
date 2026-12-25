"""Repeatable Offscreen Multi-Renderer Flicker Benchmark Runner (CPU vs DX12 vs Vulkan).

Compiles and runs tests/renderer_flicker_bench.cpp offscreen (works locked or unlocked)
using the exact shipping CPU NEON compositor, DX12 Overlap HLSL shaders, and Vulkan 1.4
Apex SPIR-V shaders across 5 generated scenes (still, pan, moving_obj, light_change,
hard_cut) at 12.5, 25.0, and 42.0 corrections/s and 120 FPS / 30 FPS display rates.
"""
from __future__ import annotations

import argparse
import json
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parent.parent
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from scripts import async_vulkan as avk
from scripts import run_universal_overlay as ruo


def build_and_run(out_json: Path | None = None, extra_args: list[str] | None = None) -> dict:
    vk_inc = avk.discover_vulkan_include()
    if not vk_inc or not vk_inc.is_dir():
        raise RuntimeError("Vulkan headers unavailable; cannot compile renderer_flicker_bench")
    spv_dir = ruo.OUT_DIR / "vk_apex_spv"
    spv_dir.mkdir(parents=True, exist_ok=True)
    if not (spv_dir / "vkApexReconstruct.hpp").is_file():
        avk.apex_shaders(spv_dir)

    base = ruo.overlay_compile_command(ruo.COMPILER, Path("tests/renderer_flicker_bench.cpp"), Path("dummy.exe"))
    inc_flags = [a for a in base if a.startswith("-I") or a.startswith("-march=")]
    cc = str(ruo.COMPILER)
    common = [
        "-std=c++17", "-O2", "-DUNICODE", "-D_UNICODE",
        "-DHEXEN_ASYNC_VK", "-DHEXEN_VK_APEX",
        *inc_flags, f"-I{vk_inc}", f"-I{spv_dir}",
    ]

    with tempfile.TemporaryDirectory() as td:
        tdp = Path(td)
        vk_obj = tdp / "vulkan_apex.o"
        exe = tdp / "renderer_flicker_bench.exe"
        json_path = out_json if out_json else (tdp / "flicker_report.json")
        if out_json:
            out_json.parent.mkdir(parents=True, exist_ok=True)
        subprocess.run(
            [cc, *common, "-c", "native/vulkan_apex.cpp", "-o", str(vk_obj)],
            cwd=ROOT, check=True,
        )
        subprocess.run(
            [
                cc, *common, "-static",
                "tests/renderer_flicker_bench.cpp", str(vk_obj), "-o", str(exe),
                "-ld3d11", "-ld3d12", "-ldxgi", "-ld3dcompiler",
                "-luser32", "-lgdi32", "-lole32", "-luuid", "-ladvapi32",
            ],
            cwd=ROOT, check=True,
        )
        cmd = [str(exe), "--out", str(json_path), *(extra_args or [])]
        subprocess.run(cmd, cwd=ROOT, check=True)
        return json.loads(json_path.read_text(encoding="utf-8"))


def main() -> int:
    ap = argparse.ArgumentParser(description="Offscreen Multi-Renderer Flicker Benchmark (CPU vs DX12 vs Vulkan)")
    ap.add_argument("--out", type=Path, default=ROOT / "results" / "probes" / "renderer_flicker" / "report.json")
    args = ap.parse_args()
    rep = build_and_run(args.out)
    print(f"[bench_renderer_flicker] Saved report -> {args.out}")
    print(json.dumps(rep["summary"], indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
