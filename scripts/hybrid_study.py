"""Mirrored offscreen Adreno X2-90 hybrid shader & UMA autotuner study."""
from __future__ import annotations

import argparse
import hashlib
import json
import subprocess
import time
from pathlib import Path

from scripts.pace_game import build_pulse
from scripts.run_universal_overlay import COMPILER, QNN_INCLUDE, ROOT
from scripts.soc_scope import cache, platform_key

FAMILIES = {
    "reconstruct": {"control": "baseline", "candidates": ["fp32_relaxed", "min16float"]},
    "refine": {"control": "baseline", "candidates": ["refine_hoist", "refine_coarse_fine"]},
    "dx12_upload": {"control": "baseline", "candidates": ["dirty_skip"]},
    "dx12_uma": {"control": "baseline", "candidates": ["uma_custom_wb"]},
    "dx11_upload": {"control": "dx11_baseline", "candidates": ["dx11_dynamic"]},
}
ORDER = [
    "baseline",
    "fp32_relaxed",
    "min16float",
    "refine_hoist",
    "refine_coarse_fine",
    "dirty_skip",
    "uma_custom_wb",
    "dx11_baseline",
    "dx11_dynamic",
]
EXACT_ARMS = ["refine_hoist", "dirty_skip", "uma_custom_wb", "dx11_dynamic"]


def build_bench(out_dir: Path) -> Path:
    exe = out_dir / "hybrid_gpu_bench.exe"
    subprocess.run(
        [
            COMPILER,
            "-std=c++17",
            "-O3",
            "-ffp-contract=off",
            "-static",
            "-D_WIN32_WINNT=0x0A00",
            "-march=armv8.6-a+fp16+dotprod+i8mm",
            "-Inative",
            "-Inative/third_party",
            f"-I{QNN_INCLUDE}",
            "tests/hybrid_gpu_bench.cpp",
            "-o",
            exe,
            "-ldxgi",
            "-ld3d11",
            "-ld3d12",
            "-ld3dcompiler",
        ],
        cwd=ROOT,
        check=True,
        timeout=180,
    )
    return exe


def run_arm(bench: Path, arm: str, warmup: int, iters: int, pulse: Path | None) -> dict:
    cmd = [str(bench), "--arm", arm, "--warmup", str(warmup), "--iters", str(iters)]
    if pulse is None:
        raw = subprocess.check_output(cmd, cwd=bench.parent, timeout=90)
        return json.loads(raw)

    with subprocess.Popen([str(pulse), "4", "shader"], cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.PIPE) as load:
        time.sleep(0.55)
        if load.poll() is not None:
            raise RuntimeError("GPU contention pulse exited early before arm started")
        raw = subprocess.check_output(cmd, cwd=bench.parent, timeout=90)
        still_running = load.poll() is None
        out_bytes, err_bytes = load.communicate(timeout=12)
        if load.returncode:
            raise RuntimeError(f"GPU contention pulse failed ({load.returncode}): {err_bytes.decode(errors='replace')}")
    p_start, p_end, p_hz, p_batches, *_ = map(int, out_bytes.split())
    result = json.loads(raw)
    if result["hz"] != p_hz:
        raise ValueError("QPC clock mismatch between bench and contention pulse")
    margin = int(0.1 * p_hz)
    if result["start"] < p_start or (not still_running and result["end"] > p_end + margin):
        raise RuntimeError(
            f"Contention pulse did not overlap full measurement window for {arm} "
            f"(still_running={still_running})"
        )
    result["pulse_dispatches_s"] = 4.0 * p_batches * p_hz / (p_end - p_start)
    result["pulse_overlap_verified"] = True
    return result


