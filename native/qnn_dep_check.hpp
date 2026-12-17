#pragma once

// Lightweight Native Win32 Driver, OS, FastRPC ION, & QAIRT Runtime Version Checker.
// Runs once at startup in standalone native ARM64 executables (`universal_hexagon_overlay.exe`
// and `teacher_v35_unified_bench.exe`) so even direct `.exe` launches without Python emit
// actionable `[dep-check] WARNING` diagnostics with clickable remedy URLs when drivers or
// QAIRT runtime DLLs are outdated.

#include <windows.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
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
inline constexpr const char* kUrlGitHubIssues = "https://github.com/Wildbiftek/HexEn/issues";

inline std::string to_lower_copy(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
    }
    return s;
}

inline std::string trim_copy(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

// Recognize 1st-gen Snapdragon X (X1 Elite / X1 Plus / 8-core X1-26-100 -> Hexagon V73)
// vs 2nd-gen Snapdragon X2 (X2E / X2P -> Hexagon V81) from Windows ProcessorNameString.
inline bool is_snapdragon_x_v73_cpu_name(const std::string& cpu_name) {
    const std::string low = to_lower_copy(cpu_name);
    if (low.empty()) return false;
    if (low.find("x2") != std::string::npos) return false;
    if (low.find("x1e") != std::string::npos ||
        low.find("x1p") != std::string::npos ||
        low.find("x1-") != std::string::npos ||
        low.find("x126") != std::string::npos) {
        return true;
    }
    if (low.find("snapdragon") != std::string::npos) {
        if (low.find(" x elite") != std::string::npos ||
            low.find(" x plus") != std::string::npos ||
            low.find(" xplus") != std::string::npos ||
            low.find(" x ") != std::string::npos ||
            (low.size() >= 2 && low.compare(low.size() - 2, 2, " x") == 0)) {
            return true;
        }
    }
    return false;
}

inline std::string query_cpu_brand_string() {
    HKEY hk = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0",
                      0, KEY_READ, &hk) != ERROR_SUCCESS) {
        return {};
    }
    char buf[256]{};
    DWORD sz = sizeof(buf) - 1;
    DWORD dtype = 0;
    const bool ok = (RegQueryValueExA(hk, "ProcessorNameString", nullptr, &dtype,
                                      reinterpret_cast<LPBYTE>(buf), &sz) == ERROR_SUCCESS);
    RegCloseKey(hk);
    return ok ? trim_copy(std::string(buf)) : std::string{};
}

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

// Effective host HTP architecture: DriverStore stub first, then Snapdragon X1 CPU-brand fallback
// so a Snapdragon X laptop with a missing/uninstalled NPU driver still diagnoses as V73 (not V81).
inline uint32_t detect_effective_host_htp_arch() {
    const uint32_t ds = detect_driverstore_htp_arch();
    if (ds > 0u) return ds;
    if (is_snapdragon_x_v73_cpu_name(query_cpu_brand_string())) return 73u;
    return 0u;
}

// Strip local user-profile path segments and personal account/computer names before sharing telemetry.
inline std::string sanitize_for_community(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    auto is_sep = [](char c) { return c == '\\' || c == '/'; };
    auto is_stop = [](char c) {
        return c == '\\' || c == '/' || c == ' ' || c == '\t' || c == '\r' || c == '\n' ||
               c == '"' || c == '\'' || c == ')' || c == ']' || c == ',' || c == ';';
    };
    size_t i = 0;
    while (i < raw.size()) {
        // Match <Drive>:\Users\<name> or <Drive>:/Users/<name>
        if (i + 8 < raw.size() && std::isalpha(static_cast<unsigned char>(raw[i])) && raw[i + 1] == ':' &&
            is_sep(raw[i + 2])) {
            const std::string sub = to_lower_copy(raw.substr(i + 3, 6));
            if (sub == "users\\" || sub == "users/") {
                size_t j = i + 9;
                while (j < raw.size() && !is_stop(raw[j])) ++j;
                out += "<USER_HOME>";
                i = j;
                continue;
            }
        }
        // Match /Users/<name>
        if (i + 7 < raw.size() && raw[i] == '/') {
            const std::string sub = to_lower_copy(raw.substr(i + 1, 6));
            if (sub == "users/") {
                size_t j = i + 7;
                while (j < raw.size() && !is_stop(raw[j])) ++j;
                out += "<USER_HOME>";
                i = j;
                continue;
            }
        }
        out.push_back(raw[i++]);
    }
    auto replace_env_token = [&](const char* env_key, const char* placeholder) {
        const char* val = std::getenv(env_key);
        if (!val) return;
        std::string needle = trim_copy(val);
        if (needle.size() < 3) return;
        const std::string low_n = to_lower_copy(needle);
        static const char* kGeneric[] = {
            "user", "admin", "administrator", "arm64", "windows", "system",
            "snapdragon", "hexagon", "qualcomm", "desktop", "laptop", "hexen"
        };
        for (const char* g : kGeneric) {
            if (low_n == g) return;
        }
        std::string low_out = to_lower_copy(out);
        size_t pos = 0;
        while ((pos = low_out.find(low_n, pos)) != std::string::npos) {
            out.replace(pos, needle.size(), placeholder);
            low_out.replace(pos, needle.size(), placeholder);
            pos += std::strlen(placeholder);
        }
    };
    replace_env_token("USERNAME", "<USER>");
    replace_env_token("COMPUTERNAME", "<HOST>");
    return out;
}

