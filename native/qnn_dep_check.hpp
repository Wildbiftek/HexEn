#pragma once

// Lightweight Native Win32 Driver, OS, FastRPC ION, & QAIRT Runtime Version Checker.
// Runs once at startup in standalone native ARM64 executables (`universal_hexagon_overlay.exe`
// and `teacher_v35_unified_bench.exe`) so even direct `.exe` launches without Python emit
// actionable `[dep-check] WARNING` diagnostics with clickable remedy URLs when drivers or
// QAIRT runtime DLLs are outdated.

#include <windows.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#if __has_include("QnnInterface.h") && __has_include("HTP/QnnHtpDevice.h")
#include "QnnInterface.h"
#include "HTP/QnnHtpDevice.h"
#define HEXEN_HAS_QNN_HTP_DEVICE_API 1
#endif

namespace qnn_dep_check {

inline constexpr const char* kUrlQualcommDrivers = "https://softwarecenter.qualcomm.com/";
inline constexpr const char* kUrlQairtSdk = "https://www.qualcomm.com/developer/software/qualcomm-ai-runtime-sdk-qairt";
inline constexpr const char* kUrlWindowsArm64 = "https://www.microsoft.com/software-download/windows11";

using Ver4 = std::array<uint32_t, 4>;

inline bool parse_ver4(const std::string& s, Ver4& out) {
    out = {0, 0, 0, 0};
    size_t idx = 0;
    uint32_t acc = 0;
    bool in_num = false;
    bool any = false;
    for (char c : s) {
        if (c >= '0' && c <= '9') {
            acc = acc * 10u + uint32_t(c - '0');
            in_num = true;
            any = true;
        } else if (in_num) {
            if (idx < 4) out[idx++] = acc;
            acc = 0;
            in_num = false;
            if (idx >= 4) break;
        }
    }
    if (in_num && idx < 4) out[idx++] = acc;
    return any;
}

inline bool ver_lt(const Ver4& a, const Ver4& b) {
    for (size_t i = 0; i < 4; ++i) {
        if (a[i] != b[i]) return a[i] < b[i];
    }
    return false;
}

inline bool read_pe_file_version(const std::filesystem::path& p, Ver4& out, std::string& str_out) {
    const std::wstring ws = p.wstring();
    DWORD dummy = 0;
    const DWORD sz = GetFileVersionInfoSizeW(ws.c_str(), &dummy);
    if (!sz) return false;
    std::vector<uint8_t> buf(sz);
    if (!GetFileVersionInfoW(ws.c_str(), 0, sz, buf.data())) return false;
    VS_FIXEDFILEINFO* ffi = nullptr;
    UINT len = 0;
    if (!VerQueryValueW(buf.data(), L"\\", reinterpret_cast<LPVOID*>(&ffi), &len) || !ffi || len < sizeof(VS_FIXEDFILEINFO)) {
        return false;
    }
    out = {
        uint32_t(HIWORD(ffi->dwFileVersionMS)),
        uint32_t(LOWORD(ffi->dwFileVersionMS)),
        uint32_t(HIWORD(ffi->dwFileVersionLS)),
        uint32_t(LOWORD(ffi->dwFileVersionLS)),
    };
    char tmp[64]{};
    std::snprintf(tmp, sizeof(tmp), "%u.%u.%u.%u", out[0], out[1], out[2], out[3]);
    str_out = tmp;
    return true;
}

inline bool query_best_class_driver(const wchar_t* class_guid, const char* needle_lower,
                                    Ver4& best_ver, std::string& best_ver_str, std::string& best_desc) {
    std::wstring sub = L"SYSTEM\\CurrentControlSet\\Control\\Class\\";
    sub += class_guid;
    HKEY hk = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, sub.c_str(), 0, KEY_READ, &hk) != ERROR_SUCCESS) return false;
    bool found = false;
    best_ver = {0, 0, 0, 0};
    for (int i = 0; i < 32; ++i) {
        wchar_t idx_name[16]{};
        std::swprintf(idx_name, 16, L"%04d", i);
        HKEY sk = nullptr;
        if (RegOpenKeyExW(hk, idx_name, 0, KEY_READ, &sk) != ERROR_SUCCESS) continue;
        char desc[256]{};
        char ver[128]{};
        DWORD dsz = sizeof(desc) - 1, vsz = sizeof(ver) - 1, dtype = 0;
        const bool ok_d = (RegQueryValueExA(sk, "DriverDesc", nullptr, &dtype, reinterpret_cast<LPBYTE>(desc), &dsz) == ERROR_SUCCESS);
        const bool ok_v = (RegQueryValueExA(sk, "DriverVersion", nullptr, &dtype, reinterpret_cast<LPBYTE>(ver), &vsz) == ERROR_SUCCESS);
        RegCloseKey(sk);
        if (!ok_d || !ok_v) continue;
        std::string dl(desc);
        for (char& c : dl) {
            if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
        }
        if (needle_lower && needle_lower[0] && dl.find(needle_lower) == std::string::npos) continue;
        Ver4 parsed{};
        if (!parse_ver4(ver, parsed)) continue;
        if (!found || ver_lt(best_ver, parsed)) {
            found = true;
            best_ver = parsed;
            best_ver_str = ver;
            best_desc = desc;
        }
    }
    RegCloseKey(hk);
    return found;
}

