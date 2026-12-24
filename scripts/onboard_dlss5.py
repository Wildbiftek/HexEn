"""Interactive Bring-Your-Own DLSS 5 Weights Onboarding Wizard for HexEn.

Helps public users convert their own local NVIDIA `nvngx_dlssnr.dll` (or `.zip` /
extracted directory) into Hexagon V81-optimized `1x + 2x` unified ladder bundles
under `models/` with zero bundled proprietary weights.

Features:
  - Preflight driver, QAIRT SDK, ARM64 Clang++, and Python dependency check
  - Native Windows file picker (comdlg32 `GetOpenFileNameW`, no tkinter needed)
    when `--weights` is omitted in an interactive terminal
  - Automatic detection of Preset B (`WEIGHTS_CC_SMALL_FP8`, 31 blocks) and
    Preset A (`WEIGHTS_HT`, 71 blocks) inside `nvngx_dlssnr.dll` (`310.9.16+`
    DLLs contain both!) via strictly data-only PE32+ parsing
  - Supports converting Preset B, Preset A, or BOTH in one step into `models/`
  - Optional immediate launch into the HexEn real-time click-through overlay

Usage:
  python -m scripts.onboard_dlss5
  python -m scripts.onboard_dlss5 --weights "C:\\path\\to\\nvngx_dlssnr.dll" --preset both
  python -m scripts.onboard_dlss5 --weights "C:\\path\\to\\nvngx_dlssnr.dll" --preset preset-b --profile fast --launch
"""
from __future__ import annotations

import argparse
import ctypes
from ctypes import wintypes
import os
from pathlib import Path
import subprocess
import tempfile
import sys

ROOT = Path(__file__).resolve().parent.parent
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from nrprobe.dependency_check import detect_host_htp_arch, warn_if_insufficient
from scripts import attention_modes
from nrprobe.dlss5_extractor import (
    DLSS5FormatError,
    StaticPEReader,
    list_pe_dlss5_presets,
    load_dlss5_view,
    validate_dlss5_resource_blob,
)


def discover_existing_bundles() -> list[Path]:
    """Return compiled Hexagon V81 bundles currently present in models/ or local results/."""
    found: list[Path] = []
    seen: set[str] = set()

    def _add(p: Path) -> None:
        if (p / "context" / "context.bin").is_file() and (p / "session.json").is_file():
            key = str(p.resolve()).lower()
            if key not in seen:
                seen.add(key)
                found.append(p)

    models_dir = ROOT / "models"
    if models_dir.is_dir():
        for name in (
            "dlss5_presetb_unified_v73",
            "dlss5_preseta_unified_v73",
            "dlss5_presetb_unified",
            "dlss5_preseta_unified",
            "dlss5_presetb_4k_ref",
            "dlss5_preseta_4k_ref",
        ):
            _add(models_dir / name)
        for d in sorted(models_dir.iterdir()):
            if d.is_dir():
                _add(d)

    for rel in (
        Path("results") / "teacher_hexagon_v35" / "v35_unified_ladder",
        Path("results") / "teacher_hexagon_v35_preseta" / "v35_preseta_unified_ladder",
        Path("results") / "teacher_hexagon_v35" / "v35_4k_ref_ladder",
        Path("results") / "teacher_hexagon_v35_preseta" / "v35_preseta_4k_ref_ladder",
    ):
        _add(ROOT / rel)
    return found


