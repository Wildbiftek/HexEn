"""Build the optional Vulkan Async player without changing release binaries."""
import argparse
import subprocess

from scripts.vulkan_live import ROOT, COMPILER, discover_vulkan_include, overlay

OUT = ROOT / "results" / "async-vulkan"
PLAYER = OUT / "hexen_async.exe"


def variant_directory(typed,fragment,ahead,prime,apex=False):
    for enabled, name in ((apex,"apex"),(prime,"prime"),(ahead,"ahead"),(fragment,"fragment"),(typed,"typed")):
        if enabled:
            return OUT/name
    return OUT


def _inject_spirv_rte16(header_path):
    """Add SPIR-V 1.4+ OpCapability RoundingModeRTE (4467) and OpExecutionMode %main RoundingModeRTE 16 (4462).

    Adreno X2-90 executes FP16 ALU ops in RTZ unless RoundingModeRTE 16 is explicitly declared;
    declaring RTE 16 aligns GPU FP16 FMAs bit-for-bit with ARM64 NEON vfmaq_f16.
    """
    import re
    text = header_path.read_text(encoding="utf8")
    m = re.search(r"\{([^}]+)\}", text, re.S)
    if not m:
        raise RuntimeError(f"Unexpected SPIR-V header format in {header_path}")
    words = [int(tok.strip(), 0) for tok in m.group(1).split(",") if tok.strip()]
    if len(words) < 5 or words[0] != 0x07230203:
        raise RuntimeError(f"Invalid SPIR-V magic in {header_path}")
    # Scan instruction boundaries starting at word 5
    cap_end = 5
    exec_end = None
    entry_id = None
    has_cap = False
    has_exec = False
    i = 5
    while i < len(words):
        wc = words[i] >> 16
        op = words[i] & 0xFFFF
        if wc <= 0:
            break
        if op == 17:  # OpCapability
            cap_end = i + wc
            if wc >= 2 and words[i + 1] == 4467:
                has_cap = True
        elif op == 15:  # OpEntryPoint
            if wc >= 3 and entry_id is None:
                entry_id = words[i + 2]
            if exec_end is None:
                exec_end = i + wc
        elif op in (16, 4456):  # OpExecutionMode / OpExecutionModeId
            exec_end = i + wc
            if op == 16 and wc >= 4 and words[i + 2] == 4462 and words[i + 3] == 16:
                has_exec = True
        i += wc
    if entry_id is None:
        raise RuntimeError(f"Missing OpEntryPoint in {header_path}")
    out = list(words)
    shift = 0
    if not has_cap:
        out[cap_end:cap_end] = [(2 << 16) | 17, 4467]  # OpCapability RoundingModeRTE
        shift += 2
    if not has_exec:
        ins = exec_end + shift
        out[ins:ins] = [(4 << 16) | 16, entry_id, 4462, 16]  # OpExecutionMode %main RoundingModeRTE 16
    body = ",\n".join(
        "\t" + ", ".join(f"0x{w:08x}" for w in out[k:k + 8])
        for k in range(0, len(out), 8)
    )
    patched = text[:m.start(1)] + "\n" + body + "\n" + text[m.end(1):]
    header_path.write_text(patched, encoding="utf8")


