"""Run a bounded real WGC -> local Hexagon -> Vulkan display test on the generated DX11 window."""
import argparse
import ctypes
import hashlib
import json
import math
import subprocess
import time

from scripts import fidelity_control as fc, run_universal_overlay as overlay
from scripts.soc_scope import fingerprint, platform_key
from scripts.pace_dx11 import fixture
from scripts.vulkan_ext_lab import ROOT, HOME, compile_shaders, discover_vulkan_include, COMPILER

OUT = HOME/"wsi"
PLAYER = OUT/"live.exe"


def shaders():
    compiler = ROOT/"tooling/native_toolchain/vulkan_matrix/glslang.exe"
    for name, flags in (("vk_live_reconstruct", []), ("vk_live_buffer", ["-DBUFFER_INPUT=1"])):
        subprocess.run([compiler, "-V", "--target-env", "vulkan1.3", *flags, "--vn", name+"_spv",
                        ROOT/"tests/vk_live_reconstruct.comp", "-o", OUT/(name+"_spv.hpp")],
                       check=True, timeout=60)


def build():
    include = discover_vulkan_include()
    if not include:
        raise RuntimeError("Vulkan headers required")
    OUT.mkdir(parents=True,exist_ok=True)
    compile_shaders(OUT)
    shaders()
    obj = OUT/"live.o"
    cmd = overlay.overlay_compile_command(COMPILER,ROOT/"tests/vulkan_live_input.cpp",obj)
    flags = [s for s in cmd[:cmd.index("-o")] if not s.startswith("-Wl,")]
    subprocess.run([*flags,"-c","-O2","-ffunction-sections","-fdata-sections","-o",obj],
                   cwd=ROOT,check=True,timeout=180)
    link()


def link():
    cmd = overlay.overlay_compile_command(COMPILER,ROOT/"native/vulkan_hybrid_replay.cpp",PLAYER)
    cmd.remove("-municode")
    subprocess.run([*cmd,OUT/"live.o","-DHEXEN_VULKAN_LIVE","-Itests","-Inative/third_party",
                    f"-I{discover_vulkan_include()}",f"-I{OUT}","-Wl,--gc-sections"],cwd=ROOT,check=True,timeout=120)


SCENES = {"busy": 1, "bandwidth": 2, "shallow": 3, "shallow-bandwidth": 4,
          "grouped": 5, "shallow-grouped": 6, "fine": 7, "coarse": 8, "small": 9}

MODES = {
    "serial": (),
    "parallel": ("--parallel",),
    "overlap": ("--overlap",),
    "both": ("--overlap", "--parallel"),
    "concurrent": ("--overlap", "--concurrent"),
    "buffer": ("--overlap", "--concurrent", "--buffer"),
}


def validate(row, paired, depth, mode):
    calls = 2 if paired else 1
    frames = row["presented_ids"]
    if (row["input"] != "WGC FP16" or not row["direct"] or row["depth"] != depth
            or row["preset"] != ("2x_320_384" if paired else "1x_384")
            or row["overlap"] != ("--overlap" in MODES[mode])
            or row["buffer"] != ("--buffer" in MODES[mode])
            or row["concurrent"] != ("--concurrent" in MODES[mode])
            or row["parallel"] != ("--parallel" in MODES[mode]) or row["live_qualified"]):
        raise ValueError("Unexpected presentation or capture mode")
    if (frames < 28 or row["npu_calls"] != frames * calls or row["warmup_calls"] != calls
            or row["buffer_diffs"] or row["zero_edit_identity_diffs"] or row["nonfinite_count"] or not row["changed_pixels"]):
        raise ValueError("Incomplete neural work or invalid preflight")
    for key in ("arrival_to_observed_ms", "submit_to_present_observed_ms", "copy_ms", "qnn_ms"):
        m = row[key]
        expected = frames - 16 if "observed" in key else frames
        if m["n"] != expected or not 0 < m["p50"] <= m["p95"] < math.inf:
            raise ValueError("Missing or invalid timing for " + key)
    if not 0 < row["rate_hz"] < math.inf:
        raise ValueError("Invalid presentation rate")


