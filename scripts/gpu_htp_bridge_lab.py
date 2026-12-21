"""DroidDeck-style GPU-HTP shared memory & explicit handoff lab."""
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

from nrprobe.dependency_check import resolve_runtime_sdk, sdk_htp_environment
from scripts.graphics_lab import discover_vulkan_include
from scripts.run_universal_overlay import COMPILER, QNN_INCLUDE
from scripts.soc_scope import cache, platform_key

HOME = ROOT / "results" / "bridge"


def compile_shaders(out_dir: Path) -> bool:
    glslang = ROOT / "tooling" / "native_toolchain" / "vulkan_matrix" / "glslang.exe"
    if not glslang.is_file():
        return False
    for stem in ("bridge_write_u16", "bridge_read_u16"):
        vn = "bridge_write_spv" if "write" in stem else "bridge_read_spv"
        subprocess.run(
            [
                str(glslang),
                "-V",
                "--target-env",
                "vulkan1.2",
                "--vn",
                vn,
                str(ROOT / "tests" / f"{stem}.comp"),
                "-o",
                str(out_dir / f"{stem}_spv.hpp".replace("_u16_spv", "_spv")),
            ],
            cwd=ROOT,
            check=True,
            capture_output=True,
            timeout=60,
        )
    return True


def build_probe(out_dir: Path, vk_include: Path | None) -> tuple[Path, bool]:
    use_vk = bool(vk_include and (vk_include / "vulkan" / "vulkan.h").is_file() and compile_shaders(out_dir))
    exe = out_dir / "gpu_htp_bridge_probe.exe"
    cmd = [
        str(COMPILER),
        "-std=c++17",
        "-O2",
        "-ffp-contract=off",
        "-static",
        "-D_WIN32_WINNT=0x0A00",
        "-Inative",
        "-Inative/third_party",
        f"-I{QNN_INCLUDE}",
    ]
    if use_vk:
        cmd.extend(["-DHEXEN_HAS_VULKAN", f"-I{vk_include}", f"-I{out_dir}"])
    cmd.extend([str(ROOT / "native" / "gpu_htp_bridge_probe.cpp"), "-o", str(exe), "-ld3d12", "-ldxgi", "-lversion"])
    subprocess.run(cmd, cwd=ROOT, check=True, timeout=180)
    return exe, use_vk


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bundle", type=Path, default=ROOT / "models" / "dlss5_presetb_unified")
    parser.add_argument("--graph", default="g_384")
    parser.add_argument("--warmup", type=int, default=5)
    parser.add_argument("--iters", type=int, default=30)
    parser.add_argument("--vulkan-include", type=Path, default=None)
    parser.add_argument("--auto-vulkan", action="store_true")
    args = parser.parse_args()

    vk_inc = args.vulkan_include.resolve() if args.vulkan_include else (discover_vulkan_include() if args.auto_vulkan else None)
    run_dir = HOME / str(time.time_ns())
    run_dir.mkdir(parents=True)
    exe, use_vk = build_probe(run_dir, vk_inc)

    sdk, _ = resolve_runtime_sdk()
    if not sdk:
        raise RuntimeError("QAIRT runtime SDK not found")
    env = sdk_htp_environment(sdk)
    platform = platform_key()

    raw_json = run_dir / "probe_raw.json"
    subprocess.run(
        [
            str(exe),
            "--bundle",
            str(args.bundle.resolve()),
            "--graph",
            args.graph,
            "--warmup",
            str(args.warmup),
            "--iters",
            str(args.iters),
            "--out",
            str(raw_json),
        ],
        cwd=ROOT,
        env=env,
        check=True,
        timeout=180,
    )
    if platform_key() != platform:
        raise RuntimeError("Platform power/display state changed mid-study")

    probe = json.loads(raw_json.read_text(encoding="utf-8"))
    study = {
        "schema": 1,
        "scope": "DroidDeck-style GPU-HTP shared memory & explicit handoff probe (never installable without live check)",
        "installable": False,
        "synthetic_only": True,
        "platform": platform,
        "use_vk": use_vk,
        "binaries": {"probe_sha256": hashlib.sha256(exe.read_bytes()).hexdigest()},
        **probe,
    }
    (run_dir / "bridge_study.json").write_text(json.dumps(study, indent=2) + "\n", encoding="utf-8")
    cached = cache(run_dir)
    print(f"RUN_DIR={run_dir.relative_to(ROOT)}", flush=True)
    print(f"SOC_KEY={cached['key']}", flush=True)
    print(json.dumps(cached["edges"], indent=2), flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
