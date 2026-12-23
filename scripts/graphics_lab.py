"""Run the weight-free native renderer checks. Never installs a renderer or loads a model."""
from __future__ import annotations

import argparse
import json
from pathlib import Path
import subprocess
import time

from scripts.run_universal_overlay import COMPILER, ROOT
from scripts.soc_scope import cache, platform_key


def discover_vulkan_include() -> Path | None:
    root = ROOT / "tooling" / "native_toolchain" / "vulkan_matrix"
    if root.is_dir():
        for cand in sorted(root.glob("Vulkan-Headers-*/include"), reverse=True):
            if (cand / "vulkan" / "vulkan.h").is_file():
                return cand
    return None


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--vulkan-include", type=Path, help="Optional directory containing vulkan/vulkan.h")
    parser.add_argument("--auto-vulkan", action="store_true", help="Auto-detect bundled Vulkan-Headers in tooling/native_toolchain/vulkan_matrix")
    parser.add_argument("--panel", action="store_true", help="Render the native panel from synthetic telemetry")
    parser.add_argument("--wgc", action="store_true", help="Probe sharing on a small generated WGC window")
    parser.add_argument("--cache", action="store_true", help="Cache consolidated capability report into results/soc/")
    args = parser.parse_args()
    if args.auto_vulkan and not args.vulkan_include:
        args.vulkan_include = discover_vulkan_include()
    if args.vulkan_include and not (args.vulkan_include/"vulkan/vulkan.h").is_file():
        parser.error("Pass the Vulkan-Headers include directory")
    out = ROOT/"results"/"graphics"/str(time.time_ns())
    out.mkdir(parents=True)
    print(out.relative_to(ROOT), flush=True)
    results = {}

    def check(source, libs=(), options=(), arguments=(), structured=False, json_flag=None):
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
            elif json_flag and run.returncode == 0:
                jrun = subprocess.run([exe, json_flag], cwd=ROOT, capture_output=True, timeout=45, check=True)
                data = json.loads(jrun.stdout)
                (out/(name+".json")).write_text(json.dumps(data, indent=2)+"\n", encoding="utf-8")
            results[name] = run.returncode
        except (OSError, ValueError, subprocess.SubprocessError) as error:
            results[name] = str(error)
        print(name, results[name], flush=True)

    check("native/video_caps_probe.cpp", ["d3d11", "d3d12", "dxgi", "advapi32"], json_flag="--json")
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
            check(f"native/{probe}.cpp", ["user32"], ["-I", args.vulkan_include.resolve()],
                  arguments=["--isolate"] if probe=="vulkan_flow_probe" else [], structured=True)
    (out/"status.json").write_text(json.dumps(results, indent=2)+"\n", encoding="utf-8")

    def _read_optional_json(name):
        p = out / name
        return json.loads(p.read_text(encoding="utf-8")) if p.is_file() else None

    cap_report = {
        "schema": 1,
        "scope": "Installed-driver hardware & runtime capability report (never installable into Auto)",
        "installable": False,
        "platform": platform_key(),
        "dxgi_d3d12": _read_optional_json("video_caps_probe.json"),
        "vulkan": _read_optional_json("vulkan_surface_probe.json"),
        "optical_flow": _read_optional_json("vulkan_flow_probe.json"),
        "status": results,
    }
    (out/"capability_report.json").write_text(json.dumps(cap_report, indent=2)+"\n", encoding="utf-8")
    if args.cache:
        cached = cache(out)
        print("SOC_KEY=" + cached["key"], flush=True)
    if any(results.values()):
        raise SystemExit("One or more lab checks failed. Inspect the individual logs.")


if __name__ == "__main__":
    main()
