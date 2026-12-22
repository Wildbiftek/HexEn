"""Public BYO DLSS 5 (preset-a & preset-b) -> Hexagon V81 Unified Multi-Graph Converter & Compiler.

Converts a user-supplied NVIDIA DLSS 5 Neural Rendering DLL (`nvngx_dlssnr.dll`, a `.zip`
containing it, or an already-extracted `preset-a` / `preset-b` weights directory) into a unified,
Hexagon V81-optimized multi-graph QNN HTP bundle (`context/context.bin` + `unified_manifest.json`)
supporting real-time 0-ms switching across BOTH 1x and 2x resolution ladders in the universal overlay.

No proprietary NVIDIA weights or copyrighted game screenshots are bundled or required:
  - Weights are read statically as data-only PE resources (`WEIGHTS_HT` for 71-block 145.76M preset-a,
    or `WEIGHTS_CC_SMALL_FP8` for 31-block 114.14M preset-b; DLL is never loaded or executed) and
    strictly validated against the exact binary layout.
  - SmoothQuant D_k & activation ranges calibrate cleanly using built-in zero-copyright procedural
    HDR/fractal/3D-lit synthetic scenes (or optional `--calib-dir <screenshots>` for custom scenes).

State-of-the-art Hexagon V81 V3.6 + QAIRT 2.53.0 pipeline applied to every graph in the ladder:
  1. 100%-exact Split-Alpha Per-Tensor SmoothQuant D_k (eliminates channel outliers, 0 extra ops)
  2. Exact full-res merge-scale folding (m30 sc_in -> b29 on Preset B; m70 sc_in -> b69 on Preset A,
     eliminating full-res [1, fh, fw, 32] m_umul nodes while preserving b00 SmoothQuant precision)
  3. Zero-op per-head Q_h / K_h pre-L2Norm dynamic-range equilibration (+0.86 dB on quiet heads)
  4. Single-op native Gelu(0.61400 * x) * 2.91784 on U8 FFN blocks (+4.05 dB vs Sigmoid+Mul on
     31-block Preset B); 2-op Sigmoid+Mul on all U16 FFN blocks (avoids QNN HTP U16 Gelu loss)
  5. Depth-matched activation precision:
       - Preset B (31 blocks): Full U8 + U8-skip across b03..b30 + b00 FFN/Attn (zero Convert ops),
         keeping only early 1/2-res C=32 outlier FFN blocks b01..b02 + b00 skip wire in U16 (4% margin)
       - Preset A (71 blocks): ALL-71 U16 activations (W8A16 C=512..32 + W4A16-MSE C=1024 ViT,
         10% margin + exact per-head convex-hull V_h bound) — eliminates 71-block U8 staircase
         flicker (16.4x lower ±1 LSB dither jump, 4.4x cleaner than Preset B!)
  6. Native Hexagon V81 W4-MSE (BW_AXIS_SCALE_OFFSET bitwidth=4):
       - Preset B: W4-MSE on 100.7M C=1024 ViT (or W8 in `--profile hq`)
       - Preset A: W4A16-MSE on 100.7M C=1024 ViT + W8A16 on C=512..32 (or W8A16 ViT in `--profile hq`)
         plus M4_bprep_win1 channel-wide window packing on C>=256 (slashes 12,844 -> 6,795 QNN nodes!)
  7. QAIRT 2.53.0.261127 HTP options: per-graph `ENABLE_DLBC` on all spill-bearing resolutions (384..640),
     `HMX_TIMEOUT_INTERVAL_US = 30000`, `sleepLatency = 10`, and zero-copy FastRPC cached ION I/O!

Usage examples:
  # Convert Preset B (default when DLL contains both Preset A & B):
  python -m scripts.convert_dlss5_weights --weights "C:\\path\\to\\nvngx_dlssnr.dll" --output models\\my_dlss5_presetb

  # Convert Preset A (71-block, 145.8M WEIGHTS_HT) from the exact same 310.9+ DLL or a 310.8 DLL:
  python -m scripts.convert_dlss5_weights --weights "C:\\path\\to\\nvngx_dlssnr.dll" --preset preset-a --profile fast --output models\\my_dlss5_preseta

  # Launch the unified real-time overlay on either converted bundle:
  python -m scripts.run_universal_overlay --model-dir models\\my_dlss5_preseta --sync --threads 8
"""
from __future__ import annotations

import argparse
from contextlib import contextmanager
import json
import os
from pathlib import Path
import shutil
import stat
import subprocess
import tempfile
import sys
import time

# Prevent 18-thread OpenBLAS spinlock thrashing on small [H*W, 32..512] calibration GEMMs on Windows ARM64
for _blas_env in ("OPENBLAS_NUM_THREADS", "OMP_NUM_THREADS", "MKL_NUM_THREADS"):
    os.environ.setdefault(_blas_env, "4")

import numpy as np

ROOT = Path(__file__).resolve().parent.parent
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from nrprobe.dependency_check import (
    detect_host_htp_arch,
    matches_portable_build,
    sdk_htp_environment,
    warn_if_insufficient,
)
from nrprobe.dlss5_extractor import (
    decode_dlss5_from_view,
    load_calibration_frames,
    load_dlss5_view,
)
from scripts import export_teacher_tiers as tiers
from scripts import attention_modes
from scripts import dragonfly_v81
from scripts import export_teacher_v35_exact as v35
from scripts import export_teacher_v35_preseta as v35a


RES_SPECS: dict[str, tuple[int, int, int, int]] = {
    # key: (valid_W, valid_H, field_W, field_H) — all tight, zero wasted padding!
    "288": (288, 160, 288, 160),    # -25% Pass-1 pixels vs 320x192, 0.00 MB spill, same (4,8) ViT
    "320": (320, 192, 320, 192),    # 0.00 MB spill, ~6.1 ms (163 Hz)
    "384": (384, 224, 384, 224),    # 5.06 MB spill, ~8.5 ms (118 Hz), exact same (4,8) ViT as 384x256!
    "448": (448, 256, 448, 256),    # exact /32, ~11.2 ms Preset B / ~36.3 ms Preset A
    "512": (512, 288, 512, 288),    # tight 16:9, ~14.7 ms Preset B / ~51.6 ms Preset A
    "640": (640, 360, 640, 360),    # tight 16:9 native DLSS 5, ~22.6 ms Preset B
    "960": (960, 540, 960, 540),    # tight 16:9 ultra-high-res monolithic (O=2, ~91 ms W8-HQ Preset B)
    "1280": (1280, 720, 1280, 720), # tight 16:9 720p experimental monolithic (O=2)
}

