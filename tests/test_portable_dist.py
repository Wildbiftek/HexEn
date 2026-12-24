"""Unit tests for zero-installer portable HexEn packaging & prebuilt bin/ resolution."""
from __future__ import annotations

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
import zipfile
from unittest.mock import patch

from scripts import build_portable_dist as dist_mod

ROOT = Path(__file__).resolve().parent.parent


class TestPortableDistribution(unittest.TestCase):
    def test_readme_comparisons_are_repository_only(self):
        for rel in dist_mod.README_ONLY_SHA256:
            with self.subTest(rel=rel):
                with self.assertRaisesRegex(RuntimeError, "Unreviewed artwork"):
                    dist_mod.audit_public_source(rel, b"replacement", repository=True)
                with self.assertRaisesRegex(RuntimeError, "Unexpected public file type"):
                    dist_mod.check_public_name(rel)
        with self.assertRaises(RuntimeError):
            dist_mod.check_public_name("docs/images/kcd2-extra.png", repository=True)
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp) / "portable"
            dist_mod.stage_portable_dist(folder, include_native_binaries=False, run_smoke_test=False)
            for name in ("hybrid_gpu_bench.cpp", "preempt_producer.cpp", "preempt_consumer.cpp"):
                self.assertTrue((folder / "tests" / name).is_file())
            for rel in dist_mod.README_ONLY_SHA256:
                self.assertFalse((folder / rel).exists())
            manual = (folder / "README.md").read_text(encoding="utf-8")
            self.assertNotIn("docs/images/kcd2-", manual)
            self.assertIn("https://github.com/Wildbiftek/HexEn#photo-finish", manual)
            (folder / next(iter(dist_mod.README_ONLY_SHA256))).write_bytes(b"fixture")
            archive = Path(tmp) / "portable.zip"
            with self.assertRaisesRegex(RuntimeError, "Unexpected public file type"):
                dist_mod.create_portable_zip(folder, archive)
            self.assertFalse(archive.exists())

    def test_publication_rejects_media_models_and_disguised_data(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp) / "release"
            dist_mod.stage_portable_dist(folder, include_native_binaries=False, run_smoke_test=False)
            for rel, data in (
                ("docs/screenshot.png", b"fixture"),
                ("docs/test.bgra", b"fixture"),
                ("docs/test.safetensors", b"fixture"),
                ("docs/preview.html", b"file:///C:" + b"/Users/" + b"Test%20Account/file"),
                ("docs/test.svg", b"data:image/" + b"png;base64," + b"AAAA"),
                ("docs/test.md", b"\x89PNG\r\n\x1a\n"),
                ("docs/test.txt", b"NRHYB002\0fixture"),
                ("docs/images/hexen_logo.png", b"unreviewed replacement"),
            ):
                with self.subTest(rel=rel):
                    path = folder / rel
                    path.write_bytes(data)
                    with self.assertRaises(RuntimeError):
                        dist_mod.audit_staged_package(folder, expect_prebuilt_exes=False)
                    path.unlink()

    def test_git_check_covers_untracked_files_and_staged_versions(self):
        from scripts.verify_project_health import check_git_candidates

        # Simulate different index and working bytes without writing to any Git index.
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            pending = root / "draft.html"
            listing = b"draft.html\0"
            private = b"C:" + b"/Users/" + b"Sample/Desktop"
            pending.write_bytes(private)
            with patch.object(subprocess, "check_output", side_effect=[listing, b""]) as git:
                with self.assertRaisesRegex(RuntimeError, "profile"):
                    check_git_candidates(root)
                self.assertIn("--others", git.call_args.args[0])
            pending.write_bytes(b"reviewed")
            with patch.object(subprocess, "check_output", side_effect=[listing, listing, private]) as git:
                with self.assertRaisesRegex(RuntimeError, "profile"):
                    check_git_candidates(root)
                git.assert_called_with(["git", "cat-file", "blob", ":draft.html"], cwd=root)
            with patch.object(subprocess, "check_output", side_effect=[listing, listing, b"reviewed"]):
                check_git_candidates(root)

    def test_stage_portable_dist_source_layout_and_hygiene(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            out_dir = Path(tmp) / "HexEn-Portable"
            res = dist_mod.stage_portable_dist(
                out_dir,
                include_native_binaries=False,
                make_zip=True,
                run_smoke_test=True,
            )
            self.assertEqual(res["audit"]["exes"], [])
            self.assertEqual(res["smoke"]["nrprobe"], "ok")
            self.assertEqual(res["smoke"]["qnn_session"], "ok")
            self.assertEqual(res["smoke"]["motion"], "ok")
            self.assertEqual(res["smoke"]["framewarp"], "ok")
            self.assertEqual(res["smoke"]["vulkan_ext_lab"], "ok")
            self.assertEqual(res["smoke"]["local_motion"], "ok")
            self.assertEqual(res["smoke"]["finish_qnn"], "ok")
            self.assertFalse(list(out_dir.rglob("*.pyc")))
            self.assertIsNotNone(res["zip_path"])
            self.assertTrue(Path(res["zip_path"]).is_file())
            with zipfile.ZipFile(res["zip_path"]) as archive:
                for rel in dist_mod.RUNTIME_NOTICE_SHA256:
                    self.assertEqual(archive.read(f"{out_dir.name}/{rel}"), (ROOT / rel).read_bytes())
            for rel in (
                "HexEn.cmd",
                "HexEn.ps1",
                "Onboard-DLSS5.cmd",
                "Check-System.cmd",
                "QUICKSTART.md",
                "SECURITY.md",
                "CONTRIBUTING.md",
                "LICENSE",
                "NOTICE",
                "AGENTS.md",
                "README.md",
                "models/README.md",
                "docs/images/hexen_logo.png",
                "docs/images/hexen_logo_wordmark.png",
                "docs/SNAPDRAGON_X2_EE_SILICON_REVIEW.md",
                "native/third_party/json.hpp",
                "native/local_motion.hpp",
                "native/correction_cadence.hpp",
                "native/qcom_framewarp.comp",
                "tests/vk_motion_shadow.comp",
                "tests/qcom_block_sad.comp",
                "tests/tile_fused.comp",
                "tests/vk_hybrid_reconstruct.comp",
                "native/panel_strips.hpp",
                "scripts/mode_history.html",
                "docs/PERFORMANCE.html",
            ):
                self.assertTrue((out_dir / rel).is_file(), f"Missing staged file: {rel}")

    def test_incomplete_runtime_notices_block_publication(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp) / "release"
            dist_mod.stage_portable_dist(folder, include_native_binaries=False, run_smoke_test=False)
            archive = Path(tmp) / "release.zip"
            for rel in ("licenses/COPYING.MinGW-w64-runtime.txt", "licenses/COPYING.winpthreads.txt",
                        "licenses/LLVM-LICENSE.txt", "NOTICE"):
                with self.subTest(rel=rel):
                    path = folder / rel
                    original = path.read_bytes()
                    path.unlink()
                    with self.assertRaisesRegex(RuntimeError, "NOTICE|runtime notice"):
                        dist_mod.audit_staged_package(folder, expect_prebuilt_exes=False)
                    path.write_bytes(original[:32])
                    with self.assertRaisesRegex(RuntimeError, "NOTICE|runtime notice"):
                        dist_mod.create_portable_zip(folder, archive)
                    self.assertFalse(archive.exists())
                    path.write_bytes(original)
            dist_mod.verify_runtime_notices(folder)

    def test_release_builder_preserves_existing_install_and_archive(self):
        with tempfile.TemporaryDirectory() as tmp:
            dest=Path(tmp)/"installed"
            dest.mkdir()
            keep=dest/"personal.txt"
            keep.write_bytes(b"keep")
            with self.assertRaises(FileExistsError):
                dist_mod.stage_portable_dist(dest,include_native_binaries=False)
            self.assertEqual(keep.read_bytes(),b"keep")
            archive=Path(tmp)/"release.zip"
            archive.write_bytes(b"original")
            with self.assertRaises(FileExistsError):
                dist_mod.create_portable_zip(dest,archive)
            self.assertEqual(archive.read_bytes(),b"original")

    def test_system_detection_needs_only_stdlib(self) -> None:
        # The checker must work even when it is reporting missing packages.
        probe = (
            "import os,sys; sys.path.insert(0, os.getcwd()); "
            "from nrprobe.dependency_check import is_arm_windows; "
            "assert isinstance(is_arm_windows(), bool)"
        )
        subprocess.run([sys.executable, "-I", "-B", "-S", "-c", probe], cwd=ROOT, check=True)

    def test_smoke_test_hides_developer_packages(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / "HexEn-Portable"
            dist_mod.stage_portable_dist(out, include_native_binaries=False, run_smoke_test=False)
            # Even a locally importable ONNX package must not hide a regression.
            (out / "onnx.py").write_text("", encoding="utf-8")
            with (out / "scripts/__init__.py").open("a", encoding="utf-8") as f:
                f.write("\nimport onnx\n")
            with self.assertRaisesRegex(RuntimeError, "onnx"):
                dist_mod.smoke_test_staged_package(out, expect_prebuilt_exes=False)

    def test_optional_research_commands(self) -> None:
        def run(*args):
            return subprocess.run(dist_mod._smoke_command("-m", "nrprobe.cli", *args),
                                  cwd=ROOT, capture_output=True, text=True)

        geometry = run("geometry", "320", "192")
        self.assertEqual(geometry.returncode, 0, geometry.stderr)
        self.assertIn("levels", json.loads(geometry.stdout))
        export = run("probes")
        self.assertEqual(export.returncode, 2)
        self.assertIn("optional package onnx", export.stderr)
        self.assertNotIn("Traceback", export.stderr)

    def test_portable_prebuilt_bin_resolution_without_clang(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            out_dir = Path(tmp) / "HexEn-Portable"
            dist_mod.stage_portable_dist(
                out_dir,
                include_native_binaries=False,
                make_zip=False,
                run_smoke_test=False,
            )
            bin_dir = out_dir / "bin"
            bin_dir.mkdir(parents=True, exist_ok=True)
            tray_exe = out_dir / "HexEn.exe"
            ov_exe = bin_dir / "universal_hexagon_overlay.exe"
            bn_exe = bin_dir / "teacher_v35_unified_bench.exe"
            tray_exe.write_bytes(b"MZ_STUB_TRAY")
            ov_exe.write_bytes(b"MZ_STUB_OVERLAY")
            bn_exe.write_bytes(b"MZ_STUB_BENCH")
            future_ts = max(p.stat().st_mtime for p in (out_dir / "native").rglob("*") if p.is_file()) + 5.0
            os.utime(tray_exe, (future_ts, future_ts))
            os.utime(ov_exe, (future_ts, future_ts))
            os.utime(bn_exe, (future_ts, future_ts))

            # Verify audit accepts the three whitelisted prebuilt binaries (root HexEn.exe + bin/*.exe)
            audit = dist_mod.audit_staged_package(out_dir, expect_prebuilt_exes=True)
            self.assertEqual(
                audit["exes"],
                ["HexEn.exe", "bin/teacher_v35_unified_bench.exe", "bin/universal_hexagon_overlay.exe"],
            )

            # Verify isolated portable folder resolves HexEn.exe + bin/*.exe and reports arm64_clang='ok' without clang++
            probe = (
                "import json; from pathlib import Path; "
                "from nrprobe import dependency_check as dc; "
                "from scripts import run_universal_overlay as ro, convert_dlss5_weights as cw; "
                "dc._discover_clang_info = lambda: (None, None); "
                "p_tr = ro.build_tray_exe(force=False); "
                "p_ov = ro.build_overlay(force=False); "
                "p_bn = cw.ensure_unified_compiler(Path('.'), force=False); "
                "assert p_tr.resolve() == (Path.cwd() / 'HexEn.exe').resolve(), p_tr; "
                "assert p_ov.resolve() == (Path.cwd() / 'bin' / 'universal_hexagon_overlay.exe').resolve(), p_ov; "
                "assert p_bn.resolve() == (Path.cwd() / 'bin' / 'teacher_v35_unified_bench.exe').resolve(), p_bn; "
                "res_full = {r.key: r for r in dc.check_all_dependencies(mode='full')}; "
                "assert res_full['arm64_clang'].status == 'ok', res_full['arm64_clang']; "
                "assert 'prebuilt' in res_full['arm64_clang'].detected.lower(), res_full['arm64_clang']; "
                "res_ov = {r.key: r for r in dc.check_all_dependencies(mode='convert', overrides={'arm64_clang': '15.0.0'})}; "
                "assert res_ov['arm64_clang'].status == 'warn', res_ov['arm64_clang']; "
                "print(json.dumps({'ok': True}))"
            )
            env = os.environ.copy()
            env.pop("PYTHONPATH", None)
            proc = subprocess.run(
                [sys.executable, "-c", probe],
                cwd=str(out_dir),
                env=env,
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(proc.returncode, 0, f"Portable probe failed:\nSTDOUT:{proc.stdout}\nSTDERR:{proc.stderr}")
            self.assertTrue(json.loads(proc.stdout)["ok"])

            # ZIP extractors can write bin/ first and give native/ later mtimes.
            native = out_dir / "native"
            info = {
                "source_sha256": dist_mod._build_input_hashes(out_dir),
                "binaries": {p.relative_to(out_dir).as_posix(): {"sha256": dist_mod._sha256_file(p)}
                             for p in (tray_exe, ov_exe, bn_exe)},
            }
            (bin_dir / "BUILD_INFO.json").write_text(json.dumps(info), encoding="utf-8")
            shared_header = native / "qnn_ion_shm.hpp"
            os.utime(shared_header, (future_ts + 10, future_ts + 10))
            # This test uses marker bytes for the executables. Simulate only the
            # native preflight while keeping every Python entry point isolated.
            real_run = subprocess.run
            checked_exes: set[Path] = set()
            def mock_native(cmd, **kwargs):
                if "--check-tray" in cmd:
                    exe_path = Path(cmd[0]).resolve()
                    self.assertIn(exe_path, {ov_exe.resolve(), tray_exe.resolve()})
                    checked_exes.add(exe_path)
                    self.assertEqual(cmd[1:], ["--check-tray"])
                    self.assertNotIn("ADSP_LIBRARY_PATH", kwargs["env"])
                    self.assertNotEqual(Path(kwargs["cwd"]), out_dir)
                    return subprocess.CompletedProcess(cmd, 1, stderr=b"Import weights from the tray")
                return real_run(cmd, **kwargs)
            with patch.object(dist_mod.subprocess, "run", side_effect=mock_native):
                result = dist_mod.smoke_test_staged_package(out_dir, expect_prebuilt_exes=True)
            self.assertEqual(checked_exes, {ov_exe.resolve(), tray_exe.resolve()})
            self.assertEqual(result["tray_first_run"], "ok")
            self.assertEqual(result["tray_gui_first_run"], "ok")
            self.assertEqual(result["prebuilt_bin_resolution"], "ok")

            from nrprobe.dependency_check import matches_portable_build
            self.assertTrue(matches_portable_build(tray_exe, [shared_header]))
            self.assertTrue(matches_portable_build(ov_exe, [shared_header]))
            wordmark = out_dir / "docs" / "images" / "hexen_logo_wordmark.png"
            self.assertTrue(matches_portable_build(tray_exe, [wordmark]))
            self.assertTrue(matches_portable_build(ov_exe, [wordmark]))
            wordmark.write_bytes(b"changed resource in test staging directory")
            self.assertFalse(matches_portable_build(tray_exe, [wordmark]))
            self.assertFalse(matches_portable_build(ov_exe, [wordmark]))
            tray_exe.write_bytes(b"changed")
            self.assertFalse(matches_portable_build(tray_exe, [shared_header]))
            bn_exe.write_bytes(b"changed")
            self.assertFalse(matches_portable_build(bn_exe, [shared_header]))
            shared_header.write_text("// edited header", encoding="utf-8")
            self.assertFalse(matches_portable_build(ov_exe, [shared_header]))


if __name__ == "__main__":
    unittest.main()