def dxc_variants(dxc, folder):
    """Only narrow range-distance and tile-difference arithmetic, never HDR output."""
    source=(ROOT/"native/hybrid_shader.hpp").read_text(encoding="utf8").split('R"lab(',1)[1].split(')lab"',1)[0]
    variants={
        "float err=dot(abs(now-ref.rgb),float3(1,1,1));":
            "half3 err3=abs(half3(now)-half3(ref.rgb)); float err=float(dot(err3,half3(1,1,1)));",
        "float3 diff=(nativeP-saved.rgb)*7.416198487;":
            "half3 diff=(half3(nativeP)-half3(saved.rgb))*half(7.416198487);",
        "float range=lden2/(lden2+dot(diff,diff));":
            "float range=lden2/(lden2+float(dot(diff,diff)));",
    }
    hashes={"dxc":hashlib.sha256(dxc.read_bytes()).hexdigest()}
    for arm in ("dxc32","dxc16","dxc-final"):
        code=source
        if arm=="dxc16":
            for old,new in variants.items():
                if code.count(old)!=1:
                    raise ValueError("Hybrid shader changed, recheck narrow arithmetic")
                code=code.replace(old,new)
        path=folder/(arm+".hlsl")
        path.write_text(code,encoding="utf8")
        if arm=="dxc32":
            vertex=folder/"vs.dxil"
            subprocess.run([dxc,"-HV","2018","-T","vs_6_2","-E","vs","-DHEXEN_LIVE=1","-Gis","-O3",
                            "-Fo",vertex,path],check=True,timeout=45)
            hashes["vs"]=hashlib.sha256(vertex.read_bytes()).hexdigest()
        binary=path.with_suffix(".dxil")
        listing=path.with_suffix(".asm")
        subprocess.run([dxc,"-HV","2018","-T","ps_6_2","-E","psFinal" if arm=="dxc-final" else "ps","-DHEXEN_LIVE=1","-Gis","-O3",
                        "-enable-16bit-types","-Fo",binary,"-Fc",listing,path],check=True,timeout=45)
        if arm=="dxc16" and "fsub" not in "".join(line for line in listing.read_text().splitlines() if "half" in line):
            raise ValueError("No native half subtraction in the DXIL")
        hashes[arm]=hashlib.sha256(binary.read_bytes()).hexdigest()
    return hashes


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--dxc",type=Path,help="Run the optional strict SM 6.2 vs FXC study with this dxc.exe")
    parser.add_argument("--contention", action="store_true", help="Run alongside 4-shader gpu_pulse contention")
    parser.add_argument("--rounds", type=int, default=2, help="Even number of mirrored forward/reverse rounds")
    parser.add_argument("--warmup", type=int, default=12)
    parser.add_argument("--iters", type=int, default=45)
    args = parser.parse_args()
    if args.rounds < 2 or args.rounds % 2:
        parser.error("--rounds must be an even integer >= 2")

    root = ROOT / "results" / "graphics" / f"hybrid_{time.time_ns()}"
    root.mkdir(parents=True)
    bench = build_bench(root)
    pulse = build_pulse() if args.contention else None
    platform = platform_key()
    binaries = {"bench": hashlib.sha256(bench.read_bytes()).hexdigest()}
    if pulse:
        binaries["pulse"] = hashlib.sha256(pulse.read_bytes()).hexdigest()

    order=ORDER
    families=FAMILIES
    exact=EXACT_ARMS
    if args.dxc:
        binaries.update(dxc_variants(args.dxc.resolve(),root))
        exact=["dxc32","dxc16","fxc-final","dxc-final"]
        order=["dirty_skip",*exact]
        families={stage:dict(control="dirty_skip",candidates=exact) for stage in ("reconstruct","refine")}
    meta = {
        "schema": 1,
        "platform": platform,
        "contention": args.contention,
        "rounds": args.rounds,
        "warmup": args.warmup,
        "iters": args.iters,
        "order": order,
        "families": families,
        "exact_arms": exact,
        "binaries": binaries,
    }
    (root / "hybrid_study.json").write_text(json.dumps(meta, indent=2) + "\n", encoding="utf-8")
    print(root.relative_to(ROOT), "contention=" + str(args.contention), flush=True)
    # Settle Adreno DVFS GPU clock corner before Round 0 control runs.
    _ = run_arm(bench, "baseline", args.warmup, args.iters, None)

    for i in range(args.rounds):
        seq = order[::-1] if i % 2 else order
        for arm in seq:
            row = run_arm(bench, arm, args.warmup, args.iters, pulse)
            if platform_key() != platform:
                raise ValueError("Platform power or refresh state changed mid-study")
            (root / f"{i}-{arm}.json").write_text(json.dumps(row, indent=2) + "\n", encoding="utf-8")
            m = row["metrics"]
            p = row["parity"]
            print(
                f"r{i} {arm:18s} rec={m['reconstruct_ms']['p50']:.3f}ms "
                f"ref={m['refine_motion_ms']['p50']:.3f}ms up_mean={m['upload_ms']['mean']:.3f}ms "
                f"host_us={m['poll_unpack_us']['p50']+m['pack_upload_us']['p50']:.1f} "
                f"err={p['reconstruct_max_abs_err']:.5f} flow={p['flow_exact_match_pct']:.1f}%",
                flush=True,
            )

    verdict = cache(root)
    print("SoC key:", verdict["key"], flush=True)
    print("Winners:", json.dumps(verdict["winner"], indent=2), flush=True)
    print("Rejections:", json.dumps(verdict["rejections"], indent=2), flush=True)


if __name__ == "__main__":
    main()