inline std::string json_escape_str(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20u) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", unsigned(c));
                    out += buf;
                } else {
                    out.push_back(char(c));
                }
        }
    }
    return out;
}

struct ErrorDiagnosis {
    std::string category;
    std::string summary;
    std::string remedy;
};

inline ErrorDiagnosis classify_hexen_error(const std::string& stage,
                                           const std::string& raw_err,
                                           uint32_t host_arch,
                                           const std::string& bundle_arch = "") {
    const std::string low = to_lower_copy(stage + " " + raw_err);
    const std::string ba = to_lower_copy(bundle_arch);
    const bool is_v73 = (host_arch == 73u);
    const char* arch_str = is_v73 ? "V73" : "V81";

    if (low.find("architecture mismatch") != std::string::npos ||
        (ba == "v81" && host_arch == 73u) || (ba == "v73" && host_arch == 81u)) {
        return {
            "arch_mismatch",
            is_v73
                ? "Compiled model targets Hexagon V81 (Snapdragon X2), but this PC uses Snapdragon X (Hexagon V73)."
                : "Compiled model targets Hexagon V73 (Snapdragon X), but this PC uses Snapdragon X2 (Hexagon V81).",
            "Re-import your local nvngx_dlssnr.dll on this PC (Onboard-DLSS5.cmd or Tray -> Import weights...) to compile a native " +
                std::string(arch_str) + " context.bin.",
        };
    }
    if (low.find("qnn=14001") != std::string::npos || low.find("0x36b1") != std::string::npos ||
        low.find("skel") != std::string::npos || low.find("libqnnhtp") != std::string::npos ||
        low.find("transport") != std::string::npos) {
        return {
            "qnn_skel_catalog",
            "QAIRT Hexagon " + std::string(arch_str) + " skeleton/stub mismatch or unsigned Windows catalog rejected.",
            "Update Qualcomm Hexagon NPU driver (Windows Update / OEM / Software Center) and verify full QAIRT 2.53+ (lib/hexagon-" +
                std::string(is_v73 ? "v73" : "v81") + "/unsigned). Run Check-System.cmd --live --forum.",
        };
    }
    if (low.find("qairt runtime missing") != std::string::npos ||
        low.find("failed to load qnnhtp") != std::string::npos ||
        low.find("failed to load qnnsystem") != std::string::npos ||
        low.find("qnnhtpprepare") != std::string::npos) {
        return {
            "qairt_sdk_missing",
            "Qualcomm AI Runtime SDK (QAIRT) libraries are missing or QAIRT_SDK_ROOT is not set.",
            std::string("Install QAIRT 2.53.0+ from ") + kUrlQairtSdk + " and set QAIRT_SDK_ROOT.",
        };
    }
    if (low.find("devicecreate") != std::string::npos || low.find("backendcreate") != std::string::npos ||
        low.find("qnn=1002") != std::string::npos || low.find("opensessionforpriority") != std::string::npos ||
        low.find("0x80000406") != std::string::npos || low.find("0xc0000005") != std::string::npos) {
        return {
            "qnn_device_open",
            "Hexagon " + std::string(arch_str) + " NPU device session failed to open (driver, catalog, or restricted session).",
            "Run Check-System.cmd --live --forum from a normal terminal on the unlocked desktop and update the Qualcomm NPU driver.",
        };
    }
    if (low.find("vtcm") != std::string::npos || low.find("qnn=1005") != std::string::npos ||
        low.find("graphfinalize") != std::string::npos || low.find("graphcreate") != std::string::npos) {
        return {
            "qnn_vtcm_resource",
            "Hexagon " + std::string(arch_str) + " graph compilation or VTCM memory allocation failed.",
            is_v73
                ? "Retry onboarding with a 4 MiB VTCM budget: python -m scripts.onboard_dlss5 --vtcm-mb 4 --profile fast"
                : "Update QAIRT to 2.53.0+ and retry onboarding.",
        };
    }
    if (low.find("contextcreatefrombinary") != std::string::npos ||
        low.find("systemcontextgetbinaryinfo") != std::string::npos) {
        return {
            "qnn_context_binary",
            "Compiled context.bin is incompatible with this Hexagon " + std::string(arch_str) + " driver or QAIRT version.",
            "Re-run Onboard-DLSS5.cmd on this PC to recompile context.bin for the installed QAIRT SDK and NPU.",
        };
    }
    if (low.find("0x80070005") != std::string::npos || low.find("wgc") != std::string::npos ||
        low.find("desktopdup") != std::string::npos || low.find("swapchain") != std::string::npos ||
        low.find("dcomp") != std::string::npos || low.find("present1") != std::string::npos) {
        return {
            "capture_or_display",
            "Screen capture or DirectComposition overlay failed (exclusive fullscreen or capture permission).",
            "Switch the game to Borderless Windowed mode on the unlocked desktop and check Windows capture privacy settings.",
        };
    }
    return {
        "general_runtime",
        raw_err.empty() ? "HexEn diagnostic snapshot." : sanitize_for_community(raw_err).substr(0, 140),
        "Run Check-System.cmd --live --forum and paste the card below into GitHub Issues or forums.",
    };
}

