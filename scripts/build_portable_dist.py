"""Build a Zero-Installer, Copy-Into-Any-Working-Directory Portable HexEn Distribution.

Stages a clean, relocatable `dist/HexEn-Portable/` folder (and optional `.zip`) that any
Snapdragon X2 Elite / X2 Elite Extreme Windows 11 ARM64 user or AI agent can copy into any
working directory and run immediately:
  - Prebuilt MIT native ARM64 executables (`HexEn.exe` windowed tray app at root plus
    `bin/universal_hexagon_overlay.exe` & `bin/teacher_v35_unified_bench.exe`) so end users
    do NOT need `llvm-mingw` or Windows SDK headers
  - Double-clickable `.cmd` + auto-bootstrapping `HexEn.ps1` launchers
  - `QUICKSTART.md` player manual + `AGENTS.md` technical runbook for AI coding agents
  - Strict post-stage audit guaranteeing ZERO proprietary NVIDIA weights/DLLs/bins and ZERO
    personal `C:\\Users\\<user>\\` paths, plus isolated working-directory smoke tests.

Usage:
  python -m scripts.build_portable_dist
  python -m scripts.build_portable_dist --rebuild-native --zip
  python -m scripts.build_portable_dist --output dist\\HexEn-Portable --zip
"""
from __future__ import annotations

import argparse
from datetime import datetime, timezone
from hashlib import sha256
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
from urllib.parse import unquote
import zipfile

ROOT = Path(__file__).resolve().parent.parent
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

ROOT_FILES: tuple[str, ...] = (
    "HexEn.cmd",
    "HexEn-Tray.cmd",
    "HexEn-FrameGen.cmd",
    "HexEn.ps1",
    "Onboard-DLSS5.cmd",
    "Check-System.cmd",
    "QUICKSTART.md",
    "AGENTS.md",
    "README.md",
    "BUILD_AND_PUBLISHING.md",
    "CONTRIBUTING.md",
    "SECURITY.md",
    "LICENSE",
    "NOTICE",
    "requirements.txt",
    "pyproject.toml",
)

# Only these reviewed raster files may ship. Check the bytes as well as
# the name so overwriting a logo with a capture cannot silently pass.
PUBLIC_ART_SHA256 = {
    # Native panel fixtures. Generated with synthetic telemetry only.
    "docs/images/r15-pipeline.png": "0408055e8fed38be845424da15510d76b7944cf9395c667e1c546ef828df1ddf",
    "docs/images/r15-midpoint.png": "bb48a20f99278623e1a601311132f4cced440e1bbc774e1948c08aae151cafe5",
    "docs/images/hexen_logo.png": "f6436abd645bbbdf03999ba58a5ec2f36664d52d2fbc7e8e4a997c918e3dc823",
    "docs/images/hexen_logo_wordmark.png": "5b897a41cd8375f76b7da79a734f3b4f9c80f81bce29407ccf696e2dc5568eef",
    "docs/images/hexen_social_preview.png": "664621c9bbc6cacfc3da453997f2ba930e15a957a67f9d0d1ef745ff33df6643",
    "native/hexen.ico": "9310803ee94f43e25ba97ee8dd875930b619d3f789f522d6aeee3f58f5638cd5",
}

# Three approved README comparisons. Never add these to PUBLIC_ART_SHA256,
# which doubles as the list of artwork required in portable packages.
README_ONLY_SHA256 = {
    "docs/images/kcd2-courtyard.png": "668d2b11de3b723e5cb84797b8b7aa7b09b7e17f0933af5835a49fa273466a60",
    "docs/images/kcd2-hans-capon.png": "d2b4c147873f9edce2101391bc77ac6961ce2531dfe373a8c12dc5f7a000d843",
    "docs/images/kcd2-doorway.png": "72a6319ce748c321945100ca42557f5dc928f65a307796a1abb61f1d3a0d1f87",
}

