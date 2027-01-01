"""Universal Any-App (Full-Screen or Windowed) CPU+Hexagon V81 Click-Through Overlay Launcher.

Auto-builds `results/universal_hexagon_overlay/universal_hexagon_overlay.exe` if needed,
lists active Windows applications, and launches the zero-GPU-contention click-through overlay
running StudentV7 Apex (default) or StudentV6 HMX64 on Hexagon V81 + ARM64 NEON.

Usage examples:
  # Whole-screen Monitor 0 (default — works for ANY borderless/windowed app via WDA_EXCLUDEFROMCAPTURE):
  python -m scripts.run_universal_overlay --sync --threads 8

  # Interactive window/monitor picker:
  python -m scripts.run_universal_overlay --pick --sync --threads 8

  # Explicit monitor index (e.g., Monitor 0 or Monitor 1):
  python -m scripts.run_universal_overlay --monitor 0 --sync --threads 8

  # Attach to any window by title substring (case-insensitive):
  python -m scripts.run_universal_overlay --title "Returnal" --sync --threads 8
  python -m scripts.run_universal_overlay --title "Xonotic" --native

  # Attach to whichever window you focus next (or press Ctrl+Alt+F6 anytime to toggle window/whole-screen):
  python -m scripts.run_universal_overlay --active --sync --threads 8

  # Automated silicon + DWM end-to-end self-test (windowed, resize, bypass, monitor):
  python -m scripts.run_universal_overlay --self-test
"""

from __future__ import annotations

import argparse
import time
import ctypes
import json
import tempfile
from ctypes import wintypes
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parent.parent
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from nrprobe.dependency_check import (
    detect_host_htp_arch,
    matches_portable_build,
    resolve_runtime_sdk,
    sdk_htp_environment,
    warn_if_insufficient,
)
from scripts import attention_modes


def _discover_compiler() -> Path:
    env_cxx = os.environ.get("HEXEN_CXX")
    if env_cxx and Path(env_cxx).is_file():
        return Path(env_cxx).resolve()
    tc_root = ROOT / "tooling" / "native_toolchain"
    if tc_root.is_dir():
        matches = sorted(tc_root.glob("**/aarch64-w64-mingw32-clang++.exe"), reverse=True)
        if matches:
            return matches[0]
    which = shutil.which("aarch64-w64-mingw32-clang++") or shutil.which("clang++")
    if which:
        return Path(which)
    return (
        ROOT
        / "tooling"
        / "native_toolchain"
        / "llvm-mingw-20261020-ucrt-aarch64"
        / "bin"
        / "aarch64-w64-mingw32-clang++.exe"
    )


def _discover_qnn_include() -> Path:
    for env_k in ("QAIRT_SDK_ROOT", "QNN_SDK_ROOT"):
        v = os.environ.get(env_k)
        if v:
            inc = Path(v).resolve() / "include" / "QNN"
            if (inc / "QnnInterface.h").is_file():
                return inc
    for base in (
        ROOT / "qairt",
        ROOT / "tooling" / "sdk" / "qairt",
        Path(r"C:\Qualcomm\AIStack\QAIRT"),
        Path(r"C:\Program Files\Qualcomm\AIStack\QAIRT"),
    ):
        if base.is_dir():
            for d in sorted(base.iterdir(), reverse=True):
                inc = d / "include" / "QNN"
                if (inc / "QnnInterface.h").is_file():
                    return inc
    return ROOT / "tooling" / "sdk" / "qairt" / "2.53.0.261127" / "include" / "QNN"


COMPILER = _discover_compiler()
QNN_INCLUDE = _discover_qnn_include()
CAPTURE_HEADERS = ROOT / "tooling" / "capture_headers"
NATIVE_DIR = ROOT / "native"
THIRD_PARTY_HEADERS = NATIVE_DIR / "third_party"
OUT_DIR = ROOT / "results" / "universal_hexagon_overlay"
EXE_PATH = OUT_DIR / "universal_hexagon_overlay.exe"
PORTABLE_BIN_EXE = ROOT / "bin" / "universal_hexagon_overlay.exe"
TRAY_EXE_PATH = ROOT / "HexEn.exe"

MODEL_CONFIGS = {
    "unified": ROOT / "results" / "teacher_hexagon_v35" / "v35_unified_ladder",
    "unified_preseta": ROOT / "results" / "teacher_hexagon_v35_preseta" / "v35_preseta_unified_ladder",
    "unified_4k": ROOT / "results" / "teacher_hexagon_v35" / "v35_4k_ref_ladder",
    "unified_preseta_4k": ROOT / "results" / "teacher_hexagon_v35_preseta" / "v35_preseta_4k_ref_ladder",
    "v8": ROOT / "results" / "student_v8_apex_worker_r3" / "hexagon",
    # V3.5 Optimized 1-Pass Pure-Hexagon (SmoothQuant + Gelu + U8-skip + W4/W8 ViT, 0% GPU, <3% CPU)
    "teacher_v35_384": ROOT / "results" / "teacher_hexagon_v35" / "v35_pure_384_turbo",
    "teacher_v35_384_hq": ROOT / "results" / "teacher_hexagon_v35" / "v35_pure_384_hq",
    "teacher_v35_512": ROOT / "results" / "teacher_hexagon_v35" / "v35_pure_512_turbo",
    "teacher_v35_640": ROOT / "results" / "teacher_hexagon_v35" / "v35_pure_640_turbo",
    "teacher_v35_640_hq": ROOT / "results" / "teacher_hexagon_v35" / "v35_pure_640_hq",
    # V3.5 Single-Graph Concatenated 2x-Pass Pure-Hexagon (1 QNN call, 100% shared 114.14M weights!)
    "teacher_v35_2x_384": ROOT / "results" / "teacher_hexagon_v35" / "v35_2x_384_ultra",
    "teacher_v35_2x_384_hq": ROOT / "results" / "teacher_hexagon_v35" / "v35_2x_384_hq",
    "teacher_v35_2x_512": ROOT / "results" / "teacher_hexagon_v35" / "v35_2x_384_512_turbo",
    "teacher_v35_2x_640": ROOT / "results" / "teacher_hexagon_v35" / "v35_2x_384_640_turbo",
    # V3 & V2 & Hybrid & Student baselines (immutable)
    "teacher_pure_v3": ROOT / "results" / "teacher_hexagon_v3" / "v3_pure_384_turbo",
    "teacher_pure_512_v3": ROOT / "results" / "teacher_hexagon_v3" / "v3_pure_512_turbo",
    "teacher_pure_640_v3": ROOT / "results" / "teacher_hexagon_v3" / "v3_pure_640_turbo",
    "teacher_pure": ROOT / "results" / "teacher_hexagon_v2" / "v2_pure_384_golden",
    "teacher_pure_512_turbo": ROOT / "results" / "teacher_hexagon_v2" / "v2_pure_512_turbo",
    "teacher_pure_512": ROOT / "results" / "teacher_hexagon_v2" / "v2_pure_512_golden",
    "teacher_pure_640": ROOT / "results" / "teacher_hexagon_v2" / "v2_pure_640_turbo",
    "teacher_pure_640_hq": ROOT / "results" / "teacher_hexagon_v2" / "v2_pure_640_golden",
    "teacher_fast": ROOT / "results" / "teacher_hexagon_opt" / "real_hybrid_384",
    "teacher_512": ROOT / "results" / "teacher_hexagon_opt" / "real_hybrid_512",
    "teacher": ROOT / "results" / "teacher_hexagon_opt" / "real_hybrid_640",
    "teacher2x": ROOT / "results" / "teacher_hexagon_opt" / "real_hybrid_640",
    "v7": ROOT / "results" / "returnal_suit_lighting_capture" / "student_v7_apex_worker" / "hexagon",
    "v6": ROOT / "results" / "returnal_suit_lighting_capture" / "student_v6_hmx64_worker" / "hexagon",
}

DEFAULT_THREADS = {
    "unified": 4,                 # Unified Preset-B 5-Res 1x+2x Hexagon V81 Ladder (12 live presets, 0-ms switching + Insert UI!)
    "unified_preseta": 4,         # Unified Preset-A (71-blk, 145.8M) 5-Res 1x+2x Hexagon V81 Ladder (12 live presets + Insert UI!)
    "unified_4k": 8,              # Preset-B 4K Still-Image Reference Ladder (high-res monolithic + 3840x2160 1x/2x tiled ref)
    "unified_preseta_4k": 8,      # Preset-A 4K Still-Image Reference Ladder (high-res monolithic + 3840x2160 1x/2x tiled ref)
    "teacher_v35_384": 4,         # V3.5 1x 384x224 Turbo (8.85 ms / 113 Hz NPU, 70.7 MB, fastest --sync!)
    "teacher_v35_384_hq": 4,      # V3.5 1x 384x224 HQ (9.83 ms / 102 Hz NPU, 45.5/41.8 dB sub-10ms sweet spot!)
    "teacher_v35_512": 4,         # V3.5 1x 512x288 Turbo (14.67 ms / 68 Hz NPU, 74.6 MB, 47.1/38.8 dB!)
    "teacher_v35_640": 4,         # V3.5 1x 640x360 Turbo (22.58 ms / 44 Hz NPU, 79.9 MB, 44.8/39.6 dB native DLSS 5!)
    "teacher_v35_640_hq": 4,      # V3.5 1x 640x360 HQ (23.74 ms / 42 Hz NPU, 47.5/38.9 dB native DLSS 5 HQ!)
    "teacher_v35_2x_384": 4,      # V3.5 2x Single-Graph 384->384 Ultra (20.08 ms / 50 Hz NPU, 80.5 MB shared!)
    "teacher_v35_2x_384_hq": 4,   # V3.5 2x Single-Graph 384->384 HQ (20.77 ms / 48 Hz NPU, 128 MB shared W8!)
    "teacher_v35_2x_512": 4,      # V3.5 2x Single-Graph 384->512 (29.61 ms / 34 Hz NPU, 85.1 MB shared!)
    "teacher_v35_2x_640": 4,      # V3.5 2x Single-Graph 384->640 (43.76 ms / 23 Hz NPU, 91.5 MB shared native 640!)
    "teacher_pure_v3": 4,         # V3 Pure Hexagon 384x224 (10.7 ms / 93 Hz NPU, 43.6 dB, fastest --sync lockstep!)
    "teacher_pure_512_v3": 4,     # V3 Pure Hexagon 512x288 (17.9 ms / 56 Hz NPU, 44.0/38.2 dB, 7.2x less spill!)
    "teacher_pure_640_v3": 4,     # V3 Pure Hexagon 640x360 (25.9 ms / 39 Hz NPU, 45.5/40.4 dB native DLSS 5!)
    "teacher_pure": 4,            # 100% Pure Hexagon V81 384x224 (12.0 ms / 84 Hz NPU, 43.4 dB, <5% CPU, 0% GPU)
    "teacher_pure_512_turbo": 4,  # 100% Pure Hexagon V81 512x288 (16.7 ms / 60 Hz NPU, 43.6 dB, <5% CPU, 0% GPU)
    "teacher_pure_512": 4,        # 100% Pure Hexagon V81 512x288 (20.1 ms / 50 Hz NPU, 45.1 dB, <5% CPU, 0% GPU)
    "teacher_pure_640": 4,        # 100% Pure Hexagon V81 640x360 Native DLSS 5 (24.2 ms / 41 Hz NPU, 44.9 dB, <5% CPU, 0% GPU)
    "teacher_pure_640_hq": 4,     # 100% Pure Hexagon V81 640x360 Native DLSS 5 HQ (30.0 ms / 33 Hz NPU, 47.6 dB, <5% CPU, 0% GPU)
    "teacher_fast": 6,            # 384x224 Hybrid (5.2 ms NPU, leaves 12 Oryon cores free for games)
    "teacher_512": 8,             # 512x288 Hybrid (8.8 ms NPU, leaves 10 Oryon cores free for games)
    "teacher": 10,                # 640x360 Hybrid (11.9 ms NPU, leaves 8 Oryon cores free for games)
    "teacher2x": 10,              # 640x360 2x Hybrid
    "v8": 8,
    "v7": 8,
    "v6": 8,
}