def apex_shaders(directory):
    directory.mkdir(exist_ok=True, parents=True)
    compiler = ROOT/"tooling/native_toolchain/vulkan_matrix/glslang.exe"
    jobs = [
        ("native/vk_apex_proxy.comp", ["-DAPEX_QCOM_BOX", "-DAPEX_SUBGROUP_BOX"], "vkApexProxyBox", "vulkan1.3"),
        ("native/vk_apex_proxy.comp", ["-DAPEX_QCOM_BOX"], "vkApexProxyBoxNoSubgroup", "vulkan1.3"),
        ("native/vk_apex_proxy.comp", [], "vkApexProxyFallback", "vulkan1.3"),
        ("native/vk_apex_ion_lift.comp", [], "vkApexIonLift", "vulkan1.3"),
        ("native/vk_apex_flow.comp", [], "vkApexFlow", "vulkan1.3"),
        ("native/vk_apex_flow.comp", ["-DAPEX_WIDE_REFINE"], "vkApexFlowWide", "vulkan1.3"),
        ("native/vk_apex_flow.comp", ["-DAPEX_FLOW_CATCHUP"], "vkApexFlowCatchup", "vulkan1.3"),
        ("native/vk_apex_flow.comp", ["-DAPEX_FLOW_CATCHUP", "-DAPEX_FLOW_8X8"], "vkApexFlowCatchup8x8", "vulkan1.3"),
        ("native/vk_apex_fs.vert", [], "vkApexFsVert", "vulkan1.3"),
        ("native/vk_apex_reconstruct.frag", [], "vkApexReconstruct", "vulkan1.3"),
        ("native/vk_apex_reconstruct.frag", ["-DAPEX_SLIP_WARP"], "vkApexWarp", "vulkan1.3"),
        ("native/vk_flow_luma.comp", [], "vkFlowLumaUma", "vulkan1.3"),
        ("native/vk_flow_luma.comp", ["-DFLOW_SRC_IMAGE"], "vkFlowLumaImg", "vulkan1.3"),
        ("native/vk_flow_pyr.comp", [], "vkFlowPyr", "vulkan1.3"),
        ("native/vk_flow_pyr.comp", ["-DFLOW_BRIGHT_L0"], "vkFlowBrightL0", "vulkan1.3"),
        ("native/vk_flow_match_q.comp", [], "vkFlowMatchQ", "vulkan1.3"),
        ("native/vk_flow_match_h.comp", [], "vkFlowMatchH", "vulkan1.3"),
        ("native/vk_flow_match_f.comp", [], "vkFlowMatchF", "vulkan1.3"),
    ]
    for rel, extra, sym, env_ver in jobs:
        out_hdr = directory / (sym + ".hpp")
        subprocess.run(
            [compiler, "-V", "--target-env", env_ver, *extra,
             "--vn", sym + "_spv", ROOT / rel, "-o", out_hdr],
            check=True, timeout=30,
        )
        if sym == "vkApexIonLift":
            _inject_spirv_rte16(out_hdr)


