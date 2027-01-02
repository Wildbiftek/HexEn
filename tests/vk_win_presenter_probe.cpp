// HexEn r43 Step 3: Capture-Driven Windows Vulkan Presenter Probe (3a, 3b, 3c, 3d, 3e).
//
// Tests realistic capture-driven presentation paths next to live games (or offline with an
// independent D3D12 3D contender) to find the simplest Windows presenter that passes the
// Step 3 Go Line:
//   --query-caps       : Query VK_KHR_external_memory_win32 (D3D11_TEXTURE_BIT) + UBWC
//                        compression status for FP16 & BGRA8, real SHARED_DISPLAYABLE
//                        D3D11 -> Vulkan import test, DXGI GetBuffer CreateSharedHandle
//                        check (Step 3d), queue families, and validation layer availability.
//   --mode vkswapchain : Baseline VkSwapchainKHR (fifo_wait2, matches overlay; supports --no-comp/--no-pid).
//   --mode vk_hostwait_q0 : Step 3b cheap check — presenter thread waits drawDoneSem on host,
//                        then calls vkQueuePresentKHR(..., waitSemaphoreCount=0) on qf0 queue 0 (locked).
//   --mode vk_hostwait_q1 : Step 3b cheap check — presenter thread waits drawDoneSem on host,
//                        then calls vkQueuePresentKHR(..., waitSemaphoreCount=0) on qf0 queue 1 (unlocked).
//   --mode comp_cpu    : Step 3c Composition Swapchain (reuses native/composition_queue.hpp),
//                        2 handovers in flight, capture thread never blocks on handover,
//                        dedicated presenter thread waits drawDoneSem then calls Present() with empty D3D11 ctx.
//   --mode comp_gpu    : Step 3c Composition Swapchain, 2 handovers in flight, Vulkan signals shared
//                        ID3D11Fence, presenter thread calls ID3D11DeviceContext4::Wait() then Present().
//   --mode dx12_copy_direct  : Step 3d fallback — Vulkan draws to shared D3D12 image, DX12 Direct queue copies to DXGI.
//   --mode dx12_copy_compute : Step 3d fallback — Vulkan draws to shared D3D12 image, DX12 Compute queue copies to DXGI.
//   --mode dx12        : Control — DX12 FLIP_DISCARD (SetMaximumFrameLatency(2)) with identical shader & pattern.
//
// Realism & Verification (Step 3a & 3e):
//   --capture-title <substr> : Drive 1 draw per real WGC captured window frame (like overlay).
//   --draw-load <loops>      : Fullscreen HDR/SDR ALU shader + deterministic per-frame pattern (top/mid/bot bands).
//   --verify-pattern         : D3D11/Vulkan readback check proving 0 torn/stale/blank frames on rendered buffers.
//   --validate               : Enable VK_LAYER_KHRONOS_validation if available and count errors.
//   Unified clock            : Logs present_qpc for PresentMon AND calibrates QueryInterruptTimePrecise <-> QPC
//                              (200 bracketed pairs at start & end) to validate IPresentationManager flips.

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#define VK_NO_PROTOTYPES
#define VK_USE_PLATFORM_WIN32_KHR

#include <windows.h>
#include <realtimeapiset.h>
#include <d3d11.h>
#include <d3d11_1.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dcomp.h>
#include <dxgi1_6.h>
#include <roapi.h>
#include <winstring.h>
#define boolean bool
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#undef boolean
#include <wrl/client.h>
#include <vulkan/vulkan.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <deque>
#include <fstream>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "json.hpp"
#include "correction_cadence.hpp"
#include "vk_clock.hpp"
#include "vkApexFsVert.hpp"
#include "vkWinPresenterLoadFrag.hpp"

namespace Capture = ABI::Windows::Graphics::Capture;
namespace DirectX = ABI::Windows::Graphics::DirectX;
using Microsoft::WRL::ComPtr;
using Json = nlohmann::json;

namespace {

int64_t qpc_now() {
    LARGE_INTEGER li{};
    QueryPerformanceCounter(&li);
    return li.QuadPart;
}

const int64_t g_qpc_hz = []() {
    LARGE_INTEGER f{};
    QueryPerformanceFrequency(&f);
    return f.QuadPart;
}();

double now_ms() {
    return double(qpc_now()) * 1000.0 / double(g_qpc_hz);
}

void require(bool ok, const std::string& msg) {
    if (!ok) throw std::runtime_error(msg);
}

void hr_check(HRESULT hr, const char* op) {
    if (FAILED(hr)) {
        std::ostringstream oss;
        oss << op << " failed HRESULT=0x" << std::hex << uint32_t(hr);
        throw std::runtime_error(oss.str());
    }
}

void vk_check(VkResult r, const char* op) {
    if (r != VK_SUCCESS) {
        throw std::runtime_error(std::string(op) + " failed VkResult=" + std::to_string(int(r)));
    }
}

}  // namespace

#include "wgc_capture.hpp"
#include "composition_queue.hpp"

namespace {

struct ClockBridge {
    double offset_biased_ms = 0.0;    // qpc_ms - QueryInterruptTimePrecise_ms
    double offset_unbiased_ms = 0.0;  // qpc_ms - QueryUnbiasedInterruptTimePrecise_ms
    double best_bracket_ms = 0.0;     // half-width of tightest (qpc1 - qpc0) bracket
    double end_drift_ms = 0.0;        // change in offset between start and end calibration
    std::string matched_kind = "unbiased";
    double active_offset_ms = 0.0;

    static uint64_t read_biased_100ns() {
        using Fn = VOID(WINAPI*)(PULONGLONG);
        static Fn fn = []() -> Fn {
            HMODULE kb = GetModuleHandleW(L"kernelbase.dll");
            if (!kb) kb = LoadLibraryW(L"kernelbase.dll");
            return kb ? reinterpret_cast<Fn>(GetProcAddress(kb, "QueryInterruptTimePrecise")) : nullptr;
        }();
        ULONGLONG t = 0;
        if (fn) fn(&t);
        return uint64_t(t);
    }

    static uint64_t read_unbiased_100ns() {
        using Fn = VOID(WINAPI*)(PULONGLONG);
        static Fn fn = []() -> Fn {
            HMODULE kb = GetModuleHandleW(L"kernelbase.dll");
            if (!kb) kb = LoadLibraryW(L"kernelbase.dll");
            return kb ? reinterpret_cast<Fn>(GetProcAddress(kb, "QueryUnbiasedInterruptTimePrecise")) : nullptr;
        }();
        ULONGLONG t = 0;
        if (fn) fn(&t);
        return uint64_t(t);
    }

    static std::pair<double, double> sample_fn(uint64_t(*reader)()) {
        const double qms = 1000.0 / double(g_qpc_hz);
        double best_width = 1e9;
        double best_off = 0.0;
        for (int i = 0; i < 200; ++i) {
            const int64_t q0 = qpc_now();
            const uint64_t it = reader();
            const int64_t q1 = qpc_now();
            const double w = double(q1 - q0) * qms;
            if (w >= 0.0 && w < best_width) {
                best_width = w;
                const double qmid = 0.5 * double(q0 + q1) * qms;
                const double ims = double(it) * 1e-4;
                best_off = qmid - ims;
            }
        }
        return {best_off, best_width * 0.5};
    }

    void calibrate_start() {
        auto [ob, eb] = sample_fn(read_biased_100ns);
        auto [ou, eu] = sample_fn(read_unbiased_100ns);
        offset_biased_ms = ob;
        offset_unbiased_ms = ou;
        best_bracket_ms = std::max(eb, eu);
        active_offset_ms = ob;
    }

    void calibrate_end() {
        auto [ob, eb] = sample_fn(read_biased_100ns);
        auto [ou, eu] = sample_fn(read_unbiased_100ns);
        end_drift_ms = (matched_kind == "biased") ? (ob - offset_biased_ms) : (ou - offset_unbiased_ms);
        best_bracket_ms = std::min(best_bracket_ms, std::max(eb, eu));
    }

    void pick_kind(uint64_t sample_intr_100ns, double ref_qpc_ms) {
        const double db = std::fabs((double(sample_intr_100ns) * 1e-4 + offset_biased_ms) - ref_qpc_ms);
        const double du = std::fabs((double(sample_intr_100ns) * 1e-4 + offset_unbiased_ms) - ref_qpc_ms);
        const double dq = std::fabs((double(sample_intr_100ns) * 1000.0 / double(g_qpc_hz)) - ref_qpc_ms);
        if (dq < db && dq < du) {
            matched_kind = "qpc_ticks";
            active_offset_ms = 0.0;
        } else if (db <= du) {
            matched_kind = "biased";
            active_offset_ms = offset_biased_ms;
        } else {
            matched_kind = "unbiased";
            active_offset_ms = offset_unbiased_ms;
        }
    }

    double interrupt_to_qpc_ms(uint64_t intr_100ns) const {
        if (matched_kind == "qpc_ticks") return double(intr_100ns) * 1000.0 / double(g_qpc_hz);
        return double(intr_100ns) * 1e-4 + active_offset_ms;
    }
};

// Case-insensitive substring window finder for --capture-title (ignores our own process).
HWND find_window_by_title(const std::string& substr_utf8) {
    int wlen = MultiByteToWideChar(CP_UTF8, 0, substr_utf8.c_str(), -1, nullptr, 0);
    std::wstring needle(size_t(std::max(0, wlen - 1)), L'\0');
    if (wlen > 1) MultiByteToWideChar(CP_UTF8, 0, substr_utf8.c_str(), -1, needle.data(), wlen);
    for (auto& ch : needle) ch = std::towlower(ch);

    struct Ctx {
        std::wstring needle;
        DWORD self_pid;
        HWND found = nullptr;
    } ctx{needle, GetCurrentProcessId(), nullptr};

    EnumWindows([](HWND h, LPARAM lp) -> BOOL {
        auto* c = reinterpret_cast<Ctx*>(lp);
        if (!IsWindowVisible(h) || IsIconic(h)) return TRUE;
        DWORD pid = 0;
        GetWindowThreadProcessId(h, &pid);
        if (pid == c->self_pid) return TRUE;
        wchar_t buf[512]{};
        int n = GetWindowTextW(h, buf, 511);
        if (n <= 0) return TRUE;
        std::wstring title(buf, size_t(n));
        for (auto& ch : title) ch = std::towlower(ch);
        if (title.find(c->needle) != std::wstring::npos) {
            RECT r{};
            if (GetClientRect(h, &r) && (r.right - r.left) >= 320 && (r.bottom - r.top) >= 240) {
                c->found = h;
                return FALSE;
            }
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&ctx));
    return ctx.found;
}

// Separate-device D3D12 heavy 3D raster contender (simulates a GPU-bound game offline).
struct D3D12Contender {
    ComPtr<ID3D12Device> dev;
    ComPtr<ID3D12CommandQueue> directQ;
    ComPtr<ID3D12CommandAllocator> allocs[2];
    ComPtr<ID3D12GraphicsCommandList> cmd;
    ComPtr<ID3D12RootSignature> rs;
    ComPtr<ID3D12PipelineState> pso;
    ComPtr<ID3D12DescriptorHeap> rtvHeap;
    ComPtr<ID3D12Resource> rtvTex;
    ComPtr<ID3D12Fence> fence;
    HANDLE ev = nullptr;
    uint64_t fval = 0;
    std::atomic<bool> running{false};
    std::atomic<double> frame_ms_last{0.0};
    std::thread thr;

    void init(uint32_t psLoops) {
        hr_check(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)), "contender D3D12Device");
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        hr_check(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&directQ)), "contender DirectQ");
        for (int i = 0; i < 2; ++i)
            hr_check(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocs[i])), "contender alloc");
        hr_check(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocs[0].Get(), nullptr, IID_PPV_ARGS(&cmd)), "contender cmd");
        cmd->Close();

        static const char* kVs = R"(
            struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
            VSOut main(uint vid : SV_VertexID) {
                float2 p = float2((vid == 1) ? 3.0 : -1.0, (vid == 2) ? 3.0 : -1.0);
                VSOut o; o.pos = float4(p, 0.0, 1.0); o.uv = p * 0.5 + 0.5; return o;
            }
        )";
        std::string psSrc =
            "float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {\n"
            "  float4 c = float4(uv.x, uv.y, 0.37, 1.0);\n"
            "  [loop] for (uint i = 0; i < " + std::to_string(psLoops) + "u; ++i) {\n"
            "    c = frac(c * float4(1.013, 0.997, 1.029, 0.991) + float4(0.11, 0.17, 0.23, 0.05));\n"
            "    c = float4(sin(c.x * 6.28) * 0.5 + 0.5, cos(c.y * 6.28) * 0.5 + 0.5, c.z * c.w, 1.0);\n"
            "  }\n"
            "  return c;\n"
            "}\n";
        ComPtr<ID3DBlob> vs, ps, err;
        hr_check(D3DCompile(kVs, std::strlen(kVs), "vs", nullptr, nullptr, "main", "vs_5_0", 0, 0, &vs, &err), "contender VS");
        hr_check(D3DCompile(psSrc.c_str(), psSrc.size(), "ps", nullptr, nullptr, "main", "ps_5_0", 0, 0, &ps, &err), "contender PS");

        D3D12_ROOT_SIGNATURE_DESC rsd{0, nullptr, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        ComPtr<ID3DBlob> rsb;
        hr_check(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rsb, &err), "contender RS");
        hr_check(dev->CreateRootSignature(0, rsb->GetBufferPointer(), rsb->GetBufferSize(), IID_PPV_ARGS(&rs)), "contender CreateRS");

        D3D12_GRAPHICS_PIPELINE_STATE_DESC gpso{};
        gpso.pRootSignature = rs.Get();
        gpso.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
        gpso.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
        gpso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        gpso.SampleMask = UINT_MAX;
        gpso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        gpso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        gpso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        gpso.NumRenderTargets = 1;
        gpso.RTVFormats[0] = DXGI_FORMAT_R16G16B16A16_FLOAT;
        gpso.SampleDesc.Count = 1;
        hr_check(dev->CreateGraphicsPipelineState(&gpso, IID_PPV_ARGS(&pso)), "contender PSO");

        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        hd.NumDescriptors = 1;
        hr_check(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvHeap)), "contender RTVHeap");

        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = 2880; rd.Height = 1800; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        rd.SampleDesc.Count = 1;
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        hr_check(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
            D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&rtvTex)), "contender RTV");
        dev->CreateRenderTargetView(rtvTex.Get(), nullptr, rtvHeap->GetCPUDescriptorHandleForHeapStart());
        hr_check(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "contender Fence");
        ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }

    void start() {
        running.store(true);
        thr = std::thread([this]() {
            D3D12_VIEWPORT vp{0.0f, 0.0f, 2880.0f, 1800.0f, 0.0f, 1.0f};
            D3D12_RECT sc{0, 0, 2880, 1800};
            auto rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
            while (running.load(std::memory_order_relaxed)) {
                const uint64_t slot = fval & 1u;
                if (fval >= 2 && fence->GetCompletedValue() < fval - 1) {
                    fence->SetEventOnCompletion(fval - 1, ev);
                    WaitForSingleObject(ev, 3000);
                }
                const double t0 = now_ms();
                allocs[slot]->Reset();
                cmd->Reset(allocs[slot].Get(), pso.Get());
                cmd->SetGraphicsRootSignature(rs.Get());
                cmd->RSSetViewports(1, &vp);
                cmd->RSSetScissorRects(1, &sc);
                cmd->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
                cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                cmd->DrawInstanced(3, 1, 0, 0);
                cmd->Close();
                ID3D12CommandList* cl = cmd.Get();
                directQ->ExecuteCommandLists(1, &cl);
                ++fval;
                directQ->Signal(fence.Get(), fval);
                if (fval >= 2) {
                    fence->SetEventOnCompletion(fval - 1, ev);
                    WaitForSingleObject(ev, 3000);
                }
                frame_ms_last.store(now_ms() - t0, std::memory_order_relaxed);
            }
            if (fval > 0 && fence->GetCompletedValue() < fval) {
                fence->SetEventOnCompletion(fval, ev);
                WaitForSingleObject(ev, 3000);
            }
        });
    }

    void stop() {
        running.store(false);
        if (thr.joinable()) thr.join();
        if (ev) { CloseHandle(ev); ev = nullptr; }
    }
};

struct Row {
    int64_t present_qpc = 0;
    double cap_to_submit_ms = 0.0;
    double submit_to_gpu_start_ms = 0.0;
    double gpu_start_to_end_ms = 0.0;
    double submit_to_present_ms = 0.0;
    double submit_to_host_complete_ms = -1.0;
    double acquire_wait_gpu_ms = -1.0;
    double draw_after_acq_ms = -1.0;
    double draw_end_to_host_complete_ms = -1.0;
    bool has_source_to_pickup = false;
    double source_to_pickup_ms = 0.0;
    uint64_t ticket = 0;
    uint64_t comp_present_id = 0;
    double draw_end_wall_ms = 0.0;
    double copy_gpu_ms = -1.0;
};

struct Options {
    std::string mode = "vkswapchain";
    bool query_caps = false;
    bool hdr = true;
    bool comp = true;
    bool pid = true;
    bool high_prio = false;
    bool validate = false;
    bool verify_pattern = false;
    int images = 3;
    int wait_depth = 2;
    int width = 2880;
    int height = 1800;
    uint32_t draw_load = 0;
    double pace_fps = 45.0;
    double seconds = 8.0;
    double warmup_s = 1.5;
    uint32_t contend_loops = 0;
    std::string capture_title;
    std::string json_path;
};

HWND make_window(int w, int h, bool dcomp_noredir) {
    static const wchar_t* kCls = L"HexEnWinPresenterProbe";
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = kCls;
    RegisterClassExW(&wc);
    DWORD ex = WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT;
    if (dcomp_noredir) ex |= WS_EX_NOREDIRECTIONBITMAP;
    HWND hwnd = CreateWindowExW(ex, kCls, L"HexEnWinPresenterProbe",
        WS_POPUP | WS_VISIBLE, 0, 0, w, h, nullptr, nullptr, wc.hInstance, nullptr);
    require(hwnd != nullptr, "CreateWindowExW failed");
    SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE);
    ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    UpdateWindow(hwnd);
    return hwnd;
}

void pump_messages() {
    MSG msg{};
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

struct FramePacer {
    bool use_wgc = false;
    double period_ms = 0.0;
    double next_ms = 0.0;
    ComPtr<ID3D11Device> cap_dev;
    ComPtr<ID3D11DeviceContext> cap_ctx;
    WgcCapture wgc;
    uint64_t wgc_frames = 0;
    uint64_t wgc_dropped = 0;

    void init(const Options& opt, HWND target_hwnd) {
        if (target_hwnd) {
            use_wgc = true;
            UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
            D3D_FEATURE_LEVEL fl{};
            hr_check(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
                                       nullptr, 0, D3D11_SDK_VERSION, &cap_dev, &fl, &cap_ctx),
                     "WGC D3D11CreateDevice");
            wgc.buffers = 2;
            wgc.fast_interval = true;
            wgc.attach_device(cap_dev.Get());
            wgc.start_target(target_hwnd, nullptr, false, opt.hdr);
        } else {
            period_ms = (opt.pace_fps > 0.0) ? (1000.0 / opt.pace_fps) : 0.0;
            next_ms = now_ms();
        }
    }

    // Returns false on timeout/window-closed without a frame.
    bool wait_next(double& out_pickup_ms, bool& out_has_s2p, double& out_s2p_ms) {
        out_has_s2p = false;
        out_s2p_ms = 0.0;
        if (use_wgc) {
            if (!wgc.signal || wgc.signal->closed.load(std::memory_order_acquire)) return false;
            DWORD w = WaitForSingleObject(wgc.signal->handle, 100);
            if (w != WAIT_OBJECT_0) return false;
            size_t drop = 0;
            double src_ms = 0.0;
            auto f = wgc.drain_latest(drop, nullptr, &src_ms);
            if (!f) return false;
            out_pickup_ms = now_ms();
            wgc_dropped += uint64_t(drop);
            ++wgc_frames;
            if (src_ms > 0.0 && std::fabs(out_pickup_ms - src_ms) <= 10000.0) {
                out_has_s2p = true;
                out_s2p_ms = out_pickup_ms - src_ms;
            }
            close_winrt(f);
            return true;
        }
        if (period_ms > 0.0) {
            next_ms += period_ms;
            const double cur = now_ms();
            if (cur > next_ms + 3.0 * period_ms) next_ms = cur;
            while (now_ms() < next_ms) {
                const double rem = next_ms - now_ms();
                if (rem > 2.0) Sleep(1);
                else SwitchToThread();
            }
        }
        out_pickup_ms = now_ms();
        return true;
    }

    void stop() {
        if (use_wgc) wgc.stop();
    }
};

struct VkLoadPipeline {
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipe = VK_NULL_HANDLE;
    VkShaderModule vs = VK_NULL_HANDLE;
    VkShaderModule fs = VK_NULL_HANDLE;

    void create(VkDevice dev, PFN_vkGetDeviceProcAddr gdpa, VkFormat fmt) {
        auto vkCreateShaderModule = reinterpret_cast<PFN_vkCreateShaderModule>(gdpa(dev, "vkCreateShaderModule"));
        auto vkCreatePipelineLayout = reinterpret_cast<PFN_vkCreatePipelineLayout>(gdpa(dev, "vkCreatePipelineLayout"));
        auto vkCreateGraphicsPipelines = reinterpret_cast<PFN_vkCreateGraphicsPipelines>(gdpa(dev, "vkCreateGraphicsPipelines"));

        VkShaderModuleCreateInfo vci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        vci.codeSize = sizeof(vkApexFsVert_spv);
        vci.pCode = vkApexFsVert_spv;
        vk_check(vkCreateShaderModule(dev, &vci, nullptr, &vs), "vkCreateShaderModule(vs)");

        VkShaderModuleCreateInfo fci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        fci.codeSize = sizeof(vkWinPresenterLoadFrag_spv);
        fci.pCode = vkWinPresenterLoadFrag_spv;
        vk_check(vkCreateShaderModule(dev, &fci, nullptr, &fs), "vkCreateShaderModule(fs)");

        VkPushConstantRange pcr{VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16};
        VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        plci.pushConstantRangeCount = 1;
        plci.pPushConstantRanges = &pcr;
        vk_check(vkCreatePipelineLayout(dev, &plci, nullptr, &layout), "vkCreatePipelineLayout");

        VkPipelineShaderStageCreateInfo stages[2]{};
        stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vs, "main", nullptr};
        stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs, "main", nullptr};

        VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
        vp.viewportCount = 1; vp.scissorCount = 1;
        VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        rs.polygonMode = VK_POLYGON_MODE_FILL; rs.cullMode = VK_CULL_MODE_NONE; rs.lineWidth = 1.0f;
        VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineColorBlendAttachmentState cba{};
        cba.colorWriteMask = 0xF;
        VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        cb.attachmentCount = 1; cb.pAttachments = &cba;
        VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        VkPipelineDynamicStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, nullptr, 0, 2, dyn};
        VkPipelineRenderingCreateInfo rci{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
        rci.colorAttachmentCount = 1; rci.pColorAttachmentFormats = &fmt;

        VkGraphicsPipelineCreateInfo gpci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &rci};
        gpci.stageCount = 2; gpci.pStages = stages;
        gpci.pVertexInputState = &vi; gpci.pInputAssemblyState = &ia;
        gpci.pViewportState = &vp; gpci.pRasterizationState = &rs;
        gpci.pMultisampleState = &ms; gpci.pColorBlendState = &cb;
        gpci.pDynamicState = &ds; gpci.layout = layout;
        vk_check(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gpci, nullptr, &pipe), "vkCreateGraphicsPipelines");
    }

    void destroy(VkDevice dev, PFN_vkGetDeviceProcAddr gdpa) {
        auto vkDestroyPipeline = reinterpret_cast<PFN_vkDestroyPipeline>(gdpa(dev, "vkDestroyPipeline"));
        auto vkDestroyPipelineLayout = reinterpret_cast<PFN_vkDestroyPipelineLayout>(gdpa(dev, "vkDestroyPipelineLayout"));
        auto vkDestroyShaderModule = reinterpret_cast<PFN_vkDestroyShaderModule>(gdpa(dev, "vkDestroyShaderModule"));
        if (pipe) vkDestroyPipeline(dev, pipe, nullptr);
        if (layout) vkDestroyPipelineLayout(dev, layout, nullptr);
        if (vs) vkDestroyShaderModule(dev, vs, nullptr);
        if (fs) vkDestroyShaderModule(dev, fs, nullptr);
    }
};