SOURCES = [
    NATIVE_DIR / "universal_hexagon_overlay.cpp",
    NATIVE_DIR / "unified_overlay_panel.hpp",
    NATIVE_DIR / "panel_strips.hpp",
    ROOT / "docs" / "images" / "hexen_logo_wordmark.png",
    NATIVE_DIR / "overlay_post_view.hpp",
    NATIVE_DIR / "hdr_pipeline.hpp",
    NATIVE_DIR / "foveated_nr.hpp",
    NATIVE_DIR / "overlay_extras.hpp",
    NATIVE_DIR / "thermal_pacing.hpp",
    NATIVE_DIR / "overlay_tray.hpp",
    NATIVE_DIR / "hexen.ico",
    NATIVE_DIR / "hwinfo_power.hpp",
    NATIVE_DIR / "overlay_idle.hpp",
    NATIVE_DIR / "gpu_readback.hpp",
    NATIVE_DIR / "wgc_capture.hpp",
    NATIVE_DIR / "hybrid_shader.hpp",
    NATIVE_DIR / "live_hybrid.hpp",
    NATIVE_DIR / "gpu_antiflicker.hpp",
    NATIVE_DIR / "async_vulkan.hpp",
    NATIVE_DIR / "vk_ion_ring.hpp",
    NATIVE_DIR / "vk_clock.hpp",
    NATIVE_DIR / "vk_contention_policy.hpp",
    NATIVE_DIR / "late_apex_telemetry.hpp",
    NATIVE_DIR / "late_apex_policy.hpp",
    NATIVE_DIR / "correction_ring.hpp",
    NATIVE_DIR / "soc_governor.hpp",
    NATIVE_DIR / "frame_lifecycle.hpp",
    NATIVE_DIR / "vk_input_producer.hpp",
    NATIVE_DIR / "vk_dx12_input_producer.hpp",
    NATIVE_DIR / "vk_recovery.hpp",
    NATIVE_DIR / "vk_selfcheck.hpp",
    NATIVE_DIR / "vulkan_apex.hpp",
    NATIVE_DIR / "vulkan_apex.cpp",
    NATIVE_DIR / "vk_flow_steps.hpp",
    NATIVE_DIR / "vk_slipstream.hpp",
    NATIVE_DIR / "vk_apex_proxy.comp",
    NATIVE_DIR / "vk_apex_ion_lift.comp",
    NATIVE_DIR / "vk_apex_flow.comp",
    NATIVE_DIR / "vk_apex_fs.vert",
    NATIVE_DIR / "vk_apex_reconstruct.frag",
    NATIVE_DIR / "vk_flow_luma.comp",
    NATIVE_DIR / "vk_flow_pyr.comp",
    NATIVE_DIR / "vk_flow_match_q.comp",
    NATIVE_DIR / "vk_flow_match_h.comp",
    NATIVE_DIR / "vk_flow_match_f.comp",
    NATIVE_DIR / "effect_cadence.hpp",
    NATIVE_DIR / "frame_pipeline.hpp",
    NATIVE_DIR / "fse_standdown.hpp",
    NATIVE_DIR / "borderless_autolock.hpp",
    NATIVE_DIR / "gpu_auto_hysteresis.hpp",
    NATIVE_DIR / "look_presets.hpp",
    NATIVE_DIR / "coop_link.hpp",
    NATIVE_DIR / "coop_alignment.hpp",
    NATIVE_DIR / "pipeline_panel.hpp",
    NATIVE_DIR / "dx12_hybrid.hpp",
    NATIVE_DIR / "dx12_flow_steps.hpp",
    NATIVE_DIR / "slipstream.hpp",
    NATIVE_DIR / "dx12_queue_trace.hpp",
    NATIVE_DIR / "submission_window.hpp",
    NATIVE_DIR / "camera_alignment.hpp",
    NATIVE_DIR / "presentation_policy.hpp",
    NATIVE_DIR / "sync_midpoint.hpp",
    NATIVE_DIR / "motion_field.hpp",
    NATIVE_DIR / "motion_session.hpp",
    NATIVE_DIR / "standalone_frames.hpp",
    NATIVE_DIR / "regional_motion.hpp",
    NATIVE_DIR / "qnn_ion_shm.hpp",
    NATIVE_DIR / "qnn_partition.hpp",
    NATIVE_DIR / "qnn_dep_check.hpp",
    NATIVE_DIR / "universal_teacher_engine.hpp",
    NATIVE_DIR / "local_motion.hpp",
    NATIVE_DIR / "flow_steps.hpp",
    NATIVE_DIR / "neural_history.hpp",
    NATIVE_DIR / "pan_recovery.hpp",
    NATIVE_DIR / "lift_quant.hpp",
    NATIVE_DIR / "correction_cadence.hpp",
    NATIVE_DIR / "pipeline_quality.hpp",
    NATIVE_DIR / "pipeline_auto.hpp",
    NATIVE_DIR / "returnal_fast_pool.hpp",
    NATIVE_DIR / "composition_queue.hpp",
    NATIVE_DIR / "neu_player_trial.hpp",
    NATIVE_DIR / "partition_abort.hpp",
    NATIVE_DIR / "vk_correction_pacing.hpp",
    NATIVE_DIR / "npu_recovery.hpp",
    NATIVE_DIR / "overlap_recovery.hpp",
    NATIVE_DIR / "sync_cadence.hpp",
    NATIVE_DIR / "sync_overlap.hpp",
    NATIVE_DIR / "sync_selfcheck.hpp",
    NATIVE_DIR / "sync_audit.hpp",
    THIRD_PARTY_HEADERS / "json.hpp",
]


def resolve_default_bundle(model_key: str) -> Path:
    """Resolve default model directory, preferring user-onboarded bundles in models/ before local results/."""
    def _ready(p: Path) -> bool:
        return (p / "context" / "context.bin").is_file()

    if model_key == "unified":
        models_dir = ROOT / "models"
        ordered = []
        if detect_host_htp_arch() == "v73":
            ordered.extend([
                models_dir / "dlss5_presetb_unified_v73",
                models_dir / "dlss5_preseta_unified_v73",
            ])
        ordered.extend([
            models_dir / "dlss5_presetb_unified",
            MODEL_CONFIGS["unified"],
            models_dir / "dlss5_preseta_unified",
        ])
        if models_dir.is_dir():
            ordered.extend(sorted(d for d in models_dir.iterdir() if d.is_dir()
                                  and not d.name.endswith(("_narrow", "_clipped"))))
        ordered.append(MODEL_CONFIGS["unified_preseta"])
        for cand in ordered:
            if _ready(cand):
                return cand
        return models_dir / "dlss5_presetb_unified"

    if model_key == "unified_preseta":
        for cand in (ROOT / "models" / "dlss5_preseta_unified", MODEL_CONFIGS["unified_preseta"]):
            if _ready(cand):
                return cand
        return ROOT / "models" / "dlss5_preseta_unified"

    if model_key == "unified_4k":
        for cand in (ROOT / "models" / "dlss5_presetb_4k_ref", MODEL_CONFIGS["unified_4k"]):
            if _ready(cand):
                return cand
        return ROOT / "models" / "dlss5_presetb_4k_ref"

    if model_key == "unified_preseta_4k":
        for cand in (ROOT / "models" / "dlss5_preseta_4k_ref", MODEL_CONFIGS["unified_preseta_4k"]):
            if _ready(cand):
                return cand
        return ROOT / "models" / "dlss5_preseta_4k_ref"

    return MODEL_CONFIGS[model_key]


def overlay_compile_command(compiler: Path, source: Path, output: Path) -> list[str]:
    inc_flags = [
        f"-I{QNN_INCLUDE}",
        f"-I{THIRD_PARTY_HEADERS}",
        f"-I{NATIVE_DIR}",
    ]
    if CAPTURE_HEADERS.is_dir():
        inc_flags.append(f"-I{CAPTURE_HEADERS}")
    return [
        str(compiler),
        "-std=c++17",
        "-O3",
        "-ffp-contract=off",
        # Keep the builder's absolute checkout path (and user name) out of __FILE__ strings.
        f"-ffile-prefix-map={ROOT}=.",
        "-static",
        "-municode",
        "-Wl,--stack,8388608",
        "-march=armv8.6-a+fp16+dotprod+i8mm",
        "-D_WIN32_WINNT=0x0A00",
        *inc_flags,
        str(source),
        "-o",
        str(output),
        "-lbcrypt",
        "-lpsapi",
        "-ld3d11",
        "-ld3d12",
        "-ldxgi",
        "-ldcomp",
        "-ldwmapi",
        "-lruntimeobject",
        "-lole32",
        "-luuid",
        "-lwindowscodecs",
        "-lpdh",
        "-lpowrprof",
        "-lgdi32",
        "-luser32",
        "-lshell32",
        "-lversion",
        "-ladvapi32",
    ]


def _prepare_vulkan_apex_build(compiler: Path, work_dir: Path) -> tuple[list[str], Path | None]:
    """Compile Vulkan 1.4 Apex SPIR-V shaders & vulkan_apex.o when Vulkan headers + glslang exist.

    Zero static link dependency on vulkan-1.dll: vulkan_apex.cpp uses VK_NO_PROTOTYPES and
    loads vulkan-1.dll dynamically at runtime, falling back gracefully if absent.
    """
    try:
        from scripts import async_vulkan as avk
        vk_inc = avk.discover_vulkan_include()
        if not vk_inc or not vk_inc.is_dir():
            return [], None
        spv_dir = OUT_DIR / "vk_apex_spv"
        spv_dir.mkdir(parents=True, exist_ok=True)
        shader_srcs = [
            NATIVE_DIR / "vk_apex_proxy.comp",
            NATIVE_DIR / "vk_apex_ion_lift.comp",
            NATIVE_DIR / "vk_apex_flow.comp",
            NATIVE_DIR / "vk_apex_fs.vert",
            NATIVE_DIR / "vk_apex_reconstruct.frag",
            NATIVE_DIR / "vk_flow_luma.comp",
            NATIVE_DIR / "vk_flow_pyr.comp",
            NATIVE_DIR / "vk_flow_match_q.comp",
            NATIVE_DIR / "vk_flow_match_h.comp",
            NATIVE_DIR / "vk_flow_match_f.comp",
        ]
        expected_spvs = [
            spv_dir / f"{name}.hpp"
            for name in (
                "vkApexProxyBox", "vkApexProxyBoxNoSubgroup", "vkApexProxyFallback", "vkApexIonLift",
                "vkApexFlow", "vkApexFlowWide", "vkApexFlowCatchup", "vkApexFlowCatchup8x8", "vkApexFsVert", "vkApexReconstruct", "vkApexWarp",
                "vkFlowLumaUma", "vkFlowLumaImg", "vkFlowPyr", "vkFlowBrightL0",
                "vkFlowMatchQ", "vkFlowMatchH", "vkFlowMatchF",
            )
        ]
        max_src_mtime = max(p.stat().st_mtime for p in shader_srcs)
        if not all(p.is_file() and p.stat().st_mtime >= max_src_mtime for p in expected_spvs):
            avk.apex_shaders(spv_dir)
        vk_flags = [
            "-DHEXEN_ASYNC_VK",
            "-DHEXEN_VK_APEX",
            "-DHEXEN_VK_APEX_STANDALONE_FACTORY",
            f"-I{vk_inc}",
            f"-I{spv_dir}",
        ]
        vk_obj = work_dir / "vulkan_apex.o"
        base_cmd = overlay_compile_command(compiler, NATIVE_DIR / "vulkan_apex.cpp", vk_obj)
        obj_flags = [s for s in base_cmd[:base_cmd.index("-o") - 1] if not s.startswith("-Wl,") and s != "-municode"]
        subprocess.run(
            [*obj_flags, "-DUNICODE", "-D_UNICODE", *vk_flags, "-c",
             str(NATIVE_DIR / "vulkan_apex.cpp"), "-o", str(vk_obj)],
            cwd=ROOT, check=True,
        )
        return vk_flags, vk_obj
    except Exception as ex:
        print(f"[build] Vulkan 1.4 Apex skipped ({ex}); building DX12/DX11 overlay.", flush=True)
        return [], None


