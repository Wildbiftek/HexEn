// HexEn r42 Step 1b: Minimal Vulkan 1.4 vs DX12 Clear+Present Post-Draw Latency Probe.
//
// Isolates Hypothesis A (hidden GPU tile/resolve work after draw-end timestamp) vs
// Hypothesis B (Vulkan WSI driver's own present-queue graphics work waiting behind
// a contending 3D game/workload before PresentMon's GPU-complete stamp).
//
// Zero shaders in the presenting path (ONLY clear + present!). Records per-frame:
//   - Calibrated GPU timestamps: submit -> gpu_start (TOP_OF_PIPE),
//     acquire_wait_gpu (pre-scPre -> post-scPre COLOR_ATTACHMENT_OUTPUT),
//     clear_after_acq (post-scPre -> post-EndRendering), draw_end (ALL_COMMANDS_BIT)
//   - Dedicated host-watcher thread waiting on timeline semaphore / D3D12 fence
//     immediately after submit (never polled at slot reuse!)
//   - Exact present_qpc aligned 1:1 with PresentMon render_present_ms & until_displayed_ms
//
// Can run standalone next to a real game (--contend-loops 0) or offline with an
// independent D3D12 3D raster contender (--contend-loops 120).

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#define VK_NO_PROTOTYPES
#define VK_USE_PLATFORM_WIN32_KHR

#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <vulkan/vulkan.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <mutex>
#include <condition_variable>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "vk_clock.hpp"

using Microsoft::WRL::ComPtr;

