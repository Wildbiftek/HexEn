"""Exercise real D3D11 staging copies without capturing the desktop."""
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from nrprobe.runtime import is_arm_windows
from scripts import run_universal_overlay as overlay


@unittest.skipUnless(sys.platform == "win32" and is_arm_windows() and overlay.COMPILER.is_file(),
                     "requires Windows ARM64 and the native overlay compiler")
class GpuReadbackTests(unittest.TestCase):
    def test_staging_ring(self):
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "readback.exe"
            subprocess.run([overlay.COMPILER, "-std=c++17", "-O2", "-static", "-Inative",
                            "tests/gpu_readback.cpp", "-ld3d11", "-ldxgi", "-o", exe],
                           cwd=Path(__file__).resolve().parents[1], check=True, timeout=120)
            result = subprocess.run([exe], timeout=30)
            if result.returncode == 77:
                self.skipTest("D3D11 hardware unavailable")
            self.assertEqual(result.returncode, 0)