def compile_overlay_image(compiler: Path, output: Path, *, windowed: bool = False) -> None:
    """Link the multi-DPI application icon (and Vulkan 1.4 Apex when available) into both entry points."""
    windres = compiler.with_name("aarch64-w64-mingw32-windres.exe")
    if not windres.exists():
        windres = compiler.with_name("windres.exe")
    with tempfile.TemporaryDirectory(dir=output.parent) as work:
        work_p = Path(work)
        rc=work_p/"hexen.rc"
        obj=work_p/"hexen.o"
        rc.write_text('101 ICON "hexen.ico"\n102 RCDATA "../docs/images/hexen_logo_wordmark.png"\n',encoding="ascii")
        subprocess.run([windres,"-i",rc,"-O","coff","-o",obj],cwd=NATIVE_DIR,check=True)
        vk_flags, vk_obj = _prepare_vulkan_apex_build(compiler, work_p)
        command=overlay_compile_command(compiler,NATIVE_DIR/"universal_hexagon_overlay.cpp",output)
        if vk_flags and vk_obj is not None:
            o_idx = command.index("-o")
            command = [*command[:o_idx - 1], *vk_flags, command[o_idx - 1], str(vk_obj), *command[o_idx:]]
        subprocess.run([*command,obj,*(["-mwindows"] if windowed else [])],cwd=ROOT,check=True)


def publish_executable(image: Path, target: Path) -> None:
    """Install a finished image without asking a running tray to exit."""
    if target.is_symlink():
        raise ValueError("Refusing to replace a linked executable")
    try:
        os.replace(image, target)
    except PermissionError:
        if os.name != "nt" or not target.is_file() or target.is_symlink():
            raise
        # Windows permits renaming a mapped image on a local volume. Leave
        # the running process alone. A later launch will open the new binary.
        directory = OUT_DIR if target == ROOT / "HexEn.exe" else target.parent
        directory.mkdir(parents=True, exist_ok=True)
        backup = directory / f"{target.stem}.prev_{os.getpid()}_{time.time_ns()}.exe"
        target.rename(backup)
        try:
            os.replace(image, target)
        except BaseException:
            if not os.path.lexists(target):
                backup.rename(target)
            raise
        print("[build] Updated on disk. Exit and reopen the running overlay to use this build.")


def build_overlay(force: bool = False) -> Path:
    all_srcs_present = all(src.exists() for src in SOURCES)
    if not force:
        if PORTABLE_BIN_EXE.is_file():
            bin_mtime = PORTABLE_BIN_EXE.stat().st_mtime
            if (not all_srcs_present or all(src.stat().st_mtime <= bin_mtime for src in SOURCES)
                    or matches_portable_build(PORTABLE_BIN_EXE, SOURCES)):
                return PORTABLE_BIN_EXE
        if EXE_PATH.exists() and all_srcs_present:
            exe_mtime = EXE_PATH.stat().st_mtime
            if all(src.stat().st_mtime <= exe_mtime for src in SOURCES):
                return EXE_PATH

    target_exe = PORTABLE_BIN_EXE if ((ROOT / "bin").is_dir() and not OUT_DIR.is_dir()) else EXE_PATH
    target_dir = target_exe.parent
    target_dir.mkdir(parents=True, exist_ok=True)

    compiler = _discover_compiler()
    if not compiler.exists():
        raise FileNotFoundError(
            f"ARM64 clang++ not found (checked {compiler} and PATH). "
            "Install llvm-mingw (ucrt-aarch64) or set HEXEN_CXX."
        )
    tmp_exe = target_dir / "universal_hexagon_overlay.tmp.exe"
    for prev in target_dir.glob("universal_hexagon_overlay.prev_*.exe"):
        try:
            prev.unlink()
        except OSError:
            pass
    if tmp_exe.exists():
        try:
            tmp_exe.unlink()
        except OSError:
            pass
    print(f"[build] Compiling {target_exe.relative_to(ROOT)}...", flush=True)
    compile_overlay_image(compiler,tmp_exe)
    publish_executable(tmp_exe, target_exe)
    print("[build] Done.", flush=True)
    return target_exe


def build_tray_exe(force: bool = False) -> Path:
    """Build or reuse the root windowed HexEn.exe tray/desktop executable."""
    target = TRAY_EXE_PATH
    if target.is_symlink():
        raise ValueError("Refusing to replace a linked executable.")
    all_srcs_present = all(src.exists() for src in SOURCES)
    if not force and target.is_file():
        exe_mtime = target.stat().st_mtime
        if (not all_srcs_present or all(src.stat().st_mtime <= exe_mtime for src in SOURCES)
                or matches_portable_build(target, SOURCES)):
            return target

    compiler = _discover_compiler()
    if not compiler.exists():
        raise FileNotFoundError(
            f"ARM64 clang++ not found (checked {compiler} and PATH). "
            "Install llvm-mingw (ucrt-aarch64) or set HEXEN_CXX."
        )
    print(f"[build] Compiling {target.relative_to(ROOT)}...", flush=True)
    with tempfile.TemporaryDirectory(dir=ROOT) as scratch:
        image = Path(scratch) / "HexEn.exe"
        compile_overlay_image(compiler, image, windowed=True)
        publish_executable(image, target)
    print("[build] Done.", flush=True)
    return target


class _MONITORINFO(ctypes.Structure):
    _fields_ = [
        ("cbSize", wintypes.DWORD),
        ("rcMonitor", wintypes.RECT),
        ("rcWork", wintypes.RECT),
        ("dwFlags", wintypes.DWORD),
    ]


def _enable_dpi_awareness() -> None:
    try:
        # DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 = (DPI_AWARENESS_CONTEXT)-4
        ctypes.windll.user32.SetProcessDpiAwarenessContext(ctypes.c_void_p(-4))
    except Exception:
        pass


def _process_name(pid: int) -> str:
    PROCESS_QUERY_LIMITED_INFORMATION = 0x1000
    k32 = ctypes.windll.kernel32
    h = k32.OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, False, pid)
    if not h:
        return "?"
    try:
        buf = ctypes.create_unicode_buffer(512)
        sz = wintypes.DWORD(len(buf))
        if k32.QueryFullProcessImageNameW(h, 0, buf, ctypes.byref(sz)):
            return Path(buf.value).name
        return "?"
    finally:
        k32.CloseHandle(h)


def enumerate_windows() -> list[dict]:
    _enable_dpi_awareness()
    u32 = ctypes.windll.user32
    dwm = ctypes.windll.dwmapi
    DWMWA_CLOAKED = 14
    MONITOR_DEFAULTTONEAREST = 2

    windows: list[dict] = []
    EnumProc = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)

    def callback(hwnd: int, _lparam: int) -> bool:
        if not u32.IsWindowVisible(hwnd) or u32.IsIconic(hwnd):
            return True
        cloaked = wintypes.DWORD(0)
        if dwm.DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, ctypes.byref(cloaked), ctypes.sizeof(cloaked)) == 0:
            if cloaked.value != 0:
                return True
        length = u32.GetWindowTextLengthW(hwnd)
        if length <= 0:
            return True
        title_buf = ctypes.create_unicode_buffer(length + 1)
        u32.GetWindowTextW(hwnd, title_buf, length + 1)
        title = title_buf.value.strip()
        if not title:
            return True

        cr = wintypes.RECT()
        if not u32.GetClientRect(hwnd, ctypes.byref(cr)):
            return True
        cw, ch = cr.right - cr.left, cr.bottom - cr.top
        if cw < 160 or ch < 120:
            return True

        pid = wintypes.DWORD(0)
        u32.GetWindowThreadProcessId(hwnd, ctypes.byref(pid))
        if pid.value == os.getpid():
            return True

        hm = u32.MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST)
        mi = _MONITORINFO()
        mi.cbSize = ctypes.sizeof(_MONITORINFO)
        fullscreen = False
        if hm and u32.GetMonitorInfoW(hm, ctypes.byref(mi)):
            mw = mi.rcMonitor.right - mi.rcMonitor.left
            mh = mi.rcMonitor.bottom - mi.rcMonitor.top
            fullscreen = (cw >= mw - 4) and (ch >= mh - 4)

        windows.append({
            "hwnd": int(hwnd),
            "pid": int(pid.value),
            "proc": _process_name(int(pid.value)),
            "title": title,
            "width": cw,
            "height": ch,
            "fullscreen": fullscreen,
        })
        return True

    u32.EnumWindows(EnumProc(callback), 0)
    return windows


def _skyrim_fullscreen_requested(ini: Path) -> bool:
    """Read only the Display section. Borderless is ignored in fullscreen mode."""
    try:
        raw = ini.read_bytes()
    except OSError:
        return False
    encoding = "utf-16" if raw.startswith((b"\xff\xfe", b"\xfe\xff")) else "utf-8-sig"
    display = False
    for line in raw.decode(encoding, errors="replace").splitlines():
        line = line.partition(";")[0].partition("#")[0].strip().lower()
        if line.startswith("["):
            display = line == "[display]"
        elif display and re.fullmatch(r"bfull\s+screen\s*=\s*1", line):
            return True
    return False


def print_windows(windows: list[dict]) -> None:
    print("\nAvailable Windows:")
    for i, w in enumerate(windows, 1):
        # Client size cannot distinguish borderless from exclusive fullscreen.
        kind = "Screen-size" if w["fullscreen"] else "Windowed   "
        print(f"  [{i:2d}] {kind} {w['width']:4d}x{w['height']:<4d}  {w['proc']:<26s}  \"{w['title']}\" (PID {w['pid']})")
    print("  [ m] Monitor-wide mode (captures Monitor 0 by default, use borderless or windowed mode)")
    print("  [ a] Active window lock (focus your app in 2.5s, or press Ctrl+Alt+F6 anytime to re-lock)")
    print("  [ r] Refresh list   |   [ q] Quit")


def _start_tray(cmd: list[str], env: dict | None) -> int:
    """Return to the terminal when the tray and the V81 worker have both started."""
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile(dir=OUT_DIR, prefix="tray-", suffix=".log", delete=False) as stream:
        log = Path(stream.name)
        child = subprocess.Popen(cmd, cwd=ROOT, env=env, creationflags=subprocess.CREATE_NO_WINDOW,
                                 stdin=subprocess.DEVNULL, stdout=stream, stderr=subprocess.STDOUT)
    deadline = time.monotonic() + 30
    while True:
        code = child.poll()
        status = log.read_bytes()[-16384:].decode(errors="replace")
        if code is not None:
            if code == 0 and "[tray] existing instance" in status:
                print("[HexEn] Reopened the running tray controls.")
                log.unlink(missing_ok=True)
                return 0
            print(status[-1600:] or "Tray process exited during startup.", file=sys.stderr)
            try:
                from scripts.check_dependencies import emit_failure_telemetry
                emit_failure_telemetry("tray_startup", status[-800:] or "Tray process exited during startup.", exit_code=code)
            except Exception:
                pass
            return code or 1
        if "[tray] waiting for weights" in status:
            print("[HexEn] Click the X in the notification area to import your weights.")
            return 0
        if re.search(r"\[overlay\] Hexagon V\d+ ready:", status):
            print("[HexEn] Tray ready. Click the icon for controls. Ctrl+Alt+F8 toggles enhancement.")
            return 0
        if time.monotonic() >= deadline:
            print(f"[HexEn] Tray startup still pending (PID {child.pid}). Check {log}", file=sys.stderr)
            try:
                from scripts.check_dependencies import emit_failure_telemetry
                emit_failure_telemetry("tray_startup_timeout", status[-800:] or "Tray startup timed out after 30s.", exit_code=1)
            except Exception:
                pass
            return 1
        time.sleep(0.12)


