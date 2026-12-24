"""Driver, Runtime, Toolchain, & Python Dependency Version Checker with Remedy Links.

Inspects all host dependencies required for converting DLSS 5 weights and running the
real-time Hexagon V81 + Oryon ARM64 NEON DirectComposition overlay on Windows 11 ARM64:
  1. Windows 11 ARM64 OS build (via RtlGetVersion + IsWow64Process2, un-shimmed)
  2. Qualcomm Hexagon V81 NPU driver (Registry ComputeAccelerator class)
  3. Qualcomm Hexagon CDSP QNN driver stub (`QnnHtpV81StubDrv.dll` in DriverStore)
  4. Qualcomm FastRPC zero-copy ION shared memory driver (`libcdsprpc.dll`)
  5. Qualcomm Adreno GPU / WDDM display driver (Registry Display class)
  6. Qualcomm AI Runtime SDK (`QAIRT` / `QnnHtp.dll` + compiled bundle `session.json` SDK)
  7. Native ARM64 C++ compiler (`llvm-mingw` `aarch64-w64-mingw32-clang++`) & WGC headers
  8. Python runtime (`>= 3.11`, rec `>= 3.12`) & packages (`numpy`, `Pillow`, `scipy`)

Whenever any dependency is missing, below minimum, or below recommended SOTA version,
emits a clear `[WARN]` / `[ERROR]` diagnostic including a direct URL link to the remedy.
"""
from __future__ import annotations

import ctypes
from dataclasses import asdict, dataclass
from hashlib import sha256
import importlib.metadata as importlib_metadata
import json
import os
from pathlib import Path
import platform
import re
import shutil
import subprocess
import sys
from typing import Any

ROOT = Path(__file__).resolve().parent.parent

# Authoritative official remedy URLs
URL_QUALCOMM_DRIVERS = "https://softwarecenter.qualcomm.com/"
URL_QAIRT_SDK = "https://www.qualcomm.com/developer/software/qualcomm-ai-runtime-sdk-qairt"
URL_LLVM_MINGW = "https://github.com/mstorsjo/llvm-mingw/releases"
URL_WINDOWS_ARM64 = "https://www.microsoft.com/software-download/windows11"
URL_WINDOWS_SDK = "https://developer.microsoft.com/windows/downloads/windows-sdk/"
URL_PYTHON = "https://www.python.org/downloads/windows/"
URL_PYPI_NUMPY = "https://pypi.org/project/numpy/"
URL_PYPI_PILLOW = "https://pypi.org/project/Pillow/"
URL_PYPI_SCIPY = "https://pypi.org/project/scipy/"
URL_PYPI_ORT_QNN = "https://pypi.org/project/onnxruntime-qnn/"
URL_HEXEN_BYO_GUIDE = "https://github.com/Wildbiftek/HexEn/blob/main/docs/BYO_DLSS5_GUIDE.md"
URL_HEXEN_ISSUES = "https://github.com/Wildbiftek/HexEn/issues"

# Registry device class GUIDs (zero-WMI fast driver inspection, works inside sandboxes)
GUID_DISPLAY_CLASS = "{4d36e968-e325-11ce-bfc1-08002be10318}"
GUID_COMPUTE_ACCEL_CLASS = "{f01a9d53-3ff6-48d2-9f97-c8a7004be10c}"


def matches_portable_build(exe: Path, sources) -> bool:
    """Resolve ambiguous extraction timestamps using the original build inputs."""
    if (exe.parent / "BUILD_INFO.json").is_file():
        root = exe.parent.parent
        info_path = exe.parent / "BUILD_INFO.json"
    elif (exe.parent / "bin" / "BUILD_INFO.json").is_file():
        root = exe.parent
        info_path = exe.parent / "bin" / "BUILD_INFO.json"
    else:
        return False
    try:
        info = json.loads(info_path.read_bytes())
        expected = info["source_sha256"]
        binary = info["binaries"][exe.relative_to(root).as_posix()]
        return (binary["sha256"] == sha256(exe.read_bytes()).hexdigest()
                and all(expected[p.relative_to(root).as_posix()] == sha256(p.read_bytes()).hexdigest()
                        for p in sources))
    except (OSError, ValueError, KeyError, TypeError):
        # Older packages have no source hashes. Keep the normal rebuild path.
        return False


def is_arm_windows() -> bool:
    """Detect the native OS architecture even under x64 Python, before packages are installed."""
    if os.name != "nt":
        return False
    from ctypes import wintypes
    kernel = ctypes.windll.kernel32
    kernel.GetCurrentProcess.restype = wintypes.HANDLE
    kernel.IsWow64Process2.argtypes = [wintypes.HANDLE, ctypes.POINTER(ctypes.c_ushort),
                                      ctypes.POINTER(ctypes.c_ushort)]
    process, native = ctypes.c_ushort(), ctypes.c_ushort()
    ok = kernel.IsWow64Process2(kernel.GetCurrentProcess(), ctypes.byref(process), ctypes.byref(native))
    return bool(ok and native.value == 0xAA64)


def parse_version_tuple(raw: str | None) -> tuple[int, ...]:
    """Extract numeric version components from strings like '2.53.0.261127' or '30.0.230.10000'."""
    if not raw:
        return ()
    nums = [int(tok) for tok in re.findall(r"\d+", str(raw))]
    return tuple(nums)


def version_lt(actual: tuple[int, ...], target: tuple[int, ...]) -> bool:
    """Compare two version tuples, zero-padding shorter tuples on the right."""
    if not actual:
        return True
    n = max(len(actual), len(target))
    a_pad = actual + (0,) * (n - len(actual))
    t_pad = target + (0,) * (n - len(target))
    return a_pad < t_pad


def fmt_ver(ver: tuple[int, ...]) -> str:
    return ".".join(str(x) for x in ver) if ver else "not found"


@dataclass
class CheckResult:
    key: str
    label: str
    status: str  # "ok" | "warn" | "error"
    detected: str
    minimum: str
    recommended: str
    detail: str
    remedy: str = ""
    remedy_url: str = ""

    def to_dict(self) -> dict[str, Any]:
        return asdict(self)


