"""Run the weight-free native renderer checks. Never installs a renderer or loads a model."""
from __future__ import annotations

import argparse
import json
from pathlib import Path
import subprocess
import time

from scripts.run_universal_overlay import COMPILER, ROOT


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--vulkan-include", type=Path, help="Optional directory containing vulkan/vulkan.h")
    parser.add_argument("--panel", action="store_true", help="Render the native panel from synthetic telemetry")
    parser.add_argument("--wgc", action="store_true", help="Probe sharing on a small generated WGC window")
    args = parser.parse_args()
    if args.vulkan_include and not (args.vulkan_include/"vulkan/vulkan.h").is_file():
        parser.error("Pass the Vulkan-Headers include directory")
    out = ROOT/"results"/"graphics"/str(time.time_ns())
    out.mkdir(parents=True)
    print(out.relative_to(ROOT), flush=True)
    results = {}

    def check(source, libs=(), options=(), arguments=(), structured=False):
        name = Path(source).stem
        exe = out/(name+".exe")
        build = [COMPILER, "-std=c++17", "-static", "-O2", "-D_WIN32_WINNT=0x0A00", "-Inative", "-Inative/third_party",
                 *options, source, "-o", exe, *("-l"+lib for lib in libs)]
        try:
            subprocess.run(build, cwd=ROOT, check=True, timeout=180)
            run = subprocess.run([exe, *arguments], cwd=ROOT, capture_output=True, timeout=45)
            (out/(name+".log")).write_bytes(run.stdout+run.stderr)
            if structured and run.stdout:
                data = json.loads(run.stdout)
                (out/(name+".json")).write_text(json.dumps(data, indent=2)+"\n", encoding="utf-8")
            results[name] = run.returncode
        except (OSError, ValueError, subprocess.SubprocessError) as error:
            results[name] = str(error)
        print(name, results[name], flush=True)

    check("native/video_caps_probe.cpp", ["d3d11", "d3d12", "dxgi"])
    check("tests/frame_pipeline.cpp")
    check("tests/cooperative.cpp", ["d3d11","d3d12"])
    check("tests/starvation_replay.cpp")
    check("tests/dx12_replay.cpp", ["dxgi", "d3d11", "d3d12", "d3dcompiler"])
    if args.wgc:
        check("native/wgc_interop_probe.cpp", ["d3d11","d3d12","dxgi","runtimeobject","user32","windowsapp"])
    if args.panel:
        check("tests/panel_layout.cpp", ["user32", "gdi32", "ole32", "windowscodecs", "uuid", "shlwapi",
                                         "shell32"], ["-municode"], [out])
    if args.vulkan_include:
        for probe in ("vulkan_surface_probe", "vulkan_flow_probe"):
            check(f"native/{probe}.cpp", ["user32"], ["-I", args.vulkan_include.resolve()], structured=True)
    (out/"status.json").write_text(json.dumps(results, indent=2)+"\n", encoding="utf-8")
    if any(results.values()):
        raise SystemExit("One or more lab checks failed. Inspect the individual logs.")


if __name__ == "__main__":
    main()