def source_metrics(row, times):
    """Join actual generated source IDs to WSI waits, without using WGC timestamps."""
    hz = row["hz"]
    lo, hi = row["start_qpc"]/hz, row["end_qpc"]/hz
    ids, observed = row["source_ids"], row["observed_qpc"]
    if (not 0 < lo < hi or len(ids) != len(observed) or len(ids) != row["presented_ids"] or len(ids) < 28
            or any(type(i) is not int or not 1 <= i <= len(times) for i in ids)
            or not observed or observed[0] <= row["start_qpc"] or observed[-1] != row["end_qpc"]
            or any(b < a for a, b in zip(ids, ids[1:]))
            or any(b <= a for a, b in zip(observed, observed[1:]))
            or any(not math.isfinite(t) for t in times)
            or any(b <= a for a, b in zip(times, times[1:]))):
        raise ValueError("Unmatched or out-of-order source trace")
    stamps = [v for v in times if lo <= v <= hi]
    if len(stamps) < 10:
        raise ValueError("Insufficient DX11 source timings")
    ages = sorted(1000*(q/hz-times[i-1]) for i,q in zip(ids[16:], observed[16:]))
    if ages[0] <= 0:
        raise ValueError("Invalid source age")
    return dict(source_present_hz=(len(stamps)-1)/(stamps[-1]-stamps[0]),
                source_gap_ms=1000*max(b-a for a,b in zip(stamps,stamps[1:])),
                repeats=len(ids)-len(set(ids)),
                unique_hz=len(set(ids))/(hi-lo),
                source_present_to_observed_ms=dict(n=len(ages), **{
                    f"p{p}": ages[math.ceil(len(ages)*p/100)-1] for p in (50,95,99)}))


def trial(target, env, dest, seconds, paired, depth, mode, scene, *, runner=None):
    command = [target,"timed-probe","2880","1800","0","0","1","1",str(SCENES[scene])]
    with subprocess.Popen(command,stdout=subprocess.PIPE,text=True,cwd=ROOT) as source:
        hwnd = 0
        try:
            hwnd = int(source.stdout.readline())
            time.sleep(.4)
            args = [PLAYER,"--wgc",str(hwnd),str(source.pid),"--wsi",str(depth),"--direct",
                    "--seconds",str(seconds),"--out",dest,*MODES[mode]]
            if paired:
                args.append("--paired")
            if runner:
                runner(args, env, seconds, dest)
            else:
                subprocess.run(args,cwd=ROOT,env=env,check=True,timeout=seconds+45,stdout=subprocess.DEVNULL)
        finally:
            if hwnd and source.poll() is None:
                ctypes.windll.user32.PostMessageW(ctypes.c_void_p(hwnd),0x10,0,0)
            try:
                times, _ = source.communicate(timeout=6)
            except subprocess.TimeoutExpired:
                source.kill()
                source.wait()
                raise
    if source.returncode:
        raise RuntimeError("Source fixture exited unexpectedly")
    row=json.loads(dest.read_bytes())
    triples = [tuple(map(float, line.split())) for line in times.splitlines()]
    if not triples or any(len(t) != 3 or not t[0] <= t[1] <= t[2] for t in triples):
        raise ValueError("Missing ordered producer timestamps")
    admit, sample, present = zip(*triples)
    row.update(source_metrics(row, present))
    for stage, series in (("admit", admit), ("sample", sample)):
        metrics = source_metrics(row, series)
        row[stage + "_to_observed_ms"] = metrics["source_present_to_observed_ms"]
    row["source_trace_s"] = triples
    row["scene"] = scene
    dest.write_text(json.dumps(row, indent=2), encoding="utf-8")
    if row["api"] == "vulkan":
        validate(row, paired, depth, mode)
    print(dest.stem, row["npu_calls"], round(row["rate_hz"],2),
          *(round(row[k]["p50"],3) for k in ("capture_ms","qnn_ms","submit_to_fence_observed_ms",
                                             "arrival_to_observed_ms","source_present_to_observed_ms","sample_to_observed_ms")),flush=True)
    return row