PROFILES: dict[str, dict] = {
    "unified": {
        "resolutions": ["320", "384", "448", "512", "640"],
        "wbits_vit": 4,
        "alpha_vit": 0.0,
        "include_4k_tiled": False,
        "desc": "Full 5-resolution unified 1x + 2x ladder (W4-MSE ViT, 12 live presets — Preset B & Preset A parity)",
    },
    "fast": {
        "resolutions": ["320", "384", "512"],
        "wbits_vit": 4,
        "alpha_vit": 0.0,
        "include_4k_tiled": False,
        "desc": "Fast-compile 3-resolution unified 1x + 2x ladder (W4-MSE ViT, 8 live presets)",
    },
    "hq": {
        "resolutions": ["384", "512", "640"],
        "wbits_vit": 8,
        "alpha_vit": 0.25,
        "include_4k_tiled": False,
        "desc": "High-quality W8 ViT unified 1x + 2x ladder (+2-3 dB PSNR, 8 live presets)",
    },
    "ref4k": {
        "resolutions": ["512", "640", "960"],
        "resolutions_preseta": ["384", "512", "640"],
        "wbits_vit": 8,
        "alpha_vit": 0.25,
        "include_4k_tiled": True,
        "desc": "Studio 4K (3840x2160) Still-Image Reference ladder (W8-HQ ViT + Global-Anchored Overlapped-Tile 1x/2x 4K Ref)",
    },
}


def discover_qnn_sdk(explicit: str | None = None) -> Path:
    """Locate QAIRT / QNN ARM64 Windows library folder containing QnnHtp.dll."""
    if explicit is not None:
        raw = str(explicit).strip()
        if not raw:
            raise FileNotFoundError("Explicit --qnn-sdk path is empty.")
        p = Path(raw).resolve()
        for c in (p, p / "lib" / "aarch64-windows-msvc"):
            if (c / "QnnHtp.dll").is_file() and (c / "QnnSystem.dll").is_file():
                return c
        raise FileNotFoundError(
            f"Explicit --qnn-sdk path is invalid (missing QnnHtp.dll / QnnSystem.dll): {explicit}"
        )
    candidates: list[Path] = []
    for env_k in ("QAIRT_SDK_ROOT", "QNN_SDK_ROOT"):
        v = os.environ.get(env_k)
        if v and Path(v).is_absolute():
            p = Path(v).resolve()
            candidates.extend([p, p / "lib" / "aarch64-windows-msvc"])
    for local_sdk_root in (ROOT / "qairt", ROOT / "tooling" / "sdk" / "qairt"):
        if local_sdk_root.is_dir():
            for d in sorted(local_sdk_root.iterdir(), reverse=True):
                candidates.append(d / "lib" / "aarch64-windows-msvc")
    for std_dir in (Path(r"C:\Qualcomm\AIStack\QAIRT"), Path(r"C:\Program Files\Qualcomm\AIStack\QAIRT")):
        if std_dir.is_dir():
            for d in sorted(std_dir.iterdir(), reverse=True):
                candidates.append(d / "lib" / "aarch64-windows-msvc")
    for c in candidates:
        if (c / "QnnHtp.dll").is_file() and (c / "QnnSystem.dll").is_file():
            return c
    raise FileNotFoundError(
        "Could not locate QnnHtp.dll / QnnSystem.dll. Pass --qnn-sdk <path_to_qairt_root_or_lib> "
        "or set QAIRT_SDK_ROOT / QNN_SDK_ROOT."
    )


def ensure_unified_compiler(sdk_lib_dir: Path, *, force: bool = False) -> Path:
    """Ensure native multi-graph QNN compiler binary is ready (prefers prebuilt bin/ in portable installs)."""
    portable_exe = ROOT / "bin" / "teacher_v35_unified_bench.exe"
    dev_exe = ROOT / "results" / "teacher_hexagon_v35" / "teacher_v35_unified_bench.exe"
    src = ROOT / "native" / "teacher_v35_unified_bench.cpp"
    dep_hdr = ROOT / "native" / "qnn_dep_check.hpp"
    ion_hdr = ROOT / "native" / "qnn_ion_shm.hpp"
    part_hdr = ROOT / "native" / "qnn_partition.hpp"
    json_hdr = ROOT / "native" / "third_party" / "json.hpp"
    src_files = (src, dep_hdr, ion_hdr, part_hdr, json_hdr)
    present_srcs = [p for p in src_files if p.is_file()]
    newest_src = max((p.stat().st_mtime for p in present_srcs), default=0.0)
    if not force:
        if portable_exe.is_file() and (len(present_srcs) < len(src_files) or portable_exe.stat().st_mtime >= newest_src
                                       or matches_portable_build(portable_exe, src_files)):
            return portable_exe
        if dev_exe.is_file() and len(present_srcs) == len(src_files) and dev_exe.stat().st_mtime >= newest_src:
            return dev_exe

    exe = portable_exe if ((ROOT / "bin").is_dir() and not dev_exe.parent.is_dir()) else dev_exe

    compiler: Path | None = None
    env_cxx = os.environ.get("HEXEN_CXX")
    if env_cxx and Path(env_cxx).is_file():
        compiler = Path(env_cxx).resolve()
    if compiler is None:
        tc_root = ROOT / "tooling" / "native_toolchain"
        if tc_root.is_dir():
            matches = sorted(tc_root.glob("**/aarch64-w64-mingw32-clang++.exe"), reverse=True)
            if matches:
                compiler = matches[0]
    if compiler is None:
        which = shutil.which("aarch64-w64-mingw32-clang++") or shutil.which("clang++")
        if which:
            compiler = Path(which)
    if compiler is None or not compiler.is_file():
        raise FileNotFoundError(
            "ARM64 clang++ compiler not found. Install llvm-mingw (ucrt-aarch64) into tooling/native_toolchain/, "
            "add aarch64-w64-mingw32-clang++ to PATH, or set HEXEN_CXX."
        )

    qnn_inc = sdk_lib_dir.parent.parent / "include" / "QNN"
    if not (qnn_inc / "QnnInterface.h").is_file():
        qnn_inc = ROOT / "tooling" / "sdk" / "qairt" / "2.51.40.260930" / "include" / "QNN"

    exe.parent.mkdir(parents=True, exist_ok=True)
    inc_flags = [
        f"-I{qnn_inc}",
        f"-I{ROOT / 'native' / 'third_party'}",
        f"-I{ROOT / 'native'}",
    ]
    cap_hdr_dir = ROOT / "tooling" / "capture_headers"
    if cap_hdr_dir.is_dir():
        inc_flags.append(f"-I{cap_hdr_dir}")
    cmd = [
        str(compiler),
        "-std=c++17", "-O3", "-static", "-municode",
        # Keep the builder's absolute checkout path (and user name) out of __FILE__ strings.
        f"-ffile-prefix-map={ROOT}=.",
        "-Wl,--stack,8388608",
        "-march=armv8.6-a+fp16+dotprod+i8mm",
        "-D_WIN32_WINNT=0x0A00",
        *inc_flags,
        str(src),
        "-o", str(exe),
        "-lbcrypt",
        "-lversion",
        "-ladvapi32",
    ]
    print(f"[build] Compiling {exe.relative_to(ROOT)}...", flush=True)
    subprocess.run(cmd, check=True, cwd=str(ROOT))
    return exe