def _get_pe_file_version(path: Path) -> str | None:
    """Read Win32 VS_FIXEDFILEINFO version ('A.B.C.D') from a DLL/EXE without loading code."""
    if os.name != "nt" or not path.is_file():
        return None
    try:
        ver_dll = ctypes.windll.version
        p_str = str(path)
        sz = ver_dll.GetFileVersionInfoSizeW(p_str, None)
        if not sz:
            return None
        buf = ctypes.create_string_buffer(sz)
        if not ver_dll.GetFileVersionInfoW(p_str, 0, sz, buf):
            return None
        ptr = ctypes.c_void_p()
        length = ctypes.c_uint()
        if not ver_dll.VerQueryValueW(buf, "\\", ctypes.byref(ptr), ctypes.byref(length)):
            return None
        if not ptr.value or length.value < 52:
            return None
        words = (ctypes.c_uint32 * 13).from_address(ptr.value)
        ms, ls = int(words[2]), int(words[3])
        return f"{ms >> 16}.{ms & 0xFFFF}.{ls >> 16}.{ls & 0xFFFF}"
    except Exception:
        return None


def _get_windows_rtl_version() -> tuple[int, int, int]:
    """Return un-shimmed (major, minor, build) on Windows via ntdll!RtlGetVersion."""
    if os.name != "nt":
        return (0, 0, 0)

    class OSVERSIONINFOW(ctypes.Structure):
        _fields_ = [
            ("dwOSVersionInfoSize", ctypes.c_uint32),
            ("dwMajorVersion", ctypes.c_uint32),
            ("dwMinorVersion", ctypes.c_uint32),
            ("dwBuildNumber", ctypes.c_uint32),
            ("dwPlatformId", ctypes.c_uint32),
            ("szCSDVersion", ctypes.c_wchar * 128),
        ]

    try:
        info = OSVERSIONINFOW()
        info.dwOSVersionInfoSize = ctypes.sizeof(OSVERSIONINFOW)
        if ctypes.windll.ntdll.RtlGetVersion(ctypes.byref(info)) == 0:
            return (int(info.dwMajorVersion), int(info.dwMinorVersion), int(info.dwBuildNumber))
    except Exception:
        pass
    v = sys.getwindowsversion()
    return (int(v.major), int(v.minor), int(v.build))


def _scan_registry_driver_class(class_guid: str, keyword_filter: tuple[str, ...]) -> list[dict[str, str]]:
    """Query HKLM Control\\Class\\<GUID> for matching installed drivers without WMI."""
    if os.name != "nt":
        return []
    import winreg

    found: list[dict[str, str]] = []
    base = rf"SYSTEM\CurrentControlSet\Control\Class\{class_guid}"
    try:
        with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, base) as k:
            for idx in range(32):
                try:
                    with winreg.OpenKey(k, f"{idx:04d}") as sk:
                        desc = str(winreg.QueryValueEx(sk, "DriverDesc")[0])
                        ver = str(winreg.QueryValueEx(sk, "DriverVersion")[0])
                        try:
                            dt = str(winreg.QueryValueEx(sk, "DriverDate")[0])
                        except OSError:
                            dt = ""
                        low = desc.lower()
                        if not keyword_filter or any(kw in low for kw in keyword_filter):
                            found.append({"desc": desc, "version": ver, "date": dt})
                except OSError:
                    continue
    except OSError:
        pass
    return found


def _driver_store_root() -> Path:
    for p in (
        Path(r"C:\Windows\System32\DriverStore\FileRepository"),
        Path(r"C:\Windows\Sysnative\DriverStore\FileRepository"),
    ):
        if p.is_dir():
            return p
    return Path(r"C:\Windows\System32\DriverStore\FileRepository")


def _discover_qairt_sdk_info(explicit_sdk: str | Path | None = None) -> tuple[Path | None, str | None]:
    """Locate active QAIRT SDK lib folder and return (lib_dir, detected_version_str)."""
    candidates: list[Path] = []
    if explicit_sdk is not None:
        raw = str(explicit_sdk).strip()
        if not raw:
            return None, None
        p = Path(raw).resolve()
        candidates.extend([p, p / "lib" / "aarch64-windows-msvc"])
    else:
        for env_k in ("QAIRT_SDK_ROOT", "QNN_SDK_ROOT"):
            v = os.environ.get(env_k)
            if v and Path(v).is_absolute():
                p = Path(v).resolve()
                candidates.extend([p, p / "lib" / "aarch64-windows-msvc"])
        for local_sdk_root in (ROOT / "qairt", ROOT / "tooling" / "sdk" / "qairt"):
            if local_sdk_root.is_dir():
                for d in sorted(local_sdk_root.iterdir(), reverse=True):
                    candidates.append(d / "lib" / "aarch64-windows-msvc")
        for std_dir in (Path(r"C:\Qualcomm\AIStack\QAIRT"), Path(r"C:\Program Files\Qualcomm\AIStack\QAIRT")):
            if std_dir.is_dir():
                for d in sorted(std_dir.iterdir(), reverse=True):
                    candidates.append(d / "lib" / "aarch64-windows-msvc")

    for lib_dir in candidates:
        htp = lib_dir / "QnnHtp.dll"
        sys_dll = lib_dir / "QnnSystem.dll"
        if htp.is_file() and sys_dll.is_file():
            sdk_base = lib_dir.parent.parent if lib_dir.name.lower() == "aarch64-windows-msvc" else lib_dir
            # 1) Prefer directory version like 2.53.0.261127 when it starts with digits
            if re.match(r"^\d+\.\d+\.\d+", sdk_base.name):
                return lib_dir, sdk_base.name
            # 2) Check sdk.yaml
            yaml_p = sdk_base / "sdk.yaml"
            if yaml_p.is_file():
                m = re.search(r"^\s*version:\s*([0-9.]+)", yaml_p.read_text(errors="ignore"), re.MULTILINE)
                if m:
                    return lib_dir, m.group(1)
            # 3) Fallback to QnnHtp.dll VS_FIXEDFILEINFO
            return lib_dir, (_get_pe_file_version(htp) or "unknown")
    return None, None


def resolve_runtime_sdk(qnn_sdk=None, bundle_dir=None) -> tuple[Path | None, str | None]:
    """A bundle is data only. Ignore its location and any legacy session SDK field."""
    return _discover_qairt_sdk_info(qnn_sdk)


def is_snapdragon_x_v73_cpu_name(cpu_name: str | None) -> bool:
    """Identify 1st-gen Snapdragon X (X1E / X1P / X1-26-100 -> Hexagon V73) from ProcessorNameString."""
    low = (cpu_name or "").strip().lower()
    if not low or "x2" in low:
        return False
    if any(tok in low for tok in ("x1e", "x1p", "x1-", "x126")):
        return True
    if "snapdragon" in low and (
        " x elite" in low or " x plus" in low or " xplus" in low or " x " in low or low.endswith(" x")
    ):
        return True
    return False