namespace {

void require(bool ok, const char* msg) {
    if (!ok) throw std::runtime_error(msg);
}

int64_t qpc_now() {
    LARGE_INTEGER li{};
    QueryPerformanceCounter(&li);
    return li.QuadPart;
}

double qpc_ms_scale() {
    LARGE_INTEGER f{};
    QueryPerformanceFrequency(&f);
    return 1000.0 / double(f.QuadPart);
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
        require(SUCCEEDED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev))), "contender D3D12Device");
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        require(SUCCEEDED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&directQ))), "contender DirectQ");
        for (int i = 0; i < 2; ++i)
            require(SUCCEEDED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocs[i]))), "contender alloc");
        require(SUCCEEDED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocs[0].Get(), nullptr, IID_PPV_ARGS(&cmd))), "contender cmd");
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
        require(SUCCEEDED(D3DCompile(kVs, std::strlen(kVs), "vs", nullptr, nullptr, "main", "vs_5_0", 0, 0, &vs, &err)), "contender VS");
        require(SUCCEEDED(D3DCompile(psSrc.c_str(), psSrc.size(), "ps", nullptr, nullptr, "main", "ps_5_0", 0, 0, &ps, &err)), "contender PS");

        D3D12_ROOT_SIGNATURE_DESC rsd{0, nullptr, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        ComPtr<ID3DBlob> rsb;
        require(SUCCEEDED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rsb, &err)), "contender RS");
        require(SUCCEEDED(dev->CreateRootSignature(0, rsb->GetBufferPointer(), rsb->GetBufferSize(), IID_PPV_ARGS(&rs))), "contender CreateRS");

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
        require(SUCCEEDED(dev->CreateGraphicsPipelineState(&gpso, IID_PPV_ARGS(&pso))), "contender PSO");

        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        hd.NumDescriptors = 1;
        require(SUCCEEDED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvHeap))), "contender RTVHeap");

        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = 2880; rd.Height = 1800; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        rd.SampleDesc.Count = 1;
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        require(SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
            D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&rtvTex))), "contender RTV");
        dev->CreateRenderTargetView(rtvTex.Get(), nullptr, rtvHeap->GetCPUDescriptorHandleForHeapStart());
        require(SUCCEEDED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))), "contender Fence");
        ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }

    void start() {
        running.store(true);
        thr = std::thread([this]() {
            const double qms = qpc_ms_scale();
            D3D12_VIEWPORT vp{0.0f, 0.0f, 2880.0f, 1800.0f, 0.0f, 1.0f};
            D3D12_RECT sc{0, 0, 2880, 1800};
            auto rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
            while (running.load(std::memory_order_relaxed)) {
                const uint64_t slot = fval & 1u;
                if (fval >= 2 && fence->GetCompletedValue() < fval - 1) {
                    fence->SetEventOnCompletion(fval - 1, ev);
                    WaitForSingleObject(ev, 3000);
                }
                const double t0 = double(qpc_now()) * qms;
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
                frame_ms_last.store(double(qpc_now()) * qms - t0, std::memory_order_relaxed);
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
    double clear_after_acq_ms = -1.0;
    double draw_end_to_host_complete_ms = -1.0;
    uint64_t ticket = 0;
};

struct Options {
    bool dx12 = false;
    bool hdr = true;
    bool comp = true;
    bool pid = true;
    bool high_prio = false;
    bool usage_transfer = false;
    bool acquire_top = false;
    int images = 3;
    int wait_depth = 2;
    int width = 2880;
    int height = 1800;
    double pace_fps = 30.0;
    double seconds = 6.0;
    double warmup_s = 1.0;
    uint32_t contend_loops = 0;
    std::string json_path;
};

HWND make_window(int w, int h) {
    static const wchar_t* kCls = L"HexEnMinPresentProbe";
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = kCls;
    RegisterClassExW(&wc);
    HWND hwnd = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        kCls, L"HexEnMinPresentProbe",
        WS_POPUP | WS_VISIBLE,
        0, 0, w, h, nullptr, nullptr, wc.hInstance, nullptr);
    require(hwnd != nullptr, "CreateWindowExW failed");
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

void write_json(const std::string& path, const Options& opt, int64_t freq,
                int64_t qpc_start, int64_t qpc_end, const std::vector<Row>& rows,
                double contender_ms) {
    auto r3 = [](double v) -> double { return (v < -0.5) ? -1.0 : std::round(v * 1000.0) * 0.001; };
    std::ofstream out(path, std::ios::binary);
    require(out.good(), "failed to open json output");
    out << "{\n";
    out << "  \"backend\": \"" << (opt.dx12 ? "dx12" : "vulkan") << "\",\n";
    out << "  \"hdr\": " << (opt.hdr ? "true" : "false") << ",\n";
    out << "  \"comp\": " << (opt.comp ? "true" : "false") << ",\n";
    out << "  \"pid\": " << (opt.pid ? "true" : "false") << ",\n";
    out << "  \"images\": " << opt.images << ",\n";
    out << "  \"wait_depth\": " << opt.wait_depth << ",\n";
    out << "  \"usage_transfer\": " << (opt.usage_transfer ? "true" : "false") << ",\n";
    out << "  \"high_prio\": " << (opt.high_prio ? "true" : "false") << ",\n";
    out << "  \"acquire_top\": " << (opt.acquire_top ? "true" : "false") << ",\n";
    out << "  \"width\": " << opt.width << ", \"height\": " << opt.height << ",\n";
    out << "  \"pace_fps\": " << opt.pace_fps << ",\n";
    out << "  \"contend_loops\": " << opt.contend_loops << ",\n";
    out << "  \"contender_frame_ms\": " << r3(contender_ms) << ",\n";
    out << "  \"qpc_frequency\": " << freq << ",\n";
    out << "  \"qpc_window\": [" << qpc_start << ", " << qpc_end << "],\n";
    out << "  \"frame_stage_split\": {\n";
    out << "    \"columns\": [\"present_qpc\", \"cap_to_submit_ms\", \"submit_to_gpu_start_ms\", "
           "\"gpu_start_to_end_ms\", \"submit_to_present_ms\", \"submit_to_host_complete_ms\", "
           "\"acquire_wait_gpu_ms\", \"recon_after_acq_ms\", \"draw_end_to_host_complete_ms\"],\n";
    out << "    \"rows\": [\n";
    for (size_t i = 0; i < rows.size(); ++i) {
        const auto& r = rows[i];
        out << "      [" << r.present_qpc << ", "
            << r3(r.cap_to_submit_ms) << ", "
            << r3(r.submit_to_gpu_start_ms) << ", "
            << r3(r.gpu_start_to_end_ms) << ", "
            << r3(r.submit_to_present_ms) << ", "
            << r3(r.submit_to_host_complete_ms) << ", "
            << r3(r.acquire_wait_gpu_ms) << ", "
            << r3(r.clear_after_acq_ms) << ", "
            << r3(r.draw_end_to_host_complete_ms) << "]"
            << (i + 1 < rows.size() ? "," : "") << "\n";
    }
    out << "    ]\n  }\n}\n";
}

void print_summary(const char* tag, const std::vector<Row>& rows) {
    auto stats = [&](auto getter) {
        std::vector<double> v;
        for (const auto& r : rows) {
            double x = getter(r);
            if (std::isfinite(x) && x > -50.0) v.push_back(x);
        }
        if (v.empty()) return std::string("n/a");
        double mean = 0.0;
        int over10 = 0;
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
    std::printf("[%s] n=%zu | s2g(%s) | gpu(%s) | acqW(%s) | clrAfterAcq(%s) | end2host(%s)\n",
                tag, rows.size(),
                stats([](const Row& r){ return r.submit_to_gpu_start_ms; }).c_str(),
                stats([](const Row& r){ return r.gpu_start_to_end_ms; }).c_str(),
                stats([](const Row& r){ return r.acquire_wait_gpu_ms >= 0 ? r.acquire_wait_gpu_ms : -100.0; }).c_str(),
                stats([](const Row& r){ return r.clear_after_acq_ms >= 0 ? r.clear_after_acq_ms : -100.0; }).c_str(),
                stats([](const Row& r){ return r.submit_to_host_complete_ms >= 0 ? r.draw_end_to_host_complete_ms : -100.0; }).c_str());
    std::fflush(stdout);
}

void run_vulkan(const Options& opt, HWND hwnd, int64_t freq, double contender_ms) {
    HMODULE vkLib = LoadLibraryW(L"vulkan-1.dll");
    require(vkLib != nullptr, "LoadLibrary(vulkan-1.dll)");
    auto pGipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(vkLib, "vkGetInstanceProcAddr"));
    require(pGipa != nullptr, "vkGetInstanceProcAddr");
    auto gip = [&](VkInstance inst, const char* name) { return pGipa(inst, name); };

    auto vkCreateInstance = reinterpret_cast<PFN_vkCreateInstance>(gip(nullptr, "vkCreateInstance"));
    auto vkEnumInstExt = reinterpret_cast<PFN_vkEnumerateInstanceExtensionProperties>(gip(nullptr, "vkEnumerateInstanceExtensionProperties"));
    uint32_t iec = 0; vkEnumInstExt(nullptr, &iec, nullptr);
    std::vector<VkExtensionProperties> iexts(iec); vkEnumInstExt(nullptr, &iec, iexts.data());
    auto hasIExt = [&](const char* n) {
        for (const auto& e : iexts) if (std::strcmp(e.extensionName, n) == 0) return true;
        return false;
    };
    std::vector<const char*> reqIExts = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_EXTENSION_NAME};
    if (hasIExt(VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME)) reqIExts.push_back(VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME);
    if (hasIExt(VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME)) reqIExts.push_back(VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME);

    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.apiVersion = VK_API_VERSION_1_4;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = uint32_t(reqIExts.size());
    ici.ppEnabledExtensionNames = reqIExts.data();
    VkInstance inst = VK_NULL_HANDLE;
    require(vkCreateInstance(&ici, nullptr, &inst) == VK_SUCCESS, "vkCreateInstance");

    #define LOAD_I(fn) auto fn = reinterpret_cast<PFN_##fn>(gip(inst, #fn))
    LOAD_I(vkDestroyInstance);
    LOAD_I(vkEnumeratePhysicalDevices);
    LOAD_I(vkGetPhysicalDeviceProperties);
    LOAD_I(vkGetPhysicalDeviceQueueFamilyProperties);
    LOAD_I(vkEnumerateDeviceExtensionProperties);
    LOAD_I(vkCreateWin32SurfaceKHR);
    LOAD_I(vkDestroySurfaceKHR);
    LOAD_I(vkGetPhysicalDeviceSurfaceSupportKHR);
    LOAD_I(vkGetPhysicalDeviceSurfaceCapabilitiesKHR);
    LOAD_I(vkGetPhysicalDeviceSurfaceFormatsKHR);
    LOAD_I(vkCreateDevice);
    LOAD_I(vkGetDeviceProcAddr);
    #undef LOAD_I

    uint32_t pdc = 0; vkEnumeratePhysicalDevices(inst, &pdc, nullptr);
    require(pdc > 0, "no Vulkan GPU");
    std::vector<VkPhysicalDevice> pds(pdc); vkEnumeratePhysicalDevices(inst, &pdc, pds.data());
    VkPhysicalDevice phys = pds[0];
    VkPhysicalDeviceProperties props{}; vkGetPhysicalDeviceProperties(phys, &props);
    const double tickMs = double(props.limits.timestampPeriod) * 1e-6;

    VkWin32SurfaceCreateInfoKHR sci{VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR};
    sci.hinstance = GetModuleHandleW(nullptr);
    sci.hwnd = hwnd;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    require(vkCreateWin32SurfaceKHR(inst, &sci, nullptr, &surface) == VK_SUCCESS, "vkCreateWin32SurfaceKHR");

    uint32_t qfc = 0; vkGetPhysicalDeviceQueueFamilyProperties(phys, &qfc, nullptr);
    std::vector<VkQueueFamilyProperties> qfps(qfc); vkGetPhysicalDeviceQueueFamilyProperties(phys, &qfc, qfps.data());
    uint32_t gfxFam = 0;
    uint32_t tsBits = 64;
    for (uint32_t i = 0; i < qfc; ++i) {
        VkBool32 sup = VK_FALSE;
        vkGetPhysicalDeviceSurfaceSupportKHR(phys, i, surface, &sup);
        if ((qfps[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && sup) {
            gfxFam = i;
            tsBits = qfps[i].timestampValidBits;
            break;
        }
    }
    const uint64_t tsMask = (tsBits >= 64) ? ~0ull : ((1ull << tsBits) - 1ull);

    uint32_t dec = 0; vkEnumerateDeviceExtensionProperties(phys, nullptr, &dec, nullptr);
    std::vector<VkExtensionProperties> dexts(dec); vkEnumerateDeviceExtensionProperties(phys, nullptr, &dec, dexts.data());
    auto hasDExt = [&](const char* n) {
        for (const auto& e : dexts) if (std::strcmp(e.extensionName, n) == 0) return true;
        return false;
    };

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
    const bool hasPrio = opt.high_prio && hasDExt(VK_KHR_GLOBAL_PRIORITY_EXTENSION_NAME);
    if (hasPrio) reqDExts.push_back(VK_KHR_GLOBAL_PRIORITY_EXTENSION_NAME);

    VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    f12.timelineSemaphore = VK_TRUE;
    VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, &f12};
    f13.synchronization2 = VK_TRUE;
    f13.dynamicRendering = VK_TRUE;
    void* pNextFeat = &f13;
    VkPhysicalDevicePresentId2FeaturesKHR pid2Feat{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_2_FEATURES_KHR};
    if (hasPid2) { pid2Feat.presentId2 = VK_TRUE; pid2Feat.pNext = pNextFeat; pNextFeat = &pid2Feat; }
    VkPhysicalDevicePresentWait2FeaturesKHR pw2Feat{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_2_FEATURES_KHR};
    if (hasPw2) { pw2Feat.presentWait2 = VK_TRUE; pw2Feat.pNext = pNextFeat; pNextFeat = &pw2Feat; }
    VkPhysicalDeviceImageCompressionControlFeaturesEXT compFeat{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_COMPRESSION_CONTROL_FEATURES_EXT};
    if (hasComp) { compFeat.imageCompressionControl = VK_TRUE; compFeat.pNext = pNextFeat; pNextFeat = &compFeat; }
    VkPhysicalDeviceImageCompressionControlSwapchainFeaturesEXT scCompFeat{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_COMPRESSION_CONTROL_SWAPCHAIN_FEATURES_EXT};
    if (hasComp) { scCompFeat.imageCompressionControlSwapchain = VK_TRUE; scCompFeat.pNext = pNextFeat; pNextFeat = &scCompFeat; }

    float qprio = 1.0f;
    VkDeviceQueueGlobalPriorityCreateInfoKHR gpci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_GLOBAL_PRIORITY_CREATE_INFO_KHR};
    gpci.globalPriority = VK_QUEUE_GLOBAL_PRIORITY_HIGH_KHR;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    if (hasPrio) qci.pNext = &gpci;
    qci.queueFamilyIndex = gfxFam;
    qci.queueCount = 1;
    qci.pQueuePriorities = &qprio;

    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, pNextFeat};
    dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = uint32_t(reqDExts.size()); dci.ppEnabledExtensionNames = reqDExts.data();
    VkDevice dev = VK_NULL_HANDLE;
    require(vkCreateDevice(phys, &dci, nullptr, &dev) == VK_SUCCESS, "vkCreateDevice");

    #define LOAD_D(fn) auto fn = reinterpret_cast<PFN_##fn>(vkGetDeviceProcAddr(dev, #fn))
    LOAD_D(vkDestroyDevice);
    LOAD_D(vkDeviceWaitIdle);
    LOAD_D(vkGetDeviceQueue);
    LOAD_D(vkCreateSwapchainKHR);
    LOAD_D(vkDestroySwapchainKHR);
    LOAD_D(vkGetSwapchainImagesKHR);
    LOAD_D(vkAcquireNextImageKHR);
    LOAD_D(vkQueuePresentKHR);
    LOAD_D(vkCreateImageView);
    LOAD_D(vkDestroyImageView);
    LOAD_D(vkCreateCommandPool);
    LOAD_D(vkDestroyCommandPool);
    LOAD_D(vkAllocateCommandBuffers);
    LOAD_D(vkResetCommandBuffer);
    LOAD_D(vkBeginCommandBuffer);
    LOAD_D(vkEndCommandBuffer);
    LOAD_D(vkQueueSubmit2);
    LOAD_D(vkCreateSemaphore);
    LOAD_D(vkDestroySemaphore);
    LOAD_D(vkWaitSemaphores);
    LOAD_D(vkCreateFence);
    LOAD_D(vkDestroyFence);
    LOAD_D(vkWaitForFences);
    LOAD_D(vkResetFences);
    LOAD_D(vkGetFenceStatus);
    LOAD_D(vkCreateQueryPool);
    LOAD_D(vkDestroyQueryPool);
    LOAD_D(vkGetQueryPoolResults);
    LOAD_D(vkCmdResetQueryPool);
    LOAD_D(vkCmdWriteTimestamp2);
    LOAD_D(vkCmdPipelineBarrier2);
    LOAD_D(vkCmdBeginRendering);
    LOAD_D(vkCmdEndRendering);
    auto pWaitForPresent2 = hasPw2 ? reinterpret_cast<PFN_vkWaitForPresent2KHR>(vkGetDeviceProcAddr(dev, "vkWaitForPresent2KHR")) : nullptr;
    auto pGetCalTs = hasCalTs ? reinterpret_cast<PFN_vkGetCalibratedTimestampsKHR>(vkGetDeviceProcAddr(dev, "vkGetCalibratedTimestampsKHR")) : nullptr;
    #undef LOAD_D

    VkQueue queue = VK_NULL_HANDLE;
    vkGetDeviceQueue(dev, gfxFam, 0, &queue);

    // Calibrated clock
    const double qms = 1000.0 / double(freq);
    hexen::vk_clock::CalibratedClock clk;
    clk.configure(tickMs, tsMask, qms, 500.0);
    auto refreshClk = [&](bool force) {
        if (!pGetCalTs) return;
        const double now = double(qpc_now()) * qms;
        if (!force && !clk.needs_refresh(now)) return;
        VkCalibratedTimestampInfoKHR infos[2]{
            {VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR, nullptr, VK_TIME_DOMAIN_DEVICE_KHR},
            {VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR, nullptr, VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR},
        };
        uint64_t ts[2]{}; uint64_t maxDev = 0;
        if (pGetCalTs(dev, 2, infos, ts, &maxDev) == VK_SUCCESS) {
            clk.update(ts[0], ts[1], maxDev, now);
        }
    };
    refreshClk(true);

    // Swapchain
    VkSurfaceCapabilitiesKHR scaps{};
    vkGetPhysicalDeviceSurfaceCapabilitiesKHR(phys, surface, &scaps);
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
    sc.surface = surface;
    sc.minImageCount = minImgs;
    sc.imageFormat = fmt;
    sc.imageColorSpace = csp;
    sc.imageExtent = {uint32_t(opt.width), uint32_t(opt.height)};
    sc.imageArrayLayers = 1;
    sc.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | (opt.usage_transfer ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0u);
    sc.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    sc.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    sc.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    sc.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    sc.clipped = VK_TRUE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    require(vkCreateSwapchainKHR(dev, &sc, nullptr, &swapchain) == VK_SUCCESS, "vkCreateSwapchainKHR");

    uint32_t imgCount = 0; vkGetSwapchainImagesKHR(dev, swapchain, &imgCount, nullptr);
    std::vector<VkImage> imgs(imgCount); vkGetSwapchainImagesKHR(dev, swapchain, &imgCount, imgs.data());
    std::vector<VkImageView> views(imgCount);
    std::vector<VkSemaphore> renderDone(imgCount);
    for (uint32_t i = 0; i < imgCount; ++i) {
        VkImageViewCreateInfo iv{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        iv.image = imgs[i]; iv.viewType = VK_IMAGE_VIEW_TYPE_2D; iv.format = fmt;
        iv.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        require(vkCreateImageView(dev, &iv, nullptr, &views[i]) == VK_SUCCESS, "vkCreateImageView");
        VkSemaphoreCreateInfo sm{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        require(vkCreateSemaphore(dev, &sm, nullptr, &renderDone[i]) == VK_SUCCESS, "renderDone sem");
    }

    // 4 frame slots, 4 timestamps per slot: [0]=TOP_OF_PIPE, [1]=post-scPre CAO, [2]=post-EndRendering CAO, [3]=ALL_COMMANDS
    constexpr int kSlots = 4;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpci.queueFamilyIndex = gfxFam;
    require(vkCreateCommandPool(dev, &cpci, nullptr, &pool) == VK_SUCCESS, "vkCreateCommandPool");

    VkCommandBuffer cmds[kSlots]{};
    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbai.commandPool = pool; cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; cbai.commandBufferCount = kSlots;
    require(vkAllocateCommandBuffers(dev, &cbai, cmds) == VK_SUCCESS, "vkAllocateCommandBuffers");

    VkFence fences[kSlots]{};
    VkSemaphore imgAvail[kSlots]{};
    for (int i = 0; i < kSlots; ++i) {
        VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, VK_FENCE_CREATE_SIGNALED_BIT};
        require(vkCreateFence(dev, &fci, nullptr, &fences[i]) == VK_SUCCESS, "vkCreateFence");
        VkSemaphoreCreateInfo sm{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        require(vkCreateSemaphore(dev, &sm, nullptr, &imgAvail[i]) == VK_SUCCESS, "imgAvail sem");
    }

    VkQueryPool qpool = VK_NULL_HANDLE;
    VkQueryPoolCreateInfo qpci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    qpci.queryType = VK_QUERY_TYPE_TIMESTAMP;
    qpci.queryCount = kSlots * 4;
    require(vkCreateQueryPool(dev, &qpci, nullptr, &qpool) == VK_SUCCESS, "vkCreateQueryPool");

    // Dedicated host-watcher thread waiting on drawDoneSem immediately!
    VkSemaphoreTypeCreateInfo dst{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, nullptr, VK_SEMAPHORE_TYPE_TIMELINE, 0};
    VkSemaphoreCreateInfo dsci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &dst};
    VkSemaphore drawDoneSem = VK_NULL_HANDLE;
    require(vkCreateSemaphore(dev, &dsci, nullptr, &drawDoneSem) == VK_SUCCESS, "drawDoneSem");

    struct WatchItem { uint64_t ticket; double submitWallMs; };
    std::mutex wmu, rmu;
    std::condition_variable wcv;
    std::deque<WatchItem> wq;
    std::unordered_map<uint64_t, double> hostCompleteMap;
    bool wquit = false;
    std::thread watcher([&]() {
        for (;;) {
            WatchItem it{};
            {
                std::unique_lock<std::mutex> lk(wmu);
                wcv.wait(lk, [&]() { return wquit || !wq.empty(); });
                if (wquit && wq.empty()) return;
                it = wq.front(); wq.pop_front();
            }
            VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, nullptr, 0, 1, &drawDoneSem, &it.ticket};
            if (vkWaitSemaphores(dev, &wi, 500000000ull) == VK_SUCCESS) {
                const double svc = std::max(0.0, double(qpc_now()) * qms - it.submitWallMs);
                std::lock_guard<std::mutex> rlk(rmu);
                hostCompleteMap[it.ticket] = svc;
            }
        }
    });

    struct PendingSlot {
        bool valid = false;
        bool record = false;
        uint64_t submitTick = 0;
        double submitWallMs = 0.0;
        int64_t presentQpc = 0;
        uint64_t ticket = 0;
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
                r.present_qpc = p.presentQpc;
                r.cap_to_submit_ms = 0.0;
                r.submit_to_gpu_start_ms = tm.queue_wait_ms;
                r.gpu_start_to_end_ms = tm.gpu_exec_ms;
                r.submit_to_present_ms = double(p.presentQpc) * qms - p.submitWallMs;
                r.acquire_wait_gpu_ms = span(ts[0], ts[1]);
                r.clear_after_acq_ms = span(ts[1], ts[2]);
                r.ticket = p.ticket;
                rows.push_back(r);
            }
        }
    };

    const double periodMs = (opt.pace_fps > 0.0) ? (1000.0 / opt.pace_fps) : 0.0;
    const double tBoot = double(qpc_now()) * qms;
    const double tRecStart = tBoot + opt.warmup_s * 1000.0;
    const double tEnd = tRecStart + opt.seconds * 1000.0;
    int64_t qpcStart = 0, qpcEnd = 0;

    uint64_t presentId = 0, drawSeq = 0;
    int frame = 0;
    double nextFrameMs = tBoot;
    while (double(qpc_now()) * qms < tEnd) {
        pump_messages();
        if (periodMs > 0.0) {
            nextFrameMs += periodMs;
            while (double(qpc_now()) * qms < nextFrameMs) {
                double rem = nextFrameMs - double(qpc_now()) * qms;
                if (rem > 2.0) Sleep(1);
                else SwitchToThread();
            }
        }
        const int slot = frame % kSlots;
        vkWaitForFences(dev, 1, &fences[slot], VK_TRUE, 2000000000ull);
        harvest(slot);
        vkResetFences(dev, 1, &fences[slot]);

        if (pWaitForPresent2 && opt.wait_depth > 0 && presentId >= uint64_t(opt.wait_depth)) {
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
        scPre.srcAccessMask = VK_ACCESS_2_NONE;
        scPre.dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        scPre.dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        scPre.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        scPre.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        scPre.image = imgs[imgIdx];
        scPre.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkDependencyInfo preDep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        preDep.imageMemoryBarrierCount = 1; preDep.pImageMemoryBarriers = &scPre;
        vkCmdPipelineBarrier2(cmd, &preDep);
        vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, qpool, uint32_t(slot * 4 + 1));

        VkRenderingAttachmentInfo ca{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        ca.imageView = views[imgIdx];
        ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ca.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        const float tint = 0.04f + 0.02f * float(frame & 7);
        ca.clearValue.color = {{tint, 0.06f, 0.10f, 1.0f}};
        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea = {{0, 0}, {uint32_t(opt.width), uint32_t(opt.height)}};
        ri.layerCount = 1; ri.colorAttachmentCount = 1; ri.pColorAttachments = &ca;
        vkCmdBeginRendering(cmd, &ri);
        vkCmdEndRendering(cmd);
        vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, qpool, uint32_t(slot * 4 + 2));

        VkImageMemoryBarrier2 scPost{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        scPost.srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        scPost.srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        scPost.dstStageMask = VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT;
        scPost.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        scPost.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        scPost.image = imgs[imgIdx];
        scPost.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkDependencyInfo postDep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        postDep.imageMemoryBarrierCount = 1; postDep.pImageMemoryBarriers = &scPost;
        vkCmdPipelineBarrier2(cmd, &postDep);
        vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, qpool, uint32_t(slot * 4 + 3));
        vkEndCommandBuffer(cmd);

        refreshClk(false);
        const uint64_t ticket = ++drawSeq;
        VkSemaphoreSubmitInfo waitInfo{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, imgAvail[slot], 0,
            opt.acquire_top ? VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT : VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, 0};
        VkCommandBufferSubmitInfo cbs{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, cmd, 0};
        VkSemaphoreSubmitInfo sigs[2]{
            {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, renderDone[imgIdx], 0, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, 0},
            {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, drawDoneSem, ticket, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0},
        };
        VkSubmitInfo2 sub{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
        sub.waitSemaphoreInfoCount = 1; sub.pWaitSemaphoreInfos = &waitInfo;
        sub.commandBufferInfoCount = 1; sub.pCommandBufferInfos = &cbs;
        sub.signalSemaphoreInfoCount = 2; sub.pSignalSemaphoreInfos = sigs;

        const int64_t subQpc = qpc_now();
        const double subWallMs = double(subQpc) * qms;
        require(vkQueueSubmit2(queue, 1, &sub, fences[slot]) == VK_SUCCESS, "vkQueueSubmit2");
        {
            std::lock_guard<std::mutex> lk(wmu);
            wq.push_back({ticket, subWallMs});
        }
        wcv.notify_one();

        ++presentId;
        VkPresentId2KHR pid2{VK_STRUCTURE_TYPE_PRESENT_ID_2_KHR, nullptr, 1, &presentId};
        VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
        if (hasPid2) pi.pNext = &pid2;
        pi.waitSemaphoreCount = 1; pi.pWaitSemaphores = &renderDone[imgIdx];
        pi.swapchainCount = 1; pi.pSwapchains = &swapchain;
        pi.pImageIndices = &imgIdx;
        const int64_t presQpc = qpc_now();
        vkQueuePresentKHR(queue, &pi);

        const bool inWin = (double(presQpc) * qms >= tRecStart);
        if (inWin) {
            if (qpcStart == 0) qpcStart = presQpc;
            qpcEnd = presQpc;
        }
        pend[slot] = {true, inWin, uint64_t(subQpc), subWallMs, presQpc, ticket};
        ++frame;
    }

    vkDeviceWaitIdle(dev);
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

    print_summary("vk_min", rows);
    if (!opt.json_path.empty()) write_json(opt.json_path, opt, freq, qpcStart, qpcEnd, rows, contender_ms);

    vkDestroySemaphore(dev, drawDoneSem, nullptr);
    vkDestroyQueryPool(dev, qpool, nullptr);
    for (int i = 0; i < kSlots; ++i) {
        vkDestroyFence(dev, fences[i], nullptr);
        vkDestroySemaphore(dev, imgAvail[i], nullptr);
    }
    vkDestroyCommandPool(dev, pool, nullptr);
    for (uint32_t i = 0; i < imgCount; ++i) {
        vkDestroyImageView(dev, views[i], nullptr);
        vkDestroySemaphore(dev, renderDone[i], nullptr);
    }
    vkDestroySwapchainKHR(dev, swapchain, nullptr);
    vkDestroyDevice(dev, nullptr);
    vkDestroySurfaceKHR(inst, surface, nullptr);
    vkDestroyInstance(inst, nullptr);
    FreeLibrary(vkLib);
}