// Detect installed Windows OS DriverStore Hexagon HTP architecture (81 for X2, 73 for X1, 0 if none).
inline uint32_t detect_driverstore_htp_arch() {
    namespace fs = std::filesystem;
    std::error_code ec;
    bool has_v81 = false;
    bool has_v73 = false;
    for (const wchar_t* root_p : {L"C:\\Windows\\System32\\DriverStore\\FileRepository",
                                  L"C:\\Windows\\Sysnative\\DriverStore\\FileRepository"}) {
        fs::path ds(root_p);
        if (!fs::is_directory(ds, ec)) continue;
        for (const auto& de : fs::directory_iterator(ds, ec)) {
            if (!de.is_directory(ec)) continue;
            const std::string nm = de.path().filename().string();
            if (nm.size() < 9) continue;
            std::string low = nm.substr(0, 9);
            for (char& c : low) if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
            if (low != "qcnspmcdm") continue;
            const fs::path htp = de.path() / "HTP";
            if (fs::is_regular_file(htp / "QnnHtpV81StubDrv.dll", ec)) has_v81 = true;
            if (fs::is_regular_file(htp / "QnnHtpV73StubDrv.dll", ec)) has_v73 = true;
        }
        if (has_v81 || has_v73) break;
    }
    if (has_v81) return 81u;
    if (has_v73) return 73u;
    return 0u;
}

struct HtpPlatformCaps {
    bool queried = false;
    uint32_t arch = 0;       // e.g. 81 (V81) or 73 (V73)
    uint32_t vtcm_mb = 0;    // on-chip VTCM size in MiB
    uint32_t soc_model = 0;
    bool dlbc_support = true;
    bool signed_pd = true;
};

#if defined(HEXEN_HAS_QNN_HTP_DEVICE_API)
inline HtpPlatformCaps query_htp_platform_caps(const QNN_INTERFACE_VER_TYPE& api) {
    HtpPlatformCaps caps{};
    if (!api.deviceGetPlatformInfo) return caps;
    const QnnDevice_PlatformInfo_t* pinfo = nullptr;
    if (api.deviceGetPlatformInfo(nullptr, &pinfo) != QNN_SUCCESS || !pinfo) return caps;
    if (pinfo->version == QNN_DEVICE_PLATFORM_INFO_VERSION_1 && pinfo->v1.hwDevices) {
        for (uint32_t i = 0; i < pinfo->v1.numHwDevices; ++i) {
            const auto& hw = pinfo->v1.hwDevices[i];
            if (hw.version != QNN_DEVICE_HARDWARE_DEVICE_INFO_VERSION_1 || !hw.v1.deviceInfoExtension) continue;
            const auto* ext = hw.v1.deviceInfoExtension;
            if (ext->devType == QNN_HTP_DEVICE_TYPE_ON_CHIP) {
                caps.queried = true;
                caps.arch = uint32_t(ext->onChipDevice.arch);
                caps.vtcm_mb = uint32_t(ext->onChipDevice.vtcmSize);
                caps.soc_model = ext->onChipDevice.socModel;
                caps.dlbc_support = ext->onChipDevice.dlbcSupport;
                caps.signed_pd = ext->onChipDevice.signedPdSupport;
                break;
            }
        }
    }
    if (api.deviceFreePlatformInfo) {
        api.deviceFreePlatformInfo(nullptr, pinfo);
    }
    return caps;
}
#endif

