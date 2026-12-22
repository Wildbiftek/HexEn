"""Build the separate x64 ReShade add-on. Never install it into a game."""
import argparse
from hashlib import sha256
from pathlib import Path
import shutil
import subprocess
import zipfile

from scripts.run_universal_overlay import COMPILER
from scripts.build_portable_dist import RUNTIME_NOTICE_SHA256, verify_runtime_notices

ROOT=Path(__file__).resolve().parents[1]
LAB=ROOT/"results"/"coop"
RUNTIME_SHA="df86e94e6ed75c8cc19866a33064ca6467e6122f8bcdb595f8d234241540852b"


def build(sdk,fixture=False,runtime=None):
    # Accept a checkout or an unpacked copy of just the headers plus license.
    include=sdk/"include" if (sdk/"include").is_dir() else sdk
    if not (sdk/"LICENSE.md").is_file() or "#define RESHADE_API_VERSION 21" not in (include/"reshade.hpp").read_text(encoding="utf8"):
        raise ValueError("Use ReShade 6.9.1 headers and LICENSE.md")
    verify_runtime_notices(ROOT)
    compiler=Path(COMPILER).with_name("x86_64-w64-mingw32-clang++.exe")
    dest=LAB/"addon"
    dest.mkdir(parents=True,exist_ok=True)
    flags=[compiler,"-std=c++17","-O2","-static","-D_WIN32_WINNT=0x0A00","-Inative","-Inative/third_party",f"-I{include}"]
    libs=["-ld3d12","-ld3dcompiler","-ldxgi","-luser32"]
    addon=dest/"HexEn.addon64"
    subprocess.run([*flags,"-shared","native/coop_addon.cpp","-o",addon,*libs],cwd=ROOT,check=True)
    files=[addon]
    for name in ("LICENSE","NOTICE","docs/COOPERATIVE_ADDON.md","docs/R21_COOPERATIVE_RESULTS.md",*RUNTIME_NOTICE_SHA256):
        target=dest/name
        target.parent.mkdir(exist_ok=True)
        shutil.copyfile(ROOT/name,target)
        files.append(target)
    notice=dest/"licenses"/"ReShade-LICENSE.md"
    shutil.copyfile(sdk/"LICENSE.md",notice)
    files.append(notice)
    package=LAB/"HexEn-Cooperative-x64.zip"
    with zipfile.ZipFile(package,"w",zipfile.ZIP_DEFLATED) as archive:
        for f in files:
            archive.write(f,f.relative_to(dest).as_posix())
    digest=sha256(package.read_bytes()).hexdigest()
    package.with_suffix(".zip.sha256").write_text(f"{digest}  {package.name}\n",encoding="ascii")
    print(package.name,digest)
    if fixture:
        lab=LAB/"fixture"
        lab.mkdir(exist_ok=True)
        if runtime:
            with zipfile.ZipFile(runtime) as archive:
                data=archive.read("ReShade64.dll")
            if sha256(data).hexdigest()!=RUNTIME_SHA:
                raise ValueError("Expected ReShade 6.9.1 full add-on runtime")
            (lab/"ReShade64.dll").write_bytes(data)
        config=lab/"ReShade.ini"
        if not config.exists():
            config.write_text("[GENERAL]\nNoDebugInfo=1\nNoReloadOnInit=1\n[OVERLAY]\nTutorialProgress=4\nShowClock=0\nShowFPS=0\n",encoding="ascii")
        shutil.copyfile(addon,lab/addon.name)
        subprocess.run([*flags,"tests/coop_window.cpp","-o",lab/"coop_window.exe",*libs],cwd=ROOT,check=True)


if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sdk",type=Path,default=LAB/"sdk")
    parser.add_argument("--fixture",action="store_true")
    parser.add_argument("--runtime",type=Path,help="Official 6.9.1 full add-on installer archive, for the isolated lab only")
    args=parser.parse_args()
    if args.runtime and not args.fixture:
        parser.error("--runtime requires --fixture")
    build(args.sdk.resolve(),args.fixture,args.runtime)