void run_dx12(const Options& opt, HWND hwnd, int64_t freq, double contender_ms) {
    const double qms = 1000.0 / double(freq);
    ComPtr<IDXGIFactory4> fac;
    require(SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&fac))), "CreateDXGIFactory1");
    ComPtr<ID3D12Device> dev;
    require(SUCCEEDED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev))), "D3D12CreateDevice");
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (opt.high_prio) qd.Priority = D3D12_COMMAND_QUEUE_PRIORITY_HIGH;
    ComPtr<ID3D12CommandQueue> queue;
    require(SUCCEEDED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))), "CreateCommandQueue");

    DXGI_SWAP_CHAIN_DESC1 scd{};
    scd.Width = UINT(opt.width); scd.Height = UINT(opt.height);
    scd.Format = opt.hdr ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;
    scd.SampleDesc.Count = 1;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.BufferCount = UINT(std::max(2, opt.images));
    scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    scd.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    ComPtr<IDXGISwapChain1> sc1;
    require(SUCCEEDED(fac->CreateSwapChainForHwnd(queue.Get(), hwnd, &scd, nullptr, nullptr, &sc1)), "CreateSwapChainForHwnd");
    ComPtr<IDXGISwapChain3> sc3;
    require(SUCCEEDED(sc1.As(&sc3)), "IDXGISwapChain3");
    if (opt.hdr) sc3->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709);
    sc3->SetMaximumFrameLatency(UINT(std::max(1, opt.wait_depth)));
    HANDLE waitObj = sc3->GetFrameLatencyWaitableObject();

    const UINT nBuf = scd.BufferCount;
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    hd.NumDescriptors = nBuf;
    ComPtr<ID3D12DescriptorHeap> rtvHeap;
    require(SUCCEEDED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvHeap))), "RTVHeap");
    const UINT rtvInc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    std::vector<ComPtr<ID3D12Resource>> bbufs(nBuf);
    for (UINT i = 0; i < nBuf; ++i) {
        require(SUCCEEDED(sc3->GetBuffer(i, IID_PPV_ARGS(&bbufs[i]))), "GetBuffer");
        auto h = rtvHeap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += SIZE_T(i) * rtvInc;
        dev->CreateRenderTargetView(bbufs[i].Get(), nullptr, h);
    }

    constexpr int kSlots = 4;
    ComPtr<ID3D12CommandAllocator> allocs[kSlots];
    ComPtr<ID3D12GraphicsCommandList> cmd;
    for (int i = 0; i < kSlots; ++i)
        require(SUCCEEDED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocs[i]))), "alloc");
    require(SUCCEEDED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocs[0].Get(), nullptr, IID_PPV_ARGS(&cmd))), "cmd");
    cmd->Close();

    D3D12_QUERY_HEAP_DESC qhd{};
    qhd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    qhd.Count = kSlots * 2;
    ComPtr<ID3D12QueryHeap> qheap;
    require(SUCCEEDED(dev->CreateQueryHeap(&qhd, IID_PPV_ARGS(&qheap))), "QueryHeap");

    D3D12_HEAP_PROPERTIES rbp{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC rbd{};
    rbd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rbd.Width = kSlots * 2 * sizeof(uint64_t);
    rbd.Height = 1; rbd.DepthOrArraySize = 1; rbd.MipLevels = 1;
    rbd.SampleDesc.Count = 1; rbd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> qrb;
    require(SUCCEEDED(dev->CreateCommittedResource(&rbp, D3D12_HEAP_FLAG_NONE, &rbd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&qrb))), "qrb");
    uint64_t* qmapped = nullptr;
    require(SUCCEEDED(qrb->Map(0, nullptr, reinterpret_cast<void**>(&qmapped))), "qrb map");

    UINT64 gpuFreq = 0;
    require(SUCCEEDED(queue->GetTimestampFrequency(&gpuFreq)) && gpuFreq > 0, "GetTimestampFrequency");
    const double gpuTickMs = 1000.0 / double(gpuFreq);

    ComPtr<ID3D12Fence> fence;
    require(SUCCEEDED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))), "fence");
    HANDLE slotEv = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HANDLE watchEv = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    struct WatchItem { uint64_t ticket; double submitWallMs; };
    std::mutex wmu, rmu;
    std::condition_variable wcv;
    std::deque<WatchItem> wq;
    std::unordered_map<uint64_t, double> hostCompleteMap;
    bool wquit = false;
    std::thread watcher([&]() {
        for (;;) {
            WatchItem it{};
            {
                std::unique_lock<std::mutex> lk(wmu);
                wcv.wait(lk, [&]() { return wquit || !wq.empty(); });
                if (wquit && wq.empty()) return;
                it = wq.front(); wq.pop_front();
            }
            if (fence->GetCompletedValue() < it.ticket) {
                fence->SetEventOnCompletion(it.ticket, watchEv);
                WaitForSingleObject(watchEv, 500);
            }
            const double svc = std::max(0.0, double(qpc_now()) * qms - it.submitWallMs);
            std::lock_guard<std::mutex> rlk(rmu);
            hostCompleteMap[it.ticket] = svc;
        }
    });

    struct PendingSlot {
        bool valid = false;
        bool record = false;
        uint64_t ticket = 0;
        double submitWallMs = 0.0;
        int64_t presentQpc = 0;
        UINT64 calGpu = 0, calCpu = 0;
    } pend[kSlots]{};

    std::vector<Row> rows;
    auto harvest = [&](int slot) {
        auto& p = pend[slot];
        if (!p.valid) return;
        p.valid = false;
        if (!p.record) return;
        const uint64_t t0 = qmapped[slot * 2 + 0];
        const uint64_t t1 = qmapped[slot * 2 + 1];
        const double calCpuMs = double(p.calCpu) * qms;
        const double startMs = calCpuMs + double(int64_t(t0 - p.calGpu)) * gpuTickMs;
        const double endMs = calCpuMs + double(int64_t(t1 - p.calGpu)) * gpuTickMs;
        const double s2g = std::max(0.0, startMs - p.submitWallMs);
        const double g2e = std::max(0.0, endMs - startMs);
        if (s2g < 500.0 && g2e < 500.0) {
            Row r{};
            r.present_qpc = p.presentQpc;
            r.submit_to_gpu_start_ms = s2g;
            r.gpu_start_to_end_ms = g2e;
            r.submit_to_present_ms = double(p.presentQpc) * qms - p.submitWallMs;
            r.ticket = p.ticket;
            rows.push_back(r);
        }
    };

    const double periodMs = (opt.pace_fps > 0.0) ? (1000.0 / opt.pace_fps) : 0.0;
    const double tBoot = double(qpc_now()) * qms;
    const double tRecStart = tBoot + opt.warmup_s * 1000.0;
    const double tEnd = tRecStart + opt.seconds * 1000.0;
    int64_t qpcStart = 0, qpcEnd = 0;
    uint64_t seq = 0;
    int frame = 0;
    double nextFrameMs = tBoot;
    while (double(qpc_now()) * qms < tEnd) {
        pump_messages();
        if (periodMs > 0.0) {
            nextFrameMs += periodMs;
            while (double(qpc_now()) * qms < nextFrameMs) {
                double rem = nextFrameMs - double(qpc_now()) * qms;
                if (rem > 2.0) Sleep(1);
                else SwitchToThread();
            }
        }
        if (opt.wait_depth > 0 && waitObj) WaitForSingleObject(waitObj, 250);
        const int slot = frame % kSlots;
        if (pend[slot].valid && fence->GetCompletedValue() < pend[slot].ticket) {
            fence->SetEventOnCompletion(pend[slot].ticket, slotEv);
            WaitForSingleObject(slotEv, 2000);
        }
        harvest(slot);

        const UINT bi = sc3->GetCurrentBackBufferIndex();
        allocs[slot]->Reset();
        cmd->Reset(allocs[slot].Get(), nullptr);
        cmd->EndQuery(qheap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, UINT(slot * 2 + 0));
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = {bbufs[bi].Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                        D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET};
        cmd->ResourceBarrier(1, &b);
        auto rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
        rtv.ptr += SIZE_T(bi) * rtvInc;
        const float clr[4] = {0.04f + 0.02f * float(frame & 7), 0.06f, 0.10f, 1.0f};
        cmd->ClearRenderTargetView(rtv, clr, 0, nullptr);
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        cmd->ResourceBarrier(1, &b);
        cmd->EndQuery(qheap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, UINT(slot * 2 + 1));
        cmd->ResolveQueryData(qheap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, UINT(slot * 2), 2, qrb.Get(), UINT64(slot * 2 * sizeof(uint64_t)));
        cmd->Close();

        UINT64 calG = 0, calC = 0;
        queue->GetClockCalibration(&calG, &calC);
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
        const bool inWin = (double(presQpc) * qms >= tRecStart);
        if (inWin) {
            if (qpcStart == 0) qpcStart = presQpc;
            qpcEnd = presQpc;
        }
        pend[slot] = {true, inWin, ticket, subWallMs, presQpc, calG, calC};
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

    print_summary("dx12_min", rows);
    if (!opt.json_path.empty()) write_json(opt.json_path, opt, freq, qpcStart, qpcEnd, rows, contender_ms);

    CloseHandle(slotEv);
    CloseHandle(watchEv);
    if (waitObj) CloseHandle(waitObj);
}

}  // namespace