// Runtime selection belongs to the installation, never to a model or working directory.
inline std::filesystem::path find_qnn_sdk_dir() {
    namespace fs = std::filesystem;
    std::error_code ec;
    auto is_valid_sdk = [&](const fs::path& p) -> bool {
        return p.is_absolute() && fs::is_regular_file(p / "QnnHtp.dll", ec)
            && fs::is_regular_file(p / "QnnSystem.dll", ec);
    };
    auto scan_qairt_root = [&](const fs::path& qairt_root) -> fs::path {
        if (!fs::is_directory(qairt_root, ec)) return {};
        std::vector<fs::path> versions;
        for (const auto& de : fs::directory_iterator(qairt_root, ec)) {
            if (de.is_directory(ec)) versions.push_back(de.path());
        }
        std::sort(versions.begin(), versions.end(), [](const fs::path& a, const fs::path& b) {
            return a.filename().string() > b.filename().string();
        });
        for (const auto& vdir : versions) {
            fs::path cand = vdir / "lib" / "aarch64-windows-msvc";
            if (is_valid_sdk(cand)) return fs::absolute(cand, ec);
        }
        return {};
    };

    for (auto key : {L"QAIRT_SDK_ROOT", L"QNN_SDK_ROOT"}) {
        wchar_t env[32768];
        DWORD n = GetEnvironmentVariableW(key, env, std::size(env));
        if (!n || n >= std::size(env)) continue;
        const fs::path root(env);
        if (is_valid_sdk(root)) return root;
        const auto lib = root / "lib" / "aarch64-windows-msvc";
        if (is_valid_sdk(lib)) return lib;
    }
    // Recognize the portable bin/ and the two development executable layouts only.
    wchar_t image[32768];
    DWORD n = GetModuleFileNameW(nullptr, image, std::size(image));
    if (n && n < std::size(image)) {
        fs::path root = fs::path(image).parent_path();
        if (root.filename() == "bin") root = root.parent_path();
        else if (root.parent_path().filename() == "results" &&
                 (root.filename() == "teacher_hexagon_v35" || root.filename() == "universal_hexagon_overlay"))
            root = root.parent_path().parent_path();
        if (auto dir = scan_qairt_root(root / "qairt"); !dir.empty()) return dir;
        if (auto dir = scan_qairt_root(root / "tooling" / "sdk" / "qairt"); !dir.empty()) return dir;
    }
    // 4. Standard Qualcomm Windows SDK install roots
    for (const char* std_root : {"C:\\Qualcomm\\AIStack\\QAIRT", "C:\\Program Files\\Qualcomm\\AIStack\\QAIRT"}) {
        fs::path found = scan_qairt_root(fs::path(std_root));
        if (!found.empty()) return found;
    }

    throw std::runtime_error("QAIRT runtime missing. Set QAIRT_SDK_ROOT to an absolute SDK path.");
}

inline const std::filesystem::path& resolve_qnn_sdk_dir() {
    static const auto sdk = std::filesystem::canonical(find_qnn_sdk_dir());
    return sdk;
}

// QNN also late-loads sibling libraries. Pin exactly one SDK directory for the
// process lifetime and exclude the app directory, cwd and PATH from those loads.
inline HMODULE load_runtime(const std::filesystem::path& dir, const wchar_t* name) {
    namespace fs = std::filesystem;
    if (!dir.is_absolute()) throw std::runtime_error("Expected an absolute QAIRT runtime path");
    const auto sdk = fs::canonical(dir);
    static const auto pinned = [&] {
        if (!SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32 | LOAD_LIBRARY_SEARCH_USER_DIRS)
            || !AddDllDirectory(sdk.c_str()))
            throw std::runtime_error("Could not restrict QAIRT DLL search");
        return sdk;
    }();
    if (sdk != pinned) throw std::runtime_error("Cannot change QAIRT runtime in a running process");
    const auto path = fs::canonical(sdk / name);
    if (path.parent_path() != sdk) throw std::runtime_error("QAIRT DLL outside selected SDK");
    return LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
}

