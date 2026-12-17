"""Build the weight-free ARM64 regression test with the overlay compiler flags."""

import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from nrprobe.runtime import is_arm_windows
from scripts import run_universal_overlay as overlay

ROOT = Path(__file__).resolve().parents[1]


def run_probe(*args: str) -> None:
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "compose_neon.exe"
        subprocess.run(
            [
                str(overlay.COMPILER), "-std=c++17", "-O3", "-ffp-contract=off",
                "-static", "-Wl,--stack,8388608", "-march=armv8.6-a+fp16+dotprod+i8mm",
                "-Inative", "tests/compose_neon.cpp", "-o", str(exe),
            ],
            cwd=ROOT, check=True, timeout=120,
        )
        # A minimal pure teacher with synthetic lift coefficients.
        fixture = Path(tmp) / "slot.fixture"
        fixture.write_bytes(struct.pack("<8s7ififi", b"NRHYB002", 1, 8, 8, 8, 8, 2, 2,
                                        .01, 0, .01, 0) + bytes(16*32*4))
        subprocess.run([str(exe), "--slots", fixture.name], cwd=tmp, check=True, timeout=30)
        subprocess.run([str(exe), *args], cwd=ROOT, check=True, timeout=180)


@unittest.skipUnless(
    sys.platform == "win32" and is_arm_windows() and overlay.COMPILER.is_file(),
    "requires Windows ARM64 and the native overlay compiler",
)
class ComposeNeonTests(unittest.TestCase):
    def test_composition_and_idle_timer(self):
        run_probe()


if __name__ == "__main__":
    run_probe(*sys.argv[1:])
