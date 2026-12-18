"""Exercise the real worker on synthetic input, including on a locked desktop."""
import argparse
import subprocess
import time

from scripts import fidelity_control as c, run_universal_overlay as overlay
from scripts.fidelity_control import q

HOME=c.ROOT/"results/pace-worker"


def build():
    HOME.mkdir(parents=True,exist_ok=True)
    src=c.ROOT/"tests/pace_worker.cpp"
    subprocess.run(overlay.overlay_compile_command(overlay.COMPILER,src,HOME/"worker.exe"),
                   check=True,cwd=c.ROOT,timeout=180)


def main():
    ap=argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--build-only",action="store_true")
    ap.add_argument("--family",choices=["a","b"],default="a")
    ap.add_argument("--rounds",type=int,choices=range(1,7),default=2)
    ap.add_argument("--seconds",type=int,choices=range(4,91),default=7)
    ap.add_argument("--sequence",action="store_true")
    ap.add_argument("--pattern",choices=("stress","smooth"),default="stress")
    args=ap.parse_args()
    if args.build_only:
        build()
        return
    exe = HOME / "worker.exe"
    deps = [
        c.ROOT / "tests" / "pace_worker.cpp",
        c.ROOT / "native" / "universal_hexagon_overlay.cpp",
        c.ROOT / "native" / "gpu_readback.hpp",
        c.ROOT / "native" / "overlay_extras.hpp",
        c.ROOT / "native" / "returnal_fast_pool.hpp",
    ]
    if not exe.is_file() or any(d.is_file() and d.stat().st_mtime > exe.stat().st_mtime for d in deps):
        build()
    root=HOME/str(time.time_ns())
    root.mkdir()
    print(root.name,args.family,args.pattern,flush=True)
    env=c.sdk_htp_environment(c.resolve_runtime_sdk()[0])
    arms={"old":"old","current":"standard","shared":"shared"}
    if args.sequence:
        arms={"sequence":"sequence"}
    with c.device():
        for i in range(args.rounds):
            for name in q.order(list(arms),i):
                exe=HOME/"worker.exe"
                out=root/f"{i}-{name}.json"
                subprocess.run([exe,c.bundle(args.family),out,arms[name],str(args.seconds),args.pattern],
                               env=env,cwd=c.ROOT,timeout=args.seconds+55,check=True)
                report=q.read(out)
                m=report["overall"]
                print(name,*(round(m[k],3) for k in ("overlay_presents_ok","overlay_gap_p95_ms",
                      "overlay_gap_p99_ms","overlay_gaps_over_50ms","fresh_corrections_per_s")),flush=True)


if __name__=="__main__":
    main()