int main(int argc, char** argv) try {
    Options opt{};
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto need = [&]() -> std::string {
            if (i + 1 >= argc) throw std::runtime_error("missing arg for " + a);
            return argv[++i];
        };
        if (a == "--dx12") opt.dx12 = true;
        else if (a == "--sdr") opt.hdr = false;
        else if (a == "--hdr") opt.hdr = true;
        else if (a == "--no-comp") opt.comp = false;
        else if (a == "--no-pid") opt.pid = false;
        else if (a == "--high-prio") opt.high_prio = true;
        else if (a == "--usage-transfer") opt.usage_transfer = true;
        else if (a == "--acquire-top") opt.acquire_top = true;
        else if (a == "--images") opt.images = std::atoi(need().c_str());
        else if (a == "--wait-depth") opt.wait_depth = std::atoi(need().c_str());
        else if (a == "--width") opt.width = std::atoi(need().c_str());
        else if (a == "--height") opt.height = std::atoi(need().c_str());
        else if (a == "--pace-fps") opt.pace_fps = std::atof(need().c_str());
        else if (a == "--seconds") opt.seconds = std::atof(need().c_str());
        else if (a == "--warmup") opt.warmup_s = std::atof(need().c_str());
        else if (a == "--contend-loops") opt.contend_loops = uint32_t(std::strtoul(need().c_str(), nullptr, 10));
        else if (a == "--json") opt.json_path = need();
    }

    LARGE_INTEGER f{};
    QueryPerformanceFrequency(&f);
    HWND hwnd = make_window(opt.width, opt.height);

    D3D12Contender contender;
    double contender_ms = 0.0;
    if (opt.contend_loops > 0) {
        contender.init(opt.contend_loops);
        contender.start();
        Sleep(250);
        contender_ms = contender.frame_ms_last.load();
    }

    if (opt.dx12) run_dx12(opt, hwnd, f.QuadPart, contender_ms);
    else run_vulkan(opt, hwnd, f.QuadPart, contender_ms);

    if (opt.contend_loops > 0) {
        contender_ms = contender.frame_ms_last.load();
        contender.stop();
    }
    DestroyWindow(hwnd);
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr, "[vk_minimal_present_probe] ERROR: %s\n", e.what());
    return 1;
}