uint32_t find_mem_type(const VkPhysicalDeviceMemoryProperties& mp, uint32_t bits, VkMemoryPropertyFlags req) {
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & req) == req) return i;
    }
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
        if (bits & (1u << i)) return i;
    }
    throw std::runtime_error("No compatible Vulkan memory type");
}

// Verify D3D11 texture holds the exact deterministic per-frame pattern on top/mid/bot rows (0 torn/blank!).
bool verify_d3d11_pattern(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11Texture2D* tex,
                          int w, int h, bool hdr, uint32_t frameId, std::string& detail) {
    D3D11_TEXTURE2D_DESC td{};
    tex->GetDesc(&td);
    D3D11_TEXTURE2D_DESC sd = td;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0;
    sd.MiscFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(dev->CreateTexture2D(&sd, nullptr, &staging))) {
        detail = "staging CreateTexture2D failed";
        return false;
    }
    ctx->CopyResource(staging.Get(), tex);
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) {
        detail = "staging Map failed";
        return false;
    }
    const float expR = float((frameId * 37u + 17u) & 255u) / 255.0f * 0.20f;
    const float expG = float((frameId * 73u + 53u) & 255u) / 255.0f * 0.20f;
    const float expB = float((frameId * 113u + 89u) & 255u) / 255.0f * 0.20f;
    // Pick an x away from the vertical fiducial stripe barX = ((frameId * 19) & 255) / 256.
    const float barX = float((frameId * 19u) & 255u) / 256.0f;
    const int sx = (barX < 0.5f) ? int(w * 0.75) : int(w * 0.25);
    const int ys[3] = {h / 8, h / 2, (h * 7) / 8};
    bool ok = true;
    double maxErr = 0.0;
    float gotR = 0, gotG = 0, gotB = 0, gotA = 0;
    for (int yi = 0; yi < 3; ++yi) {
        const uint8_t* row = static_cast<const uint8_t*>(m.pData) + size_t(ys[yi]) * size_t(m.RowPitch);
        float r = 0, g = 0, b = 0, a = 0;
        if (hdr) {
            const __fp16* p = reinterpret_cast<const __fp16*>(row) + sx * 4;
            r = float(p[0]); g = float(p[1]); b = float(p[2]); a = float(p[3]);
        } else {
            const uint8_t* p = row + sx * 4; // RGBA8
            r = float(p[0]) / 255.0f; g = float(p[1]) / 255.0f; b = float(p[2]) / 255.0f; a = float(p[3]) / 255.0f;
        }
        if (yi == 1) { gotR = r; gotG = g; gotB = b; gotA = a; }
        const double err = std::max({std::fabs(r - expR), std::fabs(g - expG), std::fabs(b - expB)});
        maxErr = std::max(maxErr, err);
        if (err > 0.015) ok = false;
    }
    ctx->Unmap(staging.Get(), 0);
    char buf[220];
    std::snprintf(buf, sizeof(buf), "frame=%u max_band_err=%.5f exp=(%.3f,%.3f,%.3f) got=(%.3f,%.3f,%.3f,%.3f)",
                  frameId, maxErr, expR, expG, expB, gotR, gotG, gotB, gotA);
    detail = buf;
    return ok;
}

bool verify_d3d12_pattern(ID3D12Device* dev, ID3D12CommandQueue* q, ID3D12Resource* res,
                          D3D12_RESOURCE_STATES initialState, int w, int h, bool hdr,
                          uint32_t frameId, std::string& detail) {
    D3D12_RESOURCE_DESC rd = res->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT numRows = 0;
    UINT64 rowBytes = 0, totalBytes = 0;
    dev->GetCopyableFootprints(&rd, 0, 1, 0, &fp, &numRows, &rowBytes, &totalBytes);

    D3D12_HEAP_PROPERTIES rbp{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC rbd{};
    rbd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rbd.Width = totalBytes; rbd.Height = 1; rbd.DepthOrArraySize = 1; rbd.MipLevels = 1;
    rbd.SampleDesc.Count = 1; rbd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> rb;
    if (FAILED(dev->CreateCommittedResource(&rbp, D3D12_HEAP_FLAG_NONE, &rbd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rb)))) {
        detail = "d3d12 rb alloc failed";
        return false;
    }
    ComPtr<ID3D12CommandAllocator> al; ComPtr<ID3D12GraphicsCommandList> cl; ComPtr<ID3D12Fence> f;
    if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&al))) ||
        FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, al.Get(), nullptr, IID_PPV_ARGS(&cl))) ||
        FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&f)))) {
        detail = "d3d12 rb cmd failed";
        return false;
    }
    if (initialState != D3D12_RESOURCE_STATE_COPY_SOURCE) {
        D3D12_RESOURCE_BARRIER b{}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = {res, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, initialState, D3D12_RESOURCE_STATE_COPY_SOURCE};
        cl->ResourceBarrier(1, &b);
    }
    D3D12_TEXTURE_COPY_LOCATION dst{rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    dst.PlacedFootprint = fp;
    D3D12_TEXTURE_COPY_LOCATION src{res, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
    cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    if (initialState != D3D12_RESOURCE_STATE_COPY_SOURCE) {
        D3D12_RESOURCE_BARRIER b{}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = {res, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_SOURCE, initialState};
        cl->ResourceBarrier(1, &b);
    }
    cl->Close();
    ID3D12CommandList* cls[] = {cl.Get()};
    q->ExecuteCommandLists(1, cls);
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    q->Signal(f.Get(), 1);
    f->SetEventOnCompletion(1, ev);
    WaitForSingleObject(ev, 2000);
    CloseHandle(ev);

    void* ptr = nullptr;
    if (FAILED(rb->Map(0, nullptr, &ptr))) { detail = "d3d12 rb map failed"; return false; }
    const float expR = float((frameId * 37u + 17u) & 255u) / 255.0f * 0.20f;
    const float expG = float((frameId * 73u + 53u) & 255u) / 255.0f * 0.20f;
    const float expB = float((frameId * 113u + 89u) & 255u) / 255.0f * 0.20f;
    const float barX = float((frameId * 19u) & 255u) / 256.0f;
    const int sx = (barX < 0.5f) ? int(w * 0.75) : int(w * 0.25);
    const int ys[3] = {h / 8, h / 2, (h * 7) / 8};
    bool ok = true; double maxErr = 0.0;
    float gotR = 0, gotG = 0, gotB = 0, gotA = 0;
    for (int yi = 0; yi < 3; ++yi) {
        const uint8_t* row = static_cast<const uint8_t*>(ptr) + fp.Offset + size_t(ys[yi]) * size_t(fp.Footprint.RowPitch);
        float r = 0, g = 0, b = 0, a = 0;
        if (hdr) {
            const __fp16* p = reinterpret_cast<const __fp16*>(row) + sx * 4;
            r = float(p[0]); g = float(p[1]); b = float(p[2]); a = float(p[3]);
        } else {
            const uint8_t* p = row + sx * 4; // RGBA8
            r = float(p[0]) / 255.0f; g = float(p[1]) / 255.0f; b = float(p[2]) / 255.0f; a = float(p[3]) / 255.0f;
        }
        if (yi == 1) { gotR = r; gotG = g; gotB = b; gotA = a; }
        const double err = std::max({std::fabs(r - expR), std::fabs(g - expG), std::fabs(b - expB)});
        maxErr = std::max(maxErr, err);
        if (err > 0.015) ok = false;
    }
    rb->Unmap(0, nullptr);
    char buf[220];
    std::snprintf(buf, sizeof(buf), "frame=%u max_band_err=%.5f exp=(%.3f,%.3f,%.3f) got=(%.3f,%.3f,%.3f,%.3f)",
                  frameId, maxErr, expR, expG, expB, gotR, gotG, gotB, gotA);
    detail = buf;
    return ok;
}

// ============================================================================================
// --query-caps : Step 3c Format/UBWC Query + Real SHARED_DISPLAYABLE Import + Step 3d DXGI Check
// ============================================================================================
Json run_query_caps(const Options& opt) {
    Json out;
    HMODULE vkLib = LoadLibraryW(L"vulkan-1.dll");
    require(vkLib != nullptr, "LoadLibrary(vulkan-1.dll)");
    auto gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(vkLib, "vkGetInstanceProcAddr"));
    require(gipa != nullptr, "vkGetInstanceProcAddr");

    auto vkEnumLayers = reinterpret_cast<PFN_vkEnumerateInstanceLayerProperties>(gipa(nullptr, "vkEnumerateInstanceLayerProperties"));
    uint32_t lc = 0; vkEnumLayers(&lc, nullptr);
    std::vector<VkLayerProperties> layers(lc); vkEnumLayers(&lc, layers.data());
    Json layerNames = Json::array();
    bool hasValLayer = false;
    for (const auto& l : layers) {
        layerNames.push_back(std::string(l.layerName));
        if (std::strcmp(l.layerName, "VK_LAYER_KHRONOS_validation") == 0) hasValLayer = true;
    }
    out["instance_layers"] = layerNames;
    out["has_validation_layer"] = hasValLayer;

    auto vkCreateInstance = reinterpret_cast<PFN_vkCreateInstance>(gipa(nullptr, "vkCreateInstance"));
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.apiVersion = VK_API_VERSION_1_4;
    const char* iexts[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_EXTENSION_NAME};
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = 2; ici.ppEnabledExtensionNames = iexts;
    VkInstance inst = VK_NULL_HANDLE;
    vk_check(vkCreateInstance(&ici, nullptr, &inst), "vkCreateInstance");

    #define LI(fn) auto fn = reinterpret_cast<PFN_##fn>(gipa(inst, #fn))
    LI(vkDestroyInstance); LI(vkEnumeratePhysicalDevices); LI(vkGetPhysicalDeviceProperties);
    LI(vkGetPhysicalDeviceQueueFamilyProperties); LI(vkGetPhysicalDeviceMemoryProperties);
    LI(vkEnumerateDeviceExtensionProperties); LI(vkGetPhysicalDeviceImageFormatProperties2);
    LI(vkCreateDevice); LI(vkGetDeviceProcAddr);
    #undef LI

    uint32_t pdc = 0; vkEnumeratePhysicalDevices(inst, &pdc, nullptr);
    std::vector<VkPhysicalDevice> pds(pdc); vkEnumeratePhysicalDevices(inst, &pdc, pds.data());
    VkPhysicalDevice phys = pds[0];
    VkPhysicalDeviceProperties props{}; vkGetPhysicalDeviceProperties(phys, &props);
    out["device_name"] = std::string(props.deviceName);
    out["api_version"] = props.apiVersion;

    uint32_t qfc = 0; vkGetPhysicalDeviceQueueFamilyProperties(phys, &qfc, nullptr);
    std::vector<VkQueueFamilyProperties> qfps(qfc); vkGetPhysicalDeviceQueueFamilyProperties(phys, &qfc, qfps.data());
    Json qfJson = Json::array();
    for (uint32_t i = 0; i < qfc; ++i) {
        qfJson.push_back({{"index", i}, {"flags", qfps[i].queueFlags}, {"count", qfps[i].queueCount}});
    }
    out["queue_families"] = qfJson;

    uint32_t dec = 0; vkEnumerateDeviceExtensionProperties(phys, nullptr, &dec, nullptr);
    std::vector<VkExtensionProperties> dexts(dec); vkEnumerateDeviceExtensionProperties(phys, nullptr, &dec, dexts.data());
    auto hasExt = [&](const char* n) {
        for (const auto& e : dexts) if (std::strcmp(e.extensionName, n) == 0) return true;
        return false;
    };
    const bool hasCompCtrl = hasExt(VK_EXT_IMAGE_COMPRESSION_CONTROL_EXTENSION_NAME);
    const bool hasExtMem = hasExt(VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME);
    const bool hasExtSem = hasExt(VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME);
    out["extensions"] = {
        {"external_memory_win32", hasExtMem},
        {"external_semaphore_win32", hasExtSem},
        {"image_compression_control", hasCompCtrl},
    };

    auto queryFmt = [&](VkFormat fmt, const char* name, VkExternalMemoryHandleTypeFlagBits htype) {
        VkImageCompressionPropertiesEXT normComp{VK_STRUCTURE_TYPE_IMAGE_COMPRESSION_PROPERTIES_EXT};
        VkImageFormatProperties2 normProps{VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2};
        if (hasCompCtrl) normProps.pNext = &normComp;
        VkPhysicalDeviceImageFormatInfo2 normInfo{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2};
        normInfo.format = fmt; normInfo.type = VK_IMAGE_TYPE_2D; normInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
        normInfo.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        VkResult rNorm = vkGetPhysicalDeviceImageFormatProperties2(phys, &normInfo, &normProps);

        VkImageCompressionPropertiesEXT extComp{VK_STRUCTURE_TYPE_IMAGE_COMPRESSION_PROPERTIES_EXT};
        VkExternalImageFormatProperties extProps{VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES};
        VkImageFormatProperties2 imgProps{VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2, &extProps};
        if (hasCompCtrl) extProps.pNext = &extComp;
        VkPhysicalDeviceExternalImageFormatInfo extInfo{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO};
        extInfo.handleType = htype;
        VkPhysicalDeviceImageFormatInfo2 fmtInfo{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2, &extInfo};
        fmtInfo.format = fmt; fmtInfo.type = VK_IMAGE_TYPE_2D; fmtInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
        fmtInfo.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        VkResult rExt = vkGetPhysicalDeviceImageFormatProperties2(phys, &fmtInfo, &imgProps);

        const uint32_t feats = extProps.externalMemoryProperties.externalMemoryFeatures;
        return Json{
            {"format", name},
            {"normal_result", int(rNorm)},
            {"normal_comp_flags", normComp.imageCompressionFlags},
            {"normal_comp_fixed_rate", normComp.imageCompressionFixedRateFlags},
            {"ext_result", int(rExt)},
            {"importable", bool(feats & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT)},
            {"exportable", bool(feats & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT)},
            {"dedicated_only", bool(feats & VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT)},
            {"compatible_handle_types", extProps.externalMemoryProperties.compatibleHandleTypes},
            {"ext_comp_flags", extComp.imageCompressionFlags},
            {"ext_comp_fixed_rate", extComp.imageCompressionFixedRateFlags},
            {"ubwc_query_matches_normal", (extComp.imageCompressionFlags == normComp.imageCompressionFlags)},
        };
    };
    out["format_queries_d3d11_texture"] = {
        queryFmt(VK_FORMAT_R16G16B16A16_SFLOAT, "R16G16B16A16_SFLOAT", VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT),
        queryFmt(VK_FORMAT_B8G8R8A8_UNORM, "B8G8R8A8_UNORM", VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT),
    };
    out["format_queries_d3d12_resource"] = {
        queryFmt(VK_FORMAT_R16G16B16A16_SFLOAT, "R16G16B16A16_SFLOAT", VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT),
        queryFmt(VK_FORMAT_B8G8R8A8_UNORM, "B8G8R8A8_UNORM", VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT),
    };

    // Real silicon import test: create SHARED_DISPLAYABLE D3D11 FP16 & BGRA8 textures, import into Vulkan,
    // and inspect vkGetImageSubresourceLayout2 / VkImageCompressionPropertiesEXT!
    float qp = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = 0; qci.queueCount = 1; qci.pQueuePriorities = &qp;
    std::vector<const char*> reqExts;
    if (hasExtMem) reqExts.push_back(VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME);
    if (hasCompCtrl) reqExts.push_back(VK_EXT_IMAGE_COMPRESSION_CONTROL_EXTENSION_NAME);
    VkPhysicalDeviceImageCompressionControlFeaturesEXT cfeat{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_COMPRESSION_CONTROL_FEATURES_EXT};
    cfeat.imageCompressionControl = VK_TRUE;
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, hasCompCtrl ? &cfeat : nullptr};
    dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = uint32_t(reqExts.size()); dci.ppEnabledExtensionNames = reqExts.data();
    VkDevice dev = VK_NULL_HANDLE;
    vk_check(vkCreateDevice(phys, &dci, nullptr, &dev), "vkCreateDevice(query)");

    #define LD(fn) auto fn = reinterpret_cast<PFN_##fn>(vkGetDeviceProcAddr(dev, #fn))
    LD(vkDestroyDevice); LD(vkCreateImage); LD(vkDestroyImage);
    LD(vkGetImageMemoryRequirements); LD(vkAllocateMemory); LD(vkFreeMemory); LD(vkBindImageMemory);
    auto pGetWin32MemProps = reinterpret_cast<PFN_vkGetMemoryWin32HandlePropertiesKHR>(
        vkGetDeviceProcAddr(dev, "vkGetMemoryWin32HandlePropertiesKHR"));
    auto pGetSubres2 = reinterpret_cast<PFN_vkGetImageSubresourceLayout2>(
        vkGetDeviceProcAddr(dev, "vkGetImageSubresourceLayout2"));
    #undef LD
    VkPhysicalDeviceMemoryProperties mp{}; vkGetPhysicalDeviceMemoryProperties(phys, &mp);

    ComPtr<ID3D11Device> d11; ComPtr<ID3D11DeviceContext> d11Ctx;
    hr_check(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                               nullptr, 0, D3D11_SDK_VERSION, &d11, nullptr, &d11Ctx), "D3D11CreateDevice(query)");

    auto testImport = [&](DXGI_FORMAT dFmt, VkFormat vFmt, const char* name) -> Json {
        Json j{{"format", name}};
        D3D11_TEXTURE2D_DESC td{};
        td.Width = UINT(opt.width); td.Height = UINT(opt.height);
        td.MipLevels = td.ArraySize = td.SampleDesc.Count = 1;
        td.Format = dFmt;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        td.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_DISPLAYABLE;
        ComPtr<ID3D11Texture2D> tex;
        HRESULT hr = d11->CreateTexture2D(&td, nullptr, &tex);
        j["d3d11_create_hr"] = int(hr);
        if (FAILED(hr)) return j;
        ComPtr<IDXGIResource1> res1;
        hr = tex.As(&res1);
        HANDLE sh = nullptr;
        if (SUCCEEDED(hr)) hr = res1->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &sh);
        j["create_shared_handle_hr"] = int(hr);
        if (FAILED(hr) || !sh) return j;

        VkMemoryWin32HandlePropertiesKHR hprops{VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR};
        VkResult rhp = pGetWin32MemProps(dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT, sh, &hprops);
        j["vk_handle_props_result"] = int(rhp);
        j["vk_handle_mem_bits"] = hprops.memoryTypeBits;

        VkExternalMemoryImageCreateInfo emi{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
        emi.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT;
        VkImageCreateInfo ici2{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, &emi};
        ici2.imageType = VK_IMAGE_TYPE_2D; ici2.format = vFmt;
        ici2.extent = {uint32_t(opt.width), uint32_t(opt.height), 1};
        ici2.mipLevels = 1; ici2.arrayLayers = 1; ici2.samples = VK_SAMPLE_COUNT_1_BIT;
        ici2.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici2.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        ici2.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkImage img = VK_NULL_HANDLE;
        VkResult rimg = vkCreateImage(dev, &ici2, nullptr, &img);
        j["vk_create_image_result"] = int(rimg);
        if (rimg == VK_SUCCESS) {
            VkMemoryRequirements req{}; vkGetImageMemoryRequirements(dev, img, &req);
            j["mem_req_size"] = req.size;
            VkMemoryDedicatedAllocateInfo dai{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
            dai.image = img;
            VkImportMemoryWin32HandleInfoKHR imi{VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR, &dai};
            imi.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT;
            imi.handle = sh;
            VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &imi};
            mai.allocationSize = req.size;
            mai.memoryTypeIndex = find_mem_type(mp, req.memoryTypeBits & hprops.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            VkDeviceMemory mem = VK_NULL_HANDLE;
            VkResult rmem = vkAllocateMemory(dev, &mai, nullptr, &mem);
            j["vk_import_alloc_result"] = int(rmem);
            if (rmem == VK_SUCCESS) {
                VkResult rbind = vkBindImageMemory(dev, img, mem, 0);
                j["vk_bind_result"] = int(rbind);
                if (rbind == VK_SUCCESS && pGetSubres2 && hasCompCtrl) {
                    VkImageCompressionPropertiesEXT icp{VK_STRUCTURE_TYPE_IMAGE_COMPRESSION_PROPERTIES_EXT};
                    VkSubresourceLayout2 sl2{VK_STRUCTURE_TYPE_SUBRESOURCE_LAYOUT_2, &icp};
                    VkImageSubresource2 sr2{VK_STRUCTURE_TYPE_IMAGE_SUBRESOURCE_2};
                    sr2.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
                    pGetSubres2(dev, img, &sr2, &sl2);
                    j["imported_comp_flags"] = icp.imageCompressionFlags;
                    j["imported_comp_fixed_rate"] = icp.imageCompressionFixedRateFlags;
                }
                vkFreeMemory(dev, mem, nullptr);
            }
            vkDestroyImage(dev, img, nullptr);
        }
        CloseHandle(sh);

        // Compare against a normal non-external OPTIMAL COLOR_ATTACHMENT image!
        VkImageCreateInfo nci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        nci.imageType = VK_IMAGE_TYPE_2D; nci.format = vFmt;
        nci.extent = {uint32_t(opt.width), uint32_t(opt.height), 1};
        nci.mipLevels = 1; nci.arrayLayers = 1; nci.samples = VK_SAMPLE_COUNT_1_BIT;
        nci.tiling = VK_IMAGE_TILING_OPTIMAL;
        nci.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        VkImage nimg = VK_NULL_HANDLE;
        if (vkCreateImage(dev, &nci, nullptr, &nimg) == VK_SUCCESS) {
            VkMemoryRequirements req{}; vkGetImageMemoryRequirements(dev, nimg, &req);
            j["normal_mem_req_size"] = req.size;
            VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            mai.allocationSize = req.size;
            mai.memoryTypeIndex = find_mem_type(mp, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            VkDeviceMemory mem = VK_NULL_HANDLE;
            if (vkAllocateMemory(dev, &mai, nullptr, &mem) == VK_SUCCESS && vkBindImageMemory(dev, nimg, mem, 0) == VK_SUCCESS) {
                if (pGetSubres2 && hasCompCtrl) {
                    VkImageCompressionPropertiesEXT icp{VK_STRUCTURE_TYPE_IMAGE_COMPRESSION_PROPERTIES_EXT};
                    VkSubresourceLayout2 sl2{VK_STRUCTURE_TYPE_SUBRESOURCE_LAYOUT_2, &icp};
                    VkImageSubresource2 sr2{VK_STRUCTURE_TYPE_IMAGE_SUBRESOURCE_2};
                    sr2.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
                    pGetSubres2(dev, nimg, &sr2, &sl2);
                    j["normal_comp_flags"] = icp.imageCompressionFlags;
                    j["normal_comp_fixed_rate"] = icp.imageCompressionFixedRateFlags;
                }
                vkFreeMemory(dev, mem, nullptr);
            }
            vkDestroyImage(dev, nimg, nullptr);
        }
        return j;
    };
    out["shared_displayable_import_tests"] = {
        testImport(DXGI_FORMAT_R16G16B16A16_FLOAT, VK_FORMAT_R16G16B16A16_SFLOAT, "R16G16B16A16_SFLOAT"),
        testImport(DXGI_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_UNORM, "B8G8R8A8_UNORM"),
        testImport(DXGI_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM, "R8G8B8A8_UNORM"),
        testImport(DXGI_FORMAT_R10G10B10A2_UNORM, VK_FORMAT_A2B10G10R10_UNORM_PACK32, "R10G10B10A2_UNORM"),
    };

    // Step 3d one-time check: can a DXGI FLIP_DISCARD swapchain backbuffer be shared with Vulkan directly?
    auto testDxgiBackbuffer = [&](DXGI_FORMAT dFmt, VkFormat vFmt, const char* name) {
        Json dxgiCheck{{"format", name}};
        HWND tmpHwnd = make_window(opt.width, opt.height, false);
        ComPtr<IDXGIFactory4> fac; ComPtr<ID3D12Device> d12; ComPtr<ID3D12CommandQueue> q12;
        hr_check(CreateDXGIFactory1(IID_PPV_ARGS(&fac)), "DXGI fac");
        hr_check(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&d12)), "D3D12 dev");
        D3D12_COMMAND_QUEUE_DESC qd{}; qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        hr_check(d12->CreateCommandQueue(&qd, IID_PPV_ARGS(&q12)), "D3D12 queue");
        DXGI_SWAP_CHAIN_DESC1 scd{};
        scd.Width = UINT(opt.width); scd.Height = UINT(opt.height);
        scd.Format = dFmt; scd.SampleDesc.Count = 1;
        scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        scd.BufferCount = 3;
        scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        ComPtr<IDXGISwapChain1> sc1;
        hr_check(fac->CreateSwapChainForHwnd(q12.Get(), tmpHwnd, &scd, nullptr, nullptr, &sc1), "DXGI sc");
        ComPtr<ID3D12Resource> bb0;
        hr_check(sc1->GetBuffer(0, IID_PPV_ARGS(&bb0)), "DXGI GetBuffer(0)");
        HANDLE bbHandle = nullptr;
        HRESULT hrShare = d12->CreateSharedHandle(bb0.Get(), nullptr, GENERIC_ALL, nullptr, &bbHandle);
        dxgiCheck["backbuffer_create_shared_handle_hr"] = int(hrShare);
        dxgiCheck["backbuffer_shareable_directly"] = SUCCEEDED(hrShare);
        if (SUCCEEDED(hrShare) && bbHandle) {
            VkMemoryWin32HandlePropertiesKHR hprops{VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR};
            VkResult rhp = pGetWin32MemProps(dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT, bbHandle, &hprops);
            dxgiCheck["vk_handle_props_result"] = int(rhp);
            VkExternalMemoryImageCreateInfo emi{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
            emi.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT;
            VkImageCreateInfo ici2{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, &emi};
            ici2.imageType = VK_IMAGE_TYPE_2D; ici2.format = vFmt;
            ici2.extent = {uint32_t(opt.width), uint32_t(opt.height), 1}; ici2.mipLevels = 1; ici2.arrayLayers = 1;
            ici2.samples = VK_SAMPLE_COUNT_1_BIT; ici2.tiling = VK_IMAGE_TILING_OPTIMAL;
            ici2.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
            VkImage bbImg = VK_NULL_HANDLE;
            VkResult rimg = vkCreateImage(dev, &ici2, nullptr, &bbImg);
            dxgiCheck["vk_create_image_result"] = int(rimg);
            if (rimg == VK_SUCCESS && rhp == VK_SUCCESS) {
                VkMemoryRequirements req{}; vkGetImageMemoryRequirements(dev, bbImg, &req);
                dxgiCheck["mem_req_size"] = req.size;
                VkMemoryDedicatedAllocateInfo dai{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO}; dai.image = bbImg;
                VkImportMemoryWin32HandleInfoKHR imi{VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR, &dai};
                imi.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT; imi.handle = bbHandle;
                VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &imi};
                mai.allocationSize = req.size;
                mai.memoryTypeIndex = find_mem_type(mp, req.memoryTypeBits & hprops.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
                VkDeviceMemory bbMem = VK_NULL_HANDLE;
                VkResult rmem = vkAllocateMemory(dev, &mai, nullptr, &bbMem);
                dxgiCheck["vk_import_alloc_result"] = int(rmem);
                if (rmem == VK_SUCCESS) {
                    dxgiCheck["vk_bind_result"] = int(vkBindImageMemory(dev, bbImg, bbMem, 0));
                    vkFreeMemory(dev, bbMem, nullptr);
                }
                vkDestroyImage(dev, bbImg, nullptr);
            }
            CloseHandle(bbHandle);
        }
        DestroyWindow(tmpHwnd);
        return dxgiCheck;
    };
    out["dxgi_backbuffer_share_checks"] = {
        testDxgiBackbuffer(DXGI_FORMAT_R16G16B16A16_FLOAT, VK_FORMAT_R16G16B16A16_SFLOAT, "R16G16B16A16_SFLOAT"),
        testDxgiBackbuffer(DXGI_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_UNORM, "B8G8R8A8_UNORM"),
        testDxgiBackbuffer(DXGI_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM, "R8G8B8A8_UNORM"),
    };

    vkDestroyDevice(dev, nullptr);
    vkDestroyInstance(inst, nullptr);
    FreeLibrary(vkLib);
    return out;
}