def _run_overlay(cmd: list[str], bundle: Path, sdk_htp: bool | None, energy_log: Path | None = None, *, native_power: bool = False) -> int:
    # True and False force a specific runtime. Auto respects an explicit
    # parent DSP path, then prefers the matching V81 skeleton and catalog.
    env = None
    if sdk_htp is True or (sdk_htp is None and not os.environ.get("ADSP_LIBRARY_PATH")):
        lib, _ = resolve_runtime_sdk()
        try:
            if lib is None:
                raise FileNotFoundError("QAIRT SDK not found")
            env = sdk_htp_environment(lib)
        except OSError as exc:
            if sdk_htp:
                print(f"[HexEn] {exc}", file=sys.stderr)
                return 1
        else:
            arch_lbl = detect_host_htp_arch().upper()
            print(f"[HexEn] Using the QAIRT SDK {arch_lbl} runtime for this launch only.", flush=True)
    elif sdk_htp is False and os.environ.get("ADSP_LIBRARY_PATH"):
        env = os.environ.copy()
        env.pop("ADSP_LIBRARY_PATH", None)
    if "--tray" in cmd:
        return _start_tray(cmd, env)
    if energy_log is None:
        code = subprocess.run(cmd, cwd=str(ROOT), env=env).returncode
    else:
        from scripts.benchmark_sustained_session import TelemetrySampler, correction_energy
        sampler = TelemetrySampler(native_exe=Path(cmd[0])) if native_power else TelemetrySampler()
        try:
            sampler.start()
            code = subprocess.run(cmd, cwd=str(ROOT), env=env).returncode
        finally:
            sampler.stop()
        if not code:
            session = json.loads(energy_log.read_bytes())
            energy = correction_energy(session, sampler.snapshot_samples())
            session["correction_energy"] = energy
            with tempfile.NamedTemporaryFile("w", encoding="utf-8", dir=energy_log.parent, delete=False) as tmp:
                json.dump(session, tmp, indent=2)
                tmp.write("\n")
            Path(tmp.name).replace(energy_log)
            readings = ", ".join(f"{key} {v['gross_mj_per_fresh']:.2f} mJ" for key, v in energy["rails"].items())
            print("[HexEn] Gross energy per fresh correction:", readings or "unavailable (insufficient data)")
    if code:
        u32 = code & 0xFFFFFFFF
        print(f"[HexEn] Overlay exited with code {code} / 0x{u32:08X}.", file=sys.stderr)
        if u32 == 0xC0000005:
            flag = " --sdk-htp" if env and env.get("ADSP_LIBRARY_PATH") else ""
            print(f"[HexEn] Access violation. Run Check-System.cmd --live{flag} to test HTP startup "
                  "without loading a model or starting capture.", file=sys.stderr)
        try:
            from scripts.check_dependencies import emit_failure_telemetry
            emit_failure_telemetry(
                "overlay_run",
                f"Overlay exited with code {code} (0x{u32:08X})",
                exit_code=code,
                bundle_dir=bundle if bundle and bundle.exists() else None,
            )
        except Exception:
            pass
    return code