inline bool copy_utf8_to_clipboard(HWND owner, const std::string& utf8_text) {
    if (utf8_text.empty()) return false;
    const int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8_text.c_str(), int(utf8_text.size()), nullptr, 0);
    if (wlen <= 0) return false;
    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    if (!u32) u32 = LoadLibraryW(L"user32.dll");
    if (!u32) return false;
    using OpenFn = BOOL(WINAPI*)(HWND);
    using EmptyFn = BOOL(WINAPI*)();
    using SetFn = HANDLE(WINAPI*)(UINT, HANDLE);
    using CloseFn = BOOL(WINAPI*)();
    auto fn_open = reinterpret_cast<OpenFn>(GetProcAddress(u32, "OpenClipboard"));
    auto fn_empty = reinterpret_cast<EmptyFn>(GetProcAddress(u32, "EmptyClipboard"));
    auto fn_set = reinterpret_cast<SetFn>(GetProcAddress(u32, "SetClipboardData"));
    auto fn_close = reinterpret_cast<CloseFn>(GetProcAddress(u32, "CloseClipboard"));
    if (!fn_open || !fn_empty || !fn_set || !fn_close) return false;

    HGLOBAL hmem = GlobalAlloc(GMEM_MOVEABLE, size_t(wlen + 1) * sizeof(wchar_t));
    if (!hmem) return false;
    auto* dst = static_cast<wchar_t*>(GlobalLock(hmem));
    if (!dst) {
        GlobalFree(hmem);
        return false;
    }
    MultiByteToWideChar(CP_UTF8, 0, utf8_text.c_str(), int(utf8_text.size()), dst, wlen);
    dst[wlen] = L'\0';
    GlobalUnlock(hmem);

    if (!fn_open(owner)) {
        GlobalFree(hmem);
        return false;
    }
    fn_empty();
    if (!fn_set(CF_UNICODETEXT, hmem)) {
        fn_close();
        GlobalFree(hmem);
        return false;
    }
    fn_close();
    return true;
}

struct DiagnosticContext {
    std::string stage = "status";
    std::string error_text;
    std::string bundle_name;
    std::string bundle_preset;
    std::string bundle_arch;
    std::string perf_summary;
    uint32_t runtime_htp_arch = 0;
    bool has_live_caps = false;
    uint32_t caps_arch = 0;
    uint32_t caps_vtcm_mb = 0;
    bool caps_dlbc = false;
    uint32_t caps_soc_model = 0;
    bool zero_copy_ion_known = false;
    bool zero_copy_ion_active = false;
};