void write_probe_json(const std::string& path, const Options& opt, int64_t qpc_start, int64_t qpc_end,
                      const std::vector<Row>& rows, double contender_ms,
                      const Json& extra) {
    auto r3 = [](double v) -> double { return (v < -0.5) ? -1.0 : std::round(v * 1000.0) * 0.001; };
    Json j;
    j["mode"] = opt.mode;
    j["hdr"] = opt.hdr;
    j["comp"] = opt.comp;
    j["pid"] = opt.pid;
    j["images"] = opt.images;
    j["wait_depth"] = opt.wait_depth;
    j["draw_load"] = opt.draw_load;
    j["width"] = opt.width;
    j["height"] = opt.height;
    j["pace_fps"] = opt.pace_fps;
    j["capture_driven"] = !opt.capture_title.empty();
    j["contend_loops"] = opt.contend_loops;
    j["contender_frame_ms"] = r3(contender_ms);
    j["qpc_frequency"] = g_qpc_hz;
    j["qpc_window"] = {qpc_start, qpc_end};
    for (auto it = extra.begin(); it != extra.end(); ++it) j[it.key()] = it.value();

    Json jrows = Json::array();
    for (const auto& r : rows) {
        jrows.push_back({
            r.present_qpc,
            r3(r.cap_to_submit_ms),
            r3(r.submit_to_gpu_start_ms),
            r3(r.gpu_start_to_end_ms),
            r3(r.submit_to_present_ms),
            r3(r.submit_to_host_complete_ms),
            r3(r.acquire_wait_gpu_ms),
            r3(r.draw_after_acq_ms),
            (r.submit_to_host_complete_ms >= 0.0) ? (std::round(r.draw_end_to_host_complete_ms * 1000.0) * 0.001) : -1.0,
            r.has_source_to_pickup ? Json(std::round(r.source_to_pickup_ms * 1000.0) * 0.001) : Json(nullptr)
        });
    }
    j["frame_stage_split"] = {
        {"columns", {"present_qpc", "cap_to_submit_ms", "submit_to_gpu_start_ms",
                     "gpu_start_to_end_ms", "submit_to_present_ms", "submit_to_host_complete_ms",
                     "acquire_wait_gpu_ms", "recon_after_acq_ms", "draw_end_to_host_complete_ms",
                     "source_to_pickup_ms"}},
        {"rows", std::move(jrows)},
    };
    std::ofstream out(path, std::ios::binary);
    require(out.good(), "failed to open json output");
    out << j.dump(2) << "\n";
}

void print_probe_summary(const char* tag, const std::vector<Row>& rows, const Json& extra) {
    auto stats = [&](auto getter) {
        std::vector<double> v;
        for (const auto& r : rows) {
            double x = getter(r);
            if (std::isfinite(x) && x > -50.0) v.push_back(x);
        }
        if (v.empty()) return std::string("n/a");
        double mean = 0.0; int over10 = 0;
        for (double x : v) { mean += x; if (x > 10.0) ++over10; }
        mean /= double(v.size());
        std::sort(v.begin(), v.end());
        double p50 = v[v.size() / 2];
        double p95 = v[std::min(v.size() - 1, size_t(std::ceil(v.size() * 0.95)) - 1)];
        char buf[128];
        std::snprintf(buf, sizeof(buf), "mean=%.2f p50=%.2f p95=%.2f >10=%.1f%%",
                      mean, p50, p95, 100.0 * double(over10) / double(v.size()));
        return std::string(buf);
    };
    std::printf("[%s] n=%zu | s2g(%s) | gpu(%s) | end2host(%s)",
                tag, rows.size(),
                stats([](const Row& r){ return r.submit_to_gpu_start_ms; }).c_str(),
                stats([](const Row& r){ return r.gpu_start_to_end_ms; }).c_str(),
                stats([](const Row& r){ return r.submit_to_host_complete_ms >= 0 ? r.draw_end_to_host_complete_ms : -100.0; }).c_str());
    if (extra.contains("comp_summary")) {
        const auto& cs = extra["comp_summary"];
        std::printf(" | comp_iflip=%.1f%% drawEnd2compDisp=%.2fms(p95=%.2f) premature=%d",
                    cs.value("independent_flip_pct", 0.0),
                    cs.value("draw_end_to_displayed_mean_ms", -1.0),
                    cs.value("draw_end_to_displayed_p95_ms", -1.0),
                    cs.value("premature_displays", 0));
    }
    if (extra.contains("copy_gpu_ms_mean")) {
        std::printf(" | copy_gpu=%.2fms", extra.value("copy_gpu_ms_mean", -1.0));
    }
    if (extra.contains("pattern_verify")) {
        std::printf(" | pattern_ok=%d/%d", extra["pattern_verify"].value("passed", 0), extra["pattern_verify"].value("checked", 0));
    }
    std::printf("\n");
    std::fflush(stdout);
}

// ============================================================================================
// Vulkan Swapchain Modes: vkswapchain | vk_hostwait_q0 (Step 3b) | vk_hostwait_q1 (Step 3b)
// ============================================================================================
void run_vulkan_swapchain_modes(const Options& opt, HWND hwnd, FramePacer& pacer, double contender_ms) {
    const bool host_wait_mode = (opt.mode == "vk_hostwait_q0" || opt.mode == "vk_hostwait_q1");
    const bool use_second_q = (opt.mode == "vk_hostwait_q1");
    const double qms = 1000.0 / double(g_qpc_hz);

    HMODULE vkLib = LoadLibraryW(L"vulkan-1.dll");
    require(vkLib != nullptr, "LoadLibrary(vulkan-1.dll)");
    auto gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(vkLib, "vkGetInstanceProcAddr"));
    auto vkCreateInstance = reinterpret_cast<PFN_vkCreateInstance>(gipa(nullptr, "vkCreateInstance"));
    auto vkEnumInstExt = reinterpret_cast<PFN_vkEnumerateInstanceExtensionProperties>(gipa(nullptr, "vkEnumerateInstanceExtensionProperties"));
    auto vkEnumLayers = reinterpret_cast<PFN_vkEnumerateInstanceLayerProperties>(gipa(nullptr, "vkEnumerateInstanceLayerProperties"));

    uint32_t iec = 0; vkEnumInstExt(nullptr, &iec, nullptr);
    std::vector<VkExtensionProperties> iexts(iec); vkEnumInstExt(nullptr, &iec, iexts.data());
    auto hasIExt = [&](const char* n) { for (const auto& e : iexts) if (std::strcmp(e.extensionName, n) == 0) return true; return false; };
    std::vector<const char*> reqIExts = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_EXTENSION_NAME};
    if (hasIExt(VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME)) reqIExts.push_back(VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME);
    if (hasIExt(VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME)) reqIExts.push_back(VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME);

    std::vector<const char*> reqLayers;
    bool validationActive = false;
    if (opt.validate) {
        uint32_t lc = 0; vkEnumLayers(&lc, nullptr);
        std::vector<VkLayerProperties> lp(lc); vkEnumLayers(&lc, lp.data());
        for (const auto& l : lp) {
            if (std::strcmp(l.layerName, "VK_LAYER_KHRONOS_validation") == 0) {
                reqLayers.push_back("VK_LAYER_KHRONOS_validation");
                validationActive = true;
                break;
            }
        }
    }

    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO}; app.apiVersion = VK_API_VERSION_1_4;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    ici.enabledLayerCount = uint32_t(reqLayers.size()); ici.ppEnabledLayerNames = reqLayers.data();
    ici.enabledExtensionCount = uint32_t(reqIExts.size()); ici.ppEnabledExtensionNames = reqIExts.data();
    VkInstance inst = VK_NULL_HANDLE;
    vk_check(vkCreateInstance(&ici, nullptr, &inst), "vkCreateInstance");

    #define LI(fn) auto fn = reinterpret_cast<PFN_##fn>(gipa(inst, #fn))
    LI(vkDestroyInstance); LI(vkEnumeratePhysicalDevices); LI(vkGetPhysicalDeviceProperties);
    LI(vkGetPhysicalDeviceQueueFamilyProperties); LI(vkEnumerateDeviceExtensionProperties);
    LI(vkCreateWin32SurfaceKHR); LI(vkDestroySurfaceKHR);
    LI(vkGetPhysicalDeviceSurfaceSupportKHR); LI(vkGetPhysicalDeviceSurfaceCapabilitiesKHR);
    LI(vkCreateDevice); LI(vkGetDeviceProcAddr);
    #undef LI

    uint32_t pdc = 0; vkEnumeratePhysicalDevices(inst, &pdc, nullptr);
    std::vector<VkPhysicalDevice> pds(pdc); vkEnumeratePhysicalDevices(inst, &pdc, pds.data());
    VkPhysicalDevice phys = pds[0];
    VkPhysicalDeviceProperties props{}; vkGetPhysicalDeviceProperties(phys, &props);
    const double tickMs = double(props.limits.timestampPeriod) * 1e-6;

    VkWin32SurfaceCreateInfoKHR sci{VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR};
    sci.hinstance = GetModuleHandleW(nullptr); sci.hwnd = hwnd;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    vk_check(vkCreateWin32SurfaceKHR(inst, &sci, nullptr, &surface), "vkCreateWin32SurfaceKHR");

    uint32_t qfc = 0; vkGetPhysicalDeviceQueueFamilyProperties(phys, &qfc, nullptr);
    std::vector<VkQueueFamilyProperties> qfps(qfc); vkGetPhysicalDeviceQueueFamilyProperties(phys, &qfc, qfps.data());
    uint32_t gfxFam = 0, tsBits = 64;
    for (uint32_t i = 0; i < qfc; ++i) {
        VkBool32 sup = VK_FALSE;
        vkGetPhysicalDeviceSurfaceSupportKHR(phys, i, surface, &sup);
        if ((qfps[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && sup) { gfxFam = i; tsBits = qfps[i].timestampValidBits; break; }
    }
    const uint64_t tsMask = (tsBits >= 64) ? ~0ull : ((1ull << tsBits) - 1ull);
    const uint32_t wantQueues = (use_second_q && qfps[gfxFam].queueCount >= 2) ? 2u : 1u;
    require(!use_second_q || wantQueues == 2u, "qf0 has fewer than 2 queues for vk_hostwait_q1");

    uint32_t dec = 0; vkEnumerateDeviceExtensionProperties(phys, nullptr, &dec, nullptr);
    std::vector<VkExtensionProperties> dexts(dec); vkEnumerateDeviceExtensionProperties(phys, nullptr, &dec, dexts.data());
    auto hasDExt = [&](const char* n) { for (const auto& e : dexts) if (std::strcmp(e.extensionName, n) == 0) return true; return false; };

    std::vector<const char*> reqDExts = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    const bool hasCalTs = hasDExt(VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME);
    if (hasCalTs) reqDExts.push_back(VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME);
    const bool hasPid2 = opt.pid && hasDExt(VK_KHR_PRESENT_ID_2_EXTENSION_NAME);
    const bool hasPw2 = opt.pid && hasDExt(VK_KHR_PRESENT_WAIT_2_EXTENSION_NAME);
    if (hasPid2) reqDExts.push_back(VK_KHR_PRESENT_ID_2_EXTENSION_NAME);
    if (hasPw2) reqDExts.push_back(VK_KHR_PRESENT_WAIT_2_EXTENSION_NAME);
    const bool hasComp = opt.comp && hasDExt(VK_EXT_IMAGE_COMPRESSION_CONTROL_EXTENSION_NAME) &&
                         hasDExt(VK_EXT_IMAGE_COMPRESSION_CONTROL_SWAPCHAIN_EXTENSION_NAME);
    if (hasComp) {
        reqDExts.push_back(VK_EXT_IMAGE_COMPRESSION_CONTROL_EXTENSION_NAME);
        reqDExts.push_back(VK_EXT_IMAGE_COMPRESSION_CONTROL_SWAPCHAIN_EXTENSION_NAME);
    }
    const bool hasFse = hasDExt(VK_EXT_FULL_SCREEN_EXCLUSIVE_EXTENSION_NAME);
    if (hasFse) reqDExts.push_back(VK_EXT_FULL_SCREEN_EXCLUSIVE_EXTENSION_NAME);

    VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    f12.timelineSemaphore = VK_TRUE;
    VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, &f12};
    f13.synchronization2 = VK_TRUE; f13.dynamicRendering = VK_TRUE;
    void* pNextFeat = &f13;
    VkPhysicalDevicePresentId2FeaturesKHR pid2Feat{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_2_FEATURES_KHR};
    if (hasPid2) { pid2Feat.presentId2 = VK_TRUE; pid2Feat.pNext = pNextFeat; pNextFeat = &pid2Feat; }
    VkPhysicalDevicePresentWait2FeaturesKHR pw2Feat{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_2_FEATURES_KHR};
    if (hasPw2) { pw2Feat.presentWait2 = VK_TRUE; pw2Feat.pNext = pNextFeat; pNextFeat = &pw2Feat; }
    VkPhysicalDeviceImageCompressionControlFeaturesEXT compFeat{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_COMPRESSION_CONTROL_FEATURES_EXT};
    if (hasComp) { compFeat.imageCompressionControl = VK_TRUE; compFeat.pNext = pNextFeat; pNextFeat = &compFeat; }
    VkPhysicalDeviceImageCompressionControlSwapchainFeaturesEXT scCompFeat{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_COMPRESSION_CONTROL_SWAPCHAIN_FEATURES_EXT};
    if (hasComp) { scCompFeat.imageCompressionControlSwapchain = VK_TRUE; scCompFeat.pNext = pNextFeat; pNextFeat = &scCompFeat; }

    float qprios[2] = {1.0f, 1.0f};
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = gfxFam; qci.queueCount = wantQueues; qci.pQueuePriorities = qprios;
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, pNextFeat};
    dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = uint32_t(reqDExts.size()); dci.ppEnabledExtensionNames = reqDExts.data();
    VkDevice dev = VK_NULL_HANDLE;
    vk_check(vkCreateDevice(phys, &dci, nullptr, &dev), "vkCreateDevice");

    #define LD(fn) auto fn = reinterpret_cast<PFN_##fn>(vkGetDeviceProcAddr(dev, #fn))
    LD(vkDestroyDevice); LD(vkDeviceWaitIdle); LD(vkGetDeviceQueue);
    LD(vkCreateSwapchainKHR); LD(vkDestroySwapchainKHR); LD(vkGetSwapchainImagesKHR);
    LD(vkAcquireNextImageKHR); LD(vkQueuePresentKHR);
    LD(vkCreateImageView); LD(vkDestroyImageView);
    LD(vkCreateCommandPool); LD(vkDestroyCommandPool);
    LD(vkAllocateCommandBuffers); LD(vkResetCommandBuffer); LD(vkBeginCommandBuffer); LD(vkEndCommandBuffer);
    LD(vkQueueSubmit2); LD(vkCreateSemaphore); LD(vkDestroySemaphore); LD(vkWaitSemaphores);
    LD(vkCreateFence); LD(vkDestroyFence); LD(vkWaitForFences); LD(vkResetFences);
    LD(vkCreateQueryPool); LD(vkDestroyQueryPool); LD(vkGetQueryPoolResults);
    LD(vkCmdResetQueryPool); LD(vkCmdWriteTimestamp2); LD(vkCmdPipelineBarrier2);
    LD(vkCmdBeginRendering); LD(vkCmdEndRendering);
    LD(vkCmdBindPipeline); LD(vkCmdSetViewport); LD(vkCmdSetScissor); LD(vkCmdPushConstants); LD(vkCmdDraw);
    auto pWaitForPresent2 = hasPw2 ? reinterpret_cast<PFN_vkWaitForPresent2KHR>(vkGetDeviceProcAddr(dev, "vkWaitForPresent2KHR")) : nullptr;
    auto pGetCalTs = hasCalTs ? reinterpret_cast<PFN_vkGetCalibratedTimestampsKHR>(vkGetDeviceProcAddr(dev, "vkGetCalibratedTimestampsKHR")) : nullptr;
    #undef LD

    VkQueue drawQueue = VK_NULL_HANDLE, presentQueue = VK_NULL_HANDLE;
    vkGetDeviceQueue(dev, gfxFam, 0, &drawQueue);
    vkGetDeviceQueue(dev, gfxFam, use_second_q ? 1 : 0, &presentQueue);

    hexen::vk_clock::CalibratedClock clk;
    clk.configure(tickMs, tsMask, qms, 500.0);
    auto refreshClk = [&](bool force) {
        if (!pGetCalTs) return;
        const double now = now_ms();
        if (!force && !clk.needs_refresh(now)) return;
        VkCalibratedTimestampInfoKHR infos[2]{
            {VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR, nullptr, VK_TIME_DOMAIN_DEVICE_KHR},
            {VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR, nullptr, VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR},
        };
        uint64_t ts[2]{}; uint64_t maxDev = 0;
        if (pGetCalTs(dev, 2, infos, ts, &maxDev) == VK_SUCCESS) clk.update(ts[0], ts[1], maxDev, now);
    };
    refreshClk(true);

    VkSurfaceCapabilitiesKHR scaps{}; vkGetPhysicalDeviceSurfaceCapabilitiesKHR(phys, surface, &scaps);
    uint32_t minImgs = std::max(uint32_t(opt.images), scaps.minImageCount);
    if (scaps.maxImageCount > 0) minImgs = std::min(minImgs, scaps.maxImageCount);
    VkFormat fmt = opt.hdr ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_B8G8R8A8_UNORM;
    VkColorSpaceKHR csp = opt.hdr ? VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT : VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;

    VkImageCompressionControlEXT scComp{VK_STRUCTURE_TYPE_IMAGE_COMPRESSION_CONTROL_EXT};
    scComp.flags = VK_IMAGE_COMPRESSION_DEFAULT_EXT;
    VkSurfaceFullScreenExclusiveInfoEXT fsEx{VK_STRUCTURE_TYPE_SURFACE_FULL_SCREEN_EXCLUSIVE_INFO_EXT};
    fsEx.fullScreenExclusive = VK_FULL_SCREEN_EXCLUSIVE_DISALLOWED_EXT;
    VkSwapchainCreateInfoKHR sc{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    if (hasComp) { scComp.pNext = const_cast<void*>(sc.pNext); sc.pNext = &scComp; }
    if (hasFse) { fsEx.pNext = const_cast<void*>(sc.pNext); sc.pNext = &fsEx; }
    if (hasPid2) sc.flags |= VK_SWAPCHAIN_CREATE_PRESENT_ID_2_BIT_KHR;
    if (hasPw2) sc.flags |= VK_SWAPCHAIN_CREATE_PRESENT_WAIT_2_BIT_KHR;
    sc.surface = surface; sc.minImageCount = minImgs; sc.imageFormat = fmt; sc.imageColorSpace = csp;
    sc.imageExtent = {uint32_t(opt.width), uint32_t(opt.height)};
    sc.imageArrayLayers = 1; sc.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    sc.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    sc.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    sc.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    sc.presentMode = VK_PRESENT_MODE_FIFO_KHR; sc.clipped = VK_TRUE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    vk_check(vkCreateSwapchainKHR(dev, &sc, nullptr, &swapchain), "vkCreateSwapchainKHR");

    uint32_t imgCount = 0; vkGetSwapchainImagesKHR(dev, swapchain, &imgCount, nullptr);
    std::vector<VkImage> imgs(imgCount); vkGetSwapchainImagesKHR(dev, swapchain, &imgCount, imgs.data());
    std::vector<VkImageView> views(imgCount);
    std::vector<VkSemaphore> renderDone(imgCount);
    for (uint32_t i = 0; i < imgCount; ++i) {
        VkImageViewCreateInfo iv{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        iv.image = imgs[i]; iv.viewType = VK_IMAGE_VIEW_TYPE_2D; iv.format = fmt;
        iv.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vk_check(vkCreateImageView(dev, &iv, nullptr, &views[i]), "vkCreateImageView");
        VkSemaphoreCreateInfo sm{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        vk_check(vkCreateSemaphore(dev, &sm, nullptr, &renderDone[i]), "renderDone");
    }

    VkLoadPipeline loadPipe;
    if (opt.draw_load > 0) loadPipe.create(dev, vkGetDeviceProcAddr, fmt);

    constexpr int kSlots = 4;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, gfxFam};
    vk_check(vkCreateCommandPool(dev, &cpci, nullptr, &pool), "vkCreateCommandPool");
    VkCommandBuffer cmds[kSlots]{};
    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, kSlots};
    vk_check(vkAllocateCommandBuffers(dev, &cbai, cmds), "vkAllocateCommandBuffers");
    VkFence fences[kSlots]{}; VkSemaphore imgAvail[kSlots]{};
    for (int i = 0; i < kSlots; ++i) {
        VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, VK_FENCE_CREATE_SIGNALED_BIT};
        vk_check(vkCreateFence(dev, &fci, nullptr, &fences[i]), "vkCreateFence");
        VkSemaphoreCreateInfo sm{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        vk_check(vkCreateSemaphore(dev, &sm, nullptr, &imgAvail[i]), "imgAvail");
    }
    VkQueryPool qpool = VK_NULL_HANDLE;
    VkQueryPoolCreateInfo qpci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, nullptr, 0, VK_QUERY_TYPE_TIMESTAMP, kSlots * 4, 0};
    vk_check(vkCreateQueryPool(dev, &qpci, nullptr, &qpool), "vkCreateQueryPool");

    VkSemaphoreTypeCreateInfo dst{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, nullptr, VK_SEMAPHORE_TYPE_TIMELINE, 0};
    VkSemaphoreCreateInfo dsci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &dst};
    VkSemaphore drawDoneSem = VK_NULL_HANDLE;
    vk_check(vkCreateSemaphore(dev, &dsci, nullptr, &drawDoneSem), "drawDoneSem");

    // In host_wait_mode (Step 3b), the presenter thread waits on drawDoneSem and then calls
    // vkQueuePresentKHR with waitSemaphoreCount = 0! Otherwise it only watches drawDoneSem.
    struct WorkItem {
        uint64_t ticket = 0;
        double submitWallMs = 0.0;
        uint32_t imgIdx = 0;
        uint64_t presentId = 0;
    };
    std::mutex qmu, rmu, queueMu;
    std::condition_variable qcv, spaceCv;
    std::deque<WorkItem> wq;
    std::unordered_map<uint64_t, double> hostCompleteMap;
    std::unordered_map<uint64_t, int64_t> asyncPresentQpcMap;
    bool wquit = false;
    std::atomic<int> inFlightHandovers{0};

    std::thread presenter([&]() {
        for (;;) {
            WorkItem it{};
            {
                std::unique_lock<std::mutex> lk(qmu);
                qcv.wait(lk, [&]() { return wquit || !wq.empty(); });
                if (wquit && wq.empty()) return;
                it = wq.front(); wq.pop_front();
            }
            VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, nullptr, 0, 1, &drawDoneSem, &it.ticket};
            if (vkWaitSemaphores(dev, &wi, 500000000ull) == VK_SUCCESS) {
                const double svc = std::max(0.0, now_ms() - it.submitWallMs);
                {
                    std::lock_guard<std::mutex> rlk(rmu);
                    hostCompleteMap[it.ticket] = svc;
                }
                if (host_wait_mode) {
                    // Step 3b: Vulkan 1.4 §7.4 / §7.10 / §34.7 — host wait on drawDoneSem (signaled at
                    // ALL_COMMANDS_BIT after PRESENT_SRC_KHR transition) establishes execution & memory
                    // happens-before, so waitSemaphoreCount = 0 is spec-valid.
                    VkPresentId2KHR pid2{VK_STRUCTURE_TYPE_PRESENT_ID_2_KHR, nullptr, 1, &it.presentId};
                    VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
                    if (hasPid2) pi.pNext = &pid2;
                    pi.waitSemaphoreCount = 0;
                    pi.pWaitSemaphores = nullptr;
                    pi.swapchainCount = 1; pi.pSwapchains = &swapchain;
                    pi.pImageIndices = &it.imgIdx;
                    const int64_t pq = qpc_now();
                    if (!use_second_q) {
                        std::lock_guard<std::mutex> qlk(queueMu);
                        vkQueuePresentKHR(presentQueue, &pi);
                    } else {
                        vkQueuePresentKHR(presentQueue, &pi);
                    }
                    std::lock_guard<std::mutex> rlk(rmu);
                    asyncPresentQpcMap[it.ticket] = pq;
                }
            }
            if (host_wait_mode) {
                inFlightHandovers.fetch_sub(1, std::memory_order_acq_rel);
                spaceCv.notify_all();
            }
        }
    });

    struct PendingSlot {
        bool valid = false, record = false, has_s2p = false;
        uint64_t submitTick = 0, ticket = 0;
        double pickupMs = 0.0, submitWallMs = 0.0, s2pMs = 0.0;
        int64_t presentQpc = 0;
    } pend[kSlots]{};

    std::vector<Row> rows;
    auto harvest = [&](int slot) {
        auto& p = pend[slot];
        if (!p.valid) return;
        p.valid = false;
        if (!p.record) return;
        uint64_t ts[4]{};
        if (vkGetQueryPoolResults(dev, qpool, uint32_t(slot * 4), 4, sizeof(ts), ts, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
            auto span = [&](uint64_t a, uint64_t b) { return double((b - a) & tsMask) * tickMs; };
            const auto tm = clk.compute_submit_timing(p.submitTick, ts[0], ts[3]);
            if (tm.valid) {
                int64_t pq = p.presentQpc;
                if (host_wait_mode) {
                    std::lock_guard<std::mutex> rlk(rmu);
                    auto pit = asyncPresentQpcMap.find(p.ticket);
                    if (pit != asyncPresentQpcMap.end()) pq = pit->second;
                }
                Row r{};
                r.present_qpc = pq;
                r.cap_to_submit_ms = std::max(0.0, p.submitWallMs - p.pickupMs);
                r.submit_to_gpu_start_ms = tm.queue_wait_ms;
                r.gpu_start_to_end_ms = tm.gpu_exec_ms;
                r.submit_to_present_ms = double(pq) * qms - p.submitWallMs;
                r.acquire_wait_gpu_ms = span(ts[0], ts[1]);
                r.draw_after_acq_ms = span(ts[1], ts[2]);
                r.has_source_to_pickup = p.has_s2p;
                r.source_to_pickup_ms = p.s2pMs;
                r.ticket = p.ticket;
                r.draw_end_wall_ms = p.submitWallMs + tm.queue_wait_ms + tm.gpu_exec_ms;
                rows.push_back(r);
            }
        }
    };

    const double tBoot = now_ms();
    const double tRecStart = tBoot + opt.warmup_s * 1000.0;
    const double tEnd = tRecStart + opt.seconds * 1000.0;
    int64_t qpcStart = 0, qpcEnd = 0;
    uint64_t presentId = 0, drawSeq = 0;
    uint32_t frame = 0;

    while (now_ms() < tEnd) {
        pump_messages();
        double pickupMs = 0.0, s2pMs = 0.0; bool hasS2p = false;
        if (!pacer.wait_next(pickupMs, hasS2p, s2pMs)) continue;

        if (host_wait_mode) {
            // Allow 2 handovers in flight concurrently (depth 2).
            std::unique_lock<std::mutex> lk(qmu);
            spaceCv.wait_for(lk, std::chrono::milliseconds(250), [&]() { return inFlightHandovers.load() < 2; });
        }
        const int slot = int(frame % kSlots);
        vkWaitForFences(dev, 1, &fences[slot], VK_TRUE, 2000000000ull);
        harvest(slot);
        vkResetFences(dev, 1, &fences[slot]);

        if (!host_wait_mode && pWaitForPresent2 && opt.wait_depth > 0 && presentId >= uint64_t(opt.wait_depth)) {
            VkPresentWait2InfoKHR pwi{VK_STRUCTURE_TYPE_PRESENT_WAIT_2_INFO_KHR};
            pwi.presentId = presentId - uint64_t(opt.wait_depth - 1);
            pwi.timeout = 250000000ull;
            pWaitForPresent2(dev, swapchain, &pwi);
        }

        uint32_t imgIdx = 0;
        VkResult ar = vkAcquireNextImageKHR(dev, swapchain, 250000000ull, imgAvail[slot], VK_NULL_HANDLE, &imgIdx);
        if (ar != VK_SUCCESS && ar != VK_SUBOPTIMAL_KHR) continue;

        VkCommandBuffer cmd = cmds[slot];
        vkResetCommandBuffer(cmd, 0);
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        vkBeginCommandBuffer(cmd, &bi);
        vkCmdResetQueryPool(cmd, qpool, uint32_t(slot * 4), 4);
        vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, qpool, uint32_t(slot * 4 + 0));

        VkImageMemoryBarrier2 scPre{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        scPre.srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        scPre.dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        scPre.dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        scPre.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED; scPre.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        scPre.image = imgs[imgIdx]; scPre.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkDependencyInfo preDep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0, 0, nullptr, 0, nullptr, 1, &scPre};
        vkCmdPipelineBarrier2(cmd, &preDep);
        vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, qpool, uint32_t(slot * 4 + 1));

        VkRenderingAttachmentInfo ca{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        ca.imageView = views[imgIdx]; ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ca.loadOp = (opt.draw_load > 0) ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : VK_ATTACHMENT_LOAD_OP_CLEAR;
        ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        ca.clearValue.color = {{0.04f + 0.02f * float(frame & 7), 0.06f, 0.10f, 1.0f}};
        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea = {{0, 0}, {uint32_t(opt.width), uint32_t(opt.height)}};
        ri.layerCount = 1; ri.colorAttachmentCount = 1; ri.pColorAttachments = &ca;
        vkCmdBeginRendering(cmd, &ri);
        if (opt.draw_load > 0) {
            VkViewport vp{0.0f, 0.0f, float(opt.width), float(opt.height), 0.0f, 1.0f};
            VkRect2D scRect{{0, 0}, {uint32_t(opt.width), uint32_t(opt.height)}};
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, loadPipe.pipe);
            vkCmdSetViewport(cmd, 0, 1, &vp);
            vkCmdSetScissor(cmd, 0, 1, &scRect);
            uint32_t pc[4] = {frame + 1u, opt.draw_load, uint32_t(opt.width), uint32_t(opt.height)};
            vkCmdPushConstants(cmd, loadPipe.layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc), pc);
            vkCmdDraw(cmd, 3, 1, 0, 0);
        }
        vkCmdEndRendering(cmd);
        vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, qpool, uint32_t(slot * 4 + 2));

        VkImageMemoryBarrier2 scPost{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        scPost.srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        scPost.srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        scPost.dstStageMask = VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT;
        scPost.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL; scPost.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        scPost.image = imgs[imgIdx]; scPost.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkDependencyInfo postDep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0, 0, nullptr, 0, nullptr, 1, &scPost};
        vkCmdPipelineBarrier2(cmd, &postDep);
        vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, qpool, uint32_t(slot * 4 + 3));
        vkEndCommandBuffer(cmd);

        refreshClk(false);
        const uint64_t ticket = ++drawSeq;
        VkSemaphoreSubmitInfo waitInfo{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, imgAvail[slot], 0,
            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, 0};
        VkCommandBufferSubmitInfo cbs{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, cmd, 0};
        VkSemaphoreSubmitInfo sigs[2]{};
        uint32_t scCnt = 0;
        if (!host_wait_mode) {
            sigs[scCnt++] = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, renderDone[imgIdx], 0, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, 0};
        }
        sigs[scCnt++] = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, drawDoneSem, ticket, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0};
        VkSubmitInfo2 sub{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
        sub.waitSemaphoreInfoCount = 1; sub.pWaitSemaphoreInfos = &waitInfo;
        sub.commandBufferInfoCount = 1; sub.pCommandBufferInfos = &cbs;
        sub.signalSemaphoreInfoCount = scCnt; sub.pSignalSemaphoreInfos = sigs;

        const int64_t subQpc = qpc_now();
        const double subWallMs = double(subQpc) * qms;
        if (host_wait_mode && !use_second_q) {
            std::lock_guard<std::mutex> qlk(queueMu);
            vk_check(vkQueueSubmit2(drawQueue, 1, &sub, fences[slot]), "vkQueueSubmit2");
        } else {
            vk_check(vkQueueSubmit2(drawQueue, 1, &sub, fences[slot]), "vkQueueSubmit2");
        }

        ++presentId;
        int64_t presQpc = subQpc;
        if (host_wait_mode) {
            inFlightHandovers.fetch_add(1, std::memory_order_acq_rel);
            {
                std::lock_guard<std::mutex> lk(qmu);
                wq.push_back({ticket, subWallMs, imgIdx, presentId});
            }
            qcv.notify_one();
        } else {
            {
                std::lock_guard<std::mutex> lk(qmu);
                wq.push_back({ticket, subWallMs, imgIdx, presentId});
            }
            qcv.notify_one();
            VkPresentId2KHR pid2{VK_STRUCTURE_TYPE_PRESENT_ID_2_KHR, nullptr, 1, &presentId};
            VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
            if (hasPid2) pi.pNext = &pid2;
            pi.waitSemaphoreCount = 1; pi.pWaitSemaphores = &renderDone[imgIdx];
            pi.swapchainCount = 1; pi.pSwapchains = &swapchain; pi.pImageIndices = &imgIdx;
            presQpc = qpc_now();
            vkQueuePresentKHR(presentQueue, &pi);
        }

        const bool inWin = (subWallMs >= tRecStart);
        if (inWin) {
            if (qpcStart == 0) qpcStart = presQpc;
            qpcEnd = presQpc;
        }
        pend[slot] = {true, inWin, hasS2p, uint64_t(subQpc), ticket, pickupMs, subWallMs, s2pMs, presQpc};
        ++frame;
    }

    {
        std::lock_guard<std::mutex> lk(qmu);
        wquit = true;
    }
    qcv.notify_all();
    presenter.join();
    vkDeviceWaitIdle(dev);
    for (int i = 0; i < kSlots; ++i) harvest(i);

    // Compute exact QPC window from actual present_qpc values (so PresentMon coverage matches 1:1)
    int64_t minPq = 0, maxPq = 0;
    {
        std::lock_guard<std::mutex> rlk(rmu);
        for (auto& r : rows) {
            auto it = hostCompleteMap.find(r.ticket);
            if (it != hostCompleteMap.end()) {
                r.submit_to_host_complete_ms = it->second;
                r.draw_end_to_host_complete_ms = it->second - (r.submit_to_gpu_start_ms + r.gpu_start_to_end_ms);
            }
            if (host_wait_mode) {
                auto pit = asyncPresentQpcMap.find(r.ticket);
                if (pit != asyncPresentQpcMap.end() && pit->second > 0) {
                    r.present_qpc = pit->second;
                    const double subWall = r.draw_end_wall_ms - r.submit_to_gpu_start_ms - r.gpu_start_to_end_ms;
                    r.submit_to_present_ms = double(r.present_qpc) * qms - subWall;
                }
            }
            if (r.present_qpc > 0) {
                if (minPq == 0 || r.present_qpc < minPq) minPq = r.present_qpc;
                if (r.present_qpc > maxPq) maxPq = r.present_qpc;
            }
        }
    }
    if (minPq > 0 && maxPq > minPq) { qpcStart = minPq - g_qpc_hz / 20; qpcEnd = maxPq + g_qpc_hz / 20; }

    Json extra{{"validation_active", validationActive}, {"second_queue_used", use_second_q},
               {"wgc_frames", pacer.wgc_frames}, {"wgc_dropped", pacer.wgc_dropped}};
    print_probe_summary(opt.mode.c_str(), rows, extra);
    if (!opt.json_path.empty()) write_probe_json(opt.json_path, opt, qpcStart, qpcEnd, rows, contender_ms, extra);

    if (opt.draw_load > 0) loadPipe.destroy(dev, vkGetDeviceProcAddr);
    vkDestroySemaphore(dev, drawDoneSem, nullptr);
    vkDestroyQueryPool(dev, qpool, nullptr);
    for (int i = 0; i < kSlots; ++i) { vkDestroyFence(dev, fences[i], nullptr); vkDestroySemaphore(dev, imgAvail[i], nullptr); }
    vkDestroyCommandPool(dev, pool, nullptr);
    for (uint32_t i = 0; i < imgCount; ++i) { vkDestroyImageView(dev, views[i], nullptr); vkDestroySemaphore(dev, renderDone[i], nullptr); }
    vkDestroySwapchainKHR(dev, swapchain, nullptr);
    vkDestroyDevice(dev, nullptr);
    vkDestroySurfaceKHR(inst, surface, nullptr);
    vkDestroyInstance(inst, nullptr);
    FreeLibrary(vkLib);
}