ALLOWED_EXES: frozenset[str] = frozenset({
    "HexEn.exe",
    "bin/universal_hexagon_overlay.exe",
    "bin/teacher_v35_unified_bench.exe",
})

# From llvm-mingw-20261020-ucrt-aarch64. Review against the target runtime
# and toolchain when changing compiler versions.
RUNTIME_NOTICE_SHA256 = {
    "licenses/COPYING.MinGW-w64-runtime.txt": "1db8da07b436c68833c0673ffee3d9fcb2526047f3820b81661865dfedc79a1f",
    "licenses/COPYING.winpthreads.txt": "63263614cdd29f2f93cba85e992f041b31f9fc7b4033692f31269489a8a1b177",
    "licenses/LLVM-LICENSE.txt": "8d85c1057d742e597985c7d4e6320b015a9139385cff4cbae06ffc0ebe89afee",
}

TEXT_AUDIT_EXTS: frozenset[str] = frozenset({
    ".py", ".cpp", ".hpp", ".h", ".md", ".ps1", ".cmd", ".json", ".txt", ".toml",
    ".html", ".svg", ".glsl", ".wgsl", ".comp", ".vert", ".frag", ".yml", ".yaml",
})

# Matches C:\Users\<user>, JSON-escaped C:\\Users\\<user>, C:/Users/<user> and lowercase drives.
# Placeholders such as <your-user>, %USERNAME%, $env:USERNAME and Public/Default are allowed.
PERSONAL_PATH_RE = re.compile(
    r"(?i)(?:[a-z]:[\\/]+users[\\/]+|(?<![\w./])/(?:Users|home)/)"
    r"(?!(?:<[^>]*>|%[^%]*%|\$[\w:]+|\{[^}]*\}|public|default|all users|\.\.\.)(?:\\|/|$))"
    r"[\w.-]+"
)
# Same check for strings baked into native binaries (ASCII and UTF-16LE, any drive or prefix).
BINARY_PERSONAL_PATH_RE = re.compile(
    r"(?i)users[\\/]+(?!(?:public|default|all users)[\\/])[a-z0-9._-]{2,}[\\/]"
)
# Private research material that is gitignored and must never ship.
PRIVATE_DOC_PARTS = frozenset({
    "source-snapshots", "locks", "__pycache__", "assets", "results", "dist", "exports", "tooling", "upstream",
})


def check_public_name(rel: str, *, repository: bool = False) -> None:
    """Reject private output trees and unapproved file types before copying or reading."""
    path = Path(rel)
    if PRIVATE_DOC_PARTS.intersection(part.lower() for part in path.parts[:-1]) or (
        rel.lower().startswith(("scripts/archive/", "native/archive/", "models/")) and rel != "models/README.md"
    ):
        raise RuntimeError(f"Private file in publication: {rel}")
    if repository and rel in README_ONLY_SHA256:
        return
    if (rel not in PUBLIC_ART_SHA256 and rel not in {"LICENSE", "NOTICE", ".gitignore", ".gitattributes", "native/motion_sme.S"}
            and path.suffix.lower() not in TEXT_AUDIT_EXTS):
        raise RuntimeError(f"Unexpected public file type: {rel}")


def audit_public_source(rel: str, source: Path | bytes, *, repository: bool = False) -> None:
    """Check a repository or portable source file, including HTML and SVG."""
    check_public_name(rel, repository=repository)
    data = source.read_bytes() if isinstance(source, Path) else source
    expected = PUBLIC_ART_SHA256.get(rel) or README_ONLY_SHA256.get(rel)
    if expected:
        if sha256(data).hexdigest() != expected:
            raise RuntimeError(f"Unreviewed artwork: {rel}")
        return
    try:
        text = data.decode("utf-8-sig")
    except UnicodeDecodeError as exc:
        raise RuntimeError(f"Binary data in public text: {rel}") from exc
    if "\0" in text or re.search(r"(?i)data:[^,\s]{1,128};base64,", text):
        raise RuntimeError(f"Embedded binary data in public text: {rel}")
    if PERSONAL_PATH_RE.search(unquote(text)):
        raise RuntimeError(f"Personal user-profile path in: {rel}")


