"""Bounded, generated scRGB replay through native Vulkan WSI. Never selects a live renderer."""
import argparse
import hashlib
import math
import json
import subprocess
import time

from scripts.soc_scope import fingerprint, platform_key
from scripts.vulkan_ext_lab import ROOT, HOME, COMPILER, compile_shaders, discover_vulkan_include, run_alongside


def build():
    headers = discover_vulkan_include()
    if not headers:
        raise RuntimeError("Install Vulkan-Headers in the local Vulkan matrix first")
    out = HOME/"wsi"
    out.mkdir(parents=True, exist_ok=True)
    compile_shaders(out)
    exe = out/"present.exe"
    subprocess.run([COMPILER, "-std=c++17", "-O2", "-ffp-contract=off", "-static",
                    "-D_WIN32_WINNT=0x0A00", "-Inative", "-Inative/third_party",
                    f"-I{headers}", f"-I{out}", "native/vulkan_hybrid_replay.cpp",
                    "-o", exe, "-ldxgi", "-luser32"], cwd=ROOT, check=True, timeout=120)
    return exe


def check_host(row, groups):
    host = row["producer"]
    if not (host["cooperative"] and host["lists_per_batch"] == host["units_per_batch"] == 32
            and host["chunks"] == groups and host["depth"] == 2 and host["checksum"]
            and host["hz"] == row["hz"] > 0
            and host["start_qpc"] <= row["start_qpc"] < row["end_qpc"] <= host["end_qpc"]):
        raise ValueError("Incomplete or mismatched cooperative load")


def compare(rows, platform):
    # A synthetic result is a lead for this host only. It cannot install an overlay profile.
    scope = dict(platform=platform)
    for (trial, direct, groups), row in rows.items():
        check_host(row, groups)
        if row["live_qualified"] or row["depth"] != 1 or row["direct"] != direct:
            raise ValueError("Wrong WSI mode")
        for key in ("adapter", "driver_version", "images"):
            if scope.setdefault(key, row[key]) != row[key]:
                raise ValueError("WSI configuration changed")
        if scope.setdefault("checksum", row["producer"]["checksum"]) != row["producer"]["checksum"]:
            raise ValueError("Producer output changed")
    def gain(i, direct, groups):
        ref, arm = rows[i, False, 1], rows[i, direct, groups]
        def metrics(r):
            m = (r["submit_to_present_observed_ms"]["p95"], r["rate_hz"], r["producer"]["batches_per_s"])
            if not all(math.isfinite(v) and v > 0 for v in m):
                raise ValueError("Incomplete presentation measurements")
            return m
        a, b, c = metrics(ref)
        x, y, z = metrics(arm)
        return dict(latency_gain=1-x/a, rate_ratio=y/b, load_ratio=z/c,
                    passed=x<=.95*a and y>=.97*b and z>=.95*c)
    candidates = []
    for direct, groups in ((True, 1), (False, 4), (True, 4)):
        pairs = [gain(i, direct, groups) for i in (0,1)]
        candidates.append(dict(direct=direct, groups=groups, pairs=pairs, passed=all(p["passed"] for p in pairs)))
    return dict(scope=scope, key=fingerprint(scope), candidates=candidates, installable=False)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--seconds", type=int, choices=range(1, 11), default=3)
    parser.add_argument("--cooperative", action="store_true", help="Compete against 32 identical DX12 lists in 1 or 4 groups")
    parser.add_argument("--build-only", action="store_true")
    parser.add_argument("--skip-build", action="store_true")
    parser.add_argument("--rounds", type=int, choices=(1, 2), default=2)
    args = parser.parse_args()
    exe = HOME/"wsi"/"present.exe" if args.skip_build else build()
    if args.build_only:
        return
    folder = HOME/str(time.time_ns())
    folder.mkdir(parents=True)
    print(folder.relative_to(ROOT), flush=True)
    platform = platform_key()
    rows = {}
    high = 4 if args.cooperative else 2
    arms = [(False,1), (True,1), (True,high), (False,high)]
    if args.cooperative:
        producer = folder/"producer.exe"
        subprocess.run([COMPILER, "-std=c++17", "-O2", "-static", "-D_WIN32_WINNT=0x0A00",
                        "-Inative", "-Inative/third_party", "tests/preempt_producer.cpp",
                        "-o", producer, "-ld3d12", "-ldxgi", "-ld3dcompiler"], cwd=ROOT, check=True, timeout=120)
    checksum = None
    failed = False
    for i in range(args.rounds):
        for direct, setting in arms[::(-1 if i else 1)]:
            depth = 1 if args.cooperative else setting
            name = f"{i}-{'direct' if direct else 'copy'}-{'groups' if args.cooperative else 'depth'}{setting}"
            cmd = [exe, "--seconds", str(args.seconds), "--wsi", str(depth)]
            if direct:
                cmd.append("--direct")
            if args.cooperative:
                # One shallow display queue. Vary producer grouping separately from the output path.
                groups = setting
                ready = folder/f"{name}.ready"
                host = [str(producer), "--mode", "dx12-gfx", "--cooperative", "--chunks", str(groups),
                        "--depth", "2", "--seconds", str(args.seconds+2), "--ready-file", str(ready)]
                stats, row = run_alongside(host, ready, cmd)
                row["producer"] = stats
                rows[i, direct, groups] = row
                check_host(row, groups)
                if checksum is None:
                    checksum = stats["checksum"]
                if not checksum or stats["checksum"]!=checksum or stats["lists_per_batch"]!=32:
                    raise RuntimeError("Producer work changed")
            else:
                p = subprocess.run(cmd, cwd=ROOT, text=True, capture_output=True, timeout=15+args.seconds)
                row = json.loads(p.stdout) if not p.returncode else {"error": p.stderr, "code": p.returncode}
            (folder/f"{name}.json").write_text(json.dumps(row, indent=2), encoding="utf-8")
            if 'error' in row:
                print(name, row, flush=True)
                failed = True
            else:
                print(name, round(row["rate_hz"],2),
                      *(round(row[k]["p95"],3) for k in ("submit_to_fence_observed_ms",
                          "submit_to_present_observed_ms", "observed_interval_ms")), flush=True)
    if failed:
        raise SystemExit(1)
    if platform_key() != platform:
        raise RuntimeError("Power or display changed during replay")
    if args.cooperative and args.rounds == 2:
        platform["replay"] = hashlib.sha256(exe.read_bytes()).hexdigest()
        platform["producer"] = hashlib.sha256(producer.read_bytes()).hexdigest()
        (folder/"comparison.json").write_text(json.dumps(compare(rows, platform), indent=2), encoding="utf-8")


if __name__ == "__main__":
    main()