// ============================================================================================
// Step 3c Composition Swapchain: comp_cpu | comp_gpu (2 in-flight, dedicated presenter thread)
// ============================================================================================
void run_comp_swapchain_modes(const Options& opt, HWND hwnd, FramePacer& pacer, double contender_ms) {
#ifndef HEXEN_PRESENTATION_SDK
    (void)opt; (void)hwnd; (void)pacer; (void)contender_ms;
    throw std::runtime_error("Rebuild with -Iresults/comp_sdk (Presentation.h) for comp_cpu/comp_gpu");
#else
    const bool gpu_handover = (opt.mode == "comp_gpu");
    const double qms = 1000.0 / double(g_qpc_hz);
    ClockBridge bridge;
    bridge.calibrate_start();

    // 1. D3D11 + DComp + CompositionQueue (reuses native/composition_queue.hpp!)
    ComPtr<ID3D11Device> d11; ComPtr<ID3D11DeviceContext> d11Ctx;
    hr_check(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                               nullptr, 0, D3D11_SDK_VERSION, &d11, nullptr, &d11Ctx), "comp D3D11CreateDevice");
    ComPtr<ID3D11Device5> d11_5; ComPtr<ID3D11DeviceContext4> d11Ctx4;
    hr_check(d11.As(&d11_5), "ID3D11Device5");
    hr_check(d11Ctx.As(&d11Ctx4), "ID3D11DeviceContext4");
    ComPtr<IDXGIDevice> dxgiDev; hr_check(d11.As(&dxgiDev), "IDXGIDevice");
    ComPtr<IDCompositionDevice> dcomp; hr_check(DCompositionCreateDevice(dxgiDev.Get(), IID_PPV_ARGS(&dcomp)), "DCompositionCreateDevice");

    Json compReport;
    CompositionQueue compQ;
    // NOTE: On Adreno X2-90, external B8G8R8A8_UNORM drops UBWC in Vulkan (20,736,000 B vs D3D11 UBWC 20,918,272 B -> black readback!),
    // while R8G8B8A8_UNORM preserves UBWC identically (20,918,272 B == normal) and is natively supported by IPresentationManager & DXGI!
    const DXGI_FORMAT dFmt = opt.hdr ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM;
    compQ.create(d11.Get(), dcomp.Get(), opt.width, opt.height, dFmt, /*displayable=*/true, /*opaque=*/true, compReport);

    ComPtr<IDCompositionTarget> root; ComPtr<IDCompositionVisual> visual;
    hr_check(dcomp->CreateTargetForHwnd(hwnd, TRUE, &root), "CreateTargetForHwnd");
    hr_check(dcomp->CreateVisual(&visual), "CreateVisual");
    hr_check(visual->SetContent(compQ.content.Get()), "SetContent");
    hr_check(root->SetRoot(visual.Get()), "SetRoot");
    hr_check(dcomp->Commit(), "DComp Commit");

    // Optional shared ID3D11Fence for comp_gpu handover
    ComPtr<ID3D11Fence> sharedD11Fence;
    HANDLE sharedFenceHandle = nullptr;
    if (gpu_handover) {
        hr_check(d11_5->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&sharedD11Fence)), "D3D11 CreateFence");
        hr_check(sharedD11Fence->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &sharedFenceHandle), "D3D11 Fence CreateSharedHandle");
    }

    // 2. Vulkan 1.4 headless device importing all 3 SHARED_DISPLAYABLE buffers zero-copy!
    HMODULE vkLib = LoadLibraryW(L"vulkan-1.dll");
    require(vkLib != nullptr, "LoadLibrary(vulkan-1.dll)");
    auto gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(vkLib, "vkGetInstanceProcAddr"));
    auto vkCreateInstance = reinterpret_cast<PFN_vkCreateInstance>(gipa(nullptr, "vkCreateInstance"));
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO}; app.apiVersion = VK_API_VERSION_1_4;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO}; ici.pApplicationInfo = &app;
    VkInstance inst = VK_NULL_HANDLE;
    vk_check(vkCreateInstance(&ici, nullptr, &inst), "vkCreateInstance(comp)");

    #define LI(fn) auto fn = reinterpret_cast<PFN_##fn>(gipa(inst, #fn))
    LI(vkDestroyInstance); LI(vkEnumeratePhysicalDevices); LI(vkGetPhysicalDeviceProperties);
    LI(vkGetPhysicalDeviceQueueFamilyProperties); LI(vkGetPhysicalDeviceMemoryProperties);
    LI(vkEnumerateDeviceExtensionProperties); LI(vkCreateDevice); LI(vkGetDeviceProcAddr);
    #undef LI

    uint32_t pdc = 0; vkEnumeratePhysicalDevices(inst, &pdc, nullptr);
    std::vector<VkPhysicalDevice> pds(pdc); vkEnumeratePhysicalDevices(inst, &pdc, pds.data());
    VkPhysicalDevice phys = pds[0];
    VkPhysicalDeviceProperties props{}; vkGetPhysicalDeviceProperties(phys, &props);
    VkPhysicalDeviceMemoryProperties mp{}; vkGetPhysicalDeviceMemoryProperties(phys, &mp);
    const double tickMs = double(props.limits.timestampPeriod) * 1e-6;

    uint32_t qfc = 0; vkGetPhysicalDeviceQueueFamilyProperties(phys, &qfc, nullptr);
    std::vector<VkQueueFamilyProperties> qfps(qfc); vkGetPhysicalDeviceQueueFamilyProperties(phys, &qfc, qfps.data());
    uint32_t gfxFam = 0, tsBits = 64;
    for (uint32_t i = 0; i < qfc; ++i) {
        if (qfps[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) { gfxFam = i; tsBits = qfps[i].timestampValidBits; break; }
    }
    const uint64_t tsMask = (tsBits >= 64) ? ~0ull : ((1ull << tsBits) - 1ull);

    uint32_t dec = 0; vkEnumerateDeviceExtensionProperties(phys, nullptr, &dec, nullptr);
    std::vector<VkExtensionProperties> dexts(dec); vkEnumerateDeviceExtensionProperties(phys, nullptr, &dec, dexts.data());
    auto hasDExt = [&](const char* n) { for (const auto& e : dexts) if (std::strcmp(e.extensionName, n) == 0) return true; return false; };
    std::vector<const char*> reqDExts = {VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME, VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME};
    const bool hasCalTs = hasDExt(VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME);
    if (hasCalTs) reqDExts.push_back(VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME);

    VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    f12.timelineSemaphore = VK_TRUE;
    VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, &f12};
    f13.synchronization2 = VK_TRUE; f13.dynamicRendering = VK_TRUE;
    float qprio = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, gfxFam, 1, &qprio};
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f13};
    dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = uint32_t(reqDExts.size()); dci.ppEnabledExtensionNames = reqDExts.data();
    VkDevice dev = VK_NULL_HANDLE;
    vk_check(vkCreateDevice(phys, &dci, nullptr, &dev), "vkCreateDevice(comp)");

    #define LD(fn) auto fn = reinterpret_cast<PFN_##fn>(vkGetDeviceProcAddr(dev, #fn))
    LD(vkDestroyDevice); LD(vkDeviceWaitIdle); LD(vkGetDeviceQueue);
    LD(vkCreateImage); LD(vkDestroyImage); LD(vkGetImageMemoryRequirements);
    LD(vkAllocateMemory); LD(vkFreeMemory); LD(vkBindImageMemory);
    LD(vkCreateImageView); LD(vkDestroyImageView);
    LD(vkCreateCommandPool); LD(vkDestroyCommandPool);
    LD(vkAllocateCommandBuffers); LD(vkResetCommandBuffer); LD(vkBeginCommandBuffer); LD(vkEndCommandBuffer);
    LD(vkQueueSubmit2); LD(vkCreateSemaphore); LD(vkDestroySemaphore); LD(vkWaitSemaphores);
    LD(vkCreateFence); LD(vkDestroyFence); LD(vkWaitForFences); LD(vkResetFences);
    LD(vkCreateQueryPool); LD(vkDestroyQueryPool); LD(vkGetQueryPoolResults);
    LD(vkCmdResetQueryPool); LD(vkCmdWriteTimestamp2); LD(vkCmdPipelineBarrier2);
    LD(vkCmdBeginRendering); LD(vkCmdEndRendering);
    LD(vkCmdBindPipeline); LD(vkCmdSetViewport); LD(vkCmdSetScissor); LD(vkCmdPushConstants); LD(vkCmdDraw);
    auto pGetWin32MemProps = reinterpret_cast<PFN_vkGetMemoryWin32HandlePropertiesKHR>(vkGetDeviceProcAddr(dev, "vkGetMemoryWin32HandlePropertiesKHR"));
    auto pImportSemWin32 = reinterpret_cast<PFN_vkImportSemaphoreWin32HandleKHR>(vkGetDeviceProcAddr(dev, "vkImportSemaphoreWin32HandleKHR"));
    auto pGetCalTs = hasCalTs ? reinterpret_cast<PFN_vkGetCalibratedTimestampsKHR>(vkGetDeviceProcAddr(dev, "vkGetCalibratedTimestampsKHR")) : nullptr;
    #undef LD

    VkQueue gfxQ = VK_NULL_HANDLE; vkGetDeviceQueue(dev, gfxFam, 0, &gfxQ);
    hexen::vk_clock::CalibratedClock clk;
    clk.configure(tickMs, tsMask, qms, 500.0);
    auto refreshClk = [&](bool force) {
        if (!pGetCalTs) return;
        const double now = now_ms();
        if (!force && !clk.needs_refresh(now)) return;
        VkCalibratedTimestampInfoKHR infos[2]{
            {VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR, nullptr, VK_TIME_DOMAIN_DEVICE_KHR},
            {VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR, nullptr, VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR},
        };
        uint64_t ts[2]{}; uint64_t maxDev = 0;
        if (pGetCalTs(dev, 2, infos, ts, &maxDev) == VK_SUCCESS) clk.update(ts[0], ts[1], maxDev, now);
    };
    refreshClk(true);

    const VkFormat vFmt = opt.hdr ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_R8G8B8A8_UNORM;
    constexpr int kBufs = int(CompositionQueue::count);
    VkImage sharedImgs[kBufs]{}; VkDeviceMemory sharedMems[kBufs]{}; VkImageView sharedViews[kBufs]{};
    for (int i = 0; i < kBufs; ++i) {
        ComPtr<IDXGIResource1> res1;
        hr_check(compQ.ring[i].texture.As(&res1), "ring IDXGIResource1");
        HANDLE sh = nullptr;
        hr_check(res1->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &sh), "CreateSharedHandle");
        VkMemoryWin32HandlePropertiesKHR hprops{VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR};
        vk_check(pGetWin32MemProps(dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT, sh, &hprops), "vkGetMemoryWin32HandlePropertiesKHR");

        VkExternalMemoryImageCreateInfo emi{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
        emi.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT;
        VkImageCreateInfo ici2{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, &emi};
        ici2.imageType = VK_IMAGE_TYPE_2D; ici2.format = vFmt;
        ici2.extent = {uint32_t(opt.width), uint32_t(opt.height), 1};
        ici2.mipLevels = 1; ici2.arrayLayers = 1; ici2.samples = VK_SAMPLE_COUNT_1_BIT;
        ici2.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici2.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        ici2.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        vk_check(vkCreateImage(dev, &ici2, nullptr, &sharedImgs[i]), "vkCreateImage(shared)");

        VkMemoryRequirements req{}; vkGetImageMemoryRequirements(dev, sharedImgs[i], &req);
        VkMemoryDedicatedAllocateInfo dai{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
        dai.image = sharedImgs[i];
        VkImportMemoryWin32HandleInfoKHR imi{VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR, &dai};
        imi.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT;
        imi.handle = sh;
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &imi};
        mai.allocationSize = req.size;
        mai.memoryTypeIndex = find_mem_type(mp, req.memoryTypeBits & hprops.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        vk_check(vkAllocateMemory(dev, &mai, nullptr, &sharedMems[i]), "vkAllocateMemory(shared)");
        vk_check(vkBindImageMemory(dev, sharedImgs[i], sharedMems[i], 0), "vkBindImageMemory(shared)");
        CloseHandle(sh);

        VkImageViewCreateInfo iv{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        iv.image = sharedImgs[i]; iv.viewType = VK_IMAGE_VIEW_TYPE_2D; iv.format = vFmt;
        iv.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vk_check(vkCreateImageView(dev, &iv, nullptr, &sharedViews[i]), "vkCreateImageView(shared)");
    }

    VkSemaphore sharedPresentSem = VK_NULL_HANDLE;
    if (gpu_handover) {
        VkSemaphoreTypeCreateInfo stci{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, nullptr, VK_SEMAPHORE_TYPE_TIMELINE, 0};
        VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &stci};
        vk_check(vkCreateSemaphore(dev, &sci, nullptr, &sharedPresentSem), "sharedPresentSem");
        VkImportSemaphoreWin32HandleInfoKHR isi{VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR};
        isi.semaphore = sharedPresentSem;
        isi.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT;
        isi.handle = sharedFenceHandle;
        vk_check(pImportSemWin32(dev, &isi), "vkImportSemaphoreWin32HandleKHR(D3D11Fence)");
        CloseHandle(sharedFenceHandle);
        sharedFenceHandle = nullptr;
    }

    VkLoadPipeline loadPipe;
    if (opt.draw_load > 0 || opt.verify_pattern) loadPipe.create(dev, vkGetDeviceProcAddr, vFmt);

    constexpr int kSlots = 3; // 1:1 with 3 SHARED_DISPLAYABLE buffers
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, gfxFam};
    vk_check(vkCreateCommandPool(dev, &cpci, nullptr, &pool), "vkCreateCommandPool");
    VkCommandBuffer cmds[kSlots]{};
    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, kSlots};
    vk_check(vkAllocateCommandBuffers(dev, &cbai, cmds), "vkAllocateCommandBuffers");
    VkFence fences[kSlots]{};
    for (int i = 0; i < kSlots; ++i) {
        VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, VK_FENCE_CREATE_SIGNALED_BIT};
        vk_check(vkCreateFence(dev, &fci, nullptr, &fences[i]), "vkCreateFence");
    }
    VkQueryPool qpool = VK_NULL_HANDLE;
    VkQueryPoolCreateInfo qpci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, nullptr, 0, VK_QUERY_TYPE_TIMESTAMP, kSlots * 4, 0};
    vk_check(vkCreateQueryPool(dev, &qpci, nullptr, &qpool), "vkCreateQueryPool");

    VkSemaphoreTypeCreateInfo dst{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, nullptr, VK_SEMAPHORE_TYPE_TIMELINE, 0};
    VkSemaphoreCreateInfo dsci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &dst};
    VkSemaphore drawDoneSem = VK_NULL_HANDLE;
    vk_check(vkCreateSemaphore(dev, &dsci, nullptr, &drawDoneSem), "drawDoneSem");

    // Dedicated single presenter thread owning ALL IPresentationManager / IPresentationSurface / drain() calls!
    // Allows 2 handovers in flight concurrently; capture thread NEVER waits on a handover's GPU fence.
    struct Handover {
        int bufIdx = 0;
        uint64_t ticket = 0;
        uint32_t frameId = 0;
        double submitWallMs = 0.0;
    };
    std::mutex qmu, rmu;
    std::condition_variable qcv, spaceCv;
    std::deque<Handover> hq;
    std::unordered_map<uint64_t, double> hostCompleteMap;
    std::unordered_map<uint64_t, int64_t> presentQpcMap;
    std::unordered_map<uint64_t, uint64_t> ticketToPidMap;
    std::atomic<int> inFlightHandovers{0};
    std::atomic<int> bufOwnedByPresenter[kBufs]{{0}, {0}, {0}};
    bool pquit = false;
    int patChecked = 0, patPassed = 0;
    std::string patLastDetail;

    std::thread presenter([&]() {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        for (;;) {
            Handover h{};
            {
                std::unique_lock<std::mutex> lk(qmu);
                qcv.wait(lk, [&]() { return pquit || !hq.empty(); });
                if (pquit && hq.empty()) break;
                h = hq.front(); hq.pop_front();
            }
            compQ.drain();
            if (!gpu_handover) {
                // CPU handover: wait on Vulkan drawDoneSem (~0.10-0.14 ms after GPU draw end),
                // then call Present() with an EMPTY D3D11 context (zero D3D11 GPU packet!).
                VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, nullptr, 0, 1, &drawDoneSem, &h.ticket};
                if (vkWaitSemaphores(dev, &wi, 500000000ull) == VK_SUCCESS) {
                    const double svc = std::max(0.0, now_ms() - h.submitWallMs);
                    {
                        std::lock_guard<std::mutex> rlk(rmu);
                        hostCompleteMap[h.ticket] = svc;
                    }
                    if (opt.verify_pattern && (h.frameId % 20 == 5) && patChecked < 10) {
                        std::string det;
                        bool ok = verify_d3d11_pattern(d11.Get(), d11Ctx.Get(), compQ.ring[h.bufIdx].texture.Get(),
                                                       opt.width, opt.height, opt.hdr, h.frameId, det);
                        ++patChecked;
                        if (ok) ++patPassed;
                        patLastDetail = det;
                    }
                    compQ.surface->SetBuffer(compQ.ring[h.bufIdx].buffer.Get());
                    const uint64_t pid = compQ.manager->GetNextPresentId();
                    const int64_t pq = qpc_now();
                    HRESULT phr = compQ.manager->Present();
                    if (phr == S_OK) {
                        compReport["composition"]["ids"].push_back({h.ticket, pid});
                        std::lock_guard<std::mutex> rlk(rmu);
                        presentQpcMap[h.ticket] = pq;
                        ticketToPidMap[h.ticket] = pid;
                    }
                }
            } else {
                // GPU handover: issue D3D11 Wait on shared fence then Present immediately (no CPU draw wait!).
                d11Ctx4->Wait(sharedD11Fence.Get(), h.ticket);
                compQ.surface->SetBuffer(compQ.ring[h.bufIdx].buffer.Get());
                const uint64_t pid = compQ.manager->GetNextPresentId();
                const int64_t pq = qpc_now();
                HRESULT phr = compQ.manager->Present();
                if (phr == S_OK) {
                    compReport["composition"]["ids"].push_back({h.ticket, pid});
                    std::lock_guard<std::mutex> rlk(rmu);
                    presentQpcMap[h.ticket] = pq;
                    ticketToPidMap[h.ticket] = pid;
                }
            }
            bufOwnedByPresenter[h.bufIdx].store(0, std::memory_order_release);
            inFlightHandovers.fetch_sub(1, std::memory_order_acq_rel);
            spaceCv.notify_all();
        }
        // Final drain after last present
        Sleep(40);
        compQ.drain();
        CoUninitialize();
    });

    // For comp_gpu, run a tiny non-blocking watcher thread on drawDoneSem purely to measure host_complete!
    std::mutex wmu; std::condition_variable wcv; std::deque<std::pair<uint64_t, double>> wq; bool wquit = false;
    std::thread gpuWatcher;
    if (gpu_handover) {
        gpuWatcher = std::thread([&]() {
            for (;;) {
                std::pair<uint64_t, double> it{};
                {
                    std::unique_lock<std::mutex> lk(wmu);
                    wcv.wait(lk, [&]() { return wquit || !wq.empty(); });
                    if (wquit && wq.empty()) return;
                    it = wq.front(); wq.pop_front();
                }
                VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, nullptr, 0, 1, &drawDoneSem, &it.first};
                if (vkWaitSemaphores(dev, &wi, 500000000ull) == VK_SUCCESS) {
                    const double svc = std::max(0.0, now_ms() - it.second);
                    std::lock_guard<std::mutex> rlk(rmu);
                    hostCompleteMap[it.first] = svc;
                }
            }
        });
    }

    struct PendingSlot {
        bool valid = false, record = false, has_s2p = false;
        uint64_t submitTick = 0, ticket = 0;
        double pickupMs = 0.0, submitWallMs = 0.0, s2pMs = 0.0;
    } pend[kSlots]{};

    std::vector<Row> rows;
    auto harvest = [&](int slot) {
        auto& p = pend[slot];
        if (!p.valid) return;
        p.valid = false;
        if (!p.record) return;
        uint64_t ts[4]{};
        if (vkGetQueryPoolResults(dev, qpool, uint32_t(slot * 4), 4, sizeof(ts), ts, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
            auto span = [&](uint64_t a, uint64_t b) { return double((b - a) & tsMask) * tickMs; };
            const auto tm = clk.compute_submit_timing(p.submitTick, ts[0], ts[3]);
            if (tm.valid) {
                Row r{};
                r.cap_to_submit_ms = std::max(0.0, p.submitWallMs - p.pickupMs);
                r.submit_to_gpu_start_ms = tm.queue_wait_ms;
                r.gpu_start_to_end_ms = tm.gpu_exec_ms;
                r.acquire_wait_gpu_ms = span(ts[0], ts[1]);
                r.draw_after_acq_ms = span(ts[1], ts[2]);
                r.has_source_to_pickup = p.has_s2p;
                r.source_to_pickup_ms = p.s2pMs;
                r.ticket = p.ticket;
                r.ticket = p.ticket;
                r.draw_end_wall_ms = p.submitWallMs + tm.queue_wait_ms + tm.gpu_exec_ms;
                rows.push_back(r);
            }
        }
    };

    const double tBoot = now_ms();
    const double tRecStart = tBoot + opt.warmup_s * 1000.0;
    const double tEnd = tRecStart + opt.seconds * 1000.0;
    int64_t qpcStart = 0, qpcEnd = 0;
    uint64_t drawSeq = 0;
    uint32_t frame = 0;

    while (now_ms() < tEnd) {
        pump_messages();
        double pickupMs = 0.0, s2pMs = 0.0; bool hasS2p = false;
        if (!pacer.wait_next(pickupMs, hasS2p, s2pMs)) continue;

        const int bufIdx = int(frame % kBufs);
        // Wait only until: (a) presenter is no longer holding bufIdx, (b) DWM released bufIdx (GetAvailableEvent),
        // and (c) <= 2 handovers in flight! Capture thread NEVER joins an unrelated in-flight handover!
        {
            std::unique_lock<std::mutex> lk(qmu);
            spaceCv.wait_for(lk, std::chrono::milliseconds(250), [&]() {
                return inFlightHandovers.load() < 2 && bufOwnedByPresenter[bufIdx].load(std::memory_order_acquire) == 0;
            });
        }
        HANDLE bwaits[2] = {compQ.waits[0], compQ.waits[1 + bufIdx]};
        DWORD bw = WaitForMultipleObjects(2, bwaits, FALSE, 250);
        if (bw == WAIT_OBJECT_0) throw std::runtime_error("IPresentationManager lost");
        if (bw != WAIT_OBJECT_0 + 1) continue;

        vkWaitForFences(dev, 1, &fences[bufIdx], VK_TRUE, 2000000000ull);
        harvest(bufIdx);
        vkResetFences(dev, 1, &fences[bufIdx]);

        VkCommandBuffer cmd = cmds[bufIdx];
        vkResetCommandBuffer(cmd, 0);
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        vkBeginCommandBuffer(cmd, &bi);
        vkCmdResetQueryPool(cmd, qpool, uint32_t(bufIdx * 4), 4);
        vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, qpool, uint32_t(bufIdx * 4 + 0));

        // Acquire from external queue family (DWM/D3D11) -> COLOR_ATTACHMENT_OPTIMAL
        VkImageMemoryBarrier2 scPre{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        scPre.srcStageMask = VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT;
        scPre.dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        scPre.dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        scPre.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        scPre.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        scPre.srcQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
        scPre.dstQueueFamilyIndex = gfxFam;
        scPre.image = sharedImgs[bufIdx];
        scPre.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkDependencyInfo preDep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0, 0, nullptr, 0, nullptr, 1, &scPre};
        vkCmdPipelineBarrier2(cmd, &preDep);
        vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, qpool, uint32_t(bufIdx * 4 + 1));

        VkRenderingAttachmentInfo ca{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        ca.imageView = sharedViews[bufIdx]; ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ca.loadOp = (opt.draw_load > 0 || opt.verify_pattern) ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : VK_ATTACHMENT_LOAD_OP_CLEAR;
        ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        ca.clearValue.color = {{0.04f + 0.02f * float(frame & 7), 0.06f, 0.10f, 1.0f}};
        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea = {{0, 0}, {uint32_t(opt.width), uint32_t(opt.height)}};
        ri.layerCount = 1; ri.colorAttachmentCount = 1; ri.pColorAttachments = &ca;
        vkCmdBeginRendering(cmd, &ri);
        if (opt.draw_load > 0 || opt.verify_pattern) {
            VkViewport vp{0.0f, 0.0f, float(opt.width), float(opt.height), 0.0f, 1.0f};
            VkRect2D scRect{{0, 0}, {uint32_t(opt.width), uint32_t(opt.height)}};
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, loadPipe.pipe);
            vkCmdSetViewport(cmd, 0, 1, &vp);
            vkCmdSetScissor(cmd, 0, 1, &scRect);
            uint32_t pc[4] = {frame + 1u, opt.draw_load, uint32_t(opt.width), uint32_t(opt.height)};
            vkCmdPushConstants(cmd, loadPipe.layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc), pc);
            vkCmdDraw(cmd, 3, 1, 0, 0);
        }
        vkCmdEndRendering(cmd);
        vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, qpool, uint32_t(bufIdx * 4 + 2));

        // Release to VK_QUEUE_FAMILY_EXTERNAL in GENERAL layout for DWM/D3D11 scanout
        VkImageMemoryBarrier2 scPost{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        scPost.srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        scPost.srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        scPost.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        scPost.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        scPost.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        scPost.srcQueueFamilyIndex = gfxFam;
        scPost.dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
        scPost.image = sharedImgs[bufIdx];
        scPost.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkDependencyInfo postDep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0, 0, nullptr, 0, nullptr, 1, &scPost};
        vkCmdPipelineBarrier2(cmd, &postDep);
        vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, qpool, uint32_t(bufIdx * 4 + 3));
        vkEndCommandBuffer(cmd);

        refreshClk(false);
        const uint64_t ticket = ++drawSeq;
        VkCommandBufferSubmitInfo cbs{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, cmd, 0};
        VkSemaphoreSubmitInfo sigs[2]{};
        uint32_t scCnt = 0;
        sigs[scCnt++] = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, drawDoneSem, ticket, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0};
        if (gpu_handover) {
            sigs[scCnt++] = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, sharedPresentSem, ticket, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0};
        }
        VkSubmitInfo2 sub{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
        sub.commandBufferInfoCount = 1; sub.pCommandBufferInfos = &cbs;
        sub.signalSemaphoreInfoCount = scCnt; sub.pSignalSemaphoreInfos = sigs;

        const int64_t subQpc = qpc_now();
        const double subWallMs = double(subQpc) * qms;
        vk_check(vkQueueSubmit2(gfxQ, 1, &sub, fences[bufIdx]), "vkQueueSubmit2(comp)");
        if (gpu_handover) {
            {
                std::lock_guard<std::mutex> lk(wmu);
                wq.push_back({ticket, subWallMs});
            }
            wcv.notify_one();
        }
        bufOwnedByPresenter[bufIdx].store(1, std::memory_order_release);
        inFlightHandovers.fetch_add(1, std::memory_order_acq_rel);
        {
            std::lock_guard<std::mutex> lk(qmu);
            hq.push_back({bufIdx, ticket, frame + 1u, subWallMs});
        }
        qcv.notify_one();

        const bool inWin = (subWallMs >= tRecStart);
        if (inWin) {
            if (qpcStart == 0) qpcStart = subQpc;
            qpcEnd = subQpc;
        }
        pend[bufIdx] = {true, inWin, hasS2p, uint64_t(subQpc), ticket, pickupMs, subWallMs, s2pMs};
        ++frame;
    }

    {
        std::lock_guard<std::mutex> lk(qmu);
        pquit = true;
    }
    qcv.notify_all();
    presenter.join();
    if (gpuWatcher.joinable()) {
        {
            std::lock_guard<std::mutex> lk(wmu);
            wquit = true;
        }
        wcv.notify_all();
        gpuWatcher.join();
    }
    vkDeviceWaitIdle(dev);
    for (int i = 0; i < kSlots; ++i) harvest(i);
    bridge.calibrate_end();

    // Join hostCompleteMap, presentQpcMap, and IPresentationManager independent-flip statistics!
    std::unordered_map<uint64_t, uint64_t> pidToFlipIntr;
    if (compReport.contains("composition") && compReport["composition"].contains("flips")) {
        for (const auto& fl : compReport["composition"]["flips"]) {
            if (fl.is_array() && fl.size() >= 4) {
                pidToFlipIntr[fl[0].get<uint64_t>()] = fl[3].get<uint64_t>();
            }
        }
    }
    std::unordered_map<uint64_t, int> pidToInstKind;
    if (compReport.contains("composition") && compReport["composition"].contains("instances")) {
        for (const auto& instItem : compReport["composition"]["instances"]) {
            if (instItem.is_array() && instItem.size() >= 2) {
                pidToInstKind[instItem[0].get<uint64_t>()] = instItem[1].get<int>();
            }
        }
    }

    std::vector<double> drawEndToCompDisp;
    int iflipCount = 0, composedCount = 0, prematureCount = 0, compMatched = 0;
    int64_t minPq = 0, maxPq = 0;
    double sampleRawIntrMs = -1.0, sampleDrawEndMs = -1.0;
    {
        std::lock_guard<std::mutex> rlk(rmu);
        for (auto& r : rows) {
            auto hit = hostCompleteMap.find(r.ticket);
            if (hit != hostCompleteMap.end()) {
                r.submit_to_host_complete_ms = hit->second;
                r.draw_end_to_host_complete_ms = hit->second - (r.submit_to_gpu_start_ms + r.gpu_start_to_end_ms);
            }
            auto pqit = presentQpcMap.find(r.ticket);
            if (pqit != presentQpcMap.end()) {
                r.present_qpc = pqit->second;
                r.submit_to_present_ms = double(r.present_qpc) * qms - (r.draw_end_wall_ms - r.submit_to_gpu_start_ms - r.gpu_start_to_end_ms);
                if (minPq == 0 || r.present_qpc < minPq) minPq = r.present_qpc;
                if (r.present_qpc > maxPq) maxPq = r.present_qpc;
            }
            auto pidit = ticketToPidMap.find(r.ticket);
            if (pidit != ticketToPidMap.end()) {
                const uint64_t pid = pidit->second;
                r.comp_present_id = pid;
                auto fit = pidToFlipIntr.find(pid);
                if (fit != pidToFlipIntr.end()) {
                    ++iflipCount;
                    ++compMatched;
                    if (sampleRawIntrMs < 0.0) {
                        bridge.pick_kind(fit->second, r.draw_end_wall_ms);
                        sampleRawIntrMs = double(fit->second) * 1e-4;
                        sampleDrawEndMs = r.draw_end_wall_ms;
                    }
                    const double dispMs = bridge.interrupt_to_qpc_ms(fit->second);
                    const double e2d = dispMs - r.draw_end_wall_ms;
                    if (e2d < -0.5) ++prematureCount;
                    if (e2d > -5.0 && e2d < 200.0) drawEndToCompDisp.push_back(e2d);
                } else {
                    auto kit = pidToInstKind.find(pid);
                    if (kit != pidToInstKind.end()) {
                        ++compMatched;
                        if (kit->second == 0) ++composedCount;
                    }
                }
            }
        }
    }
    if (minPq > 0 && maxPq > minPq) { qpcStart = minPq - g_qpc_hz / 20; qpcEnd = maxPq + g_qpc_hz / 20; }

    auto pctOf = [](std::vector<double> v, double q) -> double {
        if (v.empty()) return -1.0;
        std::sort(v.begin(), v.end());
        return v[std::min(v.size() - 1, size_t(std::ceil(v.size() * q)) - 1)];
    };
    double e2dMean = -1.0;
    if (!drawEndToCompDisp.empty()) {
        double sum = 0.0; for (double x : drawEndToCompDisp) sum += x;
        e2dMean = sum / double(drawEndToCompDisp.size());
    }
    Json extra{
        {"wgc_frames", pacer.wgc_frames},
        {"wgc_dropped", pacer.wgc_dropped},
        {"clock_bridge", {
            {"matched_kind", bridge.matched_kind},
            {"bracket_err_ms", std::round(bridge.best_bracket_ms * 10000.0) * 0.0001},
            {"end_drift_ms", std::round(bridge.end_drift_ms * 10000.0) * 0.0001},
            {"offset_biased_ms", std::round(bridge.offset_biased_ms * 1000.0) * 0.001},
            {"offset_unbiased_ms", std::round(bridge.offset_unbiased_ms * 1000.0) * 0.001},
            {"sample_raw_intr_ms", std::round(sampleRawIntrMs * 1000.0) * 0.001},
            {"sample_draw_end_ms", std::round(sampleDrawEndMs * 1000.0) * 0.001},
        }},
        {"comp_summary", {
            {"rows_n", rows.size()},
            {"matched_n", compMatched},
            {"independent_flips", iflipCount},
            {"composed", composedCount},
            {"independent_flip_pct", rows.empty() ? 0.0 : (100.0 * double(iflipCount) / double(rows.size()))},
            {"premature_displays", prematureCount},
            {"draw_end_to_displayed_mean_ms", e2dMean >= -5.0 ? std::round(e2dMean * 1000.0) * 0.001 : -1.0},
            {"draw_end_to_displayed_p50_ms", std::round(pctOf(drawEndToCompDisp, 0.50) * 1000.0) * 0.001},
            {"draw_end_to_displayed_p95_ms", std::round(pctOf(drawEndToCompDisp, 0.95) * 1000.0) * 0.001},
        }},
    };
    if (opt.verify_pattern) {
        extra["pattern_verify"] = {{"checked", patChecked}, {"passed", patPassed}, {"last_detail", patLastDetail}};
    }
    print_probe_summary(opt.mode.c_str(), rows, extra);
    if (!opt.json_path.empty()) write_probe_json(opt.json_path, opt, qpcStart, qpcEnd, rows, contender_ms, extra);

    if (opt.draw_load > 0 || opt.verify_pattern) loadPipe.destroy(dev, vkGetDeviceProcAddr);
    if (sharedPresentSem) vkDestroySemaphore(dev, sharedPresentSem, nullptr);
    vkDestroySemaphore(dev, drawDoneSem, nullptr);
    vkDestroyQueryPool(dev, qpool, nullptr);
    for (int i = 0; i < kSlots; ++i) vkDestroyFence(dev, fences[i], nullptr);
    vkDestroyCommandPool(dev, pool, nullptr);
    for (int i = 0; i < kBufs; ++i) {
        vkDestroyImageView(dev, sharedViews[i], nullptr);
        vkDestroyImage(dev, sharedImgs[i], nullptr);
        vkFreeMemory(dev, sharedMems[i], nullptr);
    }
    vkDestroyDevice(dev, nullptr);
    vkDestroyInstance(inst, nullptr);
    FreeLibrary(vkLib);