def build_presets_for_graphs(res_keys: list[str], *, include_4k_tiled: bool = False) -> list[dict]:
    """Generate the ordered real-time 1x and 2x ladder presets available for the compiled resolutions."""
    rset = set(res_keys)
    presets: list[dict] = []

    labels_1x = {
        "288": ("1x 288 (Sub-320 Fast)", "288x160"),
        "320": ("1x 320 (Ultra-Fast)", "320x192"),
        "384": ("1x 384 (Fast Sync)", "384x224"),
        "448": ("1x 448 (Balanced)", "448x256"),
        "512": ("1x 512 (Sharp)", "512x288"),
        "640": ("1x 640 (Native DLSS5)", "640x360"),
        "960": ("1x 960 (Ultra-Res Mono)", "960x540"),
        "1280": ("1x 1280 (720p Mono)", "1280x720"),
    }
    for rk in ["288", "320", "384", "448", "512", "640", "960", "1280"]:
        if rk in rset:
            lbl, res_s = labels_1x[rk]
            presets.append({
                "id": f"1x_{rk}",
                "label": lbl,
                "short": f"1x {rk}",
                "res": res_s,
                "is_2x": False,
                "pass1": f"g_{rk}",
                "pass2": "",
            })

    cand_2x = [
        ("2x_288",      "2x 288 (Sub-320 2x)",       "2x 288",      "288", "288"),
        ("2x_288_384",  "2x 288->384 (Fast 2x)",     "2x 288>384",  "288", "384"),
        ("2x_320",      "2x 320 (Ultra-Fast 2x)",    "2x 320",      "320", "320"),
        ("2x_320_384",  "2x 320->384 (60Hz 2x)",     "2x 320>384",  "320", "384"),
        ("2x_384",      "2x 384 (Balanced 2x)",      "2x 384",      "384", "384"),
        ("2x_384_512",  "2x 384->512 (Sharp 2x)",    "2x 384>512",  "384", "512"),
        ("2x_512",      "2x 512 (Full 512 2x)",      "2x 512",      "512", "512"),
        ("2x_384_640",  "2x 384->640 (Native 640)",  "2x 384>640",  "384", "640"),
        ("2x_512_640",  "2x 512->640 (Ultra 640)",   "2x 512>640",  "512", "640"),
        ("2x_640_960",  "2x 640->960 (Ultra 960)",   "2x 640>960",  "640", "960"),
        ("2x_960_1280", "2x 960->1280 (720p 2x)",    "2x 960>1280", "960", "1280"),
    ]
    if include_4k_tiled and "640" in rset and "384" not in rset:
        cand_2x.append(("2x_640", "2x 640 (Full 640 2x)", "2x 640", "640", "640"))

    for pid, lbl, sh, r1, r2 in cand_2x:
        if r1 in rset and r2 in rset:
            w1, h1, _, _ = RES_SPECS[r1]
            w2, h2, _, _ = RES_SPECS[r2]
            presets.append({
                "id": pid,
                "label": lbl,
                "short": sh,
                "res": f"{w1}x{h1}->{w2}x{h2}",
                "is_2x": True,
                "pass1": f"g_{r1}",
                "pass2": f"g_{r2}",
            })

    if include_4k_tiled and res_keys:
        hi_rk = max(res_keys, key=lambda r: RES_SPECS[r][0])
        global_rk = "640" if "640" in rset else hi_rk
        hi_w = RES_SPECS[hi_rk][0]
        tile_cfg = {
            "target_w": 3840,
            "target_h": 2160,
            "global_graph": f"g_{global_rk}",
            "tile_graph": f"g_{hi_rk}",
            "overlap": 0.25 if hi_w >= 960 else 0.20,
            "hf_radius": 48 if hi_w >= 960 else 32,
        }
        presets.append({
            "id": "1x_4k_ref",
            "label": "1x 4K Ref (3840x2160 Still)",
            "short": "1x 4K",
            "res": "3840x2160",
            "is_2x": False,
            "pass1": f"g_{hi_rk}",
            "pass2": "",
            "tile_ref": dict(tile_cfg),
        })
        presets.append({
            "id": "2x_4k_ref",
            "label": "2x 4K Ref (2-Pass 3840x2160)",
            "short": "2x 4K",
            "res": "2x 3840x2160",
            "is_2x": True,
            "pass1": f"g_{hi_rk}",
            "pass2": f"g_{hi_rk}",
            "tile_ref": dict(tile_cfg),
        })
    return presets


def pad_ranges_margin(ranges: dict[str, list[float]], margin_frac: float) -> dict[str, list[float]]:
    """Expand calibrated [lo, hi] ranges symmetrically by margin_frac to avoid unseen-scene clipping."""
    if margin_frac <= 0.0:
        return {k: [float(v[0]), float(v[1])] for k, v in ranges.items()}
    out = {}
    for k, (lo, hi) in ranges.items():
        span = max(float(hi) - float(lo), 1e-6)
        pad = span * margin_frac
        out[k] = [float(lo) - pad, float(hi) + pad]
    return out


