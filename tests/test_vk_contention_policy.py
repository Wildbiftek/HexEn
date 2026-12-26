import subprocess
import tempfile
import unittest
from pathlib import Path

from scripts import run_universal_overlay as ruo

ROOT = Path(__file__).resolve().parents[1]


class TestVkContentionPolicy(unittest.TestCase):
    def test_vk_contention_policy_unit_suite(self) -> None:
        try:
            compiler = ruo._discover_compiler()
        except Exception:
            self.skipTest("ARM64 C++ compiler unavailable")
        with tempfile.TemporaryDirectory(prefix="hexen_vk_cont_") as tmp:
            exe = Path(tmp) / "vk_contention_policy.exe"
            cmd = [
                str(compiler),
                "-std=c++20",
                "-O2",
                "-static",
                "-I", str(ROOT / "native"),
                str(ROOT / "tests" / "vk_contention_policy.cpp"),
                "-o", str(exe),
            ]
            subprocess.run(cmd, cwd=ROOT, check=True, timeout=60)
            proc = subprocess.run([str(exe)], cwd=ROOT, capture_output=True, text=True, check=True, timeout=30)
            self.assertIn("[vk_contention_policy] ALL TESTS PASSED", proc.stdout)


if __name__ == "__main__":
    unittest.main()
