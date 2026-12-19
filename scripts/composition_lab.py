"""Windows 11 composition swapchain lab. All optional builds stay under results."""
import argparse
from collections import Counter
import json
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
SDK = ROOT / "results" / "comp_sdk"
PLAYER = ROOT / "results" / "display_lab" / "scanout_player.exe"
TAG = 0x484558


def build_player():
    from scripts import run_universal_overlay as overlay
    if not all((SDK / name).is_file() for name in ("Presentation.h", "PresentationTypes.h")):
        raise FileNotFoundError("Install the two Windows SDK headers as documented in R13_DISPLAY_LAB.md")
    PLAYER.parent.mkdir(parents=True, exist_ok=True)
    cmd = overlay.overlay_compile_command(overlay.COMPILER, ROOT / "native/universal_hexagon_overlay.cpp", PLAYER)
    subprocess.run(cmd + ["-DHEXEN_SCANOUT_LAB", "-I"+str(SDK)], check=True, cwd=ROOT, timeout=180)
    return PLAYER


def vulkan_probe(include):
    """Query the installed Win32 driver. No Vulkan SDK libraries are linked."""
    from scripts import run_universal_overlay as overlay
    if not (include / "vulkan/vulkan.h").is_file():
        raise FileNotFoundError("Select Vulkan-Headers/include")
    exe = PLAYER.with_name("vulkan_surface_probe.exe")
    exe.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run([overlay.COMPILER, "-std=c++17", "-static", "-O2", "-D_WIN32_WINNT=0x0A00",
                    "-I"+str(include), "-I"+str(overlay.THIRD_PARTY_HEADERS),
                    ROOT / "native/vulkan_surface_probe.cpp", "-o", exe, "-luser32"],
                   check=True, timeout=90)
    return json.loads(subprocess.check_output([exe], timeout=20))


def presentation(data, selected=None):
    """Count unique presents per observation kind. A queued status alone is inconclusive."""
    from scripts.display_lab import cadence, dist
    pairs = data["ids"]
    sent = {frame: pid for frame, pid in pairs}
    if len(sent) != len(pairs) or len(set(sent.values())) != len(pairs):
        raise ValueError("Duplicate frame or presentation ID")
    if selected is None:
        selected = set(sent)
    if not selected or not selected <= set(sent):
        raise ValueError("Missing presentation IDs")
    ids = {sent[i] for i in selected}
    status = Counter(state for pid, state, _ in data["status"] if pid in ids)
    tagged = {(pid, frame) for pid, tag, _, frame in data.get("frames", []) if tag == TAG}
    observed = [set(), set(), set()]
    for pid, kind, frame, *_ in data["instances"]:
        if pid in ids and (pid, frame) in tagged and kind in (0, 1, 2):
            observed[kind].add(pid)
    flips = {}
    outputs = set()
    for pid, tag, output, displayed, _ in data["flips"]:
        if pid in ids and tag == TAG:
            outputs.add(output)
            flips.setdefault(pid, displayed)
    times = [flips[k] for k in sorted(flips)]
    # Interrupt time is in 100 ns units. Do not mix its epoch with QPC.
    resolved = set(flips) | observed[0] | observed[1]
    direct = set(flips) | observed[1]
    route = "unknown"
    if direct and observed[0]:
        route = "mixed"
    elif direct:
        route = "independent_flip" if flips else "direct_scanout"
    elif observed[0]:
        route = "composed"
    valid_clock = len(outputs) == 1 and min(times, default=0) > 0
    complete = len(flips) == len(ids) and valid_clock and not (status[1] or status[2])
    # A mixed trace may still contain useful adjacent flip intervals.
    # Never count a gap through an unknown ID as an observed interval.
    gaps = [(t-flips[i-1])/10000 for i,t in flips.items() if i-1 in flips]
    direct_intervals = dist(gaps) if valid_clock and gaps and min(gaps)>0 else None
    return dict(route=route, presents=len(ids), queued=status[0], skipped=status[1], canceled=status[2],
                composed=len(observed[0]), scanout=len(observed[1]), intermediate=len(observed[2]),
                independent=len(flips), unobserved=len(ids-resolved),
                adjacent_flip_ms=direct_intervals,
                display=cadence(times, 10_000_000) if complete else None)


def analyze(session):
    if "composition" in session:
        lo, hi = session["qpc_window"]
        return presentation(session["composition"], {row[0] for row in session["frames"]
                                                       if row[6] and lo <= row[3] < hi})
    return presentation(session["scanout"]["composition"])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-player", action="store_true")
    parser.add_argument("--vulkan-include", type=Path)
    parser.add_argument("files", nargs="*", type=Path)
    args = parser.parse_args()
    if args.build_player:
        print(build_player())
    if args.vulkan_include:
        print(json.dumps(vulkan_probe(args.vulkan_include), indent=2))
    for path in args.files:
        print(path.name, json.dumps(analyze(json.loads(path.read_text()))))