def _query_cpu_brand_string() -> str:
    if os.name != "nt":
        return platform.processor() or ""
    try:
        import winreg

        with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, r"HARDWARE\DESCRIPTION\System\CentralProcessor\0") as k:
            val = str(winreg.QueryValueEx(k, "ProcessorNameString")[0]).strip()
            if val:
                return val
    except OSError:
        pass
    return platform.processor() or ""


def detect_host_soc_info(overrides: dict[str, str | None] | None = None) -> dict[str, Any]:
    """Return sanitized host CPU/SoC brand, logical core count, and Windows ARM64 metadata."""
    ov = overrides or {}
    cpu_name = str(ov["cpu_name"]).strip() if "cpu_name" in ov and ov["cpu_name"] is not None else _query_cpu_brand_string()
    arm_win = is_arm_windows() if "is_arm_windows" not in ov else (str(ov["is_arm_windows"]).lower() == "true")
    os_ver_str = ov.get("windows_os") if "windows_os" in ov else ".".join(str(x) for x in _get_windows_rtl_version())
    logical_cpus = int(ov["logical_cpus"]) if "logical_cpus" in ov and ov["logical_cpus"] else (os.cpu_count() or 0)
    return {
        "cpu_name": cpu_name or "unknown",
        "logical_cpus": logical_cpus,
        "is_arm_windows": arm_win,
        "windows_os": str(os_ver_str or "unknown"),
    }


def detect_host_htp_arch(overrides: dict[str, str | None] | None = None) -> str:
    """Detect whether the host has Hexagon V81 (Snapdragon X2) or V73 (Snapdragon X1).

    Checks explicit override, Windows DriverStore stubs, then Snapdragon X1 CPU brand fallback.
    Defaults to 'v81' when neither DriverStore stub nor X1 CPU brand is present (clean-CI safe).
    """
    ov = overrides or {}
    if "htp_arch" in ov and ov["htp_arch"]:
        val = str(ov["htp_arch"]).strip().lower()
        if val in ("v73", "73"):
            return "v73"
        return "v81"
    if "cpu_name" in ov and ov["cpu_name"]:
        return "v73" if is_snapdragon_x_v73_cpu_name(ov["cpu_name"]) else "v81"
    ds = _driver_store_root()
    if ds.is_dir():
        has_v81 = any(ds.glob("qcnspmcdm*/HTP/QnnHtpV81StubDrv.dll"))
        if has_v81:
            return "v81"
        has_v73 = any(ds.glob("qcnspmcdm*/HTP/QnnHtpV73StubDrv.dll"))
        if has_v73:
            return "v73"
    if is_snapdragon_x_v73_cpu_name(_query_cpu_brand_string()):
        return "v73"
    return "v81"


def sdk_htp_environment(lib_dir: Path, arch: str = "auto") -> dict[str, str]:
    """Select the matching Hexagon V81 or V73 library and its Windows catalog for one child process."""
    resolved_arch = detect_host_htp_arch() if arch == "auto" else arch.lower()
    if resolved_arch in ("v73", "73"):
        arch_dir, skel, cat = "hexagon-v73", "libQnnHtpV73Skel.so", "libqnnhtpv73.cat"
        label = "V73"
    else:
        arch_dir, skel, cat = "hexagon-v81", "libQnnHtpV81Skel.so", "libqnnhtpv81.cat"
        label = "V81"
    # Qualcomm packages the catalog in this directory even on Windows.
    # Pass the directory unchanged so the driver verifies the supplied catalog.
    folder = lib_dir.resolve().parent.parent / "lib" / arch_dir / "unsigned"
    for name in (skel, cat):
        if not (folder / name).is_file():
            raise FileNotFoundError(f"Missing {name} in the selected QAIRT {label} runtime. "
                                    "Install the complete SDK including its Windows catalog.")
    return {**os.environ, "QAIRT_SDK_ROOT": str(lib_dir.resolve()), "ADSP_LIBRARY_PATH": str(folder)}


def _discover_clang_info() -> tuple[Path | None, str | None]:
    cand: Path | None = None
    env_cxx = os.environ.get("HEXEN_CXX")
    if env_cxx and Path(env_cxx).is_file():
        cand = Path(env_cxx).resolve()
    default_clang = (
        ROOT
        / "tooling"
        / "native_toolchain"
        / "llvm-mingw-20261020-ucrt-aarch64"
        / "bin"
        / "aarch64-w64-mingw32-clang++.exe"
    )
    if cand is None and default_clang.is_file():
        cand = default_clang
    elif cand is None:
        tc_root = ROOT / "tooling" / "native_toolchain"
        if tc_root.is_dir():
            matches = sorted(tc_root.glob("**/aarch64-w64-mingw32-clang++.exe"), reverse=True)
            if matches:
                cand = matches[0]
        if cand is None:
            w = shutil.which("aarch64-w64-mingw32-clang++") or shutil.which("clang++")
            if w:
                cand = Path(w)
    if cand is None or not cand.is_file():
        return None, None
    try:
        proc = subprocess.run([str(cand), "--version"], capture_output=True, text=True, timeout=5, check=False)
        first = (proc.stdout or "").splitlines()[0] if proc.stdout else ""
        m = re.search(r"clang version\s+([0-9]+\.[0-9]+\.[0-9]+)", first)
        return cand, (m.group(1) if m else first.strip() or "unknown")
    except Exception:
        return cand, "unknown"


