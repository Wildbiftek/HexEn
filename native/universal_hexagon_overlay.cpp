// Universal Any-App (Full-Screen or Windowed) CPU+Hexagon Click-Through Overlay.
//
// Runs StudentV7 Apex (96ch) or StudentV6 HMX64 (64ch) on Hexagon V81 NPU + ARM64 NEON
// with zero GPU compute contention against the target game or application.
//
// Features:
//   - Works on ANY Windows app: windowed, borderless fullscreen, or monitor-wide (--monitor)
//   - Click-through topmost overlay (WS_EX_TRANSPARENT | WS_EX_LAYERED | WS_EX_NOACTIVATE | WS_EX_TOPMOST)
//   - WDA_EXCLUDEFROMCAPTURE prevents feedback loops in monitor capture mode
//   - Disables Windows 11 yellow capture border via IGraphicsCaptureSession3::put_IsBorderRequired(false)
//   - Exact client-area crop relative to DWMWA_EXTENDED_FRAME_BOUNDS (titlebar stays native!)
//   - Seamless live window move, resize, minimize, and focus tracking (0% NPU/CPU in bypass or minimized)
//   - Global hotkeys:
//       Ctrl+Alt+F8  : Toggle full-screen enhancement (visible lens stays active)
//       Ctrl+Alt+F9  : Strength -10% (10%..100%)
//       Ctrl+Alt+F10 : Strength +10% (10%..100%)
//       Ctrl+Alt+F7  : Toggle Fast 640x360-upscale (~11 ms / 85+ FPS) <-> Native Full-Res JBU
//       Ctrl+Alt+F6  : Re-lock overlay onto currently focused foreground window
//       Ctrl+Alt+F11 : Cycle boost (1.00x -> 1.35x -> 1.75x -> 0.75x)
//       Ctrl+Alt+F12 : Exit cleanly
//   - Built-in --self-test <out.json> verifies click-through styles, bypass, windowed 1280x720
//     fast+native modes, live resize to 1600x900, and monitor-wide WDA_EXCLUDEFROMCAPTURE mode.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include <map>
#include <shellapi.h>
#include <dwmapi.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include "hybrid_shader.hpp"
#include "presentation_policy.hpp"
#include <dxgi1_6.h>
#include <dcomp.h>
#include <roapi.h>
#include <winstring.h>
// MinGW WinRT headers specialize IReference on BYTE and WinRT Boolean.
#define boolean bool
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#undef boolean
#include <wrl/client.h>

#include <QnnInterface.h>
#include "correction_cadence.hpp"
#include "pipeline_quality.hpp"
#include "pipeline_auto.hpp"
#include "System/QnnSystemInterface.h"
#include "HTP/QnnHtpDevice.h"
#include "HTP/QnnHtpGraph.h"
#include "HTP/QnnHtpPerfInfrastructure.h"
#include "HTP/QnnHtpSystemContext.h"
#include "qnn_ion_shm.hpp"
#include "qnn_partition.hpp"
#include "qnn_dep_check.hpp"

#include "json.hpp"
using Json = nlohmann::json;

#define HEXEN_HDR_WIN32_QUERY 1
#include "hdr_pipeline.hpp"
#include "returnal_fast_pool.hpp"
#include "sync_midpoint.hpp"
#include "universal_v7_engine.hpp"
#include "universal_v8_engine.hpp"
#include "universal_teacher_engine.hpp"
#include "unified_overlay_panel.hpp"
#include "overlay_extras.hpp"
#include "overlay_tray.hpp"
#include "overlay_idle.hpp"
#include "gpu_readback.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace fs = std::filesystem;
namespace Capture = ABI::Windows::Graphics::Capture;
namespace DirectX = ABI::Windows::Graphics::DirectX;
using Microsoft::WRL::ComPtr;
#ifdef HEXEN_SCANOUT_LAB
#include "composition_queue.hpp"
#ifndef HEXEN_PRESENTATION_SDK
#error The scanout lab requires Presentation.h and PresentationTypes.h
#endif
#endif

namespace {

constexpr UINT WM_OVERLAY_APPLY_STATE = WM_APP + 10;
constexpr UINT WM_OVERLAY_REBUILD_PANEL = WM_APP + 11;
constexpr UINT WM_OVERLAY_DCOMP_READY = WM_APP + 12;
constexpr UINT WM_OVERLAY_SAMPLE_POWER = WM_APP + 13;
constexpr UINT_PTR TIMER_TRACK_ID = 101;
constexpr UINT_PTR TIMER_SELFTEST_ANIM_ID = 102;
constexpr UINT_PTR TIMER_EXIT_ID = 103;
constexpr UINT_PTR TIMER_LOCK_GAME = 104;
using universal_teacher::PublishedEffect;

enum HotkeyId : int {
    HK_TOGGLE = 1,
    HK_STRENGTH_DOWN = 2,
    HK_STRENGTH_UP = 3,
    HK_MODE_TOGGLE = 4,
    HK_RELOCK_ACTIVE = 5,
    HK_BOOST_CYCLE = 6,
    HK_EXIT = 7,
    HK_TOGGLE_PANEL_INS = 8,
    HK_TOGGLE_PANEL_M = 9,
    HK_PRESET_PREV = 10,
    HK_PRESET_NEXT = 11,
    HK_TOGGLE_2X = 12,
    HK_TOGGLE_SYNC = 13,
    HK_CYCLE_SPLIT = 14,
    HK_CYCLE_MODEL = 15,
    HK_SNAPSHOT = 16,
    HK_MINI_PANEL = 17,
    HK_HUD_GUARD = 18,
    HK_AUTO_PRESET = 19,
    HK_XRAY_CYCLE = 20,
    HK_HDR_CYCLE = 21,
};

double now_ms() {
    static LARGE_INTEGER freq = [] {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return f;
    }();
    LARGE_INTEGER t{};
    QueryPerformanceCounter(&t);
    return double(t.QuadPart) * 1000.0 / double(freq.QuadPart);
}

double now_us() {
    static LARGE_INTEGER freq = [] {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return f;
    }();
    LARGE_INTEGER t{};
    QueryPerformanceCounter(&t);
    return double(t.QuadPart) * 1000000.0 / double(freq.QuadPart);
}

inline double filetime_to_ms(const FILETIME& ft) {
    ULARGE_INTEGER u{};
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    return double(u.QuadPart) * 1e-4; // 100 ns ticks -> ms
}

struct CpuTimesMs {
    double kernel_ms = 0.0;
    double user_ms = 0.0;
    double total() const { return kernel_ms + user_ms; }
};

inline CpuTimesMs get_process_cpu_times_ms() {
    FILETIME ct{}, et{}, kt{}, ut{};
    if (!GetProcessTimes(GetCurrentProcess(), &ct, &et, &kt, &ut)) return {};
    return {filetime_to_ms(kt), filetime_to_ms(ut)};
}

inline CpuTimesMs get_thread_cpu_times_ms() {
    FILETIME ct{}, et{}, kt{}, ut{};
    if (!GetThreadTimes(GetCurrentThread(), &ct, &et, &kt, &ut)) return {};
    return {filetime_to_ms(kt), filetime_to_ms(ut)};
}

// Disable Windows 11 EcoQoS / execution-speed power throttling on the calling thread (HighQoS)
// so a sleeping FastRPC coordinator thread wakes promptly on CDSP completion interrupts.
inline bool set_current_thread_high_qos(bool enable) {
    struct LocalThreadPowerThrottlingState {
        ULONG Version;
        ULONG ControlMask;
        ULONG StateMask;
    };
    using SetThreadInfoFn = BOOL(WINAPI*)(HANDLE, int, LPVOID, DWORD);
    static const auto fn = reinterpret_cast<SetThreadInfoFn>(
        GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetThreadInformation"));
    if (!fn) return false;
    LocalThreadPowerThrottlingState st{};
    st.Version = 1;
    st.ControlMask = 1; // THREAD_POWER_THROTTLING_EXECUTION_SPEED
    st.StateMask = enable ? 0u : 1u; // 0 = disable throttling (HighQoS)
    return fn(GetCurrentThread(), 1 /* ThreadPowerThrottling */, &st, sizeof(st)) != FALSE;
}

// RAII 0.5 ms Windows kernel timer resolution guard (ntdll!NtSetTimerResolution) for low-jitter interrupt wakeups.
struct ScopedHiResTimerRes {
    using NtSetTimerResFn = LONG(NTAPI*)(ULONG, BOOLEAN, PULONG);
    bool active = false;
    ULONG requested_100ns = 5000u; // 0.5 ms
    ULONG actual_100ns = 0u;
    explicit ScopedHiResTimerRes(bool enable, ULONG req_100ns = 5000u) : requested_100ns(req_100ns) {
        if (!enable) return;
        static const auto fn = reinterpret_cast<NtSetTimerResFn>(
            GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtSetTimerResolution"));
        if (fn && fn(requested_100ns, TRUE, &actual_100ns) == 0) {
            active = true;
        }
    }
    ~ScopedHiResTimerRes() {
        if (!active) return;
        static const auto fn = reinterpret_cast<NtSetTimerResFn>(
            GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtSetTimerResolution"));
        if (fn) {
            ULONG cur = 0;
            fn(requested_100ns, FALSE, &cur);
        }
    }
    ScopedHiResTimerRes(const ScopedHiResTimerRes&) = delete;
    ScopedHiResTimerRes& operator=(const ScopedHiResTimerRes&) = delete;
};

// RAII Windows Multimedia Class Scheduler Service (MMCSS) registration via dynamic avrt.dll.
// Used only on lightweight, mostly-sleeping coordinator threads (never on pixel worker pools).
struct ScopedMmcssThread {
    using AvSetCharFn = HANDLE(WINAPI*)(LPCWSTR, LPDWORD);
    using AvSetPrioFn = BOOL(WINAPI*)(HANDLE, int);
    using AvRevertFn = BOOL(WINAPI*)(HANDLE);
    HANDLE handle = nullptr;
    DWORD task_idx = 0;
    AvRevertFn revert_fn = nullptr;
    explicit ScopedMmcssThread(bool enable, const wchar_t* task_name = L"Games", int avrt_priority = 0 /* AVRT_PRIORITY_NORMAL */) {
        if (!enable || !task_name) return;
        HMODULE avrt = GetModuleHandleW(L"avrt.dll");
        if (!avrt) avrt = LoadLibraryW(L"avrt.dll");
        if (!avrt) return;
        const auto set_char = reinterpret_cast<AvSetCharFn>(GetProcAddress(avrt, "AvSetMmThreadCharacteristicsW"));
        const auto set_prio = reinterpret_cast<AvSetPrioFn>(GetProcAddress(avrt, "AvSetMmThreadPriority"));
        revert_fn = reinterpret_cast<AvRevertFn>(GetProcAddress(avrt, "AvRevertMmThreadCharacteristics"));
        if (!set_char || !revert_fn) return;
        handle = set_char(task_name, &task_idx);
        if (handle && set_prio) set_prio(handle, avrt_priority);
    }
    bool active() const { return handle != nullptr; }
    DWORD task_index() const { return task_idx; }
    ~ScopedMmcssThread() {
        if (handle && revert_fn) revert_fn(handle);
    }
    ScopedMmcssThread(const ScopedMmcssThread&) = delete;
    ScopedMmcssThread& operator=(const ScopedMmcssThread&) = delete;
};

inline int64_t unix_epoch_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

void hr_check(HRESULT hr, const char* stage) {
    if (FAILED(hr)) {
        std::ostringstream oss;
        oss << stage << " HRESULT=0x" << std::hex << std::uppercase << uint32_t(hr);
        throw std::runtime_error(oss.str());
    }
}

void qcheck(Qnn_ErrorHandle_t e, const char* label) {
    if (e != QNN_SUCCESS) {
        throw std::runtime_error(std::string(label) + " QNN=" + std::to_string(uint64_t(e)));
    }
}

bool restricted_desktop_session();

QNN_INTERFACE_VER_TYPE load_htp_api(const fs::path& sdk) {
    auto dll = qnn_dep_check::load_runtime(sdk, L"QnnHtp.dll");
    if (!dll) throw std::runtime_error("Failed to load QnnHtp.dll from " + sdk.string());
    auto get = reinterpret_cast<decltype(&QnnInterface_getProviders)>(GetProcAddress(dll, "QnnInterface_getProviders"));
    if (!get) throw std::runtime_error("QnnInterface_getProviders unavailable");
    const QnnInterface_t** providers = nullptr;
    uint32_t count = 0;
    qcheck(get(&providers, &count), "QnnInterface_getProviders");
    for (uint32_t i = 0; i < count; ++i) {
        const auto& v = providers[i]->apiVersion.coreApiVersion;
        if (v.major == QNN_API_VERSION_MAJOR && v.minor >= QNN_API_VERSION_MINOR)
            return providers[i]->QNN_INTERFACE_VER_NAME;
    }
    throw std::runtime_error("QNN core API mismatch");
}

// Diagnostic subprocess only. Flush each milestone before entering the
// driver so the parent can report a failed device open even after a fault.
int probe_htp(const fs::path& sdk) {
    overlay_extras::NpuPowerMeter meter;
    double npu = -1, soc = -1;
    meter.sample(now_ms(), npu, soc, true);
    if (meter.poll_count()) {
        Sleep(1000);
        meter.sample(now_ms(), npu, soc, true);
    }
    std::cerr << "[desktop] appcontainer=" << restricted_desktop_session() << std::endl;
    std::cerr << "[rails] npu=" << (npu >= 0) << " soc=" << (soc >= 0)
              << " status=0x" << std::hex << meter.status() << std::dec << std::endl;
    meter.close();
    std::cerr << "[htp] load" << std::endl;
    auto api = load_htp_api(sdk);
    if (!api.logCreate || !api.deviceCreate || !api.deviceFree || !api.logFree)
        throw std::runtime_error("Required QNN diagnostic functions unavailable");
    Qnn_LogHandle_t log = nullptr;
    Qnn_BackendHandle_t backend = nullptr;
    Qnn_DeviceHandle_t device = nullptr;
    auto report = [](const char* fmt, QnnLog_Level_t, uint64_t, va_list args) {
        std::vfprintf(stderr, fmt, args);
        std::fflush(stderr);
    };
    std::cerr << "[htp] logCreate" << std::endl;
    qcheck(api.logCreate(report, QNN_LOG_LEVEL_WARN, &log), "logCreate");
    std::cerr << "[htp] backendCreate" << std::endl;
    qcheck(api.backendCreate(log, nullptr, &backend), "backendCreate");
    std::cerr << "[htp] deviceCreate" << std::endl;
    qcheck(api.deviceCreate(log, nullptr, &device), "deviceCreate");
    if (!device) throw std::runtime_error("QNN returned no HTP device");
    std::cerr << "[htp] release" << std::endl;
    qcheck(api.deviceFree(device), "deviceFree");
    qcheck(api.backendFree(backend), "backendFree");
    qcheck(api.logFree(log), "logFree");
    std::cerr << "[htp] ready" << std::endl;
    return 0;
}

Json read_json(const fs::path& p) {
    std::ifstream f(p);
    if (!f) throw std::runtime_error("Missing JSON: " + p.string());
    Json j;
    f >> j;
    return j;
}

std::vector<uint8_t> read_bytes(const fs::path& p) {
    std::ifstream f(p, std::ios::binary | std::ios::ate);
    if (!f) throw std::runtime_error("Missing file: " + p.string());
    const auto sz = f.tellg();
    std::vector<uint8_t> buf(static_cast<size_t>(sz));
    f.seekg(0);
    if (sz > 0 && !f.read(reinterpret_cast<char*>(buf.data()), sz)) {
        throw std::runtime_error("Failed reading: " + p.string());
    }
    return buf;
}

std::string utf8_from_wide(const std::wstring& ws) {
    if (ws.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), int(ws.size()), nullptr, 0, nullptr, nullptr);
    std::string out(size_t(std::max(0, n)), '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), int(ws.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::string window_title_utf8(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return "(none)";
    wchar_t buf[256]{};
    GetWindowTextW(hwnd, buf, int(std::size(buf)));
    std::string s = utf8_from_wide(buf);
    return s.empty() ? "(untitled)" : s;
}

double percentile(std::vector<double> vals, double p) {
    if (vals.empty()) return 0.0;
    std::sort(vals.begin(), vals.end());
    const double idx = std::clamp(p, 0.0, 1.0) * double(vals.size() - 1);
    const size_t lo = size_t(std::floor(idx));
    const size_t hi = std::min(vals.size() - 1, lo + 1);
    const double frac = idx - double(lo);
    return vals[lo] * (1.0 - frac) + vals[hi] * frac;
}

inline int compute_tile_count_1d(int span, int tile_sz, float overlap) {
    if (span <= tile_sz) return 1;
    const int step = std::max(64, int(std::lround(double(tile_sz) * (1.0 - double(std::clamp(overlap, 0.05f, 0.45f))))));
    return std::max(2, int(std::ceil(double(span - tile_sz) / double(step))) + 1);
}

inline std::vector<int> compute_tile_starts_1d(int start, int span, int tile_sz, float overlap) {
    const int n = compute_tile_count_1d(span, tile_sz, overlap);
    if (n <= 1) return {start};
    std::vector<int> pos;
    pos.reserve(size_t(n));
    for (int i = 0; i < n; ++i) {
        const double frac = double(i) / double(n - 1);
        pos.push_back(start + int(std::lround(frac * double(span - tile_sz))));
    }
    return pos;
}

// -----------------------------------------------------------------------------
// QNN Hexagon V81 Runtime (Auto-discovers V7 96ch or V6 64ch from context.bin)
// -----------------------------------------------------------------------------
struct TensorRecord {
    std::string name, file;
    int role = 0, bits = 0, sign = 0, zp = 0;
    float scale = 1.0f;
    std::vector<uint32_t> dims;
    Qnn_Tensor_t t = QNN_TENSOR_INIT;
};

struct HexagonSession {
    QNN_INTERFACE_VER_TYPE api{};
    QNN_SYSTEM_INTERFACE_VER_TYPE sys{};
    Qnn_BackendHandle_t backend = nullptr;
    Qnn_ContextHandle_t context = nullptr;
    Qnn_GraphHandle_t graph = nullptr;

    QnnHtpDevice_PerfInfrastructure_t perf{};
    uint32_t perf_id = 0;
    bool perf_active = false;
    mutable std::mutex perf_mu;
    uint32_t cfg_poll_us = 1000u;
    std::atomic<uint32_t> cur_active_poll_us{0xFFFFFFFFu};
    // Optional session-owned accumulator. No additional clock reads in ordinary play.
    std::atomic<bool>* enhancement_active = nullptr;
    std::atomic<uint64_t>* measured_graph_us = nullptr;
    uint64_t execution_serial = 0;  // Only the current inference owner executes graphs.
    std::atomic<uint64_t> reused_graph_calls{0};
    std::atomic<uint64_t> reused_first_only{0};
    std::atomic<uint64_t> returned_corrections{0};
    int cfg_rpc_control_latency_us = -1;
    bool rpc_control_latency_accepted = false;
    bool cfg_dcvs_burst = true;
    uint32_t cfg_sleep_latency_us = 10u;
    uint32_t cfg_hmx_timeout_us = 30000u;
    bool hmx_timeout_accepted = false;
    bool burst_accepted = false;
    overlay_extras::NpuDeadline deadline;
    int deadline_preset = -1;
    int deadline_rate = 0;
    bool duty_active = false;
    uint64_t duty_entries = 0, duty_exits = 0, duty_errors = 0, duty_last_rc = 0;
    uint64_t deadline_frames = 0, deadline_misses = 0, duty_frames = 0;
    double duty_switch_ms = 0;

    struct PowerOptionAudit {
        std::string name;
        bool compiled = false;
        bool submitted = false;
        uint64_t requested_value = 0;
        std::string detail;
        uint64_t rc = 0;
        bool accepted = false;
    };
    struct PowerAuditReport {
        bool infra_available = false;
        uint64_t create_id_rc = 0;
        uint32_t perf_id = 0;
        std::vector<PowerOptionAudit> options;
        bool idle_relaxed = false;
        uint64_t relax_transitions = 0;
        uint64_t restore_transitions = 0;
        uint64_t last_relax_dcvs_rc = 0;
        uint64_t last_relax_rpc_rc = 0;
        uint64_t last_restore_dcvs_rc = 0;
        uint64_t last_restore_rpc_rc = 0;
        double last_relax_ms = 0.0;
        double last_restore_ms = 0.0;
    } power_audit;

    qnn_ion_shm::IonSharedManager ion_mgr;
    bool zero_copy_ion_active = false;

    std::deque<std::vector<Qnn_ScaleOffset_t>> axis_so_storage;
    std::vector<std::unique_ptr<TensorRecord>> tensors;
    std::vector<TensorRecord*> inputs;
    std::vector<TensorRecord*> outputs;
    std::vector<std::vector<uint8_t>> in_bufs;
    std::vector<std::vector<uint8_t>> out_bufs;
    std::vector<uint8_t*> ion_in_ptrs;
    std::vector<uint8_t*> ion_out_ptrs;
    std::vector<Qnn_Tensor_t> q_in;
    std::vector<Qnn_Tensor_t> q_out;

    int packed_idx = -1;
    int s2d_idx = -1;
    int state_in_idx = -1;
    int out_idx = -1;
    int state_out_idx = -1;
    bool is_v8 = false;
    bool is_teacher = false;
    bool is_teacher_pure = false;
    bool is_unified = false;
    fs::path model_dir;
    std::string pipeline_key;
    int out_ch = 96;
    float out_scale = 1.0f;
    int out_zp = 0;
    uint16_t state_zp = 0;
    std::vector<uint8_t> state_buf_a;
    std::vector<uint8_t> state_buf_b;
    bool state_flip = false;
    std::string graph_name;
    std::string unified_preset_tag = "preset-b";
    std::string bundle_target_arch;
    uint32_t detected_htp_arch = 81u;
    qnn_dep_check::HtpPlatformCaps htp_caps{};
    std::atomic<uint64_t> aborted_partition_runs{0};
    std::atomic<uint64_t> aborted_partition_stages_saved{0};
    double load_ms = 0.0;

    struct UnifiedGraphSlot {
        std::string name;
        std::string res_key;
        bool short_320 = false;
        bool short_poll_640 = false;
        std::unique_ptr<QnnPartition> partition;
        int valid_w = 0, valid_h = 0, field_w = 0, field_h = 0;
        double gop = 0.0;
        fs::path weights_path;
        Qnn_GraphHandle_t handle = nullptr;
        std::string in_name, out_name;
        std::vector<uint32_t> in_dims, out_dims;
        Qnn_Tensor_t q_in = QNN_TENSOR_INIT;
        Qnn_Tensor_t q_out = QNN_TENSOR_INIT;
        uint16_t* ion_in_u16 = nullptr;
        uint16_t* ion_out_u16 = nullptr;
        size_t in_bytes = 0;
        size_t out_bytes = 0;
    };
    std::vector<UnifiedGraphSlot> unified_graphs;
    std::vector<unified_panel::LadderPreset> unified_presets;
    int default_preset_idx = 0;

private:
    // Delegation makes the destructor run even when setup fails after
    // acquiring the backend, performance vote, or graph context.
    HexagonSession() = default;
    struct SystemContext {
        QNN_SYSTEM_INTERFACE_VER_TYPE& api;
        QnnSystemContext_Handle_t handle = nullptr;
        ~SystemContext() { if (handle) api.systemContextFree(handle); }
    };

public:
    explicit HexagonSession(const fs::path& hexagon_dir,
                            int override_rpc_polling_us = -1,
                            int override_rpc_control_latency_us = -1, bool motion_only=false) : HexagonSession() {
        model_dir = hexagon_dir;
        const double t0 = now_ms();
        const Json cfg = read_json(hexagon_dir / "session.json");
        const fs::path sdk = qnn_dep_check::resolve_qnn_sdk_dir();
        const fs::path ctx_bin = hexagon_dir / "context" / "context.bin";
        const Json opts = cfg.value("graph_options", Json::object());

        api = load_htp_api(sdk);
        qcheck(api.backendCreate(nullptr, nullptr, &backend), "backendCreate");
        {
            htp_caps = qnn_dep_check::query_htp_platform_caps(api);
            const uint32_t ds_arch = qnn_dep_check::detect_driverstore_htp_arch();
            const uint32_t eff_arch = qnn_dep_check::detect_effective_host_htp_arch();
            detected_htp_arch = (htp_caps.queried && htp_caps.arch > 0u)
                ? htp_caps.arch : (eff_arch > 0u ? eff_arch : 81u);
            if (detected_htp_arch == 73u) {
                std::fprintf(stderr,
                             "[htp-v73] Snapdragon X (Hexagon V73 Community Preview) active (vtcm=%u MiB, dlbc=%d).\n",
                             htp_caps.queried ? htp_caps.vtcm_mb : 8u, htp_caps.queried ? int(htp_caps.dlbc_support) : 0);
            }
            bundle_target_arch = qnn_dep_check::to_lower_copy(cfg.value("target_htp_arch", std::string("")));
            if (bundle_target_arch.empty() && fs::exists(hexagon_dir / "unified_manifest.json")) {
                try {
                    const Json um_peek = read_json(hexagon_dir / "unified_manifest.json");
                    bundle_target_arch = qnn_dep_check::to_lower_copy(um_peek.value("target_htp_arch", std::string("")));
                } catch (...) {}
            }
            if ((htp_caps.queried || ds_arch > 0u) && !bundle_target_arch.empty()) {
                const bool mismatch =
                    (bundle_target_arch == "v81" && detected_htp_arch == 73u) ||
                    (bundle_target_arch == "v73" && detected_htp_arch == 81u);
                if (mismatch) {
                    throw std::runtime_error(
                        "Bundle architecture mismatch: '" + hexagon_dir.filename().string() +
                        "' was compiled for Hexagon " + (bundle_target_arch == "v73" ? "V73 (Snapdragon X)" : "V81 (Snapdragon X2)") +
                        ", but this PC has Hexagon V" + std::to_string(detected_htp_arch) +
                        ". Re-import your weights on this PC (Onboard-DLSS5.cmd or Tray -> Import weights...).");
                }
            }
        }

        auto sdll = qnn_dep_check::load_runtime(sdk, L"QnnSystem.dll");
        if (!sdll) throw std::runtime_error("Failed to load QnnSystem.dll");
        auto sget = reinterpret_cast<decltype(&QnnSystemInterface_getProviders)>(GetProcAddress(sdll, "QnnSystemInterface_getProviders"));
        const QnnSystemInterface_t** sprov = nullptr;
        if (!sget) throw std::runtime_error("QnnSystemInterface_getProviders unavailable");
        uint32_t count = 0;
        qcheck(sget(&sprov, &count), "QnnSystemInterface_getProviders");
        bool found = false;
        for (uint32_t i = 0; i < count; ++i) {
            if (sprov[i]->systemApiVersion.major == QNN_SYSTEM_API_VERSION_MAJOR &&
                sprov[i]->systemApiVersion.minor >= QNN_SYSTEM_API_VERSION_MINOR) {
                sys = sprov[i]->QNN_SYSTEM_INTERFACE_VER_NAME;
                found = true;
                break;
            }
        }
        if (!found) throw std::runtime_error("QNN system API mismatch");

        // Multi-graph Unified 1x + 2x Ladder path (unified_manifest.json)
        if (motion_only || fs::exists(hexagon_dir / "unified_manifest.json")) {
            const Json um = read_json(hexagon_dir / (motion_only?"motion_manifest.json":"unified_manifest.json"));
            if(motion_only) {
                const auto& gs=um.at("graphs");
                if (detected_htp_arch!=81 || um.value("format","")!="hexen_motion_v1" || gs.size()!=2)
                    throw std::runtime_error("Invalid V81 motion bundle");
                for(int i=0;i<2;++i) {
                    const auto& g=gs.at(i);
                    if(g.at("name")!=(i?"flow_9216":"flow_512") || g.contains("partition_graphs") ||
                       g.at("field")!=(i?Json::array({96,96}):Json::array({32,16})) ||
                       g.at("in_tensor")!="features" || g.at("out_tensor")!="motion" ||
                       g.at("in_scale")!=1./32768 || g.at("out_scale")!=1./8192 ||
                       g.at("in_zp")!=0 || g.at("out_zp")!=32768)
                        throw std::runtime_error("Wrong motion tensor contract");
                }
            }
            is_unified = true;
            is_teacher = true;
            is_teacher_pure = true;
            out_ch = 4;
            graph_name = "dlss5_unified_ladder";
            unified_preset_tag = um.value("preset",
                um.contains("provenance") ? um["provenance"].value("preset", std::string("preset-b")) : std::string("preset-b"));

            std::unordered_map<std::string, int> gname_to_idx;
            for (const auto& gm : um.at("graphs")) {
                UnifiedGraphSlot slot;
                slot.name = gm.at("name").get<std::string>();
                if (gm.contains("partition_graphs")) {
                    const auto schedule = gm.value("schedule", std::string{});
                    slot.partition = std::make_unique<QnnPartition>(
                        gm.at("partition_graphs").get<std::vector<std::string>>(), schedule);
                    // Each physical dispatch can poll. Limit the fixed timeout
                    // only for the two measured single-pass schedules.
                    slot.short_poll_640 = um.value("target_htp_arch", "") == "v81" &&
                        slot.name == "g_640" &&
                        ((unified_preset_tag == "preset-b" && schedule == "partition-b640-3stage-tile24" &&
                          slot.partition->stage_count() == 3) ||
                         (unified_preset_tag == "preset-a" && schedule == "partition-a640-8stage-all-o3-tile24" &&
                          slot.partition->stage_count() == 8));
                }
                slot.res_key = gm.value("res_key", slot.name);
                slot.short_320 = unified_preset_tag == "preset-b" && slot.res_key == "320" &&
                                 gm.value("full_res_strip_rows", 0) == 2;
                slot.valid_w = gm.at("valid").at(0).get<int>();
                slot.valid_h = gm.at("valid").at(1).get<int>();
                slot.field_w = gm.at("field").at(0).get<int>();
                slot.field_h = gm.at("field").at(1).get<int>();
                slot.gop = gm.value("gop", 0.0);
                slot.weights_path = hexagon_dir / gm.at("weights_file").get<std::string>();
                slot.in_name = gm.value("in_tensor", std::string("b0_in"));
                slot.out_name = gm.value("out_tensor", std::string("b30_end"));
                slot.in_dims = {1u, uint32_t(slot.field_h), uint32_t(slot.field_w), 32u};
                slot.out_dims = {1u, uint32_t(slot.field_h), uint32_t(slot.field_w), 4u};

                slot.q_in = QNN_TENSOR_INIT;
                slot.q_in.v1.type = QNN_TENSOR_TYPE_APP_WRITE;
                slot.q_in.v1.dataType = QNN_DATATYPE_UFIXED_POINT_16;
                slot.q_in.v1.quantizeParams.encodingDefinition = QNN_DEFINITION_DEFINED;
                slot.q_in.v1.quantizeParams.quantizationEncoding = QNN_QUANTIZATION_ENCODING_SCALE_OFFSET;
                slot.q_in.v1.quantizeParams.scaleOffsetEncoding = {gm.at("in_scale").get<float>(), -gm.at("in_zp").get<int32_t>()};
                slot.q_in.v1.rank = 4;
                slot.q_in.v1.memType = QNN_TENSORMEMTYPE_RAW;

                slot.q_out = QNN_TENSOR_INIT;
                slot.q_out.v1.type = QNN_TENSOR_TYPE_APP_READ;
                slot.q_out.v1.dataType = QNN_DATATYPE_UFIXED_POINT_16;
                slot.q_out.v1.quantizeParams.encodingDefinition = QNN_DEFINITION_DEFINED;
                slot.q_out.v1.quantizeParams.quantizationEncoding = QNN_QUANTIZATION_ENCODING_SCALE_OFFSET;
                slot.q_out.v1.quantizeParams.scaleOffsetEncoding = {gm.at("out_scale").get<float>(), -gm.at("out_zp").get<int32_t>()};
                slot.q_out.v1.rank = 4;
                slot.q_out.v1.memType = QNN_TENSORMEMTYPE_RAW;

                gname_to_idx[slot.name] = int(unified_graphs.size());
                unified_graphs.push_back(std::move(slot));
            }
            // Fix internal pointers after vector stabilization
            for (auto& s : unified_graphs) {
                s.q_in.v1.name = s.in_name.c_str();
                s.q_in.v1.dimensions = s.in_dims.data();
                s.q_out.v1.name = s.out_name.c_str();
                s.q_out.v1.dimensions = s.out_dims.data();
            }

            const std::string def_id = um.value("default_preset", std::string(""));
            for (const auto& pm : um.at("presets")) {
                unified_panel::LadderPreset pr;
                pr.id = pm.at("id").get<std::string>();
                pr.label = pm.at("label").get<std::string>();
                pr.short_label = pm.value("short", pr.id);
                pr.res_label = pm.value("res", std::string(""));
                pr.is_2x = pm.value("is_2x", false);
                const std::string p1 = pm.at("pass1").get<std::string>();
                const std::string p2 = pm.value("pass2", std::string(""));
                if (!gname_to_idx.count(p1)) continue;
                pr.pass1_idx = gname_to_idx[p1];
                pr.grid={unified_graphs[pr.pass1_idx].valid_w,unified_graphs[pr.pass1_idx].valid_h};
                pr.pass2_idx = (!p2.empty() && gname_to_idx.count(p2)) ? gname_to_idx[p2] : -1;
                if (pm.contains("tile_ref") && pm["tile_ref"].is_object()) {
                    const auto& tr = pm["tile_ref"];
                    const std::string gg = tr.value("global_graph", p1);
                    const std::string tg = tr.value("tile_graph", p1);
                    if (gname_to_idx.count(gg) && gname_to_idx.count(tg)) {
                        pr.is_tile_ref = true;
                        pr.ref_w = std::clamp(tr.value("target_w", 3840), 640, 7680);
                        pr.ref_h = std::clamp(tr.value("target_h", 2160), 360, 4320);
                        pr.global_idx = gname_to_idx[gg];
                        pr.tile_idx = gname_to_idx[tg];
                        pr.tile_overlap = std::clamp(tr.value("overlap", 0.25f), 0.05f, 0.45f);
                        pr.hf_radius = std::clamp(tr.value("hf_radius", 48), 8, 192);
                        const auto& gs = unified_graphs[size_t(pr.global_idx)];
                        const auto& ts = unified_graphs[size_t(pr.tile_idx)];
                        const int nx = compute_tile_count_1d(pr.ref_w, ts.valid_w, pr.tile_overlap);
                        const int ny = compute_tile_count_1d(pr.ref_h, ts.valid_h, pr.tile_overlap);
                        const double one_pass_gop = gs.gop + double(nx * ny) * ts.gop;
                        pr.gop = pr.is_2x ? (2.0 * one_pass_gop) : one_pass_gop;
                    }
                }
                if (!pr.is_tile_ref) {
                    pr.gop = unified_graphs[size_t(pr.pass1_idx)].gop +
                             ((pr.is_2x && pr.pass2_idx >= 0) ? unified_graphs[size_t(pr.pass2_idx)].gop : 0.0);
                }
                if (pr.id == def_id) default_preset_idx = int(unified_presets.size());
                unified_presets.push_back(std::move(pr));
            }
            if (unified_graphs.empty() || (!motion_only && unified_presets.empty())) {
                throw std::runtime_error("unified_manifest.json contains no usable graphs/presets");
            }

            auto bin = read_bytes(ctx_bin);
            // Local cache identity, not an integrity check. Include the schedule,
            // sampled context, processor and runtime versions without logging paths.
            {
                uint64_t key=14695981039346656037ull;
                auto add=[&](const std::string& s) {
                    for (unsigned char c:s) { key^=c; key*=1099511628211ull; }
                };
                add(um.dump());
                add(std::to_string(bin.size()));
                if (bin.size()>=4096) for (size_t i=0;i<=32;++i)
                    add(std::string(reinterpret_cast<const char*>(bin.data()+(bin.size()-4096)*i/32),4096));
                if (auto cpu=std::getenv("PROCESSOR_IDENTIFIER")) add(cpu);
                add(std::to_string(std::thread::hardware_concurrency()));
                std::error_code ec;
                add(std::to_string(std::chrono::duration_cast<std::chrono::microseconds>(fs::last_write_time(sdk/L"QnnHtp.dll",ec).time_since_epoch()).count()));
                add(std::to_string(std::chrono::duration_cast<std::chrono::microseconds>(fs::last_write_time(ctx_bin,ec).time_since_epoch()).count()));
                pipeline_key=std::to_string(key);
            }
            {
                SystemContext binary_info{sys};
                qcheck(sys.systemContextCreate(&binary_info.handle), "systemContextCreate");
                const auto h = binary_info.handle;
                const QnnSystemContext_BinaryInfo_t* info = nullptr;
                Qnn_ContextBinarySize_t sz = 0;
                qcheck(sys.systemContextGetBinaryInfo(h, bin.data(), bin.size(), &info, &sz), "systemContextGetBinaryInfo");
                uint32_t ng = 0;
                QnnSystemContext_GraphInfo_t* gs = nullptr;
                if (info->version == QNN_SYSTEM_CONTEXT_BINARY_INFO_VERSION_3) {
                    ng = info->contextBinaryInfoV3.numGraphs;
                    gs = info->contextBinaryInfoV3.graphs;
                } else if (info->version == QNN_SYSTEM_CONTEXT_BINARY_INFO_VERSION_2) {
                    ng = info->contextBinaryInfoV2.numGraphs;
                    gs = info->contextBinaryInfoV2.graphs;
                } else {
                    ng = info->contextBinaryInfoV1.numGraphs;
                    gs = info->contextBinaryInfoV1.graphs;
                }
                unsigned motion_graphs=0;
                auto bind_one = [motion_only](Qnn_Tensor_t* arr, uint32_t cnt, const std::string& want, Qnn_Tensor_t& dst) {
                    for (uint32_t i = 0; i < cnt; ++i) {
                        const char* nm = arr[i].version == QNN_TENSOR_VERSION_1 ? arr[i].v1.name : arr[i].v2.name;
                        const uint32_t tid = arr[i].version == QNN_TENSOR_VERSION_1 ? arr[i].v1.id : arr[i].v2.id;
                        if (nm && want == nm) {
                            if (motion_only) {
                                auto valid=[&](const auto& tensor) {
                                    const auto& qp=tensor.quantizeParams;
                                    const auto& scale=dst.v1.quantizeParams.scaleOffsetEncoding;
                                    return cnt==1 && tensor.rank==4 && tensor.dimensions &&
                                        std::equal(tensor.dimensions,tensor.dimensions+4,dst.v1.dimensions) &&
                                        tensor.dataType==dst.v1.dataType &&
                                        qp.quantizationEncoding==QNN_QUANTIZATION_ENCODING_SCALE_OFFSET &&
                                        qp.scaleOffsetEncoding.scale==scale.scale &&
                                        qp.scaleOffsetEncoding.offset==scale.offset;
                                };
                                if (!(arr[i].version==QNN_TENSOR_VERSION_1 ? valid(arr[i].v1) : valid(arr[i].v2)))
                                    throw std::runtime_error("Incompatible V81 motion context tensor");
                            }
                            dst.v1.id = tid;
                            return;
                        }
                    }
                    if(motion_only) throw std::runtime_error("Missing motion input or output");
                };
                for (uint32_t gi = 0; gi < ng; ++gi) {
                    const char* gnm = nullptr;
                    Qnn_Tensor_t *gins = nullptr, *gouts = nullptr;
                    uint32_t nins = 0, nouts = 0;
                    if (gs[gi].version == QNN_SYSTEM_CONTEXT_GRAPH_INFO_VERSION_3) {
                        gnm = gs[gi].graphInfoV3.graphName;
                        gins = gs[gi].graphInfoV3.graphInputs; nins = gs[gi].graphInfoV3.numGraphInputs;
                        gouts = gs[gi].graphInfoV3.graphOutputs; nouts = gs[gi].graphInfoV3.numGraphOutputs;
                    } else if (gs[gi].version == QNN_SYSTEM_CONTEXT_GRAPH_INFO_VERSION_2) {
                        gnm = gs[gi].graphInfoV2.graphName;
                        gins = gs[gi].graphInfoV2.graphInputs; nins = gs[gi].graphInfoV2.numGraphInputs;
                        gouts = gs[gi].graphInfoV2.graphOutputs; nouts = gs[gi].graphInfoV2.numGraphOutputs;
                    } else {
                        gnm = gs[gi].graphInfoV1.graphName;
                        gins = gs[gi].graphInfoV1.graphInputs; nins = gs[gi].graphInfoV1.numGraphInputs;
                        gouts = gs[gi].graphInfoV1.graphOutputs; nouts = gs[gi].graphInfoV1.numGraphOutputs;
                    }
                    for (auto& slot : unified_graphs)
                        if (slot.partition) slot.partition->inspect(gnm,gins,nins,gouts,nouts);
                    if (gnm && gname_to_idx.count(gnm)) {
                        auto& slot = unified_graphs[size_t(gname_to_idx[gnm])];
                        bind_one(gins, nins, slot.in_name, slot.q_in);
                        bind_one(gouts, nouts, slot.out_name, slot.q_out);
                        if(motion_only) motion_graphs|=1u<<gname_to_idx[gnm];
                    }
                }
                if(motion_only && (ng!=2 || motion_graphs!=3))
                    throw std::runtime_error("Missing motion graph in context");
            }

            qcheck(api.contextCreateFromBinary(backend, nullptr, nullptr, bin.data(), bin.size(), &context, nullptr),
                   "contextCreateFromBinary(unified)");
            for (auto& slot : unified_graphs) {
                if (slot.partition) slot.handle = slot.partition->retrieve(api,context);
                else qcheck(api.graphRetrieve(context, slot.name.c_str(), &slot.handle), ("graphRetrieve:" + slot.name).c_str());
            }
            graph = unified_graphs[0].handle;
            // Motion must not pin a second BURST vote when enhancement idles.
            if(!motion_only) init_perf(opts, override_rpc_polling_us, override_rpc_control_latency_us);
            else if (override_rpc_polling_us>=0)
                init_perf(Json{{"dcvs_burst",false},{"hmx_timeout_us",0}},override_rpc_polling_us,-1);
            if (opts.value("zero_copy_ion", true) && ion_mgr.init(api, context)) {
                for (auto& slot : unified_graphs) {
                    slot.in_bytes = size_t(slot.field_h) * size_t(slot.field_w) * 32u * sizeof(uint16_t);
                    slot.out_bytes = size_t(slot.field_h) * size_t(slot.field_w) * 4u * sizeof(uint16_t);
                    slot.ion_in_u16 = static_cast<uint16_t*>(
                        ion_mgr.register_tensor(slot.q_in, slot.in_dims.data(), 4, QNN_DATATYPE_UFIXED_POINT_16, slot.in_bytes));
                    slot.ion_out_u16 = static_cast<uint16_t*>(
                        ion_mgr.register_tensor(slot.q_out, slot.out_dims.data(), 4, QNN_DATATYPE_UFIXED_POINT_16, slot.out_bytes));
                }
                zero_copy_ion_active = (ion_mgr.registered_count() > 0);
            }
            for (auto& slot : unified_graphs) {
                if (!slot.partition) continue;
                if (slot.ion_in_u16 && slot.ion_out_u16) {
                    slot.partition->bind(ion_mgr, slot.q_in, slot.q_out);
                } else {
                    std::fprintf(stderr,
                                 "[htp] WARNING: Zero-copy ION unavailable; binding partitioned graph '%s' with RAW FastRPC buffers.\n",
                                 slot.name.c_str());
                    std::fflush(stderr);
                    slot.partition->bind_raw();
                }
            }
            qnn_dep_check::audit_runtime_once(sdk / "QnnHtp.dll", zero_copy_ion_active);
            load_ms = now_ms() - t0;
            return;
        }

        fs::path graph_dir = cfg.at("graph").get<std::string>();
        if (!fs::exists(graph_dir / "tensors.txt") && fs::exists(hexagon_dir / "graph" / "tensors.txt")) {
            graph_dir = hexagon_dir / "graph";
        }

        // Parse tensors.txt + optional axis_scales.json
        Json axis_scales = Json::object();
        if (fs::exists(graph_dir / "axis_scales.json")) {
            axis_scales = read_json(graph_dir / "axis_scales.json");
        }
        {
            std::ifstream tf(graph_dir / "tensors.txt");
            if (!tf) throw std::runtime_error("Missing tensors.txt at " + graph_dir.string());
            std::string line;
            while (std::getline(tf, line)) {
                if (line.empty()) continue;
                auto rec = std::make_unique<TensorRecord>();
                uint32_t rank = 0;
                std::istringstream ss(line);
                ss >> rec->name >> rec->role >> rec->bits >> rec->sign >> rec->scale >> rec->zp >> rank;
                rec->dims.resize(rank);
                for (auto& d : rec->dims) ss >> d;
                ss >> rec->file;
                if (!ss) throw std::runtime_error("Malformed tensors.txt line: " + line);
                auto& t = rec->t.v1;
                t.name = rec->name.c_str();
                t.type = rec->role == 1 ? QNN_TENSOR_TYPE_APP_WRITE :
                         rec->role == 2 ? QNN_TENSOR_TYPE_APP_READ :
                         rec->role == 3 ? QNN_TENSOR_TYPE_STATIC : QNN_TENSOR_TYPE_NATIVE;
                if (rec->bits == 32) t.dataType = QNN_DATATYPE_SFIXED_POINT_32;
                else if (rec->bits == 16) t.dataType = rec->sign ? QNN_DATATYPE_SFIXED_POINT_16 : QNN_DATATYPE_UFIXED_POINT_16;
                else if (rec->bits == 4) t.dataType = rec->sign ? QNN_DATATYPE_SFIXED_POINT_4 : QNN_DATATYPE_UFIXED_POINT_4;
                else t.dataType = rec->sign ? QNN_DATATYPE_SFIXED_POINT_8 : QNN_DATATYPE_UFIXED_POINT_8;
                t.quantizeParams.encodingDefinition = QNN_DEFINITION_DEFINED;
                if (axis_scales.contains(rec->name)) {
                    const auto& as = axis_scales[rec->name];
                    const auto& scs = as.at("scales");
                    const auto& offs = as.at("offsets");
                    std::vector<Qnn_ScaleOffset_t> so(scs.size());
                    for (size_t k = 0; k < scs.size(); ++k) {
                        so[k].scale = scs[k].get<float>();
                        so[k].offset = -offs[k].get<int32_t>();
                    }
                    axis_so_storage.push_back(std::move(so));
                    t.quantizeParams.quantizationEncoding = QNN_QUANTIZATION_ENCODING_AXIS_SCALE_OFFSET;
                    t.quantizeParams.axisScaleOffsetEncoding.axis = as.at("axis").get<int32_t>();
                    t.quantizeParams.axisScaleOffsetEncoding.numScaleOffsets = uint32_t(axis_so_storage.back().size());
                    t.quantizeParams.axisScaleOffsetEncoding.scaleOffset = axis_so_storage.back().data();
                } else {
                    t.quantizeParams.quantizationEncoding = QNN_QUANTIZATION_ENCODING_SCALE_OFFSET;
                    t.quantizeParams.scaleOffsetEncoding = {rec->scale, -rec->zp};
                }
                t.rank = rank;
                t.dimensions = rec->dims.data();
                t.memType = QNN_TENSORMEMTYPE_RAW;
                size_t elems = 1;
                for (auto d : rec->dims) elems *= d;
                if (rec->role == 1) {
                    inputs.push_back(rec.get());
                    in_bufs.emplace_back(elems * size_t(rec->bits) / 8);
                } else if (rec->role == 2) {
                    outputs.push_back(rec.get());
                    out_bufs.emplace_back(elems * size_t(rec->bits) / 8);
                }
                tensors.push_back(std::move(rec));
            }
        }

        const bool has_teacher_pack = fs::exists(model_dir / "cpu_front_back_weights.bin");
        for (int i = 0; i < int(inputs.size()); ++i) {
            if (inputs[i]->dims == std::vector<uint32_t>{1, 96, 160, 48}) packed_idx = i;
            if (inputs[i]->dims == std::vector<uint32_t>{1, 192, 320, 12}) s2d_idx = i;
            if (inputs[i]->dims == std::vector<uint32_t>{1, 128, 192, 48}) { packed_idx = i; is_v8 = true; }
            if (inputs[i]->dims == std::vector<uint32_t>{1, 256, 384, 12}) { s2d_idx = i; is_v8 = true; }
            if (inputs[i]->name == "state_in" || inputs[i]->dims == std::vector<uint32_t>{1, 64, 96, 32}) state_in_idx = i;
            if (has_teacher_pack && inputs.size() == 1 && outputs.size() == 1 &&
                inputs[i]->dims.size() == 4 && inputs[i]->dims[0] == 1 &&
                (inputs[i]->dims[3] == 64 || inputs[i]->dims[3] == 32)) {
                packed_idx = i;
                is_teacher = true;
                is_teacher_pure = (inputs[i]->dims[3] == 32);
            }
        }
        for (int i = 0; i < int(outputs.size()); ++i) {
            if (outputs[i]->name == "state_out" || outputs[i]->dims == std::vector<uint32_t>{1, 64, 96, 32}) {
                state_out_idx = i;
            } else {
                out_idx = i;
            }
        }
        if (is_teacher) {
            const uint32_t want_out_c = is_teacher_pure ? 4u : 64u;
            if (inputs.size() != 1 || outputs.size() != 1 || packed_idx < 0 || out_idx < 0 ||
                inputs[packed_idx]->bits != 16 || outputs[out_idx]->bits != 16 ||
                outputs[out_idx]->dims.size() != 4 || outputs[out_idx]->dims[0] != 1 ||
                outputs[out_idx]->dims[3] != want_out_c ||
                !has_teacher_pack) {
                throw std::runtime_error("Teacher graph requires U16 [1,H,W,64->64] (hybrid) or [1,H,W,32->4] (pure) + cpu_front_back_weights.bin");
            }
        } else {
            if (packed_idx < 0 || s2d_idx < 0 || out_idx < 0 ||
                inputs[packed_idx]->bits != 16 || inputs[s2d_idx]->bits != 16) {
                throw std::runtime_error("Unexpected input/output tensors for Student V6/V7/V8 graph");
            }
            if (is_v8) {
                if (outputs[out_idx]->bits != 16 || outputs[out_idx]->dims != std::vector<uint32_t>{1, 256, 384, 96}) {
                    throw std::runtime_error("StudentV8 output tensor must be [1,256,384,96] U16");
                }
                if (state_in_idx >= 0 && state_out_idx >= 0) {
                    state_zp = uint16_t(std::clamp(inputs[state_in_idx]->zp, 0, 65535));
                    state_buf_a.resize(in_bufs[state_in_idx].size());
                    state_buf_b.resize(in_bufs[state_in_idx].size());
                    reset_state();
                }
            } else {
                if (inputs.size() != 2 || outputs.size() != 1 ||
                    outputs[out_idx]->bits != 16 || outputs[out_idx]->dims.size() != 4 ||
                    outputs[out_idx]->dims[0] != 1 || outputs[out_idx]->dims[1] != 192 || outputs[out_idx]->dims[2] != 320 ||
                    (outputs[out_idx]->dims[3] != 96 && outputs[out_idx]->dims[3] != 64)) {
                    throw std::runtime_error("Output tensor must be [1,192,320,96] (V7), [1,192,320,64] (V6), or [1,256,384,96] (V8)");
                }
            }
        }
        out_ch = int(outputs[out_idx]->dims[3]);
        out_scale = outputs[out_idx]->scale;
        out_zp = outputs[out_idx]->zp;

        // Inspect context binary: auto-discover graph name & bind exact tensor IDs
        auto bin = read_bytes(ctx_bin);
        {
            SystemContext binary_info{sys};
            qcheck(sys.systemContextCreate(&binary_info.handle), "systemContextCreate");
            const auto h = binary_info.handle;
            const QnnSystemContext_BinaryInfo_t* info = nullptr;
            Qnn_ContextBinarySize_t sz = 0;
            qcheck(sys.systemContextGetBinaryInfo(h, bin.data(), bin.size(), &info, &sz), "systemContextGetBinaryInfo");
            QnnSystemContext_GraphInfo_t* g = nullptr;
            if (info->version == QNN_SYSTEM_CONTEXT_BINARY_INFO_VERSION_3) g = info->contextBinaryInfoV3.graphs;
            else if (info->version == QNN_SYSTEM_CONTEXT_BINARY_INFO_VERSION_2) g = info->contextBinaryInfoV2.graphs;
            else g = info->contextBinaryInfoV1.graphs;
            if (!g) throw std::runtime_error("No graph found inside context.bin");

            auto bind_ids = [](Qnn_Tensor_t* arr, uint32_t cnt, std::vector<TensorRecord*>& dst) {
                for (uint32_t i = 0; i < cnt; ++i) {
                    const char* nm = arr[i].version == QNN_TENSOR_VERSION_1 ? arr[i].v1.name : arr[i].v2.name;
                    const uint32_t tid = arr[i].version == QNN_TENSOR_VERSION_1 ? arr[i].v1.id : arr[i].v2.id;
                    for (auto* x : dst) {
                        if (x->name == nm) x->t.v1.id = tid;
                    }
                }
            };
            if (g->version == QNN_SYSTEM_CONTEXT_GRAPH_INFO_VERSION_3) {
                graph_name = g->graphInfoV3.graphName ? g->graphInfoV3.graphName : "";
                bind_ids(g->graphInfoV3.graphInputs, g->graphInfoV3.numGraphInputs, inputs);
                bind_ids(g->graphInfoV3.graphOutputs, g->graphInfoV3.numGraphOutputs, outputs);
            } else if (g->version == QNN_SYSTEM_CONTEXT_GRAPH_INFO_VERSION_2) {
                graph_name = g->graphInfoV2.graphName ? g->graphInfoV2.graphName : "";
                bind_ids(g->graphInfoV2.graphInputs, g->graphInfoV2.numGraphInputs, inputs);
                bind_ids(g->graphInfoV2.graphOutputs, g->graphInfoV2.numGraphOutputs, outputs);
            } else {
                graph_name = g->graphInfoV1.graphName ? g->graphInfoV1.graphName : "";
                bind_ids(g->graphInfoV1.graphInputs, g->graphInfoV1.numGraphInputs, inputs);
                bind_ids(g->graphInfoV1.graphOutputs, g->graphInfoV1.numGraphOutputs, outputs);
            }
        }
        if (graph_name.empty()) throw std::runtime_error("Empty graph name in context.bin");

        qcheck(api.contextCreateFromBinary(backend, nullptr, nullptr, bin.data(), bin.size(), &context, nullptr),
               "contextCreateFromBinary");
        qcheck(api.graphRetrieve(context, graph_name.c_str(), &graph), "graphRetrieve");
        // Configure HTP BURST + RPC polling AFTER DSP session is opened by contextCreateFromBinary
        init_perf(opts, override_rpc_polling_us, override_rpc_control_latency_us);

        ion_in_ptrs.assign(inputs.size(), nullptr);
        ion_out_ptrs.assign(outputs.size(), nullptr);
        const bool want_ion = is_teacher && opts.value("zero_copy_ion", true) && ion_mgr.init(api, context);

        for (size_t i = 0; i < inputs.size(); ++i) {
            Qnn_Tensor_t t = inputs[i]->t;
            t.v1.clientBuf = {in_bufs[i].data(), uint32_t(in_bufs[i].size())};
            if (want_ion) {
                void* p = ion_mgr.register_tensor(t, inputs[i]->dims.data(), uint32_t(inputs[i]->dims.size()),
                                                  t.v1.dataType, in_bufs[i].size());
                if (p) ion_in_ptrs[i] = static_cast<uint8_t*>(p);
            }
            q_in.push_back(t);
        }
        for (size_t i = 0; i < outputs.size(); ++i) {
            Qnn_Tensor_t t = outputs[i]->t;
            t.v1.clientBuf = {out_bufs[i].data(), uint32_t(out_bufs[i].size())};
            if (want_ion) {
                void* p = ion_mgr.register_tensor(t, outputs[i]->dims.data(), uint32_t(outputs[i]->dims.size()),
                                                  t.v1.dataType, out_bufs[i].size());
                if (p) ion_out_ptrs[i] = static_cast<uint8_t*>(p);
            }
            q_out.push_back(t);
        }
        zero_copy_ion_active = (ion_mgr.registered_count() > 0);
        qnn_dep_check::audit_runtime_once(sdk / "QnnHtp.dll", is_teacher ? zero_copy_ion_active : true);
        load_ms = now_ms() - t0;
    }

    ~HexagonSession() {
        ion_mgr.release();
        if (perf_active && perf_id) perf.destroyPowerConfigId(perf_id);
        if (context) api.contextFree(context, nullptr);
        if (backend) api.backendFree(backend);
    }

    uint16_t* packed_ptr() {
        if (packed_idx >= 0 && packed_idx < int(ion_in_ptrs.size()) && ion_in_ptrs[size_t(packed_idx)])
            return reinterpret_cast<uint16_t*>(ion_in_ptrs[size_t(packed_idx)]);
        return reinterpret_cast<uint16_t*>(in_bufs[packed_idx].data());
    }
    uint16_t* s2d_ptr() { return s2d_idx >= 0 ? reinterpret_cast<uint16_t*>(in_bufs[s2d_idx].data()) : nullptr; }
    uint16_t* out_mut_ptr() {
        if (out_idx >= 0 && out_idx < int(ion_out_ptrs.size()) && ion_out_ptrs[size_t(out_idx)])
            return reinterpret_cast<uint16_t*>(ion_out_ptrs[size_t(out_idx)]);
        return reinterpret_cast<uint16_t*>(out_bufs[out_idx].data());
    }
    const uint16_t* out_ptr() const {
        if (out_idx >= 0 && out_idx < int(ion_out_ptrs.size()) && ion_out_ptrs[size_t(out_idx)])
            return reinterpret_cast<const uint16_t*>(ion_out_ptrs[size_t(out_idx)]);
        return reinterpret_cast<const uint16_t*>(out_bufs[out_idx].data());
    }
    uint16_t* unified_in_ptr(int gidx, universal_teacher::UniversalTeacherEngine::Slot& S) {
        const auto& slot = unified_graphs.at(size_t(gidx));
        return slot.ion_in_u16 ? slot.ion_in_u16 : S.npu_in.data();
    }
    uint16_t* unified_out_ptr(int gidx, universal_teacher::UniversalTeacherEngine::Slot& S) {
        const auto& slot = unified_graphs.at(size_t(gidx));
        return slot.ion_out_u16 ? slot.ion_out_u16 : S.npu_out.data();
    }
    const char* model_label() const {
        if (is_unified) {
            if (detected_htp_arch == 73u) {
                return (unified_preset_tag == "preset-a")
                    ? "DLSS 5 preset-a Unified 1x+2x Hexagon V73 Ladder (145.8M)"
                    : "DLSS 5 preset-b Unified 1x+2x Hexagon V73 Ladder (114.1M)";
            }
            return (unified_preset_tag == "preset-a")
                ? "DLSS 5 preset-a Unified 1x+2x Hexagon V81 Ladder (145.8M)"
                : "DLSS 5 preset-b Unified 1x+2x Hexagon V81 Ladder (114.1M)";
        }
        if (is_teacher) return is_teacher_pure ? "DLSS 5 preset-b Pure-Hexagon Teacher (114.1M)" : "DLSS 5 preset-b Hybrid Teacher (114.3M)";
        if (is_v8) return "StudentV8 Apex";
        return out_ch == 96 ? "StudentV7 Apex" : "StudentV6 HMX64";
    }

    template <class AbortPred>
    bool execute_unified_graph_abortable(int gidx, uint16_t* in_u16, uint32_t in_bytes,
                                         uint16_t* out_u16, uint32_t out_bytes,
                                         AbortPred&& should_abort) {
        ++execution_serial;
        const auto& slot = unified_graphs.at(size_t(gidx));
        Qnn_Tensor_t tin = slot.q_in;
        Qnn_Tensor_t tout = slot.q_out;
        if (slot.ion_in_u16) {
            if (in_u16 != slot.ion_in_u16) std::memcpy(slot.ion_in_u16, in_u16, in_bytes);
        } else {
            tin.v1.memType = QNN_TENSORMEMTYPE_RAW;
            tin.v1.clientBuf = {in_u16, in_bytes};
        }
        if (!slot.ion_out_u16) {
            tout.v1.memType = QNN_TENSORMEMTYPE_RAW;
            tout.v1.clientBuf = {out_u16, out_bytes};
        }
        const double start_ms = measured_graph_us ? now_ms() : 0.0;
        bool aborted = false;
        size_t stages_ran = 0;
        // Only the primary worker executes enhancement. Never wait for
        // optional motion work before submitting its next graph.
        struct GraphScope {
            std::atomic<bool>* flag;
            explicit GraphScope(std::atomic<bool>* f):flag(f) { if(flag) flag->store(true); }
            ~GraphScope() { if(flag) flag->store(false); }
        } active(enhancement_active);
        const auto rc = slot.partition
            ? slot.partition->execute_abortable(api, std::forward<AbortPred>(should_abort), &aborted, &stages_ran, &tin, &tout)
            : api.graphExecute(slot.handle, &tin, 1, &tout, 1, nullptr, nullptr);
        if (measured_graph_us) {
            const double us = (now_ms() - start_ms) * 1000.0;
            measured_graph_us->fetch_add(uint64_t(us + 0.5), std::memory_order_relaxed);
        }
        if (rc != QNN_SUCCESS) qcheck(rc, ("graphExecute:" + slot.name).c_str());
        if (aborted && slot.partition) {
            aborted_partition_runs.fetch_add(1, std::memory_order_relaxed);
            if (slot.partition->stage_count() > stages_ran) {
                aborted_partition_stages_saved.fetch_add(
                    uint64_t(slot.partition->stage_count() - stages_ran), std::memory_order_relaxed);
            }
            return false;
        }
        if (slot.ion_out_u16 && out_u16 != slot.ion_out_u16)
            std::memcpy(out_u16, slot.ion_out_u16, out_bytes);
        return true;
    }

    void execute_unified_graph(int gidx, uint16_t* in_u16, uint32_t in_bytes, uint16_t* out_u16, uint32_t out_bytes) {
        (void)execute_unified_graph_abortable(gidx, in_u16, in_bytes, out_u16, out_bytes, []() { return false; });
    }

    bool execute_unified_graph_async_probe(int gidx, uint16_t* in_u16, uint32_t in_bytes,
                                           uint16_t* out_u16, uint32_t out_bytes,
                                           double& out_enqueue_ms, double& out_total_ms,
                                           Qnn_ErrorHandle_t& out_rc) {
        out_enqueue_ms = 0.0;
        out_total_ms = 0.0;
        out_rc = QNN_GRAPH_ERROR_UNSUPPORTED_FEATURE;
        if (!api.graphExecuteAsync || unified_graphs.at(size_t(gidx)).partition) return false;
        ++execution_serial;
        const auto& slot = unified_graphs.at(size_t(gidx));
        Qnn_Tensor_t tin = slot.q_in;
        Qnn_Tensor_t tout = slot.q_out;
        if (slot.ion_in_u16) {
            if (in_u16 != slot.ion_in_u16) std::memcpy(slot.ion_in_u16, in_u16, in_bytes);
        } else {
            tin.v1.memType = QNN_TENSORMEMTYPE_RAW;
            tin.v1.clientBuf = {in_u16, in_bytes};
        }
        if (!slot.ion_out_u16) {
            tout.v1.memType = QNN_TENSORMEMTYPE_RAW;
            tout.v1.clientBuf = {out_u16, out_bytes};
        }
        struct AsyncWaiter {
            std::mutex mu;
            std::condition_variable cv;
            bool done = false;
            Qnn_ErrorHandle_t notify_err = QNN_SUCCESS;
        } waiter;
        auto notify_cb = [](void* param, Qnn_NotifyStatus_t status) {
            auto* w = static_cast<AsyncWaiter*>(param);
            {
                std::lock_guard<std::mutex> lk(w->mu);
                w->notify_err = status.error;
                w->done = true;
            }
            w->cv.notify_one();
        };
        const double t0 = now_ms();
        const Qnn_ErrorHandle_t rc = api.graphExecuteAsync(
            slot.handle, &tin, 1, &tout, 1, nullptr, nullptr, notify_cb, &waiter);
        const double t_enq = now_ms();
        out_enqueue_ms = t_enq - t0;
        out_rc = rc;
        if (rc != QNN_SUCCESS) return false;
        {
            std::unique_lock<std::mutex> lk(waiter.mu);
            waiter.cv.wait(lk, [&]() { return waiter.done; });
        }
        const double t_done = now_ms();
        out_total_ms = t_done - t0;
        out_rc = waiter.notify_err;
        if (slot.ion_out_u16 && out_u16 != slot.ion_out_u16) {
            std::memcpy(out_u16, slot.ion_out_u16, out_bytes);
        }
        return waiter.notify_err == QNN_SUCCESS;
    }

    void select_preset_polling(const unified_panel::LadderPreset& pr, bool use_defaults) {
        const bool pair = pr.is_2x && !pr.is_tile_ref && pr.pass1_idx == pr.pass2_idx;
        const bool short_320 = pair && unified_graphs.at(size_t(pr.pass1_idx)).short_320;
        const bool staged_single = !pr.is_2x && !pr.is_tile_ref && pr.pass1_idx >= 0 &&
            unified_graphs.at(size_t(pr.pass1_idx)).short_poll_640;
        set_rpc_polling_us_fast(overlay_extras::preset_poll_us(cfg_poll_us, use_defaults, short_320, pair,
                                                               staged_single));
    }

    bool set_rpc_polling_us_fast(uint32_t poll_us, double* out_call_us = nullptr, Qnn_ErrorHandle_t* out_rc = nullptr) {
        if (!perf_active || perf_id == 0) return false;
        if (poll_us == cur_active_poll_us && out_call_us == nullptr && out_rc == nullptr) return true;
        std::lock_guard<std::mutex> lk(perf_mu);
        if (poll_us == cur_active_poll_us && out_call_us == nullptr && out_rc == nullptr) return true;
        QnnHtpPerfInfrastructure_PowerConfig_t rpc = QNN_HTP_PERF_INFRASTRUCTURE_POWER_CONFIG_INIT;
        rpc.option = QNN_HTP_PERF_INFRASTRUCTURE_POWER_CONFIGOPTION_RPC_POLLING_TIME;
        rpc.rpcPollingTimeConfig = poll_us;
        const QnnHtpPerfInfrastructure_PowerConfig_t* arr[2] = {&rpc, nullptr};
        const double t0 = now_us();
        const Qnn_ErrorHandle_t rc = perf.setPowerConfig(perf_id, arr);
        const double dt = now_us() - t0;
        if (out_call_us) *out_call_us = dt;
        if (out_rc) *out_rc = rc;
        if (rc == QNN_SUCCESS) {
            cur_active_poll_us = poll_us;
            return true;
        }
        return false;
    }

    bool set_rpc_control_latency_us_fast(uint32_t lat_us, double* out_call_us = nullptr, Qnn_ErrorHandle_t* out_rc = nullptr) {
        if (!perf_active || perf_id == 0) return false;
        std::lock_guard<std::mutex> lk(perf_mu);
        QnnHtpPerfInfrastructure_PowerConfig_t c = QNN_HTP_PERF_INFRASTRUCTURE_POWER_CONFIG_INIT;
        c.option = QNN_HTP_PERF_INFRASTRUCTURE_POWER_CONFIGOPTION_RPC_CONTROL_LATENCY;
        c.rpcControlLatencyConfig = lat_us;
        const QnnHtpPerfInfrastructure_PowerConfig_t* arr[2] = {&c, nullptr};
        const double t0 = now_us();
        const Qnn_ErrorHandle_t rc = perf.setPowerConfig(perf_id, arr);
        const double dt = now_us() - t0;
        if (out_call_us) *out_call_us = dt;
        if (out_rc) *out_rc = rc;
        return rc == QNN_SUCCESS;
    }

    void execute_buffers(uint16_t* in_u16, uint32_t in_bytes, uint16_t* out_u16, uint32_t out_bytes) {
        Qnn_Tensor_t tin = q_in[packed_idx];
        Qnn_Tensor_t tout = q_out[out_idx];
        uint8_t* ion_in = (packed_idx >= 0 && packed_idx < int(ion_in_ptrs.size())) ? ion_in_ptrs[size_t(packed_idx)] : nullptr;
        uint8_t* ion_out = (out_idx >= 0 && out_idx < int(ion_out_ptrs.size())) ? ion_out_ptrs[size_t(out_idx)] : nullptr;
        if (ion_in) {
            if (reinterpret_cast<uint8_t*>(in_u16) != ion_in) std::memcpy(ion_in, in_u16, in_bytes);
        } else {
            tin.v1.memType = QNN_TENSORMEMTYPE_RAW;
            tin.v1.clientBuf = {in_u16, in_bytes};
        }
        if (ion_out) {
            qcheck(api.graphExecute(graph, &tin, 1, &tout, 1, nullptr, nullptr), "graphExecute");
            if (reinterpret_cast<uint8_t*>(out_u16) != ion_out) std::memcpy(out_u16, ion_out, out_bytes);
            return;
        }
        tout.v1.memType = QNN_TENSORMEMTYPE_RAW;
        tout.v1.clientBuf = {out_u16, out_bytes};
        qcheck(api.graphExecute(graph, &tin, 1, &tout, 1, nullptr, nullptr), "graphExecute");
    }

    void reset_state() {
        if (state_buf_a.empty()) return;
        std::fill_n(reinterpret_cast<uint16_t*>(state_buf_a.data()), state_buf_a.size() / 2, state_zp);
        std::fill_n(reinterpret_cast<uint16_t*>(state_buf_b.data()), state_buf_b.size() / 2, state_zp);
        state_flip = false;
    }

    void execute() {
        if (is_v8 && state_in_idx >= 0 && state_out_idx >= 0 && !state_buf_a.empty()) {
            auto& s_in = state_flip ? state_buf_b : state_buf_a;
            auto& s_out = state_flip ? state_buf_a : state_buf_b;
            q_in[state_in_idx].v1.clientBuf = {s_in.data(), uint32_t(s_in.size())};
            q_out[state_out_idx].v1.clientBuf = {s_out.data(), uint32_t(s_out.size())};
        }
        qcheck(api.graphExecute(graph, q_in.data(), uint32_t(q_in.size()),
                                q_out.data(), uint32_t(q_out.size()), nullptr, nullptr),
               "graphExecute");
        if (is_v8 && state_in_idx >= 0 && state_out_idx >= 0 && !state_buf_a.empty()) {
            state_flip = !state_flip;
        }
    }

    Json power_audit_json() const {
        std::lock_guard<std::mutex> lk(perf_mu);
        const uint32_t current_poll = cur_active_poll_us.load();
        Json opts_arr = Json::array();
        for (const auto& o : power_audit.options) {
            opts_arr.push_back({
                {"name", o.name},
                {"compiled", o.compiled},
                {"submitted", o.submitted},
                {"requested_value", o.requested_value},
                {"detail", o.detail},
                {"rc", o.rc},
                {"accepted", o.accepted},
            });
        }
        return Json{
            {"infra_available", power_audit.infra_available},
            {"create_id_rc", power_audit.create_id_rc},
            {"perf_id", power_audit.perf_id},
            {"current_rpc_polling_us", current_poll == 0xFFFFFFFFu ? -1 : int(current_poll)},
            {"options", opts_arr},
            {"idle_relaxed", power_audit.idle_relaxed},
            {"deadline", {
                {"active_budget_hz", deadline_rate},
                {"duty_active", duty_active}, {"blocked", deadline.blocked},
                {"entries", duty_entries}, {"exits", duty_exits},
                {"vote_errors", duty_errors}, {"last_rc", duty_last_rc},
                {"switch_ms_total", duty_switch_ms},
                {"inference_frames", deadline_frames}, {"misses", deadline_misses},
                {"duty_frames", duty_frames}, {"baseline_qnn_ms", deadline.baseline_qnn},
                {"baseline_p95_ms", deadline.baseline_tail},
            }},
            {"relax_transitions", power_audit.relax_transitions},
            {"restore_transitions", power_audit.restore_transitions},
            {"last_relax_dcvs_rc", power_audit.last_relax_dcvs_rc},
            {"last_relax_rpc_rc", power_audit.last_relax_rpc_rc},
            {"last_restore_dcvs_rc", power_audit.last_restore_dcvs_rc},
            {"last_restore_rpc_rc", power_audit.last_restore_rpc_rc},
            {"last_relax_ms", power_audit.last_relax_ms},
            {"last_restore_ms", power_audit.last_restore_ms},
        };
    }

    bool is_idle_power_relaxed() const {
        std::lock_guard<std::mutex> lk(perf_mu);
        return power_audit.idle_relaxed;
    }

    // Called under perf_mu. Keep the normal MAX target and allow the driver
    // to lower clocks between jobs. No RPC changes or per-frame power votes.
    QnnHtpPerfInfrastructure_PowerConfig_t active_vote(bool duty) const {
        QnnHtpPerfInfrastructure_PowerConfig_t c = QNN_HTP_PERF_INFRASTRUCTURE_POWER_CONFIG_INIT;
        c.option = QNN_HTP_PERF_INFRASTRUCTURE_POWER_CONFIGOPTION_DCVS_V3;
        auto& v = c.dcvsV3Config;
        v.contextId = perf_id;
        v.setDcvsEnable = 1;
        v.dcvsEnable = duty;
        v.powerMode = duty ? QNN_HTP_PERF_INFRASTRUCTURE_POWERMODE_DUTY_CYCLE_MODE
                           : QNN_HTP_PERF_INFRASTRUCTURE_POWERMODE_PERFORMANCE_MODE;
        v.setSleepLatency = v.setSleepDisable = 1;
        v.sleepLatency = cfg_sleep_latency_us;
        v.sleepDisable = !duty;
        v.setBusParams = v.setCoreParams = 1;
        v.busVoltageCornerMin = v.coreVoltageCornerMin =
            duty ? DCVS_VOLTAGE_VCORNER_SVS2 : DCVS_VOLTAGE_VCORNER_MAX_VOLTAGE_CORNER;
        v.busVoltageCornerTarget = v.coreVoltageCornerTarget = DCVS_VOLTAGE_VCORNER_MAX_VOLTAGE_CORNER;
        v.busVoltageCornerMax = v.coreVoltageCornerMax = DCVS_VOLTAGE_VCORNER_MAX_VOLTAGE_CORNER;
        return c;
    }

    void set_duty_locked(bool requested) {
        if (requested == duty_active || power_audit.idle_relaxed || !burst_accepted) return;
        const auto cfg = active_vote(requested);
        const QnnHtpPerfInfrastructure_PowerConfig_t* arr[] = {&cfg, nullptr};
        const double start = now_ms();
        duty_last_rc = perf.setPowerConfig(perf_id, arr);
        duty_switch_ms += now_ms() - start;
        if (duty_last_rc != QNN_SUCCESS) {
            ++duty_errors;
            deadline.blocked = true;
            return;
        }
        duty_active = requested;
        if (requested) ++duty_entries;
        else ++duty_exits;
    }

    void select_deadline_preset(int idx, int hz) {
        // Only the display worker changes the selected preset. Avoid
        // contending with the async producer while the guard is suspended.
        if (idx < 0 && deadline_preset < 0) return;
        std::lock_guard<std::mutex> lk(perf_mu);
        if (deadline_preset != idx || deadline_rate != hz) {
            deadline = {};
            set_duty_locked(false);
            // Retry a failed exit on the next frame, even if disabled.
            if (duty_active) return;
            deadline_preset = idx;
            deadline_rate = hz;
        } else if (duty_active && deadline.blocked) {
            set_duty_locked(false);
        }
    }

    overlay_extras::DeadlineState observe_deadline(int hz, double elapsed, double qnn) {
        using State = overlay_extras::DeadlineState;
        std::lock_guard<std::mutex> lk(perf_mu);
        if (power_audit.idle_relaxed) return State::Idle;
        if (!burst_accepted) return State::Unavailable;
        if (!hz || deadline_preset < 0 || hz != deadline_rate || qnn <= 0)
            return duty_active ? State::Duty : State::Burst;
        const double budget = 1000.0 / hz;
        ++deadline_frames;
        if (elapsed > budget) ++deadline_misses;
        if (duty_active) ++duty_frames;
        set_duty_locked(deadline.observe(duty_active, budget, elapsed, qnn));
        if (duty_active) return State::Duty;
        return deadline.blocked ? State::Fallback : State::Burst;
    }

    // Async-safe Duty-Cycle DCVS toggle: keeps target/max at MAX while allowing
    // Hexagon to drop to SVS2 and sleep between dispatches.
    void set_async_duty_mode(bool want_duty) {
        std::lock_guard<std::mutex> lk(perf_mu);
        if (!perf_active || perf_id == 0 || power_audit.idle_relaxed || !burst_accepted) return;
        if (deadline_preset >= 0) return; // Sync deadline guard owns duty state.
        set_duty_locked(want_duty);
    }

    // Default-on idle relaxation. The producer restores BURST before new inference.
    bool set_idle_power_relaxed(bool relax) {
        std::lock_guard<std::mutex> lk(perf_mu);
        if (!perf_active || perf_id == 0) return false;
        if (power_audit.idle_relaxed == relax) return true;
        const double t0 = now_ms();
        auto submit_one = [&](const QnnHtpPerfInfrastructure_PowerConfig_t& cfg) -> Qnn_ErrorHandle_t {
            const QnnHtpPerfInfrastructure_PowerConfig_t* arr[2] = {&cfg, nullptr};
            return perf.setPowerConfig(perf_id, arr);
        };
        if (relax) {
            QnnHtpPerfInfrastructure_PowerConfig_t dcvs = QNN_HTP_PERF_INFRASTRUCTURE_POWER_CONFIG_INIT;
            dcvs.option = QNN_HTP_PERF_INFRASTRUCTURE_POWER_CONFIGOPTION_DCVS_V3;
            dcvs.dcvsV3Config.contextId = perf_id;
            dcvs.dcvsV3Config.setDcvsEnable = 1;
            dcvs.dcvsV3Config.dcvsEnable = 1;
            dcvs.dcvsV3Config.powerMode = QNN_HTP_PERF_INFRASTRUCTURE_POWERMODE_ADJUST_UP_DOWN;
            dcvs.dcvsV3Config.setSleepLatency = 1;
            dcvs.dcvsV3Config.sleepLatency = 1000u;
            dcvs.dcvsV3Config.setSleepDisable = 1;
            dcvs.dcvsV3Config.sleepDisable = 0;
            dcvs.dcvsV3Config.setBusParams = 1;
            dcvs.dcvsV3Config.busVoltageCornerMin = DCVS_VOLTAGE_VCORNER_SVS2;
            dcvs.dcvsV3Config.busVoltageCornerTarget = DCVS_VOLTAGE_VCORNER_NOM;
            dcvs.dcvsV3Config.busVoltageCornerMax = DCVS_VOLTAGE_VCORNER_MAX_VOLTAGE_CORNER;
            dcvs.dcvsV3Config.setCoreParams = 1;
            dcvs.dcvsV3Config.coreVoltageCornerMin = DCVS_VOLTAGE_VCORNER_SVS2;
            dcvs.dcvsV3Config.coreVoltageCornerTarget = DCVS_VOLTAGE_VCORNER_NOM;
            dcvs.dcvsV3Config.coreVoltageCornerMax = DCVS_VOLTAGE_VCORNER_MAX_VOLTAGE_CORNER;
            const Qnn_ErrorHandle_t rc_dcvs = submit_one(dcvs);
            if (rc_dcvs == QNN_SUCCESS) {
                if (duty_active) ++duty_exits;
                duty_active = false;
                deadline = {};
            }

            QnnHtpPerfInfrastructure_PowerConfig_t rpc = QNN_HTP_PERF_INFRASTRUCTURE_POWER_CONFIG_INIT;
            rpc.option = QNN_HTP_PERF_INFRASTRUCTURE_POWER_CONFIGOPTION_RPC_POLLING_TIME;
            rpc.rpcPollingTimeConfig = 0u;
            const Qnn_ErrorHandle_t rc_rpc = submit_one(rpc);
            if (rc_rpc == QNN_SUCCESS) cur_active_poll_us = 0u;

            power_audit.last_relax_dcvs_rc = uint64_t(rc_dcvs);
            power_audit.last_relax_rpc_rc = uint64_t(rc_rpc);
            power_audit.last_relax_ms = now_ms() - t0;
            ++power_audit.relax_transitions;
            power_audit.idle_relaxed = true;
            return (rc_dcvs == QNN_SUCCESS) && (rc_rpc == QNN_SUCCESS);
        } else {
            Qnn_ErrorHandle_t rc_rpc = QNN_SUCCESS;
            {
                QnnHtpPerfInfrastructure_PowerConfig_t rpc = QNN_HTP_PERF_INFRASTRUCTURE_POWER_CONFIG_INIT;
                rpc.option = QNN_HTP_PERF_INFRASTRUCTURE_POWER_CONFIGOPTION_RPC_POLLING_TIME;
                rpc.rpcPollingTimeConfig = cfg_poll_us;
                rc_rpc = submit_one(rpc);
                if (rc_rpc == QNN_SUCCESS) cur_active_poll_us = cfg_poll_us;
            }
            if (cfg_rpc_control_latency_us >= 0 && rpc_control_latency_accepted) {
                QnnHtpPerfInfrastructure_PowerConfig_t cl = QNN_HTP_PERF_INFRASTRUCTURE_POWER_CONFIG_INIT;
                cl.option = QNN_HTP_PERF_INFRASTRUCTURE_POWER_CONFIGOPTION_RPC_CONTROL_LATENCY;
                cl.rpcControlLatencyConfig = uint32_t(cfg_rpc_control_latency_us);
                submit_one(cl);
            }
            Qnn_ErrorHandle_t rc_dcvs = QNN_SUCCESS;
            if (cfg_dcvs_burst) {
                rc_dcvs = submit_one(active_vote(false));
                burst_accepted = rc_dcvs == QNN_SUCCESS;
                if (burst_accepted && duty_active) {
                    duty_active = false;
                    ++duty_exits;
                    deadline = {};
                }
            }
            if (hmx_timeout_accepted && cfg_hmx_timeout_us > 0) {
                QnnHtpPerfInfrastructure_PowerConfig_t hmx = QNN_HTP_PERF_INFRASTRUCTURE_POWER_CONFIG_INIT;
                hmx.option = QNN_HTP_PERF_INFRASTRUCTURE_POWER_CONFIGOPTION_HMX_TIMEOUT_INTERVAL_US;
                hmx.hmxTimeoutIntervalUsConfig = cfg_hmx_timeout_us;
                submit_one(hmx);
            }
            power_audit.last_restore_dcvs_rc = uint64_t(rc_dcvs);
            power_audit.last_restore_rpc_rc = uint64_t(rc_rpc);
            power_audit.last_restore_ms = now_ms() - t0;
            ++power_audit.restore_transitions;
            power_audit.idle_relaxed = false;
            return (rc_dcvs == QNN_SUCCESS) && (rc_rpc == QNN_SUCCESS);
        }
    }

private:
    void init_perf(const Json& opts, int override_rpc_polling_us = -1, int override_rpc_control_latency_us = -1) {
        std::lock_guard<std::mutex> lk(perf_mu);
        cfg_poll_us = (override_rpc_polling_us >= 0)
            ? uint32_t(override_rpc_polling_us)
            : opts.value("rpc_polling_us", 1000u);
        cur_active_poll_us = 0xFFFFFFFFu;
        cfg_rpc_control_latency_us = override_rpc_control_latency_us;
        rpc_control_latency_accepted = false;
        cfg_dcvs_burst = opts.value("dcvs_burst", true);
        cfg_sleep_latency_us = opts.value("sleep_latency_us", 10u);
        cfg_hmx_timeout_us = opts.value("hmx_timeout_us", 30000u);
        power_audit = PowerAuditReport{};

        if (override_rpc_polling_us < 0 && cfg_poll_us == 0 && cfg_rpc_control_latency_us < 0 &&
            !cfg_dcvs_burst && cfg_hmx_timeout_us == 0) {
            return;
        }
        QnnDevice_Infrastructure_t raw = nullptr;
        if (api.deviceGetInfrastructure(&raw) != QNN_SUCCESS || !raw) return;
        auto* p = reinterpret_cast<QnnHtpDevice_Infrastructure_t*>(raw);
        if (p->infraType != QNN_HTP_DEVICE_INFRASTRUCTURE_TYPE_PERF) return;
        perf = p->perfInfra;
        power_audit.infra_available = true;
        const Qnn_ErrorHandle_t cid_rc = perf.createPowerConfigId(0, 0, &perf_id);
        power_audit.create_id_rc = uint64_t(cid_rc);
        power_audit.perf_id = perf_id;
        if (cid_rc != QNN_SUCCESS) return;
        perf_active = true;

        auto submit_one = [&](const char* name, uint64_t req_val, const std::string& detail,
                              const QnnHtpPerfInfrastructure_PowerConfig_t& cfg) -> bool {
            const QnnHtpPerfInfrastructure_PowerConfig_t* arr[2] = {&cfg, nullptr};
            const Qnn_ErrorHandle_t rc = perf.setPowerConfig(perf_id, arr);
            const bool ok = (rc == QNN_SUCCESS);
            power_audit.options.push_back(PowerOptionAudit{name, true, true, req_val, detail, uint64_t(rc), ok});
            return ok;
        };

        // Always submit RPC_POLLING_TIME explicitly (including 0 us) so process-wide FastRPC polling
        // never inherits a stale value from an earlier session in the same process.
        {
            QnnHtpPerfInfrastructure_PowerConfig_t c = QNN_HTP_PERF_INFRASTRUCTURE_POWER_CONFIG_INIT;
            c.option = QNN_HTP_PERF_INFRASTRUCTURE_POWER_CONFIGOPTION_RPC_POLLING_TIME;
            c.rpcPollingTimeConfig = cfg_poll_us;
            if (submit_one("RPC_POLLING_TIME", cfg_poll_us,
                           std::to_string(cfg_poll_us) + "us", c)) {
                cur_active_poll_us = cfg_poll_us;
            }
        }

        if (cfg_rpc_control_latency_us >= 0) {
            QnnHtpPerfInfrastructure_PowerConfig_t c = QNN_HTP_PERF_INFRASTRUCTURE_POWER_CONFIG_INIT;
            c.option = QNN_HTP_PERF_INFRASTRUCTURE_POWER_CONFIGOPTION_RPC_CONTROL_LATENCY;
            c.rpcControlLatencyConfig = uint32_t(cfg_rpc_control_latency_us);
            rpc_control_latency_accepted = submit_one(
                "RPC_CONTROL_LATENCY", uint64_t(cfg_rpc_control_latency_us),
                std::to_string(cfg_rpc_control_latency_us) + "us", c);
        } else {
            power_audit.options.push_back(PowerOptionAudit{"RPC_CONTROL_LATENCY", true, false, 0, "disabled", 0, false});
        }

        if (cfg_dcvs_burst) {
            const auto c = active_vote(false);
            burst_accepted = submit_one("DCVS_V3", 1,
                       "dcvsEnable=0,PERFORMANCE_MODE,sleepDisable=1,sleepLatency=" +
                       std::to_string(cfg_sleep_latency_us) + "us,bus=MAX,core=MAX", c);
        } else {
            power_audit.options.push_back(PowerOptionAudit{"DCVS_V3", true, false, 0, "disabled", 0, false});
        }

        // NOTE: QNN_HTP_PERF_INFRASTRUCTURE_POWER_CONFIGOPTION_HMX_TIMEOUT_INTERVAL_US is a C enum (value 4),
        // NOT a preprocessor macro — do not guard with #ifdef. Submit individually so unsupported firmware
        // reports its exact status without rejecting RPC_POLLING_TIME or DCVS_V3.
        if (cfg_hmx_timeout_us > 0) {
            QnnHtpPerfInfrastructure_PowerConfig_t c = QNN_HTP_PERF_INFRASTRUCTURE_POWER_CONFIG_INIT;
            c.option = QNN_HTP_PERF_INFRASTRUCTURE_POWER_CONFIGOPTION_HMX_TIMEOUT_INTERVAL_US;
            c.hmxTimeoutIntervalUsConfig = cfg_hmx_timeout_us;
            hmx_timeout_accepted = submit_one("HMX_TIMEOUT_INTERVAL_US", cfg_hmx_timeout_us,
                                              std::to_string(cfg_hmx_timeout_us) + "us", c);
        } else {
            power_audit.options.push_back(PowerOptionAudit{"HMX_TIMEOUT_INTERVAL_US", true, false, 0, "disabled", 0, false});
        }
        // NOTE: Do NOT set ADAPTIVE_POLLING_TIME (causes +10.2 ms regression on >=14 ms graphs on V81).
        power_audit.options.push_back(PowerOptionAudit{"ADAPTIVE_POLLING_TIME", true, false, 0, "disabled", 0, false});
    }
};

#include "motion_session.hpp"

// Defer waking V81 until cache lookup has proved a graph must run.
// Both a partial mixed-pair hit and a tiled reference still need active votes.
struct FramePower {
    bool relax, poll, defaults;
    std::atomic<uint64_t>& restores;
    int thermal_poll_us;

    void activate(HexagonSession& hex, const unified_panel::LadderPreset& pr) const {
        if (relax && hex.is_idle_power_relaxed() && hex.set_idle_power_relaxed(false))
            restores.fetch_add(1, std::memory_order_relaxed);
        if (poll) {
            if (defaults && thermal_poll_us >= 0) hex.set_rpc_polling_us_fast(uint32_t(thermal_poll_us));
            else hex.select_preset_polling(pr, defaults);
        }
    }
};

struct AnyStudentEngine {
    neural::Sequence recurrence;
    HexagonSession& hex;
    std::unique_ptr<universal_overlay::UniversalEngine> v7;
    std::unique_ptr<universal_v8::UniversalV8Engine> v8;
    std::unique_ptr<universal_teacher::UniversalTeacherEngine> teacher;
    std::vector<std::unique_ptr<universal_teacher::UniversalTeacherEngine>> unified_engines;
    std::unique_ptr<universal_teacher::UniversalTeacherEngine> ref4k_canvas;
    std::vector<float> u_delta1;
    std::vector<float> u_proxy_hi;
    std::vector<float> u_next_hi;
    overlay_extras::LastNpuInput last_sync_input;
    overlay_extras::WhitePointAnchorTracker sync_wp_tracker;
    overlay_extras::WhitePointConfig sync_wp_cfg{};
    int live_sync_wp_pct = 100;
    int foveated_preset = -1;
    foveated::Plan focus_plan{};
    unified_panel::LadderPreset working_pair{};
    std::string working_label, density_label;
    std::string protected_center() const {
        if (!focus_plan.active() || focus_plan.second.graph>=0) return {};
        auto span=[](const foveated::Axis& a) {
            return std::to_string(std::lround(100*(a.right-a.left)/a.reference))+"%";
        };
        return span(focus_plan.first.map.x)+" x "+span(focus_plan.first.map.y);
    }

    const unified_panel::LadderPreset& working(int idx) const {
        return idx==foveated_preset && focus_plan.second.graph>=0
            ? working_pair : hex.unified_presets.at(idx);
    }
    bool reused_sync_first_only = false;
    // One extra raw correction for a repeated scene interrupted by a short
    // change. No allocation/copy for a stream of distinct inputs. The normal
    // graph slot and its ION output remain the primary entry.
    struct ReturnCache {
        std::vector<float> coarse, base, bridge;
        std::vector<uint16_t> raw;
        bool repeated=false, swapped=false;
        unsigned remaining=0;
        void invalidate() { repeated=swapped=false; remaining=0; }

        bool matches(const overlay_extras::LastNpuInput& key, int preset, uint64_t execution,
                     const std::vector<float>& first, const std::vector<float>& last,
                     bool mixed, int wp_milli = 1000) const {
            return remaining && (!mixed || key.matches(preset, execution, coarse, first, wp_milli)) &&
                   key.matches(preset, execution, base, last, wp_milli);
        }

        // Retain only the unfiltered correction. Neither a temporal edit nor a published
        // image is safe to replay. A stream of unique frames makes no cache copies.
        void miss(const uint16_t* data, size_t count, const std::vector<float>& last,
                  const std::vector<float>* first, const std::vector<float>* pass2) {
            if (remaining) --remaining;
            if (repeated && !remaining) {
                raw.assign(data, data + count);
                base = last;
                if (first) coarse = *first;
                if (pass2) bridge = *pass2;
                remaining = 4;
            }
            repeated = false;
        }
    } recent;
    std::vector<float> ref4k_proxy0_;
    std::vector<float> ref4k_cur_rgb_;
    std::vector<float> ref4k_pass1_delta_;
    std::vector<float> ref4k_pass2_delta_;
    std::vector<float> ref4k_g_proxy_;
    std::vector<float> ref4k_g_delta_;
    std::vector<float> ref4k_g_delta_4k_;
    std::vector<float> ref4k_g_low_4k_;
    std::vector<float> ref4k_blur_tmp_;
    std::vector<float> ref4k_tile_proxy_;
    std::vector<float> ref4k_tile_delta_;
    std::vector<float> ref4k_tile_low_;
    std::vector<float> ref4k_tile_blur_tmp_;
    std::vector<float> ref4k_acc_rgb_;
    std::vector<float> ref4k_acc_w_;

    explicit AnyStudentEngine(HexagonSession& session) : hex(session) {
        if (hex.is_unified) {
            unified_engines.reserve(hex.unified_graphs.size());
            for (const auto& g : hex.unified_graphs) {
                using Engine = universal_teacher::UniversalTeacherEngine;
                const Engine::UnifiedIO io{g.ion_in_u16 != nullptr, g.ion_out_u16 != nullptr};
                unified_engines.push_back(std::make_unique<Engine>(g.weights_path, true, io));
            }
        } else if (hex.is_teacher) {
            teacher = std::make_unique<universal_teacher::UniversalTeacherEngine>(hex.model_dir);
        } else if (hex.is_v8) {
            v8 = std::make_unique<universal_v8::UniversalV8Engine>();
        } else {
            v7 = std::make_unique<universal_overlay::UniversalEngine>(hex.out_ch);
        }
    }

    void configure(int w, int h) {
        if (w != last_w || h != last_h) {
            recurrence.reset();
            focus_plan = {};
            working_label.clear();
            density_label.clear();
            foveated_preset = -1; // configure() rebuilds all uniform tables below.
            last_sync_input = {};
            recent.invalidate();
            hex.reset_state();
            last_w = w; last_h = h;
        }
        if (hex.is_unified) {
            for (auto& e : unified_engines) e->configure(w, h);
        } else if (teacher) teacher->configure(w, h);
        else if (v8) v8->configure(w, h);
        else v7->configure(w, h);
    }

    int last_w = 0, last_h = 0;

    // Call only at a frame boundary with the producer paused. Never change the
    // user's chosen preset, even when a smaller installed graph does the work.
    void set_foveation(int selected,bool sync,int passes,foveated::Settings settings) {
        const auto& presets=hex.unified_presets;
        auto size=[&](int i) {
            return foveated::Grid{unified_engines[i]->grid_w(),unified_engines[i]->grid_h()};
        };
        foveated::Plan plan;
        int next=foveated::resolve(presets,unified_engines,selected,sync,passes,
                                  last_w,last_h,settings,plan.first.map);
        if (next>=0) {
            plan.first.graph=presets[next].pass1_idx;
            plan.first.density=presets[selected].pass1_idx;
        } else if (passes==1) {
            plan=foveated::plan_pair(presets,size,selected,last_w,last_h,settings,sync);
            if (plan.active()) next=selected;
        }
        if (next<0 && foveated_preset<0) return;

        // Even a uniform second leg owns bridge tables which depend on the first.
        auto configure_leg=[&](const foveated::Leg& leg,bool restore) {
            if (leg.graph<0 || (restore && (leg.graph==plan.first.graph || leg.graph==plan.second.graph))) return;
            unified_engines[leg.graph]->configure_layout(last_w,last_h,
                !restore && leg.warped() ? &leg.map : nullptr);
        };
        configure_leg(focus_plan.first,true);
        if (!focus_plan.shared()) configure_leg(focus_plan.second,true);
        configure_leg(plan.first,false);
        if (!plan.shared()) configure_leg(plan.second,false);
        focus_plan=plan;
        foveated_preset=next;
        working_label.clear();
        density_label.clear();
        if (plan.second.graph>=0) {
            // The display and producer share this immutable pair between flushes.
            // Preferences and the ladder keep the original selection.
            working_pair=presets[selected];
            const int a=working_pair.pass1_idx=plan.first.graph;
            const int b=working_pair.pass2_idx=plan.second.graph;
            auto width=[&](int i){return std::to_string(size(i).w);};
            working_pair.gop=hex.unified_graphs[a].gop+hex.unified_graphs[b].gop;
            working_pair.id="2x_"+width(a)+(a==b ? "" : "_"+width(b));
            working_label=width(a)+">"+width(b);
            density_label=width(plan.first.density)+">"+width(plan.second.warped()?plan.second.density:b);
        }
        reset_temporal(); // Also invalidates both exact-input caches and the bridge.
    }

    // Diagnostic views are applied only to the display buffer, after snapshotting.
    using Inputs = std::array<std::vector<float>,2>;
    void inspect_foveation(foveated::Settings s,uint8_t* dst,int pitch,returnal_fast::ThreadPool& pool,
                           const Inputs* published=nullptr,const hexen_hdr::HdrSurfaceParams* hdr=nullptr) {
        if (foveated_preset<0 || (!s.preview && !s.outline)) return;
        const auto& first=focus_plan.first;
        const auto& second=focus_plan.second;
        const bool pass2=s.preview==2 && second.graph>=0;
        const auto& view=pass2 ? second : first;
        const int w=last_w,h=last_h;
        if (s.preview) {
            auto& e=*unified_engines[view.graph];
            // The Sync decoder swaps the fine baseline back into the slot.
            // Returning frames retain their own coarse and corrected inputs.
            const bool coarse=recent.swapped && second.graph>=0 && !focus_plan.shared();
            const auto& proxy=published ? (*published)[pass2] :
                pass2 ? (recent.swapped ? recent.bridge : u_proxy_hi) :
                coarse ? recent.coarse : e.slot(0).proxy;
            if (proxy.size()!=size_t(e.grid_w())*e.grid_h()*3) return;
            pool.parallel_for([&](int band,int bands) {
                for (int y=h*band/bands; y<h*(band+1)/bands; ++y) {
                    const int gy=e.off_y()+y*e.fit_h()/h;
                    const float* src=proxy.data()+3*(gy*e.grid_w()+e.off_x());
                    if (hdr) {
                        uint8_t* line = dst + size_t(y) * size_t(pitch);
                        const float ws = hdr->sdr_white_scale;
                        int start=0;
                        for (int i=0;i<e.fit_w();++i,src+=3) {
                            const int end=((i+1)*w+e.fit_w()-1)/e.fit_w();
                            const float r = hexen_hdr::perceptual_s_inv(std::clamp(src[0],0.f,1.f)) * ws;
                            const float g = hexen_hdr::perceptual_s_inv(std::clamp(src[1],0.f,1.f)) * ws;
                            const float b = hexen_hdr::perceptual_s_inv(std::clamp(src[2],0.f,1.f)) * ws;
                            for (int x=start;x<end;++x) overlay_extras::OverlayPostView::write_rgba16f_pixel(line,x,r,g,b);
                            start=end;
                        }
                    } else {
                        auto* line=reinterpret_cast<uint32_t*>(dst+size_t(y)*pitch);
                        auto channel=[](float v){return uint32_t(std::clamp(v*255.f+.5f,0.f,255.f));};
                        int start=0;
                        for (int i=0;i<e.fit_w();++i,src+=3) {
                            const int end=((i+1)*w+e.fit_w()-1)/e.fit_w();
                            std::fill(line+start,line+end,0xff000000u|(channel(src[0])<<16)|
                                      (channel(src[1])<<8)|channel(src[2]));
                            start=end;
                        }
                    }
                }
            });
        }
        if (!s.outline) return;
        // Project both rectangles from scene coordinates through the displayed map.
        auto rect=[&](const foveated::Leg& leg) {
            const auto& x=leg.map.x;
            const auto& y=leg.map.y;
            auto bound=[&](const foveated::Axis& a,const foveated::Axis& shown,int n,double edge) {
                double t=edge/a.reference;
                if (s.preview && view.warped()) t=shown.transform(t*shown.reference,false)/shown.work;
                return std::clamp(int(std::lround(t*n)),0,n-1);
            };
            return RECT{bound(x,view.map.x,w,x.left),bound(y,view.map.y,h,y.left),
                        bound(x,view.map.x,w,x.right),bound(y,view.map.y,h,y.right)};
        };
        const bool one=s.outline&1;
        const bool two=(s.outline&2) && second.warped();
        const RECT a=rect(first);
        auto draw=[&](RECT r,uint32_t ink,bool overlap) {
            const float ws = hdr ? hdr->sdr_white_scale : 1.0f;
            const float ir = hexen_hdr::perceptual_s_inv(float((ink >> 16) & 0xFFu) / 255.0f) * ws;
            const float ig = hexen_hdr::perceptual_s_inv(float((ink >> 8) & 0xFFu) / 255.0f) * ws;
            const float ib = hexen_hdr::perceptual_s_inv(float(ink & 0xFFu) / 255.0f) * ws;
            for (int y=r.top;y<=r.bottom;++y) {
                uint8_t* raw_line = dst + size_t(y) * size_t(pitch);
                auto* line=reinterpret_cast<uint32_t*>(raw_line);
                auto pixel=[&](int x) {
                    if (overlap && ((x+y)/7)%2 && x>=a.left && x<=a.right && y>=a.top && y<=a.bottom &&
                        (x==a.left || x==a.right || y==a.top || y==a.bottom)) return;
                    if (hdr) overlay_extras::OverlayPostView::write_rgba16f_pixel(raw_line,x,ir,ig,ib);
                    else line[x]=ink;
                };
                if (y==r.top || y==r.bottom) for (int x=r.left;x<=r.right;++x) pixel(x);
                else { pixel(r.left); pixel(r.right); }
            }
        };
        if (one) draw(a,0xff44ffedu,false);
        if (two) draw(rect(second),0xffffb544u,one);
    }

    void reset_temporal() {
        recurrence.reset();
        last_sync_input = {};
        sync_wp_tracker.reset();
        recent.invalidate();
        hex.reset_state();
        if (hex.is_unified) {
            for (auto& e : unified_engines) e->reset_temporal();
        } else if (teacher) teacher->reset_temporal();
        else if (v8) v8->reset_temporal();
        else v7->reset_temporal();
    }

    void set_temporal_sigmoid_skip(bool v) {
        if (hex.is_unified) {
            for (auto& e : unified_engines) e->set_temporal_sigmoid_skip(v);
        } else if (teacher) {
            teacher->set_temporal_sigmoid_skip(v);
        }
    }

    void set_fast_host_pipeline(bool v) {
        if (hex.is_unified) {
            for (auto& e : unified_engines) e->set_fast_host_pipeline(v);
        } else if (teacher) {
            teacher->set_fast_host_pipeline(v);
        }
    }

    void set_temporal_reprojection(bool v) {
        if (hex.is_unified) {
            for (auto& e : unified_engines) e->set_temporal_reprojection(v);
        } else if (teacher) {
            teacher->set_temporal_reprojection(v);
        }
    }

    void set_fast_npu_lift(bool v) {
        if (hex.is_unified) {
            for (auto& e : unified_engines) e->set_fast_npu_lift(v);
        } else if (teacher) {
            teacher->set_fast_npu_lift(v);
        }
    }

    void set_white_point_scale(float w) {
        if (hex.is_unified) {
            for (auto& e : unified_engines) e->set_white_point_scale(w);
        } else if (teacher) {
            teacher->set_white_point_scale(w);
        }
    }

    void set_nr_conditioning(float style, float tone, float structure) {
        if (hex.is_unified) {
            for (auto& e : unified_engines) e->set_nr_conditioning(style, tone, structure);
        } else if (teacher) {
            teacher->set_nr_conditioning(style, tone, structure);
        }
    }

    void reset_sigmoid_skip_stats() {
        if (hex.is_unified) {
            for (auto& e : unified_engines) e->reset_sigmoid_skip_stats();
        } else if (teacher) {
            teacher->reset_sigmoid_skip_stats();
        }
    }

    void get_sigmoid_skip_stats(uint64_t& eligible, uint64_t& total) const {
        eligible = 0;
        total = 0;
        if (hex.is_unified) {
            for (const auto& e : unified_engines) {
                eligible += e->sigmoid_skip_eligible_groups();
                total += e->sigmoid_skip_total_groups();
            }
        } else if (teacher) {
            eligible = teacher->sigmoid_skip_eligible_groups();
            total = teacher->sigmoid_skip_total_groups();
        }
    }

    // Global-Anchored Overlapped-Tile 4K Reference Synthesis (3840x2160 1:1 pixel pitch on Hexagon V81):
    //   1) Full-frame global lighting pass (global_idx) -> low-frequency illumination anchor Smooth_R(E_global)
    //   2) Overlapped native-pitch tiles (tile_idx) -> E_anchored = Smooth_R(E_global) + (E_tile - Smooth_R(E_tile))
    //      blended with C^1-continuous 2D raised-cosine (Hann) feathering across interior overlaps only
    //   3) Supports both 1x_4k_ref and 2x_4k_ref (exact x2 - x0 total edit on 4K canvas); returns out_gidx = -2.
    int run_tiled_4k_ref_sync(const unified_panel::LadderPreset& pr,
                              const uint8_t* src_bgra, int w, int h, int pitch,
                              returnal_fast::ThreadPool& pool,
                              double& pack_ms, double& qnn_ms, double& dec_ms,
                              std::atomic<uint64_t>& npu_calls,
                              const hexen_hdr::HdrSurfaceParams* hdr = nullptr) {
        pack_ms = 0.0; qnn_ms = 0.0; dec_ms = 0.0;
        const int RW = pr.ref_w;
        const int RH = pr.ref_h;
        if (!ref4k_canvas || ref4k_canvas->grid_w() != RW || ref4k_canvas->grid_h() != RH) {
            ref4k_canvas = std::make_unique<universal_teacher::UniversalTeacherEngine>(
                universal_teacher::UniversalTeacherEngine::CompositorCanvasTag{}, RW, RH);
        }
        ref4k_canvas->configure(w, h);
        const int ax0 = ref4k_canvas->off_x();
        const int ay0 = ref4k_canvas->off_y();
        const int afw = ref4k_canvas->fit_w();
        const int afh = ref4k_canvas->fit_h();

        const double tds0 = now_ms();
        if (hdr) ref4k_canvas->downsample_proxy_rgba16f(src_bgra, pitch, ref4k_proxy0_, hdr->inv_white_scale, pool);
        else ref4k_canvas->downsample_proxy(src_bgra, pitch, ref4k_proxy0_, pool);
        pack_ms += now_ms() - tds0;

        auto& eg = *unified_engines[size_t(pr.global_idx)];
        auto& et = *unified_engines[size_t(pr.tile_idx)];
        eg.configure(w, h);
        const int tw = et.grid_w();
        const int th = et.grid_h();
        const int gw = eg.grid_w();
        const int gh = eg.grid_h();

        const std::vector<int> xs = compute_tile_starts_1d(ax0, afw, tw, pr.tile_overlap);
        const std::vector<int> ys = compute_tile_starts_1d(ay0, afh, th, pr.tile_overlap);
        const int nx = int(xs.size());
        const int ny = int(ys.size());
        const size_t total_4k = size_t(RW) * size_t(RH);

        ref4k_g_proxy_.resize(size_t(gw) * size_t(gh) * 3);
        ref4k_g_delta_4k_.resize(total_4k * 3);
        ref4k_g_low_4k_.resize(total_4k * 3);
        ref4k_tile_proxy_.resize(size_t(tw) * size_t(th) * 3);
        ref4k_tile_low_.resize(size_t(tw) * size_t(th) * 3);
        ref4k_acc_rgb_.resize(total_4k * 3);
        ref4k_acc_w_.resize(total_4k);

        constexpr float kPi = 3.14159265358979323846f;
        std::vector<float> wx(size_t(tw), 1.0f), wy(size_t(th), 1.0f);

        auto run_one_4k_pass = [&](const std::vector<float>& in_canvas_rgb, std::vector<float>& out_delta_4k) {
            out_delta_4k.resize(total_4k * 3);
            // 1. Full-scene global lighting pass
            const double tg0 = now_ms();
            universal_teacher::UniversalTeacherEngine::resample_rgb_active_rect(
                in_canvas_rgb.data(), RW, RH, ax0, ay0, afw, afh,
                ref4k_g_proxy_.data(), gw, gh, eg.off_x(), eg.off_y(), eg.fit_w(), eg.fit_h(), pool);
            auto& Sg = eg.slot(0);
            uint16_t* in_g = hex.unified_in_ptr(pr.global_idx, Sg);
            uint16_t* out_g = hex.unified_out_ptr(pr.global_idx, Sg);
            eg.run_front_from_proxy_nocopy(Sg, ref4k_g_proxy_, in_g, pool);
            const double tg1 = now_ms();
            hex.execute_unified_graph(pr.global_idx, in_g, uint32_t(eg.in_elems() * 2),
                                      out_g, uint32_t(eg.out_elems() * 2));
            npu_calls.fetch_add(1, std::memory_order_relaxed);
            const double tg2 = now_ms();
            eg.decode_raw_delta_grid_ptr(ref4k_g_proxy_.data(), out_g, ref4k_g_delta_, pool);
            universal_teacher::UniversalTeacherEngine::resample_rgb_active_rect(
                ref4k_g_delta_.data(), gw, gh, eg.off_x(), eg.off_y(), eg.fit_w(), eg.fit_h(),
                ref4k_g_delta_4k_.data(), RW, RH, ax0, ay0, afw, afh, pool);
            universal_teacher::UniversalTeacherEngine::box_blur_rgb_separable(
                ref4k_g_delta_4k_.data(), ref4k_g_low_4k_.data(), ref4k_blur_tmp_, RW, RH, pr.hf_radius, pool);
            const double tg3 = now_ms();
            pack_ms += (tg1 - tg0);
            qnn_ms += (tg2 - tg1);
            dec_ms += (tg3 - tg2);

            std::fill(ref4k_acc_rgb_.begin(), ref4k_acc_rgb_.end(), 0.0f);
            std::fill(ref4k_acc_w_.begin(), ref4k_acc_w_.end(), 0.0f);

            // 2. Native-pitch overlapped tiles anchored to Smooth_R(E_global)
            auto& St = et.slot(0);
            uint16_t* in_t = hex.unified_in_ptr(pr.tile_idx, St);
            uint16_t* out_t = hex.unified_out_ptr(pr.tile_idx, St);

            for (int iy = 0; iy < ny; ++iy) {
                const int ty = ys[size_t(iy)];
                const int ov_t = (iy > 0) ? std::max(0, (ys[size_t(iy - 1)] + th) - ty) : 0;
                const int ov_b = (iy + 1 < ny) ? std::max(0, (ty + th) - ys[size_t(iy + 1)]) : 0;
                for (int r = 0; r < th; ++r) {
                    float w1 = 1.0f;
                    if (ov_t > 0 && r < ov_t) {
                        w1 *= 0.5f - 0.5f * std::cos(kPi * (float(r) + 0.5f) / float(ov_t));
                    }
                    if (ov_b > 0 && r >= th - ov_b) {
                        w1 *= 0.5f - 0.5f * std::cos(kPi * (float(th - 1 - r) + 0.5f) / float(ov_b));
                    }
                    wy[size_t(r)] = w1;
                }
                for (int ix = 0; ix < nx; ++ix) {
                    const int tx = xs[size_t(ix)];
                    const int ov_l = (ix > 0) ? std::max(0, (xs[size_t(ix - 1)] + tw) - tx) : 0;
                    const int ov_r = (ix + 1 < nx) ? std::max(0, (tx + tw) - xs[size_t(ix + 1)]) : 0;
                    for (int c = 0; c < tw; ++c) {
                        float w1 = 1.0f;
                        if (ov_l > 0 && c < ov_l) {
                            w1 *= 0.5f - 0.5f * std::cos(kPi * (float(c) + 0.5f) / float(ov_l));
                        }
                        if (ov_r > 0 && c >= tw - ov_r) {
                            w1 *= 0.5f - 0.5f * std::cos(kPi * (float(tw - 1 - c) + 0.5f) / float(ov_r));
                        }
                        wx[size_t(c)] = w1;
                    }

                    const double tt0 = now_ms();
                    pool.parallel_for([&](int band, int bands) {
                        const int r0 = (th * band) / bands;
                        const int r1 = (th * (band + 1)) / bands;
                        for (int r = r0; r < r1; ++r) {
                            const int sy = std::clamp(ty + r, 0, RH - 1);
                            const float* sr = in_canvas_rgb.data() + size_t(sy) * size_t(RW) * 3;
                            float* dr = ref4k_tile_proxy_.data() + size_t(r) * size_t(tw) * 3;
                            if (tx >= 0 && tx + tw <= RW) {
                                std::memcpy(dr, sr + size_t(tx) * 3, size_t(tw) * 3 * sizeof(float));
                            } else {
                                for (int c = 0; c < tw; ++c) {
                                    const int sx = std::clamp(tx + c, 0, RW - 1);
                                    dr[c * 3 + 0] = sr[sx * 3 + 0];
                                    dr[c * 3 + 1] = sr[sx * 3 + 1];
                                    dr[c * 3 + 2] = sr[sx * 3 + 2];
                                }
                            }
                        }
                    });
                    et.run_front_from_proxy_nocopy(St, ref4k_tile_proxy_, in_t, pool);
                    const double tt1 = now_ms();
                    hex.execute_unified_graph(pr.tile_idx, in_t, uint32_t(et.in_elems() * 2),
                                              out_t, uint32_t(et.out_elems() * 2));
                    npu_calls.fetch_add(1, std::memory_order_relaxed);
                    const double tt2 = now_ms();
                    et.decode_raw_delta_grid_ptr(ref4k_tile_proxy_.data(), out_t, ref4k_tile_delta_, pool);
                    universal_teacher::UniversalTeacherEngine::box_blur_rgb_separable(
                        ref4k_tile_delta_.data(), ref4k_tile_low_.data(), ref4k_tile_blur_tmp_, tw, th, pr.hf_radius, pool);

                    // Accumulate global-anchored tile edit into 4K canvas
                    pool.parallel_for([&](int band, int bands) {
                        const int r0 = (th * band) / bands;
                        const int r1 = (th * (band + 1)) / bands;
                        for (int r = r0; r < r1; ++r) {
                            const int gy = ty + r;
                            if (gy < ay0 || gy >= ay0 + afh) continue;
                            const float wyr = wy[size_t(r)];
                            const float* td = ref4k_tile_delta_.data() + size_t(r) * size_t(tw) * 3;
                            const float* tl = ref4k_tile_low_.data() + size_t(r) * size_t(tw) * 3;
                            const float* gl = ref4k_g_low_4k_.data() + size_t(gy) * size_t(RW) * 3;
                            float* ar = ref4k_acc_rgb_.data() + size_t(gy) * size_t(RW) * 3;
                            float* aw = ref4k_acc_w_.data() + size_t(gy) * size_t(RW);
                            for (int c = 0; c < tw; ++c) {
                                const int gx = tx + c;
                                if (gx < ax0 || gx >= ax0 + afw) continue;
                                const float wt = wyr * wx[size_t(c)];
                                const float er = gl[gx * 3 + 0] + (td[c * 3 + 0] - tl[c * 3 + 0]);
                                const float egv = gl[gx * 3 + 1] + (td[c * 3 + 1] - tl[c * 3 + 1]);
                                const float eb = gl[gx * 3 + 2] + (td[c * 3 + 2] - tl[c * 3 + 2]);
                                ar[gx * 3 + 0] += er * wt;
                                ar[gx * 3 + 1] += egv * wt;
                                ar[gx * 3 + 2] += eb * wt;
                                aw[gx] += wt;
                            }
                        }
                    });
                    const double tt3 = now_ms();
                    pack_ms += (tt1 - tt0);
                    qnn_ms += (tt2 - tt1);
                    dec_ms += (tt3 - tt2);
                }
            }

            // 3. Normalize overlapped partition of unity & edge-extend letterbox borders
            const double tn0 = now_ms();
            pool.parallel_for([&](int band, int bands) {
                const int y0 = (RH * band) / bands;
                const int y1 = (RH * (band + 1)) / bands;
                for (int y = y0; y < y1; ++y) {
                    const int cy = std::clamp(y, ay0, ay0 + afh - 1);
                    const float* ar = ref4k_acc_rgb_.data() + size_t(cy) * size_t(RW) * 3;
                    const float* aw = ref4k_acc_w_.data() + size_t(cy) * size_t(RW);
                    const float* gl = ref4k_g_delta_4k_.data() + size_t(cy) * size_t(RW) * 3;
                    const float* prx = in_canvas_rgb.data() + size_t(y) * size_t(RW) * 3;
                    float* dst = out_delta_4k.data() + size_t(y) * size_t(RW) * 3;
                    for (int x = 0; x < RW; ++x) {
                        const int cx = std::clamp(x, ax0, ax0 + afw - 1);
                        const float wt = aw[cx];
                        float er, egv, eb;
                        if (wt > 1e-6f) {
                            const float inv_w = 1.0f / wt;
                            er = ar[cx * 3 + 0] * inv_w;
                            egv = ar[cx * 3 + 1] * inv_w;
                            eb = ar[cx * 3 + 2] * inv_w;
                        } else {
                            er = gl[cx * 3 + 0];
                            egv = gl[cx * 3 + 1];
                            eb = gl[cx * 3 + 2];
                        }
                        dst[x * 3 + 0] = std::clamp(prx[x * 3 + 0] + er, 0.0f, 1.0f) - prx[x * 3 + 0];
                        dst[x * 3 + 1] = std::clamp(prx[x * 3 + 1] + egv, 0.0f, 1.0f) - prx[x * 3 + 1];
                        dst[x * 3 + 2] = std::clamp(prx[x * 3 + 2] + eb, 0.0f, 1.0f) - prx[x * 3 + 2];
                    }
                }
            });
            dec_ms += now_ms() - tn0;
        };

        auto& CS = ref4k_canvas->slot(0);
        CS.proxy = ref4k_proxy0_;
        run_one_4k_pass(ref4k_proxy0_, ref4k_pass1_delta_);
        if (!pr.is_2x) {
            CS.edit_grid = ref4k_pass1_delta_;
        } else {
            const double t2p0 = now_ms();
            ref4k_cur_rgb_.resize(total_4k * 3);
            pool.parallel_for([&](int band, int bands) {
                const size_t n = total_4k * 3;
                const size_t i0 = (n * size_t(band)) / size_t(bands);
                const size_t i1 = (n * size_t(band + 1)) / size_t(bands);
                for (size_t i = i0; i < i1; ++i) {
                    ref4k_cur_rgb_[i] = std::clamp(ref4k_proxy0_[i] + ref4k_pass1_delta_[i], 0.0f, 1.0f);
                }
            });
            pack_ms += now_ms() - t2p0;
            run_one_4k_pass(ref4k_cur_rgb_, ref4k_pass2_delta_);
            const double t2p1 = now_ms();
            CS.edit_grid.resize(total_4k * 3);
            pool.parallel_for([&](int band, int bands) {
                const size_t n = total_4k * 3;
                const size_t i0 = (n * size_t(band)) / size_t(bands);
                const size_t i1 = (n * size_t(band + 1)) / size_t(bands);
                for (size_t i = i0; i < i1; ++i) {
                    const float x2 = std::clamp(ref4k_cur_rgb_[i] + ref4k_pass2_delta_[i], 0.0f, 1.0f);
                    CS.edit_grid[i] = x2 - ref4k_proxy0_[i];
                }
            });
            dec_ms += now_ms() - t2p1;
        }
        return -2;
    }

    // Split unified sync into infer + compose so D3D11_MAP_WRITE_DISCARD is held ONLY during ~1.2 ms NEON compose.
    int run_unified_infer_sync(int preset_idx, const uint8_t* src_bgra, int w, int h, int pitch,
                               float temporal, returnal_fast::ThreadPool& pool,
                               double& pack_ms, double& qnn_ms, double& dec_ms,
                               std::atomic<uint64_t>& npu_calls,
                               double* out_bridge_ms = nullptr,
                               double* out_bridge_interp_ms = nullptr,
                               double* out_bridge_lift2_ms = nullptr,
                               double* out_pack1_ms = nullptr,
                               bool legacy_bridge = false, bool allow_reuse = false,
                               const FramePower* power = nullptr,
                               const hexen_hdr::HdrSurfaceParams* hdr = nullptr) {
        const int pidx = std::clamp(preset_idx, 0, int(hex.unified_presets.size()) - 1);
        const auto& pr = working(pidx);
        if (pr.is_tile_ref && pr.global_idx >= 0 && pr.tile_idx >= 0) {
            if (power) power->activate(hex, pr);
            if (out_pack1_ms) *out_pack1_ms = 0.0;
            if (out_bridge_ms) *out_bridge_ms = 0.0;
            if (out_bridge_interp_ms) *out_bridge_interp_ms = 0.0;
            if (out_bridge_lift2_ms) *out_bridge_lift2_ms = 0.0;
            return run_tiled_4k_ref_sync(pr, src_bgra, w, h, pitch, pool, pack_ms, qnn_ms, dec_ms, npu_calls, hdr);
        }
        auto& e1 = *unified_engines[size_t(pr.pass1_idx)];
        e1.configure(w, h);
        auto& S1 = e1.slot(0);
        uint16_t* in1 = hex.unified_in_ptr(pr.pass1_idx, S1);
        uint16_t* out1 = hex.unified_out_ptr(pr.pass1_idx, S1);

        // A pure graph is deterministic given the full RGB proxy. Retain the
        // host-visible raw U16 output, never the temporally filtered edit.
        const bool pair = pr.is_2x && pr.pass2_idx >= 0;
        const bool same_pair = pair && pr.pass2_idx == pr.pass1_idx;
        const bool mixed = pair && !same_pair;
        const int out_idx = pair ? pr.pass2_idx : pr.pass1_idx;
        auto& e2 = *unified_engines[size_t(out_idx)];
        if (mixed) e2.configure(w, h);
        auto& S2 = e2.slot(0);
        auto& nt=recurrence;
        const bool conditioned=nt.begin(hex.unified_preset_tag=="preset-a",pidx,false,nt.frame,nt.at,
                                         e1.is_pure() && e2.is_pure() && !pr.is_tile_ref,pair);
        const bool can_reuse = !conditioned && allow_reuse && e1.is_pure() && e2.is_pure() &&
                               e1.fast_npu_lift() && e2.fast_npu_lift() && !legacy_bridge;
        const double front_start = now_ms();
        reused_sync_first_only = false;
        int cur_wp_milli = 1000;
        if (can_reuse) {
            if (hdr) {
                if (mixed) e1.downsample_proxy_pair_rgba16f(src_bgra, pitch, u_delta1, e2, u_next_hi, hdr->inv_white_scale, pool);
                else e1.downsample_proxy_rgba16f(src_bgra, pitch, u_delta1, hdr->inv_white_scale, pool);
            } else {
                if (mixed)
                    e1.downsample_proxy_pair(src_bgra, pitch, u_delta1, e2, u_next_hi, pool);
                else
                    e1.downsample_proxy(src_bgra, pitch, u_delta1, pool);
            }
            const float wp_s = sync_wp_tracker.evaluate(
                u_delta1.data(), e1.grid_w(), e1.grid_h(), e1.off_x(), e1.off_y(), e1.fit_w(), e1.fit_h(),
                sync_wp_cfg, front_start);
            set_white_point_scale(wp_s);
            live_sync_wp_pct = int(std::lround(wp_s * 100.0f));
            cur_wp_milli = e1.white_point_milli();
        }
        const bool same_context = can_reuse && e2.has_prev() &&
            last_sync_input.preset==pidx && last_sync_input.execution==hex.execution_serial &&
            last_sync_input.wp_milli==cur_wp_milli;
        if (!same_context) recent.invalidate();
        if (recent.swapped) {
            // The preceding compose needed the returning scene's base.
            // Restore the key for the unmodified resident output.
            S2.proxy.swap(recent.base);
            recent.swapped=false;
        }
        if (can_reuse) {
            const bool first_hit = e2.has_prev() &&
                last_sync_input.matches(pidx, hex.execution_serial, S1.proxy, u_delta1, cur_wp_milli);
            const bool primary = first_hit && (!mixed ||
                last_sync_input.matches(pidx, hex.execution_serial, S2.proxy, u_next_hi, cur_wp_milli));
            const bool returning = !primary && recent.matches(last_sync_input, pidx, hex.execution_serial,
                                                               u_delta1, mixed ? u_next_hi : u_delta1, mixed, cur_wp_milli);
            if (primary || returning) {
                const double decode_start = now_ms();
                if (returning) {
                    S2.proxy.swap(recent.base);
                    recent.swapped=true;
                    recent.remaining=4;
                    hex.returned_corrections.fetch_add(1,std::memory_order_relaxed);
                    if (pair)
                        e2.decode_total_edit_into(recent.bridge.data(),S2.proxy,recent.raw.data(),
                                                  temporal,S2.edit_grid,pool,false,nullptr);
                    else
                        e1.run_back_from(S1,recent.raw.data(),temporal,pool);
                } else if (pair) {
                    // decode_pass2_total_edit returns the baseline to the slot
                    // and the pass-2 input to u_proxy_hi, ready for another hit.
                    S2.proxy.swap(u_proxy_hi);
                    e2.decode_pass2_total_edit(S2, u_proxy_hi, hex.unified_out_ptr(out_idx, S2), temporal, pool);
                } else {
                    e1.run_back_from(S1, out1, temporal, pool);
                }
                recent.repeated=primary && same_context;
                hex.reused_graph_calls.fetch_add(pair ? 2 : 1, std::memory_order_relaxed);
                pack_ms = decode_start - front_start;
                qnn_ms = 0.0;
                dec_ms = now_ms() - decode_start;
                if (out_pack1_ms) *out_pack1_ms = pack_ms;
                if (out_bridge_ms) *out_bridge_ms = 0.0;
                if (out_bridge_interp_ms) *out_bridge_interp_ms = 0.0;
                if (out_bridge_lift2_ms) *out_bridge_lift2_ms = 0.0;
                return out_idx;
            }
            if (power) power->activate(hex, pr);
            if (recent.remaining || recent.repeated)
                recent.miss(hex.unified_out_ptr(out_idx, S2), e2.out_elems(), S2.proxy,
                            mixed ? &S1.proxy : nullptr, pair ? &u_proxy_hi : nullptr);
            // Only mixed pairs retain pass one's U16 output in a separate graph slot.
            // A changed fine grid still requires the bridge, pass two and temporal decode.
            reused_sync_first_only = mixed && first_hit;
            if (!reused_sync_first_only) {
                S1.proxy.swap(u_delta1);
                e1.run_front_from_proxy_nocopy(S1, S1.proxy, in1, pool);
            }
        } else {
            if (power) power->activate(hex, pr);
            if (hdr) e1.downsample_proxy_rgba16f(src_bgra, pitch, S1.proxy, hdr->inv_white_scale, pool);
            else e1.downsample_proxy(src_bgra, pitch, S1.proxy, pool);
            const float wp_s = sync_wp_tracker.evaluate(
                S1.proxy.data(), e1.grid_w(), e1.grid_h(), e1.off_x(), e1.off_y(), e1.fit_w(), e1.fit_h(),
                sync_wp_cfg, front_start);
            set_white_point_scale(wp_s);
            live_sync_wp_pct = int(std::lround(wp_s * 100.0f));
            cur_wp_milli = e1.white_point_milli();
            if(conditioned) {
                e1.conditioned_front(S1,S1.proxy,S1.proxy,in1,pool,nt.pass[0]);
            } else {
                e1.run_front_core(S1, in1, pool);
            }
        }
        if (!pr.is_2x || pr.pass2_idx < 0) {
            const double t0 = front_start;
            const double t1 = now_ms();
            hex.execute_unified_graph(pr.pass1_idx, in1, uint32_t(e1.in_elems() * 2),
                                      out1, uint32_t(e1.out_elems() * 2));
            if (can_reuse) last_sync_input = {pidx, hex.execution_serial, cur_wp_milli};
            npu_calls.fetch_add(1, std::memory_order_relaxed);
            const double t2 = now_ms();
            if(conditioned) nt.pass[0].publish(e1,S1.proxy,S1.proxy,out1,pool);
            e1.run_back_from(S1, out1, temporal, pool);
            const double t3 = now_ms();
            pack_ms = t1 - t0; qnn_ms = t2 - t1; dec_ms = t3 - t2;
            if (out_pack1_ms) *out_pack1_ms = pack_ms;
            if (out_bridge_ms) *out_bridge_ms = 0.0;
            if (out_bridge_interp_ms) *out_bridge_interp_ms = 0.0;
            if (out_bridge_lift2_ms) *out_bridge_lift2_ms = 0.0;
            return pr.pass1_idx;
        }

        // Chained 2x (pass1 -> compact NEON delta bridge -> pass2)
        uint16_t* in2 = hex.unified_in_ptr(pr.pass2_idx, S2);
        uint16_t* out2 = hex.unified_out_ptr(pr.pass2_idx, S2);

        const double t0 = front_start;
        const double t1 = now_ms();
        if (reused_sync_first_only) {
            hex.reused_graph_calls.fetch_add(1, std::memory_order_relaxed);
            hex.reused_first_only.fetch_add(1, std::memory_order_relaxed);
        } else {
            hex.execute_unified_graph(pr.pass1_idx, in1, uint32_t(e1.in_elems() * 2),
                                      out1, uint32_t(e1.out_elems() * 2));
            npu_calls.fetch_add(1, std::memory_order_relaxed);
        }
        const double t2 = now_ms();

        if(conditioned) nt.pass[0].publish(e1,S1.proxy,S1.proxy,out1,pool);
        double interp_ms = 0.0, lift2_ms = 0.0;
        const bool want_sub = (out_bridge_interp_ms != nullptr) || (out_bridge_lift2_ms != nullptr);
        if (same_pair && can_reuse && !e1.has_custom_white_point()) {
            u_proxy_hi.swap(S1.proxy);
            e2.lift_same_grid_pass2(S2, u_proxy_hi, out1, in2, pool,
                                    want_sub ? &interp_ms : nullptr, want_sub ? &lift2_ms : nullptr);
        } else {
            e1.decode_raw_delta_grid(S1, out1, u_delta1, pool);
            if (same_pair) u_proxy_hi.swap(S1.proxy);
            else if (can_reuse) u_proxy_hi.swap(u_next_hi);
            else if (hdr) e2.downsample_proxy_rgba16f(src_bgra, pitch, u_proxy_hi, hdr->inv_white_scale, pool);
            else e2.downsample_proxy(src_bgra, pitch, u_proxy_hi, pool);
            e2.apply_delta_and_lift_pass2(S2, u_delta1,
                                          e1.grid_w(), e1.grid_h(), e1.off_x(), e1.off_y(), e1.fit_w(), e1.fit_h(),
                                          u_proxy_hi, in2, pool, want_sub ? &interp_ms : nullptr,
                                          want_sub ? &lift2_ms : nullptr, legacy_bridge,
                                          pidx==foveated_preset ? &focus_plan : nullptr,
                                          conditioned ? &nt.pass[1] : nullptr);
        }
        const double t3 = now_ms();

        hex.execute_unified_graph(pr.pass2_idx, in2, uint32_t(e2.in_elems() * 2),
                                  out2, uint32_t(e2.out_elems() * 2));
        npu_calls.fetch_add(1, std::memory_order_relaxed);
        const double t4 = now_ms();

        if(conditioned) nt.pass[1].publish(e2,u_proxy_hi,S2.proxy,out2,pool);
        e2.decode_pass2_total_edit(S2, u_proxy_hi, out2, temporal, pool);
        if (can_reuse) last_sync_input = {pidx, hex.execution_serial, cur_wp_milli};
        const double t5 = now_ms();

        const double p1_ms = t1 - t0;
        const double br_ms = t3 - t2;
        pack_ms = p1_ms + br_ms;
        qnn_ms = (reused_sync_first_only ? 0.0 : t2 - t1) + (t4 - t3);
        dec_ms = (t5 - t4);
        if (out_pack1_ms) *out_pack1_ms = p1_ms;
        if (out_bridge_ms) *out_bridge_ms = br_ms;
        if (out_bridge_interp_ms) *out_bridge_interp_ms = interp_ms;
        if (out_bridge_lift2_ms) *out_bridge_lift2_ms = lift2_ms;
        return pr.pass2_idx;
    }

    void compose_unified_sync(int out_gidx, const uint8_t* src_bgra, int pitch,
                              uint8_t* dst_bgra, int dst_pitch,
                              float strength, float boost, bool use_native,
                              returnal_fast::ThreadPool& pool, double& comp_ms, int split_x = 0,
                              const overlay_extras::OverlayPostView* post_view = nullptr,
                              const hexen_hdr::HdrSurfaceParams* hdr = nullptr) {
        auto& eo = (out_gidx == -2 && ref4k_canvas)
            ? *ref4k_canvas
            : *unified_engines[size_t(out_gidx)];
        const double t0 = now_ms();
        if (hdr) {
            eo.compose_slot_rgba16f(eo.slot(0), src_bgra, pitch, dst_bgra, dst_pitch, strength, boost, use_native, *hdr, pool, split_x, post_view);
        } else {
            eo.compose_slot(eo.slot(0), src_bgra, pitch, dst_bgra, dst_pitch, strength, boost, use_native, pool, split_x, post_view);
        }
        comp_ms = now_ms() - t0;
    }

    // Zero-stall unified 1x & chained-2x synchronous frame execution (zero-copy ION + single native compose!)
    void run_unified_sync(int preset_idx, const uint8_t* src_bgra, int w, int h, int pitch,
                          uint8_t* dst_bgra, int dst_pitch,
                          float strength, float boost, float temporal, bool use_native,
                          returnal_fast::ThreadPool& pool,
                          double& pack_ms, double& qnn_ms, double& dec_ms, double& comp_ms,
                          std::atomic<uint64_t>& npu_calls, int split_x = 0,
                          double* out_bridge_ms = nullptr,
                          double* out_bridge_interp_ms = nullptr,
                          double* out_bridge_lift2_ms = nullptr,
                          double* out_pack1_ms = nullptr,
                          bool legacy_bridge = false, const overlay_extras::OverlayPostView* view = nullptr) {
        const int out_gidx = run_unified_infer_sync(preset_idx, src_bgra, w, h, pitch, temporal, pool,
                                                    pack_ms, qnn_ms, dec_ms, npu_calls,
                                                    out_bridge_ms, out_bridge_interp_ms,
                                                    out_bridge_lift2_ms, out_pack1_ms, legacy_bridge);
        compose_unified_sync(out_gidx, src_bgra, pitch, dst_bgra, dst_pitch, strength, boost, use_native, pool, comp_ms, split_x, view);
    }

    void pack_bgra_any(const std::uint8_t* src_bgra, int w, int h, int pitch,
                       std::uint16_t* packed_u16, std::uint16_t* s2d_u16,
                       returnal_fast::ThreadPool& pool) {
        if (teacher) teacher->pack_bgra_any(src_bgra, w, h, pitch, packed_u16, pool);
        else if (v8) v8->pack_bgra_any(src_bgra, w, h, pitch, packed_u16, s2d_u16, pool);
        else v7->pack_bgra_any(src_bgra, w, h, pitch, packed_u16, s2d_u16, pool);
    }

    void decode_and_stabilize(const std::uint16_t* out_u16, float scale, int zp,
                              const std::uint16_t* s2d_u16, float temporal_strength,
                              returnal_fast::ThreadPool& pool) {
        if (teacher) teacher->decode_and_stabilize(out_u16, temporal_strength, pool);
        else if (v8) v8->decode_and_stabilize(out_u16, scale, zp, s2d_u16, temporal_strength, pool);
        else v7->decode_and_stabilize(out_u16, scale, zp, s2d_u16, temporal_strength, pool);
    }

    void apply_non_teacher_post_view(const std::uint8_t* src_bgra, int src_pitch,
                                     std::uint8_t* dst_bgra, int dst_pitch,
                                     returnal_fast::ThreadPool& pool, int split_x,
                                     const overlay_extras::OverlayPostView* post_view) const {
        if (!post_view || last_w <= 0 || last_h <= 0) return;
        if (!post_view->has_post_pass() && (split_x <= 0 || split_x >= last_w)) return;
        pool.parallel_for([&](int band, int bands) {
            const int y0 = (last_h * band) / bands;
            const int y1 = (last_h * (band + 1)) / bands;
            for (int y = y0; y < y1; ++y) {
                post_view->apply_row_neon(y, last_w,
                                          src_bgra + size_t(y) * size_t(src_pitch),
                                          dst_bgra + size_t(y) * size_t(dst_pitch),
                                          split_x);
            }
        });
    }

    void compose_fast(const std::uint8_t* src_bgra, int src_pitch,
                      std::uint8_t* dst_bgra, int dst_pitch,
                      float strength_scale, float boost, returnal_fast::ThreadPool& pool, int split_x = 0,
                      const overlay_extras::OverlayPostView* post_view = nullptr) {
        if (teacher) teacher->compose_fast(src_bgra, src_pitch, dst_bgra, dst_pitch, strength_scale, boost, pool, split_x, post_view);
        else if (v8) {
            v8->compose_fast_768(src_bgra, src_pitch, dst_bgra, dst_pitch, strength_scale, boost, pool);
            apply_non_teacher_post_view(src_bgra, src_pitch, dst_bgra, dst_pitch, pool, split_x, post_view);
        } else {
            v7->compose_fast_640(src_bgra, src_pitch, dst_bgra, dst_pitch, strength_scale, boost, pool);
            apply_non_teacher_post_view(src_bgra, src_pitch, dst_bgra, dst_pitch, pool, split_x, post_view);
        }
    }

    void compose_native_full(const std::uint8_t* src_bgra, int src_pitch,
                             std::uint8_t* dst_bgra, int dst_pitch,
                             float strength_scale, float boost, returnal_fast::ThreadPool& pool, int split_x = 0,
                             const overlay_extras::OverlayPostView* post_view = nullptr) const {
        if (teacher) teacher->compose_native_full(src_bgra, src_pitch, dst_bgra, dst_pitch, strength_scale, boost, pool, split_x, post_view);
        else if (v8) {
            v8->compose_native_full(src_bgra, src_pitch, dst_bgra, dst_pitch, strength_scale, boost, pool);
            apply_non_teacher_post_view(src_bgra, src_pitch, dst_bgra, dst_pitch, pool, split_x, post_view);
        } else {
            v7->compose_native_full(src_bgra, src_pitch, dst_bgra, dst_pitch, strength_scale, boost, pool);
            apply_non_teacher_post_view(src_bgra, src_pitch, dst_bgra, dst_pitch, pool, split_x, post_view);
        }
    }
};

// -----------------------------------------------------------------------------
// WinRT Windows Graphics Capture (Supports Window & Monitor + Dynamic Recreate)
// -----------------------------------------------------------------------------
#include "wgc_capture.hpp"
#include "live_hybrid.hpp"

// -----------------------------------------------------------------------------
// Desktop Duplication is explicit only. Some desktop/driver combinations
// produce excluded-window artifacts, so Auto stays on Windows Graphics Capture.
// -----------------------------------------------------------------------------
struct DesktopDupCapture {
    ComPtr<IDXGIOutputDuplication> dup;
    HMONITOR attached_mon = nullptr;
    RECT desktop_rect{};
    int width = 0;
    int height = 0;
    bool frame_acquired = false;

    void release_frame() {
        if (frame_acquired && dup) {
            dup->ReleaseFrame();
            frame_acquired = false;
        }
    }

    void stop() {
        release_frame();
        dup.Reset();
        attached_mon = nullptr;
        desktop_rect = {};
        width = 0;
        height = 0;
    }

    void start_for_monitor(ID3D11Device* device, HMONITOR target_mon, bool want_hdr = false) {
        stop();
        // Bind worker thread to the active input desktop (fixes E_ACCESSDENIED after UAC/fullscreen switches)
        if (HDESK desk = OpenInputDesktop(0, FALSE, GENERIC_READ)) {
            SetThreadDesktop(desk);
            CloseDesktop(desk);
        }
        ComPtr<IDXGIDevice> dxgi_dev;
        ComPtr<IDXGIAdapter> adapter;
        hr_check(device->QueryInterface(IID_PPV_ARGS(dxgi_dev.GetAddressOf())), "DDup IDXGIDevice");
        hr_check(dxgi_dev->GetAdapter(adapter.GetAddressOf()), "DDup GetAdapter");

        ComPtr<IDXGIOutput> matched;
        DXGI_OUTPUT_DESC matched_desc{};
        for (UINT i = 0;; ++i) {
            ComPtr<IDXGIOutput> out;
            const HRESULT enum_hr = adapter->EnumOutputs(i, out.GetAddressOf());
            if (enum_hr == DXGI_ERROR_NOT_FOUND) break;
            hr_check(enum_hr, "DesktopDup EnumOutputs");
            DXGI_OUTPUT_DESC desc{};
            if (FAILED(out->GetDesc(&desc))) continue;
            if (target_mon && desc.Monitor == target_mon && desc.AttachedToDesktop) {
                matched = out;
                matched_desc = desc;
                break;
            }
        }
        if (!matched) throw std::runtime_error("DesktopDup: display not on this adapter. Try WGC.");
        HRESULT dhr = E_FAIL;
        ComPtr<IDXGIOutput5> out5;
        if (SUCCEEDED(matched.As(&out5))) {
            if (want_hdr) {
                const DXGI_FORMAT fmts[3] = {
                    DXGI_FORMAT_R16G16B16A16_FLOAT,
                    DXGI_FORMAT_R10G10B10A2_UNORM,
                    DXGI_FORMAT_B8G8R8A8_UNORM,
                };
                dhr = out5->DuplicateOutput1(device, 0, 3, fmts, dup.GetAddressOf());
            } else {
                const DXGI_FORMAT fmts[1] = {DXGI_FORMAT_B8G8R8A8_UNORM};
                dhr = out5->DuplicateOutput1(device, 0, 1, fmts, dup.GetAddressOf());
            }
        }
        if (FAILED(dhr) || !dup) {
            ComPtr<IDXGIOutput1> out1;
            hr_check(matched.As(&out1), "DesktopDup Query IDXGIOutput1");
            dhr = out1->DuplicateOutput(device, dup.GetAddressOf());
        }
        hr_check(dhr, "DesktopDup DuplicateOutput");
        attached_mon = matched_desc.Monitor;
        desktop_rect = matched_desc.DesktopCoordinates;
        width = desktop_rect.right - desktop_rect.left;
        height = desktop_rect.bottom - desktop_rect.top;
        if (width < 16 || height < 16) {
            stop();
            throw std::runtime_error("DesktopDup output too small");
        }
    }

    // Returns: 1 = frame acquired, 0 = timeout (no new desktop update), -1 = access lost / needs re-init
    int acquire(ComPtr<ID3D11Texture2D>& out_tex, UINT timeout_ms, double* source_ms = nullptr) {
        if (!dup) return -1;
        release_frame();
        DXGI_OUTDUPL_FRAME_INFO info{};
        ComPtr<IDXGIResource> res;
        const HRESULT hr = dup->AcquireNextFrame(timeout_ms, &info, res.GetAddressOf());
        if (hr == DXGI_ERROR_WAIT_TIMEOUT) return 0;
        hr_check(hr, "DesktopDup AcquireNextFrame");
        frame_acquired = true;
        if (source_ms) {
            LARGE_INTEGER freq{};
            *source_ms = info.LastPresentTime.QuadPart > 0 && QueryPerformanceFrequency(&freq)
                ? 1000.0 * double(info.LastPresentTime.QuadPart) / double(freq.QuadPart) : 0.0;
        }
        hr_check(res.As(&out_tex), "DesktopDup source texture");
        return 1;
    }

    ~DesktopDupCapture() { stop(); }
};

enum class CaptureBackend : int { Auto = 0, Wgc = 1, Dxgi = 2 };

std::string to_lower_ascii(std::string s) {
    for (char& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool is_thread_on_input_desktop() {
    HDESK td = GetThreadDesktop(GetCurrentThreadId());
    HDESK id = OpenInputDesktop(0, FALSE, GENERIC_READ);
    if (!td || !id) {
        if (id) CloseDesktop(id);
        return false;
    }
    wchar_t n1[128]{}, n2[128]{};
    DWORD l1 = 0, l2 = 0;
    const BOOL ok1 = GetUserObjectInformationW(td, UOI_NAME, n1, sizeof(n1), &l1);
    const BOOL ok2 = GetUserObjectInformationW(id, UOI_NAME, n2, sizeof(n2), &l2);
    CloseDesktop(id);
    return ok1 && ok2 && (wcscmp(n1, n2) == 0);
}

bool is_above_lock_screen_active() {
    HWND fg = GetForegroundWindow();
    if (!fg || !IsWindowVisible(fg)) return false;
    const std::string exe = overlay_extras::resolve_hwnd_exe_lower(fg, 0);
    if (exe == "lockapp.exe" || exe == "logonui.exe") return true;
    const std::string title = to_lower_ascii(window_title_utf8(fg));
    return title == "windows default lock screen";
}

bool restricted_desktop_session() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    DWORD app_container = 0, bytes = 0;
    const BOOL ok = GetTokenInformation(token, TokenIsAppContainer, &app_container, sizeof(app_container), &bytes);
    CloseHandle(token);
    return ok && app_container != 0;
}

bool is_process_elevated_handle(HANDLE proc) {
    HANDLE tok = nullptr;
    if (!OpenProcessToken(proc, TOKEN_QUERY, &tok)) return false;
    TOKEN_ELEVATION elev{};
    DWORD sz = 0;
    const BOOL ok = GetTokenInformation(tok, TokenElevation, &elev, sizeof(elev), &sz);
    CloseHandle(tok);
    return ok && elev.TokenIsElevated != 0;
}

bool is_current_process_elevated() {
    static const bool val = is_process_elevated_handle(GetCurrentProcess());
    return val;
}

bool is_hwnd_elevated(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (!pid) return false;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return GetLastError() == ERROR_ACCESS_DENIED;
    const bool elev = is_process_elevated_handle(h);
    CloseHandle(h);
    return elev;
}

bool is_exclusive_fullscreen_active() {
    QUERY_USER_NOTIFICATION_STATE state = QUNS_ACCEPTS_NOTIFICATIONS;
    if (SUCCEEDED(SHQueryUserNotificationState(&state))) {
        return state == QUNS_RUNNING_D3D_FULL_SCREEN;
    }
    return false;
}

HWND find_window_by_title_substr(const std::string& needle_lower, HWND exclude_ov) {
    if (needle_lower.empty()) return nullptr;
    struct Finder {
        std::string needle;
        HWND exclude_ov = nullptr;
        HWND fg = nullptr;
        HWND best = nullptr;
        int64_t best_score = -1;
    } f{needle_lower, exclude_ov, GetForegroundWindow(), nullptr, -1};

    EnumWindows([](HWND hw, LPARAM lp) -> BOOL {
        auto* fd = reinterpret_cast<Finder*>(lp);
        if (!hw || hw == fd->exclude_ov || !IsWindowVisible(hw) || IsIconic(hw)) return TRUE;
        DWORD cloaked = 0;
        if (SUCCEEDED(DwmGetWindowAttribute(hw, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0) {
            return TRUE;
        }
        RECT cr{};
        if (!GetClientRect(hw, &cr)) return TRUE;
        const int64_t cw = cr.right - cr.left, ch = cr.bottom - cr.top;
        if (cw < 160 || ch < 120) return TRUE;
        const std::string title_l = to_lower_ascii(window_title_utf8(hw));
        if (title_l.find(fd->needle) == std::string::npos) return TRUE;
        // Prefer actual game windows over launchers (e.g. SkyrimSE.exe over SkyrimSELauncher.exe)
        int64_t score = cw * ch;
        if (title_l.find("launcher") != std::string::npos) score /= 16;
        if (hw == fd->fg) score += 10000000LL;
        if (score > fd->best_score) {
            fd->best_score = score;
            fd->best = hw;
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&f));
    return f.best;
}

bool apply_force_borderless(HWND target) {
    if (!target || !IsWindow(target)) return false;
    LONG_PTR style = GetWindowLongPtrW(target, GWL_STYLE);
    const LONG_PTR strip = WS_CAPTION | WS_THICKFRAME | WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_SYSMENU;
    if ((style & strip) == 0) return false;
    HMONITOR hm = MonitorFromWindow(target, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!hm || !GetMonitorInfoW(hm, &mi)) return false;
    SetWindowLongPtrW(target, GWL_STYLE, (style & ~strip) | WS_POPUP);
    SetWindowPos(target, nullptr,
                 mi.rcMonitor.left, mi.rcMonitor.top,
                 mi.rcMonitor.right - mi.rcMonitor.left,
                 mi.rcMonitor.bottom - mi.rcMonitor.top,
                 SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    return true;
}

// -----------------------------------------------------------------------------
// Shared Overlay Control & Geometry State
// -----------------------------------------------------------------------------
struct TargetRect {
    int screen_x = 0, screen_y = 0;
    int width = 0, height = 0;
    int crop_x = 0, crop_y = 0; // Offset of client area inside WGC captured surface
    bool valid = false;
};

struct FrameSample {
    double pack_ms = 0.0;
    double qnn_ms = 0.0;
    double decode_ms = 0.0;
    double compose_ms = 0.0;
    double present_ms = 0.0;
    double total_ms = 0.0;
    double mean_abs_delta = 0.0;
    int width = 0;
    int height = 0;
    bool native_mode = false;
    bool monitor_mode = false;
    double bridge_ms = 0.0;
    double bridge_interp_ms = 0.0;
};

struct ModelFamilyEntry {
    std::string id;
    std::string short_label;
    fs::path dir;
};

struct OverlayState {
    // Capability bits are refreshed when a capture device is created.
    std::atomic<bool> allow_auto_output{false}, allow_sync_midpoints{true};
    std::atomic<bool> allow_sparse_motion{false},refine_tiles{true};
    std::atomic<bool> have_hdr_texture{false};
    fs::path motion_bundle;
    mutable std::atomic<bool> enhancement_active{false};
    std::atomic<int> neural_family{-1};
    // Preferences are owned by the UI thread. Workers only read neural::command.
    overlay_extras::HistoryPreferences history;
    bool history_lab=false;
    void restore_history(overlay_extras::HistoryPreferences value) {
        history=value;
        if(history_lab) return;
        for(int i=0;i<2;++i) {
            const auto c=history.family[i];
            neural::change(i,c.enabled?4:0,c.percent);
        }
    }
    std::atomic<bool> stop{false};
    HexEnTray tray;
    std::atomic<bool> enabled{true};
    std::atomic<bool> overlay_visible{false};
    std::atomic<bool> should_capture{false};
    std::atomic<bool> dcomp_ready{false};
    std::atomic<bool> native_mode{false};
    std::atomic<bool> always_visible{false};
    std::atomic<int> strength_pct{100};
    std::atomic<int> boost_idx{0};
    std::atomic<float> boost{1.0f};
    std::atomic<float> temporal{0.30f};
    std::atomic<int> passes{1};
    std::atomic<bool> sync_mode{false};
    // A launch override lasts across profile changes until the user picks
    // a mode. Remember the unmodified global value for incidental saves.
    bool sync_override=false, saved_sync=false;
    void select_sync(bool enabled) {
        sync_override=false;
        sync_mode.store(enabled,std::memory_order_release);
    }
    std::atomic<bool> force_borderless{false};
    std::atomic<int> capture_mode{int(CaptureBackend::Auto)};
    std::atomic<int> split_mode{0}; // 0=Off, 1=50%, 2=25%, 3=75%, 4=Cursor Wipe, 5=Cursor Loupe
    std::atomic<bool> mini_panel{false}, compact_panel{false};
    std::atomic<int> folded_strips{unified_panel::startup_folds(0)};
    bool startup_bypass=false; // UI thread, until the user enables full-screen output
    uint64_t stacking_repairs=0;
    std::atomic<bool> auto_preset{false};
    std::atomic<bool> hud_guard{false};
    std::atomic<bool> share_cpu{false};
    std::atomic<bool> auto_prism_share{true};
    bool adaptive_share_cpu = false;
    bool balance_compose = false;
    uint64_t reduced_helper_decisions = 0; // Display owner, reported after the session.
    std::atomic<int> target_arch{0};
    std::atomic<bool> effective_share_cpu{false};
    std::atomic<bool> thermal_guard{true};
    std::atomic<bool> partition_cut_abort{true};
    std::atomic<bool> elastic_sync{true};
    bool force_elastic_sync = false;
    std::atomic<bool> pass1_slipstream{false};
    std::atomic<double> elastic_source_period_ms{0.0};
    std::atomic<bool> thermal_share_cpu{false};
    std::atomic<int> thermal_state{0};
    std::atomic<double> thermal_cap_hz{0.0};
    std::atomic<int> thermal_poll_us{-1};
    double effective_cap_hz() const {
        const double user = max_npu_hz.load(std::memory_order_relaxed);
        const double guard = thermal_guard.load(std::memory_order_relaxed)
            ? thermal_cap_hz.load(std::memory_order_relaxed) : 0.0;
        return user > 0 && guard > 0 ? std::min(user, guard) : std::max(user, guard);
    }
    bool replay_mode = false;
    bool include_lab_models = false;
    bool show_all_presets = false;
    DWORD last_arch_pid = 0;
    bool compute_effective_share_cpu() const {
        const auto arch = static_cast<overlay_extras::TargetArch>(target_arch.load(std::memory_order_relaxed));
        return share_cpu.load(std::memory_order_relaxed) ||
               (auto_prism_share.load(std::memory_order_relaxed) && overlay_extras::is_prism_arch(arch)) ||
               thermal_share_cpu.load(std::memory_order_relaxed);
    }
    std::atomic<bool> local_motion{true};
    std::atomic<int> surface_lock{1};      // 0=Off, 1=Balanced, 2=Strict (Async anti-detachment)
    std::atomic<int> white_point_mode{0};  // 0=Off, 1=Auto Damped, 2=Manual
    std::atomic<int> white_point_pct{100}; // 70..150%
    std::atomic<int> live_wp_pct{100};
    float nr_style = 0.0f;                 // lab CLI [-0.08..+0.08]
    float nr_tone = 1.0f;                  // CLI [0.50..1.35]
    float nr_structure = 1.0f;             // CLI [0.50..1.35]
    hexen::PairPolicy pair_policy = hexen::PairPolicy::Auto;
    std::atomic<overlay_extras::ImageTuning> image{overlay_extras::ImageTuning{}};
    std::atomic<foveated::Settings> foveation{foveated::Settings{}};
    std::atomic<int> foveated_preset{-1};
    // Written at a mapping change and read with the rest of the model under lock.
    std::string pair_id, pair_grids, pair_center, protected_center;
    double pair_gop = 0;
    int focus_width=0,focus_height=0;
    std::atomic<int> xray_mode{0}; // 0=Off, 1=4x Signed Delta, 2=AO Cyan / Bounce Amber Heatmap
    std::atomic<bool> snapshot_requested{false};
    std::atomic<bool> snapshot_busy{false};
    std::atomic<uint64_t> snapshots_saved{0};
    fs::path snapshot_dir = fs::path("results") / "snapshots";
    std::mutex snap_thr_mu;
    std::thread snap_thr;
    void join_snapshot_thread() {
        std::lock_guard<std::mutex> g(snap_thr_mu);
        if (snap_thr.joinable()) snap_thr.join();
    }
    std::atomic<bool> legacy_bridge{false};
    std::atomic<bool> legacy_async_copy{false};
    std::atomic<double> max_npu_hz{0.0};
    std::atomic<bool> relax_idle_power{true};
    // Promoted energy-aware defaults (D1 + E5/E6/E7 ON by default; all remain A/B-switchable via --rpc-polling-us / --no-*):
    int rpc_polling_us = 1000; // tuned 1000 us default (pass --rpc-polling-us 9999 for legacy baseline)
    int rpc_polling_pass2_us = -1; // -1 = same as rpc_polling_us (no per-pass switch)
    bool use_preset_polling = false;
    std::atomic<int> deadline_hz{overlay_extras::default_deadline_hz};
    std::atomic<overlay_extras::DeadlineState> deadline_state{overlay_extras::DeadlineState::Burst};
    // UI thread only. CLI overrides should not silently replace saved rates.
    int saved_deadline = overlay_extras::default_deadline_hz;
    bool deadline_override = false;
    bool explicit_family = false; // Keep a launch-time comparison out of saved game profiles.
    int rpc_control_latency_us = -1; // -1 = not submitted
    std::atomic<bool> npu_wakeup_prio{true};
    std::atomic<bool> temporal_sigmoid_skip{true};
    std::atomic<bool> reuse_published_history{true};
    std::atomic<bool> park_bypass{true};
    std::atomic<bool> fast_host_pipeline{true};
    bool temporal_reprojection = false;  // fixed before worker startup
    std::atomic<bool> fast_npu_lift{true};
    std::atomic<uint64_t> idle_relax_transitions{0};
    std::atomic<uint64_t> idle_restore_transitions{0};
    std::mutex bypass_mu;
    std::condition_variable bypass_cv;
    void notify_worker() {
        std::lock_guard<std::mutex> lk(bypass_mu);
        bypass_cv.notify_all();
    }
    fs::path session_log_path;
    int session_seconds = 0;

    std::atomic<bool> monitor_mode{false};
    std::atomic<uint64_t> target_generation{1};

    // Unified 1x + 2x Ladder, Model Family Switcher, & Live Interactive Control Panel state
    std::atomic<int> active_preset_idx{0};
    // Keep Auto's measured choice out of saved profiles and manual settings.
    std::atomic<int> calibrated_idx{-1};
    std::atomic<foveated::Settings> calibrated_focus{foveated::Settings{}};
    int live_preset() const {
        const int idx=calibrated_idx.load();
        return idx>=0 ? idx : active_preset_idx.load();
    }
    foveated::Settings live_focus() const {
        auto manual=foveation.load();
        if (calibrated_idx.load()<0) return manual;
        auto tuned=calibrated_focus.load();
        tuned.preview=manual.preview;
        tuned.outline=manual.outline;
        return tuned;
    }
    std::atomic<int> num_presets{0};
    std::atomic<int> active_family_idx{0};
    std::atomic<int> num_families{0};
    std::atomic<bool> family_switching{false};
    std::atomic<bool> show_panel{true};
    std::atomic<double> live_fps{0.0};
    std::atomic<double> live_fresh_hz{0.0}, live_suppressed_pct{0.0};
    std::atomic<double> live_npu_ms{0.0};
    std::atomic<double> live_npu_hz{0.0};
    std::atomic<double> live_sync_gop{0.0};
    std::atomic<double> live_total_ms{0.0};
    std::atomic<int> live_hwinfo_sources{0};
    std::atomic<double> live_npu_watts{-1.0};
    std::atomic<double> live_soc_watts{-1.0};
    std::atomic<int> live_ac{-1}, live_battery{-1};
    std::atomic<double> fallback_gop{0.0};
    std::atomic<bool> live_is_dxgi{false};
    std::atomic<bool> live_zero_copy_ion{false};
    // True 16-bit scRGB HDR state (Windows-setting-sensitive in Auto, optionally togglable via UI / Ctrl+Alt+R / CLI)
    std::atomic<int> hdr_mode{0};           // 0=Auto, 1=ON, 2=OFF
    std::atomic<bool> os_hdr_enabled{false};
    std::atomic<bool> os_hdr_supported{false};
    std::atomic<bool> live_hdr_active{false};
    std::atomic<int> os_sdr_white_nits{240};
    std::atomic<int> os_max_nits{1000};
    float hdr_white_nits_override = 0.0f;   // >0 overrides Windows SDRWhiteLevel
    HMONITOR last_hdr_monitor = nullptr;
    double last_hdr_poll_ms = 0.0;
    bool hdr_override_cli = false;          // CLI --hdr does not get clobbered by saved prefs
    std::atomic<int> panel_pos_x{24};
    std::atomic<int> panel_pos_y{24};
    bool use_prefs = true;
    bool benchmark_calibration = false;
    bool early_refresh = false;
    hexen::ReadbackPolicy base_readback;
    std::atomic<bool> stall_requested{false};
    bool saved_stall=true;
    bool readback_trace=false;
    bool refresh_window=false;
    int gate_ms=-1;
    bool gate_pressure=false, gate_after_present=false, gate_backoff=false;
    bool gate_load=false, gate_load_hold=false, gate_load_extend=false;
    bool gate_guard=false;
    bool gate_rescue=false;
    bool gate_hybrid=false, gate_probe=false, gate_release=false, audit_pan=false;
    bool redraw_only=false;
    int admission_budget=0;
    bool catchup_redraw=false, cooldown_wake=false;
    bool service_budget=false, balance_tail=false;
    bool completion_probe=false, split_present=false, power_redraw=false;
    bool capture_priority=false, yield_present=false;
    bool copy_handoff=false, guard_handoff=false;
    bool slot_redraw=false;
    bool slot_probe=false, fresh_first=false;
    bool join_after_redraw=false;
    bool overlap_inference=false;
    bool prefer_copy=false;
    bool display_qos=false, present_mailbox=false, adaptive_stall=false;
    bool presentation_probe=false, opaque_flush=false, opaque_immediate=false;
#ifdef HEXEN_SCANOUT_LAB
    bool scanout=false;
#endif
    std::atomic<hexen::Output> output{hexen::Output::Auto};
    std::atomic<bool> opaque_active{false};
    std::atomic<bool> hybrid_active{false};
    std::atomic<int> live_interval{1};
    std::atomic<hexen::Rate> effect_rate{hexen::Rate::Full};
    std::atomic<bool> predict_effect{false}, sync_frame_gen{false};
    hexen::Rate active_rate() const {
        return local_motion.load() && regional_motion && !auto_preset.load() ? effect_rate.load() : hexen::Rate::Full;
    }
    bool hybrid_check=false, regional_motion=true, hybrid_early=false;
    std::atomic<bool> display_mmcss_active{false};
    bool readback_whole=false, readback_profile=false;
    bool settle_repeats = false;
    std::atomic<int> wgc_policy{1}; // System, Async only, Always, Adaptive, Eco
    int saved_wgc_policy=1;
    int wgc_buffers=2;
    std::atomic<int64_t> wgc_interval{-1};
    fs::path prefs_path;
    std::string init_preset_id;
    std::string model_title;
    std::string panel_header_title = "HexEn · Hexagon V81";
    std::vector<unified_panel::LadderPreset> presets;
    std::vector<ModelFamilyEntry> families;
    unified_panel::LensFeed lens_feed;
    bool needs_frames() const {
        return enabled.load(std::memory_order_acquire) || lens_feed.wanted.load(std::memory_order_acquire);
    }
    unified_panel::OverlayControlPanel* panel_ptr = nullptr;
    overlay_extras::NpuPowerMeter power_meter;
    std::atomic<bool> power_pending{false};
    std::atomic<double> power_sample_ms{0};

    // UI thread only. Never read PDH or HWiNFO under the presentation deadline.
    void sample_live_power(double tick) {
        const double last = power_sample_ms.load(std::memory_order_relaxed);
        if (last > 0 && tick - last < 950) return;
        double nw = -1, sw = -1;
        power_meter.sample(tick, nw, sw);
        live_hwinfo_sources.store(power_meter.hwinfo_sources(), std::memory_order_relaxed);
        live_npu_watts.store(nw, std::memory_order_relaxed);
        live_soc_watts.store(sw, std::memory_order_relaxed);
        SYSTEM_POWER_STATUS status{};
        const bool ok = GetSystemPowerStatus(&status) != FALSE;
        live_ac.store(ok && status.ACLineStatus <= 1 ? int(status.ACLineStatus) : -1);
        live_battery.store(ok && status.BatteryLifePercent <= 100 ? int(status.BatteryLifePercent) : -1);
        power_sample_ms.store(tick, std::memory_order_release);
    }
    std::unordered_map<std::string, overlay_extras::AppProfileEntry> app_profiles;
    std::string current_app_exe;
    std::string last_applied_app_exe;
    bool current_app_pinned = false;
    double last_app_check_ms = 0.0;
    std::string toast_text;
    double toast_until_ms = 0.0;

    void set_toast(const std::string& msg, double dur_ms = 2600.0) {
        {
            std::lock_guard<std::mutex> g(lock);
            toast_text = msg;
            toast_until_ms = now_ms() + dur_ms;
        }
        if (panel_ptr) panel_ptr->repaint();
    }

    std::string get_active_toast() {
        std::lock_guard<std::mutex> g(lock);
        if (toast_text.empty()) return {};
        if (now_ms() > toast_until_ms) {
            toast_text.clear();
            return {};
        }
        return toast_text;
    }

    std::mutex lock;
    HWND overlay_hwnd = nullptr;
    HWND target_hwnd = nullptr;
    HWND last_borderless_hwnd = nullptr;
    HWND last_elev_warn_hwnd = nullptr;
    HMONITOR target_monitor = nullptr;
    std::string title_match_lower;
    TargetRect rect{};

    // Telemetry & self-test counters
    std::atomic<uint64_t> graph_us{0};
    std::atomic<uint64_t> npu_calls{0};
    std::atomic<uint64_t> presented_frames{0};
    std::atomic<uint64_t> present_busy{0};
    std::atomic<uint64_t> present_occluded{0};
    std::atomic<uint64_t> quiescent_skips{0};
    std::atomic<uint64_t> resize_events{0};
    std::atomic<uint64_t> recovery_events{0};
    std::atomic<uint64_t> dxgi_fallback_events{0};
    std::atomic<uint64_t> worker_loop_wakeups{0};
    std::atomic<uint64_t> worker_bypass_waits{0};
    std::atomic<uint64_t> track_timer_ticks{0};
    std::atomic<uint32_t> cur_track_timer_ms{16};
    std::atomic<bool> wgc_using_monitor_fallback{false};
    std::atomic<bool> selftest_latch_still_frame{false};
    // A queued present can complete after the next UI request. Tests must
    // acknowledge the exact frame, especially for multiple modes of one preset.
    struct TestPresent {
        int preset=-1, work=-1;
        bool sync=false;
        foveated::Settings focus{};
    } test_present; // protected by lock
    std::atomic<bool> record_samples{false};
    std::atomic<bool> capture_first_post_resume_bgra{false};
    std::atomic<bool> test_synth_capture_active{false};
    std::mutex test_synth_mu;
    const uint8_t* test_synth_bgra = nullptr;
    // Optional observer for headless tests. Set before starting the worker.
    std::function<void(const uint8_t*,bool)> test_synth_present;
    int test_synth_w = 0;
    int test_synth_h = 0;
    std::mutex resume_snap_mu;
    std::vector<uint8_t> resume_snap_src_bgra;
    std::vector<uint8_t> resume_snap_dst_bgra;
    int resume_snap_w = 0;
    int resume_snap_h = 0;
    double resume_snap_time_ms = 0.0;
    uint64_t resume_snap_source_seq = 0;
    uint64_t resume_snap_ready_seq = 0;
    std::mutex sample_lock;
    std::vector<FrameSample> samples;
    std::string worker_error;
    std::atomic<uint32_t> detected_htp_arch{81u};
    std::string bundle_target_arch;
    std::string last_attach_error;
    std::atomic<bool> capture_denied{false};
    std::atomic<uint64_t> presented_generation{0}, capture_retries{0};
    std::atomic<double> capture_started_ms{0}, first_frame_ms{-1}, last_frame_at{0}, last_present_at{0};
    std::atomic<unsigned> shortcut_failures{0};
    std::atomic<bool> waiting_focus{false};
    std::string capture_route, capture_display;
    HMONITOR tracked_display = nullptr; // UI thread only

    void invalidate_capture() {
        dcomp_ready.store(false);
        target_generation.fetch_add(1);
        notify_worker();
    }
    void capture_error(const std::string& error) {
        std::lock_guard<std::mutex> g(sample_lock);
        last_attach_error = error;
        capture_retries.fetch_add(1);
        capture_route.clear();
    }
    std::string capture_status(bool detailed = false) {
        if (!needs_frames()) return "Bypass";
        if (waiting_focus.load()) return "Hidden - focus the game";
        if (!should_capture.load()) return "Waiting for target";
        std::lock_guard<std::mutex> g(sample_lock);
        if (capture_denied.load()) return "Capture denied - check desktop access";
        if (capture_route.empty()) return last_attach_error.empty() ? "Connecting..." : "Retrying - " + last_attach_error;
        if (first_frame_ms.load() < 0) return capture_route + " - waiting for first frame";
        if (!enabled.load()) return capture_route + " - lens only";
        if (!dcomp_ready.load()) return capture_route + " - waiting for present";
        if (!detailed) return capture_route + (now_ms()-last_frame_at.load() > 1000 ? " - no new frame" : " - live");
        auto age = [](double t) { return t > 0 ? std::to_string(int(std::max(0., now_ms()-t))) + " ms" : "-"; };
        return capture_route + "   Frame " + age(last_frame_at.load()) + "   Present " + age(last_present_at.load());
    }
    Json capture_report() {
        std::lock_guard<std::mutex> g(sample_lock);
        const auto mode=CaptureBackend(capture_mode.load());
        return {{"requested", mode==CaptureBackend::Auto ? "auto" : mode==CaptureBackend::Wgc ? "wgc" : "dxgi"},
                {"actual",capture_route}, {"display",capture_display},
                {"wgc_window_ticks",wgc_interval.load()},
                {"generation",target_generation.load()}, {"retries",capture_retries.load()},
                {"first_frame_ms",first_frame_ms.load() < 0 ? Json(nullptr) : Json(first_frame_ms.load())},
                {"waiting_focus",waiting_focus.load()}, {"last_error",last_attach_error},
                {"failed_hotkeys",shortcut_failures.load()}};
    }
};

std::atomic<OverlayState*> g_winevent_state{nullptr};

VOID CALLBACK overlay_winevent_proc(HWINEVENTHOOK, DWORD, HWND, LONG, LONG, DWORD, DWORD) {
    OverlayState* st = g_winevent_state.load(std::memory_order_acquire);
    if (!st || st->stop.load(std::memory_order_acquire)) return;
    HWND ov = nullptr;
    {
        std::lock_guard<std::mutex> g(st->lock);
        ov = st->overlay_hwnd;
    }
    if (ov) PostMessageW(ov, WM_OVERLAY_APPLY_STATE, 0, 0);
}

void update_track_timer_interval(OverlayState& st, HWND ov, bool mon_mode, HWND target,
                                 const std::string& title_needle, bool should_show) {
    if (!ov || !st.park_bypass.load(std::memory_order_relaxed)) return;
    const bool en = st.needs_frames();
    uint32_t want_ms = 16u;
    if (en && should_show) {
        want_ms = 16u;
    } else if (!en) {
        const bool have_valid_target = (!mon_mode && target && IsWindow(target));
        const bool need_title_watch = (!mon_mode && !title_needle.empty());
        want_ms = (mon_mode || (!need_title_watch && have_valid_target)) ? 0u : 500u;
    } else {
        // Enabled, waiting on foreground / unminimize / target launch (backed by instant WinEventHook)
        want_ms = 250u;
    }
    const uint32_t cur_ms = st.cur_track_timer_ms.load(std::memory_order_relaxed);
    if (want_ms != cur_ms) {
        if (cur_ms > 0u) KillTimer(ov, TIMER_TRACK_ID);
        if (want_ms > 0u) SetTimer(ov, TIMER_TRACK_ID, want_ms, nullptr);
        st.cur_track_timer_ms.store(want_ms, std::memory_order_relaxed);
    }
}

static constexpr std::array<float, 4> kBoostCycle = {1.00f, 1.35f, 1.75f, 0.75f};

int compute_split_x(int split_mode, int width, int cursor_x = -1) {
    switch (split_mode) {
        case 1: return width / 2;
        case 2: return width / 4;
        case 3: return (width * 3) / 4;
        case 4: {
            if (width <= 32) return width / 2;
            const int cx = (cursor_x >= 0) ? cursor_x : (width / 2);
            return std::clamp(cx, 16, width - 16);
        }
        default: return 0;
    }
}

overlay_extras::AppProfileEntry capture_current_app_profile(OverlayState& st) {
    overlay_extras::AppProfileEntry e;
    e.enabled = st.enabled.load(std::memory_order_relaxed);
    e.strength_pct = st.strength_pct.load(std::memory_order_relaxed);
    e.boost_idx = st.boost_idx.load(std::memory_order_relaxed);
    e.boost = st.boost.load(std::memory_order_relaxed);
    e.native_mode = st.native_mode.load(std::memory_order_relaxed);
    e.deadline_hz = st.deadline_hz.load(std::memory_order_relaxed);
    e.hud_guard = st.hud_guard.load(std::memory_order_relaxed);
    e.image = st.image.load();
    e.foveation = st.foveation.load();
    e.local_motion = st.local_motion.load(std::memory_order_relaxed);
    e.surface_lock = std::clamp(st.surface_lock.load(std::memory_order_relaxed), 0, 2);
    e.white_point_mode = std::clamp(st.white_point_mode.load(std::memory_order_relaxed), 0, 2);
    e.white_point_pct = std::clamp(st.white_point_pct.load(std::memory_order_relaxed), 70, 150);
    e.hdr_mode = std::clamp(st.hdr_mode.load(std::memory_order_relaxed), 0, 2);
    e.history = st.history;
    e.auto_preset = st.auto_preset.load(std::memory_order_relaxed);
    std::lock_guard<std::mutex> g(st.lock);
    // Both pinning and automatic saves must preserve the stored mode.
    e.sync_mode = st.sync_mode.load(std::memory_order_relaxed);
    if (st.sync_override) {
        const auto saved = st.app_profiles.find(st.current_app_exe);
        e.sync_mode = saved == st.app_profiles.end() ? st.saved_sync : saved->second.sync_mode;
    }
    const int fi = st.active_family_idx.load(std::memory_order_relaxed);
    if (fi >= 0 && fi < int(st.families.size())) e.family_id = st.families[size_t(fi)].id;
    const int pi = st.active_preset_idx.load(std::memory_order_relaxed);
    if (pi >= 0 && pi < int(st.presets.size())) e.preset_id = st.presets[size_t(pi)].id;
    return e;
}

void apply_app_profile(OverlayState& st, const std::string& exe, const overlay_extras::AppProfileEntry& prof) {
    const bool prev_en = st.enabled.load(std::memory_order_relaxed);
    const int prev_fam = st.active_family_idx.load(std::memory_order_relaxed);
    const bool enable=prof.enabled && !st.startup_bypass;
    st.enabled.store(enable, std::memory_order_release);
    st.strength_pct.store(std::clamp(prof.strength_pct, 10, 100), std::memory_order_release);
    const int bidx = std::clamp(prof.boost_idx, 0, int(kBoostCycle.size()) - 1);
    st.boost_idx.store(bidx, std::memory_order_release);
    st.boost.store(std::clamp(prof.boost, 0.25f, 3.0f), std::memory_order_release);
    st.native_mode.store(prof.native_mode, std::memory_order_release);
    if (!st.sync_override) st.sync_mode.store(prof.sync_mode, std::memory_order_release);
    if (!st.deadline_override)
        st.deadline_hz.store(overlay_extras::saved_deadline_hz(prof.deadline_hz, st.saved_deadline));
    st.hud_guard.store(prof.hud_guard, std::memory_order_release);
    if (st.panel_ptr) st.panel_ptr->cancel_drag();
    st.image.store(prof.image);
    st.foveation.store(prof.foveation);
    st.local_motion.store(prof.local_motion, std::memory_order_release);
    st.surface_lock.store(std::clamp(prof.surface_lock, 0, 2), std::memory_order_release);
    st.white_point_mode.store(std::clamp(prof.white_point_mode, 0, 2), std::memory_order_release);
    st.white_point_pct.store(std::clamp(prof.white_point_pct, 70, 150), std::memory_order_release);
    if (!st.hdr_override_cli) st.hdr_mode.store(std::clamp(prof.hdr_mode, 0, 2), std::memory_order_release);
    st.restore_history(prof.history);
    st.auto_preset.store(prof.auto_preset, std::memory_order_release);
    int new_fam = prev_fam;
    {
        std::lock_guard<std::mutex> g(st.lock);
        if (!st.explicit_family && !prof.family_id.empty()) {
            for (int i = 0; i < int(st.families.size()); ++i) {
                if (st.families[size_t(i)].id == prof.family_id) {
                    new_fam = i;
                    break;
                }
            }
        }
        if (!st.explicit_family && new_fam == prev_fam && !prof.preset_id.empty()) {
            for (int i = 0; i < int(st.presets.size()); ++i) {
                if (st.presets[size_t(i)].id == prof.preset_id) {
                    st.active_preset_idx.store(i, std::memory_order_release);
                    break;
                }
            }
        }
        if (!st.explicit_family && !prof.preset_id.empty()) st.init_preset_id = prof.preset_id;
    }
    if (new_fam != prev_fam) {
        st.active_family_idx.store(new_fam, std::memory_order_release);
    }
    if (prev_en != enable || new_fam != prev_fam) {
        st.notify_worker();
    }
    st.set_toast(enable ? ("Profile: " + exe) : ("Auto-Bypass: " + exe));
}

void save_overlay_prefs(OverlayState& st) {
    if (!st.use_prefs || st.prefs_path.empty()) return;
    try {
        auto cur_prof = capture_current_app_profile(st);
        Json profiles_j = Json::object();
        {
            std::lock_guard<std::mutex> g(st.lock);
            if (!st.current_app_exe.empty() &&
                (st.current_app_pinned || !st.monitor_mode.load(std::memory_order_relaxed))) {
                if (st.startup_bypass && st.current_app_pinned)
                    cur_prof.enabled = st.app_profiles.at(st.current_app_exe).enabled;
                if (st.deadline_override)
                    cur_prof.deadline_hz = st.app_profiles[st.current_app_exe].deadline_hz;
                if (st.explicit_family) {
                    const auto& saved = st.app_profiles[st.current_app_exe];
                    cur_prof.family_id = saved.family_id;
                    cur_prof.preset_id = saved.preset_id;
                }
                st.app_profiles[st.current_app_exe] = cur_prof;
                st.current_app_pinned = true;
            }
            for (const auto& kv : st.app_profiles) {
                profiles_j[kv.first] = kv.second.to_json();
            }
        }
        fs::create_directories(st.prefs_path.parent_path());
        Json j = {
            {"prefs_version", 2},
            {"family_id", cur_prof.family_id},
            {"preset_id", cur_prof.preset_id},
            {"share_cpu", st.share_cpu.load()},
            {"wgc_interval_policy", st.saved_wgc_policy},
            {"stall_refresh",st.saved_stall},
            {"panel_x", st.panel_pos_x.load(std::memory_order_relaxed)},
            {"panel_y", st.panel_pos_y.load(std::memory_order_relaxed)},
            {"strength_pct", st.strength_pct.load(std::memory_order_relaxed)},
            {"boost_idx", st.boost_idx.load(std::memory_order_relaxed)},
            {"boost", st.boost.load(std::memory_order_relaxed)},
            {"native_mode", st.native_mode.load(std::memory_order_relaxed)},
            {"sync_mode", st.sync_override ? st.saved_sync : st.sync_mode.load(std::memory_order_relaxed)},
            {"npu_deadline_hz", st.saved_deadline},
            {"split_mode", st.split_mode.load(std::memory_order_relaxed)},
            {"mini_panel", st.mini_panel.load(std::memory_order_relaxed)},
            {"compact_panel", st.compact_panel.load()},
            {"folded_strips", unified_panel::startup_folds(st.folded_strips.load())},
            {"image", overlay_extras::image_json(st.image.load())},
            {"foveation", overlay_extras::foveation_json(st.foveation.load())},
            {"hud_guard", st.hud_guard.load(std::memory_order_relaxed)},
            {"local_motion", st.local_motion.load(std::memory_order_relaxed)},
            {"surface_lock", st.surface_lock.load(std::memory_order_relaxed)},
            {"white_point_mode", st.white_point_mode.load(std::memory_order_relaxed)},
            {"white_point_pct", st.white_point_pct.load(std::memory_order_relaxed)},
            {"hdr_mode", hexen_hdr::hdr_mode_key(static_cast<hexen_hdr::HdrMode>(std::clamp(st.hdr_mode.load(std::memory_order_relaxed), 0, 2)))},
            {"neural_history", st.history.to_json()},
            {"auto_preset", st.auto_preset.load(std::memory_order_relaxed)},
            {"app_profiles", profiles_j},
        };
        std::ofstream f(st.prefs_path);
        if (f) f << j.dump(2) << "\n";
    } catch (...) {}
}

void refresh_os_hdr_state(OverlayState& st, HMONITOR hmon, bool quiet = false) {
    const auto info = hexen_hdr::query_monitor_hdr_info(hmon);
    if (!info.queried_ok) return;
    const int new_nits = std::clamp(int(std::lround(info.sdr_white_nits)), 80, 480);
    const int new_max = std::clamp(int(std::lround(info.max_luminance_nits)), 80, 10000);
    const bool prev_en = st.os_hdr_enabled.exchange(info.hdr_enabled, std::memory_order_acq_rel);
    const int prev_nits = st.os_sdr_white_nits.exchange(new_nits, std::memory_order_acq_rel);
    st.os_hdr_supported.store(info.hdr_supported, std::memory_order_relaxed);
    st.os_max_nits.store(new_max, std::memory_order_relaxed);
    st.last_hdr_monitor = hmon;
    st.last_hdr_poll_ms = now_ms();
    if (prev_en != info.hdr_enabled || prev_nits != new_nits) {
        st.notify_worker();
        if (!quiet && st.hdr_mode.load(std::memory_order_relaxed) == int(hexen_hdr::HdrMode::Auto)) {
            if (prev_en != info.hdr_enabled) {
                st.set_toast(info.hdr_enabled
                    ? ("Windows HDR ON -> 16-bit scRGB (" + std::to_string(new_nits) + " nits)")
                    : "Windows HDR OFF -> 8-bit SDR");
            }
        }
        if (st.panel_ptr) st.panel_ptr->repaint();
    }
}

std::string hdr_mode_toast_text(const OverlayState& st) {
    const int hm = std::clamp(st.hdr_mode.load(std::memory_order_relaxed), 0, 2);
    const int nits = st.hdr_white_nits_override > 0.0f
        ? int(std::lround(st.hdr_white_nits_override))
        : st.os_sdr_white_nits.load(std::memory_order_relaxed);
    if (hm == int(hexen_hdr::HdrMode::On)) {
        return "HDR: Forced ON (16-bit scRGB, " + std::to_string(nits) + " nits)";
    }
    if (hm == int(hexen_hdr::HdrMode::Off)) {
        return "HDR: Forced OFF (8-bit SDR)";
    }
    return st.os_hdr_enabled.load(std::memory_order_relaxed)
        ? ("HDR: Auto (Windows HDR ON, " + std::to_string(nits) + " nits)")
        : "HDR: Auto (Windows HDR OFF -> SDR)";
}

void sync_active_app_profile(OverlayState& st, bool mon_mode, HWND target, bool force_check = false) {
    const double tnow = now_ms();
    if (!force_check && (tnow - st.last_app_check_ms) < 400.0) return;
    st.last_app_check_ms = tnow;
    HWND probe_hw = mon_mode ? GetForegroundWindow() : target;
    DWORD probe_pid = 0;
    if (probe_hw && IsWindow(probe_hw)) GetWindowThreadProcessId(probe_hw, &probe_pid);
    const std::string exe = overlay_extras::resolve_hwnd_exe_lower(probe_hw, GetCurrentProcessId());
    if (exe.empty()) {
        if (probe_pid != st.last_arch_pid) {
            st.last_arch_pid = probe_pid;
            st.target_arch.store(int(overlay_extras::TargetArch::Unknown), std::memory_order_relaxed);
            st.effective_share_cpu.store(st.compute_effective_share_cpu(), std::memory_order_relaxed);
        }
        return;
    }
    if (probe_pid != 0 && probe_pid != st.last_arch_pid) {
        st.last_arch_pid = probe_pid;
        const auto arch = overlay_extras::detect_pid_arch(probe_pid);
        st.target_arch.store(int(arch), std::memory_order_relaxed);
        st.effective_share_cpu.store(st.compute_effective_share_cpu(), std::memory_order_relaxed);
    }

    bool do_apply = false;
    overlay_extras::AppProfileEntry prof_to_apply;
    {
        std::lock_guard<std::mutex> g(st.lock);
        st.current_app_exe = exe;
        auto it = st.app_profiles.find(exe);
        st.current_app_pinned = (it != st.app_profiles.end());
        if (exe != st.last_applied_app_exe) {
            st.last_applied_app_exe = exe;
            if (st.use_prefs && it != st.app_profiles.end()) {
                prof_to_apply = it->second;
                do_apply = true;
            }
        }
    }
    if (do_apply) {
        apply_app_profile(st, exe, prof_to_apply);
    }
}

void toggle_pin_current_app(OverlayState& st) {
    std::string exe;
    bool now_pinned = false;
    {
        std::lock_guard<std::mutex> g(st.lock);
        exe = st.current_app_exe;
        if (exe.empty()) return;
        auto it = st.app_profiles.find(exe);
        if (it != st.app_profiles.end()) {
            st.app_profiles.erase(it);
            st.current_app_pinned = false;
            now_pinned = false;
        } else {
            st.current_app_pinned = true;
            now_pinned = true;
        }
    }
    if (now_pinned) {
        const auto cur_prof = capture_current_app_profile(st);
        {
            std::lock_guard<std::mutex> g(st.lock);
            st.app_profiles[exe] = cur_prof;
            st.last_applied_app_exe = exe;
        }
        st.set_toast("Pinned Profile: " + exe);
    } else {
        st.set_toast("Unpinned: " + exe);
    }
    save_overlay_prefs(st);
}

void load_presets_metadata(const fs::path& dir,
                           const std::string& want_preset_id,
                           std::vector<unified_panel::LadderPreset>& out_presets,
                           int& out_sel_idx,
                           std::string& out_header_title,
                           std::string& out_model_title,
                           bool show_all_presets = false) {
    out_presets.clear();
    out_sel_idx = 0;
    out_model_title = dir.filename().string();
    const hexen::FeatureProfile host{qnn_dep_check::detect_effective_host_htp_arch()};
    const bool is_v73_host = host.arch==73u;
    const char* arch_paren = is_v73_host ? " (V73)" : " (V81)";
    out_header_title = is_v73_host ? "HexEn · Hexagon V73" : "HexEn · Hexagon V81";
    if (!fs::exists(dir / "unified_manifest.json")) return;
    const Json um = read_json(dir / "unified_manifest.json");
    const std::string ptag = um.value("preset",
        um.contains("provenance") ? um["provenance"].value("preset", std::string("preset-b")) : std::string("preset-b"));
    const bool is_ref4k = (um.value("profile", std::string("")) == "ref4k") ||
                          (to_lower_ascii(dir.filename().string()).find("4k_ref") != std::string::npos);
    if (is_ref4k) {
        out_header_title = std::string((ptag == "preset-a")
            ? "HexEn · DLSS 5 Preset A 4K Ref"
            : "HexEn · DLSS 5 Preset B 4K Ref") + arch_paren;
    } else {
        out_header_title = std::string((ptag == "preset-a")
            ? "HexEn · DLSS 5 Preset A"
            : "HexEn · DLSS 5 Preset B") + arch_paren;
    }
    const auto attention = um.value("attention", std::string("stock"));
    if (attention == "clipped" || attention == "narrow") out_header_title += " / " + attention;
    std::unordered_map<std::string, int> gidx_map;
    std::vector<double> gop_by_idx;
    std::vector<int> valid_w_by_idx;
    std::vector<int> valid_h_by_idx;
    int gi = 0;
    for (const auto& gm : um.at("graphs")) {
        gidx_map[gm.at("name").get<std::string>()] = gi++;
        gop_by_idx.push_back(gm.value("gop", 0.0));
        valid_w_by_idx.push_back(gm.at("valid").at(0).get<int>());
        valid_h_by_idx.push_back(gm.at("valid").at(1).get<int>());
    }
    std::string want_id = !want_preset_id.empty() ? want_preset_id : um.value("default_preset", std::string(""));
    const auto playable_default = want_preset_id.empty() && !is_ref4k
        ? host.initial_preset(ptag) : std::string{};
    int playable_default_idx = -1;
    auto is_redundant_ui_preset = [&](const std::string& pid) -> bool {
        if (show_all_presets || is_ref4k) return false;
        if (!want_preset_id.empty() && pid == want_preset_id) return false;
        if (pid == "1x_288" || pid == "2x_288" || pid == "2x_288_384" ||
            pid == "2x_320" || pid == "2x_384" || pid == "2x_512" || pid == "2x_512_640") {
            return true;
        }
        if (ptag == "preset-a" && pid == "2x_384_640") return true;
        return false;
    };
    for (const auto& pm : um.at("presets")) {
        unified_panel::LadderPreset pr;
        pr.id = pm.at("id").get<std::string>();
        pr.label = pm.at("label").get<std::string>();
        pr.short_label = pm.value("short", pr.id);
        pr.res_label = pm.value("res", std::string(""));
        pr.is_2x = pm.value("is_2x", false);
        pr.ui_hidden = is_redundant_ui_preset(pr.id);
        const std::string p1 = pm.at("pass1").get<std::string>();
        const std::string p2 = pm.value("pass2", std::string(""));
        if (!gidx_map.count(p1)) continue;
        pr.pass1_idx = gidx_map[p1];
        pr.grid={valid_w_by_idx[pr.pass1_idx],valid_h_by_idx[pr.pass1_idx]};
        pr.pass2_idx = (!p2.empty() && gidx_map.count(p2)) ? gidx_map[p2] : -1;
        if (pm.contains("tile_ref") && pm["tile_ref"].is_object()) {
            const auto& tr = pm["tile_ref"];
            const std::string gg = tr.value("global_graph", p1);
            const std::string tg = tr.value("tile_graph", p1);
            if (gidx_map.count(gg) && gidx_map.count(tg)) {
                pr.is_tile_ref = true;
                pr.ref_w = std::clamp(tr.value("target_w", 3840), 640, 7680);
                pr.ref_h = std::clamp(tr.value("target_h", 2160), 360, 4320);
                pr.global_idx = gidx_map[gg];
                pr.tile_idx = gidx_map[tg];
                pr.tile_overlap = std::clamp(tr.value("overlap", 0.25f), 0.05f, 0.45f);
                pr.hf_radius = std::clamp(tr.value("hf_radius", 48), 8, 192);
                const int nx = compute_tile_count_1d(pr.ref_w, valid_w_by_idx[size_t(pr.tile_idx)], pr.tile_overlap);
                const int ny = compute_tile_count_1d(pr.ref_h, valid_h_by_idx[size_t(pr.tile_idx)], pr.tile_overlap);
                const double one_pass_gop = gop_by_idx[size_t(pr.global_idx)] +
                                            double(nx * ny) * gop_by_idx[size_t(pr.tile_idx)];
                pr.gop = pr.is_2x ? (2.0 * one_pass_gop) : one_pass_gop;
            }
        }
        if (!pr.is_tile_ref) {
            pr.gop = gop_by_idx[size_t(pr.pass1_idx)] +
                     ((pr.is_2x && pr.pass2_idx >= 0) ? gop_by_idx[size_t(pr.pass2_idx)] : 0.0);
        }
        if (pr.id == want_id) out_sel_idx = int(out_presets.size());
        if (!playable_default.empty() && pr.id==playable_default) {
            playable_default_idx = int(out_presets.size());
        }
        out_presets.push_back(std::move(pr));
    }
    if (playable_default_idx >= 0) out_sel_idx = playable_default_idx;
}

void discover_model_families(const fs::path& initial_dir,
                             std::vector<ModelFamilyEntry>& out_families,
                             int& out_active_idx,
                             bool include_lab_models = false) {
    out_families.clear();
    out_active_idx = 0;
    std::vector<std::string> seen;

    auto infer_label = [](const fs::path& p) -> std::string {
        const std::string fn_l = to_lower_ascii(p.filename().string());
        if (fs::exists(p / "unified_manifest.json")) {
            try {
                const Json um = read_json(p / "unified_manifest.json");
                const std::string ptag = um.value("preset",
                    um.contains("provenance") ? um["provenance"].value("preset", std::string("preset-b")) : std::string("preset-b"));
                const int wb = um.value("wbits_vit", 4);
                const bool is_4k = (um.value("profile", std::string("")) == "ref4k") ||
                                   (fn_l.find("4k_ref") != std::string::npos);
                std::string base = (ptag == "preset-a") ? "Preset A" : "Preset B";
                if (is_4k) base += " 4K";
                else if (wb == 8) base += " HQ";
                const auto mode = um.value("attention", std::string("stock"));
                if (mode == "narrow" || mode == "clipped") {
                    base = (ptag == "preset-a") ? "A " : "B ";
                    if (is_4k) base += "4K ";
                    else if (wb == 8) base += "HQ ";
                    base += mode == "narrow" ? "Narrow" : "Clip";
                }
                return base;
            } catch (...) {}
        }
        const std::string fn = fn_l;
        const std::string pn = to_lower_ascii(p.parent_path().filename().string());
        if (fn.find("4k_ref") != std::string::npos) {
            return (fn.find("preseta") != std::string::npos || pn.find("preseta") != std::string::npos)
                ? "Preset A 4K" : "Preset B 4K";
        }
        if (fn.find("preseta") != std::string::npos || pn.find("preseta") != std::string::npos) return "Preset A";
        if (fn.find("presetb") != std::string::npos || fn.find("unified_ladder") != std::string::npos) return "Preset B";
        if (fn.find("v8") != std::string::npos || pn.find("v8") != std::string::npos) return "Student V8";
        if (fn == "hexagon" && !p.parent_path().filename().empty()) return p.parent_path().filename().string().substr(0, 12);
        return p.filename().string().substr(0, 12);
    };

    const hexen::FeatureProfile host{qnn_dep_check::detect_effective_host_htp_arch()};
    auto try_add = [&](const fs::path& cand, const std::string& explicit_lbl = "") -> int {
        if (cand.empty() || !fs::exists(cand / "context" / "context.bin") || !fs::exists(cand / "session.json")) return -1;
        std::error_code ec;
        try {
            auto target=read_json(cand/"session.json").value("target_htp_arch",std::string{});
            if(target.empty() && fs::exists(cand/"unified_manifest.json"))
                target=read_json(cand/"unified_manifest.json").value("target_htp_arch",std::string{});
            if(!host.matches(qnn_dep_check::to_lower_copy(target))) return -1;
        } catch(...) { return -1; }
        fs::path can = fs::weakly_canonical(cand, ec);
        if (ec) can = fs::absolute(cand);
        const std::string key = to_lower_ascii(can.string());
        for (size_t i = 0; i < seen.size(); ++i) {
            if (seen[i] == key) return int(i);
        }
        seen.push_back(key);
        std::string lbl = explicit_lbl.empty() ? infer_label(can) : explicit_lbl;
        // Disambiguate duplicate short labels
        int dup = 0;
        for (const auto& f : out_families) {
            if (f.short_label == lbl || f.short_label.rfind(lbl + " ", 0) == 0) ++dup;
        }
        if (dup > 0) lbl += " #" + std::to_string(dup + 1);
        out_families.push_back(ModelFamilyEntry{can.filename().string(), lbl, can});
        return int(out_families.size()) - 1;
    };

    const bool is_v73_host = (qnn_dep_check::detect_effective_host_htp_arch() == 73u);
    int have_presetb_unified = is_v73_host ? try_add(fs::path("models") / "dlss5_presetb_unified_v73", "Preset B") : -1;
    if (have_presetb_unified < 0) have_presetb_unified = try_add(fs::path("models") / "dlss5_presetb_unified", "Preset B");
    int have_preseta_unified = is_v73_host ? try_add(fs::path("models") / "dlss5_preseta_unified_v73", "Preset A") : -1;
    if (have_preseta_unified < 0) have_preseta_unified = try_add(fs::path("models") / "dlss5_preseta_unified", "Preset A");
    const int have_presetb_4k_ref = try_add(fs::path("models") / "dlss5_presetb_4k_ref", "Preset B 4K");
    const int have_preseta_4k_ref = try_add(fs::path("models") / "dlss5_preseta_4k_ref", "Preset A 4K");
    if (have_presetb_unified < 0) try_add(fs::path("results") / "teacher_hexagon_v35" / "v35_unified_ladder", "Preset B");
    if (have_preseta_unified < 0) try_add(fs::path("results") / "teacher_hexagon_v35_preseta" / "v35_preseta_unified_ladder", "Preset A");
    if (have_presetb_4k_ref < 0) try_add(fs::path("results") / "teacher_hexagon_v35" / "v35_4k_ref_ladder", "Preset B 4K");
    if (have_preseta_4k_ref < 0) try_add(fs::path("results") / "teacher_hexagon_v35_preseta" / "v35_preseta_4k_ref_ladder", "Preset A 4K");
    if (include_lab_models) {
        if (fs::is_directory("models")) {
            std::error_code ec;
            std::vector<fs::path> mdirs;
            for (const auto& de : fs::directory_iterator("models", ec)) {
                if (de.is_directory()) mdirs.push_back(de.path());
            }
            std::sort(mdirs.begin(), mdirs.end());
            for (const auto& mp : mdirs) try_add(mp);
        }
        try_add(fs::path("results") / "student_v8_apex_worker_r3" / "hexagon", "Student V8");
    }
    const int init_i = try_add(initial_dir);
    out_active_idx = (init_i >= 0) ? init_i : 0;
}

HMONITOR get_monitor_by_index(int index) {
    struct Collector {
        std::vector<HMONITOR> mons;
    } col;
    EnumDisplayMonitors(nullptr, nullptr,
        [](HMONITOR hm, HDC, LPRECT, LPARAM lp) -> BOOL {
            auto* c = reinterpret_cast<Collector*>(lp);
            c->mons.push_back(hm);
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&col));
    if (col.mons.empty()) return MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY);
    // Put primary monitor at index 0
    HMONITOR primary = MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY);
    auto it = std::find(col.mons.begin(), col.mons.end(), primary);
    if (it != col.mons.end() && it != col.mons.begin()) {
        std::iter_swap(col.mons.begin(), it);
    }
    if (index < 0 || index >= int(col.mons.size())) index = 0;
    return col.mons[size_t(index)];
}

TargetRect compute_target_rect(bool monitor_mode, HWND target_hwnd, HMONITOR target_monitor) {
    TargetRect r{};
    if (monitor_mode) {
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (!target_monitor || !GetMonitorInfoW(target_monitor, &mi)) return r;
        r.screen_x = mi.rcMonitor.left;
        r.screen_y = mi.rcMonitor.top;
        r.width = mi.rcMonitor.right - mi.rcMonitor.left;
        r.height = mi.rcMonitor.bottom - mi.rcMonitor.top;
        r.crop_x = 0;
        r.crop_y = 0;
        r.valid = (r.width >= 32 && r.height >= 32);
        return r;
    }
    if (!target_hwnd || !IsWindow(target_hwnd) || IsIconic(target_hwnd) || !IsWindowVisible(target_hwnd)) {
        return r;
    }
    RECT cr{};
    POINT pt{0, 0};
    if (!GetClientRect(target_hwnd, &cr) || !ClientToScreen(target_hwnd, &pt)) return r;
    const int cw = cr.right - cr.left;
    const int ch = cr.bottom - cr.top;
    if (cw < 32 || ch < 32) return r;

    RECT frame{};
    if (FAILED(DwmGetWindowAttribute(target_hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &frame, sizeof(frame)))) {
        GetWindowRect(target_hwnd, &frame);
    }
    r.screen_x = pt.x;
    r.screen_y = pt.y;
    r.width = cw;
    r.height = ch;
    r.crop_x = std::max(0, int(pt.x - frame.left));
    r.crop_y = std::max(0, int(pt.y - frame.top));
    r.valid = true;
    return r;
}

bool is_hwnd_above(HWND upper, HWND lower) {
    if (!upper || !lower || upper == lower) return false;
    for (HWND cur = GetWindow(lower, GW_HWNDPREV); cur != nullptr; cur = GetWindow(cur, GW_HWNDPREV)) {
        if (cur == upper) return true;
    }
    return false;
}

bool needs_topmost_raise(HWND ov, HWND panel_hw) {
    RECT bounds{};
    if (!GetWindowRect(ov,&bounds)) return false;
    for (HWND prev = GetWindow(ov, GW_HWNDPREV); prev != nullptr; prev = GetWindow(prev, GW_HWNDPREV)) {
        // Owned popups (lens and ticker) must sit above their owner. Trying
        // to overtake them every tracking tick makes DWM restack the panel.
        const HWND root=GetAncestor(prev,GA_ROOTOWNER);
        if (root==ov || (panel_hw && root==panel_hw)) continue;
        if (!IsWindowVisible(prev) || IsIconic(prev)) continue;
        DWORD cloaked = 0;
        if (SUCCEEDED(DwmGetWindowAttribute(prev, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0) continue;
        RECT r{};
        if (!GetWindowRect(prev, &r) || (r.right - r.left) <= 1 || (r.bottom - r.top) <= 1) continue;
        RECT hit{};
        if (IntersectRect(&hit,&bounds,&r) && (GetWindowLongPtrW(prev, GWL_EXSTYLE) & WS_EX_TOPMOST)) return true;
    }
    return false;
}

void sync_overlay_window(OverlayState& st) {
    HWND ov = nullptr;
    HWND target = nullptr;
    HMONITOR mon = nullptr;
    std::string title_needle;
    HWND last_bl = nullptr;
    HWND last_ew = nullptr;
    const bool mon_mode = st.monitor_mode.load(std::memory_order_acquire);
    {
        std::lock_guard<std::mutex> g(st.lock);
        ov = st.overlay_hwnd;
        target = st.target_hwnd;
        mon = st.target_monitor;
        title_needle = st.title_match_lower;
        last_bl = st.last_borderless_hwnd;
        last_ew = st.last_elev_warn_hwnd;
    }
    if (!ov) return;
    if (mon_mode) {
        MONITORINFO info{sizeof(info)};
        if (!mon || !GetMonitorInfoW(mon,&info)) {
            mon = get_monitor_by_index(0);
            { std::lock_guard<std::mutex> g(st.lock); st.target_monitor = mon; }
            st.invalidate_capture();
        }
    }

    // Auto-reattach for --title-match (handles Launcher -> Game handoff like SkyrimSELauncher -> SkyrimSE,
    // or starting the overlay before launching the game!)
    if (!mon_mode && !title_needle.empty()) {
        const bool need_scan = (!target || !IsWindow(target) || !IsWindowVisible(target));
        bool launcher_active = false;
        if (!need_scan && target) {
            const std::string cur_t = to_lower_ascii(window_title_utf8(target));
            launcher_active = (cur_t.find("launcher") != std::string::npos);
        }
        HWND fg = GetForegroundWindow();
        // Do not steal a valid game target for a browser tab or console
        // that merely mentions the game in its title.
        bool game_foreground = false;
        if (fg && fg != target && fg != ov && !need_scan && !launcher_active) {
            const auto title = to_lower_ascii(window_title_utf8(fg));
            game_foreground = title == title_needle ||
                (title_needle.find("skyrim") != std::string::npos &&
                 overlay_extras::resolve_hwnd_exe_lower(fg, GetCurrentProcessId()) == "skyrimse.exe");
        }
        if (need_scan || launcher_active || game_foreground) {
            HWND found = game_foreground ? fg : find_window_by_title_substr(title_needle, ov);
            if (found && found != target) {
                {
                    std::lock_guard<std::mutex> g(st.lock);
                    st.target_hwnd = found;
                    st.target_monitor = nullptr;
                }
                target = found;
                st.invalidate_capture();
                std::fprintf(stderr, "[overlay] Auto-attached to window \"%s\" (HWND=%llu)\n",
                             window_title_utf8(found).c_str(),
                             static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(found)));
                std::fflush(stderr);
            }
        }
    }

    // Optional --force-borderless: convert windowed target to clean borderless fullscreen once per HWND
    if (!mon_mode && target && IsWindow(target) && st.force_borderless.load(std::memory_order_relaxed) && target != last_bl) {
        if (apply_force_borderless(target)) {
            std::fprintf(stderr, "[overlay] Applied --force-borderless fullscreen to \"%s\"\n",
                         window_title_utf8(target).c_str());
            std::fflush(stderr);
        }
        std::lock_guard<std::mutex> g(st.lock);
        st.last_borderless_hwnd = target;
    }

    // Report a privilege mismatch without assuming it caused the visibility problem.
    if (!is_current_process_elevated()) {
        HWND check_hw = mon_mode ? GetForegroundWindow() : target;
        if (check_hw && check_hw != ov && check_hw != last_ew && is_hwnd_elevated(check_hw)) {
            {
                std::lock_guard<std::mutex> g(st.lock);
                st.last_elev_warn_hwnd = check_hw;
            }
            std::fprintf(stderr,
                         "[overlay] WARNING: \"%s\" is running as Administrator while the overlay is not.\n"
                         "          Try running both programs normally with matching privileges.\n",
                         window_title_utf8(check_hw).c_str());
            std::fflush(stderr);
        }
    }

    // Per-game / per-app auto-profile tracking (debounced 400 ms; ignores desktop/shell/self)
    sync_active_app_profile(st, mon_mode, target);

    TargetRect tr = compute_target_rect(mon_mode, target, mon);
    if (tr.valid) {
        HMONITOR display = mon_mode ? mon : MonitorFromWindow(target,MONITOR_DEFAULTTONEAREST);
        if (st.tracked_display && st.tracked_display != display) st.invalidate_capture();
        st.tracked_display = display;
        const double t_hdr = now_ms();
        if (display != st.last_hdr_monitor || st.last_hdr_poll_ms <= 0.0 || (t_hdr - st.last_hdr_poll_ms) >= 1500.0) {
            refresh_os_hdr_state(st, display, st.last_hdr_poll_ms <= 0.0);
        }
    }
    const bool screen=st.enabled.load(std::memory_order_acquire);
    if(screen && st.panel_ptr) st.panel_ptr->fold_for_effect();
    const bool lens=tr.valid && st.lens_feed.overlaps(tr.screen_x,tr.screen_y,tr.width,tr.height);
    bool should_show = (screen || lens) && tr.valid;
    if (should_show && !mon_mode && !st.always_visible.load(std::memory_order_acquire)) {
        HWND fg = GetForegroundWindow();
        bool same_pid = false;
        if (fg && target) {
            DWORD p1 = 0, p2 = 0;
            GetWindowThreadProcessId(fg, &p1);
            GetWindowThreadProcessId(target, &p2);
            same_pid = (p1 != 0 && p1 == p2);
        }
        const bool fg_ok = (fg == target) || (fg == ov) || same_pid ||
                           (fg && target && GetAncestor(fg, GA_ROOTOWNER) == target);
        if (!fg_ok) should_show = false;
    }

    {
        std::lock_guard<std::mutex> g(st.lock);
        st.rect = tr;
    }
    st.waiting_focus.store(tr.valid && (screen || lens) && !should_show);
    if (!screen) st.dcomp_ready.store(false);
    if (!should_show && st.lens_feed.wanted.load()) st.lens_feed.invalidate();
    const bool prev_sc = st.should_capture.exchange(should_show, std::memory_order_acq_rel);
    if (prev_sc != should_show) {
        // An Alt+Tab out and back can complete while a present is pending.
        // Require a fresh image before making an opaque surface visible again.
        if ((st.opaque_active || hexen::wants_opaque(st.output.load())) && !should_show) st.invalidate_capture();
        else st.notify_worker();
    }
    update_track_timer_interval(st, ov, mon_mode, target, title_needle, should_show);

    const bool want_visible = screen && should_show && st.dcomp_ready.load(std::memory_order_acquire) &&
        st.presented_generation.load() == st.target_generation.load();
    if (!want_visible) {
        if (st.overlay_visible.exchange(false, std::memory_order_acq_rel) || IsWindowVisible(ov)) {
            ShowWindow(ov, SW_HIDE);
        }
        // The independent controls must remain reachable even before the first frame.
        if (st.panel_ptr && st.panel_ptr->is_visible() && needs_topmost_raise(st.panel_ptr->hwnd(), ov)) {
            ++st.stacking_repairs;
            SetWindowPos(st.panel_ptr->hwnd(), HWND_TOPMOST, 0,0,0,0, SWP_NOMOVE|SWP_NOSIZE|SWP_NOACTIVATE);
        }
        return;
    }

    RECT cur{};
    GetWindowRect(ov, &cur);
    const bool moved_or_resized =
        (cur.left != tr.screen_x) || (cur.top != tr.screen_y) ||
        ((cur.right - cur.left) != tr.width) || ((cur.bottom - cur.top) != tr.height);
    const bool was_vis = IsWindowVisible(ov) != FALSE;
    HWND panel_hw = (st.panel_ptr && st.panel_ptr->is_visible()) ? st.panel_ptr->hwnd() : nullptr;

    UINT flags = SWP_NOACTIVATE;
    if (!was_vis) {
        SetWindowDisplayAffinity(ov, WDA_EXCLUDEFROMCAPTURE);
        flags |= SWP_SHOWWINDOW;
    }
    if (moved_or_resized || !was_vis) {
        SetWindowPos(ov, HWND_TOPMOST, tr.screen_x, tr.screen_y, tr.width, tr.height, flags);
        if (!was_vis) SetWindowDisplayAffinity(ov, WDA_EXCLUDEFROMCAPTURE);
    } else if (needs_topmost_raise(ov, panel_hw)) {
        ++st.stacking_repairs;
        // Re-assert topmost ONLY when another external topmost window jumped above ov (avoids 60 Hz DWM/Z-order churn!)
        SetWindowPos(ov, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    if (panel_hw && !is_hwnd_above(panel_hw, ov)) {
        ++st.stacking_repairs;
        SetWindowPos(panel_hw, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    st.overlay_visible.store(true, std::memory_order_release);
}

void log_status(OverlayState& st, const char* event) {
    std::string plbl;
    {
        std::lock_guard<std::mutex> g(st.lock);
        const int npr = st.num_presets.load(std::memory_order_relaxed);
        const int pidx = st.active_preset_idx.load(std::memory_order_relaxed);
        if (npr > 0 && pidx >= 0 && pidx < int(st.presets.size())) {
            plbl = " | preset=" + st.presets[size_t(pidx)].label;
        }
    }
    static constexpr const char* kSplitNames[6] = {"off", "50%", "25%", "75%", "cursor", "loupe"};
    static constexpr const char* kXrayNames[3] = {"off", "delta", "heatmap"};
    const int sm = std::clamp(st.split_mode.load(std::memory_order_relaxed), 0, 5);
    const int xm = std::clamp(st.xray_mode.load(std::memory_order_relaxed), 0, 2);
    std::fprintf(stderr,
                 "[overlay] %s | %s%s | %s | comp=%s | str=%d%% | boost=%.2fx | split=%s | hud=%s | auto=%s | xray=%s\n",
                 event,
                 st.enabled.load() ? "ON" : st.lens_feed.wanted.load() ? "LENS" : "BYPASS",
                 plbl.c_str(),
                 st.sync_mode.load() ? "SYNC" : "ASYNC",
                 st.native_mode.load() ? "RGB-JBU" : "fast",
                 st.strength_pct.load(),
                 st.boost.load(),
                 kSplitNames[sm],
                 st.hud_guard.load() ? "on" : "off",
                 st.auto_preset.load() ? "on" : "off",
                 kXrayNames[xm]);
    std::fflush(stderr);
    if (st.panel_ptr) st.panel_ptr->repaint();
}

// Called on the UI thread from the tray and the controls.
void capture_action(OverlayState& st, HexEnTray::Action action) {
    if (action == HexEnTray::LockGame) {
        st.set_toast("Focus the game within 3 seconds");
        SetTimer(st.overlay_hwnd, TIMER_LOCK_GAME, 3000, nullptr);
        return;
    }
    KillTimer(st.overlay_hwnd, TIMER_LOCK_GAME);
    if (action == HexEnTray::Monitor) {
        std::lock_guard<std::mutex> g(st.lock);
        if (st.target_hwnd) st.target_monitor = MonitorFromWindow(st.target_hwnd,MONITOR_DEFAULTTONEAREST);
        if (!st.target_monitor) st.target_monitor = get_monitor_by_index(0);
        st.target_hwnd = nullptr;
        st.title_match_lower.clear();
        st.monitor_mode.store(true);
    } else if (action == HexEnTray::AutoCapture) st.capture_mode.store(int(CaptureBackend::Auto));
    else if (action == HexEnTray::WindowsCapture) st.capture_mode.store(int(CaptureBackend::Wgc));
    else if (action == HexEnTray::Duplication) st.capture_mode.store(int(CaptureBackend::Dxgi));
    st.invalidate_capture();
    sync_overlay_window(st);
}

LRESULT CALLBACK overlay_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
    auto* st = reinterpret_cast<OverlayState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (!st) return DefWindowProcW(hwnd, msg, wp, lp);

    switch (msg) {
        case WM_NCHITTEST:
            return HTTRANSPARENT;
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;
        case WM_ERASEBKGND:
            return 1;
        case WM_OVERLAY_SAMPLE_POWER:
            if (st->needs_frames() && !st->stop.load()) st->sample_live_power(now_ms());
            st->power_pending.store(false, std::memory_order_release);
            return 0;
        case WM_TIMER:
            if (wp == TIMER_TRACK_ID) {
                st->track_timer_ticks.fetch_add(1, std::memory_order_relaxed);
                if (st->stop.load(std::memory_order_acquire) && !st->worker_error.empty()) {
                    DestroyWindow(hwnd);
                    return 0;
                }
                sync_overlay_window(*st);
            } else if (wp == TIMER_LOCK_GAME) {
                KillTimer(hwnd, TIMER_LOCK_GAME);
                if (HWND fg = GetForegroundWindow(); fg && fg != hwnd && IsWindowVisible(fg) && !IsIconic(fg)) {
                    DWORD pid = 0;
                    GetWindowThreadProcessId(fg, &pid);
                    if (pid && pid != GetCurrentProcessId()) {
                        { std::lock_guard<std::mutex> g(st->lock);
                          st->target_hwnd = fg; st->target_monitor = nullptr; st->title_match_lower.clear(); }
                        st->monitor_mode.store(false);
                        st->invalidate_capture();
                        sync_overlay_window(*st);
                    }
                }
            } else if (wp == TIMER_EXIT_ID) {
                KillTimer(hwnd, TIMER_EXIT_ID);
                st->stop.store(true, std::memory_order_release);
                st->notify_worker();
                DestroyWindow(hwnd);
            }
            return 0;
        case WM_OVERLAY_APPLY_STATE:
            sync_overlay_window(*st);
            return 0;
        case WM_OVERLAY_DCOMP_READY:
            SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE);
            sync_overlay_window(*st);
            SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE);
            if (st->panel_ptr && st->panel_ptr->is_visible() && st->panel_ptr->hwnd()) {
                SetWindowDisplayAffinity(st->panel_ptr->hwnd(), WDA_EXCLUDEFROMCAPTURE);
            }
            return 0;
        case WM_OVERLAY_REBUILD_PANEL: {
            if (st->panel_ptr) {
                std::vector<unified_panel::LadderPreset> pr_copy;
                {
                    std::lock_guard<std::mutex> g(st->lock);
                    pr_copy = st->presets;
                }
                st->panel_ptr->update_presets(pr_copy);
            }
            return 0;
        }
        case WM_DISPLAYCHANGE:
            // Display resolution/mode or HDR toggle (Win+Alt+B) changed:
            // refresh OS HDR state, re-sync overlay bounds, and trigger clean capture re-attachment!
            refresh_os_hdr_state(*st, st->tracked_display);
            st->invalidate_capture();
            sync_overlay_window(*st);
            return 0;
        case WM_SETTINGCHANGE:
            refresh_os_hdr_state(*st, st->tracked_display);
            return 0;
        case WM_HOTKEY: {
            switch (int(wp)) {
                case HK_TOGGLE: {
                    const bool next = !st->enabled.load();
                    st->startup_bypass=false;
                    st->enabled.store(next, std::memory_order_release);
                    st->tray.refresh();
                    sync_overlay_window(*st);
                    st->notify_worker();
                    log_status(*st, next ? "Enabled (Ctrl+Alt+F8)" : "Full-screen effect off (Ctrl+Alt+F8)");
                    break;
                }
                case HK_STRENGTH_DOWN: {
                    int v = std::max(10, st->strength_pct.load() - 10);
                    st->strength_pct.store(v);
                    save_overlay_prefs(*st);
                    log_status(*st, "Strength -10% (Ctrl+Alt+F9)");
                    break;
                }
                case HK_STRENGTH_UP: {
                    int v = std::min(100, st->strength_pct.load() + 10);
                    st->strength_pct.store(v);
                    save_overlay_prefs(*st);
                    log_status(*st, "Strength +10% (Ctrl+Alt+F10)");
                    break;
                }
                case HK_MODE_TOGGLE: {
                    st->native_mode.store(!st->native_mode.load());
                    save_overlay_prefs(*st);
                    log_status(*st, "Toggled composition mode (Ctrl+Alt+F7)");
                    break;
                }
                case HK_RELOCK_ACTIVE: {
                    HWND fg = GetForegroundWindow();
                    HWND cur_tgt = nullptr;
                    {
                        std::lock_guard<std::mutex> g(st->lock);
                        cur_tgt = st->target_hwnd;
                    }
                    if (!st->monitor_mode.load() && fg && cur_tgt == fg) {
                        HMONITOR mon = MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST);
                        if (!mon) mon = get_monitor_by_index(0);
                        {
                            std::lock_guard<std::mutex> g(st->lock);
                            st->target_hwnd = nullptr;
                            st->target_monitor = mon;
                        }
                        st->monitor_mode.store(true);
                        st->target_generation.fetch_add(1);
                        sync_overlay_window(*st);
                        st->notify_worker();
                        std::fprintf(stderr, "[overlay] Switched back to whole-screen Monitor mode (Ctrl+Alt+F6)\n");
                        std::fflush(stderr);
                    } else if (fg && fg != hwnd && IsWindowVisible(fg) && !IsIconic(fg)) {
                        {
                            std::lock_guard<std::mutex> g(st->lock);
                            st->target_hwnd = fg;
                            st->target_monitor = nullptr;
                            st->title_match_lower.clear();
                        }
                        st->monitor_mode.store(false);
                        st->target_generation.fetch_add(1);
                        sync_overlay_window(*st);
                        st->notify_worker();
                        std::fprintf(stderr, "[overlay] Locked onto window HWND=%llu \"%s\" (Ctrl+Alt+F6)\n",
                                     static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(fg)),
                                     window_title_utf8(fg).c_str());
                        std::fflush(stderr);
                    }
                    break;
                }
                case HK_BOOST_CYCLE: {
                    int idx = (st->boost_idx.load() + 1) % int(kBoostCycle.size());
                    st->boost_idx.store(idx);
                    st->boost.store(kBoostCycle[size_t(idx)]);
                    save_overlay_prefs(*st);
                    log_status(*st, "Cycled boost (Ctrl+Alt+F11)");
                    break;
                }
                case HK_EXIT: {
                    std::fprintf(stderr, "[overlay] Exit requested (Ctrl+Alt+F12)\n");
                    std::fflush(stderr);
                    st->stop.store(true, std::memory_order_release);
                    st->notify_worker();
                    PostQuitMessage(0);
                    break;
                }
                case HK_TOGGLE_PANEL_INS:
                case HK_TOGGLE_PANEL_M: {
                    if (st->panel_ptr) {
                        st->panel_ptr->toggle();
                        st->show_panel.store(st->panel_ptr->is_visible(), std::memory_order_relaxed);
                    }
                    break;
                }
                case HK_PRESET_PREV:
                case HK_PRESET_NEXT: {
                    std::vector<unified_panel::LadderPreset> pr_copy;
                    {
                        std::lock_guard<std::mutex> g(st->lock);
                        pr_copy = st->presets;
                    }
                    const int npr = st->num_presets.load(std::memory_order_acquire);
                    if (npr > 1 && npr <= int(pr_copy.size())) {
                        const int cur = st->active_preset_idx.load(std::memory_order_relaxed);
                        const int delta = (int(wp) == HK_PRESET_NEXT) ? 1 : -1;
                        int nxt = (cur + delta + npr) % npr;
                        for (int step = 0; step < npr; ++step) {
                            if (!pr_copy[size_t(nxt)].ui_hidden) break;
                            nxt = (nxt + delta + npr) % npr;
                        }
                        st->active_preset_idx.store(nxt, std::memory_order_release);
                        if (st->auto_preset.exchange(false, std::memory_order_release)) {
                            st->set_toast("Manual preset (Auto OFF)");
                        }
                        save_overlay_prefs(*st);
                        log_status(*st, delta > 0 ? "Preset next (Ctrl+Alt+PgDn)" : "Preset prev (Ctrl+Alt+PgUp)");
                    }
                    break;
                }
                case HK_TOGGLE_2X: {
                    std::vector<unified_panel::LadderPreset> pr_copy;
                    {
                        std::lock_guard<std::mutex> g(st->lock);
                        pr_copy = st->presets;
                    }
                    const int npr = st->num_presets.load(std::memory_order_acquire);
                    if (npr > 1 && npr <= int(pr_copy.size())) {
                        const int cur = st->active_preset_idx.load(std::memory_order_relaxed);
                        const bool cur2 = pr_copy[size_t(cur)].is_2x;
                        int target_idx = cur;
                        // Prefer playable mixed 2x_320_384 <-> 1x_384 (skipping hidden redundant rungs).
                        for (int i = 0; i < npr; ++i) {
                            if (pr_copy[size_t(i)].ui_hidden) continue;
                            if (pr_copy[size_t(i)].is_2x != cur2) {
                                target_idx = i;
                                if ((!cur2 && pr_copy[size_t(i)].id == "2x_320_384") ||
                                    (cur2 && pr_copy[size_t(i)].id == "1x_384")) break;
                            }
                        }
                        if (target_idx != cur) {
                            st->active_preset_idx.store(target_idx, std::memory_order_release);
                            save_overlay_prefs(*st);
                            log_status(*st, "Toggled 1x <-> 2x ladder (Ctrl+Alt+2)");
                        }
                    }
                    break;
                }
                case HK_TOGGLE_SYNC: {
                    st->select_sync(!st->sync_mode.load());
                    save_overlay_prefs(*st);
                    log_status(*st, "Toggled SYNC <-> ASYNC (Ctrl+Alt+S)");
                    break;
                }
                case HK_CYCLE_SPLIT: {
                    const int nxt = (st->split_mode.load(std::memory_order_relaxed) + 1) % 6;
                    st->split_mode.store(nxt, std::memory_order_release);
                    save_overlay_prefs(*st);
                    log_status(*st, "Cycled Split / Cursor Wipe / Loupe (Ctrl+Alt+C)");
                    break;
                }
                case HK_CYCLE_MODEL: {
                    const int nf = st->num_families.load(std::memory_order_acquire);
                    if (nf > 1) {
                        const int nxt = (st->active_family_idx.load(std::memory_order_relaxed) + 1) % nf;
                        st->active_family_idx.store(nxt, std::memory_order_release);
                        st->notify_worker();
                        log_status(*st, "Switching Model Family (Ctrl+Alt+F5)");
                    }
                    break;
                }
                case HK_SNAPSHOT: {
                    st->snapshot_requested.store(true, std::memory_order_release);
                    st->notify_worker();
                    st->set_toast("Capturing Before / After / Split PNG...");
                    break;
                }
                case HK_MINI_PANEL: {
                    const bool nm = !st->mini_panel.load(std::memory_order_relaxed);
                    st->mini_panel.store(nm, std::memory_order_release);
                    if (st->panel_ptr) {
                        st->panel_ptr->set_mini_mode(nm);
                        if (!st->panel_ptr->is_visible()) {
                            st->panel_ptr->show(true);
                            st->show_panel.store(true, std::memory_order_relaxed);
                        }
                    }
                    save_overlay_prefs(*st);
                    log_status(*st, nm ? "Collapsed to Corner Mini-Pill (Ctrl+Alt+N)" : "Expanded Control Panel (Ctrl+Alt+N)");
                    break;
                }
                case HK_HUD_GUARD: {
                    const bool nh = !st->hud_guard.load(std::memory_order_relaxed);
                    st->hud_guard.store(nh, std::memory_order_release);
                    save_overlay_prefs(*st);
                    st->set_toast(nh ? "HUD Text Guard: ON" : "HUD Text Guard: OFF");
                    log_status(*st, nh ? "HUD Text Guard ON (Ctrl+Alt+H)" : "HUD Text Guard OFF (Ctrl+Alt+H)");
                    break;
                }
                case HK_AUTO_PRESET: {
                    const bool na = !st->auto_preset.load(std::memory_order_relaxed);
                    st->auto_preset.store(na, std::memory_order_release);
                    save_overlay_prefs(*st);
                    st->set_toast(na ? "Auto-Cadence Governor: ON" : "Auto-Cadence Governor: OFF");
                    log_status(*st, na ? "Auto-Cadence Governor ON (Ctrl+Alt+A)" : "Auto-Cadence Governor OFF (Ctrl+Alt+A)");
                    break;
                }
                case HK_XRAY_CYCLE: {
                    const int nx = (st->xray_mode.load(std::memory_order_relaxed) + 1) % 3;
                    st->xray_mode.store(nx, std::memory_order_release);
                    static constexpr const char* kXToast[3] = {"X-Ray View: OFF", "X-Ray: 4x Relighting Delta", "X-Ray: AO Cyan / Bounce Heatmap"};
                    st->set_toast(kXToast[nx]);
                    log_status(*st, "Cycled Neural X-Ray View (Ctrl+Alt+D)");
                    break;
                }
                case HK_HDR_CYCLE: {
                    if(!st->have_hdr_texture) {
                        st->set_toast("HDR requires FP16 texture and render support");
                        break;
                    }
                    const int nxt = (st->hdr_mode.load(std::memory_order_relaxed) + 1) % 3;
                    st->hdr_mode.store(nxt, std::memory_order_release);
                    refresh_os_hdr_state(*st, st->tracked_display, true);
                    save_overlay_prefs(*st);
                    st->notify_worker();
                    st->set_toast(hdr_mode_toast_text(*st));
                    log_status(*st, "Cycled HDR Mode (Ctrl+Alt+R)");
                    break;
                }
                default:
                    break;
            }
            return 0;
        }
        case WM_DESTROY:
            st->stop.store(true, std::memory_order_release);
            st->notify_worker();
            PostQuitMessage(0);
            return 0;
        default:
            return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

// -----------------------------------------------------------------------------
// Decoupled Async Hexagon V81 Producer || Unblocked Native-FPS Display Consumer
// (Shared between run_worker, --self-test, --verify-sync-async, and --verify-async-zerocopy.)
// -----------------------------------------------------------------------------
uint64_t fnv1a_64(const void* data, size_t bytes);

static FramePower frame_power(OverlayState& st, bool async) {
    return {st.relax_idle_power.load(std::memory_order_relaxed),
            st.use_preset_polling || (async && st.rpc_polling_pass2_us >= 0),
            st.use_preset_polling, st.idle_restore_transitions,
            async && st.thermal_guard.load(std::memory_order_relaxed)
                ? st.thermal_poll_us.load(std::memory_order_relaxed) : -1};
}

// Only the owner of the inference slot uses this timer. A busy display can
// still submit hundreds of exact repeats while Hexagon has no work to do.
static void cached_frame_idle(overlay_extras::NpuIdleTimer& idle, bool hit,
                              HexagonSession& hex, OverlayState& st) {
    if (!hit || !st.relax_idle_power.load(std::memory_order_relaxed)) {
        idle.reset();
        return;
    }
    if (!idle.ready(now_ms(), false) || hex.is_idle_power_relaxed()) return;
    if (hex.set_idle_power_relaxed(true))
        st.idle_relax_transitions.fetch_add(1, std::memory_order_relaxed);
    else
        idle.reset();
}

// Only the display consumer touches this scratch. The producer's proxy and
// edit stay immutable even when several display ticks share the same result.
struct DisplayAlignment {
    hexen::motion::Batch* motion=nullptr;
    universal_teacher::LocalMotion field;
    hexen::RejectionHistory cuts;
    pan::Mode pan_mode=pan::Mode::Off;
    bool refine_host=false;
    std::atomic<bool> prefer_fresh{false};
    std::atomic<uint64_t> hard_cut_epoch{0};
    // Skipping alignment during a preset change must never carry scratch
    // rows from the previous grid into a new display tick.
    struct Result {
        bool accept = true;
        int dx = 0, dy = 0;
        float sub_dx = 0.0f, sub_dy = 0.0f;
        const universal_teacher::LocalMotion* motion = nullptr;
        double prediction_ms=0;
        const std::vector<float>* predicted=nullptr;
        double local_ms = 0;
        bool recovered=false;
        float weight=1.f;
        enum class Reason { Grid, Invalid, Mismatch };
        Reason reason=Reason::Grid; // A grid switch skips align() altogether.
    };
    std::vector<double> costs;
    uint64_t frames = 0, applied = 0, path_tiles=0, path_guides=0;
    float smooth_weight = 1.0f;

    void reset_stats() { costs.clear(); frames = applied = path_tiles = path_guides = 0; field.clear_path(); smooth_weight = 1.0f; }

    Result align(const universal_teacher::UniversalTeacherEngine& engine,
                 const std::vector<float>& ref, const std::vector<float>& edit,
                 universal_teacher::ProxyView cur, bool enabled,
                 returnal_fast::ThreadPool& pool, bool measure, HybridStats* regions=nullptr,
                 hexen::EffectPredictor* predictor=nullptr, double key_ms=0, double target_ms=0,
                 hexen::EffectClock* clock=nullptr) {
        Result result;
        result.accept = engine.align_display(ref, cur, result.dx, result.dy, enabled, pan_mode,
                                             &result.recovered, &result.weight,
                                             &result.sub_dx, &result.sub_dy);
        const bool regional=enabled && regions && ref.size()==cur.size() &&
            ref.size()==size_t(engine.grid_w())*engine.grid_h()*3;
        const bool phase_check=regional || (refine_host && enabled && !regions &&
            ref.size()==cur.size() && ref.size()==size_t(engine.grid_w())*engine.grid_h()*3);
        if (result.accept && phase_check &&
            hexen::RegionGuard::refine(ref.data(),cur.data(),engine.grid_w(),engine.grid_h(),
                                      result.dx,result.dy)) {
            result.sub_dx=result.sub_dy=0;
            if (regions) ++regions->refined;
        } else if (!result.accept && regional &&
            hexen::RegionGuard::recover(ref.data(),cur.data(),engine.grid_w(),engine.grid_h(),
                                       result.dx,result.dy)) {
            // Display-only salvage. The producer still sees the cut boundary.
            hard_cut_epoch.fetch_add(1,std::memory_order_relaxed);
            result.accept=true;
            result.sub_dx=result.sub_dy=0;
            ++regions->regional;
        }
        if (phase_check && result.accept && (result.dx || result.dy) &&
            hexen::RegionGuard::phase(ref.data(),cur.data(),engine.grid_w(),engine.grid_h(),
                                      result.dx,result.dy,result.sub_dx,result.sub_dy)) {
            if (regions) ++regions->phase_fits;
        }
        if (!result.accept) {
            const size_t expected=size_t(engine.grid_w())*engine.grid_h()*3;
            result.reason=ref.size()!=expected || cur.size()!=expected
                ? Result::Reason::Invalid : Result::Reason::Mismatch;
            if (result.reason == Result::Reason::Mismatch) {
                hard_cut_epoch.fetch_add(1, std::memory_order_relaxed);
            }
            smooth_weight = 0.0f;
        } else {
            const float tw = result.recovered ? result.weight : 1.0f;
            if (tw < smooth_weight) {
                smooth_weight = 0.35f * smooth_weight + 0.65f * tw;
            } else if (tw > smooth_weight) {
                smooth_weight = std::min(tw, smooth_weight + 0.34f);
            }
            result.weight = smooth_weight;
        }
        prefer_fresh.store(cuts.observe(result.accept), std::memory_order_relaxed);
        if (!result.accept || !enabled) {
            if (predictor) predictor->clear();
            field.clear_path();
            return result;
        }
        if (predictor) {
            const double start=measure?now_ms():0;
            auto& rgb=predictor->apply(ref,edit,engine.grid_w(),engine.grid_h(),key_ms,target_ms,
                                       cur.data(),result.dx,result.dy);
            if (&rgb!=&edit) result.predicted=&rgb;
            if (measure) result.prediction_ms=now_ms()-start;
        }
        const double t = measure ? now_ms() : 0.0;
        if (predictor) {
            field.observe(cur,engine.grid_w(),engine.grid_h(),target_ms,pool);
            ++path_guides;
        } else field.clear_path();
        auto* refine=predictor?motion:nullptr;
        if(clock && clock->mode==hexen::Rate::AdaptiveHalf) {
            refine=motion && key_ms>=clock->reset_at && target_ms>key_ms && target_ms-key_ms<=120 &&
                clock->claim_warp(target_ms) && motion->backoff.allow(hexen::motion::stamp()) ? motion : nullptr;
        }
        if (field.build(ref, result.predicted?*result.predicted:edit, cur, engine.grid_w(), engine.grid_h(),
                        result.dx, result.dy, pool, predictor?key_ms:0, target_ms,refine))
            result.motion = &field;
        if (measure) {
            result.local_ms = now_ms() - t;
            ++frames;
            if (result.motion) ++applied;
            path_tiles+=field.traced();
            if (costs.size() < 20000) costs.push_back(result.local_ms);
        }
        return result;
    }
};

struct AsyncTeacherRunner {
    DisplayAlignment alignment;
    hexen::HostCadence host_rate;
    // The display is the sole submitter. Its ProxyView expires before the
    // next submission. During that interval the unified worker only reads
    // input elements and swaps allocations between pending, in-flight and
    // pool-owned buffers. Keep even failed in-flight work alive until join.
    std::vector<float> in_flight1, in_flight2;
    std::mutex mu;
    std::condition_variable cv_in;
    std::condition_variable cv_out;
    HANDLE ready_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    std::thread thr;
    bool started = false;
    bool stop_req = false;
    bool pause_req = false;
    bool paused = true;

    bool is_producer_idle() {
        std::lock_guard<std::mutex> lk(mu);
        return started && !paused && !pause_req && !stop_req && !err &&
               (pending_seq == finished_pending_seq);
    }
    bool can_join_frame() {
        std::lock_guard<std::mutex> lk(mu);
        return started && !paused && !pause_req && !stop_req && !err &&
               pending_seq==finished_pending_seq && disp_seq>0 && ready_seq==disp_seq;
    }

    std::vector<float> pending_proxy;
    std::vector<float> pending_proxy2;
    int pending_preset = 0;
    uint64_t pending_seq = 0;
    double pending_capture_ms = 0.0;
    double pending_capture_lead_ms = -1.0;
    // Host-clock times move under mu with the same submission and publication.
    // Staging redraws preserve the timestamp of the original captured pixels.
    using Timing = hexen::DeliveryTiming;
    Timing pending_time, ready_time, display_time;
    void stamp_pending(double capture,double source,hexen::PairPolicy policy) {
        pending_capture_ms=capture;
        pending_time={source,(source>0 || policy==hexen::PairPolicy::Predictive) ? now_ms() : 0.};
    }
    void mark_taken() {
        display_time=ready_time;
        if(display_time.source>0) display_time.taken=now_ms();
    }
    uint64_t finished_pending_seq = 0;
    // Only consume a result for the same staged image. A newer capture always
    // follows the normal submission path, even if the producer has caught up.
    uint64_t gap_checks=0, gap_presents=0;
    std::vector<double> dispatch_ms;
    bool stage_ready(double stamp) {
        std::lock_guard<std::mutex> lk(mu);
        return ready_seq>disp_seq && ready_capture_ms==stamp && pending_seq==finished_pending_seq &&
               last_hex_ms>0 && !paused && !pause_req && !err;
    }
    float temporal_val = 0.30f;

    // Zero-copy owned immutable pair publication (default path)
    std::shared_ptr<const PublishedEffect> ready_effect;
    std::shared_ptr<const PublishedEffect> disp_effect;
    std::vector<std::shared_ptr<PublishedEffect>> effect_pool_;
    std::atomic<bool> verify_checksums{false};
    std::atomic<size_t> peak_pool_buffers{0};

    // Legacy copy-based buffers (retained strictly for --legacy-async-copy A/B control)
    std::vector<float> ready_edit;
    std::vector<float> ready_proxy;
    int ready_out_gidx = 0;
    uint64_t ready_seq = 0;
    double ready_capture_ms = 0.0;
    double ready_capture_lead_ms = -1.0;
    double last_front_ms = 0.0, last_hex_ms = 0.0, last_back_ms = 0.0;
    double last_bridge_ms = 0.0, last_bridge_interp_ms = 0.0, last_bridge_lift2_ms = 0.0;
    std::exception_ptr err;

    // Lightweight mutex & CPU telemetry (producer fields guarded by mu; consumer fields display-thread private)
    bool last_used_legacy_copy = false;
    bool last_used_reuse_history = false;
    AnyStudentEngine* bound_engine_ = nullptr;
    std::vector<double> prod_publish_lock_us;
    std::vector<double> prod_post_npu_cpu_ms;
    std::vector<double> disp_consume_lock_us;
    std::vector<double> pass1_qnn_ms_samples;
    std::vector<double> pass2_qnn_ms_samples;
    std::vector<double> executed_qnn_ms_samples;
    uint64_t fresh_effects_published = 0;
    std::atomic<uint64_t> published_effects_atomic{0};
    uint64_t fresh_effects_consumed = 0;
    uint64_t late_checks = 0, late_hits = 0;
    uint64_t elastic_sync_attempts = 0, elastic_sync_hits = 0;
    uint64_t slipstream_p1_reused = 0, slipstream_p1_aborted_cut = 0;
    std::atomic<double> next_expected_work_ms{0.0};
    uint64_t pair_waits = 0, pair_hits = 0;
    double pair_wait_ms = 0;
    std::vector<double> pickup_ms;
    uint64_t conditioned_inputs=0,unwarped_inputs=0,held_inputs=0;
    double input_cost_ms=0;
    unsigned late_misses = 0, late_skip = 0;
    double late_wait_ms = 0.0;

    // A publication just after the latch would otherwise cost a whole extra
    // display interval. Sleep only for a near-due result, never spin or wait
    // for a slow graph, a capped producer, or the first edit.
    void catch_near_ready(std::unique_lock<std::mutex>& lock, double cap_hz) {
        if (late_skip) { --late_skip; return; }
        if (cap_hz > 0 || !disp_effect || !disp_seq || ready_seq != disp_seq ||
            pending_seq == finished_pending_seq || last_hex_ms <= 0 || paused || pause_req || stop_req || err)
            return;
        const double start = now_ms();
        const double age = start - pending_capture_ms;
        if (age < 6 || age > 25 || age < last_hex_ms || age > last_hex_ms + 4) return;
        ++late_checks;
        cv_out.wait_for(lock, std::chrono::microseconds(800), [&] {
            return ready_seq != disp_seq || err || stop_req || pause_req;
        });
        late_wait_ms += now_ms() - start;
        if (ready_seq != disp_seq) { ++late_hits; late_misses = 0; }
        else if (++late_misses >= 3) { late_misses = 0; late_skip = 60; }
    }
    uint64_t prod_pair_copy_ops = 0;
    uint64_t prod_proxy_restore_copy_ops = 0;
    uint64_t prod_copied_bytes_total = 0;
    uint64_t history_copy_ops = 0;
    uint64_t history_copied_bytes_total = 0;
    std::atomic<uint64_t> writable_buffer_waits{0};
    double qnn_exec_thread_cpu_ms_total = 0.0;
    double pass1_qnn_cpu_ms_total = 0.0;
    double pass2_qnn_cpu_ms_total = 0.0;
    double producer_thread_cpu_ms_total = 0.0;
    uint64_t disp_pair_copy_ops = 0;
    uint64_t disp_copied_bytes_total = 0;

    std::vector<float> disp_proxy_scratch;
    std::vector<float> disp_proxy2_scratch;
    // Swap both diagnostic images with the published correction under mu.
    AnyStudentEngine::Inputs ready_inputs, disp_inputs;
    std::vector<float> cur_proxy_copy;
    std::vector<float> disp_edit;
    std::vector<float> disp_proxy;
    int disp_out_gidx = 0;
    uint64_t disp_seq = 0;
    double disp_capture_ms = 0.0;
    double disp_capture_lead_ms = -1.0;
    double prev_present_ms = 0.0;

    // Producer-private buffer recycler: returns a buffer solely owned by effect_pool_ (use_count == 1)
    // so neither ready_effect nor any in-flight display consumer can ever observe a mutation.
    std::shared_ptr<PublishedEffect> acquire_writable_effect() {
        for (auto& slot : effect_pool_) {
            if (slot && slot.use_count() == 1) {
                std::atomic_thread_fence(std::memory_order_acquire);
                return slot;
            }
        }
        auto fresh = std::make_shared<PublishedEffect>();
        effect_pool_.push_back(fresh);
        const size_t sz = effect_pool_.size();
        size_t cur_peak = peak_pool_buffers.load(std::memory_order_relaxed);
        while (sz > cur_peak && !peak_pool_buffers.compare_exchange_weak(cur_peak, sz, std::memory_order_relaxed)) {}
        return fresh;
    }

    void reset_stats() {
        std::lock_guard<std::mutex> lk(mu);
        prod_publish_lock_us.clear();
        prod_post_npu_cpu_ms.clear();
        disp_consume_lock_us.clear();
        pass1_qnn_ms_samples.clear();
        pass2_qnn_ms_samples.clear();
        executed_qnn_ms_samples.clear();
        fresh_effects_published = 0;
        published_effects_atomic.store(0, std::memory_order_relaxed);
        fresh_effects_consumed = 0;
        late_checks = late_hits = 0;
        elastic_sync_attempts = elastic_sync_hits = 0;
        slipstream_p1_reused = slipstream_p1_aborted_cut = 0;
        next_expected_work_ms.store(0.0, std::memory_order_relaxed);
        gap_checks=gap_presents=0;
        dispatch_ms.clear();
        alignment.reset_stats();
        pair_waits = pair_hits = 0;
        pair_wait_ms = 0;
        pickup_ms.clear();
        conditioned_inputs=unwarped_inputs=held_inputs=0; input_cost_ms=0;
        late_wait_ms = 0;
        prod_pair_copy_ops = 0;
        prod_proxy_restore_copy_ops = 0;
        prod_copied_bytes_total = 0;
        history_copy_ops = 0;
        history_copied_bytes_total = 0;
        writable_buffer_waits.store(0, std::memory_order_relaxed);
        qnn_exec_thread_cpu_ms_total = 0.0;
        pass1_qnn_cpu_ms_total = 0.0;
        pass2_qnn_cpu_ms_total = 0.0;
        producer_thread_cpu_ms_total = 0.0;
        disp_pair_copy_ops = 0;
        disp_copied_bytes_total = 0;
        if (bound_engine_) bound_engine_->reset_sigmoid_skip_stats();
    }

    Json telemetry_json() {
        std::vector<double> plk, pcpu, dlk, p1q, p2q, executed;
        uint64_t pub_n = 0, con_n = 0, p_pair = 0, p_rest = 0, p_bytes = 0, d_pair = 0, d_bytes = 0;
        uint64_t h_ops = 0, h_bytes = 0;
        double qnn_cpu_ms = 0.0, p1_cpu_ms = 0.0, p2_cpu_ms = 0.0, prod_cpu_ms = 0.0;
        uint64_t wait_n = 0, hit_n = 0, pair_n = 0, newer_n = 0;
        uint64_t es_att = 0, es_hit = 0, ss_reused = 0, ss_abort = 0;
        double held_ms = 0;
        std::vector<double> pickup;
        Json history_stats;
        double wait_ms = 0.0;
        bool leg = false, reuse_h = false;
        {
            std::lock_guard<std::mutex> lk(mu);
            plk = prod_publish_lock_us;
            pcpu = prod_post_npu_cpu_ms;
            dlk = disp_consume_lock_us;
            p1q = pass1_qnn_ms_samples;
            p2q = pass2_qnn_ms_samples;
            executed = executed_qnn_ms_samples;
            pub_n = fresh_effects_published;
            con_n = fresh_effects_consumed;
            pair_n = pair_waits;
            newer_n = pair_hits;
            held_ms = pair_wait_ms;
            pickup = pickup_ms;
            history_stats={{"conditioned",conditioned_inputs},{"reset",unwarped_inputs},
                           {"held",held_inputs},{"worker_ms",input_cost_ms}};
            wait_n = late_checks;
            hit_n = late_hits;
            es_att = elastic_sync_attempts;
            es_hit = elastic_sync_hits;
            ss_reused = slipstream_p1_reused;
            ss_abort = slipstream_p1_aborted_cut;
            wait_ms = late_wait_ms;
            p_pair = prod_pair_copy_ops;
            p_rest = prod_proxy_restore_copy_ops;
            p_bytes = prod_copied_bytes_total;
            h_ops = history_copy_ops;
            h_bytes = history_copied_bytes_total;
            qnn_cpu_ms = qnn_exec_thread_cpu_ms_total;
            p1_cpu_ms = pass1_qnn_cpu_ms_total;
            p2_cpu_ms = pass2_qnn_cpu_ms_total;
            prod_cpu_ms = producer_thread_cpu_ms_total;
            d_pair = disp_pair_copy_ops;
            d_bytes = disp_copied_bytes_total;
            leg = last_used_legacy_copy;
            reuse_h = last_used_reuse_history;
        }
        uint64_t sig_elig = 0, sig_tot = 0;
        if (bound_engine_) bound_engine_->get_sigmoid_skip_stats(sig_elig, sig_tot);
        const double inv_pub = pub_n > 0 ? 1.0 / double(pub_n) : 0.0;
        const double inv_con = con_n > 0 ? 1.0 / double(con_n) : 0.0;
        return Json{
            {"legacy_async_copy", leg},
            {"reuse_published_history", reuse_h},
            {"fresh_effects_published", pub_n},
            {"fresh_effects_consumed", con_n},
            {"local_motion_frames", alignment.frames},
            {"local_motion_applied", alignment.applied},
            {"source_motion_guides",alignment.path_guides},{"source_motion_tiles",alignment.path_tiles},
            {"local_motion_ms_median", percentile(alignment.costs, 0.50)},
            {"local_motion_ms_p95", percentile(alignment.costs, 0.95)},
            {"input_history",history_stats},
            {"pair_waits", pair_n}, {"pair_hits", newer_n}, {"pair_wait_ms", held_ms},
            {"pickup_ms_med", percentile(pickup, 0.5)}, {"pickup_ms_p95", percentile(pickup, 0.95)},
            {"gap_checks",gap_checks}, {"gap_presents",gap_presents},
            {"dispatch_ms_p50",percentile(dispatch_ms,.50)},{"dispatch_ms_p95",percentile(dispatch_ms,.95)},
            {"late_checks", wait_n}, {"late_hits", hit_n}, {"late_wait_ms", wait_ms},
            {"elastic_sync_attempts", es_att}, {"elastic_sync_hits", es_hit},
            {"slipstream_p1_reused", ss_reused}, {"slipstream_p1_aborted_cut", ss_abort},
            {"peak_pool_buffers", peak_pool_buffers.load(std::memory_order_relaxed)},
            {"writable_buffer_waits", writable_buffer_waits.load(std::memory_order_relaxed)},
            {"prod_pair_copies_per_effect", double(p_pair) * inv_pub},
            {"prod_proxy_restore_copies_per_effect", double(p_rest) * inv_pub},
            {"disp_pair_copies_per_effect", double(d_pair) * inv_con},
            {"prod_copied_bytes_per_effect", double(p_bytes) * inv_pub},
            {"disp_copied_bytes_per_effect", double(d_bytes) * inv_con},
            {"total_copied_bytes_per_effect", double(p_bytes) * inv_pub + double(d_bytes) * inv_con},
            {"history_copy_ops_per_effect", double(h_ops) * inv_pub},
            {"history_copied_bytes_total", h_bytes},
            {"history_copied_bytes_per_effect", double(h_bytes) * inv_pub},
            {"qnn_exec_thread_cpu_ms_total", qnn_cpu_ms},
            {"qnn_exec_thread_cpu_ms_per_effect", qnn_cpu_ms * inv_pub},
            {"pass1_qnn_cpu_ms_per_effect", p1_cpu_ms * inv_pub},
            {"pass2_qnn_cpu_ms_per_effect", p2_cpu_ms * inv_pub},
            {"pass1_qnn_ms_med", percentile(p1q, 0.50)},
            {"pass1_qnn_ms_p95", percentile(p1q, 0.95)},
            {"pass2_qnn_ms_med", percentile(p2q, 0.50)},
            {"pass2_qnn_ms_p95", percentile(p2q, 0.95)},
            {"executed_qnn_samples", executed.size()},
            {"executed_qnn_ms_med", percentile(executed, 0.50)},
            {"executed_qnn_ms_p95", percentile(executed, 0.95)},
            {"producer_thread_cpu_ms_total", prod_cpu_ms},
            {"producer_thread_cpu_ms_per_effect", prod_cpu_ms * inv_pub},
            {"sigmoid_skip_eligible_groups", sig_elig},
            {"sigmoid_skip_total_groups", sig_tot},
            {"sigmoid_skip_eligible_fraction", sig_tot > 0 ? double(sig_elig) / double(sig_tot) : 0.0},
            {"prod_publish_lock_us_med", percentile(plk, 0.50)},
            {"prod_publish_lock_us_p95", percentile(plk, 0.95)},
            {"prod_publish_lock_us_p99", percentile(plk, 0.99)},
            {"disp_consume_lock_us_med", percentile(dlk, 0.50)},
            {"disp_consume_lock_us_p95", percentile(dlk, 0.95)},
            {"disp_consume_lock_us_p99", percentile(dlk, 0.99)},
            {"prod_post_npu_cpu_ms_med", percentile(pcpu, 0.50)},
            {"prod_post_npu_cpu_ms_p95", percentile(pcpu, 0.95)},
        };
    }

    void start_unified(HexagonSession& hex, OverlayState& st,
                       AnyStudentEngine& eng, int npu_threads) {
        if (started) return;
        bound_engine_ = &eng;
        started = true;
        stop_req = false;
        pause_req = false;
        paused = false;
        thr = std::thread([this, &hex, &st, &eng, npu_threads]() {
            const bool wakeup_prio = st.npu_wakeup_prio.load(std::memory_order_relaxed);
            ScopedHiResTimerRes hires_timer(wakeup_prio);
            if (wakeup_prio) {
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
                set_current_thread_high_qos(true);
            } else {
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            }
            returnal_fast::ThreadPool npu_pool(std::max(2, npu_threads));
            uint64_t consumed_seq = 0;
            double last_infer_start_ms = 0.0;
            hexen::CorrectionCadence cadence;
            neural::Sequence input_sequence; // This worker is the only reader and writer.
            const bool predictive=st.pair_policy==hexen::PairPolicy::Predictive;
            const bool extended=hexen::extended_cadence(st.pair_policy);
            auto& local_p1 = in_flight1;
            auto& local_p2 = in_flight2;
            std::vector<float> delta1, prod_edit, prod_proxy;
            overlay_extras::LastNpuInput prior;
            overlay_extras::WhitePointAnchorTracker wp_tracker;
            AnyStudentEngine::ReturnCache recent;
            overlay_extras::NpuIdleTimer cached_idle;
            struct Pass1SlipstreamCache {
                std::vector<float> anchor_p1_proxy;
                std::vector<float> anchor_delta1;
                int anchor_preset = -1;
                uint64_t anchor_exec = 0;
                int anchor_gw = 0;
                int anchor_gh = 0;
                int slip_streak = 0;
                void invalidate() {
                    anchor_preset = -1;
                    anchor_exec = 0;
                    anchor_gw = 0;
                    anchor_gh = 0;
                    slip_streak = 0;
                }
            } slip_cache;
            double p2_slip_ema_ms = 0.0;
            double full_work_ema_ms = 0.0;
            int ema_preset = -1;
            // A returning correction advances temporal history while the resident ION
            // output still belongs to the interrupted frame. Pin its immutable key
            // only until the next primary hit or execution, never across a flush.
            AnyStudentEngine::Inputs inputs;
            std::shared_ptr<const PublishedEffect> held_key;
            try {
                for (;;) {
                    float temp_cur = 0.30f;
                    int pidx = 0;
                    Timing source_time;
                    double local_capture_ms = 0.0;
                    double local_capture_lead_ms = -1.0;
                    double local_preparation_ms = 0;
                    {
                        std::unique_lock<std::mutex> lk(mu);
                        for (;;) {
                            if (stop_req) break;
                            if (pause_req) {
                                prior = {};
                                wp_tracker.reset();
                                input_sequence.reset();
                                recent.invalidate();
                                slip_cache.invalidate();
                                p2_slip_ema_ms = 0.0;
                                full_work_ema_ms = 0.0;
                                ema_preset = -1;
                                next_expected_work_ms.store(0.0, std::memory_order_relaxed);
                                cadence = {};
                                cached_idle.reset();
                                held_key.reset();
                                paused = true;
                                cv_out.notify_all();
                                cv_in.wait(lk, [&]() { return stop_req || !pause_req; });
                                continue;
                            }
                            if (pending_seq != consumed_seq) {
                                const double cap_hz = st.effective_cap_hz();
                                if (cap_hz > 0.0 && last_infer_start_ms > 0.0) {
                                    const double min_iv_ms = 1000.0 / cap_hz;
                                    const double rem_ms = (last_infer_start_ms + min_iv_ms) - now_ms();
                                    if (rem_ms > 0.25) {
                                        // Wait BEFORE grabbing pending_proxy so the NPU always consumes the freshest frame when the gate opens.
                                        cv_in.wait_for(lk, std::chrono::microseconds(int64_t(rem_ms * 1000.0)),
                                                       [&]() { return stop_req || pause_req; });
                                        continue;
                                    }
                                }
                                const bool prefer_fresh = extended || st.pair_policy == hexen::PairPolicy::Always ||
                                    (st.pair_policy == hexen::PairPolicy::Auto &&
                                     alignment.prefer_fresh.load(std::memory_order_relaxed));
                                if (prefer_fresh && cap_hz <= 0 && !st.legacy_async_copy.load() &&
                                    (st.temporal_reprojection || st.local_motion.load())) {
                                    const double start = now_ms();
                                    const double delay = predictive
                                        ? cadence.predicted_wait_ms(pending_seq, pending_capture_ms, pending_preset, start)
                                        : extended
                                        ? cadence.fresh_wait_ms(pending_seq, pending_capture_ms, pending_preset, start)
                                        : cadence.wait_ms(pending_seq, pending_capture_ms, pending_preset, start);
                                    if (delay > 0) {
                                        const auto old = pending_seq;
                                        cv_in.wait_for(lk, std::chrono::microseconds(int64_t(delay*1000)),
                                                       [&] {return stop_req || pause_req || pending_seq != old;});
                                        if (stop_req || pause_req) continue;
                                        ++pair_waits;
                                        const double waited=now_ms()-start;
                                        pair_wait_ms += waited;
                                        if(predictive) cadence.waited(waited,pending_seq!=old);
                                        if (pending_seq != old) ++pair_hits;
                                        else cadence.cooldown = 9;
                                    }
                                }
                                break;
                            }
                            cv_in.wait(lk, [&]() {
                                return stop_req || pause_req || (pending_seq != consumed_seq);
                            });
                        }
                        if (stop_req) break;
                        paused = false;
                        local_p1.swap(pending_proxy);
                        local_p2.swap(pending_proxy2);
                        pidx = pending_preset;
                        consumed_seq = pending_seq;
                        source_time=pending_time;
                        local_capture_ms = pending_capture_ms;
                        local_preparation_ms = source_time.queued-local_capture_ms;
                        local_capture_lead_ms = pending_capture_lead_ms;
                        temp_cur = temporal_val;
                    }
                    const bool share = st.compute_effective_share_cpu();
                    st.effective_share_cpu.store(share, std::memory_order_relaxed);
                    if (share != npu_pool.share_cpu()) {
                        npu_pool.set_share_cpu(share);
                        if (wakeup_prio) {
                            SetThreadPriority(GetCurrentThread(), share ? THREAD_PRIORITY_BELOW_NORMAL : THREAD_PRIORITY_HIGHEST);
                            set_current_thread_high_qos(!share);
                        }
                    }
                    last_infer_start_ms = now_ms();
                    source_time.started=last_infer_start_ms;
                    cadence.submitted(consumed_seq, local_capture_ms, pidx, extended);
                    const bool legacy_br = st.legacy_bridge.load(std::memory_order_relaxed);
                    const bool legacy_cp = st.legacy_async_copy.load(std::memory_order_relaxed);
                    const bool reuse_hist = (!legacy_cp) && st.reuse_published_history.load(std::memory_order_relaxed);
                    const bool fast_lift = st.fast_npu_lift.load(std::memory_order_relaxed);
                    eng.set_temporal_sigmoid_skip(st.temporal_sigmoid_skip.load(std::memory_order_relaxed));
                    eng.set_fast_npu_lift(fast_lift);
                    pidx = std::clamp(pidx, 0, int(hex.unified_presets.size()) - 1);
                    const auto& pr = eng.working(pidx);
                    auto& e1 = *eng.unified_engines[size_t(pr.pass1_idx)];
                    auto& S1 = e1.slot(0);
                    double f_ms = 0.0, h_ms = 0.0, b_ms = 0.0;
                    double p1_qnn_ms = 0.0, p2_qnn_ms = 0.0;
                    double br_ms = 0.0, br_interp_ms = 0.0, br_lift2_ms = 0.0;
                    double post_npu_cpu_ms = 0.0;
                    double step_qnn_cpu_ms = 0.0, step_p1_cpu_ms = 0.0, step_p2_cpu_ms = 0.0;
                    uint64_t step_pair_copies = 0, step_restore_copies = 0, step_copied_bytes = 0;
                    uint64_t step_slip_reused = 0, step_slip_aborted = 0;
                    bool step_used_slipstream = false;
                    bool step_will_slip_next = false;
                    size_t step_hist_bytes = 0;
                    int out_gidx = pr.pass1_idx;
                    std::shared_ptr<PublishedEffect> wip;
                    const CpuTimesMs step_cpu0 = get_thread_cpu_times_ms();

                    const bool pair = pr.is_2x && pr.pass2_idx >= 0;
                    const bool same_pair = pair && pr.pass1_idx == pr.pass2_idx;
                    const bool mixed = pair && !same_pair;
                    out_gidx = pair ? pr.pass2_idx : pr.pass1_idx;
                    auto& output = *eng.unified_engines[size_t(out_gidx)];
                    const bool direct = fast_lift && e1.is_pure() && !legacy_cp;
                    const bool cond=input_sequence.begin(hex.unified_preset_tag=="preset-a",pidx,true,
                        consumed_seq,local_capture_ms,direct && !legacy_br && output.is_pure() && !pr.is_tile_ref,pair);
                    auto& first=input_sequence.pass[0];
                    auto& second=input_sequence.pass[1];
                    const bool cacheable = !cond && direct && reuse_hist && !legacy_br && output.is_pure();
                    const overlay_extras::WhitePointConfig wp_cfg{
                        st.white_point_mode.load(std::memory_order_relaxed),
                        st.white_point_pct.load(std::memory_order_relaxed),
                    };
                    const float wp_s = wp_tracker.evaluate(
                        local_p1.data(), e1.grid_w(), e1.grid_h(), e1.off_x(), e1.off_y(), e1.fit_w(), e1.fit_h(),
                        wp_cfg, last_infer_start_ms);
                    eng.set_white_point_scale(wp_s);
                    st.live_wp_pct.store(int(std::lround(wp_s * 100.0f)), std::memory_order_relaxed);
                    const int cur_wp_milli = e1.white_point_milli();
                    const auto& previous = output.prev_published();
                    // S1.proxy may be overwritten by the second lift. Keep the
                    // unmodified source for temporal decoding and publication.
                    auto& baseline = mixed ? local_p2 : local_p1;
                    const bool same = cacheable && previous && prior.preset == pidx &&
                                      prior.execution == hex.execution_serial &&
                                      prior.wp_milli == cur_wp_milli;
                    if (!same) {
                        recent.invalidate();
                        held_key.reset();
                    }
                    const auto* resident = held_key ? held_key.get() : previous.get();
                    const bool first_hit = same && prior.matches(pidx, hex.execution_serial,
                                            mixed ? S1.proxy : resident->proxy, local_p1, cur_wp_milli);
                    const bool primary = first_hit && (!mixed ||
                        prior.matches(pidx, hex.execution_serial, resident->proxy, baseline, cur_wp_milli));
                    const bool returning = !primary && recent.matches(prior, pidx, hex.execution_serial,
                                                                        local_p1, baseline, mixed, cur_wp_milli);
                    const bool repeat = primary || returning;
                    if (!repeat && (recent.remaining || recent.repeated)) {
                        auto& slot = output.slot(0);
                        recent.miss(hex.unified_out_ptr(out_gidx, slot), output.out_elems(), resident->proxy,
                                    mixed ? &S1.proxy : nullptr, pair ? &slot.proxy : nullptr);
                    }
                    if (!returning) held_key.reset();
                    cached_frame_idle(cached_idle, repeat, hex, st);
                    if (!repeat) {
                        frame_power(st, true).activate(hex, pr);
                    }
                    const bool inspect=pair && eng.foveated_preset==pidx && st.live_focus().preview;
                    if (inspect) inputs[0]=local_p1;
                    else { inputs[0].clear(); inputs[1].clear(); }
                    auto finish_effect = [&]() {
                        wip->proxy.swap(baseline);
                        wip->out_gidx = out_gidx;
                        wip->source_seq = consumed_seq;
                        wip->capture_ms = local_capture_ms;
                        wip->capture_lead_ms = local_capture_lead_ms;
                        if (verify_checksums.load(std::memory_order_relaxed)) {
                            wip->debug_edit_fnv1a = fnv1a_64(wip->edit.data(), wip->edit.size() * sizeof(float));
                            wip->debug_proxy_fnv1a = fnv1a_64(wip->proxy.data(), wip->proxy.size() * sizeof(float));
                        }
                        if (reuse_hist && output.is_pure())
                            output.commit_published_history(wip, temp_cur);
                    };
                    const bool allow_part_abort = st.partition_cut_abort.load(std::memory_order_relaxed) &&
                                                  !verify_checksums.load(std::memory_order_relaxed);
                    const uint64_t job_cut_epoch = alignment.hard_cut_epoch.load(std::memory_order_relaxed);
                    const uint64_t job_target_gen = st.target_generation.load(std::memory_order_relaxed);
                    auto should_abort_partition = [&]() -> bool {
                        if (!allow_part_abort) return false;
                        if (st.stop.load(std::memory_order_relaxed)) return true;
                        if (st.target_generation.load(std::memory_order_relaxed) != job_target_gen) return true;
                        if (st.live_preset() != pidx) return true;
                        if (alignment.hard_cut_epoch.load(std::memory_order_relaxed) != job_cut_epoch) return true;
                        return false;
                    };
                    bool partition_aborted = false;
                    if (repeat) {
                        // The output slot retains the pass-2 input for a pair.
                        // Always recompute temporal blending against the latest history.
                        const double t0 = now_ms();
                        wip = acquire_writable_effect();
                        auto& slot = output.slot(0);
                        if (returning) {
                            if (!held_key) held_key = previous;
                            recent.remaining = 4;
                            hex.returned_corrections.fetch_add(1, std::memory_order_relaxed);
                        }
                        recent.repeated = primary;
                        const auto& add = pair ? (returning ? recent.bridge : slot.proxy) : baseline;
                        if (inspect) inputs[1]=add;
                        const auto* raw = returning ? recent.raw.data() : hex.unified_out_ptr(out_gidx, slot);
                        output.decode_total_edit_into(add.data(), baseline, raw, temp_cur,
                                                      wip->edit, npu_pool, true, &step_hist_bytes);
                        finish_effect();
                        hex.reused_graph_calls.fetch_add(pair ? 2 : 1, std::memory_order_relaxed);
                        b_ms = post_npu_cpu_ms = now_ms() - t0;
                    } else if (!pr.is_2x || pr.pass2_idx < 0) {
                        uint16_t* in1 = hex.unified_in_ptr(pr.pass1_idx, S1);
                        uint16_t* out1 = hex.unified_out_ptr(pr.pass1_idx, S1);
                        const double t0 = now_ms();
                        if(cond) e1.conditioned_front(S1,local_p1,local_p1,in1,npu_pool,first);
                        else if (direct) e1.run_front_from_proxy_nocopy(S1, local_p1, in1, npu_pool);
                        else e1.run_front_from_proxy(S1, local_p1, in1, npu_pool);
                        const double t1 = now_ms();
                        const CpuTimesMs qcpu0 = get_thread_cpu_times_ms();
                        const bool p1_done = hex.execute_unified_graph_abortable(
                            pr.pass1_idx, in1, uint32_t(e1.in_elems() * 2),
                            out1, uint32_t(e1.out_elems() * 2), should_abort_partition);
                        const CpuTimesMs qcpu1 = get_thread_cpu_times_ms();
                        step_p1_cpu_ms = std::max(0.0, qcpu1.total() - qcpu0.total());
                        step_qnn_cpu_ms += step_p1_cpu_ms;
                        st.npu_calls.fetch_add(1, std::memory_order_relaxed);
                        if (!p1_done) {
                            partition_aborted = true;
                        } else {
                            const double t2 = now_ms();
                            p1_qnn_ms = t2 - t1;
                            source_time.first_begin=t1;
                            source_time.first_end=t2;
                            if(cond) first.publish(e1,local_p1,local_p1,out1,npu_pool);
                            if (legacy_cp) {
                                e1.run_back_from(S1, out1, temp_cur, npu_pool);
                                const double t3 = now_ms();
                                e1.copy_edit_proxy(S1, prod_edit, prod_proxy);
                                const double t4 = now_ms();
                                b_ms = t3 - t2;
                                post_npu_cpu_ms = t4 - t2;
                                step_pair_copies = 1;
                                step_copied_bytes = (prod_edit.size() + prod_proxy.size()) * sizeof(float);
                            } else {
                                wip = acquire_writable_effect();
                                if (e1.is_pure()) {
                                    e1.decode_total_edit_into(local_p1.data(), local_p1, out1, temp_cur, wip->edit,
                                                              npu_pool, reuse_hist, &step_hist_bytes);
                                } else {
                                    e1.run_back_into(S1, out1, temp_cur, wip->edit, npu_pool);
                                }
                                const double t3 = now_ms();
                                finish_effect();
                                const double t4 = now_ms();
                                b_ms = t3 - t2;
                                post_npu_cpu_ms = t4 - t2;
                            }
                            f_ms = t1 - t0; h_ms = t2 - t1;
                        }
                    } else {
                        auto& e2 = output;
                        auto& S2 = e2.slot(0);
                        uint16_t* in1 = hex.unified_in_ptr(pr.pass1_idx, S1);
                        uint16_t* out1 = hex.unified_out_ptr(pr.pass1_idx, S1);
                        uint16_t* in2 = hex.unified_in_ptr(pr.pass2_idx, S2);
                        uint16_t* out2 = hex.unified_out_ptr(pr.pass2_idx, S2);
                        const double t0 = now_ms();
                        double t1 = t0, t2 = t0;
                        bool used_slipstream_p1 = false;
                        const bool elastic_prod_live = !verify_checksums.load(std::memory_order_relaxed) &&
                            st.elastic_sync.load(std::memory_order_relaxed) &&
                            (st.force_elastic_sync ||
                             (!st.replay_mode &&
                              !st.test_synth_capture_active.load(std::memory_order_relaxed) &&
                              !st.record_samples.load(std::memory_order_relaxed)));
                        const auto therm_now = static_cast<overlay_extras::ThermalState>(
                            st.thermal_state.load(std::memory_order_relaxed));
                        const double src_period = st.elastic_source_period_ms.load(std::memory_order_relaxed);
                        const bool want_slip_budget = (src_period > 5.0 && src_period < 19.5) ||
                                                      (therm_now != overlay_extras::ThermalState::Cool) || share;
                        const int max_slip_streak = (therm_now != overlay_extras::ThermalState::Cool || share) ? 2 : 1;
                        const bool slip_candidate =
                            st.pass1_slipstream.load(std::memory_order_relaxed) &&
                            mixed && !first_hit && elastic_prod_live && !cond && direct && !legacy_br && !inspect &&
                            want_slip_budget &&
                            slip_cache.anchor_preset == pidx &&
                            slip_cache.anchor_exec == hex.execution_serial &&
                            slip_cache.anchor_gw == e1.grid_w() &&
                            slip_cache.anchor_gh == e1.grid_h() &&
                            slip_cache.anchor_p1_proxy.size() == local_p1.size() &&
                            slip_cache.anchor_delta1.size() == local_p1.size() &&
                            slip_cache.slip_streak < max_slip_streak;
                        if (slip_candidate) {
                            int gx = 0, gy = 0;
                            if (e1.align_display(slip_cache.anchor_p1_proxy, local_p1, gx, gy, true, pan::Mode::Off) &&
                                std::abs(gx) <= 6 && std::abs(gy) <= 6) {
                                delta1.resize(local_p1.size());
                                const float mean_conf = overlay_extras::warp_pass1_delta_confidence_neon(
                                    slip_cache.anchor_p1_proxy.data(), slip_cache.anchor_delta1.data(),
                                    local_p1.data(), delta1.data(), e1.grid_w(), e1.grid_h(), gx, gy);
                                if (mean_conf >= 0.45f) {
                                    used_slipstream_p1 = true;
                                    step_used_slipstream = true;
                                    ++slip_cache.slip_streak;
                                    ++step_slip_reused;
                                    hex.reused_graph_calls.fetch_add(1, std::memory_order_relaxed);
                                    hex.reused_first_only.fetch_add(1, std::memory_order_relaxed);
                                    t1 = t2 = now_ms();
                                } else {
                                    ++step_slip_aborted;
                                }
                            } else {
                                ++step_slip_aborted;
                            }
                        }
                        if (!used_slipstream_p1) {
                            if (mixed && first_hit) {
                                hex.reused_graph_calls.fetch_add(1, std::memory_order_relaxed);
                                hex.reused_first_only.fetch_add(1, std::memory_order_relaxed);
                            } else {
                                if(cond) e1.conditioned_front(S1,local_p1,local_p1,in1,npu_pool,first);
                                else if (fast_lift && e1.is_pure()) {
                                    e1.run_front_from_proxy_nocopy(S1, local_p1, in1, npu_pool);
                                } else {
                                    e1.run_front_from_proxy(S1, local_p1, in1, npu_pool);
                                }
                                t1 = now_ms();
                                const CpuTimesMs qcpu1_0 = get_thread_cpu_times_ms();
                                const bool p1_ok = hex.execute_unified_graph_abortable(
                                    pr.pass1_idx, in1, uint32_t(e1.in_elems() * 2),
                                    out1, uint32_t(e1.out_elems() * 2), should_abort_partition);
                                const CpuTimesMs qcpu1_1 = get_thread_cpu_times_ms();
                                step_p1_cpu_ms = std::max(0.0, qcpu1_1.total() - qcpu1_0.total());
                                step_qnn_cpu_ms += step_p1_cpu_ms;
                                st.npu_calls.fetch_add(1, std::memory_order_relaxed);
                                t2 = now_ms();
                                p1_qnn_ms = t2 - t1;
                                source_time.first_begin=t1;
                                source_time.first_end=t2;
                                if (!p1_ok) partition_aborted = true;
                            }
                        }
                        if (!partition_aborted) {
                            if(cond) first.publish(e1,local_p1,local_p1,out1,npu_pool);
                            if (same_pair && direct && !legacy_br && !e1.has_custom_white_point()) {
                                e2.lift_same_grid_pass2(S2, local_p1, out1, in2, npu_pool, &br_interp_ms, &br_lift2_ms,
                                                        cond ? &second : nullptr);
                            } else {
                                if (!used_slipstream_p1) {
                                    if (fast_lift && e1.is_pure())
                                        e1.decode_raw_delta_grid_ptr(local_p1.data(), out1, delta1, npu_pool);
                                    else
                                        e1.decode_raw_delta_grid(S1, out1, delta1, npu_pool);
                                    if (st.pass1_slipstream.load(std::memory_order_relaxed) &&
                                        mixed && elastic_prod_live && !cond && direct && !legacy_br) {
                                        slip_cache.anchor_p1_proxy = local_p1;
                                        slip_cache.anchor_delta1 = delta1;
                                        slip_cache.anchor_preset = pidx;
                                        slip_cache.anchor_gw = e1.grid_w();
                                        slip_cache.anchor_gh = e1.grid_h();
                                        slip_cache.slip_streak = 0;
                                    }
                                }
                                e2.apply_delta_and_lift_pass2(S2, delta1,
                                                              e1.grid_w(), e1.grid_h(), e1.off_x(), e1.off_y(), e1.fit_w(), e1.fit_h(),
                                                              baseline, in2, npu_pool,
                                                              &br_interp_ms, &br_lift2_ms, legacy_br,
                                                              pidx==eng.foveated_preset ? &eng.focus_plan : nullptr,
                                                              cond ? &second : nullptr);
                            }
                            if (st.rpc_polling_pass2_us >= 0) {
                                hex.set_rpc_polling_us_fast(uint32_t(st.rpc_polling_pass2_us));
                            }
                            const double t3 = now_ms();
                            const CpuTimesMs qcpu2_0 = get_thread_cpu_times_ms();
                            const bool p2_ok = hex.execute_unified_graph_abortable(
                                pr.pass2_idx, in2, uint32_t(e2.in_elems() * 2),
                                out2, uint32_t(e2.out_elems() * 2), should_abort_partition);
                            const CpuTimesMs qcpu2_1 = get_thread_cpu_times_ms();
                            step_p2_cpu_ms = std::max(0.0, qcpu2_1.total() - qcpu2_0.total());
                            step_qnn_cpu_ms += step_p2_cpu_ms;
                            st.npu_calls.fetch_add(1, std::memory_order_relaxed);
                            if (!p2_ok) {
                                partition_aborted = true;
                            } else {
                                if (slip_cache.anchor_preset == pidx) {
                                    slip_cache.anchor_exec = hex.execution_serial;
                                }
                                const double t4 = now_ms();
                                p2_qnn_ms = t4 - t3;
                                source_time.second_begin=t3;
                                source_time.second_end=t4;
                                if(cond) second.publish(e2,baseline,S2.proxy,out2,npu_pool);
                                if (inspect) inputs[1]=S2.proxy;
                                if (legacy_cp) {
                                    e2.decode_pass2_total_edit_into(S2, baseline, out2, temp_cur, S2.edit_grid, npu_pool,
                                                                    false, &step_hist_bytes);
                                    S2.proxy = baseline;
                                    const double t5 = now_ms();
                                    e2.copy_edit_proxy(S2, prod_edit, prod_proxy);
                                    const double t6 = now_ms();
                                    b_ms = t5 - t4;
                                    post_npu_cpu_ms = t6 - t4;
                                    step_pair_copies = 1;
                                    step_restore_copies = 1;
                                    step_copied_bytes = (prod_edit.size() + prod_proxy.size() + baseline.size()) * sizeof(float);
                                } else {
                                    wip = acquire_writable_effect();
                                    e2.decode_pass2_total_edit_into(S2, baseline, out2, temp_cur, wip->edit, npu_pool,
                                                                    reuse_hist, &step_hist_bytes);
                                    const double t5 = now_ms();
                                    finish_effect();
                                    const double t6 = now_ms();
                                    b_ms = t5 - t4;
                                    post_npu_cpu_ms = t6 - t4;
                                }
                                br_ms = t3 - t2;
                                f_ms = (t1 - t0) + br_ms;
                                h_ms = (t2 - t1) + (t4 - t3);
                                step_will_slip_next =
                                    st.pass1_slipstream.load(std::memory_order_relaxed) &&
                                    mixed && elastic_prod_live && !cond && direct && !legacy_br && !inspect &&
                                    want_slip_budget &&
                                    slip_cache.anchor_preset == pidx &&
                                    slip_cache.slip_streak < max_slip_streak;
                            }
                        }
                    }
                    if (partition_aborted) {
                        prior = {};
                        slip_cache.invalidate();
                        continue;
                    }
                    if (ema_preset != pidx) {
                        ema_preset = pidx;
                        p2_slip_ema_ms = 0.0;
                        full_work_ema_ms = 0.0;
                    }
                    const double step_total_ms = f_ms + h_ms + b_ms;
                    if (!repeat && step_total_ms > 0.5) {
                        if (step_used_slipstream) {
                            p2_slip_ema_ms = (p2_slip_ema_ms <= 0.0)
                                ? step_total_ms : (0.75 * p2_slip_ema_ms + 0.25 * step_total_ms);
                        } else {
                            full_work_ema_ms = (full_work_ema_ms <= 0.0)
                                ? step_total_ms : (0.75 * full_work_ema_ms + 0.25 * step_total_ms);
                        }
                        const double est_next = step_will_slip_next
                            ? (p2_slip_ema_ms > 0.5 ? p2_slip_ema_ms : (p2_qnn_ms + b_ms + 0.45))
                            : full_work_ema_ms;
                        next_expected_work_ms.store(est_next, std::memory_order_relaxed);
                    }
                    // With temporal blending disabled, history may still refer to
                    // an older frame. Only match the actual owner of this output.
                    prior = {};
                    if (cacheable && output.prev_published().get() == wip.get()) {
                        if (mixed && !repeat) S1.proxy.swap(local_p1);
                        prior = {pidx, hex.execution_serial, cur_wp_milli};
                    }
                    const CpuTimesMs step_cpu1 = get_thread_cpu_times_ms();
                    const double step_prod_cpu_ms = std::max(0.0, step_cpu1.total() - step_cpu0.total());
                    {
                        std::lock_guard<std::mutex> lk(mu);
                        const double lk0 = now_us();
                        ++ready_seq;
                        if(cond) for(int j=0;j<(pair?2:1);++j) {
                            const auto& p=input_sequence.pass[j];
                            if(p.frozen) ++held_inputs;
                            else if(p.active) ++conditioned_inputs;
                            else ++unwarped_inputs;
                            input_cost_ms+=p.cost.motion+p.cost.sample+p.cost.publication;
                        }
                        if (legacy_cp) {
                            ready_edit.swap(prod_edit);
                            ready_proxy.swap(prod_proxy);
                            ready_effect.reset();
                        } else {
                            wip->ready_seq = ready_seq;
                            ready_effect = std::move(wip);
                        }
                        inputs.swap(ready_inputs);
                        ready_out_gidx = out_gidx;
                        finished_pending_seq = consumed_seq;
                        cadence.work = (pair || extended) && !repeat ? now_ms() - last_infer_start_ms : 0;
                        if(predictive) cadence.completed(cadence.work,local_preparation_ms);
                        if (pickup_ms.size() < 20000 && !repeat && local_capture_ms > 0)
                            pickup_ms.push_back(last_infer_start_ms - local_capture_ms);
                        ready_capture_ms = local_capture_ms;
                        ready_capture_lead_ms = local_capture_lead_ms;
                        ready_time=source_time;
                        if (source_time.source>0) ready_time.published=now_ms();
                        last_front_ms = f_ms;
                        last_hex_ms = h_ms;
                        last_back_ms = b_ms;
                        last_bridge_ms = br_ms;
                        last_bridge_interp_ms = br_interp_ms;
                        last_bridge_lift2_ms = br_lift2_ms;
                        last_used_legacy_copy = legacy_cp;
                        last_used_reuse_history = reuse_hist;
                        ++fresh_effects_published;
                        published_effects_atomic.fetch_add(1, std::memory_order_relaxed);
                        prod_pair_copy_ops += step_pair_copies;
                        prod_proxy_restore_copy_ops += step_restore_copies;
                        prod_copied_bytes_total += step_copied_bytes;
                        slipstream_p1_reused += step_slip_reused;
                        slipstream_p1_aborted_cut += step_slip_aborted;
                        if (step_hist_bytes > 0) ++history_copy_ops;
                        history_copied_bytes_total += step_hist_bytes;
                        qnn_exec_thread_cpu_ms_total += step_qnn_cpu_ms;
                        pass1_qnn_cpu_ms_total += step_p1_cpu_ms;
                        pass2_qnn_cpu_ms_total += step_p2_cpu_ms;
                        producer_thread_cpu_ms_total += step_prod_cpu_ms;
                        const double lk_us = now_us() - lk0;
                        if (prod_publish_lock_us.size() < 20000) {
                            prod_publish_lock_us.push_back(lk_us);
                            prod_post_npu_cpu_ms.push_back(post_npu_cpu_ms + lk_us * 0.001);
                            if (p1_qnn_ms > 0.0) pass1_qnn_ms_samples.push_back(p1_qnn_ms);
                            if (p2_qnn_ms > 0.0) pass2_qnn_ms_samples.push_back(p2_qnn_ms);
                            if (!repeat) executed_qnn_ms_samples.push_back(h_ms);
                        }
                    }
                    if (ready_event) SetEvent(ready_event);
                    cv_out.notify_all();
                }
            } catch (...) {
                std::lock_guard<std::mutex> lk(mu);
                err = std::current_exception();
                paused = true;
                cv_out.notify_all();
            }
        });
    }

    void start(HexagonSession& hex, OverlayState& st,
               universal_teacher::UniversalTeacherEngine& teacher, int npu_threads) {
        if (started) return;
        started = true;
        stop_req = false;
        pause_req = false;
        paused = false;
        thr = std::thread([this, &hex, &st, &teacher, npu_threads]() {
            const bool wakeup_prio = st.npu_wakeup_prio.load(std::memory_order_relaxed);
            ScopedHiResTimerRes hires_timer(wakeup_prio);
            if (wakeup_prio) {
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
                set_current_thread_high_qos(true);
            } else {
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            }
            returnal_fast::ThreadPool npu_pool(std::max(2, npu_threads));
            const uint32_t in_bytes = uint32_t(teacher.in_elems() * 2);
            const uint32_t out_bytes = uint32_t(teacher.out_elems() * 2);
            uint64_t consumed_seq = 0;
            double last_infer_start_ms = 0.0;
            std::vector<float> local_proxy;
            std::vector<float> prod_edit, prod_proxy;
            try {
                for (;;) {
                    float temp_cur = 0.30f;
                    double local_capture_ms = 0.0;
                    double local_capture_lead_ms = -1.0;
                    {
                        std::unique_lock<std::mutex> lk(mu);
                        for (;;) {
                            if (stop_req) break;
                            if (pause_req) {
                                paused = true;
                                cv_out.notify_all();
                                cv_in.wait(lk, [&]() { return stop_req || !pause_req; });
                                continue;
                            }
                            if (pending_seq != consumed_seq) {
                                const double cap_hz = st.effective_cap_hz();
                                if (cap_hz > 0.0 && last_infer_start_ms > 0.0) {
                                    const double min_iv_ms = 1000.0 / cap_hz;
                                    const double rem_ms = (last_infer_start_ms + min_iv_ms) - now_ms();
                                    if (rem_ms > 0.25) {
                                        cv_in.wait_for(lk, std::chrono::microseconds(int64_t(rem_ms * 1000.0)),
                                                       [&]() { return stop_req || pause_req; });
                                        continue;
                                    }
                                }
                                break;
                            }
                            cv_in.wait(lk, [&]() {
                                return stop_req || pause_req || (pending_seq != consumed_seq);
                            });
                        }
                        if (stop_req) break;
                        paused = false;
                        local_proxy.swap(pending_proxy);
                        consumed_seq = pending_seq;
                        local_capture_ms = pending_capture_ms;
                        local_capture_lead_ms = pending_capture_lead_ms;
                        temp_cur = temporal_val;
                    }
                    last_infer_start_ms = now_ms();
                    if (st.relax_idle_power.load(std::memory_order_relaxed)) {
                        const bool was_rel = hex.is_idle_power_relaxed();
                        hex.set_idle_power_relaxed(false);
                        if (was_rel && !hex.is_idle_power_relaxed()) {
                            st.idle_restore_transitions.fetch_add(1, std::memory_order_relaxed);
                        }
                    }
                    teacher.set_fast_npu_lift(st.fast_npu_lift.load(std::memory_order_relaxed));
                    const bool legacy_cp = st.legacy_async_copy.load(std::memory_order_relaxed);
                    auto& S = teacher.slot(0);
                    uint16_t* in_p = hex.packed_ptr();
                    uint16_t* out_p = hex.out_mut_ptr();
                    const double t0 = now_ms();
                    teacher.run_front_from_proxy(S, local_proxy, in_p, npu_pool);
                    const double t1 = now_ms();
                    hex.execute_buffers(in_p, in_bytes, out_p, out_bytes);
                    st.npu_calls.fetch_add(1, std::memory_order_relaxed);
                    const double t2 = now_ms();
                    double b_ms = 0.0, post_npu_cpu_ms = 0.0;
                    uint64_t step_pair_copies = 0, step_copied_bytes = 0;
                    std::shared_ptr<PublishedEffect> wip;
                    if (legacy_cp) {
                        teacher.run_back_from(S, out_p, temp_cur, npu_pool);
                        const double t3 = now_ms();
                        teacher.copy_edit_proxy(S, prod_edit, prod_proxy);
                        const double t4 = now_ms();
                        b_ms = t3 - t2;
                        post_npu_cpu_ms = t4 - t2;
                        step_pair_copies = 1;
                        step_copied_bytes = (prod_edit.size() + prod_proxy.size()) * sizeof(float);
                    } else {
                        wip = acquire_writable_effect();
                        teacher.run_back_into(S, out_p, temp_cur, wip->edit, npu_pool);
                        const double t3 = now_ms();
                        wip->proxy.swap(local_proxy);
                        wip->out_gidx = 0;
                        wip->source_seq = consumed_seq;
                        wip->capture_ms = local_capture_ms;
                        wip->capture_lead_ms = local_capture_lead_ms;
                        if (verify_checksums.load(std::memory_order_relaxed)) {
                            wip->debug_edit_fnv1a = fnv1a_64(wip->edit.data(), wip->edit.size() * sizeof(float));
                            wip->debug_proxy_fnv1a = fnv1a_64(wip->proxy.data(), wip->proxy.size() * sizeof(float));
                        }
                        const double t4 = now_ms();
                        b_ms = t3 - t2;
                        post_npu_cpu_ms = t4 - t2;
                    }
                    {
                        std::lock_guard<std::mutex> lk(mu);
                        const double lk0 = now_us();
                        ++ready_seq;
                        if (legacy_cp) {
                            ready_edit.swap(prod_edit);
                            ready_proxy.swap(prod_proxy);
                            ready_effect.reset();
                        } else {
                            wip->ready_seq = ready_seq;
                            ready_effect = std::move(wip);
                        }
                        finished_pending_seq = consumed_seq;
                        ready_capture_ms = local_capture_ms;
                        ready_capture_lead_ms = local_capture_lead_ms;
                        last_front_ms = t1 - t0;
                        last_hex_ms = t2 - t1;
                        last_back_ms = b_ms;
                        last_bridge_ms = 0.0;
                        last_bridge_interp_ms = 0.0;
                        last_bridge_lift2_ms = 0.0;
                        last_used_legacy_copy = legacy_cp;
                        ++fresh_effects_published;
                        published_effects_atomic.fetch_add(1, std::memory_order_relaxed);
                        prod_pair_copy_ops += step_pair_copies;
                        prod_copied_bytes_total += step_copied_bytes;
                        const double lk_us = now_us() - lk0;
                        if (prod_publish_lock_us.size() < 20000) {
                            prod_publish_lock_us.push_back(lk_us);
                            prod_post_npu_cpu_ms.push_back(post_npu_cpu_ms + lk_us * 0.001);
                        }
                    }
                    cv_out.notify_all();
                }
            } catch (...) {
                std::lock_guard<std::mutex> lk(mu);
                err = std::current_exception();
                paused = true;
                cv_out.notify_all();
            }
        });
    }

    bool has_pending_or_undisplayed() {
        std::lock_guard<std::mutex> lk(mu);
        return started && !paused && ((ready_seq > disp_seq) || (pending_seq != finished_pending_seq));
    }

    bool is_paused() {
        std::lock_guard<std::mutex> lk(mu);
        return !started || paused;
    }

    void flush() {
        host_rate.reset();
        if (!started) return;
        std::unique_lock<std::mutex> lk(mu);
        pause_req = true;
        cv_in.notify_all();
        cv_out.wait(lk, [&]() { return paused || err != nullptr; });
        finished_pending_seq = pending_seq;
        ready_inputs={}; disp_inputs={};
        ready_effect.reset();
        disp_effect.reset();
        ready_edit.clear();
        ready_proxy.clear();
        disp_edit.clear();
        disp_proxy.clear();
        ready_seq = 0;
        disp_seq = 0;
        late_skip = late_misses = 0;
        alignment.cuts = {};
        alignment.field.clear_path();
        alignment.smooth_weight = 1.0f;
        alignment.prefer_fresh.store(false, std::memory_order_relaxed);
        next_expected_work_ms.store(0.0, std::memory_order_relaxed);
        prev_present_ms = 0.0;
        if (err) {
            auto e = err; err = nullptr;
            lk.unlock();
            std::rethrow_exception(e);
        }
    }

    void shutdown() {
        if (!started) return;
        {
            std::lock_guard<std::mutex> lk(mu);
            stop_req = true;
            pause_req = false;
        }
        cv_in.notify_all();
        if (thr.joinable()) thr.join();
        ready_inputs={}; disp_inputs={};
        ready_effect.reset();
        disp_effect.reset();
        effect_pool_.clear();
        // A restarted producer begins with consumed_seq=0. Do not let a new
        // family claim the previous family's buffers before its first submit.
        pending_seq=finished_pending_seq=ready_seq=disp_seq=0;
        ready_edit.clear();
        ready_proxy.clear();
        disp_edit.clear();
        disp_proxy.clear();
        alignment.cuts={};
        alignment.field.clear_path();
        alignment.smooth_weight=1.0f;
        alignment.prefer_fresh.store(false,std::memory_order_relaxed);
        next_expected_work_ms.store(0.0, std::memory_order_relaxed);
        bound_engine_ = nullptr;
        started = false;
    }

    ~AsyncTeacherRunner() {
        shutdown();
        if (ready_event) {
            CloseHandle(ready_event);
            ready_event = nullptr;
        }
    }
};

// -----------------------------------------------------------------------------
// Sustained Session Pacing & Correction-Age Recorder (Present1(1) intact!)
// -----------------------------------------------------------------------------
// One DXGI wait per actual Present. Repeated captures, readback-only wakes
// and still-frame skips retain their admission until the back buffer is used.
// In timed diagnostics there must still be only one consumer of DXGI's
// frame-latency handle. Relay exactly one permit per actual presentation.
// The wake timestamp is an upper bound on availability, not GPU time.
struct SlotObserver {
    HANDLE source=nullptr, arm=nullptr, ready=nullptr, stop=nullptr;
    std::thread thread;
    std::atomic<double> wake{0};
    ~SlotObserver() {
        if (thread.joinable()) { SetEvent(stop); thread.join(); }
        for (HANDLE h:{source,arm,ready,stop}) if (h) CloseHandle(h);
    }
    void start(HANDLE owned) {
        source=owned;
        arm=CreateEventW(nullptr,FALSE,TRUE,nullptr);
        ready=CreateEventW(nullptr,FALSE,FALSE,nullptr);
        stop=CreateEventW(nullptr,TRUE,FALSE,nullptr);
        if (!arm || !ready || !stop) throw std::runtime_error("Slot observer event creation failed");
        thread=std::thread([this] {
            HANDLE commands[]={stop,arm}, waits[]={stop,source};
            while (WaitForMultipleObjects(2,commands,FALSE,INFINITE)==WAIT_OBJECT_0+1) {
                if (WaitForMultipleObjects(2,waits,FALSE,INFINITE)!=WAIT_OBJECT_0+1) break;
                wake.store(now_ms());
                SetEvent(ready);
            }
        });
    }
};

struct PresentAdmission {
    struct Slot {
        double end_s, gap, available, compose, need, upload, publication, mapped;
        bool redraw, fresh;
        double input;
        hexen::DeliveryTiming delivered;
    };
    struct Wait {
        double start_s, duration_ms;
        bool before_upload, after_redraw, timed_out, recovered;
    };
    struct Stats {
        uint64_t attached=0, fallback=0, timeouts=0, waits=0, recovered=0;
        uint64_t overlaps=0, overlap_ready=0, overlap_uploads=0;
        uint64_t races=0, copy_wins=0;
        double copy_win_wait_ms=0;
        double late_max_ms=0, early_max_ms=0;
        std::vector<double> delay;
        std::vector<Wait> slow;
        std::vector<Slot> slots;
        uint64_t joins=0, join_hits=0;
        uint64_t immediate_checks=0, immediate_busy=0;
    };
    Stats& stats;
    HANDLE event=nullptr;
    bool admitted=false, recovering=false;
    bool overlapping=false;
    UINT flags=0;
    bool probe=false;
    std::unique_ptr<SlotObserver> observer;
    double previous=0, last_wake=0, last_present=0;
    explicit PresentAdmission(Stats& s, bool profile=false) : stats(s),probe(profile) {}
    PresentAdmission(const PresentAdmission&)=delete;
    PresentAdmission& operator=(const PresentAdmission&)=delete;
    ~PresentAdmission() { reset(); }
    void reset() {
        if (observer) observer.reset();
        else if (event) CloseHandle(event);
        previous=last_wake=last_present=0;
        event=nullptr;
        admitted=false;
        recovering=false;
        overlapping=false;
        flags=0;
    }
    bool attach(IDXGISwapChain1* chain, UINT depth) {
        ComPtr<IDXGISwapChain2> sc;
        if (FAILED(chain->QueryInterface(IID_PPV_ARGS(sc.GetAddressOf()))) ||
            FAILED(sc->SetMaximumFrameLatency(depth))) return false;
        event=sc->GetFrameLatencyWaitableObject();
        if (!event) return false;
        if (probe) {
            observer=std::make_unique<SlotObserver>();
            observer->start(event);
            event=observer->ready;
        }
        flags=DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
        ++stats.attached;
        return true;
    }
    // Returns true only when a pending capture won the optional redraw slot.
    bool acquire(bool measure, double session_start=0, bool before_upload=false, bool after_redraw=false,
                 int budget_ms=0, HANDLE copy=nullptr, bool poll_early=false) {
        if (!event || admitted) return false;
        // Spend the early budget once per output, never once per readback wake.
        // An outstanding admission is still mandatory before touching the buffer.
        if (overlapping && !before_upload && budget_ms>0) return false;
        const bool early=budget_ms>0 && !before_upload && !recovering;
        double begin=measure ? now_ms() : 0;
        // A transient stall must not disable pacing for the entire swap chain.
        // After one timeout check once at each admission point, without sleeping
        // or looping, until the same waitable chain can accept another frame.
        // A zero budget normally means a mandatory wait. Keep the optional
        // pre-capture poll distinct and preserve the one required upload wait.
        const bool poll=early && poll_early;
        if (poll) ++stats.immediate_checks;
        const DWORD limit=(recovering || poll) ? 0 : early ? DWORD(budget_ms) : 100;
        DWORD result;
        if (copy) {
            ++stats.races;
            HANDLE handles[]={copy,event};
            result=WaitForMultipleObjects(2,handles,FALSE,limit);
            if (result==WAIT_OBJECT_0) {
                // The manual-reset copy signal remains available for take().
                // Leave the slot unconsumed until the newer image is ready.
                ++stats.copy_wins;
                if (measure) stats.copy_win_wait_ms+=now_ms()-begin;
                return true;
            }
            if (result==WAIT_OBJECT_0+1) result=WAIT_OBJECT_0;
        } else result=WaitForSingleObjectEx(event,limit,FALSE);
        if (recovering && result==WAIT_TIMEOUT) return false;
        const bool overlap=early && result==WAIT_TIMEOUT;
        if (poll && overlap) ++stats.immediate_busy;
        ++stats.waits;
        if (measure) {
            const double elapsed=now_ms()-begin;
            auto& maximum=before_upload ? stats.late_max_ms : stats.early_max_ms;
            maximum=std::max(maximum,elapsed);
            if (overlapping && before_upload) {
                ++stats.overlap_uploads;
                if (result==WAIT_OBJECT_0 && elapsed<1.) ++stats.overlap_ready;
            }
            if (stats.delay.size()<90000) stats.delay.push_back(elapsed);
            if ((elapsed>=8 || recovering || result==WAIT_TIMEOUT) && stats.slow.size()<4096)
                stats.slow.push_back({(begin-session_start)*.001,elapsed,before_upload,after_redraw,
                                      !overlap && result==WAIT_TIMEOUT,recovering && result==WAIT_OBJECT_0});
        }
        overlapping=overlap;
        if (overlap) {
            ++stats.overlaps;
            return false;
        }
        if (result==WAIT_OBJECT_0) {
            if (recovering) ++stats.recovered;
            recovering=false;
            admitted=true;
            return false;
        }
        ++stats.fallback;
        if (result==WAIT_TIMEOUT) {
            ++stats.timeouts;
            recovering=true;
            return false;
        }
        // A failed handle still requires swap-chain recreation.
        if (observer) observer.reset();
        else CloseHandle(event);
        event=nullptr; // ResizeBuffers still needs the original creation flag.
        return false;
    }
    // Optional redraws may use a free slot. If the slot is busy, keep
    // the ready correction for the normal consumer. Never acknowledge
    // a missing slot or clear the mandatory admission for a fresh frame.
    bool try_redraw() {
        if (admitted) return true;
        if (!event || recovering) return false;
        const DWORD status=WaitForSingleObject(event,0);
        if (status==WAIT_TIMEOUT) return false;
        if (status!=WAIT_OBJECT_0) throw std::runtime_error("Optional presentation slot check failed");
        ++stats.waits;
        if (overlapping) {
            ++stats.overlap_uploads;
            ++stats.overlap_ready;
        }
        overlapping=false;
        admitted=true;
        return true;
    }
    void presented() {
        if (observer) {
            previous=last_present;
            last_present=now_ms();
            last_wake=admitted ? observer->wake.load() : 0;
            // During timeout recovery a permit may still be outstanding.
            if (admitted) SetEvent(observer->arm);
        }
        admitted=false; overlapping=false;
    }
    void record_slot(double origin,double compose,double need,double upload,
                     double publication,double mapped,bool redraw,bool fresh,
                     double input,hexen::DeliveryTiming delivered) {
        if (!observer || !previous || stats.slots.size()>=90000) return;
        stats.slots.push_back({(last_present-origin)*.001,last_present-previous,
            last_wake>0 ? last_wake-previous : -1.,compose-previous,need-previous,
            upload-previous,publication>0 ? publication-previous : -1.,
            mapped>0 ? mapped-previous : -1.,redraw,fresh,input,delivered});
    }
};

// Optional diagnostic observer. Sample the swap chain independently of
// capture cadence. Never touch a D3D context or wait on an admission slot.
struct DisplayObserver {
    std::atomic<bool> done{false};
    std::thread worker;
    using Records = std::vector<std::array<int64_t,6>>;
    void stop() {
        done.store(true);
        if (worker.joinable()) worker.join();
    }
    ~DisplayObserver() { stop(); }
    void start(ComPtr<IDXGISwapChainMedia> media, uint32_t epoch, Records& records) {
        stop();
        if (!media) return;
        done.store(false);
        worker=std::thread([this,media,epoch,&records] {
            UINT last=0;
            HRESULT previous=S_FALSE;
            while (!done.load() && records.size()<90000) {
                DXGI_FRAME_STATISTICS_MEDIA m{};
                HRESULT hr=media->GetFrameStatisticsMedia(&m);
                if (hr!=previous || last!=m.PresentCount) {
                    LARGE_INTEGER t{};
                    QueryPerformanceCounter(&t);
                    records.push_back({epoch,t.QuadPart,hr,m.PresentCount,m.PresentRefreshCount,
                                       int(m.CompositionMode)});
                    last=m.PresentCount;
                    previous=hr;
                }
                Sleep(3);
            }
        });
    }
};

struct SessionTelemetry {
    Json capabilities;
    MotionSession* motion_session=nullptr;
    uint64_t opaque_frames=0, opaque_fallbacks=0;
    uint64_t midpoint_frames=0, midpoint_checks=0, midpoint_errors=0;
    hexen::midpoint::MotionStats midpoint_stats;
    double midpoint_ms=0;
#ifdef HEXEN_SCANOUT_LAB
    Json scanout_log;
#endif
    HybridStats hybrid;
    uint64_t host_deferred=0,host_predicted=0,host_steps=0;
    // Record only in explicit Async benchmark sessions. Correlate by call
    // boundaries, never by the order in which PresentMon emits events.
    uint32_t chain_epoch=0;
    std::vector<std::array<int64_t,12>> presentation_samples;
    DisplayObserver::Records display_samples;
    struct GameInterval {
        double t_s = 0.0;
        double dt_ms = 0.0;
    };
    struct PresentEvent {
        double t_s = 0.0;
        bool ok = false;
        bool occluded = false;
        bool busy = false;
        bool distinct_enhanced = false;
        double age_ms = 0.0;
        double qnn_ms = 0.0;
        double comp_ms = 0.0;
        double pres_ms = 0.0;
        double capture_lead_ms = -1.0;
        bool suppressed = false;
    };

    // Capture timestamps may lead the host QPC. Report the signed offset
    // separately and count only plausible leads towards source latency.
    // Exclude absent, future and discontinuous timestamps from source-age statistics.
    static double capture_lead(double source, double dispatch) {
        const double dt = dispatch - source;
        return source > 0.0 && dt >= 0.0 && dt <= 10000.0 ? dt : -1.0;
    }

    bool active = false;
    double start_ms = 0.0;
    int64_t start_epoch_ms = 0;
    LARGE_INTEGER start_qpc{}, qpc_frequency{};
    CpuTimesMs cpu_start{};
    CpuTimesMs coordinator_start{};
    double replay_tick_ms = 0;
    pipeline::Quality quality;
    std::map<std::string,uint64_t> calibrated_frames;

    hexen::ReadbackStats readbacks;
    hexen::PanAudit pan_audit;
    struct LongGap {
        double end_s, gap, request, mapped, published, cooldown, compose, upload, present;
        bool redraw, previous_redraw, cooling, listened, fresh;
    };
    std::vector<LongGap> long_gaps;
    double previous_success=-1, cooldown_ms=0;
    bool prior_redraw=false, saw_cooling=false, listened=false;
    hexen::RedrawStudy redraw_study;
    uint64_t recovery_releases=0;
    hexen::ReadbackPolicy readback;
    PresentAdmission::Stats admission;
    struct Stages {
        double readback=0, pre_wait=0, request_to_map=0;
        double wait=0, acquire=0, copy=0, map=0, host=0, compose=0;
        double upload=0, present=0, dispatch=0, source_offset=0;
        double age=0;
        bool timestamp=false, after_redraw=false;
    };
    std::vector<Stages> stages;
    std::vector<double> input_ages,publication_delays,request_ages;
    // The edit may come from an earlier frame. Charge the wait on its own
    // source, including reuse, instead of adding unrelated percentiles.
    std::map<double,double> requested_at;
    std::vector<hexen::DeliveryTiming::Parts> deliveries;
    void record_delivery(double end,AsyncTeacherRunner::Timing timing,bool fresh) {
        if (timing.source<=0 || timing.published<timing.source || timing.published>end) return;
        hexen::DeliveryTiming::Parts parts{};
        if (deliveries.size()<90000 && timing.split(end,parts)) deliveries.push_back(parts);
        if (input_ages.size()<90000) input_ages.push_back(end-timing.source);
        if (fresh && publication_delays.size()<90000) publication_delays.push_back(end-timing.published);
    }
    uint64_t dropped_captures=0, redraws=0;
    uint64_t pace_changes=0, pace_limited=0, pace_fast=0, pace_failures=0, repeats_drained=0;
    uint64_t grid_rejects=0, mismatch_rejects=0, invalid_rejects=0, reused_rejects=0;
    uint64_t reject_streak=0, max_reject_streak=0;
    uint64_t recovered_pans=0, blended_pans=0;
    double recovered_weight=0;
    void record_alignment(const DisplayAlignment::Result& result,bool new_result) {
        if (result.accept) {
            if (result.recovered) {
                ++recovered_pans;
                recovered_weight+=result.weight;
                if (result.weight<1.f) ++blended_pans;
            }
            reject_streak=0;
            return;
        }
        using Reason=DisplayAlignment::Result::Reason;
        if (result.reason==Reason::Grid) ++grid_rejects;
        else if (result.reason==Reason::Invalid) ++invalid_rejects;
        else ++mismatch_rejects;
        if (!new_result) ++reused_rejects;
        max_reject_streak=std::max(max_reject_streak,++reject_streak);
    }
    int64_t initial_interval=-1,actual_interval=-1;
    int capture_buffers=0;
    Json stage_report() const {
        Json report={{"samples",stages.size()},{"drained_older",dropped_captures},{"redraws",redraws}};
        if (!readbacks.redraw_trace.empty()) {
            Json rows=Json::array();
            for (const auto& e:readbacks.redraw_trace)
                rows.push_back({e.end_s,e.copy_age,e.work,e.admission,e.cooldown,e.signalled,e.to_map,e.next_admission});
            report["redraw_copies"]={{"columns",{"end_s","copy_age_ms","work_ms","admission_ms",
                "cooldown_ms","signalled","to_map_ms","next_admission_ms"}},{"events",std::move(rows)}};
        }
        if (!long_gaps.empty() || readbacks.load_samples) {
            Json rows=Json::array();
            for (const auto& g:long_gaps)
                rows.push_back({g.end_s,g.gap,g.request,g.mapped,g.published,g.cooldown,g.compose,g.upload,
                                g.present,g.redraw,g.previous_redraw,g.cooling,g.listened,g.fresh});
            report["long_gaps"]={{"columns",{"end_s","gap_ms","request_ms","map_ms","publish_ms","cooldown_ms",
                "compose_ms","upload_ms","present_ms","redraw","previous_redraw","cooling","listened","fresh"}},
                {"events",std::move(rows)}};
        }
        report["ring"]={{"submitted",readbacks.submitted},{"consumed",readbacks.consumed},
            {"handoffs",readbacks.handoffs},{"handoffs_held",readbacks.handoffs_held},
            {"redraws_deferred",readbacks.redraws_deferred},
            {"trace_failures",readbacks.trace_failures},
            {"superseded",readbacks.superseded},{"invalidated",readbacks.invalidated},
            {"busy",readbacks.busy},{"fallback",readbacks.fallback},{"peak",readbacks.peak},
            {"backoffs",readbacks.backoffs},{"limited",readbacks.limited},
            {"spare_releases",readbacks.spare_releases},
            {"whole_copies",readbacks.full_copies},{"refreshes",readbacks.refreshes},
            {"refresh_backoffs",readbacks.refresh_backoffs},
            {"window_refreshes",readbacks.window_refreshes},
            {"cooldown_wakes",readbacks.cooldown_wakes},
            {"shifted_timers",readbacks.shifted_timers},
            {"gate_waits",readbacks.gate_waits},{"gate_expired",readbacks.gate_expired},
            {"load_samples",readbacks.load_samples},{"load_moderate",readbacks.load_moderate},
            {"load_heavy",readbacks.load_heavy},{"load_entries",readbacks.load_entries},
            {"load_exits",readbacks.load_exits},
            {"heavy_extensions",readbacks.heavy_extensions},{"heavy_completions",readbacks.heavy_completions},
            {"gate_failures",readbacks.gate_failures},{"gate_issued",readbacks.gate_issued},
            {"gate_backoffs",readbacks.gate_backoffs},{"gate_skipped",readbacks.gate_skipped},
            {"gate_clipped",readbacks.gate_clipped},{"gate_bypassed",readbacks.gate_bypassed},
            {"gate_bursts",readbacks.gate_bursts},{"gate_spikes",readbacks.gate_spikes},
            {"risk_entries",readbacks.risk_entries},{"risk_frames",readbacks.risk_frames},
            {"late_redraws",readbacks.late_redraws},
            {"recovery_releases",recovery_releases},
            {"deferred_admissions",readbacks.deferred_admissions},
            {"proxy_reuses",readbacks.proxy_reuses},{"proxy_checks",readbacks.proxy_checks},
            {"proxy_mismatches",readbacks.proxy_mismatches},
            {"adaptive_stall_evals",readbacks.adaptive_stall_evals},
            {"adaptive_stall_extensions",readbacks.adaptive_stall_extensions},
            {"adaptive_vblank_snaps",readbacks.adaptive_vblank_snaps},
            {"adaptive_stall_delay_med_ms",percentile(readbacks.adaptive_stall_delays,.50)},
            {"adaptive_stall_delay_p95_ms",percentile(readbacks.adaptive_stall_delays,.95)},
            {"timing_missed",readbacks.timing_missed}};
        auto metric=[&](const char* name,double Stages::*member) {
            std::vector<double> values;
            double total=0;
            int slow=0;
            for (const auto& s:stages) {
                if (member==&Stages::source_offset && !s.timestamp) continue;
                const double value=s.*member;
                values.push_back(value);
                if (s.dispatch>12) { total+=value; ++slow; }
            }
            if (!values.empty()) report[name]={{"n",values.size()},{"p50",percentile(values,.50)},
                {"p95",percentile(values,.95)},{"p99",percentile(values,.99)},
                {"slow_mean",slow ? total/slow : 0.}};
        };
        report["interval_before"]=initial_interval;
        if (!readbacks.trace.empty()) {
            Json rows=Json::array();
            for (const auto& t:readbacks.trace)
                rows.push_back({t.surface,t.submit,t.queued,t.touched,t.completed,t.mapped,t.callback_age,t.source_offset,
                                t.before_acquire,t.acquire_lead,t.prior_present,t.prior_to_capture,t.prior_upload,
                                t.prior_cpu,t.cpu_to_upload,t.start_ms,t.thread_id});
            report["queue_trace"]={{"columns",{"surface","submitted","local","touch","full","mapped",
                                                    "callback_age","source_offset","before_acquire","acquire_lead",
                                                    "prior_present","prior_to_capture","prior_upload",
                                                    "prior_cpu","cpu_to_upload","start_ms","thread_id"}},
                                   {"pid",GetCurrentProcessId()},
                                   {"rows",std::move(rows)}};
        }
        report["capture_buffers"]=capture_buffers;
        if (!readbacks.markers.empty()) {
            Json rows=Json::array();
            for (const auto& m:readbacks.markers)
                rows.push_back({m.begin_ms,m.end_ms,m.mapped_ms,m.first,m.last,m.hz,
                                m.thread,m.luid_low,m.luid_high});
            report["copy_markers"]={{"pid",GetCurrentProcessId()},
                {"columns",{"submit_begin_ms","submit_end_ms","mapped_ms","gpu_start","gpu_end",
                            "gpu_hz","thread_id","luid_low","luid_high"}},{"rows",std::move(rows)}};
        }
        if (!readbacks.completions.empty()) {
            Json events=Json::array();
            for (const auto& e:readbacks.completions)
                events.push_back({e.mapped_s,e.arrival_to_map,e.submit,e.signal,e.map,
                                  e.soc,e.npu,e.qnn,e.power_age,e.thermal,e.ac});
            report["completion_probe"]={{"columns",{"mapped_s","arrival_to_map_ms","submit_ms",
                "arrival_to_wake_ms","map_ms","soc_w","npu_w","qnn_ms","power_age_ms","thermal","ac"}},
                {"events",std::move(events)},{"power_deferrals",readbacks.power_deferrals}};
        }
        if (!readbacks.load_trace.empty()) {
            Json events=Json::array();
            for (const auto& e:readbacks.load_trace)
                events.push_back({e.elapsed,e.request,e.wait,e.state});
            report["capture_load"]={{"columns",{"elapsed_s","request_ms","wait_ms","prior_state"}},
                                    {"events",std::move(events)}};
        }
        if (!redraw_study.trials.empty()) {
            Json events=Json::array();
            for (const auto& e:redraw_study.trials)
                events.push_back({e.draw,e.gap,e.pending,e.redraw,e.map,e.present,e.correction,e.age});
            report["redraw_study"]={{"columns",{"draw","gap","pending","redraw","map","present","correction","age"}},
                                    {"events",std::move(events)}};
        }
        if (!pan_audit.seconds.empty()) {
            Json bins=Json::array();
            for (const auto& b:pan_audit.seconds) bins.push_back({b.samples,b.left,b.right});
            report["pan_audit"]={{"columns",{"samples","left","right"}},{"seconds",std::move(bins)}};
        }
        report["interval_after"]=actual_interval;
        report["pacing"]={{"changes",pace_changes},{"limited",pace_limited},{"fast",pace_fast},
                          {"failures",pace_failures},{"repeat_drains",repeats_drained}};
        report["rejections"]={{"grid",grid_rejects},{"mismatch",mismatch_rejects},{"invalid",invalid_rejects},
                              {"reused",reused_rejects},{"longest_run",max_reject_streak},{"recovered",recovered_pans},
                              {"blended",blended_pans},{"weight_sum",recovered_weight}};
        report["interval_unit"]="100 ns";
        auto distribution=[](const std::vector<double>& values) {
            return Json{{"n",values.size()},{"p50",percentile(values,.50)},{"p95",percentile(values,.95)}};
        };
        if (!input_ages.empty()) report["input_age"]=distribution(input_ages);
        if (!request_ages.empty()) report["request_age"]=distribution(request_ages);
        if (!readbacks.gpu_ms.empty()) report["gpu_copy"]=distribution(readbacks.gpu_ms);
        if (!readbacks.refresh_compose_ms.empty()) {
            auto cost=[&](const std::vector<double>& values) {
                auto result=distribution(values);
                double total=0;
                for (double ms:values) total+=ms;
                result["total"]=total;
                return result;
            };
            report["refresh_compose"]=cost(readbacks.refresh_compose_ms);
            report["refresh_upload"]=cost(readbacks.refresh_upload_ms);
        }
        report["admission"]={{"attached",admission.attached},{"fallback",admission.fallback},
            {"immediate_checks",admission.immediate_checks},{"immediate_busy",admission.immediate_busy},
            {"joins",admission.joins},{"join_hits",admission.join_hits},
            {"overlaps",admission.overlaps},{"overlap_uploads",admission.overlap_uploads},
            {"races",admission.races},{"copy_wins",admission.copy_wins},{"copy_win_wait_ms",admission.copy_win_wait_ms},
            {"overlap_ready",admission.overlap_ready},{"early_max_ms",admission.early_max_ms},
            {"late_max_ms",admission.late_max_ms},
            {"timeouts",admission.timeouts},{"waits",admission.waits},{"recovered",admission.recovered}};
        if (!admission.delay.empty()) report["admission_wait"]=distribution(admission.delay);
        if (!admission.slots.empty()) {
            Json rows=Json::array();
            for (const auto& s:admission.slots)
                rows.push_back({s.end_s,s.gap,s.available,s.compose,s.need,s.upload,s.publication,s.mapped,
                                s.redraw,s.fresh});
            report["slot_timing"]={{"columns",{"end_s","gap","available","compose","need","upload",
                                              "published","mapped","redraw","fresh"}},{"rows",std::move(rows)}};
            Json jobs=Json::array();
            for (const auto& s:admission.slots) {
                const auto& d=s.delivered;
                jobs.push_back({s.input,d.source,d.queued,d.started,d.published,d.taken,
                                d.first_begin,d.first_end,d.second_begin,d.second_end});
            }
            report["slot_jobs"]={{"columns",{"input","source","queued","started","published","taken",
                                             "first_begin","first_end","second_begin","second_end"}},
                                 {"origin",start_ms},{"rows",std::move(jobs)}};
        }
        if (!admission.slow.empty()) {
            Json rows=Json::array();
            for (const auto& w:admission.slow)
                rows.push_back({w.start_s,w.duration_ms,w.before_upload,w.after_redraw,w.timed_out,w.recovered});
            report["admission_slow"]={{"columns",{"start_s","duration_ms","before_upload","after_redraw","timeout","recovered"}},
                                      {"events",std::move(rows)}};
        }
        if (!deliveries.empty()) {
            // Select by total age once. Summing independent p95s would mix
            // different frames and overstate the contribution of rare stalls.
            auto sorted=deliveries;
            const size_t count=(sorted.size()+19)/20;
            std::nth_element(sorted.begin(),sorted.begin()+count-1,sorted.end(),
                [](const auto& a,const auto& b){return a.age()>b.age();});
            hexen::DeliveryTiming::Parts mean{};
            for (size_t i=0;i<count;++i) {
                mean.prepare+=sorted[i].prepare/count;
                mean.pending+=sorted[i].pending/count;
                mean.producer+=sorted[i].producer/count;
                mean.ready+=sorted[i].ready/count;
                mean.display+=sorted[i].display/count;
            }
            report["oldest_5pct_mean"]={{"samples",sorted.size()},{"tail",count},
                {"prepare",mean.prepare},{"pending",mean.pending},{"producer",mean.producer},
                {"ready",mean.ready},{"display_and_reuse",mean.display},{"age",mean.age()}};
        }
        if (!publication_delays.empty()) report["publication_to_present"]=distribution(publication_delays);
        report["future_timestamps"]=std::count_if(stages.begin(),stages.end(),
            [](const auto& s){return s.timestamp && s.source_offset<0;});
        metric("wait",&Stages::wait);
        metric("acquire",&Stages::acquire);
        metric("copy",&Stages::copy);
        metric("map",&Stages::map);
        metric("readback",&Stages::readback);
        metric("pre_wait",&Stages::pre_wait);
        metric("request_to_map",&Stages::request_to_map);
        metric("host",&Stages::host);
        metric("compose",&Stages::compose);
        metric("upload",&Stages::upload);
        metric("present",&Stages::present);
        metric("dispatch",&Stages::dispatch);
        metric("source_offset",&Stages::source_offset);
        // WGC can report source times ahead of host arrival. Keep the two
        // populations separate without changing either measurement clock.
        std::vector<double> future,elapsed;
        for (const auto& s:stages) if (s.timestamp)
            (s.source_offset<0 ? future : elapsed).push_back(s.readback);
        if (!future.empty()) report["readback_future"]=distribution(future);
        if (!elapsed.empty()) report["readback_elapsed"]=distribution(elapsed);
        metric("age",&Stages::age);
        std::vector<double> following,regular;
        for(const auto& s:stages) (s.after_redraw ? following : regular).push_back(s.map);
        report["after_redraw"]=following.size();
        if(!following.empty()) report["map_after_redraw_p95"]=percentile(following,.95);
        if(!regular.empty()) report["map_regular_p95"]=percentile(regular,.95);
        report["slow"]=std::count_if(stages.begin(),stages.end(),[](const auto& s){return s.dispatch>12;});
        return report;
    }
    bool has_prev_sys_rel = false;
    double prev_sys_rel_ms = 0.0;
    uint64_t last_presented_disp_seq = 0;
    std::vector<GameInterval> game_intervals;
    std::vector<PresentEvent> presents;

    void begin(bool enable) {
        active = enable;
        previous_success=-1;
        prior_redraw=saw_cooling=listened=false;
        cooldown_ms=0;
        long_gaps.clear();
        start_ms = now_ms();
        start_epoch_ms = unix_epoch_ms();
        if (enable) {
            QueryPerformanceFrequency(&qpc_frequency);
            QueryPerformanceCounter(&start_qpc);
        }
        cpu_start = get_process_cpu_times_ms();
        coordinator_start = get_thread_cpu_times_ms();
        has_prev_sys_rel = false;
        prev_sys_rel_ms = 0.0;
        last_presented_disp_seq = 0;
        game_intervals.clear();
        presents.clear();
        if (active) {
            game_intervals.reserve(90000);
            presents.reserve(90000);
        }
    }

    double elapsed_s() const { return active ? std::max(0.0, (now_ms() - start_ms) * 0.001) : 0.0; }

    void record_wgc_timestamps(const std::vector<double>& rel_ms_list) {
        if (!active || rel_ms_list.empty()) return;
        const double ts = elapsed_s();
        for (double cur : rel_ms_list) {
            if (has_prev_sys_rel) {
                const double dt = cur - prev_sys_rel_ms;
                if (dt > 0.25 && dt < 2000.0) {
                    game_intervals.push_back(GameInterval{ts, dt});
                }
            }
            prev_sys_rel_ms = cur;
            has_prev_sys_rel = true;
        }
    }

    void record_present(HRESULT phr, bool is_async, uint64_t disp_seq,
                        double age_ms, double qnn_ms, double comp_ms, double pres_ms,
                        double capture_lead_ms = -1.0, bool suppressed = false) {
        if (!active) return;
        const bool ok = (phr != DXGI_ERROR_WAS_STILL_DRAWING && phr != DXGI_STATUS_OCCLUDED && SUCCEEDED(phr));
        bool distinct = false;
        if (ok && !suppressed) {
            if (!is_async) {
                distinct = true;
            } else if (disp_seq > 0 && disp_seq != last_presented_disp_seq) {
                distinct = true;
                last_presented_disp_seq = disp_seq;
            }
        }
        presents.push_back(PresentEvent{
            elapsed_s(), ok, (phr == DXGI_STATUS_OCCLUDED), (phr == DXGI_ERROR_WAS_STILL_DRAWING),
            distinct, age_ms, qnn_ms, comp_ms, pres_ms, capture_lead_ms, suppressed
        });
    }

    Json summarize_range(double t0, double t1) const {
        const double dur = std::max(1e-6, t1 - t0);
        std::vector<double> gdt, ages, qnns, comps, press, leads, source_ages;
        std::vector<double> suppressed_ages, fresh_ages, gaps;
        double previous_ok = -1;
        uint64_t over25=0, over50=0, over80=0, over100=0;
        double worst_gap=0;
        uint64_t suppressed = 0;
        uint64_t pres_ok = 0, pres_occ = 0, pres_busy = 0, distinct_cnt = 0, fresh_cnt = 0;
        for (const auto& g : game_intervals) {
            if (g.t_s >= t0 && g.t_s <= t1) gdt.push_back(g.dt_ms);
        }
        for (const auto& p : presents) {
            if (p.t_s < t0 || p.t_s > t1) continue;
            if (p.ok) {
                ++pres_ok;
                // Successful overlay submissions only. These can also span
                // intentional idle periods and do not measure game scanout.
                if (previous_ok>=0) {
                    const double gap=(p.t_s-previous_ok)*1000;
                    gaps.push_back(gap);
                    over25+=gap>25;
                    over50+=gap>50;
                    over80+=gap>80;
                    over100+=gap>100;
                    worst_gap=std::max(worst_gap,gap);
                }
                previous_ok=p.t_s;
                if (p.distinct_enhanced) {
                    ++distinct_cnt;
                    if (p.qnn_ms > 0.0) ++fresh_cnt;
                }
                if (p.suppressed) {
                    ++suppressed;
                    suppressed_ages.push_back(p.age_ms);
                } else {
                    ages.push_back(p.age_ms);
                    if (p.distinct_enhanced && p.qnn_ms > 0) fresh_ages.push_back(p.age_ms);
                    if (p.capture_lead_ms >= 0.0) {
                        leads.push_back(p.capture_lead_ms);
                        source_ages.push_back(p.age_ms + p.capture_lead_ms);
                    }
                }
                // Re-decoding a cached result is not a zero-latency graph execution.
                if (!p.suppressed && p.distinct_enhanced && p.qnn_ms > 0.0) qnns.push_back(p.qnn_ms);
                comps.push_back(p.comp_ms);
                press.push_back(p.pres_ms);
            } else if (p.occluded) {
                ++pres_occ;
            } else if (p.busy) {
                ++pres_busy;
            }
        }
        return Json{
            {"window_start_s", t0},
            {"window_end_s", t1},
            {"duration_s", dur},
            {"game_frame_intervals", gdt.size()},
            {"game_frame_p50_ms", percentile(gdt, 0.50)},
            {"game_frame_p95_ms", percentile(gdt, 0.95)},
            {"game_frame_p99_ms", percentile(gdt, 0.99)},
            {"game_fps_avg", double(gdt.size()) / dur},
            {"overlay_presents_ok", pres_ok},
            {"overlay_gap_samples",gaps.size()},
            {"overlay_gap_p50_ms",percentile(gaps,.50)},
            {"overlay_gap_p95_ms",percentile(gaps,.95)},
            {"overlay_gap_p99_ms",percentile(gaps,.99)},
            {"overlay_gaps_over_25ms",over25},
            {"overlay_gaps_over_50ms",over50},
            {"overlay_gaps_over_80ms",over80},{"overlay_gaps_over_100ms",over100},
            {"overlay_gap_max_ms",worst_gap},
            {"compose_ms_p95",percentile(comps,.95)},
            {"compose_ms_p99",percentile(comps,.99)},
            {"overlay_presents_occluded", pres_occ},
            {"overlay_presents_busy", pres_busy},
            {"distinct_enhanced_presents", distinct_cnt},
            {"fresh_corrections", fresh_cnt},
            {"fresh_corrections_per_s", double(fresh_cnt) / dur},
            {"distinct_enhanced_fps", double(distinct_cnt) / dur},
            {"suppressed_edits", suppressed},
            {"suppressed_age_p95_ms", percentile(suppressed_ages, 0.95)},
            {"fresh_age_p95_ms", percentile(fresh_ages, 0.95)},
            {"source_age_samples", source_ages.size()},
            {"source_age_coverage",ages.empty() ? 0.0 : double(source_ages.size())/ages.size()},
            {"capture_lead_p95_ms", leads.empty() ? Json(nullptr) : Json(percentile(leads, 0.95))},
            {"source_to_present_p95_ms", source_ages.empty() ? Json(nullptr) : Json(percentile(source_ages, 0.95))},
            {"correction_age_p50_ms", percentile(ages, 0.50)},
            {"correction_age_p95_ms", percentile(ages, 0.95)},
            {"correction_age_p99_ms", percentile(ages, 0.99)},
            {"correction_age_max_ms", percentile(ages, 1.00)},
            {"qnn_ms_med", percentile(qnns, 0.50)},
            {"qnn_ms_p95", percentile(qnns, 0.95)},
            {"compose_ms_med", percentile(comps, 0.50)},
            {"present_ms_med", percentile(press, 0.50)},
        };
    }

    void write_report(const fs::path& out_path, OverlayState& st, const HexagonSession& hex,
                      int width, int height, const Json* async_stats = nullptr) const {
        if (!active || out_path.empty()) return;
        const double total_s = std::max(0.001, elapsed_s());
        const double win_len = (total_s >= 600.0) ? 300.0 : (total_s / 3.0);
        const double bucket_s = (total_s >= 300.0) ? 60.0 : 10.0;
        Json buckets = Json::array();
        for (double b0 = 0.0; b0 < total_s; b0 += bucket_s) {
            const double b1 = std::min(total_s, b0 + bucket_s);
            if (b1 - b0 < 1.0) break;
            buckets.push_back(summarize_range(b0, b1));
        }
        SYSTEM_POWER_STATUS sps{};
        const bool have_sps = (GetSystemPowerStatus(&sps) != FALSE);
        std::string preset_id;
        std::string foveated_id,center_grids;
        {
            std::lock_guard<std::mutex> lock(st.lock);
            center_grids=st.pair_center;
            const int pidx = st.live_preset();
            const int work = st.foveated_preset.load();
            if (hex.is_unified && work>=0 && work<int(hex.unified_presets.size()))
                foveated_id=st.pair_id.empty() ? hex.unified_presets[work].id : st.pair_id;
            if (hex.is_unified && pidx >= 0 && pidx < int(hex.unified_presets.size())) {
                preset_id = hex.unified_presets[size_t(pidx)].id;
            }
        }
        const CpuTimesMs cpu_end = get_process_cpu_times_ms();
        const double coordinator_ms = get_thread_cpu_times_ms().total() - coordinator_start.total();
        const int64_t end_epoch_ms = unix_epoch_ms();
        LARGE_INTEGER end_qpc{};
        QueryPerformanceCounter(&end_qpc);
        const double cpu_k_ms = std::max(0.0, cpu_end.kernel_ms - cpu_start.kernel_ms);
        const double cpu_u_ms = std::max(0.0, cpu_end.user_ms - cpu_start.user_ms);
        const double cpu_tot_ms = cpu_k_ms + cpu_u_ms;
        const Json overall_j = summarize_range(0.0, total_s);
        const uint64_t dist_n = overall_j["distinct_enhanced_presents"].get<uint64_t>();
        const uint64_t fresh_n = overall_j["fresh_corrections"].get<uint64_t>();
        const double graph_ms = double(st.graph_us.load(std::memory_order_relaxed)) / 1000.0;
        Json rep = {
            {"elapsed_s", total_s},
            {"wall_window_epoch_ms", {start_epoch_ms, end_epoch_ms}},
            {"qpc_window", {start_qpc.QuadPart, end_qpc.QuadPart}},
            {"qpc_frequency", qpc_frequency.QuadPart},
            {"resolution", {width, height}},
            {"pipeline_key",hex.pipeline_key},
            {"neural_variant",neural::settings(hex.unified_preset_tag=="preset-a"?0:1,
                neural::command[hex.unified_preset_tag=="preset-a"?0:1].load()).variant},
            {"share_cpu",st.share_cpu.load()},
            {"effective_share_cpu",st.compute_effective_share_cpu()},
            {"adaptive_share_cpu",st.adaptive_share_cpu},
            {"balance_compose",st.balance_compose},
            {"reduced_helper_decisions",st.reduced_helper_decisions},
            {"target_arch",overlay_extras::target_arch_label(static_cast<overlay_extras::TargetArch>(st.target_arch.load()))},
            {"prism_emulated",overlay_extras::is_prism_arch(static_cast<overlay_extras::TargetArch>(st.target_arch.load()))},
            {"thermal_guard",st.thermal_guard.load()},
            {"elastic_sync",st.elastic_sync.load()},
            {"thermal_state",overlay_extras::thermal_state_label(static_cast<overlay_extras::ThermalState>(st.thermal_state.load()))},
            {"early_refresh",st.early_refresh},
            {"readback_depth",readback.depth},
            {"readback_trace",st.readback_trace},
            {"refresh_window",st.refresh_window},
            {"gate_ms",st.gate_ms},
            {"gate_pressure",st.gate_pressure},
            {"gate_load",st.gate_load},
            {"gate_load_hold",st.gate_load_hold},
            {"gate_load_extend",st.gate_load_extend},
            {"gate_after_present",st.gate_after_present},
            {"gate_backoff",st.gate_backoff},
            {"gate_guard",st.gate_guard},
            {"gate_rescue",st.gate_rescue},
            {"gate_hybrid",st.gate_hybrid},
            {"gate_probe",st.gate_probe},
            {"gate_release",st.gate_release},
            {"redraw_only",st.redraw_only},
            {"admission_budget",readback.early_wait_ms(st.admission_budget)},
            {"catchup_redraw",st.catchup_redraw},
            {"cooldown_wake",st.cooldown_wake && readback.stall},
            {"service_budget",st.service_budget && readback.stall},
            {"balance_tail",st.balance_tail && readback.stall},
            {"prefer_copy",st.prefer_copy && readback.stall},
            {"completion_probe",st.completion_probe},{"split_present",st.split_present},
            {"power_redraw",st.power_redraw},
            {"capture_priority",st.capture_priority},{"yield_present",st.yield_present},
            {"copy_handoff",st.copy_handoff},{"guard_handoff",st.guard_handoff},
            {"slot_redraw",st.slot_redraw},
            {"slot_probe",st.slot_probe},{"fresh_first",st.fresh_first},
            {"join_after_redraw",st.join_after_redraw},
            {"overlap_inference",st.overlap_inference},
            {"display_qos",st.display_qos},
            {"hardware",capabilities},
            {"compatibility",{{"htp_arch",st.detected_htp_arch.load()},{"auto_output",st.allow_auto_output.load()},
                {"sync_frame_gen",st.allow_sync_midpoints.load()},{"hdr_texture",st.have_hdr_texture.load()},
                {"sparse_motion",st.allow_sparse_motion.load()},{"tiles_enabled",motion_session && st.refine_tiles.load()}}},
            {"host_effect",{{"steps",host_steps},{"deferred",host_deferred},{"predicted",host_predicted}}},
            {"htp_motion",motion_session?motion_session->report():Json(nullptr)},
            {"sync_frame_gen",{{"requested",st.sync_frame_gen.load()},{"submitted",midpoint_frames},
              {"checks",midpoint_checks},{"roll_pairs",midpoint_stats.rolls},{"roll_tiles",midpoint_stats.tiles},{"failed",midpoint_errors},{"processing_ms",midpoint_ms}}},
            {"effect_rate",hexen::rate_name(st.effect_rate.load())},{"effect_prediction",st.predict_effect.load()},
            {"presentation",hexen::output_name(st.output.load())},
            {"hybrid_requested",hexen::wants_gpu(st.output.load())},{"hybrid_check",st.hybrid_check},
            {"hybrid_early",st.hybrid_early},
            {"regional_motion",hexen::wants_gpu(st.output.load()) && st.regional_motion},{"hybrid",hybrid.report()},
            {"display_mmcss_active",st.display_mmcss_active.load(std::memory_order_relaxed)},
            {"present_mailbox",st.present_mailbox},
            {"opaque_flush",st.opaque_flush}, {"opaque_immediate",st.opaque_immediate},
            {"presentation_samples",presentation_samples},
#ifdef HEXEN_SCANOUT_LAB
            {"scanout",scanout_log},
#endif
            {"opaque_dxgi",hexen::wants_opaque(st.output.load())},{"opaque_frames",opaque_frames},{"opaque_fallbacks",opaque_fallbacks},
            {"display_samples",display_samples},
            {"adaptive_stall",st.adaptive_stall},
            {"readback_profile",st.readback_profile},{"readback_whole",st.readback_whole},
            {"readback_refresh",readback.refresh},
            {"readback_budget",readback.budget},
            {"refresh_after_ms",readback.delay},
            {"refresh_stall",readback.stall},
            {"stall_requested",st.stall_requested.load()},
            {"present_queue",readback.queue},
            {"settle_repeats",st.settle_repeats},
            {"wgc_interval_policy",st.wgc_policy.load()},
            {"wgc_buffers",st.wgc_buffers},
            {"live_stages_ms",stage_report()},
            {"calibrated_auto",st.calibrated_idx.load()>=0},
            {"calibrated_frames",calibrated_frames},
            {"present_sync_interval", ((st.present_mailbox || (st.opaque_immediate && opaque_frames>0)) &&
                                       !st.sync_mode.load(std::memory_order_relaxed)) ? 0 : 1},
            {"config", {
                {"enabled", st.enabled.load(std::memory_order_relaxed)},
                {"sync_mode", st.sync_mode.load(std::memory_order_relaxed)},
                {"native_mode", st.native_mode.load(std::memory_order_relaxed)},
                {"preset", preset_id},
                {"boost", st.boost.load(std::memory_order_relaxed)},
                {"strength_pct", st.strength_pct.load(std::memory_order_relaxed)},
                {"max_npu_hz", st.max_npu_hz.load(std::memory_order_relaxed)},
                {"relax_idle_power", st.relax_idle_power.load(std::memory_order_relaxed)},
                {"legacy_bridge", st.legacy_bridge.load(std::memory_order_relaxed)},
                {"legacy_async_copy", st.legacy_async_copy.load(std::memory_order_relaxed)},
                {"rpc_polling_us", st.rpc_polling_us},
                {"use_preset_polling", st.use_preset_polling},
            {"npu_deadline_hz", st.deadline_hz.load(std::memory_order_relaxed)},
                {"rpc_polling_pass2_us", st.rpc_polling_pass2_us},
                {"rpc_control_latency_us", st.rpc_control_latency_us},
                {"npu_wakeup_prio", st.npu_wakeup_prio.load(std::memory_order_relaxed)},
                {"temporal_sigmoid_skip", st.temporal_sigmoid_skip.load(std::memory_order_relaxed)},
                {"reuse_published_history", st.reuse_published_history.load(std::memory_order_relaxed)},
                {"park_bypass", st.park_bypass.load(std::memory_order_relaxed)},
                {"fast_host_pipeline", st.fast_host_pipeline.load(std::memory_order_relaxed)},
                {"temporal_reprojection", st.temporal_reprojection},
                {"local_motion", st.local_motion.load()},
                {"surface_lock", st.surface_lock.load(std::memory_order_relaxed)},
                {"white_point_mode", st.white_point_mode.load(std::memory_order_relaxed)},
                {"white_point_pct", st.white_point_pct.load(std::memory_order_relaxed)},
                {"hdr_mode", hexen_hdr::hdr_mode_key(static_cast<hexen_hdr::HdrMode>(std::clamp(st.hdr_mode.load(std::memory_order_relaxed), 0, 2)))},
                {"hdr_active", st.live_hdr_active.load(std::memory_order_relaxed)},
                {"os_hdr_enabled", st.os_hdr_enabled.load(std::memory_order_relaxed)},
                {"sdr_white_nits", st.hdr_white_nits_override > 0.0f ? int(std::lround(st.hdr_white_nits_override)) : st.os_sdr_white_nits.load(std::memory_order_relaxed)},
                {"pass1_slipstream", st.pass1_slipstream.load(std::memory_order_relaxed)},
                {"nr_tone", st.nr_tone},
                {"nr_structure", st.nr_structure},
                {"nr_style", st.nr_style},
                {"pair_policy", st.pair_policy == hexen::PairPolicy::Predictive ? "predictive" :
                                st.pair_policy == hexen::PairPolicy::Cadence ? "cadence" :
                                st.pair_policy == hexen::PairPolicy::Always ? "fresh" :
                                st.pair_policy == hexen::PairPolicy::Off ? "off" : "auto"},
                {"image", overlay_extras::image_json(st.image.load())},
                {"foveation", overlay_extras::foveation_json(st.live_focus())},
                {"foveated_preset", foveated_id},
                {"center_grids",center_grids},
                {"fast_npu_lift", st.fast_npu_lift.load(std::memory_order_relaxed)},
            }},
            {"process_cpu", {
                {"kernel_ms", cpu_k_ms},
                {"user_ms", cpu_u_ms},
                {"total_ms", cpu_tot_ms},
                {"pct_of_wall", cpu_tot_ms / (total_s * 10.0)},
                {"ms_per_distinct", dist_n ? cpu_tot_ms / dist_n : 0.0},
                {"ms_per_fresh_effect", fresh_n ? cpu_tot_ms / fresh_n : 0.0},
            }},
            {"unified_graph_work", {
                {"execute_ms", graph_ms},
                {"execute_ms_per_fresh", fresh_n && graph_ms > 0 ? Json(graph_ms / fresh_n) : Json(nullptr)},
            }},
            {"capture", st.capture_report()},
            {"counters", {
                {"npu_calls", st.npu_calls.load(std::memory_order_relaxed)},
                {"reused_graph_calls", hex.reused_graph_calls.load(std::memory_order_relaxed)},
                {"reused_first_only", hex.reused_first_only.load(std::memory_order_relaxed)},
                {"returned_corrections", hex.returned_corrections.load(std::memory_order_relaxed)},
                {"presented_frames", st.presented_frames.load(std::memory_order_relaxed)},
                {"present_occluded", st.present_occluded.load(std::memory_order_relaxed)},
                {"present_busy", st.present_busy.load(std::memory_order_relaxed)},
                {"quiescent_skips", st.quiescent_skips.load(std::memory_order_relaxed)},
                {"recovery_events", st.recovery_events.load(std::memory_order_relaxed)},
                {"worker_loop_wakeups", st.worker_loop_wakeups.load(std::memory_order_relaxed)},
                {"worker_bypass_waits", st.worker_bypass_waits.load(std::memory_order_relaxed)},
                {"track_timer_ticks", st.track_timer_ticks.load(std::memory_order_relaxed)},
            }},
            {"power_source", have_sps ? Json{
                {"ac_line_status", int(sps.ACLineStatus)},
                {"battery_percent", int(sps.BatteryLifePercent)},
            } : Json(nullptr)},
            {"power_audit", hex.power_audit_json()},
            {"overall", overall_j},
            {"opening_window", summarize_range(0.0, std::min(total_s, win_len))},
            {"final_window", summarize_range(std::max(0.0, total_s - win_len), total_s)},
            {"buckets", buckets},
        };
        if (quality.count>1) {
            rep["fidelity"]={{"samples",quality.count},
                {"center",double(quality.center)/quality.centers},
                {"rim",double(quality.rim)/quality.edges},
                {"temporal",double(quality.change)/((quality.count-1)*pipeline::Quality::samples)}};
        }
        if (replay_tick_ms > 0 && st.sync_mode.load()) {
            uint64_t late = 0;
            for (const auto& p : presents)
                if (p.ok && !p.suppressed && p.age_ms > replay_tick_ms) ++late;
            rep["sync_replay"] = {
                {"budget_ms", replay_tick_ms}, {"over_budget", late},
                {"coordinator_cpu_ms", coordinator_ms},
                {"coordinator_cpu_ms_per_effect", dist_n ? coordinator_ms / dist_n : 0.0}
            };
        }
        if (async_stats != nullptr) {
            rep["async_handoff"] = *async_stats;
            // A display tick may consume a cached decode after the worker
            // already completed an intervening inference. Measure the worker
            // directly instead of treating display samples as executions.
            if (!st.sync_mode.load() && async_stats->value("executed_qnn_samples", 0) > 0) {
                rep["overall"]["qnn_ms_med"] = async_stats->at("executed_qnn_ms_med");
                rep["overall"]["qnn_ms_p95"] = async_stats->at("executed_qnn_ms_p95");
            }
        }
        if (out_path.has_parent_path()) fs::create_directories(out_path.parent_path());
        const fs::path tmp = out_path.string() + ".tmp";
        {
            std::ofstream f(tmp);
            f << rep.dump(2) << "\n";
        }
        std::error_code ec;
        fs::rename(tmp, out_path, ec);
        if (ec) {
            std::ofstream f(out_path);
            f << rep.dump(2) << "\n";
        }
    }
};

// -----------------------------------------------------------------------------
// Worker Thread: WGC Capture -> ARM64 Pack -> Hexagon V81 QNN -> NEON Compose -> DXGI Flip Present
// -----------------------------------------------------------------------------
// The engine holds a reference to the session. Publish and destroy the pair
// together, with the engine destroyed first, including on configure failure.
struct WorkerModel {
    HexagonSession hex;
    AnyStudentEngine engine;

    pipeline::Governor governor;
    int power_source=255;
    double next_power_check=0;

    int current_power(double now) {
        if (now>=next_power_check) {
            SYSTEM_POWER_STATUS power{};
            power_source=GetSystemPowerStatus(&power) ? power.ACLineStatus : 255;
            next_power_check=now+1000;
        }
        return power_source;
    }

    void select_calibration(OverlayState& st,int w,int h,int threads) {
        const int manual=st.active_preset_idx.load();
        const bool sync=st.sync_mode.load();
        const pipeline::Choice* choice=nullptr;
        if (governor.loaded() && st.auto_preset.load() && w==2880 && h==1800 &&
            manual>=0 && manual<int(hex.unified_presets.size()) &&
            !hex.unified_presets[manual].is_tile_ref && st.passes.load()==1 &&
            st.strength_pct.load()==100 && st.temporal.load()==.30f && !st.image.load().active() &&
            !st.hud_guard.load() && !st.record_samples.load() && st.pair_policy==hexen::PairPolicy::Auto &&
            st.white_point_mode.load(std::memory_order_relaxed) == 0) {
            const double now=now_ms();
            choice=governor.choose({current_power(now),threads,sync ? st.deadline_hz.load() : 0,
                st.max_npu_hz.load(),st.boost.load(),sync,hex.unified_presets[manual].is_2x,
                st.native_mode.load(),!sync && st.local_motion.load(),st.temporal_reprojection});
        } else governor.reset();
        if (choice && !(st.calibrated_focus.load()==choice->focus)) st.calibrated_focus.store(choice->focus);
        const int next=choice ? choice->preset : -1;
        if (st.calibrated_idx.load()!=next) st.calibrated_idx.store(next);
    }

    WorkerModel(const fs::path& dir, const OverlayState& st, int w, int h)
        : hex(dir, st.rpc_polling_us, st.rpc_control_latency_us), engine(hex) {
        if(!st.motion_bundle.empty()) hex.enhancement_active=&st.enhancement_active;
        if ((st.use_prefs || st.benchmark_calibration) && hex.is_unified)
            governor.load(fs::path("results")/"pipeline"/(hex.pipeline_key+".json"),hex.pipeline_key,hex.unified_presets);
        engine.set_temporal_sigmoid_skip(st.temporal_sigmoid_skip.load(std::memory_order_relaxed));
        engine.set_fast_host_pipeline(st.fast_host_pipeline.load(std::memory_order_relaxed));
        engine.set_fast_npu_lift(st.fast_npu_lift.load(std::memory_order_relaxed));
        engine.set_temporal_reprojection(st.temporal_reprojection);
        engine.set_nr_conditioning(st.nr_style, st.nr_tone, st.nr_structure);
        if (w > 0 && h > 0) engine.configure(w, h);
    }
};

// Called only after the async worker has released all model references.
bool switch_worker_model(OverlayState& st, std::unique_ptr<WorkerModel>& model,
                         int& loaded_family_idx, int requested, int w, int h) {
    struct Switching {
        OverlayState& st;
        ~Switching() { st.family_switching.store(false, std::memory_order_release); }
    } switching{st};
    st.family_switching.store(true, std::memory_order_release);
    if (st.panel_ptr) st.panel_ptr->repaint();

    const auto previous_dir = model->hex.model_dir;
    const auto& next_dir = st.families.at(size_t(requested)).dir;
    std::string preset_id;
    {
        std::lock_guard<std::mutex> g(st.lock);
        const int idx = st.active_preset_idx.load(std::memory_order_relaxed);
        if (idx >= 0 && idx < int(st.presets.size())) preset_id = st.presets[size_t(idx)].id;
    }

    HWND hwnd = nullptr;
    try {
        std::vector<unified_panel::LadderPreset> presets;
        std::string header, title;
        int selected = 0;
        // Reject bad metadata while the current model is still usable.
        load_presets_metadata(next_dir, preset_id, presets, selected, header, title, st.show_all_presets);
        // Keep only one HTP context resident during a family switch.
        model.reset();
        auto next = std::make_unique<WorkerModel>(next_dir, st, w, h);
        if (!next->hex.is_unified) header = next->hex.model_label();
        {
            std::lock_guard<std::mutex> g(st.lock);
            model = std::move(next);
            loaded_family_idx = requested;
            st.neural_family.store(!model->hex.is_unified ? -1 : model->hex.unified_preset_tag=="preset-a"?0:1);
            st.foveated_preset.store(-1);
            st.pair_grids.clear();
            st.pair_center.clear();
            st.pair_id.clear();
            st.presets.swap(presets);
            st.panel_header_title.swap(header);
            st.model_title.swap(title);
            st.num_presets.store(int(st.presets.size()), std::memory_order_release);
            st.active_preset_idx.store(selected, std::memory_order_release);
            hwnd = st.overlay_hwnd;
        }
    } catch (const std::exception& failed) {
        // Don't clobber a newer selection made while this load was in flight.
        st.active_family_idx.compare_exchange_strong(requested, loaded_family_idx, std::memory_order_acq_rel);
        if (!model) {
            try {
                model = std::make_unique<WorkerModel>(previous_dir, st, w, h);
            } catch (const std::exception& rollback) {
                throw std::runtime_error(std::string("Model switch failed: ") + failed.what() +
                                         ". Restoring previous model failed: " + rollback.what());
            }
        }
        std::fprintf(stderr, "[overlay] Model switch failed (%s). Keeping previous model.\n", failed.what());
        st.set_toast("Switch failed. Previous model active.");
        return false;
    }
    if (hwnd) PostMessageW(hwnd, WM_OVERLAY_REBUILD_PANEL, 0, 0);
    return true;
}

void run_worker(OverlayState& st, const fs::path& hexagon_dir, int threads, bool quiet_logs) {
    // Keep CPU worker below game render/simulation priority so live games stay butter-smooth.
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    const HRESULT ro = RoInitialize(RO_INIT_MULTITHREADED);
    try {
        hr_check(ro, "RoInitialize");

        // Construct the CPU pixel worker pool BEFORE any optional coordinator QoS/MMCSS elevation
        // so helper threads always stay strictly THREAD_PRIORITY_BELOW_NORMAL.
        returnal_fast::ThreadPool pool(threads);
        pool.set_balance_compose(st.balance_compose);
        ScopedHiResTimerRes display_hires_timer(st.display_qos);
        ScopedMmcssThread display_mmcss(st.display_qos, L"Games");
        if (st.display_qos) {
            set_current_thread_high_qos(true);
            if (!display_mmcss.active()) {
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
            }
        }
        st.display_mmcss_active.store(display_mmcss.active(), std::memory_order_relaxed);
        int loaded_family_idx = st.active_family_idx.load(std::memory_order_acquire);
        auto model = std::make_unique<WorkerModel>(hexagon_dir, st, 0, 0);
        st.neural_family.store(!model->hex.is_unified ? -1 : model->hex.unified_preset_tag=="preset-a"?0:1);
        st.live_zero_copy_ion.store(model->hex.zero_copy_ion_active, std::memory_order_relaxed);
        st.detected_htp_arch.store(model->hex.detected_htp_arch, std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> g(st.lock);
            st.bundle_target_arch = model->hex.bundle_target_arch;
        }
        if (model->hex.detected_htp_arch == 73u && !quiet_logs) {
            st.set_toast("Snapdragon X (V73 Preview) · Tray -> Copy diagnostic", 4200.0);
        }
        if (model->hex.is_unified && st.num_presets.load(std::memory_order_relaxed) == 0) {
            st.num_presets.store(int(model->hex.unified_presets.size()), std::memory_order_release);
            st.active_preset_idx.store(model->hex.default_preset_idx, std::memory_order_release);
        }
        auto update_fallback_gop = [&](const HexagonSession& h, const AnyStudentEngine& e) {
            double fgop = 0.0;
            if (!h.is_unified) {
                if (h.is_v8) fgop = 64.0;
                else if (h.is_teacher && e.teacher) {
                    const int gw = e.teacher->grid_w();
                    fgop = (gw >= 600) ? 58.9 : ((gw >= 480) ? 38.6 : 24.05);
                } else {
                    fgop = (h.out_ch == 96) ? 19.99 : 15.2;
                }
            }
            st.fallback_gop.store(fgop, std::memory_order_relaxed);
        };
        update_fallback_gop(model->hex, model->engine);
        overlay_extras::AutoPresetGovernor auto_gov;
        overlay_extras::ThermalPacingGovernor thermal_gov;
        overlay_extras::ElasticSyncController elastic_ctrl;
        bool last_aligned_accept = true;
        float last_aligned_weight = 1.0f;
        double last_micro_npu_dispatch_ms = 0.0;
        double last_thermal_sample_ms = 0.0;
        bool prev_auto_preset_state = st.auto_preset.load(std::memory_order_relaxed);
        auto launch_snapshot_trio = [&](const uint8_t* raw_p, int raw_pitch,
                                        const uint8_t* enh_p, int enh_pitch,
                                        int w, int h, const std::string& ptag,
                                        bool src_is_hdr = false, float inv_white_scale = 1.0f / 3.0f) {
            if (st.snapshot_busy.exchange(true, std::memory_order_acq_rel)) return;
            const int tight = w * 4;
            std::vector<uint8_t> raw_copy(size_t(h) * size_t(tight));
            std::vector<uint8_t> enh_copy(size_t(h) * size_t(tight));
            if (src_is_hdr) {
                hexen_hdr::tonemap_rgba16f_to_bgra8_srgb_neon(raw_p, raw_pitch, raw_copy.data(), tight, w, h, inv_white_scale);
                hexen_hdr::tonemap_rgba16f_to_bgra8_srgb_neon(enh_p, enh_pitch, enh_copy.data(), tight, w, h, inv_white_scale);
            } else {
                for (int y = 0; y < h; ++y) {
                    std::memcpy(raw_copy.data() + size_t(y) * size_t(tight), raw_p + size_t(y) * size_t(raw_pitch), size_t(tight));
                    std::memcpy(enh_copy.data() + size_t(y) * size_t(tight), enh_p + size_t(y) * size_t(enh_pitch), size_t(tight));
                }
            }
            SYSTEMTIME lt{};
            GetLocalTime(&lt);
            std::string safe_tag;
            for (char c : ptag) {
                if (std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-') safe_tag.push_back(c);
                else safe_tag.push_back('_');
            }
            if (safe_tag.empty()) safe_tag = "hexen";
            const uint64_t seq = st.snapshots_saved.load(std::memory_order_relaxed) + 1;
            char stem_buf[128];
            std::snprintf(stem_buf, sizeof(stem_buf), "hexen_%04u%02u%02u_%02u%02u%02u_%s_%llu",
                          unsigned(lt.wYear), unsigned(lt.wMonth), unsigned(lt.wDay),
                          unsigned(lt.wHour), unsigned(lt.wMinute), unsigned(lt.wSecond),
                          safe_tag.c_str(), static_cast<unsigned long long>(seq));
            const std::string stem(stem_buf);
            const fs::path snap_dir = st.snapshot_dir;
            std::lock_guard<std::mutex> lg(st.snap_thr_mu);
            if (st.snap_thr.joinable()) st.snap_thr.join();
            st.snap_thr = std::thread([&st, snap_dir, stem, w, h, tight, quiet_logs,
                                       raw_buf = std::move(raw_copy), enh_buf = std::move(enh_copy)]() {
                fs::path p_raw, p_enh, p_split;
                const bool ok = overlay_extras::save_matched_png_trio(
                    snap_dir, stem, raw_buf.data(), tight, enh_buf.data(), tight, w, h, p_raw, p_enh, p_split);
                if (ok) {
                    st.snapshots_saved.fetch_add(1, std::memory_order_relaxed);
                    st.set_toast("Saved 3 PNGs -> " + p_split.filename().string(), 3200.0);
                    if (!quiet_logs) {
                        std::fprintf(stderr, "[overlay] Saved matched PNG trio:\n  raw  : %s\n  enh  : %s\n  split: %s\n",
                                     p_raw.string().c_str(), p_enh.string().c_str(), p_split.string().c_str());
                        std::fflush(stderr);
                    }
                } else {
                    st.set_toast("Snapshot PNG write failed", 2600.0);
                }
                st.snapshot_busy.store(false, std::memory_order_release);
            });
        };

        auto log_hex_ready = [&](const HexagonSession& hex, const AnyStudentEngine& engine) {
            if (quiet_logs) return;
            std::string extra;
            if (hex.is_unified) {
                extra = ", " + std::to_string(hex.unified_graphs.size()) + " graphs / " +
                        std::to_string(hex.unified_presets.size()) + " live 1x+2x presets" +
                        (st.sync_mode.load() ? " SYNC 0-lag" : " ASYNC pan-aligned");
            } else if (hex.is_teacher && engine.teacher) {
                extra = ", " + std::to_string(engine.teacher->grid_w()) + "x" +
                        std::to_string(engine.teacher->grid_h()) +
                        (engine.teacher->is_pure() ? " pure-Hexagon" : " hybrid") +
                        (st.sync_mode.load() ? " SYNC 0-lag" : " ASYNC pan-aligned");
            } else if (hex.is_v8) {
                extra = ", 512x768+recurrent";
            }
            if (hex.zero_copy_ion_active) extra += " + Zero-Copy ION";
            std::fprintf(stderr,
                         "[overlay] Hexagon V%u ready: graph=\"%s\" (%s, out_ch=%d%s) loaded in %.1f ms | ARM64 threads=%d (BELOW_NORMAL)\n",
                         hex.detected_htp_arch,
                         hex.graph_name.c_str(),
                         hex.model_label(),
                         hex.out_ch,
                         extra.c_str(),
                         hex.load_ms, threads);
            {
                const Json pa = hex.power_audit_json();
                std::ostringstream ps;
                ps << "[overlay] HTP power policy (perf_id=" << pa.value("perf_id", 0u) << "):";
                for (const auto& o : pa["options"]) {
                    ps << " " << o["name"].get<std::string>()
                       << "(" << o["detail"].get<std::string>() << ")="
                       << (o["submitted"].get<bool>() ? (o["accepted"].get<bool>() ? "OK" : "ERR") : "SKIP")
                       << "(" << o["rc"].get<uint64_t>() << ")";
                }
                if (st.max_npu_hz.load() > 0.0) {
                    ps << " | max_npu_hz=" << st.max_npu_hz.load();
                }
                if (st.relax_idle_power.load()) {
                    ps << " | relax_idle_power=ON";
                }
                if (st.legacy_bridge.load()) {
                    ps << " | legacy_bridge=ON";
                }
                std::fprintf(stderr, "%s\n", ps.str().c_str());
            }
            std::fflush(stderr);
        };
        log_hex_ready(model->hex, model->engine);

        std::unique_ptr<MotionSession> motion;
        qnn_dep_check::Ver4 npu_ver{},gpu_ver{};
        std::string npu_driver,gpu_driver,description;
        bool npu_ok=qnn_dep_check::query_best_class_driver(L"{f01a9d53-3ff6-48d2-9f97-c8a7004be10c}",
            "hexagon",npu_ver,npu_driver,description) && npu_ver>=qnn_dep_check::Ver4{30,0,230,10000};
        bool gpu_ok=qnn_dep_check::query_best_class_driver(L"{4d36e968-e325-11ce-bfc1-08002be10318}",
            "adreno",gpu_ver,gpu_driver,description) && gpu_ver>=qnn_dep_check::Ver4{32,0,181,0};
        hexen::FeatureProfile profile{model->hex.detected_htp_arch,false,npu_ok,false};
        st.allow_sparse_motion=profile.sparse_motion();
        if(!st.motion_bundle.empty() && !profile.sparse_motion()) {
            st.set_toast("Native motion • V81 driver required for refinement",4500);
            std::fprintf(stderr,"[motion] Native fallback: V81 driver 30.0.230.10000+ required.\n");
        }
        if (profile.sparse_motion() && !st.motion_bundle.empty()) motion=std::make_unique<MotionSession>(st.motion_bundle,false,&st.enhancement_active);
        SessionTelemetry sess_tel;
        sess_tel.motion_session=motion.get();
        const bool sess_enabled = !st.session_log_path.empty();
        if (sess_enabled) model->hex.measured_graph_us = &st.graph_us;
        sess_tel.begin(sess_enabled);
        sess_tel.capabilities={{"profile",profile.name()},{"adreno_driver",gpu_driver},{"npu_driver",npu_driver},
            {"neon",bool(IsProcessorFeaturePresent(PF_ARM_NEON_INSTRUCTIONS_AVAILABLE))},
            {"fp16",bool(IsProcessorFeaturePresent(PF_ARM_V82_FP16_INSTRUCTIONS_AVAILABLE))},
            {"dotprod",bool(IsProcessorFeaturePresent(PF_ARM_V82_DP_INSTRUCTIONS_AVAILABLE))},
            {"i8mm",bool(IsProcessorFeaturePresent(PF_ARM_V82_I8MM_INSTRUCTIONS_AVAILABLE))},
            {"sve2",bool(IsProcessorFeaturePresent(PF_ARM_SVE2_INSTRUCTIONS_AVAILABLE))},
            {"sme",bool(IsProcessorFeaturePresent(PF_ARM_SME_INSTRUCTIONS_AVAILABLE))},
            {"sme2",bool(IsProcessorFeaturePresent(PF_ARM_SME2_INSTRUCTIONS_AVAILABLE))}};
        int last_known_w = 0, last_known_h = 0;
        overlay_extras::NpuIdleTimer idle_timer;

        // Kept outside the D3D11/Capture recovery loop so Hexagon V81 stays hot across display mode switches!
        AsyncTeacherRunner pipe;
        if (!st.test_synth_capture_active.load(std::memory_order_relaxed)) {
            pipe.alignment.pan_mode = pan::Mode::Guarded;
        }

        std::vector<uint8_t> dst_bgra;
        std::vector<uint8_t> pass_bgra;
        std::vector<uint8_t> conv_rgba16f_buf;
        std::vector<uint8_t> conv_bgra8_buf;
        std::vector<uint8_t> lens_bgra_scratch;
        const DXGI_PRESENT_PARAMETERS present_params{};
        int consecutive_recoveries = 0;
        double last_fse_warn_ms = 0.0;
        auto wants_stall=[&]() {
            return st.stall_requested.load() && !st.sync_mode.load() &&
                st.capture_mode.load()!=int(CaptureBackend::Dxgi) && !st.test_synth_capture_active.load();
        };

        bool opaque_failed=false;
        bool waitable_supported=true;
        // Self-healing D3D11 + DirectComposition + Capture loop: survives fullscreen mode switches,
        // DXGI_ERROR_ACCESS_LOST / DEVICE_RESET / resolution changes without reloading Hexagon V81!
        while (!st.stop.load(std::memory_order_acquire)) {
            try {
                auto readback=st.base_readback.effective(wants_stall());
                st.allow_sync_midpoints=hexen::FeatureProfile::sync_midpoints(readback.queue,st.present_mailbox,waitable_supported);
                if(!st.allow_sync_midpoints) st.sync_frame_gen=false;
                const auto wants_midpoints=[&] { return st.allow_sync_midpoints && st.sync_frame_gen.load() && st.sync_mode.load(); };
                const bool sync_interpolate=wants_midpoints();
                hexen::midpoint::History midpoint_history;
                bool midpoint_failed=false;
                double protect_real_until=0;
                if (sync_interpolate && !readback.queue) readback.queue=2;
                sess_tel.readback=readback;
                ComPtr<ID3D11Device> device;
                ComPtr<ID3D11DeviceContext> ctx;
                hr_check(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                           D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                           nullptr, 0, D3D11_SDK_VERSION,
                                           device.GetAddressOf(), nullptr, ctx.GetAddressOf()),
                         "D3D11CreateDevice");

                ComPtr<IDXGIDevice1> dxgi_dev;
                ComPtr<IDXGIAdapter> adapter;
                ComPtr<IDXGIFactory2> factory;
                hr_check(device.As(&dxgi_dev), "IDXGIDevice1");
                hr_check(dxgi_dev->GetAdapter(adapter.GetAddressOf()), "GetAdapter");
                DXGI_ADAPTER_DESC capture_adapter{};
                hr_check(adapter->GetDesc(&capture_adapter),"Capture adapter identity");
                UINT format_caps=0;
                constexpr UINT required=D3D11_FORMAT_SUPPORT_TEXTURE2D | D3D11_FORMAT_SUPPORT_SHADER_SAMPLE |
                                        D3D11_FORMAT_SUPPORT_RENDER_TARGET;
                profile.hdr_texture=SUCCEEDED(device->CheckFormatSupport(DXGI_FORMAT_R16G16B16A16_FLOAT,&format_caps)) &&
                                    (format_caps&required)==required;
                profile.adreno_ready=gpu_ok && device->GetFeatureLevel()>=D3D_FEATURE_LEVEL_11_0 &&
                    std::wstring(capture_adapter.Description).find(L"Adreno")!=std::wstring::npos;
                st.have_hdr_texture=profile.hdr_texture;
                st.allow_auto_output=profile.auto_output();
                if(!profile.auto_output()) st.output=hexen::Output::Compatible;
                const auto set_gpu_hint=[](IDXGIDevice1* target, INT requested) {
                    INT level=0;
                    hr_check(target->SetGPUThreadPriority(requested),"Set GPU scheduling hint");
                    hr_check(target->GetGPUThreadPriority(&level),"Verify GPU scheduling hint");
                    if (level!=requested) throw std::runtime_error("GPU scheduling hint unavailable");
                };
                if (st.capture_priority) set_gpu_hint(dxgi_dev.Get(),1);
                hr_check(adapter->GetParent(IID_PPV_ARGS(factory.GetAddressOf())), "GetParent IDXGIFactory2");
                hr_check(dxgi_dev->SetMaximumFrameLatency(1), "SetMaximumFrameLatency(1)");

                WgcCapture wgc;
                wgc.buffers=st.wgc_buffers;
                wgc.trace=st.readback_trace;
                wgc.attach_device(device.Get());
                DesktopDupCapture dxgi_dup;

                ComPtr<IDCompositionDevice> dcomp_dev;
                ComPtr<IDCompositionTarget> dcomp_target;
                ComPtr<IDCompositionVisual> dcomp_visual;
                // The CPU image is the boundary. Capture and upload never share
                // a texture. Keep both devices on the same physical adapter.
                auto presenter=device;
                auto upload_ctx=ctx;
                auto presenter_dxgi=dxgi_dev;
                if (st.split_present) {
                    hr_check(D3D11CreateDevice(adapter.Get(),D3D_DRIVER_TYPE_UNKNOWN,nullptr,
                        D3D11_CREATE_DEVICE_BGRA_SUPPORT,nullptr,0,D3D11_SDK_VERSION,
                        presenter.ReleaseAndGetAddressOf(),nullptr,upload_ctx.ReleaseAndGetAddressOf()),
                        "Create independent presentation device");
                    hr_check(presenter.As(&presenter_dxgi),"Presentation IDXGIDevice1");
                    hr_check(presenter_dxgi->SetMaximumFrameLatency(1),"Presentation frame latency");
                    if (st.yield_present) set_gpu_hint(presenter_dxgi.Get(),-1);
                }
                hr_check(DCompositionCreateDevice(presenter_dxgi.Get(), IID_PPV_ARGS(dcomp_dev.GetAddressOf())),
                         "DCompositionCreateDevice");

                ComPtr<IDXGISwapChain1> swapchain;
                // Ordinary DXGI supplies a rotating back buffer. Only a managed
                // presentation buffer has a stable, reusable render target view.
                LiveHybrid::Target scanout_view;
#ifdef HEXEN_SCANOUT_LAB
                std::unique_ptr<CompositionQueue> scanout;
                CompositionQueue::Tex scanout_back;
                size_t scanout_id=0;
#endif
                ComPtr<IDXGISwapChainMedia> probe_media;
                DisplayObserver display_observer;
                PresentAdmission admission(sess_tel.admission,st.slot_probe);
                ComPtr<ID3D11Texture2D> staging;
                hexen::GpuReadback readbacks(sess_tel.readbacks);
                std::unique_ptr<LiveHybrid> gpu;
                LiveHybrid::Shaders warm_shaders; // Only shader objects survive a focus loss.
                bool hybrid_failed=false;
                st.hybrid_active=false;
                readbacks.init(device.Get(),readback.depth,st.readback_whole,sess_enabled && st.readback_profile,
                               sess_enabled && st.completion_probe ? now_ms : nullptr);
                if (st.readback_trace && readbacks.enabled()) readbacks.trace.clock=now_ms;
                int cur_w = 0, cur_h = 0;
                bool swapchain_is_hdr = false;
                bool swapchain_want_hdr = false;
                DXGI_FORMAT staging_fmt = DXGI_FORMAT_UNKNOWN;
                uint64_t attached_gen = 0;
                int attached_cap_mode = -1;
                bool attached_want_hdr = false;
                bool active_is_dxgi = false;
                bool wgc_monitor_fallback = false;
                bool wgc_received_frame = false;
                bool has_latched_staging = false;
                bool has_valid_staging = false;
                int last_cursor_scr_x = -99999;
                int last_cursor_scr_y = -99999;
                uint64_t last_pub_effects = pipe.published_effects_atomic.load(std::memory_order_relaxed);
                double last_npu_hz_ms = now_ms();
                uint32_t latch_dither_tick = 0;
                unsigned failed_attempts = 0;
                bool first_present_committed = false;
                bool was_present_occluded = false;
                RECT mon_desktop_rect{};
                bool was_active = false;
                double last_frame_ms = now_ms();
                double last_present_wall_ms = now_ms();
                double rolling_comp_ewma_ms = 5.5;
                uint64_t occ_streak = 0;

                auto query_dcomp_vblank = [&](double& period_ms, double& rem_ms) -> bool {
                    if (!dcomp_dev) return false;
                    DCOMPOSITION_FRAME_STATISTICS fs{};
                    if (FAILED(dcomp_dev->GetFrameStatistics(&fs)) || fs.timeFrequency.QuadPart <= 0) return false;
                    if (fs.currentCompositionRate.Numerator == 0 || fs.currentCompositionRate.Denominator == 0) return false;
                    const double hz = double(fs.currentCompositionRate.Numerator) / double(fs.currentCompositionRate.Denominator);
                    if (!(hz >= 48.0 && hz <= 250.0)) return false;
                    LARGE_INTEGER qpc_now{};
                    if (!QueryPerformanceCounter(&qpc_now)) return false;
                    const double p_ms = 1000.0 / hz;
                    double r_ms = double(fs.nextEstimatedFrameTime.QuadPart - qpc_now.QuadPart) * 1000.0 / double(fs.timeFrequency.QuadPart);
                    if (r_ms < 0.0 && r_ms > -2.0 * p_ms) {
                        r_ms += std::ceil(-r_ms / p_ms) * p_ms;
                    }
                    if (!(r_ms >= 0.0 && r_ms <= 25.0)) return false;
                    period_ms = p_ms;
                    rem_ms = r_ms;
                    return true;
                };

                struct FrameConfigKey {
                    int w = 0, h = 0, preset = -1, family = -1, strength = -1, boost_idx = -1, split_x = -1, passes = -1;
                    int split_mode = 0, xray_mode = 0, cursor_qx = -1, cursor_qy = -1;
                    int surface_lock = 1, wp_mode = 0, wp_pct = 100;
                    int hdr_white_nits = 240;
                    bool hdr_active = false;
                    bool native = false, sync = false, hud_guard = false, local_motion = false;
                    overlay_extras::ImageTuning image{};
                    foveated::Settings foveation{};
                    bool lens_only=false,lens_open=false;
                    uint64_t history_command=0;
                    bool same_infer_cfg(const FrameConfigKey& o) const {
                        return w == o.w && h == o.h && preset == o.preset && family == o.family &&
                               passes == o.passes && sync == o.sync && history_command==o.history_command &&
                               wp_mode == o.wp_mode && (wp_mode != 2 || wp_pct == o.wp_pct) &&
                               hdr_active == o.hdr_active && (!hdr_active || hdr_white_nits == o.hdr_white_nits) &&
                               foveation.same_geometry(o.foveation);
                    }
                    bool operator==(const FrameConfigKey& o) const {
                        return same_infer_cfg(o) && lens_only==o.lens_only && lens_open==o.lens_open && foveation==o.foveation && strength == o.strength && boost_idx == o.boost_idx &&
                               split_x == o.split_x && split_mode == o.split_mode && xray_mode == o.xray_mode &&
                               cursor_qx == o.cursor_qx && cursor_qy == o.cursor_qy && surface_lock == o.surface_lock &&
                               native == o.native && hud_guard == o.hud_guard && local_motion == o.local_motion && image == o.image;
                    }
                };
                std::vector<uint8_t> prev_src_sig;
                std::vector<uint8_t> cur_src_sig;
                FrameConfigKey prev_cfg_key{};
                FrameConfigKey sampled_cfg{};
                double sampled_capture=0;
                float sampled_white=0;
                hexen::SlowCapture source_rate;
                bool previous_redraw=false;
                double staged_source=0;
                int identical_streak = 0;
                int last_sync_out_gidx = -1;

                hexen::DeliveryWindow rates;
                hexen::SyncWork sync_work;
                auto publish_rates=[&]() {
                    st.live_fps.store(rates.fps,std::memory_order_relaxed);
                    st.live_fresh_hz.store(rates.fresh_hz,std::memory_order_relaxed);
                    st.live_suppressed_pct.store(rates.rejected_pct,std::memory_order_relaxed);
                };
                double last_log_ms = now_ms();
                uint64_t log_frames = 0;
                double sum_pack = 0, sum_qnn = 0, sum_dec = 0, sum_comp = 0, sum_pres = 0, sum_tot = 0;

                auto reset_stats=[&](double now) {
                    rates={};
                    sync_work={};
                    st.live_sync_gop.store(0,std::memory_order_relaxed);
                    publish_rates();
                    st.live_npu_hz.store(0,std::memory_order_relaxed);
                    last_npu_hz_ms=last_log_ms=now;
                    last_pub_effects=pipe.published_effects_atomic.load(std::memory_order_relaxed);
                    log_frames=0;
                    sum_pack=sum_qnn=sum_dec=sum_comp=sum_pres=sum_tot=0.;
                };

                // A static desktop can stop delivering frames altogether.
                // Count capture timeouts, repeated frames, and CPU-only view
                // changes towards the same idle window, after async work drains.
                auto note_npu_idle = [&]() {
                    if (!st.relax_idle_power.load(std::memory_order_relaxed)) return;
                    const bool outstanding = pipe.started && pipe.has_pending_or_undisplayed();
                    if (!idle_timer.ready(now_ms(), outstanding) || model->hex.is_idle_power_relaxed()) return;
                    if (model->hex.set_idle_power_relaxed(true)) {
                        st.deadline_state.store(overlay_extras::DeadlineState::Idle, std::memory_order_relaxed);
                        st.idle_relax_transitions.fetch_add(1, std::memory_order_relaxed);
                    } else {
                        // An unavailable power interface must not turn parked
                        // bypass into a 1 ms retry loop.
                        idle_timer.reset();
                    }
                };

                auto decay_idle_fps_if_quiescent = [&]() {
                    note_npu_idle();
                    const double tnow = now_ms();
                    if ((tnow - last_present_wall_ms) >= 600.0 && st.live_fps.load(std::memory_order_relaxed) != 0.0) {
                        reset_stats(tnow);
                    }
                };

                auto maybe_warn_fse = [&](const char* reason) {
                    if (quiet_logs) return;
                    const double tnow = now_ms();
                    if ((tnow - last_fse_warn_ms) < 6000.0) return;
                    last_fse_warn_ms = tnow;
                    std::fprintf(stderr,
                                 "[overlay] %s. If the picture is missing, restart the game in borderless windowed mode.\n"
                                 "          Skyrim SE needs bFull Screen=0 and bBorderless=1. A timeout alone does not identify fullscreen mode.\n",
                                 reason);
                    std::fflush(stderr);
                };

                bool opaque_chain=false;
                auto ensure_swapchain_and_staging = [&](HWND ov_hwnd, int w, int h, bool want_hdr,
                                                        DXGI_FORMAT src_fmt, bool opaque, bool gpu_output) {
                    if (src_fmt == DXGI_FORMAT_UNKNOWN) src_fmt = DXGI_FORMAT_B8G8R8A8_UNORM;
                    const bool sc_mode_changed = !swapchain || (want_hdr != swapchain_want_hdr) ||
                                                 opaque!=opaque_chain;
                    const bool size_changed = (w != cur_w || h != cur_h);
#ifdef HEXEN_SCANOUT_LAB
                    if (scanout) {
                        if (size_changed || !want_hdr || src_fmt!=staging_fmt)
                            throw std::runtime_error("Scanout test changed size or format");
                        return;
                    }
#endif
                    // Changing the compositor can change staging requirements
                    // without changing the swap chain (e.g. A448 -> 320/384).
                    const bool need_host=!(opaque && gpu_output);
                    const bool stg_changed = (bool(staging)!=need_host) || size_changed ||
                                             staging_fmt!=src_fmt || opaque!=opaque_chain;
                    if (!sc_mode_changed && !size_changed && !stg_changed) return;
                    if (cur_w > 0 && size_changed) {
                        st.resize_events.fetch_add(1);
                    }
                    cur_w = w;
                    cur_h = h;
                    model->engine.configure(w, h);
                    last_sync_out_gidx = -1;

                    if (stg_changed) {
                        readbacks.invalidate();
                        staging.Reset();
                        has_valid_staging = false;
                        staging_fmt = src_fmt;
                    }

                    auto create_chain = [&](DXGI_FORMAT fmt, bool set_scrgb, UINT depth) -> bool {
                        ComPtr<IDXGISwapChain1> sc_try;
                        DXGI_SWAP_CHAIN_DESC1 scd{};
                        scd.Width = UINT(w);
                        scd.Height = UINT(h + 2);
                        scd.Format = fmt;
                        scd.SampleDesc.Count = 1;
                        scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
                        scd.BufferCount = 3;
                        scd.Scaling = DXGI_SCALING_STRETCH;
                        scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
                        scd.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
                        if (opaque) {
                            scd.Height=UINT(h);
                            scd.AlphaMode=DXGI_ALPHA_MODE_IGNORE;
                        }
                        if (depth) scd.Flags=DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
                        if (FAILED(factory->CreateSwapChainForComposition(presenter.Get(), &scd, nullptr, sc_try.GetAddressOf())) || !sc_try) {
                            return false;
                        }
                        if (set_scrgb) {
                            ComPtr<IDXGISwapChain3> sc3;
                            UINT cs_sup = 0;
                            if (FAILED(sc_try.As(&sc3)) || !sc3 ||
                                FAILED(sc3->CheckColorSpaceSupport(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709, &cs_sup)) ||
                                (cs_sup & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT) == 0 ||
                                FAILED(sc3->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709))) {
                                return false;
                            }
                        }
                        if (depth && !admission.attach(sc_try.Get(),depth)) return false;
                        swapchain = sc_try;
                        if (st.presentation_probe && sess_enabled) {
                            ++sess_tel.chain_epoch;
                            sc_try.As(&probe_media);
                            display_observer.start(probe_media,sess_tel.chain_epoch,sess_tel.display_samples);
                        }
                        return true;
                    };
                    auto create_comp_swapchain = [&](DXGI_FORMAT fmt, bool set_scrgb) {
                        if (readback.queue) {
                            if (create_chain(fmt,set_scrgb,UINT(std::abs(readback.queue)))) return true;
                            ++sess_tel.admission.fallback;
                        }
                        return create_chain(fmt,set_scrgb,0);
                    };

                    if (sc_mode_changed) {
                        midpoint_history.reset();
                        if (opaque || opaque_chain) {
                            if (st.dcomp_ready.exchange(false))
                                PostMessageW(st.overlay_hwnd,WM_OVERLAY_APPLY_STATE,0,0);
                            first_present_committed=false;
                            st.opaque_active=opaque;
                        }
                        if (dcomp_visual) dcomp_visual->SetContent(nullptr);
                        admission.reset();
                        display_observer.stop();
                        probe_media.Reset();
                        swapchain.Reset();
                        bool actual_hdr = false;
#ifdef HEXEN_SCANOUT_LAB
                        if (st.scanout) {
                            if (!want_hdr || src_fmt!=DXGI_FORMAT_R16G16B16A16_FLOAT)
                                throw std::runtime_error("Scanout test requires FP16 WGC");
                            scanout=std::make_unique<CompositionQueue>();
                            scanout->create(device.Get(),dcomp_dev.Get(),w,h,src_fmt,true,true,sess_tel.scanout_log);
                            actual_hdr=true;
                        } else
#endif
                        if (opaque) {
                            // Keep the normal waitable queue. If this driver cannot
                            // attach it, retry using the regular padded HDR path.
                            actual_hdr=create_chain(DXGI_FORMAT_R16G16B16A16_FLOAT,true,UINT(std::abs(readback.queue)));
                            if (!actual_hdr) {
                                opaque=false;
                                opaque_failed=true;
                                ++sess_tel.opaque_fallbacks;
                            }
                        }
                        if (!actual_hdr && want_hdr && create_comp_swapchain(DXGI_FORMAT_R16G16B16A16_FLOAT, true)) {
                            actual_hdr = true;
                        } else if (!actual_hdr) {
                            if (want_hdr && !quiet_logs) {
                                std::fprintf(stderr, "[overlay] HDR scRGB swapchain unavailable on adapter; falling back to BGRA8 SDR.\n");
                                std::fflush(stderr);
                            }
                            if (!create_comp_swapchain(DXGI_FORMAT_B8G8R8A8_UNORM, false)) {
                                throw std::runtime_error("CreateSwapChainForComposition failed");
                            }
                            actual_hdr = false;
                        }
                        if(sync_interpolate && !admission.event) {
                            waitable_supported=false;
                            st.allow_sync_midpoints=false;
                            st.sync_frame_gen=false;
                            st.set_toast("Frame gen off • no presentation slot",3500);
                        }
                        opaque_chain=opaque;
                        swapchain_is_hdr = actual_hdr;
                        swapchain_want_hdr = want_hdr;
                        st.live_hdr_active.store(actual_hdr, std::memory_order_relaxed);
                        if (!dcomp_target) {
                            hr_check(dcomp_dev->CreateTargetForHwnd(ov_hwnd, TRUE, dcomp_target.GetAddressOf()),
                                     "CreateTargetForHwnd");
                        }
                        if (!dcomp_visual) {
                            hr_check(dcomp_dev->CreateVisual(dcomp_visual.GetAddressOf()), "CreateVisual");
                            hr_check(dcomp_target->SetRoot(dcomp_visual.Get()), "SetRoot");
                        }
                        IUnknown* content=swapchain.Get();
#ifdef HEXEN_SCANOUT_LAB
                        if (scanout) content=scanout->content.Get();
#endif
                        hr_check(dcomp_visual->SetContent(content), "SetContent");
                        hr_check(dcomp_dev->Commit(), "DComp Commit");
                        if (!quiet_logs) {
                            std::fprintf(stderr, "[overlay] DirectComposition swapchain ready: %dx%d %s\n",
                                         w, h, actual_hdr ? "RGBA16F scRGB HDR (G10_NONE_P709)" : "BGRA8 SDR");
                            std::fflush(stderr);
                        }
                    } else if (size_changed) {
                        const DXGI_FORMAT sc_fmt = swapchain_is_hdr ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;
                        if (probe_media) display_observer.stop();
                        hr_check(swapchain->ResizeBuffers(3, UINT(w), UINT(opaque_chain?h:h+2), sc_fmt, admission.flags),
                                 "ResizeBuffers");
                        hr_check(dcomp_dev->Commit(), "DComp Commit resize");
                        if (probe_media)
                            display_observer.start(probe_media,++sess_tel.chain_epoch,sess_tel.display_samples);
                    }

                    // No full-image CPU transfer in opaque Hybrid. Allocate on
                    // fallback, including a failed attempt to create the chain.
                    if (opaque_chain && gpu_output) {
                        std::vector<uint8_t>().swap(dst_bgra);
                        return;
                    }
                    if (!staging) {
                        D3D11_TEXTURE2D_DESC sd{};
                        sd.Width = UINT(w);
                        sd.Height = UINT(h);
                        sd.MipLevels = 1;
                        sd.ArraySize = 1;
                        sd.Format = src_fmt;
                        sd.SampleDesc.Count = 1;
                        sd.Usage = D3D11_USAGE_STAGING;
                        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                        hr_check(device->CreateTexture2D(&sd, nullptr, staging.GetAddressOf()), "Create staging texture");
                    }
                    // Retain two transparent guard rows on the CPU. The full
                    // subresource upload reads only the actual buffer height.
                    const size_t bpp = swapchain_is_hdr ? 8u : 4u;
                    dst_bgra.assign(size_t(w) * size_t(h + 2) * bpp, 0);
                };

                while (!st.stop.load(std::memory_order_acquire)) {
                    auto* active_motion=st.refine_tiles.load()?motion.get():nullptr;
                    midpoint_history.network=active_motion;
                    pipe.alignment.motion=active_motion;
                    st.worker_loop_wakeups.fetch_add(1, std::memory_order_relaxed);
                    if (readback.stall!=wants_stall() || sync_interpolate!=wants_midpoints()) {
                        // Frame-latency flags are fixed at swap-chain creation.
                        // Rebind graphics on the owner thread, keeping QNN resident.
                        pipe.flush();
                        readbacks.invalidate();
                        if (st.dcomp_ready.exchange(false))
                            PostMessageW(st.overlay_hwnd,WM_OVERLAY_APPLY_STATE,0,0);
                        break;
                    }
                    // Live hot-swap across Model Families (Preset B <-> Preset A <-> User Bundles <-> Student V8)
                    const int want_fam = st.active_family_idx.load(std::memory_order_acquire);
                    if (want_fam != loaded_family_idx && want_fam >= 0 && want_fam < int(st.families.size())) {
                        pipe.shutdown();
                        const bool changed = switch_worker_model(st, model, loaded_family_idx, want_fam, cur_w, cur_h);
                        if (sess_enabled) model->hex.measured_graph_us = &st.graph_us;
                        st.live_zero_copy_ion.store(model->hex.zero_copy_ion_active, std::memory_order_relaxed);
                        update_fallback_gop(model->hex, model->engine);
                        auto_gov.reset();
                        elastic_ctrl.reset();
                        idle_timer.reset();
                        st.deadline_state.store(overlay_extras::DeadlineState::Burst, std::memory_order_relaxed);
                        if (changed) log_hex_ready(model->hex, model->engine);
                        reset_stats(now_ms());
                        prev_src_sig.clear();
                        identical_streak = 0;
                        last_sync_out_gidx = -1;
                        if (st.panel_ptr) st.panel_ptr->repaint();
                    }

                    auto& hex = model->hex;
                    auto& engine = model->engine;

                    // Preview overrides never mutate the user's full-screen selection.
                    auto requested_preset=[&](bool preview) {
                        if(!hex.is_unified) return 0;
                        const auto& ladder=hex.unified_presets;
                        const int selected=std::clamp(st.live_preset(),0,int(ladder.size())-1);
                        return preview ? unified_panel::lens_preset(ladder,selected) : selected;
                    };
                    auto requested_passes=[&](bool preview) {
                        if(preview) return hex.is_unified ? 1 : 2; // unified pairs already run both passes
                        return std::clamp(st.passes.load(std::memory_order_relaxed),1,4);
                    };
                    const bool was_calibrated=st.calibrated_idx.load()>=0;
                    if (model->governor.loaded() || was_calibrated)
                        model->select_calibration(st,cur_w,cur_h,threads);
                    if (was_calibrated!=(st.calibrated_idx.load()>=0)) auto_gov.reset();

                    // A paused capture may never deliver another frame. Release
                    // duty as soon as the user suspends or retargets the guard.
                    if (hex.deadline_preset >= 0 &&
                        (!st.sync_mode.load(std::memory_order_relaxed) ||
                         st.deadline_hz.load(std::memory_order_relaxed) != hex.deadline_rate ||
                         // The deadline tracks the dispatched grid. Compare UI
                         // changes against the previous request, not that grid.
                         requested_preset(!st.enabled.load()) != prev_cfg_key.preset ||
                         !st.live_focus().same_geometry(prev_cfg_key.foveation))) {
                        hex.select_deadline_preset(-1, 0);
                        st.deadline_state.store(overlay_extras::DeadlineState::Burst, std::memory_order_relaxed);
                    }

                    if (sess_enabled && st.session_seconds > 0 &&
                        sess_tel.elapsed_s() >= double(st.session_seconds)) {
                        st.stop.store(true, std::memory_order_release);
                        if (st.overlay_hwnd) PostMessageW(st.overlay_hwnd, WM_CLOSE, 0, 0);
                        break;
                    }

                    const bool active = st.needs_frames() &&
                                        st.should_capture.load(std::memory_order_acquire);
                    if (!active) {
                        st.hybrid_active=false;
                        st.opaque_active=false;
                        if (was_active) {
                            gpu.reset();
                            readbacks.invalidate();
                            st.lens_feed.invalidate();
                            st.dcomp_ready.store(false);
                            attached_gen = 0;
                        }
                        if (pipe.started && !pipe.is_paused()) {
                            pipe.flush();
                        }
                        prev_src_sig.clear();
                        identical_streak = 0;
                        last_sync_out_gidx = -1;
                        if (was_active) {
                            reset_stats(now_ms());
                            engine.reset_temporal();
                            was_active = false;
                        }
                        note_npu_idle();
                        // Passive Bypass frame-pacing measurement when --session-log is active:
                        // reads only WGC SystemRelativeTime (0 GPU copy, 0 Map, 0 NPU, 0 Present, overlay hidden).
                        if (sess_enabled) {
                            if (st.test_synth_capture_active.load(std::memory_order_acquire)) {
                                Sleep(16);
                                sess_tel.record_wgc_timestamps({now_ms()});
                                continue;
                            }
                            if (!wgc.pool) {
                                HWND tgt_hwnd = nullptr;
                                HMONITOR tgt_mon = nullptr;
                                const bool mon_mode = st.monitor_mode.load(std::memory_order_acquire);
                                {
                                    std::lock_guard<std::mutex> g(st.lock);
                                    tgt_hwnd = st.target_hwnd;
                                    tgt_mon = st.target_monitor;
                                }
                                try {
                                    if (mon_mode && tgt_mon) {
                                        wgc.start_target(nullptr, tgt_mon);
                                        last_known_w = wgc.pool_size.Width;
                                        last_known_h = wgc.pool_size.Height;
                                    } else if (tgt_hwnd && IsWindow(tgt_hwnd)) {
                                        wgc.start_target(tgt_hwnd, nullptr);
                                        last_known_w = wgc.pool_size.Width;
                                        last_known_h = wgc.pool_size.Height;
                                    }
                                } catch (...) {
                                    wgc.stop();
                                }
                            }
                            if (wgc.signal && wgc.pool) {
                                WaitForSingleObject(wgc.signal->handle, 25);
                                size_t dummy_drop = 0;
                                std::vector<double> rel_ts;
                                auto stale = wgc.drain_latest(dummy_drop, &rel_ts);
                                sess_tel.record_wgc_timestamps(rel_ts);
                                close_winrt(stale);
                            } else {
                                Sleep(15);
                            }
                            dxgi_dup.release_frame();
                            continue;
                        }
                        // Candidate 4 (--park-bypass): with session logging off, stop inactive capture and
                        // park on condition variable until enable, target change, family change, or shutdown.
                        if (st.park_bypass.load(std::memory_order_relaxed)) {
                            if (wgc.pool || dxgi_dup.dup) {
                                wgc.stop();
                                dxgi_dup.stop();
                                active_is_dxgi = false;
                                wgc_monitor_fallback = false;
                                st.wgc_using_monitor_fallback.store(false, std::memory_order_relaxed);
                                wgc_received_frame = false;
                                attached_gen = 0; // force fresh capture re-attach on resume (zero stale pre-bypass frames!)
                            }
                            const uint64_t parked_gen = st.target_generation.load(std::memory_order_acquire);
                            auto wake_pred = [&]() {
                                return st.stop.load(std::memory_order_acquire) ||
                                       (st.needs_frames() &&
                                        st.should_capture.load(std::memory_order_acquire)) ||
                                       (st.target_generation.load(std::memory_order_acquire) != parked_gen) ||
                                       (st.active_family_idx.load(std::memory_order_acquire) != loaded_family_idx);
                            };
                            std::unique_lock<std::mutex> lk(st.bypass_mu);
                            st.worker_bypass_waits.fetch_add(1, std::memory_order_relaxed);
                            if (st.relax_idle_power.load(std::memory_order_relaxed) && !hex.is_idle_power_relaxed()) {
                                const double rem_ms = std::max(1.0, idle_timer.remaining_ms(now_ms()));
                                st.bypass_cv.wait_for(lk, std::chrono::milliseconds(int64_t(std::ceil(rem_ms))), wake_pred);
                            } else {
                                st.bypass_cv.wait(lk, wake_pred);
                            }
                            continue;
                        }
                        size_t dummy_drop = 0;
                        if (wgc.pool) {
                            auto stale = wgc.drain_latest(dummy_drop);
                            close_winrt(stale);
                        }
                        dxgi_dup.release_frame();
                        Sleep(15);
                        continue;
                    }
                    was_active = true;

                    const bool using_test_synth = st.test_synth_capture_active.load(std::memory_order_acquire);
                    const uint8_t* synth_src_ptr = nullptr;
                    int synth_w = 0, synth_h = 0;
                    if (using_test_synth) {
                        Sleep(8);
                        std::lock_guard<std::mutex> sg(st.test_synth_mu);
                        synth_src_ptr = st.test_synth_bgra;
                        synth_w = st.test_synth_w;
                        synth_h = st.test_synth_h;
                        if (!synth_src_ptr || synth_w < 16 || synth_h < 16) continue;
                        if (!st.needs_frames() || !st.should_capture.load(std::memory_order_acquire)) continue;
                    }

                    // Re-attach capture whenever target HWND / Monitor / capture_mode changes
                    const uint64_t gen = st.target_generation.load(std::memory_order_acquire);
                    const int want_cap_mode = st.capture_mode.load(std::memory_order_acquire);
                    auto retry_attach = [&](const char* message) {
                        if (st.dcomp_ready.exchange(false)) PostMessageW(st.overlay_hwnd, WM_OVERLAY_APPLY_STATE, 0, 0);
                        wgc.stop();
                        dxgi_dup.stop();
                        attached_gen = 0;
                        attached_cap_mode = -1;
                        st.capture_error(message);
                        const bool denied = std::strstr(message, "0x80070005") != nullptr;
                        st.capture_denied.store(denied);
                        if (!quiet_logs && failed_attempts == 0) {
                            std::fprintf(stderr, "[overlay] Waiting to attach capture: %s\n", message);
                            if (denied) std::fprintf(stderr, restricted_desktop_session()
                                ? "[overlay] AppContainer session. Launch HexEn.ps1 from PowerShell on the game desktop.\n"
                                : "[overlay] Use the unlocked game desktop and allow Windows screen capture.\n");
                        }
                        failed_attempts = std::min(5u, failed_attempts + 1);
                        std::unique_lock<std::mutex> lk(st.bypass_mu);
                        st.bypass_cv.wait_for(lk, std::chrono::milliseconds(50u << failed_attempts), [&] {
                            return st.stop.load() || gen != st.target_generation.load() || !st.should_capture.load();
                        });
                    };
                    const int policy=st.wgc_policy.load();
                    const bool fast_window=hexen::fast_capture(policy,st.sync_mode.load(),
                        st.monitor_mode.load(),want_cap_mode==int(CaptureBackend::Dxgi));
                    const auto cur_hdr_mode = static_cast<hexen_hdr::HdrMode>(
                        std::clamp(st.hdr_mode.load(std::memory_order_relaxed), 0, 2));
                    const bool want_hdr = !using_test_synth &&
                        ((cur_hdr_mode == hexen_hdr::HdrMode::On) ||
                         (cur_hdr_mode == hexen_hdr::HdrMode::Auto && st.os_hdr_enabled.load(std::memory_order_relaxed)));
                    if (!using_test_synth && (gen != attached_gen || want_cap_mode != attached_cap_mode ||
                                              fast_window!=wgc.fast_interval || want_hdr != attached_want_hdr)) {
                        reset_stats(now_ms());
                        wgc.fast_interval=fast_window;
                        st.wgc_interval.store(-1);
                        if (st.dcomp_ready.exchange(false)) PostMessageW(st.overlay_hwnd, WM_OVERLAY_APPLY_STATE, 0, 0);
                        has_valid_staging = has_latched_staging = first_present_committed = false;
                        readbacks.invalidate();
                        st.lens_feed.invalidate();
                        st.first_frame_ms.store(-1);
                        st.last_frame_at.store(0);
                        st.last_present_at.store(0);
                        st.capture_started_ms.store(now_ms());
                        pipe.flush();
                        wgc.stop();
                        dxgi_dup.stop();
                        active_is_dxgi = false;
                        wgc_monitor_fallback = false;
                        st.wgc_using_monitor_fallback.store(false, std::memory_order_relaxed);
                        wgc_received_frame = false;
                        HWND tgt_hwnd = nullptr;
                        HMONITOR tgt_mon = nullptr;
                        const bool mon_mode = st.monitor_mode.load(std::memory_order_acquire);
                        {
                            std::lock_guard<std::mutex> g(st.lock);
                            tgt_hwnd = st.target_hwnd;
                            tgt_mon = st.target_monitor;
                        }
                        HMONITOR resolved_mon = mon_mode ? tgt_mon
                            : (tgt_hwnd && IsWindow(tgt_hwnd) ? MonitorFromWindow(tgt_hwnd, MONITOR_DEFAULTTONEAREST) : nullptr);
                        if (!resolved_mon) resolved_mon = get_monitor_by_index(0);

                        if (!mon_mode && (!tgt_hwnd || !IsWindow(tgt_hwnd))) {
                            Sleep(20);
                            continue;
                        }
                        auto monitor_wgc = [&] {
                            MONITORINFO mi{sizeof(mi)};
                            if (!resolved_mon || !GetMonitorInfoW(resolved_mon,&mi))
                                throw std::runtime_error("Monitor WGC: target display unavailable");
                            wgc.start_target(nullptr, resolved_mon, false, want_hdr);
                            mon_desktop_rect = mi.rcMonitor;
                            wgc_monitor_fallback = !mon_mode;
                            st.wgc_using_monitor_fallback.store(!mon_mode);
                        };
                        const CaptureBackend backend = CaptureBackend(want_cap_mode);
                        try {
                            if (backend == CaptureBackend::Dxgi) {
                                dxgi_dup.start_for_monitor(device.Get(), resolved_mon, want_hdr);
                                active_is_dxgi = true;
                                mon_desktop_rect = dxgi_dup.desktop_rect;
                                if (!quiet_logs) {
                                    std::fprintf(stderr, "[overlay] Capture attached: DXGI Desktop Duplication (%dx%d%s)\n",
                                                 dxgi_dup.width, dxgi_dup.height, want_hdr ? ", HDR" : "");
                                    std::fflush(stderr);
                                }
                            } else if (mon_mode) {
                                monitor_wgc();
                            } else {
                                try {
                                    try {
                                        wgc.start_target(tgt_hwnd, nullptr, false, want_hdr);
                                    } catch (const std::exception&) {
                                        if (!fast_window || wgc.initial_interval==wgc.actual_interval) throw;
                                        // Retry the same window at system timing before considering monitor capture.
                                        wgc.start_target(tgt_hwnd, nullptr, true, want_hdr);
                                    }
                                    st.wgc_interval.store(wgc.actual_interval);
                                } catch (const std::exception& e) {
                                    if (backend != CaptureBackend::Auto) throw;
                                    st.capture_error(e.what());
                                    monitor_wgc();
                                }
                            }
                            {
                                MONITORINFOEXW mi{};
                                mi.cbSize = sizeof(mi);
                                GetMonitorInfoW(resolved_mon, &mi);
                                std::lock_guard<std::mutex> g(st.sample_lock);
                                st.capture_display = utf8_from_wide(mi.szDevice);
                                st.capture_route = active_is_dxgi ? "DXGI" : wgc_monitor_fallback ? "Monitor WGC crop"
                                    : mon_mode ? "Monitor WGC" : "Window WGC";
                            }
                            attached_gen = gen;
                            attached_cap_mode = want_cap_mode;
                            attached_want_hdr = want_hdr;
                            st.capture_denied.store(false, std::memory_order_relaxed);
                            last_frame_ms = now_ms();
                            prev_src_sig.clear();
                            identical_streak = 0;
                            last_sync_out_gidx = -1;
                            engine.reset_temporal();
                        } catch (const std::exception& ex) {
                            retry_attach(ex.what());
                            continue;
                        }
                    }

                    // Requires pipe.mu. One offer per distinct, completed grid pair.
                    auto offer_hybrid=[&](float temporal) {
                        pipe.pause_req=false;
                        pipe.pending_proxy=gpu->first;
                        pipe.pending_proxy2=gpu->second;
                        pipe.pending_preset=gpu->preset;
                        pipe.stamp_pending(gpu->last,gpu->last,st.pair_policy);
                        pipe.pending_capture_lead_ms=gpu->lead;
                        pipe.temporal_val=temporal;
                        ++pipe.pending_seq;
                        ++sess_tel.hybrid.offers;
                        gpu->offered=true;
                    };
                    // Wait before draining the capture pool. This keeps the freshest
                    // available surface and never pins a game image during the wait.
                    auto acquire_present=[&](bool before_upload) {
                        auto& budget=readbacks.refresh_budget;
                        const double begin=budget.check_admission ? now_ms() : 0;
                        const int budget_ms=!active_is_dxgi && !st.sync_mode.load() && readbacks.enabled() ?
                            readback.early_wait_ms(st.admission_budget) : 0;
                        // If the queue is occupied, allow capture, the existing
                        // async producer and CPU composition to run immediately.
                        // Do not add a producer wait or touch the swapchain early.
                        admission.acquire(sess_enabled,sess_tel.start_ms,before_upload,budget.check_admission,
                                          budget_ms,nullptr,st.overlap_inference && readback.stall);
                        if (budget.check_admission) {
                            const double end=now_ms();
                            if (sess_enabled && !sess_tel.readbacks.redraw_trace.empty() &&
                                sess_tel.readbacks.redraw_trace.size()==sess_tel.readbacks.refreshes)
                                sess_tel.readbacks.redraw_trace.back().next_admission=end-begin;
                            if (budget.admitted(end,end-begin)) ++sess_tel.readbacks.refresh_backoffs;
                        }
                    };
                    // After a stall redraw the next capture is already on the GPU.
                    // Drain that copy before waiting for a slot to upload its output.
                    // With Sync generation, two queued flips can cover the next
                    // inference. Reserve the slot only once there is something to upload.
                    const bool defer=sync_interpolate || (readback.stall &&
                        readbacks.refresh_budget.defer(readbacks.pending(),st.sync_mode.load()));
#ifdef HEXEN_SCANOUT_LAB
                    // Wait before capture. A late buffer must never hold a WGC surface.
                    if (scanout && !scanout_back && scanout->acquire(50,scanout_back,scanout_view)!=WAIT_OBJECT_0)
                        throw std::runtime_error("Scanout admission timeout");
#endif
                    if (readback.queue>0 && admission.event && !using_test_synth && st.enabled.load() && !defer) {
                        acquire_present(gpu!=nullptr);
                        if (gen!=st.target_generation.load() || !st.needs_frames() || !st.should_capture.load()) continue;
                    }
                    ComPtr<Capture::IDirect3D11CaptureFrame> frame;
                    ComPtr<ID3D11Texture2D> src_tex;
                    int content_w = 0, content_h = 0;
                    bool capture_is_monitor_space = false;
                    const bool latch_still_mode = st.selftest_latch_still_frame.load(std::memory_order_acquire);
                    const bool async_readback = readbacks.enabled() && !using_test_synth &&
                        !st.sync_mode.load() && !st.record_samples.load() && !latch_still_mode;
                    if (!async_readback) readbacks.invalidate();
                    HANDLE completion = async_readback ? readbacks.oldest_event() : nullptr;
                    bool readback_wake = false;
                    bool handoff=false;
                    double callback_at=0;
                    double gate_wait=0;
                    bool refresh_during_copy=false;
                    double redraw_slot_wait=0;
                    bool late_redraw=false;
                    if (!latch_still_mode) has_latched_staging = false;
                    bool use_latched_staging_only = false;
                    bool gap_refresh=false;
                    double captured_source_ms = 0.0;
                    SessionTelemetry::Stages stage;
                    double wait_begin=0, wait_end=0, copy_at=0, mapped_at=0, present_at=0;
                    auto check_static_view_dirty = [&]() -> bool {
                        if (!has_valid_staging || !staging || cur_w < 16 || cur_h < 16 || !first_present_committed) return false;
                        const bool lens_only=!st.enabled.load();
                        if(lens_only!=prev_cfg_key.lens_only || st.lens_feed.wanted.load()!=prev_cfg_key.lens_open ||
                           (st.lens_feed.wanted.load() && !st.lens_feed.available.load()) ||
                           (!lens_only && !st.dcomp_ready.load())) return true;
                        const int sm_now = lens_only ? 0 : st.split_mode.load(std::memory_order_relaxed);
                        const int xm_now = lens_only ? 0 : st.xray_mode.load(std::memory_order_relaxed);
                        const bool hg_now = st.hud_guard.load(std::memory_order_relaxed);
                        const int pr_now=requested_preset(lens_only);
                        const bool sync_cur = st.sync_mode.load(std::memory_order_relaxed);
                        const int passes_cur=requested_passes(lens_only);
                        if (prev_src_sig.empty() ||
                            st.snapshot_requested.load(std::memory_order_relaxed) ||
                            neural::command[hex.unified_preset_tag=="preset-a"?0:1].load()!=prev_cfg_key.history_command ||
                            pr_now != prev_cfg_key.preset ||
                            loaded_family_idx != prev_cfg_key.family ||
                            sync_cur != prev_cfg_key.sync ||
                            passes_cur != prev_cfg_key.passes ||
                            sm_now != prev_cfg_key.split_mode ||
                            xm_now != prev_cfg_key.xray_mode ||
                            hg_now != prev_cfg_key.hud_guard ||
                            !(st.image.load() == prev_cfg_key.image) ||
                            !(st.live_focus() == prev_cfg_key.foveation) ||
                            (!sync_cur && st.local_motion.load() != prev_cfg_key.local_motion) ||
                            (!sync_cur && st.surface_lock.load(std::memory_order_relaxed) != prev_cfg_key.surface_lock) ||
                            st.white_point_mode.load(std::memory_order_relaxed) != prev_cfg_key.wp_mode ||
                            (st.white_point_mode.load(std::memory_order_relaxed) == 2 &&
                             st.white_point_pct.load(std::memory_order_relaxed) != prev_cfg_key.wp_pct) ||
                            swapchain_is_hdr != prev_cfg_key.hdr_active ||
                            (swapchain_is_hdr &&
                             (st.hdr_white_nits_override > 0.0f
                                ? int(std::lround(st.hdr_white_nits_override))
                                : st.os_sdr_white_nits.load(std::memory_order_relaxed)) != prev_cfg_key.hdr_white_nits) ||
                            (!lens_only && (st.strength_pct.load(std::memory_order_relaxed) != prev_cfg_key.strength ||
                                            st.boost_idx.load(std::memory_order_relaxed) != prev_cfg_key.boost_idx)) ||
                            st.native_mode.load(std::memory_order_relaxed) != prev_cfg_key.native) {
                            return true;
                        }
                        if (!sync_cur && pipe.started && pipe.has_pending_or_undisplayed()) {
                            return true;
                        }
                        if (sm_now >= 4) {
                            POINT cp{};
                            if (GetCursorPos(&cp) &&
                                (std::abs(int(cp.x) - last_cursor_scr_x) >= 2 ||
                                 (sm_now == 5 && std::abs(int(cp.y) - last_cursor_scr_y) >= 2))) {
                                return true;
                            }
                        }
                        return false;
                    };

                    if (using_test_synth) {
                        // Direct test-only capture injection when running bypass_lifecycle on DWM-occluded exebox desktop
                    } else if (active_is_dxgi) {
                        const int dx_wait_ms = (st.split_mode.load(std::memory_order_relaxed) >= 4) ? 16 : 40;
                        if (sess_enabled) wait_begin=now_ms();
                        // Desktop Duplication has no waitable frame handle. Probe once for
                        // a newer frame, then sleep on completion instead of polling.
                        const int rc = completion && readbacks.full() ? 0 :
                            dxgi_dup.acquire(src_tex, completion ? 0 : dx_wait_ms, sess_enabled ? &captured_source_ms : nullptr);
                        if (sess_enabled) wait_end=now_ms();
                        if (rc == 1 && captured_source_ms > 0) sess_tel.record_wgc_timestamps({captured_source_ms});
                        if (rc == 0 && completion) {
                            if (WaitForSingleObject(completion,dx_wait_ms)==WAIT_FAILED) readbacks.disable();
                            readback_wake=true;
                        } else if (rc == 0) {
                            if (check_static_view_dirty()) {
                                use_latched_staging_only = true;
                            } else {
                                decay_idle_fps_if_quiescent();
                                if (is_exclusive_fullscreen_active() && (now_ms() - last_frame_ms) >= 1500.0) {
                                    maybe_warn_fse("DXGI timeout");
                                }
                                continue;
                            }
                        }
                        if (!use_latched_staging_only && !readback_wake) {
                            if (rc < 0) {
                                throw std::runtime_error("DesktopDup AcquireNextFrame lost (display mode/fullscreen change)");
                            }
                            if (!st.needs_frames() || !st.should_capture.load(std::memory_order_acquire)) {
                                dxgi_dup.release_frame();
                                continue;
                            }
                            content_w = dxgi_dup.width;
                            content_h = dxgi_dup.height;
                            capture_is_monitor_space = true;
                        }
                    } else {
                        if (!wgc.signal) {
                            retry_attach("WGC: missing frame signal");
                            continue;
                        }
                        const DWORD wgc_wait_ms = (latch_still_mode || st.split_mode.load(std::memory_order_relaxed) >= 4) ? 16u : 40u;
                        const bool elastic_live_wait = st.elastic_sync.load(std::memory_order_relaxed) &&
                            (st.force_elastic_sync || (!st.record_samples.load(std::memory_order_relaxed) && !using_test_synth));
                        const bool want_event_refresh =
                            elastic_live_wait && pipe.ready_event && pipe.started && hex.is_unified &&
                            !st.sync_mode.load(std::memory_order_relaxed) && !st.legacy_async_copy.load(std::memory_order_relaxed) &&
                            !latch_still_mode && !prev_src_sig.empty() && first_present_committed &&
                            has_valid_staging && staging && wgc_wait_ms == 40u &&
                            pipe.has_pending_or_undisplayed() &&
                            thermal_gov.state == overlay_extras::ThermalState::Cool &&
                            (!last_aligned_accept || last_aligned_weight < 0.85f || elastic_ctrl.source_period_ms() >= 22.0);
                        int gap=0;
                        if (!want_event_refresh && st.early_refresh && pipe.started && hex.is_unified && !st.sync_mode.load() &&
                            !st.record_samples.load() && !st.legacy_async_copy.load() && !latch_still_mode &&
                            !prev_src_sig.empty() && first_present_committed && has_valid_staging && staging &&
                            wgc_wait_ms==40 && pipe.has_pending_or_undisplayed())
                            gap=source_rate.remaining(now_ms());
                        if (sess_enabled) wait_begin=now_ms();
                        DWORD wait = WAIT_TIMEOUT;
                        if (completion) {
                            // Leave the auto-reset capture signal untouched when full.
                            // A completion alone must also drain the final static frame.
                            const bool full=readbacks.full();
                            const int base_stall_delay=st.adaptive_stall
                                ? hexen::RefreshBudget::adaptive_delay_ms(readback.delay,elastic_ctrl.source_period_ms())
                                : readback.delay;
                            const int redraw_delay=readbacks.refresh_budget.delay_for(base_stall_delay,st.balance_tail);
                            const bool cooling=readback.budget && !readbacks.refresh_budget.eligible(now_ms());
                            double rescue=0;
                            if (cooling && readback.stall && readbacks.limited()) {
                                if (st.gate_hybrid)
                                    rescue=readbacks.refresh_budget.hybrid_at(last_present_wall_ms,readbacks.pending_since(),base_stall_delay);
                                else if (st.catchup_redraw)
                                    rescue=readbacks.refresh_budget.catchup_at(last_present_wall_ms,readbacks.pending_since(),base_stall_delay);
                                else if (st.gate_rescue || st.redraw_only)
                                    rescue=readbacks.refresh_budget.rescue_at(last_present_wall_ms,readbacks.pending_since(),base_stall_delay);
                            }
                            const bool listen=readback.refresh && pipe.started && pipe.ready_event &&
                                (!cooling || rescue>0 || (st.refresh_window && readback.stall &&
                                 readbacks.refresh_budget.opens_by(last_present_wall_ms,readbacks.pending_since(),base_stall_delay))) &&
                                hex.is_unified && !st.legacy_async_copy.load() && first_present_committed &&
                                st.enabled.load() && staging && has_valid_staging && !prev_src_sig.empty() &&
                                wgc_wait_ms==40 && pipe.has_pending_or_undisplayed();
                            HANDLE handles[]={wgc.signal->handle,completion,pipe.ready_event};
                            if (sess_enabled) {
                                sess_tel.saw_cooling|=cooling;
                                sess_tel.listened|=listen;
                                if (cooling) sess_tel.cooldown_ms=std::max(sess_tel.cooldown_ms,
                                    readbacks.refresh_budget.resume_ms-last_present_wall_ms);
                            }
                            const DWORD count=(full ? 1u : 2u)+(listen ? 1u : 0u);
                            DWORD copy_wait=wgc_wait_ms;
                            if (st.cooldown_wake && cooling && !listen && readback.stall && wgc_wait_ms==40 &&
                                pipe.started && pipe.ready_event && hex.is_unified && !st.legacy_async_copy.load() &&
                                first_present_committed && st.enabled.load() && staging && has_valid_staging &&
                                !prev_src_sig.empty()) {
                                const DWORD shorter=readbacks.refresh_budget.cooldown_wait(now_ms(),
                                    last_present_wall_ms,readbacks.pending_since(),redraw_delay,wgc_wait_ms);
                                // Avoid locking the publication queue on the ordinary fast path.
                                if (shorter<wgc_wait_ms && pipe.stage_ready(staged_source)) copy_wait=shorter;
                            }
                            wait=WaitForMultipleObjects(count,handles+(full ? 1 : 0),FALSE,copy_wait);
                            if (copy_wait<wgc_wait_ms && wait==WAIT_TIMEOUT) ++sess_tel.readbacks.cooldown_wakes;
                            if (listen && wait==WAIT_OBJECT_0+count-1 && pipe.stage_ready(staged_source)) {
                                // Coalesce an early NPU publication with a newer capture
                                // or GPU completion. Neither waits for the redraw timer.
                                int delay=readbacks.load.redraw_delay(redraw_delay,st.gate_load_extend);
                                if (st.power_redraw && full && readbacks.limited() &&
                                    hexen::RefreshBudget::power_limited(now_ms(),st.power_sample_ms.load(),
                                        st.live_soc_watts.load(),st.live_ac.load(),
                                        st.thermal_state.load()==int(overlay_extras::ThermalState::Hot))) {
                                    delay+=6;
                                    ++sess_tel.readbacks.power_deferrals;
                                }
                                if (redraw_delay>base_stall_delay) ++sess_tel.readbacks.shifted_timers;
                                const double t_eval=now_ms();
                                double left=rescue>0 ? rescue-t_eval :
                                    hexen::RefreshBudget::remaining(t_eval,last_present_wall_ms,
                                    readback.stall ? readbacks.pending_since() : 0.,delay);
                                if (st.adaptive_stall) {
                                    ++sess_tel.readbacks.adaptive_stall_evals;
                                    if (base_stall_delay>readback.delay) ++sess_tel.readbacks.adaptive_stall_extensions;
                                    if (sess_enabled && sess_tel.readbacks.adaptive_stall_delays.size()<90000) {
                                        sess_tel.readbacks.adaptive_stall_delays.push_back(double(delay));
                                    }
                                    if (rescue<=0 && left>0.) {
                                        double vb_period=0., vb_rem=0.;
                                        if (query_dcomp_vblank(vb_period,vb_rem)) {
                                            const double snapped=hexen::RefreshBudget::snap_remaining_to_vblank(
                                                left,t_eval-last_present_wall_ms,rolling_comp_ewma_ms,vb_period,vb_rem);
                                            if (snapped>left+0.5) ++sess_tel.readbacks.adaptive_vblank_snaps;
                                            left=snapped;
                                        }
                                    }
                                }
                                const DWORD until=left>0 ? DWORD(std::ceil(left)) : 0;
                                wait=WaitForMultipleObjects(count-1,handles+(full ? 1 : 0),FALSE,until);
                                if (delay>redraw_delay && until) {
                                    ++sess_tel.readbacks.heavy_extensions;
                                    if (wait==WAIT_OBJECT_0+(full ? 0u : 1u)) ++sess_tel.readbacks.heavy_completions;
                                }
                                // Only compete for a slot on the full single-copy path.
                                // When the copy wins, consume it normally without committing
                                // the retained correction or skipping the next admission.
                                if (wait==WAIT_TIMEOUT && st.prefer_copy && full && readbacks.pending()==1 &&
                                    admission.overlapping && !admission.recovering && gen==st.target_generation.load() &&
                                    st.enabled.load() && st.should_capture.load() && !st.sync_mode.load()) {
                                    const double begin=now_ms();
                                    if (admission.acquire(sess_enabled,sess_tel.start_ms,true,false,0,completion))
                                        wait=WAIT_OBJECT_0;
                                    else redraw_slot_wait=now_ms()-begin;
                                }
                                // Leave the correction queued if the newer image has
                                // arrived, including the race with claiming a slot.
                                // A claimed permit stays with the next actual Present.
                                if (wait==WAIT_TIMEOUT && st.fresh_first && full &&
                                    WaitForSingleObject(completion,0)==WAIT_OBJECT_0) wait=WAIT_OBJECT_0;
                                const bool blocked=wait==WAIT_TIMEOUT && (st.slot_redraw || st.fresh_first) &&
                                    full && !admission.try_redraw();
                                if (wait==WAIT_TIMEOUT && st.fresh_first && full &&
                                    WaitForSingleObject(completion,0)==WAIT_OBJECT_0) wait=WAIT_OBJECT_0;
                                if (blocked) {
                                    ++sess_tel.readbacks.redraws_deferred;
                                    // Do not spin on the already-signalled correction.
                                    // Preserve the normal bounded wake for target changes.
                                    wait=WaitForSingleObject(completion,wgc_wait_ms);
                                }
                                if (!blocked && wait==WAIT_TIMEOUT && gen==st.target_generation.load() &&
                                    st.enabled.load() && st.should_capture.load() && !st.sync_mode.load() &&
                                    (!cooling || readbacks.refresh_budget.eligible(now_ms())) &&
                                    pipe.stage_ready(staged_source)) {
                                    const bool draw=rescue<=0 || sess_tel.redraw_study.begin(
                                        now_ms(),last_present_wall_ms,readbacks.pending_since(),staged_source,st.gate_probe);
                                    if (draw) {
                                        if (cooling) ++sess_tel.readbacks.window_refreshes;
                                        late_redraw=rescue>0;
                                        refresh_during_copy=use_latched_staging_only=gap_refresh=true;
                                        wait=WAIT_OBJECT_0;
                                    }
                                }
                            }
                            readback_wake=!refresh_during_copy && (full || wait!=WAIT_OBJECT_0);
                            // When both events are ready, let the ordinary WGC
                            // path submit the next copy before mapping this one.
                            // Do not wait for a new frame or consume its signal
                            // on a timeout, a resize or an invalidated slot.
                            if (st.copy_handoff && readback_wake && full && wait==WAIT_OBJECT_0 &&
                                readback.stall && first_present_committed && wgc_wait_ms==40 &&
                                st.enabled.load() && !st.monitor_mode.load() && !wgc_monitor_fallback &&
                                gen==st.target_generation.load() && readbacks.can_handoff()) {
                                if (st.guard_handoff && !readbacks.allow_handoff(now_ms(),admission.admitted)) {
                                    ++sess_tel.readbacks.handoffs_held;
                                } else if (WaitForSingleObject(wgc.signal->handle,0)==WAIT_OBJECT_0) {
                                    handoff=true;
                                    readback_wake=false;
                                }
                            }
                            if (wait==WAIT_FAILED) readbacks.disable();
                        } else if (gpu && gpu->wake && gpu->wake_queue && pipe.started && hex.is_unified &&
                                   hexen::wants_gpu(st.output.load()) && st.enabled && !st.sync_mode && !st.record_samples &&
                                   gpu->generation==gen && gpu->family==loaded_family_idx &&
                                   requested_preset(false)==gpu->preset && !latch_still_mode) {
                            // Prefer a ready game image. At most one proxy wake per
                            // capture wait, with no extension of the original deadline.
                            const double until=now_ms()+wgc_wait_ms;
                            HANDLE handles[]={wgc.signal->handle,gpu->wake};
                            wait=WaitForMultipleObjects(2,handles,FALSE,wgc_wait_ms);
                            if (wait==WAIT_OBJECT_0+1) {
                                ++sess_tel.hybrid.early_wakes;
                                const auto& pair=hex.unified_presets[gpu->preset];
                                if (gen==st.target_generation.load() && st.should_capture && st.enabled &&
                                    !st.sync_mode && hexen::wants_gpu(st.output.load()) && !wgc.signal->closed.load() &&
                                    requested_preset(false)==gpu->preset &&
                                    gpu->poll(*engine.unified_engines[size_t(pair.pass1_idx)],
                                              *engine.unified_engines[size_t(pair.pass2_idx)],pool,st.active_rate(),pipe.next_expected_work_ms.load()) && !gpu->offered) {
                                    {
                                        std::lock_guard<std::mutex> lock(pipe.mu);
                                        if (pipe.err) std::rethrow_exception(pipe.err);
                                        offer_hybrid(st.temporal.load());
                                    }
                                    ++sess_tel.hybrid.early_offers;
                                    pipe.cv_in.notify_one();
                                }
                                wait=WaitForSingleObject(wgc.signal->handle,DWORD(std::max(0.,until-now_ms())));
                            }
                        } else if (want_event_refresh) {
                            HANDLE wait_handles[2] = {wgc.signal->handle, pipe.ready_event};
                            const DWORD mw = WaitForMultipleObjects(2, wait_handles, FALSE, wgc_wait_ms);
                            if (mw == WAIT_OBJECT_0 + 1) {
                                ++pipe.gap_checks;
                                if (pipe.stage_ready(staged_source)) {
                                    gap_refresh = true;
                                    use_latched_staging_only = true;
                                    wait = WAIT_TIMEOUT;
                                } else if (!wgc.signal->closed.load()) {
                                    wait = WaitForSingleObject(wgc.signal->handle, wgc_wait_ms);
                                }
                            } else {
                                wait = mw;
                            }
                        } else {
                            wait=WaitForSingleObject(wgc.signal->handle,gap ? DWORD(gap) : wgc_wait_ms);
                            if (wait==WAIT_TIMEOUT && gap) {
                                ++pipe.gap_checks;
                                gap_refresh=pipe.stage_ready(source_rate.last);
                                // Keep the original timeout if the check missed. Do not
                                // extend it by another 40 ms or spin on a busy producer.
                                if (!gap_refresh && !wgc.signal->closed.load())
                                    wait=WaitForSingleObject(wgc.signal->handle,wgc_wait_ms-DWORD(gap));
                            }
                        }
                        if (sess_enabled) wait_end=now_ms();
                        if (wgc.signal->closed.load()) {
                            retry_attach("WGC capture target closed");
                            continue;
                        }
                        if (wait == WAIT_TIMEOUT && !readback_wake) {
                            if (latch_still_mode && !has_latched_staging && has_valid_staging && staging && cur_w >= 16 && cur_h >= 16) {
                                has_latched_staging = true;
                                prev_src_sig.clear();
                                identical_streak = 0;
                            }
                            if ((latch_still_mode && has_latched_staging && staging && cur_w >= 16 && cur_h >= 16) ||
                                check_static_view_dirty()) {
                                use_latched_staging_only = true;
                            } else {
                                if (!wgc_received_frame && now_ms()-last_frame_ms >= 4000.) {
                                    retry_attach("WGC first frame timeout");
                                    continue;
                                }
                                // Note: In Monitor-WGC mode (or after WGC has already delivered frames), WAIT_TIMEOUT simply
                                // means the underlying screen/window is currently static — NEVER tear down WGC or switch to
                                // DXGI Desktop Duplication (which conflicts with full-screen WDA_EXCLUDEFROMCAPTURE overlays!).
                                // Only fall back from Window-WGC -> Monitor-WGC if CreateForWindow never delivered an initial frame.
                                const bool mon_mode = st.monitor_mode.load(std::memory_order_acquire);
                                if (CaptureBackend(st.capture_mode.load(std::memory_order_relaxed)) == CaptureBackend::Auto &&
                                    !mon_mode && !wgc_monitor_fallback && !wgc_received_frame &&
                                    (now_ms() - last_frame_ms) >= 1500.0) {
                                    if (is_exclusive_fullscreen_active()) {
                                        maybe_warn_fse("WGC stalled");
                                    }
                                    HWND tgt_hwnd = nullptr;
                                    {
                                        std::lock_guard<std::mutex> g(st.lock);
                                        tgt_hwnd = st.target_hwnd;
                                    }
                                    HMONITOR resolved_mon =
                                        (tgt_hwnd && IsWindow(tgt_hwnd) ? MonitorFromWindow(tgt_hwnd, MONITOR_DEFAULTTONEAREST) : get_monitor_by_index(0));
                                    try {
                                        MONITORINFO mi{sizeof(mi)};
                                        if (!resolved_mon || !GetMonitorInfoW(resolved_mon, &mi))
                                            throw std::runtime_error("WGC fallback: display unavailable");
                                        wgc.start_target(nullptr, resolved_mon, false, want_hdr);
                                        st.wgc_interval.store(-1);
                                        mon_desktop_rect = mi.rcMonitor;
                                        wgc_monitor_fallback = true;
                                        st.wgc_using_monitor_fallback.store(true);
                                        last_frame_ms = now_ms();
                                        std::lock_guard<std::mutex> g(st.sample_lock);
                                        st.capture_route = "Monitor WGC crop";
                                        st.last_attach_error = "Window WGC first frame timeout";
                                        st.capture_retries.fetch_add(1);
                                    } catch (const std::exception& ex) {
                                        // start_target stops the old session, so force an actual reattach.
                                        retry_attach(ex.what());
                                    }
                                }
                                decay_idle_fps_if_quiescent();
                                continue;
                            }
                        }
                        if (!use_latched_staging_only && !readback_wake) {
                            if (wait != WAIT_OBJECT_0) throw std::runtime_error("WGC frame wait failed");
                            if (st.gate_ms>0 && async_readback && readback.stall && !readbacks.pending() &&
                                (!st.gate_pressure || readbacks.limited()) && readbacks.allow_upload(st.gate_load) &&
                                first_present_committed && wgc_wait_ms==40 && st.enabled.load()) {
                                const double begin=now_ms();
                                // Try a single nonblocking upload check while the newer
                                // correction is outstanding. Never skip queue admission.
                                const bool release=st.gate_release && sess_tel.redraw_study.release_once(begin);
                                if (release) ++sess_tel.recovery_releases;
                                const DWORD cap=release ? 0 : DWORD(st.gate_ms);
                                const DWORD limit=st.gate_guard ? hexen::GateBudget::allowance(
                                    cap,readback.delay,begin-last_present_wall_ms) : cap;
                                if (limit<cap) ++sess_tel.readbacks.gate_clipped;
                                readbacks.upload_gate.wait(limit,sess_tel.readbacks,st.gate_backoff,st.gate_guard);
                                gate_wait=now_ms()-begin;
                                if (gen!=st.target_generation.load() || wgc.signal->closed.load() ||
                                    !st.needs_frames() || !st.should_capture.load()) continue;
                            }

                            size_t dropped = 0;
                            std::vector<double> rel_ts;
                            if (async_readback && st.readback_trace) readbacks.trace_acquire(ctx.Get());
                            frame = wgc.drain_latest(dropped, sess_enabled ? &rel_ts : nullptr,
                                                     sess_enabled ? &captured_source_ms : nullptr);
                            if (st.readback_trace) callback_at=wgc.signal->latest.load(std::memory_order_relaxed);
                            if (sess_enabled) {
                                sess_tel.record_wgc_timestamps(rel_ts);
                                sess_tel.initial_interval=wgc.initial_interval;
                                sess_tel.capture_buffers=wgc.buffers;
                                sess_tel.actual_interval=wgc.actual_interval;
                                sess_tel.dropped_captures+=dropped;
                            }
                            if (!frame) continue;
                            if (!st.needs_frames() || !st.should_capture.load(std::memory_order_acquire)) {
                                close_winrt(frame);
                                continue;
                            }

                            ABI::Windows::Graphics::SizeInt32 content_sz{};
                            hr_check(frame->get_ContentSize(&content_sz), "get_ContentSize");
                            if (content_sz.Width != wgc.pool_size.Width || content_sz.Height != wgc.pool_size.Height) {
                                readbacks.invalidate();
                                wgc.recreate_if_resized(content_sz);
                                close_winrt(frame);
                                continue;
                            }

                            ComPtr<DirectX::Direct3D11::IDirect3DSurface> surf;
                            hr_check(frame->get_Surface(surf.GetAddressOf()), "get_Surface");
                            ComPtr<Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess> access;
                            hr_check(surf.As(&access), "IDirect3DDxgiInterfaceAccess");
                            hr_check(access->GetInterface(IID_PPV_ARGS(src_tex.GetAddressOf())), "GetInterface ID3D11Texture2D");
                            content_w = int(content_sz.Width);
                            content_h = int(content_sz.Height);
                            capture_is_monitor_space = st.monitor_mode.load(std::memory_order_acquire) || wgc_monitor_fallback;
                        }
                    }

                    HWND ov_hwnd = nullptr;
                    TargetRect tr{};
                    {
                        std::lock_guard<std::mutex> g(st.lock);
                        ov_hwnd = st.overlay_hwnd;
                        tr = st.rect;
                    }
                    if (!tr.valid || !ov_hwnd) {
                        close_winrt(frame);
                        dxgi_dup.release_frame();
                        continue;
                    }

                    int cw = cur_w;
                    int ch = cur_h;
                    double t_frame0 = now_ms();
                    double capture_lead = SessionTelemetry::capture_lead(captured_source_ms, t_frame0);
                    const bool eff_share_now = st.compute_effective_share_cpu();
                    st.effective_share_cpu.store(eff_share_now, std::memory_order_relaxed);
                    pool.set_share_cpu(eff_share_now);
                    const bool adaptive=hexen::adaptive_window(policy) && fast_window && !active_is_dxgi &&
                        !using_test_synth && !wgc_monitor_fallback && !latch_still_mode && !st.record_samples.load();
                    if (!readback_wake && !use_latched_staging_only && !using_test_synth && !active_is_dxgi && wgc.can_adjust &&
                        (adaptive || wgc.pacing.limited)) {
                        // Only use host arrival intervals. Source times can be ahead of the host clock.
                        const bool save=adaptive && hexen::conserve_power(policy,model->current_power(t_frame0));
                        const bool before=wgc.pacing.limited;
                        const bool limit=wgc.pacing.observe(t_frame0,save);
                        if (sess_enabled) {
                            if (before) ++sess_tel.pace_limited;
                            else ++sess_tel.pace_fast;
                        }
                        if (before!=limit) {
                            if (wgc.set_interval(limit ? 160000 : 10000)) {
                                if (sess_enabled) ++sess_tel.pace_changes;
                            } else {
                                // A driver may support setting the minimum only before StartCapture.
                                wgc.can_adjust=false;
                                if (sess_enabled) ++sess_tel.pace_failures;
                                if (wgc.actual_interval!=10000) wgc.set_interval(10000);
                            }
                            st.wgc_interval.store(wgc.actual_interval);
                            sess_tel.actual_interval=wgc.actual_interval;
                        }
                    }
                    if (!readback_wake && !use_latched_staging_only) {
                        elastic_ctrl.observe_capture(t_frame0);
                        st.elastic_source_period_ms.store(elastic_ctrl.source_period_ms(), std::memory_order_relaxed);
                    }
                    if (st.early_refresh && !readback_wake && !use_latched_staging_only) {
                        if (prev_src_sig.empty() || active_is_dxgi) source_rate={};
                        if (!active_is_dxgi) source_rate.capture(t_frame0);
                    }
                    D3D11_MAPPED_SUBRESOURCE mapped{};
                    const uint8_t* src_ptr = nullptr;
                    int src_pitch = 0;
                    bool gpu_frame=false;
                    if (using_test_synth) {
                        cw = synth_w;
                        ch = synth_h;
                        if (cw != cur_w || ch != cur_h) {
                            pipe.flush();
                            cur_w = cw;
                            cur_h = ch;
                            engine.configure(cw, ch);
                            dst_bgra.resize(size_t(ch) * size_t(cw) * 4);
                        }
                        last_known_w = cw;
                        last_known_h = ch;
                        last_frame_ms = now_ms();
                        src_ptr = synth_src_ptr;
                        src_pitch = cw * 4;
                    } else {
                        if (!use_latched_staging_only && !readback_wake) {
                            D3D11_TEXTURE2D_DESC td{};
                            src_tex->GetDesc(&td);

                            // Compute client crop strictly within captured surface bounds (supports per-window WGC AND monitor-space DXGI/WGC)
                            const int avail_w = std::min(int(td.Width), content_w);
                            const int avail_h = std::min(int(td.Height), content_h);
                            int raw_cx = tr.crop_x;
                            int raw_cy = tr.crop_y;
                            if (capture_is_monitor_space) {
                                if (st.monitor_mode.load(std::memory_order_acquire)) {
                                    raw_cx = 0;
                                    raw_cy = 0;
                                } else {
                                    raw_cx = tr.screen_x - mon_desktop_rect.left;
                                    raw_cy = tr.screen_y - mon_desktop_rect.top;
                                }
                            }
                            const int cx = std::clamp(raw_cx, 0, std::max(0, avail_w - 16));
                            const int cy = std::clamp(raw_cy, 0, std::max(0, avail_h - 16));
                            cw = std::clamp(tr.width, 16, std::max(16, avail_w - cx));
                            ch = std::clamp(tr.height, 16, std::max(16, avail_h - cy));

                            if (cw != cur_w || ch != cur_h || want_hdr != swapchain_want_hdr) pipe.flush();
                            const auto policy=st.output.load();
                            const bool hdr_window=!active_is_dxgi && !capture_is_monitor_space &&
                                !wgc_monitor_fallback && !st.monitor_mode && frame && want_hdr &&
                                td.Format==LiveHybrid::format;
                            const bool normal_output=st.enabled && (!st.sync_mode || sync_interpolate) && !st.split_present &&
                                !st.record_samples && !latch_still_mode && !st.legacy_async_copy;
                            DWORD affinity=0;
                            const bool excluded=hexen::wants_opaque(policy) && hdr_window && normal_output &&
                                GetWindowDisplayAffinity(ov_hwnd,&affinity) && affinity==WDA_EXCLUDEFROMCAPTURE;
                            auto configure_output=[&](bool gpu_output) {
                                bool exact=hexen::exact_window(policy,gpu_output,hdr_window,normal_output,
                                    !st.present_mailbox && readback.queue==2,excluded,opaque_failed);
                                if (swapchain && (exact!=opaque_chain ||
                                    (exact && gpu_output!=bool(gpu)))) {
                                    pipe.flush();
                                    prev_src_sig.clear();
                                    has_valid_staging=false;
                                }
                                ensure_swapchain_and_staging(ov_hwnd,cw,ch,want_hdr,td.Format,exact,gpu_output);
                            };
                            last_known_w = cw;
                            last_known_h = ch;
                            if (gen != st.target_generation.load()) {
                                close_winrt(frame);
                                dxgi_dup.release_frame();
                                continue;
                            }
                            wgc_received_frame = true;
                            failed_attempts = 0;
                            const double arrived = now_ms();
                            st.last_frame_at.store(arrived);
                            if (st.first_frame_ms.load() < 0)
                                st.first_frame_ms.store(arrived - st.capture_started_ms.load());

                            if (hexen::wants_gpu(policy) || gpu) {
                                const int index=requested_preset(false);
                                auto& hs=sess_tel.hybrid;
                                const auto focus=st.live_focus();
                                const char* unsupported=nullptr;
                                if (!hexen::wants_gpu(policy)) unsupported="disabled";
                                else if (!hex.is_unified || !hex.is_teacher || index<0 ||
                                    index>=int(hex.unified_presets.size()) ||
                                    hex.unified_presets[index].id!="2x_320_384")
                                    unsupported="requires unified 320 -> 384";
                                else if (hex.unified_presets[index].pass1_idx<0 ||
                                         hex.unified_presets[index].pass2_idx<0 ||
                                         engine.unified_engines.at(hex.unified_presets[index].pass1_idx)->grid_w()!=320 ||
                                         engine.unified_engines.at(hex.unified_presets[index].pass1_idx)->grid_h()!=192 ||
                                         engine.unified_engines.at(hex.unified_presets[index].pass2_idx)->grid_w()!=384 ||
                                         engine.unified_engines.at(hex.unified_presets[index].pass2_idx)->grid_h()!=224)
                                    unsupported="grid dimensions do not match";
                                else if (active_is_dxgi || capture_is_monitor_space || !frame || cw<384 || ch<224 ||
                                         !want_hdr || td.Format!=LiveHybrid::format)
                                    unsupported="requires FP16 HDR Window WGC";
                                else if (!st.enabled.load() || st.sync_mode.load() || requested_passes(false)!=1 ||
                                         !st.native_mode.load() || st.legacy_async_copy.load() ||
                                         st.split_present || st.calibrated_idx.load()>=0)
                                    unsupported="requires manual Native Async on one D3D11 device";
                                else if (focus.enabled || focus.preview || focus.outline ||
                                         st.split_mode.load() || st.xray_mode.load() || st.image.load().active() ||
                                         st.snapshot_requested.load() || st.capture_first_post_resume_bgra.load() ||
                                         st.record_samples.load() || latch_still_mode)
                                    unsupported="CPU-only view, controls or recording";
                                configure_output(!unsupported && !hybrid_failed);
                                if (!unsupported && !swapchain_is_hdr) unsupported="requires HDR presentation";
                                const float nits=st.hdr_white_nits_override>0 ? st.hdr_white_nits_override :
                                    float(st.os_sdr_white_nits.load());
                                const float scale=hexen_hdr::HdrSurfaceParams::from_nits(nits).sdr_white_scale;
                                if (!unsupported && !hybrid_failed) {
                                    if (!gpu || !gpu->matches(cw,ch,cx,cy,index,loaded_family_idx,gen,scale)) {
                                        pipe.flush();
                                        readbacks.invalidate();
                                        prev_src_sig.clear();
                                        has_valid_staging=false;
                                        try {
                                            if (!gpu) gpu=std::make_unique<LiveHybrid>(device.Get(),ctx.Get(),hs,
                                                st.hybrid_check,hexen::wants_opaque(policy) ? &warm_shaders : nullptr);
                                            gpu->configure(cw,ch,cx,cy,index,loaded_family_idx,gen,scale);
                                            if (st.hybrid_early) gpu->enable_wake();
                                            hs.reason.clear();
                                        } catch (const std::exception& ex) {
                                            hs.reason=ex.what();
                                            hybrid_failed=true;
                                            std::fprintf(stderr,"[hybrid] CPU fallback: %s\n",ex.what());
                                        }
                                    }
                                    gpu_frame=!hybrid_failed;
                                }
                                if (!gpu_frame) {
                                    if (opaque_chain && !staging) configure_output(false);
                                    if (!hybrid_failed && unsupported) hs.reason=unsupported;
                                    ++hs.fallback;
                                    if (gpu) {
                                        gpu.reset(); pipe.flush(); prev_src_sig.clear();
                                        has_valid_staging=false;
                                    }
                                }
                            } else configure_output(false);
                            st.opaque_active=opaque_chain;
                            st.hybrid_active=gpu_frame;
                            if (gpu_frame) {
                                if (sess_enabled) copy_at=now_ms();
                                const auto& pair=hex.unified_presets[gpu->preset];
                                gpu->poll(*engine.unified_engines[size_t(pair.pass1_idx)],
                                          *engine.unified_engines[size_t(pair.pass2_idx)],pool,st.active_rate(),pipe.next_expected_work_ms.load());
                                gpu->sample(src_tex.Get(),t_frame0,capture_lead);
                                staged_source=gpu->last;
                                mapped_at=last_frame_ms=now_ms();
                                stage.copy=copy_at?mapped_at-copy_at:0;
                                if (sess_enabled && sess_tel.requested_at.size()<90000)
                                    sess_tel.requested_at.emplace(t_frame0,t_frame0);
                            } else if (!latch_still_mode || !has_latched_staging) {
                                const D3D11_BOX box{UINT(cx), UINT(cy), 0, UINT(cx + cw), UINT(cy + ch), 1};
                                if (sess_enabled) copy_at=now_ms();
                                if (async_readback) {
                                    hexen::ReadbackStamp stamp{t_frame0,captured_source_ms,wait_end-wait_begin,
                                        t_frame0-wait_end,0,tr.screen_x,tr.screen_y,tr.width,tr.height,tr.crop_x,tr.crop_y};
                                    stamp.pre_wait=gate_wait;
                                    stamp.submit_start=copy_at;
                                    if (FAILED(readbacks.submit(device.Get(),ctx.Get(),src_tex.Get(),box,stamp,handoff)))
                                        readbacks.disable();
                                    else if (sess_enabled) readbacks.record_copy(now_ms()-copy_at);
                                }
                                if (!async_readback || !readbacks.enabled()) {
                                    staged_source=t_frame0;
                                    ctx->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, src_tex.Get(), 0, &box);
                                    has_valid_staging = true;
                                    if (latch_still_mode) {
                                        has_latched_staging = true;
                                        prev_src_sig.clear();
                                        identical_streak = 0;
                                    }
                                }
                            }
                            // WGC owns the source until the last GPU read is submitted.
                            // The direct path releases it before Present1.
                            if (!gpu_frame) close_winrt(frame);
                            dxgi_dup.release_frame();
                            if (!gpu_frame && async_readback && readbacks.enabled() && readbacks.trace.clock)
                                readbacks.observe_trace();
                        }

                        if (!gpu_frame) {
                            const double before_map=sess_enabled ? now_ms() : 0;
                            if (readback_wake && !readbacks.enabled()) continue;
                            const bool ring_map=async_readback && readbacks.enabled() && !use_latched_staging_only;
                            hexen::ReadbackStamp stamp;
                            if (ring_map) {
                                HRESULT hr=readbacks.take(ctx.Get(),staging,mapped,stamp);
                                if (hr!=S_OK) {
                                    if (FAILED(hr) || readbacks.overdue(now_ms())) readbacks.disable();
                                    continue;
                                }
                                if (gen!=st.target_generation.load() || !st.needs_frames() || !st.should_capture.load() ||
                                    stamp.x!=tr.screen_x || stamp.y!=tr.screen_y || stamp.w!=tr.width || stamp.h!=tr.height ||
                                    stamp.crop_x!=tr.crop_x || stamp.crop_y!=tr.crop_y) {
                                    ctx->Unmap(staging.Get(),0);
                                    has_valid_staging=false;
                                    continue;
                                }
                                has_valid_staging=true;
                                // Charge queue residence to this capture, including its correction age.
                                staged_source=t_frame0=stamp.arrival;
                                captured_source_ms=stamp.source;
                                capture_lead=SessionTelemetry::capture_lead(captured_source_ms,t_frame0);
                                wait_end=t_frame0-stamp.acquire;
                                wait_begin=wait_end-stamp.wait;
                                copy_at=t_frame0;
                                stage.copy=stamp.copy;
                                stage.pre_wait=stamp.pre_wait;
                            } else {
                                hr_check(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped), "Map staging");
                            }
                            last_frame_ms = mapped_at = now_ms();
                            if (ring_map && (sess_enabled || st.balance_tail))
                                readbacks.refresh_budget.mapped(t_frame0-stage.pre_wait,mapped_at,sess_tel.readbacks);
                            if (ring_map && sess_tel.redraw_study.start)
                                sess_tel.redraw_study.mapped(mapped_at,staged_source);
                            if (ring_map && readbacks.trace.clock) {
                                readbacks.trace.finish(sess_tel.readbacks,t_frame0,captured_source_ms,callback_at);
                                readbacks.trace_cpu(ctx.Get());
                            }
                            if (sess_enabled) {
                                stage.map=mapped_at-before_map;
                                if (!ring_map) stage.copy=copy_at ? before_map-copy_at : 0;
                                stage.readback=copy_at ? mapped_at-t_frame0 : 0;
                                stage.request_to_map=stage.readback+stage.pre_wait;
                                if (ring_map && st.completion_probe && sess_tel.readbacks.completions.size()<90000) {
                                    const double sample=st.power_sample_ms.load();
                                    const auto id=capture_adapter.AdapterLuid;
                                    const double observed=stamp.observed;
                                    sess_tel.readbacks.markers.push_back({stamp.submit_start,stamp.submit_start+stage.copy,
                                        mapped_at,stamp.first,stamp.last,stamp.hz,GetCurrentThreadId(),id.LowPart,id.HighPart});
                                    sess_tel.readbacks.completions.push_back({
                                        (mapped_at-sess_tel.start_ms)*.001,stage.readback,stage.copy,
                                        observed>=t_frame0 && observed<=mapped_at ? observed-t_frame0 : -1.,
                                        stage.map,st.live_soc_watts.load(),st.live_npu_watts.load(),
                                        st.live_npu_ms.load(),sample>0 ? mapped_at-sample : -1.,
                                        st.thermal_state.load(),st.live_ac.load()});
                                }
                                if (ring_map && sess_tel.requested_at.size()<90000)
                                    sess_tel.requested_at.emplace(t_frame0,t_frame0-stage.pre_wait);
                            }
                            src_ptr = static_cast<const uint8_t*>(mapped.pData);
                            src_pitch = int(mapped.RowPitch);
                        }
                    }

                    const bool frame_is_hdr = !using_test_synth && swapchain_is_hdr;
                    const float eff_white_nits = (st.hdr_white_nits_override > 0.0f)
                        ? st.hdr_white_nits_override
                        : float(st.os_sdr_white_nits.load(std::memory_order_relaxed));
                    const auto hdr_params = hexen_hdr::HdrSurfaceParams::from_nits(eff_white_nits);
                    const int eff_white_nits_i = int(std::lround(hdr_params.sdr_white_nits));
                    if (!using_test_synth) {
                        if (frame_is_hdr) {
                            if (staging_fmt == DXGI_FORMAT_R10G10B10A2_UNORM) {
                                const int cp = cw * 8;
                                conv_rgba16f_buf.resize(size_t(ch) * size_t(cp));
                                hexen_hdr::convert_r10g10b10a2_pq_to_rgba16f_scrgb_neon(
                                    src_ptr, src_pitch, conv_rgba16f_buf.data(), cp, cw, ch);
                                src_ptr = conv_rgba16f_buf.data();
                                src_pitch = cp;
                            } else if (staging_fmt != DXGI_FORMAT_R16G16B16A16_FLOAT) {
                                const int cp = cw * 8;
                                conv_rgba16f_buf.resize(size_t(ch) * size_t(cp));
                                hexen_hdr::convert_bgra8_srgb_to_rgba16f_scrgb_neon(
                                    src_ptr, src_pitch, conv_rgba16f_buf.data(), cp, cw, ch, hdr_params.sdr_white_scale);
                                src_ptr = conv_rgba16f_buf.data();
                                src_pitch = cp;
                            }
                        } else if (staging_fmt == DXGI_FORMAT_R16G16B16A16_FLOAT) {
                            const int cp = cw * 4;
                            conv_bgra8_buf.resize(size_t(ch) * size_t(cp));
                            hexen_hdr::tonemap_rgba16f_to_bgra8_srgb_neon(
                                src_ptr, src_pitch, conv_bgra8_buf.data(), cp, cw, ch, hdr_params.inv_white_scale);
                            src_ptr = conv_bgra8_buf.data();
                            src_pitch = cp;
                        }
                    }

                    auto record_stages=[&](double upload_at,double end,double composition,double age) {
                        if (!copy_at) { ++sess_tel.redraws; previous_redraw=true; return; }
                        stage.after_redraw=previous_redraw;
                        previous_redraw=false;
                        if (sess_tel.stages.size()>=90000) return;
                        stage.wait=wait_end-wait_begin;
                        stage.acquire=std::max(0.,t_frame0-wait_end-stage.pre_wait);
                        stage.compose=composition;
                        stage.host=upload_at-mapped_at-(gpu_frame?0:composition);
                        stage.upload=present_at-upload_at;
                        stage.present=end-present_at;
                        stage.dispatch=end-t_frame0;
                        stage.timestamp=captured_source_ms>0;
                        stage.source_offset=t_frame0-captured_source_ms;
                        stage.age=age;
                        sess_tel.stages.push_back(stage);
                    };
                    const bool lens_only=!st.enabled.load();
                    const int passes=requested_passes(lens_only);
                    const int strength_pct_cur=lens_only ? 100 : st.strength_pct.load(std::memory_order_relaxed);
                    const float strength = float(strength_pct_cur) * (255.0f / 100.0f);
                    constexpr int intense=2;
                    const int boost_idx_cur=lens_only ? intense : st.boost_idx.load(std::memory_order_relaxed);
                    const float boost=lens_only ? kBoostCycle[intense] : st.boost.load(std::memory_order_relaxed);
                    const float temporal = st.temporal.load(std::memory_order_relaxed);
                    const bool use_native = st.native_mode.load(std::memory_order_relaxed);
                    const bool sync_now = st.sync_mode.load(std::memory_order_relaxed);
                    const bool local_motion = !sync_now && st.local_motion.load(std::memory_order_relaxed);
                    const bool recording = st.record_samples.load(std::memory_order_relaxed);
                    const bool lens_open=lens_only && st.lens_feed.wanted.load();
                    const int split_mode_cur = lens_only ? 0 : std::clamp(st.split_mode.load(std::memory_order_relaxed), 0, 5);
                    const int xray_mode_cur = lens_only ? 0 : std::clamp(st.xray_mode.load(std::memory_order_relaxed), 0, 2);
                    const bool hud_guard_cur = st.hud_guard.load(std::memory_order_relaxed);
                    int cur_client_x = cw / 2;
                    int cur_client_y = ch / 2;
                    if (split_mode_cur >= 4) {
                        POINT cp{};
                        if (GetCursorPos(&cp)) {
                            last_cursor_scr_x = int(cp.x);
                            last_cursor_scr_y = int(cp.y);
                            cur_client_x = std::clamp(int(cp.x) - tr.screen_x, 0, cw - 1);
                            cur_client_y = std::clamp(int(cp.y) - tr.screen_y, 0, ch - 1);
                        }
                    }
                    const int split_x = compute_split_x(split_mode_cur, cw, cur_client_x);
                    overlay_extras::OverlayPostView pv;
                    pv.split_mode = split_mode_cur;
                    pv.split_x = split_x;
                    pv.cursor_x = cur_client_x;
                    pv.cursor_y = cur_client_y;
                    pv.loupe_half = std::clamp(std::min(cw, ch) / 5, 64, 220);
                    pv.xray_mode = xray_mode_cur;
                    pv.hud_guard = hud_guard_cur;
                    pv.surface_lock = sync_now ? 0 : std::clamp(st.surface_lock.load(std::memory_order_relaxed), 0, 2);
                    pv.image = st.image.load();
                    const overlay_extras::OverlayPostView* pv_ptr =
                        (pv.has_post_pass() || pv.image.active() || pv.surface_lock > 0) ? &pv : nullptr;
                    const int wp_mode_cur = std::clamp(st.white_point_mode.load(std::memory_order_relaxed), 0, 2);
                    const int wp_pct_cur = std::clamp(st.white_point_pct.load(std::memory_order_relaxed), 70, 150);
                    const int active_preset_cur=requested_preset(lens_only);
                    std::string active_preset_tag =
                        (hex.is_unified && active_preset_cur >= 0 && active_preset_cur < int(hex.unified_presets.size()))
                            ? hex.unified_presets[size_t(active_preset_cur)].id
                            : hex.graph_name;

                    double pack_ms = 0.0, qnn_ms = 0.0, dec_ms = 0.0, comp_ms = 0.0;
                    const int dst_pitch = cw * (frame_is_hdr ? 8 : 4);

                    // Still-Frame Quiescence Gate: sample an 8x8-strided RGB grid (<0.04 ms @ 2880x1800) so static
                    // desktop/game scenes freeze cleanly at 0 flips & 0% NPU while absorbing +-1..3 LSB DWM 10->8 bit dither.
                    // Cursor Wipe / Neural Loupe / X-Ray / HUD changes on unchanged pixels re-compose at 120 Hz with 0 NPU calls!
                    const FrameConfigKey cur_cfg_key{
                        cw, ch, active_preset_cur, loaded_family_idx, strength_pct_cur,
                        boost_idx_cur, split_x, passes, split_mode_cur, xray_mode_cur,
                        (split_mode_cur >= 4 ? (cur_client_x / 2) : -1),
                        (split_mode_cur == 5 ? (cur_client_y / 2) : -1),
                        pv.surface_lock, wp_mode_cur, wp_pct_cur,
                        eff_white_nits_i, frame_is_hdr,
                        use_native, sync_now, hud_guard_cur, local_motion, pv.image, st.live_focus(),lens_only,lens_open,
                        neural::command[hex.unified_preset_tag=="preset-a"?0:1].load()
                    };
                    if (pipe.host_rate.clock.previous &&
                        (!cur_cfg_key.same_infer_cfg(prev_cfg_key) || !local_motion || gpu_frame ||
                         st.active_rate()==hexen::Rate::Full))
                        pipe.host_rate.reset();
                    if (!cur_cfg_key.same_infer_cfg(prev_cfg_key) || (prev_src_sig.empty() && !gpu_frame)) {
                        if (hex.is_unified && (engine.foveated_preset>=0 ||
                                               (cur_cfg_key.foveation.enabled && (sync_now || foveated::first_only(cur_cfg_key.foveation.pair))))) {
                            pipe.flush();
                            engine.set_foveation(active_preset_cur,sync_now,passes,cur_cfg_key.foveation);
                            last_sync_out_gidx=-1;
                        }
                        std::lock_guard<std::mutex> lock(st.lock);
                        st.focus_width=cw;
                        st.focus_height=ch;
                        st.pair_grids=engine.working_label;
                        st.pair_center=engine.density_label;
                        st.protected_center=engine.protected_center();
                        st.pair_id=st.pair_grids.empty() ? "" : engine.working_pair.id;
                        st.pair_gop=st.pair_grids.empty() ? 0. : engine.working_pair.gop;
                        st.foveated_preset.store(engine.foveated_preset);
                    }
                    auto acknowledge_test_frame=[&] {
                        if (!latch_still_mode) return;
                        std::lock_guard<std::mutex> lock(st.lock);
                        st.test_present={active_preset_cur,engine.foveated_preset,sync_now,cur_cfg_key.foveation};
                    };
                    const int dispatched_preset = engine.foveated_preset>=0 ? engine.foveated_preset : active_preset_cur;
                    if (engine.foveated_preset>=0)
                        active_preset_tag += "_fov_" + engine.working(dispatched_preset).id;
                    // Only the two host workloads that improved both spatial and
                    // temporal replay error. Do not apply uniform phase to foveated input.
                    pipe.alignment.refine_host=!gpu_frame && !using_test_synth && hex.is_unified &&
                        hex.unified_preset_tag=="preset-a" && engine.foveated_preset<0 &&
                        (active_preset_tag=="1x_448" || active_preset_tag=="2x_320_384");
                    const int sig_step_y = std::max(1, std::min(8, ch));
                    const int sig_step_x = std::max(1, std::min(8, cw));
                    const size_t sig_ny = size_t((ch + sig_step_y - 1) / sig_step_y);
                    const size_t sig_nx = size_t((cw + sig_step_x - 1) / sig_step_x);
                    const size_t sig_bytes = sig_ny * sig_nx * 3;
                    cur_src_sig.resize(sig_bytes);
                    const bool fast_host = st.fast_host_pipeline.load(std::memory_order_relaxed);
                    const size_t total_sig_samples = sig_ny * sig_nx;
                    size_t sig_changed_samples = 0;
                    int sig_max_diff = 0;
                    bool pixels_unchanged = false;
#ifdef HEXEN_SCANOUT_LAB
                    if (st.scanout && (!gpu_frame || !scanout || sync_now || lens_only))
                        throw std::runtime_error("Scanout test lost Window WGC Hybrid route");
#endif
                    if (gpu_frame) {
                        // UI state can change during capture. Drop the input
                        // instead of sending a missing map to CPU composition.
                        if (lens_only || !use_native || sync_now || recording || split_mode_cur || xray_mode_cur ||
                            pv.image.active() || passes!=1 || dispatched_preset!=gpu->preset ||
                            cur_cfg_key.foveation.enabled || engine.foveated_preset>=0 ||
                            hdr_params.sdr_white_scale!=gpu->white || gen!=st.target_generation.load()) {
                            gpu->source.Reset(); close_winrt(frame); continue;
                        }
                    } else if (use_latched_staging_only && !latch_still_mode && prev_src_sig.size() == sig_bytes &&
                        cur_cfg_key.same_infer_cfg(prev_cfg_key)) {
                        pixels_unchanged = true;
                    } else if (fast_host && !latch_still_mode && prev_src_sig.size() == sig_bytes &&
                               cur_cfg_key.same_infer_cfg(prev_cfg_key)) {
                        if (frame_is_hdr) {
                            hexen_hdr::scan_strided_rgba16f_signature_u8_neon(
                                src_ptr, src_pitch, cw, ch, sig_step_x, sig_step_y,
                                hdr_params.inv_white_scale,
                                cur_src_sig.data(), prev_src_sig.data(), true,
                                sig_changed_samples, sig_max_diff);
                        } else {
                            overlay_extras::scan_strided_bgra_signature_neon(
                                src_ptr, src_pitch, cw, ch, sig_step_x, sig_step_y,
                                cur_src_sig.data(), prev_src_sig.data(), true,
                                sig_changed_samples, sig_max_diff);
                        }
                        pixels_unchanged = (sig_changed_samples == 0);
                    } else {
                        if (frame_is_hdr) {
                            size_t dummy_ch = 0; int dummy_md = 0;
                            hexen_hdr::scan_strided_rgba16f_signature_u8_neon(
                                src_ptr, src_pitch, cw, ch, sig_step_x, sig_step_y,
                                hdr_params.inv_white_scale,
                                cur_src_sig.data(), nullptr, false, dummy_ch, dummy_md);
                        } else {
                            uint8_t* sp_out = cur_src_sig.data();
                            for (int y = 0; y < ch; y += sig_step_y) {
                                const uint8_t* row = src_ptr + size_t(y) * size_t(src_pitch);
                                for (int x = 0; x < cw; x += sig_step_x) {
                                    const int o = x * 4;
                                    sp_out[0] = row[o + 0];
                                    sp_out[1] = row[o + 1];
                                    sp_out[2] = row[o + 2];
                                    sp_out += 3;
                                }
                            }
                        }
                        if (latch_still_mode && has_latched_staging) {
                            const int dither = (++latch_dither_tick & 1) ? 1 : -1;
                            for (size_t i = 0; i < sig_bytes; ++i) {
                                cur_src_sig[i] = uint8_t(std::clamp(int(cur_src_sig[i]) + dither, 0, 255));
                            }
                        }
                        if (prev_src_sig.size() == sig_bytes && cur_cfg_key.same_infer_cfg(prev_cfg_key)) {
                            size_t changed_samples = 0;
                            const uint8_t* a = cur_src_sig.data();
                            const uint8_t* b = prev_src_sig.data();
                            for (size_t i = 0; i < sig_bytes; i += 3) {
                                const int d0 = std::abs(int(a[i + 0]) - int(b[i + 0]));
                                const int d1 = std::abs(int(a[i + 1]) - int(b[i + 1]));
                                const int d2 = std::abs(int(a[i + 2]) - int(b[i + 2]));
                                if (std::max({d0, d1, d2}) > 3) {
                                    ++changed_samples;
                                    break;
                                }
                            }
                            if (changed_samples == 0) {
                                pixels_unchanged = true;
                            }
                        }
                    }
                    if (!gpu_frame && st.audit_pan && sess_enabled && !use_latched_staging_only &&
                        prev_src_sig.size()==sig_bytes && cur_cfg_key.same_infer_cfg(prev_cfg_key)) {
                        const int shift=pixels_unchanged ? 0 : hexen::PanAudit::direction(
                            prev_src_sig.data(),cur_src_sig.data(),int(sig_nx),int(sig_ny));
                        sess_tel.pan_audit.observe(size_t(sess_tel.elapsed_s()),shift);
                    }
                    // Opening an Async preview on a still scene needs one publication.
                    if (!sync_now && cur_cfg_key.foveation.preview && !prev_cfg_key.foveation.preview)
                        pixels_unchanged=false;
                    const bool snap_pending = st.snapshot_requested.load(std::memory_order_relaxed);
                    if (sync_interpolate && (!(cur_cfg_key==prev_cfg_key) || pixels_unchanged || lens_only ||
                        !sync_now || !st.enabled || using_test_synth || recording)) midpoint_history.reset();
                    const bool frame_is_still = pixels_unchanged && (cur_cfg_key == prev_cfg_key) && !snap_pending &&
                        (!lens_open || st.lens_feed.available.load()) && (lens_only || st.dcomp_ready.load() || using_test_synth);
                    const bool view_only_recompose = pixels_unchanged && !frame_is_still && first_present_committed && !recording;
                    if (frame_is_still) {
                        if (identical_streak < 1000) ++identical_streak;
                    } else if (view_only_recompose) {
                        prev_cfg_key = cur_cfg_key;
                    } else {
                        if (!gpu_frame) prev_src_sig.swap(cur_src_sig);
                        prev_cfg_key = cur_cfg_key;
                        identical_streak = 0;
                    }

                    const bool force_sync_preset = hex.is_unified &&
                        active_preset_cur >= 0 && active_preset_cur < int(hex.unified_presets.size()) &&
                        hex.unified_presets[size_t(active_preset_cur)].is_tile_ref;
                    const bool is_async_path = (hex.is_teacher && passes == 1 && !sync_now && !force_sync_preset && (engine.teacher || hex.is_unified));
                    // Snapshot once per frame so a panel click cannot change the
                    // budget between qualifying an inference and observing it.
                    const int frame_deadline = hex.is_unified && sync_now && !force_sync_preset
                        ? st.deadline_hz.load(std::memory_order_relaxed) : 0;
                    if (hex.is_unified) {
                        hex.select_deadline_preset(frame_deadline ? dispatched_preset : -1, frame_deadline);
                    }
                    // A single repeat is common in high-rate capture. Drain previously
                    // submitted work without blocking a new frame on the 35 ms settle wait.
                    const bool drain_repeat=(!st.settle_repeats || adaptive) &&
                        hex.is_unified && is_async_path && first_present_committed &&
                        frame_is_still && identical_streak==1 && !recording && !st.legacy_async_copy.load();
                    if (drain_repeat && sess_enabled) ++sess_tel.repeats_drained;
                    if (!recording && first_present_committed && !view_only_recompose && (identical_streak >= 2 || drain_repeat)) {
                        if (!is_async_path || !pipe.has_pending_or_undisplayed()) {
                            if (!using_test_synth) ctx->Unmap(staging.Get(), 0);
                            st.quiescent_skips.fetch_add(1, std::memory_order_relaxed);
                            decay_idle_fps_if_quiescent();
                            continue;
                        }
                    }
                    // Publish only completed frames, after snapshots and diagnostic reads.
                    auto publish_lens=[&] {
                        if(!lens_open || !tr.valid || gen!=st.target_generation.load() || st.enabled.load()) return;
                        const int count=hex.is_unified ? (engine.working(dispatched_preset).is_2x ? 2 : 1) : passes;
                        if (frame_is_hdr) {
                            lens_bgra_scratch.resize(size_t(ch) * size_t(cw) * 4u);
                            hexen_hdr::tonemap_rgba16f_to_bgra8_srgb_neon(
                                dst_bgra.data(), dst_pitch, lens_bgra_scratch.data(), cw * 4, cw, ch, hdr_params.inv_white_scale);
                            st.lens_feed.publish(lens_bgra_scratch,cw,ch,tr.screen_x,tr.screen_y,count,boost);
                        } else {
                            st.lens_feed.publish(dst_bgra,cw,ch,tr.screen_x,tr.screen_y,count,boost);
                        }
                    };
                    const bool reuse_sync_edit = !is_async_path && hex.is_unified &&
                        view_only_recompose && last_sync_out_gidx != -1;

                    // Decoupled Async Hexagon V81 Producer || Unblocked Native-FPS Display Loop (unified OR single-graph teacher).
                    if (is_async_path) {
                        if (!using_test_synth && !recording && st.thermal_guard.load(std::memory_order_relaxed)) {
                            const double last = st.power_sample_ms.load(std::memory_order_relaxed);
                            if ((last <= 0 || t_frame0 - last >= 2000.0) &&
                                !st.power_pending.exchange(true, std::memory_order_acq_rel) &&
                                !PostMessageW(st.overlay_hwnd, WM_OVERLAY_SAMPLE_POWER, 0, 0))
                                st.power_pending.store(false, std::memory_order_release);
                        }
                        if (sync_work.inferences) sync_work={};
                        int cur_preset = active_preset_cur;
                        int out_gidx_for_cur = 0;
                        const bool want_recompose_existing = view_only_recompose && (pipe.disp_seq > 0);
                        const bool drain_only=drain_repeat || ((st.early_refresh || refresh_during_copy) && hex.is_unified && !st.legacy_async_copy.load() &&
                            use_latched_staging_only && !active_is_dxgi &&
                            !latch_still_mode && frame_is_still && first_present_committed && !recording);
                        const bool quiescent_drain_only = drain_only || ((!recording && first_present_committed && identical_streak >= 2) || want_recompose_existing);
                        if (quiescent_drain_only || (gpu_frame && gpu->offered && gpu->ready)) note_npu_idle();
                        else idle_timer.reset();
                        const bool legacy_cp_disp = st.legacy_async_copy.load(std::memory_order_relaxed);
                        const bool need_settle_wait = (!drain_only && !recording && !want_recompose_existing && identical_streak == 1);
                        const bool can_nocopy_cur_proxy = fast_host && !legacy_cp_disp && !quiescent_drain_only && !need_settle_wait;
                        bool mixed_res_2x = false;
                        if (hex.is_unified) {
                            if (!pipe.started) {
                                pipe.start_unified(hex, st, engine, 2);
                            }
                            // Both input samplers and the producer must use the same pair.
                            // The second proxy stays uniform for display alignment.
                            const auto& pr = engine.working(cur_preset);
                            out_gidx_for_cur = (pr.is_2x && pr.pass2_idx >= 0) ? pr.pass2_idx : pr.pass1_idx;
                            mixed_res_2x = (pr.is_2x && pr.pass2_idx >= 0 && pr.pass2_idx != pr.pass1_idx);
                            if (gpu_frame) {
                                pack_ms=mapped_at-t_frame0;
                            } else if (!quiescent_drain_only) {
                                if (readback.budget) {
                                    sampled_capture=t_frame0;
                                    sampled_cfg=cur_cfg_key;
                                    sampled_white=hdr_params.inv_white_scale;
                                }
                                const double t0 = now_ms();
                                if (frame_is_hdr) {
                                    if (fast_host && mixed_res_2x) {
                                        engine.unified_engines[size_t(pr.pass1_idx)]->downsample_proxy_pair_rgba16f(
                                            src_ptr, src_pitch, pipe.disp_proxy_scratch,
                                            *engine.unified_engines[size_t(pr.pass2_idx)], pipe.disp_proxy2_scratch,
                                            hdr_params.inv_white_scale, pool);
                                    } else {
                                        engine.unified_engines[size_t(pr.pass1_idx)]->downsample_proxy_rgba16f(
                                            src_ptr, src_pitch, pipe.disp_proxy_scratch, hdr_params.inv_white_scale, pool);
                                        if (mixed_res_2x) {
                                            engine.unified_engines[size_t(pr.pass2_idx)]->downsample_proxy_rgba16f(
                                                src_ptr, src_pitch, pipe.disp_proxy2_scratch, hdr_params.inv_white_scale, pool);
                                        } else {
                                            pipe.disp_proxy2_scratch.clear();
                                        }
                                    }
                                } else if (fast_host && mixed_res_2x) {
                                    engine.unified_engines[size_t(pr.pass1_idx)]->downsample_proxy_pair(
                                        src_ptr, src_pitch, pipe.disp_proxy_scratch,
                                        *engine.unified_engines[size_t(pr.pass2_idx)], pipe.disp_proxy2_scratch, pool);
                                } else {
                                    engine.unified_engines[size_t(pr.pass1_idx)]->downsample_proxy(src_ptr, src_pitch, pipe.disp_proxy_scratch, pool);
                                    if (mixed_res_2x) {
                                        engine.unified_engines[size_t(pr.pass2_idx)]->downsample_proxy(src_ptr, src_pitch, pipe.disp_proxy2_scratch, pool);
                                    } else {
                                        pipe.disp_proxy2_scratch.clear();
                                    }
                                }
                                if (!can_nocopy_cur_proxy) {
                                    pipe.cur_proxy_copy = mixed_res_2x ? pipe.disp_proxy2_scratch : pipe.disp_proxy_scratch;
                                }
                                pack_ms = now_ms() - t0;
                            }
                        } else {
                            if (!pipe.started) {
                                const int npu_thr = engine.teacher->is_pure() ? 2 : threads;
                                pipe.start(hex, st, *engine.teacher, npu_thr);
                            }
                            if (!quiescent_drain_only) {
                                const double t0 = now_ms();
                                if (frame_is_hdr) engine.teacher->downsample_proxy_rgba16f(src_ptr, src_pitch, pipe.disp_proxy_scratch, hdr_params.inv_white_scale, pool);
                                else engine.teacher->downsample_proxy(src_ptr, src_pitch, pipe.disp_proxy_scratch, pool);
                                if (!can_nocopy_cur_proxy) {
                                    pipe.cur_proxy_copy = pipe.disp_proxy_scratch;
                                }
                                pack_ms = now_ms() - t0;
                            }
                        }
                        const double ds_ms = pack_ms;

                        int update_interval=1;
                        bool have_edit = false;
                        bool shift_precomputed = false;
                        DisplayAlignment::Result aligned;
                        double front_ms = 0.0, hex_ms = 0.0, back_ms = 0.0;
                        int disp_gidx = 0;
                        std::shared_ptr<const PublishedEffect> cur_eff;
                        bool got_new_ready = false;
                        double disp_lk_us = 0.0;
                        uint64_t disp_step_bytes = 0;
                        if (gpu_frame) {
                            auto& hs=sess_tel.hybrid;
                            update_interval=gpu->cadence.interval;
                            const bool send=gpu->ready && !gpu->offered;
                            {
                                std::lock_guard<std::mutex> lock(pipe.mu);
                                if (pipe.err) std::rethrow_exception(pipe.err);
                                if (pipe.ready_effect && pipe.ready_effect->ready_seq>pipe.disp_seq) {
                                    pipe.mark_taken();
                                    pipe.disp_effect=pipe.ready_effect;
                                    pipe.disp_out_gidx=pipe.disp_effect->out_gidx;
                                    pipe.disp_seq=pipe.disp_effect->ready_seq;
                                    pipe.disp_capture_ms=pipe.disp_effect->capture_ms;
                                    pipe.disp_capture_lead_ms=pipe.disp_effect->capture_lead_ms;
                                    ++pipe.fresh_effects_consumed;
                                    got_new_ready=true;
                                }
                                cur_eff=pipe.disp_effect;
                                disp_gidx=out_gidx_for_cur;
                                front_ms=pipe.last_front_ms;
                                hex_ms=pipe.last_hex_ms;
                                back_ms=pipe.last_back_ms;
                                if (send) offer_hybrid(temporal);
                            }
                            if (send) pipe.cv_in.notify_one();
                            have_edit=gpu->ready && cur_eff && cur_eff->out_gidx==disp_gidx &&
                                cur_eff->proxy.size()==384*224*3 && cur_eff->edit.size()==384*224*3;
                            aligned.accept=false;
                            if (have_edit) {
                                aligned=pipe.alignment.align(*engine.unified_engines[size_t(disp_gidx)],
                                    cur_eff->proxy,cur_eff->edit,gpu->second,local_motion,pool,sess_enabled,
                                    st.regional_motion?&hs:nullptr,
                                    st.predict_effect && gpu->cadence.interval>1 &&
                                        cur_eff->capture_ms>=gpu->cadence.reset_at ? &gpu->predictor : nullptr,
                                    cur_eff->capture_ms,gpu->last,&gpu->cadence);
                                gpu->generated=aligned.predicted;
                                gpu->predicted_at=aligned.predicted?gpu->last:0;
                            }
                            shift_precomputed=true;
                        } else if (can_nocopy_cur_proxy) {
                            const bool reduced=hex.is_unified && local_motion &&
                                st.active_rate()!=hexen::Rate::Full && !st.auto_preset && st.calibrated_idx<0 &&
                                !recording && !using_test_synth && !lens_only && !latch_still_mode &&
                                engine.foveated_preset<0 && !engine.working(cur_preset).is_tile_ref;
                            bool defer=false;
                            if (reduced && !pixels_unchanged) {
                                const auto& e=*engine.unified_engines[size_t(out_gidx_for_cur)];
                                defer=pipe.host_rate.defer(mixed_res_2x?pipe.disp_proxy2_scratch:pipe.disp_proxy_scratch,
                                                           e.grid_w(),e.grid_h(),t_frame0,st.active_rate(),
                                                           pipe.next_expected_work_ms.load());
                                update_interval=pipe.host_rate.clock.interval;
                                ++sess_tel.host_steps;
                                if (defer) ++sess_tel.host_deferred;
                            } else if (!reduced && pipe.host_rate.clock.previous) pipe.host_rate.reset();
                            const bool micro_activity_skip_submit = defer || (!reduced &&
                                !pixels_unchanged && sig_changed_samples > 0 &&
                                (sig_changed_samples * 125 < total_sig_samples) && sig_max_diff <= 28 &&
                                st.thermal_guard.load(std::memory_order_relaxed) &&
                                !recording && !using_test_synth && pipe.disp_seq > 0 &&
                                (t_frame0 - last_micro_npu_dispatch_ms) < 33.3);
                            const bool elastic_live_disp = st.elastic_sync.load(std::memory_order_relaxed) &&
                                hex.is_unified && !micro_activity_skip_submit &&
                                (st.force_elastic_sync || (!recording && !using_test_synth));
                            const double eff_cap_hz = st.effective_cap_hz();
                            double elastic_wait_ms = elastic_ctrl.compute_micro_deadline_ms(
                                elastic_live_disp, pipe.is_producer_idle(), thermal_gov.state, eff_cap_hz,
                                pipe.next_expected_work_ms.load(std::memory_order_relaxed));
                            // The retained redraw already showed the last correction.
                            // When the next image maps quickly, give its own inference
                            // the remaining budget instead of displaying that edit twice.
                            bool joined=false;
                            if (st.join_after_redraw && elastic_live_disp && elastic_wait_ms<=0 &&
                                readback.stall && readbacks.limited() && sess_tel.prior_redraw &&
                                !active_is_dxgi && !lens_only && !use_latched_staging_only &&
                                !recording && !using_test_synth && pipe.can_join_frame()) {
                                elastic_wait_ms=hexen::RefreshBudget::join_budget(now_ms()-last_present_wall_ms,
                                    pipe.next_expected_work_ms.load(std::memory_order_relaxed));
                                joined=elastic_wait_ms>0;
                                if (joined) ++sess_tel.admission.joins;
                            }

                            // No speculative wait in the overlap experiment.
                            if (st.overlap_inference) elastic_wait_ms=0;
                            if (elastic_wait_ms > 0.0) {
                                // Elastic Sync: producer is idle and active preset fits inside this frame's
                                // micro-deadline. Submit Frame N FIRST and wait up to `elastic_wait_ms`:
                                // - Hit  => 0-frame separation (true Sync pixels, 0 ms LocalMotion cost!)
                                // - Miss => instant non-blocking Async fallback (0 dropped frames / 0 jank!)
                                uint64_t es_seq = 0;
                                bool es_hit = false;
                                {
                                    std::unique_lock<std::mutex> lk(pipe.mu);
                                    if (pipe.err) {
                                        auto e = pipe.err; pipe.err = nullptr;
                                        lk.unlock();
                                        if (!using_test_synth) ctx->Unmap(staging.Get(), 0);
                                        std::rethrow_exception(e);
                                    }
                                    ++pipe.elastic_sync_attempts;
                                    pipe.pause_req = false;
                                    pipe.pending_proxy.swap(pipe.disp_proxy_scratch);
                                    pipe.pending_proxy2.swap(pipe.disp_proxy2_scratch);
                                    pipe.pending_preset = cur_preset;
                                    pipe.stamp_pending(t_frame0, staged_source, st.pair_policy);
                                    pipe.pending_capture_lead_ms = capture_lead;
                                    ++pipe.pending_seq;
                                    es_seq = pipe.pending_seq;
                                    pipe.temporal_val = temporal;
                                    lk.unlock();
                                    pipe.cv_in.notify_one();
                                    lk.lock();
                                    last_micro_npu_dispatch_ms = t_frame0;

                                    const auto deadline_us = std::chrono::microseconds(int64_t(elastic_wait_ms * 1000.0));
                                    pipe.cv_out.wait_for(lk, deadline_us, [&]() {
                                        return (pipe.ready_effect && pipe.ready_effect->source_seq == es_seq) ||
                                               pipe.err != nullptr || pipe.stop_req || pipe.pause_req;
                                    });
                                    if (pipe.err) {
                                        auto e = pipe.err; pipe.err = nullptr;
                                        lk.unlock();
                                        if (!using_test_synth) ctx->Unmap(staging.Get(), 0);
                                        std::rethrow_exception(e);
                                    }
                                    const double dlk0 = now_us();
                                    got_new_ready = (pipe.ready_effect && pipe.ready_effect->ready_seq > pipe.disp_seq &&
                                                     !pipe.ready_effect->edit.empty() && !pipe.ready_effect->proxy.empty());
                                    if (got_new_ready) {
                                        pipe.disp_inputs.swap(pipe.ready_inputs);
                                        pipe.mark_taken();
                                        pipe.disp_effect = pipe.ready_effect;
                                        pipe.disp_out_gidx = pipe.disp_effect->out_gidx;
                                        pipe.disp_seq = pipe.disp_effect->ready_seq;
                                        pipe.disp_capture_ms = pipe.disp_effect->capture_ms;
                                        pipe.disp_capture_lead_ms = pipe.disp_effect->capture_lead_ms;
                                    }
                                    cur_eff = pipe.disp_effect;
                                    es_hit = (cur_eff && cur_eff->source_seq == es_seq &&
                                              !cur_eff->edit.empty() && !cur_eff->proxy.empty());
                                    if (es_hit) ++pipe.elastic_sync_hits;
                                    if (joined && es_hit) ++sess_tel.admission.join_hits;
                                    have_edit = (cur_eff && cur_eff->ready_seq > 0 &&
                                                 !cur_eff->edit.empty() && !cur_eff->proxy.empty());
                                    disp_gidx = pipe.disp_out_gidx;
                                    front_ms = pipe.last_front_ms;
                                    hex_ms = pipe.last_hex_ms;
                                    back_ms = pipe.last_back_ms;
                                    disp_lk_us = now_us() - dlk0;
                                    if (got_new_ready) {
                                        ++pipe.fresh_effects_consumed;
                                        if (pipe.disp_consume_lock_us.size() < 20000) {
                                            pipe.disp_consume_lock_us.push_back(disp_lk_us);
                                        }
                                    }
                                }
                                if (!joined) elastic_ctrl.observe_wait_result(es_hit);
                                shift_precomputed = true;
                                if (have_edit) {
                                    if (es_hit) {
                                        // 0-frame separation: skip alignment & LocalMotion entirely!
                                        aligned = {};
                                        pipe.alignment.smooth_weight = std::min(1.0f, pipe.alignment.smooth_weight + 0.34f);
                                        aligned.weight = pipe.alignment.smooth_weight;
                                    } else {
                                        // Rare timeout fallback: re-downsample private proxy safely (pending_proxy was swapped).
                                        auto& comp_eng = *engine.unified_engines[size_t(disp_gidx)];
                                        if (disp_gidx == out_gidx_for_cur) {
                                            if (frame_is_hdr) comp_eng.downsample_proxy_rgba16f(src_ptr, src_pitch, pipe.cur_proxy_copy, hdr_params.inv_white_scale, pool);
                                            else comp_eng.downsample_proxy(src_ptr, src_pitch, pipe.cur_proxy_copy, pool);
                                            aligned = pipe.alignment.align(comp_eng, cur_eff->proxy, cur_eff->edit,
                                                pipe.cur_proxy_copy, local_motion, pool, sess_enabled);
                                        } else if (st.temporal_reprojection || local_motion) {
                                            aligned.accept = false;
                                        }
                                    }
                                }
                            } else {
                            // Latch the published pair before handing off the current proxy.
                            // Unified local matching can overlap inference on the same input.
                            bool have_steady_eff = false;
                            {
                                std::unique_lock<std::mutex> lk(pipe.mu);
                                if (!st.overlap_inference && (st.temporal_reprojection || local_motion) && !pool.share_cpu())
                                    pipe.catch_near_ready(lk, eff_cap_hz);
                                if (pipe.err) {
                                    auto e = pipe.err; pipe.err = nullptr;
                                    lk.unlock();
                                    if (!using_test_synth) ctx->Unmap(staging.Get(), 0);
                                    std::rethrow_exception(e);
                                }
                                const double dlk0 = now_us();
                                got_new_ready = (pipe.ready_effect && pipe.ready_effect->ready_seq > pipe.disp_seq &&
                                                 !pipe.ready_effect->edit.empty() && !pipe.ready_effect->proxy.empty());
                                if (got_new_ready) {
                                    pipe.disp_inputs.swap(pipe.ready_inputs);
                                    pipe.mark_taken();
                                    pipe.disp_effect = pipe.ready_effect;
                                    pipe.disp_out_gidx = pipe.disp_effect->out_gidx;
                                    pipe.disp_seq = pipe.disp_effect->ready_seq;
                                    pipe.disp_capture_ms = pipe.disp_effect->capture_ms;
                                    pipe.disp_capture_lead_ms = pipe.disp_effect->capture_lead_ms;
                                }
                                cur_eff = pipe.disp_effect;
                                have_steady_eff = (cur_eff && cur_eff->ready_seq > 0 && !cur_eff->edit.empty() && !cur_eff->proxy.empty());
                                disp_gidx = pipe.disp_out_gidx;
                                front_ms = pipe.last_front_ms;
                                hex_ms = pipe.last_hex_ms;
                                back_ms = pipe.last_back_ms;
                                disp_lk_us = now_us() - dlk0;
                                if (got_new_ready) {
                                    ++pipe.fresh_effects_consumed;
                                    if (pipe.disp_consume_lock_us.size() < 20000) {
                                        pipe.disp_consume_lock_us.push_back(disp_lk_us);
                                    }
                                }
                            }
                            if (have_steady_eff) {
                                have_edit = true;
                                auto& comp_eng = hex.is_unified ? *engine.unified_engines[size_t(disp_gidx)] : *engine.teacher;
                                const universal_teacher::ProxyView cur_p_ref = mixed_res_2x ? pipe.disp_proxy2_scratch : pipe.disp_proxy_scratch;
                                auto align = [&] {
                                    if (!hex.is_unified || disp_gidx == out_gidx_for_cur) {
                                        aligned = pipe.alignment.align(comp_eng, cur_eff->proxy, cur_eff->edit,
                                            cur_p_ref, local_motion, pool, sess_enabled,nullptr,
                                            reduced && st.predict_effect && pipe.host_rate.clock.interval>1 &&
                                                cur_eff->capture_ms>=pipe.host_rate.clock.reset_at ?
                                                &pipe.host_rate.prediction : nullptr,cur_eff->capture_ms,t_frame0,
                                            reduced?&pipe.host_rate.clock:nullptr);
                                        if(reduced && (cur_eff->capture_ms<pipe.host_rate.clock.cut_at ||
                                            t_frame0-cur_eff->capture_ms>160)) aligned.accept=false;
                                        if(reduced && !aligned.accept) pipe.host_rate.clock.urgent=true;
                                        if(aligned.accept && aligned.predicted) ++sess_tel.host_predicted;
                                    } else if (st.temporal_reprojection || local_motion) aligned.accept = false;
                                };
                                const bool overlap = !micro_activity_skip_submit && local_motion && hex.is_unified;
                                if (!overlap) align();
                                shift_precomputed = true;
                                if (!micro_activity_skip_submit) {
                                    {
                                        std::unique_lock<std::mutex> lk(pipe.mu);
                                        pipe.pause_req = false;
                                        pipe.pending_proxy.swap(pipe.disp_proxy_scratch);
                                        if (hex.is_unified) {
                                            pipe.pending_proxy2.swap(pipe.disp_proxy2_scratch);
                                            pipe.pending_preset = cur_preset;
                                        }
                                        pipe.stamp_pending(t_frame0,staged_source,st.pair_policy);
                                        pipe.pending_capture_lead_ms = capture_lead;
                                        ++pipe.pending_seq;
                                        pipe.temporal_val = temporal;
                                    }
                                    pipe.cv_in.notify_one();
                                    last_micro_npu_dispatch_ms = t_frame0;
                                }
                                if (overlap) align();
                            } else {
                                // Startup frame 0 (no effect ready yet): preserve cur_proxy_copy and wait for 1st effect
                                pipe.cur_proxy_copy = mixed_res_2x ? pipe.disp_proxy2_scratch : pipe.disp_proxy_scratch;
                            }
                            }
                        }
                        if (!shift_precomputed) {
                            std::unique_lock<std::mutex> lk(pipe.mu);
                            if (pipe.err) {
                                auto e = pipe.err; pipe.err = nullptr;
                                lk.unlock();
                                if (!using_test_synth) ctx->Unmap(staging.Get(), 0);
                                std::rethrow_exception(e);
                            }
                            uint64_t submitted_seq = pipe.pending_seq;
                            if (!quiescent_drain_only) {
                                pipe.pause_req = false;
                                pipe.pending_proxy.swap(pipe.disp_proxy_scratch);
                                if (hex.is_unified) {
                                    pipe.pending_proxy2.swap(pipe.disp_proxy2_scratch);
                                    pipe.pending_preset = cur_preset;
                                }
                                pipe.stamp_pending(t_frame0,staged_source,st.pair_policy);
                                pipe.pending_capture_lead_ms = capture_lead;
                                ++pipe.pending_seq;
                                submitted_seq = pipe.pending_seq;
                                pipe.temporal_val = temporal;
                                lk.unlock();
                                pipe.cv_in.notify_one();
                                lk.lock();
                            }

                            if (pipe.ready_seq == 0 && pipe.disp_seq == 0) {
                                pipe.cv_out.wait_for(lk, std::chrono::milliseconds(60),
                                                     [&]() { return pipe.ready_seq > 0 || pipe.err != nullptr; });
                            } else if (need_settle_wait) {
                                // Settling frame right after motion stopped: wait briefly for final crisp NPU edit
                                // so the image freezes completely settled on the next tick.
                                pipe.cv_out.wait_for(lk, std::chrono::milliseconds(35),
                                                     [&]() { return pipe.finished_pending_seq == submitted_seq || pipe.err != nullptr; });
                            }

                            if (pipe.err) {
                                auto e = pipe.err; pipe.err = nullptr;
                                lk.unlock();
                                if (!using_test_synth) ctx->Unmap(staging.Get(), 0);
                                std::rethrow_exception(e);
                            }

                            const double dlk0 = now_us();
                            if (legacy_cp_disp) {
                                got_new_ready = (pipe.ready_seq > pipe.disp_seq && !pipe.ready_edit.empty());
                                if (got_new_ready) {
                                    pipe.disp_inputs.swap(pipe.ready_inputs);
                                    pipe.mark_taken();
                                    pipe.disp_edit = pipe.ready_edit;
                                    pipe.disp_proxy = pipe.ready_proxy;
                                    pipe.disp_out_gidx = pipe.ready_out_gidx;
                                    pipe.disp_seq = pipe.ready_seq;
                                    pipe.disp_capture_ms = pipe.ready_capture_ms;
                                    pipe.disp_capture_lead_ms = pipe.ready_capture_lead_ms;
                                    disp_step_bytes = (pipe.disp_edit.size() + pipe.disp_proxy.size()) * sizeof(float);
                                }
                                have_edit = (!quiescent_drain_only || got_new_ready || want_recompose_existing) &&
                                            (pipe.disp_seq > 0 && !pipe.disp_edit.empty() && !pipe.disp_proxy.empty());
                            } else {
                                got_new_ready = (pipe.ready_effect && pipe.ready_effect->ready_seq > pipe.disp_seq &&
                                                 !pipe.ready_effect->edit.empty() && !pipe.ready_effect->proxy.empty());
                                if (got_new_ready) {
                                    pipe.disp_inputs.swap(pipe.ready_inputs);
                                    pipe.mark_taken();
                                    pipe.disp_effect = pipe.ready_effect;
                                    pipe.disp_out_gidx = pipe.disp_effect->out_gidx;
                                    pipe.disp_seq = pipe.disp_effect->ready_seq;
                                    pipe.disp_capture_ms = pipe.disp_effect->capture_ms;
                                    pipe.disp_capture_lead_ms = pipe.disp_effect->capture_lead_ms;
                                }
                                cur_eff = pipe.disp_effect;
                                have_edit = (!quiescent_drain_only || got_new_ready || want_recompose_existing) &&
                                            (cur_eff && cur_eff->ready_seq > 0 && !cur_eff->edit.empty() && !cur_eff->proxy.empty());
                            }
                            disp_gidx = pipe.disp_out_gidx;
                            front_ms = pipe.last_front_ms;
                            hex_ms = pipe.last_hex_ms;
                            back_ms = pipe.last_back_ms;
                            disp_lk_us = now_us() - dlk0;
                            if (got_new_ready) {
                                ++pipe.fresh_effects_consumed;
                                if (legacy_cp_disp) {
                                    ++pipe.disp_pair_copy_ops;
                                    pipe.disp_copied_bytes_total += disp_step_bytes;
                                }
                                if (pipe.disp_consume_lock_us.size() < 20000) {
                                    pipe.disp_consume_lock_us.push_back(disp_lk_us);
                                }
                            }
                        }

                        st.live_interval.store(update_interval,std::memory_order_relaxed);
                        if (!have_edit && !gpu_frame) {
                            if (!using_test_synth) ctx->Unmap(staging.Get(), 0);
                            if (quiescent_drain_only) {
                                st.quiescent_skips.fetch_add(1, std::memory_order_relaxed);
                                decay_idle_fps_if_quiescent();
                            }
                            pipe.prev_present_ms = now_ms();
                            continue;
                        }

                        const double t3 = now_ms();
                        if (!gpu_frame) {
                            auto& comp_eng = hex.is_unified ? *engine.unified_engines[size_t(disp_gidx)] : *engine.teacher;
                            const std::vector<float>& eff_edit = aligned.predicted ? *aligned.predicted :
                                legacy_cp_disp ? pipe.disp_edit : cur_eff->edit;
                            const std::vector<float>& eff_proxy = legacy_cp_disp ? pipe.disp_proxy : cur_eff->proxy;
                            if (!shift_precomputed && (!hex.is_unified || disp_gidx == out_gidx_for_cur)) {
                                // finish_effect publishes the unmodified output-grid sample.
                                // A repeated signature alone cannot prove source identity.
                                auto& stats=sess_tel.readbacks;
                                bool reuse=readback.budget && refresh_during_copy && drain_only &&
                                    got_new_ready && !legacy_cp_disp && !cur_cfg_key.foveation.enabled &&
                                    staged_source>0 && cur_eff->capture_ms==staged_source &&
                                    sampled_capture==staged_source && sampled_cfg==cur_cfg_key &&
                                    sampled_white==hdr_params.inv_white_scale && !stats.proxy_mismatches &&
                                    eff_proxy.size()==size_t(comp_eng.grid_w())*comp_eng.grid_h()*3;
                                if (quiescent_drain_only && (!reuse || st.readback_profile)) {
                                    if (frame_is_hdr) comp_eng.downsample_proxy_rgba16f(src_ptr, src_pitch, pipe.cur_proxy_copy, hdr_params.inv_white_scale, pool);
                                    else comp_eng.downsample_proxy(src_ptr, src_pitch, pipe.cur_proxy_copy, pool);
                                    if (reuse) {
                                        ++stats.proxy_checks;
                                        if (pipe.cur_proxy_copy.size()!=eff_proxy.size() ||
                                            std::memcmp(pipe.cur_proxy_copy.data(),eff_proxy.data(),eff_proxy.size()*sizeof(float))) {
                                            ++stats.proxy_mismatches;
                                            reuse=false;
                                        }
                                    }
                                }
                                if (reuse) ++stats.proxy_reuses;
                                aligned = pipe.alignment.align(comp_eng, eff_proxy, eff_edit,
                                    reuse ? eff_proxy : pipe.cur_proxy_copy, local_motion, pool, sess_enabled);
                            } else if (!shift_precomputed && (st.temporal_reprojection || local_motion)) aligned.accept = false;
                            if (frame_is_hdr) {
                                comp_eng.compose_edit_rgba16f(eff_edit, eff_proxy, src_ptr, src_pitch,
                                                              dst_bgra.data(), dst_pitch,
                                                              aligned.accept ? (strength * aligned.weight) : strength,
                                                              boost, use_native, aligned.dx, aligned.dy, hdr_params, pool, split_x,
                                                              pv_ptr, aligned.accept, aligned.motion, aligned.sub_dx, aligned.sub_dy);
                            } else {
                                comp_eng.compose_edit(eff_edit, eff_proxy, src_ptr, src_pitch,
                                                      dst_bgra.data(), dst_pitch,
                                                      aligned.accept ? (strength * aligned.weight) : strength,
                                                      boost, use_native, aligned.dx, aligned.dy, pool, split_x,
                                                      pv_ptr, aligned.accept, aligned.motion, aligned.sub_dx, aligned.sub_dy);
                            }
                            if (st.snapshot_requested.exchange(false, std::memory_order_acq_rel)) {
                                if (split_mode_cur > 0) {
                                    std::vector<uint8_t> snap_enh(size_t(ch) * size_t(dst_pitch));
                                    overlay_extras::OverlayPostView clean_pv{};
                                    clean_pv.hud_guard = hud_guard_cur;
                                    clean_pv.surface_lock = pv.surface_lock;
                                    clean_pv.image = pv.image;
                                    clean_pv.xray_mode = xray_mode_cur;
                                    const auto* cpv = (clean_pv.has_post_pass() || clean_pv.image.active() || clean_pv.surface_lock > 0) ? &clean_pv : nullptr;
                                    if (frame_is_hdr) {
                                        comp_eng.compose_edit_rgba16f(eff_edit, eff_proxy, src_ptr, src_pitch,
                                                                      snap_enh.data(), dst_pitch,
                                                                      strength, boost, use_native, aligned.dx, aligned.dy, hdr_params, pool, 0,
                                                                      cpv, aligned.accept, aligned.motion, aligned.sub_dx, aligned.sub_dy);
                                    } else {
                                        comp_eng.compose_edit(eff_edit, eff_proxy, src_ptr, src_pitch,
                                                              snap_enh.data(), dst_pitch,
                                                              strength, boost, use_native, aligned.dx, aligned.dy, pool, 0,
                                                              cpv, aligned.accept, aligned.motion, aligned.sub_dx, aligned.sub_dy);
                                    }
                                    launch_snapshot_trio(src_ptr, src_pitch, snap_enh.data(), dst_pitch, cw, ch, active_preset_tag,
                                                         frame_is_hdr, hdr_params.inv_white_scale);
                                } else {
                                    launch_snapshot_trio(src_ptr, src_pitch, dst_bgra.data(), dst_pitch, cw, ch, active_preset_tag,
                                                         frame_is_hdr, hdr_params.inv_white_scale);
                                }
                            }
                            if (st.capture_first_post_resume_bgra.load(std::memory_order_acquire) &&
                                got_new_ready && st.capture_first_post_resume_bgra.exchange(false, std::memory_order_acq_rel)) {
                                std::lock_guard<std::mutex> sg(st.resume_snap_mu);
                                st.resume_snap_w = cw;
                                st.resume_snap_h = ch;
                                st.resume_snap_time_ms = now_ms();
                                st.resume_snap_source_seq = cur_eff ? cur_eff->source_seq : pipe.disp_seq;
                                st.resume_snap_ready_seq = pipe.disp_seq;
                                st.resume_snap_src_bgra.resize(size_t(ch) * size_t(dst_pitch));
                                for (int ry = 0; ry < ch; ++ry) {
                                    std::memcpy(st.resume_snap_src_bgra.data() + size_t(ry) * size_t(dst_pitch),
                                                src_ptr + size_t(ry) * size_t(src_pitch), size_t(dst_pitch));
                                }
                                st.resume_snap_dst_bgra = dst_bgra;
                            }
                            if(!lens_only) engine.inspect_foveation(cur_cfg_key.foveation,dst_bgra.data(),dst_pitch,pool,&pipe.disp_inputs,frame_is_hdr?&hdr_params:nullptr);
                        }
                        const double t4 = now_ms();

                        pack_ms = ds_ms + front_ms;
                        qnn_ms = hex_ms;
                        dec_ms = back_ms;
                        comp_ms = t4 - t3;
                        if (comp_ms > 0.2 && comp_ms < 40.0) {
                            rolling_comp_ewma_ms = 0.85 * rolling_comp_ewma_ms + 0.15 * comp_ms;
                        }
                        if (st.adaptive_share_cpu && pool.observe_shared_cost(comp_ms, elastic_ctrl.source_period_ms()))
                            ++st.reduced_helper_decisions;

                        double mean_abs_delta = 0.0;
                        if (recording) {
                            double acc = 0.0;
                            uint64_t cnt = 0;
                            const int sy_step = std::max(1, ch / 36);
                            const int sx_step = std::max(1, cw / 64);
                            for (int y = 0; y < ch; y += sy_step) {
                                const uint8_t* sr = src_ptr + size_t(y) * size_t(src_pitch);
                                const uint8_t* dr = dst_bgra.data() + size_t(y) * size_t(dst_pitch);
                                if (frame_is_hdr) {
                                    const __fp16* sf = reinterpret_cast<const __fp16*>(sr);
                                    const __fp16* df = reinterpret_cast<const __fp16*>(dr);
                                    for (int x = 0; x < cw; x += sx_step) {
                                        for (int c = 0; c < 3; ++c) {
                                            const double ps = hexen_hdr::scrgb_to_perceptual_01(float(sf[x * 4 + c]), hdr_params.inv_white_scale);
                                            const double pd = hexen_hdr::scrgb_to_perceptual_01(float(df[x * 4 + c]), hdr_params.inv_white_scale);
                                            acc += std::fabs(pd - ps) * 255.0;
                                        }
                                        cnt += 3;
                                    }
                                } else {
                                    for (int x = 0; x < cw; x += sx_step) {
                                        acc += std::abs(int(dr[x * 4 + 0]) - int(sr[x * 4 + 0])) +
                                               std::abs(int(dr[x * 4 + 1]) - int(sr[x * 4 + 1])) +
                                               std::abs(int(dr[x * 4 + 2]) - int(sr[x * 4 + 2]));
                                        cnt += 3;
                                    }
                                }
                            }
                            if (cnt > 0) mean_abs_delta = acc / double(cnt);
                        }

                        if (!using_test_synth && !gpu_frame) ctx->Unmap(staging.Get(), 0);

                        // Late admission overlaps the previous Present with capture,
                        // inference and CPU composition. Never wait with a mapped input.
                        const double slot_need=st.slot_probe ? now_ms() : 0;
                        const double admission_begin=refresh_during_copy && (sess_enabled || st.service_budget) &&
                            admission.event && !admission.admitted ? now_ms() : 0.;
                        if (!lens_only && !using_test_synth) {
                            if (defer) ++sess_tel.readbacks.deferred_admissions;
                            acquire_present(true);
                        }
                        const double tp0 = now_ms();
                        HRESULT phr = S_OK;
                        if (lens_only) {
                            publish_lens();
                            first_present_committed=true; // static frame reuse, no full-screen upload
                            consecutive_recoveries=0;
                            last_present_wall_ms=tp0;
                            if(sess_enabled) present_at=tp0;
                        } else if (using_test_synth) {
                            if (st.test_synth_present) st.test_synth_present(synth_src_ptr,aligned.accept);
                            st.presented_frames.fetch_add(1, std::memory_order_relaxed);
                            first_present_committed = true;
                        } else {
                            const bool mark_gate=st.gate_ms>=0 && async_readback && readback.stall &&
                                (!st.gate_pressure || readbacks.limited()) && readbacks.allow_upload(st.gate_load);
                            {
                                ComPtr<ID3D11Texture2D> back;
#ifdef HEXEN_SCANOUT_LAB
                                if (scanout) {
                                    if (!scanout_back && scanout->acquire(0,scanout_back,scanout_view)!=WAIT_OBJECT_0)
                                        throw std::runtime_error("No initial scanout buffer");
                                    back=scanout_back;
                                } else
#endif
                                hr_check(swapchain->GetBuffer(0, IID_PPV_ARGS(back.GetAddressOf())), "GetBuffer(0)");
                                if (st.readback_trace) readbacks.trace_upload(ctx.Get());
                                if (gpu_frame) {
                                    gpu->finish(back.Get(),have_edit?cur_eff.get():nullptr,aligned,
                                                boost*strength/255.f,pv.surface_lock,st.regional_motion,hud_guard_cur,
                                                now_ms(),elastic_ctrl.source_period_ms(),
                                                front_ms+hex_ms+back_ms,local_motion,scanout_view);
                                    close_winrt(frame);
                                    comp_ms=now_ms()-tp0;
                                    if (gen!=st.target_generation.load() || !st.should_capture.load() || !st.enabled.load()) continue;
                                } else {
                                    if (opaque_chain && (gen!=st.target_generation.load() ||
                                        !st.should_capture.load() || !st.enabled.load())) continue;
                                    upload_ctx->UpdateSubresource(back.Get(), 0, nullptr, dst_bgra.data(), UINT(dst_pitch), 0);
                                }
                                if (mark_gate && !st.gate_after_present) readbacks.mark_upload();
                            }
                            if (sess_enabled || readback.depth==-1) present_at=now_ms();
                            // Isolate submission timing without changing chain geometry, queue depth
                            // or capture. A fallback always uses its ordinary presentation policy.
                            const bool trial=opaque_chain && !st.sync_mode.load(std::memory_order_relaxed);
                            if (trial && st.opaque_flush) upload_ctx->Flush();
                            const UINT present_sync_interval =
                                (recording || (trial && st.opaque_immediate) ||
                                 (st.present_mailbox && !st.sync_mode.load(std::memory_order_relaxed))) ? 0u : 1u;
                            const bool probe=st.presentation_probe && sess_enabled &&
                                             sess_tel.presentation_samples.size()<90000;
                            LARGE_INTEGER begin_call{},end_call{};
                            if (probe) QueryPerformanceCounter(&begin_call);
#ifdef HEXEN_SCANOUT_LAB
                            if (scanout) {
                                phr=scanout->present(++scanout_id);
                                scanout_back.Reset();
                                scanout_view.Reset();
                            } else
#endif
                            phr = swapchain->Present1(present_sync_interval, 0, &present_params);
                            if (probe) {
                                QueryPerformanceCounter(&end_call);
                                UINT submitted=0;
                                HRESULT id_status=swapchain->GetLastPresentCount(&submitted);
                                DXGI_FRAME_STATISTICS_MEDIA m{};
                                HRESULT status=probe_media ? probe_media->GetFrameStatisticsMedia(&m) : E_NOINTERFACE;
                                sess_tel.presentation_samples.push_back({sess_tel.chain_epoch,
                                    begin_call.QuadPart,end_call.QuadPart,phr,id_status,submitted,status,
                                    m.PresentCount,m.PresentRefreshCount,m.SyncRefreshCount,
                                    m.SyncQPCTime.QuadPart,int(m.CompositionMode)});
                            }
                            if (phr==S_OK && opaque_chain) ++sess_tel.opaque_frames;
                            admission.presented();
                            const double tp1_chk = now_ms();
                            if (phr==S_OK && st.gate_hybrid && async_readback && first_present_committed)
                                readbacks.refresh_budget.observe_gap(tp1_chk-last_present_wall_ms,
                                    !use_latched_staging_only,sess_tel.readbacks);
                            if (phr==S_OK && st.readback_trace) readbacks.trace_presentation(ctx.Get());
                            if (phr==S_OK && mark_gate && st.gate_after_present) readbacks.mark_upload();
                            if (phr==S_OK && !use_latched_staging_only && readbacks.upload_gate.budget.hold) {
                                ++sess_tel.readbacks.gate_skipped;
                                readbacks.upload_gate.budget.presented();
                            } else if (phr==S_OK && (st.gate_guard || st.gate_rescue || st.gate_hybrid) && !use_latched_staging_only &&
                                       stage.pre_wait>=1 && tp1_chk-last_present_wall_ms>=80.) {
                                // Even a signalled upload can precede an extreme gap.
                                readbacks.upload_gate.spike(sess_tel.readbacks);
                            }
                            if (!gpu_frame && async_readback && !use_latched_staging_only && readback.depth==-1)
                                readbacks.observe(mapped_at-t_frame0+stage.pre_wait,tp1_chk-present_at);
                            if (!gpu_frame && sess_enabled && phr==S_OK && async_readback && readback.stall &&
                                !use_latched_staging_only && readback.depth==-1 && mapped_at>=t_frame0) {
                                auto& stats=sess_tel.readbacks;
                                const double cost=mapped_at-t_frame0+stage.pre_wait;
                                if (stats.load_trace.size()<90000)
                                    stats.load_trace.push_back({sess_tel.elapsed_s(),cost,stage.pre_wait,int(readbacks.load.state)});
                                readbacks.load.observe(cost,tp1_chk-present_at,stats,st.gate_load_hold);
                                if (st.gate_load && !readbacks.allow_upload(true))
                                    readbacks.upload_gate.discard_marker();
                            }
                            if (phr == DXGI_ERROR_WAS_STILL_DRAWING) {
                                st.present_busy.fetch_add(1, std::memory_order_relaxed);
                            } else if (phr == DXGI_STATUS_OCCLUDED) {
                                st.present_occluded.fetch_add(1, std::memory_order_relaxed);
                                was_present_occluded = true;
                                last_present_wall_ms = tp1_chk;
                                if (++occ_streak >= 3) maybe_warn_fse("DXGI_STATUS_OCCLUDED");
                            } else {
                                hr_check(phr, "Present1");
                                occ_streak = 0;
                                consecutive_recoveries = 0;
                                last_present_wall_ms = tp1_chk;
                                st.presented_frames.fetch_add(1, std::memory_order_relaxed);
                                acknowledge_test_frame();
                                if (was_present_occluded) {
                                    was_present_occluded = false;
                                    hr_check(dcomp_dev->Commit(), "DComp Commit Unocclude");
                                }
                            }
                            if (phr == S_OK && gen == st.target_generation.load()) {
                                st.last_present_at.store(now_ms());
                                if (!first_present_committed || !st.dcomp_ready.load()) {
                                    hr_check(dcomp_dev->Commit(), "DComp Commit FirstPresent");
                                    first_present_committed = true;
                                    st.presented_generation.store(gen);
                                    st.dcomp_ready.store(true);
                                    PostMessageW(ov_hwnd, WM_OVERLAY_DCOMP_READY, 0, 0);
                                }
                            }
                        }
                        const double tp1 = now_ms();
                        const double pres_ms = tp1 - tp0;
                        const double total_ms = tp1 - t_frame0;
                        pipe.prev_present_ms = tp1;
                        const double age_ms = (pipe.disp_capture_ms > 0.0) ? std::max(0.0, tp1 - pipe.disp_capture_ms) : total_ms;
                        last_aligned_accept = aligned.accept;
                        last_aligned_weight = aligned.weight;
                        if (got_new_ready && (front_ms + hex_ms + back_ms) > 0.5) {
                            elastic_ctrl.observe_work(cur_preset, front_ms + hex_ms + back_ms, comp_ms);
                        }
                        if (rates.observe(tp1,true,phr==S_OK,!aligned.accept,pipe.disp_seq,qnn_ms>0)) publish_rates();
                        if (gap_refresh && drain_only && got_new_ready && phr==S_OK) ++pipe.gap_presents;
                        if (phr==S_OK && sess_tel.redraw_study.start)
                            sess_tel.redraw_study.published(tp1,staged_source,pipe.disp_capture_ms,
                                got_new_ready && aligned.accept && qnn_ms>0,late_redraw && drain_only && got_new_ready);
                        if (refresh_during_copy && drain_only && got_new_ready && phr==S_OK) {
                            auto& stats=sess_tel.readbacks;
                            ++stats.refreshes;
                            if (late_redraw) ++stats.late_redraws;
                            if (readback.budget) {
                                auto& budget=readbacks.refresh_budget;
                                const double blocked=redraw_slot_wait+(admission_begin>0 ? tp0-admission_begin : 0.);
                                const double elapsed=tp1-t3+redraw_slot_wait;
                                budget.published(tp1,elapsed,readback.queue>0 && admission.event,
                                                 st.service_budget ? blocked : 0.);
                                if (sess_enabled || st.balance_tail) {
                                    budget.tracked_request=readbacks.pending_since();
                                    budget.tracked_present=tp1;
                                    if (sess_enabled && stats.redraw_trace.size()<90000) {
                                        stats.redraw_trace.push_back({(tp1-sess_tel.start_ms)*.001,
                                            budget.tracked_request ? tp1-budget.tracked_request : -1.,
                                            elapsed-blocked,blocked,budget.resume_ms-tp1,
                                            readbacks.signalled(budget.tracked_request)});
                                    }
                                }
                            }
                            if (sess_enabled && stats.refresh_compose_ms.size()<90000) {
                                stats.refresh_compose_ms.push_back(comp_ms);
                                stats.refresh_upload_ms.push_back(present_at-tp0);
                            }
                        }
                        if (phr==S_OK && !view_only_recompose && st.calibrated_idx.load()>=0)
                            model->governor.observe(tp1,age_ms,!aligned.accept);
                        if (sess_enabled) {
                            if (phr==S_OK && !using_test_synth) {
                                record_stages(tp0,tp1,comp_ms,age_ms);
                                if (aligned.accept && sess_tel.request_ages.size()<90000) {
                                    const auto it=sess_tel.requested_at.find(pipe.disp_capture_ms);
                                    if (it!=sess_tel.requested_at.end())
                                        sess_tel.request_ages.push_back(tp1-it->second);
                                }
                                sess_tel.record_alignment(aligned,got_new_ready);
                                if (hex.is_unified && aligned.accept)
                                    sess_tel.record_delivery(tp1,pipe.display_time,got_new_ready && qnn_ms>0);
                            }
                            if (phr==S_OK && !use_latched_staging_only && pipe.dispatch_ms.size()<20000)
                                pipe.dispatch_ms.push_back(total_ms);
                            if (phr==S_OK && st.calibrated_idx.load()>=0) ++sess_tel.calibrated_frames[active_preset_tag];
                            sess_tel.record_present(phr, true, pipe.disp_seq, age_ms, qnn_ms, comp_ms, pres_ms,
                                                    pipe.disp_capture_lead_ms, !aligned.accept);
                            if (phr==S_OK && !using_test_synth) {
                                auto& tel=sess_tel;
                                const auto& event=tel.presents.back();
                                if (st.slot_probe && !lens_only)
                                    admission.record_slot(tel.start_ms,t3,slot_need,tp0,
                                        got_new_ready ? pipe.display_time.published : 0,
                                        copy_at ? mapped_at : 0,refresh_during_copy,event.distinct_enhanced && qnn_ms>0,
                                        copy_at ? t_frame0 : 0,got_new_ready ? pipe.display_time : hexen::DeliveryTiming{});
                                const double gap=(event.t_s-tel.previous_success)*1000.;
                                if (tel.previous_success>=0 && gap>50 && tel.long_gaps.size()<90000) {
                                    const double base=tel.start_ms+tel.previous_success*1000.;
                                    tel.long_gaps.push_back({event.t_s,gap,
                                        copy_at ? t_frame0-stage.pre_wait-base : -1.,
                                        copy_at ? mapped_at-base : -1.,
                                        got_new_ready && pipe.display_time.published>0 ? pipe.display_time.published-base : -1.,
                                        tel.cooldown_ms,comp_ms,present_at-tp0,tp1-present_at,
                                        !copy_at,tel.prior_redraw,tel.saw_cooling,tel.listened,
                                        event.distinct_enhanced && qnn_ms>0});
                                }
                                tel.previous_success=event.t_s;
                                tel.prior_redraw=!copy_at;
                                tel.saw_cooling=tel.listened=false;
                                tel.cooldown_ms=0;
                            }
                        }

                        if (recording) {
                            std::lock_guard<std::mutex> g(st.sample_lock);
                            st.samples.push_back(FrameSample{
                                pack_ms, qnn_ms, dec_ms, comp_ms, pres_ms, total_ms,
                                mean_abs_delta, cw, ch, use_native, st.monitor_mode.load()
                            });
                        }

                        ++log_frames;
                        sum_pack += pack_ms; sum_qnn += qnn_ms; sum_dec += dec_ms;
                        sum_comp += comp_ms; sum_pres += pres_ms; sum_tot += total_ms;
                        if ((tp1 - last_log_ms) >= 500.0 && log_frames > 0) {
                            const double inv_s = 1.0 / double(log_frames);
                            const double avg_qnn = sum_qnn * inv_s;
                            const double avg_tot = sum_tot * inv_s;
                            st.live_npu_ms.store(avg_qnn, std::memory_order_relaxed);
                            st.live_total_ms.store(avg_tot, std::memory_order_relaxed);
                            st.live_is_dxgi.store(active_is_dxgi, std::memory_order_relaxed);
                            if (!using_test_synth && !recording && st.thermal_guard.load(std::memory_order_relaxed)) {
                                thermal_gov.observe_qnn(active_preset_cur, avg_qnn);
                                if (last_thermal_sample_ms <= 0.0 || (tp1 - last_thermal_sample_ms) >= 2000.0) {
                                    last_thermal_sample_ms = tp1;
                                    const double sample = st.power_sample_ms.load(std::memory_order_acquire);
                                    const bool fresh = sample > 0 && tp1 - sample < 3000.0;
                                    const double watts = fresh ? st.live_soc_watts.load() : -1.0;
                                    const int ac_now = fresh ? st.live_ac.load() : -1;
                                    const auto td = thermal_gov.evaluate(tp1, watts, ac_now, avg_qnn);
                                    const int prev_ts = st.thermal_state.exchange(int(td.state), std::memory_order_relaxed);
                                    st.thermal_share_cpu.store(td.want_share_cpu, std::memory_order_relaxed);
                                    st.thermal_cap_hz.store(td.cap_npu_hz, std::memory_order_relaxed);
                                    st.thermal_poll_us.store(td.recommended_poll_us, std::memory_order_relaxed);
                                    hex.set_async_duty_mode(td.want_duty_cycle);
                                    if (prev_ts != int(td.state) && td.state != overlay_extras::ThermalState::Cool) {
                                        st.set_toast(td.state == overlay_extras::ThermalState::Hot
                                            ? "Thermal guard: Hot (45 Hz NPU + Duty)"
                                            : "Thermal guard: Warm (60 Hz NPU + Duty)");
                                    }
                                }
                            }
                            const uint64_t cur_pub = pipe.published_effects_atomic.load(std::memory_order_relaxed);
                            const double dt_hz = (tp1 - last_npu_hz_ms) * 0.001;
                            if (dt_hz >= 0.45) {
                                st.live_sync_gop.store(0,std::memory_order_relaxed);
                                st.live_npu_hz.store(double(cur_pub>=last_pub_effects ? cur_pub-last_pub_effects : cur_pub) / dt_hz, std::memory_order_relaxed);
                                last_pub_effects = cur_pub;
                                last_npu_hz_ms = tp1;
                            }
                            const bool auto_now = st.auto_preset.load(std::memory_order_relaxed);
                            if (auto_now != prev_auto_preset_state) {
                                prev_auto_preset_state = auto_now;
                                auto_gov.reset();
                            }
                            if (!lens_only && auto_now && st.calibrated_idx.load()<0 && hex.is_unified && !recording && !view_only_recompose) {
                                const int nxt_p = auto_gov.evaluate(hex.unified_presets, active_preset_cur, false,
                                                                    avg_qnn, avg_tot, tp1);
                                if (nxt_p >= 0 && nxt_p != active_preset_cur) {
                                    st.active_preset_idx.store(nxt_p, std::memory_order_release);
                                    st.set_toast("Auto -> " + hex.unified_presets[size_t(nxt_p)].short_label);
                                    log_status(st, "Auto-Cadence Governor stepped preset");
                                }
                            }
                        }
                        if ((tp1 - last_log_ms) >= 2500.0 && log_frames > 0) {
                            if (!quiet_logs) {
                                const double inv = 1.0 / double(log_frames);
                                const double fps = double(log_frames) * 1000.0 / (tp1 - last_log_ms);
                                std::fprintf(stderr,
                                             "[overlay] %dx%d %s [ASYNC/%s] | %.1f FPS | disp=%.2f ms (comp=%.2f pres=%.2f | npu: front=%.2f hex=%.2f back=%.2f)\n",
                                             cw, ch, use_native ? "native" : "fast", active_is_dxgi ? "DXGI" : "WGC", fps,
                                             sum_tot * inv, sum_comp * inv, sum_pres * inv,
                                             sum_pack * inv, sum_qnn * inv, sum_dec * inv);
                                std::fflush(stderr);
                            }
                            last_log_ms = tp1;
                            log_frames = 0;
                            sum_pack = sum_qnn = sum_dec = sum_comp = sum_pres = sum_tot = 0.0;
                        }
                        continue;
                    }
                    pipe.flush();
                    if (reuse_sync_edit) note_npu_idle();
                    else if (!hex.is_unified) idle_timer.reset();
                    if (!hex.is_unified && !reuse_sync_edit && st.relax_idle_power.load(std::memory_order_relaxed)) {
                        const bool was_rel = hex.is_idle_power_relaxed();
                        hex.set_idle_power_relaxed(false);
                        if (was_rel && !hex.is_idle_power_relaxed()) {
                            st.idle_restore_transitions.fetch_add(1, std::memory_order_relaxed);
                        }
                    }

                    if (hex.is_unified) {
                        const int pidx = dispatched_preset;
                        const bool is_4k_tile = hex.unified_presets[size_t(pidx)].is_tile_ref;
                        int out_gidx = last_sync_out_gidx;
                        if (!reuse_sync_edit) {
                            const auto votes = frame_power(st, false);
                            if (is_4k_tile) {
                                st.set_toast("Computing " + hex.unified_presets[size_t(pidx)].short_label +
                                             " on Hexagon V" + std::to_string(hex.detected_htp_arch) + "...");
                                if (st.panel_ptr) st.panel_ptr->repaint();
                            }
                            engine.recurrence.at=t_frame0;
                            engine.sync_wp_cfg = {wp_mode_cur, wp_pct_cur};
                            out_gidx = engine.run_unified_infer_sync(
                                pidx, src_ptr, cw, ch, src_pitch, temporal, pool,
                                pack_ms, qnn_ms, dec_ms, st.npu_calls,
                                nullptr, nullptr, nullptr, nullptr,
                                st.legacy_bridge.load(std::memory_order_relaxed), true, &votes,
                                frame_is_hdr ? &hdr_params : nullptr);
                            st.live_wp_pct.store(engine.live_sync_wp_pct, std::memory_order_relaxed);
                            if (qnn_ms > 0) idle_timer.reset();
                            else note_npu_idle();
                            last_sync_out_gidx = out_gidx;
                            if (is_4k_tile) {
                                char tb[96];
                                std::snprintf(tb, sizeof(tb), "%s Ready (%.0f ms NPU)",
                                              hex.unified_presets[size_t(pidx)].short_label.c_str(), qnn_ms);
                                st.set_toast(tb);
                                if (st.panel_ptr) st.panel_ptr->repaint();
                            }
                        }
                        engine.compose_unified_sync(out_gidx, src_ptr, src_pitch,
                                                    dst_bgra.data(), dst_pitch,
                                                    strength, boost, use_native, pool, comp_ms, split_x, pv_ptr,
                                                    frame_is_hdr ? &hdr_params : nullptr);
                        if (st.snapshot_requested.exchange(false, std::memory_order_acq_rel)) {
                            if (split_mode_cur > 0) {
                                std::vector<uint8_t> snap_enh(size_t(ch) * size_t(dst_pitch));
                                overlay_extras::OverlayPostView clean_pv{};
                                clean_pv.hud_guard = hud_guard_cur;
                                clean_pv.image = pv.image;
                                clean_pv.xray_mode = xray_mode_cur;
                                double dummy_cm = 0.0;
                                engine.compose_unified_sync(out_gidx, src_ptr, src_pitch,
                                                            snap_enh.data(), dst_pitch,
                                                            strength, boost, use_native, pool, dummy_cm, 0,
                                                            clean_pv.has_post_pass() || clean_pv.image.active() ? &clean_pv : nullptr,
                                                            frame_is_hdr ? &hdr_params : nullptr);
                                launch_snapshot_trio(src_ptr, src_pitch, snap_enh.data(), dst_pitch, cw, ch, active_preset_tag,
                                                     frame_is_hdr, hdr_params.inv_white_scale);
                            } else {
                                launch_snapshot_trio(src_ptr, src_pitch, dst_bgra.data(), dst_pitch, cw, ch, active_preset_tag,
                                                     frame_is_hdr, hdr_params.inv_white_scale);
                            }
                        }
                        if(!lens_only) engine.inspect_foveation(cur_cfg_key.foveation,dst_bgra.data(),dst_pitch,pool,nullptr,frame_is_hdr?&hdr_params:nullptr);
                    } else for (int p = 0; p < passes; ++p) {
                        const uint8_t* cur_src = (p == 0) ? src_ptr : pass_bgra.data();
                        const int cur_pitch = (p == 0) ? src_pitch : dst_pitch;
                        const bool is_last_pass = (p + 1 == passes);

                        const double t0 = now_ms();
                        if (frame_is_hdr && engine.teacher) {
                            engine.teacher->configure(cw, ch);
                            engine.teacher->downsample_proxy_rgba16f(cur_src, cur_pitch, engine.teacher->slot(0).proxy, hdr_params.inv_white_scale, pool);
                            engine.teacher->run_front_core(engine.teacher->slot(0), hex.packed_ptr(), pool);
                        } else if (frame_is_hdr) {
                            conv_bgra8_buf.resize(size_t(ch) * size_t(cw) * 4u);
                            hexen_hdr::tonemap_rgba16f_to_bgra8_srgb_neon(cur_src, cur_pitch, conv_bgra8_buf.data(), cw * 4, cw, ch, hdr_params.inv_white_scale);
                            engine.pack_bgra_any(conv_bgra8_buf.data(), cw, ch, cw * 4, hex.packed_ptr(), hex.s2d_ptr(), pool);
                        } else {
                            engine.pack_bgra_any(cur_src, cw, ch, cur_pitch, hex.packed_ptr(), hex.s2d_ptr(), pool);
                        }
                        const double t1 = now_ms();
                        hex.execute();
                        st.npu_calls.fetch_add(1, std::memory_order_relaxed);
                        const double t2 = now_ms();
                        engine.decode_and_stabilize(hex.out_ptr(), hex.out_scale, hex.out_zp,
                                                    hex.s2d_ptr(), p == 0 ? temporal : 0.0f, pool);
                        const double t3 = now_ms();
                        if (frame_is_hdr && engine.teacher) {
                            engine.teacher->compose_slot_rgba16f(engine.teacher->slot(0), cur_src, cur_pitch,
                                                                 dst_bgra.data(), dst_pitch, strength, boost, use_native,
                                                                 hdr_params, pool, is_last_pass ? split_x : 0,
                                                                 is_last_pass ? pv_ptr : nullptr);
                        } else if (frame_is_hdr) {
                            lens_bgra_scratch.resize(size_t(ch) * size_t(cw) * 4u);
                            if (use_native) engine.compose_native_full(conv_bgra8_buf.data(), cw * 4, lens_bgra_scratch.data(), cw * 4, strength, boost, pool, is_last_pass ? split_x : 0, is_last_pass ? pv_ptr : nullptr);
                            else engine.compose_fast(conv_bgra8_buf.data(), cw * 4, lens_bgra_scratch.data(), cw * 4, strength, boost, pool, is_last_pass ? split_x : 0, is_last_pass ? pv_ptr : nullptr);
                            hexen_hdr::convert_bgra8_srgb_to_rgba16f_scrgb_neon(lens_bgra_scratch.data(), cw * 4, dst_bgra.data(), dst_pitch, cw, ch, hdr_params.sdr_white_scale);
                        } else if (use_native) {
                            engine.compose_native_full(cur_src, cur_pitch, dst_bgra.data(), dst_pitch,
                                                       strength, boost, pool, is_last_pass ? split_x : 0,
                                                       is_last_pass ? pv_ptr : nullptr);
                        } else {
                            engine.compose_fast(cur_src, cur_pitch, dst_bgra.data(), dst_pitch,
                                                strength, boost, pool, is_last_pass ? split_x : 0,
                                                is_last_pass ? pv_ptr : nullptr);
                        }
                        const double t4 = now_ms();

                        pack_ms += (t1 - t0);
                        qnn_ms += (t2 - t1);
                        dec_ms += (t3 - t2);
                        comp_ms += (t4 - t3);

                        if (!is_last_pass) {
                            pass_bgra = dst_bgra;
                        } else if (st.snapshot_requested.exchange(false, std::memory_order_acq_rel)) {
                            launch_snapshot_trio(src_ptr, src_pitch, dst_bgra.data(), dst_pitch, cw, ch, active_preset_tag,
                                                 frame_is_hdr, hdr_params.inv_white_scale);
                        }
                    }

                    double mean_abs_delta = 0.0;
                    if (recording) {
                        double acc = 0.0;
                        uint64_t cnt = 0;
                        const int sy_step = std::max(1, ch / 36);
                        const int sx_step = std::max(1, cw / 64);
                        for (int y = 0; y < ch; y += sy_step) {
                            const uint8_t* sr = src_ptr + size_t(y) * size_t(src_pitch);
                            const uint8_t* dr = dst_bgra.data() + size_t(y) * size_t(dst_pitch);
                            if (frame_is_hdr) {
                                const __fp16* sf = reinterpret_cast<const __fp16*>(sr);
                                const __fp16* df = reinterpret_cast<const __fp16*>(dr);
                                for (int x = 0; x < cw; x += sx_step) {
                                    for (int c = 0; c < 3; ++c) {
                                        const double ps = hexen_hdr::scrgb_to_perceptual_01(float(sf[x * 4 + c]), hdr_params.inv_white_scale);
                                        const double pd = hexen_hdr::scrgb_to_perceptual_01(float(df[x * 4 + c]), hdr_params.inv_white_scale);
                                        acc += std::fabs(pd - ps) * 255.0;
                                    }
                                    cnt += 3;
                                }
                            } else {
                                for (int x = 0; x < cw; x += sx_step) {
                                    acc += std::abs(int(dr[x * 4 + 0]) - int(sr[x * 4 + 0])) +
                                           std::abs(int(dr[x * 4 + 1]) - int(sr[x * 4 + 1])) +
                                           std::abs(int(dr[x * 4 + 2]) - int(sr[x * 4 + 2]));
                                    cnt += 3;
                                }
                            }
                        }
                        if (cnt > 0) mean_abs_delta = acc / double(cnt);
                    }

                    if(!using_test_synth) ctx->Unmap(staging.Get(), 0);

                    // Delay the real key only through DXGI's bounded flip interval.
                    // Never sleep the inference worker to manufacture an intermediate frame.
                    if (sync_interpolate && !midpoint_failed && !lens_only && !recording &&
                        !admission.recovering && t_frame0>=protect_real_until &&
                        !using_test_synth && !reuse_sync_edit && !view_only_recompose && !pixels_unchanged &&
                        admission.event && readback.queue==2 && st.enabled && st.should_capture &&
                        gen==st.target_generation.load() && first_present_committed && !was_present_occluded) {
                        double gap=0, period=0, remaining=0;
                        const auto start=now_ms();
                        bool ready=midpoint_history.make(dst_bgra,cw,ch,frame_is_hdr,hdr_params.inv_white_scale,
                                                          gen,start,pool,gap);
                        ++sess_tel.midpoint_checks;
                        sess_tel.midpoint_stats=midpoint_history.stats;
                        sess_tel.midpoint_ms+=now_ms()-start;
                        if (ready && query_dcomp_vblank(period,remaining) && gap>=2*period &&
                            st.enabled && st.should_capture && gen==st.target_generation.load() &&
                            wants_midpoints() && admission.try_redraw()) {
                            const UINT hold=UINT(std::clamp(std::lround(.5*gap/period),1L,2L));
                            ComPtr<ID3D11Texture2D> middle;
                            hr_check(swapchain->GetBuffer(0,IID_PPV_ARGS(middle.GetAddressOf())),"Midpoint buffer");
                            upload_ctx->UpdateSubresource(middle.Get(),0,nullptr,midpoint_history.output.data(),
                                                          UINT(dst_pitch),0);
                            const auto intermediate=swapchain->Present1(hold,0,&present_params);
                            admission.presented();
                            if (intermediate==S_OK) ++sess_tel.midpoint_frames;
                            else {
                                midpoint_history.reset();
                                ++sess_tel.midpoint_errors;
                                if (FAILED(intermediate)) midpoint_failed=true;
                            }
                        }
                    } else midpoint_history.reset();
                    if (!lens_only && !using_test_synth) admission.acquire(sess_enabled,sess_tel.start_ms,true);
                    if (opaque_chain && (gen!=st.target_generation.load() ||
                        !st.should_capture || !st.enabled || !wants_midpoints())) continue;
                    const double tp0 = now_ms();
                    if (!lens_only && !using_test_synth) {
                        ComPtr<ID3D11Texture2D> back;
                        hr_check(swapchain->GetBuffer(0, IID_PPV_ARGS(back.GetAddressOf())), "GetBuffer(0)");
                        upload_ctx->UpdateSubresource(back.Get(), 0, nullptr, dst_bgra.data(), UINT(dst_pitch), 0);
                    }
                    if (sess_enabled) present_at=now_ms();
                    const HRESULT phr = (lens_only || using_test_synth) ? S_OK : swapchain->Present1(recording ? 0u : 1u, 0, &present_params);
                    if (!lens_only && !using_test_synth) admission.presented();
                    if (phr==S_OK && opaque_chain) ++sess_tel.opaque_frames;
                    if (phr!=S_OK || admission.recovering) midpoint_history.reset();
                    if (sync_interpolate && admission.recovering) protect_real_until=now_ms()+500;
                    const double tp1 = now_ms();
                    if (lens_only) {
                        publish_lens();
                        first_present_committed=true;
                        consecutive_recoveries=0;
                        last_present_wall_ms=tp1;
                    } else if (phr == DXGI_ERROR_WAS_STILL_DRAWING) {
                        st.present_busy.fetch_add(1, std::memory_order_relaxed);
                    } else if (phr == DXGI_STATUS_OCCLUDED) {
                        st.present_occluded.fetch_add(1, std::memory_order_relaxed);
                        was_present_occluded = true;
                        last_present_wall_ms = tp1;
                        if (++occ_streak >= 3) maybe_warn_fse("DXGI_STATUS_OCCLUDED");
                    } else {
                        hr_check(phr, "Present1");
                        occ_streak = 0;
                        consecutive_recoveries = 0;
                        last_present_wall_ms = tp1;
                        st.presented_frames.fetch_add(1, std::memory_order_relaxed);
                        acknowledge_test_frame();
                        if (was_present_occluded) {
                            was_present_occluded = false;
                            hr_check(dcomp_dev->Commit(), "DComp Commit Unocclude");
                        }
                    }
                    if (!lens_only && !using_test_synth && phr == S_OK && gen == st.target_generation.load()) {
                        st.last_present_at.store(now_ms());
                        if (!first_present_committed || !st.dcomp_ready.load()) {
                            hr_check(dcomp_dev->Commit(), "DComp Commit FirstPresent");
                            first_present_committed = true;
                            st.presented_generation.store(gen);
                            st.dcomp_ready.store(true);
                            PostMessageW(ov_hwnd, WM_OVERLAY_DCOMP_READY, 0, 0);
                        }
                    }
                    const double total_ms = tp1 - t_frame0;
                    const double pres_ms = tp1 - tp0;
                    if (phr==S_OK && !view_only_recompose && st.calibrated_idx.load()>=0)
                        model->governor.observe(tp1,total_ms,false);
                    if (rates.observe(tp1,false,phr==S_OK,false,0,!reuse_sync_edit && qnn_ms>0)) publish_rates();
                    if (frame_deadline && !reuse_sync_edit && !engine.reused_sync_first_only && qnn_ms > 0 && phr == S_OK)
                        st.deadline_state.store(hex.observe_deadline(frame_deadline, tp0 - t_frame0, qnn_ms),
                                                std::memory_order_relaxed);
                    if (sess_enabled) {
                        if (phr==S_OK && st.calibrated_idx.load()>=0) ++sess_tel.calibrated_frames[active_preset_tag];
                        if (phr==S_OK) record_stages(tp0,tp1,comp_ms,total_ms);
                        sess_tel.record_present(phr, false, 0, total_ms, qnn_ms, comp_ms, pres_ms, capture_lead);
                    }

                    if (recording) {
                        std::lock_guard<std::mutex> g(st.sample_lock);
                        st.samples.push_back(FrameSample{
                            pack_ms, qnn_ms, dec_ms, comp_ms, pres_ms, total_ms,
                            mean_abs_delta, cw, ch, use_native, st.monitor_mode.load()
                        });
                    }

                    ++log_frames;
                    sum_pack += pack_ms; sum_qnn += qnn_ms; sum_dec += dec_ms;
                    sum_comp += comp_ms; sum_pres += pres_ms; sum_tot += total_ms;
                    if (qnn_ms>0 && !reuse_sync_edit) {
                        double work=st.fallback_gop.load(std::memory_order_relaxed);
                        if (hex.is_unified) {
                            const auto& pr=engine.working(dispatched_preset);
                            work=engine.reused_sync_first_only && pr.is_2x && !pr.is_tile_ref ?
                                hex.unified_graphs[pr.pass2_idx].gop : pr.gop;
                        }
                        sync_work.add(qnn_ms,work);
                    }
                    if (!view_only_recompose && (log_frames == 1 || force_sync_preset)) {
                        st.live_npu_ms.store(qnn_ms, std::memory_order_relaxed);
                        st.live_total_ms.store(total_ms, std::memory_order_relaxed);
                        st.live_is_dxgi.store(active_is_dxgi, std::memory_order_relaxed);
                    }
                    if ((tp1 - last_log_ms) >= 500.0 && log_frames > 0) {
                        const double inv_s = 1.0 / double(log_frames);
                        st.live_sync_gop.store(sync_work.mean_gop(),std::memory_order_relaxed);
                        const double avg_qnn = sum_qnn * inv_s;
                        const double avg_tot = sum_tot * inv_s;
                        st.live_npu_hz.store(sync_work.hz(tp1-last_log_ms), std::memory_order_relaxed);
                        if (!view_only_recompose) {
                            st.live_npu_ms.store(sync_work.mean_ms(), std::memory_order_relaxed);
                            st.live_total_ms.store(avg_tot, std::memory_order_relaxed);
                        }
                        st.live_is_dxgi.store(active_is_dxgi, std::memory_order_relaxed);
                        const bool auto_now = st.auto_preset.load(std::memory_order_relaxed);
                        if (auto_now != prev_auto_preset_state) {
                            prev_auto_preset_state = auto_now;
                            auto_gov.reset();
                        }
                        if (!lens_only && auto_now && st.calibrated_idx.load()<0 && hex.is_unified && !recording) {
                            const int nxt_p = auto_gov.evaluate(hex.unified_presets, active_preset_cur, true,
                                                                avg_qnn, avg_tot, tp1);
                            if (nxt_p >= 0 && nxt_p != active_preset_cur) {
                                st.active_preset_idx.store(nxt_p, std::memory_order_release);
                                st.set_toast("Auto -> " + hex.unified_presets[size_t(nxt_p)].short_label);
                                log_status(st, "Auto-Cadence Governor stepped preset");
                            }
                        }
                    }
                    if ((tp1 - last_log_ms) >= 2500.0 && log_frames > 0) {
                        if (!quiet_logs) {
                            const double inv = 1.0 / double(log_frames);
                            const double fps = double(log_frames) * 1000.0 / (tp1 - last_log_ms);
                            std::fprintf(stderr,
                                         "[overlay] %dx%d %s [SYNC/%s] | %.1f FPS | total=%.2f ms (pack=%.2f qnn=%.2f dec=%.2f comp=%.2f pres=%.2f)\n",
                                         cw, ch, use_native ? "native" : "fast640", active_is_dxgi ? "DXGI" : "WGC", fps,
                                         sum_tot * inv, sum_pack * inv, sum_qnn * inv, sum_dec * inv, sum_comp * inv, sum_pres * inv);
                            std::fflush(stderr);
                        }
                        last_log_ms = tp1;
                        log_frames = 0;
                        sync_work={};
                        sum_pack = sum_qnn = sum_dec = sum_comp = sum_pres = sum_tot = 0.0;
                    }
                }
#ifdef HEXEN_SCANOUT_LAB
                if (scanout) scanout->drain();
#endif
            } catch (const std::exception& rec_ex) {
#ifdef HEXEN_SCANOUT_LAB
                if (st.scanout) throw;
#endif
                if (st.opaque_active.exchange(false)) {
                    ++sess_tel.opaque_fallbacks;
                    opaque_failed=true;
                }
                st.dcomp_ready.store(false, std::memory_order_release);
                st.capture_error(rec_ex.what());
                PostMessageW(st.overlay_hwnd, WM_OVERLAY_APPLY_STATE, 0, 0);
                // Display recovery reuses the current model. A double load
                // failure must go straight to the outer worker shutdown path.
                if (!model) throw;
                pipe.flush();
                if (st.stop.load(std::memory_order_acquire)) break;
                ++consecutive_recoveries;
                st.recovery_events.fetch_add(1, std::memory_order_relaxed);
                if (!quiet_logs) {
                    std::fprintf(stderr, "[overlay] Display/DXGI reset (%s) — auto-recovering (#%d, Hexagon stays hot)...\n",
                                 rec_ex.what(), consecutive_recoveries);
                    std::fflush(stderr);
                }
                if (consecutive_recoveries >= 15) {
                    throw;
                }
                for (int sl = 0; sl < 10 && !st.stop.load(std::memory_order_acquire); ++sl) {
                    Sleep(25);
                }
            }
        }
        const Json worker_async_stats = pipe.telemetry_json();
        pipe.shutdown();
        st.join_snapshot_thread();
        if (sess_enabled && model) {
            sess_tel.write_report(st.session_log_path, st, model->hex, last_known_w, last_known_h, &worker_async_stats);
            if (!quiet_logs) {
                std::fprintf(stderr, "[overlay] Wrote sustained session log -> %s (%.1f s)\n",
                             st.session_log_path.string().c_str(), sess_tel.elapsed_s());
                std::fflush(stderr);
            }
        }
    } catch (const std::exception& ex) {
        st.worker_error = ex.what();
        std::fprintf(stderr, "[overlay] Worker error: %s\n", ex.what());
        std::fflush(stderr);
        st.stop.store(true, std::memory_order_release);
        st.notify_worker();
        if (!quiet_logs && st.overlay_hwnd) {
            PostMessageW(st.overlay_hwnd, WM_CLOSE, 0, 0);
        }
    } catch (...) {
        st.worker_error = "unknown non-std exception";
        std::fprintf(stderr, "[overlay] Worker error: unknown non-std exception\n");
        std::fflush(stderr);
        st.stop.store(true, std::memory_order_release);
        st.notify_worker();
        if (!quiet_logs && st.overlay_hwnd) {
            PostMessageW(st.overlay_hwnd, WM_CLOSE, 0, 0);
        }
    }
    if (SUCCEEDED(ro)) RoUninitialize();
}

// -----------------------------------------------------------------------------
// Synthetic Animated Window for Automated --self-test Verification
// -----------------------------------------------------------------------------
struct SelfTestScene {
    uint32_t tick = 0;
    std::vector<uint32_t> pixels;
    static constexpr int kBufW = 320;
    static constexpr int kBufH = 180;

    void paint(HWND hwnd) {
        PAINTSTRUCT ps{};
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT rc{};
        GetClientRect(hwnd, &rc);
        const int cw = std::max(1, int(rc.right - rc.left));
        const int ch = std::max(1, int(rc.bottom - rc.top));
        if (pixels.size() != size_t(kBufW) * size_t(kBufH)) {
            pixels.resize(size_t(kBufW) * size_t(kBufH));
        }
        // Rich lighting scene rendered at 320x180 (<0.1 ms on UI thread) and StretchDIBits-scaled to client rect
        const int phase = int((tick * 5) % uint32_t(kBufW));
        for (int y = 0; y < kBufH; ++y) {
            const float ny = float(y) / float(kBufH);
            const float dy = ny - 0.45f;
            const float dy2 = dy * dy;
            uint32_t* row = pixels.data() + size_t(y) * size_t(kBufW);
            for (int x = 0; x < kBufW; ++x) {
                const float nx = float(x) / float(kBufW);
                const float dx = float(x - phase) / float(kBufW);
                const float d2 = (dx * dx + dy2) * 14.0f;
                const float spot = 1.0f / (1.0f + d2 + 0.5f * d2 * d2);
                const bool seam = ((x + y) % 24 == 0) || (std::abs(x - kBufW / 2) <= 1);
                float r = 0.14f + 0.50f * spot + 0.16f * nx;
                float g = 0.16f + 0.45f * spot + 0.14f * (1.0f - ny);
                float b = 0.22f + 0.42f * spot + 0.20f * ny;
                if (seam) { r *= 0.35f; g *= 0.35f; b *= 0.38f; }
                const uint32_t ri = uint32_t(std::clamp(int(r * 255.0f), 0, 255));
                const uint32_t gi = uint32_t(std::clamp(int(g * 255.0f), 0, 255));
                const uint32_t bi = uint32_t(std::clamp(int(b * 255.0f), 0, 255));
                row[x] = 0xFF000000u | (ri << 16) | (gi << 8) | bi;
            }
        }
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = kBufW;
        bmi.bmiHeader.biHeight = -kBufH; // top-down
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        StretchDIBits(hdc, 0, 0, cw, ch, 0, 0, kBufW, kBufH, pixels.data(), &bmi, DIB_RGB_COLORS, SRCCOPY);
        EndPaint(hwnd, &ps);
    }
};

LRESULT CALLBACK selftest_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
    auto* scene = reinterpret_cast<SelfTestScene*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (!scene) return DefWindowProcW(hwnd, msg, wp, lp);
    if (msg == WM_TIMER && wp == TIMER_SELFTEST_ANIM_ID) {
        ++scene->tick;
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }
    if (msg == WM_PAINT) {
        scene->paint(hwnd);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

Json summarize_phase(const std::vector<FrameSample>& s) {
    std::vector<double> pack, br, bri, qnn, dec, comp, pres, tot, delta;
    int w = 0, h = 0;
    for (const auto& f : s) {
        pack.push_back(f.pack_ms);
        br.push_back(f.bridge_ms);
        bri.push_back(f.bridge_interp_ms);
        qnn.push_back(f.qnn_ms);
        dec.push_back(f.decode_ms);
        comp.push_back(f.compose_ms);
        pres.push_back(f.present_ms);
        tot.push_back(f.total_ms);
        delta.push_back(f.mean_abs_delta);
        w = f.width; h = f.height;
    }
    return Json{
        {"frames", s.size()},
        {"resolution", {w, h}},
        {"pack_ms_med", percentile(pack, 0.5)},
        {"bridge_ms_med", percentile(br, 0.5)},
        {"bridge_interp_ms_med", percentile(bri, 0.5)},
        {"qnn_ms_med", percentile(qnn, 0.5)},
        {"qnn_ms_p95", percentile(qnn, 0.95)},
        {"decode_ms_med", percentile(dec, 0.5)},
        {"compose_ms_med", percentile(comp, 0.5)},
        {"present_ms_med", percentile(pres, 0.5)},
        {"total_ms_med", percentile(tot, 0.5)},
        {"total_ms_p95", percentile(tot, 0.95)},
        {"mean_abs_rgb_delta", percentile(delta, 0.5)},
    };
}

uint64_t fnv1a_64(const void* data, size_t bytes) {
    const auto* p = static_cast<const uint8_t*>(data);
    uint64_t h = 14695981039346656037ull;
    for (size_t i = 0; i < bytes; ++i) {
        h ^= uint64_t(p[i]);
        h *= 1099511628211ull;
    }
    return h;
}

std::string hex64(uint64_t v) {
    std::ostringstream oss;
    oss << std::hex << std::setw(16) << std::setfill('0') << v;
    return oss.str();
}

void fill_synth_bgra(std::vector<uint8_t>& buf, int w, int h, int tick) {
    const int pitch = w * 4;
    buf.resize(size_t(h) * size_t(pitch));
    const float shift_x = float((tick * 13) % std::max(1, w)) / float(w);
    const float shift_y = float((tick * 7) % std::max(1, h)) / float(h);
    const float cx = 0.25f + 0.50f * std::fabs(std::fmod(shift_x * 2.0f, 2.0f) - 1.0f);
    const float cy = 0.25f + 0.50f * std::fabs(std::fmod(shift_y * 2.0f, 2.0f) - 1.0f);
    for (int y = 0; y < h; ++y) {
        const float ny = float(y) / float(h);
        uint8_t* row = buf.data() + size_t(y) * size_t(pitch);
        for (int x = 0; x < w; ++x) {
            const float nx = float(x) / float(w);
            const float dx = nx - cx, dy = ny - cy;
            const float spot = std::exp(-(dx * dx + dy * dy) * 14.0f);
            const bool seam = (((x + tick * 5) + (y + tick * 3)) % 96 < 4) ||
                              (std::abs(x - (w / 2 + ((tick * 11) % 320) - 160)) < 5);
            float r = 0.14f + 0.50f * spot + 0.16f * nx;
            float g = 0.16f + 0.45f * spot + 0.14f * (1.0f - ny);
            float b = 0.22f + 0.42f * spot + 0.20f * ny;
            if (seam) { r *= 0.35f; g *= 0.35f; b *= 0.38f; }
            row[x * 4 + 0] = uint8_t(std::clamp(int(b * 255.0f), 0, 255));
            row[x * 4 + 1] = uint8_t(std::clamp(int(g * 255.0f), 0, 255));
            row[x * 4 + 2] = uint8_t(std::clamp(int(r * 255.0f), 0, 255));
            row[x * 4 + 3] = 255;
        }
    }
}

int run_verify_sync_async(const fs::path& hexagon_dir, const fs::path& out_json,
                          const fs::path& raw_frame_path, int threads) {
    const int W = 2880, H = 1800, pitch = W * 4;
    const size_t frame_bytes = size_t(H) * size_t(pitch);
    std::vector<uint8_t> base_src;
    std::string frame_source = "synthetic_2880x1800";
    if (!raw_frame_path.empty() && fs::exists(raw_frame_path)) {
        std::ifstream f(raw_frame_path, std::ios::binary | std::ios::ate);
        const size_t sz = size_t(f.tellg());
        if (sz == frame_bytes) {
            base_src.resize(frame_bytes);
            f.seekg(0);
            f.read(reinterpret_cast<char*>(base_src.data()), std::streamsize(frame_bytes));
            frame_source = raw_frame_path.filename().string();
        }
    }
    if (base_src.size() != frame_bytes) {
        fill_synth_bgra(base_src, W, H, 0);
    }

    auto hex_uptr = std::make_unique<HexagonSession>(hexagon_dir);
    auto& hex = *hex_uptr;
    if (!hex.is_unified) {
        throw std::runtime_error("--verify-sync-async requires a unified multi-graph ladder bundle");
    }
    returnal_fast::ThreadPool pool(threads);
    auto eng_uptr = std::make_unique<AnyStudentEngine>(hex);
    auto& engine = *eng_uptr;
    engine.configure(W, H);

    OverlayState dummy_st;
    AsyncTeacherRunner pipe;
    pipe.start_unified(hex, dummy_st, engine, std::max(2, std::min(4, threads)));

    std::vector<uint8_t> sync_dst(frame_bytes, 0);
    std::vector<uint8_t> async_dst(frame_bytes, 0);
    std::unordered_map<int, std::vector<float>> one_pass_edits;

    Json parity_by_preset = Json::object();
    bool all_parity_passed = true;
    for (int pidx = 0; pidx < int(hex.unified_presets.size()); ++pidx) {
        const auto& pr = hex.unified_presets[size_t(pidx)];
        const int out_gidx = (pr.is_2x && pr.pass2_idx >= 0) ? pr.pass2_idx : pr.pass1_idx;
        auto& eo = *engine.unified_engines[size_t(out_gidx)];

        // 1. SYNC path with history reset & temporal = 0.0f
        engine.reset_temporal();
        double p_ms = 0, q_ms = 0, d_ms = 0, c_ms = 0;
        double br_ms = 0, bri_ms = 0, brl2_ms = 0, p1_ms = 0;
        std::atomic<uint64_t> sync_npu{0};
        engine.run_unified_sync(pidx, base_src.data(), W, H, pitch, sync_dst.data(), pitch,
                                255.0f, 1.0f, 0.0f, false, pool, p_ms, q_ms, d_ms, c_ms, sync_npu, 0,
                                &br_ms, &bri_ms, &brl2_ms, &p1_ms);
        const std::vector<float> sync_edit = eo.slot(0).edit_grid;
        const std::vector<float> sync_proxy = eo.slot(0).proxy;
        if (!pr.is_2x) {
            one_pass_edits[pr.pass1_idx] = sync_edit;
        }

        // 2. ASYNC path (exact production AsyncTeacherRunner thread!) with history reset & temporal = 0.0f
        pipe.flush();
        engine.reset_temporal();
        engine.unified_engines[size_t(pr.pass1_idx)]->downsample_proxy(
            base_src.data(), pitch, pipe.disp_proxy_scratch, pool);
        if (pr.is_2x && pr.pass2_idx >= 0 && pr.pass2_idx != pr.pass1_idx) {
            engine.unified_engines[size_t(pr.pass2_idx)]->downsample_proxy(
                base_src.data(), pitch, pipe.disp_proxy2_scratch, pool);
        } else {
            pipe.disp_proxy2_scratch.clear();
        }
        std::shared_ptr<const PublishedEffect> async_eff;
        {
            std::unique_lock<std::mutex> lk(pipe.mu);
            pipe.pause_req = false;
            pipe.pending_proxy.swap(pipe.disp_proxy_scratch);
            pipe.pending_proxy2.swap(pipe.disp_proxy2_scratch);
            pipe.pending_preset = pidx;
            pipe.temporal_val = 0.0f;
            const uint64_t sub_seq = ++pipe.pending_seq;
            lk.unlock();
            pipe.cv_in.notify_one();
            lk.lock();
            pipe.cv_out.wait(lk, [&]() { return pipe.finished_pending_seq == sub_seq || pipe.err != nullptr; });
            if (pipe.err) std::rethrow_exception(pipe.err);
            async_eff = pipe.ready_effect;
        }
        const std::vector<float>& async_edit = async_eff ? async_eff->edit : pipe.ready_edit;
        const std::vector<float>& async_proxy = async_eff ? async_eff->proxy : pipe.ready_proxy;
        eo.compose_edit(async_edit, async_proxy, base_src.data(), pitch,
                        async_dst.data(), pitch, 255.0f, 1.0f, false, 0, 0, pool, 0);

        float max_edit_diff = 0.0f;
        double sum_abs_sync_edit = 0.0;
        const bool edit_sz_ok = (sync_edit.size() == async_edit.size());
        if (edit_sz_ok) {
            for (size_t i = 0; i < sync_edit.size(); ++i) {
                sum_abs_sync_edit += std::fabs(double(sync_edit[i]));
                const float df = std::fabs(sync_edit[i] - async_edit[i]);
                if (df > max_edit_diff) max_edit_diff = df;
            }
        } else {
            max_edit_diff = 999.0f;
        }
        float max_proxy_diff = 0.0f;
        const bool proxy_sz_ok = (sync_proxy.size() == async_proxy.size());
        if (proxy_sz_ok) {
            for (size_t i = 0; i < sync_proxy.size(); ++i) {
                const float df = std::fabs(sync_proxy[i] - async_proxy[i]);
                if (df > max_proxy_diff) max_proxy_diff = df;
            }
        } else {
            max_proxy_diff = 999.0f;
        }
        int max_bgra_diff = 0;
        for (size_t i = 0; i < frame_bytes; ++i) {
            const int df = std::abs(int(sync_dst[i]) - int(async_dst[i]));
            if (df > max_bgra_diff) max_bgra_diff = df;
        }

        double mean_2x_vs_1x = 0.0;
        if (pr.is_2x && one_pass_edits.count(out_gidx)) {
            const auto& e1x = one_pass_edits[out_gidx];
            if (e1x.size() == sync_edit.size()) {
                double acc = 0.0;
                for (size_t i = 0; i < sync_edit.size(); ++i) {
                    acc += std::fabs(double(sync_edit[i]) - double(e1x[i]));
                }
                mean_2x_vs_1x = acc / double(sync_edit.size());
            }
        }

        const bool ok = edit_sz_ok && proxy_sz_ok &&
                        (max_edit_diff == 0.0f) &&
                        (max_proxy_diff == 0.0f) &&
                        (max_bgra_diff == 0) &&
                        (!pr.is_2x || mean_2x_vs_1x > 0.002);
        if (!ok) all_parity_passed = false;
        parity_by_preset[pr.id] = {
            {"is_2x", pr.is_2x},
            {"same_res_2x", pr.is_2x && (pr.pass2_idx == pr.pass1_idx)},
            {"max_edit_abs_diff", max_edit_diff},
            {"max_proxy_abs_diff", max_proxy_diff},
            {"max_bgra_byte_diff", max_bgra_diff},
            {"mean_abs_sync_edit", sync_edit.empty() ? 0.0 : sum_abs_sync_edit / double(sync_edit.size())},
            {"mean_abs_2x_vs_1x_edit_diff", mean_2x_vs_1x},
            {"sync_edit_fnv64", hex64(fnv1a_64(sync_edit.data(), sync_edit.size() * sizeof(float)))},
            {"sync_bgra_fnv64", hex64(fnv1a_64(sync_dst.data(), frame_bytes))},
            {"parity_ok", ok},
        };
    }

    // 3. Separate 2880x1800 moving-frame benchmark for 2x_320_384 (and 2x_384) measuring bridge_interp_ms separately!
    Json moving_bench = Json::object();
    std::vector<std::string> bench_ids = {"2x_288_384", "2x_320_384", "2x_384"};
    std::vector<uint8_t> pan_buf(frame_bytes, 0);
    auto make_panned = [&](int frame_idx) {
        const int dx = (frame_idx * 17) % 160;
        const int dy = (frame_idx * 9) % 100;
        for (int y = 0; y < H; ++y) {
            const int sy = (y + dy) % H;
            const uint8_t* src_row = base_src.data() + size_t(sy) * size_t(pitch);
            uint8_t* dst_row = pan_buf.data() + size_t(y) * size_t(pitch);
            const size_t split = size_t(W - dx) * 4;
            std::memcpy(dst_row, src_row + size_t(dx) * 4, split);
            if (dx > 0) std::memcpy(dst_row + split, src_row, size_t(dx) * 4);
        }
    };

    for (const auto& want_id : bench_ids) {
        int pidx = -1;
        for (int i = 0; i < int(hex.unified_presets.size()); ++i) {
            if (hex.unified_presets[size_t(i)].id == want_id) { pidx = i; break; }
        }
        if (pidx < 0) continue;
        for (bool native_c : {false, true}) {
            engine.reset_temporal();
            std::atomic<uint64_t> npu_c{0};
            std::vector<double> pack1_v, pack_v, br_v, bri_v, brl2_v, qnn_v, dec_v, comp_v, tot_v;
            constexpr int kWarm = 6;
            constexpr int kRuns = 48;
            for (int f = 0; f < kWarm + kRuns; ++f) {
                make_panned(f);
                double p_ms = 0, q_ms = 0, d_ms = 0, c_ms = 0;
                double br_ms = 0, bri_ms = 0, brl2_ms = 0, p1_ms = 0;
                const double t0 = now_ms();
                engine.run_unified_sync(pidx, pan_buf.data(), W, H, pitch, sync_dst.data(), pitch,
                                        255.0f, 1.0f, 0.30f, native_c, pool,
                                        p_ms, q_ms, d_ms, c_ms, npu_c, 0,
                                        &br_ms, &bri_ms, &brl2_ms, &p1_ms);
                const double t1 = now_ms();
                if (f >= kWarm) {
                    pack1_v.push_back(p1_ms);
                    pack_v.push_back(p_ms);
                    br_v.push_back(br_ms);
                    bri_v.push_back(bri_ms);
                    brl2_v.push_back(brl2_ms);
                    qnn_v.push_back(q_ms);
                    dec_v.push_back(d_ms);
                    comp_v.push_back(c_ms);
                    tot_v.push_back(t1 - t0);
                }
            }
            const std::string key = want_id + (native_c ? "_2880x1800_native" : "_2880x1800_fast");
            moving_bench[key] = {
                {"frames", kRuns},
                {"pack1_ms_med", percentile(pack1_v, 0.5)},
                {"pack_total_ms_med", percentile(pack_v, 0.5)},
                {"bridge_total_ms_med", percentile(br_v, 0.5)},
                {"bridge_total_ms_p95", percentile(br_v, 0.95)},
                {"bridge_interp_ms_med", percentile(bri_v, 0.5)},
                {"bridge_interp_ms_p95", percentile(bri_v, 0.95)},
                {"bridge_lift2_ms_med", percentile(brl2_v, 0.5)},
                {"qnn_ms_med", percentile(qnn_v, 0.5)},
                {"qnn_ms_p95", percentile(qnn_v, 0.95)},
                {"decode_ms_med", percentile(dec_v, 0.5)},
                {"compose_ms_med", percentile(comp_v, 0.5)},
                {"total_ms_med", percentile(tot_v, 0.5)},
                {"total_ms_p95", percentile(tot_v, 0.95)},
            };
        }
    }

    pipe.shutdown();

    Json report = {
        {"bundle", hexagon_dir.filename().string()},
        {"frame_source", frame_source},
        {"resolution", {W, H}},
        {"threads", threads},
        {"zero_copy_ion", hex.zero_copy_ion_active},
        {"all_parity_passed", all_parity_passed},
        {"parity_by_preset", parity_by_preset},
        {"moving_2880x1800_bench", moving_bench},
    };
    if (!out_json.empty()) {
        fs::create_directories(out_json.parent_path());
        std::ofstream f(out_json);
        f << report.dump(2) << "\n";
    }
    std::cout << report.dump(2) << "\n";
    return all_parity_passed ? 0 : 1;
}

int run_self_test(const fs::path& hexagon_dir, const fs::path& out_json, int threads, int passes,
                  bool sync_mode, int deadline_hz, bool temporal_reprojection, bool local_motion, bool early_refresh, int policy, const fs::path& session_log,
                  int hdr_mode = 0, float hdr_white_nits_override = 0.0f) {
    SelfTestScene scene;
    WNDCLASSEXW tc{};
    tc.cbSize = sizeof(tc);
    tc.lpfnWndProc = selftest_wnd_proc;
    tc.hInstance = GetModuleHandleW(nullptr);
    tc.lpszClassName = L"UniversalHexagonSelfTestTarget";
    RegisterClassExW(&tc);

    // Create windowed 1280x720 client synthetic target (topmost + noactivate so DWM never occludes it behind maximized windows)
    RECT wr{0, 0, 1280, 720};
    AdjustWindowRectEx(&wr, WS_OVERLAPPEDWINDOW, FALSE, WS_EX_TOPMOST | WS_EX_NOACTIVATE);
    HWND test_hwnd = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_NOACTIVATE, tc.lpszClassName, L"Universal Overlay Self-Test Target",
        WS_OVERLAPPEDWINDOW,
        80, 60, wr.right - wr.left, wr.bottom - wr.top,
        nullptr, nullptr, tc.hInstance, &scene);
    if (!test_hwnd) throw std::runtime_error("Failed to create self-test window");
    SetTimer(test_hwnd, TIMER_SELFTEST_ANIM_ID, 16, nullptr);
    ShowWindow(test_hwnd, SW_SHOWNOACTIVATE);
    UpdateWindow(test_hwnd);

    WNDCLASSEXW oc{};
    oc.cbSize = sizeof(oc);
    oc.lpfnWndProc = overlay_wnd_proc;
    oc.hInstance = GetModuleHandleW(nullptr);
    oc.lpszClassName = L"UniversalHexagonClickThroughOverlay";
    RegisterClassExW(&oc);

    OverlayState st;
    st.always_visible.store(true); // Deterministic in automated self-test even if another window steals focus
    st.enabled.store(false);       // Phase 1: Bypass
    st.passes.store(std::clamp(passes, 1, 4));
    st.sync_mode.store(sync_mode);
    st.deadline_hz.store(deadline_hz);
    st.temporal_reprojection = temporal_reprojection;
    st.local_motion.store(local_motion);
    st.early_refresh=early_refresh;
    st.wgc_policy=policy;
    st.session_log_path=session_log;
    st.hdr_mode.store(std::clamp(hdr_mode, 0, 2));
    st.hdr_white_nits_override = hdr_white_nits_override;
    st.hdr_override_cli = (hdr_mode != 0);
    refresh_os_hdr_state(st, get_monitor_by_index(0), true);
    st.target_hwnd = test_hwnd;
    st.monitor_mode.store(false);

    const DWORD ex_style = WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOPMOST | WS_EX_TRANSPARENT | WS_EX_LAYERED | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW;
    HWND ov_hwnd = CreateWindowExW(
        ex_style, oc.lpszClassName, L"Universal Hexagon Overlay", WS_POPUP,
        80, 60, 1280, 720, nullptr, nullptr, oc.hInstance, &st);
    if (!ov_hwnd) throw std::runtime_error("Failed to create overlay window");
    const BOOL layered_ok = SetLayeredWindowAttributes(ov_hwnd, 0, 255, LWA_ALPHA);
    const BOOL affinity_ok = SetWindowDisplayAffinity(ov_hwnd, WDA_EXCLUDEFROMCAPTURE);
    DWORD actual_affinity = 0;
    GetWindowDisplayAffinity(ov_hwnd, &actual_affinity);
    const LONG_PTR actual_ex = GetWindowLongPtrW(ov_hwnd, GWL_EXSTYLE);
    st.overlay_hwnd = ov_hwnd;
    SetTimer(ov_hwnd, TIMER_TRACK_ID, 16, nullptr);

    // Phase 0: Direct multi-resolution + dynamic swapchain ResizeBuffers verification on live Hexagon V81!
    // Exercises 1280x720 (fast+native), 1600x900 resize, 1920x1200 (16:10), 2560x1080 (21:9),
    // 1080x1920 (portrait), and 2880x1800 (fast+native) with real DirectComposition + Hexagon V81.
    Json matrix_results = Json::object();
    bool matrix_ok = true;
    bool split_wipe_ok = true;
    bool sync_async_2x_parity_ok = true;
    int focus_reference=-1, focus_work=-1, focus_pair=-1;
    bool focus_roundtrip_ok=true, test_pair_switch=false;
    bool deterministic_still_output_ok = true;
    bool zero_copy_ion_ok = false;
    std::string model_graph_name;
    int model_out_ch = 0;
    {
        const HRESULT ro0 = RoInitialize(RO_INIT_MULTITHREADED);
        auto hex_uptr = std::make_unique<HexagonSession>(hexagon_dir);
        auto& hex = *hex_uptr;
        model_graph_name = hex.graph_name;
        model_out_ch = hex.out_ch;
        zero_copy_ion_ok = hex.zero_copy_ion_active;
        returnal_fast::ThreadPool pool(threads);
        auto eng_uptr = std::make_unique<AnyStudentEngine>(hex);
        auto& engine = *eng_uptr;
        engine.set_temporal_reprojection(temporal_reprojection);

        ComPtr<ID3D11Device> dev;
        ComPtr<ID3D11DeviceContext> ctx;
        hr_check(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                   D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                   nullptr, 0, D3D11_SDK_VERSION,
                                   dev.GetAddressOf(), nullptr, ctx.GetAddressOf()),
                 "SelfTest D3D11CreateDevice");
        ComPtr<IDXGIDevice1> dxgi_dev;
        ComPtr<IDXGIAdapter> adapter;
        ComPtr<IDXGIFactory2> factory;
        hr_check(dev.As(&dxgi_dev), "SelfTest IDXGIDevice1");
        hr_check(dxgi_dev->GetAdapter(adapter.GetAddressOf()), "SelfTest GetAdapter");
        hr_check(adapter->GetParent(IID_PPV_ARGS(factory.GetAddressOf())), "SelfTest GetParent");
        ComPtr<IDCompositionDevice> dcomp_dev;
        ComPtr<IDCompositionTarget> dcomp_target;
        ComPtr<IDCompositionVisual> dcomp_visual;
        hr_check(DCompositionCreateDevice(dxgi_dev.Get(), IID_PPV_ARGS(dcomp_dev.GetAddressOf())), "SelfTest DComp");
        ComPtr<IDXGISwapChain1> swapchain;
        const DXGI_PRESENT_PARAMETERS pp{};

        struct Case { const char* name; int w; int h; bool native; int iters; };
        const std::vector<Case> cases = {
            {"1280x720_fast640",   1280,  720, false, 12},
            {"1280x720_native",    1280,  720, true,  10},
            {"1600x900_resize",    1600,  900, false, 10},
            {"1920x1200_16x10",    1920, 1200, false, 10},
            {"2560x1080_21x9",     2560, 1080, false, 10},
            {"1080x1920_portrait", 1080, 1920, false, 10},
            {"2880x1800_fast640",  2880, 1800, false, 12},
            {"2880x1800_native",   2880, 1800, true,   8},
        };

        int prev_w = 0, prev_h = 0;
        for (const auto& c : cases) {
            if (!swapchain) {
                DXGI_SWAP_CHAIN_DESC1 scd{};
                scd.Width = UINT(c.w); scd.Height = UINT(c.h + 2);
                scd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                scd.SampleDesc.Count = 1;
                scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
                scd.BufferCount = 3;
                scd.Scaling = DXGI_SCALING_STRETCH;
                scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
                scd.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
                hr_check(factory->CreateSwapChainForComposition(dev.Get(), &scd, nullptr, swapchain.GetAddressOf()),
                         "SelfTest CreateSwapChainForComposition");
                hr_check(dcomp_dev->CreateTargetForHwnd(ov_hwnd, TRUE, dcomp_target.GetAddressOf()), "SelfTest Target");
                hr_check(dcomp_dev->CreateVisual(dcomp_visual.GetAddressOf()), "SelfTest Visual");
                hr_check(dcomp_visual->SetContent(swapchain.Get()), "SelfTest SetContent");
                hr_check(dcomp_target->SetRoot(dcomp_visual.Get()), "SelfTest SetRoot");
                hr_check(dcomp_dev->Commit(), "SelfTest Commit");
            } else if (c.w != prev_w || c.h != prev_h) {
                hr_check(swapchain->ResizeBuffers(3, UINT(c.w), UINT(c.h + 2), DXGI_FORMAT_B8G8R8A8_UNORM, 0),
                         "SelfTest ResizeBuffers");
                hr_check(dcomp_dev->Commit(), "SelfTest Commit Resize");
            }
            prev_w = c.w; prev_h = c.h;

            // Synthetic high-contrast test pattern with seams + moving specular highlight
            const int pitch = c.w * 4;
            std::vector<uint8_t> src(size_t(c.h) * size_t(pitch));
            std::vector<uint8_t> dst(size_t(c.h + 2) * size_t(pitch), 0);
            std::vector<uint8_t> prev_steady_dst;
            for (int y = 0; y < c.h; ++y) {
                const float ny = float(y) / float(c.h);
                uint8_t* row = src.data() + size_t(y) * size_t(pitch);
                for (int x = 0; x < c.w; ++x) {
                    const float nx = float(x) / float(c.w);
                    const float dx = nx - 0.48f, dy = ny - 0.42f;
                    const float spot = std::exp(-(dx * dx + dy * dy) * 14.0f);
                    const bool seam = ((x + y) % 96 < 4) || (std::abs(x - c.w / 2) < 5);
                    float r = 0.14f + 0.50f * spot + 0.16f * nx;
                    float g = 0.16f + 0.45f * spot + 0.14f * (1.0f - ny);
                    float b = 0.22f + 0.42f * spot + 0.20f * ny;
                    if (seam) { r *= 0.35f; g *= 0.35f; b *= 0.38f; }
                    row[x * 4 + 0] = uint8_t(std::clamp(int(b * 255.0f), 0, 255));
                    row[x * 4 + 1] = uint8_t(std::clamp(int(g * 255.0f), 0, 255));
                    row[x * 4 + 2] = uint8_t(std::clamp(int(r * 255.0f), 0, 255));
                    row[x * 4 + 3] = 255;
                }
            }

            engine.reset_temporal();
            std::vector<FrameSample> samples;
            std::atomic<uint64_t> dummy_npu{0};
            double verified_delta = 0.0;
            for (int it = 0; it < c.iters + 2; ++it) {
                double p_ms = 0.0, q_ms = 0.0, d_ms = 0.0, cp_ms = 0.0;
                const double t0 = now_ms();
                if (hex.is_unified) {
                    engine.run_unified_sync(hex.default_preset_idx, src.data(), c.w, c.h, pitch,
                                            dst.data(), pitch, 255.0f, 1.0f, 0.30f, c.native, pool,
                                            p_ms, q_ms, d_ms, cp_ms, dummy_npu);
                } else {
                    engine.pack_bgra_any(src.data(), c.w, c.h, pitch, hex.packed_ptr(), hex.s2d_ptr(), pool);
                    const double t1 = now_ms();
                    hex.execute();
                    const double t2 = now_ms();
                    engine.decode_and_stabilize(hex.out_ptr(), hex.out_scale, hex.out_zp, hex.s2d_ptr(), 0.30f, pool);
                    const double t3 = now_ms();
                    if (c.native) {
                        engine.compose_native_full(src.data(), pitch, dst.data(), pitch, 255.0f, 1.0f, pool);
                    } else {
                        engine.compose_fast(src.data(), pitch, dst.data(), pitch, 255.0f, 1.0f, pool);
                    }
                    const double t4 = now_ms();
                    p_ms = t1 - t0; q_ms = t2 - t1; d_ms = t3 - t2; cp_ms = t4 - t3;
                }
                const double tp0 = now_ms();
                {
                    ComPtr<ID3D11Texture2D> back;
                    hr_check(swapchain->GetBuffer(0, IID_PPV_ARGS(back.GetAddressOf())), "SelfTest GetBuffer");
                    ctx->UpdateSubresource(back.Get(), 0, nullptr, dst.data(), UINT(pitch), 0);
                }
                swapchain->Present1(0, 0, &pp);
                const double t5 = now_ms();

                if (it < 2) {
                    double acc = 0.0;
                    uint64_t cnt = 0;
                    for (int y = 0; y < c.h; y += std::max(1, c.h / 36)) {
                        const uint8_t* sr = src.data() + size_t(y) * size_t(pitch);
                        const uint8_t* dr = dst.data() + size_t(y) * size_t(pitch);
                        for (int x = 0; x < c.w; x += std::max(1, c.w / 64)) {
                            acc += std::abs(int(dr[x * 4 + 0]) - int(sr[x * 4 + 0])) +
                                   std::abs(int(dr[x * 4 + 1]) - int(sr[x * 4 + 1])) +
                                   std::abs(int(dr[x * 4 + 2]) - int(sr[x * 4 + 2]));
                            cnt += 3;
                        }
                    }
                    verified_delta = cnt ? acc / double(cnt) : 0.0;
                }
                if (std::string_view(c.name) == "2880x1800_fast640") {
                    const size_t vis_bytes = size_t(c.h) * size_t(pitch);
                    if (it == c.iters) {
                        prev_steady_dst.assign(dst.data(), dst.data() + vis_bytes);
                    } else if (it == c.iters + 1 && prev_steady_dst.size() == vis_bytes) {
                        int max_byte_diff = 0;
                        for (size_t bi = 0; bi < vis_bytes; ++bi) {
                            const int df = std::abs(int(dst[bi]) - int(prev_steady_dst[bi]));
                            if (df > max_byte_diff) max_byte_diff = df;
                        }
                        if (max_byte_diff > 1) deterministic_still_output_ok = false;
                    }
                }
                if (it >= 2) {
                    samples.push_back(FrameSample{
                        p_ms, q_ms, d_ms, cp_ms, t5 - tp0, t5 - t0,
                        verified_delta, c.w, c.h, c.native, false
                    });
                }
            }
            Json sum = summarize_phase(samples);
            if (sum["mean_abs_rgb_delta"].get<double>() < 0.5) matrix_ok = false;
            matrix_results[c.name] = sum;
        }
        // If unified multi-graph bundle, ALSO exercise real-time 0-ms switching across ALL 1x & 2x presets at 1280x720!
        if (hex.is_unified) {
            const int tw = 1280, th = 720, pitch = tw * 4;
            std::vector<uint8_t> src(size_t(th) * size_t(pitch));
            std::vector<uint8_t> dst(size_t(th) * size_t(pitch));
            for (int y = 0; y < th; ++y) {
                const float ny = float(y) / float(th);
                uint8_t* row = src.data() + size_t(y) * size_t(pitch);
                for (int x = 0; x < tw; ++x) {
                    const float nx = float(x) / float(tw);
                    const float dx = nx - 0.48f, dy = ny - 0.42f;
                    const float spot = std::exp(-(dx * dx + dy * dy) * 14.0f);
                    const bool seam = ((x + y) % 96 < 4) || (std::abs(x - tw / 2) < 5);
                    float r = 0.14f + 0.50f * spot + 0.16f * nx;
                    float g = 0.16f + 0.45f * spot + 0.14f * (1.0f - ny);
                    float b = 0.22f + 0.42f * spot + 0.20f * ny;
                    if (seam) { r *= 0.35f; g *= 0.35f; b *= 0.38f; }
                    row[x * 4 + 0] = uint8_t(std::clamp(int(b * 255.0f), 0, 255));
                    row[x * 4 + 1] = uint8_t(std::clamp(int(g * 255.0f), 0, 255));
                    row[x * 4 + 2] = uint8_t(std::clamp(int(r * 255.0f), 0, 255));
                    row[x * 4 + 3] = 255;
                }
            }
            // Seed the UI selection before the worker loads its context, as
            // in the player. A slow load must not overwrite a preview test.
            st.num_presets.store(int(hex.unified_presets.size()));
            st.active_preset_idx.store(hex.default_preset_idx);
            Json preset_mat = Json::object();
            std::atomic<uint64_t> dummy_npu2{0};
            for (int pidx = 0; pidx < int(hex.unified_presets.size()); ++pidx) {
                const auto& pr = hex.unified_presets[size_t(pidx)];
                engine.reset_temporal();
                std::vector<FrameSample> psamps;
                const int total_it = pr.is_tile_ref ? 1 : 7;
                const int rec_from = pr.is_tile_ref ? 0 : 2;
                for (int it = 0; it < total_it; ++it) {
                    double p_ms = 0.0, q_ms = 0.0, d_ms = 0.0, cp_ms = 0.0;
                    double br_ms = 0.0, bri_ms = 0.0;
                    const double t0 = now_ms();
                    engine.run_unified_sync(pidx, src.data(), tw, th, pitch, dst.data(), pitch,
                                            255.0f, 1.0f, 0.30f, false, pool,
                                            p_ms, q_ms, d_ms, cp_ms, dummy_npu2, 0,
                                            &br_ms, &bri_ms);
                    const double t1 = now_ms();
                    if (it >= rec_from) {
                        double acc = 0.0;
                        uint64_t cnt = 0;
                        for (int y = 0; y < th; y += 20) {
                            const uint8_t* sr = src.data() + size_t(y) * size_t(pitch);
                            const uint8_t* dr = dst.data() + size_t(y) * size_t(pitch);
                            for (int x = 0; x < tw; x += 20) {
                                acc += std::abs(int(dr[x * 4 + 0]) - int(sr[x * 4 + 0])) +
                                       std::abs(int(dr[x * 4 + 1]) - int(sr[x * 4 + 1])) +
                                       std::abs(int(dr[x * 4 + 2]) - int(sr[x * 4 + 2]));
                                cnt += 3;
                            }
                        }
                        psamps.push_back(FrameSample{p_ms, q_ms, d_ms, cp_ms, 0.0, t1 - t0,
                                                     cnt ? acc / double(cnt) : 0.0, tw, th, false, false,
                                                     br_ms, bri_ms});
                    }
                }
                Json ps = summarize_phase(psamps);
                if (ps["mean_abs_rgb_delta"].get<double>() < 0.5) matrix_ok = false;
                preset_mat[pr.id] = ps;
            }
            matrix_results["unified_preset_ladder_1280x720"] = preset_mat;

            // Check both the reference grid and the borrowed grid after an
            // on/off transition. No graph or compositor may retain a warped map.
            engine.configure(tw,th);
            int focus_count=0;
            for (int i=0;i<int(hex.unified_presets.size());++i) {
                if (hex.unified_presets[i].is_2x && !hex.unified_presets[i].is_tile_ref &&
                    (focus_pair<0 || hex.unified_presets[i].id=="2x_512"))
                    focus_pair=i;
                foveated::Settings f{true};
                foveated::Layout layout;
                const int work=foveated::resolve(hex.unified_presets,engine.unified_engines,i,true,1,tw,th,f,layout);
                if (work<0) continue;
                if (focus_reference<0 || hex.unified_presets[i].id=="1x_448") {
                    focus_reference=i;
                    focus_work=work;
                }
                ++focus_count;
                auto render=[&](int preset,bool jbu) {
                    engine.reset_temporal();
                    double p,q,d,c;
                    engine.run_unified_sync(preset,src.data(),tw,th,pitch,dst.data(),pitch,
                        255.f,1.f,0.f,jbu,pool,p,q,d,c,dummy_npu2);
                    return fnv1a_64(dst.data(),dst.size());
                };
                const auto ref=render(i,false), small=render(work,true);
                engine.set_foveation(i,true,1,f);
                const auto warped=render(work,true);
                focus_roundtrip_ok &= engine.foveated_preset==work && warped!=small;
                const auto calls=dummy_npu2.load();
                f.preview=true;
                engine.inspect_foveation(f,dst.data(),pitch,pool);
                const auto preview=fnv1a_64(dst.data(),dst.size());
                f.outline=true;
                engine.inspect_foveation(f,dst.data(),pitch,pool);
                focus_roundtrip_ok &= preview!=warped && preview!=fnv1a_64(dst.data(),dst.size()) &&
                                      calls==dummy_npu2.load();
                engine.set_foveation(i,false,1,f);
                focus_roundtrip_ok &= engine.foveated_preset<0 && small==render(work,true) && ref==render(i,false);
            }
            matrix_results["foveated_grids_tested"]=focus_count;

            // Compare the cached live route against ordinary fresh execution,
            // including the same-engine second lift and mixed nonlinear bridge.
            int pair_count=0;
            for (int i=0;i<int(hex.unified_presets.size());++i) {
                const auto& p=hex.unified_presets[i];
                if (!p.is_2x || p.is_tile_ref || p.pass2_idx<0) continue;
                auto render_pair=[&](bool reuse) {
                    double pack,qnn,dec,comp;
                    int g=engine.run_unified_infer_sync(i,src.data(),tw,th,pitch,0.f,pool,
                        pack,qnn,dec,dummy_npu2,nullptr,nullptr,nullptr,nullptr,false,reuse);
                    engine.compose_unified_sync(g,src.data(),pitch,dst.data(),pitch,255.f,1.f,true,pool,comp);
                    return fnv1a_64(dst.data(),dst.size());
                };
                engine.reset_temporal();
                const auto original=render_pair(false);
                for (unsigned mode=1;mode<std::size(foveated::policies);++mode) {
                    foveated::Settings f{true};
                    f.pair=static_cast<foveated::Pair>(mode);
                    engine.set_foveation(i,true,1,f);
                    if (engine.foveated_preset<0) continue;
                    ++pair_count;
                    if (i==focus_pair && p.id=="2x_512" && f.pair==foveated::Pair::Fast) test_pair_switch=true;
                    const auto fresh=render_pair(false);
                    engine.reset_temporal();
                    const auto live=render_pair(true);
                    const auto calls=dummy_npu2.load();
                    const auto repeated=render_pair(true);
                    bool ok=fresh==live && live==repeated && live!=original &&
                            dummy_npu2.load()==calls;
                    f.preview=1;
                    engine.inspect_foveation(f,dst.data(),pitch,pool);
                    const auto pass1_hash=fnv1a_64(dst.data(),dst.size());
                    f.preview=2;
                    engine.inspect_foveation(f,dst.data(),pitch,pool);
                    ok &= pass1_hash!=fnv1a_64(dst.data(),dst.size());
                    f.outline=3;
                    engine.inspect_foveation(f,dst.data(),pitch,pool);
                    const auto* pixels=reinterpret_cast<const uint32_t*>(dst.data());
                    const auto* end=pixels+size_t(th)*tw;
                    ok &= std::find(pixels,end,0xff44ffedu)!=end;
                    if (engine.focus_plan.second.warped()) ok &= std::find(pixels,end,0xffffb544u)!=end;
                    if (!ok) matrix_results["pair_failures"].push_back(p.id+"/"+foveated::name(f.pair));
                    focus_roundtrip_ok &= ok;
                }
                engine.set_foveation(i,false,1,{});
                engine.reset_temporal();
                focus_roundtrip_ok &= original==render_pair(false);
            }
            matrix_results["foveated_pairs_tested"]=pair_count;

            // Verify SYNC == ASYNC bit-identical corrections on every 2x preset (guards against same-res proxy aliasing!)
            {
                OverlayState parity_st;
                AsyncTeacherRunner parity_pipe;
                parity_pipe.start_unified(hex, parity_st, engine, 2);
                std::vector<uint8_t> async_dst(size_t(th) * size_t(pitch), 0);
                int async_pairs=0;
                auto compare_pair=[&](int pidx,foveated::Pair mode) {
                    parity_pipe.flush();
                    foveated::Settings f{mode!=foveated::Pair::Off,60,60,7,-5};
                    f.pair=mode;
                    engine.set_foveation(pidx,false,1,f);
                    if (f.enabled && engine.foveated_preset<0) return;
                    const auto& pr=engine.working(pidx);
                    const int out_gidx = (pr.pass2_idx >= 0) ? pr.pass2_idx : pr.pass1_idx;
                    auto& eo = *engine.unified_engines[size_t(out_gidx)];
                    engine.reset_temporal();
                    double p_ms = 0, q_ms = 0, d_ms = 0, cp_ms = 0;
                    engine.run_unified_sync(pidx, src.data(), tw, th, pitch, dst.data(), pitch,
                                            255.0f, 1.0f, 0.0f, false, pool, p_ms, q_ms, d_ms, cp_ms, dummy_npu2);
                    const std::vector<float> sync_edit = eo.slot(0).edit_grid;
                    const std::vector<float> sync_proxy = eo.slot(0).proxy;
                    const auto sync_bridge=engine.u_proxy_hi;
                    f.preview=1;
                    parity_st.foveation.store(f);

                    parity_pipe.flush();
                    engine.reset_temporal();
                    engine.unified_engines[size_t(pr.pass1_idx)]->downsample_proxy(
                        src.data(), pitch, parity_pipe.disp_proxy_scratch, pool);
                    if (pr.pass2_idx >= 0 && pr.pass2_idx != pr.pass1_idx) {
                        engine.unified_engines[size_t(pr.pass2_idx)]->downsample_proxy(
                            src.data(), pitch, parity_pipe.disp_proxy2_scratch, pool);
                    } else {
                        parity_pipe.disp_proxy2_scratch.clear();
                    }
                    std::shared_ptr<const PublishedEffect> async_eff;
                    {
                        std::unique_lock<std::mutex> lk(parity_pipe.mu);
                        parity_pipe.pause_req = false;
                        parity_pipe.pending_proxy.swap(parity_pipe.disp_proxy_scratch);
                        parity_pipe.pending_proxy2.swap(parity_pipe.disp_proxy2_scratch);
                        parity_pipe.pending_preset = pidx;
                        parity_pipe.temporal_val = 0.0f;
                        const uint64_t sub_seq = ++parity_pipe.pending_seq;
                        lk.unlock();
                        parity_pipe.cv_in.notify_one();
                        lk.lock();
                        parity_pipe.cv_out.wait(lk, [&]() {
                            return parity_pipe.finished_pending_seq == sub_seq || parity_pipe.err != nullptr;
                        });
                        if (parity_pipe.err) std::rethrow_exception(parity_pipe.err);
                        async_eff = parity_pipe.ready_effect;
                    }
                    const std::vector<float>& async_edit = async_eff ? async_eff->edit : parity_pipe.ready_edit;
                    const auto& proxy=async_eff ? async_eff->proxy : parity_pipe.ready_proxy;
                    bool ok=async_edit==sync_edit && proxy==sync_proxy;
                    if (f.enabled) {
                        ++async_pairs;
                        ok &= parity_pipe.ready_inputs[0]==engine.unified_engines[pr.pass1_idx]->slot(0).proxy &&
                              parity_pipe.ready_inputs[1]==sync_bridge;
                        // The published baseline must remain a fresh uniform sample of the original.
                        std::vector<float> plain;
                        eo.downsample_proxy(src.data(),pitch,plain,pool);
                        ok &= async_eff && async_eff->out_gidx==hex.unified_presets[pidx].pass2_idx &&
                              !engine.focus_plan.second.warped() && proxy==plain;
                    }
                    if (!ok) matrix_results["async_pair_failures"].push_back(pr.id+"/"+foveated::name(mode));
                    sync_async_2x_parity_ok &= ok;
                };
                for (int pidx=0;pidx<int(hex.unified_presets.size());++pidx) {
                    const auto& pr=hex.unified_presets[pidx];
                    if (!pr.is_2x || pr.is_tile_ref) continue;
                    for (auto mode:{foveated::Pair::Off,foveated::Pair::First,
                                    foveated::Pair::Balanced,foveated::Pair::Dense})
                        compare_pair(pidx,mode);
                }
                matrix_results["async_foveated_pairs_tested"]=async_pairs;
                parity_pipe.flush();
                engine.set_foveation(-1,false,1,{});
                parity_pipe.shutdown();
            }

            // Verify Split-Screen A/B Wipe (`split_x = 640` @ 1280x720): left half must be exact raw game (`delta == 0`), right half enhanced (`delta > 0.5`)
            double p_ms = 0, q_ms = 0, d_ms = 0, cp_ms = 0;
            engine.run_unified_sync(hex.default_preset_idx, src.data(), tw, th, pitch, dst.data(), pitch,
                                    255.0f, 1.0f, 0.30f, false, pool,
                                    p_ms, q_ms, d_ms, cp_ms, dummy_npu2, tw / 2);
            double left_err = 0.0, right_delta = 0.0;
            uint64_t lcnt = 0, rcnt = 0;
            for (int y = 0; y < th; y += 16) {
                const uint8_t* sr = src.data() + size_t(y) * size_t(pitch);
                const uint8_t* dr = dst.data() + size_t(y) * size_t(pitch);
                for (int x = 0; x < tw / 2 - 4; x += 16) {
                    left_err += std::abs(int(dr[x * 4 + 0]) - int(sr[x * 4 + 0])) +
                                std::abs(int(dr[x * 4 + 1]) - int(sr[x * 4 + 1])) +
                                std::abs(int(dr[x * 4 + 2]) - int(sr[x * 4 + 2]));
                    lcnt += 3;
                }
                for (int x = tw / 2 + 4; x < tw; x += 16) {
                    right_delta += std::abs(int(dr[x * 4 + 0]) - int(sr[x * 4 + 0])) +
                                   std::abs(int(dr[x * 4 + 1]) - int(sr[x * 4 + 1])) +
                                   std::abs(int(dr[x * 4 + 2]) - int(sr[x * 4 + 2]));
                    rcnt += 3;
                }
            }
            split_wipe_ok = (lcnt > 0 && left_err == 0.0) && (rcnt > 0 && (right_delta / double(rcnt)) >= 0.5);
        }
        // Cleanly detach Phase-0 DComp root before starting worker thread's own DComp target
        if (dcomp_target) dcomp_target->SetRoot(nullptr);
        if (dcomp_dev) dcomp_dev->Commit();
        swapchain.Reset();
        dcomp_visual.Reset();
        dcomp_target.Reset();
        dcomp_dev.Reset();
        if (SUCCEEDED(ro0)) RoUninitialize();
    }

    // Phase 1 & 2: Full Live Worker Thread Verification (Bypass 0-NPU + Live WGC Monitor Capture)
    std::thread worker([&] { run_worker(st, hexagon_dir, threads, true); });

    auto pump_until = [&](int min_samples, double max_ms) {
        const double t0 = now_ms();
        double last_anim = t0 - 20.0;
        MSG msg{};
        while (!st.stop.load() && (now_ms() - t0) < max_ms) {
            const double now = now_ms();
            if ((now - last_anim) >= 12.0) {
                last_anim = now;
                ++scene.tick;
                InvalidateRect(test_hwnd, nullptr, FALSE);
                UpdateWindow(test_hwnd);
            }
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            if (min_samples > 0) {
                std::lock_guard<std::mutex> g(st.sample_lock);
                if (int(st.samples.size()) >= min_samples) break;
            }
            Sleep(4);
        }
    };

    auto collect_phase = [&](int warmup, int want, double timeout_ms, double warmup_timeout_ms = 4000.0) {
        st.record_samples.store(false);
        {
            std::lock_guard<std::mutex> g(st.sample_lock);
            st.samples.clear();
        }
        const uint64_t start_n = st.npu_calls.load();
        const double tw0 = now_ms();
        double last_anim = tw0 - 20.0;
        MSG msg{};
        while (!st.stop.load() && (st.npu_calls.load() - start_n) < uint64_t(warmup) && (now_ms() - tw0) < warmup_timeout_ms) {
            const double now = now_ms();
            if ((now - last_anim) >= 12.0) {
                last_anim = now;
                ++scene.tick;
                InvalidateRect(test_hwnd, nullptr, FALSE);
                UpdateWindow(test_hwnd);
            }
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            Sleep(4);
        }
        st.record_samples.store(true);
        pump_until(want, timeout_ms);
        st.record_samples.store(false);
        std::lock_guard<std::mutex> g(st.sample_lock);
        return st.samples;
    };

    pump_until(0, 800.0);

    // Phase 1: Bypass mode verification (0 NPU calls, overlay hidden)
    const uint64_t npu_before_bypass = st.npu_calls.load();
    sync_overlay_window(st);
    pump_until(0, 350.0);
    const uint64_t npu_during_bypass = st.npu_calls.load() - npu_before_bypass;
    const bool hidden_in_bypass = !IsWindowVisible(ov_hwnd);

    // Phase 2: Live Monitor-wide capture mode (WDA_EXCLUDEFROMCAPTURE, full display resolution)
    // Keep floating Control Panel visible across BOTH live monitor capture AND Phase 2b still-image quiescence!
    unified_panel::OverlayControlPanel test_panel;
    unified_panel::PanelHooks lens_hooks;
    lens_hooks.lens_feed=&st.lens_feed;
    lens_hooks.get_enabled=[&st] { return st.enabled.load(); };
    st.lens_feed.changed=[ov_hwnd] { PostMessageW(ov_hwnd, WM_OVERLAY_APPLY_STATE, 0, 0); };
    // Start on the first (single-pass) rung. The preview must be a pair
    // without rewriting the model, strength or Boost used by the screen.
    const int requested_before=st.active_preset_idx.exchange(0);
    const auto saved_boost=st.boost.load();
    const auto saved_strength=st.strength_pct.load();
    const auto initial_presents=st.presented_frames.load();
    test_panel.create(oc.hInstance, {}, {}, std::move(lens_hooks), true, 24, 24, nullptr);
    st.panel_ptr = &test_panel;
    {
        std::lock_guard<std::mutex> g(st.lock);
        st.target_monitor = get_monitor_by_index(0);
    }
    st.monitor_mode.store(true);
    st.native_mode.store(false);
    st.target_generation.fetch_add(1);
    sync_overlay_window(st);
    const bool open_start_ok=!st.enabled.load() && st.lens_feed.wanted.load() &&
        st.should_capture.load() && !IsWindowVisible(ov_hwnd);
    // Exercise the actual lens button, including layout and capture wakeup.
    auto toggle_lens=[&] {
        RECT button{};
        if (!test_panel.find_button("Lens",button)) return;
        LPARAM pt=MAKELPARAM(button.left+5,button.top+5);
        SendMessageW(test_panel.hwnd(),WM_LBUTTONDOWN,MK_LBUTTON,pt);
        SendMessageW(test_panel.hwnd(),WM_LBUTTONUP,0,pt);
        sync_overlay_window(st);
    };
    const auto lens_start=now_ms();
    unified_panel::LensFeed::Sample lens_sample;
    while (!st.stop.load() && (!st.lens_feed.read(lens_sample) || st.npu_calls.load()<npu_before_bypass+2) && now_ms()-lens_start<5000.)
        pump_until(0,40);
    const bool lens_only_ok=bool(lens_sample.pixels) && st.npu_calls.load()>=npu_before_bypass+2 &&
        lens_sample.passes==2 && lens_sample.boost==1.75f &&
        !IsWindowVisible(ov_hwnd) && !st.enabled.load() && !st.dcomp_ready.load() &&
        initial_presents==st.presented_frames.load();
    auto check_stacking=[&] {
        const auto start=st.stacking_repairs;
        for(int i=0;i<10;++i) sync_overlay_window(st);
        return st.stacking_repairs-start;
    };
    const auto lens_repairs=check_stacking();
    toggle_lens(); // 1x -> 3x
    const auto before_large=lens_sample.sequence;
    const auto large_start=now_ms();
    while(!st.stop.load() && now_ms()-large_start<3000.) {
        pump_until(0,40);
        if(st.lens_feed.read(lens_sample) && lens_sample.sequence>before_large+1) break;
    }
    const bool lens_large_ok=st.lens_feed.wanted.load() && st.lens_feed.available.load() &&
        lens_sample.sequence>before_large && !st.enabled.load() && !IsWindowVisible(ov_hwnd) &&
        st.presented_frames.load()==initial_presents;

    // Only the transparent corner of the bounding box touches the monitor.
    // Keep the request active and verify the worker parks until glass returns.
    TargetRect display{};
    { std::lock_guard<std::mutex> g(st.lock); display=st.rect; }
    const int corner_x=display.screen_x+display.width-8;
    const int corner_y=display.screen_y+display.height-8;
    st.lens_feed.request({corner_x,corner_y,corner_x+666,corner_y+338});
    sync_overlay_window(st);
    pump_until(0,350);
    const auto corner_calls=st.npu_calls.load();
    pump_until(0,250);
    const bool lens_corner_idle_ok=st.lens_feed.wanted.load() && !st.should_capture.load() &&
        !st.lens_feed.available.load() && st.npu_calls.load()==corner_calls;
    toggle_lens(); // 3x -> off
    pump_until(0,350);
    const auto parked_calls=st.npu_calls.load();
    pump_until(0,250);
    const bool lens_parked_ok=!st.should_capture.load() && !st.lens_feed.wanted.load() &&
        parked_calls==st.npu_calls.load();
    toggle_lens();
    const auto reopen_start=now_ms();
    while (!st.stop.load() && !st.lens_feed.available.load() && now_ms()-reopen_start<5000.)
        pump_until(0,40);
    const bool lens_reopen_ok=st.lens_feed.available.load() && !st.enabled.load();
    const bool lens_settings_ok=st.active_preset_idx.load()==0 && st.boost.load()==saved_boost &&
        st.strength_pct.load()==saved_strength;
    st.active_preset_idx.store(requested_before);
    // Switch while a real preview is visible without resetting capture.
    st.enabled.store(true);
    sync_overlay_window(st);
    st.notify_worker();
    const bool lock_occ_fast = !is_thread_on_input_desktop() || is_above_lock_screen_active();
    auto ph_monitor_fast = collect_phase(lock_occ_fast ? 1 : 5, 18, lock_occ_fast ? 700.0 : 8000.0,
                                         lock_occ_fast ? 700.0 : 4000.0);

    const bool auto_fold_ok=!st.lens_feed.wanted.load() && !st.lens_feed.available.load();
    const auto full_repairs=check_stacking();
    bool panel_zorder_ok = (IsWindowVisible(ov_hwnd) != FALSE);
    for (int zt = 0; zt < 10; ++zt) {
        sync_overlay_window(st);
        if (!is_hwnd_above(test_panel.hwnd(), ov_hwnd) || !IsWindowVisible(ov_hwnd)) panel_zorder_ok = false;
    }

    // Phase 2b: Live Still-Image Quiescence & Anti-Self-Capture Verification (exact production whole-screen path:
    // record_samples == false, monitor_mode == true, ov_hwnd + test_panel live & visible, test_hwnd expanded to
    // cover 100% of Monitor 0 directly behind ov_hwnd so background desktop apps cannot contaminate the static scene!)
    auto pump_still_ms = [&](double dur_ms) {
        const double t0 = now_ms();
        MSG msg{};
        while (!st.stop.load() && (now_ms() - t0) < dur_ms) {
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            Sleep(4);
        }
    };
    const LONG_PTR saved_test_style = GetWindowLongPtrW(test_hwnd, GWL_STYLE);
    RECT saved_test_wr{};
    GetWindowRect(test_hwnd, &saved_test_wr);
    MONITORINFO mi0{};
    mi0.cbSize = sizeof(mi0);
    GetMonitorInfoW(get_monitor_by_index(0), &mi0);
    const int mon_x = mi0.rcMonitor.left;
    const int mon_y = mi0.rcMonitor.top;
    const int mon_w = mi0.rcMonitor.right - mi0.rcMonitor.left;
    const int mon_h = mi0.rcMonitor.bottom - mi0.rcMonitor.top;

    KillTimer(test_hwnd, TIMER_SELFTEST_ANIM_ID);
    SetWindowLongPtrW(test_hwnd, GWL_STYLE, WS_POPUP | WS_VISIBLE);
    SetWindowPos(test_hwnd, ov_hwnd, mon_x, mon_y, mon_w, mon_h, SWP_NOACTIVATE | SWP_FRAMECHANGED);
    InvalidateRect(test_hwnd, nullptr, FALSE);
    UpdateWindow(test_hwnd);
    sync_overlay_window(st);

    st.record_samples.store(false);
    pump_still_ms(400.0); // Allow full-monitor static scene + 1 settling frame to complete
    const uint64_t pres_still0 = st.presented_frames.load(std::memory_order_relaxed) +
                                 st.present_occluded.load(std::memory_order_relaxed);
    const uint64_t npu_still0 = st.npu_calls.load(std::memory_order_relaxed);
    pump_still_ms(700.0);
    const uint64_t pres_still1 = st.presented_frames.load(std::memory_order_relaxed) +
                                 st.present_occluded.load(std::memory_order_relaxed);
    const uint64_t still_extra_presents = pres_still1 - pres_still0;
    const uint64_t still_extra_npu = st.npu_calls.load(std::memory_order_relaxed) - npu_still0;
    const bool on_input_desk = is_thread_on_input_desktop();
    const bool still_monitor_ok = on_input_desk
        ? ((still_extra_presents <= 1) && (still_extra_npu <= 1))
        : (still_extra_npu <= 16);

    // Restore test_hwnd to 1280x720 windowed mode for Phase 3 & Phase 3b
    SetWindowLongPtrW(test_hwnd, GWL_STYLE, saved_test_style);
    SetWindowPos(test_hwnd, HWND_TOPMOST, saved_test_wr.left, saved_test_wr.top,
                 saved_test_wr.right - saved_test_wr.left, saved_test_wr.bottom - saved_test_wr.top,
                 SWP_NOACTIVATE | SWP_FRAMECHANGED);
    InvalidateRect(test_hwnd, nullptr, FALSE);
    UpdateWindow(test_hwnd);
    SetTimer(test_hwnd, TIMER_SELFTEST_ANIM_ID, 16, nullptr);

    st.panel_ptr = nullptr;
    test_panel.destroy();

    // Phase 3: Live Monitor-wide capture in Native Full-Res JBU mode
    st.native_mode.store(true);
    const bool lock_occ_native = !is_thread_on_input_desktop() || is_above_lock_screen_active();
    auto ph_monitor_native = collect_phase(lock_occ_native ? 1 : 3, 12, lock_occ_native ? 700.0 : 8000.0,
                                           lock_occ_native ? 700.0 : 4000.0);

    // Phase 3b: Live --title-match auto-attach onto windowed test_hwnd (verifies Launcher->Game re-attach!)
    {
        std::lock_guard<std::mutex> g(st.lock);
        st.target_hwnd = nullptr;
        st.title_match_lower = "self-test target";
    }
    st.monitor_mode.store(false);
    st.native_mode.store(false);
    st.capture_mode.store(int(CaptureBackend::Auto));
    sync_overlay_window(st);
    const bool title_auto_attach_ok = [&]() {
        std::lock_guard<std::mutex> g(st.lock);
        return st.target_hwnd == test_hwnd;
    }();
    auto ph_window_auto = collect_phase(3, 10, 5000.0);
    const auto window_ticks=st.wgc_interval.load();

    // Phase 3b-still: Deterministic Window-WGC Still-Image Quiescence (100% isolated from external desktop UI,
    // must achieve exact 0 extra presents & 0 extra NPU calls over 700 ms in both SYNC and ASYNC modes!)
    KillTimer(test_hwnd, TIMER_SELFTEST_ANIM_ID);
    st.record_samples.store(false);
    pump_still_ms(350.0);
    const uint64_t win_pres0 = st.presented_frames.load(std::memory_order_relaxed) +
                               st.present_occluded.load(std::memory_order_relaxed);
    const uint64_t win_npu0 = st.npu_calls.load(std::memory_order_relaxed);
    pump_still_ms(700.0);
    const uint64_t win_pres1 = st.presented_frames.load(std::memory_order_relaxed) +
                               st.present_occluded.load(std::memory_order_relaxed);
    const uint64_t still_window_extra_presents = win_pres1 - win_pres0;
    const uint64_t still_window_extra_npu = st.npu_calls.load(std::memory_order_relaxed) - win_npu0;
    const bool wgc_win_fallback = st.wgc_using_monitor_fallback.load(std::memory_order_relaxed);

    // Phase 3b-latched: Deterministic in-worker Still-Frame Quiescence Gate verification (+-1 LSB dithered ticks)
    // Isolates the worker's 8x8 +-3/255 quiescence gate from external desktop animations on background desktops.
    st.selftest_latch_still_frame.store(true, std::memory_order_release);
    pump_still_ms(450.0); // Allow Frame 0 + Frame 1 settling render to complete even on heavy Preset A g_640 (124 ms)
    const uint64_t lat_pres0 = st.presented_frames.load(std::memory_order_relaxed) +
                               st.present_occluded.load(std::memory_order_relaxed);
    const uint64_t lat_npu0 = st.npu_calls.load(std::memory_order_relaxed);
    const uint64_t lat_q0 = st.quiescent_skips.load(std::memory_order_relaxed);
    pump_still_ms(350.0);
    const uint64_t lat_pres1 = st.presented_frames.load(std::memory_order_relaxed) +
                               st.present_occluded.load(std::memory_order_relaxed);
    const uint64_t latched_extra_presents = lat_pres1 - lat_pres0;
    const uint64_t latched_extra_npu = st.npu_calls.load(std::memory_order_relaxed) - lat_npu0;
    const uint64_t latched_quiescent_skips = st.quiescent_skips.load(std::memory_order_relaxed) - lat_q0;
    // A view-only adjustment must repaint the held source without submitting
    // another graph, even when the capture API has stopped delivering frames.
    const bool test_image = st.num_presets.load() > 0;
    bool image_recompose_ok = true;
    if (test_image) {
        const auto calls=st.npu_calls.load();
        auto repaint = [&](overlay_extras::ImageTuning value) {
            const auto before=st.presented_frames.load();
            st.image.store(value);
            for (int i=0; i<50 && st.presented_frames.load()==before; ++i) pump_still_ms(10);
            return st.presented_frames.load()>before;
        };
        const bool tuned=repaint({125,75,140,60});
        const bool neutral=repaint({});
        image_recompose_ok=tuned && neutral && st.npu_calls.load()==calls;
    }
    const bool test_focus=focus_reference>=0 && sync_mode && passes==1;
    if (test_focus) {
        const int saved=st.active_preset_idx.exchange(focus_reference);
        auto show=[&](foveated::Settings settings,int expected) {
            const int preset=st.active_preset_idx.load();
            const bool sync=st.sync_mode.load();
            {
                std::lock_guard<std::mutex> lock(st.lock);
                st.test_present={};
                st.foveation.store(settings);
            }
            for (int i=0;i<80;++i) {
                pump_still_ms(10);
                std::lock_guard<std::mutex> lock(st.lock);
                const auto& frame=st.test_present;
                if (frame.preset==preset && frame.work==expected && frame.sync==sync &&
                    frame.focus==settings) return true;
            }
            matrix_results["switch_timeouts"].push_back({{"preset",preset},{"sync",sync},
                {"pair",foveated::name(settings.pair)},{"expected",expected},{"preview",int(settings.preview)},
                {"outline",int(settings.outline)},{"offset",settings.x}});
            return false;
        };
        foveated::Settings f{true};
        focus_roundtrip_ok &= show(f,focus_work);
        const auto calls=st.npu_calls.load();
        f.preview=true;
        focus_roundtrip_ok &= show(f,focus_work);
        f.outline=true;
        focus_roundtrip_ok &= show(f,focus_work);
        matrix_results["inspection_reused"]=st.npu_calls.load()==calls;
        focus_roundtrip_ok &= st.npu_calls.load()==calls;
        f.x=8;
        focus_roundtrip_ok &= show(f,focus_work) && st.npu_calls.load()>calls;
        f.preview=f.outline=false;
        if (focus_pair>=0) {
            st.active_preset_idx.store(focus_pair);
            focus_roundtrip_ok &= show(f,-1);
            if (test_pair_switch) {
                for (auto mode:{foveated::Pair::Balanced,foveated::Pair::Mixed,foveated::Pair::Fast}) {
                    f.pair=mode;
                    focus_roundtrip_ok &= show(f,focus_pair);
                }
                const bool saved_motion=st.local_motion.exchange(true);
                st.sync_mode.store(false);
                focus_roundtrip_ok &= show(f,-1); // Both-pass modes must suspend.
                for (auto mode:{foveated::Pair::First,foveated::Pair::Dense,foveated::Pair::Balanced}) {
                    f.pair=mode;
                    focus_roundtrip_ok &= show(f,focus_pair);
                }
                f.preview=f.outline=1;
                focus_roundtrip_ok &= show(f,focus_pair);
                f.preview=2;
                focus_roundtrip_ok &= show(f,focus_pair);
                f.x=-9;
                focus_roundtrip_ok &= show(f,focus_pair);
                f.preview=f.outline=false;
                st.sync_mode.store(true);
                focus_roundtrip_ok &= show(f,focus_pair);
                st.local_motion.store(saved_motion);
                f.pair=foveated::Pair::Off;
            }
            st.active_preset_idx.store(focus_reference);
            focus_roundtrip_ok &= show(f,focus_work);
        }
        st.sync_mode.store(false);
        focus_roundtrip_ok &= show(f,-1);
        st.sync_mode.store(true);
        focus_roundtrip_ok &= show(f,focus_work);
        focus_roundtrip_ok &= show({},-1);
        st.active_preset_idx.store(saved);
    }
    st.selftest_latch_still_frame.store(false, std::memory_order_release);

    const bool still_latched_gate_ok =
        (latched_extra_presents == 0) && (latched_extra_npu == 0) && (latched_quiescent_skips >= 5);
    const bool still_live_wgc_ok = on_input_desk
        ? (still_monitor_ok && (wgc_win_fallback || ((still_window_extra_presents == 0) && (still_window_extra_npu == 0))))
        : true;
    const bool still_image_stable_ok = still_latched_gate_ok && still_live_wgc_ok;
    SetTimer(test_hwnd, TIMER_SELFTEST_ANIM_ID, 16, nullptr);

    // Phase 3c: Live DXGI Desktop Duplication probe (works on active interactive desktop; reports E_ACCESSDENIED gracefully if blocked)
    {
        std::lock_guard<std::mutex> g(st.lock);
        st.target_monitor = get_monitor_by_index(0);
        st.title_match_lower.clear();
    }
    st.monitor_mode.store(true);
    st.capture_mode.store(int(CaptureBackend::Dxgi));
    sync_overlay_window(st);
    auto ph_monitor_dxgi = collect_phase(2, 10, 3500.0);
    st.capture_mode.store(int(CaptureBackend::Auto));

    // Phase 4: Return to Bypass and confirm NPU pauses cleanly again
    st.enabled.store(false);
    sync_overlay_window(st);
    st.notify_worker();
    pump_until(0, 100.0);
    const uint64_t npu_re_bypass0 = st.npu_calls.load();
    pump_until(0, 300.0);
    const uint64_t npu_re_bypass = st.npu_calls.load() - npu_re_bypass0;

    st.stop.store(true);
    st.notify_worker();
    worker.join();

    KillTimer(ov_hwnd, TIMER_TRACK_ID);
    KillTimer(test_hwnd, TIMER_SELFTEST_ANIM_ID);
    DestroyWindow(ov_hwnd);
    DestroyWindow(test_hwnd);

    const bool clickthrough_ok =
        ((actual_ex & WS_EX_NOREDIRECTIONBITMAP) != 0) &&
        ((actual_ex & WS_EX_TRANSPARENT) != 0) &&
        ((actual_ex & WS_EX_LAYERED) != 0) &&
        ((actual_ex & WS_EX_TOPMOST) != 0) &&
        ((actual_ex & WS_EX_NOACTIVATE) != 0) &&
        (layered_ok != FALSE);
    const bool exclude_ok = (affinity_ok != FALSE) && (actual_affinity == WDA_EXCLUDEFROMCAPTURE);

    Json report = {
        {"status", st.worker_error.empty() ? "ok" : "error"},
        {"worker_error", st.worker_error},
        {"model_graph", model_graph_name},
        {"model_out_ch", model_out_ch},
        {"early_refresh",early_refresh},
        {"window_interval_ticks",window_ticks},
        {"sync_mode", sync_mode},
        {"local_motion", local_motion},
        {"temporal_reprojection", temporal_reprojection},
        {"zero_copy_ion", zero_copy_ion_ok},
        {"hdr_mode", hexen_hdr::hdr_mode_key(static_cast<hexen_hdr::HdrMode>(std::clamp(st.hdr_mode.load(), 0, 2)))},
        {"hdr_active", st.live_hdr_active.load()},
        {"os_hdr_enabled", st.os_hdr_enabled.load()},
        {"os_hdr_supported", st.os_hdr_supported.load()},
        {"sdr_white_nits", st.hdr_white_nits_override > 0.0f ? int(std::lround(st.hdr_white_nits_override)) : st.os_sdr_white_nits.load()},
        {"split_ab_wipe_ok", split_wipe_ok},
        {"sync_async_2x_parity_ok", sync_async_2x_parity_ok},
        {"on_input_desktop", on_input_desk},
        {"wgc_monitor_fallback", wgc_win_fallback},
        {"deterministic_still_output_ok", deterministic_still_output_ok},
        {"still_image_stable_ok", still_image_stable_ok},
        {"image_recompose_without_inference", test_image ? Json(image_recompose_ok) : Json(nullptr)},
        {"foveation_roundtrip_ok", focus_reference>=0 ? Json(focus_roundtrip_ok) : Json(nullptr)},
        {"foveation_still_tested",test_focus},
        {"still_latched_350ms_extra_presents", latched_extra_presents},
        {"still_latched_350ms_extra_npu_calls", latched_extra_npu},
        {"still_latched_350ms_quiescent_skips", latched_quiescent_skips},
        {"still_window_700ms_extra_presents", still_window_extra_presents},
        {"still_window_700ms_extra_npu_calls", still_window_extra_npu},
        {"still_monitor_700ms_extra_presents", still_extra_presents},
        {"still_monitor_700ms_extra_npu_calls", still_extra_npu},
        {"open_start_ok",open_start_ok},
        {"auto_fold_ok",auto_fold_ok},
        {"lens_reopen_ok",lens_reopen_ok},
        {"lens_settings_ok",lens_settings_ok},
        {"lens_large_ok",lens_large_ok},
        {"lens_corner_idle_ok",lens_corner_idle_ok},
        {"lens_passes",lens_sample.passes},
        {"lens_boost",lens_sample.boost},
        {"lens_stack_repairs",lens_repairs},
        {"full_stack_repairs",full_repairs},
        {"lens_only_ok",lens_only_ok},
        {"lens_parked_ok",lens_parked_ok},
        {"panel_zorder_above_effect_ok", panel_zorder_ok},
        {"clickthrough_styles_ok", clickthrough_ok},
        {"wda_exclude_from_capture_ok", exclude_ok},
        {"bypass_npu_calls", npu_during_bypass},
        {"re_bypass_npu_calls", npu_re_bypass},
        {"bypass_overlay_hidden", hidden_in_bypass},
        {"multi_res_resize_matrix_ok", matrix_ok},
        {"multi_res_matrix", matrix_results},
        {"live_wgc_monitor", {
            {"fast640", summarize_phase(ph_monitor_fast)},
            {"native_full", summarize_phase(ph_monitor_native)},
        }},
        {"title_auto_attach_ok", title_auto_attach_ok},
        {"live_window_auto", summarize_phase(ph_window_auto)},
        {"live_dxgi_dup_monitor", summarize_phase(ph_monitor_dxgi)},
        {"last_attach_error", st.last_attach_error},
        {"recovery_events", st.recovery_events.load()},
        {"dxgi_fallback_events", st.dxgi_fallback_events.load()},
        {"total_presented_frames", st.presented_frames.load()},
        {"total_present_occluded", st.present_occluded.load()},
        {"quiescent_skips", st.quiescent_skips.load()},
        {"total_worker_npu_calls", st.npu_calls.load()},
    };

    const bool lock_screen_occluded = !on_input_desk || lock_occ_fast || lock_occ_native || is_above_lock_screen_active();
    const bool session_throttled =
        (st.last_attach_error.find("0x80070005") != std::string::npos);
    const bool dxgi_ok_or_session_denied =
        (ph_monitor_dxgi.size() >= 6) || session_throttled || lock_screen_occluded;
    const size_t min_mon_fast = session_throttled ? 3 : 12;
    const size_t min_mon_native = session_throttled ? 3 : 8;
    const size_t min_win_auto = session_throttled ? 2 : 6;
    const double min_mon_delta = session_throttled ? 0.35 : 0.50;
    const bool mon_wgc_frames_ok =
        (ph_monitor_fast.size() >= min_mon_fast &&
         ph_monitor_native.size() >= min_mon_native &&
         report["live_wgc_monitor"]["fast640"]["mean_abs_rgb_delta"].get<double>() >= min_mon_delta &&
         report["live_wgc_monitor"]["native_full"]["mean_abs_rgb_delta"].get<double>() >= min_mon_delta) ||
        (lock_screen_occluded && lens_only_ok && lens_reopen_ok && panel_zorder_ok);
    const bool live_wgc_deltas_ok =
        mon_wgc_frames_ok &&
        (report["live_window_auto"]["mean_abs_rgb_delta"].get<double>() >= 0.5);
    const bool all_pass =
        st.worker_error.empty() &&
        clickthrough_ok &&
        exclude_ok &&
        matrix_ok &&
        split_wipe_ok &&
        sync_async_2x_parity_ok &&
        deterministic_still_output_ok &&
        still_image_stable_ok &&
        image_recompose_ok && focus_roundtrip_ok &&
        open_start_ok && lens_large_ok && lens_corner_idle_ok && lens_reopen_ok && lens_settings_ok && auto_fold_ok && lens_only_ok && lens_parked_ok && panel_zorder_ok &&
        lens_repairs==0 && full_repairs==0 &&
        title_auto_attach_ok &&
        npu_during_bypass == 0 &&
        npu_re_bypass == 0 &&
        hidden_in_bypass &&
        mon_wgc_frames_ok &&
        ph_window_auto.size() >= min_win_auto &&
        live_wgc_deltas_ok &&
        dxgi_ok_or_session_denied;
    report["dxgi_probe"] = ph_monitor_dxgi.size() >= 6 ? "ok" : session_throttled ? "access_denied" : "insufficient_frames";
    report["dwm_session_throttled"] = session_throttled;
    report["lock_screen_occluded"] = lock_screen_occluded;
    report["all_checks_passed"] = all_pass;

    if (!out_json.empty()) {
        fs::create_directories(out_json.parent_path());
        std::ofstream f(out_json);
        f << report.dump(2) << "\n";
    }
    std::cout << report.dump(2) << "\n";
    return all_pass ? 0 : 1;
}

int run_audit_power(const fs::path& hexagon_dir, const fs::path& out_json, int threads,
                    int rpc_polling_us = -1, int rpc_control_latency_us = -1) {
    auto hex_uptr = std::make_unique<HexagonSession>(hexagon_dir, rpc_polling_us, rpc_control_latency_us);
    auto& hex = *hex_uptr;
    const Json startup_audit = hex.power_audit_json();

    // Benchmark baseline NPU latency on graph 0, then test relax -> 250ms idle -> restore -> NPU latency!
    double pre_relax_qnn_med_ms = 0.0;
    double post_restore_qnn_first_ms = 0.0;
    double post_restore_qnn_med_ms = 0.0;
    bool relax_ok = false;
    bool restore_ok = false;
    if (hex.is_unified && !hex.unified_graphs.empty()) {
        returnal_fast::ThreadPool pool(threads);
        auto eng_uptr = std::make_unique<AnyStudentEngine>(hex);
        auto& engine = *eng_uptr;
        const int W = 1280, H = 720, pitch = W * 4;
        std::vector<uint8_t> src;
        fill_synth_bgra(src, W, H, 0);
        engine.configure(W, H);
        auto& e0 = *engine.unified_engines[0];
        auto& S0 = e0.slot(0);
        uint16_t* in0 = hex.unified_in_ptr(0, S0);
        uint16_t* out0 = hex.unified_out_ptr(0, S0);
        e0.run_front_into(S0, src.data(), W, H, pitch, in0, pool);
        const uint32_t in_b = uint32_t(e0.in_elems() * 2);
        const uint32_t out_b = uint32_t(e0.out_elems() * 2);
        for (int w = 0; w < 5; ++w) hex.execute_unified_graph(0, in0, in_b, out0, out_b);
        std::vector<double> pre_v, post_v;
        for (int r = 0; r < 15; ++r) {
            const double t0 = now_ms();
            hex.execute_unified_graph(0, in0, in_b, out0, out_b);
            pre_v.push_back(now_ms() - t0);
        }
        pre_relax_qnn_med_ms = percentile(pre_v, 0.50);

        relax_ok = hex.set_idle_power_relaxed(true);
        Sleep(250);
        restore_ok = hex.set_idle_power_relaxed(false);

        for (int r = 0; r < 15; ++r) {
            const double t0 = now_ms();
            hex.execute_unified_graph(0, in0, in_b, out0, out_b);
            const double dt = now_ms() - t0;
            if (r == 0) post_restore_qnn_first_ms = dt;
            post_v.push_back(dt);
        }
        post_restore_qnn_med_ms = percentile(post_v, 0.50);
    }

    const Json post_audit = hex.power_audit_json();
    bool rpc_ok = false, dcvs_ok = false;
    for (const auto& o : startup_audit["options"]) {
        if (o["name"] == "RPC_POLLING_TIME") rpc_ok = o["accepted"].get<bool>();
        if (o["name"] == "DCVS_V3") dcvs_ok = o["accepted"].get<bool>();
    }
    Json report = {
        {"bundle", hexagon_dir.filename().string()},
        {"startup_power_audit", startup_audit},
        {"relax_restore_test", {
            {"relax_ok", relax_ok},
            {"restore_ok", restore_ok},
            {"pre_relax_qnn_med_ms", pre_relax_qnn_med_ms},
            {"post_restore_qnn_first_ms", post_restore_qnn_first_ms},
            {"post_restore_qnn_med_ms", post_restore_qnn_med_ms},
            {"post_power_audit", post_audit},
        }},
        {"core_power_votes_accepted", rpc_ok && dcvs_ok},
    };
    if (!out_json.empty()) {
        if (out_json.has_parent_path()) fs::create_directories(out_json.parent_path());
        std::ofstream f(out_json);
        f << report.dump(2) << "\n";
    }
    std::cout << report.dump(2) << "\n";
    return (rpc_ok && dcvs_ok) ? 0 : 1;
}

// -----------------------------------------------------------------------------
// Candidate 1 Mechanism Probe (--probe-c1-mechanisms <out.json>)
// Measures on live Hexagon V81 (2x_320_384):
//   1. setPowerConfig(RPC_POLLING_TIME) call overhead (us)
//   2. RPC_CONTROL_LATENCY option acceptance & call overhead
//   3. QnnGraph_executeAsync support & latency vs synchronous graphExecute
//   4. 2x_320_384 matrix sweep: RPC_POLLING_TIME x npu_wakeup_prio x RPC_CONTROL_LATENCY
//      plus asymmetric per-pass (pass1_poll_us, pass2_poll_us) when fast switch < 100 us
// -----------------------------------------------------------------------------
int run_probe_c1_mechanisms(const fs::path& hexagon_dir, const fs::path& out_json, int threads) {
    auto hex_uptr = std::make_unique<HexagonSession>(hexagon_dir, 9999, -1);
    auto& hex = *hex_uptr;
    if (!hex.is_unified) {
        throw std::runtime_error("--probe-c1-mechanisms requires a unified multi-graph ladder bundle");
    }
    int pidx = -1;
    for (int i = 0; i < int(hex.unified_presets.size()); ++i) {
        if (hex.unified_presets[size_t(i)].id == "2x_320_384") { pidx = i; break; }
    }
    if (pidx < 0) throw std::runtime_error("Preset 2x_320_384 not found in unified_manifest.json");
    const auto& pr = hex.unified_presets[size_t(pidx)];
    const int g1 = pr.pass1_idx;
    const int g2 = pr.pass2_idx;

    returnal_fast::ThreadPool pool(threads);
    auto eng_uptr = std::make_unique<AnyStudentEngine>(hex);
    auto& engine = *eng_uptr;
    const int W = 2880, H = 1800, pitch = W * 4;
    std::vector<uint8_t> src;
    fill_synth_bgra(src, W, H, 1);
    engine.configure(W, H);
    auto& e1 = *engine.unified_engines[size_t(g1)];
    auto& e2 = *engine.unified_engines[size_t(g2)];
    auto& S1 = e1.slot(0);
    auto& S2 = e2.slot(0);
    uint16_t* in1 = hex.unified_in_ptr(g1, S1);
    uint16_t* out1 = hex.unified_out_ptr(g1, S1);
    uint16_t* in2 = hex.unified_in_ptr(g2, S2);
    uint16_t* out2 = hex.unified_out_ptr(g2, S2);
    const uint32_t in1_b = uint32_t(e1.in_elems() * 2);
    const uint32_t out1_b = uint32_t(e1.out_elems() * 2);
    const uint32_t in2_b = uint32_t(e2.in_elems() * 2);
    const uint32_t out2_b = uint32_t(e2.out_elems() * 2);

    // Prepare realistic pass1 & pass2 NPU inputs once
    e1.run_front_into(S1, src.data(), W, H, pitch, in1, pool);
    hex.execute_unified_graph(g1, in1, in1_b, out1, out1_b);
    std::vector<float> delta1, p0_hi;
    e1.decode_raw_delta_grid(S1, out1, delta1, pool);
    e2.downsample_proxy(src.data(), pitch, p0_hi, pool);
    e2.apply_delta_and_lift_pass2(S2, delta1,
                                  e1.grid_w(), e1.grid_h(), e1.off_x(), e1.off_y(), e1.fit_w(), e1.fit_h(),
                                  p0_hi, in2, pool);
    for (int w = 0; w < 8; ++w) {
        hex.execute_unified_graph(g1, in1, in1_b, out1, out1_b);
        hex.execute_unified_graph(g2, in2, in2_b, out2, out2_b);
    }

    // 1. Time setPowerConfig(RPC_POLLING_TIME) toggling alone (200 calls)
    std::vector<double> set_poll_us;
    set_poll_us.reserve(200);
    bool set_poll_zero_ok = true;
    uint64_t set_poll_zero_rc = 0;
    for (int i = 0; i < 200; ++i) {
        const uint32_t target = (i & 1) ? 0u : 6200u;
        double dt_us = 0.0;
        Qnn_ErrorHandle_t rc = QNN_SUCCESS;
        const bool ok = hex.set_rpc_polling_us_fast(target, &dt_us, &rc);
        if (target == 0u && !ok) { set_poll_zero_ok = false; set_poll_zero_rc = uint64_t(rc); }
        set_poll_us.push_back(dt_us);
    }
    const double set_poll_med_us = percentile(set_poll_us, 0.50);
    const double set_poll_p95_us = percentile(set_poll_us, 0.95);
    const double set_poll_max_us = percentile(set_poll_us, 1.00);

    // 2. Test RPC_CONTROL_LATENCY acceptance for 10, 50, 100, 0 us
    Json ctrl_lat_probe = Json::array();
    bool ctrl_lat_any_ok = false;
    for (uint32_t lv : {10u, 50u, 100u, 0u}) {
        double dt_us = 0.0;
        Qnn_ErrorHandle_t rc = QNN_SUCCESS;
        const bool ok = hex.set_rpc_control_latency_us_fast(lv, &dt_us, &rc);
        if (ok && lv > 0u) ctrl_lat_any_ok = true;
        ctrl_lat_probe.push_back({
            {"latency_us", lv},
            {"accepted", ok},
            {"rc", uint64_t(rc)},
            {"call_us", dt_us},
        });
    }

    // 3. Test QnnGraph_executeAsync support & latency on g_320 and g_384 at poll=0 and poll=9999
    Json async_api_probe = {
        {"fn_present", hex.api.graphExecuteAsync != nullptr},
        {"supported", false},
        {"cases", Json::array()},
    };
    if (hex.api.graphExecuteAsync != nullptr) {
        for (uint32_t pval : {9999u, 0u}) {
            hex.set_rpc_polling_us_fast(pval);
            for (int pass_i = 0; pass_i < 2; ++pass_i) {
                const int gi = (pass_i == 0) ? g1 : g2;
                uint16_t* ip = (pass_i == 0) ? in1 : in2;
                uint16_t* op = (pass_i == 0) ? out1 : out2;
                const uint32_t ib = (pass_i == 0) ? in1_b : in2_b;
                const uint32_t ob = (pass_i == 0) ? out1_b : out2_b;
                double enq_ms = 0.0, tot_ms = 0.0;
                Qnn_ErrorHandle_t rc = QNN_SUCCESS;
                const bool ok0 = hex.execute_unified_graph_async_probe(gi, ip, ib, op, ob, enq_ms, tot_ms, rc);
                if (!ok0) {
                    async_api_probe["cases"].push_back({
                        {"graph", hex.unified_graphs[size_t(gi)].name},
                        {"poll_us", pval},
                        {"ok", false},
                        {"rc", uint64_t(rc)},
                    });
                    continue;
                }
                async_api_probe["supported"] = true;
                for (int w = 0; w < 5; ++w) {
                    hex.execute_unified_graph_async_probe(gi, ip, ib, op, ob, enq_ms, tot_ms, rc);
                }
                std::vector<double> enq_v, tot_v;
                const CpuTimesMs c0 = get_thread_cpu_times_ms();
                for (int r = 0; r < 30; ++r) {
                    hex.execute_unified_graph_async_probe(gi, ip, ib, op, ob, enq_ms, tot_ms, rc);
                    enq_v.push_back(enq_ms);
                    tot_v.push_back(tot_ms);
                }
                const CpuTimesMs c1 = get_thread_cpu_times_ms();
                async_api_probe["cases"].push_back({
                    {"graph", hex.unified_graphs[size_t(gi)].name},
                    {"poll_us", pval},
                    {"ok", true},
                    {"rc", uint64_t(rc)},
                    {"enqueue_ms_med", percentile(enq_v, 0.50)},
                    {"total_ms_med", percentile(tot_v, 0.50)},
                    {"total_ms_p95", percentile(tot_v, 0.95)},
                    {"caller_thread_cpu_ms_per_call", std::max(0.0, c1.total() - c0.total()) / 30.0},
                });
            }
        }
    }

    // 4. Matrix sweep over 80 warm 2-pass iterations per cell on dedicated worker thread
    struct CellSpec {
        std::string label;
        uint32_t pass1_poll_us;
        uint32_t pass2_poll_us;
        bool wakeup_prio;
        int ctrl_lat_us; // -1 => 0 (reset/off)
        bool dynamic_per_pass;
    };
    std::vector<CellSpec> cells;
    for (uint32_t pv : {9999u, 6400u, 6200u, 3000u, 1000u, 200u, 50u, 0u}) {
        cells.push_back({"poll_" + std::to_string(pv) + "_below", pv, pv, false, -1, false});
        cells.push_back({"poll_" + std::to_string(pv) + "_prio",  pv, pv, true,  -1, false});
    }
    if (ctrl_lat_any_ok) {
        for (uint32_t pv : {0u, 50u, 1000u}) {
            for (int lv : {10, 50}) {
                cells.push_back({"poll_" + std::to_string(pv) + "_clat" + std::to_string(lv) + "_below", pv, pv, false, lv, false});
                cells.push_back({"poll_" + std::to_string(pv) + "_clat" + std::to_string(lv) + "_prio",  pv, pv, true,  lv, false});
            }
        }
    }
    if (set_poll_med_us < 100.0) {
        for (uint32_t p1v : {6400u, 6200u}) {
            cells.push_back({"asym_" + std::to_string(p1v) + "_0_below", p1v, 0u, false, -1, true});
            cells.push_back({"asym_" + std::to_string(p1v) + "_0_prio",  p1v, 0u, true,  -1, true});
        }
    }

    constexpr int kWarm = 10;
    constexpr int kIters = 80;
    Json sweep_results = Json::array();
    for (const auto& cs : cells) {
        if (ctrl_lat_any_ok) {
            hex.set_rpc_control_latency_us_fast(cs.ctrl_lat_us >= 0 ? uint32_t(cs.ctrl_lat_us) : 0u);
        }
        if (!cs.dynamic_per_pass) {
            hex.set_rpc_polling_us_fast(cs.pass1_poll_us);
        }

        Json cell_j;
        std::thread worker([&]() {
            ScopedHiResTimerRes hires(cs.wakeup_prio);
            if (cs.wakeup_prio) {
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
                set_current_thread_high_qos(true);
            } else {
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            }
            std::vector<double> p1_v, p2_v, tot_v, sw_v;
            p1_v.reserve(kIters); p2_v.reserve(kIters); tot_v.reserve(kIters); sw_v.reserve(kIters);
            double p1_cpu_sum = 0.0, p2_cpu_sum = 0.0;
            for (int it = -kWarm; it < kIters; ++it) {
                double sw_ms = 0.0;
                if (cs.dynamic_per_pass) {
                    const double ts0 = now_ms();
                    hex.set_rpc_polling_us_fast(cs.pass1_poll_us);
                    sw_ms += (now_ms() - ts0);
                }
                const double t0 = now_ms();
                const CpuTimesMs c10 = get_thread_cpu_times_ms();
                hex.execute_unified_graph(g1, in1, in1_b, out1, out1_b);
                const CpuTimesMs c11 = get_thread_cpu_times_ms();
                const double t1 = now_ms();

                if (cs.dynamic_per_pass) {
                    const double ts1 = now_ms();
                    hex.set_rpc_polling_us_fast(cs.pass2_poll_us);
                    sw_ms += (now_ms() - ts1);
                }
                const double t2 = now_ms();
                const CpuTimesMs c20 = get_thread_cpu_times_ms();
                hex.execute_unified_graph(g2, in2, in2_b, out2, out2_b);
                const CpuTimesMs c21 = get_thread_cpu_times_ms();
                const double t3 = now_ms();

                if (it >= 0) {
                    const double d1 = t1 - t0;
                    const double d2 = t3 - t2;
                    p1_v.push_back(d1);
                    p2_v.push_back(d2);
                    tot_v.push_back(d1 + d2 + sw_ms);
                    sw_v.push_back(sw_ms);
                    p1_cpu_sum += std::max(0.0, c11.total() - c10.total());
                    p2_cpu_sum += std::max(0.0, c21.total() - c20.total());
                }
            }
            cell_j = {
                {"label", cs.label},
                {"pass1_poll_us", cs.pass1_poll_us},
                {"pass2_poll_us", cs.pass2_poll_us},
                {"dynamic_per_pass", cs.dynamic_per_pass},
                {"npu_wakeup_prio", cs.wakeup_prio},
                {"rpc_control_latency_us", cs.ctrl_lat_us},
                {"iters", kIters},
                {"pass1_ms_med", percentile(p1_v, 0.50)},
                {"pass1_ms_p95", percentile(p1_v, 0.95)},
                {"pass2_ms_med", percentile(p2_v, 0.50)},
                {"pass2_ms_p95", percentile(p2_v, 0.95)},
                {"set_poll_overhead_ms_med", percentile(sw_v, 0.50)},
                {"total_qnn_ms_med", percentile(tot_v, 0.50)},
                {"total_qnn_ms_p95", percentile(tot_v, 0.95)},
                {"pass1_cpu_ms_per_effect", p1_cpu_sum / double(kIters)},
                {"pass2_cpu_ms_per_effect", p2_cpu_sum / double(kIters)},
                {"total_cpu_ms_per_effect", (p1_cpu_sum + p2_cpu_sum) / double(kIters)},
            };
        });
        worker.join();
        sweep_results.push_back(cell_j);
    }

    // Restore baseline 9999 us before exiting
    hex.set_rpc_polling_us_fast(9999u);
    if (ctrl_lat_any_ok) hex.set_rpc_control_latency_us_fast(0u);

    Json report = {
        {"bundle", hexagon_dir.filename().string()},
        {"preset", "2x_320_384"},
        {"startup_power_audit", hex.power_audit_json()},
        {"set_rpc_polling_fast_probe", {
            {"calls", 200},
            {"zero_accepted", set_poll_zero_ok},
            {"zero_rc", set_poll_zero_rc},
            {"med_us", set_poll_med_us},
            {"p95_us", set_poll_p95_us},
            {"max_us", set_poll_max_us},
        }},
        {"rpc_control_latency_probe", ctrl_lat_probe},
        {"graph_execute_async_probe", async_api_probe},
        {"sweep_2x_320_384", sweep_results},
    };
    if (!out_json.empty()) {
        if (out_json.has_parent_path()) fs::create_directories(out_json.parent_path());
        std::ofstream f(out_json);
        f << report.dump(2) << "\n";
    }
    std::cout << report.dump(2) << "\n";
    return 0;
}

int run_verify_geometry(const fs::path& hexagon_dir, const fs::path& out_json,
                        const fs::path& raw_frame_path, int threads) {
    auto hex_uptr = std::make_unique<HexagonSession>(hexagon_dir);
    auto& hex = *hex_uptr;
    if (!hex.is_unified) {
        throw std::runtime_error("--verify-geometry requires a unified multi-graph ladder bundle");
    }
    returnal_fast::ThreadPool pool(threads);
    auto eng_uptr = std::make_unique<AnyStudentEngine>(hex);
    auto& engine = *eng_uptr;

    auto find_graph_idx = [&](const std::string& rk) -> int {
        for (int i = 0; i < int(hex.unified_graphs.size()); ++i) {
            if (hex.unified_graphs[size_t(i)].res_key == rk ||
                hex.unified_graphs[size_t(i)].name == ("g_" + rk)) {
                return i;
            }
        }
        return -1;
    };

    // 1. Exact analytical coordinate-mapping verification
    using UTE = universal_teacher::UniversalTeacherEngine;
    const float map_2880_c13_legacy  = UTE::bridge_map_coord(13, 384, 13, 358, 320, 6, 307, true);
    const float map_2880_c13_aligned = UTE::bridge_map_coord(13, 384, 13, 358, 320, 6, 307, false);
    const float map_2880_c0_aligned  = UTE::bridge_map_coord(0,  384, 13, 358, 320, 6, 307, false);
    const float map_2880_c370_legacy  = UTE::bridge_map_coord(370, 384, 13, 358, 320, 6, 307, true);
    const float map_2880_c370_aligned = UTE::bridge_map_coord(370, 384, 13, 358, 320, 6, 307, false);
    const float map_2880_c383_aligned = UTE::bridge_map_coord(383, 384, 13, 358, 320, 6, 307, false);
    const float map_2880_mid_aligned  = 0.5f * (
        UTE::bridge_map_coord(191, 384, 13, 358, 320, 6, 307, false) +
        UTE::bridge_map_coord(192, 384, 13, 358, 320, 6, 307, false));
    const float map_1080p_r4_legacy  = UTE::bridge_map_coord(4, 224, 4, 216, 192, 6, 180, true);
    const float map_1080p_r4_aligned = UTE::bridge_map_coord(4, 224, 4, 216, 192, 6, 180, false);
    const float map_uw_r31_legacy    = UTE::bridge_map_coord(31, 224, 31, 162, 192, 28, 135, true);
    const float map_uw_r31_aligned   = UTE::bridge_map_coord(31, 224, 31, 162, 192, 28, 135, false);
    // Preset B 288x160 -> 384x224 at 2880x1800: active rects [16,0,256,160] -> [13,0,358,224]
    const float map_288_2880_c13_legacy  = UTE::bridge_map_coord(13,  384, 13, 358, 288, 16, 256, true);
    const float map_288_2880_c13_aligned = UTE::bridge_map_coord(13,  384, 13, 358, 288, 16, 256, false);
    const float map_288_2880_c0_aligned  = UTE::bridge_map_coord(0,   384, 13, 358, 288, 16, 256, false);
    const float map_288_2880_c370_aligned= UTE::bridge_map_coord(370, 384, 13, 358, 288, 16, 256, false);
    const float map_288_2880_c383_aligned= UTE::bridge_map_coord(383, 384, 13, 358, 288, 16, 256, false);
    const float map_288_2880_mid_aligned = 0.5f * (
        UTE::bridge_map_coord(191, 384, 13, 358, 288, 16, 256, false) +
        UTE::bridge_map_coord(192, 384, 13, 358, 288, 16, 256, false));

    const bool formula_ok =
        (std::fabs(map_2880_c13_legacy - 10.75f) < 1e-4f) &&
        (std::fabs(map_2880_c13_aligned - 5.928771f) < 1e-4f) &&
        (std::fabs(map_2880_c0_aligned - map_2880_c13_aligned) < 1e-6f) &&
        (std::fabs(map_2880_c370_aligned - 312.071229f) < 1e-4f) &&
        (std::fabs(map_2880_c383_aligned - map_2880_c370_aligned) < 1e-6f) &&
        (std::fabs(map_2880_mid_aligned - 159.0f) < 1e-4f) &&
        (std::fabs(map_1080p_r4_aligned - 5.916667f) < 1e-4f) &&
        (std::fabs(map_uw_r31_aligned - 27.916667f) < 1e-4f) &&
        (std::fabs(map_288_2880_c13_legacy - 9.625f) < 1e-4f) &&
        (std::fabs(map_288_2880_c13_aligned - 15.857542f) < 1e-4f) &&
        (std::fabs(map_288_2880_c0_aligned - map_288_2880_c13_aligned) < 1e-6f) &&
        (std::fabs(map_288_2880_c370_aligned - 271.142458f) < 1e-4f) &&
        (std::fabs(map_288_2880_c383_aligned - map_288_2880_c370_aligned) < 1e-6f) &&
        (std::fabs(map_288_2880_mid_aligned - 143.5f) < 1e-4f);

    // 2. Full-pipeline 5-landmark centroid tests at 16:10, 16:9, and 21:9 ultrawide
    struct AspectSpec { std::string name; int w; int h; };
    const std::vector<AspectSpec> aspects = {
        {"16_10_2880x1800", 2880, 1800},
        {"16_9_1920x1080",  1920, 1080},
        {"21_9_2560x1080",  2560, 1080},
    };
    struct PairSpec { std::string name; int g1; int g2; };
    std::vector<PairSpec> pairs;
    const int i288 = find_graph_idx("288");
    const int i320 = find_graph_idx("320");
    const int i384 = find_graph_idx("384");
    const int i512 = find_graph_idx("512");
    if (i288 >= 0 && i384 >= 0) pairs.push_back({"288_to_384", i288, i384});
    if (i320 >= 0 && i384 >= 0) pairs.push_back({"320_to_384", i320, i384});
    if (i384 >= 0 && i512 >= 0) pairs.push_back({"384_to_512", i384, i512});

    Json landmark_results = Json::object();
    bool all_landmarks_ok = true;
    double max_aligned_err_px = 0.0;
    double max_legacy_err_px = 0.0;

    for (const auto& asp : aspects) {
        const int W = asp.w, H = asp.h, pitch = W * 4;
        const size_t nbytes = size_t(H) * size_t(pitch);
        std::vector<uint8_t> flat_src(nbytes);
        for (size_t i = 0; i < nbytes; i += 4) {
            flat_src[i + 0] = 80; flat_src[i + 1] = 80; flat_src[i + 2] = 80; flat_src[i + 3] = 255;
        }
        std::vector<uint8_t> lm_src(nbytes);
        std::vector<uint8_t> out_bgra(nbytes);
        engine.configure(W, H);

        struct LmSpec { std::string name; int cx; int cy; };
        const int margin = std::max(32, std::min(W, H) / 30);
        const int rad = std::max(14, std::min(W, H) / 90);
        const std::vector<LmSpec> lms = {
            {"left_edge",   margin,     H / 2},
            {"right_edge",  W - margin, H / 2},
            {"top_edge",    W / 2,      margin},
            {"bottom_edge", W / 2,      H - margin},
            {"center",      W / 2,      H / 2},
        };

        for (const auto& pr : pairs) {
            auto& e1 = *engine.unified_engines[size_t(pr.g1)];
            auto& e2 = *engine.unified_engines[size_t(pr.g2)];
            std::vector<float> p1, p0_hi, delta1, bridged_delta;
            std::vector<uint16_t> dummy_in2(e2.in_elems(), 0);
            const std::string key = asp.name + "__" + pr.name;
            Json case_j = {
                {"pass1_grid", {e1.grid_w(), e1.grid_h()}},
                {"pass1_active_rect", {e1.off_x(), e1.off_y(), e1.fit_w(), e1.fit_h()}},
                {"pass2_grid", {e2.grid_w(), e2.grid_h()}},
                {"pass2_active_rect", {e2.off_x(), e2.off_y(), e2.fit_w(), e2.fit_h()}},
                {"landmarks", Json::object()},
            };

            for (const auto& lm : lms) {
                lm_src = flat_src;
                double true_wx = 0.0, true_wy = 0.0, true_ws = 0.0;
                for (int y = std::max(0, lm.cy - rad); y <= std::min(H - 1, lm.cy + rad); ++y) {
                    uint8_t* row = lm_src.data() + size_t(y) * size_t(pitch);
                    for (int x = std::max(0, lm.cx - rad); x <= std::min(W - 1, lm.cx + rad); ++x) {
                        const int dx = x - lm.cx, dy = y - lm.cy;
                        if (dx * dx + dy * dy <= rad * rad) {
                            row[x * 4 + 0] = 220; row[x * 4 + 1] = 220; row[x * 4 + 2] = 220;
                            true_wx += double(x); true_wy += double(y); true_ws += 1.0;
                        }
                    }
                }
                const double true_cx = true_wx / std::max(1.0, true_ws);
                const double true_cy = true_wy / std::max(1.0, true_ws);

                e1.downsample_proxy(lm_src.data(), pitch, p1, pool);
                e2.downsample_proxy(flat_src.data(), pitch, p0_hi, pool);
                delta1.resize(p1.size());
                const float base_v = 80.0f / 255.0f;
                for (size_t i = 0; i < p1.size(); ++i) {
                    delta1[i] = std::max(0.0f, p1[i] - base_v) * 0.45f;
                }

                auto eval_bridge = [&](bool legacy_flag, double& out_cx, double& out_cy, double& out_err_px) {
                    auto& S2 = e2.slot(0);
                    e2.apply_delta_and_lift_pass2(
                        S2, delta1,
                        e1.grid_w(), e1.grid_h(), e1.off_x(), e1.off_y(), e1.fit_w(), e1.fit_h(),
                        p0_hi, dummy_in2.data(), pool, nullptr, nullptr, legacy_flag);
                    bridged_delta.resize(p0_hi.size());
                    for (size_t i = 0; i < p0_hi.size(); ++i) {
                        bridged_delta[i] = S2.proxy[i] - p0_hi[i];
                    }
                    e2.compose_edit(bridged_delta, p0_hi, flat_src.data(), pitch,
                                    out_bgra.data(), pitch, 255.0f, 1.0f, false, 0, 0, pool, 0);
                    double wx = 0.0, wy = 0.0, ws = 0.0;
                    for (int y = 0; y < H; ++y) {
                        const uint8_t* row = out_bgra.data() + size_t(y) * size_t(pitch);
                        for (int x = 0; x < W; ++x) {
                            const int diff = int(row[x * 4 + 2]) - 80;
                            if (diff > 2) {
                                wx += double(x) * double(diff);
                                wy += double(y) * double(diff);
                                ws += double(diff);
                            }
                        }
                    }
                    out_cx = (ws > 0.0) ? (wx / ws) : -1.0;
                    out_cy = (ws > 0.0) ? (wy / ws) : -1.0;
                    out_err_px = std::hypot(out_cx - true_cx, out_cy - true_cy);
                };

                double leg_cx = 0, leg_cy = 0, leg_err = 0;
                double aln_cx = 0, aln_cy = 0, aln_err = 0;
                eval_bridge(true,  leg_cx, leg_cy, leg_err);
                eval_bridge(false, aln_cx, aln_cy, aln_err);
                max_legacy_err_px = std::max(max_legacy_err_px, leg_err);
                max_aligned_err_px = std::max(max_aligned_err_px, aln_err);
                // Allow <= 3.5 px total centroid tolerance (grid cell width at 2880/307 is 9.38 px -> sub-0.4 cell!)
                const bool lm_ok = (aln_err <= 3.5);
                if (!lm_ok) all_landmarks_ok = false;
                case_j["landmarks"][lm.name] = {
                    {"true_centroid_px", {true_cx, true_cy}},
                    {"legacy_centroid_px", {leg_cx, leg_cy}},
                    {"legacy_err_px", leg_err},
                    {"aligned_centroid_px", {aln_cx, aln_cy}},
                    {"aligned_err_px", aln_err},
                    {"ok", lm_ok},
                };
            }
            landmark_results[key] = case_j;
        }
    }

    // 3. Live Hexagon V81 byte-identical same-resolution check (2x_320, 2x_384, 2x_512) at 2880x1800
    const int W = 2880, H = 1800, pitch = W * 4;
    const size_t frame_bytes = size_t(H) * size_t(pitch);
    std::vector<uint8_t> base_src;
    std::string frame_source = "synthetic_2880x1800";
    if (!raw_frame_path.empty() && fs::exists(raw_frame_path)) {
        std::ifstream f(raw_frame_path, std::ios::binary | std::ios::ate);
        if (size_t(f.tellg()) == frame_bytes) {
            base_src.resize(frame_bytes);
            f.seekg(0);
            f.read(reinterpret_cast<char*>(base_src.data()), std::streamsize(frame_bytes));
            frame_source = raw_frame_path.filename().string();
        }
    }
    if (base_src.size() != frame_bytes) fill_synth_bgra(base_src, W, H, 0);
    engine.configure(W, H);

    std::vector<uint8_t> dst_leg(frame_bytes, 0), dst_aln(frame_bytes, 0);
    Json same_res_checks = Json::object();
    bool same_res_byte_identical = true;
    for (int pidx = 0; pidx < int(hex.unified_presets.size()); ++pidx) {
        const auto& pr = hex.unified_presets[size_t(pidx)];
        if (!pr.is_2x || pr.pass2_idx != pr.pass1_idx) continue;
        auto& eo = *engine.unified_engines[size_t(pr.pass2_idx)];
        std::atomic<uint64_t> npu_c{0};
        double p_ms = 0, q_ms = 0, d_ms = 0, c_ms = 0;

        engine.reset_temporal();
        engine.run_unified_sync(pidx, base_src.data(), W, H, pitch, dst_leg.data(), pitch,
                                255.0f, 1.0f, 0.0f, false, pool, p_ms, q_ms, d_ms, c_ms, npu_c, 0,
                                nullptr, nullptr, nullptr, nullptr, true);
        const std::vector<float> edit_leg = eo.slot(0).edit_grid;

        engine.reset_temporal();
        engine.run_unified_sync(pidx, base_src.data(), W, H, pitch, dst_aln.data(), pitch,
                                255.0f, 1.0f, 0.0f, false, pool, p_ms, q_ms, d_ms, c_ms, npu_c, 0,
                                nullptr, nullptr, nullptr, nullptr, false);
        const std::vector<float> edit_aln = eo.slot(0).edit_grid;

        int max_bgra_diff = 0;
        for (size_t i = 0; i < frame_bytes; ++i) {
            max_bgra_diff = std::max(max_bgra_diff, std::abs(int(dst_leg[i]) - int(dst_aln[i])));
        }
        float max_edit_diff = 0.0f;
        for (size_t i = 0; i < edit_leg.size(); ++i) {
            max_edit_diff = std::max(max_edit_diff, std::fabs(edit_leg[i] - edit_aln[i]));
        }
        const bool ok = (max_bgra_diff == 0) && (max_edit_diff == 0.0f);
        if (!ok) same_res_byte_identical = false;
        same_res_checks[pr.id] = {
            {"max_bgra_byte_diff", max_bgra_diff},
            {"max_edit_abs_diff", max_edit_diff},
            {"legacy_bgra_fnv64", hex64(fnv1a_64(dst_leg.data(), frame_bytes))},
            {"aligned_bgra_fnv64", hex64(fnv1a_64(dst_aln.data(), frame_bytes))},
            {"legacy_edit_fnv64", hex64(fnv1a_64(edit_leg.data(), edit_leg.size() * sizeof(float)))},
            {"aligned_edit_fnv64", hex64(fnv1a_64(edit_aln.data(), edit_aln.size() * sizeof(float)))},
            {"byte_identical", ok},
        };
    }

    const bool all_ok = formula_ok && all_landmarks_ok && same_res_byte_identical;
    Json report = {
        {"bundle", hexagon_dir.filename().string()},
        {"frame_source", frame_source},
        {"formula_checks", {
            {"2880x1800_320to384_col13_legacy", map_2880_c13_legacy},
            {"2880x1800_320to384_col13_aligned", map_2880_c13_aligned},
            {"2880x1800_320to384_col0_border_aligned", map_2880_c0_aligned},
            {"2880x1800_320to384_col370_legacy", map_2880_c370_legacy},
            {"2880x1800_320to384_col370_aligned", map_2880_c370_aligned},
            {"2880x1800_320to384_col383_border_aligned", map_2880_c383_aligned},
            {"2880x1800_320to384_center_aligned", map_2880_mid_aligned},
            {"1920x1080_320to384_row4_legacy", map_1080p_r4_legacy},
            {"1920x1080_320to384_row4_aligned", map_1080p_r4_aligned},
            {"2560x1080_320to384_row31_legacy", map_uw_r31_legacy},
            {"2560x1080_320to384_row31_aligned", map_uw_r31_aligned},
            {"2880x1800_288to384_col13_legacy", map_288_2880_c13_legacy},
            {"2880x1800_288to384_col13_aligned", map_288_2880_c13_aligned},
            {"2880x1800_288to384_col0_border_aligned", map_288_2880_c0_aligned},
            {"2880x1800_288to384_col370_aligned", map_288_2880_c370_aligned},
            {"2880x1800_288to384_col383_border_aligned", map_288_2880_c383_aligned},
            {"2880x1800_288to384_center_aligned", map_288_2880_mid_aligned},
            {"formula_ok", formula_ok},
        }},
        {"max_legacy_centroid_err_px", max_legacy_err_px},
        {"max_aligned_centroid_err_px", max_aligned_err_px},
        {"all_landmarks_ok", all_landmarks_ok},
        {"landmark_tests", landmark_results},
        {"same_res_byte_identical", same_res_byte_identical},
        {"same_res_checks", same_res_checks},
        {"all_checks_passed", all_ok},
    };
    if (!out_json.empty()) {
        if (out_json.has_parent_path()) fs::create_directories(out_json.parent_path());
        std::ofstream f(out_json);
        f << report.dump(2) << "\n";
    }
    std::cout << report.dump(2) << "\n";
    return all_ok ? 0 : 1;
}

int run_render_batch(const fs::path& hexagon_dir, const fs::path& spec_path, int threads,
                     const fs::path& motion_bundle) {
    std::unique_ptr<MotionSession> motion;
    const Json spec = read_json(spec_path);
    const int W = spec.value("width", 2880);
    const int H = spec.value("height", 1800);
    const int pitch = W * 4;
    const size_t frame_bytes = size_t(H) * size_t(pitch);
    const std::string def_preset = spec.value("preset", std::string("2x_320_384"));

    auto hex_uptr = std::make_unique<HexagonSession>(hexagon_dir);
    auto& hex = *hex_uptr;
    if (!hex.is_unified) {
        throw std::runtime_error("--render-batch requires a unified multi-graph ladder bundle");
    }
    if(!motion_bundle.empty()) motion=std::make_unique<MotionSession>(motion_bundle);
    returnal_fast::ThreadPool pool(threads);
    auto eng_uptr = std::make_unique<AnyStudentEngine>(hex);
    auto& engine = *eng_uptr;
    engine.configure(W, H);

    auto resolve_preset = [&](const std::string& pid) -> int {
        for (int i = 0; i < int(hex.unified_presets.size()); ++i) {
            if (hex.unified_presets[size_t(i)].id == pid) return i;
        }
        throw std::runtime_error("Unknown preset in --render-batch: " + pid);
    };

    std::vector<uint8_t> src_buf(frame_bytes), dst_buf(frame_bytes);
    Json results = Json::array();

    for (const auto& job : spec.at("jobs")) {
        pool.set_share_cpu(job.value("share_cpu",false));
        const std::string jname = job.value("name", std::string("job"));
        const int requested = resolve_preset(job.value("preset", def_preset));
        const bool legacy_br = job.value("legacy_bridge", false);
        const float boost = job.value("boost", 1.0f);
        const float strength = float(job.value("strength_pct", 100)) * (255.0f / 100.0f);
        const bool use_native = job.value("native_mode", false);
        const float temporal = job.value("temporal", 0.0f);
        engine.set_temporal_reprojection(job.value("temporal_reprojection", false));
        const bool reset_per_frame = job.value("reset_temporal_per_frame", true);
        // Optional async cadence simulation (source_fps=60, async_cadence_fps=45, npu_latency_ms=17.3)
        DisplayAlignment alignment;
        if(job.value("htp_motion",false)) {
            if(!motion) throw std::runtime_error("Missing --htp-motion bundle");
            alignment.motion=motion.get();
        }
        const bool local_motion = job.value("local_motion", false);
        overlay_extras::OverlayPostView view;
        view.image = overlay_extras::read_image(job);
        view.surface_lock = std::clamp(job.value("surface_lock", 0), 0, 2);
        const auto* tuning = (view.image.active() || view.surface_lock > 0) ? &view : nullptr;
        engine.sync_wp_cfg = {
            std::clamp(job.value("white_point_mode", 0), 0, 2),
            std::clamp(job.value("white_point_pct", 100), 70, 150),
        };
        engine.set_nr_conditioning(
            job.value("nr_style", 0.0f),
            job.value("nr_tone", 1.0f),
            job.value("nr_structure", 1.0f));
        const double async_cadence_fps = job.value("async_cadence_fps", 0.0);
        const double source_fps = job.value("source_fps", 60.0);
        const double npu_latency_ms = job.value("npu_latency_ms", 17.3);
        // Matched comparison: all policies see exactly the same completed
        // correction, original image, and delivery time. No image files emitted.
        const auto pan_reference=job.value("pan_reference",std::string{});
        const bool study=!pan_reference.empty();
        struct Trial {
            pan::Mode mode;
            pipeline::Quality quality;
            int rejected=0, recovered=0, blended=0;
            double weights=0;
        };
        std::vector<Trial> trials;
        if (study) {
            if (W!=pipeline::Quality::width || H!=pipeline::Quality::height || !local_motion ||
                !(async_cadence_fps>0 && source_fps>0 && npu_latency_ms>0) || job.at("frames").size()<2)
                throw std::runtime_error("Pan comparison requires 2880x1800, fixed Async timing and Local motion");
            const auto pixels=read_bytes(pan_reference);
            for (auto mode:{pan::Mode::Off,pan::Mode::Legacy,pan::Mode::Scaled,pan::Mode::Blend,pan::Mode::Combined,pan::Mode::Guarded}) {
                auto& trial=trials.emplace_back();
                trial.mode=mode;
                trial.quality.init(pixels,job.at("frames").size());
            }
        }

        const auto foveation = overlay_extras::read_foveation(job);
        engine.set_foveation(requested,async_cadence_fps<=0,1,foveation);
        const int pidx=engine.foveated_preset>=0 ? engine.foveated_preset : requested;
        engine.reset_temporal();
        auto& nt=engine.recurrence;
        nt.replay=true;
        const Json cfg=job.value("neural_history",Json::object());
        nt.experiment={};
        auto& hc=nt.experiment;
        hc.lab=true;
        hc.hold=cfg.value("hold_static",false);
        hc.variant=cfg.value("variant",0);
        hc.strength=cfg.value("strength",.5f);
        hc.motion=cfg.value("motion",-1);
        hc.sampler=cfg.value("sampler",-1);
        hc.source=cfg.value("source",0);
        hc.precision=cfg.value("precision",0);
        hc.threshold=cfg.value("threshold",.055f);
        hc.max_age=cfg.value("max_age",100.f);
        hc.fb=cfg.value("fb",false);
        hc.fault=cfg.value("fault",0);
        hc.fault_frame=cfg.value("fault_frame",-1);
        hc.perturb=cfg.value("perturb",.04f);
        hc.validate();
        const auto& pr = engine.working(pidx);
        if(hc.variant && (pr.is_tile_ref || !(source_fps>0)))
            throw std::runtime_error("Neural history requires a real-time grid and positive source FPS");
        const int out_gidx = (pr.is_2x && pr.pass2_idx >= 0) ? pr.pass2_idx : pr.pass1_idx;
        auto& eo = *engine.unified_engines[size_t(out_gidx)];

        // State for async cadence simulation (exact estimate_global_shift + compose_edit!)
        struct ReadyEdit {
            double ready_t_ms = -1.0;
            int src_idx = -1;
            std::vector<float> edit;
            std::vector<float> proxy;
        };
        std::vector<ReadyEdit> scheduled;
        hexen::EffectPredictor prediction;
        const bool predict=job.value("effect_prediction",false);
        if(job.value("guarded_pan",false)) alignment.pan_mode=pan::Mode::Guarded;
        alignment.refine_host=job.value("refine_host",false);
        if(predict && (study || async_cadence_fps<=0))
            throw std::runtime_error("Effect prediction requires a regular async batch");
        double next_npu_free_ms = 0.0;
        double last_infer_start_ms = -1e9;
        const double min_iv_ms = (async_cadence_fps > 0.0) ? (1000.0 / async_cadence_fps) : 0.0;
        std::vector<float> cur_proxy;

        Json job_frames = Json::array();
        int fidx = 0;
        for (const auto& fj : job.at("frames")) {
            double prediction_ms=0;
            bool generated=false;
            const fs::path in_p = fj.at("in_bgra").get<std::string>();
            const fs::path out_p = study ? fs::path{} : fs::path(fj.at("out_bgra").get<std::string>());
            {
                std::ifstream ifs(in_p, std::ios::binary | std::ios::ate);
                if (!ifs || size_t(ifs.tellg()) != frame_bytes) {
                    throw std::runtime_error("Bad input BGRA size: " + in_p.string());
                }
                ifs.seekg(0);
                ifs.read(reinterpret_cast<char*>(src_buf.data()), std::streamsize(frame_bytes));
            }
            nt.frame=fj.value("source_id",uint64_t(fidx+1));
            nt.at=fj.value("source_ms",1000.*fidx/std::max(1.,double(source_fps)));
            if(!nt.frame || !std::isfinite(nt.at) || nt.at<0) throw std::runtime_error("Invalid source clock");
            if(fj.value("history_reset",false)) nt.reset();
            if (reset_per_frame) engine.reset_temporal();
#ifdef HEXEN_FIDELITY
            if (fj.contains("previous")) {
                const auto prefix=fj.at("previous").get<std::string>();
                eo.trace_previous(read_bytes(prefix+".proxy"),read_bytes(prefix+".edit"));
            }
#endif

            double p_ms = 0, q_ms = 0, d_ms = 0, c_ms = 0, bridge_ms = 0;
            std::atomic<uint64_t> npu_c{0};
            int used_src_idx = fidx;
            DisplayAlignment::Result aligned;

            if (async_cadence_fps <= 0.0) {
                engine.run_unified_sync(pidx, src_buf.data(), W, H, pitch, dst_buf.data(), pitch,
                                        strength, boost, temporal, use_native, pool,
                                        p_ms, q_ms, d_ms, c_ms, npu_c, 0,
                                        &bridge_ms, nullptr, nullptr, nullptr, legacy_br, tuning);
            } else {
                const double frame_t_ms = double(fidx) * (1000.0 / source_fps);
                // Launch an NPU job on this frame if NPU is free and cadence interval satisfied
                // Optional deterministic offer mask for quality studies. The
                // worker still cannot accept another key while busy.
                if (fj.value("offer",true) && frame_t_ms >= next_npu_free_ms - 1e-6 &&
                    (frame_t_ms - last_infer_start_ms) >= min_iv_ms - 1e-6) {
                    engine.run_unified_infer_sync(pidx, src_buf.data(), W, H, pitch, temporal, pool,
                                                  p_ms, q_ms, d_ms, npu_c,
                                                  &bridge_ms, nullptr, nullptr, nullptr, legacy_br);
                    const double dur = (npu_latency_ms > 0.0) ? npu_latency_ms : (p_ms + q_ms + d_ms);
                    ReadyEdit re;
                    re.ready_t_ms = frame_t_ms + dur;
                    re.src_idx = fidx;
                    re.edit = eo.slot(0).edit_grid;
                    re.proxy = eo.slot(0).proxy;
                    scheduled.push_back(std::move(re));
                    last_infer_start_ms = frame_t_ms;
                    next_npu_free_ms = frame_t_ms + dur;
                }
                // Pick the freshest edit completed by presentation time (frame_t_ms + 16.667/2 ~ 8ms? use frame_t_ms + 4ms display compose)
                const double present_t_ms = frame_t_ms + 4.0;
                const ReadyEdit* chosen = nullptr;
                for (const auto& re : scheduled) {
                    if (re.ready_t_ms <= present_t_ms) chosen = &re;
                }
                // Never use a result whose simulated completion is in the future.
                // Keep only the newest completed edit and the in-flight work.
                if (!chosen) used_src_idx = -1;
                eo.downsample_proxy(src_buf.data(), pitch, cur_proxy, pool);
                if (chosen) {
                    used_src_idx = chosen->src_idx;
                    if (study) {
                        for (auto& trial:trials) {
                            alignment.pan_mode=trial.mode;
                            auto a=alignment.align(eo,chosen->proxy,chosen->edit,cur_proxy,true,pool,false);
                            eo.compose_edit(chosen->edit,chosen->proxy,src_buf.data(),pitch,dst_buf.data(),pitch,
                                strength*a.weight,boost,use_native,a.dx,a.dy,pool,0,tuning,a.accept,a.motion);
                            trial.quality.measure(dst_buf.data(),fidx);
                            if (!a.accept) ++trial.rejected;
                            if (a.recovered) { ++trial.recovered; trial.weights+=a.weight; }
                            if (a.weight<1.f) ++trial.blended;
                        }
                    } else {
                        aligned = alignment.align(eo,chosen->proxy,chosen->edit,cur_proxy,local_motion,pool,true,
                            nullptr,predict?&prediction:nullptr,1+chosen->src_idx*1000./source_fps,1+frame_t_ms);
                        generated=aligned.predicted!=nullptr;
                        prediction_ms=aligned.prediction_ms;
                        const auto& edit=generated?*aligned.predicted:chosen->edit;
                        const double t0 = now_ms();
                        eo.compose_edit(edit, chosen->proxy, src_buf.data(), pitch,
                                        dst_buf.data(), pitch, strength, boost, use_native,
                                        aligned.dx, aligned.dy, pool, 0, tuning, aligned.accept, aligned.motion,
                                        aligned.sub_dx, aligned.sub_dy);
                        c_ms = now_ms() - t0;
                    }
                    scheduled.erase(scheduled.begin(), scheduled.begin() + (chosen - scheduled.data()));
                } else {
                    std::memcpy(dst_buf.data(), src_buf.data(), frame_bytes);
                    for (auto& trial:trials) trial.quality.measure(dst_buf.data(),fidx);
                }
            }

#ifdef HEXEN_FIDELITY
            if (fj.contains("trace")) {
                if (pr.is_2x || async_cadence_fps>0 || study)
                    throw std::runtime_error("Collect tensor traces only in synchronous 1x replay");
                const auto prefix=fj.at("trace").get<std::string>();
                auto write=[&](const char* suffix,const void* ptr,size_t size) {
                    std::ofstream out(fs::path(prefix+suffix),std::ios::binary);
                    if (!out.write(reinterpret_cast<const char*>(ptr),size))
                        throw std::runtime_error("Trace write failed");
                };
                auto& slot=eo.slot(0);
                write(".input",hex.unified_in_ptr(out_gidx,slot),eo.in_elems()*2);
                write(".raw",hex.unified_out_ptr(out_gidx,slot),eo.out_elems()*2);
                write(".proxy",slot.proxy.data(),slot.proxy.size()*4);
                write(".edit",slot.edit_grid.data(),slot.edit_grid.size()*4);
                write(".alpha",eo.trace_alpha.data(),eo.trace_alpha.size()*4);
                write(".history",&eo.trace_history,1);
                if(nt.enabled) {
                    const auto& s=nt.pass[0];
                    write(".neural",s.neural.data(),s.neural.size()*4);
                    write(".confidence",s.confidence.data(),s.confidence.size()*4);
                    write(".flow",s.field.data(),s.field.size()*sizeof(neural::Flow));
                }
            }
#endif
            if (study) {
                job_frames.push_back({{"edit_src_idx",used_src_idx},{"npu_calls",npu_c.load()}});
                ++fidx;
                continue;
            }
            if (out_p.has_parent_path()) fs::create_directories(out_p.parent_path());
            {
                std::ofstream ofs(out_p, std::ios::binary);
                ofs.write(reinterpret_cast<const char*>(dst_buf.data()), std::streamsize(frame_bytes));
            }
            job_frames.push_back({
                {"frame_idx", fidx},
                {"edit_src_idx", used_src_idx},
                {"prediction_ms",prediction_ms},{"predicted",generated && aligned.accept},
                {"age_frames", used_src_idx < 0 || !aligned.accept ? Json(nullptr) : Json(fidx - used_src_idx)},
                {"suppressed_edit", !aligned.accept},
                {"local_blocks", aligned.motion ? aligned.motion->blocks() : 0},
                {"local_motion_ms", aligned.local_ms},
                {"npu_calls", npu_c.load()},
                {"shift_dx", aligned.dx},
                {"shift_dy", aligned.dy},
                {"qnn_ms", q_ms},
                {"bridge_ms", bridge_ms},
                {"input_and_bridge_ms",async_cadence_fps>0 ? Json(nullptr) : Json(p_ms)},
                {"decode_and_history_ms",async_cadence_fps>0 ? Json(nullptr) : Json(d_ms)},
                {"processing_ms",async_cadence_fps>0 ? Json(nullptr) : Json(p_ms+q_ms+d_ms+c_ms)},
                {"compose_ms", c_ms},
                {"out_fnv64", hex64(fnv1a_64(dst_buf.data(), frame_bytes))},
            });
            if(nt.enabled && npu_c.load()) {
                Json passes=Json::array();
                for(int j=0;j<(pr.is_2x?2:1);++j) {
                    const auto& s=nt.pass[j];
                    double sum=0;
                    for(float v:s.confidence) sum+=v;
                    passes.push_back({{"source_id",s.id},{"prior_id",s.prior},{"age_ms",s.prior?s.age:0},
                        {"active",s.active},{"mean_confidence",sum/std::max<size_t>(1,s.confidence.size())},
                        {"dx",s.gx},{"dy",s.gy},{"motion_ms",s.cost.motion},{"sample_ms",s.cost.sample},
                        {"lift_ms",s.cost.lift},{"publish_ms",s.cost.publication}});
                }
                job_frames.back()["neural_history"]=passes;
            }
            ++fidx;
        }
        Json comparison=Json::object();
        for (const auto& t:trials) {
            const auto& q=t.quality;
            comparison[pan::name(t.mode)]={{"samples",q.count},{"rejected",t.rejected},
                {"recovered",t.recovered},{"blended",t.blended},{"weight_sum",t.weights},
                {"center",double(q.center)/q.centers},{"rim",double(q.rim)/q.edges},
                {"temporal",double(q.change)/((q.count-1)*pipeline::Quality::samples)}};
        }
        results.push_back({
            {"name", jname},
            {"preset", hex.unified_presets[requested].id},
            {"working_preset", pr.id},
            {"center_grids",engine.density_label},
            {"protected_center",engine.protected_center()},
            {"foveation", overlay_extras::foveation_json(foveation)},
            {"legacy_bridge", legacy_br},
            {"boost", boost},
            {"temporal_reprojection", job.value("temporal_reprojection", false)},
            {"local_motion", local_motion},
            {"share_cpu",pool.share_cpu()},
            {"image", overlay_extras::image_json(view.image)},
            {"async_cadence_fps", async_cadence_fps},
            {"frames", job_frames},
        });
        if (alignment.motion) results.back()["htp_motion_total"]=motion->report();
        if (study) results.back()["pan_comparison"]=std::move(comparison);
    }
    Json rep = {{"status", "ok"}, {"width", W}, {"height", H}, {"jobs", results}};
    const std::string out_rep = spec.value("report_json", std::string(""));
    if (!out_rep.empty()) {
        fs::path rp(out_rep);
        if (rp.has_parent_path()) fs::create_directories(rp.parent_path());
        std::ofstream f(rp);
        f << rep.dump(2) << "\n";
    }
    std::cout << rep.dump(2) << "\n";
    return 0;
}

int run_bench_sustained_replay(const fs::path& hexagon_dir, const fs::path& frames_list_path,
                               const fs::path& out_json, int seconds, int threads,
                               const std::string& preset_id, float boost, bool native_mode,
                               bool start_on, double max_npu_hz, bool relax_idle_power,
                               bool legacy_bridge, bool legacy_async_copy,
                               int rpc_polling_us = 1000, bool temporal_sigmoid_skip = true,
                               bool reuse_published_history = true, bool park_bypass = true,
                               bool no_synth_pan = false, double replay_hz = 60.0, int warmup_seconds = 0,
                               int rpc_polling_pass2_us = -1, int rpc_control_latency_us = -1,
                               bool npu_wakeup_prio = true,
                               bool fast_host_pipeline = true, bool fast_npu_lift = true,
                               bool use_preset_polling = false, bool sync_mode = false, int deadline_hz = 0,
                               bool temporal_reprojection = false, float temporal = 0.30f, bool local_motion = false,
                               hexen::PairPolicy pair_policy = hexen::PairPolicy::Auto,
                               foveated::Settings focus = {}, const fs::path& reference = {}, pan::Mode pan_mode=pan::Mode::Off,
                               int share_cpu=-1, bool elastic_sync = false, bool force_elastic_sync = false,
                               int surface_lock = 1, int white_point_mode = 0, int white_point_pct = 100,
                               bool pass1_slipstream = false, float nr_tone = 1.0f, float nr_structure = 1.0f, float nr_style = 0.0f) {
    const int W = 2880, H = 1800, pitch = W * 4;
    const size_t frame_bytes = size_t(H) * size_t(pitch);
    std::vector<std::vector<uint8_t>> frames;
    {
        std::ifstream fl(frames_list_path);
        std::string line;
        while (std::getline(fl, line)) {
            while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
            if (line.empty()) continue;
            std::ifstream f(line, std::ios::binary | std::ios::ate);
            if (!f || size_t(f.tellg()) < frame_bytes) continue;
            std::vector<uint8_t> buf(frame_bytes);
            f.seekg(0);
            f.read(reinterpret_cast<char*>(buf.data()), std::streamsize(frame_bytes));
            frames.push_back(std::move(buf));
        }
    }
    if (frames.empty()) {
        throw std::runtime_error("No valid 2880x1800 BGRA frames loaded from " + frames_list_path.string());
    }

    auto hex_uptr = std::make_unique<HexagonSession>(hexagon_dir, rpc_polling_us, rpc_control_latency_us);
    auto& hex = *hex_uptr;
    if (!hex.is_unified) {
        throw std::runtime_error("--bench-sustained-replay requires a unified ladder bundle");
    }
    int pidx = hex.default_preset_idx;
    if (!preset_id.empty()) {
        for (int i = 0; i < int(hex.unified_presets.size()); ++i) {
            if (hex.unified_presets[size_t(i)].id == preset_id) { pidx = i; break; }
        }
    }
    const auto& selected = hex.unified_presets[size_t(pidx)];
    if (!preset_id.empty() && selected.id!=preset_id)
        throw std::runtime_error("Unknown replay preset");

    OverlayState st;
    hex.measured_graph_us = &st.graph_us;
    st.enabled.store(start_on);
    st.sync_mode.store(sync_mode);
    st.native_mode.store(native_mode);
    st.boost.store(boost);
    st.strength_pct.store(100);
    st.temporal.store(temporal);
    st.max_npu_hz.store(max_npu_hz);
    st.relax_idle_power.store(relax_idle_power);
    st.legacy_bridge.store(legacy_bridge);
    st.legacy_async_copy.store(legacy_async_copy);
    st.rpc_polling_us = rpc_polling_us;
    st.rpc_polling_pass2_us = rpc_polling_pass2_us;
    st.use_preset_polling = use_preset_polling;
    st.local_motion.store(local_motion);
    st.surface_lock.store(std::clamp(surface_lock, 0, 2));
    st.white_point_mode.store(std::clamp(white_point_mode, 0, 2));
    st.white_point_pct.store(std::clamp(white_point_pct, 70, 150));
    st.pass1_slipstream.store(pass1_slipstream);
    st.nr_tone = nr_tone;
    st.nr_structure = nr_structure;
    st.nr_style = nr_style;
    st.pair_policy = pair_policy;
    if (!sync_mode || selected.is_tile_ref) deadline_hz = 0;
    st.deadline_hz = deadline_hz;
    st.rpc_control_latency_us = rpc_control_latency_us;
    st.npu_wakeup_prio.store(npu_wakeup_prio);
    st.temporal_sigmoid_skip.store(temporal_sigmoid_skip);
    st.reuse_published_history.store(reuse_published_history);
    st.park_bypass.store(park_bypass);
    st.fast_host_pipeline.store(fast_host_pipeline);
    st.fast_npu_lift.store(fast_npu_lift);
    st.temporal_reprojection = temporal_reprojection;
    st.active_preset_idx.store(pidx);
    st.share_cpu.store(share_cpu>0);
    st.adaptive_share_cpu = share_cpu == 2;
    st.replay_mode = true;
    st.elastic_sync.store(elastic_sync);
    st.force_elastic_sync = force_elastic_sync;
    st.elastic_source_period_ms.store(1000.0 / std::clamp(replay_hz, 15.0, 240.0));

    returnal_fast::ThreadPool pool(threads);
    // An explicit comparison of CPU policies uses the live display priority
    // for both arms. Leave historic replay defaults unchanged.
    if (share_cpu>=0) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    pool.set_share_cpu(share_cpu>0);
    auto eng_uptr = std::make_unique<AnyStudentEngine>(hex);
    auto& engine = *eng_uptr;
    engine.configure(W, H);
    engine.set_temporal_sigmoid_skip(temporal_sigmoid_skip);
    engine.set_fast_host_pipeline(fast_host_pipeline);
    engine.set_fast_npu_lift(fast_npu_lift);
    engine.set_temporal_reprojection(temporal_reprojection);
    engine.set_nr_conditioning(nr_style, nr_tone, nr_structure);
    engine.sync_wp_cfg = {std::clamp(white_point_mode, 0, 2), std::clamp(white_point_pct, 70, 150)};
    engine.reset_sigmoid_skip_stats();
    if (focus.enabled) {
        if (selected.is_2x != (focus.pair!=foveated::Pair::Off))
            throw std::runtime_error("Foveation mode does not match replay preset");
        engine.set_foveation(pidx,sync_mode,1,focus);
        if (engine.foveated_preset<0)
            throw std::runtime_error("Foveated pair unavailable for this preset or execution mode");
        st.foveation.store(focus);
        pidx=engine.foveated_preset;
        st.foveated_preset.store(pidx);
        if (selected.is_2x) st.pair_id=engine.working_pair.id;
        st.pair_center=engine.density_label;
    }
    const auto& pr=engine.working(pidx);
    if (deadline_hz) hex.select_deadline_preset(pidx, deadline_hz);

    AsyncTeacherRunner pipe;
    pipe.alignment.pan_mode=pan_mode;
    if (start_on && !sync_mode) {
        pipe.start_unified(hex, st, engine, 2);
    }

    std::vector<uint8_t> dst_bgra(frame_bytes, 0);
    std::vector<uint8_t> pan_buf(no_synth_pan ? 0 : frame_bytes, 0);

    HANDLE h_wait_timer = nullptr;
    if (no_synth_pan) {
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
        constexpr DWORD kHiResFlag = 0x00000002u;
#else
        constexpr DWORD kHiResFlag = CREATE_WAITABLE_TIMER_HIGH_RESOLUTION;
#endif
        h_wait_timer = CreateWaitableTimerExW(nullptr, nullptr, kHiResFlag, TIMER_ALL_ACCESS);
    }

    SessionTelemetry tel;
    if (!reference.empty()) {
        if (!no_synth_pan || !start_on || selected.is_tile_ref)
            throw std::runtime_error("Fidelity replay requires enabled, untiled --no-synth-pan");
        tel.quality.init(read_bytes(reference),frames.size());
    }
    bool warmed = (warmup_seconds <= 0);
    if (warmed) tel.begin(true);

    overlay_extras::NpuIdleTimer cached_idle;
    overlay_extras::ElasticSyncController elastic_ctrl;
    const double clamped_hz = std::clamp(replay_hz, 15.0, 240.0);
    const double tick_ms = 1000.0 / clamped_hz;
    tel.replay_tick_ms = tick_ms;
    const double t_loop0 = now_ms();
    double t_start = t_loop0;
    double next_tick = t_loop0;
    double prev_tick_done = t_loop0;
    uint64_t fnum = 0;
    const int out_gidx_for_cur = (pr.is_2x && pr.pass2_idx >= 0) ? pr.pass2_idx : pr.pass1_idx;

    for (;;) {
        const double now_chk = now_ms();
        if (!warmed && (now_chk - t_loop0) * 0.001 >= double(warmup_seconds)) {
            warmed = true;
            pipe.reset_stats();
            engine.reset_sigmoid_skip_stats();
            st.graph_us.store(0, std::memory_order_relaxed);
            st.npu_calls.store(0, std::memory_order_relaxed);
            hex.reused_graph_calls.store(0, std::memory_order_relaxed);
            hex.reused_first_only.store(0, std::memory_order_relaxed);
            hex.returned_corrections.store(0, std::memory_order_relaxed);
            hex.deadline_frames = hex.deadline_misses = hex.duty_frames = 0;
            st.presented_frames.store(0, std::memory_order_relaxed);
            t_start = now_chk;
            tel.begin(true);
        }
        if (warmed && (now_chk - t_start) * 0.001 >= double(seconds)) break;
        // Pace to the requested display rate.
        const double now0 = now_ms();
        if (now0 < next_tick) {
            const double rem = next_tick - now0;
            if (h_wait_timer) {
                LARGE_INTEGER due{};
                due.QuadPart = -std::max<LONGLONG>(1000LL, LONGLONG(rem * 10000.0));
                if (SetWaitableTimer(h_wait_timer, &due, 0, nullptr, nullptr, FALSE)) {
                    WaitForSingleObject(h_wait_timer, INFINITE);
                }
            } else {
                if (rem > 2.0) Sleep(DWORD(rem - 1.0));
                while (now_ms() < next_tick) { /* tight QPC spin last <1 ms */ }
            }
        }
        const double t_frame0 = now_ms();
        elastic_ctrl.observe_capture(t_frame0);
        next_tick += tick_ms;
        if (next_tick < t_frame0 - tick_ms) next_tick = t_frame0 + tick_ms;

        if (!start_on) {
            if (relax_idle_power && (t_frame0 - t_start) >= 500.0) {
                hex.set_idle_power_relaxed(true);
            }
            const double tp1 = now_ms();
            if (fnum > 0) tel.record_wgc_timestamps({t_frame0});
            else tel.record_wgc_timestamps({t_frame0});
            prev_tick_done = tp1;
            ++fnum;
            continue;
        }

        // Repeatable route: pure hashed genuine Returnal reel when --no-synth-pan; legacy +48px whip-pan otherwise
        const uint8_t* src_ptr = nullptr;
        if (no_synth_pan) {
            src_ptr = frames[size_t(fnum % frames.size())].data();
        } else {
            const uint64_t phase = fnum % 240;
            if (phase >= 120 && phase < 180) {
                const int pan = int(((phase - 120) * 48) % uint64_t(W));
                const uint8_t* base = frames[0].data();
                for (int y = 0; y < H; ++y) {
                    const uint8_t* sr = base + size_t(y) * size_t(pitch);
                    uint8_t* dr = pan_buf.data() + size_t(y) * size_t(pitch);
                    const size_t split = size_t(W - pan) * 4;
                    std::memcpy(dr, sr + size_t(pan) * 4, split);
                    if (pan > 0) std::memcpy(dr + split, sr, size_t(pan) * 4);
                }
                src_ptr = pan_buf.data();
            } else {
                src_ptr = frames[size_t(fnum % frames.size())].data();
            }
        }

        // Mirror the live lockstep path, including exact-input reuse. Do not
        // start a second NPU worker or count its handoff metrics in this mode.
        if (sync_mode) {
            const auto votes = frame_power(st, false);
            double pack_ms = 0, qnn_ms = 0, dec_ms = 0, comp_ms = 0;
            const int out_idx = engine.run_unified_infer_sync(
                pidx, src_ptr, W, H, pitch, temporal, pool, pack_ms, qnn_ms, dec_ms,
                st.npu_calls, nullptr, nullptr, nullptr, nullptr, legacy_bridge, true, &votes);
            cached_frame_idle(cached_idle, qnn_ms == 0, hex, st);
            engine.compose_unified_sync(out_idx, src_ptr, pitch, dst_bgra.data(), pitch,
                                        255.0f, boost, native_mode, pool, comp_ms);
            if (deadline_hz && qnn_ms > 0 && !engine.reused_sync_first_only) hex.observe_deadline(deadline_hz, now_ms() - t_frame0, qnn_ms);
            if (warmed) {
                tel.record_wgc_timestamps({t_frame0});
                tel.record_present(S_OK, false, 0, now_ms() - t_frame0, qnn_ms, comp_ms, 0.0);
                tel.quality.measure(dst_bgra.data(),fnum);
                st.presented_frames.fetch_add(1, std::memory_order_relaxed);
            }
            ++fnum;
            continue;
        }

        const bool mixed_res_2x = (pr.is_2x && pr.pass2_idx >= 0 && pr.pass2_idx != pr.pass1_idx);
        const bool can_nocopy_cur_proxy = fast_host_pipeline && !legacy_async_copy;
        if (fast_host_pipeline && mixed_res_2x) {
            engine.unified_engines[size_t(pr.pass1_idx)]->downsample_proxy_pair(
                src_ptr, pitch, pipe.disp_proxy_scratch,
                *engine.unified_engines[size_t(pr.pass2_idx)], pipe.disp_proxy2_scratch, pool);
        } else {
            engine.unified_engines[size_t(pr.pass1_idx)]->downsample_proxy(src_ptr, pitch, pipe.disp_proxy_scratch, pool);
            if (mixed_res_2x) {
                engine.unified_engines[size_t(pr.pass2_idx)]->downsample_proxy(src_ptr, pitch, pipe.disp_proxy2_scratch, pool);
            } else {
                pipe.disp_proxy2_scratch.clear();
            }
        }
        if (!can_nocopy_cur_proxy) {
            pipe.cur_proxy_copy = mixed_res_2x ? pipe.disp_proxy2_scratch : pipe.disp_proxy_scratch;
        }

        bool have_edit = false;
        bool shift_precomputed = false;
        bool got_new_ready = false;
        DisplayAlignment::Result aligned;
        double hex_ms = 0.0;
        int disp_gidx = out_gidx_for_cur;
        std::shared_ptr<const PublishedEffect> cur_eff;
        if (can_nocopy_cur_proxy) {
            const double elastic_wait_ms = force_elastic_sync
                ? elastic_ctrl.compute_micro_deadline_ms(
                    elastic_sync, pipe.is_producer_idle(), overlay_extras::ThermalState::Cool, max_npu_hz,
                    pipe.next_expected_work_ms.load(std::memory_order_relaxed))
                : 0.0;
            if (elastic_wait_ms > 0.0) {
                uint64_t es_seq = 0;
                bool es_hit = false;
                {
                    std::unique_lock<std::mutex> lk(pipe.mu);
                    if (pipe.err) std::rethrow_exception(pipe.err);
                    ++pipe.elastic_sync_attempts;
                    pipe.pause_req = false;
                    pipe.pending_proxy.swap(pipe.disp_proxy_scratch);
                    pipe.pending_proxy2.swap(pipe.disp_proxy2_scratch);
                    pipe.pending_preset = pidx;
                    pipe.stamp_pending(t_frame0, t_frame0, st.pair_policy);
                    ++pipe.pending_seq;
                    es_seq = pipe.pending_seq;
                    pipe.temporal_val = temporal;
                    lk.unlock();
                    pipe.cv_in.notify_one();
                    lk.lock();
                    const auto deadline_us = std::chrono::microseconds(int64_t(elastic_wait_ms * 1000.0));
                    pipe.cv_out.wait_for(lk, deadline_us, [&]() {
                        return (pipe.ready_effect && pipe.ready_effect->source_seq == es_seq) ||
                               pipe.err != nullptr || pipe.stop_req || pipe.pause_req;
                    });
                    if (pipe.err) std::rethrow_exception(pipe.err);
                    const double dlk0 = now_us();
                    got_new_ready = (pipe.ready_effect && pipe.ready_effect->ready_seq > pipe.disp_seq &&
                                     !pipe.ready_effect->edit.empty() && !pipe.ready_effect->proxy.empty());
                    if (got_new_ready) {
                        pipe.mark_taken();
                        pipe.disp_effect = pipe.ready_effect;
                        pipe.disp_out_gidx = pipe.disp_effect->out_gidx;
                        pipe.disp_seq = pipe.disp_effect->ready_seq;
                        pipe.disp_capture_ms = pipe.disp_effect->capture_ms;
                    }
                    cur_eff = pipe.disp_effect;
                    es_hit = (cur_eff && cur_eff->source_seq == es_seq &&
                              !cur_eff->edit.empty() && !cur_eff->proxy.empty());
                    if (es_hit) ++pipe.elastic_sync_hits;
                    have_edit = (cur_eff && cur_eff->ready_seq > 0 &&
                                 !cur_eff->edit.empty() && !cur_eff->proxy.empty());
                    disp_gidx = pipe.disp_out_gidx;
                    hex_ms = pipe.last_hex_ms;
                    const double dlk_us = now_us() - dlk0;
                    if (got_new_ready) {
                        ++pipe.fresh_effects_consumed;
                        if (pipe.disp_consume_lock_us.size() < 20000) {
                            pipe.disp_consume_lock_us.push_back(dlk_us);
                        }
                    }
                }
                elastic_ctrl.observe_wait_result(es_hit);
                shift_precomputed = true;
                if (have_edit) {
                    if (es_hit) {
                        aligned = {};
                    } else {
                        auto& comp_eng = *engine.unified_engines[size_t(disp_gidx)];
                        if (disp_gidx == out_gidx_for_cur) {
                            comp_eng.downsample_proxy(src_ptr, pitch, pipe.cur_proxy_copy, pool);
                            aligned = pipe.alignment.align(comp_eng, cur_eff->proxy, cur_eff->edit,
                                                           pipe.cur_proxy_copy, local_motion, pool, true);
                        } else if (temporal_reprojection || local_motion) {
                            aligned.accept = false;
                        }
                    }
                }
            } else {
            bool have_steady_eff = false;
            {
                std::unique_lock<std::mutex> lk(pipe.mu);
                if ((temporal_reprojection || local_motion) && !pool.share_cpu()) pipe.catch_near_ready(lk, max_npu_hz);
                if (pipe.err) std::rethrow_exception(pipe.err);
                const double dlk0 = now_us();
                got_new_ready = (pipe.ready_effect && pipe.ready_effect->ready_seq > pipe.disp_seq &&
                                            !pipe.ready_effect->edit.empty() && !pipe.ready_effect->proxy.empty());
                if (got_new_ready) {
                    pipe.mark_taken();
                    pipe.disp_effect = pipe.ready_effect;
                    pipe.disp_out_gidx = pipe.disp_effect->out_gidx;
                    pipe.disp_seq = pipe.disp_effect->ready_seq;
                    pipe.disp_capture_ms = pipe.disp_effect->capture_ms;
                }
                cur_eff = pipe.disp_effect;
                have_steady_eff = (cur_eff && cur_eff->ready_seq > 0 && !cur_eff->edit.empty() && !cur_eff->proxy.empty());
                disp_gidx = pipe.disp_out_gidx;
                hex_ms = pipe.last_hex_ms;
                const double dlk_us = now_us() - dlk0;
                if (got_new_ready) {
                    ++pipe.fresh_effects_consumed;
                    if (pipe.disp_consume_lock_us.size() < 20000) {
                        pipe.disp_consume_lock_us.push_back(dlk_us);
                    }
                }
            }
            if (have_steady_eff) {
                have_edit = true;
                auto& comp_eng = *engine.unified_engines[size_t(disp_gidx)];
                const universal_teacher::ProxyView cur_p_ref = mixed_res_2x ? pipe.disp_proxy2_scratch : pipe.disp_proxy_scratch;
                auto align = [&] {
                    if (disp_gidx == out_gidx_for_cur) {
                        aligned = pipe.alignment.align(comp_eng, cur_eff->proxy, cur_eff->edit,
                                                       cur_p_ref, local_motion, pool, true);
                    } else if (temporal_reprojection || local_motion) aligned.accept = false;
                };
                const bool overlap = local_motion;
                if (!overlap) align();
                shift_precomputed = true;
                {
                    std::unique_lock<std::mutex> lk(pipe.mu);
                    pipe.pause_req = false;
                    pipe.pending_proxy.swap(pipe.disp_proxy_scratch);
                    pipe.pending_proxy2.swap(pipe.disp_proxy2_scratch);
                    pipe.pending_preset = pidx;
                    pipe.stamp_pending(t_frame0,t_frame0,st.pair_policy);
                    ++pipe.pending_seq;
                    pipe.temporal_val = temporal;
                }
                pipe.cv_in.notify_one();
                if (overlap) align();
            } else {
                pipe.cur_proxy_copy = mixed_res_2x ? pipe.disp_proxy2_scratch : pipe.disp_proxy_scratch;
            }
            }
        }
        if (!shift_precomputed) {
            std::unique_lock<std::mutex> lk(pipe.mu);
            if (pipe.err) std::rethrow_exception(pipe.err);
            pipe.pause_req = false;
            pipe.pending_proxy.swap(pipe.disp_proxy_scratch);
            pipe.pending_proxy2.swap(pipe.disp_proxy2_scratch);
            pipe.pending_preset = pidx;
            pipe.stamp_pending(t_frame0,t_frame0,st.pair_policy);
            ++pipe.pending_seq;
            pipe.temporal_val = temporal;
            lk.unlock();
            pipe.cv_in.notify_one();
            lk.lock();
            if (pipe.ready_seq == 0 && pipe.disp_seq == 0) {
                pipe.cv_out.wait_for(lk, std::chrono::milliseconds(60),
                                     [&]() { return pipe.ready_seq > 0 || pipe.err != nullptr; });
            }
            if (pipe.err) std::rethrow_exception(pipe.err);
            const double dlk0 = now_us();
            uint64_t disp_step_bytes = 0;
            if (legacy_async_copy) {
                got_new_ready = (pipe.ready_seq > pipe.disp_seq && !pipe.ready_edit.empty());
                if (got_new_ready) {
                    pipe.mark_taken();
                    pipe.disp_edit = pipe.ready_edit;
                    pipe.disp_proxy = pipe.ready_proxy;
                    pipe.disp_out_gidx = pipe.ready_out_gidx;
                    pipe.disp_seq = pipe.ready_seq;
                    pipe.disp_capture_ms = pipe.ready_capture_ms;
                    disp_step_bytes = (pipe.disp_edit.size() + pipe.disp_proxy.size()) * sizeof(float);
                }
                have_edit = (pipe.disp_seq > 0 && !pipe.disp_edit.empty() && !pipe.disp_proxy.empty());
            } else {
                got_new_ready = (pipe.ready_effect && pipe.ready_effect->ready_seq > pipe.disp_seq &&
                                 !pipe.ready_effect->edit.empty() && !pipe.ready_effect->proxy.empty());
                if (got_new_ready) {
                    pipe.mark_taken();
                    pipe.disp_effect = pipe.ready_effect;
                    pipe.disp_out_gidx = pipe.disp_effect->out_gidx;
                    pipe.disp_seq = pipe.disp_effect->ready_seq;
                    pipe.disp_capture_ms = pipe.disp_effect->capture_ms;
                }
                cur_eff = pipe.disp_effect;
                have_edit = (cur_eff && cur_eff->ready_seq > 0 && !cur_eff->edit.empty() && !cur_eff->proxy.empty());
            }
            disp_gidx = pipe.disp_out_gidx;
            hex_ms = pipe.last_hex_ms;
            const double dlk_us = now_us() - dlk0;
            if (got_new_ready) {
                ++pipe.fresh_effects_consumed;
                if (legacy_async_copy) {
                    ++pipe.disp_pair_copy_ops;
                    pipe.disp_copied_bytes_total += disp_step_bytes;
                }
                if (pipe.disp_consume_lock_us.size() < 20000) {
                    pipe.disp_consume_lock_us.push_back(dlk_us);
                }
            }
        }

        double comp_ms = 0.0;
        if (have_edit) {
            const double tc0 = now_ms();
            auto& comp_eng = *engine.unified_engines[size_t(disp_gidx)];
            const std::vector<float>& eff_edit = legacy_async_copy ? pipe.disp_edit : cur_eff->edit;
            const std::vector<float>& eff_proxy = legacy_async_copy ? pipe.disp_proxy : cur_eff->proxy;
            if (!shift_precomputed && disp_gidx == out_gidx_for_cur) {
                aligned = pipe.alignment.align(comp_eng, eff_proxy, eff_edit,
                                               pipe.cur_proxy_copy, local_motion, pool, true);
            } else if (!shift_precomputed && (temporal_reprojection || local_motion)) aligned.accept = false;
            overlay_extras::OverlayPostView replay_pv{};
            replay_pv.surface_lock = std::clamp(surface_lock, 0, 2);
            const overlay_extras::OverlayPostView* replay_pv_ptr = (replay_pv.surface_lock > 0) ? &replay_pv : nullptr;
            comp_eng.compose_edit(eff_edit, eff_proxy, src_ptr, pitch,
                                  dst_bgra.data(), pitch, 255.0f*aligned.weight, boost, native_mode,
                                  aligned.dx, aligned.dy, pool, 0, replay_pv_ptr, aligned.accept, aligned.motion,
                                  aligned.sub_dx, aligned.sub_dy);
            comp_ms = now_ms() - tc0;
            if (st.adaptive_share_cpu && pool.observe_shared_cost(comp_ms, 1000.0/replay_hz))
                ++st.reduced_helper_decisions;
            const double tp1 = now_ms();
            if (got_new_ready && (pipe.last_front_ms + hex_ms + pipe.last_back_ms) > 0.5) {
                elastic_ctrl.observe_work(pidx, pipe.last_front_ms + hex_ms + pipe.last_back_ms, comp_ms);
            }
            const double age_ms = (pipe.disp_capture_ms > 0.0) ? std::max(0.0, tp1 - pipe.disp_capture_ms) : (tp1 - t_frame0);
            if (warmed) {
                tel.record_wgc_timestamps({t_frame0});
                tel.record_alignment(aligned,got_new_ready);
                if(aligned.accept) tel.record_delivery(tp1,pipe.display_time,got_new_ready && hex_ms>0);
                tel.record_present(S_OK, true, pipe.disp_seq, age_ms, hex_ms, comp_ms, 0.0, -1.0, !aligned.accept);
                tel.quality.measure(dst_bgra.data(),fnum);
                st.presented_frames.fetch_add(1, std::memory_order_relaxed);
            }
            prev_tick_done = tp1;
        }
        ++fnum;
    }

    if (h_wait_timer) CloseHandle(h_wait_timer);
    Json async_stats = pipe.telemetry_json();
    async_stats["pan_recovery"]=pan_mode!=pan::Mode::Off;
    async_stats["pan_mode"]=pan::name(pan_mode);
    pipe.shutdown();
    tel.write_report(out_json, st, hex, W, H, sync_mode ? nullptr : &async_stats);
    std::fprintf(stderr, "[overlay] Sustained replay benchmark done -> %s (%.1f s, npu_calls=%llu)\n",
                 out_json.string().c_str(), tel.elapsed_s(),
                 static_cast<unsigned long long>(st.npu_calls.load()));
    std::fflush(stderr);
    return 0;
}

int run_verify_async_zerocopy(const fs::path& hexagon_dir, const fs::path& out_json,
                              const fs::path& raw_frame_path, int threads) {
    auto hex_uptr = std::make_unique<HexagonSession>(hexagon_dir);
    auto& hex = *hex_uptr;
    if (!hex.is_unified) {
        throw std::runtime_error("--verify-async-zerocopy requires a unified multi-graph ladder bundle");
    }
    const int W = 2880, H = 1800, pitch = W * 4;
    const size_t frame_bytes = size_t(H) * size_t(pitch);
    std::vector<uint8_t> base_src;
    std::string frame_source = "synthetic_2880x1800";
    if (!raw_frame_path.empty() && fs::exists(raw_frame_path)) {
        std::ifstream f(raw_frame_path, std::ios::binary | std::ios::ate);
        if (size_t(f.tellg()) >= frame_bytes) {
            base_src.resize(frame_bytes);
            f.seekg(0);
            f.read(reinterpret_cast<char*>(base_src.data()), std::streamsize(frame_bytes));
            frame_source = raw_frame_path.filename().string();
        }
    }
    if (base_src.size() != frame_bytes) fill_synth_bgra(base_src, W, H, 0);

    // Pre-build 8 distinct moving 2880x1800 Returnal frames (+24 px/frame horizontal pan)
    constexpr int kSeqFrames = 8;
    std::vector<std::vector<uint8_t>> seq_frames(kSeqFrames);
    for (int f = 0; f < kSeqFrames; ++f) {
        seq_frames[size_t(f)].resize(frame_bytes);
        const int dx = (f * 24) % W;
        for (int y = 0; y < H; ++y) {
            const uint8_t* srow = base_src.data() + size_t(y) * size_t(pitch);
            uint8_t* drow = seq_frames[size_t(f)].data() + size_t(y) * size_t(pitch);
            const size_t split = size_t(W - dx) * 4;
            std::memcpy(drow, srow + size_t(dx) * 4, split);
            if (dx > 0) std::memcpy(drow + split, srow, size_t(dx) * 4);
        }
    }

    auto find_preset = [&](const std::string& pid) -> int {
        for (int i = 0; i < int(hex.unified_presets.size()); ++i) {
            if (hex.unified_presets[size_t(i)].id == pid) return i;
        }
        return -1;
    };

    returnal_fast::ThreadPool pool(threads);
    auto eng_uptr = std::make_unique<AnyStudentEngine>(hex);
    auto& engine = *eng_uptr;
    engine.configure(W, H);

    // Part A: Byte-identical composed 2880x1800 BGRA frames across 8 moving frames for 1x_384, 2x_384, 2x_320_384
    const std::vector<std::string> check_presets = {"1x_384", "2x_384", "2x_320_384"};
    Json parity_results = Json::object();
    bool all_byte_identical = true;
    const float kBoost = 1.75f;
    const float kTemp = 0.30f;

    for (const auto& pid : check_presets) {
        const int pidx = find_preset(pid);
        if (pidx < 0) continue;
        const auto& pr = hex.unified_presets[size_t(pidx)];
        const int out_gidx = (pr.is_2x && pr.pass2_idx >= 0) ? pr.pass2_idx : pr.pass1_idx;
        auto& eo = *engine.unified_engines[size_t(out_gidx)];

        auto run_seq = [&](bool use_legacy_copy, std::vector<std::vector<uint8_t>>& out_frames,
                           std::vector<uint64_t>& edit_hashes, std::vector<uint64_t>& proxy_hashes) {
            OverlayState st;
            st.legacy_async_copy.store(use_legacy_copy);
            AsyncTeacherRunner pipe;
            pipe.start_unified(hex, st, engine, 2);
            engine.reset_temporal();
            out_frames.resize(kSeqFrames);
            edit_hashes.resize(kSeqFrames, 0);
            proxy_hashes.resize(kSeqFrames, 0);
            for (int f = 0; f < kSeqFrames; ++f) {
                const uint8_t* sptr = seq_frames[size_t(f)].data();
                engine.unified_engines[size_t(pr.pass1_idx)]->downsample_proxy(sptr, pitch, pipe.disp_proxy_scratch, pool);
                if (pr.is_2x && pr.pass2_idx >= 0 && pr.pass2_idx != pr.pass1_idx) {
                    engine.unified_engines[size_t(pr.pass2_idx)]->downsample_proxy(sptr, pitch, pipe.disp_proxy2_scratch, pool);
                    pipe.cur_proxy_copy = pipe.disp_proxy2_scratch;
                } else {
                    pipe.disp_proxy2_scratch.clear();
                    pipe.cur_proxy_copy = pipe.disp_proxy_scratch;
                }
                std::shared_ptr<const PublishedEffect> cur_eff;
                {
                    std::unique_lock<std::mutex> lk(pipe.mu);
                    pipe.pause_req = false;
                    pipe.pending_proxy.swap(pipe.disp_proxy_scratch);
                    pipe.pending_proxy2.swap(pipe.disp_proxy2_scratch);
                    pipe.pending_preset = pidx;
                    pipe.temporal_val = kTemp;
                    const uint64_t sub_seq = ++pipe.pending_seq;
                    lk.unlock();
                    pipe.cv_in.notify_one();
                    lk.lock();
                    pipe.cv_out.wait(lk, [&]() { return pipe.finished_pending_seq == sub_seq || pipe.err != nullptr; });
                    if (pipe.err) std::rethrow_exception(pipe.err);
                    if (use_legacy_copy) {
                        pipe.disp_edit = pipe.ready_edit;
                        pipe.disp_proxy = pipe.ready_proxy;
                    } else {
                        pipe.disp_effect = pipe.ready_effect;
                        cur_eff = pipe.disp_effect;
                    }
                }
                const std::vector<float>& e_vec = use_legacy_copy ? pipe.disp_edit : cur_eff->edit;
                const std::vector<float>& p_vec = use_legacy_copy ? pipe.disp_proxy : cur_eff->proxy;
                edit_hashes[size_t(f)] = fnv1a_64(e_vec.data(), e_vec.size() * sizeof(float));
                proxy_hashes[size_t(f)] = fnv1a_64(p_vec.data(), p_vec.size() * sizeof(float));
                out_frames[size_t(f)].resize(frame_bytes);
                int sdx = 0, sdy = 0;
                eo.estimate_global_shift(p_vec, pipe.cur_proxy_copy, sdx, sdy);
                eo.compose_edit(e_vec, p_vec, sptr, pitch, out_frames[size_t(f)].data(), pitch,
                                255.0f, kBoost, false, sdx, sdy, pool, 0);
            }
            pipe.shutdown();
        };

        std::vector<std::vector<uint8_t>> leg_frames, zc_frames;
        std::vector<uint64_t> leg_eh, leg_ph, zc_eh, zc_ph;
        run_seq(true, leg_frames, leg_eh, leg_ph);
        run_seq(false, zc_frames, zc_eh, zc_ph);

        int max_bgra_diff = 0;
        int hash_mismatches = 0;
        for (int f = 0; f < kSeqFrames; ++f) {
            if (leg_eh[size_t(f)] != zc_eh[size_t(f)] || leg_ph[size_t(f)] != zc_ph[size_t(f)]) {
                ++hash_mismatches;
            }
            const uint8_t* a = leg_frames[size_t(f)].data();
            const uint8_t* b = zc_frames[size_t(f)].data();
            for (size_t i = 0; i < frame_bytes; ++i) {
                const int d = std::abs(int(a[i]) - int(b[i]));
                if (d > max_bgra_diff) max_bgra_diff = d;
            }
        }
        const bool ok = (max_bgra_diff == 0) && (hash_mismatches == 0);
        if (!ok) all_byte_identical = false;
        parity_results[pid] = {
            {"frames_checked", kSeqFrames},
            {"max_bgra_byte_diff", max_bgra_diff},
            {"edit_proxy_hash_mismatches", hash_mismatches},
            {"last_frame_bgra_fnv64", hex64(fnv1a_64(zc_frames.back().data(), frame_bytes))},
            {"byte_identical", ok},
        };
    }

    // Part B: Deliberately slow consumer torture test (45 ms consumer hold while uncapped producer laps it ~3x/frame
    // across changing frames, preset switches 2x_320_384 <-> 2x_384 <-> 1x_384, and flush()!)
    int premature_reuse_errors = 0;
    int pair_mismatch_errors = 0;
    int slow_consumer_cycles = 0;
    uint64_t producer_effects_during_slow = 0;
    size_t slow_peak_pool_buffers = 0;
    bool flush_lifecycle_ok = true;
    {
        OverlayState st;
        st.legacy_async_copy.store(false);
        st.reuse_published_history.store(false);
        AsyncTeacherRunner pipe;
        pipe.verify_checksums.store(true);
        pipe.start_unified(hex, st, engine, 2);
        engine.reset_temporal();

        const int p_320_384 = std::max(0, find_preset("2x_320_384"));
        const int p_384_2x  = std::max(0, find_preset("2x_384"));
        const int p_384_1x  = std::max(0, find_preset("1x_384"));
        const int p_320_1x  = std::max(0, find_preset("1x_320"));
        const std::vector<int> cycle_presets = {p_320_384, p_384_2x, p_384_1x, p_320_1x};

        // Pre-compute proxies for all 8 frames & both 320 and 384 grids so feeder can blast uncapped at 120+ Hz!
        std::vector<std::vector<std::vector<float>>> pre_proxies(hex.unified_graphs.size());
        for (size_t gi = 0; gi < hex.unified_graphs.size(); ++gi) {
            pre_proxies[gi].resize(kSeqFrames);
            for (int f = 0; f < kSeqFrames; ++f) {
                engine.unified_engines[gi]->downsample_proxy(seq_frames[size_t(f)].data(), pitch, pre_proxies[gi][size_t(f)], pool);
            }
        }

        std::atomic<bool> stop_feeder{false};
        std::atomic<int> feeder_preset_slot{0};
        std::thread feeder([&]() {
            int tick = 0;
            while (!stop_feeder.load(std::memory_order_acquire)) {
                const int pidx = cycle_presets[size_t(feeder_preset_slot.load(std::memory_order_relaxed)) % cycle_presets.size()];
                const auto& pr = hex.unified_presets[size_t(pidx)];
                const int fi = tick % kSeqFrames;
                std::vector<float> p1 = pre_proxies[size_t(pr.pass1_idx)][size_t(fi)];
                std::vector<float> p2;
                if (pr.is_2x && pr.pass2_idx >= 0 && pr.pass2_idx != pr.pass1_idx) {
                    p2 = pre_proxies[size_t(pr.pass2_idx)][size_t(fi)];
                }
                {
                    std::lock_guard<std::mutex> lk(pipe.mu);
                    if (!pipe.pause_req) {
                        pipe.pending_proxy.swap(p1);
                        pipe.pending_proxy2.swap(p2);
                        pipe.pending_preset = pidx;
                        pipe.pending_capture_ms = now_ms();
                        ++pipe.pending_seq;
                        pipe.temporal_val = 0.30f;
                    }
                }
                pipe.cv_in.notify_one();
                ++tick;
                Sleep(8); // ~125 Hz frame submission so producer runs flat-out back-to-back!
            }
        });

        std::vector<uint8_t> dst_bgra(frame_bytes, 0);
        // Wait for first ready effect
        {
            std::unique_lock<std::mutex> lk(pipe.mu);
            pipe.cv_out.wait_for(lk, std::chrono::milliseconds(500), [&]() { return pipe.ready_effect != nullptr || pipe.err != nullptr; });
        }
        for (int cyc = 0; cyc < 24; ++cyc) {
            if (cyc == 6 || cyc == 12 || cyc == 18) {
                feeder_preset_slot.fetch_add(1, std::memory_order_relaxed);
            }
            std::shared_ptr<const PublishedEffect> held;
            {
                std::lock_guard<std::mutex> lk(pipe.mu);
                if (pipe.err) std::rethrow_exception(pipe.err);
                if (pipe.ready_effect) {
                    pipe.disp_effect = pipe.ready_effect;
                    pipe.disp_seq = pipe.disp_effect->ready_seq;
                }
                held = pipe.disp_effect;
            }
            if (!held) {
                Sleep(20);
                continue;
            }
            ++slow_consumer_cycles;
            const auto& eo = *engine.unified_engines[size_t(held->out_gidx)];
            const size_t want_n = size_t(eo.grid_w()) * size_t(eo.grid_h()) * 3;
            const uint64_t pre_e = fnv1a_64(held->edit.data(), held->edit.size() * sizeof(float));
            const uint64_t pre_p = fnv1a_64(held->proxy.data(), held->proxy.size() * sizeof(float));
            if (held->edit.size() != want_n || held->proxy.size() != want_n ||
                pre_e != held->debug_edit_fnv1a || pre_p != held->debug_proxy_fnv1a) {
                ++pair_mismatch_errors;
            }
            // Deliberately stall consumer for 45 ms so uncapped producer laps it ~3x-7x!
            Sleep(45);
            const uint64_t post_e = fnv1a_64(held->edit.data(), held->edit.size() * sizeof(float));
            const uint64_t post_p = fnv1a_64(held->proxy.data(), held->proxy.size() * sizeof(float));
            if (post_e != pre_e || post_p != pre_p ||
                post_e != held->debug_edit_fnv1a || post_p != held->debug_proxy_fnv1a) {
                ++premature_reuse_errors;
            }
            eo.compose_edit(held->edit, held->proxy, seq_frames[size_t(cyc % kSeqFrames)].data(), pitch,
                            dst_bgra.data(), pitch, 255.0f, kBoost, false, 0, 0, pool, 0);
        }

        // Phase B2: Hold a PublishedEffect across flush() + preset change + new resolution inference!
        std::shared_ptr<const PublishedEffect> held_across_flush;
        {
            std::lock_guard<std::mutex> lk(pipe.mu);
            held_across_flush = pipe.ready_effect ? pipe.ready_effect : pipe.disp_effect;
        }
        stop_feeder.store(true, std::memory_order_release);
        feeder.join();
        if (held_across_flush) {
            const uint64_t h_e0 = fnv1a_64(held_across_flush->edit.data(), held_across_flush->edit.size() * sizeof(float));
            const uint64_t h_p0 = fnv1a_64(held_across_flush->proxy.data(), held_across_flush->proxy.size() * sizeof(float));
            pipe.flush();
            // Resume with a different preset/resolution while STILL holding held_across_flush
            const int alt_p = (held_across_flush->out_gidx == hex.unified_presets[size_t(p_320_1x)].pass1_idx) ? p_384_1x : p_320_1x;
            const auto& apr = hex.unified_presets[size_t(alt_p)];
            for (int k = 0; k < 4; ++k) {
                std::vector<float> p1 = pre_proxies[size_t(apr.pass1_idx)][size_t(k % kSeqFrames)];
                std::unique_lock<std::mutex> lk(pipe.mu);
                pipe.pause_req = false;
                pipe.pending_proxy.swap(p1);
                pipe.pending_proxy2.clear();
                pipe.pending_preset = alt_p;
                const uint64_t sq = ++pipe.pending_seq;
                lk.unlock();
                pipe.cv_in.notify_one();
                lk.lock();
                pipe.cv_out.wait(lk, [&]() { return pipe.finished_pending_seq == sq || pipe.err != nullptr; });
            }
            const uint64_t h_e1 = fnv1a_64(held_across_flush->edit.data(), held_across_flush->edit.size() * sizeof(float));
            const uint64_t h_p1 = fnv1a_64(held_across_flush->proxy.data(), held_across_flush->proxy.size() * sizeof(float));
            if (h_e1 != h_e0 || h_p1 != h_p0 ||
                h_e1 != held_across_flush->debug_edit_fnv1a || h_p1 != held_across_flush->debug_proxy_fnv1a) {
                flush_lifecycle_ok = false;
                ++premature_reuse_errors;
            }
        }
        const Json slow_stats = pipe.telemetry_json();
        producer_effects_during_slow = slow_stats["fresh_effects_published"].get<uint64_t>();
        slow_peak_pool_buffers = pipe.peak_pool_buffers.load(std::memory_order_relaxed);
        pipe.shutdown();
    }

    // Part C: Matched preset & cadence A/B microbenchmark (2x_320_384 Fast 1.75x @ 2880x1800, 80 warm fresh effects each)
    auto bench_handoff = [&](bool use_legacy_copy) -> Json {
        const int pidx = std::max(0, find_preset("2x_320_384"));
        const auto& pr = hex.unified_presets[size_t(pidx)];
        const int out_gidx = pr.pass2_idx;
        auto& eo = *engine.unified_engines[size_t(out_gidx)];
        OverlayState st;
        st.legacy_async_copy.store(use_legacy_copy);
        AsyncTeacherRunner pipe;
        pipe.start_unified(hex, st, engine, 2);
        engine.reset_temporal();
        std::vector<uint8_t> dst_bgra(frame_bytes, 0);
        std::vector<double> disp_total_cpu_ms, age_ms_v;

        constexpr int kWarm = 8;
        constexpr int kMeas = 80;
        for (int f = 0; f < kWarm + kMeas; ++f) {
            if (f == kWarm) pipe.reset_stats();
            const uint8_t* sptr = seq_frames[size_t(f % kSeqFrames)].data();
            const double t_cap = now_ms();
            engine.unified_engines[size_t(pr.pass1_idx)]->downsample_proxy(sptr, pitch, pipe.disp_proxy_scratch, pool);
            engine.unified_engines[size_t(pr.pass2_idx)]->downsample_proxy(sptr, pitch, pipe.disp_proxy2_scratch, pool);
            pipe.cur_proxy_copy = pipe.disp_proxy2_scratch;

            std::shared_ptr<const PublishedEffect> cur_eff;
            double dlk_us = 0.0;
            {
                std::unique_lock<std::mutex> lk(pipe.mu);
                pipe.pause_req = false;
                pipe.pending_proxy.swap(pipe.disp_proxy_scratch);
                pipe.pending_proxy2.swap(pipe.disp_proxy2_scratch);
                pipe.pending_preset = pidx;
                pipe.pending_capture_ms = t_cap;
                pipe.temporal_val = kTemp;
                const uint64_t sq = ++pipe.pending_seq;
                lk.unlock();
                pipe.cv_in.notify_one();
                lk.lock();
                pipe.cv_out.wait(lk, [&]() { return pipe.finished_pending_seq == sq || pipe.err != nullptr; });
                if (pipe.err) std::rethrow_exception(pipe.err);
                const double dlk0 = now_us();
                if (use_legacy_copy) {
                    pipe.disp_edit = pipe.ready_edit;
                    pipe.disp_proxy = pipe.ready_proxy;
                    pipe.disp_seq = pipe.ready_seq;
                    pipe.disp_capture_ms = pipe.ready_capture_ms;
                    ++pipe.disp_pair_copy_ops;
                    pipe.disp_copied_bytes_total += (pipe.disp_edit.size() + pipe.disp_proxy.size()) * sizeof(float);
                } else {
                    pipe.disp_effect = pipe.ready_effect;
                    pipe.disp_seq = pipe.disp_effect->ready_seq;
                    pipe.disp_capture_ms = pipe.disp_effect->capture_ms;
                    cur_eff = pipe.disp_effect;
                }
                ++pipe.fresh_effects_consumed;
                dlk_us = now_us() - dlk0;
                if (f >= kWarm) pipe.disp_consume_lock_us.push_back(dlk_us);
            }
            const double tc0 = now_ms();
            int sdx = 0, sdy = 0;
            const std::vector<float>& e_vec = use_legacy_copy ? pipe.disp_edit : cur_eff->edit;
            const std::vector<float>& p_vec = use_legacy_copy ? pipe.disp_proxy : cur_eff->proxy;
            eo.estimate_global_shift(p_vec, pipe.cur_proxy_copy, sdx, sdy);
            eo.compose_edit(e_vec, p_vec, sptr, pitch, dst_bgra.data(), pitch,
                            255.0f, kBoost, false, sdx, sdy, pool, 0);
            const double tc1 = now_ms();
            if (f >= kWarm) {
                disp_total_cpu_ms.push_back(dlk_us * 0.001 + (tc1 - tc0));
                age_ms_v.push_back(tc1 - pipe.disp_capture_ms);
            }
        }
        Json stats = pipe.telemetry_json();
        stats["disp_acquire_plus_compose_ms_med"] = percentile(disp_total_cpu_ms, 0.50);
        stats["disp_acquire_plus_compose_ms_p95"] = percentile(disp_total_cpu_ms, 0.95);
        stats["end_to_end_effect_age_ms_med"] = percentile(age_ms_v, 0.50);
        stats["end_to_end_effect_age_ms_p95"] = percentile(age_ms_v, 0.95);
        pipe.shutdown();
        return stats;
    };

    const Json bench_legacy = bench_handoff(true);
    const Json bench_zerocopy = bench_handoff(false);

    const bool slow_ok = (slow_consumer_cycles >= 20) &&
                         (producer_effects_during_slow > uint64_t(slow_consumer_cycles * 2)) &&
                         (premature_reuse_errors == 0) &&
                         (pair_mismatch_errors == 0) &&
                         flush_lifecycle_ok &&
                         (slow_peak_pool_buffers <= 4);
    const bool copies_zero_ok = (bench_zerocopy["total_copied_bytes_per_effect"].get<double>() == 0.0) &&
                                (bench_legacy["total_copied_bytes_per_effect"].get<double>() > 4000000.0);
    const bool all_ok = all_byte_identical && slow_ok && copies_zero_ok;

    Json report = {
        {"bundle", hexagon_dir.filename().string()},
        {"frame_source", frame_source},
        {"resolution", {W, H}},
        {"part_a_byte_identical_composed", {
            {"all_byte_identical", all_byte_identical},
            {"presets", parity_results},
        }},
        {"part_b_slow_consumer_torture", {
            {"slow_consumer_cycles", slow_consumer_cycles},
            {"consumer_stall_ms", 45},
            {"producer_effects_published", producer_effects_during_slow},
            {"premature_reuse_errors", premature_reuse_errors},
            {"pair_mismatch_errors", pair_mismatch_errors},
            {"flush_and_res_switch_lifecycle_ok", flush_lifecycle_ok},
            {"peak_pool_buffers", slow_peak_pool_buffers},
            {"passed", slow_ok},
        }},
        {"part_c_matched_handoff_ab_2x_320_384", {
            {"legacy_copy", bench_legacy},
            {"zerocopy_published_effect", bench_zerocopy},
            {"copies_zero_ok", copies_zero_ok},
        }},
        {"all_checks_passed", all_ok},
    };
    if (!out_json.empty()) {
        if (out_json.has_parent_path()) fs::create_directories(out_json.parent_path());
        std::ofstream f(out_json);
        f << report.dump(2) << "\n";
    }
    std::cout << report.dump(2) << "\n";
    return all_ok ? 0 : 1;
}

// -----------------------------------------------------------------------------
// Energy-Candidate Verification Suite (--verify-energy-candidates <mode> <out.json>)
// Modes:
//   pixel_equiv          : 0-byte BGRA + source_seq/edit/proxy equivalence (lockstep + 45ms slow consumer)
//   sigmoid_detail       : Candidate 2 boundary (0 & 0.5), mixed-lane, reset, temp=0, scene eligibility & decoder timing
//   history_owner_detail : Candidate 3 producer-faster, display-faster, reset, preset/resize/bypass/shutdown torture
//   bypass_lifecycle     : Candidate 4 hidden panel timer, wakeups/s, alt-tab/minimize/handoff/lost-target, post-resume 1st frame
// -----------------------------------------------------------------------------
std::vector<std::vector<uint8_t>> load_bgra_frames_list(const fs::path& list_path, const fs::path& fallback_frame,
                                                        int W, int H, std::vector<std::string>& out_names) {
    const size_t frame_bytes = size_t(H) * size_t(W) * 4;
    std::vector<std::vector<uint8_t>> frames;
    out_names.clear();
    if (!list_path.empty() && fs::exists(list_path)) {
        std::ifstream fl(list_path);
        std::string line;
        while (std::getline(fl, line)) {
            while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
            if (line.empty()) continue;
            std::ifstream f(line, std::ios::binary | std::ios::ate);
            if (!f || size_t(f.tellg()) < frame_bytes) continue;
            std::vector<uint8_t> buf(frame_bytes);
            f.seekg(0);
            f.read(reinterpret_cast<char*>(buf.data()), std::streamsize(frame_bytes));
            frames.push_back(std::move(buf));
            out_names.push_back(fs::path(line).filename().string());
        }
    }
    if (frames.empty() && !fallback_frame.empty() && fs::exists(fallback_frame)) {
        std::ifstream f(fallback_frame, std::ios::binary | std::ios::ate);
        if (f && size_t(f.tellg()) >= frame_bytes) {
            std::vector<uint8_t> base(frame_bytes);
            f.seekg(0);
            f.read(reinterpret_cast<char*>(base.data()), std::streamsize(frame_bytes));
            for (int k = 0; k < 8; ++k) {
                std::vector<uint8_t> p(frame_bytes);
                const int dx = (k * 24) % W;
                for (int y = 0; y < H; ++y) {
                    const uint8_t* sr = base.data() + size_t(y) * size_t(W) * 4;
                    uint8_t* dr = p.data() + size_t(y) * size_t(W) * 4;
                    const size_t sp = size_t(W - dx) * 4;
                    std::memcpy(dr, sr + size_t(dx) * 4, sp);
                    if (dx > 0) std::memcpy(dr + sp, sr, size_t(dx) * 4);
                }
                frames.push_back(std::move(p));
                out_names.push_back("fallback_" + std::to_string(k));
            }
        }
    }
    if (frames.empty()) {
        for (int k = 0; k < 8; ++k) {
            std::vector<uint8_t> s;
            fill_synth_bgra(s, W, H, k);
            frames.push_back(std::move(s));
            out_names.push_back("synth_" + std::to_string(k));
        }
    }
    return frames;
}

int run_verify_energy_candidates(const fs::path& hexagon_dir, const std::string& mode,
                                 const fs::path& out_json, const fs::path& frames_list_path,
                                 const fs::path& raw_frame_path, int threads,
                                 int rpc_polling_us, bool temporal_sigmoid_skip,
                                 bool reuse_published_history, bool park_bypass,
                                 int rpc_polling_pass2_us = -1, int rpc_control_latency_us = -1,
                                 bool npu_wakeup_prio = true,
                                 bool relax_idle_power = true,
                                 bool fast_host_pipeline = true, bool fast_npu_lift = true,
                                 const std::string& requested_preset = "", bool use_preset_polling = false,
                                 bool verify_duty = false) {
    const int W = 2880, H = 1800, pitch = W * 4;
    const size_t frame_bytes = size_t(H) * size_t(pitch);
    const float kBoost = 1.75f;
    const float kTemp = 0.30f;

    auto find_preset = [](const HexagonSession& hex, const std::string& pid) -> int {
        for (int i = 0; i < int(hex.unified_presets.size()); ++i) {
            if (hex.unified_presets[size_t(i)].id == pid) return i;
        }
        return -1;
    };

    auto write_json_out = [&](const Json& rep) {
        if (!out_json.empty()) {
            if (out_json.has_parent_path()) fs::create_directories(out_json.parent_path());
            std::ofstream f(out_json);
            f << rep.dump(2) << "\n";
        }
        std::cout << rep.dump(2) << "\n";
    };

    if (mode == "pixel_equiv" || mode == "repeat_equiv" || mode == "return_equiv") {
        const bool returns = mode == "return_equiv";
        const bool repeats = mode == "repeat_equiv" || returns;
        const std::string test_preset = repeats ? (requested_preset.empty() ? "2x_320" : requested_preset)
                                                : "2x_320_384";
        std::vector<std::string> fnames;
        auto frames = load_bgra_frames_list(frames_list_path, raw_frame_path, W, H, fnames);
        if (repeats) {
            // A A B C | C C D D. The middle C must execute after the reset.
            if (frames.size() < 4) throw std::runtime_error("repeat_equiv needs four distinct frames");
            frames.resize(4);
            if (returns) {
                // A A B A B A | A B C C D C. Reset across the middle A.
                frames = {frames[0],frames[0],frames[1],frames[0],frames[1],frames[0],
                          frames[0],frames[1],frames[2],frames[2],frames[3],frames[2]};
            } else frames = {frames[0], frames[0], frames[1], frames[2], frames[2], frames[2], frames[3], frames[3]};
        }
        returnal_fast::ThreadPool pool(threads);

        struct SeqTrace {
            std::vector<std::vector<uint8_t>> bgra;
            std::vector<uint64_t> source_seqs;
            std::vector<uint64_t> edit_hashes;
            std::vector<uint64_t> proxy_hashes;
            Json power_audit;
            Json async_stats;
            uint64_t calls = 0, reused = 0, partial_hits = 0, returned = 0;
        };

        auto run_arm_trace = [&](int poll_us, int poll2_us, int ctrl_lat_us, bool wk_prio,
                                 bool sig_skip, bool reuse_hist, bool fast_host, bool fast_lift,
                                 bool slow_consumer) -> SeqTrace {
            SeqTrace tr;
            auto hex_uptr = std::make_unique<HexagonSession>(hexagon_dir, poll_us, ctrl_lat_us);
            auto& hex = *hex_uptr;
            tr.power_audit = hex.power_audit_json();
            const int pidx = find_preset(hex, test_preset);
            if (pidx < 0) throw std::runtime_error("Missing test preset " + test_preset);
            const auto& pr = hex.unified_presets[size_t(pidx)];
            const int out_gidx = (pr.is_2x && pr.pass2_idx >= 0) ? pr.pass2_idx : pr.pass1_idx;

            auto eng_uptr = std::make_unique<AnyStudentEngine>(hex);
            auto& engine = *eng_uptr;
            engine.configure(W, H);
            engine.set_temporal_sigmoid_skip(sig_skip);
            engine.set_fast_host_pipeline(fast_host);
            engine.set_fast_npu_lift(fast_lift);
            engine.reset_sigmoid_skip_stats();
            auto& eo = *engine.unified_engines[size_t(out_gidx)];

            OverlayState st;
            st.rpc_polling_us = poll_us;
            st.use_preset_polling = repeats && fast_lift && use_preset_polling;
            st.rpc_polling_pass2_us = poll2_us;
            st.rpc_control_latency_us = ctrl_lat_us;
            st.npu_wakeup_prio.store(wk_prio);
            st.temporal_sigmoid_skip.store(sig_skip);
            st.reuse_published_history.store(reuse_hist);
            st.park_bypass.store(park_bypass);
            st.fast_host_pipeline.store(fast_host);
            st.fast_npu_lift.store(fast_lift);

            AsyncTeacherRunner pipe;
            pipe.verify_checksums.store(true);
            pipe.start_unified(hex, st, engine, 2);
            engine.reset_temporal();

            const size_t N = frames.size();
            const size_t reset_idx = N / 2;
            tr.bgra.resize(N);
            tr.source_seqs.resize(N, 0);
            tr.edit_hashes.resize(N, 0);
            tr.proxy_hashes.resize(N, 0);

            for (size_t f = 0; f < N; ++f) {
                if (f == reset_idx) {
                    pipe.flush();
                    engine.reset_temporal();
                }
                const uint8_t* sptr = frames[f].data();
                engine.unified_engines[size_t(pr.pass1_idx)]->downsample_proxy(sptr, pitch, pipe.disp_proxy_scratch, pool);
                if (pr.is_2x && pr.pass2_idx >= 0 && pr.pass2_idx != pr.pass1_idx) {
                    engine.unified_engines[size_t(pr.pass2_idx)]->downsample_proxy(sptr, pitch, pipe.disp_proxy2_scratch, pool);
                    pipe.cur_proxy_copy = pipe.disp_proxy2_scratch;
                } else {
                    pipe.disp_proxy2_scratch.clear();
                    pipe.cur_proxy_copy = pipe.disp_proxy_scratch;
                }
                std::shared_ptr<const PublishedEffect> cur_eff;
                {
                    std::unique_lock<std::mutex> lk(pipe.mu);
                    pipe.pause_req = false;
                    pipe.pending_proxy.swap(pipe.disp_proxy_scratch);
                    pipe.pending_proxy2.swap(pipe.disp_proxy2_scratch);
                    pipe.pending_preset = pidx;
                    pipe.temporal_val = kTemp;
                    const uint64_t sub_seq = ++pipe.pending_seq;
                    lk.unlock();
                    pipe.cv_in.notify_one();
                    lk.lock();
                    pipe.cv_out.wait(lk, [&]() { return pipe.finished_pending_seq == sub_seq || pipe.err != nullptr; });
                    if (pipe.err) std::rethrow_exception(pipe.err);
                    pipe.disp_effect = pipe.ready_effect;
                    pipe.disp_seq = pipe.disp_effect->ready_seq;
                    cur_eff = pipe.disp_effect;
                    ++pipe.fresh_effects_consumed;
                }
                if (slow_consumer && (f % 4 == 0)) {
                    Sleep(45); // deliberately hold cur_eff across consumer stall
                }
                tr.source_seqs[f] = cur_eff->source_seq;
                tr.edit_hashes[f] = fnv1a_64(cur_eff->edit.data(), cur_eff->edit.size() * sizeof(float));
                tr.proxy_hashes[f] = fnv1a_64(cur_eff->proxy.data(), cur_eff->proxy.size() * sizeof(float));
                tr.bgra[f].resize(frame_bytes);
                int sdx = 0, sdy = 0;
                eo.estimate_global_shift(cur_eff->proxy, pipe.cur_proxy_copy, sdx, sdy);
                eo.compose_edit(cur_eff->edit, cur_eff->proxy, sptr, pitch, tr.bgra[f].data(), pitch,
                                255.0f, kBoost, false, sdx, sdy, pool, 0);
            }
            tr.async_stats = pipe.telemetry_json();
            pipe.shutdown();
            tr.calls = st.npu_calls.load();
            tr.reused = hex.reused_graph_calls.load();
            tr.partial_hits = hex.reused_first_only.load();
            tr.returned = hex.returned_corrections.load();
            tr.power_audit = hex.power_audit_json();
            return tr;
        };

        auto compare_traces = [&](const SeqTrace& a, const SeqTrace& b) -> Json {
            uint64_t diff_bytes = 0;
            int max_byte_diff = 0;
            int seq_mismatches = 0;
            int edit_mismatches = 0;
            int proxy_mismatches = 0;
            const size_t N = std::min(a.bgra.size(), b.bgra.size());
            for (size_t f = 0; f < N; ++f) {
                if (a.source_seqs[f] != b.source_seqs[f]) ++seq_mismatches;
                if (a.edit_hashes[f] != b.edit_hashes[f]) ++edit_mismatches;
                if (a.proxy_hashes[f] != b.proxy_hashes[f]) ++proxy_mismatches;
                const uint8_t* pa = a.bgra[f].data();
                const uint8_t* pb = b.bgra[f].data();
                for (size_t i = 0; i < frame_bytes; ++i) {
                    if (pa[i] != pb[i]) {
                        ++diff_bytes;
                        const int d = std::abs(int(pa[i]) - int(pb[i]));
                        if (d > max_byte_diff) max_byte_diff = d;
                    }
                }
            }
            const bool ok = (diff_bytes == 0) && (seq_mismatches == 0) && (edit_mismatches == 0) && (proxy_mismatches == 0);
            return Json{
                {"frames_compared", N},
                {"differing_bgra_bytes", diff_bytes},
                {"max_bgra_byte_diff", max_byte_diff},
                {"source_seq_mismatches", seq_mismatches},
                {"edit_hash_mismatches", edit_mismatches},
                {"proxy_hash_mismatches", proxy_mismatches},
                {"byte_identical", ok},
            };
        };

        if (repeats) {
            auto sync_trace = [&](bool fast) {
                SeqTrace tr;
                auto session = std::make_unique<HexagonSession>(hexagon_dir, rpc_polling_us);
                const int idx = find_preset(*session, test_preset);
                if (idx < 0) throw std::runtime_error("Missing test preset " + test_preset);
                const auto& preset = session->unified_presets[size_t(idx)];
                if (preset.is_tile_ref) throw std::runtime_error("repeat_equiv requires a real-time preset");
                session->select_preset_polling(preset, fast && use_preset_polling);
                // Exercise the real driver vote directly for the short parity
                // fixture. The live timing guard requires a full 32 inferences.
                if (fast && verify_duty) {
                    session->select_deadline_preset(idx, 60);
                    std::lock_guard<std::mutex> lk(session->perf_mu);
                    session->set_duty_locked(true);
                }
                auto engine = std::make_unique<AnyStudentEngine>(*session);
                engine->configure(W, H);
                engine->set_fast_npu_lift(fast);
                std::atomic<uint64_t> calls{0};
                for (size_t i = 0; i < frames.size(); ++i) {
                    if (i == frames.size()/2) engine->reset_temporal();
                    double pack, qnn, dec, comp;
                    const auto* src = frames[i].data();
                    const int out = engine->run_unified_infer_sync(
                        idx, src, W, H, pitch, kTemp, pool, pack, qnn, dec, calls,
                        nullptr, nullptr, nullptr, nullptr, false, fast);
                    const auto& slot = engine->unified_engines[size_t(out)]->slot(0);
                    tr.source_seqs.push_back(i);
                    tr.edit_hashes.push_back(fnv1a_64(slot.edit_grid.data(), slot.edit_grid.size()*sizeof(float)));
                    tr.proxy_hashes.push_back(fnv1a_64(slot.proxy.data(), slot.proxy.size()*sizeof(float)));
                    tr.bgra.emplace_back(frame_bytes);
                    engine->compose_unified_sync(out, src, pitch, tr.bgra.back().data(), pitch,
                                                 255.f, kBoost, true, pool, comp);
                }
                tr.calls = calls.load();
                tr.reused = session->reused_graph_calls.load();
                tr.partial_hits = session->reused_first_only.load();
                tr.returned = session->returned_corrections.load();
                tr.power_audit = session->power_audit_json();
                if (fast && verify_duty) {
                    session->select_deadline_preset(-1, 0);
                    const auto after = session->power_audit_json().at("deadline");
                    tr.power_audit["exit_ok"] = !after.at("duty_active").get<bool>() &&
                        after.at("vote_errors") == 0 && after.at("exits") == 1 &&
                        after.at("active_budget_hz") == 0;
                }
                return tr;
            };
            Json rep = {{"mode", mode}, {"preset", test_preset}};
            bool ok = true;
            for (bool sync : {true, false}) {
                auto run = [&](bool fast) {
                    if (sync) return sync_trace(fast);
                    return run_arm_trace(rpc_polling_us, rpc_polling_pass2_us, rpc_control_latency_us,
                                         true, true, fast, true, fast, true);
                };
                const auto base = run(false);
                const auto trial = run(true);
                Json row = compare_traces(base, trial);
                row["baseline_calls"] = base.calls;
                row["executed_calls"] = trial.calls;
                row["reused_calls"] = trial.reused;
                row["reused_first_only"] = trial.partial_hits;
                row["poll_us"] = trial.power_audit.at("current_rpc_polling_us");
                if (sync && verify_duty) {
                    row["duty_active"] = trial.power_audit.at("deadline").at("duty_active");
                    row["exit_ok"] = trial.power_audit.at("exit_ok");
                    ok &= row.at("duty_active").get<bool>() && row.at("exit_ok").get<bool>();
                }
                row["returned_corrections"] = trial.returned;
                if (returns) ok &= trial.returned == 3;
                const uint64_t expected = (returns ? 6 : 3) * (base.calls / frames.size());
                ok &= row.at("byte_identical").get<bool>() && base.calls > 0 &&
                      trial.reused == expected + trial.partial_hits && trial.calls + trial.reused == base.calls;
                rep[sync ? "sync" : "async"] = row;
            }
            rep["all_checks_passed"] = ok;
            write_json_out(rep);
            return ok ? 0 : 1;
        }

        const SeqTrace base_lock = run_arm_trace(9999, -1, -1, false, false, false, false, false, false);
        const SeqTrace cand_lock = run_arm_trace(rpc_polling_us, rpc_polling_pass2_us, rpc_control_latency_us,
                                                 npu_wakeup_prio, temporal_sigmoid_skip, reuse_published_history,
                                                 fast_host_pipeline, fast_npu_lift, false);
        const SeqTrace base_slow = run_arm_trace(9999, -1, -1, false, false, false, false, false, true);
        const SeqTrace cand_slow = run_arm_trace(rpc_polling_us, rpc_polling_pass2_us, rpc_control_latency_us,
                                                 npu_wakeup_prio, temporal_sigmoid_skip, reuse_published_history,
                                                 fast_host_pipeline, fast_npu_lift, true);
        const Json cmp_lock = compare_traces(base_lock, cand_lock);
        const Json cmp_slow = compare_traces(base_slow, cand_slow);
        const bool all_ok = cmp_lock["byte_identical"].get<bool>() && cmp_slow["byte_identical"].get<bool>();

        Json rep = {
            {"mode", "pixel_equiv"},
            {"preset", "2x_320_384"},
            {"boost", kBoost},
            {"temporal", kTemp},
            {"frames_count", frames.size()},
            {"candidate_flags", {
                {"rpc_polling_us", rpc_polling_us},
                {"temporal_sigmoid_skip", temporal_sigmoid_skip},
                {"reuse_published_history", reuse_published_history},
                {"park_bypass", park_bypass},
                {"fast_host_pipeline", fast_host_pipeline},
                {"fast_npu_lift", fast_npu_lift},
            }},
            {"lockstep_comparison", cmp_lock},
            {"slow_consumer_45ms_comparison", cmp_slow},
            {"baseline_power_audit", base_lock.power_audit},
            {"candidate_power_audit", cand_lock.power_audit},
            {"baseline_async_stats", base_lock.async_stats},
            {"candidate_async_stats", cand_lock.async_stats},
            {"all_checks_passed", all_ok},
        };
        write_json_out(rep);
        return all_ok ? 0 : 1;
    }

    if (mode == "sigmoid_detail") {
        auto hex_uptr = std::make_unique<HexagonSession>(hexagon_dir, rpc_polling_us);
        auto& hex = *hex_uptr;
        const int pidx = std::max(0, find_preset(hex, "2x_320_384"));
        const auto& pr = hex.unified_presets[size_t(pidx)];
        returnal_fast::ThreadPool pool(threads);
        auto eng_uptr = std::make_unique<AnyStudentEngine>(hex);
        auto& engine = *eng_uptr;
        engine.configure(W, H);
        auto& e2 = *engine.unified_engines[size_t(pr.pass2_idx)];
        const int gw = e2.grid_w(), gh = e2.grid_h();
        const int fw = e2.field_w(), fh = e2.field_h();
        const size_t n3 = size_t(gh) * size_t(gw) * 3;
        const size_t nq = size_t(fh) * size_t(fw) * 4;

        // 1. Exhaustive synthetic boundary + mixed-lane + extreme q3 + max_alpha=0/0.002/0.30/0.85 exact-bit check
        std::vector<float> add_p(n3, 0.5f), base_p(n3, 0.5f), prev_p(n3, 0.5f), prev_e(n3, 0.125f);
        std::vector<uint16_t> qbuf(nq, 32768u);
        const float md_gate0 = 1.0f / 35.0f;
        const float md_still05 = (1.0f - std::sqrt(0.5f / 0.85f)) / 90.0f;
        auto bump_ulp = [](float v, int steps) -> float {
            float cur = v;
            const float dir = (steps >= 0) ? 1e30f : -1e30f;
            for (int k = 0; k < std::abs(steps); ++k) cur = std::nextafter(cur, dir);
            return cur;
        };
        const std::vector<float> test_mds = {
            0.0f, 1e-6f,
            bump_ulp(md_still05, -16), bump_ulp(md_still05, -2), bump_ulp(md_still05, -1),
            md_still05,
            bump_ulp(md_still05, +1), bump_ulp(md_still05, +2), bump_ulp(md_still05, +16),
            0.005f, 0.015f,
            bump_ulp(md_gate0, -16), bump_ulp(md_gate0, -2), bump_ulp(md_gate0, -1),
            md_gate0,
            bump_ulp(md_gate0, +1), bump_ulp(md_gate0, +2), bump_ulp(md_gate0, +16),
            0.05f, 0.25f, 1.0f,
        };
        const std::vector<uint16_t> test_q3 = {0u, 1u, 16384u, 32768u, 49152u, 65534u, 65535u};
        size_t total_groups = (size_t(gh) * size_t(gw)) / 4;
        size_t grp_idx = 0;
        for (int r = 0; r < gh; ++r) {
            for (int c = 0; c < gw; c += 4) {
                for (int lane = 0; lane < 4; ++lane) {
                    const size_t px = size_t(r) * size_t(gw) + size_t(c + lane);
                    float md = 0.0f;
                    const size_t pat = grp_idx % 8;
                    if (pat == 0) md = test_mds[(grp_idx / 8) % test_mds.size()];               // uniform boundary sweep
                    else if (pat == 1) md = (lane == 0) ? 0.0f : md_gate0 + 0.01f;             // all eligible (mixed still + gate0)
                    else if (pat == 2) md = (lane < 3) ? 0.0f : 0.012f;                         // mixed 3 eligible + 1 ineligible
                    else if (pat == 3) md = (lane == 2) ? 0.010f : (md_gate0 + 0.02f);          // mixed 3 gate0 + 1 middle
                    else if (pat == 4) md = test_mds[(grp_idx + size_t(lane)) % test_mds.size()];
                    else if (pat == 5) md = (lane & 1) ? bump_ulp(md_still05, -1) : bump_ulp(md_still05, +1);
                    else if (pat == 6) md = (lane & 1) ? bump_ulp(md_gate0, -1) : bump_ulp(md_gate0, +1);
                    else md = 0.0f;
                    const float p_base = 0.5f;
                    const float d_per_ch = std::min(0.45f, md / 3.0f);
                    base_p[px * 3 + 0] = p_base;
                    base_p[px * 3 + 1] = p_base;
                    base_p[px * 3 + 2] = p_base;
                    add_p[px * 3 + 0] = p_base + 0.02f;
                    add_p[px * 3 + 1] = p_base - 0.02f;
                    add_p[px * 3 + 2] = p_base + 0.01f;
                    prev_p[px * 3 + 0] = p_base - d_per_ch;
                    prev_p[px * 3 + 1] = p_base - d_per_ch;
                    prev_p[px * 3 + 2] = p_base - std::max(0.0f, md - 2.0f * d_per_ch);
                    prev_e[px * 3 + 0] = (lane & 1) ? 0.08f : -0.07f;
                    prev_e[px * 3 + 1] = (lane & 2) ? -0.05f : 0.06f;
                    prev_e[px * 3 + 2] = 0.03f;
                    const size_t qoff = (size_t(r) * size_t(fw) + size_t(c + lane)) * 4;
                    qbuf[qoff + 0] = uint16_t((32000 + (px * 17)) & 0xFFFFu);
                    qbuf[qoff + 1] = uint16_t((33000 + (px * 29)) & 0xFFFFu);
                    qbuf[qoff + 2] = uint16_t((31000 + (px * 43)) & 0xFFFFu);
                    qbuf[qoff + 3] = test_q3[(grp_idx + size_t(lane)) % test_q3.size()];
                }
                ++grp_idx;
            }
        }
        (void)total_groups;
        std::vector<float> out_ref(n3, 0.0f), out_skip(n3, 0.0f);
        uint64_t synthetic_bit_diffs = 0;
        const std::vector<std::pair<bool, float>> alpha_cases = {
            {false, 0.30f}, {true, 0.0f}, {true, 0.002f}, {true, 0.30f}, {true, 0.85f},
        };
        for (const auto& ac : alpha_cases) {
            e2.set_temporal_sigmoid_skip(false);
            e2.debug_decode_pure_u16_neon(qbuf.data(), add_p.data(), base_p.data(),
                                          prev_p.data(), prev_e.data(), out_ref.data(),
                                          ac.first, ac.second, pool);
            e2.set_temporal_sigmoid_skip(true);
            e2.debug_decode_pure_u16_neon(qbuf.data(), add_p.data(), base_p.data(),
                                          prev_p.data(), prev_e.data(), out_skip.data(),
                                          ac.first, ac.second, pool);
            for (size_t i = 0; i < n3; ++i) {
                uint32_t ba = 0, bb = 0;
                std::memcpy(&ba, &out_ref[i], 4);
                std::memcpy(&bb, &out_skip[i], 4);
                if (ba != bb) ++synthetic_bit_diffs;
            }
        }

        // 2. Real Returnal reel per-scene eligibility scan + full decode_pass2_total_edit_into microbenchmark (400 warm iters)
        std::vector<std::string> fnames;
        auto frames = load_bgra_frames_list(frames_list_path, raw_frame_path, W, H, fnames);
        auto& e1 = *engine.unified_engines[size_t(pr.pass1_idx)];
        auto& S1 = e1.slot(0);
        auto& S2 = e2.slot(0);
        uint16_t* in1 = hex.unified_in_ptr(pr.pass1_idx, S1);
        uint16_t* out1 = hex.unified_out_ptr(pr.pass1_idx, S1);
        uint16_t* in2 = hex.unified_in_ptr(pr.pass2_idx, S2);
        uint16_t* out2 = hex.unified_out_ptr(pr.pass2_idx, S2);

        // Pre-run real Hexagon 2x pass on every frame to collect genuine out2 tensors & proxy0_hi per frame
        struct CachedPass2 {
            std::string scene;
            std::vector<float> proxy0_hi;
            std::vector<float> s2_proxy_x1;
            std::vector<uint16_t> out2_u16;
        };
        std::vector<CachedPass2> cached(frames.size());
        std::vector<float> d1, p1_tmp;
        for (size_t f = 0; f < frames.size(); ++f) {
            e1.downsample_proxy(frames[f].data(), pitch, p1_tmp, pool);
            e2.downsample_proxy(frames[f].data(), pitch, cached[f].proxy0_hi, pool);
            e1.run_front_from_proxy(S1, p1_tmp, in1, pool);
            hex.execute_unified_graph(pr.pass1_idx, in1, uint32_t(e1.in_elems() * 2), out1, uint32_t(e1.out_elems() * 2));
            e1.decode_raw_delta_grid(S1, out1, d1, pool);
            e2.apply_delta_and_lift_pass2(S2, d1, e1.grid_w(), e1.grid_h(), e1.off_x(), e1.off_y(),
                                          e1.fit_w(), e1.fit_h(), cached[f].proxy0_hi, in2, pool);
            hex.execute_unified_graph(pr.pass2_idx, in2, uint32_t(e2.in_elems() * 2), out2, uint32_t(e2.out_elems() * 2));
            cached[f].s2_proxy_x1 = S2.proxy;
            cached[f].out2_u16.assign(out2, out2 + e2.out_elems());
            // Extract scene tag from filename (e.g. rf_00_blue_boulder_sleeve.bgra -> blue_boulder_sleeve)
            std::string sc = fnames[f];
            const size_t p_bgra = sc.rfind(".bgra");
            if (p_bgra != std::string::npos) sc = sc.substr(0, p_bgra);
            if (sc.size() > 6 && sc.rfind("rf_", 0) == 0) {
                const size_t u2 = sc.find('_', 3);
                if (u2 != std::string::npos) sc = sc.substr(u2 + 1);
            }
            cached[f].scene = sc;
        }

        // Compute per-scene eligibility and exact bit-identity on the real Returnal reel
        std::unordered_map<std::string, std::pair<uint64_t, uint64_t>> scene_stats;
        uint64_t reel_bit_diffs = 0;
        std::vector<float> e_ref(n3), e_skp(n3);
        e2.reset_temporal();
        e2.set_temporal_sigmoid_skip(false);
        std::vector<std::vector<float>> ref_edits(frames.size());
        for (size_t f = 0; f < frames.size(); ++f) {
            S2.proxy = cached[f].s2_proxy_x1;
            e2.decode_pass2_total_edit_into(S2, cached[f].proxy0_hi, cached[f].out2_u16.data(), kTemp, ref_edits[f], pool);
        }
        e2.reset_temporal();
        e2.set_temporal_sigmoid_skip(true);
        uint64_t overall_elig = 0, overall_tot = 0;
        for (size_t f = 0; f < frames.size(); ++f) {
            e2.reset_sigmoid_skip_stats();
            S2.proxy = cached[f].s2_proxy_x1;
            e2.decode_pass2_total_edit_into(S2, cached[f].proxy0_hi, cached[f].out2_u16.data(), kTemp, e_skp, pool);
            const uint64_t el = e2.sigmoid_skip_eligible_groups();
            const uint64_t tt = e2.sigmoid_skip_total_groups();
            overall_elig += el;
            overall_tot += tt;
            scene_stats[cached[f].scene].first += el;
            scene_stats[cached[f].scene].second += tt;
            for (size_t i = 0; i < n3; ++i) {
                uint32_t ba = 0, bb = 0;
                std::memcpy(&ba, &ref_edits[f][i], 4);
                std::memcpy(&bb, &e_skp[i], 4);
                if (ba != bb) ++reel_bit_diffs;
            }
        }
        Json per_scene_j = Json::object();
        for (const auto& kv : scene_stats) {
            per_scene_j[kv.first] = {
                {"eligible_groups", kv.second.first},
                {"total_groups", kv.second.second},
                {"eligible_fraction", kv.second.second > 0 ? double(kv.second.first) / double(kv.second.second) : 0.0},
            };
        }

        // Complete-decoder microbenchmark (2-thread npu_pool matching AsyncTeacherRunner, 400 warm loops across reel)
        returnal_fast::ThreadPool npu_pool(2);
        auto bench_decoder = [&](bool sig_skip, bool reuse_hist_skip_memcpy) -> Json {
            std::vector<double> us_v;
            us_v.reserve(400);
            std::vector<float> dst_e(n3);
            e2.set_temporal_sigmoid_skip(sig_skip);
            e2.reset_temporal();
            // Warmup 1 full pass
            for (size_t f = 0; f < frames.size(); ++f) {
                S2.proxy = cached[f].s2_proxy_x1;
                e2.decode_pass2_total_edit_into(S2, cached[f].proxy0_hi, cached[f].out2_u16.data(), kTemp, dst_e, npu_pool, false);
            }
            for (int it = 0; it < 400; ++it) {
                const size_t f = size_t(it) % frames.size();
                S2.proxy = cached[f].s2_proxy_x1;
                const double t0 = now_us();
                e2.decode_pass2_total_edit_into(S2, cached[f].proxy0_hi, cached[f].out2_u16.data(), kTemp, dst_e, npu_pool, reuse_hist_skip_memcpy);
                us_v.push_back(now_us() - t0);
            }
            double sum_us = 0.0;
            for (double v : us_v) sum_us += v;
            return Json{
                {"iters", us_v.size()},
                {"mean_us", sum_us / double(us_v.size())},
                {"med_us", percentile(us_v, 0.50)},
                {"p95_us", percentile(us_v, 0.95)},
            };
        };

        const Json dec_base_full = bench_decoder(false, false);
        const Json dec_skip_full = bench_decoder(true, false);
        const Json dec_base_nomemcpy = bench_decoder(false, true);
        const Json dec_skip_nomemcpy = bench_decoder(true, true);
        const bool all_ok = (synthetic_bit_diffs == 0) && (reel_bit_diffs == 0);

        Json rep = {
            {"mode", "sigmoid_detail"},
            {"synthetic_boundary_bit_diffs", synthetic_bit_diffs},
            {"real_reel_bit_diffs", reel_bit_diffs},
            {"overall_eligible_groups", overall_elig},
            {"overall_total_groups", overall_tot},
            {"overall_eligible_fraction", overall_tot > 0 ? double(overall_elig) / double(overall_tot) : 0.0},
            {"per_scene_eligibility", per_scene_j},
            {"complete_decoder_with_history_memcpy", {
                {"baseline", dec_base_full},
                {"sigmoid_skip", dec_skip_full},
                {"delta_med_us", dec_skip_full["med_us"].get<double>() - dec_base_full["med_us"].get<double>()},
            }},
            {"decoder_core_without_history_memcpy", {
                {"baseline", dec_base_nomemcpy},
                {"sigmoid_skip", dec_skip_nomemcpy},
                {"delta_med_us", dec_skip_nomemcpy["med_us"].get<double>() - dec_base_nomemcpy["med_us"].get<double>()},
            }},
            {"all_checks_passed", all_ok},
        };
        write_json_out(rep);
        return all_ok ? 0 : 1;
    }

    if (mode == "history_owner_detail") {
        std::vector<std::string> fnames;
        auto frames = load_bgra_frames_list(frames_list_path, raw_frame_path, W, H, fnames);
        auto hex_uptr = std::make_unique<HexagonSession>(hexagon_dir, rpc_polling_us);
        auto& hex = *hex_uptr;
        returnal_fast::ThreadPool pool(threads);
        auto eng_uptr = std::make_unique<AnyStudentEngine>(hex);
        auto& engine = *eng_uptr;
        engine.configure(W, H);
        engine.set_temporal_sigmoid_skip(temporal_sigmoid_skip);

        const int p_320_384 = std::max(0, find_preset(hex, "2x_320_384"));
        const int p_384_2x  = std::max(0, find_preset(hex, "2x_384"));
        const int p_320_1x  = std::max(0, find_preset(hex, "1x_320"));

        // Test 1: Producer-faster-than-display exact history chain equivalence!
        // Feed 16 changing frames where display only consumes every 3rd published effect (skipping intermediate
        // frames 1,2, 4,5, ...) and holds old disp_effect across producer inferences!
        // Require 0 differing bytes vs baseline memcpy history on EVERY consumed frame & EVERY final edit!
        auto run_producer_faster = [&](bool reuse_hist, std::vector<std::vector<uint8_t>>& out_bgra,
                                       std::vector<uint64_t>& edit_hashes, std::vector<uint64_t>& proxy_hashes,
                                       Json& out_stats) {
            const auto& pr = hex.unified_presets[size_t(p_320_384)];
            auto& eo = *engine.unified_engines[size_t(pr.pass2_idx)];
            OverlayState st;
            st.temporal_sigmoid_skip.store(temporal_sigmoid_skip);
            st.reuse_published_history.store(reuse_hist);
            AsyncTeacherRunner pipe;
            pipe.verify_checksums.store(true);
            pipe.start_unified(hex, st, engine, 2);
            engine.reset_temporal();

            std::shared_ptr<const PublishedEffect> held_old;
            const size_t kSteps = std::min<size_t>(16, frames.size());
            out_bgra.clear(); edit_hashes.clear(); proxy_hashes.clear();
            for (size_t f = 0; f < kSteps; ++f) {
                const uint8_t* sptr = frames[f].data();
                engine.unified_engines[size_t(pr.pass1_idx)]->downsample_proxy(sptr, pitch, pipe.disp_proxy_scratch, pool);
                engine.unified_engines[size_t(pr.pass2_idx)]->downsample_proxy(sptr, pitch, pipe.disp_proxy2_scratch, pool);
                pipe.cur_proxy_copy = pipe.disp_proxy2_scratch;
                std::shared_ptr<const PublishedEffect> cur_eff;
                {
                    std::unique_lock<std::mutex> lk(pipe.mu);
                    pipe.pause_req = false;
                    pipe.pending_proxy.swap(pipe.disp_proxy_scratch);
                    pipe.pending_proxy2.swap(pipe.disp_proxy2_scratch);
                    pipe.pending_preset = p_320_384;
                    pipe.temporal_val = kTemp;
                    const uint64_t sq = ++pipe.pending_seq;
                    lk.unlock();
                    pipe.cv_in.notify_one();
                    lk.lock();
                    pipe.cv_out.wait(lk, [&]() { return pipe.finished_pending_seq == sq || pipe.err != nullptr; });
                    if (pipe.err) std::rethrow_exception(pipe.err);
                    // Simulate slow display: ONLY consume every 3rd frame (keep held_old alive across skipped frames!)
                    if (f == 0 || (f % 3 == 0) || f + 1 == kSteps) {
                        pipe.disp_effect = pipe.ready_effect;
                        held_old = pipe.disp_effect;
                        cur_eff = pipe.disp_effect;
                        ++pipe.fresh_effects_consumed;
                    }
                }
                if (cur_eff) {
                    edit_hashes.push_back(fnv1a_64(cur_eff->edit.data(), cur_eff->edit.size() * sizeof(float)));
                    proxy_hashes.push_back(fnv1a_64(cur_eff->proxy.data(), cur_eff->proxy.size() * sizeof(float)));
                    std::vector<uint8_t> dst(frame_bytes, 0);
                    int sdx = 0, sdy = 0;
                    eo.estimate_global_shift(cur_eff->proxy, pipe.cur_proxy_copy, sdx, sdy);
                    eo.compose_edit(cur_eff->edit, cur_eff->proxy, sptr, pitch, dst.data(), pitch,
                                    255.0f, kBoost, false, sdx, sdy, pool, 0);
                    out_bgra.push_back(std::move(dst));
                }
            }
            out_stats = pipe.telemetry_json();
            pipe.shutdown();
            engine.reset_temporal();
        };

        std::vector<std::vector<uint8_t>> pf_base_bgra, pf_cand_bgra;
        std::vector<uint64_t> pf_base_eh, pf_base_ph, pf_cand_eh, pf_cand_ph;
        Json pf_base_stats, pf_cand_stats;
        run_producer_faster(false, pf_base_bgra, pf_base_eh, pf_base_ph, pf_base_stats);
        run_producer_faster(true,  pf_cand_bgra, pf_cand_eh, pf_cand_ph, pf_cand_stats);
        uint64_t pf_diff_bytes = 0;
        int pf_hash_err = 0;
        for (size_t i = 0; i < std::min(pf_base_bgra.size(), pf_cand_bgra.size()); ++i) {
            if (pf_base_eh[i] != pf_cand_eh[i] || pf_base_ph[i] != pf_cand_ph[i]) ++pf_hash_err;
            for (size_t b = 0; b < frame_bytes; ++b) {
                if (pf_base_bgra[i][b] != pf_cand_bgra[i][b]) ++pf_diff_bytes;
            }
        }

        // Test 2: Display-faster-than-producer (125 Hz concurrent display reads while producer decodes against shared prev_published_)
        int df_corruption_errors = 0;
        uint64_t df_display_composes = 0;
        uint64_t df_producer_publishes = 0;
        size_t df_peak_pool = 0;
        uint64_t df_waits = 0;
        {
            const auto& pr = hex.unified_presets[size_t(p_320_384)];
            auto& eo = *engine.unified_engines[size_t(pr.pass2_idx)];
            OverlayState st;
            st.temporal_sigmoid_skip.store(temporal_sigmoid_skip);
            st.reuse_published_history.store(true);
            AsyncTeacherRunner pipe;
            pipe.verify_checksums.store(true);
            pipe.start_unified(hex, st, engine, 2);
            engine.reset_temporal();

            std::vector<uint8_t> dst(frame_bytes, 0);
            const size_t kN = std::min<size_t>(12, frames.size());
            const double t0 = now_ms();
            int tick = 0;
            while ((now_ms() - t0) < 1200.0) {
                const uint8_t* sptr = frames[size_t(tick) % kN].data();
                engine.unified_engines[size_t(pr.pass1_idx)]->downsample_proxy(sptr, pitch, pipe.disp_proxy_scratch, pool);
                engine.unified_engines[size_t(pr.pass2_idx)]->downsample_proxy(sptr, pitch, pipe.disp_proxy2_scratch, pool);
                pipe.cur_proxy_copy = pipe.disp_proxy2_scratch;
                std::shared_ptr<const PublishedEffect> cur_eff;
                {
                    std::lock_guard<std::mutex> lk(pipe.mu);
                    if (pipe.err) std::rethrow_exception(pipe.err);
                    pipe.pause_req = false;
                    pipe.pending_proxy.swap(pipe.disp_proxy_scratch);
                    pipe.pending_proxy2.swap(pipe.disp_proxy2_scratch);
                    pipe.pending_preset = p_320_384;
                    pipe.temporal_val = kTemp;
                    ++pipe.pending_seq;
                    if (pipe.ready_effect) {
                        pipe.disp_effect = pipe.ready_effect;
                        pipe.disp_seq = pipe.disp_effect->ready_seq;
                    }
                    cur_eff = pipe.disp_effect;
                }
                pipe.cv_in.notify_one();
                if (cur_eff) {
                    const uint64_t e0 = fnv1a_64(cur_eff->edit.data(), cur_eff->edit.size() * sizeof(float));
                    const uint64_t p0 = fnv1a_64(cur_eff->proxy.data(), cur_eff->proxy.size() * sizeof(float));
                    eo.compose_edit(cur_eff->edit, cur_eff->proxy, sptr, pitch, dst.data(), pitch,
                                    255.0f, kBoost, false, 0, 0, pool, 0);
                    const uint64_t e1 = fnv1a_64(cur_eff->edit.data(), cur_eff->edit.size() * sizeof(float));
                    const uint64_t p1 = fnv1a_64(cur_eff->proxy.data(), cur_eff->proxy.size() * sizeof(float));
                    if (e0 != cur_eff->debug_edit_fnv1a || p0 != cur_eff->debug_proxy_fnv1a || e1 != e0 || p1 != p0) {
                        ++df_corruption_errors;
                    }
                    ++df_display_composes;
                }
                ++tick;
                Sleep(6); // ~125 Hz display > ~55 Hz producer
            }
            const Json dfs = pipe.telemetry_json();
            df_producer_publishes = dfs["fresh_effects_published"].get<uint64_t>();
            df_peak_pool = dfs["peak_pool_buffers"].get<size_t>();
            df_waits = dfs["writable_buffer_waits"].get<uint64_t>();
            pipe.shutdown();
            engine.reset_temporal();
        }

        // Test 3: Lifecycle sequence (reset -> preset switch 2x_320_384 -> 1x_320 -> 2x_384 -> 2x_320_384 -> resize 1920x1080 -> 2880x1800 -> bypass/flush -> shutdown)
        auto run_lifecycle = [&](bool reuse_hist, std::vector<uint64_t>& edit_hashes) -> bool {
            edit_hashes.clear();
            OverlayState st;
            st.temporal_sigmoid_skip.store(temporal_sigmoid_skip);
            st.reuse_published_history.store(reuse_hist);
            AsyncTeacherRunner pipe;
            pipe.verify_checksums.store(true);
            pipe.start_unified(hex, st, engine, 2);
            engine.configure(W, H);
            engine.reset_temporal();

            auto step_one = [&](int pid, int cw, int ch, size_t fi) {
                const auto& pr = hex.unified_presets[size_t(pid)];
                const int cp = cw * 4;
                std::vector<uint8_t> small_src;
                const uint8_t* sptr = frames[fi % frames.size()].data();
                if (cw != W || ch != H) {
                    fill_synth_bgra(small_src, cw, ch, int(fi));
                    sptr = small_src.data();
                }
                engine.unified_engines[size_t(pr.pass1_idx)]->downsample_proxy(sptr, cp, pipe.disp_proxy_scratch, pool);
                if (pr.is_2x && pr.pass2_idx >= 0 && pr.pass2_idx != pr.pass1_idx) {
                    engine.unified_engines[size_t(pr.pass2_idx)]->downsample_proxy(sptr, cp, pipe.disp_proxy2_scratch, pool);
                } else {
                    pipe.disp_proxy2_scratch.clear();
                }
                std::shared_ptr<const PublishedEffect> eff;
                {
                    std::unique_lock<std::mutex> lk(pipe.mu);
                    pipe.pause_req = false;
                    pipe.pending_proxy.swap(pipe.disp_proxy_scratch);
                    pipe.pending_proxy2.swap(pipe.disp_proxy2_scratch);
                    pipe.pending_preset = pid;
                    pipe.temporal_val = kTemp;
                    const uint64_t sq = ++pipe.pending_seq;
                    lk.unlock();
                    pipe.cv_in.notify_one();
                    lk.lock();
                    pipe.cv_out.wait(lk, [&]() { return pipe.finished_pending_seq == sq || pipe.err != nullptr; });
                    if (pipe.err) std::rethrow_exception(pipe.err);
                    eff = pipe.ready_effect;
                }
                edit_hashes.push_back(fnv1a_64(eff->edit.data(), eff->edit.size() * sizeof(float)));
            };

            step_one(p_320_384, W, H, 0);
            step_one(p_320_384, W, H, 1);
            step_one(p_320_1x,  W, H, 2);
            step_one(p_384_2x,  W, H, 3);
            step_one(p_320_384, W, H, 4);
            // Resize 2880x1800 -> 1920x1080 -> 2880x1800
            pipe.flush();
            engine.configure(1920, 1080);
            step_one(p_320_384, 1920, 1080, 5);
            step_one(p_320_384, 1920, 1080, 6);
            pipe.flush();
            engine.configure(W, H);
            step_one(p_320_384, W, H, 7);
            // Bypass + reset
            pipe.flush();
            engine.reset_temporal();
            step_one(p_320_384, W, H, 8);
            step_one(p_320_384, W, H, 9);
            pipe.shutdown();
            // Verify prev_published_ survives pipe.shutdown() cleanly until reset_temporal()
            engine.reset_temporal();
            return true;
        };
        std::vector<uint64_t> lc_base, lc_cand;
        run_lifecycle(false, lc_base);
        run_lifecycle(true,  lc_cand);
        const bool lc_ok = (lc_base == lc_cand) && !lc_base.empty();

        const bool copies_ok = (pf_cand_stats["history_copied_bytes_per_effect"].get<double>() == 0.0) &&
                               (pf_base_stats["history_copied_bytes_per_effect"].get<double>() > 2000000.0);
        const bool all_ok = (pf_diff_bytes == 0) && (pf_hash_err == 0) && (df_corruption_errors == 0) &&
                            (df_display_composes > df_producer_publishes) && (df_waits == 0) &&
                            lc_ok && copies_ok;
        Json rep = {
            {"mode", "history_owner_detail"},
            {"producer_faster_than_display", {
                {"consumed_frames_checked", pf_base_bgra.size()},
                {"differing_bgra_bytes", pf_diff_bytes},
                {"edit_proxy_hash_mismatches", pf_hash_err},
                {"baseline_stats", pf_base_stats},
                {"candidate_stats", pf_cand_stats},
            }},
            {"display_faster_than_producer", {
                {"display_composes", df_display_composes},
                {"producer_publishes", df_producer_publishes},
                {"corruption_errors", df_corruption_errors},
                {"peak_pool_buffers", df_peak_pool},
                {"writable_buffer_waits", df_waits},
            }},
            {"lifecycle_reset_preset_resize_bypass_shutdown_match", lc_ok},
            {"history_copies_eliminated_ok", copies_ok},
            {"all_checks_passed", all_ok},
        };
        write_json_out(rep);
        return all_ok ? 0 : 1;
    }

    if (mode == "bypass_lifecycle") {
        std::vector<std::string> fnames;
        auto frames = load_bgra_frames_list(frames_list_path, raw_frame_path, W, H, fnames);
        const std::vector<uint8_t>& frameA = frames[0];
        const std::vector<uint8_t>& frameB = frames[std::min<size_t>(6, frames.size() - 1)];

        // Helper Win32 window displaying an arbitrary 2880x1800 BGRA frame 1:1
        struct ImgWinState {
            const uint8_t* bgra = nullptr;
            int w = 0, h = 0;
        };
        auto img_wnd_proc = [](HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) -> LRESULT {
            if (msg == WM_NCCREATE) {
                auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
                SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
                return DefWindowProcW(hwnd, msg, wp, lp);
            }
            if (msg == WM_PAINT) {
                auto* img = reinterpret_cast<ImgWinState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
                PAINTSTRUCT ps{};
                HDC hdc = BeginPaint(hwnd, &ps);
                RECT rc{};
                GetClientRect(hwnd, &rc);
                if (img && img->bgra && img->w > 0 && img->h > 0) {
                    BITMAPINFO bmi{};
                    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                    bmi.bmiHeader.biWidth = img->w;
                    bmi.bmiHeader.biHeight = -img->h;
                    bmi.bmiHeader.biPlanes = 1;
                    bmi.bmiHeader.biBitCount = 32;
                    bmi.bmiHeader.biCompression = BI_RGB;
                    SetStretchBltMode(hdc, COLORONCOLOR);
                    StretchDIBits(hdc, 0, 0, rc.right - rc.left, rc.bottom - rc.top,
                                  0, 0, img->w, img->h, img->bgra, &bmi, DIB_RGB_COLORS, SRCCOPY);
                }
                EndPaint(hwnd, &ps);
                return 0;
            }
            return DefWindowProcW(hwnd, msg, wp, lp);
        };

        HINSTANCE hinst = GetModuleHandleW(nullptr);
        WNDCLASSEXW iwc{};
        iwc.cbSize = sizeof(iwc);
        iwc.lpfnWndProc = img_wnd_proc;
        iwc.hInstance = hinst;
        iwc.lpszClassName = L"HexEnBypassLifecycleSrcWin";
        RegisterClassExW(&iwc);

        WNDCLASSEXW owc{};
        owc.cbSize = sizeof(owc);
        owc.lpfnWndProc = overlay_wnd_proc;
        owc.hInstance = hinst;
        owc.lpszClassName = L"HexEnBypassLifecycleOvWin";
        RegisterClassExW(&owc);

        MONITORINFO mi0{};
        mi0.cbSize = sizeof(mi0);
        HMONITOR mon0 = get_monitor_by_index(0);
        GetMonitorInfoW(mon0, &mi0);
        const int mon_w = mi0.rcMonitor.right - mi0.rcMonitor.left;
        const int mon_h = mi0.rcMonitor.bottom - mi0.rcMonitor.top;

        auto mean_abs_diff_bgra = [](const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) -> double {
            const size_t n = std::min(a.size(), b.size());
            if (n == 0) return 255.0;
            double acc = 0.0;
            uint64_t cnt = 0;
            for (size_t i = 0; i < n; i += 4 * 16) {
                acc += std::abs(int(a[i + 0]) - int(b[i + 0])) +
                       std::abs(int(a[i + 1]) - int(b[i + 1])) +
                       std::abs(int(a[i + 2]) - int(b[i + 2]));
                cnt += 3;
            }
            return cnt > 0 ? acc / double(cnt) : 255.0;
        };

        auto run_arm = [&](bool use_park) -> Json {
            OverlayState st;
            st.enabled.store(false);
            st.sync_mode.store(false);
            st.native_mode.store(false);
            st.boost.store(kBoost);
            st.strength_pct.store(100);
            st.temporal.store(kTemp);
            st.monitor_mode.store(true);
            st.target_monitor = mon0;
            st.rpc_polling_us = rpc_polling_us;
            st.npu_wakeup_prio.store(npu_wakeup_prio);
            st.temporal_sigmoid_skip.store(temporal_sigmoid_skip);
            st.reuse_published_history.store(reuse_published_history);
            st.park_bypass.store(use_park);
            st.relax_idle_power.store(relax_idle_power);
            st.fast_host_pipeline.store(fast_host_pipeline);
            st.fast_npu_lift.store(fast_npu_lift);
            st.use_prefs = false;
            const bool synth_cap = !is_thread_on_input_desktop() || is_above_lock_screen_active();
            st.test_synth_capture_active.store(synth_cap, std::memory_order_release);
            {
                std::lock_guard<std::mutex> sg(st.test_synth_mu);
                st.test_synth_bgra = frameA.data();
                st.test_synth_w = W;
                st.test_synth_h = H;
            }

            int sel_idx = 0;
            load_presets_metadata(hexagon_dir, "2x_320_384", st.presets, sel_idx, st.panel_header_title, st.model_title);
            st.num_presets.store(int(st.presets.size()));
            st.active_preset_idx.store(sel_idx);

            ImgWinState img_st{frameA.data(), W, H};
            HWND src_hwnd = CreateWindowExW(0, iwc.lpszClassName, L"HexEnBypassSrcMon",
                                            WS_POPUP | WS_VISIBLE,
                                            mi0.rcMonitor.left, mi0.rcMonitor.top, mon_w, mon_h,
                                            nullptr, nullptr, hinst, &img_st);
            InvalidateRect(src_hwnd, nullptr, FALSE);
            UpdateWindow(src_hwnd);

            const DWORD ex_ov = WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOPMOST | WS_EX_TRANSPARENT | WS_EX_LAYERED | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW;
            HWND ov_hwnd = CreateWindowExW(ex_ov, owc.lpszClassName, L"HexEnBypassOv",
                                           WS_POPUP, 0, 0, 640, 360, nullptr, nullptr, hinst, &st);
            SetLayeredWindowAttributes(ov_hwnd, 0, 255, LWA_ALPHA);
            SetWindowDisplayAffinity(ov_hwnd, WDA_EXCLUDEFROMCAPTURE);
            st.overlay_hwnd = ov_hwnd;

            unified_panel::OverlayControlPanel panel;
            panel.create(hinst, st.presets, {}, {}, false, 24, 24, ov_hwnd, use_park);
            st.panel_ptr = &panel;

            HWINEVENTHOOK h_fg = nullptr, h_min = nullptr;
            if (use_park) {
                g_winevent_state.store(&st, std::memory_order_release);
                h_fg = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr,
                                       overlay_winevent_proc, 0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
                h_min = SetWinEventHook(EVENT_SYSTEM_MINIMIZESTART, EVENT_SYSTEM_MINIMIZEEND, nullptr,
                                        overlay_winevent_proc, 0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
            }
            SetTimer(ov_hwnd, TIMER_TRACK_ID, 16, nullptr);
            st.cur_track_timer_ms.store(16);
            sync_overlay_window(st);

            auto pump_ms = [&](double ms) {
                const double t0 = now_ms();
                MSG msg{};
                while ((now_ms() - t0) < ms) {
                    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                        TranslateMessage(&msg);
                        DispatchMessageW(&msg);
                    }
                    Sleep(5);
                }
            };

            std::thread worker([&] { run_worker(st, hexagon_dir, threads, true); });
            pump_ms(600.0); // allow Hexagon load + initial park

            // 1. Measure hidden panel timer ticks & bypass worker/track wakeups over 1.2s
            panel.reset_refresh_timer_ticks();
            const uint64_t wk0 = st.worker_loop_wakeups.load();
            const uint64_t tr0 = st.track_timer_ticks.load();
            const double tb0 = now_ms();
            pump_ms(1200.0);
            const double bypass_s = (now_ms() - tb0) * 0.001;
            const uint64_t hidden_panel_ticks = panel.refresh_timer_ticks();
            const uint64_t bypass_worker_wakeups = st.worker_loop_wakeups.load() - wk0;
            const uint64_t bypass_track_ticks = st.track_timer_ticks.load() - tr0;

            // Show panel -> verify timer resumes -> hide again -> verify timer stops
            panel.reset_refresh_timer_ticks();
            panel.show(true);
            pump_ms(850.0);
            const uint64_t shown_panel_ticks = panel.refresh_timer_ticks();
            panel.show(false);
            panel.reset_refresh_timer_ticks();
            pump_ms(850.0);
            const uint64_t rehidden_panel_ticks = panel.refresh_timer_ticks();
            for (int c = 0; c < 3; ++c) {
                panel.show(true); pump_ms(60.0);
                panel.show(false); pump_ms(60.0);
            }

            // 2. Active Frame A -> Bypass -> swap live screen to Frame B -> Resume -> capture 1st post-resume enhanced frame!
            st.enabled.store(true, std::memory_order_release);
            sync_overlay_window(st);
            st.notify_worker();
            {
                const uint64_t n0 = st.npu_calls.load();
                const double tw = now_ms();
                while ((st.npu_calls.load() - n0) < 6 && (now_ms() - tw) < 4000.0) pump_ms(15.0);
            }
            const uint64_t npu_active_a = st.npu_calls.load();

            // Enter bypass (6 rapid toggles + settle into bypass)
            for (int t = 0; t < 4; ++t) {
                st.enabled.store(false, std::memory_order_release); sync_overlay_window(st); st.notify_worker(); pump_ms(60.0);
                st.enabled.store(true, std::memory_order_release);  sync_overlay_window(st); st.notify_worker(); pump_ms(80.0);
            }
            st.enabled.store(false, std::memory_order_release);
            sync_overlay_window(st);
            st.notify_worker();
            pump_ms(relax_idle_power ? 620.0 : 350.0);

            // While bypassed, switch monitor scene from Frame A -> Frame B
            img_st.bgra = frameB.data();
            {
                std::lock_guard<std::mutex> sg(st.test_synth_mu);
                st.test_synth_bgra = frameB.data();
                st.test_synth_w = W;
                st.test_synth_h = H;
            }
            InvalidateRect(src_hwnd, nullptr, FALSE);
            UpdateWindow(src_hwnd);
            DwmFlush();
            pump_ms(100.0);

            // Arm 1st-post-resume snapshot and resume!
            {
                std::lock_guard<std::mutex> sg(st.resume_snap_mu);
                st.resume_snap_src_bgra.clear();
                st.resume_snap_dst_bgra.clear();
                st.resume_snap_time_ms = 0.0;
            }
            st.capture_first_post_resume_bgra.store(true, std::memory_order_release);
            const double t_resume = now_ms();
            st.enabled.store(true, std::memory_order_release);
            sync_overlay_window(st);
            st.notify_worker();
            while (st.capture_first_post_resume_bgra.load(std::memory_order_acquire) && (now_ms() - t_resume) < 4000.0) {
                pump_ms(5.0);
            }

            double resume_first_ms = -1.0;
            double diff_vs_A = 255.0, diff_vs_B = 255.0;
            uint64_t resume_pixel_diff_bytes = 999999999ULL;
            int resume_w = 0, resume_h = 0;
            uint64_t resume_src_seq = 0;
            {
                std::lock_guard<std::mutex> sg(st.resume_snap_mu);
                if (!st.resume_snap_dst_bgra.empty() && st.resume_snap_time_ms > 0.0) {
                    resume_first_ms = st.resume_snap_time_ms - t_resume;
                    resume_w = st.resume_snap_w;
                    resume_h = st.resume_snap_h;
                    resume_src_seq = st.resume_snap_source_seq;
                    if (resume_w == W && resume_h == H) {
                        diff_vs_A = mean_abs_diff_bgra(st.resume_snap_src_bgra, frameA);
                        diff_vs_B = mean_abs_diff_bgra(st.resume_snap_src_bgra, frameB);
                    }
                    // Verify exact 0-byte BGRA match of the first post-resume enhanced frame against cold 2x_320_384 1.75x Fast on that exact captured source!
                    auto ref_hex = std::make_unique<HexagonSession>(hexagon_dir, rpc_polling_us);
                    auto ref_eng = std::make_unique<AnyStudentEngine>(*ref_hex);
                    ref_eng->set_temporal_sigmoid_skip(temporal_sigmoid_skip);
                    ref_eng->configure(resume_w, resume_h);
                    ref_eng->reset_temporal();
                    returnal_fast::ThreadPool rpool(threads);
                    std::vector<uint8_t> ref_dst(st.resume_snap_dst_bgra.size(), 0);
                    double pm = 0, qm = 0, dm = 0, cm = 0;
                    std::atomic<uint64_t> dnpu{0};
                    const int rpidx = std::max(0, find_preset(*ref_hex, "2x_320_384"));
                    ref_eng->run_unified_sync(rpidx, st.resume_snap_src_bgra.data(), resume_w, resume_h, resume_w * 4,
                                              ref_dst.data(), resume_w * 4, 255.0f, kBoost, kTemp, false, rpool,
                                              pm, qm, dm, cm, dnpu);
                    resume_pixel_diff_bytes = 0;
                    for (size_t i = 0; i < ref_dst.size(); ++i) {
                        if (ref_dst[i] != st.resume_snap_dst_bgra[i]) ++resume_pixel_diff_bytes;
                    }
                }
            }

            // 3. Test launcher-to-game --title-match handoff, minimize/restore, alt-tab focus loss, & lost-target fallback
            st.enabled.store(false, std::memory_order_release);
            sync_overlay_window(st);
            st.notify_worker();
            pump_ms(120.0);

            HWND launcher_hw = CreateWindowExW(0, iwc.lpszClassName, L"HexEnHandoffTest Launcher",
                                               WS_OVERLAPPEDWINDOW | WS_VISIBLE, 100, 100, 640, 360,
                                               nullptr, nullptr, hinst, &img_st);
            HWND other_hw = CreateWindowExW(0, iwc.lpszClassName, L"HexEnOtherApp",
                                            WS_OVERLAPPEDWINDOW | WS_VISIBLE, 140, 140, 480, 300,
                                            nullptr, nullptr, hinst, &img_st);
            {
                std::lock_guard<std::mutex> g(st.lock);
                st.target_hwnd = launcher_hw;
                st.target_monitor = nullptr;
                st.title_match_lower = "hexenhandofftest";
            }
            st.monitor_mode.store(false, std::memory_order_release);
            st.always_visible.store(true, std::memory_order_release);
            st.enabled.store(true, std::memory_order_release);
            st.target_generation.fetch_add(1, std::memory_order_release);
            sync_overlay_window(st);
            st.notify_worker();
            pump_ms(120.0);

            // Minimize -> Restore 4 cycles
            bool min_restore_ok = true;
            for (int c = 0; c < 4; ++c) {
                ShowWindow(launcher_hw, SW_MINIMIZE);
                pump_ms(80.0);
                sync_overlay_window(st);
                if (st.should_capture.load()) min_restore_ok = false;
                ShowWindow(launcher_hw, SW_RESTORE);
                pump_ms(80.0);
                sync_overlay_window(st);
                if (!st.should_capture.load()) min_restore_ok = false;
            }

            // Alt-Tab / Foreground check (always_visible = false -> switching to other_hw hides; restoring shows)
            st.always_visible.store(false, std::memory_order_release);
            bool alttab_ok = true;
            for (int c = 0; c < 3; ++c) {
                SetForegroundWindow(other_hw);
                pump_ms(60.0);
                sync_overlay_window(st);
                if (GetForegroundWindow() == other_hw && st.should_capture.load()) alttab_ok = false;
                SetForegroundWindow(launcher_hw);
                pump_ms(60.0);
                sync_overlay_window(st);
                if (GetForegroundWindow() == launcher_hw && !st.should_capture.load()) alttab_ok = false;
            }
            st.always_visible.store(true, std::memory_order_release);

            // Launcher -> Game handoff
            const uint64_t gen_before_handoff = st.target_generation.load();
            HWND game_hw = CreateWindowExW(0, iwc.lpszClassName, L"HexEnHandoffTest Game",
                                           WS_OVERLAPPEDWINDOW | WS_VISIBLE, 120, 120, 640, 360,
                                           nullptr, nullptr, hinst, &img_st);
            pump_ms(350.0);
            sync_overlay_window(st);
            HWND cur_tgt = nullptr;
            {
                std::lock_guard<std::mutex> g(st.lock);
                cur_tgt = st.target_hwnd;
            }
            const bool handoff_ok = (cur_tgt == game_hw) && (st.target_generation.load() > gen_before_handoff);

            // Lost-target bounded fallback recovery: destroy launcher + game -> spawn Game 2 -> bounded timer reattaches!
            DestroyWindow(launcher_hw);
            DestroyWindow(game_hw);
            pump_ms(120.0);
            sync_overlay_window(st);
            const bool lost_detected_ok = !st.should_capture.load();
            HWND game2_hw = CreateWindowExW(0, iwc.lpszClassName, L"HexEnHandoffTest Game2",
                                            WS_OVERLAPPEDWINDOW | WS_VISIBLE, 120, 120, 640, 360,
                                            nullptr, nullptr, hinst, &img_st);
            // Wait up to 900 ms for bounded fallback timer to fire without manually calling sync_overlay_window!
            const double tl0 = now_ms();
            while ((now_ms() - tl0) < 900.0) {
                pump_ms(30.0);
                std::lock_guard<std::mutex> g(st.lock);
                if (st.target_hwnd == game2_hw) break;
            }
            {
                std::lock_guard<std::mutex> g(st.lock);
                cur_tgt = st.target_hwnd;
            }
            const bool lost_recovery_ok = lost_detected_ok && (cur_tgt == game2_hw);

            st.stop.store(true, std::memory_order_release);
            st.notify_worker();
            worker.join();
            if (h_fg) UnhookWinEvent(h_fg);
            if (h_min) UnhookWinEvent(h_min);
            g_winevent_state.store(nullptr, std::memory_order_release);
            KillTimer(ov_hwnd, TIMER_TRACK_ID);
            st.panel_ptr = nullptr;
            panel.destroy();
            DestroyWindow(ov_hwnd);
            DestroyWindow(game2_hw);
            DestroyWindow(other_hw);
            DestroyWindow(src_hwnd);

            // 4. Verify passive --session-log bypass path still records WGC timestamps when park_bypass == use_park
            bool passive_sess_ok = false;
            uint64_t passive_intervals = 0;
            {
                const fs::path tmp_sess = out_json.parent_path() / (use_park ? "tmp_passive_park.json" : "tmp_passive_base.json");
                OverlayState pst;
                pst.enabled.store(false);
                pst.monitor_mode.store(true);
                pst.target_monitor = mon0;
                pst.park_bypass.store(use_park);
                pst.test_synth_capture_active.store(!is_thread_on_input_desktop() || is_above_lock_screen_active(), std::memory_order_release);
                pst.session_log_path = tmp_sess;
                pst.session_seconds = 1;
                ImgWinState pimg{frameA.data(), W, H};
                HWND anim_hw = CreateWindowExW(0, iwc.lpszClassName, L"HexEnPassiveAnim",
                                               WS_POPUP | WS_VISIBLE,
                                               mi0.rcMonitor.left, mi0.rcMonitor.top, 640, 360,
                                               nullptr, nullptr, hinst, &pimg);
                std::thread pworker([&] { run_worker(pst, hexagon_dir, threads, true); });
                for (int k = 0; k < 25 && !pst.stop.load(); ++k) {
                    pimg.bgra = (k & 1) ? frameB.data() : frameA.data();
                    InvalidateRect(anim_hw, nullptr, FALSE);
                    UpdateWindow(anim_hw);
                    Sleep(50);
                }
                pst.stop.store(true, std::memory_order_release);
                pst.notify_worker();
                pworker.join();
                DestroyWindow(anim_hw);
                if (fs::exists(tmp_sess)) {
                    const Json sj = read_json(tmp_sess);
                    passive_intervals = sj["overall"]["game_frame_intervals"].get<uint64_t>();
                    passive_sess_ok = (passive_intervals > 0) && (sj["counters"]["npu_calls"].get<uint64_t>() == 0);
                    std::error_code ec;
                    fs::remove(tmp_sess, ec);
                }
            }

            return Json{
                {"park_bypass", use_park},
                {"relax_idle_power", relax_idle_power},
                {"idle_relax_transitions", st.idle_relax_transitions.load()},
                {"idle_restore_transitions", st.idle_restore_transitions.load()},
                {"bypass_measure_s", bypass_s},
                {"hidden_panel_timer_ticks", hidden_panel_ticks},
                {"shown_panel_timer_ticks", shown_panel_ticks},
                {"rehidden_panel_timer_ticks", rehidden_panel_ticks},
                {"bypass_worker_wakeups", bypass_worker_wakeups},
                {"bypass_worker_wakeups_per_s", double(bypass_worker_wakeups) / std::max(0.01, bypass_s)},
                {"bypass_track_timer_ticks", bypass_track_ticks},
                {"bypass_track_ticks_per_s", double(bypass_track_ticks) / std::max(0.01, bypass_s)},
                {"bypass_waits_entered", st.worker_bypass_waits.load()},
                {"npu_calls_active_frameA", npu_active_a},
                {"resume_first_enhanced_ms", resume_first_ms},
                {"resume_resolution", {resume_w, resume_h}},
                {"resume_source_seq", resume_src_seq},
                {"resume_src_mean_abs_diff_vs_prebypass_A", diff_vs_A},
                {"resume_src_mean_abs_diff_vs_postbypass_B", diff_vs_B},
                {"resume_src_is_frame_B", (diff_vs_B < diff_vs_A) && (diff_vs_B < 2.0)},
                {"resume_first_frame_bgra_diff_bytes", resume_pixel_diff_bytes},
                {"minimize_restore_ok", min_restore_ok},
                {"alttab_focus_ok", alttab_ok},
                {"launcher_to_game_handoff_ok", handoff_ok},
                {"lost_target_recovery_ok", lost_recovery_ok},
                {"passive_session_log_ok", passive_sess_ok},
                {"passive_session_wgc_intervals", passive_intervals},
            };
        };

        const Json arm_base = run_arm(false);
        const Json arm_park = run_arm(true);
        const bool all_ok =
            (arm_park["hidden_panel_timer_ticks"].get<uint64_t>() == 0) &&
            (arm_park["shown_panel_timer_ticks"].get<uint64_t>() >= 2) &&
            (arm_park["rehidden_panel_timer_ticks"].get<uint64_t>() == 0) &&
            (arm_park["bypass_worker_wakeups_per_s"].get<double>() < 2.0) &&
            (arm_base["bypass_worker_wakeups_per_s"].get<double>() > 30.0) &&
            arm_park["resume_src_is_frame_B"].get<bool>() &&
            (arm_park["resume_first_frame_bgra_diff_bytes"].get<uint64_t>() == 0) &&
            arm_park["minimize_restore_ok"].get<bool>() &&
            arm_park["alttab_focus_ok"].get<bool>() &&
            arm_park["launcher_to_game_handoff_ok"].get<bool>() &&
            arm_park["lost_target_recovery_ok"].get<bool>() &&
            arm_park["passive_session_log_ok"].get<bool>() &&
            (!relax_idle_power ||
             (arm_park["idle_relax_transitions"].get<uint64_t>() >= 1 &&
              arm_park["idle_restore_transitions"].get<uint64_t>() >= 1));

        Json rep = {
            {"mode", "bypass_lifecycle"},
            {"relax_idle_power", relax_idle_power},
            {"baseline", arm_base},
            {"park_bypass", arm_park},
            {"all_checks_passed", all_ok},
        };
        write_json_out(rep);
        return all_ok ? 0 : 1;
    }

    if (mode == "lift_equiv") {
        // Compare the actual U16 boundary on every installed grid. Neither
        // tensor leaves the process, and the default inputs are synthetic.
        std::vector<std::string> names;
        const auto frames = load_bgra_frames_list(frames_list_path, raw_frame_path, W, H, names);
        returnal_fast::ThreadPool pool(threads);
        auto hex = std::make_unique<HexagonSession>(hexagon_dir, 1000, -1);
        auto engine = std::make_unique<AnyStudentEngine>(*hex);
        engine->configure(W,H);
        if (!hex->is_unified || engine->unified_engines.empty() ||
            engine->unified_engines.size()!=hex->unified_graphs.size())
            throw std::runtime_error("lift_equiv requires a unified model");
        Json grids=Json::array();
        bool ok=true;
        const auto count=std::min<size_t>(frames.size(),8);
        for(size_t i=0;i<engine->unified_engines.size();++i) {
            auto& grid=*engine->unified_engines[i];
            std::vector<uint16_t> ref(grid.in_elems()), fast(grid.in_elems());
            std::vector<float> proxy;
            uint64_t diff=0;
            for(size_t f=0;f<count;++f) {
                grid.downsample_proxy(frames[f].data(),pitch,proxy,pool);
                grid.set_fast_npu_lift(false);
                grid.run_front_from_proxy(grid.slot(0),proxy,ref.data(),pool);
                grid.set_fast_npu_lift(true);
                grid.run_front_from_proxy_nocopy(grid.slot(0),proxy,fast.data(),pool);
                for(size_t j=0;j<ref.size();++j) diff+=ref[j]!=fast[j];
            }
            ok = ok && count && !ref.empty() && !diff;
            grids.push_back({{"graph",hex->unified_graphs[i].name},
                             {"codes",count*ref.size()},{"different",diff}});
        }
        write_json_out(Json{{"mode",mode},{"frames",count},{"grids",grids},{"all_checks_passed",ok}});
        return ok ? 0 : 1;
    }

    if (mode == "e5_e6_equiv") {
        std::vector<std::string> fnames;
        auto frames = load_bgra_frames_list(frames_list_path, raw_frame_path, W, H, fnames);
        returnal_fast::ThreadPool pool(threads);

        auto hex_uptr = std::make_unique<HexagonSession>(hexagon_dir, 1000, -1);
        auto& hex = *hex_uptr;
        const int pidx = std::max(0, find_preset(hex, "2x_320_384"));
        const auto& pr = hex.unified_presets[size_t(pidx)];
        auto eng_uptr = std::make_unique<AnyStudentEngine>(hex);
        auto& engine = *eng_uptr;
        engine.configure(W, H);
        auto& e1 = *engine.unified_engines[size_t(pr.pass1_idx)];
        auto& e2 = *engine.unified_engines[size_t(pr.pass2_idx)];

        // 1. Direct U16 NPU input tensor bit-exact check for E6 (fast_npu_lift=false vs true) on g_320 and g_384
        uint64_t lift_diff_u16_g1 = 0, lift_diff_u16_g2 = 0;
        const size_t check_n = std::min<size_t>(frames.size(), 8);
        std::vector<uint16_t> in1_ref(e1.in_elems(), 0), in1_fast(e1.in_elems(), 0);
        std::vector<uint16_t> in2_ref(e2.in_elems(), 0), in2_fast(e2.in_elems(), 0);
        std::vector<float> p1_ref, p1_fast, p2_ref, p2_fast, p1_pair, p2_pair;
        uint64_t ds_diff_floats_g1 = 0, ds_diff_floats_g2 = 0, ds_pair_diff_floats = 0;
        uint64_t shift_mismatches = 0;

        for (size_t f = 0; f < check_n; ++f) {
            const uint8_t* sp = frames[f].data();
            e1.set_fast_host_pipeline(false); e2.set_fast_host_pipeline(false);
            e1.downsample_proxy(sp, pitch, p1_ref, pool);
            e2.downsample_proxy(sp, pitch, p2_ref, pool);

            e1.set_fast_host_pipeline(true); e2.set_fast_host_pipeline(true);
            e1.downsample_proxy(sp, pitch, p1_fast, pool);
            e2.downsample_proxy(sp, pitch, p2_fast, pool);
            e1.downsample_proxy_pair(sp, pitch, p1_pair, e2, p2_pair, pool);

            for (size_t i = 0; i < p1_ref.size(); ++i) {
                if (std::memcmp(&p1_ref[i], &p1_fast[i], sizeof(float)) != 0) ++ds_diff_floats_g1;
                if (std::memcmp(&p1_ref[i], &p1_pair[i], sizeof(float)) != 0) ++ds_pair_diff_floats;
            }
            for (size_t i = 0; i < p2_ref.size(); ++i) {
                if (std::memcmp(&p2_ref[i], &p2_fast[i], sizeof(float)) != 0) ++ds_diff_floats_g2;
                if (std::memcmp(&p2_ref[i], &p2_pair[i], sizeof(float)) != 0) ++ds_pair_diff_floats;
            }

            e1.set_fast_npu_lift(false); e2.set_fast_npu_lift(false);
            e1.run_front_from_proxy(e1.slot(0), p1_ref, in1_ref.data(), pool);
            e2.run_front_from_proxy(e2.slot(0), p2_ref, in2_ref.data(), pool);

            e1.set_fast_npu_lift(true); e2.set_fast_npu_lift(true);
            e1.run_front_from_proxy_nocopy(e1.slot(0), p1_ref, in1_fast.data(), pool);
            e2.run_front_from_proxy_nocopy(e2.slot(0), p2_ref, in2_fast.data(), pool);

            for (size_t i = 0; i < in1_ref.size(); ++i) {
                if (in1_ref[i] != in1_fast[i]) ++lift_diff_u16_g1;
            }
            for (size_t i = 0; i < in2_ref.size(); ++i) {
                if (in2_ref[i] != in2_fast[i]) ++lift_diff_u16_g2;
            }
        }

        // 2. Direct estimate_global_shift parity across consecutive Returnal frames
        {
            std::vector<float> prev_p;
            e2.set_fast_host_pipeline(false);
            e2.downsample_proxy(frames[0].data(), pitch, prev_p, pool);
            for (size_t f = 1; f < std::min<size_t>(frames.size(), 16); ++f) {
                std::vector<float> cur_p;
                e2.downsample_proxy(frames[f].data(), pitch, cur_p, pool);
                int dx0 = 0, dy0 = 0, dx1 = 0, dy1 = 0;
                e2.set_fast_host_pipeline(false);
                e2.estimate_global_shift(prev_p, cur_p, dx0, dy0);
                e2.set_fast_host_pipeline(true);
                e2.estimate_global_shift(prev_p, cur_p, dx1, dy1);
                if (dx0 != dx1 || dy0 != dy1) ++shift_mismatches;
                prev_p.swap(cur_p);
            }
        }

        // 3. Direct 2880x1800 compose_edit 0-byte BGRA parity across Fast & Native JBU, shift=(0,0) & (-5,+3), split=0 & 1440
        Json compose_cases = Json::array();
        bool compose_all_ok = true;
        {
            double pm = 0, qm = 0, dm = 0;
            std::atomic<uint64_t> dnpu{0};
            engine.set_fast_host_pipeline(false);
            engine.set_fast_npu_lift(false);
            engine.reset_temporal();
            engine.run_unified_infer_sync(pidx, frames[0].data(), W, H, pitch, kTemp, pool, pm, qm, dm, dnpu);
            const std::vector<float> ref_edit = e2.slot(0).edit_grid;
            const std::vector<float> ref_proxy = e2.slot(0).proxy;
            const uint8_t* src_cmp = frames[std::min<size_t>(1, frames.size() - 1)].data();
            std::vector<uint8_t> out_ref(frame_bytes, 0), out_fast(frame_bytes, 0);

            struct CompCase { bool native; int dx; int dy; int split_x; const char* name; };
            const std::vector<CompCase> cases = {
                {false,  0,  0,    0, "fast_shift0_full"},
                {false, -5, +3,    0, "fast_shiftm5p3_full"},
                {false, -5, +3, 1440, "fast_shiftm5p3_split50"},
                {true,   0,  0,    0, "native_jbu_shift0_full"},
                {true,  -5, +3,    0, "native_jbu_shiftm5p3_full"},
                {true,  -5, +3, 1440, "native_jbu_shiftm5p3_split50"},
            };
            for (const auto& cc : cases) {
                e2.set_fast_host_pipeline(false);
                e2.compose_edit(ref_edit, ref_proxy, src_cmp, pitch, out_ref.data(), pitch,
                                255.0f, kBoost, cc.native, cc.dx, cc.dy, pool, cc.split_x);
                e2.set_fast_host_pipeline(true);
                e2.compose_edit(ref_edit, ref_proxy, src_cmp, pitch, out_fast.data(), pitch,
                                255.0f, kBoost, cc.native, cc.dx, cc.dy, pool, cc.split_x);
                uint64_t diff_b = 0;
                int max_d = 0;
                for (size_t i = 0; i < frame_bytes; ++i) {
                    if (out_ref[i] != out_fast[i]) {
                        ++diff_b;
                        max_d = std::max(max_d, std::abs(int(out_ref[i]) - int(out_fast[i])));
                    }
                }
                if (diff_b != 0) compose_all_ok = false;
                compose_cases.push_back({
                    {"name", cc.name},
                    {"differing_bgra_bytes", diff_b},
                    {"max_bgra_byte_diff", max_d},
                    {"byte_identical", diff_b == 0},
                });
            }
        }

        // 4. Full 32-frame genuine Returnal 2x_320_384 async pipeline equivalence (lockstep + 45ms slow consumer)
        // comparing legacy B0 vs D1+E5, D1+E6, and D1+E5+E6
        struct SeqTrace {
            std::vector<std::vector<uint8_t>> bgra;
            std::vector<uint64_t> source_seqs;
            std::vector<uint64_t> edit_hashes;
            std::vector<uint64_t> proxy_hashes;
        };
        auto run_e56_seq = [&](int poll_us, bool wk_prio, bool sig_skip, bool reuse_hist,
                               bool fast_host, bool fast_lift, bool slow_consumer) -> SeqTrace {
            SeqTrace tr;
            engine.set_temporal_sigmoid_skip(sig_skip);
            engine.set_fast_host_pipeline(fast_host);
            engine.set_fast_npu_lift(fast_lift);
            engine.reset_sigmoid_skip_stats();

            OverlayState st;
            st.rpc_polling_us = poll_us;
            st.npu_wakeup_prio.store(wk_prio);
            st.temporal_sigmoid_skip.store(sig_skip);
            st.reuse_published_history.store(reuse_hist);
            st.fast_host_pipeline.store(fast_host);
            st.fast_npu_lift.store(fast_lift);

            AsyncTeacherRunner pipe;
            pipe.verify_checksums.store(true);
            pipe.start_unified(hex, st, engine, 2);
            engine.reset_temporal();

            const size_t N = frames.size();
            const size_t reset_idx = N / 2;
            tr.bgra.resize(N);
            tr.source_seqs.resize(N, 0);
            tr.edit_hashes.resize(N, 0);
            tr.proxy_hashes.resize(N, 0);

            for (size_t f = 0; f < N; ++f) {
                if (f == reset_idx) {
                    pipe.flush();
                    engine.reset_temporal();
                }
                const uint8_t* sptr = frames[f].data();
                if (fast_host) {
                    e1.downsample_proxy_pair(sptr, pitch, pipe.disp_proxy_scratch, e2, pipe.disp_proxy2_scratch, pool);
                } else {
                    e1.downsample_proxy(sptr, pitch, pipe.disp_proxy_scratch, pool);
                    e2.downsample_proxy(sptr, pitch, pipe.disp_proxy2_scratch, pool);
                }
                pipe.cur_proxy_copy = pipe.disp_proxy2_scratch;
                std::shared_ptr<const PublishedEffect> cur_eff;
                {
                    std::unique_lock<std::mutex> lk(pipe.mu);
                    pipe.pause_req = false;
                    pipe.pending_proxy.swap(pipe.disp_proxy_scratch);
                    pipe.pending_proxy2.swap(pipe.disp_proxy2_scratch);
                    pipe.pending_preset = pidx;
                    pipe.temporal_val = kTemp;
                    const uint64_t sub_seq = ++pipe.pending_seq;
                    lk.unlock();
                    pipe.cv_in.notify_one();
                    lk.lock();
                    pipe.cv_out.wait(lk, [&]() { return pipe.finished_pending_seq == sub_seq || pipe.err != nullptr; });
                    if (pipe.err) std::rethrow_exception(pipe.err);
                    pipe.disp_effect = pipe.ready_effect;
                    pipe.disp_seq = pipe.disp_effect->ready_seq;
                    cur_eff = pipe.disp_effect;
                    ++pipe.fresh_effects_consumed;
                }
                if (slow_consumer && (f % 4 == 0)) Sleep(45);
                tr.source_seqs[f] = cur_eff->source_seq;
                tr.edit_hashes[f] = fnv1a_64(cur_eff->edit.data(), cur_eff->edit.size() * sizeof(float));
                tr.proxy_hashes[f] = fnv1a_64(cur_eff->proxy.data(), cur_eff->proxy.size() * sizeof(float));
                tr.bgra[f].resize(frame_bytes);
                int sdx = 0, sdy = 0;
                e2.estimate_global_shift(cur_eff->proxy, pipe.cur_proxy_copy, sdx, sdy);
                e2.compose_edit(cur_eff->edit, cur_eff->proxy, sptr, pitch, tr.bgra[f].data(), pitch,
                                255.0f, kBoost, false, sdx, sdy, pool, 0);
            }
            pipe.shutdown();
            return tr;
        };
        auto cmp_tr = [&](const SeqTrace& a, const SeqTrace& b) -> Json {
            uint64_t diff_bytes = 0;
            int max_diff = 0, seq_mm = 0, ed_mm = 0, pr_mm = 0;
            const size_t N = std::min(a.bgra.size(), b.bgra.size());
            for (size_t f = 0; f < N; ++f) {
                if (a.source_seqs[f] != b.source_seqs[f]) ++seq_mm;
                if (a.edit_hashes[f] != b.edit_hashes[f]) ++ed_mm;
                if (a.proxy_hashes[f] != b.proxy_hashes[f]) ++pr_mm;
                const uint8_t* pa = a.bgra[f].data();
                const uint8_t* pb = b.bgra[f].data();
                for (size_t i = 0; i < frame_bytes; ++i) {
                    if (pa[i] != pb[i]) {
                        ++diff_bytes;
                        max_diff = std::max(max_diff, std::abs(int(pa[i]) - int(pb[i])));
                    }
                }
            }
            const bool ok = (diff_bytes == 0) && (seq_mm == 0) && (ed_mm == 0) && (pr_mm == 0);
            return Json{
                {"frames_compared", N},
                {"differing_bgra_bytes", diff_bytes},
                {"max_bgra_byte_diff", max_diff},
                {"source_seq_mismatches", seq_mm},
                {"edit_hash_mismatches", ed_mm},
                {"proxy_hash_mismatches", pr_mm},
                {"byte_identical", ok},
            };
        };

        const SeqTrace b0_lock = run_e56_seq(9999, false, false, false, false, false, false);
        const SeqTrace e5_lock = run_e56_seq(1000, true,  true,  true,  true,  false, false);
        const SeqTrace e6_lock = run_e56_seq(1000, true,  true,  true,  false, true,  false);
        const SeqTrace e56_lock = run_e56_seq(1000, true, true,  true,  true,  true,  false);
        const SeqTrace e56_slow = run_e56_seq(1000, true, true,  true,  true,  true,  true);

        const Json c_e5 = cmp_tr(b0_lock, e5_lock);
        const Json c_e6 = cmp_tr(b0_lock, e6_lock);
        const Json c_e56_lock = cmp_tr(b0_lock, e56_lock);
        const Json c_e56_slow = cmp_tr(b0_lock, e56_slow);

        const bool all_ok = (lift_diff_u16_g1 == 0) && (lift_diff_u16_g2 == 0) &&
                            (ds_diff_floats_g1 == 0) && (ds_diff_floats_g2 == 0) &&
                            (ds_pair_diff_floats == 0) && (shift_mismatches == 0) &&
                            compose_all_ok &&
                            c_e5["byte_identical"].get<bool>() &&
                            c_e6["byte_identical"].get<bool>() &&
                            c_e56_lock["byte_identical"].get<bool>() &&
                            c_e56_slow["byte_identical"].get<bool>();

        Json rep = {
            {"mode", "e5_e6_equiv"},
            {"preset", "2x_320_384"},
            {"frames_count", frames.size()},
            {"direct_u16_lift_check", {
                {"frames_checked", check_n},
                {"differing_u16_g320", lift_diff_u16_g1},
                {"differing_u16_g384", lift_diff_u16_g2},
                {"bit_exact", (lift_diff_u16_g1 == 0) && (lift_diff_u16_g2 == 0)},
            }},
            {"direct_downsample_check", {
                {"frames_checked", check_n},
                {"differing_floats_g320", ds_diff_floats_g1},
                {"differing_floats_g384", ds_diff_floats_g2},
                {"differing_floats_pair", ds_pair_diff_floats},
                {"bit_exact", (ds_diff_floats_g1 == 0) && (ds_diff_floats_g2 == 0) && (ds_pair_diff_floats == 0)},
            }},
            {"direct_shift_check", {
                {"mismatches", shift_mismatches},
                {"exact", shift_mismatches == 0},
            }},
            {"direct_compose_2880x1800_check", {
                {"cases", compose_cases},
                {"all_byte_identical", compose_all_ok},
            }},
            {"full_32f_async_vs_legacy_b0", {
                {"D1_plus_E5_lockstep", c_e5},
                {"D1_plus_E6_lockstep", c_e6},
                {"D1_plus_E5_E6_lockstep", c_e56_lock},
                {"D1_plus_E5_E6_slow_45ms", c_e56_slow},
            }},
            {"all_checks_passed", all_ok},
        };
        write_json_out(rep);
        return all_ok ? 0 : 1;
    }

    throw std::runtime_error("Unknown --verify-energy-candidates mode: " + mode);
}

int run_test_overlay_features(const fs::path& hexagon_dir, const fs::path& frames_list_path,
                              const fs::path& raw_frame_path, const fs::path& out_json, int threads) {
    const int W = 2880, H = 1800, pitch = W * 4;
    const size_t frame_bytes = size_t(H) * size_t(pitch);
    const float kBoost = 1.75f;
    const float kTemp = 0.30f;

    std::vector<std::string> fnames;
    auto frames = load_bgra_frames_list(frames_list_path, raw_frame_path, W, H, fnames);
    if (frames.empty()) throw std::runtime_error("No frames loaded for --test-overlay-features");

    returnal_fast::ThreadPool pool(threads);
    HexagonSession hex(hexagon_dir, 1000, -1);
    if (!hex.is_unified) throw std::runtime_error("--test-overlay-features requires a unified ladder bundle");
    AnyStudentEngine engine(hex);
    engine.configure(W, H);

    int pidx = -1;
    for (int i = 0; i < int(hex.unified_presets.size()); ++i) {
        if (hex.unified_presets[size_t(i)].id == "2x_320_384") { pidx = i; break; }
    }
    if (pidx < 0) {
        for (int i = 0; i < int(hex.unified_presets.size()); ++i) {
            if (!hex.unified_presets[size_t(i)].is_tile_ref) { pidx = i; break; }
        }
    }
    if (pidx < 0) pidx = 0;
    const auto& pr = hex.unified_presets[size_t(pidx)];
    const int out_gidx = (pr.is_2x && pr.pass2_idx >= 0) ? pr.pass2_idx : pr.pass1_idx;
    auto& eo = *engine.unified_engines[size_t(out_gidx)];

    // Run real Hexagon V81 2x_320_384 inference on Returnal frame 0 (warm 1 + timed 1)
    std::atomic<uint64_t> dnpu{0};
    double pm = 0.0, qm = 0.0, dm = 0.0, cm = 0.0;
    engine.run_unified_infer_sync(pidx, frames[0].data(), W, H, pitch, kTemp, pool, pm, qm, dm, dnpu);
    engine.run_unified_infer_sync(pidx, frames[0].data(), W, H, pitch, kTemp, pool, pm, qm, dm, dnpu);
    const std::vector<float> ref_edit = eo.slot(0).edit_grid;
    const std::vector<float> ref_proxy = eo.slot(0).proxy;

    std::vector<uint8_t> enh_base(frame_bytes, 0);
    std::vector<uint8_t> enh_pv_off(frame_bytes, 0);
    eo.compose_edit(ref_edit, ref_proxy, frames[0].data(), pitch, enh_base.data(), pitch,
                    255.0f, kBoost, false, 0, 0, pool, 0, nullptr);
    overlay_extras::OverlayPostView pv_default{};
    eo.compose_edit(ref_edit, ref_proxy, frames[0].data(), pitch, enh_pv_off.data(), pitch,
                    255.0f, kBoost, false, 0, 0, pool, 0, &pv_default);
    uint64_t default_pv_diff = 0;
    for (size_t i = 0; i < frame_bytes; ++i) {
        if (enh_base[i] != enh_pv_off[i]) ++default_pv_diff;
    }

    // -------------------------------------------------------------------------
    // Feature #1: Matched Before / After / Split WIC Lossless PNG Trio
    // -------------------------------------------------------------------------
    const fs::path snap_dir = out_json.empty() ? (fs::path("results") / "probes" / "overlay_features_test" / "snaps")
                                               : (out_json.parent_path() / "snaps");
    fs::path p_raw, p_enh, p_split;
    const double t_png0 = now_ms();
    const bool png_written = overlay_extras::save_matched_png_trio(
        snap_dir, "returnal_test_trio", frames[0].data(), pitch, enh_base.data(), pitch, W, H,
        p_raw, p_enh, p_split);
    const double png_write_ms = now_ms() - t_png0;
    int rw = 0, rh = 0, ew = 0, eh = 0, sw = 0, sh = 0;
    std::vector<uint8_t> d_raw, d_enh, d_split;
    const bool png_loaded = png_written &&
        overlay_extras::load_png_bgra_wic(p_raw, rw, rh, d_raw) &&
        overlay_extras::load_png_bgra_wic(p_enh, ew, eh, d_enh) &&
        overlay_extras::load_png_bgra_wic(p_split, sw, sh, d_split);
    uint64_t raw_diff = 0, enh_diff = 0, split_left_diff = 0, split_right_diff = 0, non_opaque_alpha = 0;
    bool split_div_ok = false;
    if (png_loaded && rw == W && rh == H && ew == W && eh == H && sw == W && sh == H) {
        const int sx = W / 2;
        split_div_ok = true;
        for (int y = 0; y < H; ++y) {
            const uint8_t* s0 = frames[0].data() + size_t(y) * size_t(pitch);
            const uint8_t* e0 = enh_base.data() + size_t(y) * size_t(pitch);
            const uint8_t* dr = d_raw.data() + size_t(y) * size_t(pitch);
            const uint8_t* de = d_enh.data() + size_t(y) * size_t(pitch);
            const uint8_t* ds = d_split.data() + size_t(y) * size_t(pitch);
            for (int x = 0; x < W; ++x) {
                const int o = x * 4;
                if (dr[o + 3] != 255 || de[o + 3] != 255 || ds[o + 3] != 255) ++non_opaque_alpha;
                if (dr[o + 0] != s0[o + 0] || dr[o + 1] != s0[o + 1] || dr[o + 2] != s0[o + 2]) ++raw_diff;
                if (de[o + 0] != e0[o + 0] || de[o + 1] != e0[o + 1] || de[o + 2] != e0[o + 2]) ++enh_diff;
                if (x < sx - 1) {
                    if (ds[o + 0] != s0[o + 0] || ds[o + 1] != s0[o + 1] || ds[o + 2] != s0[o + 2]) ++split_left_diff;
                } else if (x > sx) {
                    if (ds[o + 0] != e0[o + 0] || ds[o + 1] != e0[o + 1] || ds[o + 2] != e0[o + 2]) ++split_right_diff;
                }
            }
            const uint32_t* s32 = reinterpret_cast<const uint32_t*>(ds);
            if (s32[sx - 1] != 0xFF141820u || s32[sx] != 0xFF52DAFFu) split_div_ok = false;
        }
    }
    const bool f1_ok = png_loaded && (rw == W) && (rh == H) && (ew == W) && (eh == H) && (sw == W) && (sh == H) &&
                       (raw_diff == 0) && (enh_diff == 0) && (split_left_diff == 0) && (split_right_diff == 0) &&
                       (non_opaque_alpha == 0) && split_div_ok;

    // -------------------------------------------------------------------------
    // Feature #2: Per-Game / Per-App Auto-Profiles
    // -------------------------------------------------------------------------
    bool f2_ok = false;
    {
        OverlayState st;
        st.use_prefs = true;
        st.prefs_path = snap_dir / "test_prefs_roundtrip.json";
        st.presets = hex.unified_presets;
        st.num_presets.store(int(st.presets.size()));
        st.families = {{"v35_unified_ladder", "Preset B", hexagon_dir}};
        st.num_families.store(1);
        st.active_family_idx.store(0);
        st.active_preset_idx.store(pidx);
        st.enabled.store(true);
        st.boost_idx.store(2);
        st.boost.store(1.75f);
        st.hud_guard.store(true);
        st.auto_preset.store(false);
        st.deadline_hz.store(90);
        st.folded_strips.store(3); // restart must restore only the ticker fold
        st.current_app_exe = "returnal-win64-shipping.exe";
        st.history.family[0]={true,25};
        st.history.family[1]={false,75};
        st.foveation.store(foveated::Settings{true,58,62,-4,6,true,true,foveated::Pair::Mixed});
        st.current_app_pinned = true;
        save_overlay_prefs(st);

        overlay_extras::AppProfileEntry bypass_prof;
        bypass_prof.enabled = false;
        bypass_prof.deadline_hz = 0;
        bypass_prof.preset_id = "1x_384";
        st.app_profiles["notepad.exe"] = bypass_prof;
        save_overlay_prefs(st);

        const Json loaded_prefs = read_json(st.prefs_path);
        const bool has_ret = loaded_prefs.contains("app_profiles") &&
                             loaded_prefs["app_profiles"].contains("returnal-win64-shipping.exe");
        const bool has_np = loaded_prefs.contains("app_profiles") &&
                            loaded_prefs["app_profiles"].contains("notepad.exe");
        bool roundtrip_ok = false;
        if (has_ret && has_np) {
            const auto p_ret = overlay_extras::AppProfileEntry::from_json(loaded_prefs["app_profiles"]["returnal-win64-shipping.exe"]);
            const auto p_np = overlay_extras::AppProfileEntry::from_json(loaded_prefs["app_profiles"]["notepad.exe"]);
            apply_app_profile(st, "notepad.exe", p_np);
            const auto saved_history=overlay_extras::HistoryPreferences::read(loaded_prefs);
            const bool bypassed = !st.enabled.load() && st.deadline_hz.load() == 0 &&
                saved_history.family[0].enabled && saved_history.family[0].percent==25 &&
                !st.history.family[0].enabled && neural::settings(0,neural::command[0].load()).variant==0;
            st.startup_bypass=true;
            apply_app_profile(st, "returnal-win64-shipping.exe", p_ret);
            save_overlay_prefs(st);
            const bool start_ok=!st.enabled.load() && loaded_prefs.value("folded_strips",0)==2 &&
                st.app_profiles.at(st.current_app_exe).enabled;
            st.startup_bypass=false;
            apply_app_profile(st, "returnal-win64-shipping.exe", p_ret);
            const bool restored = st.enabled.load() && st.hud_guard.load() &&
                                  (std::fabs(st.boost.load() - 1.75f) < 1e-3f) &&
                                  (st.active_preset_idx.load() == pidx);
            roundtrip_ok = start_ok && bypassed && restored && st.deadline_hz.load() == 90 &&
                st.foveation.load()==foveated::Settings{true,58,62,-4,6,false,false,foveated::Pair::Mixed} && !p_np.foveation.enabled;
            // An explicit attention comparison must survive an app change
            // and leave the original model and ladder selection on disk.
            st.families.push_back({"variant", "B Narrow", hexagon_dir});
            st.num_families.store(2);
            const int trial_preset = (pidx + 1) % int(st.presets.size());
            st.active_family_idx.store(1);
            st.active_preset_idx.store(trial_preset);
            st.explicit_family = true;
            apply_app_profile(st, "returnal-win64-shipping.exe", p_ret);
            save_overlay_prefs(st);
            const auto again = overlay_extras::AppProfileEntry::from_json(
                read_json(st.prefs_path).at("app_profiles").at(st.current_app_exe));
            roundtrip_ok = roundtrip_ok && st.active_family_idx.load() == 1 &&
                st.active_preset_idx.load() == trial_preset && again.family_id == p_ret.family_id &&
                again.preset_id == p_ret.preset_id && again.history.family[0].enabled &&
                !again.history.family[1].enabled && again.history.family[1].percent==75 &&
                neural::settings(0,neural::command[0].load()).variant==4 &&
                neural::settings(1,neural::command[1].load()).variant==0;
            const auto before=neural::command[0].load();
            st.history_lab=true;
            st.restore_history({});
            roundtrip_ok=roundtrip_ok && neural::command[0].load()==before;
            st.history_lab=false;
            st.restore_history({});
        }
        const bool shell_ignored = overlay_extras::is_ignored_shell_exe("explorer.exe") &&
                                   !overlay_extras::is_ignored_shell_exe("returnal-win64-shipping.exe");
        f2_ok = has_ret && has_np && roundtrip_ok && shell_ignored;
    }

    // -------------------------------------------------------------------------
    // Feature #3: Collapsible Corner Mini-Pill + Zero Hidden Timer/PDH Polls
    // -------------------------------------------------------------------------
    bool f3_ok = false;
    int full_w = 0, full_h = 0, mini_w = 0, mini_h = 0, restore_w = 0, restore_h = 0;
    uint64_t hidden_ticks = 0;
    uint64_t hidden_pdh_polls = 0;
    DWORD panel_affinity = 0;
    {
        unified_panel::OverlayControlPanel pnl;
        std::atomic<uint64_t> visible_tick_calls{0};
        unified_panel::PanelHooks hooks;
        hooks.on_visible_tick = [&]() { visible_tick_calls.fetch_add(1, std::memory_order_relaxed); };
        hooks.get_telemetry = [&]() {
            unified_panel::PanelTelemetry t;
            t.fps = 60.0; t.npu_ms = qm; t.active_tops = pr.gop / std::max(0.1, qm);
            return t;
        };
        pnl.create(GetModuleHandleW(nullptr), hex.unified_presets, {{"b", "Preset B"}},
                   std::move(hooks), false, 24, 24, nullptr, true, false);
        full_w = pnl.panel_width();
        full_h = pnl.panel_height();
        GetWindowDisplayAffinity(pnl.hwnd(), &panel_affinity);
        const bool timer_stopped_hidden = !pnl.is_timer_active();
        pnl.toggle_compact();
        const bool compact_ok = pnl.panel_width()==284 && pnl.panel_height()==246;
        pnl.set_mini_mode(true);
        mini_w = pnl.panel_width();
        mini_h = pnl.panel_height();
        Sleep(350);
        MSG m{};
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
        hidden_ticks = pnl.refresh_timer_ticks();
        hidden_pdh_polls = visible_tick_calls.load();
        pnl.set_mini_mode(false);
        const bool compact_restored = pnl.is_compact() && pnl.panel_width()==284;
        pnl.toggle_compact();
        restore_w = pnl.panel_width();
        restore_h = pnl.panel_height();
        pnl.destroy();
        f3_ok = compact_ok && compact_restored && (full_w == 396) && (full_h > 200) && (mini_w == 244) && (mini_h == 28) &&
                (restore_w == full_w) && (restore_h == full_h) &&
                timer_stopped_hidden && (hidden_ticks == 0) && (hidden_pdh_polls == 0) &&
                (panel_affinity == WDA_EXCLUDEFROMCAPTURE);
    }

    // -------------------------------------------------------------------------
    // Feature #4: Highlight / UI Text Protection Roll-Off (HUD Guard)
    // -------------------------------------------------------------------------
    std::vector<uint8_t> hud_src = frames[0];
    // Draw a crisp bright white HUD text block [y=120..200, x=120..440] with RGB=(252,252,252)
    // and ensure a strong edit exists underneath by creating a synthetic signed edit test too
    for (int y = 120; y < 200; ++y) {
        uint8_t* r = hud_src.data() + size_t(y) * size_t(pitch);
        for (int x = 120; x < 440; ++x) {
            r[x * 4 + 0] = 252; r[x * 4 + 1] = 252; r[x * 4 + 2] = 252; r[x * 4 + 3] = 255;
        }
    }
    // Build a synthetic dark/warm-tint edit over the HUD zone to test exact HUD protection roll-off
    std::vector<float> hud_edit = ref_edit;
    std::vector<float> hud_proxy = ref_proxy;
    for (size_t i = 0; i + 2 < hud_edit.size(); i += 3) {
        if (std::fabs(hud_edit[i]) + std::fabs(hud_edit[i + 1]) + std::fabs(hud_edit[i + 2]) < 0.01f) {
            hud_edit[i] = -0.10f; hud_edit[i + 1] = -0.10f; hud_edit[i + 2] = -0.10f;
        }
    }
    // Match proxy inside HUD region to white so surface-match confidence c == 1.0 (worst-case HUD tinting!)
    for (int gy = 0; gy < eo.grid_h(); ++gy) {
        for (int gx = 0; gx < eo.grid_w(); ++gx) {
            if (gy < eo.grid_h() / 4 && gx < eo.grid_w() / 4) {
                const size_t idx = (size_t(gy) * size_t(eo.grid_w()) + size_t(gx)) * 3;
                hud_proxy[idx + 0] = 252.0f / 255.0f;
                hud_proxy[idx + 1] = 252.0f / 255.0f;
                hud_proxy[idx + 2] = 252.0f / 255.0f;
                hud_edit[idx + 0] = -0.16f;
                hud_edit[idx + 1] = -0.14f;
                hud_edit[idx + 2] = -0.06f;
            }
        }
    }
    std::vector<uint8_t> hud_off_out(frame_bytes, 0), hud_on_out(frame_bytes, 0);
    overlay_extras::OverlayPostView pv_hud{};
    pv_hud.hud_guard = true;
    eo.compose_edit(hud_edit, hud_proxy, hud_src.data(), pitch, hud_off_out.data(), pitch,
                    255.0f, kBoost, false, 0, 0, pool, 0, nullptr);
    const double t_hud0 = now_ms();
    eo.compose_edit(hud_edit, hud_proxy, hud_src.data(), pitch, hud_on_out.data(), pitch,
                    255.0f, kBoost, false, 0, 0, pool, 0, &pv_hud);
    const double hud_compose_ms = now_ms() - t_hud0;

    double hud_delta_off = 0.0, hud_delta_on = 0.0;
    uint64_t hud_px_cnt = 0;
    uint64_t dark_midtone_checked = 0, dark_midtone_diff_bytes = 0;
    for (int y = 0; y < H; ++y) {
        const uint8_t* s = hud_src.data() + size_t(y) * size_t(pitch);
        const uint8_t* a = hud_off_out.data() + size_t(y) * size_t(pitch);
        const uint8_t* b = hud_on_out.data() + size_t(y) * size_t(pitch);
        for (int x = 0; x < W; ++x) {
            const int o = x * 4;
            const int mx = std::max({int(s[o + 0]), int(s[o + 1]), int(s[o + 2])});
            if (y >= 130 && y < 190 && x >= 130 && x < 430) {
                hud_delta_off += std::abs(int(a[o + 0]) - int(s[o + 0])) + std::abs(int(a[o + 1]) - int(s[o + 1])) + std::abs(int(a[o + 2]) - int(s[o + 2]));
                hud_delta_on  += std::abs(int(b[o + 0]) - int(s[o + 0])) + std::abs(int(b[o + 1]) - int(s[o + 1])) + std::abs(int(b[o + 2]) - int(s[o + 2]));
                hud_px_cnt += 3;
            }
            if (mx <= 205) {
                ++dark_midtone_checked;
                if (a[o + 0] != b[o + 0] || a[o + 1] != b[o + 1] || a[o + 2] != b[o + 2] || a[o + 3] != b[o + 3]) {
                    ++dark_midtone_diff_bytes;
                }
            }
        }
    }
    hud_delta_off = hud_px_cnt > 0 ? hud_delta_off / double(hud_px_cnt) : 0.0;
    hud_delta_on  = hud_px_cnt > 0 ? hud_delta_on  / double(hud_px_cnt) : 0.0;
    const bool f4_ok = (default_pv_diff == 0) && (dark_midtone_checked > 1000000) && (dark_midtone_diff_bytes == 0) &&
                       (hud_delta_off > 15.0) && (hud_delta_on < hud_delta_off * 0.25);

    // -------------------------------------------------------------------------
    // Feature #5: Auto-Cadence Preset Governor (Hysteresis & Same-Ladder Rule)
    // -------------------------------------------------------------------------
    bool f5_ok = false;
    int gov_start = -1, gov_down = -1, gov_cool = -1, gov_up1 = -1, gov_up2 = -1;
    {
        overlay_extras::AutoPresetGovernor gov;
        for (int i = 0; i < int(hex.unified_presets.size()); ++i) {
            if (hex.unified_presets[size_t(i)].id == "2x_384_512") { gov_start = i; break; }
        }
        if (gov_start < 0) {
            double best_g = -1.0;
            for (int i = 0; i < int(hex.unified_presets.size()); ++i) {
                const auto& cand = hex.unified_presets[size_t(i)];
                if (cand.is_tile_ref) continue;
                bool has_lower = false;
                for (int j = 0; j < int(hex.unified_presets.size()); ++j) {
                    const auto& sib = hex.unified_presets[size_t(j)];
                    if (!sib.is_tile_ref && sib.is_2x == cand.is_2x && sib.gop < cand.gop - 1e-6) {
                        has_lower = true; break;
                    }
                }
                if (has_lower && cand.gop > best_g) {
                    best_g = cand.gop;
                    gov_start = i;
                }
            }
        }
        if (gov_start < 0) gov_start = pidx;
        double t_sim = 10000.0;
        gov_down = gov.evaluate(hex.unified_presets, gov_start, false, 23.0, 24.0, t_sim);
        t_sim += 1800.0; // inside 3000 ms cooldown -> must NOT step!
        gov_cool = gov.evaluate(hex.unified_presets, gov_down >= 0 ? gov_down : gov_start, false, 9.0, 10.0, t_sim);
        t_sim += 2000.0; // past 3000 ms cooldown -> 1st headroom tick (streak=1, must wait for 2nd!)
        gov_up1 = gov.evaluate(hex.unified_presets, gov_down >= 0 ? gov_down : gov_start, false, 9.0, 10.0, t_sim);
        t_sim += 1600.0; // 2nd consecutive headroom tick -> must step UP within 2x ladder!
        gov_up2 = gov.evaluate(hex.unified_presets, gov_down >= 0 ? gov_down : gov_start, false, 9.0, 10.0, t_sim);
        const bool same_ladder = (gov_down >= 0 && gov_up2 >= 0 &&
                                  hex.unified_presets[size_t(gov_down)].is_2x == hex.unified_presets[size_t(gov_start)].is_2x &&
                                  hex.unified_presets[size_t(gov_up2)].is_2x == hex.unified_presets[size_t(gov_start)].is_2x &&
                                  hex.unified_presets[size_t(gov_down)].gop < hex.unified_presets[size_t(gov_start)].gop &&
                                  hex.unified_presets[size_t(gov_up2)].gop > hex.unified_presets[size_t(gov_down)].gop);
        f5_ok = (gov_down >= 0) && (gov_cool == -1) && (gov_up1 == -1) && (gov_up2 >= 0) && same_ladder;
    }

    // -------------------------------------------------------------------------
    // Feature #6: Live Neural "X-Ray" Relighting Delta & AO/Bounce Heatmap
    // -------------------------------------------------------------------------
    std::vector<uint8_t> xray_delta(frame_bytes, 0), xray_heat(frame_bytes, 0);
    overlay_extras::OverlayPostView pv_x1{}, pv_x2{};
    pv_x1.xray_mode = 1;
    pv_x2.xray_mode = 2;
    eo.compose_edit(ref_edit, ref_proxy, frames[0].data(), pitch, xray_delta.data(), pitch,
                    255.0f, kBoost, false, 0, 0, pool, 0, &pv_x1);
    eo.compose_edit(ref_edit, ref_proxy, frames[0].data(), pitch, xray_heat.data(), pitch,
                    255.0f, kBoost, false, 0, 0, pool, 0, &pv_x2);

    double x1_sum = 0.0, x1_sq = 0.0;
    uint64_t x1_n = 0, x2_cyan_ao = 0, x2_amber_bounce = 0, x1_scalar_diff = 0;
    for (int y = 0; y < H; y += 4) {
        const uint8_t* sp = frames[0].data() + size_t(y) * size_t(pitch);
        const uint8_t* ep = enh_base.data() + size_t(y) * size_t(pitch);
        const uint8_t* d1 = xray_delta.data() + size_t(y) * size_t(pitch);
        const uint8_t* d2 = xray_heat.data() + size_t(y) * size_t(pitch);
        for (int x = 0; x < W; x += 4) {
            const int o = x * 4;
            for (int c = 0; c < 3; ++c) {
                const double v = double(d1[o + c]);
                x1_sum += v; x1_sq += v * v; ++x1_n;
                const uint8_t exp1 = overlay_extras::OverlayPostView::clamp_u8_i(128 + (int(ep[o + c]) - int(sp[o + c])) * 4);
                if (d1[o + c] != exp1) ++x1_scalar_diff;
            }
            if (int(d2[o + 0]) > int(d2[o + 2]) + 25) ++x2_cyan_ao;
            if (int(d2[o + 2]) > int(d2[o + 0]) + 25) ++x2_amber_bounce;
        }
    }
    const double x1_mean = x1_n > 0 ? x1_sum / double(x1_n) : 0.0;
    const double x1_std = x1_n > 0 ? std::sqrt(std::max(0.0, x1_sq / double(x1_n) - x1_mean * x1_mean)) : 0.0;
    const bool f6_ok = (x1_scalar_diff == 0) && (x1_mean > 90.0 && x1_mean < 166.0) &&
                       (x1_std > 4.0) && (x2_cyan_ao > 500) && (x2_amber_bounce > 500);

    // -------------------------------------------------------------------------
    // Feature #7: Cursor-Tracking Split Wipe & sheared hexagonal Neural Loupe (+ X-Ray Loupe)
    // -------------------------------------------------------------------------
    const int cx_w = 960;
    std::vector<uint8_t> out_cursor(frame_bytes, 0), out_loupe(frame_bytes, 0), out_xloupe(frame_bytes, 0);
    const int sx_cur = compute_split_x(4, W, cx_w);
    eo.compose_edit(ref_edit, ref_proxy, frames[0].data(), pitch, out_cursor.data(), pitch,
                    255.0f, kBoost, false, 0, 0, pool, sx_cur, nullptr);
    overlay_extras::OverlayPostView pv_loupe{};
    pv_loupe.split_mode = 5; pv_loupe.cursor_x = 1440; pv_loupe.cursor_y = 900; pv_loupe.loupe_half = 180;
    eo.compose_edit(ref_edit, ref_proxy, frames[0].data(), pitch, out_loupe.data(), pitch,
                    255.0f, kBoost, false, 0, 0, pool, 0, &pv_loupe);
    overlay_extras::OverlayPostView pv_xloupe = pv_loupe;
    pv_xloupe.xray_mode = 2;
    eo.compose_edit(ref_edit, ref_proxy, frames[0].data(), pitch, out_xloupe.data(), pitch,
                    255.0f, kBoost, false, 0, 0, pool, 0, &pv_xloupe);

    uint64_t cw_diff = 0, loupe_in_diff = 0, loupe_out_diff = 0, xloupe_in_diff = 0, xloupe_out_diff = 0;
    for (int y = 0; y < H; y += 3) {
        const uint8_t* sp = frames[0].data() + size_t(y) * size_t(pitch);
        const uint8_t* ep = enh_base.data() + size_t(y) * size_t(pitch);
        const uint8_t* hp = xray_heat.data() + size_t(y) * size_t(pitch);
        const uint8_t* dc = out_cursor.data() + size_t(y) * size_t(pitch);
        const uint8_t* dl = out_loupe.data() + size_t(y) * size_t(pitch);
        const uint8_t* dx = out_xloupe.data() + size_t(y) * size_t(pitch);
        for (int x = 0; x < W; x += 3) {
            const int o = x * 4;
            if (x < sx_cur - 1) {
                if (dc[o] != sp[o] || dc[o + 1] != sp[o + 1] || dc[o + 2] != sp[o + 2]) ++cw_diff;
            } else if (x > sx_cur) {
                if (dc[o] != ep[o] || dc[o + 1] != ep[o + 1] || dc[o + 2] != ep[o + 2]) ++cw_diff;
            }
            const bool strictly_in = overlay_extras::SpeedHex::row(1440,y-900,176).contains(x);
            const bool strictly_out = !overlay_extras::SpeedHex::row(1440,y-900,184).contains(x);
            if (strictly_in) {
                if (dl[o] != ep[o] || dl[o + 1] != ep[o + 1] || dl[o + 2] != ep[o + 2]) ++loupe_in_diff;
                if (dx[o] != hp[o] || dx[o + 1] != hp[o + 1] || dx[o + 2] != hp[o + 2]) ++xloupe_in_diff;
            } else if (strictly_out) {
                if (dl[o] != sp[o] || dl[o + 1] != sp[o + 1] || dl[o + 2] != sp[o + 2]) ++loupe_out_diff;
                if (dx[o] != ep[o] || dx[o + 1] != ep[o + 1] || dx[o + 2] != ep[o + 2]) ++xloupe_out_diff;
            }
        }
    }
    const bool f7_ok = (sx_cur == cx_w) && (cw_diff == 0) &&
                       (loupe_in_diff == 0) && (loupe_out_diff == 0) &&
                       (xloupe_in_diff == 0) && (xloupe_out_diff == 0);

    // -------------------------------------------------------------------------
    // Feature #8: Live Hexagon V81 TOPS + Native PDH NPU / SoC Power Meter
    // -------------------------------------------------------------------------
    overlay_extras::NpuPowerMeter pmeter;
    double nw = -1.0, sw_w = -1.0;
    const double t_pdh0 = now_ms();
    pmeter.sample(t_pdh0, nw, sw_w, true); // prime baseline counter
    // Run a brief real Hexagon V81 burst (~150 ms) between baseline and sample so Energy Meter delta > 0
    for (int k = 0; k < 10; ++k) {
        engine.run_unified_infer_sync(pidx, frames[size_t(k % frames.size())].data(), W, H, pitch, kTemp, pool, pm, qm, dm, dnpu);
    }
    const double t_pdh1 = now_ms();
    const bool pdh_ok = pmeter.sample(t_pdh1, nw, sw_w, true);
    const double pdh_steady_ms = now_ms() - t_pdh1;
    const uint64_t polls_after_second = pmeter.poll_count();
    // Rate-limit guard check (should NOT re-poll inside 950 ms when force=false)
    double nw2 = -1.0, sw2 = -1.0;
    pmeter.sample(t_pdh1 + 100.0, nw2, sw2, false);
    const uint64_t polls_after_cached = pmeter.poll_count();
    const auto rail_diagnostics = pmeter.diagnostics();
    const int pmeter_source_mask = pmeter.hwinfo_sources();
    pmeter.close();

    bool all_gops_positive = !hex.unified_presets.empty();
    for (const auto& p : hex.unified_presets) {
        if (p.gop <= 0.0) all_gops_positive = false;
    }
    const double active_tops = (qm > 0.1 && pr.gop > 0.0) ? (pr.gop / qm) : 0.0;
    const bool gop_expected_ok = (pr.id != "2x_320_384") ||
        (hex.unified_preset_tag == "preset-a" ? (std::fabs(pr.gop - 82.14) < 0.3) : (std::fabs(pr.gop - 43.34) < 0.2));
    const bool f8_ok = all_gops_positive && gop_expected_ok &&
                       (active_tops > 0.5) && pdh_ok && (nw > 0.05) && (sw_w > 0.5) &&
                       (polls_after_second == 2) && (polls_after_cached == 2);

    // -------------------------------------------------------------------------
    // Feature #9: Drawn Win32 GDI Sync Checkbox + 4K Global-Anchored Tiled Ref
    // -------------------------------------------------------------------------
    bool f9_checkbox_ok = false;
    bool deadline_controls_ok = false;
    bool f9_gov_skips_tile_ref = false;
    bool f9_tile_ref_ok = false;
    double f9_tile_qnn_ms = 0.0;
    double f9_tile_mean_delta = 0.0;
    int f9_tile_ref_w = 0, f9_tile_ref_h = 0;
    bool f9_used_native_bundle_4k = false;
    {
        std::atomic<bool> sync_state{false};
        int test_hz = overlay_extras::default_deadline_hz;
        unified_panel::OverlayControlPanel pnl;
        unified_panel::PanelHooks hooks;
        foveated::Settings focus;
        int panel_preset=0;
        bool motion_flag=false;
        hooks.get_local_motion=[&]{return motion_flag;};
        hooks.set_local_motion=[&](bool value){motion_flag=value;};
        hooks.get_preset=[&]{return panel_preset;};
        hooks.set_preset=[&](int idx){panel_preset=idx;};
        hooks.get_foveation=[&]{return focus;};
        hooks.set_foveation=[&](foveated::Settings value){focus=value;};
        hooks.get_sync = [&]() { return sync_state.load(std::memory_order_relaxed); };
        hooks.set_sync = [&](bool v) { sync_state.store(v, std::memory_order_release); };
        hooks.get_deadline = [&]() { return test_hz; };
        hooks.set_deadline = [&](int hz) { test_hz = hz; };
        auto cadence_test=hexen::Rate::Full;
        bool forecast_test=false;
        auto test_output=hexen::Output::Auto;
        hooks.output=[&] { return test_output; };
        hooks.active_output=[] { return std::string("CPU / opaque DXGI"); };
        hooks.gpu_active=[] { return false; };
        hooks.toggle_output=[&] { test_output=hexen::next_output(test_output); };
        hooks.get_stall=[] { return true; };
        hooks.set_stall=[](bool) {};
        hooks.effect_rate=[&] { return cadence_test; };
        hooks.cycle_rate=[&] { cadence_test=hexen::next_rate(cadence_test); };
        hooks.predict_effect=[&] { return forecast_test; };
        hooks.toggle_prediction=[&] { forecast_test=!forecast_test; };
        hooks.get_telemetry = [&]() {
            unified_panel::PanelTelemetry t;
            t.fps = 0.0; t.npu_ms = qm;
            return t;
        };
        pnl.create(GetModuleHandleW(nullptr), hex.unified_presets,
                   {{"b", "Preset B"}, {"a", "Preset A"}, {"b4k", "Preset B 4K"}, {"a4k", "Preset A 4K"}},
                   std::move(hooks), false, 24, 24, nullptr, true, false);
        RECT sync_rc{};
        const bool found_cb = pnl.find_sync_checkbox_rect(sync_rc);
        const std::string sig_off = pnl.debug_paint_signature();
        if (found_cb) {
            const int cx_cb = (sync_rc.left + sync_rc.right) / 2;
            const int cy_cb = (sync_rc.top + sync_rc.bottom) / 2;
            const LPARAM lpt = MAKELPARAM(cx_cb, cy_cb);
            SendMessageW(pnl.hwnd(), WM_LBUTTONDOWN, MK_LBUTTON, lpt);
            const bool after_first = sync_state.load();
            const std::string sig_on = pnl.debug_paint_signature();
            SendMessageW(pnl.hwnd(), WM_LBUTTONDOWN, MK_LBUTTON, lpt);
            const bool after_second = sync_state.load();
            const std::string sig_off2 = pnl.debug_paint_signature();
            f9_checkbox_ok = after_first && !after_second && (sig_off != sig_on) && (sig_off == sig_off2);
        }
        auto press=[&](const char* label) {
            RECT r{};
            if (!pnl.find_button(label,r)) return false;
            const auto pos=MAKELPARAM((r.left+r.right)/2,(r.top+r.bottom)/2);
            SendMessageW(pnl.hwnd(),WM_LBUTTONDOWN,MK_LBUTTON,pos);
            SendMessageW(pnl.hwnd(),WM_LBUTTONUP,0,pos);
            return true;
        };
        RECT prediction_rect{};
        if(!press("Capture") || !press("Output") || test_output!=hexen::Output::Compatible ||
           !press("Output") || test_output!=hexen::Output::Auto ||
           pnl.find_button("Prediction",prediction_rect) ||
           !press("Neural rate") || cadence_test!=hexen::Rate::Adaptive ||
           !press("Prediction") || !forecast_test || !press("Neural rate") ||
           cadence_test!=hexen::Rate::AdaptiveHalf || !press("Neural rate") ||
           cadence_test!=hexen::Rate::Full || pnl.find_button("Prediction",prediction_rect))
            throw std::runtime_error("Neural rate and prediction controls failed");
        if (!press("Tools")) throw std::runtime_error("Tools tab missing");
        const auto before_rate=pnl.debug_paint_signature();
        RECT rate_rc{}, toggle_rc{};
        if (pnl.find_deadline_rect(rate_rc, true) && pnl.find_deadline_rect(toggle_rc, false)) {
            auto click = [&](const RECT& rc) {
                SendMessageW(pnl.hwnd(), WM_LBUTTONDOWN, MK_LBUTTON,
                             MAKELPARAM((rc.left + rc.right)/2, (rc.top + rc.bottom)/2));
            };
            click(rate_rc);
            const bool changed = test_hz == 72 && pnl.debug_paint_signature() != before_rate;
            click(toggle_rc);
            const bool off = test_hz == 0;
            click(toggle_rc);
            deadline_controls_ok = changed && off && test_hz == 72 && !sync_state.load();
        }
        if (!press("Fovea") || !press(">") || panel_preset!=1 || !press("<") || panel_preset!=0 ||
            !press("Foveated NR") || !focus.enabled ||
            !press("1x 384") || focus.single!=foveated::Single::Grid384 ||
            !press("1x 320") || focus.single!=foveated::Single::Grid320 ||
            !press("Balanced") || focus.pair!=foveated::Pair::Balanced ||
            !press("Local motion") || !motion_flag || !press("Mixed") ||
            focus.pair!=foveated::Pair::Balanced || !press("Sync") ||
            !press("Mixed") || focus.pair!=foveated::Pair::Mixed ||
            !press("Fast") || focus.pair!=foveated::Pair::Fast ||
            !press("Center width") || focus.width==60 || !press("Pass 1") || focus.preview!=1 ||
            !press("P1") || focus.outline!=1 || !press("Reset center and views") ||
            focus.single!=foveated::Single::Grid320 || !press("1x Step") ||
            focus.pair!=foveated::Pair::Fast || !press("1x only") ||
            !(focus==foveated::Settings{true}) || !press("Foveated NR") || focus.enabled)
            throw std::runtime_error("Foveated NR panel controls failed");
        for (int i=0;i<int(hex.unified_presets.size());++i) {
            if (hex.unified_presets[i].id!="2x_512") continue;
            panel_preset=i;
            focus.enabled=true;
            focus.pair=foveated::Pair::Both;
            if (!press("Pass 2") || focus.preview!=2 || !press("P2") || focus.outline!=2 ||
                !press("Both") || focus.outline!=3 || !press("Output") || focus.preview ||
                !press("Off") || focus.outline)
                throw std::runtime_error("2x inspector controls failed");
        }
        pnl.destroy();

        // Verify AutoPresetGovernor never auto-steps away from or onto a tile_ref preset
        {
            overlay_extras::AutoPresetGovernor gov2;
            std::vector<unified_panel::LadderPreset> tmp_p = hex.unified_presets;
            unified_panel::LadderPreset synth_4k{};
            synth_4k.id = "1x_4k_ref_test";
            synth_4k.is_tile_ref = true;
            synth_4k.is_2x = false;
            synth_4k.gop = 2500.0;
            tmp_p.push_back(synth_4k);
            const int idx_4k = int(tmp_p.size()) - 1;
            const int stay_rc = gov2.evaluate(tmp_p, idx_4k, true, 900.0, 950.0, 20000.0);
            f9_gov_skips_tile_ref = (stay_rc == -1);
        }

        // Exercise real Hexagon V81 Global-Anchored Overlapped-Tile Reference synthesis
        int tile_pidx = -1;
        for (int i = 0; i < int(hex.unified_presets.size()); ++i) {
            if (hex.unified_presets[size_t(i)].is_tile_ref && !hex.unified_presets[size_t(i)].is_2x) {
                tile_pidx = i;
                break;
            }
        }
        unified_panel::LadderPreset tile_desc{};
        if (tile_pidx >= 0) {
            tile_desc = hex.unified_presets[size_t(tile_pidx)];
            f9_used_native_bundle_4k = true;
        } else {
            tile_desc.id = "synth_tile_ref";
            tile_desc.is_tile_ref = true;
            tile_desc.is_2x = false;
            tile_desc.global_idx = pr.pass1_idx;
            tile_desc.tile_idx = pr.pass1_idx;
            const int gw0 = engine.unified_engines[size_t(pr.pass1_idx)]->grid_w();
            const int gh0 = engine.unified_engines[size_t(pr.pass1_idx)]->grid_h();
            tile_desc.ref_w = gw0 * 2;
            tile_desc.ref_h = gh0 * 2;
            tile_desc.tile_overlap = 0.25f;
            tile_desc.hf_radius = 24;
        }
        f9_tile_ref_w = tile_desc.ref_w;
        f9_tile_ref_h = tile_desc.ref_h;
        double t_pm = 0.0, t_qm = 0.0, t_dm = 0.0, t_cm = 0.0;
        const int g_out = engine.run_tiled_4k_ref_sync(tile_desc, frames[0].data(), W, H, pitch, pool,
                                                       t_pm, t_qm, t_dm, dnpu);
        std::vector<uint8_t> tile_out(frame_bytes, 0);
        engine.compose_unified_sync(g_out, frames[0].data(), pitch, tile_out.data(), pitch,
                                    255.0f, kBoost, false, pool, t_cm, 0, nullptr);
        double dacc = 0.0;
        uint64_t dcnt = 0;
        for (int y = 0; y < H; y += 8) {
            const uint8_t* sp = frames[0].data() + size_t(y) * size_t(pitch);
            const uint8_t* dp = tile_out.data() + size_t(y) * size_t(pitch);
            for (int x = 0; x < W; x += 8) {
                const int o = x * 4;
                dacc += std::abs(int(dp[o + 0]) - int(sp[o + 0])) +
                        std::abs(int(dp[o + 1]) - int(sp[o + 1])) +
                        std::abs(int(dp[o + 2]) - int(sp[o + 2]));
                dcnt += 3;
            }
        }
        f9_tile_qnn_ms = t_qm;
        f9_tile_mean_delta = dcnt > 0 ? (dacc / double(dcnt)) : 0.0;
        f9_tile_ref_ok = (g_out == -2) && (t_qm > 0.1) && (f9_tile_mean_delta > 0.5);
    }
    const bool f9_ok = f9_checkbox_ok && deadline_controls_ok && f9_gov_skips_tile_ref && f9_tile_ref_ok;

    const bool all_ok = f1_ok && f2_ok && f3_ok && f4_ok && f5_ok && f6_ok && f7_ok && f8_ok && f9_ok;
    Json rep = {
        {"preset", pr.id},
        {"preset_gop", pr.gop},
        {"qnn_ms", qm},
        {"default_postview_zero_diff_bytes", default_pv_diff},
        {"f1_snapshot_png_trio", {
            {"ok", f1_ok},
            {"write_ms", png_write_ms},
            {"raw_diff", raw_diff},
            {"enh_diff", enh_diff},
            {"split_left_diff", split_left_diff},
            {"split_right_diff", split_right_diff},
            {"non_opaque_alpha", non_opaque_alpha},
            {"split_divider_ok", split_div_ok},
            {"paths", {p_raw.string(), p_enh.string(), p_split.string()}},
        }},
        {"f2_app_profiles", {{"ok", f2_ok}}},
        {"f3_mini_pill_ui", {
            {"ok", f3_ok},
            {"full_size", {full_w, full_h}},
            {"mini_size", {mini_w, mini_h}},
            {"restored_size", {restore_w, restore_h}},
            {"hidden_timer_ticks", hidden_ticks},
            {"hidden_pdh_polls", hidden_pdh_polls},
            {"affinity_exclude_from_capture", panel_affinity == WDA_EXCLUDEFROMCAPTURE},
        }},
        {"f4_hud_guard", {
            {"ok", f4_ok},
            {"compose_ms_with_hud", hud_compose_ms},
            {"white_hud_mean_delta_off", hud_delta_off},
            {"white_hud_mean_delta_on", hud_delta_on},
            {"dark_midtone_pixels_checked", dark_midtone_checked},
            {"dark_midtone_diff_bytes", dark_midtone_diff_bytes},
        }},
        {"f5_auto_preset_governor", {
            {"ok", f5_ok},
            {"start_idx", gov_start},
            {"step_down_idx", gov_down},
            {"cooldown_idx", gov_cool},
            {"up_tick1_idx", gov_up1},
            {"up_tick2_idx", gov_up2},
        }},
        {"f6_xray_views", {
            {"ok", f6_ok},
            {"delta_mean", x1_mean},
            {"delta_std", x1_std},
            {"delta_scalar_diff", x1_scalar_diff},
            {"heatmap_cyan_ao_samples", x2_cyan_ao},
            {"heatmap_amber_bounce_samples", x2_amber_bounce},
        }},
        {"f7_cursor_wipe_and_loupe", {
            {"ok", f7_ok},
            {"cursor_wipe_diff", cw_diff},
            {"loupe_in_diff", loupe_in_diff},
            {"loupe_out_diff", loupe_out_diff},
            {"xray_loupe_in_diff", xloupe_in_diff},
            {"xray_loupe_out_diff", xloupe_out_diff},
        }},
        {"f8_tops_and_pdh_power", {
            {"ok", f8_ok},
            {"all_preset_gops_loaded", all_gops_positive},
            {"active_tops", active_tops},
            {"rail_available", pdh_ok},
            {"pdh_available", (nw>=0 && !(pmeter_source_mask&1)) || (sw_w>=0 && !(pmeter_source_mask&2))},
            {"pdh_steady_poll_ms", pdh_steady_ms},
            {"sources",rail_diagnostics},
            {"npu_watts", nw},
            {"soc_watts", sw_w},
            {"polls_after_second", polls_after_second},
            {"polls_cached", polls_after_cached},
        }},
        {"f9_sync_checkbox_and_4k_ref", {
            {"ok", f9_ok},
            {"sync_checkbox_ok", f9_checkbox_ok},
            {"deadline_controls_ok", deadline_controls_ok},
            {"governor_skips_tile_ref", f9_gov_skips_tile_ref},
            {"tile_ref_ok", f9_tile_ref_ok},
            {"used_native_bundle_4k", f9_used_native_bundle_4k},
            {"tile_ref_w", f9_tile_ref_w},
            {"tile_ref_h", f9_tile_ref_h},
            {"tile_ref_qnn_ms", f9_tile_qnn_ms},
            {"tile_ref_mean_delta", f9_tile_mean_delta},
        }},
        {"all_checks_passed", all_ok},
    };
    if (!out_json.empty()) {
        if (out_json.has_parent_path()) fs::create_directories(out_json.parent_path());
        std::ofstream f(out_json);
        f << rep.dump(2) << "\n";
    }
    std::cout << rep.dump(2) << "\n";
    return all_ok ? 0 : 1;
}

} // namespace

// Direct double-click startup. Resolve from the executable, even when a
// Windows shortcut has an unrelated "Start in" directory.
static fs::path tray_root() {
    wchar_t path[32768]{};
    DWORD n = GetModuleFileNameW(nullptr,path,std::size(path));
    if (!n || n>=std::size(path)) throw std::runtime_error("Cannot resolve HexEn.exe");
    auto root = fs::path(path).parent_path();
    if (root.filename()=="bin") root=root.parent_path();
    else if (root.filename()=="universal_hexagon_overlay" && root.parent_path().filename()=="results")
        root=root.parent_path().parent_path();
    return root;
}

// Direct --config launches and Explorer need the same verified SDK pair.
// Preserve an existing launcher selection and never search the model folder.
static void select_player_runtime(bool is_v73) {
    if (!GetEnvironmentVariableW(L"ADSP_LIBRARY_PATH",nullptr,0)) {
        const auto& sdk = qnn_dep_check::resolve_qnn_sdk_dir();
        const auto dir = sdk.parent_path() / (is_v73 ? "hexagon-v73" : "hexagon-v81") / "unsigned";
        const wchar_t* skel = is_v73 ? L"libQnnHtpV73Skel.so" : L"libQnnHtpV81Skel.so";
        const wchar_t* cat = is_v73 ? L"libqnnhtpv73.cat" : L"libqnnhtpv81.cat";
        if (fs::is_regular_file(dir / skel) && fs::is_regular_file(dir / cat)) {
            // FastRPC reads the C runtime environment. SetEnvironmentVariableW alone
            // leaves the CRT snapshot stale after Explorer starts the executable.
            if (_wputenv_s(L"ADSP_LIBRARY_PATH",dir.c_str()) != 0)
                throw std::runtime_error("Could not select the Hexagon HTP runtime for this process.");
        }
    }
}

static fs::path tray_default_bundle() {
    const auto root=tray_root();
    fs::current_path(root);
    const bool is_v73 = (qnn_dep_check::detect_effective_host_htp_arch() == 73u);
    fs::path bundle;
    std::vector<const wchar_t*> candidates;
    if (is_v73) {
        candidates.push_back(L"models/dlss5_presetb_unified_v73");
        candidates.push_back(L"models/dlss5_preseta_unified_v73");
    }
    candidates.push_back(L"models/dlss5_presetb_unified");
    candidates.push_back(L"models/dlss5_preseta_unified");
    candidates.push_back(L"results/teacher_hexagon_v35/v35_unified_ladder");
    candidates.push_back(L"results/teacher_hexagon_v35_preseta/v35_preseta_unified_ladder");
    for (auto relative : candidates) {
        auto candidate = root/relative;
        if (fs::is_regular_file(candidate/"context/context.bin") &&
            fs::is_regular_file(candidate/"unified_manifest.json") && fs::is_regular_file(candidate/"session.json")) {
            bundle=candidate;
            break;
        }
    }
    if (bundle.empty()) return {};
    select_player_runtime(is_v73);
    return bundle;
}

static std::wstring wide_from_utf8(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), int(s.size()), nullptr, 0);
    std::wstring out(size_t(std::max(0, n)), L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), int(s.size()), out.data(), n);
    return out;
}

static void handle_native_diagnostic_popup(const fs::path& root,
                                           const qnn_dep_check::DiagnosticContext& dctx,
                                           bool show_gui_dialog,
                                           bool is_error) {
    fs::path md_path;
    const std::string card = qnn_dep_check::write_community_diagnostic_files(root, dctx, &md_path);
    const uint32_t arch = dctx.runtime_htp_arch > 0u ? dctx.runtime_htp_arch : qnn_dep_check::detect_effective_host_htp_arch();
    const auto diag = is_error
        ? qnn_dep_check::classify_hexen_error(dctx.stage, dctx.error_text, arch, dctx.bundle_arch)
        : qnn_dep_check::ErrorDiagnosis{"ok", "Diagnostic card saved.", ""};

    std::fprintf(stderr,
                 "\n[HexEn] %s\n%s%sSaved diagnostic report -> results\\diagnostics\\hexen_community_report.md\n"
                 "--- Copy-pasteable GitHub / Forum Diagnostic Card (zero personal paths) ---\n%s",
                 is_error ? ("WARNING: " + diag.summary).c_str() : "Diagnostic report ready.",
                 is_error ? ("        Remedy: " + diag.remedy + "\n").c_str() : "",
                 (arch == 73u ? "        Note  : Snapdragon X (Hexagon V73) is a Community Preview — sharing this card helps fix issues fast!\n" : ""),
                 card.c_str());
    std::fflush(stderr);

    if (show_gui_dialog) {
        if (is_error) {
            std::string body = diag.summary + "\n\nRemedy:\n" + diag.remedy +
                "\n\nSaved sanitized telemetry to:\nresults\\diagnostics\\hexen_community_report.md" +
                "\n\nCopy the succinct diagnostic card to your clipboard now to paste on GitHub Issues or forums?";
            if (MessageBoxW(nullptr, wide_from_utf8(body).c_str(),
                            L"HexEn — Warning & Diagnostic Telemetry",
                            MB_YESNO | MB_ICONWARNING) == IDYES) {
                qnn_dep_check::copy_utf8_to_clipboard(nullptr, card);
            }
        } else {
            const bool copied = qnn_dep_check::copy_utf8_to_clipboard(nullptr, card);
            std::string body = (copied ? "Copied succinct HexEn diagnostic card to clipboard!\n\n"
                                       : "Saved succinct HexEn diagnostic card!\n\n") +
                std::string("File: results\\diagnostics\\hexen_community_report.md\n"
                            "Paste directly into GitHub Issues or forums (zero personal paths).");
            MessageBoxW(nullptr, wide_from_utf8(body).c_str(), L"HexEn Diagnostic Report", MB_OK | MB_ICONINFORMATION);
        }
    }
}

// A clean installation has no model to open yet. Keep a minimal tray
// available even after a canceled file picker or a failed conversion.
static fs::path tray_first_run(bool& frames) {
    HexEnTray tray;
    if (!tray.claim()) {
        std::fprintf(stderr,"[tray] existing instance requested\n");
        return {};
    }
    std::atomic<bool> paused{false};
    bool done=false;
    fs::path ready;
    tray.start(paused,[&](HexEnTray::Action action) {
        if (action==HexEnTray::Exit) done=true;
        else if (action==HexEnTray::SwitchPlayer) { frames=true; done=true; }
        else if (action==HexEnTray::DiagReport) {
            qnn_dep_check::DiagnosticContext dctx;
            dctx.stage = "tray_setup";
            handle_native_diagnostic_popup(tray_root(), dctx, true, false);
        } else if (action==HexEnTray::Imported) {
            ready=tray_default_bundle();
            done=!ready.empty();
            if (!done) MessageBoxW(nullptr,L"Import a real-time Preset A or B to start enhancement.",
                                   L"HexEn",MB_ICONINFORMATION);
        } else tray.import_weights(tray_root());
    },true);
    std::fprintf(stderr,"[tray] waiting for weights\n");
    std::fflush(stderr);
    if (MessageBoxW(nullptr,L"HexEn needs your local weights before it can enhance a game.\n\n"
                            L"Choose nvngx_dlssnr.dll or its ZIP. HexEn reads it locally and builds a model for this PC. "
                            L"Start with Preset B for speed.\n\n"
                            L"Import now? Choose No and right-click the X for frame generation without weights.",
                    L"Welcome to HexEn",MB_YESNO|MB_ICONINFORMATION)==IDYES && !done)
        tray.import_weights(tray_root());
    MSG msg{};
    while (!done && GetMessageW(&msg,nullptr,0,0)>0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return ready;
}

#include "standalone_frames.hpp"

int wmain(int argc, wchar_t** argv) {
    fs::path motion_bundle;
#ifdef HEXEN_NEU_TRIAL
    fs::path neu_trial;
#endif
    bool frame_gen_only=false, explicit_hwnd=false, explicit_title=false;
    bool neural_lab=false;
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    fs::path hexagon_dir;
    fs::path selftest_out;
    fs::path verify_out;
    fs::path verify_frame_bgra;
    fs::path audit_power_out;
    fs::path probe_c1_out;
    fs::path verify_geom_out;
    fs::path verify_zerocopy_out;
    fs::path render_batch_spec;
    fs::path bench_replay_list;
    fs::path session_log_path;
    fs::path bypass_audit_out;
    fs::path verify_energy_out;
    fs::path test_overlay_features_out;
    fs::path snapshot_dir = fs::path("results") / "snapshots";
    std::string verify_energy_mode;
    bool selftest = false;
    bool test_overlay_features = false;
    int share_cpu = -1;
    bool balance_compose = false;
    bool settle_repeats = false;
    bool check_calibration = false, benchmark_calibration = false, early_refresh = false;
    int readback_depth = 0, present_queue = 0;
    bool readback_trace=false;
    bool refresh_window=false;
    int gate_ms=-1;
    bool gate_pressure=false, gate_after_present=false, gate_backoff=false;
    bool gate_load=false, gate_load_hold=false, gate_load_extend=false;
    bool gate_guard=false;
    bool gate_rescue=false;
    bool gate_hybrid=false, gate_probe=false, gate_release=false, audit_pan=false;
    bool redraw_only=false;
    int admission_budget=0;
    bool catchup_redraw=false, cooldown_wake=false;
    bool service_budget=false, balance_tail=false;
    bool completion_probe=false, split_present=false, power_redraw=false;
    bool capture_priority=false, yield_present=false;
    bool copy_handoff=false, guard_handoff=false;
    bool slot_redraw=false;
    bool slot_probe=false, fresh_first=false;
    bool join_after_redraw=false;
    bool overlap_inference=false;
    bool prefer_copy=false;
    int display_qos_override=-1, present_mailbox_override=-1, adaptive_stall_override=-1;
    bool presentation_probe=false, opaque_flush=false, opaque_immediate=false;
    hexen::Rate effect_rate=hexen::Rate::Full;
    bool predict_effect=false, sync_frame_gen=false;
    bool compatible=false;
    bool hybrid=false,hybrid_check=false,regional=true,hybrid_early=false,opaque_test=false;
#ifdef HEXEN_SCANOUT_LAB
    bool scanout_test=false;
#endif
    bool readback_refresh=false, readback_budget=false, readback_whole=false, readback_profile=false;
    int refresh_after_ms=-1;
    int stall_override=-1;
    bool explicit_queue=false, explicit_depth=false;
    int wgc_policy=-1;
    int wgc_buffers=2;
    bool verify_sync_async = false;
    bool audit_power = false;
    bool probe_c1 = false;
    bool verify_geometry = false;
    bool verify_zerocopy = false;
    bool legacy_bridge = false;
    bool legacy_async_copy = false;
    int rpc_polling_us = 1000;
    int deadline_hz = overlay_extras::default_deadline_hz;
    bool explicit_deadline = false;
    bool explicit_family = false;
    bool explicit_polling = false;
    int rpc_polling_pass2_us = -1; // default -1 => same as rpc_polling_us
    int rpc_control_latency_us = -1; // default -1 => not submitted
    bool npu_wakeup_prio = true;
    bool temporal_sigmoid_skip = true;
    bool reuse_published_history = true;
    bool park_bypass = true;
    bool fast_host_pipeline = true;
    bool temporal_reprojection = true;
    bool fast_npu_lift = true;
    bool no_synth_pan = false;
    double replay_hz = 60.0;
    int warmup_seconds = 0;
    double max_npu_hz = 0.0;
    bool relax_idle_power = true;
    int session_seconds = 0;
    int run_seconds = 0;
    bool monitor_mode = false;
    bool active_mode = false;
    int monitor_index = 0;
    HWND target_hwnd = nullptr;
    std::string title_match;
    CaptureBackend capture_backend = CaptureBackend::Auto;
    bool force_borderless = false;
    bool native_mode = true;
    bool has_native_arg = false;
    bool sync_mode = false;
    bool has_sync_arg = false;
    bool start_on = true, explicit_start = false;
    bool always_visible = false;
    bool show_menu = true;
    bool tray_mode = argc == 1;
    bool mini_panel = false, compact_panel = false;
    bool has_mini_arg = false;
    bool hud_guard = true;
    bool has_hud_arg = false;
    bool local_motion = true, has_motion_arg = false;
    int surface_lock = 1;
    bool has_surface_lock_arg = false;
    int white_point_mode = 0;
    int white_point_pct = 100;
    bool has_wp_arg = false;
    int hdr_mode = 0;
    bool has_hdr_arg = false;
    float hdr_white_nits_override = 0.0f;
    float nr_tone = 1.0f, nr_structure = 1.0f, nr_style = 0.0f;
    bool thermal_guard = true;
    bool partition_cut_abort = true;
    bool elastic_sync = true;
    bool force_elastic_sync = false;
    bool pass1_slipstream = false;
    bool include_lab_models = false;
    bool show_all_presets = false;
    hexen::PairPolicy pair_policy = hexen::PairPolicy::Auto;
    bool auto_preset = false;
    bool has_auto_arg = false;
    int xray_mode = 0;
    bool use_prefs = true;
    int split_mode = 0;
    bool has_split_arg = false;
    std::string init_preset;
    foveated::Settings replay_focus{};
    fs::path replay_reference;
    auto replay_pan_recovery=pan::Mode::Off;
    int strength_pct = 100;
    bool has_strength_arg = false;
    float boost = 1.35f;
    bool has_boost_arg = false;
    float temporal = 0.30f;
    int passes = 1;
    int threads = std::clamp(int(std::thread::hardware_concurrency()) / 2, 2, 8);
    bool explicit_threads = false;
    bool diag_report_only = false;
    fs::path diag_report_out;

    try {
        if (argc == 2 && std::wstring_view(argv[1]) == L"--check-tray") {
            // Exercise the double-click path without opening UI, capturing or changing preferences.
            auto dir = tray_default_bundle();
            if (dir.empty()) {
                std::fprintf(stderr, "[overlay] Fatal: Import weights from the tray to create a real-time model.\n");
                return 1;
            }
            OverlayState probe;
            auto worker = std::make_unique<WorkerModel>(dir, probe, 0, 0);
            std::cout << Json{{"model",dir.filename().string()},
                              {"presets",worker->hex.unified_presets.size()},
                              {"ready",true}}.dump() << std::endl;
            return 0;
        }
        if (argc == 2 && std::wstring_view(argv[1]) == L"--power-stream") {
            // Optional out-of-process sampler. Never poll inside the render loop.
            overlay_extras::NpuPowerMeter meter(true);
            double npu, soc;
            while (std::cout) {
                meter.sample(now_ms(),npu,soc);
                std::cout << meter.benchmark_sample(unix_epoch_ms()).dump() << std::endl;
                Sleep(1000);
            }
            return 0;
        }
        if (argc == 2 && std::wstring_view(argv[1]) == L"--power-info") {
            overlay_extras::NpuPowerMeter meter(true);
            double npu, soc;
            meter.sample(now_ms(),npu,soc,true);
            Sleep(1050);
            meter.sample(now_ms(),npu,soc,true);
            auto report = meter.diagnostics();
            report["appcontainer"] = restricted_desktop_session();
            if (npu<0 || soc<0) {
                if (report["hwinfo_status"]=="mapping unavailable")
                    report["hint"]="Start HWiNFO Sensors and enable Shared Memory Support on the same desktop.";
                else if (report["hwinfo_status"]=="ok")
                    report["hint"]="For a verified rail, set HEXEN_HWINFO_NPU or HEXEN_HWINFO_SOC to its listed ID.";
            }
            std::cout << report.dump(2) << std::endl;
            return 0;
        }
        if (argc == 3 && std::wstring_view(argv[1]) == L"--probe-htp")
            return probe_htp(fs::absolute(argv[2]));
        for (int i = 1; i < argc; ++i) {
            const std::wstring_view arg(argv[i]);
            auto need = [&]() -> std::wstring {
                if (i + 1 >= argc) throw std::runtime_error("Missing value for argument");
                return std::wstring(argv[++i]);
            };
            if (arg == L"--frame-gen-only") frame_gen_only=true;
            else if (arg == L"--htp-motion") motion_bundle=need();
#ifdef HEXEN_NEU_TRIAL
            else if (arg == L"--neu-trial") neu_trial=need();
#endif
            else if (arg == L"--config") hexagon_dir = need();
            else if (arg == L"--hwnd") { explicit_hwnd=true; target_hwnd = reinterpret_cast<HWND>(std::stoull(need())); }
            else if (arg == L"--title-match" || arg == L"--title") { explicit_title=true; title_match = utf8_from_wide(need()); }
            else if (arg == L"--capture") {
                const std::string m = to_lower_ascii(utf8_from_wide(need()));
                if (m == "auto") capture_backend = CaptureBackend::Auto;
                else if (m == "wgc") capture_backend = CaptureBackend::Wgc;
                else if (m == "dxgi") capture_backend = CaptureBackend::Dxgi;
                else throw std::runtime_error("Invalid --capture mode (use auto, wgc, or dxgi)");
            }
            else if (arg == L"--force-borderless") force_borderless = true;
            else if (arg == L"--monitor") {
                monitor_mode = true;
                if (i + 1 < argc && argv[i + 1][0] != L'-') {
                    monitor_index = std::stoi(need());
                }
            }
            else if (arg == L"--active") active_mode = true;
            else if (arg == L"--native") { native_mode = true; has_native_arg = true; }
            else if (arg == L"--fast") { native_mode = false; has_native_arg = true; }
            else if (arg == L"--sync") { sync_mode = true; has_sync_arg = true; }
            else if (arg == L"--async") { sync_mode = false; has_sync_arg = true; }
            else if (arg == L"--explicit-family") explicit_family = true;
            else if (arg == L"--npu-deadline-hz" || arg == L"--no-npu-deadline") {
                if (explicit_deadline) throw std::runtime_error("Specify only one NPU deadline option");
                explicit_deadline = true;
                if (arg == L"--no-npu-deadline") deadline_hz = 0;
                else {
                    const std::wstring raw = need();
                    size_t parsed = 0;
                    deadline_hz = std::stoi(raw, &parsed);
                    if (parsed != raw.size() || deadline_hz < 15 || deadline_hz > 240)
                        throw std::runtime_error("--npu-deadline-hz must be between 15 and 240");
                }
            }
            else if (arg == L"--legacy-bridge") legacy_bridge = true;
            else if (arg == L"--legacy-async-copy") legacy_async_copy = true;
            else if (arg == L"--rpc-polling-us") {
                rpc_polling_us = std::clamp(std::stoi(need()), 0, 99999);
                explicit_polling = true;
            }
            else if (arg == L"--rpc-polling-pass2-us") rpc_polling_pass2_us = std::clamp(std::stoi(need()), 0, 99999);
            else if (arg == L"--rpc-control-latency-us") rpc_control_latency_us = std::clamp(std::stoi(need()), 0, 99999);
            else if (arg == L"--npu-wakeup-prio") npu_wakeup_prio = true;
            else if (arg == L"--no-npu-wakeup-prio") npu_wakeup_prio = false;
            else if (arg == L"--temporal-sigmoid-skip") temporal_sigmoid_skip = true;
            else if (arg == L"--no-temporal-sigmoid-skip") temporal_sigmoid_skip = false;
            else if (arg == L"--reuse-published-history") reuse_published_history = true;
            else if (arg == L"--no-reuse-published-history") reuse_published_history = false;
            else if (arg == L"--park-bypass") park_bypass = true;
            else if (arg == L"--no-park-bypass") park_bypass = false;
            else if (arg == L"--fast-host-pipeline") fast_host_pipeline = true;
            else if (arg == L"--no-fast-host-pipeline") fast_host_pipeline = false;
            else if (arg==L"--neural-lab") neural_lab=true;
            else if (arg==L"--neural-history-a" || arg==L"--neural-history-b") {
                const std::wstring value=need();
                if(value.size()!=2 || value[0]!=L'T' || value[1]<L'0' || value[1]>L'6')
                    throw std::runtime_error("Expected T0 through T6");
                neural::startup[arg.back()==L'a'?0:1].variant=value[1]-L'0';
                neural_lab=true;
            }
            else if(arg==L"--neural-strength" || arg==L"--neural-threshold" || arg==L"--neural-age-ms") {
                neural_lab=true;
                float value=std::stof(need());
                for(auto& c:neural::startup) {
                    if(arg==L"--neural-strength") c.strength=value;
                    if(arg==L"--neural-threshold") c.threshold=value;
                    if(arg==L"--neural-age-ms") c.max_age=value;
                }
            }
            else if(arg==L"--neural-motion" || arg==L"--neural-sampler") {
                neural_lab=true;
                const std::wstring value=need();
                for(auto& c:neural::startup) {
                    if(arg==L"--neural-motion") c.motion=value==L"same"?0:value==L"global"?1:value==L"local"?2:-2;
                    else c.sampler=value==L"linear"?0:value==L"catmull"?1:-2;
                }
            }
            else if (arg == L"--temporal-reprojection") temporal_reprojection = true;
            else if (arg == L"--no-temporal-reprojection") temporal_reprojection = false;
            else if (arg == L"--fast-npu-lift") fast_npu_lift = true;
            else if (arg == L"--no-fast-npu-lift") fast_npu_lift = false;
            else if (arg == L"--no-synth-pan") no_synth_pan = true;
            else if (arg == L"--replay-reference") replay_reference=need();
            else if (arg == L"--replay-pan-recovery") replay_pan_recovery=pan::Mode::Legacy;
            else if (arg == L"--replay-pan-mode") replay_pan_recovery=pan::parse(utf8_from_wide(need()));
            else if (arg == L"--replay-center") {
                const int size=std::stoi(need());
                if (size<20 || size>75) throw std::runtime_error("Center must be 20..75");
                replay_focus.width=replay_focus.height=uint8_t(size);
            }
            else if (arg == L"--replay-foveation") {
                const auto name=utf8_from_wide(need());
                const auto* end=std::end(foveated::policies);
                const auto* mode=std::find(std::begin(foveated::policies),end,name=="single" ? "off" : name);
                if (mode==end) throw std::runtime_error("Unknown replay foveation mode");
                replay_focus.pair=static_cast<foveated::Pair>(mode-std::begin(foveated::policies));
                replay_focus.enabled=name!="off";
            }
            else if (arg == L"--replay-hz") replay_hz = std::clamp(std::stod(need()), 15.0, 240.0);
            else if (arg == L"--warmup-seconds") warmup_seconds = std::clamp(std::stoi(need()), 0, 60);
            else if (arg == L"--run-seconds") run_seconds = std::max(0, std::stoi(need()));
            else if (arg == L"--bypass-audit-out") bypass_audit_out = need();
            else if (arg == L"--max-npu-hz") max_npu_hz = std::clamp(std::stod(need()), 0.0, 240.0);
            else if (arg == L"--relax-idle-power") relax_idle_power = true;
            else if (arg == L"--no-relax-idle-power") relax_idle_power = false;
            else if (arg == L"--session-log") session_log_path = need();
            else if (arg == L"--session-seconds") session_seconds = std::max(0, std::stoi(need()));
            else if (arg == L"--start-off" || arg == L"--start-bypass") { start_on = false; explicit_start = true; }
            else if (arg == L"--tray") {
                tray_mode = true;
                show_menu = false;
                if (!explicit_start) start_on = false;
            }
            else if (arg == L"--start-on") { start_on = true; explicit_start = true; }
            else if (arg == L"--thermal-guard") thermal_guard = true;
            else if (arg == L"--no-thermal-guard") thermal_guard = false;
            else if (arg == L"--partition-cut-abort") partition_cut_abort = true;
            else if (arg == L"--no-partition-cut-abort") partition_cut_abort = false;
            else if (arg == L"--elastic-sync") { elastic_sync = true; force_elastic_sync = true; }
            else if (arg == L"--no-elastic-sync") { elastic_sync = false; force_elastic_sync = false; }
            else if (arg == L"--pass1-slipstream") pass1_slipstream = true;
            else if (arg == L"--no-pass1-slipstream") pass1_slipstream = false;
            else if (arg == L"--all-models") include_lab_models = true;
            else if (arg == L"--all-presets") show_all_presets = true;
            else if (arg == L"--always-visible") always_visible = true;
            else if (arg == L"--hide-menu" || arg == L"--no-menu") show_menu = false;
            else if (arg == L"--show-menu") show_menu = true;
            else if (arg == L"--mini-panel") { mini_panel = true; has_mini_arg = true; }
            else if (arg == L"--compact-panel") { compact_panel = true; mini_panel = false; has_mini_arg = true; }
            else if (arg == L"--wgc-buffers") {
                const auto value=need();
                if (value!=L"1" && value!=L"2" && value!=L"3")
                    throw std::runtime_error("Expected 1, 2 or 3 WGC buffers");
                wgc_buffers=std::stoi(value);
            }
            else if (arg == L"--wgc-interval") {
                const auto value=need();
                if (value==L"system") wgc_policy=0;
                else if (value==L"auto") wgc_policy=1;
                else if (value==L"1") wgc_policy=2;
                else if (value==L"adaptive") wgc_policy=3;
                else if (value==L"eco") wgc_policy=4;
                else throw std::runtime_error("--wgc-interval expects system, auto, 1, adaptive or eco");
            }
            else if (arg == L"--settle-repeats") settle_repeats=true;
            else if (arg == L"--share-cpu") share_cpu=1;
            else if (arg == L"--adaptive-share-cpu") share_cpu=2;
            else if (arg == L"--balance-compose") balance_compose=true;
            else if (arg == L"--no-share-cpu") share_cpu=0;
            else if (arg == L"--early-refresh") early_refresh = true;
            else if (arg == L"--present-queue") {
                explicit_queue=true;
                const auto value=need();
                if (value==L"late") present_queue=-1;
                else if (value==L"0" || value==L"1" || value==L"2") present_queue=std::stoi(value);
                else throw std::runtime_error("Expected present queue 0, 1, 2 or late");
            }
            else if (arg == L"--readback-refresh") readback_refresh=true;
            else if (arg == L"--readback-stall") stall_override=1;
            else if (arg == L"--refresh-window") refresh_window=true;
            else if (arg == L"--capture-gate-ms") {
                gate_ms=std::stoi(need());
                if (gate_ms<0 || gate_ms>32) throw std::runtime_error("Expected capture gate of 0..32 ms");
            }
            else if (arg == L"--gate-pressure") gate_pressure=true;
            else if (arg == L"--gate-load") gate_load=true;
            else if (arg == L"--gate-load-hold") gate_load_hold=true;
            else if (arg == L"--gate-load-extend") gate_load_extend=true;
            else if (arg == L"--gate-after-present") gate_after_present=true;
            else if (arg == L"--gate-backoff") gate_backoff=true;
            else if (arg == L"--gate-guard") gate_guard=true;
            else if (arg == L"--gate-rescue") gate_rescue=true;
            else if (arg == L"--gate-hybrid") gate_hybrid=true;
            else if (arg == L"--gate-probe") gate_probe=true;
            else if (arg == L"--gate-release") gate_release=true;
            else if (arg == L"--redraw-only") redraw_only=true;
            else if (arg == L"--admission-overlap-8") admission_budget=8;
            else if (arg == L"--admission-overlap-2") admission_budget=2;
            else if (arg == L"--catchup-redraw") catchup_redraw=true;
            else if (arg == L"--cooldown-wake") cooldown_wake=true;
            else if (arg == L"--service-budget") service_budget=true;
            else if (arg == L"--balance-tail") balance_tail=true;
            else if (arg == L"--prefer-copy") prefer_copy=true;
            else if (arg == L"--completion-probe") completion_probe=true;
            else if (arg == L"--split-present") split_present=true;
            else if (arg == L"--capture-priority") capture_priority=true;
            else if (arg == L"--yield-present") yield_present=true;
            else if (arg == L"--copy-handoff") copy_handoff=true;
            else if (arg == L"--guard-handoff") guard_handoff=true;
            else if (arg == L"--slot-redraw") slot_redraw=true;
            else if (arg == L"--slot-probe") slot_probe=true;
            else if (arg == L"--fresh-first") fresh_first=true;
            else if (arg == L"--join-after-redraw") join_after_redraw=true;
            else if (arg == L"--overlap-inference") overlap_inference=true;
            else if (arg == L"--display-qos") display_qos_override=1;
            else if (arg == L"--effect-rate") {
                const auto value=need();
                if (value==L"half") effect_rate=hexen::Rate::Half;
                else if (value==L"quarter") effect_rate=hexen::Rate::Quarter;
                else if (value==L"adaptive") effect_rate=hexen::Rate::Adaptive;
                else if (value==L"adaptive-half") effect_rate=hexen::Rate::AdaptiveHalf;
                else if (value==L"full" || value==L"quality") effect_rate=hexen::Rate::Full;
                else throw std::runtime_error("Expected --effect-rate quality|adaptive|adaptive-half|half|quarter");
            }
            else if (arg == L"--sync-frame-gen") sync_frame_gen=true;
            else if (arg == L"--no-sync-frame-gen") sync_frame_gen=false;
            else if (arg == L"--effect-prediction") predict_effect=true;
            else if (arg == L"--no-effect-prediction") predict_effect=false;
            else if (arg == L"--presentation") {
                const auto value=need();
                if (value!=L"auto" && value!=L"compatible")
                    throw std::runtime_error("Expected --presentation auto|compatible");
                compatible=value==L"compatible";
            }
            else if (arg == L"--hybrid") hybrid=true;
            else if (arg == L"--hybrid-verify") hybrid=hybrid_check=true;
#ifdef HEXEN_SCANOUT_LAB
            else if (arg == L"--scanout") scanout_test=hybrid=true;
#endif
            else if (arg == L"--opaque-dxgi") opaque_test=hybrid=true;
            else if (arg == L"--hybrid-early") hybrid=hybrid_early=true;
            else if (arg == L"--no-regional-motion") regional=false;
            else if (arg == L"--no-display-qos") display_qos_override=0;
            else if (arg == L"--present-mailbox") present_mailbox_override=1;
            else if (arg == L"--opaque-flush") opaque_flush=true;
            else if (arg == L"--opaque-immediate") opaque_immediate=true;
            else if (arg == L"--presentation-probe") presentation_probe=true;
            else if (arg == L"--no-present-mailbox") present_mailbox_override=0;
            else if (arg == L"--adaptive-stall") adaptive_stall_override=1;
            else if (arg == L"--no-adaptive-stall") adaptive_stall_override=0;
            else if (arg == L"--power-redraw") power_redraw=true;
            else if (arg == L"--audit-pan") audit_pan=true;
            else if (arg == L"--no-readback-stall") stall_override=0;
            else if (arg == L"--readback-budget") readback_budget=readback_refresh=true;
            else if (arg == L"--readback-refresh-ms") {
                refresh_after_ms=std::stoi(need());
                if (refresh_after_ms<0 || refresh_after_ms>40) throw std::runtime_error("Expected a refresh delay of 0..40 ms");
                readback_refresh=true;
            }
            else if (arg == L"--readback-whole") readback_whole=true;
            else if (arg == L"--readback-profile") readback_profile=true;
            else if (arg == L"--readback-trace") readback_trace=true;
            else if (arg == L"--readback-depth") {
                explicit_depth=true;
                const auto value=need();
                if (value==L"auto") readback_depth=-1;
                else if (value==L"0" || value==L"1" || value==L"2") readback_depth=std::stoi(value);
                else throw std::runtime_error("Expected readback depth auto, 0, 1 or 2");
            }
            else if (arg == L"--no-early-refresh") early_refresh = false;
            else if (arg == L"--predict-cadence") pair_policy = hexen::PairPolicy::Predictive;
            else if (arg == L"--fresh-cadence") pair_policy = hexen::PairPolicy::Cadence;
            else if (arg == L"--fresh-pair") pair_policy = hexen::PairPolicy::Always;
            else if (arg == L"--no-fresh-pair") pair_policy = hexen::PairPolicy::Off;
            else if (arg == L"--local-motion" || arg == L"--no-local-motion") {
                local_motion = arg == L"--local-motion";
                has_motion_arg = true;
            }
            else if (arg == L"--surface-lock") {
                const std::string sl = to_lower_ascii(utf8_from_wide(need()));
                if (sl == "off" || sl == "0") surface_lock = 0;
                else if (sl == "balanced" || sl == "1") surface_lock = 1;
                else if (sl == "strict" || sl == "2") surface_lock = 2;
                else throw std::runtime_error("Invalid --surface-lock (use off, balanced, or strict)");
                has_surface_lock_arg = true;
            }
            else if (arg == L"--white-point") {
                const std::string wp = to_lower_ascii(utf8_from_wide(need()));
                if (wp == "off" || wp == "0") {
                    white_point_mode = 0;
                    white_point_pct = 100;
                } else if (wp == "auto") {
                    white_point_mode = 1;
                } else {
                    const int v = std::stoi(wp);
                    if (v < 70 || v > 150) throw std::runtime_error("--white-point manual percent must be 70..150");
                    white_point_mode = 2;
                    white_point_pct = v;
                }
                has_wp_arg = true;
            }
            else if (arg == L"--hdr") {
                const std::string hm = to_lower_ascii(utf8_from_wide(need()));
                if (hm == "auto") hdr_mode = int(hexen_hdr::HdrMode::Auto);
                else if (hm == "on" || hm == "1" || hm == "true" || hm == "hdr") hdr_mode = int(hexen_hdr::HdrMode::On);
                else if (hm == "off" || hm == "0" || hm == "false" || hm == "sdr") hdr_mode = int(hexen_hdr::HdrMode::Off);
                else throw std::runtime_error("Invalid --hdr (use auto, on, or off)");
                has_hdr_arg = true;
            }
            else if (arg == L"--hdr-white-nits") {
                const float n = std::stof(need());
                if (n < 80.0f || n > 480.0f) throw std::runtime_error("--hdr-white-nits must be 80..480");
                hdr_white_nits_override = n;
            }
            else if (arg == L"--nr-tone") nr_tone = std::clamp(std::stof(need()), 0.50f, 1.35f);
            else if (arg == L"--nr-structure") nr_structure = std::clamp(std::stof(need()), 0.50f, 1.35f);
            else if (arg == L"--nr-style") nr_style = std::clamp(std::stof(need()), -0.08f, 0.08f);
            else if (arg == L"--hud-guard") { hud_guard = true; has_hud_arg = true; }
            else if (arg == L"--no-hud-guard") { hud_guard = false; has_hud_arg = true; }
            else if (arg == L"--benchmark-calibration") benchmark_calibration = true;
            else if (arg == L"--check-calibration") check_calibration = true;
            else if (arg == L"--auto-preset") { auto_preset = true; has_auto_arg = true; }
            else if (arg == L"--no-auto-preset") { auto_preset = false; has_auto_arg = true; }
            else if (arg == L"--xray") {
                const std::string xm = to_lower_ascii(utf8_from_wide(need()));
                if (xm == "off" || xm == "0") xray_mode = 0;
                else if (xm == "delta" || xm == "1") xray_mode = 1;
                else if (xm == "heatmap" || xm == "heat" || xm == "2") xray_mode = 2;
                else throw std::runtime_error("Invalid --xray (use off, delta, or heatmap)");
            }
            else if (arg == L"--snapshot-dir") snapshot_dir = need();
            else if (arg == L"--no-prefs") use_prefs = false;
            else if (arg == L"--split") {
                const std::string sm = to_lower_ascii(utf8_from_wide(need()));
                if (sm == "off" || sm == "0") split_mode = 0;
                else if (sm == "50" || sm == "1") split_mode = 1;
                else if (sm == "25" || sm == "2") split_mode = 2;
                else if (sm == "75" || sm == "3") split_mode = 3;
                else if (sm == "cursor" || sm == "4") split_mode = 4;
                else if (sm == "loupe" || sm == "5") split_mode = 5;
                else throw std::runtime_error("Invalid --split (use off, 50, 25, 75, cursor, or loupe)");
                has_split_arg = true;
            }
            else if (arg == L"--preset") init_preset = utf8_from_wide(need());
            else if (arg == L"--strength") { strength_pct = std::clamp(std::stoi(need()), 10, 100); has_strength_arg = true; }
            else if (arg == L"--boost") { boost = std::clamp(std::stof(need()), 0.25f, 3.0f); has_boost_arg = true; }
            else if (arg == L"--temporal") temporal = std::clamp(std::stof(need()), 0.0f, 0.85f);
            else if (arg == L"--passes") passes = std::clamp(std::stoi(need()), 1, 4);
            else if (arg == L"--threads") { threads = std::clamp(std::stoi(need()), 2, 16); explicit_threads = true; }
            else if (arg == L"--diag-report") {
                diag_report_only = true;
                if (i + 1 < argc && argv[i + 1][0] != L'-') diag_report_out = need();
            }
            else if (arg == L"--self-test") {
                selftest = true;
                if (i + 1 < argc && argv[i + 1][0] != L'-') selftest_out = need();
            } else if (arg == L"--verify-sync-async") {
                verify_sync_async = true;
                if (i + 1 < argc && argv[i + 1][0] != L'-') verify_out = need();
            } else if (arg == L"--verify-frame-bgra") {
                verify_frame_bgra = need();
            } else if (arg == L"--audit-power") {
                audit_power = true;
                if (i + 1 < argc && argv[i + 1][0] != L'-') audit_power_out = need();
            } else if (arg == L"--probe-c1-mechanisms") {
                probe_c1 = true;
                if (i + 1 < argc && argv[i + 1][0] != L'-') probe_c1_out = need();
            } else if (arg == L"--verify-geometry") {
                verify_geometry = true;
                if (i + 1 < argc && argv[i + 1][0] != L'-') verify_geom_out = need();
            } else if (arg == L"--verify-async-zerocopy") {
                verify_zerocopy = true;
                if (i + 1 < argc && argv[i + 1][0] != L'-') verify_zerocopy_out = need();
            } else if (arg == L"--render-batch") {
                render_batch_spec = need();
            } else if (arg == L"--bench-sustained-replay" || arg == L"--bench-frames-list") {
                bench_replay_list = need();
            } else if (arg == L"--verify-energy-candidates") {
                verify_energy_mode = utf8_from_wide(need());
                if (i + 1 < argc && argv[i + 1][0] != L'-') verify_energy_out = need();
            } else if (arg == L"--test-overlay-features") {
                test_overlay_features = true;
                if (i + 1 < argc && argv[i + 1][0] != L'-') test_overlay_features_out = need();
            } else {
                throw std::runtime_error("Unknown argument");
            }
        }

        // Standalone returns before the normal player runtime selection.
        // Only an explicit V81 motion request needs the matching SDK DSP.
#ifdef HEXEN_NEU_TRIAL
        if(!neu_trial.empty()) {
            if(!frame_gen_only || !motion_bundle.empty() || !hexagon_dir.empty() ||
               (render_batch_spec.empty() && (!explicit_hwnd || !target_hwnd || session_seconds<1 ||
                                              session_log_path.empty())))
                throw std::runtime_error("NeuFlow requires a timed standalone window trial or generated replay");
            select_player_runtime(false);
            return hexen::midpoint::with_neu(neu_trial.c_str(),[&](auto& engine) {
                int rc=!render_batch_spec.empty() ? standalone_frames::replay(render_batch_spec,{}) :
                    standalone_frames::run(target_hwnd,nullptr,hdr_mode,session_seconds,session_log_path,true,{});
                auto path=!render_batch_spec.empty() ?
                    fs::path(read_json(render_batch_spec).at("report_json").get<std::string>()) : session_log_path;
                if(rc) return rc;
                auto report=read_json(path);
                // The fixed trial makes 23 feedforward calls and eight
                // recurrent updates per completed field.
                report["npu_calls"]=31*engine.calls;
                report["neu_trial"]={{"calls",engine.calls},{"htp_ms",engine.htp_ms},{"corr_ms",engine.corr_ms},
                                     {"field_ms",engine.host_ms},{"tiles",engine.accepted.load()}};
                std::ofstream stream(path);
                stream<<report.dump(2);
                return stream ? 0 : 1;
            });
        }
#endif
        if(!motion_bundle.empty()) select_player_runtime(false);
        if (frame_gen_only && !render_batch_spec.empty())
            return standalone_frames::replay(render_batch_spec,motion_bundle);
        if (frame_gen_only) {
            if ((explicit_hwnd && !target_hwnd) || (explicit_title && title_match.empty()) ||
                (monitor_mode && (monitor_index<0 || monitor_index>=GetSystemMetrics(SM_CMONITORS))))
                throw std::runtime_error("Invalid standalone window or monitor");
            if (capture_backend==CaptureBackend::Dxgi || sync_frame_gen || !hexagon_dir.empty() ||
                int(active_mode)+int(monitor_mode)+int(explicit_hwnd)+int(explicit_title)>1)
                throw std::runtime_error("Standalone mode uses WGC with one target and no model configuration");
            if (active_mode) { Sleep(2500); target_hwnd=GetForegroundWindow(); }
            if (!title_match.empty() && !target_hwnd)
                target_hwnd=find_window_by_title_substr(to_lower_ascii(title_match),nullptr);
            const bool whole=monitor_mode || (!active_mode && title_match.empty() && !target_hwnd);
            return standalone_frames::run(target_hwnd,whole?get_monitor_by_index(monitor_index):nullptr,
                                          hdr_mode,session_seconds,session_log_path,start_on,motion_bundle);
        }
        if (diag_report_only) {
            qnn_dep_check::DiagnosticContext dctx;
            dctx.stage = "cli_diag";
            if (!hexagon_dir.empty()) {
                dctx.bundle_name = hexagon_dir.filename().string();
                if (fs::exists(hexagon_dir / "unified_manifest.json")) {
                    try {
                        const Json um = read_json(hexagon_dir / "unified_manifest.json");
                        dctx.bundle_preset = um.value("preset", std::string(""));
                        dctx.bundle_arch = um.value("target_htp_arch", std::string(""));
                    } catch (...) {}
                }
            }
            const std::string card = qnn_dep_check::write_community_diagnostic_files(
                tray_root(), dctx, nullptr, diag_report_out);
            std::cout << card;
            return 0;
        }
        for(const auto& c:neural::startup) c.validate();
        if (tray_mode && hexagon_dir.empty()) {
            if (argc == 1) FreeConsole();
            hexagon_dir = tray_default_bundle();
            if (hexagon_dir.empty()) {
                hexagon_dir=tray_first_run(frame_gen_only);
                if (frame_gen_only) return standalone_frames::switch_player(true);
                if (hexagon_dir.empty()) return 0;
            }
            if (!explicit_threads) {
                threads = std::clamp(int(std::thread::hardware_concurrency()) / 2, 2, 6);
            }
        }
        if (hexagon_dir.empty()) {
            throw std::runtime_error("Required: --config <hexagon_worker_dir>");
        }
        if (explicit_deadline && deadline_hz) {
            if (has_sync_arg && !sync_mode)
                throw std::runtime_error("--npu-deadline-hz requires sync mode");
            sync_mode = has_sync_arg = true;
        }
        if (check_calibration) {
            // Exercise the actual profile lookup, grid selection and manual restore
            // without capture, preference writes or presentation.
            OverlayState probe;
            probe.use_prefs=use_prefs;
            probe.auto_preset=true;
            probe.sync_mode=sync_mode;
            probe.native_mode=native_mode;
            probe.local_motion=local_motion;
            probe.temporal_reprojection=temporal_reprojection;
            probe.boost=boost;
            probe.temporal=temporal;
            probe.strength_pct=strength_pct;
            probe.passes=passes;
            probe.deadline_hz=deadline_hz;
            probe.max_npu_hz=max_npu_hz;
            probe.hud_guard=hud_guard;
            probe.pair_policy=pair_policy;
            auto worker=std::make_unique<WorkerModel>(hexagon_dir,probe,2880,1800);
            const auto& presets=worker->hex.unified_presets;
            const auto it=std::find_if(presets.begin(),presets.end(),[&](const auto& p){return p.id==init_preset;});
            if (it==presets.end()) throw std::runtime_error("Supply a valid --preset for the calibration check");
            probe.active_preset_idx=int(it-presets.begin());
            worker->select_calibration(probe,2880,1800,threads);
            const int idx=probe.live_preset();
            const auto focus=probe.live_focus();
            worker->engine.set_foveation(idx,sync_mode,passes,focus);
            const bool matched=probe.calibrated_idx.load()>=0 && focus.enabled==(worker->engine.foveated_preset>=0);
            probe.auto_preset=false;
            worker->select_calibration(probe,2880,1800,threads);
            const bool restored=probe.live_preset()==int(it-presets.begin()) && !probe.live_focus().enabled;
            std::cout<<Json{{"matched",matched},{"restored",restored},{"preset",presets[idx].id},
                            {"focus",overlay_extras::foveation_json(focus)},{"work",worker->engine.working_label}}.dump()<<std::endl;
            return matched && restored ? 0 : 2;
        }
        if (test_overlay_features) {
            return run_test_overlay_features(hexagon_dir, bench_replay_list, verify_frame_bgra,
                                             test_overlay_features_out, threads);
        }
        if (!verify_energy_mode.empty()) {
            return run_verify_energy_candidates(hexagon_dir, verify_energy_mode, verify_energy_out,
                                                bench_replay_list, verify_frame_bgra, threads,
                                                rpc_polling_us, temporal_sigmoid_skip,
                                                reuse_published_history, park_bypass,
                                                rpc_polling_pass2_us, rpc_control_latency_us, npu_wakeup_prio,
                                                relax_idle_power, fast_host_pipeline, fast_npu_lift,
                                                init_preset, !explicit_polling && rpc_polling_pass2_us < 0,
                                                explicit_deadline && deadline_hz > 0);
        }
        if (probe_c1) {
            return run_probe_c1_mechanisms(hexagon_dir, probe_c1_out, threads);
        }
        if (audit_power) {
            return run_audit_power(hexagon_dir, audit_power_out, threads, rpc_polling_us, rpc_control_latency_us);
        }
        if (verify_geometry) {
            return run_verify_geometry(hexagon_dir, verify_geom_out, verify_frame_bgra, threads);
        }
        if (verify_zerocopy) {
            return run_verify_async_zerocopy(hexagon_dir, verify_zerocopy_out, verify_frame_bgra, threads);
        }
        if (!render_batch_spec.empty()) {
            return run_render_batch(hexagon_dir, render_batch_spec, threads,motion_bundle);
        }
        if (replay_pan_recovery!=pan::Mode::Off && (bench_replay_list.empty() || !local_motion || sync_mode))
            throw std::runtime_error("--replay-pan-recovery requires Async Local motion replay");
        if (!bench_replay_list.empty()) {
            const int secs = (session_seconds > 0) ? session_seconds : 60;
            return run_bench_sustained_replay(hexagon_dir, bench_replay_list, session_log_path,
                                              secs, threads, init_preset, boost, native_mode,
                                              !explicit_start || start_on, max_npu_hz, relax_idle_power, legacy_bridge,
                                              legacy_async_copy, rpc_polling_us, temporal_sigmoid_skip,
                                              reuse_published_history, park_bypass, no_synth_pan,
                                              replay_hz, warmup_seconds,
                                              rpc_polling_pass2_us, rpc_control_latency_us, npu_wakeup_prio,
                                              fast_host_pipeline, fast_npu_lift, !explicit_polling && rpc_polling_pass2_us < 0,
                                              sync_mode, deadline_hz, temporal_reprojection, temporal, local_motion, pair_policy, replay_focus, replay_reference, replay_pan_recovery, share_cpu, elastic_sync, force_elastic_sync,
                                              surface_lock, white_point_mode, white_point_pct, pass1_slipstream, nr_tone, nr_structure, nr_style);
        }
        if (verify_sync_async) {
            return run_verify_sync_async(hexagon_dir, verify_out, verify_frame_bgra, threads);
        }
        if (selftest) {
            return run_self_test(hexagon_dir, selftest_out, threads, passes, sync_mode, deadline_hz,
                                 temporal_reprojection, local_motion, early_refresh,wgc_policy<0 ? 1 : wgc_policy,session_log_path,
                                 hdr_mode, hdr_white_nits_override);
        }

        if (!monitor_mode && !target_hwnd && !active_mode && title_match.empty()) {
            monitor_mode = true;
        }
        if (active_mode && !target_hwnd) {
            std::fprintf(stderr, "[overlay] Focus your target game/app within 2.5 seconds (or press Ctrl+Alt+F6 anytime)...\n");
            std::fflush(stderr);
            Sleep(2500);
            target_hwnd = GetForegroundWindow();
        }
        if (!monitor_mode && !target_hwnd && !title_match.empty()) {
            target_hwnd = find_window_by_title_substr(to_lower_ascii(title_match), nullptr);
        }

        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = overlay_wnd_proc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"UniversalHexagonClickThroughOverlay";
        RegisterClassExW(&wc);

        OverlayState st;
        const bool interactive_tray=HexEnTray::interactive(tray_mode,run_seconds,session_seconds,!session_log_path.empty());
        if (interactive_tray && !st.tray.claim()) {
            std::fprintf(stderr, "[tray] existing instance requested\n");
            return 0;
        }
        if (interactive_tray) select_player_runtime(qnn_dep_check::detect_effective_host_htp_arch()==73u);
        st.deadline_override = explicit_deadline;
        st.sync_override = has_sync_arg;
        st.explicit_family = explicit_family;
        st.use_prefs = use_prefs;
        st.history_lab=neural_lab;
        if (benchmark_calibration && (use_prefs || !auto_preset || session_log_path.empty() || session_seconds<=0))
            throw std::runtime_error("Calibration benchmarking requires a timed session, Auto and --no-prefs");
        st.benchmark_calibration=benchmark_calibration;
        st.early_refresh=early_refresh;
        st.base_readback={readback_depth,present_queue,refresh_after_ms,readback_refresh,readback_budget,false};
        if (readback_trace && (readback_depth!=1 || session_log_path.empty() || sync_mode ||
                               readback_profile || capture_backend==CaptureBackend::Dxgi))
            throw std::runtime_error("--readback-trace requires Async WGC, --readback-depth 1 and --session-log without GPU profiling");
        st.readback_trace=readback_trace;
        st.refresh_window=refresh_window;
        st.gate_ms=gate_ms;
        st.gate_pressure=gate_pressure;
        st.gate_load=gate_load;
        st.gate_load_hold=gate_load_hold;
        st.gate_load_extend=gate_load_extend;
        if (gate_load_extend && (!gate_load || gate_load_hold))
            throw std::runtime_error("--gate-load-extend needs --gate-load without extended recovery");
        if (gate_load_hold && !gate_load) throw std::runtime_error("--gate-load-hold needs --gate-load");
        st.gate_after_present=gate_after_present;
        st.gate_backoff=gate_backoff;
        st.gate_guard=gate_guard;
        st.gate_rescue=gate_rescue;
        st.gate_hybrid=gate_hybrid;
        st.gate_probe=gate_probe;
        st.gate_release=gate_release;
        st.redraw_only=redraw_only;
        st.catchup_redraw=catchup_redraw;
        st.balance_tail=balance_tail;
        st.prefer_copy=prefer_copy;
        if ((completion_probe || split_present || power_redraw || copy_handoff || slot_probe || fresh_first || overlap_inference) &&
            (session_log_path.empty() || session_seconds<=0 || sync_mode || !service_budget ||
             readback_depth!=-1 || stall_override!=1 || capture_backend==CaptureBackend::Dxgi ||
             readback_trace || gate_ms>=0 || (power_redraw && !thermal_guard)))
            throw std::runtime_error("Queue experiments require timed Async WGC with auto depth and service budget");
        st.completion_probe=completion_probe;
        if ((capture_priority || yield_present) && (!split_present || (capture_priority && yield_present)))
            throw std::runtime_error("Select one GPU scheduling hint with --split-present");
        st.capture_priority=capture_priority;
        st.copy_handoff=copy_handoff;
        if (guard_handoff && !copy_handoff) throw std::runtime_error("--guard-handoff requires --copy-handoff");
        st.guard_handoff=guard_handoff;
        if (slot_redraw && (!copy_handoff || prefer_copy))
            throw std::runtime_error("--slot-redraw requires --copy-handoff without --prefer-copy");
        st.slot_redraw=slot_redraw;
        if (fresh_first && (slot_redraw || prefer_copy))
            throw std::runtime_error("Choose only one redraw admission policy");
        st.slot_probe=slot_probe;
        st.fresh_first=fresh_first;
        if (join_after_redraw && !fresh_first)
            throw std::runtime_error("--join-after-redraw requires --fresh-first");
        st.join_after_redraw=join_after_redraw;
        if (overlap_inference && (join_after_redraw || admission_budget!=2 || prefer_copy))
            throw std::runtime_error("--overlap-inference requires standard 2 ms overlap without a join or copy race");
        st.overlap_inference=overlap_inference;
        st.yield_present=yield_present;
        st.split_present=split_present;
        st.power_redraw=power_redraw;
        if (prefer_copy && (!service_budget || balance_tail))
            throw std::runtime_error("--prefer-copy needs --service-budget without --balance-tail");
        if ((balance_tail && !service_budget) || (service_budget && !cooldown_wake))
            throw std::runtime_error("Post-redraw benchmarks require --cooldown-wake and --service-budget");
        if (cooldown_wake && (admission_budget!=2 || catchup_redraw))
            throw std::runtime_error("--cooldown-wake needs standard redraws and 2 ms admission");
        if (catchup_redraw && admission_budget!=2) throw std::runtime_error("--catchup-redraw needs --admission-overlap-2");
        if (admission_budget && (session_log_path.empty() || stall_override!=1 || sync_mode ||
            present_queue!=2 || readback_depth!=-1 || gate_ms>=0 || redraw_only || refresh_window ||
            readback_trace || capture_backend==CaptureBackend::Dxgi))
            throw std::runtime_error("Admission overlap needs a logged two-slot Async WGC stall benchmark");
        if (redraw_only && (gate_ms>=0 || refresh_window || session_log_path.empty() ||
                            stall_override!=1 || sync_mode || readback_trace || capture_backend==CaptureBackend::Dxgi))
            throw std::runtime_error("--redraw-only needs a logged Async WGC stall benchmark without upload gates");
        if (gate_release && (!gate_rescue || gate_probe)) throw std::runtime_error("--gate-release needs unprobed --gate-rescue");
        if (gate_probe && !gate_rescue) throw std::runtime_error("--gate-probe needs --gate-rescue");
        st.audit_pan=audit_pan;
        const int policies=int(gate_guard)+int(gate_rescue)+int(gate_hybrid)+int(gate_load);
        if (gate_load && (readback_depth!=-1 || gate_after_present || refresh_window))
            throw std::runtime_error("--gate-load needs automatic readback and standard redraws");
        if (policies && !gate_backoff) throw std::runtime_error("Adaptive gate requires --gate-backoff");
        if (policies>1) throw std::runtime_error("Select only one adaptive gate policy");
        if (gate_hybrid && refresh_window) throw std::runtime_error("--gate-hybrid controls its own redraw window");
        if (gate_backoff && (!gate_pressure || gate_ms<=0))
            throw std::runtime_error("--gate-backoff needs --gate-pressure and a positive --capture-gate-ms");
        if ((gate_pressure || gate_after_present) && gate_ms<0) throw std::runtime_error("Specify --capture-gate-ms");
        if (gate_pressure && readback_depth>0)
            throw std::runtime_error("--gate-pressure requires adaptive readback depth");
        if (gate_ms>=0 && (session_log_path.empty() || stall_override!=1 || sync_mode ||
                           readback_trace || capture_backend==CaptureBackend::Dxgi))
            throw std::runtime_error("Capture gate requires a logged Async WGC stall benchmark without queue probes");
        if (refresh_window && (stall_override!=1 || session_log_path.empty()))
            throw std::runtime_error("--refresh-window requires --readback-stall and --session-log");
        st.readback_whole=readback_whole;
        st.readback_profile=readback_profile;
        st.prefs_path = fs::path("results") / "universal_hexagon_overlay" / "overlay_prefs.json";
        const hexen::FeatureProfile startup{qnn_dep_check::detect_effective_host_htp_arch()};
        int boost_idx = startup.initial_boost_index();
        if (!has_boost_arg) {
            boost = kBoostCycle[size_t(boost_idx)];
        } else {
            for (int bi = 0; bi < int(kBoostCycle.size()); ++bi) {
                if (std::fabs(boost - kBoostCycle[size_t(bi)]) < 0.05f) { boost_idx = bi; break; }
            }
        }
        int saved_folds = 0;
        std::string saved_family_id;
        if (use_prefs && fs::exists(st.prefs_path)) {
            try {
                const Json pj = read_json(st.prefs_path);
                // A secondary display may start left of or above the primary.
                // The panel clamps the saved position to the nearest work area.
                st.panel_pos_x.store(std::clamp(pj.value("panel_x", 24), -32768, 32767));
                st.panel_pos_y.store(std::clamp(pj.value("panel_y", 24), -32768, 32767));
                if (pj.contains("app_profiles") && pj["app_profiles"].is_object()) {
                    for (auto it = pj["app_profiles"].begin(); it != pj["app_profiles"].end(); ++it) {
                        if (it.value().is_object()) {
                            st.app_profiles[to_lower_ascii(it.key())] = overlay_extras::AppProfileEntry::from_json(it.value());
                        }
                    }
                }
                if (pj.value("prefs_version", 1) >= 2) {
                    if (!explicit_family) saved_family_id = pj.value("family_id", std::string(""));
                    if (!has_strength_arg) strength_pct = std::clamp(pj.value("strength_pct", strength_pct), 10, 100);
                    if (!has_boost_arg) {
                        boost_idx = std::clamp(pj.value("boost_idx", boost_idx), 0, int(kBoostCycle.size()) - 1);
                        boost = std::clamp(pj.value("boost", kBoostCycle[size_t(boost_idx)]), 0.25f, 3.0f);
                    }
                    if (!has_native_arg) native_mode = pj.value("native_mode", native_mode);
                    st.saved_sync=pj.value("sync_mode",false);
                    if (!has_sync_arg) sync_mode=st.saved_sync;
                    if (share_cpu < 0) share_cpu = pj.value("share_cpu", false) ? 1 : -1;
                    st.saved_wgc_policy = std::clamp(pj.value("wgc_interval_policy", 1), 0, 4);
                    st.saved_stall=pj.value("stall_refresh",true);
                    st.saved_deadline = overlay_extras::saved_deadline_hz(
                        pj.value("npu_deadline_hz", overlay_extras::default_deadline_hz));
                    if (!explicit_deadline) deadline_hz = st.saved_deadline;
                    if (!has_split_arg) split_mode = std::clamp(pj.value("split_mode", 0), 0, 5);
                    if (!has_mini_arg) mini_panel = pj.value("mini_panel", mini_panel);
                    st.compact_panel.store(pj.value("compact_panel", false));
                    saved_folds = pj.value("folded_strips", 0);
                    st.image.store(overlay_extras::read_image(pj));
                    st.foveation.store(overlay_extras::read_foveation(pj));
                    st.history = overlay_extras::HistoryPreferences::read(pj);
                    if (!has_hud_arg) hud_guard = pj.value("hud_guard", hud_guard);
                    if (!has_motion_arg) local_motion = pj.value("local_motion", local_motion);
                    if (!has_surface_lock_arg) surface_lock = std::clamp(pj.value("surface_lock", surface_lock), 0, 2);
                    if (!has_wp_arg) {
                        white_point_mode = std::clamp(pj.value("white_point_mode", white_point_mode), 0, 2);
                        white_point_pct = std::clamp(pj.value("white_point_pct", white_point_pct), 70, 150);
                    }
                    if (!has_hdr_arg && pj.contains("hdr_mode")) {
                        hdr_mode = overlay_extras::AppProfileEntry::parse_hdr_mode_json(pj);
                    }
                    if (!has_auto_arg) auto_preset = pj.value("auto_preset", auto_preset);
                    if (init_preset.empty()) init_preset = pj.value("preset_id", std::string(""));
                }
            } catch (...) {}
        }

        st.restore_history(st.history);
        // Timed measurements still exercise the effect unattended.
        if (!explicit_start && !tray_mode && !session_log_path.empty() && session_seconds>0) start_on=true;
        st.folded_strips.store(unified_panel::startup_folds(saved_folds, start_on));
        st.startup_bypass=!start_on;
        st.enabled.store(start_on);
        st.native_mode.store(hybrid && !has_native_arg ? true : native_mode);
        st.sync_mode.store(sync_mode);
        st.mini_panel.store(mini_panel);
        if (compact_panel) st.compact_panel.store(true);
        st.hud_guard.store(hud_guard);
        st.share_cpu.store(share_cpu>0);
        st.balance_compose = balance_compose;
        st.adaptive_share_cpu = share_cpu == 2;
        if (share_cpu == 0) st.auto_prism_share.store(false);
        st.thermal_guard.store(thermal_guard);
        st.partition_cut_abort.store(partition_cut_abort);
        st.include_lab_models = include_lab_models;
        st.show_all_presets = show_all_presets;
        st.settle_repeats=settle_repeats;
        st.local_motion.store(local_motion);
        st.surface_lock.store(std::clamp(surface_lock, 0, 2));
        st.white_point_mode.store(std::clamp(white_point_mode, 0, 2));
        st.white_point_pct.store(std::clamp(white_point_pct, 70, 150));
        st.live_wp_pct.store(white_point_mode == 2 ? std::clamp(white_point_pct, 70, 150) : 100);
        st.hdr_mode.store(std::clamp(hdr_mode, 0, 2));
        st.hdr_white_nits_override = hdr_white_nits_override;
        st.hdr_override_cli = has_hdr_arg;
        st.nr_tone = nr_tone;
        st.nr_structure = nr_structure;
        st.nr_style = nr_style;
        st.pair_policy = pair_policy;
        st.auto_preset.store(auto_preset);
        st.xray_mode.store(xray_mode);
        st.snapshot_dir = snapshot_dir;
        st.legacy_bridge.store(legacy_bridge);
        st.legacy_async_copy.store(legacy_async_copy);
        st.rpc_polling_us = rpc_polling_us;
        st.rpc_polling_pass2_us = rpc_polling_pass2_us;
        st.use_preset_polling = !explicit_polling && rpc_polling_pass2_us < 0;
        st.deadline_hz = deadline_hz;
        st.rpc_control_latency_us = rpc_control_latency_us;
        st.npu_wakeup_prio.store(npu_wakeup_prio);
        st.temporal_sigmoid_skip.store(temporal_sigmoid_skip);
        st.reuse_published_history.store(reuse_published_history);
        st.park_bypass.store(park_bypass);
        st.fast_host_pipeline.store(fast_host_pipeline);
        st.fast_npu_lift.store(fast_npu_lift);
        st.temporal_reprojection = temporal_reprojection;
        st.max_npu_hz.store(max_npu_hz);
        st.elastic_sync.store(elastic_sync);
        st.force_elastic_sync = force_elastic_sync;
        st.pass1_slipstream.store(pass1_slipstream);
        st.relax_idle_power.store(relax_idle_power);
        st.session_log_path = session_log_path;
        st.session_seconds = session_seconds;
        st.force_borderless.store(force_borderless);
        st.capture_mode.store(int(capture_backend));
        st.wgc_policy.store(wgc_policy<0 ? st.saved_wgc_policy : wgc_policy);
        // Preserve explicit benchmark controls and one-session overrides on save.
        const bool manual_readback=explicit_queue || explicit_depth || readback_refresh || readback_trace ||
            readback_whole || readback_profile || early_refresh;
        // Follow live Stall-aware Refresh changes. Explicit diagnostic configurations
        // retain their specified comparison policy, including the serial control.
        st.admission_budget=manual_readback ? admission_budget : -1;
        st.cooldown_wake=!manual_readback || cooldown_wake;
        st.service_budget=!manual_readback || service_budget;
        st.display_qos=display_qos_override>=0 ? (display_qos_override!=0) : false;
        st.motion_bundle=motion_bundle;
        st.effect_rate=effect_rate; st.predict_effect=predict_effect; st.sync_frame_gen=sync_frame_gen;
        st.output=hybrid ? (opaque_test?hexen::Output::LabOpaque:hexen::Output::LabPadded) :
            compatible?hexen::Output::Compatible:hexen::Output::Auto;
        st.hybrid_check=hybrid_check; st.regional_motion=regional;
        if ((hybrid_early || presentation_probe) && (session_log_path.empty() || session_seconds<=0 || sync_mode))
            throw std::runtime_error("Hybrid wake and presentation probes require a timed Async session log");
        st.hybrid_early=hybrid_early;
#ifdef HEXEN_SCANOUT_LAB
        st.scanout=scanout_test;
        if (scanout_test && (session_log_path.empty() || session_seconds<=0 || session_seconds>90 ||
                           use_prefs || sync_mode || (scanout_test && (presentation_probe || opaque_test)) || st.split_present ||
                           present_mailbox_override>0 || interactive_tray))
            throw std::runtime_error("Scanout requires a timed, no-prefs Hybrid benchmark");
#endif
        st.present_mailbox=present_mailbox_override>=0 ? (present_mailbox_override!=0) : false;
        if ((opaque_flush || opaque_immediate) &&
            (session_log_path.empty() || session_seconds<=0 || use_prefs || sync_mode || interactive_tray ||
             hybrid || compatible || st.split_present || present_mailbox_override>0 || (opaque_flush && opaque_immediate)))
            throw std::runtime_error("Opaque experiments require a timed, no-prefs Auto Async session");
        st.opaque_flush=opaque_flush;
        st.opaque_immediate=opaque_immediate;
        st.presentation_probe=presentation_probe;
        st.adaptive_stall=adaptive_stall_override>=0 ? (adaptive_stall_override!=0) : false;
        st.stall_requested.store(stall_override<0 ? (!manual_readback && st.saved_stall) : stall_override!=0);
        st.wgc_buffers=wgc_buffers;
        st.always_visible.store(always_visible);
        st.strength_pct.store(strength_pct);
        st.boost_idx.store(boost_idx);
        st.boost.store(boost);
        st.split_mode.store(split_mode);
        st.temporal.store(temporal);
        st.passes.store(passes);
        st.monitor_mode.store(monitor_mode);
        st.title_match_lower = to_lower_ascii(title_match);
        st.init_preset_id = init_preset;
        st.show_panel.store(show_menu);
        st.model_title = hexagon_dir.filename().string();

        // Auto-discover clean primary model families (Preset B, Preset A, 4K Ref; pass --all-models for lab builds)
        int init_fam_idx = 0;
        discover_model_families(hexagon_dir, st.families, init_fam_idx, include_lab_models);
        if (!saved_family_id.empty()) {
            for (int fi = 0; fi < int(st.families.size()); ++fi) {
                if (st.families[size_t(fi)].id == saved_family_id) {
                    if (st.families[size_t(fi)].dir != hexagon_dir) {
                        hexagon_dir = st.families[size_t(fi)].dir;
                        st.model_title = hexagon_dir.filename().string();
                    }
                    init_fam_idx = fi;
                    break;
                }
            }
        }
        st.num_families.store(int(st.families.size()), std::memory_order_release);
        st.active_family_idx.store(init_fam_idx, std::memory_order_release);

        // Preload unified_manifest.json on the UI thread (<1 ms) so the curated 1x+2x ladder UI is ready immediately!
        int sel_idx = 0;
        load_presets_metadata(hexagon_dir, init_preset, st.presets, sel_idx, st.panel_header_title, st.model_title, show_all_presets);
        st.num_presets.store(int(st.presets.size()), std::memory_order_release);
        st.active_preset_idx.store(sel_idx, std::memory_order_release);
        if (monitor_mode) {
            st.target_monitor = get_monitor_by_index(monitor_index);
        } else {
            st.target_hwnd = target_hwnd;
        }

        const DWORD ex_style = WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOPMOST | WS_EX_TRANSPARENT | WS_EX_LAYERED | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW;
        HWND ov_hwnd = CreateWindowExW(
            ex_style, wc.lpszClassName, L"HexEn Neural Visual Enhancer Overlay", WS_POPUP,
            0, 0, 640, 360, nullptr, nullptr, wc.hInstance, &st);
        if (!ov_hwnd) throw std::runtime_error("CreateWindowExW failed");
        SetLayeredWindowAttributes(ov_hwnd, 0, 255, LWA_ALPHA);
        SetWindowDisplayAffinity(ov_hwnd, WDA_EXCLUDEFROMCAPTURE);
        st.overlay_hwnd = ov_hwnd;

        // Interactive Real-Time 1x+2x Control Panel (Insert / Ctrl+Alt+M to show/hide; WDA_EXCLUDEFROMCAPTURE!)
        unified_panel::OverlayControlPanel control_panel;
        {
            std::vector<unified_panel::ModelFamilyTab> fam_tabs;
            fam_tabs.reserve(st.families.size());
            for (const auto& f : st.families) {
                fam_tabs.push_back({f.id, f.short_label});
            }

            unified_panel::PanelHooks hooks;
            st.lens_feed.changed=[ov_hwnd] { PostMessageW(ov_hwnd,WM_OVERLAY_APPLY_STATE,0,0); };
            hooks.lens_feed=&st.lens_feed;
            hooks.folded_strips=st.folded_strips.load();
            hooks.save_folds=[&st](int flags) {
                st.folded_strips.store(flags);
                save_overlay_prefs(st);
            };
            hooks.get_enabled = [&st]() { return st.enabled.load(std::memory_order_relaxed); };
            hooks.set_enabled = [&st](bool v) {
                st.startup_bypass=false;
                st.enabled.store(v, std::memory_order_release);
                st.tray.refresh();
                sync_overlay_window(st);
                st.notify_worker();
                log_status(st, v ? "Enabled (UI)" : "Full-screen effect off (UI)");
            };
            hooks.get_sync = [&st]() { return st.sync_mode.load(std::memory_order_relaxed); };
            hooks.get_deadline = [&st]() { return st.deadline_hz.load(std::memory_order_relaxed); };
            hooks.set_deadline = [&st](int hz) {
                st.deadline_override = false;
                st.saved_deadline = hz;
                st.deadline_hz.store(hz, std::memory_order_release);
                st.deadline_state.store(overlay_extras::DeadlineState::Burst, std::memory_order_relaxed);
                save_overlay_prefs(st);
                st.set_toast(hz ? "NPU deadline " + std::to_string(hz) + " Hz" +
                                   (st.sync_mode.load() ? "" : " (requires Sync)")
                                : "NPU deadline off");
                st.notify_worker();
            };
            hooks.set_sync = [&st](bool v) {
                st.select_sync(v);
                save_overlay_prefs(st);
                st.set_toast(v ? "Sync Mode: ON (0-Lag / Still Images)" : "Sync Mode: OFF (Async Fast)");
                st.notify_worker();
                log_status(st, v ? "Switched to SYNC 0-lag (UI)" : "Switched to ASYNC fast (UI)");
            };
            hooks.get_native = [&st]() { return st.native_mode.load(std::memory_order_relaxed); };
            hooks.set_native = [&st](bool v) {
                st.native_mode.store(v, std::memory_order_release);
                save_overlay_prefs(st);
                log_status(st, v ? "Switched to RGB-JBU (UI)" : "Switched to Fast Bilin (UI)");
            };
            hooks.get_strength = [&st]() { return st.strength_pct.load(std::memory_order_relaxed); };
            hooks.set_strength = [&st](int v) {
                st.strength_pct.store(std::clamp(v, 10, 100), std::memory_order_release);
                save_overlay_prefs(st);
                log_status(st, "Strength updated (UI)");
            };
            hooks.get_boost = [&st]() { return st.boost.load(std::memory_order_relaxed); };
            hooks.cycle_boost = [&st]() {
                int idx = (st.boost_idx.load() + 1) % int(kBoostCycle.size());
                st.boost_idx.store(idx);
                st.boost.store(kBoostCycle[size_t(idx)]);
                save_overlay_prefs(st);
                log_status(st, "Cycled boost (UI)");
            };
            hooks.get_split = [&st]() { return st.split_mode.load(std::memory_order_relaxed); };
            hooks.cycle_split = [&st]() {
                int nxt = (st.split_mode.load(std::memory_order_relaxed) + 1) % 6;
                st.split_mode.store(nxt, std::memory_order_release);
                save_overlay_prefs(st);
                log_status(st, "Cycled Split / Cursor Wipe / Loupe (UI)");
            };
            hooks.set_compact = [&st](bool v) {
                st.compact_panel.store(v);
                save_overlay_prefs(st);
            };
            hooks.get_image = [&st] { return st.image.load(); };
            hooks.get_foveation = [&st] { return st.live_focus(); };
            hooks.set_foveation = [&st](foveated::Settings s) {
                s.normalize();
                if (st.calibrated_idx.load()>=0) {
                    if (!s.same_geometry(st.live_focus())) st.auto_preset.store(false);
                    else {
                        auto manual=st.foveation.load();
                        manual.preview=s.preview;
                        manual.outline=s.outline;
                        s=manual;
                    }
                }
                st.foveation.store(s);
            };
            hooks.calibrated = [&st] { return st.calibrated_idx.load()>=0; };
            hooks.set_image = [&st](overlay_extras::ImageTuning t) { st.image.store(t); };
            hooks.preview_strength = [&st](int strength) { st.strength_pct.store(strength); };
            hooks.save_settings = [&st] { save_overlay_prefs(st); };
            hooks.capture = [&st](HexEnTray::Action a) { capture_action(st,a); };
            hooks.set_wgc_policy = [&st](int policy) {
                st.saved_wgc_policy=policy;
                st.wgc_policy.store(policy);
                save_overlay_prefs(st);
            };
            hooks.get_stall=[&st] { return st.stall_requested.load(); };
            hooks.output=[&st] { return st.output.load(); };
            hooks.active_output=[&st] {
                if (!st.enabled || !st.should_capture || !st.dcomp_ready)
                    return std::string("Waiting for picture");
                std::string active=st.detected_htp_arch.load()==73?"X  ":"X2  ";
                active+=hexen::active_output(st.hybrid_active,st.opaque_active);
                if (st.sync_mode && st.sync_frame_gen) active+="   Frame gen";
                else if (!st.sync_mode && st.effect_rate.load()!=hexen::Rate::Full) {
                    const int interval=st.live_interval.load();
                    active+=interval>1 ? "   1/"+std::to_string(interval) : "   Full";
                }
                if(!st.motion_bundle.empty() && st.allow_sparse_motion && st.refine_tiles &&
                   (st.sync_mode ? st.sync_frame_gen.load() : st.active_rate()==hexen::Rate::AdaptiveHalf)) active+="   Tiles";
                return active;
            };
            hooks.gpu_active=[&st] { return st.hybrid_active.load(); };
            hooks.sync_frame_gen=[&st] { return st.sync_frame_gen.load(); };
            hooks.can_refine=[&st] {
                return !st.motion_bundle.empty() && st.allow_sparse_motion.load() &&
                    (st.sync_mode || (st.active_rate()!=hexen::Rate::Full && !st.live_focus().enabled));
            };
            hooks.refine_tiles=[&st] { return st.refine_tiles.load(); };
            hooks.toggle_tiles=[&st] {
                if(!st.allow_sparse_motion || st.motion_bundle.empty()) return;
                st.refine_tiles=!st.refine_tiles.load();
                st.notify_worker();
            };
            hooks.can_hdr=[&st] { return st.have_hdr_texture.load(); };
            hooks.can_frame_gen=[&st] { return st.allow_sync_midpoints.load(); };
            hooks.can_auto_output=[&st] { return st.allow_auto_output.load(); };
            hooks.toggle_frame_gen=[&st] {
                if(!st.allow_sync_midpoints) return;
                st.sync_frame_gen=!st.sync_frame_gen.load();
                st.invalidate_capture();
                st.set_toast(st.sync_frame_gen?"Sync frame generation • extra latency":"Sync frame generation off");
            };
            hooks.effect_rate=[&st] { return st.effect_rate.load(); };
            hooks.predict_effect=[&st] { return st.predict_effect.load(); };
            hooks.toggle_prediction=[&st] {
                st.predict_effect=!st.predict_effect.load();
                st.notify_worker();
            };
            hooks.cycle_rate=[&st] {
                st.effect_rate=hexen::next_rate(st.effect_rate.load());
                st.notify_worker();
            };
            hooks.toggle_output=[&st] {
                if(!st.allow_auto_output) return;
                st.output=hexen::next_output(st.output.load());
                st.invalidate_capture();
                st.set_toast(st.output.load()==hexen::Output::Auto?"Automatic output":"Compatible CPU output");
            };
            hooks.set_stall=[&st](bool on) {
                st.saved_stall=on;
                st.stall_requested.store(on);
                st.notify_worker();
                save_overlay_prefs(st);
            };
            hooks.get_mini = [&st]() { return st.mini_panel.load(std::memory_order_relaxed); };
            hooks.set_mini = [&st](bool v) {
                st.mini_panel.store(v, std::memory_order_release);
                save_overlay_prefs(st);
                log_status(st, v ? "Collapsed to Corner Mini-Pill (UI)" : "Expanded Control Panel (UI)");
            };
            hooks.get_auto_preset = [&st]() { return st.auto_preset.load(std::memory_order_relaxed); };
            hooks.set_auto_preset = [&st](bool v) {
                st.auto_preset.store(v, std::memory_order_release);
                save_overlay_prefs(st);
                st.set_toast(v ? "Auto-Cadence Governor: ON" : "Auto-Cadence Governor: OFF");
                log_status(st, v ? "Auto-Cadence Governor ON (UI)" : "Auto-Cadence Governor OFF (UI)");
            };
            hooks.get_share_cpu = [&st]() { return st.share_cpu.load(); };
            hooks.set_share_cpu = [&st](bool v) {
                st.share_cpu.store(v);
                save_overlay_prefs(st);
                st.notify_worker();
                st.set_toast(v ? "Sharing CPU time with games" : "Standard CPU scheduling");
            };
            hooks.get_local_motion = [&st]() { return st.local_motion.load(std::memory_order_relaxed); };
            hooks.set_local_motion = [&st](bool v) {
                st.local_motion.store(v, std::memory_order_release);
                save_overlay_prefs(st);
                st.notify_worker();
                st.set_toast(!v ? "Local motion off" : st.sync_mode.load()
                    ? "Local motion enabled for Async. Uncheck Sync to use it." : "Local motion on");
            };
            hooks.get_hud_guard = [&st]() { return st.hud_guard.load(std::memory_order_relaxed); };
            hooks.set_hud_guard = [&st](bool v) {
                st.hud_guard.store(v, std::memory_order_release);
                save_overlay_prefs(st);
                st.set_toast(v ? "HUD Text Guard: ON" : "HUD Text Guard: OFF");
                log_status(st, v ? "HUD Text Guard ON (UI)" : "HUD Text Guard OFF (UI)");
            };
            hooks.get_surface_lock = [&st]() { return st.surface_lock.load(std::memory_order_relaxed); };
            hooks.cycle_surface_lock = [&st]() {
                const int nxt = (st.surface_lock.load(std::memory_order_relaxed) + 1) % 3;
                st.surface_lock.store(nxt, std::memory_order_release);
                save_overlay_prefs(st);
                st.notify_worker();
                static constexpr const char* kSlToast[3] = {
                    "Surface Lock: OFF",
                    "Surface Lock: Balanced (Chroma + Edge)",
                    "Surface Lock: Strict (RGB-JBU Edge Snap)",
                };
                st.set_toast(kSlToast[nxt]);
                log_status(st, kSlToast[nxt]);
            };
            hooks.get_white_point = [&st]() -> std::pair<int,int> {
                return {st.white_point_mode.load(std::memory_order_relaxed),
                        st.white_point_pct.load(std::memory_order_relaxed)};
            };
            hooks.cycle_white_point = [&st]() {
                const int nxt = (st.white_point_mode.load(std::memory_order_relaxed) + 1) % 3;
                st.white_point_mode.store(nxt, std::memory_order_release);
                if (nxt == 0) st.live_wp_pct.store(100, std::memory_order_relaxed);
                else if (nxt == 2) st.live_wp_pct.store(st.white_point_pct.load(std::memory_order_relaxed), std::memory_order_relaxed);
                save_overlay_prefs(st);
                st.notify_worker();
                if (nxt == 0) st.set_toast("White Point: OFF (100% SDR)");
                else if (nxt == 1) st.set_toast("White Point: Auto Exposure Anchor");
                else st.set_toast("White Point: Manual " + std::to_string(st.white_point_pct.load(std::memory_order_relaxed)) + "%");
            };
            hooks.set_white_point_pct = [&st](int pct) {
                const int clamped = std::clamp(pct, 75, 135);
                st.white_point_pct.store(clamped, std::memory_order_release);
                st.white_point_mode.store(2, std::memory_order_release);
                st.live_wp_pct.store(clamped, std::memory_order_relaxed);
                st.notify_worker();
            };
            hooks.get_hdr_mode = [&st]() { return st.hdr_mode.load(std::memory_order_relaxed); };
            hooks.cycle_hdr_mode = [&st]() {
                const int nxt = (st.hdr_mode.load(std::memory_order_relaxed) + 1) % 3;
                st.hdr_mode.store(nxt, std::memory_order_release);
                refresh_os_hdr_state(st, st.tracked_display, true);
                save_overlay_prefs(st);
                st.notify_worker();
                st.set_toast(hdr_mode_toast_text(st));
                log_status(st, "Cycled HDR Mode (UI)");
            };
            hooks.reset_image_extras = [&st]() {
                st.white_point_mode.store(0, std::memory_order_release);
                st.white_point_pct.store(100, std::memory_order_release);
                st.live_wp_pct.store(100, std::memory_order_relaxed);
                st.surface_lock.store(1, std::memory_order_release);
                st.notify_worker();
            };
            hooks.get_xray = [&st]() { return st.xray_mode.load(std::memory_order_relaxed); };
            hooks.cycle_xray = [&st]() {
                const int nx = (st.xray_mode.load(std::memory_order_relaxed) + 1) % 3;
                st.xray_mode.store(nx, std::memory_order_release);
                static constexpr const char* kXToast[3] = {"X-Ray View: OFF", "X-Ray: 4x Relighting Delta", "X-Ray: AO Cyan / Bounce Heatmap"};
                st.set_toast(kXToast[nx]);
                log_status(st, "Cycled Neural X-Ray View (UI)");
            };
            hooks.trigger_snapshot = [&st]() {
                st.snapshot_requested.store(true, std::memory_order_release);
                st.notify_worker();
                st.set_toast("Capturing Before / After / Split PNG...");
            };
            hooks.toggle_pin_app = [&st]() {
                toggle_pin_current_app(st);
            };
            hooks.on_visible_tick = [&st, last_poll = 0.0]() mutable {
                const double tick = now_ms();
                if (last_poll > 0 && tick - last_poll < 950) return;
                last_poll = tick;
                st.sample_live_power(tick);
            };
            hooks.history_lab=neural_lab;
            hooks.history_map=[&st]() {
                const int family=st.neural_family.load();
                if(family<0) return std::vector<float>{};
                return neural::monitors[family].read(neural::command[family].load());
            };
            hooks.get_history=[&st]() -> std::pair<int,int> {
                const int family=st.neural_family.load();
                if(family<0 || st.family_switching.load() || (!st.sync_mode.load() && (st.legacy_async_copy.load() ||
                    st.legacy_bridge.load() || !st.fast_npu_lift.load()))) return {-1,0};
                const auto s=neural::settings(family,neural::command[family].load());
                return {s.variant,int(std::lround(100*s.strength))};
            };
            hooks.set_history=[&st](int variant,int percent) {
                const int family=st.neural_family.load();
                if(family<0 || st.family_switching.load()) return;
                neural::change(family,variant,percent);
                st.notify_worker();
                if(!st.history_lab) {
                    st.history.family[family]={variant==4,percent};
                    save_overlay_prefs(st);
                }
            };
            hooks.get_family = [&st]() { return st.active_family_idx.load(std::memory_order_relaxed); };
            hooks.set_family = [&st](int idx) {
                const int nf = st.num_families.load(std::memory_order_acquire);
                if (nf > 1 && idx >= 0 && idx < nf && idx != st.active_family_idx.load(std::memory_order_relaxed)) {
                    st.active_family_idx.store(idx, std::memory_order_release);
                    st.notify_worker();
                    log_status(st, "Switching Model Family (UI)");
                }
            };
            hooks.get_preset = [&st]() { return st.live_preset(); };
            hooks.set_preset = [&st](int idx) {
                const int npr = st.num_presets.load(std::memory_order_acquire);
                if (npr > 0 && idx >= 0 && idx < npr) {
                    st.active_preset_idx.store(idx, std::memory_order_release);
                    if (st.auto_preset.exchange(false, std::memory_order_release)) {
                        st.set_toast("Manual preset (Auto OFF)");
                    }
                    save_overlay_prefs(st);
                    st.notify_worker();
                    log_status(st, "Live preset switched (UI)");
                }
            };
            hooks.on_move = [&st](int x, int y) {
                st.panel_pos_x.store(x, std::memory_order_relaxed);
                st.panel_pos_y.store(y, std::memory_order_relaxed);
                save_overlay_prefs(st);
            };
            hooks.on_hide = [&st]() { st.show_panel.store(false, std::memory_order_relaxed); };
            hooks.get_telemetry = [&st]() {
                unified_panel::PanelTelemetry t;
                t.fps = st.live_fps.load(std::memory_order_relaxed);
                t.fresh_hz=st.live_fresh_hz.load(std::memory_order_relaxed);
                t.suppressed_pct=st.live_suppressed_pct.load(std::memory_order_relaxed);
                t.npu_ms = st.live_npu_ms.load(std::memory_order_relaxed);
                t.npu_hz = st.live_npu_hz.load(std::memory_order_relaxed);
                t.deadline_state = st.deadline_state.load(std::memory_order_relaxed);
                t.total_ms = st.live_total_ms.load(std::memory_order_relaxed);
                t.hwinfo_sources = st.live_hwinfo_sources.load(std::memory_order_relaxed);
                t.npu_watts = st.live_npu_watts.load(std::memory_order_relaxed);
                t.soc_watts = st.live_soc_watts.load(std::memory_order_relaxed);
                t.ac = st.live_ac.load(std::memory_order_relaxed);
                t.battery = st.live_battery.load(std::memory_order_relaxed);
                t.is_dxgi = st.live_is_dxgi.load(std::memory_order_relaxed);
                t.zero_copy_ion = st.live_zero_copy_ion.load(std::memory_order_relaxed);
                t.family_switching = st.family_switching.load(std::memory_order_relaxed);
                t.capture_denied = st.capture_denied.load(std::memory_order_relaxed);
                t.capture_status = st.capture_status();
                t.capture_detail = st.capture_status(true);
                t.capture_mode = st.capture_mode.load();
                t.wgc_policy=st.wgc_policy.load();
                const auto ticks=st.wgc_interval.load();
                if (ticks>=0) t.capture_detail+="   "+std::to_string(ticks/10000)+" ms min";
                t.shortcut_failures = st.shortcut_failures.load();
                {
                    std::lock_guard<std::mutex> g(st.sample_lock);
                    t.capture_error = st.last_attach_error;
                    t.capture_target = st.capture_display;
                }
                double gop = st.fallback_gop.load(std::memory_order_relaxed);
                {
                    std::lock_guard<std::mutex> g(st.lock);
                    t.model_title = st.model_title;
                    t.header_title = st.panel_header_title;
                    t.current_app_exe = st.current_app_exe;
                    t.capture_target += st.monitor_mode.load() ? "   Whole display" : "   "+st.current_app_exe;
                t.current_app_pinned = st.current_app_pinned;
                t.arch_badge = overlay_extras::target_arch_label(static_cast<overlay_extras::TargetArch>(st.target_arch.load(std::memory_order_relaxed)));
                t.thermal_state = st.thermal_state.load(std::memory_order_relaxed);
                t.effective_share_cpu = st.compute_effective_share_cpu();
                t.effective_white_point_pct = st.live_wp_pct.load(std::memory_order_relaxed);
                t.hdr_active = st.live_hdr_active.load(std::memory_order_relaxed);
                t.os_hdr_enabled = st.os_hdr_enabled.load(std::memory_order_relaxed);
                t.sdr_white_nits = st.hdr_white_nits_override > 0.0f
                    ? int(std::lround(st.hdr_white_nits_override))
                    : st.os_sdr_white_nits.load(std::memory_order_relaxed);
                    t.foveated_preset = st.foveated_preset.load();
                    t.width=st.focus_width;
                    t.height=st.focus_height;
                    t.pair_grids = st.pair_grids;
                    t.pair_center = st.pair_center;
                    t.protected_center = st.protected_center;
                    const int pidx = t.foveated_preset>=0 ? t.foveated_preset : st.live_preset();
                    if (pidx >= 0 && pidx < int(st.presets.size()) && st.presets[size_t(pidx)].gop > 0.0) {
                        gop = t.pair_grids.empty() ? st.presets[size_t(pidx)].gop : st.pair_gop;
                    }
                }
                const double measured=st.live_sync_gop.load(std::memory_order_relaxed);
                if (measured>0) gop=measured;
                if (gop > 0.0) {
                    if (t.npu_ms > 0.1 && t.npu_hz>0.1) t.active_tops = gop / t.npu_ms;
                    if (t.npu_hz > 0.1) t.sustained_tops = gop * t.npu_hz * 0.001;
                }
                t.toast_text = st.get_active_toast();
                return t;
            };
            control_panel.create(wc.hInstance, st.presets, fam_tabs, std::move(hooks), show_menu,
                                 st.panel_pos_x.load(), st.panel_pos_y.load(), nullptr, park_bypass, mini_panel, st.compact_panel.load());
            st.panel_ptr = &control_panel;
        }

        if (interactive_tray) {
            st.tray.capture_summary = [&st] {
                auto status = st.capture_status(true);
                if (st.shortcut_failures.load()) status += " | Shortcut unavailable";
                return std::wstring(status.begin(),status.end());
            };
            st.tray.start(st.enabled, [&st,ov_hwnd,&frame_gen_only](HexEnTray::Action action) {
                int key = 0;
                switch (action) {
                    case HexEnTray::Reveal:
                        if (st.panel_ptr) {
                            st.panel_ptr->show(true);
                            st.show_panel.store(true);
                        }
                        return;
                    case HexEnTray::Panel: key = HK_TOGGLE_PANEL_M; break;
                    case HexEnTray::Toggle: key = HK_TOGGLE; break;
                    case HexEnTray::Compact:
                        if (st.panel_ptr) {
                            st.panel_ptr->set_mini_mode(false);
                            st.mini_panel.store(false);
                            st.panel_ptr->toggle_compact();
                            st.panel_ptr->show(true);
                            st.show_panel.store(true);
                        }
                        return;
                    case HexEnTray::AutoCapture: case HexEnTray::WindowsCapture: case HexEnTray::Duplication:
                    case HexEnTray::Monitor: case HexEnTray::LockGame: case HexEnTray::Retry:
                        capture_action(st,action);
                        return;
                    case HexEnTray::Mini: key = HK_MINI_PANEL; break;
                    case HexEnTray::Previous: key = HK_PRESET_PREV; break;
                    case HexEnTray::Next: key = HK_PRESET_NEXT; break;
                    case HexEnTray::Import:
                        st.tray.import_weights(tray_root());
                        return;
                    case HexEnTray::DiagReport: {
                        qnn_dep_check::DiagnosticContext dctx;
                        dctx.stage = "tray_runtime";
                        dctx.runtime_htp_arch = st.detected_htp_arch.load(std::memory_order_relaxed);
                        dctx.zero_copy_ion_known = true;
                        dctx.zero_copy_ion_active = st.live_zero_copy_ion.load(std::memory_order_relaxed);
                        {
                            std::lock_guard<std::mutex> g(st.lock);
                            dctx.bundle_name = st.model_title;
                            dctx.bundle_arch = st.bundle_target_arch;
                            const int pi = st.live_preset();
                            if (pi >= 0 && pi < int(st.presets.size())) dctx.bundle_preset = st.presets[size_t(pi)].id;
                        }
                        char pbuf[160]{};
                        std::snprintf(pbuf, sizeof(pbuf), "%s | hdr=%s | %.1f fps | npu=%.2f ms",
                                      st.sync_mode.load() ? "SYNC" : "ASYNC",
                                      st.live_hdr_active.load() ? "ON" : "OFF",
                                      st.live_fps.load(), st.live_npu_ms.load());
                        dctx.perf_summary = pbuf;
                        const bool show_box = !(st.panel_ptr && st.panel_ptr->is_visible());
                        if (!show_box) {
                            const std::string card = qnn_dep_check::write_community_diagnostic_files(tray_root(), dctx);
                            qnn_dep_check::copy_utf8_to_clipboard(st.panel_ptr ? st.panel_ptr->hwnd() : nullptr, card);
                            st.set_toast("Copied diagnostic report to clipboard", 3200.0);
                        } else {
                            handle_native_diagnostic_popup(tray_root(), dctx, true, false);
                        }
                        return;
                    }
                    case HexEnTray::Imported:
                        MessageBoxW(nullptr,L"Your new weights are ready. Exit HexEn and reopen the tray to refresh the model list.",
                                    L"HexEn",MB_ICONINFORMATION);
                        return;
                    case HexEnTray::SwitchPlayer: frame_gen_only=true; key=HK_EXIT; break;
                    case HexEnTray::Exit: key = HK_EXIT; break;
                }
                PostMessageW(ov_hwnd, WM_HOTKEY, key, 0);
            });
        }

        HWINEVENTHOOK h_fg_hook = nullptr;
        HWINEVENTHOOK h_min_hook = nullptr;
        if (park_bypass) {
            g_winevent_state.store(&st, std::memory_order_release);
            h_fg_hook = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr,
                                        overlay_winevent_proc, 0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
            h_min_hook = SetWinEventHook(EVENT_SYSTEM_MINIMIZESTART, EVENT_SYSTEM_MINIMIZEEND, nullptr,
                                         overlay_winevent_proc, 0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
        }

        // Global hotkeys (Ctrl+Alt+F5..F12 + Insert/Ctrl+Alt+M menu + Ctrl+Alt+PgUp/PgDn/2/S/C ladder controls)
        const UINT mods = MOD_CONTROL | MOD_ALT | MOD_NOREPEAT;
        auto bind_key = [&](int id, UINT flags, UINT key) {
            if (!RegisterHotKey(ov_hwnd,id,flags,key)) {
                const auto error = GetLastError();
                st.shortcut_failures.fetch_or(1u << id);
                std::fprintf(stderr,"[overlay] Shortcut unavailable (key %u, error %lu)\n",key,error);
                if (key == VK_INSERT) st.set_toast("Insert unavailable. Use Ctrl+Alt+M.");
            }
        };
        bind_key(HK_CYCLE_MODEL, mods, VK_F5);
        bind_key(HK_RELOCK_ACTIVE, mods, VK_F6);
        bind_key(HK_MODE_TOGGLE, mods, VK_F7);
        bind_key(HK_TOGGLE, mods, VK_F8);
        bind_key(HK_STRENGTH_DOWN, mods, VK_F9);
        bind_key(HK_STRENGTH_UP, mods, VK_F10);
        bind_key(HK_BOOST_CYCLE, mods, VK_F11);
        bind_key(HK_EXIT, mods, VK_F12);
        bind_key(HK_TOGGLE_PANEL_INS, MOD_NOREPEAT, VK_INSERT);
        bind_key(HK_TOGGLE_PANEL_M, mods, 'M');
        bind_key(HK_PRESET_PREV, mods, VK_PRIOR);
        bind_key(HK_PRESET_NEXT, mods, VK_NEXT);
        bind_key(HK_TOGGLE_2X, mods, '2');
        bind_key(HK_TOGGLE_SYNC, mods, 'S');
        bind_key(HK_CYCLE_SPLIT, mods, 'C');
        bind_key(HK_SNAPSHOT, mods, 'P');
        bind_key(HK_MINI_PANEL, mods, 'N');
        bind_key(HK_HUD_GUARD, mods, 'H');
        bind_key(HK_AUTO_PRESET, mods, 'A');
        bind_key(HK_XRAY_CYCLE, mods, 'D');
        bind_key(HK_HDR_CYCLE, mods, 'R');

        refresh_os_hdr_state(st, monitor_mode ? st.target_monitor
                                              : (target_hwnd ? MonitorFromWindow(target_hwnd, MONITOR_DEFAULTTONEAREST) : get_monitor_by_index(0)),
                             true);

        SetTimer(ov_hwnd, TIMER_TRACK_ID, 16, nullptr);
        st.cur_track_timer_ms.store(16, std::memory_order_relaxed);
        sync_overlay_window(st);
        if (run_seconds > 0) {
            SetTimer(ov_hwnd, TIMER_EXIT_ID, UINT(run_seconds) * 1000u, nullptr);
        }

        const std::string target_desc = monitor_mode
            ? ("Monitor #" + std::to_string(monitor_index) + " (WDA_EXCLUDEFROMCAPTURE)")
            : (target_hwnd ? ("Window \"" + window_title_utf8(target_hwnd) + "\"")
                           : ("Waiting for window matching \"" + title_match + "\"..."));
        const char* cap_label = (capture_backend == CaptureBackend::Dxgi) ? "dxgi"
                              : (capture_backend == CaptureBackend::Wgc) ? "wgc" : "auto (WGC, monitor retry for windows)";
        const uint32_t banner_arch = qnn_dep_check::detect_effective_host_htp_arch();
        std::fprintf(stderr,
                     "=== HexEn: Hexagon Neural Visual Enhancer (CPU + Hexagon V%u Overlay) ===\n"
                     "Target : %s\n"
                     "Capture: %s | Mode: %s%s\n"
                     "Hotkeys: Insert / Ctrl+Alt+M : Show/Hide 1x+2x & Family Control Panel\n"
                     "         Ctrl+Alt+F5         : Live switch Model Family (Preset B <-> Preset A <-> ...)\n"
                     "         Ctrl+Alt+PgUp/PgDn  : Step 1x & 2x resolution ladder live\n"
                     "         Ctrl+Alt+2          : Quick toggle 1x <-> 2x pass look\n"
                     "         Ctrl+Alt+C          : Split / Cursor Wipe / Neural Loupe (Off/50/25/75/Cursor/Loupe)\n"
                     "         Ctrl+Alt+D          : Neural X-Ray View (Off / 4x Relighting Delta / AO-Bounce Heatmap)\n"
                     "         Ctrl+Alt+P          : Matched Before / After / Split lossless PNG snapshot\n"
                     "         Ctrl+Alt+N          : Collapse / Expand Corner Mini-Pill (244x28)\n"
                     "         Ctrl+Alt+H          : Toggle Highlight / White HUD Text Protection Guard\n"
                     "         Ctrl+Alt+A          : Toggle Auto-Cadence Preset Governor\n"
                     "         Ctrl+Alt+R          : Cycle True 16-bit scRGB HDR (Auto / ON / OFF)\n"
                     "         Ctrl+Alt+S          : Live toggle SYNC 0-lag <-> ASYNC\n"
                     "         Ctrl+Alt+F8         : Toggle ON / Bypass (0%% NPU)\n"
                     "         Ctrl+Alt+F9 / F10   : Strength -10%% / +10%%\n"
                     "         Ctrl+Alt+F7         : Fast Bilin <-> Native RGB-JBU\n"
                     "         Ctrl+Alt+F6         : Lock onto current foreground window\n"
                     "         Ctrl+Alt+F11        : Cycle boost (1.00x / 1.35x / 1.75x / 0.75x)\n"
                     "         Ctrl+Alt+F12        : Exit cleanly\n",
                     banner_arch > 0u ? banner_arch : 81u,
                     target_desc.c_str(), cap_label,
                     sync_mode ? "SYNC 0-lag" : "ASYNC pan-aligned",
                     force_borderless ? " | --force-borderless" : "");
        std::fflush(stderr);

        const int64_t main_start_epoch_ms = unix_epoch_ms();
        const double main_start_ms = now_ms();
        const CpuTimesMs main_cpu0 = get_process_cpu_times_ms();
        std::thread worker([&] { run_worker(st, hexagon_dir, threads, false); });

        MSG msg{};
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }

        st.tray.close();
        save_overlay_prefs(st);
        st.stop.store(true, std::memory_order_release);
        st.notify_worker();
        worker.join();
        st.join_snapshot_thread();
        st.power_meter.close();
        const CpuTimesMs main_cpu1 = get_process_cpu_times_ms();
        const double main_elapsed_s = std::max(0.001, (now_ms() - main_start_ms) * 0.001);
        const int64_t main_end_epoch_ms = unix_epoch_ms();
        if (!bypass_audit_out.empty()) {
            const double cpu_k = std::max(0.0, main_cpu1.kernel_ms - main_cpu0.kernel_ms);
            const double cpu_u = std::max(0.0, main_cpu1.user_ms - main_cpu0.user_ms);
            const double cpu_t = cpu_k + cpu_u;
            const uint64_t wk_n = st.worker_loop_wakeups.load(std::memory_order_relaxed);
            const uint64_t tr_n = st.track_timer_ticks.load(std::memory_order_relaxed);
            const uint64_t pn_n = control_panel.refresh_timer_ticks();
            Json ba = {
                {"elapsed_s", main_elapsed_s},
                {"wall_window_epoch_ms", {main_start_epoch_ms, main_end_epoch_ms}},
                {"config", {
                    {"enabled", st.enabled.load(std::memory_order_relaxed)},
                    {"show_menu", show_menu},
                    {"monitor_mode", monitor_mode},
                    {"title_match", title_match},
                    {"rpc_polling_us", rpc_polling_us},
                    {"temporal_sigmoid_skip", temporal_sigmoid_skip},
                    {"reuse_published_history", reuse_published_history},
                    {"park_bypass", park_bypass},
                    {"relax_idle_power", relax_idle_power},
                    {"fast_host_pipeline", fast_host_pipeline},
                    {"fast_npu_lift", fast_npu_lift},
                }},
                {"idle_power", {
                    {"relax_transitions", st.idle_relax_transitions.load(std::memory_order_relaxed)},
                    {"restore_transitions", st.idle_restore_transitions.load(std::memory_order_relaxed)},
                }},
                {"process_cpu", {
                    {"kernel_ms", cpu_k},
                    {"user_ms", cpu_u},
                    {"total_ms", cpu_t},
                    {"pct_of_wall", cpu_t / (main_elapsed_s * 10.0)},
                }},
                {"wakeups", {
                    {"worker_loop_wakeups", wk_n},
                    {"worker_wakeups_per_s", double(wk_n) / main_elapsed_s},
                    {"worker_bypass_waits", st.worker_bypass_waits.load(std::memory_order_relaxed)},
                    {"track_timer_ticks", tr_n},
                    {"track_wakeups_per_s", double(tr_n) / main_elapsed_s},
                    {"panel_refresh_timer_ticks", pn_n},
                    {"panel_wakeups_per_s", double(pn_n) / main_elapsed_s},
                    {"total_wakeups", wk_n + tr_n + pn_n},
                    {"total_wakeups_per_s", double(wk_n + tr_n + pn_n) / main_elapsed_s},
                }},
                {"npu_calls", st.npu_calls.load(std::memory_order_relaxed)},
            };
            if (bypass_audit_out.has_parent_path()) fs::create_directories(bypass_audit_out.parent_path());
            std::ofstream bf(bypass_audit_out);
            bf << ba.dump(2) << "\n";
        }
        if (h_fg_hook) UnhookWinEvent(h_fg_hook);
        if (h_min_hook) UnhookWinEvent(h_min_hook);
        g_winevent_state.store(nullptr, std::memory_order_release);
        KillTimer(ov_hwnd, TIMER_TRACK_ID);
        KillTimer(ov_hwnd, TIMER_EXIT_ID);
        for (int id = HK_TOGGLE; id <= HK_HDR_CYCLE; ++id) UnregisterHotKey(ov_hwnd, id);
        st.panel_ptr = nullptr;
        control_panel.destroy();
        DestroyWindow(ov_hwnd);
        if (!st.worker_error.empty()) {
            qnn_dep_check::DiagnosticContext dctx;
            dctx.stage = "overlay_worker";
            dctx.error_text = st.worker_error;
            dctx.runtime_htp_arch = st.detected_htp_arch.load(std::memory_order_relaxed);
            dctx.bundle_name = hexagon_dir.filename().string();
            {
                std::lock_guard<std::mutex> g(st.lock);
                dctx.bundle_arch = st.bundle_target_arch;
            }
            handle_native_diagnostic_popup(tray_root(), dctx, tray_mode && !selftest, true);
        }
        if(frame_gen_only && st.worker_error.empty()) return standalone_frames::switch_player(true);
        return st.worker_error.empty() ? 0 : 1;
    } catch (const std::exception& ex) {
        qnn_dep_check::DiagnosticContext dctx;
        dctx.stage = "overlay_startup";
        dctx.error_text = ex.what();
        if (!hexagon_dir.empty()) dctx.bundle_name = hexagon_dir.filename().string();
        handle_native_diagnostic_popup(tray_root(), dctx, tray_mode && !selftest, true);
        std::fprintf(stderr, "[overlay] Fatal: %s\n", ex.what());
        return 1;
    }
}
