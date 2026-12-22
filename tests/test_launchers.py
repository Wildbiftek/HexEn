"""Tests for Windows .cmd and PowerShell launchers in special-character paths and .venv states."""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parent.parent


@unittest.skipUnless(os.name == "nt", "Windows batch/PowerShell launcher tests require Windows")
class LauncherTests(unittest.TestCase):
    def test_ps1_literalpath_relative_args_and_pipless_venv_repair(self):
        stub_dep = (
            "import json, sys\n"
            "from pathlib import Path\n"
            "print(json.dumps({'cwd': str(Path.cwd()), 'argv': sys.argv[1:]}))\n"
        )
        stub_onboard = (
            "import json, sys\n"
            "from pathlib import Path\n"
            "print(json.dumps({'cwd': str(Path.cwd()), 'argv': sys.argv[1:]}))\n"
        )
        with tempfile.TemporaryDirectory() as tmp:
            # Put launcher inside a wildcard-bracket directory ([1]) that fails without -LiteralPath
            repo = Path(tmp) / "HexEn [1]"
            scripts_dir = repo / "scripts"
            scripts_dir.mkdir(parents=True, exist_ok=True)
            shutil.copy2(ROOT / "HexEn.ps1", repo / "HexEn.ps1")
            (scripts_dir / "__init__.py").write_text("", encoding="utf-8")
            (scripts_dir / "check_dependencies.py").write_text(stub_dep, encoding="utf-8")
            (scripts_dir / "onboard_dlss5.py").write_text(stub_onboard, encoding="utf-8")
            # Empty requirements.txt lets `pip install -r` succeed offline after ensurepip repairs .venv
            (repo / "requirements.txt").write_text("# weightless launcher test\n", encoding="utf-8")

            # Create a .venv WITHOUT pip (`--without-pip`) so HexEn.ps1 must repair pip before launching
            venv_dir = repo / ".venv"
            subprocess.run(
                [sys.executable, "-m", "venv", "--without-pip", str(venv_dir)],
                check=True,
                capture_output=True,
                text=True,
                timeout=60,
            )
            venv_py = venv_dir / "Scripts" / "python.exe"
            self.assertTrue(venv_py.is_file())
            pip_probe = subprocess.run(
                [str(venv_py), "-m", "pip", "--version"],
                capture_output=True,
                text=True,
                timeout=30,
            )
            self.assertNotEqual(pip_probe.returncode, 0)

            # Create an external caller working directory containing relative files
            caller_dir = Path(tmp) / "caller_workdir"
            caller_dir.mkdir(parents=True, exist_ok=True)
            rel_dll = caller_dir / "custom.dll"
            rel_dll.write_bytes(b"MZ")
            rel_sdk = caller_dir / "custom_sdk"
            rel_sdk.mkdir()

            # 1) Repair pip-less .venv in `[1]` folder + resolve relative `--qnn-sdk` against caller CWD
            res_chk = subprocess.run(
                [
                    "powershell.exe",
                    "-NoProfile",
                    "-ExecutionPolicy",
                    "Bypass",
                    "-File",
                    str(repo / "HexEn.ps1"),
                    "--check",
                    "--qnn-sdk",
                    r".\custom_sdk",
                ],
                cwd=str(caller_dir),
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertEqual(res_chk.returncode, 0, res_chk.stdout + "\n" + res_chk.stderr)
            self.assertIn("Repairing missing pip inside .venv", res_chk.stderr)
            import json as _json
            payload_chk = _json.loads(res_chk.stdout.strip().splitlines()[-1])
            self.assertEqual(Path(payload_chk["cwd"]).resolve(), repo.resolve())
            self.assertEqual(
                Path(payload_chk["argv"][payload_chk["argv"].index("--qnn-sdk") + 1]).resolve(),
                rel_sdk.resolve(),
            )

            # Verify pip is now repaired inside `.venv`
            pip_after = subprocess.run(
                [str(venv_py), "-m", "pip", "--version"],
                capture_output=True,
                text=True,
                timeout=30,
            )
            self.assertEqual(pip_after.returncode, 0, pip_after.stderr)

            # 2) Verify positional `--onboard .\custom.dll` + `--out .\out_dir` resolve against caller CWD
            # Provide fake site-packages packages so second invocation hits ready-state fast
            site_dir = next(venv_dir.glob("Lib/site-packages"))
            for pkg in ("numpy", "PIL", "scipy"):
                (site_dir / f"{pkg}.py").write_text("", encoding="utf-8")

            res_onb = subprocess.run(
                [
                    "powershell.exe",
                    "-NoProfile",
                    "-ExecutionPolicy",
                    "Bypass",
                    "-File",
                    str(repo / "HexEn.ps1"),
                    "--onboard",
                    r".\custom.dll",
                    "--calib-dir",
                    r".\rel_calib",
                ],
                cwd=str(caller_dir),
                capture_output=True,
                text=True,
                timeout=60,
            )
            self.assertEqual(res_onb.returncode, 0, res_onb.stdout + "\n" + res_onb.stderr)
            payload_onb = _json.loads(res_onb.stdout.strip().splitlines()[-1])
            self.assertEqual(
                Path(payload_onb["argv"][payload_onb["argv"].index("--weights") + 1]).resolve(),
                rel_dll.resolve(),
            )
            self.assertEqual(
                Path(payload_onb["argv"][payload_onb["argv"].index("--calib-dir") + 1]).resolve(),
                (caller_dir / "rel_calib").resolve(),
            )

    def test_cmd_launchers_handle_parentheses_and_ampersands(self):
        stub_ps1 = (
            'param([Parameter(ValueFromRemainingArguments=$true)][string[]]$ArgsIn)\n'
            '$rc = 0\n'
            'if ($env:STUB_RC) { $rc = [int]$env:STUB_RC }\n'
            'Write-Output ("ARGS=" + ($ArgsIn -join "|"))\n'
            'exit $rc\n'
        )
        with tempfile.TemporaryDirectory() as tmp:
            for folder in ("HexEn (1)", "R&D"):
                tdir = Path(tmp) / folder
                tdir.mkdir(parents=True, exist_ok=True)
                for name in ("HexEn.cmd", "Onboard-DLSS5.cmd", "Check-System.cmd"):
                    shutil.copy2(ROOT / name, tdir / name)
                (tdir / "HexEn.ps1").write_text(stub_ps1, encoding="utf-8")

                # 1. Success exit (0) and failure exit (7) triggering "%CMDCMDLINE% | find /i /c"
                for cmd_name, extra, expected_prefix in (
                    ("HexEn.cmd", ["--list"], "ARGS=--list"),
                    ("Onboard-DLSS5.cmd", ["--no-dialog"], "ARGS=--onboard|--no-dialog"),
                    ("Check-System.cmd", ["--json"], "ARGS=--check|--json"),
                    ("Check-System.cmd", ["--weights", "R&D"], "ARGS=--check|--weights|R&D"),
                ):
                    for rc_val in ("0", "7"):
                        with self.subTest(folder=folder, cmd=cmd_name, extra=extra, rc=rc_val):
                            env = dict(os.environ, STUB_RC=rc_val)
                            arg_str = " ".join(f'"{x}"' if ("&" in x or " " in x) else x for x in extra)
                            raw_cmdline = f'cmd.exe /c ""{tdir / cmd_name}" {arg_str}"'
                            res = subprocess.run(
                                raw_cmdline,
                                capture_output=True,
                                text=True,
                                stdin=subprocess.DEVNULL,
                                env=env,
                                timeout=30,
                            )
                            combined = res.stdout + "\n" + res.stderr
                            self.assertEqual(res.returncode, int(rc_val), combined)
                            self.assertIn(expected_prefix, res.stdout)
                            self.assertNotIn("was unexpected at this time", combined)
                            self.assertNotIn("is not recognized", combined)


if __name__ == "__main__":
    unittest.main()