def main() -> int:
    # A single window title with an unsupported character must not prevent
    # selection of any game on a legacy Windows console or redirected output.
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(errors="backslashreplace")
    ap = argparse.ArgumentParser(description="Universal CPU+Hexagon V81 Click-Through Overlay Launcher")
    htp = ap.add_mutually_exclusive_group()
    htp.add_argument("--sdk-htp", dest="sdk_htp", action="store_true",
                     help="Require the QAIRT SDK V81 runtime and catalog (preferred automatically when installed)")
    htp.add_argument("--system-htp", dest="sdk_htp", action="store_false",
                     help="Use the system HTP runtime, ignoring a parent ADSP_LIBRARY_PATH for this launch")
    ap.set_defaults(sdk_htp=None)
    ap.add_argument("--model", choices=list(MODEL_CONFIGS.keys()), default="unified",
                    metavar="{unified,unified_preseta,unified_4k,unified_preseta_4k}",
                    help="Model on Hexagon V81: 'unified' (Preset B 1x+2x ladder, default), 'unified_preseta' (Preset A), 'unified_4k', or 'unified_preseta_4k'")
    ap.add_argument("--config", "--model-dir", dest="config", type=Path, default=None,
                    help="Custom Hexagon model or user-converted DLSS 5 bundle directory (overrides --model)")
    ap.add_argument("--attention", choices=attention_modes.MODES,
                    help="Select a compiled global attention variant for this launch (default: stock).")
    ap.add_argument("--preset", type=str, default=None,
                    help="Initial ladder preset for unified bundles (e.g. 1x_320, 1x_384, 1x_448, 1x_512, 1x_640, 2x_320_384, 2x_384_512, 2x_384_640)")
    ap.add_argument("--all-models", action="store_true",
                    help="Include experimental/lab model directories in the UI Models picker")
    ap.add_argument("--all-presets", action="store_true",
                    help="Show all raw manifest presets in the UI Presets tab, including redundant same-grid rungs")
    ap.add_argument("--hide-menu", action="store_true",
                    help="Start with the interactive 1x/2x control panel hidden (press Insert or Ctrl+Alt+M anytime to toggle)")
    panel_size = ap.add_mutually_exclusive_group()
    panel_size.add_argument("--compact-panel", action="store_true",
                            help="Start with compact controls, preset stepping and capture status")
    panel_size.add_argument("--mini-panel", action="store_true",
                    help="Start the control panel collapsed into a compact 244x28 corner Mini-Pill (Ctrl+Alt+N to toggle)")
    ap.add_argument("--list", action="store_true", help="List visible candidate windows and exit")
    ap.add_argument("--title", type=str, default=None, help="Attach to first window whose title contains this substring")
    ap.add_argument("--pid", type=int, default=None, help="Attach to window belonging to this PID")
    ap.add_argument("--hwnd", type=int, default=None, help="Attach directly to decimal HWND")
    ap.add_argument("--monitor", nargs="?", const=0, type=int, default=None, help="Whole-screen monitor-wide mode (index, default 0 — also the default when no target flag is given)")
    ap.add_argument("--pick", "--interactive", "-i", dest="pick", action="store_true", help="Open interactive window/monitor picker instead of defaulting to whole-screen Monitor 0")
    ap.add_argument("--active", action="store_true", help="Attach to currently focused foreground window after 2.5s")
    ap.add_argument("--native", action="store_true", help="Start in native full-resolution RGB JBU mode (default for new profiles)")
    ap.add_argument("--htp-motion",type=Path,help="Use a local V81 residual-motion bundle (experimental)")
    ap.add_argument("--frame-gen-only",action="store_true",
                    help="Standalone WGC frame generation. No model or QAIRT required.")
    ap.add_argument("--frame-gen-mode",choices=("interpolate","warp"),default=None,
                    help="Standalone frame-gen backend: interpolate (default CPU midpoint) or warp (zero-added-latency GPU DX12 Framewarp, HDR+SDR).")
    ap.add_argument("--frame-gen-warp",action="store_true",
                    help="Shorthand for --frame-gen-only --frame-gen-mode warp.")
    ap.add_argument("--sync-frame-gen",action=argparse.BooleanOptionalAction,default=None,
                    help="Experimental interpolation of finished Sync frames. Adds latency.")
    ap.add_argument("--sync-cadence", action="store_true",
                    help="Lock Matched Sync display cadence to matching game/refresh intervals without timer waits.")
    ap.add_argument("--sync-overlap", action=argparse.BooleanOptionalAction, default=None,
                    help="Overlap next frame DX12 GPU proxy capture across 3 slots while Hexagon V81 computes (default: on).")
    ap.add_argument("--vk-sync-overlap", action=argparse.BooleanOptionalAction, default=None,
                    help="Overlap next frame Vulkan GPU proxy + ION lift across 3 slots while Hexagon V81 computes (default: off).")
    ap.add_argument("--foveate-area", action=argparse.BooleanOptionalAction, default=None,
                    help="Use per-cell QCOM hardware area box filtering for foveated grids on Vulkan (default: on; --no-foveate-area to opt out).")
    ap.add_argument("--dx12-foveate-area", action=argparse.BooleanOptionalAction, default=None,
                    help="Use continuous per-cell area box filtering for foveated grids on DX12 (default: on; --no-dx12-foveate-area to opt out).")
    ap.add_argument("--dx12-draw-timers", action=argparse.BooleanOptionalAction, default=None,
                    help="Off-by-default DX12 GPU draw timers: submit-to-start, GPU start-to-end, share >10ms (default: off).")
    ap.add_argument("--late-apex-shadow", action=argparse.BooleanOptionalAction, default=None,
                    help="r41 Step 1: Read-only late-selection shadow telemetry & long-draw preemption forensics (default: off).")
    ap.add_argument("--vk-late-apex", choices=("off", "shadow", "deferred"), default=None,
                    help="r41 Late Apex capture-decoupled pre-submit NPU latch on Vulkan Async (default: deferred; --no-vk-late-apex or --vk-late-apex off to opt out).")
    ap.add_argument("--no-vk-late-apex", action="store_true",
                    help="Disable Vulkan Async Late Apex deferred pre-submit waiting (equivalent to --vk-late-apex off).")
    ap.add_argument("--vk-late-apex-budget-ms", type=float, default=None,
                    help="r41 Late Apex max bounded pre-submit wait budget in ms (0..35, default: 28).")
    ap.add_argument("--dx12-inline-gpu-step", action=argparse.BooleanOptionalAction, default=None,
                    help="Node-1 async compute HLSL 3-level SAD short-step + catch-up on DX12 Overlap (default: on; --no-dx12-inline-gpu-step to opt out).")
    ap.add_argument("--dx12-early-pickup", action=argparse.BooleanOptionalAction, default=None,
                    help="Post-Present1/pre-WGC non-blocking proxy wake + steady ProxyRouter on DX12 Overlap (default: on; --no-dx12-early-pickup to opt out).")
    ap.add_argument("--sync-selfcheck", action=argparse.BooleanOptionalAction, default=None,
                    help="Permit Matched Sync on non-32.0.187.1 Adreno X2-90 + V81 drivers after a cached 6-frame offscreen HDR check (default: on)")
    ap.add_argument("--sync-sdr", action="store_true",
                    help="Enable experimental Matched Sync DX12 path for 8-bit SDR BGRA8 windows.")
    ap.add_argument("--effect-rate",choices=("quality","full","half","quarter","adaptive","adaptive-half"),
                    metavar="{quality,adaptive,adaptive-half}",
                    help="Manual Async with Local motion. Half+ (adaptive-half) targets every other capture and refreshes on changes.")
    ap.add_argument("--effect-prediction",action=argparse.BooleanOptionalAction,default=None,
                    help="Try experimental two-keyframe prediction at reduced rates")
    output = ap.add_mutually_exclusive_group()
    ap.add_argument("--camera-fov", type=int, choices=range(50,116), metavar="50..115",
                        help="Experimental Hybrid Local motion camera seed, horizontal degrees")
    output.add_argument("--presentation", choices=("auto","compatible","dx11","dx12","vulkan"),
                        help="Auto prefers DX12 Overlap for eligible windows; vulkan selects Vulkan 1.4 Apex; dx11 selects DX11 Hybrid; compatible forces padded CPU output.")
    router = ap.add_mutually_exclusive_group()
    router.add_argument("--dx12-backoff", action="store_true",
                        help="Timed adaptive DX12 with longer cooldowns for clustered timeouts.")
    router.add_argument("--dx12-overlap", action="store_true",
                        help="Timed predictive DX12 control. Offer a ready proxy during any busy slot wait.")
    router.add_argument("--dx12-predict", action="store_true",
                        help="Timed adaptive DX12 with predictive slot admission and timeout backoff.")
    router.add_argument("--dx12-adaptive", action="store_true",
                        help="Timed DX12 lab. Select split graphics or async compute for the neural inputs.")
    output.add_argument("--hybrid", action="store_true", help=argparse.SUPPRESS)
    output.add_argument("--opaque-dxgi", action="store_true", help=argparse.SUPPRESS)
    ap.add_argument("--fast", action="store_true", help="Explicitly start in fast RGB-gated NEON mode (overrides saved pref)")
    ap.add_argument("--sync", action="store_true", help="Synchronous 0-frame-lag lockstep mode (zero motion separation even on fast whip-pans; ~60-65 FPS on teacher_pure)")
    deadline = ap.add_mutually_exclusive_group()
    deadline.add_argument("--npu-deadline-hz", type=int, metavar="HZ",
                          help="Set the sync NPU budget to the source rate (15-240 Hz, default 60). Implies sync, no FPS cap.")
    deadline.add_argument("--no-npu-deadline", action="store_true",
                          help="Disable guarded duty cycling for this launch. Idle power savings stay enabled.")
    ap.add_argument("--async", dest="async_mode", action="store_true", help="Run Async across saved game profiles until you change Sync or exit")
    ap.add_argument("--legacy-bridge", action="store_true", help="Use legacy unaligned mixed-res bridge for A/B comparison (default: aligned active-rect)")
    warp = ap.add_mutually_exclusive_group()
    warp.add_argument("--framewarp-auto", dest="warp", action="store_const", const="--framewarp-auto",
                      help="Allow eligible DX12 Async windows to fill spare refreshes on steady pans.")
    warp.add_argument("--no-framewarp", dest="warp", action="store_const", const="--no-framewarp",
                      help="Disable Async Framewarp for this launch.")
    ap.add_argument("--refresh-lock", action="store_true",
                    help="Experimental Async DX12 Overlap producer alignment on steady refresh-paced sources.")
    ap.add_argument("--max-npu-hz", type=float, default=None, help="Optional async NPU cadence cap in Hz (e.g. 45.0; 0=uncapped)")
    ap.add_argument("--rpc-polling-us", type=int, default=None, help="Fixed FastRPC polling timeout in us. Overrides the 250 us staged 640 single-pass and 800 us short-strip B 2x_320 policies. Otherwise 1000 us.")
    ap.add_argument("--rpc-polling-pass2-us", type=int, default=None, help="Optional FastRPC polling timeout in us for 2x Pass 2 (default: same as Pass 1)")
    ap.add_argument("--rpc-control-latency-us", type=int, default=None, help="Optional FastRPC control latency hint in us (opt-in)")
    ap.add_argument("--npu-wakeup-prio", action=argparse.BooleanOptionalAction, default=None, help="Raise sleeping NPU coordinator thread wakeup priority/QoS (default: on)")
    ap.add_argument("--temporal-sigmoid-skip", action=argparse.BooleanOptionalAction, default=None, help="Bit-exact NEON temporal sigmoid fast path (default: on)")
    ap.add_argument("--reuse-published-history", action=argparse.BooleanOptionalAction, default=None, help="Retain immutable PublishedEffect as temporal history owner (default: on)")
    ap.add_argument("--park-bypass", action=argparse.BooleanOptionalAction, default=None, help="Park worker thread and stop hidden panel timer during Bypass (default: on)")
    ap.add_argument("--relax-idle-power", action=argparse.BooleanOptionalAction, default=None, help="Relax HTP DCVS/RPC polling vote after >=500 ms sustained Bypass/idle (default: on)")
    ap.add_argument("--fast-host-pipeline", action=argparse.BooleanOptionalAction, default=None, help="Zero-alloc persistent compose scratches, zero-copy row cache, NEON expand & fused downsample (default: on)")
    ap.add_argument("--fast-npu-lift", action=argparse.BooleanOptionalAction, default=None, help="Zero-copy Pass-1 proxy read and register-direct 16->32 NEON NPU lift (default: on)")
    ap.add_argument("--native-power", action="store_true", help="Use PDH, optional HWiNFO and battery discharge for --measure-energy")
    ap.add_argument("--measure-energy", action="store_true",
                    help="Sample Windows energy counters for --session-log and report gross mJ per fresh correction")
    ap.add_argument("--session-log", type=Path, default=None, help="Write sustained Present1(1) pacing & correction-age telemetry JSON")
    ap.add_argument("--session-seconds", type=int, default=0, help="Auto-exit cleanly after N seconds when --session-log is set (0=manual)")
    ap.add_argument("--capture", choices=["auto", "wgc", "dxgi"], default="auto",
                    help="Auto tries window then monitor WGC for a window target. Select dxgi explicitly for Desktop Duplication.")
    ap.add_argument("--force-borderless", action="store_true",
                    help="Convert a windowed target game into borderless fullscreen (helps DX9/DX11 games like Skyrim)")
    ap.add_argument("--tray", action="store_true", help="Stay in the notification area with the effect paused and panel hidden")
    ap.add_argument("--start-on", action="store_true", help="Enable full-screen enhancement immediately")
    ap.add_argument("--start-off", action="store_true", help="Start in Bypass mode (press Ctrl+Alt+F8 to enable)")
    ap.add_argument("--always-visible", action="store_true", help="Keep overlay visible even when target window loses focus")
    ap.add_argument("--split", choices=["off", "50", "25", "75", "cursor", "loupe"], default=None,
                    help="Initial Split-Screen / Cursor comparison view (off, 50, 25, 75, cursor, loupe; or press Ctrl+Alt+C live)")
    ap.add_argument("--hud-guard", action=argparse.BooleanOptionalAction, default=None,
                    help="Highlight / bright white HUD text protection roll-off (Ctrl+Alt+H live; default: on)")
    ap.add_argument("--thermal-guard", action=argparse.BooleanOptionalAction, default=None,
                    help="Thermally aware SoC & Hexagon V81 Duty-Cycle/cadence guard (default: on)")
    ap.add_argument("--thermal-relative-caps", action=argparse.BooleanOptionalAction, default=None,
                    help="Scale Warm/Hot NPU rate caps relative to the preset's baseline NPU time (85%%/65%%, default: off)")
    ap.add_argument("--gpu-antiflicker", action=argparse.BooleanOptionalAction, default=None,
                    help="Elapsed-time motion-compensated edit-grid anti-flicker filter for DX12 Overlap and Vulkan (default: on)")
    ap.add_argument("--flow-steps", choices=["off", "record", "cpu", "gpu"], default=None,
                    help="Frame-to-frame short-step motion chain on Vulkan (off|record|cpu|gpu; default: gpu on Vulkan)")
    ap.add_argument("--flow-catchup", action=argparse.BooleanOptionalAction, default=None,
                    help="Measured +-2 GPU catch-up search around 0..2 short steps in Vulkan flow (default: on for Vulkan)")
    ap.add_argument("--vk-base-tier", action=argparse.BooleanOptionalAction, default=None,
                    help="Imitate Snapdragon X1-85 Vulkan 1.3 + QCOM ip1 base tier (hides 1.4/ip2/tileHeap/extHost; default: off)")
    ap.add_argument("--vk-framewarp", action=argparse.BooleanOptionalAction, default=None,
                    help="Experimental zero-history Vulkan Slipstream midpoint Framewarp fed by QCOM v1 flow steps (default: off)")
    ap.add_argument("--vk-framewarp-foveate", action=argparse.BooleanOptionalAction, default=None,
                    help="Allow Vulkan Framewarp with 2x Async foveation (uniform pass-2 output grid; default: off)")
    ap.add_argument("--trace-lifecycle", action=argparse.BooleanOptionalAction, default=None,
                    help="Record per-frame end-to-end stage lifecycle timestamps into session JSON (default: off)")
    ap.add_argument("--vk-high", action=argparse.BooleanOptionalAction, default=None,
                    help="Opt-in VK_QUEUE_GLOBAL_PRIORITY_HIGH (512, never REALTIME) on Vulkan 1.4 Apex queues (default: off)")
    ap.add_argument("--vk-present-mode", choices=["fifo_latest", "fifo", "fifo_wait2", "fifo_wait1"], default=None,
                    help="Vulkan swapchain present pacing mode for both Async & Sync (fifo_latest|fifo|fifo_wait2|fifo_wait1; default: fifo_wait2)")
    ap.add_argument("--vk-async-present-mode", choices=["fifo_latest", "fifo", "fifo_wait2", "fifo_wait1"], default=None,
                    help="Vulkan Async swapchain present pacing mode (default: fifo_wait2)")
    ap.add_argument("--vk-sync-present-mode", choices=["fifo_latest", "fifo", "fifo_wait2", "fifo_wait1"], default=None,
                    help="Vulkan Sync swapchain present pacing mode (default: fifo_wait2)")
    ap.add_argument("--vk-hide-present-wait", action="store_true",
                    help="Test switch: hide VK_KHR_present_wait/2 to exercise fence-paced FIFO fallback")
    ap.add_argument("--vk-pace-before-capture", nargs="?", const="on", choices=["off", "auto", "on"], default=None,
                    help="Vulkan Async FIFO pace-before-capture mode (off|auto|on; default: auto; --no-vk-pace-before-capture to opt out)")
    ap.add_argument("--no-vk-pace-before-capture", dest="vk_pace_before_capture", action="store_const", const="off",
                    help="Disable Vulkan Async FIFO pace-before-capture")
    ap.add_argument("--vk-dx12-input", choices=["off", "auto", "on"], default=None,
                    help="Windows DX12 Node-1 compute proxy bridge into Vulkan draw (off|auto|on; default: auto on Windows, off for Pure Vulkan)")
    ap.add_argument("--vk-dx12-readback", choices=["copy", "direct"], default=None,
                    help="Readback path for --vk-dx12-input (copy|direct; default: copy)")
    ap.add_argument("--vk-dx12-async-wait", type=str, default=None,
                    help="Bounded Async draw wait for DX12 compute proxy before Pure Vulkan fallback: 0..40 ms or 'auto' (default: 6)")
    ap.add_argument("--vk-draw-pace", choices=["off", "fence", "late_depth1", "both"], default=None,
                    help="Experimental Vulkan draw-time / unfinished-draw pacing trigger (off|fence|late_depth1|both; default: off)")
    ap.add_argument("--vk-draw-complete-watch", action="store_true", default=False,
                    help="Opt-in per-frame host drawDoneSem watcher thread for post-draw latency forensics (default: off)")
    ap.add_argument("--inject-dx12-input-fault", default=None,
                    help="Test switch: inject DX12 input fault (init|timeout|device_lost[:after_frames])")
    ap.add_argument("--vk-adaptive-contention", action=argparse.BooleanOptionalAction, default=None,
                    help="Two-tier Vulkan Node-0 contention policy: CPU ION-lift offload & >=40 FPS dynamic single-submit (default: on)")
    ap.add_argument("--vk-contend-shed-flow", action=argparse.BooleanOptionalAction, default=None,
                    help="Suspend Vulkan GPU flow-step compute under Tier >= 1 contention (default: on; --no-vk-contend-shed-flow to opt out)")
    ap.add_argument("--vk-shed-cpu-steps", action=argparse.BooleanOptionalAction, default=None,
                    help="Background-thread CPU short steps + GPU SSBO catch-up while GPU flow steps are suspended (default: on; --no-vk-shed-cpu-steps to opt out)")
    ap.add_argument("--vk-catchup-time-scale", action=argparse.BooleanOptionalAction, default=None,
                    help="Scale single CPU catch-up step by (t_draw - t_cpu_aligned)/dt_step in Vulkan flow shader (default: off)")
    ap.add_argument("--vk-catchup-radius", type=int, default=None,
                    help="CPU fallback catch-up search radius in Vulkan flow shader: 2, 4, or 6 (default: 4)")
    ap.add_argument("--vk-catchup-scale-max", type=float, default=None,
                    help="Upper clamp on catch-up time-scale ratio (default: 2.5)")
    ap.add_argument("--vk-inline-gpu-step", action=argparse.BooleanOptionalAction, default=None,
                    help="Record GPU short-step inside drawCmd with zero extra batches/semaphores (default: on)")
    ap.add_argument("--flow-step-guided", action=argparse.BooleanOptionalAction, default=None,
                    help="Direct Step-Guided Flow (+-1 around verified 4-step GPU vector on Vulkan & DX12; default: on; --no-flow-step-guided to opt out)")
    ap.add_argument("--vk-flow-8x8", action=argparse.BooleanOptionalAction, default=None,
                    help="Dense 8x8 still-safe step-guided flow field on Vulkan (default: on; --no-vk-flow-8x8 to opt out)")
    ap.add_argument("--dx12-flow-8x8", action=argparse.BooleanOptionalAction, default=None,
                    help="Dense 8x8 still-safe step-guided flow field on DX12 Overlap (default: on; --no-dx12-flow-8x8 to opt out)")
    ap.add_argument("--async-1x-foveate", action=argparse.BooleanOptionalAction, default=None,
                    help="Allow single-pass 1x foveation (e.g. 1x_640->512 or Super640) in Async mode (default: on; --no-async-1x-foveate to opt out; Foveated NR remains off by default)")
    ap.add_argument("--vk-shed-hold-ms", type=float, default=None,
                    help="Minimum hold time (ms) between flow shedding transitions (default: 0)")
    ap.add_argument("--eval-motion-match", type=int, nargs="?", const=8, default=None,
                    help="Opt-in sampled final-field alignment match scorer every N frames (default: off; bare flag = 8)")
    ap.add_argument("--record-motion-clip", type=str, default=None,
                    help="Opt-in local .hxmclip compact proxy frame recorder for offline replay (keep under git-ignored results/)")
    ap.add_argument("--record-motion-clip-max-frames", type=int, default=None,
                    help="Maximum proxy frames to write when --record-motion-clip is set (default: 900)")
    ap.add_argument("--vk-sync-ion-lift", action=argparse.BooleanOptionalAction, default=None,
                    help="Opt-in Zero-Copy GPU->Hexagon ION lift inside Vulkan 1.4 Matched Sync (default: off)")
    ap.add_argument("--auto-vk-sync", action=argparse.BooleanOptionalAction, default=None,
                    help="Opt-in Auto+Sync selection of Vulkan 1.4 Matched Sync with Vulkan->DX12->CPU cascade (default: off)")
    ap.add_argument("--dx12-compute-flow", action=argparse.BooleanOptionalAction, default=None,
                    help="Run DX12 Overlap residual motion flow in compute (csFlow) instead of graphics RTV pass (default: on)")
    ap.add_argument("--dx12-render-pass", action=argparse.BooleanOptionalAction, default=None,
                    help="Use D3D12 BeginRenderPass(DISCARD) TBDR render passes in DX12 Overlap (default: on)")
    ap.add_argument("--dx12-defer-join", action=argparse.BooleanOptionalAction, default=None,
                    help="Defer DX12 Compute->Direct proxy fence join until draw submission (default: off)")
    ap.add_argument("--dx12-host-grid", action="store_true",
                    help="Use WRITE_BACK L0 WriteToSubresource grid uploads in DX12 Overlap (default: off)")
    ap.add_argument("--legacy-bright", action=argparse.BooleanOptionalAction, default=None,
                    help="Restore r29 White Point Auto HiWp and legacy HUD Guard behavior for A/B comparison (default: off)")
    ap.add_argument("--sync-thermal-action", action=argparse.BooleanOptionalAction, default=None,
                    help="Step 4a Sync ThermalState::Hot action: interrupt polling, Auto step-down, and 1/2 stride on >=49 FPS sources (default: on)")
    ap.add_argument("--auto-preset", action=argparse.BooleanOptionalAction, default=None,
                    help="Auto-Cadence preset governor stepping within the active 1x/2x ladder (Ctrl+Alt+A live; default: off)")
    ap.add_argument("--xray", choices=["off", "delta", "heatmap"], default=None,
                    help="Live Neural X-Ray relighting view (off, delta, heatmap; Ctrl+Alt+D live)")
    ap.add_argument("--snapshot-dir", type=Path, default=None,
                    help="Directory for Ctrl+Alt+P matched Before/After/Split PNG snapshots (default: results/snapshots)")
    ap.add_argument("--no-prefs", action="store_true",
                    help="Disable loading/saving persistent UI preferences (overlay_prefs.json)")
    ap.add_argument("--strength", type=int, default=None, help="Initial effect strength 10..100 (default: saved pref or 100)")
    ap.add_argument("--boost", type=float, default=None, help="Effect boost 0.25..3.0 (default: saved preference, otherwise X 1.75 or X2 1.35)")
    ap.add_argument("--wgc-buffers",choices=(1,2,3),type=int,help="WGC frame pool capacity (default 2)")
    ap.add_argument("--wgc-interval", choices=("auto","system","1","adaptive","eco"),
                    help="Window WGC timing. auto requests 1 ms in Async, system uses Windows timing, 1 forces the request in both modes. Adaptive limits sustained high rates on battery, Eco also on AC.")
    ap.add_argument("--settle-repeats", action="store_true",
                    help="Restore the previous Async wait after a repeated capture for this launch")
    sharing = ap.add_mutually_exclusive_group()
    ap.add_argument("--cooperative-rendering",choices=("off","observe","limit","adaptive","align","local"),default="off",
                    help="Async DX12 correction timing. Local works without ReShade. Align adds cooperative window pacing.")
    sharing.add_argument("--share-cpu", action=argparse.BooleanOptionalAction, default=None,
                         help="Share CPU time with a busy game using up to four cooperative display workers")
    sharing.add_argument("--adaptive-share-cpu", action="store_true",
                         help="Share CPU and reduce Async worker wakeups when composition has headroom")
    ap.add_argument("--balance-compose", action="store_true",
                    help="Experimental smaller composition strips while Share CPU is active")
    ap.add_argument("--present-queue",choices=("0","1","2","late"),
                    help="DXGI queue control (0 off, 1/2 before capture, late waits at upload with one slot)")
    ap.add_argument("--readback-depth", choices=("0","1","2","auto"),
                    help="Async GPU readback (0 immediate, 1/2 fixed slots, auto backs off under load)")
    ap.add_argument("--readback-profile", action="store_true", help="Collect GPU timestamps in session logs and verify reused grids")
    ap.add_argument("--readback-trace",action="store_true",help="Diagnostic queue markers for Async WGC depth 1 with session logging")
    ap.add_argument("--readback-refresh", action="store_true", help="Display a ready matching correction during WGC readback")
    ap.add_argument("--readback-stall", action=argparse.BooleanOptionalAction, default=None,
                    help="Override the saved stall-aware refresh setting for this run (default on for Async WGC)")
    ap.add_argument("--readback-budget", action="store_true",
                    help="Enable readback refresh with cooldown based on redraw cost and presentation stalls")
    ap.add_argument("--readback-refresh-ms",type=int,choices=range(41),metavar="0..40",
                    help="Only redraw during a pending WGC copy after this presentation gap")
    ap.add_argument("--readback-whole", action="store_true", help="Use whole-resource copies on eligible ring captures")
    ap.add_argument("--early-refresh", action=argparse.BooleanOptionalAction, default=None,
                    help="Experimental Async WGC refresh during slow capture gaps. May increase correction age.")
    timing = ap.add_mutually_exclusive_group()
    timing.add_argument("--predict-cadence", action="store_true",
                        help="Experimental uncapped Async timing with a measured handoff margin and bounded waiting.")
    timing.add_argument("--fresh-cadence", action="store_true",
                        help="Experimental Async input timing for graphs spanning multiple frames. Requires motion checks.")
    timing.add_argument("--fresh-pair", action=argparse.BooleanOptionalAction, default=None,
                    help="Prefer newer inputs in uncapped two-pass Async with motion checks (default automatic after repeated cuts)")
    ap.add_argument("--neural-lab", action="store_true", help="Show session-only input history experiments in Tools")
    for family in ("a","b"):
        ap.add_argument("--neural-history-"+family, choices=["T"+str(i) for i in range(7)])
    ap.add_argument("--neural-strength", type=float, help="Input history mix, 0 to 1")
    ap.add_argument("--neural-threshold", type=float, help="Maximum source RGB mismatch in proxy units")
    ap.add_argument("--neural-age-ms", type=float, help="Maximum input history age in ms")
    ap.add_argument("--neural-motion", choices=["same","global","local"])
    ap.add_argument("--neural-sampler", choices=["linear","catmull"])
    ap.add_argument("--local-motion", action=argparse.BooleanOptionalAction, default=None,
                    help="Align independently moving regions on the Async display path (default: on)")
    ap.add_argument("--surface-lock", choices=["off", "balanced", "strict"], default=None,
                    help="Async anti-detachment edge and chroma lock (off, balanced, strict; default: balanced)")
    ap.add_argument("--white-point", type=str, default=None,
                    help="DLSS 5 exposure anchor / paper white (off, auto, or manual percent 70..150; default: auto)")
    ap.add_argument("--temporal-reprojection", action=argparse.BooleanOptionalAction, default=None,
                    help="Align previous neural edits during confident camera pans (default: on)")
    ap.add_argument("--pass1-slipstream", action=argparse.BooleanOptionalAction, default=None,
                    help="Experimental Pass-1 slipstream reuse in mixed 2x Async (default: off for steady 2-pass)")
    ap.add_argument("--nr-tone", type=float, default=None,
                    help="DLSS 5 conditioning lane 11 tone scaling (0.50..1.35; default: 1.00)")
    ap.add_argument("--nr-structure", type=float, default=None,
                    help="DLSS 5 conditioning lane 12 structure scaling (0.50..1.35; default: 1.00)")
    ap.add_argument("--nr-style", type=float, default=None,
                    help="Experimental DLSS 5 conditioning lane 10 style offset (-0.08..0.08; default: 0.00)")
    ap.add_argument("--hdr", choices=("auto", "on", "off"), default=None,
                    help="True 16-bit scRGB HDR pipeline: auto (tracks Windows Use HDR live), on (force 16-bit scRGB), or off (8-bit SDR)")
    ap.add_argument("--hdr-white-nits", type=float, default=None,
                    help="Override Windows SDR content brightness in HDR mode (80..480 nits; default: tracks Windows slider)")
    ap.add_argument("--temporal", type=float, default=0.30, help="Motion-gated temporal EMA 0.0..0.85 (default: 0.30)")
    ap.add_argument("--passes", type=int, default=None, help="Neural passes 1..4 (default: 2 for teacher2x, 1 otherwise)")
    ap.add_argument("--threads", type=int, default=None, help="ARM64 worker threads (game-friendly defaults: 4 teacher_pure, 6 teacher_fast, 8 teacher_512/v8/v7, 10 teacher)")
    ap.add_argument("--rebuild", action="store_true", help="Force rebuild of the native overlay executable")
    ap.add_argument("--check-tray", action="store_true", help="Test the native tray runtime and model without starting capture")
    ap.add_argument("--power-info", action="store_true", help="Show Windows and HWiNFO power readings without starting capture")
    ap.add_argument("--build-tray", action="store_true", help="Build the double-clickable HexEn.exe beside HexEn.ps1")
    ap.add_argument("--build-only", action="store_true", help="Build native executable and exit")
    ap.add_argument("--skip-dep-check", action="store_true", help="Skip startup driver, QAIRT runtime, & dependency version audit")
    ap.add_argument("--self-test", nargs="?", const=str(OUT_DIR / "selftest_report.json"), default=None,
                    help="Run live automated silicon + DWM self-test and write JSON report")
    args = ap.parse_args()
    if (args.dx12_adaptive or args.dx12_backoff or args.dx12_predict or args.dx12_overlap) and (args.presentation!="dx12" or not args.session_log or
                               args.session_seconds<=0 or args.sync or not args.no_prefs):
        ap.error("Adaptive DX12 needs --presentation dx12 --no-prefs --session-log and positive --session-seconds in Async")
    if args.start_on and args.start_off:
        ap.error("--start-on conflicts with --start-off")
    if args.tray and (args.self_test is not None or args.session_log or args.session_seconds or args.measure_energy):
        ap.error("Use foreground mode for timed sessions and self-tests")
    if args.native_power and not args.measure_energy:
        ap.error("--native-power requires --measure-energy")
    if args.measure_energy and (not args.session_log or args.self_test is not None):
        ap.error("--measure-energy requires --session-log during gameplay")
    if args.npu_deadline_hz is not None:
        if not 15 <= args.npu_deadline_hz <= 240 or args.async_mode:
            ap.error("--npu-deadline-hz requires 15-240 Hz and sync mode")
        args.sync = True

    if args.build_tray:
        try:
            target = build_tray_exe(force=True)
        except ValueError as exc:
            ap.error(str(exc))
        print(f"[HexEn] Double-click {target} for tray mode.")
        return 0

    if args.check_tray:
        return subprocess.call([build_overlay(force=args.rebuild), "--check-tray"])

    if args.power_info:
        return subprocess.call([build_overlay(force=args.rebuild), "--power-info"])

    if args.list:
        wins = enumerate_windows()
        print_windows(wins)
        return 0

    if args.frame_gen_warp:
        args.frame_gen_only = True
        args.frame_gen_mode = "warp"
    if args.frame_gen_mode and not args.frame_gen_only:
        ap.error("--frame-gen-mode requires --frame-gen-only")

    if args.frame_gen_only:
        if sum((args.active,args.monitor is not None,args.hwnd is not None,args.title is not None))>1:
            ap.error("Choose one frame-generation target")
        if (args.pid is not None or args.config or args.pick or args.sync_frame_gen or args.capture=="dxgi" or args.measure_energy
                or args.self_test or args.effect_rate or args.effect_prediction or args.tray):
            ap.error("Standalone mode uses WGC. Select a title, window, active window or monitor.")
        if args.frame_gen_mode == "warp" and args.htp_motion:
            ap.error("--frame-gen-mode warp does not use --htp-motion")
        if args.session_seconds<0 or (args.session_log and args.session_seconds<=0):
            ap.error("Use --session-seconds with --session-log")
        if args.monitor is not None and args.monitor<0:
            ap.error("Choose a nonnegative monitor index")
        if args.title is not None and not args.title.strip():
            ap.error("Provide a non-empty target title")
        cmd=[str(build_overlay(force=args.rebuild)),"--frame-gen-only"]
        if args.frame_gen_mode == "warp":
            cmd.extend(["--frame-gen-mode","warp"])
        if args.htp_motion:
            cmd.extend(["--htp-motion",str(args.htp_motion.resolve())])
        if args.start_off:
            cmd.append("--start-off")
        if args.active:
            cmd.append("--active")
        elif args.title:
            cmd.extend(["--title-match",args.title])
        elif args.hwnd is not None:
            if args.hwnd<=0:
                ap.error("Provide a valid window handle")
            cmd.extend(["--hwnd",str(args.hwnd)])
        else:
            cmd.extend(["--monitor",str(args.monitor or 0)])
        if args.hdr:
            cmd.extend(["--hdr",args.hdr])
        if args.session_seconds:
            cmd.extend(["--session-seconds",str(args.session_seconds)])
        if args.session_log:
            cmd.extend(["--session-log",str(args.session_log.resolve())])
        return subprocess.call(cmd)

    cfg_dir = args.config or resolve_default_bundle(args.model)
    if (args.tray and not args.config and args.model=="unified" and not args.build_only
            and not (cfg_dir/"context/context.bin").is_file()):
        return _start_tray([str(build_overlay(force=args.rebuild)),"--tray"],None)
    if args.attention and not args.build_only:
        try:
            if not args.config and args.attention != "stock":
                cfg_dir = attention_modes.variant_path(args.model, args.attention)
            if not (cfg_dir / "context/context.bin").is_file():
                ap.error(f"Missing {args.attention} bundle at {cfg_dir}. Compile it before launching.")
            attention_modes.validate_selection(cfg_dir, args.attention, args.preset)
        except (ValueError, OSError, KeyError) as exc:
            ap.error(str(exc))
    if not args.skip_dep_check:
        dep_res = warn_if_insufficient(mode="overlay", bundle_dir=cfg_dir)
        arch_err = next((r for r in dep_res if r.key == "bundle_htp_arch" and r.status == "error"), None)
        if arch_err is not None:
            from scripts.check_dependencies import emit_failure_telemetry
            emit_failure_telemetry("overlay_preflight", arch_err.detail, exit_code=1, bundle_dir=cfg_dir)
            return 1

    exe = build_overlay(force=args.rebuild)
    if args.build_only:
        return 0

    passes = args.passes if args.passes is not None else (2 if args.model == "teacher2x" else 1)
    if args.threads is not None:
        threads = args.threads
    else:
        default_thr = DEFAULT_THREADS.get(args.model, 8)
        n_cpus = os.cpu_count() or 8
        threads = max(2, min(default_thr, n_cpus // 2)) if n_cpus <= 12 else default_thr

    if not (cfg_dir / "context" / "context.bin").exists():
        arch_lbl = detect_host_htp_arch().upper()
        print(
            f"\n[HexEn] No compiled DLSS 5 Hexagon {arch_lbl} bundle found yet.\n"
            "        HexEn ships zero proprietary NVIDIA weights. Onboard your own local nvngx_dlssnr.dll in one step:\n"
            "          1) Interactive file picker : .\\HexEn.ps1 --onboard   (or: python -m scripts.onboard_dlss5)\n"
            "          2) Direct CLI conversion   : python -m scripts.convert_dlss5_weights --weights \"C:\\path\\to\\nvngx_dlssnr.dll\"\n"
            f"        (Checked: {cfg_dir})",
            file=sys.stderr,
            flush=True,
        )
        return 2

    cmd = [str(exe), "--config", str(cfg_dir), "--threads", str(threads)]
    if args.attention:
        cmd.append("--explicit-family")
    if args.npu_deadline_hz is not None:
        cmd += ["--npu-deadline-hz", str(args.npu_deadline_hz)]
    elif args.no_npu_deadline:
        cmd.append("--no-npu-deadline")
    if args.wgc_interval is not None:
        cmd += ["--wgc-interval", args.wgc_interval]
    if args.wgc_buffers is not None:
        cmd.extend(["--wgc-buffers",str(args.wgc_buffers)])
    if args.settle_repeats:
        cmd.append("--settle-repeats")
    if args.cooperative_rendering!="off":
        cmd.extend(["--cooperative-rendering",args.cooperative_rendering])
    if args.share_cpu is not None:
        cmd.append("--share-cpu" if args.share_cpu else "--no-share-cpu")
    if args.adaptive_share_cpu:
        cmd.append("--adaptive-share-cpu")
    if args.balance_compose:
        cmd.append("--balance-compose")
    if args.present_queue is not None:
        cmd.extend(["--present-queue",str(args.present_queue)])
    if args.readback_depth is not None:
        cmd.extend(["--readback-depth", str(args.readback_depth)])
    if args.readback_stall is not None:
        cmd.append("--readback-stall" if args.readback_stall else "--no-readback-stall")
    for name in ("readback_profile","readback_refresh","readback_budget","readback_whole","readback_trace"):
        if getattr(args,name):
            cmd.append("--"+name.replace("_","-"))
    if args.readback_refresh_ms is not None:
        cmd.extend(["--readback-refresh-ms",str(args.readback_refresh_ms)])
    if args.early_refresh is not None:
        cmd.append("--early-refresh" if args.early_refresh else "--no-early-refresh")
    if args.predict_cadence:
        cmd.append("--predict-cadence")
    if args.fresh_cadence:
        cmd.append("--fresh-cadence")
    if args.fresh_pair is not None:
        cmd.append("--fresh-pair" if args.fresh_pair else "--no-fresh-pair")
    if args.neural_lab:
        cmd.append("--neural-lab")
    for flag in ("history-a","history-b","strength","threshold","age-ms","motion","sampler"):
        value=getattr(args,"neural_"+flag.replace("-","_"))
        if value is not None:
            cmd.extend(["--neural-"+flag,str(value)])
    if args.local_motion is not None:
        cmd.append("--local-motion" if args.local_motion else "--no-local-motion")
    if args.surface_lock is not None:
        cmd += ["--surface-lock", args.surface_lock]
    if args.white_point is not None:
        cmd += ["--white-point", args.white_point]
    if args.temporal_reprojection is not None:
        cmd.append("--temporal-reprojection" if args.temporal_reprojection else "--no-temporal-reprojection")
    if args.pass1_slipstream is not None:
        cmd.append("--pass1-slipstream" if args.pass1_slipstream else "--no-pass1-slipstream")
    if args.nr_tone is not None:
        cmd += ["--nr-tone", str(args.nr_tone)]
    if args.nr_structure is not None:
        cmd += ["--nr-structure", str(args.nr_structure)]
    if args.nr_style is not None:
        cmd += ["--nr-style", str(args.nr_style)]
    if args.hdr is not None:
        cmd += ["--hdr", args.hdr]
    if args.hdr_white_nits is not None:
        cmd += ["--hdr-white-nits", str(args.hdr_white_nits)]

    if args.self_test is not None:
        out_json = Path(args.self_test).resolve()
        out_json.parent.mkdir(parents=True, exist_ok=True)
        if args.sync:
            cmd.append("--sync")
        if args.session_log is not None:
            if args.session_log.resolve() == out_json:
                ap.error("Use a different file for the self-test and session reports")
            cmd += ["--session-log", str(args.session_log)]
        cmd += ["--passes", str(passes), "--self-test", str(out_json)]
        print(f"[self-test] Running live Hexagon {detect_host_htp_arch().upper()} + DWM verification ({args.model.upper()}, passes={passes}, sync={args.sync}, threads={threads}) -> {out_json}", flush=True)
        return _run_overlay(cmd, cfg_dir, args.sdk_htp)

    # Resolve target selection
    target_args: list[str] = []
    if args.monitor is not None:
        target_args = ["--monitor", str(args.monitor)]
    elif args.hwnd is not None:
        target_args = ["--hwnd", str(args.hwnd)]
    elif args.active:
        target_args = ["--active"]
    elif args.title is not None:
        # The INI indicates the requested mode. Mods and Windows may change it.
        if "skyrim" in args.title.lower():
            for sub in ("Skyrim Special Edition", "Skyrim Special Edition GOG", "Skyrim"):
                ini = Path.home() / "Documents" / "My Games" / sub / "SkyrimPrefs.ini"
                if _skyrim_fullscreen_requested(ini):
                    print(
                        f"[tip] {ini} requests fullscreen, even if bBorderless=1.\n"
                        "      Choose Windowed Mode and Borderless in the Skyrim launcher or set "
                        "bFull Screen=0 and bBorderless=1 in the active profile. Restart Skyrim.",
                        flush=True,
                    )
        wins = enumerate_windows()
        matches = [w for w in wins if args.title.lower() in w["title"].lower()]
        # Prefer non-launcher windows first
        matches.sort(key=lambda w: ("launcher" in w["title"].lower(), -(w["width"] * w["height"])))
        if matches:
            match = matches[0]
            print(f"[target] Matched \"{match['title']}\" ({match['proc']}, {match['width']}x{match['height']}) [auto-reattach enabled]")
            target_args = ["--hwnd", str(match["hwnd"]), "--title-match", args.title]
        else:
            print(f"[target] Waiting for window matching {args.title!r} to open (auto-attach enabled)...")
            target_args = ["--title-match", args.title]
    elif args.pid is not None:
        wins = enumerate_windows()
        match = next((w for w in wins if w["pid"] == args.pid), None)
        if not match:
            print(f"No visible window matched pid={args.pid!r}.", file=sys.stderr)
            print_windows(wins)
            return 2
        print(f"[target] Matched \"{match['title']}\" ({match['proc']}, {match['width']}x{match['height']})")
        target_args = ["--hwnd", str(match["hwnd"])]
    elif args.pick:
        # Interactive selection menu
        while True:
            wins = enumerate_windows()
            print_windows(wins)
            choice = input("\nSelect target [number / m / a / r / q]: ").strip().lower()
            if choice == "q":
                return 0
            if choice == "r":
                continue
            if choice == "a":
                target_args = ["--active"]
                break
            if choice.startswith("m"):
                idx = int(choice[1:]) if len(choice) > 1 and choice[1:].isdigit() else 0
                target_args = ["--monitor", str(idx)]
                break
            if choice.isdigit() and 1 <= int(choice) <= len(wins):
                sel = wins[int(choice) - 1]
                print(f"[target] Selected \"{sel['title']}\" ({sel['proc']}, {sel['width']}x{sel['height']})")
                target_args = ["--hwnd", str(sel["hwnd"])]
                break
            print("Invalid selection.")
    else:
        print("[target] Whole-screen Monitor 0 (default; pass --pick for window picker, --title <name>, or press Ctrl+Alt+F6 live to lock/unlock a window)", flush=True)
        target_args = ["--monitor", "0"]

    if args.tray:
        cmd.append("--tray")
    if args.start_on:
        cmd.append("--start-on")
    cmd += target_args
    if args.htp_motion:
        cmd.extend(["--htp-motion",str(args.htp_motion.resolve())])
    if args.sync_frame_gen is not None:
        cmd.append("--sync-frame-gen" if args.sync_frame_gen else "--no-sync-frame-gen")
    if args.sync_cadence:
        cmd.append("--sync-cadence")
    if args.sync_overlap is not None:
        cmd.append("--sync-overlap" if args.sync_overlap else "--no-sync-overlap")
    if args.vk_sync_overlap is not None:
        cmd.append("--vk-sync-overlap" if args.vk_sync_overlap else "--no-vk-sync-overlap")
    if args.foveate_area is not None:
        cmd.append("--foveate-area" if args.foveate_area else "--no-foveate-area")
    if args.dx12_foveate_area is not None:
        cmd.append("--dx12-foveate-area" if args.dx12_foveate_area else "--no-dx12-foveate-area")
    if args.dx12_draw_timers is not None:
        cmd.append("--dx12-draw-timers" if args.dx12_draw_timers else "--no-dx12-draw-timers")
    if args.late_apex_shadow is not None:
        cmd.append("--late-apex-shadow" if args.late_apex_shadow else "--no-late-apex-shadow")
    if args.no_vk_late_apex:
        cmd.append("--no-vk-late-apex")
    elif args.vk_late_apex is not None:
        cmd.extend(["--vk-late-apex", args.vk_late_apex])
    if args.vk_late_apex_budget_ms is not None:
        cmd.extend(["--vk-late-apex-budget-ms", f"{args.vk_late_apex_budget_ms:.1f}"])
    if args.dx12_inline_gpu_step is not None:
        cmd.append("--dx12-inline-gpu-step" if args.dx12_inline_gpu_step else "--no-dx12-inline-gpu-step")
    if args.dx12_early_pickup is not None:
        cmd.append("--dx12-early-pickup" if args.dx12_early_pickup else "--no-dx12-early-pickup")
    if args.sync_selfcheck is not None:
        cmd.append("--sync-selfcheck" if args.sync_selfcheck else "--no-sync-selfcheck")
    if args.sync_sdr:
        cmd.append("--sync-sdr")
    if args.effect_rate:
        cmd.extend(["--effect-rate",args.effect_rate])
    if args.effect_prediction is not None:
        cmd.append("--effect-prediction" if args.effect_prediction else "--no-effect-prediction")
    if getattr(args,"camera_fov",None):
        cmd.extend(["--camera-fov",str(args.camera_fov)])
    if args.presentation:
        cmd.extend(["--presentation",args.presentation])
    if args.refresh_lock:
        cmd.append("--refresh-lock")
    for policy in ("adaptive","backoff","predict","overlap"):
        if getattr(args,"dx12_"+policy,False):
            cmd.extend(["--direct-wgc","--capture-clock","--dx12-"+policy])
    if args.hybrid:
        cmd.append("--hybrid")
    if args.opaque_dxgi:
        cmd.append("--opaque-dxgi")
    if args.native:
        cmd.append("--native")
    elif args.fast:
        cmd.append("--fast")
    if args.sync:
        cmd.append("--sync")
    elif args.async_mode:
        cmd.append("--async")
    if args.legacy_bridge:
        cmd.append("--legacy-bridge")
    if args.max_npu_hz is not None:
        cmd += ["--max-npu-hz", str(args.max_npu_hz)]
    if args.rpc_polling_us is not None:
        cmd += ["--rpc-polling-us", str(args.rpc_polling_us)]
    if args.rpc_polling_pass2_us is not None:
        cmd += ["--rpc-polling-pass2-us", str(args.rpc_polling_pass2_us)]
    if args.rpc_control_latency_us is not None:
        cmd += ["--rpc-control-latency-us", str(args.rpc_control_latency_us)]
    if args.npu_wakeup_prio is not None:
        cmd.append("--npu-wakeup-prio" if args.npu_wakeup_prio else "--no-npu-wakeup-prio")
    if args.temporal_sigmoid_skip is not None:
        cmd.append("--temporal-sigmoid-skip" if args.temporal_sigmoid_skip else "--no-temporal-sigmoid-skip")
    if args.reuse_published_history is not None:
        cmd.append("--reuse-published-history" if args.reuse_published_history else "--no-reuse-published-history")
    if args.park_bypass is not None:
        cmd.append("--park-bypass" if args.park_bypass else "--no-park-bypass")
    if args.relax_idle_power is not None:
        cmd.append("--relax-idle-power" if args.relax_idle_power else "--no-relax-idle-power")
    if args.warp:
        cmd.append(args.warp)
    if args.fast_host_pipeline is not None:
        cmd.append("--fast-host-pipeline" if args.fast_host_pipeline else "--no-fast-host-pipeline")
    if args.fast_npu_lift is not None:
        cmd.append("--fast-npu-lift" if args.fast_npu_lift else "--no-fast-npu-lift")
    if args.session_log is not None:
        cmd += ["--session-log", str(args.session_log)]
    if args.session_seconds > 0:
        cmd += ["--session-seconds", str(args.session_seconds)]
    if args.capture != "auto":
        cmd += ["--capture", args.capture]
    if args.force_borderless:
        cmd.append("--force-borderless")
    if args.start_off:
        cmd.append("--start-off")
    if args.always_visible:
        cmd.append("--always-visible")
    if args.hide_menu:
        cmd.append("--hide-menu")
    if args.mini_panel:
        cmd.append("--mini-panel")
    elif args.compact_panel:
        cmd.append("--compact-panel")
    if args.preset:
        cmd += ["--preset", args.preset]
    if args.split:
        cmd += ["--split", args.split]
    if args.hud_guard is not None:
        cmd.append("--hud-guard" if args.hud_guard else "--no-hud-guard")
    if args.thermal_guard is not None:
        cmd.append("--thermal-guard" if args.thermal_guard else "--no-thermal-guard")
    if args.thermal_relative_caps is not None:
        cmd.append("--thermal-relative-caps" if args.thermal_relative_caps else "--no-thermal-relative-caps")
    if args.gpu_antiflicker is not None:
        cmd.append("--gpu-antiflicker" if args.gpu_antiflicker else "--no-gpu-antiflicker")
    if args.flow_steps is not None:
        cmd += ["--flow-steps", args.flow_steps]
    if args.flow_catchup is not None:
        cmd.append("--flow-catchup" if args.flow_catchup else "--no-flow-catchup")
    if args.vk_base_tier is not None:
        cmd.append("--vk-base-tier" if args.vk_base_tier else "--no-vk-base-tier")
    if args.vk_framewarp is not None:
        cmd.append("--vk-framewarp" if args.vk_framewarp else "--no-vk-framewarp")
    if args.vk_framewarp_foveate is not None:
        cmd.append("--vk-framewarp-foveate" if args.vk_framewarp_foveate else "--no-vk-framewarp-foveate")
    if args.trace_lifecycle is not None:
        cmd.append("--trace-lifecycle" if args.trace_lifecycle else "--no-trace-lifecycle")
    if args.vk_high:
        cmd.append("--vk-high")
    if args.vk_present_mode is not None:
        cmd += ["--vk-present-mode", args.vk_present_mode]
    if args.vk_async_present_mode is not None:
        cmd += ["--vk-async-present-mode", args.vk_async_present_mode]
    if args.vk_sync_present_mode is not None:
        cmd += ["--vk-sync-present-mode", args.vk_sync_present_mode]
    if args.vk_hide_present_wait:
        cmd.append("--vk-hide-present-wait")
    if args.vk_pace_before_capture is not None:
        cmd += ["--vk-pace-before-capture", args.vk_pace_before_capture]
    if args.vk_dx12_input is not None:
        cmd += ["--vk-dx12-input", args.vk_dx12_input]
    if args.vk_dx12_readback is not None:
        cmd += ["--vk-dx12-readback", args.vk_dx12_readback]
    if args.vk_dx12_async_wait is not None:
        cmd += ["--vk-dx12-async-wait", str(args.vk_dx12_async_wait)]
    if args.vk_draw_pace is not None:
        cmd += ["--vk-draw-pace", args.vk_draw_pace]
    if args.vk_draw_complete_watch:
        cmd.append("--vk-draw-complete-watch")
    if args.inject_dx12_input_fault:
        cmd += ["--inject-dx12-input-fault", args.inject_dx12_input_fault]
    if args.vk_adaptive_contention is not None:
        cmd.append("--vk-adaptive-contention" if args.vk_adaptive_contention else "--no-vk-adaptive-contention")
    if args.vk_contend_shed_flow is not None:
        cmd.append("--vk-contend-shed-flow" if args.vk_contend_shed_flow else "--no-vk-contend-shed-flow")
    if args.vk_shed_cpu_steps is not None:
        cmd.append("--vk-shed-cpu-steps" if args.vk_shed_cpu_steps else "--no-vk-shed-cpu-steps")
    if args.vk_catchup_time_scale is not None:
        cmd.append("--vk-catchup-time-scale" if args.vk_catchup_time_scale else "--no-vk-catchup-time-scale")
    if args.vk_catchup_radius is not None:
        cmd.extend(["--vk-catchup-radius", str(int(args.vk_catchup_radius))])
    if args.vk_catchup_scale_max is not None:
        cmd.extend(["--vk-catchup-scale-max", f"{float(args.vk_catchup_scale_max):.2f}"])
    if args.vk_inline_gpu_step is not None:
        cmd.append("--vk-inline-gpu-step" if args.vk_inline_gpu_step else "--no-vk-inline-gpu-step")
    if args.flow_step_guided is not None:
        cmd.append("--flow-step-guided" if args.flow_step_guided else "--no-flow-step-guided")
    if args.vk_flow_8x8 is not None:
        cmd.append("--vk-flow-8x8" if args.vk_flow_8x8 else "--no-vk-flow-8x8")
    if args.dx12_flow_8x8 is not None:
        cmd.append("--dx12-flow-8x8" if args.dx12_flow_8x8 else "--no-dx12-flow-8x8")
    if args.async_1x_foveate is not None:
        cmd.append("--async-1x-foveate" if args.async_1x_foveate else "--no-async-1x-foveate")
    if args.vk_shed_hold_ms is not None and args.vk_shed_hold_ms >= 0.0:
        cmd.extend(["--vk-shed-hold-ms", f"{args.vk_shed_hold_ms:.1f}"])
    if args.eval_motion_match is not None and args.eval_motion_match > 0:
        cmd.extend(["--eval-motion-match", str(args.eval_motion_match)])
    if args.record_motion_clip:
        cmd.extend(["--record-motion-clip", str(args.record_motion_clip)])
    if args.record_motion_clip_max_frames is not None and args.record_motion_clip_max_frames > 0:
        cmd.extend(["--record-motion-clip-max-frames", str(args.record_motion_clip_max_frames)])
    if args.vk_sync_ion_lift is not None:
        cmd.append("--vk-sync-ion-lift" if args.vk_sync_ion_lift else "--no-vk-sync-ion-lift")
    if args.auto_vk_sync is not None:
        cmd.append("--auto-vk-sync" if args.auto_vk_sync else "--no-auto-vk-sync")
    if args.dx12_compute_flow is not None:
        cmd.append("--dx12-compute-flow" if args.dx12_compute_flow else "--no-dx12-compute-flow")
    if args.dx12_render_pass is not None:
        cmd.append("--dx12-render-pass" if args.dx12_render_pass else "--no-dx12-render-pass")
    if args.dx12_defer_join is not None:
        cmd.append("--dx12-defer-join" if args.dx12_defer_join else "--no-dx12-defer-join")
    if args.dx12_host_grid:
        cmd.append("--dx12-host-grid")
    if args.legacy_bright is not None:
        cmd.append("--legacy-bright" if args.legacy_bright else "--no-legacy-bright")
    if args.sync_thermal_action is not None:
        cmd.append("--sync-thermal-action" if args.sync_thermal_action else "--no-sync-thermal-action")
    if args.all_models:
        cmd.append("--all-models")
    if args.all_presets:
        cmd.append("--all-presets")
    if args.auto_preset is not None:
        cmd.append("--auto-preset" if args.auto_preset else "--no-auto-preset")
    if args.xray:
        cmd += ["--xray", args.xray]
    if args.snapshot_dir is not None:
        cmd += ["--snapshot-dir", str(args.snapshot_dir)]
    if args.no_prefs:
        cmd.append("--no-prefs")
    if args.strength is not None:
        cmd += ["--strength", str(args.strength)]
    if args.boost is not None:
        cmd += ["--boost", str(args.boost)]
    cmd += [
        "--temporal", str(args.temporal),
        "--passes", str(passes),
    ]

    print(f"[launch] Model: {args.model.upper()} (passes={passes}, threads={threads}, dir={cfg_dir.name})", flush=True)
    if args.measure_energy:
        return _run_overlay(cmd, cfg_dir, args.sdk_htp, ROOT / args.session_log, native_power=args.native_power)
    return _run_overlay(cmd, cfg_dir, args.sdk_htp)


if __name__ == "__main__":
    raise SystemExit(main())