def pick_weights_file_windows() -> Path | None:
    """Open native Win32 File Open dialog for nvngx_dlssnr.dll / .zip (zero tkinter dependency)."""
    if os.name != "nt":
        return None
    try:
        class _OPENFILENAMEW(ctypes.Structure):
            _fields_ = [
                ("lStructSize", wintypes.DWORD),
                ("hwndOwner", wintypes.HWND),
                ("hInstance", wintypes.HINSTANCE),
                ("lpstrFilter", wintypes.LPCWSTR),
                ("lpstrCustomFilter", wintypes.LPWSTR),
                ("nMaxCustFilter", wintypes.DWORD),
                ("nFilterIndex", wintypes.DWORD),
                ("lpstrFile", wintypes.LPWSTR),
                ("nMaxFile", wintypes.DWORD),
                ("lpstrFileTitle", wintypes.LPWSTR),
                ("nMaxFileTitle", wintypes.DWORD),
                ("lpstrInitialDir", wintypes.LPCWSTR),
                ("lpstrTitle", wintypes.LPCWSTR),
                ("Flags", wintypes.DWORD),
                ("nFileOffset", wintypes.WORD),
                ("nFileExtension", wintypes.WORD),
                ("lpstrDefExt", wintypes.LPCWSTR),
                ("lCustData", wintypes.LPARAM),
                ("lpfnHook", ctypes.c_void_p),
                ("lpTemplateName", wintypes.LPCWSTR),
                ("pvReserved", ctypes.c_void_p),
                ("dwReserved", wintypes.DWORD),
                ("FlagsEx", wintypes.DWORD),
            ]

        buf = ctypes.create_unicode_buffer(4096)
        ofn = _OPENFILENAMEW()
        ofn.lStructSize = ctypes.sizeof(_OPENFILENAMEW)
        ofn.lpstrFilter = "DLSS 5 Weights (nvngx_dlssnr.dll; *.zip)\0nvngx_dlssnr.dll;*.dll;*.zip\0All Files (*.*)\0*.*\0\0"
        ofn.lpstrFile = ctypes.cast(buf, wintypes.LPWSTR)
        ofn.nMaxFile = len(buf)
        ofn.lpstrTitle = "HexEn — Select your local nvngx_dlssnr.dll (or .zip)"
        ofn.Flags = 0x00001000 | 0x00000800 | 0x00000008  # FILEMUSTEXIST | PATHMUSTEXIST | NOCHANGEDIR
        if ctypes.windll.comdlg32.GetOpenFileNameW(ctypes.byref(ofn)):
            chosen = buf.value.strip()
            if chosen:
                return Path(chosen)
    except Exception:
        return None
    return None


def inspect_weights_source(weights_path: Path) -> list[str]:
    """Return available & layout-validated DLSS 5 presets ('preset-b', 'preset-a') without executing code."""
    p = weights_path.resolve()
    if p.is_file() and p.suffix.lower() == ".dll":
        raw = p.read_bytes()
        pe = StaticPEReader(raw)
        res_map = list_pe_dlss5_presets(pe.list_resources())
        if not res_map:
            raise DLSS5FormatError(
                f"'{p.name}' does not contain DLSS 5 resources WEIGHTS_CC_SMALL_FP8 or WEIGHTS_HT."
            )
        for preset_key, res in res_map.items():
            blob = memoryview(raw)[res["file_offset"]:res["file_offset"] + res["size"]]
            validate_dlss5_resource_blob(blob, preset_key)
        return list(res_map.keys())
    _, meta = load_dlss5_view(p, preset="auto")
    avail = list(meta.get("available_presets") or [])
    if not avail and meta.get("preset"):
        avail = [meta["preset"]]
    return avail