def _build_input_hashes(root: Path) -> dict[str, str]:
    """Include the wordmark embedded as a Windows resource in the overlay."""
    inputs = sorted(p for p in (root / "native").rglob("*") if p.is_file())
    inputs.append(root / "docs" / "images" / "hexen_logo_wordmark.png")
    return {p.relative_to(root).as_posix(): _sha256_file(p) for p in inputs}


def _sha256_file(path: Path) -> str:
    h = sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def _copy_file(src: Path, dst: Path) -> None:
    if src.is_symlink():
        raise RuntimeError(f"Refusing linked release input: {src.name}")
    dst.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(src, dst)


def verify_runtime_notices(folder: Path) -> None:
    """Require the reviewed license texts and their references in NOTICE."""
    notice = folder / "NOTICE"
    if not notice.is_file() or notice.is_symlink():
        raise RuntimeError("Missing or linked NOTICE")
    text = notice.read_text(encoding="utf-8")
    for rel, expected in RUNTIME_NOTICE_SHA256.items():
        path = folder / rel
        if not path.is_file() or path.is_symlink() or _sha256_file(path) != expected:
            raise RuntimeError(f"Missing or altered runtime notice: {rel}")
        if rel not in text:
            raise RuntimeError(f"NOTICE must reference {rel}")


def audit_staged_package(out_dir: Path, *, expect_prebuilt_exes: bool) -> dict:
    """Audit staged portable directory for zero proprietary assets and zero personal paths."""
    verify_runtime_notices(out_dir)
    required_files = [
        "LICENSE",
        "HexEn.cmd",
        "HexEn-Tray.cmd",
        "HexEn-FrameGen.cmd",
        *PUBLIC_ART_SHA256,
        "HexEn.ps1",
        "Onboard-DLSS5.cmd",
        "Check-System.cmd",
        "QUICKSTART.md",
        "AGENTS.md",
        "README.md",
        "models/README.md",
        "docs/images/download.svg",
        "docs/images/hexen_grand_prix.svg",
        "docs/SNAPDRAGON_X2_EE_SILICON_REVIEW.md",
    ]
    missing = [rel for rel in required_files if not (out_dir / rel).is_file()]
    if missing:
        raise RuntimeError(f"Portable package missing required files: {missing}")

    found_exes: set[str] = set()
    file_count = 0
    total_bytes = 0

    for p in out_dir.rglob("*"):
        if p.is_symlink() or getattr(p, "is_junction", lambda: False)():
            raise RuntimeError(f"Linked release entry: {p.name}")
        if not p.is_file():
            continue
        file_count += 1
        total_bytes += p.stat().st_size
        rel = p.relative_to(out_dir).as_posix()
        if rel in ALLOWED_EXES:
            found_exes.add(rel)
            blob = p.read_bytes()
            decoded = (blob.decode("latin-1"),
                       blob.decode("utf-16-le", errors="ignore"),
                       blob[1:].decode("utf-16-le", errors="ignore"))
            if any(BINARY_PERSONAL_PATH_RE.search(t) for t in decoded):
                raise RuntimeError(f"Personal user-profile path in: {rel}")
        else:
            audit_public_source(rel, p)

    if expect_prebuilt_exes:
        missing_exes = sorted(ALLOWED_EXES - found_exes)
        if missing_exes:
            raise RuntimeError(f"Missing expected prebuilt native binaries: {missing_exes}")
    else:
        if found_exes:
            raise RuntimeError(f"Unexpected .exe files when --skip-native-build was set: {sorted(found_exes)}")

    return {
        "file_count": file_count,
        "total_bytes": total_bytes,
        "exes": sorted(found_exes),
    }