#endif
}

// ============================================================================================
// Step 3d Fallback: dx12_copy_direct | dx12_copy_compute (Vulkan -> shared D3D12 -> DXGI copy)
// ============================================================================================
void run_dx12_copy_modes(const Options& opt, HWND hwnd, FramePacer& pacer, double contender_ms) {
    const bool use_compute_copy = (opt.mode == "dx12_copy_compute");
    const double qms = 1000.0 / double(g_qpc_hz);
    const DXGI_FORMAT dFmt = opt.hdr ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;
    const VkFormat vFmt = opt.hdr ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_B8G8R8A8_UNORM;

    // 1. D3D12 Device + DirectQ (for Present) + optional ComputeQ (for CopyTextureRegion) + DXGI swapchain
    ComPtr<IDXGIFactory4> fac; hr_check(CreateDXGIFactory1(IID_PPV_ARGS(&fac)), "CreateDXGIFactory1");
    ComPtr<ID3D12Device> d12; hr_check(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&d12)), "D3D12CreateDevice");
    D3D12_COMMAND_QUEUE_DESC dqDesc{}; dqDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> directQ; hr_check(d12->CreateCommandQueue(&dqDesc, IID_PPV_ARGS(&directQ)), "DirectQ");
    ComPtr<ID3D12CommandQueue> copyQ = directQ;
    if (use_compute_copy) {
        D3D12_COMMAND_QUEUE_DESC cqDesc{}; cqDesc.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
        hr_check(d12->CreateCommandQueue(&cqDesc, IID_PPV_ARGS(&copyQ)), "ComputeQ");
    }

    DXGI_SWAP_CHAIN_DESC1 scd{};
    scd.Width = UINT(opt.width); scd.Height = UINT(opt.height);
    scd.Format = dFmt; scd.SampleDesc.Count = 1;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.BufferCount = UINT(std::max(2, opt.images));
    scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    scd.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    ComPtr<IDXGISwapChain1> sc1; hr_check(fac->CreateSwapChainForHwnd(directQ.Get(), hwnd, &scd, nullptr, nullptr, &sc1), "CreateSwapChainForHwnd");
    ComPtr<IDXGISwapChain3> sc3; hr_check(sc1.As(&sc3), "IDXGISwapChain3");
    if (opt.hdr) sc3->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709);
    sc3->SetMaximumFrameLatency(UINT(std::max(1, opt.wait_depth)));
    HANDLE waitObj = sc3->GetFrameLatencyWaitableObject();
    std::vector<ComPtr<ID3D12Resource>> bbufs(scd.BufferCount);
    for (UINT i = 0; i < scd.BufferCount; ++i) hr_check(sc3->GetBuffer(i, IID_PPV_ARGS(&bbufs[i])), "GetBuffer");

    constexpr int kSlots = 3;
    ComPtr<ID3D12Resource> sharedTex[kSlots];
    HANDLE sharedTexHandles[kSlots]{};
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = UINT(opt.width); rd.Height = UINT(opt.height); rd.DepthOrArraySize = 1; rd.MipLevels = 1;
    rd.Format = dFmt; rd.SampleDesc.Count = 1; rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    for (int i = 0; i < kSlots; ++i) {
        hr_check(d12->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_SHARED, &rd,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&sharedTex[i])), "shared D3D12 tex");
        hr_check(d12->CreateSharedHandle(sharedTex[i].Get(), nullptr, GENERIC_ALL, nullptr, &sharedTexHandles[i]), "shared D3D12 tex handle");
    }

    ComPtr<ID3D12Fence> vkDoneFence, copyDoneFence;
    hr_check(d12->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&vkDoneFence)), "vkDoneFence");
    hr_check(d12->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&copyDoneFence)), "copyDoneFence");
    HANDLE vkFenceHandle = nullptr;
    hr_check(d12->CreateSharedHandle(vkDoneFence.Get(), nullptr, GENERIC_ALL, nullptr, &vkFenceHandle), "vkFenceHandle");

    const auto cmdType = use_compute_copy ? D3D12_COMMAND_LIST_TYPE_COMPUTE : D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandAllocator> d12Allocs[kSlots]; ComPtr<ID3D12GraphicsCommandList> d12Cmd;
    for (int i = 0; i < kSlots; ++i) hr_check(d12->CreateCommandAllocator(cmdType, IID_PPV_ARGS(&d12Allocs[i])), "d12Alloc");
    hr_check(d12->CreateCommandList(0, cmdType, d12Allocs[0].Get(), nullptr, IID_PPV_ARGS(&d12Cmd)), "d12Cmd");
    d12Cmd->Close();

    D3D12_QUERY_HEAP_DESC qhd{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, UINT(kSlots * 2), 0};
    ComPtr<ID3D12QueryHeap> d12QHeap; hr_check(d12->CreateQueryHeap(&qhd, IID_PPV_ARGS(&d12QHeap)), "d12QHeap");
    D3D12_HEAP_PROPERTIES rbp{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC rbd{}; rbd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rbd.Width = kSlots * 2 * sizeof(uint64_t); rbd.Height = 1; rbd.DepthOrArraySize = 1; rbd.MipLevels = 1;
    rbd.SampleDesc.Count = 1; rbd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> d12Qrb; hr_check(d12->CreateCommittedResource(&rbp, D3D12_HEAP_FLAG_NONE, &rbd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&d12Qrb)), "d12Qrb");
    uint64_t* d12Qmap = nullptr; hr_check(d12Qrb->Map(0, nullptr, reinterpret_cast<void**>(&d12Qmap)), "d12Qrb map");
    UINT64 copyHz = 0; hr_check(copyQ->GetTimestampFrequency(&copyHz), "copyQ freq");
    const double copyTickMs = 1000.0 / double(copyHz);

    // 2. Vulkan headless device importing sharedTex[0..2] + vkDoneFence
    HMODULE vkLib = LoadLibraryW(L"vulkan-1.dll");
    require(vkLib != nullptr, "LoadLibrary(vulkan-1.dll)");
    auto gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(vkLib, "vkGetInstanceProcAddr"));
    auto vkCreateInstance = reinterpret_cast<PFN_vkCreateInstance>(gipa(nullptr, "vkCreateInstance"));
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO}; app.apiVersion = VK_API_VERSION_1_4;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO}; ici.pApplicationInfo = &app;
    VkInstance inst = VK_NULL_HANDLE; vk_check(vkCreateInstance(&ici, nullptr, &inst), "vkCreateInstance(copy)");

    #define LI(fn) auto fn = reinterpret_cast<PFN_##fn>(gipa(inst, #fn))
    LI(vkDestroyInstance); LI(vkEnumeratePhysicalDevices); LI(vkGetPhysicalDeviceProperties);
    LI(vkGetPhysicalDeviceQueueFamilyProperties); LI(vkGetPhysicalDeviceMemoryProperties);
    LI(vkEnumerateDeviceExtensionProperties); LI(vkCreateDevice); LI(vkGetDeviceProcAddr);
    #undef LI
    uint32_t pdc = 0; vkEnumeratePhysicalDevices(inst, &pdc, nullptr);
    std::vector<VkPhysicalDevice> pds(pdc); vkEnumeratePhysicalDevices(inst, &pdc, pds.data());
    VkPhysicalDevice phys = pds[0];
    VkPhysicalDeviceProperties props{}; vkGetPhysicalDeviceProperties(phys, &props);
    VkPhysicalDeviceMemoryProperties mp{}; vkGetPhysicalDeviceMemoryProperties(phys, &mp);
    const double tickMs = double(props.limits.timestampPeriod) * 1e-6;
    uint32_t qfc = 0; vkGetPhysicalDeviceQueueFamilyProperties(phys, &qfc, nullptr);
    std::vector<VkQueueFamilyProperties> qfps(qfc); vkGetPhysicalDeviceQueueFamilyProperties(phys, &qfc, qfps.data());
    uint32_t gfxFam = 0, tsBits = qfps[0].timestampValidBits;
    const uint64_t tsMask = (tsBits >= 64) ? ~0ull : ((1ull << tsBits) - 1ull);

    uint32_t dec = 0; vkEnumerateDeviceExtensionProperties(phys, nullptr, &dec, nullptr);
    std::vector<VkExtensionProperties> dexts(dec); vkEnumerateDeviceExtensionProperties(phys, nullptr, &dec, dexts.data());
    auto hasDExt = [&](const char* n) { for (const auto& e : dexts) if (std::strcmp(e.extensionName, n) == 0) return true; return false; };
    std::vector<const char*> reqDExts = {VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME, VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME};
    const bool hasCalTs = hasDExt(VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME);
    if (hasCalTs) reqDExts.push_back(VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME);
    VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES}; f12.timelineSemaphore = VK_TRUE;
    VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, &f12};
    f13.synchronization2 = VK_TRUE; f13.dynamicRendering = VK_TRUE;
    float qprio = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, gfxFam, 1, &qprio};
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f13};
    dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = uint32_t(reqDExts.size()); dci.ppEnabledExtensionNames = reqDExts.data();
    VkDevice dev = VK_NULL_HANDLE; vk_check(vkCreateDevice(phys, &dci, nullptr, &dev), "vkCreateDevice(copy)");

    #define LD(fn) auto fn = reinterpret_cast<PFN_##fn>(vkGetDeviceProcAddr(dev, #fn))
    LD(vkDestroyDevice); LD(vkDeviceWaitIdle); LD(vkGetDeviceQueue);
    LD(vkCreateImage); LD(vkDestroyImage); LD(vkGetImageMemoryRequirements);
    LD(vkAllocateMemory); LD(vkFreeMemory); LD(vkBindImageMemory);
    LD(vkCreateImageView); LD(vkDestroyImageView);
    LD(vkCreateCommandPool); LD(vkDestroyCommandPool);
    LD(vkAllocateCommandBuffers); LD(vkResetCommandBuffer); LD(vkBeginCommandBuffer); LD(vkEndCommandBuffer);
    LD(vkQueueSubmit2); LD(vkCreateSemaphore); LD(vkDestroySemaphore); LD(vkWaitSemaphores);
    LD(vkCreateFence); LD(vkDestroyFence); LD(vkWaitForFences); LD(vkResetFences);
    LD(vkCreateQueryPool); LD(vkDestroyQueryPool); LD(vkGetQueryPoolResults);
    LD(vkCmdResetQueryPool); LD(vkCmdWriteTimestamp2); LD(vkCmdPipelineBarrier2);
    LD(vkCmdBeginRendering); LD(vkCmdEndRendering);
    LD(vkCmdBindPipeline); LD(vkCmdSetViewport); LD(vkCmdSetScissor); LD(vkCmdPushConstants); LD(vkCmdDraw);
    auto pGetWin32MemProps = reinterpret_cast<PFN_vkGetMemoryWin32HandlePropertiesKHR>(vkGetDeviceProcAddr(dev, "vkGetMemoryWin32HandlePropertiesKHR"));
    auto pImportSemWin32 = reinterpret_cast<PFN_vkImportSemaphoreWin32HandleKHR>(vkGetDeviceProcAddr(dev, "vkImportSemaphoreWin32HandleKHR"));
    auto pGetCalTs = hasCalTs ? reinterpret_cast<PFN_vkGetCalibratedTimestampsKHR>(vkGetDeviceProcAddr(dev, "vkGetCalibratedTimestampsKHR")) : nullptr;
    #undef LD

    VkQueue gfxQ = VK_NULL_HANDLE; vkGetDeviceQueue(dev, gfxFam, 0, &gfxQ);
    hexen::vk_clock::CalibratedClock clk; clk.configure(tickMs, tsMask, qms, 500.0);
    auto refreshClk = [&](bool force) {
        if (!pGetCalTs) return;
        const double now = now_ms(); if (!force && !clk.needs_refresh(now)) return;
        VkCalibratedTimestampInfoKHR infos[2]{
            {VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR, nullptr, VK_TIME_DOMAIN_DEVICE_KHR},
            {VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR, nullptr, VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR},
        };
        uint64_t ts[2]{}; uint64_t maxDev = 0;
        if (pGetCalTs(dev, 2, infos, ts, &maxDev) == VK_SUCCESS) clk.update(ts[0], ts[1], maxDev, now);
    };
    refreshClk(true);

    VkImage sharedImgs[kSlots]{}; VkDeviceMemory sharedMems[kSlots]{}; VkImageView sharedViews[kSlots]{};
    for (int i = 0; i < kSlots; ++i) {
        VkMemoryWin32HandlePropertiesKHR hprops{VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR};
        vk_check(pGetWin32MemProps(dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT, sharedTexHandles[i], &hprops), "vkGetMemoryWin32HandlePropertiesKHR(D3D12)");
        VkExternalMemoryImageCreateInfo emi{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
        emi.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT;
        VkImageCreateInfo ici2{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, &emi};
        ici2.imageType = VK_IMAGE_TYPE_2D; ici2.format = vFmt;
        ici2.extent = {uint32_t(opt.width), uint32_t(opt.height), 1};
        ici2.mipLevels = 1; ici2.arrayLayers = 1; ici2.samples = VK_SAMPLE_COUNT_1_BIT;
        ici2.tiling = VK_IMAGE_TILING_OPTIMAL; ici2.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        vk_check(vkCreateImage(dev, &ici2, nullptr, &sharedImgs[i]), "vkCreateImage(d3d12)");
        VkMemoryRequirements req{}; vkGetImageMemoryRequirements(dev, sharedImgs[i], &req);
        VkMemoryDedicatedAllocateInfo dai{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO}; dai.image = sharedImgs[i];
        VkImportMemoryWin32HandleInfoKHR imi{VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR, &dai};
        imi.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT; imi.handle = sharedTexHandles[i];
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &imi};
        mai.allocationSize = req.size;
        mai.memoryTypeIndex = find_mem_type(mp, req.memoryTypeBits & hprops.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        vk_check(vkAllocateMemory(dev, &mai, nullptr, &sharedMems[i]), "vkAllocateMemory(d3d12)");
        vk_check(vkBindImageMemory(dev, sharedImgs[i], sharedMems[i], 0), "vkBindImageMemory(d3d12)");
        CloseHandle(sharedTexHandles[i]);
        VkImageViewCreateInfo iv{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        iv.image = sharedImgs[i]; iv.viewType = VK_IMAGE_VIEW_TYPE_2D; iv.format = vFmt;
        iv.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vk_check(vkCreateImageView(dev, &iv, nullptr, &sharedViews[i]), "vkCreateImageView(d3d12)");
    }

    VkSemaphoreTypeCreateInfo stci{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, nullptr, VK_SEMAPHORE_TYPE_TIMELINE, 0};
    VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &stci};
    VkSemaphore sharedSem = VK_NULL_HANDLE; vk_check(vkCreateSemaphore(dev, &sci, nullptr, &sharedSem), "sharedSem");
    VkImportSemaphoreWin32HandleInfoKHR isi{VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR};
    isi.semaphore = sharedSem; isi.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT; isi.handle = vkFenceHandle;
    vk_check(pImportSemWin32(dev, &isi), "vkImportSemaphoreWin32HandleKHR(D3D12)");
    CloseHandle(vkFenceHandle);

    VkLoadPipeline loadPipe;
    if (opt.draw_load > 0) loadPipe.create(dev, vkGetDeviceProcAddr, vFmt);

    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, gfxFam};
    vk_check(vkCreateCommandPool(dev, &cpci, nullptr, &pool), "vkCreateCommandPool");
    VkCommandBuffer cmds[kSlots]{};
    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, kSlots};
    vk_check(vkAllocateCommandBuffers(dev, &cbai, cmds), "vkAllocateCommandBuffers");
    VkFence fences[kSlots]{};
    for (int i = 0; i < kSlots; ++i) {
        VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, VK_FENCE_CREATE_SIGNALED_BIT};
        vk_check(vkCreateFence(dev, &fci, nullptr, &fences[i]), "vkCreateFence");
    }
    VkQueryPool qpool = VK_NULL_HANDLE;
    VkQueryPoolCreateInfo qpci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, nullptr, 0, VK_QUERY_TYPE_TIMESTAMP, kSlots * 2, 0};
    vk_check(vkCreateQueryPool(dev, &qpci, nullptr, &qpool), "vkCreateQueryPool");
    HANDLE slotEv = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    struct PendingSlot {
        bool valid = false, record = false, has_s2p = false;
        uint64_t submitTick = 0, ticket = 0;
        double pickupMs = 0.0, submitWallMs = 0.0, s2pMs = 0.0;
        int64_t presentQpc = 0;
    } pend[kSlots]{};

    std::vector<Row> rows;
    std::vector<double> copyGpuMs;
    auto harvest = [&](int slot) {
        auto& p = pend[slot];
        if (!p.valid) return;
        p.valid = false;
        if (!p.record) return;
        uint64_t ts[2]{};
        if (vkGetQueryPoolResults(dev, qpool, uint32_t(slot * 2), 2, sizeof(ts), ts, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
            const auto tm = clk.compute_submit_timing(p.submitTick, ts[0], ts[1]);
            if (tm.valid) {
                const double cgpu = double(d12Qmap[slot * 2 + 1] - d12Qmap[slot * 2 + 0]) * copyTickMs;
                if (cgpu >= 0.0 && cgpu < 200.0) copyGpuMs.push_back(cgpu);
                Row r{};
                r.present_qpc = p.presentQpc;
                r.cap_to_submit_ms = std::max(0.0, p.submitWallMs - p.pickupMs);
                r.submit_to_gpu_start_ms = tm.queue_wait_ms;
                r.gpu_start_to_end_ms = tm.gpu_exec_ms;
                r.submit_to_present_ms = double(p.presentQpc) * qms - p.submitWallMs;
                r.has_source_to_pickup = p.has_s2p;
                r.source_to_pickup_ms = p.s2pMs;
                r.ticket = p.ticket;
                r.copy_gpu_ms = cgpu;
                rows.push_back(r);
            }
        }
    };

    const double tBoot = now_ms();
    const double tRecStart = tBoot + opt.warmup_s * 1000.0;
    const double tEnd = tRecStart + opt.seconds * 1000.0;
    int64_t qpcStart = 0, qpcEnd = 0;
    uint64_t seq = 0; uint32_t frame = 0;

    while (now_ms() < tEnd) {
        pump_messages();
        double pickupMs = 0.0, s2pMs = 0.0; bool hasS2p = false;
        if (!pacer.wait_next(pickupMs, hasS2p, s2pMs)) continue;
        if (opt.wait_depth > 0 && waitObj) WaitForSingleObject(waitObj, 250);

        const int slot = int(frame % kSlots);
        if (pend[slot].valid && copyDoneFence->GetCompletedValue() < pend[slot].ticket) {
            copyDoneFence->SetEventOnCompletion(pend[slot].ticket, slotEv);
            WaitForSingleObject(slotEv, 2000);
        }
        vkWaitForFences(dev, 1, &fences[slot], VK_TRUE, 2000000000ull);
        harvest(slot);
        vkResetFences(dev, 1, &fences[slot]);

        VkCommandBuffer cmd = cmds[slot];
        vkResetCommandBuffer(cmd, 0);
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        vkBeginCommandBuffer(cmd, &bi);
        vkCmdResetQueryPool(cmd, qpool, uint32_t(slot * 2), 2);
        vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, qpool, uint32_t(slot * 2 + 0));

        VkImageMemoryBarrier2 scPre{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        scPre.srcStageMask = VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT;
        scPre.dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        scPre.dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        scPre.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED; scPre.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        scPre.srcQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL; scPre.dstQueueFamilyIndex = gfxFam;
        scPre.image = sharedImgs[slot]; scPre.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkDependencyInfo preDep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0, 0, nullptr, 0, nullptr, 1, &scPre};
        vkCmdPipelineBarrier2(cmd, &preDep);

        VkRenderingAttachmentInfo ca{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        ca.imageView = sharedViews[slot]; ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ca.loadOp = (opt.draw_load > 0) ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : VK_ATTACHMENT_LOAD_OP_CLEAR;
        ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        ca.clearValue.color = {{0.04f + 0.02f * float(frame & 7), 0.06f, 0.10f, 1.0f}};
        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea = {{0, 0}, {uint32_t(opt.width), uint32_t(opt.height)}};
        ri.layerCount = 1; ri.colorAttachmentCount = 1; ri.pColorAttachments = &ca;
        vkCmdBeginRendering(cmd, &ri);
        if (opt.draw_load > 0) {
            VkViewport vp{0.0f, 0.0f, float(opt.width), float(opt.height), 0.0f, 1.0f};
            VkRect2D scRect{{0, 0}, {uint32_t(opt.width), uint32_t(opt.height)}};
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, loadPipe.pipe);
            vkCmdSetViewport(cmd, 0, 1, &vp); vkCmdSetScissor(cmd, 0, 1, &scRect);
            uint32_t pc[4] = {frame + 1u, opt.draw_load, uint32_t(opt.width), uint32_t(opt.height)};
            vkCmdPushConstants(cmd, loadPipe.layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc), pc);
            vkCmdDraw(cmd, 3, 1, 0, 0);
        }
        vkCmdEndRendering(cmd);

        VkImageMemoryBarrier2 scPost{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        scPost.srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        scPost.srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        scPost.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        scPost.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL; scPost.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        scPost.srcQueueFamilyIndex = gfxFam; scPost.dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
        scPost.image = sharedImgs[slot]; scPost.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkDependencyInfo postDep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0, 0, nullptr, 0, nullptr, 1, &scPost};
        vkCmdPipelineBarrier2(cmd, &postDep);
        vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, qpool, uint32_t(slot * 2 + 1));
        vkEndCommandBuffer(cmd);

        refreshClk(false);
        const uint64_t ticket = ++seq;
        VkCommandBufferSubmitInfo cbs{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, cmd, 0};
        VkSemaphoreSubmitInfo sig{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, sharedSem, ticket, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0};
        VkSubmitInfo2 sub{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
        sub.commandBufferInfoCount = 1; sub.pCommandBufferInfos = &cbs;
        sub.signalSemaphoreInfoCount = 1; sub.pSignalSemaphoreInfos = &sig;
        const int64_t subQpc = qpc_now();
        const double subWallMs = double(subQpc) * qms;
        vk_check(vkQueueSubmit2(gfxQ, 1, &sub, fences[slot]), "vkQueueSubmit2(copy)");

        // DX12 copy into DXGI backbuffer (Direct queue or Compute queue)
        const UINT backIdx = sc3->GetCurrentBackBufferIndex();
        hr_check(d12Allocs[slot]->Reset(), "d12Alloc Reset");
        hr_check(d12Cmd->Reset(d12Allocs[slot].Get(), nullptr), "d12Cmd Reset");
        d12Cmd->EndQuery(d12QHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, UINT(slot * 2 + 0));
        {
            D3D12_RESOURCE_BARRIER b[2]{};
            b[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b[0].Transition = {sharedTex[slot].Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE};
            b[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b[1].Transition = {bbufs[backIdx].Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
            d12Cmd->ResourceBarrier(2, b);
        }
        D3D12_TEXTURE_COPY_LOCATION dstLoc{bbufs[backIdx].Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
        D3D12_TEXTURE_COPY_LOCATION srcLoc{sharedTex[slot].Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
        d12Cmd->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
        {
            D3D12_RESOURCE_BARRIER b[2]{};
            b[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b[0].Transition = {sharedTex[slot].Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON};
            b[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b[1].Transition = {bbufs[backIdx].Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON};
            d12Cmd->ResourceBarrier(2, b);
        }
        d12Cmd->EndQuery(d12QHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, UINT(slot * 2 + 1));
        d12Cmd->ResolveQueryData(d12QHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, UINT(slot * 2), 2, d12Qrb.Get(), UINT64(slot * 2 * sizeof(uint64_t)));
        hr_check(d12Cmd->Close(), "d12Cmd Close");

        hr_check(copyQ->Wait(vkDoneFence.Get(), ticket), "copyQ Wait");
        ID3D12CommandList* cl = d12Cmd.Get();
        copyQ->ExecuteCommandLists(1, &cl);
        hr_check(copyQ->Signal(copyDoneFence.Get(), ticket), "copyQ Signal");
        if (use_compute_copy) hr_check(directQ->Wait(copyDoneFence.Get(), ticket), "directQ Wait");

        const int64_t presQpc = qpc_now();
        DXGI_PRESENT_PARAMETERS pp{};
        hr_check(sc3->Present1(1, 0, &pp), "sc3 Present1(copy)");

        const bool inWin = (subWallMs >= tRecStart);
        if (inWin) {
            if (qpcStart == 0) qpcStart = presQpc;
            qpcEnd = presQpc;
        }
        pend[slot] = {true, inWin, hasS2p, uint64_t(subQpc), ticket, pickupMs, subWallMs, s2pMs, presQpc};
        ++frame;
    }

    if (seq > 0 && copyDoneFence->GetCompletedValue() < seq) {
        copyDoneFence->SetEventOnCompletion(seq, slotEv);
        WaitForSingleObject(slotEv, 2000);
    }
    vkDeviceWaitIdle(dev);
    for (int i = 0; i < kSlots; ++i) harvest(i);

    double cmean = -1.0;
    if (!copyGpuMs.empty()) {
        double s = 0.0; for (double x : copyGpuMs) s += x;
        cmean = s / double(copyGpuMs.size());
    }
    Json extra{
        {"copy_queue", use_compute_copy ? "compute" : "direct"},
        {"copy_gpu_ms_mean", cmean >= 0.0 ? std::round(cmean * 1000.0) * 0.001 : -1.0},
        {"wgc_frames", pacer.wgc_frames}, {"wgc_dropped", pacer.wgc_dropped},
    };
    print_probe_summary(opt.mode.c_str(), rows, extra);
    if (!opt.json_path.empty()) write_probe_json(opt.json_path, opt, qpcStart, qpcEnd, rows, contender_ms, extra);

    CloseHandle(slotEv);
    if (waitObj) CloseHandle(waitObj);
    if (opt.draw_load > 0) loadPipe.destroy(dev, vkGetDeviceProcAddr);
    vkDestroySemaphore(dev, sharedSem, nullptr);
    vkDestroyQueryPool(dev, qpool, nullptr);
    for (int i = 0; i < kSlots; ++i) vkDestroyFence(dev, fences[i], nullptr);
    vkDestroyCommandPool(dev, pool, nullptr);
    for (int i = 0; i < kSlots; ++i) {
        vkDestroyImageView(dev, sharedViews[i], nullptr);
        vkDestroyImage(dev, sharedImgs[i], nullptr);
        vkFreeMemory(dev, sharedMems[i], nullptr);
    }
    vkDestroyDevice(dev, nullptr);
    vkDestroyInstance(inst, nullptr);
    FreeLibrary(vkLib);
}

// ============================================================================================
// Bonus Discovery Mode: dxgi_direct_gpu | dxgi_direct_cpu
// Zero-copy Vulkan rendering directly into DXGI FLIP_DISCARD backbuffers (no Presentation.h,
// no copy!). Tests whether direct backbuffer sharing yields valid pixels and DX12-grade present!
// ============================================================================================
void run_dxgi_direct_modes(const Options& opt, HWND hwnd, FramePacer& pacer, double contender_ms) {
    const bool cpu_handover = (opt.mode == "dxgi_direct_cpu");
    const double qms = 1000.0 / double(g_qpc_hz);
    const DXGI_FORMAT dFmt = opt.hdr ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM;
    const VkFormat vFmt = opt.hdr ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_R8G8B8A8_UNORM;

    ComPtr<IDXGIFactory4> fac; hr_check(CreateDXGIFactory1(IID_PPV_ARGS(&fac)), "CreateDXGIFactory1");
    ComPtr<ID3D12Device> d12; hr_check(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&d12)), "D3D12CreateDevice");
    D3D12_COMMAND_QUEUE_DESC dqDesc{}; dqDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> directQ; hr_check(d12->CreateCommandQueue(&dqDesc, IID_PPV_ARGS(&directQ)), "DirectQ");

    const UINT nBuf = UINT(std::max(3, opt.images));
    DXGI_SWAP_CHAIN_DESC1 scd{};
    scd.Width = UINT(opt.width); scd.Height = UINT(opt.height);
    scd.Format = dFmt; scd.SampleDesc.Count = 1;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.BufferCount = nBuf;
    scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    scd.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    ComPtr<IDXGISwapChain1> sc1; hr_check(fac->CreateSwapChainForHwnd(directQ.Get(), hwnd, &scd, nullptr, nullptr, &sc1), "CreateSwapChainForHwnd");
    ComPtr<IDXGISwapChain3> sc3; hr_check(sc1.As(&sc3), "IDXGISwapChain3");
    if (opt.hdr) sc3->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709);
    sc3->SetMaximumFrameLatency(UINT(std::max(1, opt.wait_depth)));
    HANDLE waitObj = sc3->GetFrameLatencyWaitableObject();

    std::vector<ComPtr<ID3D12Resource>> bbufs(nBuf);
    std::vector<HANDLE> bbHandles(nBuf, nullptr);
    for (UINT i = 0; i < nBuf; ++i) {
        hr_check(sc3->GetBuffer(i, IID_PPV_ARGS(&bbufs[i])), "GetBuffer");
        hr_check(d12->CreateSharedHandle(bbufs[i].Get(), nullptr, GENERIC_ALL, nullptr, &bbHandles[i]), "BB CreateSharedHandle");
    }

    ComPtr<ID3D12Fence> vkDoneFence;
    HANDLE vkFenceHandle = nullptr;
    if (!cpu_handover) {
        hr_check(d12->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&vkDoneFence)), "vkDoneFence");
        hr_check(d12->CreateSharedHandle(vkDoneFence.Get(), nullptr, GENERIC_ALL, nullptr, &vkFenceHandle), "vkFenceHandle");
    }

    // Vulkan headless device importing DXGI backbuffers zero-copy!
    HMODULE vkLib = LoadLibraryW(L"vulkan-1.dll");
    require(vkLib != nullptr, "LoadLibrary(vulkan-1.dll)");
    auto gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(vkLib, "vkGetInstanceProcAddr"));
    auto vkCreateInstance = reinterpret_cast<PFN_vkCreateInstance>(gipa(nullptr, "vkCreateInstance"));
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO}; app.apiVersion = VK_API_VERSION_1_4;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO}; ici.pApplicationInfo = &app;
    VkInstance inst = VK_NULL_HANDLE; vk_check(vkCreateInstance(&ici, nullptr, &inst), "vkCreateInstance(dxgi_direct)");

    #define LI(fn) auto fn = reinterpret_cast<PFN_##fn>(gipa(inst, #fn))
    LI(vkDestroyInstance); LI(vkEnumeratePhysicalDevices); LI(vkGetPhysicalDeviceProperties);
    LI(vkGetPhysicalDeviceQueueFamilyProperties); LI(vkGetPhysicalDeviceMemoryProperties);
    LI(vkEnumerateDeviceExtensionProperties); LI(vkCreateDevice); LI(vkGetDeviceProcAddr);
    #undef LI
    uint32_t pdc = 0; vkEnumeratePhysicalDevices(inst, &pdc, nullptr);
    std::vector<VkPhysicalDevice> pds(pdc); vkEnumeratePhysicalDevices(inst, &pdc, pds.data());
    VkPhysicalDevice phys = pds[0];
    VkPhysicalDeviceProperties props{}; vkGetPhysicalDeviceProperties(phys, &props);
    VkPhysicalDeviceMemoryProperties mp{}; vkGetPhysicalDeviceMemoryProperties(phys, &mp);
    const double tickMs = double(props.limits.timestampPeriod) * 1e-6;
    uint32_t qfc = 0; vkGetPhysicalDeviceQueueFamilyProperties(phys, &qfc, nullptr);
    std::vector<VkQueueFamilyProperties> qfps(qfc); vkGetPhysicalDeviceQueueFamilyProperties(phys, &qfc, qfps.data());
    uint32_t gfxFam = 0, tsBits = qfps[0].timestampValidBits;
    const uint64_t tsMask = (tsBits >= 64) ? ~0ull : ((1ull << tsBits) - 1ull);

    uint32_t dec = 0; vkEnumerateDeviceExtensionProperties(phys, nullptr, &dec, nullptr);
    std::vector<VkExtensionProperties> dexts(dec); vkEnumerateDeviceExtensionProperties(phys, nullptr, &dec, dexts.data());
    auto hasDExt = [&](const char* n) { for (const auto& e : dexts) if (std::strcmp(e.extensionName, n) == 0) return true; return false; };
    std::vector<const char*> reqDExts = {VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME, VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME};
    const bool hasCalTs = hasDExt(VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME);
    if (hasCalTs) reqDExts.push_back(VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME);
    VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES}; f12.timelineSemaphore = VK_TRUE;
    VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, &f12};
    f13.synchronization2 = VK_TRUE; f13.dynamicRendering = VK_TRUE;
    float qprio = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, gfxFam, 1, &qprio};
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f13};
    dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = uint32_t(reqDExts.size()); dci.ppEnabledExtensionNames = reqDExts.data();
    VkDevice dev = VK_NULL_HANDLE; vk_check(vkCreateDevice(phys, &dci, nullptr, &dev), "vkCreateDevice(dxgi_direct)");

    #define LD(fn) auto fn = reinterpret_cast<PFN_##fn>(vkGetDeviceProcAddr(dev, #fn))
    LD(vkDestroyDevice); LD(vkDeviceWaitIdle); LD(vkGetDeviceQueue);
    LD(vkCreateImage); LD(vkDestroyImage); LD(vkGetImageMemoryRequirements);
    LD(vkAllocateMemory); LD(vkFreeMemory); LD(vkBindImageMemory);
    LD(vkCreateImageView); LD(vkDestroyImageView);
    LD(vkCreateCommandPool); LD(vkDestroyCommandPool);
    LD(vkAllocateCommandBuffers); LD(vkResetCommandBuffer); LD(vkBeginCommandBuffer); LD(vkEndCommandBuffer);
    LD(vkQueueSubmit2); LD(vkCreateSemaphore); LD(vkDestroySemaphore); LD(vkWaitSemaphores);
    LD(vkCreateFence); LD(vkDestroyFence); LD(vkWaitForFences); LD(vkResetFences);
    LD(vkCreateQueryPool); LD(vkDestroyQueryPool); LD(vkGetQueryPoolResults);
    LD(vkCmdResetQueryPool); LD(vkCmdWriteTimestamp2); LD(vkCmdPipelineBarrier2);
    LD(vkCmdBeginRendering); LD(vkCmdEndRendering);
    LD(vkCmdBindPipeline); LD(vkCmdSetViewport); LD(vkCmdSetScissor); LD(vkCmdPushConstants); LD(vkCmdDraw);
    auto pGetWin32MemProps = reinterpret_cast<PFN_vkGetMemoryWin32HandlePropertiesKHR>(vkGetDeviceProcAddr(dev, "vkGetMemoryWin32HandlePropertiesKHR"));
    auto pImportSemWin32 = reinterpret_cast<PFN_vkImportSemaphoreWin32HandleKHR>(vkGetDeviceProcAddr(dev, "vkImportSemaphoreWin32HandleKHR"));
    auto pGetCalTs = hasCalTs ? reinterpret_cast<PFN_vkGetCalibratedTimestampsKHR>(vkGetDeviceProcAddr(dev, "vkGetCalibratedTimestampsKHR")) : nullptr;
    #undef LD

    VkQueue gfxQ = VK_NULL_HANDLE; vkGetDeviceQueue(dev, gfxFam, 0, &gfxQ);
    hexen::vk_clock::CalibratedClock clk; clk.configure(tickMs, tsMask, qms, 500.0);
    auto refreshClk = [&](bool force) {
        if (!pGetCalTs) return;
        const double now = now_ms(); if (!force && !clk.needs_refresh(now)) return;
        VkCalibratedTimestampInfoKHR infos[2]{
            {VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR, nullptr, VK_TIME_DOMAIN_DEVICE_KHR},
            {VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR, nullptr, VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR},
        };
        uint64_t ts[2]{}; uint64_t maxDev = 0;
        if (pGetCalTs(dev, 2, infos, ts, &maxDev) == VK_SUCCESS) clk.update(ts[0], ts[1], maxDev, now);
    };
    refreshClk(true);

    std::vector<VkImage> bbImgs(nBuf); std::vector<VkDeviceMemory> bbMems(nBuf); std::vector<VkImageView> bbViews(nBuf);
    for (UINT i = 0; i < nBuf; ++i) {
        VkMemoryWin32HandlePropertiesKHR hprops{VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR};
        vk_check(pGetWin32MemProps(dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT, bbHandles[i], &hprops), "vkGetMemoryWin32HandlePropertiesKHR(BB)");
        VkExternalMemoryImageCreateInfo emi{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
        emi.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT;
        VkImageCreateInfo ici2{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, &emi};
        ici2.imageType = VK_IMAGE_TYPE_2D; ici2.format = vFmt;
        ici2.extent = {uint32_t(opt.width), uint32_t(opt.height), 1};
        ici2.mipLevels = 1; ici2.arrayLayers = 1; ici2.samples = VK_SAMPLE_COUNT_1_BIT;
        ici2.tiling = VK_IMAGE_TILING_OPTIMAL; ici2.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        vk_check(vkCreateImage(dev, &ici2, nullptr, &bbImgs[i]), "vkCreateImage(BB)");
        VkMemoryRequirements req{}; vkGetImageMemoryRequirements(dev, bbImgs[i], &req);
        VkMemoryDedicatedAllocateInfo dai{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO}; dai.image = bbImgs[i];
        VkImportMemoryWin32HandleInfoKHR imi{VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR, &dai};
        imi.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT; imi.handle = bbHandles[i];
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &imi};
        mai.allocationSize = req.size;
        mai.memoryTypeIndex = find_mem_type(mp, req.memoryTypeBits & hprops.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        vk_check(vkAllocateMemory(dev, &mai, nullptr, &bbMems[i]), "vkAllocateMemory(BB)");
        vk_check(vkBindImageMemory(dev, bbImgs[i], bbMems[i], 0), "vkBindImageMemory(BB)");
        CloseHandle(bbHandles[i]);
        VkImageViewCreateInfo iv{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        iv.image = bbImgs[i]; iv.viewType = VK_IMAGE_VIEW_TYPE_2D; iv.format = vFmt;
        iv.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vk_check(vkCreateImageView(dev, &iv, nullptr, &bbViews[i]), "vkCreateImageView(BB)");
    }

    VkSemaphore sharedSem = VK_NULL_HANDLE;
    if (!cpu_handover) {
        VkSemaphoreTypeCreateInfo stci{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, nullptr, VK_SEMAPHORE_TYPE_TIMELINE, 0};
        VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &stci};
        vk_check(vkCreateSemaphore(dev, &sci, nullptr, &sharedSem), "sharedSem");
        VkImportSemaphoreWin32HandleInfoKHR isi{VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR};
        isi.semaphore = sharedSem; isi.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT; isi.handle = vkFenceHandle;
        vk_check(pImportSemWin32(dev, &isi), "vkImportSemaphoreWin32HandleKHR(BB)");
        CloseHandle(vkFenceHandle);
    }

    VkSemaphoreTypeCreateInfo dst{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, nullptr, VK_SEMAPHORE_TYPE_TIMELINE, 0};
    VkSemaphoreCreateInfo dsci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &dst};
    VkSemaphore drawDoneSem = VK_NULL_HANDLE;
    vk_check(vkCreateSemaphore(dev, &dsci, nullptr, &drawDoneSem), "drawDoneSem");

    VkLoadPipeline loadPipe;
    if (opt.draw_load > 0 || opt.verify_pattern) loadPipe.create(dev, vkGetDeviceProcAddr, vFmt);

    const int kSlots = int(nBuf);
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, gfxFam};
    vk_check(vkCreateCommandPool(dev, &cpci, nullptr, &pool), "vkCreateCommandPool");
    std::vector<VkCommandBuffer> cmds(kSlots);
    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, uint32_t(kSlots)};
    vk_check(vkAllocateCommandBuffers(dev, &cbai, cmds.data()), "vkAllocateCommandBuffers");
    std::vector<VkFence> fences(kSlots);
    for (int i = 0; i < kSlots; ++i) {
        VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, VK_FENCE_CREATE_SIGNALED_BIT};
        vk_check(vkCreateFence(dev, &fci, nullptr, &fences[i]), "vkCreateFence");
    }
    VkQueryPool qpool = VK_NULL_HANDLE;
    VkQueryPoolCreateInfo qpci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, nullptr, 0, VK_QUERY_TYPE_TIMESTAMP, uint32_t(kSlots * 2), 0};
    vk_check(vkCreateQueryPool(dev, &qpci, nullptr, &qpool), "vkCreateQueryPool");

    // Watcher/presenter thread (for cpu_handover, waits drawDoneSem then calls Present1 on empty directQ;
    // for gpu_handover, only watches drawDoneSem for host_complete timing).
    struct WorkItem { UINT bbIdx = 0; uint64_t ticket = 0; uint32_t frameId = 0; double submitWallMs = 0.0; };
    std::mutex qmu, rmu; std::condition_variable qcv, spaceCv;
    std::deque<WorkItem> wq;
    std::unordered_map<uint64_t, double> hostCompleteMap;
    std::unordered_map<uint64_t, int64_t> presentQpcMap;
    std::atomic<int> inFlight{0};
    bool wquit = false;
    int patChecked = 0, patPassed = 0;
    std::string patLastDetail;

    std::thread worker([&]() {
        for (;;) {
            WorkItem it{};
            {
                std::unique_lock<std::mutex> lk(qmu);
                qcv.wait(lk, [&]() { return wquit || !wq.empty(); });
                if (wquit && wq.empty()) return;
                it = wq.front(); wq.pop_front();
            }
            VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, nullptr, 0, 1, &drawDoneSem, &it.ticket};
            if (vkWaitSemaphores(dev, &wi, 500000000ull) == VK_SUCCESS) {
                const double svc = std::max(0.0, now_ms() - it.submitWallMs);
                {
                    std::lock_guard<std::mutex> rlk(rmu);
                    hostCompleteMap[it.ticket] = svc;
                }
                if (cpu_handover) {
                    if (opt.verify_pattern && (it.frameId % 20 == 5) && patChecked < 10) {
                        std::string det;
                        bool ok = verify_d3d12_pattern(d12.Get(), directQ.Get(), bbufs[it.bbIdx].Get(),
                                                       D3D12_RESOURCE_STATE_PRESENT, opt.width, opt.height, opt.hdr, it.frameId, det);
                        ++patChecked; if (ok) ++patPassed; patLastDetail = det;
                    }
                    const int64_t pq = qpc_now();
                    DXGI_PRESENT_PARAMETERS pp{};
                    sc3->Present1(1, 0, &pp);
                    std::lock_guard<std::mutex> rlk(rmu);
                    presentQpcMap[it.ticket] = pq;
                }
            }
            if (cpu_handover) {
                inFlight.fetch_sub(1, std::memory_order_acq_rel);
                spaceCv.notify_all();
            }
        }
    });

    struct PendingSlot {
        bool valid = false, record = false, has_s2p = false;
        uint64_t submitTick = 0, ticket = 0;
        double pickupMs = 0.0, submitWallMs = 0.0, s2pMs = 0.0;
        int64_t presentQpc = 0;
    };
    std::vector<PendingSlot> pend(kSlots);
    std::vector<Row> rows;
    auto harvest = [&](int slot) {
        auto& p = pend[slot];
        if (!p.valid) return;
        p.valid = false;
        if (!p.record) return;
        uint64_t ts[2]{};
        if (vkGetQueryPoolResults(dev, qpool, uint32_t(slot * 2), 2, sizeof(ts), ts, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
            const auto tm = clk.compute_submit_timing(p.submitTick, ts[0], ts[1]);
            if (tm.valid) {
                Row r{};
                r.present_qpc = p.presentQpc;
                r.cap_to_submit_ms = std::max(0.0, p.submitWallMs - p.pickupMs);
                r.submit_to_gpu_start_ms = tm.queue_wait_ms;
                r.gpu_start_to_end_ms = tm.gpu_exec_ms;
                r.submit_to_present_ms = double(p.presentQpc) * qms - p.submitWallMs;
                r.has_source_to_pickup = p.has_s2p;
                r.source_to_pickup_ms = p.s2pMs;
                r.ticket = p.ticket;
                r.draw_end_wall_ms = p.submitWallMs + tm.queue_wait_ms + tm.gpu_exec_ms;
                rows.push_back(r);
            }
        }
    };

    const double tBoot = now_ms();
    const double tRecStart = tBoot + opt.warmup_s * 1000.0;
    const double tEnd = tRecStart + opt.seconds * 1000.0;
    int64_t qpcStart = 0, qpcEnd = 0;
    uint64_t seq = 0; uint32_t frame = 0;

    while (now_ms() < tEnd) {
        pump_messages();
        double pickupMs = 0.0, s2pMs = 0.0; bool hasS2p = false;
        if (!pacer.wait_next(pickupMs, hasS2p, s2pMs)) continue;
        if (cpu_handover) {
            // Note: DXGI GetCurrentBackBufferIndex only advances AFTER Present1 is called,
            // so cpu_handover uses depth-1 handover before querying next backbuffer index
            // (or WaitForSingleObject(waitObj) after). Wait for prior cpu_handover Present1!
            std::unique_lock<std::mutex> lk(qmu);
            spaceCv.wait_for(lk, std::chrono::milliseconds(250), [&]() { return inFlight.load() == 0; });
        }
        if (opt.wait_depth > 0 && waitObj) WaitForSingleObject(waitObj, 250);

        const UINT backIdx = sc3->GetCurrentBackBufferIndex();
        const int slot = int(backIdx);
        vkWaitForFences(dev, 1, &fences[slot], VK_TRUE, 2000000000ull);
        harvest(slot);
        vkResetFences(dev, 1, &fences[slot]);

        VkCommandBuffer cmd = cmds[slot];
        vkResetCommandBuffer(cmd, 0);
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        vkBeginCommandBuffer(cmd, &bi);
        vkCmdResetQueryPool(cmd, qpool, uint32_t(slot * 2), 2);
        vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, qpool, uint32_t(slot * 2 + 0));

        VkImageMemoryBarrier2 scPre{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        scPre.srcStageMask = VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT;
        scPre.dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        scPre.dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        scPre.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED; scPre.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        scPre.srcQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL; scPre.dstQueueFamilyIndex = gfxFam;
        scPre.image = bbImgs[backIdx]; scPre.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkDependencyInfo preDep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0, 0, nullptr, 0, nullptr, 1, &scPre};
        vkCmdPipelineBarrier2(cmd, &preDep);

        VkRenderingAttachmentInfo ca{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        ca.imageView = bbViews[backIdx]; ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ca.loadOp = (opt.draw_load > 0 || opt.verify_pattern) ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : VK_ATTACHMENT_LOAD_OP_CLEAR;
        ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        ca.clearValue.color = {{0.04f + 0.02f * float(frame & 7), 0.06f, 0.10f, 1.0f}};
        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea = {{0, 0}, {uint32_t(opt.width), uint32_t(opt.height)}};
        ri.layerCount = 1; ri.colorAttachmentCount = 1; ri.pColorAttachments = &ca;
        vkCmdBeginRendering(cmd, &ri);
        if (opt.draw_load > 0 || opt.verify_pattern) {
            VkViewport vp{0.0f, 0.0f, float(opt.width), float(opt.height), 0.0f, 1.0f};
            VkRect2D scRect{{0, 0}, {uint32_t(opt.width), uint32_t(opt.height)}};
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, loadPipe.pipe);
            vkCmdSetViewport(cmd, 0, 1, &vp); vkCmdSetScissor(cmd, 0, 1, &scRect);
            uint32_t pc[4] = {frame + 1u, opt.draw_load, uint32_t(opt.width), uint32_t(opt.height)};
            vkCmdPushConstants(cmd, loadPipe.layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc), pc);
            vkCmdDraw(cmd, 3, 1, 0, 0);
        }
        vkCmdEndRendering(cmd);

        VkImageMemoryBarrier2 scPost{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        scPost.srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        scPost.srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        scPost.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        scPost.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL; scPost.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        scPost.srcQueueFamilyIndex = gfxFam; scPost.dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
        scPost.image = bbImgs[backIdx]; scPost.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkDependencyInfo postDep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0, 0, nullptr, 0, nullptr, 1, &scPost};
        vkCmdPipelineBarrier2(cmd, &postDep);
        vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, qpool, uint32_t(slot * 2 + 1));
        vkEndCommandBuffer(cmd);

        refreshClk(false);
        const uint64_t ticket = ++seq;
        VkCommandBufferSubmitInfo cbs{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, cmd, 0};
        VkSemaphoreSubmitInfo sigs[2]{};
        uint32_t scCnt = 0;
        sigs[scCnt++] = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, drawDoneSem, ticket, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0};
        if (!cpu_handover) {
            sigs[scCnt++] = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, sharedSem, ticket, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0};
        }
        VkSubmitInfo2 sub{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
        sub.commandBufferInfoCount = 1; sub.pCommandBufferInfos = &cbs;
        sub.signalSemaphoreInfoCount = scCnt; sub.pSignalSemaphoreInfos = sigs;

        const int64_t subQpc = qpc_now();
        const double subWallMs = double(subQpc) * qms;
        vk_check(vkQueueSubmit2(gfxQ, 1, &sub, fences[slot]), "vkQueueSubmit2(dxgi_direct)");

        int64_t presQpc = subQpc;
        if (cpu_handover) {
            inFlight.fetch_add(1, std::memory_order_acq_rel);
            {
                std::lock_guard<std::mutex> lk(qmu);
                wq.push_back({backIdx, ticket, frame + 1u, subWallMs});
            }
            qcv.notify_one();
        } else {
            {
                std::lock_guard<std::mutex> lk(qmu);
                wq.push_back({backIdx, ticket, frame + 1u, subWallMs});
            }
            qcv.notify_one();
            hr_check(directQ->Wait(vkDoneFence.Get(), ticket), "directQ Wait(dxgi_direct)");
            if (opt.verify_pattern && ((frame + 1u) % 20 == 5) && patChecked < 10) {
                std::string det;
                bool ok = verify_d3d12_pattern(d12.Get(), directQ.Get(), bbufs[backIdx].Get(),
                                               D3D12_RESOURCE_STATE_PRESENT, opt.width, opt.height, opt.hdr, frame + 1u, det);
                ++patChecked; if (ok) ++patPassed; patLastDetail = det;
            }
            presQpc = qpc_now();
            DXGI_PRESENT_PARAMETERS pp{};
            hr_check(sc3->Present1(1, 0, &pp), "sc3 Present1(dxgi_direct)");
        }

        const bool inWin = (subWallMs >= tRecStart);
        if (inWin) {
            if (qpcStart == 0) qpcStart = presQpc;
            qpcEnd = presQpc;
        }
        pend[slot] = {true, inWin, hasS2p, uint64_t(subQpc), ticket, pickupMs, subWallMs, s2pMs, presQpc};
        ++frame;
    }

    {
        std::lock_guard<std::mutex> lk(qmu);
        wquit = true;
    }
    qcv.notify_all();
    worker.join();
    vkDeviceWaitIdle(dev);
    for (int i = 0; i < kSlots; ++i) harvest(i);

    int64_t minPq = 0, maxPq = 0;
    {
        std::lock_guard<std::mutex> rlk(rmu);
        for (auto& r : rows) {
            auto hit = hostCompleteMap.find(r.ticket);
            if (hit != hostCompleteMap.end()) {
                r.submit_to_host_complete_ms = hit->second;
                r.draw_end_to_host_complete_ms = hit->second - (r.submit_to_gpu_start_ms + r.gpu_start_to_end_ms);
            }
            if (cpu_handover) {
                auto pit = presentQpcMap.find(r.ticket);
                if (pit != presentQpcMap.end() && pit->second > 0) {
                    r.present_qpc = pit->second;
                    const double subWall = r.draw_end_wall_ms - r.submit_to_gpu_start_ms - r.gpu_start_to_end_ms;
                    r.submit_to_present_ms = double(r.present_qpc) * qms - subWall;
                }
            }
            if (r.present_qpc > 0) {
                if (minPq == 0 || r.present_qpc < minPq) minPq = r.present_qpc;
                if (r.present_qpc > maxPq) maxPq = r.present_qpc;
            }
        }
    }
    if (minPq > 0 && maxPq > minPq) { qpcStart = minPq - g_qpc_hz / 20; qpcEnd = maxPq + g_qpc_hz / 20; }

    Json extra{{"wgc_frames", pacer.wgc_frames}, {"wgc_dropped", pacer.wgc_dropped}};
    if (opt.verify_pattern) extra["pattern_verify"] = {{"checked", patChecked}, {"passed", patPassed}, {"last_detail", patLastDetail}};
    print_probe_summary(opt.mode.c_str(), rows, extra);
    if (!opt.json_path.empty()) write_probe_json(opt.json_path, opt, qpcStart, qpcEnd, rows, contender_ms, extra);

    if (waitObj) CloseHandle(waitObj);
    if (opt.draw_load > 0 || opt.verify_pattern) loadPipe.destroy(dev, vkGetDeviceProcAddr);
    if (sharedSem) vkDestroySemaphore(dev, sharedSem, nullptr);
    vkDestroySemaphore(dev, drawDoneSem, nullptr);
    vkDestroyQueryPool(dev, qpool, nullptr);
    for (int i = 0; i < kSlots; ++i) vkDestroyFence(dev, fences[i], nullptr);
    vkDestroyCommandPool(dev, pool, nullptr);
    for (UINT i = 0; i < nBuf; ++i) {
        vkDestroyImageView(dev, bbViews[i], nullptr);
        vkDestroyImage(dev, bbImgs[i], nullptr);
        vkFreeMemory(dev, bbMems[i], nullptr);
    }
    vkDestroyDevice(dev, nullptr);
    vkDestroyInstance(inst, nullptr);
    FreeLibrary(vkLib);
}