inline void audit_runtime_once(const std::filesystem::path& qnn_htp_dll, bool zero_copy_ion_active, bool quiet = false) {
    if (quiet) return;
    static bool s_checked = false;
    if (s_checked) return;
    s_checked = true;

    // 1. Un-shimmed Windows 11 build via ntdll!RtlGetVersion
    if (HMODULE ntdll = GetModuleHandleW(L"ntdll.dll")) {
        using RtlGetVersionFn = LONG(WINAPI*)(PRTL_OSVERSIONINFOW);
        if (auto fn = reinterpret_cast<RtlGetVersionFn>(GetProcAddress(ntdll, "RtlGetVersion"))) {
            RTL_OSVERSIONINFOW osvi{};
            osvi.dwOSVersionInfoSize = sizeof(osvi);
            if (fn(&osvi) == 0 && osvi.dwBuildNumber < 22621) {
                std::fprintf(stderr,
                             "[dep-check] WARNING: Windows build %lu.%lu.%lu is below required 10.0.22621 (26100+ recommended for WGC & Hexagon V81).\n"
                             "            Remedy: Upgrade Windows 11 ARM64 -> %s\n",
                             osvi.dwMajorVersion, osvi.dwMinorVersion, osvi.dwBuildNumber, kUrlWindowsArm64);
            }
        }
    }

    // 2. QAIRT QnnHtp.dll runtime version (rec >= 2.53.0.0)
    Ver4 qnn_v{};
    std::string qnn_s;
    if (read_pe_file_version(qnn_htp_dll, qnn_v, qnn_s)) {
        if (ver_lt(qnn_v, Ver4{2, 53, 0, 0})) {
            std::fprintf(stderr,
                         "[dep-check] WARNING: QAIRT QnnHtp.dll version %s is older than recommended 2.53.0+ (HMX_TIMEOUT_INTERVAL_US & latest V81 fixes).\n"
                         "            Remedy: Upgrade Qualcomm AI Runtime SDK -> %s\n",
                         qnn_s.c_str(), kUrlQairtSdk);
        }
    }

    // 3. Qualcomm Hexagon NPU Driver (V81 rec >= 30.0.230.10000; V73 Community Preview min >= 30.0.140.0)
    const uint32_t ds_arch = detect_driverstore_htp_arch();
    Ver4 npu_v{};
    std::string npu_s, npu_desc;
    if (query_best_class_driver(L"{f01a9d53-3ff6-48d2-9f97-c8a7004be10c}", "hexagon", npu_v, npu_s, npu_desc)) {
        if (ds_arch == 73u) {
            std::fprintf(stderr,
                         "[dep-check] INFO: Snapdragon X / Hexagon V73 Community Preview detected (driver %s, %s).\n",
                         npu_s.c_str(), npu_desc.c_str());
            if (ver_lt(npu_v, Ver4{30, 0, 140, 0})) {
                std::fprintf(stderr,
                             "[dep-check] WARNING: Hexagon V73 NPU driver %s is older than recommended 30.0.140.0+.\n"
                             "            Remedy: Update Qualcomm Hexagon NPU driver -> %s\n",
                             npu_s.c_str(), kUrlQualcommDrivers);
            }
        } else if (ver_lt(npu_v, Ver4{30, 0, 230, 10000})) {
            std::fprintf(stderr,
                         "[dep-check] WARNING: Hexagon NPU driver %s (%s) is older than recommended 30.0.230.10000+ (sustained V81 HMX burst clocks).\n"
                         "            Remedy: Update Qualcomm Hexagon NPU driver -> %s\n",
                         npu_s.c_str(), npu_desc.c_str(), kUrlQualcommDrivers);
        }
    }

    // 4. Qualcomm Adreno Display / WDDM Driver (rec >= 32.0.181.0)
    Ver4 gpu_v{};
    std::string gpu_s, gpu_desc;
    if (query_best_class_driver(L"{4d36e968-e325-11ce-bfc1-08002be10318}", "adreno", gpu_v, gpu_s, gpu_desc)) {
        if (ver_lt(gpu_v, Ver4{32, 0, 181, 0})) {
            std::fprintf(stderr,
                         "[dep-check] WARNING: Adreno display driver %s (%s) is older than recommended 32.0.181.0+ (DirectComposition & WGC latency).\n"
                         "            Remedy: Update Qualcomm Adreno Windows Graphics Driver -> %s\n",
                         gpu_s.c_str(), gpu_desc.c_str(), kUrlQualcommDrivers);
        }
    }

    // 5. Zero-Copy FastRPC ION active check
    if (!zero_copy_ion_active) {
        std::fprintf(stderr,
                     "[dep-check] WARNING: FastRPC zero-copy ION shared memory (libcdsprpc.dll) unavailable; fell back to RAW buffer copy.\n"
                     "            Remedy: Reinstall/update Qualcomm Hexagon NPU / CDSP driver -> %s\n",
                     kUrlQualcommDrivers);
    }
    std::fflush(stderr);
}

} // namespace qnn_dep_check