def check_all_dependencies(
    *,
    mode: str = "full",  # "full" | "convert" | "overlay"
    qnn_sdk: str | Path | None = None,
    bundle_dir: str | Path | None = None,
    include_optional: bool = False,
    overrides: dict[str, str | None] | None = None,
) -> list[CheckResult]:
    """Run version checks across drivers, QAIRT runtime, toolchain, and Python packages.

    `overrides` allows unit tests / `--simulate-outdated` to inject synthetic version strings
    (e.g. `{"hexagon_npu_driver": "30.0.220.0", "qairt_sdk": "2.48.0"}`) to verify warning
    formatting and remedy URLs deterministically.
    """
    ov = overrides or {}
    results: list[CheckResult] = []

    # 1. Windows 11 ARM64 OS Build
    arm_win = is_arm_windows() if "is_arm_windows" not in ov else (str(ov["is_arm_windows"]).lower() == "true")
    os_ver_str = ov.get("windows_os") if "windows_os" in ov else ".".join(str(x) for x in _get_windows_rtl_version())
    os_tup = parse_version_tuple(os_ver_str)
    min_os, rec_os = (10, 0, 22621), (10, 0, 26100)
    if not arm_win:
        results.append(CheckResult(
            key="windows_os",
            label="Windows 11 ARM64 Operating System",
            status="warn",
            detected=f"{os_ver_str} ({platform.machine()})",
            minimum="10.0.22621 (ARM64)",
            recommended="10.0.26100+ (Windows 11 24H2+ ARM64)",
            detail="Non-ARM64 Windows host detected; Hexagon V81 NPU + Oryon NEON execution requires Windows 11 ARM64.",
            remedy="Run on a Snapdragon X2 Elite / Hexagon V81 Windows 11 ARM64 PC or install the latest Windows 11 ARM64 release.",
            remedy_url=URL_WINDOWS_ARM64,
        ))
    elif version_lt(os_tup, min_os):
        results.append(CheckResult(
            key="windows_os",
            label="Windows 11 ARM64 Operating System",
            status="error",
            detected=f"{os_ver_str} (ARM64)",
            minimum=fmt_ver(min_os),
            recommended=fmt_ver(rec_os),
            detail="Windows build is too old for borderless WGC (IGraphicsCaptureSession3) and Copilot+ Hexagon V81 NPU drivers.",
            remedy="Upgrade Windows 11 ARM64 via Windows Update (build 22621+ required, 26100+ recommended).",
            remedy_url=URL_WINDOWS_ARM64,
        ))
    elif version_lt(os_tup, rec_os):
        results.append(CheckResult(
            key="windows_os",
            label="Windows 11 ARM64 Operating System",
            status="warn",
            detected=f"{os_ver_str} (ARM64)",
            minimum=fmt_ver(min_os),
            recommended=fmt_ver(rec_os),
            detail="Windows 11 24H2+ (build 26100+) is recommended for lowest DirectComposition flip latency and NPU MCDM scheduling.",
            remedy="Install the latest Windows 11 24H2+ cumulative update.",
            remedy_url=URL_WINDOWS_ARM64,
        ))
    else:
        results.append(CheckResult(
            key="windows_os",
            label="Windows 11 ARM64 Operating System",
            status="ok",
            detected=f"{os_ver_str} (ARM64)",
            minimum=fmt_ver(min_os),
            recommended=fmt_ver(rec_os),
            detail="Windows 11 ARM64 build meets SOTA DirectComposition + WGC + MCDM NPU requirements.",
        ))

    # 2. Qualcomm Hexagon NPU Driver (V81 on Snapdragon X2; V73 Community Preview on Snapdragon X1)
    host_arch = detect_host_htp_arch(ov)
    is_v73 = (host_arch == "v73")
    arch_label = "V73 (Snapdragon X Community Preview)" if is_v73 else "V81"
    npu_drivers = _scan_registry_driver_class(GUID_COMPUTE_ACCEL_CLASS, ("hexagon", "npu", "qualcomm", "snapdragon"))
    best_npu = max(npu_drivers, key=lambda d: parse_version_tuple(d["version"]), default=None)
    npu_ver_str = ov.get("hexagon_npu_driver") if "hexagon_npu_driver" in ov else (best_npu["version"] if best_npu else None)
    npu_desc = best_npu["desc"] if best_npu else "Qualcomm Hexagon NPU"
    npu_tup = parse_version_tuple(npu_ver_str)
    min_npu, rec_npu = ((30, 0, 140, 0), (30, 0, 140, 0)) if is_v73 else ((30, 0, 228, 0), (30, 0, 230, 10000))
    if not npu_tup:
        results.append(CheckResult(
            key="hexagon_npu_driver",
            label=f"Qualcomm Hexagon {arch_label} NPU Driver",
            status="warn",
            detected="not detected",
            minimum=fmt_ver(min_npu),
            recommended=fmt_ver(rec_npu),
            detail="No Qualcomm Hexagon ComputeAccelerator NPU driver entry found in Windows Registry.",
            remedy="Install or update the Qualcomm Hexagon NPU Windows driver via Qualcomm Software Center or Windows Update.",
            remedy_url=URL_QUALCOMM_DRIVERS,
        ))
    elif version_lt(npu_tup, min_npu):
        results.append(CheckResult(
            key="hexagon_npu_driver",
            label=f"Qualcomm Hexagon {arch_label} NPU Driver",
            status="warn",
            detected=f"{npu_ver_str} ({npu_desc})",
            minimum=fmt_ver(min_npu),
            recommended=fmt_ver(rec_npu),
            detail=f"Hexagon NPU driver is below the minimum verified {arch_label} MCDM baseline ({fmt_ver(min_npu)}).",
            remedy="Update the Qualcomm Hexagon NPU driver via Qualcomm Software Center (or OEM firmware/Windows Update).",
            remedy_url=URL_QUALCOMM_DRIVERS,
        ))
    elif version_lt(npu_tup, rec_npu):
        results.append(CheckResult(
            key="hexagon_npu_driver",
            label=f"Qualcomm Hexagon {arch_label} NPU Driver",
            status="warn",
            detected=f"{npu_ver_str} ({npu_desc})",
            minimum=fmt_ver(min_npu),
            recommended=fmt_ver(rec_npu),
            detail="Older Hexagon NPU firmware/driver detected; 30.0.230.10000+ unlocks substantially faster sustained V81 HMX burst clocks.",
            remedy="Update to Hexagon NPU driver 30.0.230.10000+ via Qualcomm Software Center or Windows Update.",
            remedy_url=URL_QUALCOMM_DRIVERS,
        ))
    else:
        results.append(CheckResult(
            key="hexagon_npu_driver",
            label=f"Qualcomm Hexagon {arch_label} NPU Driver",
            status="ok",
            detected=f"{npu_ver_str} ({npu_desc})",
            minimum=fmt_ver(min_npu),
            recommended=fmt_ver(rec_npu),
            detail=("Snapdragon X (Hexagon V73, 45 TOPS) Community Preview driver detected; DLBC auto-disabled and playable 1x_384 default active."
                    if is_v73 else "Hexagon V81 NPU driver meets SOTA burst performance baseline."),
        ))

    # 3. OS DriverStore QNN Stub (`QnnHtpV81StubDrv.dll` or `QnnHtpV73StubDrv.dll`) & 4. FastRPC ION (`libcdsprpc.dll`)
    ds = _driver_store_root()
    stub_versions: list[tuple[tuple[int, ...], str, Path]] = []
    stub_dll_name = "QnnHtpV73StubDrv.dll" if is_v73 else "QnnHtpV81StubDrv.dll"
    ion_dlls: list[Path] = []
    if ds.is_dir():
        for p in ds.glob(f"qcnspmcdm*/HTP/{stub_dll_name}"):
            vstr = _get_pe_file_version(p) or ""
            stub_versions.append((parse_version_tuple(vstr), vstr, p))
        ion_dlls = sorted(ds.glob("qcnspmcdm*/libcdsprpc.dll"))

    best_stub_str = (
        ov.get("npu_qnn_stub")
        if "npu_qnn_stub" in ov
        else (max(stub_versions, key=lambda x: x[0])[1] if stub_versions else None)
    )
    stub_tup = parse_version_tuple(best_stub_str)
    min_stub, rec_stub = ((2, 30, 0, 0), (2, 36, 0, 0)) if is_v73 else ((2, 41, 0, 0), (2, 44, 0, 0))
    if not stub_tup or version_lt(stub_tup, min_stub):
        results.append(CheckResult(
            key="npu_qnn_stub",
            label=f"Windows OS NPU QNN {'V73' if is_v73 else 'V81'} Skel/Stub Driver",
            status="warn",
            detected=best_stub_str or "not found",
            minimum=fmt_ver(min_stub),
            recommended=fmt_ver(rec_stub),
            detail=f"OS DriverStore {stub_dll_name} is missing or below {fmt_ver(min_stub)} (needed for signed CDSP execution).",
            remedy="Update the Qualcomm NPU / CDSP driver package via Qualcomm Software Center.",
            remedy_url=URL_QUALCOMM_DRIVERS,
        ))
    elif version_lt(stub_tup, rec_stub):
        results.append(CheckResult(
            key="npu_qnn_stub",
            label=f"Windows OS NPU QNN {'V73' if is_v73 else 'V81'} Skel/Stub Driver",
            status="warn",
            detected=best_stub_str or "",
            minimum=fmt_ver(min_stub),
            recommended=fmt_ver(rec_stub),
            detail=f"OS NPU QNN {'V73' if is_v73 else 'V81'} driver stub < {fmt_ver(rec_stub)}; updating reduces multi-graph cold load and FastRPC overhead.",
            remedy="Update the Qualcomm NPU / CDSP driver package via Qualcomm Software Center.",
            remedy_url=URL_QUALCOMM_DRIVERS,
        ))
    else:
        results.append(CheckResult(
            key="npu_qnn_stub",
            label=f"Windows OS NPU QNN {'V73' if is_v73 else 'V81'} Skel/Stub Driver",
            status="ok",
            detected=best_stub_str or "",
            minimum=fmt_ver(min_stub),
            recommended=fmt_ver(rec_stub),
            detail=f"Signed OS NPU QNN {'V73 (Community Preview)' if is_v73 else 'V81'} driver stub verified.",
        ))

    has_ion = (str(ov["fastrpc_ion"]).lower() == "true") if "fastrpc_ion" in ov else bool(ion_dlls)
    if not has_ion:
        results.append(CheckResult(
            key="fastrpc_ion",
            label="FastRPC Zero-Copy ION Runtime (libcdsprpc.dll)",
            status="warn",
            detected="missing",
            minimum="present",
            recommended="present (rpcmem heap 25)",
            detail="libcdsprpc.dll not found in NPU DriverStore; runtime will fall back to QNN_TENSORMEMTYPE_RAW (+0.10 to +1.07 ms copy overhead).",
            remedy="Reinstall or update the Qualcomm Hexagon NPU / CDSP driver package.",
            remedy_url=URL_QUALCOMM_DRIVERS,
        ))
    else:
        results.append(CheckResult(
            key="fastrpc_ion",
            label="FastRPC Zero-Copy ION Runtime (libcdsprpc.dll)",
            status="ok",
            detected=f"present ({ion_dlls[-1].parent.name})" if ion_dlls else "present",
            minimum="present",
            recommended="present (rpcmem heap 25)",
            detail="Zero-copy cached FastRPC ION shared memory available.",
        ))

    # 5. Qualcomm Adreno GPU / Display Driver (needed for WGC + DirectComposition flip overlay)
    gpu_drivers = _scan_registry_driver_class(GUID_DISPLAY_CLASS, ("adreno", "qualcomm"))
    best_gpu = max(gpu_drivers, key=lambda d: parse_version_tuple(d["version"]), default=None)
    gpu_ver_str = ov.get("adreno_gpu_driver") if "adreno_gpu_driver" in ov else (best_gpu["version"] if best_gpu else None)
    gpu_desc = best_gpu["desc"] if best_gpu else "Qualcomm Adreno GPU"
    gpu_tup = parse_version_tuple(gpu_ver_str)
    min_gpu, rec_gpu = (31, 0, 0, 0), (32, 0, 181, 0)
    if not gpu_tup:
        results.append(CheckResult(
            key="adreno_gpu_driver",
            label="Qualcomm Adreno Display / WDDM Driver",
            status="warn",
            detected="not detected",
            minimum=fmt_ver(min_gpu),
            recommended=fmt_ver(rec_gpu),
            detail="Qualcomm Adreno WDDM display driver not detected in Registry.",
            remedy="Install the latest Qualcomm Adreno Windows Graphics Driver from Qualcomm Software Center.",
            remedy_url=URL_QUALCOMM_DRIVERS,
        ))
    elif version_lt(gpu_tup, min_gpu):
        results.append(CheckResult(
            key="adreno_gpu_driver",
            label="Qualcomm Adreno Display / WDDM Driver",
            status="warn",
            detected=f"{gpu_ver_str} ({gpu_desc})",
            minimum=fmt_ver(min_gpu),
            recommended=fmt_ver(rec_gpu),
            detail="Adreno display driver is outdated and may exhibit WGC capture stalls or DirectComposition tearing.",
            remedy="Upgrade the Qualcomm Adreno Windows Graphics Driver via Qualcomm Software Center.",
            remedy_url=URL_QUALCOMM_DRIVERS,
        ))
    elif version_lt(gpu_tup, rec_gpu):
        results.append(CheckResult(
            key="adreno_gpu_driver",
            label="Qualcomm Adreno Display / WDDM Driver",
            status="warn",
            detected=f"{gpu_ver_str} ({gpu_desc})",
            minimum=fmt_ver(min_gpu),
            recommended=fmt_ver(rec_gpu),
            detail="Adreno driver < 32.0.181.0 detected; updating improves D3D11_USAGE_DYNAMIC DMA & DXGI_SWAP_EFFECT_FLIP_DISCARD latency.",
            remedy="Update to Adreno Graphics Driver 32.0.181.0+ via Qualcomm Software Center.",
            remedy_url=URL_QUALCOMM_DRIVERS,
        ))
    else:
        results.append(CheckResult(
            key="adreno_gpu_driver",
            label="Qualcomm Adreno Display / WDDM Driver",
            status="ok",
            detected=f"{gpu_ver_str} ({gpu_desc})",
            minimum=fmt_ver(min_gpu),
            recommended=fmt_ver(rec_gpu),
            detail="Adreno WDDM display driver meets SOTA WGC + DirectComposition flip baseline.",
        ))

    # 6. Qualcomm AI Runtime SDK (QAIRT) + optional compiled bundle session.json check
    sdk_lib_dir, sdk_ver_auto = resolve_runtime_sdk(qnn_sdk, bundle_dir)
    sdk_ver_str = ov.get("qairt_sdk") if "qairt_sdk" in ov else sdk_ver_auto
    sdk_tup = parse_version_tuple(sdk_ver_str)
    min_sdk, rec_sdk = (2, 51, 40), (2, 53, 0)
    missing_sdk_is_err = mode in ("convert",)
    if not sdk_tup:
        missing_detail = (
            f"Explicit --qnn-sdk path is invalid (missing QnnHtp.dll / QnnSystem.dll): {qnn_sdk}"
            if qnn_sdk is not None
            else "QnnHtp.dll / QnnSystem.dll not found in QAIRT_SDK_ROOT, QNN_SDK_ROOT, or tooling/sdk/qairt."
        )
        results.append(CheckResult(
            key="qairt_sdk",
            label="Qualcomm AI Runtime SDK (QAIRT / QNN HTP)",
            status="error" if missing_sdk_is_err else "warn",
            detected="not found",
            minimum=fmt_ver(min_sdk),
            recommended=f"{fmt_ver(rec_sdk)} (2.53.0.261127+)",
            detail=missing_detail,
            remedy="Download Qualcomm AI Runtime SDK (QAIRT 2.53.0+) and set QAIRT_SDK_ROOT (or extract under tooling/sdk/qairt/).",
            remedy_url=URL_QAIRT_SDK,
        ))
    elif version_lt(sdk_tup, min_sdk):
        results.append(CheckResult(
            key="qairt_sdk",
            label="Qualcomm AI Runtime SDK (QAIRT / QNN HTP)",
            status="error" if missing_sdk_is_err else "warn",
            detected=str(sdk_ver_str),
            minimum=fmt_ver(min_sdk),
            recommended=f"{fmt_ver(rec_sdk)} (2.53.0.261127+)",
            detail="QAIRT < 2.51.40 lacks complete Hexagon V81 (dsp_arch=v81) & BW_AXIS_SCALE_OFFSET W4 HTP support.",
            remedy="Upgrade to QAIRT 2.53.0+ from Qualcomm Developer Portal.",
            remedy_url=URL_QAIRT_SDK,
        ))
    elif version_lt(sdk_tup, rec_sdk):
        results.append(CheckResult(
            key="qairt_sdk",
            label="Qualcomm AI Runtime SDK (QAIRT / QNN HTP)",
            status="warn",
            detected=str(sdk_ver_str),
            minimum=fmt_ver(min_sdk),
            recommended=f"{fmt_ver(rec_sdk)} (2.53.0.261127+)",
            detail="QAIRT < 2.53.0 misses HMX_TIMEOUT_INTERVAL_US=30000 rail warm-hold and faster multi-graph load.",
            remedy="Upgrade to QAIRT 2.53.0.261127+ and recreate bundles for peak Hexagon V81 throughput.",
            remedy_url=URL_QAIRT_SDK,
        ))
    else:
        has_prepare = sdk_lib_dir is None or (sdk_lib_dir / "QnnHtpPrepare.dll").is_file()
        v73_skel_dir = (sdk_lib_dir.parent.parent / "lib" / "hexagon-v73" / "unsigned") if sdk_lib_dir is not None else None
        missing_v73_skel = (
            is_v73
            and sdk_lib_dir is not None
            and "qairt_sdk" not in ov
            and not ((v73_skel_dir / "libQnnHtpV73Skel.so").is_file() and (v73_skel_dir / "libqnnhtpv73.cat").is_file())
        )
        if mode == "convert" and not has_prepare and "qairt_sdk" not in ov:
            results.append(CheckResult(
                key="qairt_sdk",
                label="Qualcomm AI Runtime SDK (QAIRT / QNN HTP)",
                status="error",
                detected=f"{sdk_ver_str} (missing QnnHtpPrepare.dll)",
                minimum=fmt_ver(min_sdk),
                recommended=f"{fmt_ver(rec_sdk)} (full SDK)",
                detail="Runtime-only QNN libraries detected without QnnHtpPrepare.dll graph compiler.",
                remedy="Install the full Qualcomm AI Runtime SDK (QAIRT 2.53.0+) containing QnnHtpPrepare.dll.",
                remedy_url=URL_QAIRT_SDK,
            ))
        elif missing_v73_skel:
            results.append(CheckResult(
                key="qairt_sdk",
                label="Qualcomm AI Runtime SDK (QAIRT / QNN HTP)",
                status="warn",
                detected=f"{sdk_ver_str} (missing V73 skel/cat)",
                minimum=fmt_ver(min_sdk),
                recommended=f"{fmt_ver(rec_sdk)} (with hexagon-v73/unsigned)",
                detail="Snapdragon X (Hexagon V73) host detected, but lib/hexagon-v73/unsigned/{libQnnHtpV73Skel.so,libqnnhtpv73.cat} was not found.",
                remedy="Install the complete Qualcomm AI Runtime SDK (QAIRT 2.53.0+) including hexagon-v73 Windows catalog.",
                remedy_url=URL_QAIRT_SDK,
            ))
        else:
            results.append(CheckResult(
                key="qairt_sdk",
                label="Qualcomm AI Runtime SDK (QAIRT / QNN HTP)",
                status="ok",
                detected=str(sdk_ver_str),
                minimum=fmt_ver(min_sdk),
                recommended=f"{fmt_ver(rec_sdk)} (2.53.0.261127+)",
                detail=f"QAIRT 2.53.0+ runtime & Hexagon {'V73 (Snapdragon X)' if is_v73 else 'V81'} HTP compiler verified.",
            ))

    # Optional Bundle HTP Architecture Match Check (only emitted when bundle_dir explicitly mismatches real host arch)
    if bundle_dir is not None:
        bdir = Path(bundle_dir)
        bundle_arch = ""
        for fname in ("unified_manifest.json", "session.json"):
            fp = bdir / fname
            if fp.is_file():
                try:
                    data = json.loads(fp.read_text(encoding="utf-8"))
                    bundle_arch = str(data.get("target_htp_arch") or "").strip().lower()
                    if bundle_arch:
                        break
                except Exception:
                    pass
        real_arch_known = (
            ("htp_arch" in ov and bool(ov["htp_arch"]))
            or ("cpu_name" in ov and bool(ov["cpu_name"]))
            or bool(stub_versions)
            or is_snapdragon_x_v73_cpu_name(_query_cpu_brand_string())
        )
        if bundle_arch in ("v73", "v81") and real_arch_known and bundle_arch != host_arch:
            results.append(CheckResult(
                key="bundle_htp_arch",
                label="Compiled Model HTP Architecture Match",
                status="error" if mode == "overlay" else "warn",
                detected=f"bundle={bundle_arch.upper()} vs host={host_arch.upper()}",
                minimum=host_arch.upper(),
                recommended=host_arch.upper(),
                detail=(
                    f"Bundle '{bdir.name}' was compiled for Hexagon {bundle_arch.upper()}, "
                    f"which cannot run on this Hexagon {host_arch.upper()} NPU."
                ),
                remedy="Re-import your local nvngx_dlssnr.dll on this PC (Onboard-DLSS5.cmd or Tray -> Import weights...) to build a native bundle.",
                remedy_url=URL_HEXEN_BYO_GUIDE,
            ))

    # 7. Native ARM64 Clang++ Toolchain (checked when building or in full/convert/overlay modes if exe needs build)
    portable_overlay = (ROOT / "bin" / "universal_hexagon_overlay.exe").is_file()
    portable_bench = (ROOT / "bin" / "teacher_v35_unified_bench.exe").is_file()
    overlay_ready = portable_overlay or (ROOT / "results" / "universal_hexagon_overlay" / "universal_hexagon_overlay.exe").is_file()
    bench_ready = portable_bench or (ROOT / "results" / "teacher_hexagon_v35" / "teacher_v35_unified_bench.exe").is_file()
    need_compiler_strict = (
        (mode == "convert" and not bench_ready)
        or (mode == "overlay" and not overlay_ready)
    )
    prebuilt_covers_mode = (
        (mode == "overlay" and overlay_ready)
        or (mode == "convert" and bench_ready)
        or (mode == "full" and portable_overlay and portable_bench)
    )
    clang_path, clang_ver_auto = _discover_clang_info()
    clang_ver_str = ov.get("arm64_clang") if "arm64_clang" in ov else clang_ver_auto
    clang_tup = parse_version_tuple(clang_ver_str)
    min_clang, rec_clang = (17, 0, 0), (19, 0, 0)
    if not clang_tup:
        if "arm64_clang" not in ov and prebuilt_covers_mode:
            results.append(CheckResult(
                key="arm64_clang",
                label="Native ARM64 C++ Toolchain (llvm-mingw clang++)",
                status="ok",
                detected="prebuilt ARM64 binaries (bin/)",
                minimum="prebuilt bin/*.exe or Clang 17+",
                recommended="prebuilt bin/*.exe (Clang 19+ only for C++ edits)",
                detail="Prebuilt native ARM64 NEON + QNN binaries found; llvm-mingw clang++ is only needed if rebuilding C++ sources.",
            ))
        else:
            results.append(CheckResult(
                key="arm64_clang",
                label="Native ARM64 C++ Toolchain (llvm-mingw clang++)",
                status="error" if need_compiler_strict else "warn",
                detected="not found",
                minimum=f"Clang {fmt_ver(min_clang)} (ucrt-aarch64)",
                recommended=f"Clang {fmt_ver(rec_clang)}+ (llvm-mingw ucrt-aarch64)",
                detail="aarch64-w64-mingw32-clang++ not found (required to compile or rebuild native ARM64 NEON / QNN binaries).",
                remedy="Download llvm-mingw-*-ucrt-aarch64.zip and extract under tooling/native_toolchain/ (or add to PATH).",
                remedy_url=URL_LLVM_MINGW,
            ))
    elif version_lt(clang_tup, min_clang):
        results.append(CheckResult(
            key="arm64_clang",
            label="Native ARM64 C++ Toolchain (llvm-mingw clang++)",
            status="warn",
            detected=f"Clang {clang_ver_str}",
            minimum=fmt_ver(min_clang),
            recommended=fmt_ver(rec_clang),
            detail="Clang < 17 may lack full armv8.6-a+fp16+dotprod+i8mm NEON FP16 intrinsics or WinRT interop headers.",
            remedy="Upgrade llvm-mingw (ucrt-aarch64) from official GitHub releases.",
            remedy_url=URL_LLVM_MINGW,
        ))
    elif version_lt(clang_tup, rec_clang):
        results.append(CheckResult(
            key="arm64_clang",
            label="Native ARM64 C++ Toolchain (llvm-mingw clang++)",
            status="warn",
            detected=f"Clang {clang_ver_str}",
            minimum=fmt_ver(min_clang),
            recommended=fmt_ver(rec_clang),
            detail="Clang 19+ is recommended for optimal ARM64 FP16 NEON register allocation on Oryon.",
            remedy="Update llvm-mingw (ucrt-aarch64) from official GitHub releases.",
            remedy_url=URL_LLVM_MINGW,
        ))
    else:
        results.append(CheckResult(
            key="arm64_clang",
            label="Native ARM64 C++ Toolchain (llvm-mingw clang++)",
            status="ok",
            detected=f"Clang {clang_ver_str}",
            minimum=fmt_ver(min_clang),
            recommended=fmt_ver(rec_clang),
            detail=f"ARM64 llvm-mingw toolchain verified ({clang_path.name if clang_path else 'clang++'}).",
        ))

    if mode in ("full", "overlay"):
        cap_hdr = ROOT / "tooling" / "capture_headers" / "windows.graphics.capture.interop.h"
        has_cap_hdr = (
            (str(ov["wgc_headers"]).lower() == "true")
            if "wgc_headers" in ov
            else (
                cap_hdr.is_file()
                or (
                    clang_path is not None
                    and (
                        (clang_path.parent.parent / "include" / "windows.graphics.capture.interop.h").is_file()
                        or (clang_path.parent.parent / "aarch64-w64-mingw32" / "include" / "windows.graphics.capture.interop.h").is_file()
                    )
                )
            )
        )
        if not has_cap_hdr and (not overlay_ready or "wgc_headers" in ov):
            results.append(CheckResult(
                key="wgc_headers",
                label="Windows.Graphics.Capture Interop Headers",
                status="warn",
                detected="missing",
                minimum="windows.graphics.capture.interop.h",
                recommended="Windows 11 SDK 10.0.22621+ headers",
                detail="windows.graphics.capture.interop.h not found in tooling/capture_headers or toolchain include dir.",
                remedy="Install the Windows 11 SDK (or copy windows.graphics.capture.interop.h into tooling/capture_headers/).",
                remedy_url=URL_WINDOWS_SDK,
            ))

    # 8. Python Runtime & Core Scientific Packages
    py_ver_str = ov.get("python") if "python" in ov else platform.python_version()
    py_tup = parse_version_tuple(py_ver_str)
    min_py, rec_py = (3, 11, 0), (3, 12, 0)
    if version_lt(py_tup, min_py):
        results.append(CheckResult(
            key="python",
            label="Python Runtime",
            status="error",
            detected=str(py_ver_str),
            minimum=fmt_ver(min_py),
            recommended=fmt_ver(rec_py),
            detail="Python < 3.11 is unsupported by modern type syntax and NumPy/SciPy wheels.",
            remedy="Install Python 3.12+ for Windows.",
            remedy_url=URL_PYTHON,
        ))
    elif version_lt(py_tup, rec_py):
        results.append(CheckResult(
            key="python",
            label="Python Runtime",
            status="warn",
            detected=str(py_ver_str),
            minimum=fmt_ver(min_py),
            recommended=fmt_ver(rec_py),
            detail="Python 3.12+ is recommended for tested wheel compatibility.",
            remedy="Upgrade to Python 3.12+ for Windows.",
            remedy_url=URL_PYTHON,
        ))
    else:
        results.append(CheckResult(
            key="python",
            label="Python Runtime",
            status="ok",
            detected=str(py_ver_str),
            minimum=fmt_ver(min_py),
            recommended=fmt_ver(rec_py),
            detail="Python runtime version verified.",
        ))

    pkg_specs: list[tuple[str, str, tuple[int, ...], tuple[int, ...], bool, str]] = [
        ("numpy", "NumPy", (1, 26, 0), (2, 0, 0), mode in ("full", "convert"), URL_PYPI_NUMPY),
        ("Pillow", "Pillow (PIL)", (10, 0, 0), (10, 4, 0), mode in ("full", "convert"), URL_PYPI_PILLOW),
        ("scipy", "SciPy", (1, 11, 0), (1, 13, 0), False, URL_PYPI_SCIPY),
    ]
    if include_optional:
        pkg_specs.append(("onnxruntime-qnn", "ONNX Runtime QNN EP (optional nrprobe)", (2, 7, 0), (2, 7, 0), False, URL_PYPI_ORT_QNN))

    for dist_name, label, min_v, rec_v, required_now, url in pkg_specs:
        key = f"pkg_{dist_name.lower().replace('-', '_')}"
        if key in ov:
            v_str = ov[key]
        else:
            try:
                v_str = importlib_metadata.version(dist_name)
            except importlib_metadata.PackageNotFoundError:
                v_str = None
        vt = parse_version_tuple(v_str)
        if not vt:
            results.append(CheckResult(
                key=key,
                label=f"Python Package: {label}",
                status="error" if required_now else "warn",
                detected="not installed",
                minimum=fmt_ver(min_v),
                recommended=fmt_ver(rec_v),
                detail=f"Package '{dist_name}' is not installed in the active Python environment.",
                remedy=f"Run: python -m pip install -U {dist_name}",
                remedy_url=url,
            ))
        elif version_lt(vt, min_v):
            results.append(CheckResult(
                key=key,
                label=f"Python Package: {label}",
                status="error" if required_now else "warn",
                detected=str(v_str),
                minimum=fmt_ver(min_v),
                recommended=fmt_ver(rec_v),
                detail=f"Installed {dist_name} {v_str} is below minimum required {fmt_ver(min_v)}.",
                remedy=f"Run: python -m pip install -U {dist_name}",
                remedy_url=url,
            ))
        elif version_lt(vt, rec_v):
            results.append(CheckResult(
                key=key,
                label=f"Python Package: {label}",
                status="warn",
                detected=str(v_str),
                minimum=fmt_ver(min_v),
                recommended=fmt_ver(rec_v),
                detail=f"Installed {dist_name} {v_str} is older than recommended {fmt_ver(rec_v)}.",
                remedy=f"Run: python -m pip install -U {dist_name}",
                remedy_url=url,
            ))
        else:
            results.append(CheckResult(
                key=key,
                label=f"Python Package: {label}",
                status="ok",
                detected=str(v_str),
                minimum=fmt_ver(min_v),
                recommended=fmt_ver(rec_v),
                detail=f"{dist_name} {v_str} verified.",
            ))

    return results