def _smoke_command(*args: str) -> list[str]:
    # -I ignores PYTHONPATH and user site packages, but still sees the build
    # venv. Hide the optional research stack there as well. -B keeps bytecode
    # and its build-machine paths out of the subsequently created ZIP.
    bootstrap = (
        "import os, runpy, sys; "
        "sys.path.insert(0, os.getcwd()); "
        "sys.modules.update(dict.fromkeys(('onnx', 'onnxruntime', 'onnxruntime_qnn', 'psutil'))); "
    )
    if args[0] == "-m":
        bootstrap += "sys.argv = sys.argv[1:]; runpy.run_module(sys.argv[0], run_name='__main__', alter_sys=True)"
        return [sys.executable, "-I", "-X", "utf8", "-B", "-c", bootstrap, *args[1:]]
    return [sys.executable, "-I", "-X", "utf8", "-B", "-c", bootstrap + args[1]]


def smoke_test_staged_package(out_dir: Path, *, expect_prebuilt_exes: bool) -> dict:
    """Check staged entry points without optional ONNX or profiling packages."""
    env = os.environ.copy()
    env.pop("PYTHONPATH", None)

    checks = [
        ("check_dependencies", _smoke_command("-m", "scripts.check_dependencies", "--json")),
        ("run_universal_overlay", _smoke_command("-m", "scripts.run_universal_overlay", "--help")),
        ("qnn_session", _smoke_command("-m", "scripts.benchmark_sustained_session", "--qnn-session", "--help")),
        ("tune_pipeline", _smoke_command("-m", "scripts.tune_pipeline", "--help")),
        ("distill_qnn", _smoke_command("-m", "scripts.distill", "qnn", "--help")),
        ("hybrid_study", _smoke_command("-m", "scripts.hybrid_study", "--help")),
        ("pace_dx11", _smoke_command("-m", "scripts.pace_dx11", "--help")),
        ("framewarp", _smoke_command("-m", "scripts.framewarp", "--help")),
        ("vulkan_ext_lab", _smoke_command("-m", "scripts.vulkan_ext_lab", "--help")),
        ("compare_pan_fidelity", _smoke_command("-m", "scripts.compare_pan_fidelity", "--help")),
        ("verify_qnn_order", _smoke_command("-m", "scripts.verify_qnn_order", "--help")),
        ("finish_qnn", _smoke_command("-m", "scripts.finish_qnn_ladders", "--help")),
        ("motion", _smoke_command("-m", "scripts.verify_qnn_motion", "--help")),
        ("local_motion", _smoke_command("-m", "scripts.verify_local_motion", "--help")),
        ("onboard_dlss5", _smoke_command("-m", "scripts.onboard_dlss5", "--help")),
        ("convert_dlss5_weights", _smoke_command("-m", "scripts.convert_dlss5_weights", "--help")),
        ("dragonfly_v81", _smoke_command("-m", "scripts.dragonfly_v81", "--help")),
        ("v81_trace", _smoke_command("-m", "scripts.v81_trace", "--help")),
        ("handoff_report", _smoke_command("-m", "scripts.handoff_report", "--help")),
        ("nrprobe", _smoke_command("-m", "nrprobe.cli", "--help")),
    ]
    summary: dict[str, object] = {}
    for name, cmd in checks:
        res = subprocess.run(cmd, cwd=str(out_dir), env=env, capture_output=True, encoding="utf-8", check=False)
        if name == "check_dependencies":
            if res.returncode not in (0, 1):
                raise RuntimeError(f"Smoke test '{name}' crashed (rc={res.returncode}): {res.stderr}")
            try:
                parsed = json.loads(res.stdout)
            except json.JSONDecodeError as exc:
                # Exit 1 can be a valid dependency report or an import crash.
                raise RuntimeError(f"Smoke test '{name}' did not return JSON: {res.stderr or res.stdout}") from exc
            checks_list = parsed.get("checks") if isinstance(parsed, dict) else parsed
            if not isinstance(checks_list, list) or not checks_list:
                raise RuntimeError(f"Smoke test '{name}' emitted invalid JSON payload.")
            summary["dep_checks"] = len(checks_list)
        else:
            if res.returncode != 0:
                raise RuntimeError(f"Smoke test '{name}' failed (rc={res.returncode}): {res.stderr}")
            summary[name] = "ok"

    if expect_prebuilt_exes:
        probe_code = (
            "from pathlib import Path; "
            "from scripts import run_universal_overlay as ro, convert_dlss5_weights as cw; "
            "p0 = ro.build_tray_exe(force=False); "
            "p1 = ro.build_overlay(force=False); "
            "p2 = cw.ensure_unified_compiler(Path('.'), force=False); "
            "assert p0.resolve() == (Path.cwd() / 'HexEn.exe').resolve(), p0; "
            "assert p1.resolve() == (Path.cwd() / 'bin' / 'universal_hexagon_overlay.exe').resolve(), p1; "
            "assert p2.resolve() == (Path.cwd() / 'bin' / 'teacher_v35_unified_bench.exe').resolve(), p2; "
            "print('PREBUILT_OK')"
        )
        res = subprocess.run(
            _smoke_command("-c", probe_code),
            cwd=str(out_dir),
            env=env,
            capture_output=True,
            encoding="utf-8",
            check=False,
        )
        if res.returncode != 0 or "PREBUILT_OK" not in res.stdout:
            raise RuntimeError(
                f"Portable prebuilt binary resolution probe failed (rc={res.returncode}):\n"
                f"STDOUT: {res.stdout}\nSTDERR: {res.stderr}"
            )
        summary["prebuilt_bin_resolution"] = "ok"
        # Exercise both native overlay entry points from an unrelated directory with
        # no external model or runtime path. A clean archive has no weights.
        with tempfile.TemporaryDirectory() as other:
            tray_env = {k: v for k, v in env.items() if k.upper() != "ADSP_LIBRARY_PATH"}
            for key, rel_exe in (
                ("tray_first_run", "bin/universal_hexagon_overlay.exe"),
                ("tray_gui_first_run", "HexEn.exe"),
            ):
                probe = subprocess.run(
                    [str(out_dir.resolve() / rel_exe), "--check-tray"],
                    cwd=other, env=tray_env, capture_output=True, timeout=30,
                )
                if probe.returncode != 1 or b"Import weights from the tray" not in probe.stderr:
                    raise RuntimeError(f"Clean native tray preflight ({rel_exe}) did not request local weights")
                summary[key] = "ok"

    return summary