def shaders(typed=False,fragment=False,ahead=False,prime=False,apex=False):
    if apex:
        apex_shaders(variant_directory(typed,fragment,ahead,prime,apex=True))
        return
    fragment = fragment or ahead or prime
    OUT.mkdir(exist_ok=True, parents=True)
    code = (ROOT/"native/hybrid_shader.hpp").read_text(encoding="utf8")
    directory=variant_directory(typed,fragment,ahead,prime)
    directory.mkdir(exist_ok=True)
    source = directory/"async.comp.hlsl"
    source.write_text(code.split('R"lab(')[1].split(')lab"')[0], encoding="utf8")
    compiler = ROOT/"tooling/native_toolchain/vulkan_matrix/glslang.exe"
    entries = ["vkProxy", "vkFlow", "vkProxyShared"]
    entries.extend(["vs","vkFragment","vkFragmentShared"] if fragment else ["vkResolve","vkResolveShared"])
    if prime:
        subprocess.run([compiler,"-V","--target-env","vulkan1.2","-DHEXEN_BOX_PROXY",
                        "--vn","boxProxy_spv",ROOT/"tests/qcom_box_filter.comp",
                        "-o",directory/"boxProxy.hpp"],check=True,timeout=30)
        for name, flags in (("warpPyramid",["-DLUMA","-DPYRAMID"]),
                            ("warpSeeds",["-DMATCH","-DGATHER","-DFIELD_SEED"]),
                            ("warpAdaptive",["-DMATCH","-DGATHER","-DFIELD","-DADAPTIVE"]),
                            ("warpField",["-DMATCH","-DGATHER","-DFIELD"]),
                            ("warpFieldPrecheck",["-DPRECHECK","-DSUPPORT_AUDIT","-DFIELD","-DPROJECTION"]),
                            ("warpFieldAudit",["-DLIVE_WARP","-DSUPPORT_AUDIT","-DFIELD","-DPROJECTION"]),
                            ("warpCompactCheck",["-DPRECHECK","-DCHECK_WARP","-DSUPPORT_AUDIT"]),
                            ("warpFieldCheck",["-DLIVE_WARP","-DCHECK_WARP","-DFIELD","-DPROJECTION"]),
                            ("warpFieldApproved",["-DFIELD","-DPROJECTION"]),
                            ("warpCapture",["-DCAPTURE_GUIDE"]),
                            ("warpCapturePyramid",["-DCAPTURE_GUIDE","-DPYRAMID"]),
                            ("warpReduce",["-DMATCH","-DREDUCE_CAMERA"]),
                            ("warpGuided",["-DMATCH","-DGATHER","-DGUIDED"]),
                            ("warpCamera",["-DMATCH","-DCAMERA"]),
                            ("warpTraceSearch",["-DMATCH","-DGATHER","-DPAIR_TRACE"]),
                            ("warpTraceCoarse",["-DMATCH","-DGATHER","-DCOARSE","-DPAIR_TRACE"]),
                            ("warpTraceRecenter",["-DMATCH","-DGATHER","-DRECENTER","-DPAIR_TRACE"]),
                            ("warpCoarse",["-DMATCH","-DGATHER","-DCOARSE"]),
                            ("warpRecenter",["-DMATCH","-DGATHER","-DRECENTER"]),
                            ("warpWideAudit",["-DPRECHECK","-DSUPPORT_AUDIT","-DWIDE_FIELD"]),
                            ("warpGuide",["-DLUMA"]),("warpSearch",["-DMATCH","-DGATHER"]),
                            ("warpSearchPatch",["-DMATCH","-DGATHER","-DCACHE_PATCH"]),
                            ("warpPrecheckAudit",["-DPRECHECK","-DSUPPORT_AUDIT"]),
                            ("warpOutputAudit",["-DLIVE_WARP","-DSUPPORT_AUDIT"]),
                            ("warpPrecheck",["-DPRECHECK"]),("warpApproved",[]),
                            ("warpOutput",["-DLIVE_WARP"]),("warpCheck",["-DLIVE_WARP","-DCHECK_WARP"])):
            variants=[(name,flags)]
            if "-DPROJECTION" in flags:
                variants.append((name.replace("warpField","warpCubic"),[*flags,"-DBOUNDED_CUBIC"]))
            for entry,options in variants:
                subprocess.run([compiler,"-V","--target-env","vulkan1.2",*options,
                                "--vn",entry+"_spv",ROOT/"native/qcom_framewarp.comp",
                                "-o",directory/(entry+".hpp")],check=True,timeout=30)
        entries.extend(["vkFlowCapture","vkFragmentCapture","vkFlowTiled","vkFragmentTiled","vkFlowCaptureTiled","vkFragmentCaptureTiled","vkFragmentHistoryTiled","vkFragmentPairHistoryTiled"])
        for name, flags in (("shadowLuma",["-DMAKE_LUMA"]),("shadowMatch",[]),("shadowWindow",["-DSHADOW_WINDOW"]),
                            ("shadowLumaTile",["-DMAKE_LUMA","-DSHADOW_HPM"]),
                            ("shadowMatchTile",["-DSHADOW_HPM"])):
            subprocess.run([compiler,"-V","--target-env","vulkan1.2",*flags,
                            "--vn",name+"_spv",ROOT/"tests/vk_motion_shadow.comp",
                            "-o",directory/(name+".hpp")],check=True,timeout=30)
    for name in entries:
        entry = name
        for suffix in ("Tiled","History","Pair","Capture","Shared"):
            entry = entry.removesuffix(suffix)
        flags = ["-DHEXEN_VK_SHARED"] if entry != name else []
        if "Tiled" in name:
            flags.append("-DHEXEN_VK_TILED")
        if "Pair" in name:
            flags.append("-DHEXEN_VK_PAIR")
        if "History" in name:
            flags.append("-DHEXEN_VK_HISTORY")
        if "Capture" in name:
            flags.append("-DHEXEN_VK_CAPTURE")
        stage="comp"
        if fragment and entry in ("vs","vkFragment"):
            stage="vert" if entry=="vs" else "frag"
            flags.append("-DHEXEN_VK_FRAGMENT")
        if typed:
            flags.append("-DHEXEN_VK_TYPED")
        subprocess.run([compiler, "-D", "-V", "--target-env", "vulkan1.1", "-S", stage,
                        "-DHEXEN_LIVE", "-DHEXEN_ASYNC_VK", "--no-storage-format",
                        *flags, "-e", entry, "--vn", name+"_spv", source, "-o", directory/(name+".hpp")],
                       check=True, timeout=30)


