"""Tests for Windows .cmd and PowerShell launchers in special-character paths and .venv states."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parent.parent


@unittest.skipUnless(os.name == "nt", "Windows batch/PowerShell launcher tests require Windows")
class LauncherTests(unittest.TestCase):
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