def create_portable_zip(out_dir: Path, zip_path: Path) -> Path:
    """Zip staged portable directory with a clean top-level folder prefix."""
    if zip_path.exists():
        raise FileExistsError(zip_path)
    audit_staged_package(out_dir, expect_prebuilt_exes=(out_dir / "bin").is_dir())
    zip_path.parent.mkdir(parents=True, exist_ok=True)
    top = out_dir.name
    with zipfile.ZipFile(zip_path, "x", compression=zipfile.ZIP_DEFLATED, compresslevel=6) as zf:
        for p in sorted(out_dir.rglob("*")):
            if p.is_file():
                arcname = f"{top}/{p.relative_to(out_dir).as_posix()}"
                zf.write(p, arcname=arcname)
    return zip_path


def stage_portable_dist(
    out_dir: Path,
    *,
    include_native_binaries: bool = True,
    rebuild_native: bool = False,
    make_zip: bool = False,
    run_smoke_test: bool = True,
    qnn_sdk: str | None = None,
) -> dict:
    """Stage, audit, smoke-test, and optionally zip the portable HexEn distribution."""
    if out_dir.is_symlink():
        raise ValueError("Choose a real destination, not a link.")
    out_dir = out_dir.resolve()
    if out_dir == ROOT.resolve() or out_dir in ROOT.resolve().parents:
        raise ValueError("Choose a new output folder outside the repository's parent chain.")
    # A previous release may now contain a user's local models. Never clear it.
    if (out_dir.exists() and (not out_dir.is_dir() or any(out_dir.iterdir()))) or (
            make_zip and (out_dir.parent / f"{out_dir.name}-win-arm64.zip").exists()):
        if out_dir != ROOT/"dist"/"HexEn-Portable":
            raise FileExistsError("Choose an empty output folder and an unused ZIP name.")
        import tempfile
        out_dir = Path(tempfile.mkdtemp(prefix="HexEn-Portable-",dir=out_dir.parent))
    out_dir.mkdir(parents=True, exist_ok=True)

    verify_runtime_notices(ROOT)
    # 1. Root launchers, user/agent docs, license & metadata
    for rel in ROOT_FILES:
        src = ROOT / rel
        if not src.is_file():
            raise FileNotFoundError(f"Missing required root file for portable dist: {src}")
        _copy_file(src, out_dir / rel)

    # Keep the offline manual usable without fetching game images.
    manual = out_dir / "README.md"
    before, start, rest = manual.read_text(encoding="utf-8").partition("<!-- online-comparisons -->")
    _, end, after = rest.partition("<!-- /online-comparisons -->")
    if start and end:
        manual.write_text(before + "[View the three matched comparisons on GitHub]"
                          "(https://github.com/Wildbiftek/HexEn#photo-finish)" + after, encoding="utf-8")

    # 2. Empty models/ folder with README.md (zero proprietary bundles)
    _copy_file(ROOT / "models" / "README.md", out_dir / "models" / "README.md")

    # 3. Clean active scripts/*.py (exclude archive/ and __pycache__/)
    for p in sorted((ROOT / "scripts").iterdir()):
        if p.is_file() and p.suffix.lower() == ".py":
            _copy_file(p, out_dir / "scripts" / p.name)

    _copy_file(ROOT / "scripts" / "mode_history.html", out_dir / "scripts" / "mode_history.html")
    _copy_file(ROOT / "scripts" / "fidelity_v1.json", out_dir / "scripts" / "fidelity_v1.json")

    # Only sources needed for the documented, optional renderer lab.
    _copy_file(ROOT / "scripts/warp_preview.html", out_dir / "scripts/warp_preview.html")
    for name in ("cooperative.cpp", "coop_window.cpp", "coop_link.cpp", "dx11_capture.cpp", "dx12_replay.cpp", "frame_pipeline.cpp",
                 "hybrid_gpu_bench.cpp", "inframe_dx12_fixture.cpp", "lpac_bw_cs.comp", "lpac_gfx.frag", "lpac_gfx.vert", "lpac_matched_cs.comp",
                 "preempt_producer.cpp", "preempt_consumer.cpp",
                 "gpu_pulse.cpp", "panel_layout.cpp", "producer.comp", "queue_lanes.cpp",
                 "qcom_box_filter.comp", "qcom_block_sad.comp", "tile_stage1.comp", "tile_stage2.comp",
                 "tile_fused.comp", "vk_hybrid_proxy.comp", "vk_hybrid_reconstruct.comp", "vk_motion_shadow.comp",
                 "realign_replay.cpp", "starvation_fixture.hpp", "starvation_replay.cpp", "vulkan_apex_bench.cpp", "vulkan_apex_ion_bench.cpp", "vulkan_producer.cpp"):
        _copy_file(ROOT / "tests" / name, out_dir / "tests" / name)

    # 4. Clean nrprobe/*.py
    for p in sorted((ROOT / "nrprobe").iterdir()):
        if p.is_file() and p.suffix.lower() == ".py":
            _copy_file(p, out_dir / "nrprobe" / p.name)

    # 5. Active native C++17 sources + vendored MIT nlohmann/json (exclude native/archive/)
    max_native_mtime = 0.0
    for p in sorted((ROOT / "native").iterdir()):
        if p.is_file() and (p.suffix.lower() in {".cpp", ".hpp", ".h"} or p.name in {
            "hexen.ico", "motion_sme.S", "qcom_framewarp.comp",
            "vk_apex_proxy.comp", "vk_apex_ion_lift.comp", "vk_apex_flow.comp", "vk_apex_fs.vert", "vk_apex_reconstruct.frag",
        }):
            dst = out_dir / "native" / p.name
            _copy_file(p, dst)
            max_native_mtime = max(max_native_mtime, dst.stat().st_mtime)
    json_hpp = ROOT / "native" / "third_party" / "json.hpp"
    if json_hpp.is_file():
        dst_json = out_dir / "native" / "third_party" / "json.hpp"
        _copy_file(json_hpp, dst_json)
        max_native_mtime = max(max_native_mtime, dst_json.stat().st_mtime)

    # 6. Public docs & logo images (exclude gitignored docs/source-snapshots/)
    docs_root = ROOT / "docs"
    for p in sorted(docs_root.rglob("*")):
        if not p.is_file():
            continue
        rel_parts = p.relative_to(docs_root).parts
        if PRIVATE_DOC_PARTS.intersection(part.lower() for part in rel_parts):
            continue
        rel = p.relative_to(ROOT).as_posix()
        if rel in README_ONLY_SHA256:
            continue
        check_public_name(rel)
        _copy_file(p, out_dir / "docs" / p.relative_to(docs_root))

    # 7. Third-party open-source license texts
    lic_root = ROOT / "licenses"
    if lic_root.is_dir():
        for p in sorted(lic_root.rglob("*")):
            if p.is_file():
                _copy_file(p, out_dir / "licenses" / p.relative_to(lic_root))

    # 8. Prebuilt MIT native ARM64 binaries (root HexEn.exe + bin/*.exe)
    build_info: dict | None = None
    if include_native_binaries:
        from nrprobe.dependency_check import _discover_clang_info, _discover_qairt_sdk_info
        from scripts import convert_dlss5_weights as cw
        from scripts import run_universal_overlay as ro

        sdk_lib_dir = cw.discover_qnn_sdk(qnn_sdk)
        tray_exe = ro.build_tray_exe(force=rebuild_native)
        overlay_exe = ro.build_overlay(force=rebuild_native)
        bench_exe = cw.ensure_unified_compiler(sdk_lib_dir, force=rebuild_native)

        bin_dir = out_dir / "bin"
        bin_dir.mkdir(parents=True, exist_ok=True)
        dst_tray = out_dir / "HexEn.exe"
        dst_overlay = bin_dir / "universal_hexagon_overlay.exe"
        dst_bench = bin_dir / "teacher_v35_unified_bench.exe"
        _copy_file(tray_exe, dst_tray)
        _copy_file(overlay_exe, dst_overlay)
        _copy_file(bench_exe, dst_bench)

        # Ensure prebuilt *.exe timestamps are >= copied native/* sources so portable launches never try to recompile
        stamp = max(max_native_mtime, dst_tray.stat().st_mtime, dst_overlay.stat().st_mtime, dst_bench.stat().st_mtime,
                    (out_dir / "docs" / "images" / "hexen_logo_wordmark.png").stat().st_mtime) + 2.0
        os.utime(dst_tray, (stamp, stamp))
        os.utime(dst_overlay, (stamp, stamp))
        os.utime(dst_bench, (stamp, stamp))

        _, clang_ver = _discover_clang_info()
        _, qairt_ver = _discover_qairt_sdk_info(sdk_lib_dir)
        build_info = {
            "package": "HexEn-Portable",
            "full_name": "HexEn — Hexagon Neural Visual Enhancer",
            "built_utc": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
            "target_arch": "aarch64-windows-msvc (armv8.6-a+fp16+dotprod+i8mm)",
            "compiler": f"llvm-mingw Clang {clang_ver or 'unknown'} (-std=c++17 -O3 -ffp-contract=off -static)",
            "qairt_headers_version": str(qairt_ver or "2.53.0+"),
            "zero_proprietary_assets": True,
            "source_sha256": _build_input_hashes(out_dir),
            "binaries": {
                "HexEn.exe": {
                    "bytes": dst_tray.stat().st_size,
                    "sha256": _sha256_file(dst_tray),
                },
                "bin/universal_hexagon_overlay.exe": {
                    "bytes": dst_overlay.stat().st_size,
                    "sha256": _sha256_file(dst_overlay),
                },
                "bin/teacher_v35_unified_bench.exe": {
                    "bytes": dst_bench.stat().st_size,
                    "sha256": _sha256_file(dst_bench),
                },
            },
        }
        (bin_dir / "BUILD_INFO.json").write_text(json.dumps(build_info, indent=2) + "\n", encoding="utf-8")

    # 9. Mandatory post-stage audit & isolated working-directory smoke test
    audit = audit_staged_package(out_dir, expect_prebuilt_exes=include_native_binaries)
    smoke: dict | None = None
    if run_smoke_test:
        smoke = smoke_test_staged_package(out_dir, expect_prebuilt_exes=include_native_binaries)

    zip_out: Path | None = None
    if make_zip:
        zip_out = create_portable_zip(out_dir, out_dir.parent / f"{out_dir.name}-win-arm64.zip")

    return {
        "output_dir": str(out_dir),
        "zip_path": str(zip_out) if zip_out else None,
        "zip_bytes": zip_out.stat().st_size if zip_out else 0,
        "audit": audit,
        "smoke": smoke,
        "build_info": build_info,
    }


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(
        description="Build a zero-installer copy-and-run HexEn-Portable folder (and optional .zip)."
    )
    ap.add_argument(
        "--output", "-o", type=Path, default=ROOT / "dist" / "HexEn-Portable",
        help="Target directory for the portable folder (default: dist/HexEn-Portable).",
    )
    ap.add_argument(
        "--zip", dest="make_zip", action="store_true",
        help="Also emit <output>-win-arm64.zip alongside the folder.",
    )
    ap.add_argument(
        "--rebuild-native", action="store_true",
        help="Force recompilation of native ARM64 executables before staging.",
    )
    ap.add_argument(
        "--skip-native-build", action="store_true",
        help="Stage scripts/docs/sources only without bin/*.exe (dry-run / non-ARM64 CI).",
    )
    ap.add_argument(
        "--no-smoke-test", action="store_true",
        help="Skip isolated subprocess smoke tests inside the staged folder.",
    )
    ap.add_argument(
        "--qnn-sdk", type=str, default=None,
        help="Optional explicit QAIRT SDK root when compiling native binaries.",
    )
    args = ap.parse_args(argv)

    result = stage_portable_dist(
        args.output,
        include_native_binaries=not args.skip_native_build,
        rebuild_native=args.rebuild_native,
        make_zip=args.make_zip,
        run_smoke_test=not args.no_smoke_test,
        qnn_sdk=args.qnn_sdk,
    )
    audit = result["audit"]
    print("\n=== HexEn Portable Distribution Ready ===", flush=True)
    print(f"Folder : {result['output_dir']}", flush=True)
    print(f"Files  : {audit['file_count']} files ({audit['total_bytes'] / (1024 * 1024):.2f} MiB)", flush=True)
    print(f"Binaries: {', '.join(audit['exes']) if audit['exes'] else 'none (--skip-native-build)'}", flush=True)
    if result["zip_path"]:
        print(f"Zip    : {result['zip_path']} ({result['zip_bytes'] / (1024 * 1024):.2f} MiB)", flush=True)
    if result["smoke"]:
        print(f"Smoke  : PASS ({result['smoke']})", flush=True)
    print("Audit  : PASS (zero proprietary weights/DLLs/bins, zero personal paths)", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