def build(part="all",typed=False,fragment=False,ahead=False,prime=False,apex=False):
    headers = discover_vulkan_include()
    if not headers:
        raise RuntimeError("Missing Vulkan headers")
    shaders(typed,fragment,ahead,prime,apex=apex)
    directory=variant_directory(typed,fragment,ahead,prime,apex=apex)
    args = overlay.overlay_compile_command(COMPILER, ROOT/"native/universal_hexagon_overlay.cpp", directory/PLAYER.name)
    flags = [s for s in args[:args.index("-o")-1] if not s.startswith("-Wl,") and s != "-municode"]
    if apex:
        flags.extend(["-DHEXEN_VK_APEX", "-DHEXEN_VK_APEX_STANDALONE_FACTORY"])
    if typed:
        flags.append("-DHEXEN_VK_TYPED")
    if ahead:
        flags.append("-DHEXEN_VK_AHEAD")
    if prime:
        flags.append("-DHEXEN_VK_PRIME")
    if fragment or ahead or prime:
        flags.append("-DHEXEN_VK_FRAGMENT")
    vk_src = "vulkan_apex" if apex else "async_vulkan"
    for name, src in (("vk", vk_src), ("player", "universal_hexagon_overlay")):
        if part in ("all",name):
            subprocess.run([*flags, "-DUNICODE", "-D_UNICODE", "-DHEXEN_ASYNC_VK", f"-I{headers}", f"-I{directory}", "-c",
                            ROOT/f"native/{src}.cpp", "-o", directory/(name+".o")], check=True, timeout=240)
    if part != "player":
        args[args.index("-o")-1:args.index("-o")] = [directory/"player.o", directory/"vk.o"]
        subprocess.run(args, check=True, timeout=90)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--part", choices=("all","vk","player","shaders"), default="all")
    variant=parser.add_mutually_exclusive_group()
    variant.add_argument("--apex",action="store_true",help="Build the console-grade Vulkan 1.4 Apex backend (QCOM Box+TileHeap+Wave64 FP16+FIFO_LATEST_READY+SDR/HDR)")
    variant.add_argument("--prime",action="store_true",help="Submit proxy before waiting for the previous display")
    variant.add_argument("--ahead",action="store_true",help="Test two pending presents on the graphics path")
    variant.add_argument("--fragment",action="store_true",help="Resolve to a graphics color attachment")
    variant.add_argument("--typed",action="store_true",help="Use FP16 texel views for guide and correction")
    opts = parser.parse_args()
    shaders(opts.typed,opts.fragment,opts.ahead,opts.prime,apex=opts.apex) if opts.part=="shaders" else build(opts.part,opts.typed,opts.fragment,opts.ahead,opts.prime,apex=opts.apex)