def format_warnings(results: list[CheckResult], *, verbose: bool = False) -> str:
    """Format human-readable report; when verbose=False, prints only warnings/errors with remedy links."""
    lines: list[str] = []
    issues = [r for r in results if r.status != "ok"]
    if verbose:
        is_v73_hdr = any("V73" in r.label for r in results)
        hdr_arch = "Hexagon V73 — Snapdragon X Community Preview" if is_v73_hdr else "Hexagon V81"
        lines.append(f"=== HexEn (DLSS 5 {hdr_arch}) Dependency, Driver, & Runtime Audit ===")
        for r in results:
            tag = {"ok": "OK  ", "warn": "WARN", "error": "ERR "}.get(r.status, r.status.upper())
            lines.append(f"[{tag}] {r.label}: {r.detected} (min {r.minimum}, rec {r.recommended})")
            if r.status != "ok":
                lines.append(f"       Why   : {r.detail}")
                lines.append(f"       Remedy: {r.remedy}")
                if r.remedy_url:
                    lines.append(f"       Link  : {r.remedy_url}")
        if not issues:
            lines.append("All drivers, QAIRT runtime, toolchain, and Python dependencies meet SOTA requirements.")
        else:
            lines.append(f"Found {len(issues)} issue(s). See the remedies above.")
        return "\n".join(lines)

    if not issues:
        return ""
    for r in issues:
        tag = "ERROR" if r.status == "error" else "WARNING"
        lines.append(
            f"[dep-check] {tag}: {r.label} is '{r.detected}' (min {r.minimum}, recommended {r.recommended}).\n"
            f"            Detail: {r.detail}\n"
            f"            Remedy: {r.remedy}\n"
            f"            Link  : {r.remedy_url}"
        )
    return "\n".join(lines)


def warn_if_insufficient(
    *,
    mode: str = "full",
    qnn_sdk: str | Path | None = None,
    bundle_dir: str | Path | None = None,
    stream: Any = None,
    verbose: bool = False,
) -> list[CheckResult]:
    """Run dependency check and emit actionable warnings (with remedy links) to stderr when insufficient."""
    out = sys.stderr if stream is None else stream
    results = check_all_dependencies(mode=mode, qnn_sdk=qnn_sdk, bundle_dir=bundle_dir)
    msg = format_warnings(results, verbose=verbose)
    if msg:
        print(msg, file=out, flush=True)
    return results