// ============================================================================================
// Control Mode: dx12 (DX12 FLIP_DISCARD depth 2 with identical fullscreen shader & pattern)
// ============================================================================================
void run_dx12_control(const Options& opt, HWND hwnd, FramePacer& pacer, double contender_ms) {
    const double qms = 1000.0 / double(g_qpc_hz);
    const DXGI_FORMAT dFmt = opt.hdr ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;
    ComPtr<IDXGIFactory4> fac; hr_check(CreateDXGIFactory1(IID_PPV_ARGS(&fac)), "CreateDXGIFactory1");
    ComPtr<ID3D12Device> dev; hr_check(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)), "D3D12CreateDevice");
    D3D12_COMMAND_QUEUE_DESC qd{}; qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> queue; hr_check(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)), "CreateCommandQueue");

    DXGI_SWAP_CHAIN_DESC1 scd{};
    scd.Width = UINT(opt.width); scd.Height = UINT(opt.height);
    scd.Format = dFmt; scd.SampleDesc.Count = 1;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.BufferCount = UINT(std::max(2, opt.images));
    scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    scd.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    ComPtr<IDXGISwapChain1> sc1; hr_check(fac->CreateSwapChainForHwnd(queue.Get(), hwnd, &scd, nullptr, nullptr, &sc1), "CreateSwapChainForHwnd");
    ComPtr<IDXGISwapChain3> sc3; hr_check(sc1.As(&sc3), "IDXGISwapChain3");
    if (opt.hdr) sc3->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709);
    sc3->SetMaximumFrameLatency(UINT(std::max(1, opt.wait_depth)));
    HANDLE waitObj = sc3->GetFrameLatencyWaitableObject();

    const UINT nBuf = scd.BufferCount;
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, nBuf, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    ComPtr<ID3D12DescriptorHeap> rtvHeap; hr_check(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvHeap)), "RTVHeap");
    const UINT rtvInc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    std::vector<ComPtr<ID3D12Resource>> bbufs(nBuf);
    for (UINT i = 0; i < nBuf; ++i) {
        hr_check(sc3->GetBuffer(i, IID_PPV_ARGS(&bbufs[i])), "GetBuffer");
        auto h = rtvHeap->GetCPUDescriptorHandleForHeapStart(); h.ptr += SIZE_T(i) * rtvInc;
        dev->CreateRenderTargetView(bbufs[i].Get(), nullptr, h);
    }

    // Matching HLSL load shader when --draw-load > 0
    ComPtr<ID3D12RootSignature> rs; ComPtr<ID3D12PipelineState> pso;
    if (opt.draw_load > 0) {
        static const char* kVs = R"(
            float4 main(uint vid : SV_VertexID) : SV_Position {
                float x = (vid == 2) ? 3.0 : -1.0;
                float y = (vid == 1) ? 3.0 : -1.0;
                return float4(x, y, 0.0, 1.0);
            }
        )";
        static const char* kPs = R"(
            cbuffer PC : register(b0) { uint frameId; uint loops; uint width; uint height; };
            float4 main(float4 pos : SV_Position) : SV_Target {
                float2 vUv = pos.xy / max(float2(width, height), float2(1.0, 1.0));
                float4 acc = float4(vUv.x, vUv.y, float(frameId & 255u) / 255.0, 1.0);
                [loop] for (uint i = 0; i < loops; ++i) {
                    acc = frac(acc * float4(1.013, 0.997, 1.029, 0.991) + float4(0.11, 0.17, 0.23, 0.05));
                    acc.xy = float2(sin(acc.x * 6.2831853) * 0.5 + 0.5, cos(acc.y * 6.2831853) * 0.5 + 0.5);
                }
                float fR = float((frameId * 37u + 17u) & 255u) / 255.0;
                float fG = float((frameId * 73u + 53u) & 255u) / 255.0;
                float fB = float((frameId * 113u + 89u) & 255u) / 255.0;
                float eps = (acc.x + acc.y) * 1e-4;
                float3 col = float3(fR, fG, fB) * 0.20 + eps;
                float barX = float((frameId * 19u) & 255u) / 256.0;
                if (abs(vUv.x - barX) < 0.008) col = float3(0.40, 0.85, 0.30) + eps;
                return float4(col, 1.0);
            }
        )";
        ComPtr<ID3DBlob> vs, ps, err, rsb;
        hr_check(D3DCompile(kVs, std::strlen(kVs), "vs", nullptr, nullptr, "main", "vs_5_0", 0, 0, &vs, &err), "dx12 VS");
        hr_check(D3DCompile(kPs, std::strlen(kPs), "ps", nullptr, nullptr, "main", "ps_5_0", 0, 0, &ps, &err), "dx12 PS");
        D3D12_ROOT_PARAMETER rp{};
        rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        rp.Constants = {0, 0, 4}; rp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_ROOT_SIGNATURE_DESC rsd{1, &rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        hr_check(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rsb, &err), "dx12 RS");
        hr_check(dev->CreateRootSignature(0, rsb->GetBufferPointer(), rsb->GetBufferSize(), IID_PPV_ARGS(&rs)), "dx12 CreateRS");
        D3D12_GRAPHICS_PIPELINE_STATE_DESC gpso{};
        gpso.pRootSignature = rs.Get();
        gpso.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
        gpso.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
        gpso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        gpso.SampleMask = UINT_MAX;
        gpso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        gpso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        gpso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        gpso.NumRenderTargets = 1; gpso.RTVFormats[0] = dFmt; gpso.SampleDesc.Count = 1;
        hr_check(dev->CreateGraphicsPipelineState(&gpso, IID_PPV_ARGS(&pso)), "dx12 PSO");
    }

    constexpr int kSlots = 4;
    ComPtr<ID3D12CommandAllocator> allocs[kSlots]; ComPtr<ID3D12GraphicsCommandList> cmd;
    for (int i = 0; i < kSlots; ++i) hr_check(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocs[i])), "alloc");
    hr_check(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocs[0].Get(), nullptr, IID_PPV_ARGS(&cmd)), "cmd");
    cmd->Close();

    D3D12_QUERY_HEAP_DESC qhd{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, UINT(kSlots * 2), 0};
    ComPtr<ID3D12QueryHeap> qheap; hr_check(dev->CreateQueryHeap(&qhd, IID_PPV_ARGS(&qheap)), "QueryHeap");
    D3D12_HEAP_PROPERTIES rbp{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC rbd{}; rbd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rbd.Width = kSlots * 2 * sizeof(uint64_t); rbd.Height = 1; rbd.DepthOrArraySize = 1; rbd.MipLevels = 1;
    rbd.SampleDesc.Count = 1; rbd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> qrb; hr_check(dev->CreateCommittedResource(&rbp, D3D12_HEAP_FLAG_NONE, &rbd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&qrb)), "qrb");
    uint64_t* qmapped = nullptr; hr_check(qrb->Map(0, nullptr, reinterpret_cast<void**>(&qmapped)), "qrb map");
    UINT64 gpuFreq = 0; hr_check(queue->GetTimestampFrequency(&gpuFreq), "GetTimestampFrequency");
    const double gpuTickMs = 1000.0 / double(gpuFreq);

    ComPtr<ID3D12Fence> fence; hr_check(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "fence");
    HANDLE slotEv = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HANDLE watchEv = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    std::mutex wmu, rmu; std::condition_variable wcv;
    std::deque<std::pair<uint64_t, double>> wq;
    std::unordered_map<uint64_t, double> hostCompleteMap;
    bool wquit = false;
    std::thread watcher([&]() {
        for (;;) {
            std::pair<uint64_t, double> it{};
            {
                std::unique_lock<std::mutex> lk(wmu);
                wcv.wait(lk, [&]() { return wquit || !wq.empty(); });
                if (wquit && wq.empty()) return;
                it = wq.front(); wq.pop_front();
            }
            if (fence->GetCompletedValue() < it.first) {
                fence->SetEventOnCompletion(it.first, watchEv);
                WaitForSingleObject(watchEv, 500);
            }
            const double svc = std::max(0.0, now_ms() - it.second);
            std::lock_guard<std::mutex> rlk(rmu);
            hostCompleteMap[it.first] = svc;
        }
    });

    struct PendingSlot {
        bool valid = false, record = false, has_s2p = false;
        uint64_t ticket = 0;
        double pickupMs = 0.0, submitWallMs = 0.0, s2pMs = 0.0;
        int64_t presentQpc = 0;
        UINT64 calGpu = 0, calCpu = 0;
    } pend[kSlots]{};

    std::vector<Row> rows;
    auto harvest = [&](int slot) {
        auto& p = pend[slot];
        if (!p.valid) return;
        p.valid = false;
        if (!p.record) return;
        const uint64_t t0 = qmapped[slot * 2 + 0], t1 = qmapped[slot * 2 + 1];
        const double calCpuMs = double(p.calCpu) * qms;
        const double startMs = calCpuMs + double(int64_t(t0 - p.calGpu)) * gpuTickMs;
        const double endMs = calCpuMs + double(int64_t(t1 - p.calGpu)) * gpuTickMs;
        const double s2g = std::max(0.0, startMs - p.submitWallMs);
        const double g2e = std::max(0.0, endMs - startMs);
        if (s2g < 500.0 && g2e < 500.0) {
            Row r{};
            r.present_qpc = p.presentQpc;
            r.cap_to_submit_ms = std::max(0.0, p.submitWallMs - p.pickupMs);
            r.submit_to_gpu_start_ms = s2g;
            r.gpu_start_to_end_ms = g2e;
            r.submit_to_present_ms = double(p.presentQpc) * qms - p.submitWallMs;
            r.has_source_to_pickup = p.has_s2p;
            r.source_to_pickup_ms = p.s2pMs;
            r.ticket = p.ticket;
            rows.push_back(r);
        }
    };

    const double tBoot = now_ms();
    const double tRecStart = tBoot + opt.warmup_s * 1000.0;
    const double tEnd = tRecStart + opt.seconds * 1000.0;
    int64_t qpcStart = 0, qpcEnd = 0;
    uint64_t seq = 0; uint32_t frame = 0;

    while (now_ms() < tEnd) {
        pump_messages();
        if (opt.wait_depth > 0 && waitObj) WaitForSingleObject(waitObj, 250);
        double pickupMs = 0.0, s2pMs = 0.0; bool hasS2p = false;
        if (!pacer.wait_next(pickupMs, hasS2p, s2pMs)) continue;

        const int slot = int(frame % kSlots);
        if (pend[slot].valid && fence->GetCompletedValue() < pend[slot].ticket) {
            fence->SetEventOnCompletion(pend[slot].ticket, slotEv);
            WaitForSingleObject(slotEv, 2000);
        }
        harvest(slot);

        const UINT bi = sc3->GetCurrentBackBufferIndex();
        allocs[slot]->Reset();
        cmd->Reset(allocs[slot].Get(), pso.Get());
        cmd->EndQuery(qheap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, UINT(slot * 2 + 0));
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = {bbufs[bi].Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET};
        cmd->ResourceBarrier(1, &b);
        auto rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart(); rtv.ptr += SIZE_T(bi) * rtvInc;
        if (opt.draw_load > 0) {
            D3D12_VIEWPORT vp{0.0f, 0.0f, float(opt.width), float(opt.height), 0.0f, 1.0f};
            D3D12_RECT sc{0, 0, opt.width, opt.height};
            cmd->SetGraphicsRootSignature(rs.Get());
            cmd->RSSetViewports(1, &vp); cmd->RSSetScissorRects(1, &sc);
            cmd->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
            cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            UINT pc[4] = {frame + 1u, opt.draw_load, UINT(opt.width), UINT(opt.height)};
            cmd->SetGraphicsRoot32BitConstants(0, 4, pc, 0);
            cmd->DrawInstanced(3, 1, 0, 0);
        } else {
            const float clr[4] = {0.04f + 0.02f * float(frame & 7), 0.06f, 0.10f, 1.0f};
            cmd->ClearRenderTargetView(rtv, clr, 0, nullptr);
        }
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET; b.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        cmd->ResourceBarrier(1, &b);
        cmd->EndQuery(qheap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, UINT(slot * 2 + 1));
        cmd->ResolveQueryData(qheap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, UINT(slot * 2), 2, qrb.Get(), UINT64(slot * 2 * sizeof(uint64_t)));
        cmd->Close();

        UINT64 calG = 0, calC = 0; queue->GetClockCalibration(&calG, &calC);
        const int64_t subQpc = qpc_now();
        const double subWallMs = double(subQpc) * qms;
        ID3D12CommandList* cl = cmd.Get();
        queue->ExecuteCommandLists(1, &cl);
        const uint64_t ticket = ++seq;
        queue->Signal(fence.Get(), ticket);
        {
            std::lock_guard<std::mutex> lk(wmu);
            wq.push_back({ticket, subWallMs});
        }
        wcv.notify_one();

        const int64_t presQpc = qpc_now();
        DXGI_PRESENT_PARAMETERS pp{};
        sc3->Present1(1, 0, &pp);
        const bool inWin = (subWallMs >= tRecStart);
        if (inWin) {
            if (qpcStart == 0) qpcStart = presQpc;
            qpcEnd = presQpc;
        }
        pend[slot] = {true, inWin, hasS2p, ticket, pickupMs, subWallMs, s2pMs, presQpc, calG, calC};
        ++frame;
    }

    if (seq > 0 && fence->GetCompletedValue() < seq) {
        fence->SetEventOnCompletion(seq, slotEv);
        WaitForSingleObject(slotEv, 2000);
    }
    for (int i = 0; i < kSlots; ++i) harvest(i);
    {
        std::lock_guard<std::mutex> lk(wmu);
        wquit = true;
    }
    wcv.notify_all();
    watcher.join();
    {
        std::lock_guard<std::mutex> rlk(rmu);
        for (auto& r : rows) {
            auto it = hostCompleteMap.find(r.ticket);
            if (it != hostCompleteMap.end()) {
                r.submit_to_host_complete_ms = it->second;
                r.draw_end_to_host_complete_ms = it->second - (r.submit_to_gpu_start_ms + r.gpu_start_to_end_ms);
            }
        }
    }

    Json extra{{"wgc_frames", pacer.wgc_frames}, {"wgc_dropped", pacer.wgc_dropped}};
    print_probe_summary("dx12", rows, extra);
    if (!opt.json_path.empty()) write_probe_json(opt.json_path, opt, qpcStart, qpcEnd, rows, contender_ms, extra);
    CloseHandle(slotEv); CloseHandle(watchEv);
    if (waitObj) CloseHandle(waitObj);
}

}  // namespace