struct HostTelemetrySnapshot {
    std::string utc_iso;
    std::string cpu_brand;
    uint32_t logical_cpus = 0;
    bool native_arm64 = false;
    std::string windows_ver;
    uint32_t ds_htp_arch = 0;
    uint32_t eff_htp_arch = 0;
    std::string npu_driver_ver;
    std::string stub_ver;
    bool has_ion_dll = false;
    std::string gpu_driver_ver;
    std::string qairt_ver;
    bool has_matching_skel_cat = false;
    bool adsp_env_set = false;
};

inline std::filesystem::path find_qnn_sdk_dir();

inline HostTelemetrySnapshot collect_host_telemetry_snapshot(uint32_t arch_hint = 0u) {
    namespace fs = std::filesystem;
    HostTelemetrySnapshot s{};

    // UTC timestamp
    std::time_t now_t = std::time(nullptr);
    std::tm gmt{};
    gmtime_s(&gmt, &now_t);
    char tbuf[32]{};
    std::snprintf(tbuf, sizeof(tbuf), "%04d-%02d-%02dT%02d:%02dZ",
                  gmt.tm_year + 1900, gmt.tm_mon + 1, gmt.tm_mday, gmt.tm_hour, gmt.tm_min);
    s.utc_iso = tbuf;

    s.cpu_brand = sanitize_for_community(query_cpu_brand_string());
    if (s.cpu_brand.empty()) s.cpu_brand = "unknown";
    s.logical_cpus = std::thread::hardware_concurrency();

    // Native ARM64 check via IsWow64Process2
    if (HMODULE k32 = GetModuleHandleW(L"kernel32.dll")) {
        using Wow2Fn = BOOL(WINAPI*)(HANDLE, USHORT*, USHORT*);
        if (auto fn = reinterpret_cast<Wow2Fn>(GetProcAddress(k32, "IsWow64Process2"))) {
            USHORT proc_m = 0, nat_m = 0;
            if (fn(GetCurrentProcess(), &proc_m, &nat_m)) {
                s.native_arm64 = (nat_m == 0xAA64u);
            }
        }
    }

    // Un-shimmed Windows build via RtlGetVersion
    if (HMODULE ntdll = GetModuleHandleW(L"ntdll.dll")) {
        using RtlGetVersionFn = LONG(WINAPI*)(PRTL_OSVERSIONINFOW);
        if (auto fn = reinterpret_cast<RtlGetVersionFn>(GetProcAddress(ntdll, "RtlGetVersion"))) {
            RTL_OSVERSIONINFOW osvi{};
            osvi.dwOSVersionInfoSize = sizeof(osvi);
            if (fn(&osvi) == 0) {
                char vbuf[48]{};
                std::snprintf(vbuf, sizeof(vbuf), "%lu.%lu.%lu",
                              osvi.dwMajorVersion, osvi.dwMinorVersion, osvi.dwBuildNumber);
                s.windows_ver = vbuf;
            }
        }
    }
    if (s.windows_ver.empty()) s.windows_ver = "unknown";

    s.ds_htp_arch = detect_driverstore_htp_arch();
    s.eff_htp_arch = arch_hint > 0u ? arch_hint : detect_effective_host_htp_arch();

    // NPU & Adreno drivers
    Ver4 v{};
    std::string desc;
    if (!query_best_class_driver(L"{f01a9d53-3ff6-48d2-9f97-c8a7004be10c}", "hexagon", v, s.npu_driver_ver, desc)) {
        query_best_class_driver(L"{f01a9d53-3ff6-48d2-9f97-c8a7004be10c}", "qualcomm", v, s.npu_driver_ver, desc);
    }
    if (s.npu_driver_ver.empty()) s.npu_driver_ver = "none";

    if (!query_best_class_driver(L"{4d36e968-e325-11ce-bfc1-08002be10318}", "adreno", v, s.gpu_driver_ver, desc)) {
        query_best_class_driver(L"{4d36e968-e325-11ce-bfc1-08002be10318}", "qualcomm", v, s.gpu_driver_ver, desc);
    }
    if (s.gpu_driver_ver.empty()) s.gpu_driver_ver = "none";

    // DriverStore stub version & libcdsprpc.dll
    std::error_code ec;
    const wchar_t* want_stub = (s.eff_htp_arch == 73u) ? L"QnnHtpV73StubDrv.dll" : L"QnnHtpV81StubDrv.dll";
    Ver4 best_stub{};
    bool found_stub = false;
    for (const wchar_t* root_p : {L"C:\\Windows\\System32\\DriverStore\\FileRepository",
                                  L"C:\\Windows\\Sysnative\\DriverStore\\FileRepository"}) {
        fs::path ds(root_p);
        if (!fs::is_directory(ds, ec)) continue;
        for (const auto& de : fs::directory_iterator(ds, ec)) {
            if (!de.is_directory(ec)) continue;
            const std::string low = to_lower_copy(de.path().filename().string());
            if (low.rfind("qcnspmcdm", 0) != 0) continue;
            if (fs::is_regular_file(de.path() / "libcdsprpc.dll", ec)) s.has_ion_dll = true;
            const fs::path sp = de.path() / "HTP" / want_stub;
            if (fs::is_regular_file(sp, ec)) {
                Ver4 sv{};
                std::string ss;
                if (read_pe_file_version(sp, sv, ss) && (!found_stub || ver_lt(best_stub, sv))) {
                    found_stub = true;
                    best_stub = sv;
                    s.stub_ver = ss;
                }
            }
        }
        if (found_stub || s.has_ion_dll) break;
    }
    if (s.stub_ver.empty()) s.stub_ver = "none";

    // QAIRT SDK version + matching V73/V81 unsigned skel & .cat
    s.adsp_env_set = (GetEnvironmentVariableW(L"ADSP_LIBRARY_PATH", nullptr, 0) > 0);
    try {
        const fs::path sdk_lib = find_qnn_sdk_dir();
        const fs::path sdk_base = (to_lower_copy(sdk_lib.filename().string()) == "aarch64-windows-msvc")
            ? sdk_lib.parent_path().parent_path() : sdk_lib;
        const std::string bname = sdk_base.filename().string();
        if (!bname.empty() && std::isdigit(static_cast<unsigned char>(bname[0]))) {
            s.qairt_ver = bname;
        } else {
            Ver4 qv{};
            read_pe_file_version(sdk_lib / "QnnHtp.dll", qv, s.qairt_ver);
        }
        const bool is_v73 = (s.eff_htp_arch == 73u);
        const fs::path udir = sdk_lib.parent_path() / (is_v73 ? "hexagon-v73" : "hexagon-v81") / "unsigned";
        const wchar_t* skel = is_v73 ? L"libQnnHtpV73Skel.so" : L"libQnnHtpV81Skel.so";
        const wchar_t* cat = is_v73 ? L"libqnnhtpv73.cat" : L"libqnnhtpv81.cat";
        s.has_matching_skel_cat = fs::is_regular_file(udir / skel, ec) && fs::is_regular_file(udir / cat, ec);
    } catch (...) {
        s.qairt_ver = "missing";
    }
    if (s.qairt_ver.empty()) s.qairt_ver = "unknown";
    return s;
}