def _prompt_weights_path(use_dialog: bool) -> Path | None:
    if use_dialog and os.name == "nt":
        print("[HexEn] Opening Windows file picker for your local nvngx_dlssnr.dll (or .zip)...", flush=True)
        picked = pick_weights_file_windows()
        if picked is not None:
            return picked
        print("[HexEn] File picker closed; you can also paste a path below.", flush=True)
    if not sys.stdin.isatty():
        return None
    raw = input("Path to your nvngx_dlssnr.dll, .zip, or extracted weights folder (Enter to cancel): ").strip()
    if not raw:
        return None
    raw = raw.strip('"').strip("'")
    return Path(raw)


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(
        description="HexEn interactive BYO DLSS 5 weight onboarding wizard (converts your local nvngx_dlssnr.dll for Hexagon V81)."
    )
    ap.add_argument("--weights", "-w", type=Path, default=None, help="Path to local nvngx_dlssnr.dll, .zip, or extracted folder.")
    ap.add_argument(
        "--preset", "-p", choices=["auto", "preset-b", "preset-a", "both"], default="auto",
        help="Preset to convert: auto (interactive if both exist), preset-b, preset-a, or both.",
    )
    ap.add_argument(
        "--profile", choices=["unified", "fast", "hq", "ref4k"], default=None,
        help="Ladder profile (default: unified 5-res 320..640 parity for both Preset B & Preset A; ref4k for 3840x2160 4K Still-Image Reference).",
    )
    ap.add_argument("--calib-dir", type=Path, default=None, help="Optional directory of local PNG/JPG screenshots for custom calibration.")
    ap.add_argument("--qnn-sdk", type=str, default=None, help="Explicit QAIRT/QNN SDK root if not in QAIRT_SDK_ROOT or tooling/sdk/qairt.")
    ap.add_argument("--no-dialog", action="store_true", help="Skip Windows file picker dialog and prompt in console instead.")
    ap.add_argument("--attention", choices=attention_modes.MODES, default="stock",
                    help="Global attention arithmetic for all requested bundles.")
    ap.add_argument("--htp-arch", choices=["auto", "v81", "v73"], default="auto",
                    help="Target Hexagon HTP architecture (auto detects Snapdragon X2 V81 or X1 V73).")
    ap.add_argument("--vtcm-mb", choices=["auto", "4", "8"], default="auto",
                    help="Optional VTCM size budget in MiB (auto=8 MiB with live runtime clamp).")
    ap.add_argument("--skip-bench", action="store_true", help="Skip post-compile Hexagon benchmark.")
    ap.add_argument("--skip-dep-check", action="store_true", help="Skip driver/SDK dependency check.")
    ap.add_argument("--launch", action="store_true", help="Automatically launch the HexEn overlay once conversion completes.")
    ap.add_argument("--tray-import", action="store_true", help="Import missing real-time models from the tray")
    ap.add_argument("--no-launch", action="store_true", help="Exit after conversion without launching the overlay.")
    args = ap.parse_args(argv)

    host_arch = detect_host_htp_arch()
    print("=== HexEn — Bring Your Own DLSS 5 Weights Onboarding ===", flush=True)
    print("HexEn ships zero proprietary NVIDIA weights. Your local nvngx_dlssnr.dll is parsed", flush=True)
    print("strictly as static PE32+ data (never executed) and compiled into models/.\n", flush=True)
    if host_arch == "v73" or args.htp_arch == "v73":
        print(
            "[HexEn] Snapdragon X (Hexagon V73, 45 TOPS) Community Preview active:\n"
            "        DLBC auto-disabled, VTCM auto-clamped, and playable Async 1x_384 default selected.\n",
            flush=True,
        )

    if not args.skip_dep_check:
        dep_res = warn_if_insufficient(mode="convert", qnn_sdk=args.qnn_sdk)
        if any(r.status == "error" for r in dep_res):
            from scripts.check_dependencies import emit_failure_telemetry
            err_keys = ", ".join(r.key for r in dep_res if r.status == "error")
            emit_failure_telemetry(
                "onboard_dep_check",
                f"Preflight dependency check blocked conversion ({err_keys})",
                exit_code=1,
                qnn_sdk=args.qnn_sdk,
            )
            print(f"\n[HexEn] Please resolve the [ERROR] dependency item(s) above before compiling for Hexagon {host_arch.upper()}.", file=sys.stderr)
            return 1

    weights_path = args.weights
    if args.tray_import and weights_path is None and not args.no_dialog:
        weights_path = pick_weights_file_windows()
        if weights_path is None:
            return 3  # Picker canceled. Keep the tray available for another try.
    if weights_path is None:
        weights_path = _prompt_weights_path(use_dialog=not args.no_dialog)
        if weights_path is None:
            print("[HexEn] No weights file selected. Run again with --weights \"C:\\path\\to\\nvngx_dlssnr.dll\".")
            return 2

    if not weights_path.exists():
        print(f"[HexEn] Error: Path not found: {weights_path}", file=sys.stderr)
        return 2

    try:
        avail = inspect_weights_source(weights_path)
    except Exception as exc:
        print(f"[HexEn] Error validating '{weights_path}': {exc}", file=sys.stderr)
        return 2

    print(f"[HexEn] Verified '{weights_path.name}' -> available preset(s): {', '.join(avail)}", flush=True)

    if args.tray_import:
        missing=[]
        for tag in avail:
            dest=ROOT/"models"/("dlss5_"+tag.replace("-","")+"_unified")
            if not dest.exists():
                missing.append(tag)
        if not missing:
            return 4
        avail=missing
        print("Importing new real-time models only. Existing model folders will be kept.",flush=True)

    target_is_v73 = (args.htp_arch == "v73") or (args.htp_arch == "auto" and host_arch == "v73")
    default_profile = "fast" if target_is_v73 else "unified"
    preset_choice = args.preset
    build_jobs: list[tuple[str, str]] = []
    if preset_choice == "auto":
        if len(avail) > 1 and sys.stdin.isatty():
            print("\nThis DLL contains BOTH DLSS 5 neural rendering architectures:")
            print("  [1] Preset B  |  Faster. Recommended for a first game.")
            print("  [2] Preset A  |  Deeper model. Takes longer to build and run.")
            print("  [3] Both real-time presets")
            if not args.tray_import:
                print("  [4] Both real-time presets and Studio 4K still-image models")
            sel = input("Choose a number or press Enter for B: ").strip()
            if sel == "4" and not args.tray_import:
                build_jobs = [("preset-b", args.profile or default_profile), ("preset-a", args.profile or default_profile),
                              ("preset-b", "ref4k"), ("preset-a", "ref4k")]
            else:
                preset_choice = {"2": "preset-a", "3": "both"}.get(sel, "preset-b")
        else:
            preset_choice = "preset-b" if "preset-b" in avail else avail[0]

    if not build_jobs:
        presets_to_build = ["preset-b", "preset-a"] if preset_choice == "both" else [preset_choice]
        presets_to_build = [p for p in presets_to_build if p in avail]
        if not presets_to_build:
            print(f"[HexEn] Requested preset '{preset_choice}' is not present in '{weights_path.name}' (found: {avail}).", file=sys.stderr)
            return 2
        build_jobs = [(p, args.profile or default_profile) for p in presets_to_build]
    else:
        build_jobs = [(p, prof) for p, prof in build_jobs if p in avail]

    built_dirs: list[Path] = []
    for ptag, prof in build_jobs:
        suffix = "4k_ref" if prof == "ref4k" else "unified"
        suffix += attention_modes.suffix(args.attention)
        out_dir = ROOT / "models" / (f"dlss5_presetb_{suffix}" if ptag == "preset-b" else f"dlss5_preseta_{suffix}")
        cmd = [
            sys.executable, "-m", "scripts.convert_dlss5_weights",
            "--weights", str(weights_path),
            "--preset", ptag,
            "--profile", prof,
            "--attention", args.attention,
            "--output", str(out_dir),
            "--skip-dep-check",
        ]
        if args.calib_dir:
            cmd += ["--calib-dir", str(args.calib_dir)]
        if args.qnn_sdk:
            cmd += ["--qnn-sdk", args.qnn_sdk]
        if args.htp_arch != "auto":
            cmd += ["--htp-arch", args.htp_arch]
        if args.vtcm_mb != "auto":
            cmd += ["--vtcm-mb", args.vtcm_mb]
        if args.skip_bench:
            cmd.append("--skip-bench")
        print(f"\n[HexEn] Converting {ptag} (profile={prof}) -> {out_dir.relative_to(ROOT)}...", flush=True)
        try:
            if args.tray_import:
                # A failed conversion must never expose a half-written model to the tray.
                out_dir.parent.mkdir(parents=True,exist_ok=True)
                if out_dir.exists():
                    return 4
                with tempfile.TemporaryDirectory(dir=ROOT,prefix="hexen-import-") as work:
                    staged=Path(work)/"model"
                    cmd[cmd.index("--output")+1]=str(staged)
                    subprocess.run(cmd,check=True,cwd=str(ROOT))
                    if not all((staged/f).is_file() for f in ("session.json","unified_manifest.json","context/context.bin")):
                        print("The compiler did not produce a complete real-time model.",file=sys.stderr)
                        return 1
                    # On Windows rename fails if another importer already created the destination.
                    staged.rename(out_dir)
            else:
                subprocess.run(cmd, check=True, cwd=str(ROOT))
        except subprocess.CalledProcessError as exc:
            from scripts.check_dependencies import emit_failure_telemetry
            emit_failure_telemetry(
                "onboard_convert",
                f"Weight onboarding failed for {ptag} (profile={prof}, target={args.htp_arch})",
                exit_code=exc.returncode,
                qnn_sdk=args.qnn_sdk,
            )
            return 1
        built_dirs.append(out_dir)

    print("\n=== HexEn Onboarding Complete ===", flush=True)
    for d in built_dirs:
        print(f"  Ready bundle: {d}", flush=True)
    primary = built_dirs[0]
    selection = f" --attention {args.attention}" if args.attention != "stock" else ""
    if target_is_v73:
        print(f'\nLaunch with .\\HexEn.ps1 --config "{primary.relative_to(ROOT)}"{selection} --threads 4',
              flush=True)
    else:
        print(f'\nLaunch with .\\HexEn.ps1 --config "{primary.relative_to(ROOT)}"{selection} --sync --threads 8',
              flush=True)

    if args.tray_import:
        return 0
    should_launch = args.launch
    if not should_launch and not args.no_launch and sys.stdin.isatty():
        ans = input("\nLaunch HexEn overlay on whole screen now? [Y/n]: ").strip().lower()
        should_launch = ans in ("", "y", "yes")

    if should_launch:
        launch_cmd = [
            sys.executable, "-m", "scripts.run_universal_overlay",
            "--model-dir", str(primary),
        ]
        if host_arch != "v73":
            launch_cmd.extend(["--sync", "--threads", "8"])
        if args.attention != "stock":
            launch_cmd.extend(["--attention", args.attention])
        return subprocess.run(launch_cmd, cwd=str(ROOT)).returncode
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