@contextmanager
def conversion_target(destination: Path, preset: str, *, export_only=False):
    """Publish a whole conversion only after export, compilation and optional bench succeed."""
    dest = destination.absolute()
    if (not dest.name or dest.is_symlink() or
            (dest.exists() and getattr(dest.lstat(), "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT)):
        raise ValueError("Choose a real model folder.")
    dest.parent.mkdir(exist_ok=True, parents=True)
    existing = dest.exists()
    if existing and any(dest.iterdir()):
        if export_only and (dest / "context/context.bin").exists():
            raise FileExistsError("Choose a separate --output for --export-only to keep the compiled model active")
        manifest = dest / "unified_manifest.json"
        if (not manifest.is_file() or manifest.is_symlink()
                or json.loads(manifest.read_bytes()).get("preset") != preset
                or not (dest / "session.json").is_file()):
            raise FileExistsError(f"Unrecognized output folder. Choose another --output for {dest}")
    stamp = dest.stat() if existing else None
    with tempfile.TemporaryDirectory(prefix=".hexen-stage-", dir=dest.parent) as root:
        staged = Path(root) / "bundle"
        yield staged
        if not (staged / "unified_manifest.json").is_file() or not (staged / "session.json").is_file():
            raise RuntimeError("Incomplete export")
        if existing:
            now = dest.stat()
            if not os.path.samestat(stamp, now) or stamp.st_mtime_ns != now.st_mtime_ns:
                raise RuntimeError("Output changed during conversion")
            backup = Path(tempfile.mkdtemp(prefix=".hexen-previous-", dir=dest.parent)) / dest.name
            dest.rename(backup)
            try:
                staged.rename(dest)
            except BaseException:
                backup.rename(dest)
                raise
            print(f"[convert] Previous folder preserved at {backup}", flush=True)
        else:
            if os.path.lexists(dest):
                raise FileExistsError(f"Another conversion created {dest}")
            staged.rename(dest)


def export_unified_bundle(
    weights_source: Path,
    out_dir: Path,
    res_keys: list[str],
    sdk_lib_dir: Path,
    *,
    preset: str = "auto",
    wbits_vit: int = 4,
    wbits_512: int | None = None,
    alpha_w8: float = 0.65,
    alpha_vit: float = 0.0,
    calib_mode: str = "synthetic",
    calib_dir: Path | None = None,
    range_margin: float | None = None,
    extract_stages: bool = False,
    preseta_u16_blocks: set[int] | None = None,
    include_4k_tiled: bool = False,
    profile_name: str = "unified",
    pb_short_320: bool = True,
    attention: str = "stock",
    tuned_strips: bool = True,
    partition_a640: bool = True,
    legacy_a640: bool = False,
    partition_b640: bool = True,
    partition_b960: bool = True,
    htp_arch: str = "auto",
    vtcm_mb: int | None = None,
    finalize_order: str = "ascending",
) -> dict:
    """Export all requested resolution graphs + unified_manifest.json + session.json (preset-a or preset-b)."""
    if out_dir.exists() and any(out_dir.iterdir()):
        raise FileExistsError("Export needs an empty staging folder")
    t_start = time.perf_counter()
    print(f"[convert] Loading & validating DLSS 5 weights (preset={preset}) from: {weights_source}", flush=True)
    # Peek/load & validate strictly before writing anything
    view, provenance = load_dlss5_view(weights_source, preset=preset, extract_stages_to=None)
    resolved_preset = provenance["preset"]
    if extract_stages:
        extract_dir = out_dir / f"extracted_{resolved_preset.replace('-', '')}"
        view, provenance = load_dlss5_view(weights_source, preset=resolved_preset, extract_stages_to=extract_dir)

    if (
        preset == "auto"
        and provenance.get("source_kind") == "pe_dll"
        and len(provenance.get("available_presets", [])) > 1
    ):
        print(
            f"[convert] Note: DLL contains BOTH {provenance['available_presets']}; "
            f"defaulting to '{resolved_preset}' (pass --preset preset-a to convert 71-block Preset A!).",
            flush=True,
        )

    ws_raw = decode_dlss5_from_view(view, resolved_preset)
    is_preseta = (resolved_preset == "preset-a")
    print(
        f"[convert] Verified {resolved_preset} ({provenance['source_kind']}, "
        f"{provenance['blocks']} blocks, {provenance['payload_bytes'] / 1e6:.2f} MB)",
        flush=True,
    )

    eff_margin = (0.10 if is_preseta else 0.04) if range_margin is None else float(range_margin)
    synth_n = 16
    eff_wbits_512 = 8 if wbits_512 is None else int(wbits_512)
    alpha_512 = 0.25 if (is_preseta and eff_wbits_512 == 4) else alpha_w8

    # Collect calibration frames
    if calib_mode == "local":
        from scripts import export_teacher_presetb_hexagon as exp640
        if os.environ.get("HEXEN_ENABLE_RESEARCH_ARCHIVE") != "1" or not (ROOT / "scripts/archive").is_dir():
            raise ValueError("--calib local needs private research data. Use --calib-dir with your own images.")
        cal_frames = exp640.collect_calibration_frames()
        cal_frames = list(cal_frames) + load_calibration_frames(None, include_synthetic=True, synth_count=synth_n)[:6]
    else:
        cal_frames = load_calibration_frames(calib_dir, include_synthetic=True, synth_count=synth_n)
    print(
        f"[convert] Calibration corpus: {len(cal_frames)} frames "
        f"(mode={calib_mode}, synth={synth_n}, margin={eff_margin*100:.1f}%)",
        flush=True,
    )

    host_arch = detect_host_htp_arch()
    target_arch = host_arch if htp_arch == "auto" else htp_arch.lower()
    is_v73 = (target_arch == "v73")
    eff_vtcm_mb = int(vtcm_mb) if vtcm_mb is not None else 8
    hw_target = dragonfly_v81.get_target_spec(target_arch, vtcm_mb=eff_vtcm_mb)
    new_640 = attention_modes.v81_640_schedule(
        target_arch, profile_name, wbits_vit, eff_wbits_512, eff_vtcm_mb)
    if is_v73:
        print(
            f"[convert] Snapdragon X / Hexagon V73 target active (vtcm={eff_vtcm_mb} MiB, dlbc=off, "
            f"offline_cross={host_arch != target_arch})",
            flush=True,
        )

    out_dir.mkdir(parents=True, exist_ok=True)
    graphs_root = out_dir / "graphs"
    graphs_root.mkdir(parents=True, exist_ok=True)

    if is_preseta:
        all_blks = set(v35a.ALL_BLK_IDS)
        if preseta_u16_blocks is None:
            ffn_u16 = set(all_blks)
            attn_u16 = set(all_blks)
            skip_u8 = set()
        else:
            ffn_u16 = set(preseta_u16_blocks)
            attn_u16 = set(preseta_u16_blocks)
            skip_u8 = all_blks - ({0} | ffn_u16)
        fused_base, act_map = v35a.build_mixed_act_weights_preseta(ws_raw, ffn_u16)
        out_tensor_name = "b70_end"
    else:
        all_blks = set(range(31))
        ffn_u16 = {1, 2}
        attn_u16 = set()
        skip_u8 = all_blks - {0, 1, 2}
        fused_base, act_map = v35.build_mixed_act_weights(ws_raw, ffn_u16)
        out_tensor_name = "b30_end"

    session_graphs = []
    manifest_graphs = []
    bench_chains = []

    for rk in res_keys:
        W, H, fw, fh = RES_SPECS[rk]
        gname = f"g_{rk}"
        lvls = tiers.make_levels(fw, fh)
        wdesc = f"W{wbits_vit} ViT + W{eff_wbits_512} C512d" if is_preseta else f"W{wbits_vit} ViT"
        print(f"[convert] Calibrating {resolved_preset} {gname} ({W}x{H}, field={fw}x{fh}, {wdesc})...", flush=True)

        # Dedicated per-resolution SmoothQuant D_k + full 16-frame ranges -> peak PSNR!
        # For ultra-high-res (>640), calibrate on 640x360 across the full corpus + 1 target-res validation frame
        # so SmoothQuant & activation ranges finish in <45s instead of 10+ minutes.
        cal_sq = cal_frames[::2] if len(cal_frames) >= 12 else cal_frames
        use_fast_hi_cal = (fw > 640)
        cal_W, cal_H, cal_fw, cal_fh = (640, 360, 640, 360) if use_fast_hi_cal else (W, H, fw, fh)
        cal_lvls = tiers.make_levels(cal_fw, cal_fh)
        ch_max: dict[str, np.ndarray] = {}
        for _, src in cal_sq:
            _, x0 = tiers.prepare_any(src, cal_W, cal_H, cal_fw, cal_fh, ws_raw)
            if is_preseta:
                v35a.trace_pass_fp32_preseta(x0, ws_raw, fused_base, act_map, cal_lvls, ranges=None, ch_max=ch_max)
            else:
                v35.trace_pass_fp32(x0, ws_raw, fused_base, act_map, cal_lvls, ranges=None, ch_max=ch_max)
        if use_fast_hi_cal and cal_frames:
            _, x0_hi = tiers.prepare_any(cal_frames[0][1], W, H, fw, fh, ws_raw)
            if is_preseta:
                v35a.trace_pass_fp32_preseta(x0_hi, ws_raw, fused_base, act_map, lvls, ranges=None, ch_max=ch_max)
            else:
                v35.trace_pass_fp32(x0_hi, ws_raw, fused_base, act_map, lvls, ranges=None, ch_max=ch_max)

        if is_preseta:
            ws_eq, fused_eq, _ = v35a.apply_exact_smoothquant_preseta(
                ws_raw, fused_base, ch_max,
                alpha_w8=alpha_w8, alpha_512=alpha_512, alpha_256=alpha_w8,
                alpha_vit=alpha_vit, smooth_input=True,
            )
            ws_eq, fused_eq = v35a.fold_m70_scales_preseta(ws_eq, fused_eq)
        else:
            ws_eq, fused_eq, _ = v35.apply_exact_smoothquant_split(
                ws_raw, fused_base, ch_max, alpha_w8=alpha_w8, alpha_vit=alpha_vit, smooth_input=True
            )
            ws_eq, fused_eq = v35.fold_m30_sc_in(ws_eq, fused_eq)

        # Zero-op per-head Q_h / K_h pre-L2Norm equilibration: because y_eq @ wq_eq == (y * d_mid) @ (wq / d_mid)
        # == y @ wq identically on all multi-head blocks (C >= 64), ch_max from Pass 1 already holds exact q_c/k_c peaks!
        fused_eq = v35.equilibrate_per_head_qk(fused_eq, ch_max)

        ranges_raw: dict[str, list[float]] = {}
        for _, src in cal_frames:
            _, x0_eq = tiers.prepare_any(src, cal_W, cal_H, cal_fw, cal_fh, ws_eq)
            if is_preseta:
                v35a.trace_pass_fp32_preseta(x0_eq, ws_eq, fused_eq, act_map, cal_lvls, ranges=ranges_raw, ch_max=None)
            else:
                v35.trace_pass_fp32(x0_eq, ws_eq, fused_eq, act_map, cal_lvls, ranges=ranges_raw, ch_max=None)
        if use_fast_hi_cal and cal_frames:
            _, x0_eq_hi = tiers.prepare_any(cal_frames[0][1], W, H, fw, fh, ws_eq)
            if is_preseta:
                v35a.trace_pass_fp32_preseta(x0_eq_hi, ws_eq, fused_eq, act_map, lvls, ranges=ranges_raw, ch_max=None)
            else:
                v35.trace_pass_fp32(x0_eq_hi, ws_eq, fused_eq, act_map, lvls, ranges=ranges_raw, ch_max=None)
        if is_preseta:
            ranges_raw = v35a.apply_convex_hull_v_bound(ranges_raw)
        ranges = pad_ranges_margin(ranges_raw, eff_margin)

        gdir = graphs_root / gname
        short_320 = pb_short_320 and not is_preseta and rk == "320"
        if is_preseta:
            pa_kwargs: dict = {}
            if fw >= 640:
                pa_kwargs["c32_strip_max_win"] = 384 if fw == 640 else 360
                pa_kwargs["c64_strip_max_win"] = 384 if fw == 640 else 360
                if fw >= 960:
                    pa_kwargs["highres_c32_ffn_band_h"] = 135 if fh == 540 else 180
            b = v35a.TeacherV35PresetABuilder(
                gdir, ranges,
                ffn_u16_blocks=ffn_u16, attn_u16_blocks=attn_u16,
                skip_u8_blocks=skip_u8, act_map=act_map,
                wbits_vit=wbits_vit, wbits_512=eff_wbits_512, wbits_512_grp=8,
                wbits_256=8, vec_mha_min_c=256, mse_clip_w4=True,
                **pa_kwargs,
            )
            x_in = b.add_act("b0_in", [1, fh, fw, 32], role=1)
            out_id = b.build_full_pass_preseta(
                x_in, "b0_in", fw, fh, ws_eq, fused_eq,
                head_w=ws_eq["head"], head_rkey="head_c", out_role=2,
                share_weights=True,
            )
            graph_opt_level = 2 if fw >= 640 else 3
        else:
            pb_kwargs: dict = {}
            if fw > 640:
                pb_kwargs["c32_strip_max_win"] = 360 if fw == 960 else 320
                pb_kwargs["other_strip_max_win"] = 360 if fw == 960 else 320
            b = v35.TeacherV35Builder(
                gdir, ranges,
                ffn_u16_blocks=ffn_u16, attn_u16_blocks=set(),
                skip_u8_blocks=skip_u8, act_map=act_map,
                wbits_vit=wbits_vit, mse_clip_w4=True,
                short_320_strips=short_320, **pb_kwargs,
            )
            x_in = b.add_act("b0_in", [1, fh, fw, 32], role=1)
            out_id = b.build_full_pass(
                x_in, "b0_in", fw, fh, ws_eq, fused_eq,
                head_w=ws_eq["head"], head_rkey="head_c", out_role=2,
                share_weights=True,
            )
            graph_opt_level = 2 if fw > 640 else 3
        in_enc = b.tensors[x_in]["enc"]
        out_enc = b.tensors[out_id]["enc"]
        b.save()
        node_count = len(b.nodes)
        schedule = None
        partition_names: list[str] | None = None
        key = resolved_preset[-1] + rk
        use_a640_partition = (
            partition_a640
            and is_preseta
            and rk == "640"
            and tuned_strips
            and attention == "stock"
        )
        use_b640_partition = (
            partition_b640
            and new_640
            and (not is_preseta)
            and rk == "640"
            and tuned_strips
            and attention == "stock"
        )
        use_b960_partition = (
            partition_b960
            and (not is_preseta)
            and fw >= 960
            and tuned_strips
            and attention == "stock"
        )
        if use_a640_partition:
            legacy = legacy_a640 or not new_640
            partition_names, part_specs, node_count, schedule = attention_modes.partition_preseta_a640(
                gdir, graphs_root, gname,
                cuts=attention_modes.A640_LIGHT_CUTS if legacy else attention_modes.A640_ALL_O3_CUTS,
                o3_max_nodes=attention_modes.A640_O3_MAX_STAGE_NODES if legacy else attention_modes.A640_ALL_O3_MAX_STAGE_NODES,
                tile_b70_rows=None if legacy else 24,
            )
        elif use_b640_partition:
            partition_names, part_specs, node_count, schedule = attention_modes.partition_presetb_highres(
                gdir, graphs_root, gname,
                cuts=attention_modes.B640_3STAGE_CUTS,
                o3_max_nodes=5000,
                core_opt_level=3,
                tile_last_rows=24,
                schedule_name="partition-b640-3stage-tile24",
            )
        elif use_b960_partition:
            partition_names, part_specs, node_count, schedule = attention_modes.partition_presetb_highres(
                gdir, graphs_root, gname,
                cuts=attention_modes.B960_O3EDGES_CUTS,
                core_opt_level=2,
                schedule_name=f"partition-b{rk}-o3edges",
            )
        elif (tuned_strips
                and (key == "a512" or key in attention_modes.STOCK_SCHEDULES)
                and not (key == "a640" and attention != "stock")):
            node_count, schedule = attention_modes.tune_stock_graph(gdir, key)
        if attention != "stock":
            node_count = attention_modes.apply_graph(gdir, resolved_preset, attention, graph_opt_level)

        # Pre-compile Dragonfly V81/V73 architectural lint gate on every physical emitted graph.
        peak_colive_mib = 0.0
        if partition_names:
            if [spec["name"] for spec in part_specs] != partition_names:
                raise ValueError(f"Partition stage order mismatch in {gname}")
            boundaries = []
            for spec in part_specs:
                if is_v73:
                    spec["graph_options"]["dlbc"] = False
                pdir = out_dir / spec["graph"]
                p_ns, p_ts = attention_modes.load_graph(pdir)
                boundaries.append(dict(name=spec["name"], inputs=[t for t in p_ts if t[1]=="1"],
                                       outputs=[t for t in p_ts if t[1]=="2"]))
                lrep = dragonfly_v81.lint_graph(
                    p_ns, p_ts, opt_level=int(spec["graph_options"]["opt_level"]), is_monolith_a640=False, target=hw_target
                )
                if not lrep["ok"]:
                    raise RuntimeError(f"V81 lint failed for {spec['name']}: {lrep['findings']}")
                peak_colive_mib = max(peak_colive_mib, float(lrep["peak_colive_mib"]))
            edge_plan = dragonfly_v81.plan_partition_edges(boundaries)
        else:
            g_ns, g_ts = attention_modes.load_graph(gdir)
            lrep = dragonfly_v81.lint_graph(
                g_ns, g_ts, opt_level=int(graph_opt_level), is_monolith_a640=(is_preseta and rk == "640"), target=hw_target
            )
            if not lrep["ok"]:
                raise RuntimeError(f"V81 lint failed for {gname}: {lrep['findings']}")
            peak_colive_mib = float(lrep["peak_colive_mib"])

        wbin_rel = f"weights_{gname}.bin"
        tiers.write_weight_pack_v2(
            out_dir / wbin_rel, "pure", W, H, fw, fh, lvls[1][0], lvls[1][1],
            ws_eq, in_enc, out_enc,
        )
        dlbc_on = (not is_v73) and (rk not in ("288", "320"))
        if partition_names:
            session_graphs.extend(part_specs)
        else:
            session_graphs.append({
                "name": gname,
                "graph": f"graphs/{gname}",
                "graph_options": {"dlbc": dlbc_on, "opt_level": graph_opt_level},
            })
        manifest_graphs.append({
            "name": gname,
            "res_key": rk,
            "valid": [W, H],
            "field": [fw, fh],
            "in_tensor": "b0_in",
            "out_tensor": out_tensor_name,
            "in_bits": int(in_enc["bits"]),
            "in_scale": float(in_enc["scale"]),
            "in_zp": int(in_enc["zp"]),
            "out_bits": int(out_enc["bits"]),
            "out_scale": float(out_enc["scale"]),
            "out_zp": int(out_enc["zp"]),
            "weights_file": wbin_rel,
            "graph_dir": str(Path("graphs") / gname),
            **({"partition_graphs": partition_names, "partition_plan": edge_plan} if partition_names else {}),
            **({"schedule": schedule} if schedule else {}),
            **({"full_res_strip_rows": 2} if short_320 else {}),
            "v81_lint_ok": True,
            "v81_peak_colive_mib": round(peak_colive_mib, 3),
            "nodes": node_count,
            "params_m": round(b.param_count / 1e6, 2),
            "gop": round(2.0 * b.mac_count / 1e9, 2),
        })
        print(f"          {gname}: nodes={node_count} params={b.param_count/1e6:.2f}M GOP={2*b.mac_count/1e9:.2f}", flush=True)

    presets = build_presets_for_graphs(res_keys, include_4k_tiled=include_4k_tiled)
    for pr in presets:
        if pr["is_2x"] and "tile_ref" not in pr:
            bench_chains.append([pr["pass1"], pr["pass2"]])

    if include_4k_tiled:
        default_preset = "1x_640" if "640" in res_keys else presets[0]["id"]
    else:
        default_preset = "1x_384" if "384" in res_keys else presets[0]["id"]

    # Also copy default graph's cpu_front_back_weights.bin to root for backwards inspection compatibility
    def_rk = "640" if (include_4k_tiled and "640" in res_keys) else ("384" if "384" in res_keys else res_keys[0])
    def_g = next((g for g in manifest_graphs if g["res_key"] == def_rk), manifest_graphs[0])
    shutil.copy2(out_dir / def_g["weights_file"], out_dir / "cpu_front_back_weights.bin")

    if finalize_order == "highres-first":
        # Keep UI manifest order ascending while finalizing highest-resolution graphs first in context.bin
        # (preserving stage p0..pN order within any partitioned logical graph).
        def _graph_res_width(spec: dict) -> int:
            nm = spec.get("name", "")
            parts = nm.split("_")
            if len(parts) >= 2 and parts[1].isdigit():
                return RES_SPECS.get(parts[1], (0, 0, 0, 0))[0]
            return 0

        grouped: list[tuple[int, list[dict]]] = []
        for spec in session_graphs:
            w_key = _graph_res_width(spec)
            if grouped and grouped[-1][0] == w_key:
                grouped[-1][1].append(spec)
            else:
                grouped.append((w_key, [spec]))
        grouped.sort(key=lambda item: -item[0])
        session_graphs = [s for _, items in grouped for s in items]

    ctx_opts: dict = {"weight_sharing": False}
    if target_arch != host_arch:
        ctx_opts["offline_htp_arch"] = 73 if is_v73 else 81

    session = {
        "format": "dlss5_hexagon_unified_v1",
        "preset": resolved_preset,
        "target_htp_arch": target_arch,
        "finalize_order": finalize_order,
        "share_mode": "same_name",
        "context_options": ctx_opts,
        "graph_options": {
            "vtcm_mb": eff_vtcm_mb,
            "opt_level": 3,
            "rpc_polling_us": 1000,
            "dcvs_burst": True,
            "sleep_latency_us": 10,
            "hmx_timeout_us": 30000,
            "zero_copy_ion": True,
        },
        "graphs": session_graphs,
        "bench_chains": bench_chains,
    }
    (out_dir / "session.json").write_text(json.dumps(session, indent=2), encoding="utf-8")

    clean_prov = dict(provenance)
    if "source_path" in clean_prov and clean_prov["source_path"]:
        clean_prov["source_path"] = Path(str(clean_prov["source_path"])).name

    manifest = {
        "format": "dlss5_hexagon_unified_v1",
        "preset": resolved_preset,
        "profile": profile_name,
        "target_htp_arch": target_arch,
        "finalize_order": finalize_order,
        "attention": attention,
        "wbits_vit": wbits_vit,
        "wbits_512": eff_wbits_512,
        "default_preset": default_preset,
        "model_version": clean_prov.get("model_version"),
        "resource_sha256": clean_prov.get("resource_sha256"),
        "resource_sha256_known": clean_prov.get("resource_sha256_known"),
        "provenance": clean_prov,
        "calibration": {
            "mode": calib_mode,
            "num_frames": len(cal_frames),
            "range_margin": eff_margin,
        },
        "graphs": manifest_graphs,
        "presets": presets,
    }
    (out_dir / "unified_manifest.json").write_text(json.dumps(manifest, indent=2), encoding="utf-8")
    dt = time.perf_counter() - t_start
    print(f"[convert] Exported {resolved_preset} ({len(manifest_graphs)} graphs + {len(presets)} live presets) in {dt:.1f}s -> {out_dir}", flush=True)
    return manifest


def main() -> None:
    ap = argparse.ArgumentParser(
        description="Convert user-supplied DLSS 5 (nvngx_dlssnr.dll or extracted preset-a / preset-b) to a unified Hexagon V81 multi-graph bundle."
    )
    ap.add_argument("--attention", choices=attention_modes.MODES, default="stock",
                    help="Global attention arithmetic. Non-stock builds get a separate directory by default.")
    ap.add_argument("--tuned-strips", action=argparse.BooleanOptionalAction, default=True,
                    help="Use tested schedules for unified stock W4 ViT / W8 C512 grids.")
    ap.add_argument(
        "--partition-a640", action=argparse.BooleanOptionalAction, default=True,
        help="Partition stock Preset A 640x360 into 8 stages on standard V81 unified W4, otherwise 7 stages "
             "(~74.9 ms vs 80.0 ms 7-stage O=2 core, -6.4%%, 0 MiB spill, bit-exact U16; use --no-partition-a640 for monolithic O=2).",
    )
    ap.add_argument("--legacy-a640", action="store_true",
                    help="Use the r11 seven-stage A640 schedule when partitioning is enabled.")
    ap.add_argument(
        "--partition-b640", action=argparse.BooleanOptionalAction, default=True,
        help="Partition standard V81 unified W4 stock Preset B 640x360 into 3 All-O=3 stages + b30 24-row tiling "
             "(20.50 ms vs 20.97 ms monolith, -2.27%%, spill 28.3->4.6 MiB, bit-exact U16; use --no-partition-b640 for monolithic O=3).",
    )
    ap.add_argument(
        "--partition-b960", action=argparse.BooleanOptionalAction, default=True,
        help="Partition high-res Preset B >=960x540 (ref4k) into 5 zero-copy ION stages with O=3 boundary + O=2 core "
             "(49.7 ms vs 91.4 ms monolith, -45.6%% / 1.84x faster, bit-exact U16; use --no-partition-b960 for monolithic O=2).",
    )
    ap.add_argument(
        "--weights", "-w", type=Path, required=True,
        help="Path to your NVIDIA nvngx_dlssnr.dll, a .zip containing it, or an extracted preset-a / preset-b weights directory.",
    )
    ap.add_argument(
        "--preset", "-p", choices=["auto", "preset-a", "preset-b", "both", "a", "b"], default="auto",
        help="Which DLSS 5 weight resource to extract: 'auto' (default), 'preset-a' (71-blk 145.8M WEIGHTS_HT), 'preset-b' (31-blk 114.1M WEIGHTS_CC_SMALL_FP8), or 'both' (converts both from one 310.9.16+ DLL).",
    )
    ap.add_argument(
        "--output", "-o", type=Path, default=None,
        help="Output bundle directory (default: models/dlss5_presetb_unified for preset-b, or models/dlss5_preseta_unified for preset-a).",
    )
    ap.add_argument(
        "--profile", choices=list(PROFILES.keys()), default="unified",
        help="Preset profile: unified (320/384/448/512/640 W4), fast (320/384/512 W4), hq (384/512/640 W8), or ref4k (W8-HQ + 3840x2160 4K Still-Image Reference).",
    )
    ap.add_argument(
        "--resolutions", type=str, default=None,
        help="Optional comma-separated override of resolutions from {288,320,384,448,512,640,960,1280}, e.g. '320,384,512'.",
    )
    ap.add_argument(
        "--pb-short-320", action=argparse.BooleanOptionalAction, default=None,
        help="Use two-row full-resolution Swin strips on Preset B W4 320 (default on). "
             "Use --no-pb-short-320 for the original four-row schedule.",
    )
    ap.add_argument(
        "--wbits-vit", type=int, choices=[4, 8], default=None,
        help="Override ViT weight precision (4 = fast/compact W4-MSE, 8 = +2dB HQ W8).",
    )
    ap.add_argument(
        "--wbits-512", type=int, choices=[4, 8], default=None,
        help="Override C=512 dense weight precision for preset-a (8 = default peak PSNR/speed, 4 = -12.4MB/graph).",
    )
    ap.add_argument(
        "--calib", choices=["synthetic", "local"], default="synthetic",
        help="Calibration source: 'synthetic' (default, zero external files required) or 'local' (dev dataset + synthetic).",
    )
    ap.add_argument(
        "--calib-dir", type=Path, default=None,
        help="Optional directory of user PNG/JPG game screenshots to include in SmoothQuant/PTQ calibration.",
    )
    ap.add_argument(
        "--range-margin", type=float, default=None,
        help="Fractional activation range safety margin (default: 0.04 for preset-b, 0.10 + convex-hull V-bound for preset-a).",
    )
    ap.add_argument(
        "--qnn-sdk", type=str, default=None,
        help="Path to Qualcomm QAIRT/QNN SDK root or lib/aarch64-windows-msvc directory.",
    )
    ap.add_argument(
        "--extract-stages", action="store_true",
        help="Also write extracted manifest.json + model/stage-*.bin into <output>/extracted_<preset>.",
    )
    ap.add_argument(
        "--export-only", action="store_true",
        help="Export graphs + manifests only (skip Hexagon V81 QNN compilation and benchmarking).",
    )
    ap.add_argument(
        "--skip-bench", action="store_true",
        help="Compile context.bin on Hexagon V81 but skip post-compile live latency benchmark.",
    )
    ap.add_argument("--bench-runs", type=int, default=25, help="Benchmark iterations per graph/chain.")
    ap.add_argument(
        "--htp-arch",
        choices=["auto", "v81", "v73"],
        default="auto",
        help="Target Hexagon HTP arch: auto (detect host V81/V73), v81 (Snapdragon X2), or v73 (Snapdragon X1 Community Preview).",
    )
    ap.add_argument(
        "--vtcm-mb",
        choices=["auto", "4", "8"],
        default="auto",
        help="VTCM size budget in MiB (auto=8 MiB with runtime auto-clamp on 4 MiB X1 SKUs).",
    )
    ap.add_argument(
        "--finalize-order",
        choices=["ascending", "highres-first"],
        default="ascending",
        help="Graph finalization order inside context.bin (ascending default; highres-first prioritizes 640/512 throughput).",
    )
    ap.add_argument("--skip-dep-check", action="store_true", help="Skip startup driver, QAIRT runtime, & dependency version audit.")
    args = ap.parse_args()

    if not args.skip_dep_check:
        dep_res = warn_if_insufficient(mode="convert", qnn_sdk=args.qnn_sdk)
        if any(r.status == "error" for r in dep_res):
            raise SystemExit(1)

    prof = PROFILES[args.profile]
    include_4k_tiled = bool(prof.get("include_4k_tiled", False))
    explicit_res = [r.strip() for r in args.resolutions.split(",") if r.strip()] if args.resolutions else None
    if explicit_res:
        for rk in explicit_res:
            if rk not in RES_SPECS:
                raise ValueError(f"Unsupported resolution '{rk}'. Valid options: {list(RES_SPECS.keys())}")
    wbits_vit = args.wbits_vit if args.wbits_vit is not None else prof["wbits_vit"]
    alpha_vit = 0.0 if wbits_vit == 4 else prof["alpha_vit"]

    sdk_lib_dir = discover_qnn_sdk(args.qnn_sdk)
    host_arch = detect_host_htp_arch()
    target_arch = host_arch if args.htp_arch == "auto" else args.htp_arch
    is_offline_cross = (target_arch != host_arch)
    vtcm_override = None if args.vtcm_mb == "auto" else int(args.vtcm_mb)
    presets_to_run = ["preset-b", "preset-a"] if args.preset == "both" else [args.preset]
    built_outputs: list[Path] = []
    suffix = "4k_ref" if args.profile == "ref4k" else "unified"
    if is_offline_cross:
        suffix += f"_{target_arch}"
    if args.pb_short_320 is False:
        suffix += "_legacy320"
    suffix += attention_modes.suffix(args.attention)

    for cur_preset in presets_to_run:
        if args.preset == "both":
            resolved_p = cur_preset
            base_out = args.output if args.output is not None else (ROOT / "models")
            out_dir = base_out / (f"dlss5_presetb_{suffix}" if cur_preset == "preset-b" else f"dlss5_preseta_{suffix}")
        else:
            out_dir = args.output
            if cur_preset in ("preset-a", "a"):
                resolved_p = "preset-a"
            elif cur_preset in ("preset-b", "b"):
                resolved_p = "preset-b"
            else:
                _, peek_meta = load_dlss5_view(args.weights, preset=cur_preset)
                resolved_p = peek_meta["preset"]
            if out_dir is None:
                out_dir = ROOT / "models" / (f"dlss5_preseta_{suffix}" if resolved_p == "preset-a" else f"dlss5_presetb_{suffix}")

        if explicit_res:
            cur_res = list(explicit_res)
        elif resolved_p == "preset-a" and "resolutions_preseta" in prof:
            cur_res = list(prof["resolutions_preseta"])
        else:
            cur_res = list(prof["resolutions"])

        if args.pb_short_320 and args.preset != "both" and resolved_p != "preset-b":
            ap.error("--pb-short-320 requires Preset B.")
        if args.pb_short_320 and resolved_p == "preset-b" and (wbits_vit != 4 or "320" not in cur_res):
            ap.error("--pb-short-320 requires W4 ViT and a resolution list containing 320.")

        with conversion_target(out_dir, resolved_p, export_only=args.export_only) as staged:
            export_unified_bundle(
                args.weights, staged, cur_res, sdk_lib_dir,
                preset=cur_preset,
                wbits_vit=wbits_vit, wbits_512=args.wbits_512,
                alpha_w8=0.65, alpha_vit=alpha_vit,
                calib_mode=args.calib, calib_dir=args.calib_dir,
                range_margin=args.range_margin, extract_stages=args.extract_stages,
                include_4k_tiled=include_4k_tiled, profile_name=args.profile,
                pb_short_320=args.pb_short_320 is not False,
                attention=args.attention, tuned_strips=args.tuned_strips,
                partition_a640=args.partition_a640,
                legacy_a640=args.legacy_a640,
                partition_b640=args.partition_b640,
                partition_b960=args.partition_b960,
                htp_arch=target_arch, vtcm_mb=vtcm_override,
                finalize_order=args.finalize_order,
            )

            if not args.export_only:
                exe = ensure_unified_compiler(sdk_lib_dir)
                print(f"[compile] Compiling {len(cur_res)} logical grids (target={target_arch})...", flush=True)
                env = {**os.environ, "QAIRT_SDK_ROOT": str(sdk_lib_dir.resolve())}
                if not is_offline_cross and not os.environ.get("ADSP_LIBRARY_PATH"):
                    try:
                        env = sdk_htp_environment(sdk_lib_dir, arch=target_arch)
                    except OSError:
                        pass
                try:
                    subprocess.run([str(exe), str(staged), "--compile-multi"], check=True, cwd=str(ROOT), env=env)
                except subprocess.CalledProcessError as exc:
                    from scripts.check_dependencies import emit_failure_telemetry
                    emit_failure_telemetry(
                        "convert_compile",
                        f"QNN multi-graph compiler failed for {resolved_p} (target={target_arch})",
                        exit_code=exc.returncode,
                        qnn_sdk=sdk_lib_dir,
                    )
                    raise SystemExit(1) from None
                if not (staged / "context/context.bin").stat().st_size:
                    raise RuntimeError("Compiler returned an empty context")
                if is_offline_cross:
                    print(
                        f"[compile] Offline {target_arch.upper()} context.bin compiled and inspected cleanly; "
                        f"skipping live --bench-multi on {host_arch.upper()} host.",
                        flush=True,
                    )
                elif not args.skip_bench:
                    print("[bench] Benchmarking 1x graphs and 2x chains...", flush=True)
                    try:
                        subprocess.run([str(exe), str(staged), "--bench-multi", str(args.bench_runs)],
                                       check=True, cwd=str(ROOT), env=env)
                    except subprocess.CalledProcessError as exc:
                        from scripts.check_dependencies import emit_failure_telemetry
                        emit_failure_telemetry(
                            "convert_bench_warn" if target_arch == "v73" else "convert_bench",
                            f"Post-compile Hexagon {target_arch.upper()} benchmark failed",
                            exit_code=exc.returncode,
                            qnn_sdk=sdk_lib_dir,
                        )
                        if target_arch == "v73":
                            print(
                                "[bench] WARNING: Keeping compiled Snapdragon X (V73) context.bin despite benchmark error.",
                                file=sys.stderr,
                                flush=True,
                            )
                        else:
                            raise SystemExit(1) from None
        built_outputs.append(out_dir)

    print("\n=== Conversion Complete! ===", flush=True)
    for out_dir in built_outputs:
        print(f"Bundle : {out_dir.resolve()}", flush=True)
    primary = built_outputs[0]
    selection = f" --attention {args.attention}" if args.attention != "stock" else ""
    print(f'Launch with .\\HexEn.ps1 --config "{primary}"{selection} --sync --threads 8', flush=True)


if __name__ == "__main__":
    main()