inline std::string format_succinct_forum_card(const HostTelemetrySnapshot& snap,
                                              const DiagnosticContext& ctx) {
    const uint32_t arch = ctx.runtime_htp_arch > 0u ? ctx.runtime_htp_arch
                        : (ctx.has_live_caps && ctx.caps_arch > 0u ? ctx.caps_arch : snap.eff_htp_arch);
    const bool is_v73 = (arch == 73u);
    const std::string arch_desc = is_v73
        ? "Hexagon V73 (Snapdragon X Preview)"
        : (arch == 81u ? "Hexagon V81 (Snapdragon X2)" : (arch > 0u ? ("Hexagon V" + std::to_string(arch)) : "unknown"));
    const std::string ds_tag = snap.ds_htp_arch == 73u ? "v73" : (snap.ds_htp_arch == 81u ? "v81" : "none");
    const bool has_err = !ctx.error_text.empty();
    const ErrorDiagnosis diag = has_err
        ? classify_hexen_error(ctx.stage, ctx.error_text, arch, ctx.bundle_arch)
        : ErrorDiagnosis{"ok", "No error reported", ""};

    std::ostringstream oss;
    oss << "```text\n";
    oss << "HexEn Diagnostic | " << snap.utc_iso << " | " << sanitize_for_community(ctx.stage)
        << (has_err ? (" [" + diag.category + "]") : " [OK]") << "\n";
    oss << "SoC / CPU : " << snap.cpu_brand << " (" << (snap.native_arm64 ? "ARM64" : "non-ARM64")
        << ", " << snap.logical_cpus << " threads)\n";
    oss << "HTP Arch  : " << arch_desc << " [ds=" << ds_tag;
    if (ctx.has_live_caps) {
        oss << ", caps=v" << ctx.caps_arch << ", vtcm=" << ctx.caps_vtcm_mb
            << "MB, dlbc=" << (ctx.caps_dlbc ? 1 : 0);
    }
    oss << "]\n";
    oss << "OS        : Windows " << snap.windows_ver << (snap.native_arm64 ? " (ARM64)" : "") << "\n";
    oss << "Drivers   : NPU " << snap.npu_driver_ver << " (stub " << snap.stub_ver
        << ", ION=" << (ctx.zero_copy_ion_known ? (ctx.zero_copy_ion_active ? "active" : "raw")
                                                : (snap.has_ion_dll ? "ok" : "missing"))
        << ") | Adreno " << snap.gpu_driver_ver << "\n";
    oss << "QAIRT SDK : " << snap.qairt_ver << " (" << (is_v73 ? "V73" : "V81")
        << " skel+cat=" << (snap.has_matching_skel_cat ? "ok" : "missing")
        << ", adsp_env=" << (snap.adsp_env_set ? "set" : "auto") << ")\n";
    if (!ctx.bundle_name.empty()) {
        oss << "Model     : " << sanitize_for_community(ctx.bundle_name);
        if (!ctx.bundle_preset.empty() || !ctx.bundle_arch.empty()) {
            oss << " (";
            if (!ctx.bundle_preset.empty()) oss << sanitize_for_community(ctx.bundle_preset);
            if (!ctx.bundle_preset.empty() && !ctx.bundle_arch.empty()) oss << ", ";
            if (!ctx.bundle_arch.empty()) oss << "target=" << sanitize_for_community(ctx.bundle_arch);
            oss << ")";
        }
        oss << "\n";
    }
    if (!ctx.perf_summary.empty()) {
        oss << "Runtime   : " << sanitize_for_community(ctx.perf_summary) << "\n";
    }
    if (has_err) {
        std::string clean_err = sanitize_for_community(ctx.error_text);
        for (char& c : clean_err) if (c == '\r' || c == '\n') c = ' ';
        if (clean_err.size() > 160) clean_err = clean_err.substr(0, 157) + "...";
        oss << "Error     : " << clean_err << "\n";
        oss << "Summary   : " << sanitize_for_community(diag.summary) << "\n";
        oss << "Remedy    : " << sanitize_for_community(diag.remedy) << "\n";
    }
    oss << "Report to : " << kUrlGitHubIssues << "\n";
    oss << "```\n";
    return oss.str();
}