int main(int argc, char** argv) try {
    RoInitialize(RO_INIT_MULTITHREADED);
    Options opt{};
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto need = [&]() -> std::string {
            if (i + 1 >= argc) throw std::runtime_error("missing arg for " + a);
            return argv[++i];
        };
        if (a == "--query-caps") opt.query_caps = true;
        else if (a == "--mode") opt.mode = need();
        else if (a == "--sdr") opt.hdr = false;
        else if (a == "--hdr") opt.hdr = true;
        else if (a == "--no-comp") opt.comp = false;
        else if (a == "--no-pid") opt.pid = false;
        else if (a == "--high-prio") opt.high_prio = true;
        else if (a == "--validate") opt.validate = true;
        else if (a == "--verify-pattern") opt.verify_pattern = true;
        else if (a == "--images") opt.images = std::atoi(need().c_str());
        else if (a == "--wait-depth") opt.wait_depth = std::atoi(need().c_str());
        else if (a == "--width") opt.width = std::atoi(need().c_str());
        else if (a == "--height") opt.height = std::atoi(need().c_str());
        else if (a == "--draw-load") opt.draw_load = uint32_t(std::strtoul(need().c_str(), nullptr, 10));
        else if (a == "--pace-fps") opt.pace_fps = std::atof(need().c_str());
        else if (a == "--seconds") opt.seconds = std::atof(need().c_str());
        else if (a == "--warmup") opt.warmup_s = std::atof(need().c_str());
        else if (a == "--contend-loops") opt.contend_loops = uint32_t(std::strtoul(need().c_str(), nullptr, 10));
        else if (a == "--capture-title") opt.capture_title = need();
        else if (a == "--json") opt.json_path = need();
    }

    if (opt.query_caps) {
        Json caps = run_query_caps(opt);
        if (!opt.json_path.empty()) {
            std::ofstream out(opt.json_path, std::ios::binary);
            out << caps.dump(2) << "\n";
        }
        std::printf("%s\n", caps.dump(2).c_str());
        RoUninitialize();
        return 0;
    }

    HWND target_hwnd = nullptr;
    if (!opt.capture_title.empty()) {
        target_hwnd = find_window_by_title(opt.capture_title);
        require(target_hwnd != nullptr, "Could not find visible window matching --capture-title " + opt.capture_title);
        RECT cr{}; GetClientRect(target_hwnd, &cr);
        if (cr.right - cr.left >= 320 && cr.bottom - cr.top >= 240) {
            opt.width = cr.right - cr.left;
            opt.height = cr.bottom - cr.top;
        }
    }

    const bool is_comp = (opt.mode == "comp_cpu" || opt.mode == "comp_gpu");
    HWND hwnd = make_window(opt.width, opt.height, is_comp);

    FramePacer pacer;
    pacer.init(opt, target_hwnd);

    D3D12Contender contender;
    double contender_ms = 0.0;
    if (opt.contend_loops > 0) {
        contender.init(opt.contend_loops);
        contender.start();
        Sleep(250);
        contender_ms = contender.frame_ms_last.load();
    }

    if (opt.mode == "vkswapchain" || opt.mode == "vk_hostwait_q0" || opt.mode == "vk_hostwait_q1") {
        run_vulkan_swapchain_modes(opt, hwnd, pacer, contender_ms);
    } else if (opt.mode == "comp_cpu" || opt.mode == "comp_gpu") {
        run_comp_swapchain_modes(opt, hwnd, pacer, contender_ms);
    } else if (opt.mode == "dxgi_direct_gpu" || opt.mode == "dxgi_direct_cpu") {
        run_dxgi_direct_modes(opt, hwnd, pacer, contender_ms);
    } else if (opt.mode == "dx12_copy_direct" || opt.mode == "dx12_copy_compute") {
        run_dx12_copy_modes(opt, hwnd, pacer, contender_ms);
    } else if (opt.mode == "dx12") {
        run_dx12_control(opt, hwnd, pacer, contender_ms);
    } else {
        throw std::runtime_error("Unknown --mode: " + opt.mode);
    }

    if (opt.contend_loops > 0) contender.stop();
    pacer.stop();
    DestroyWindow(hwnd);
    RoUninitialize();
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr, "[vk_win_presenter_probe] ERROR: %s\n", e.what());
    RoUninitialize();
    return 1;
}
