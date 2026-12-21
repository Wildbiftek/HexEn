"""Create an offline visual comparison using the native starvation replay."""
import base64
from pathlib import Path
import subprocess

from scripts.run_universal_overlay import COMPILER, ROOT


def main():
    if not (ROOT / "tests/starvation_replay.cpp").is_file():
        raise SystemExit("The visual motion replay needs a source checkout with tests/ and the ARM64 toolchain.")
    folder = ROOT / "results" / "warp"
    folder.mkdir(parents=True, exist_ok=True)
    exe = folder / "starvation_replay.exe"
    subprocess.run([COMPILER, "-std=c++17", "-O2", "-static", "-Inative",
                    "tests/starvation_replay.cpp", "-o", exe], cwd=ROOT, check=True)
    run = subprocess.run([exe, "--preview"], capture_output=True, check=True, timeout=15)
    if len(run.stdout) != 4 * 9 * 384 * 224:
        raise ValueError("Incomplete replay")
    page = Path(__file__).with_name("warp_preview.html").read_text(encoding="utf-8")
    output = folder / "index.html"
    output.write_text(page.replace("@PLANES@", base64.b64encode(run.stdout).decode("ascii")), encoding="utf-8")
    print(output.relative_to(ROOT))


if __name__ == "__main__":
    main()