inline std::string write_community_diagnostic_files(const std::filesystem::path& root_dir,
                                                    const DiagnosticContext& ctx,
                                                    std::filesystem::path* out_md_path = nullptr,
                                                    const std::filesystem::path& explicit_md_path = {}) {
    const uint32_t hint = ctx.runtime_htp_arch > 0u ? ctx.runtime_htp_arch : ctx.caps_arch;
    const HostTelemetrySnapshot snap = collect_host_telemetry_snapshot(hint);
    const std::string card = format_succinct_forum_card(snap, ctx);
    const uint32_t arch = hint > 0u ? hint : snap.eff_htp_arch;
    const bool has_err = !ctx.error_text.empty();
    const ErrorDiagnosis diag = has_err
        ? classify_hexen_error(ctx.stage, ctx.error_text, arch, ctx.bundle_arch)
        : ErrorDiagnosis{"ok", "No error reported", ""};

    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path diag_dir = root_dir.empty() ? (fs::path("results") / "diagnostics")
                                               : (root_dir / "results" / "diagnostics");
    const fs::path md_path = explicit_md_path.empty() ? (diag_dir / "hexen_community_report.md") : explicit_md_path;
    const fs::path json_path = md_path.parent_path() / (md_path.stem().string() + ".json");
    if (md_path.has_parent_path()) fs::create_directories(md_path.parent_path(), ec);
    {
        std::ofstream mf(md_path, std::ios::binary | std::ios::trunc);
        if (mf) {
            mf << "# HexEn Community Diagnostic Card (Sanitized — Zero Personal Paths)\n\n" << card;
        }
    }
    {
        std::ofstream jf(json_path, std::ios::binary | std::ios::trunc);
        if (jf) {
            jf << "{\n"
               << "  \"schema\": \"hexen_community_report_v1\",\n"
               << "  \"utc_iso\": \"" << json_escape_str(snap.utc_iso) << "\",\n"
               << "  \"stage\": \"" << json_escape_str(sanitize_for_community(ctx.stage)) << "\",\n"
               << "  \"detected_htp_arch\": \"" << (arch == 73u ? "v73" : (arch == 81u ? "v81" : "unknown")) << "\",\n"
               << "  \"community_preview\": " << (arch == 73u ? "true" : "false") << ",\n"
               << "  \"soc\": {\n"
               << "    \"cpu_name\": \"" << json_escape_str(snap.cpu_brand) << "\",\n"
               << "    \"logical_cpus\": " << snap.logical_cpus << ",\n"
               << "    \"native_arm64\": " << (snap.native_arm64 ? "true" : "false") << ",\n"
               << "    \"windows_os\": \"" << json_escape_str(snap.windows_ver) << "\"\n"
               << "  },\n"
               << "  \"drivers\": {\n"
               << "    \"npu\": \"" << json_escape_str(snap.npu_driver_ver) << "\",\n"
               << "    \"stub\": \"" << json_escape_str(snap.stub_ver) << "\",\n"
               << "    \"ion_dll\": " << (snap.has_ion_dll ? "true" : "false") << ",\n"
               << "    \"adreno\": \"" << json_escape_str(snap.gpu_driver_ver) << "\"\n"
               << "  },\n"
               << "  \"qairt\": {\n"
               << "    \"version\": \"" << json_escape_str(snap.qairt_ver) << "\",\n"
               << "    \"matching_skel_cat\": " << (snap.has_matching_skel_cat ? "true" : "false") << ",\n"
               << "    \"adsp_env_set\": " << (snap.adsp_env_set ? "true" : "false") << "\n"
               << "  },\n"
               << "  \"failure\": {\n"
               << "    \"has_error\": " << (has_err ? "true" : "false") << ",\n"
               << "    \"category\": \"" << json_escape_str(diag.category) << "\",\n"
               << "    \"error\": \"" << json_escape_str(sanitize_for_community(ctx.error_text)) << "\",\n"
               << "    \"summary\": \"" << json_escape_str(sanitize_for_community(diag.summary)) << "\",\n"
               << "    \"remedy\": \"" << json_escape_str(sanitize_for_community(diag.remedy)) << "\"\n"
               << "  },\n"
               << "  \"forum_markdown\": \"" << json_escape_str(card) << "\"\n"
               << "}\n";
        }
    }
    if (out_md_path) *out_md_path = md_path;
    return card;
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
    const uint32_t eff_arch = detect_effective_host_htp_arch();
    Ver4 npu_v{};
    std::string npu_s, npu_desc;
    if (query_best_class_driver(L"{f01a9d53-3ff6-48d2-9f97-c8a7004be10c}", "hexagon", npu_v, npu_s, npu_desc)) {
        if (eff_arch == 73u) {
            std::fprintf(stderr,
                         "[dep-check] INFO: Snapdragon X / Hexagon V73 Community Preview detected (driver %s, %s).\n",
                         npu_s.c_str(), npu_desc.c_str());
            if (ds_arch == 0u) {
                std::fprintf(stderr,
                             "[dep-check] WARNING: Snapdragon X CPU detected without Hexagon V73 NPU DriverStore stub (QnnHtpV73StubDrv.dll).\n"
                             "            Remedy: Install/update Qualcomm Hexagon NPU driver -> %s\n",
                             kUrlQualcommDrivers);
            }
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
    } else if (eff_arch == 73u) {
        std::fprintf(stderr,
                     "[dep-check] WARNING: Snapdragon X (Hexagon V73) CPU detected, but no Qualcomm Hexagon NPU driver is installed.\n"
                     "            Remedy: Install Qualcomm Hexagon NPU driver via Windows Update or %s\n",
                     kUrlQualcommDrivers);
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
