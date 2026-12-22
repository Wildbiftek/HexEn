"""Build the optional Vulkan Async player without changing release binaries."""
import argparse
import subprocess

from scripts.vulkan_live import ROOT, COMPILER, discover_vulkan_include, overlay

OUT = ROOT / "results" / "async-vulkan"
PLAYER = OUT / "hexen_async.exe"


def variant_directory(typed,fragment,ahead,prime):
    for enabled, name in ((prime,"prime"),(ahead,"ahead"),(fragment,"fragment"),(typed,"typed")):
        if enabled:
            return OUT/name
    return OUT


def shaders(typed=False,fragment=False,ahead=False,prime=False):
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
        entries.extend(["vkFlowCapture","vkFragmentCapture","vkFlowTiled","vkFragmentTiled","vkFlowCaptureTiled","vkFragmentCaptureTiled"])
        for name, flags in (("shadowLuma",["-DMAKE_LUMA"]),("shadowMatch",[]),("shadowWindow",["-DSHADOW_WINDOW"]),
                            ("shadowLumaTile",["-DMAKE_LUMA","-DSHADOW_HPM"]),
                            ("shadowMatchTile",["-DSHADOW_HPM"])):
            subprocess.run([compiler,"-V","--target-env","vulkan1.2",*flags,
                            "--vn",name+"_spv",ROOT/"tests/vk_motion_shadow.comp",
                            "-o",directory/(name+".hpp")],check=True,timeout=30)
    for name in entries:
        entry = name
        for suffix in ("Tiled","Capture","Shared"):
            entry = entry.removesuffix(suffix)
        flags = ["-DHEXEN_VK_SHARED"] if entry != name else []
        if "Tiled" in name:
            flags.append("-DHEXEN_VK_TILED")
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


def build(part="all",typed=False,fragment=False,ahead=False,prime=False):
    headers = discover_vulkan_include()
    if not headers:
        raise RuntimeError("Missing Vulkan headers")
    shaders(typed,fragment,ahead,prime)
    directory=variant_directory(typed,fragment,ahead,prime)
    args = overlay.overlay_compile_command(COMPILER, ROOT/"native/universal_hexagon_overlay.cpp", directory/PLAYER.name)
    flags = [s for s in args[:args.index("-o")-1] if not s.startswith("-Wl,") and s != "-municode"]
    if typed:
        flags.append("-DHEXEN_VK_TYPED")
    if ahead:
        flags.append("-DHEXEN_VK_AHEAD")
    if prime:
        flags.append("-DHEXEN_VK_PRIME")
    if fragment or ahead or prime:
        flags.append("-DHEXEN_VK_FRAGMENT")
    for name, src in (("vk","async_vulkan"), ("player","universal_hexagon_overlay")):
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
    variant.add_argument("--prime",action="store_true",help="Submit proxy before waiting for the previous display")
    variant.add_argument("--ahead",action="store_true",help="Test two pending presents on the graphics path")
    variant.add_argument("--fragment",action="store_true",help="Resolve to a graphics color attachment")
    variant.add_argument("--typed",action="store_true",help="Use FP16 texel views for guide and correction")
    opts = parser.parse_args()
    shaders(opts.typed,opts.fragment,opts.ahead,opts.prime) if opts.part=="shaders" else build(opts.part,opts.typed,opts.fragment,opts.ahead,opts.prime)
