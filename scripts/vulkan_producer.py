"""Build the native ARM64 Vulkan contention fixture with local headers and glslang."""
from pathlib import Path
from scripts.run_universal_overlay import ROOT, COMPILER
import argparse
import hashlib
import os
import subprocess
import tempfile

GROUPS=tuple("vk-"+lane+"-"+policy for lane in ("main","async")
             for policy in ("fence","timeline","pair","one"))


SYNC_GROUPS=tuple("vk-"+lane+"-"+policy for lane in ("main","async")
                  for policy in ("one","one-fence","two-deep","four-deep"))


LPAC_GROUPS=tuple("vk-"+lane+"-one-"+prio for lane in ("main","async")
                  for prio in ("default","low","med","high"))


ALL_GROUPS=GROUPS+SYNC_GROUPS+LPAC_GROUPS


def identity(mode, values):
    if mode not in ALL_GROUPS or len(values)!=5 or any(type(v) is not int or not 0<=v<=0xffffffff for v in values):
        raise ValueError("Missing native Vulkan producer record")
    device,driver,family,flags,checksum=values
    if not device or not driver or family<0 or not flags&2 or bool(flags&1)!=mode.startswith("vk-main-"):
        raise ValueError("Vulkan queue mismatch")
    return dict(device=device,driver=driver,family=family,flags=flags,checksum=checksum)


def build(include):
    source=ROOT/"tests/vulkan_producer.cpp"
    shader=source.with_name("producer.comp")
    tools=ROOT/"tooling/native_toolchain/vulkan_matrix"
    compiler=Path(os.environ.get("HEXEN_GLSLANG",tools/"glslang.exe"))
    if not compiler.is_file() or not (include/"vulkan/vulkan.h").is_file():
        raise ValueError("Need Vulkan-Headers include/ and HEXEN_GLSLANG or local glslang.exe")
    out=ROOT/"results/vulkan-producer"
    out.mkdir(exist_ok=True,parents=True)
    with tempfile.TemporaryDirectory(dir=out) as tmp:
        generated=Path(tmp)/"producer_spv.hpp"
        subprocess.run([compiler,"-V","--target-env","vulkan1.2","--vn","kernel",
                        shader,"-o",generated],check=True,capture_output=True)
        digest=hashlib.sha256()
        for p in (source,generated,ROOT/"native/hexen_cooperative_vk.hpp",ROOT/"native/vk_priority_audit.hpp",include/"vulkan/vulkan_core.h"):
            digest.update(p.read_bytes())
        target=out/(digest.hexdigest()[:16]+".exe")
        if not target.exists():
            subprocess.run([COMPILER,"-std=c++17","-static","-O2","-Inative","-Inative/third_party","-I",include,"-I",tmp,
                            source,"-ldxgi","-o",target],cwd=ROOT,check=True)
    return target


if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("include",type=Path)
    print(build(parser.parse_args().include.resolve()))