def compare_host(rows, scenes, mode, preset):
    """Screen each host policy in both orders. This cannot qualify an overlay profile."""
    def sample(i, scene):
        row = rows[f"{i}-{preset}-{mode}-{scene}"]
        if row["scene"] != scene or row["live_qualified"]:
            raise ValueError("Mixed trial configurations")
        metrics = (row["sample_to_observed_ms"]["p95"], row["source_present_hz"],
                   row["unique_hz"], row["observed_interval_ms"]["p95"])
        if not all(v > 0 and math.isfinite(v) for v in metrics):
            raise ValueError("Missing host comparison timing")
        return metrics

    results = {}
    for scene in scenes[1:]:
        pairs = []
        for i in (0, 1):
            age, rate, fresh, gap = sample(i, scenes[0])
            a, r, f, g = sample(i, scene)
            pairs.append(dict(p95_gain=1-a/age, source_ratio=r/rate, unique_ratio=f/fresh,
                              interval_ratio=g/gap, passed=a <= .95*age and r >= .97*rate
                              and f >= .97*fresh and g <= 1.10*gap))
        results[scene] = dict(pairs=pairs, passed=all(p["passed"] for p in pairs))
    return results


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--seconds",type=int,choices=range(2,16),default=5)
    parser.add_argument("--depth",type=int,choices=(1,2),default=1)
    parser.add_argument("--rounds",type=int,choices=(1,2),default=2)
    parser.add_argument("--scene", choices=tuple(SCENES), default="busy")
    parser.add_argument("--host-sweep",action="store_true",help="Compare one slot and fence groups on identical bandwidth load")
    parser.add_argument("--host-duel",action="store_true",help="Also run the one-slot producer")
    parser.add_argument("--preset",choices=("single","paired","both"),default="both")
    parser.add_argument("--mode",choices=(*MODES, "sweep", "compare", "bridge", "duel"),default="serial")
    parser.add_argument("--build-only",action="store_true")
    parser.add_argument("--skip-build",action="store_true")
    args=parser.parse_args()
    if not args.skip_build:
        build()
    if args.build_only:
        return
    if args.depth != 1 and args.mode not in ("serial","parallel"):
        parser.error("Overlapped trials need depth one")
    target=fixture()
    env=fc.sdk_htp_environment(fc.resolve_runtime_sdk()[0])
    folder=HOME/str(time.time_ns())
    folder.mkdir(parents=True)
    print(folder.relative_to(ROOT),flush=True)
    platform = platform_key()
    scope = dict(platform=platform, scene=args.scene, exe=hashlib.sha256(PLAYER.read_bytes()).hexdigest(),
                 source=hashlib.sha256(target.read_bytes()).hexdigest(), depth=args.depth, seconds=args.seconds)
    modes = list(MODES) if args.mode == "sweep" else [args.mode]
    if args.mode == "compare":
        modes = ["serial", "both", "concurrent"]
    if args.mode == "bridge":
        modes = ["concurrent", "buffer"]
    if args.mode == "duel":
        modes = ["serial", "buffer"]
    scenes = [args.scene]
    if args.host_sweep:
        if args.scene != "bandwidth" or args.host_duel:
            parser.error("--host-sweep requires --scene bandwidth without --host-duel")
        scenes += ["shallow-bandwidth", "grouped", "shallow-grouped"]
    if args.host_duel:
        if args.scene not in ("busy","bandwidth","grouped"):
            parser.error("Start a host duel with busy or bandwidth")
        scenes.append("shallow" if args.scene == "busy" else "shallow-" + args.scene)
    scope["scenes"] = scenes
    presets = {"single": [False], "paired": [True], "both": [False, True]}
    arms = [(paired, mode, scene) for paired in presets[args.preset] for mode in modes for scene in scenes]
    rows = {}
    with fc.device():
        for i in range(args.rounds):
            for paired, mode, scene in arms[::(-1 if i else 1)]:
                name = f"{i}-{'paired' if paired else 'single'}-{mode}-{scene}"
                row = trial(target, env, folder/f"{name}.json", args.seconds, paired, args.depth, mode, scene)
                if platform_key() != platform:
                    raise RuntimeError("Power or display changed")
                for k in ("adapter", "driver_version", "images", "white"):
                    if scope.setdefault(k, row[k]) != row[k]:
                        raise RuntimeError("WSI or display settings changed")
                rows[name] = row
    report = dict(scope=scope, key=fingerprint(scope), rows=rows, installable=False)
    if len(scenes) > 1 and args.rounds == 2:
        report["host_checks"] = {
            f"{preset}-{mode}": compare_host(rows, scenes, mode, preset)
            for preset in (("single","paired") if args.preset == "both" else (args.preset,))
            for mode in modes
        }
    (folder/"comparison.json").write_text(json.dumps(report, indent=2), encoding="utf-8")


if __name__=="__main__":
    main()
