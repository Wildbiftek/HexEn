// Hardware Adreno X2-90 Vulkan Queue-Family, Calibrated-Timestamp, Present-Wait,
// and Bounded Synthetic Heavy-3D Graphics Contention Probe (Photo Finish Tracks 1 & 4).
//
// Experimentally establishes on the installed Windows 11 ARM64 Adreno driver:
//   1. Exact Vulkan queue families exposed (count, flags, timestampValidBits, global priorities).
//   2. VK_KHR_calibrated_timestamps domains, jitter, and maxDeviation (us).
//   3. VK_KHR_present_id / present_id2 / present_wait / present_wait2 exposure.
//   4. Bounded heavy D3D12 3D GRAPHICS rasterization (2880x1800 FP16 RTV, ~15-25 ms/frame,
//      saturating Adreno GMEM/binning 3D hardware on WDDM Node 0) vs real compute dispatches:
//        - Vulkan Family 0 / q0 (Graphics+Compute) compute shader latency
//        - Vulkan Family 0 / q1 (Graphics+Compute) compute shader latency
//        - Vulkan Family 1 / q0 (Dedicated Compute) compute shader latency
//        - DX12 DIRECT  (WDDM Node 0) compute shader latency
//        - DX12 COMPUTE (WDDM Node 1) compute shader latency
//      Establishes definitively whether Vulkan compute queues execute concurrently with
//      heavy D3D12 3D graphics or serialize onto WDDM Node 0.

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#define VK_USE_PLATFORM_WIN32_KHR
#define VK_NO_PROTOTYPES
#include <windows.h>
#include <vulkan/vulkan.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include "vkFlowPyr.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

double qpc_freq_ms() {
    LARGE_INTEGER f{};
    QueryPerformanceFrequency(&f);
    return double(f.QuadPart) / 1000.0;
}

double now_ms() {
    static const double inv = 1.0 / qpc_freq_ms();
    LARGE_INTEGER t{};
    QueryPerformanceCounter(&t);
    return double(t.QuadPart) * inv;
}

void require(bool ok, const std::string& msg) {
    if (!ok) throw std::runtime_error("[vk_queue_probe] FAIL: " + msg);
}

struct Stats {
    double p50 = 0.0, p95 = 0.0, max = 0.0, mean = 0.0;
    size_t n = 0;
};

Stats calc_stats(std::vector<double> v) {
    Stats s{};
    if (v.empty()) return s;
    std::sort(v.begin(), v.end());
    s.n = v.size();
    double sum = 0.0;
    for (double x : v) sum += x;
    s.mean = sum / double(v.size());
    auto pct = [&](double q) {
        return v[std::min(v.size() - 1, size_t(std::ceil(q * double(v.size()))) - 1)];
    };
    s.p50 = pct(0.50);
    s.p95 = pct(0.95);
    s.max = v.back();
    return s;
}

// Heavy D3D12 3D Graphics Rasterizer Blaster (separate ID3D12Device, simulating a real game process):
// 2880x1800 FP16 RTV fullscreen pixel shader. Configurable loop count to simulate both
// realistic multi-pass UE5 frames (~1.5-2 ms/submit) and heavy un-preemptible passes (~15 ms/submit).
struct D3D12Heavy3DBlaster {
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
    std::atomic<uint64_t> frames{0};
    std::atomic<double> frame_ms_last{0.0};
    std::atomic<uint32_t> draws_per_submit{1};
    std::thread thr;

    void init(uint32_t psLoops) {
        require(SUCCEEDED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev))), "blaster separate D3D12Device");
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        require(SUCCEEDED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&directQ))), "blaster3D DirectQ");
        require(SUCCEEDED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocs[0]))), "blaster3D alloc0");
        require(SUCCEEDED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocs[1]))), "blaster3D alloc1");
        require(SUCCEEDED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocs[0].Get(), nullptr, IID_PPV_ARGS(&cmd))), "blaster3D cmd");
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
        require(SUCCEEDED(D3DCompile(kVs, std::strlen(kVs), "vs", nullptr, nullptr, "main", "vs_5_0", 0, 0, &vs, &err)), "VS compile");
        require(SUCCEEDED(D3DCompile(psSrc.c_str(), psSrc.size(), "ps", nullptr, nullptr, "main", "ps_5_0", 0, 0, &ps, &err)), "PS compile");

        D3D12_ROOT_SIGNATURE_DESC rsd{0, nullptr, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        ComPtr<ID3DBlob> rsb;
        require(SUCCEEDED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rsb, &err)), "Serialize3DRS");
        require(SUCCEEDED(dev->CreateRootSignature(0, rsb->GetBufferPointer(), rsb->GetBufferSize(), IID_PPV_ARGS(&rs))), "Create3DRS");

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
        require(SUCCEEDED(dev->CreateGraphicsPipelineState(&gpso, IID_PPV_ARGS(&pso))), "Create3DPSO");

        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        hd.NumDescriptors = 1;
        require(SUCCEEDED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvHeap))), "RTVHeap");

        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = 2880; rd.Height = 1800; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        rd.SampleDesc.Count = 1;
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        require(SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                       D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                                       IID_PPV_ARGS(&rtvTex))), "CreateRTVTex");
        dev->CreateRenderTargetView(rtvTex.Get(), nullptr, rtvHeap->GetCPUDescriptorHandleForHeapStart());
        require(SUCCEEDED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))), "Create3DFence");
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
                for (uint32_t d = 0; d < draws_per_submit.load(std::memory_order_relaxed); ++d) {
                    cmd->DrawInstanced(3, 1, 0, 0);
                }
                cmd->Close();
                ID3D12CommandList* lists[] = {cmd.Get()};
                directQ->ExecuteCommandLists(1, lists);
                const uint64_t sig = ++fval;
                directQ->Signal(fence.Get(), sig);
                // Measure completed frame interval every batch
                if (sig >= 2 && fence->GetCompletedValue() < sig - 1) {
                    fence->SetEventOnCompletion(sig - 1, ev);
                    WaitForSingleObject(ev, 3000);
                }
                frame_ms_last.store(now_ms() - t0, std::memory_order_relaxed);
                frames.fetch_add(1, std::memory_order_relaxed);
            }
        });
        const uint64_t target = frames.load() + 3;
        const double deadline = now_ms() + 4000.0;
        while (frames.load() < target && now_ms() < deadline) Sleep(2);
    }

    void stop() {
        running.store(false);
        if (thr.joinable()) thr.join();
        if (fence && fval > 0 && fence->GetCompletedValue() < fval && ev) {
            fence->SetEventOnCompletion(fval, ev);
            WaitForSingleObject(ev, 3000);
        }
        if (ev) { CloseHandle(ev); ev = nullptr; }
    }
};

// Real proxy-sized compute shader dispatch probe on DX12 (DIRECT Node 0 vs COMPUTE Node 1)
struct D3D12ComputeProbe {
    ComPtr<ID3D12Device> dev;
    ComPtr<ID3D12CommandQueue> q;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> cmd;
    ComPtr<ID3D12RootSignature> rs;
    ComPtr<ID3D12PipelineState> pso;
    ComPtr<ID3D12Resource> buf;
    ComPtr<ID3D12Fence> fence;
    HANDLE ev = nullptr;
    uint64_t fval = 0;

    void init(ID3D12Device* d, D3D12_COMMAND_LIST_TYPE type) {
        dev = d;
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = type;
        require(SUCCEEDED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q))), "probe Q");
        require(SUCCEEDED(dev->CreateCommandAllocator(type, IID_PPV_ARGS(&alloc))), "probe alloc");
        require(SUCCEEDED(dev->CreateCommandList(0, type, alloc.Get(), nullptr, IID_PPV_ARGS(&cmd))), "probe cmd");
        cmd->Close();

        static const char* kCs = R"(
            RWStructuredBuffer<float4> outBuf : register(u0);
            [numthreads(8, 8, 1)]
            void main(uint3 id : SV_DispatchThreadID) {
                uint idx = id.y * 640u + id.x;
                if (id.x < 640u && id.y < 360u) {
                    float4 v = float4(id.x * 0.001, id.y * 0.002, 0.5, 1.0);
                    [unroll] for (uint k = 0; k < 8; ++k) v = frac(v * 1.13 + 0.07);
                    outBuf[idx] = v;
                }
            }
        )";
        ComPtr<ID3DBlob> cs, err, rsb;
        require(SUCCEEDED(D3DCompile(kCs, std::strlen(kCs), "pcs", nullptr, nullptr, "main", "cs_5_0", 0, 0, &cs, &err)), "probe CS");
        D3D12_ROOT_PARAMETER rp{};
        rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        rp.Descriptor.ShaderRegister = 0;
        D3D12_ROOT_SIGNATURE_DESC rsd{1, &rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        require(SUCCEEDED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rsb, &err)), "probe RS");
        require(SUCCEEDED(dev->CreateRootSignature(0, rsb->GetBufferPointer(), rsb->GetBufferSize(), IID_PPV_ARGS(&rs))), "create probe RS");
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{rs.Get(), {cs->GetBufferPointer(), cs->GetBufferSize()}};
        require(SUCCEEDED(dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso))), "probe PSO");

        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = 640u * 360u * 16u;
        rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        require(SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                       D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                       IID_PPV_ARGS(&buf))), "probe buf");
        require(SUCCEEDED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))), "probe fence");
        ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }

    Stats measure(int iters) {
        std::vector<double> samples;
        samples.reserve(size_t(iters));
        for (int i = 0; i < iters + 4; ++i) {
            alloc->Reset();
            cmd->Reset(alloc.Get(), pso.Get());
            cmd->SetComputeRootSignature(rs.Get());
            cmd->SetComputeRootUnorderedAccessView(0, buf->GetGPUVirtualAddress());
            cmd->Dispatch(80, 45, 1); // 640x360 proxy-sized compute dispatch
            cmd->Close();
            ID3D12CommandList* lists[] = {cmd.Get()};
            const double t0 = now_ms();
            q->ExecuteCommandLists(1, lists);
            const uint64_t sig = ++fval;
            q->Signal(fence.Get(), sig);
            if (fence->GetCompletedValue() < sig) {
                fence->SetEventOnCompletion(sig, ev);
                WaitForSingleObject(ev, 2000);
            }
            const double dt = now_ms() - t0;
            if (i >= 4) samples.push_back(dt);
            Sleep(3);
        }
        return calc_stats(std::move(samples));
    }

    ~D3D12ComputeProbe() { if (ev) CloseHandle(ev); }
};

struct PyrPC {
    int srcW, srcH, srcPad, dstW, dstH, dstPad;
    uint32_t curSlot, prevSlot, flags;
};

} // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);

    HMODULE vkLib = LoadLibraryW(L"vulkan-1.dll");
    require(vkLib != nullptr, "LoadLibrary(vulkan-1.dll)");
    auto pGetInstProc = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(vkLib, "vkGetInstanceProcAddr"));
    auto pCreateInst = reinterpret_cast<PFN_vkCreateInstance>(pGetInstProc(nullptr, "vkCreateInstance"));

    const char* instExts[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_EXTENSION_NAME};
    VkApplicationInfo ai{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    ai.pApplicationName = "HexEnVkQueueProbe";
    ai.apiVersion = VK_API_VERSION_1_4;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &ai;
    ici.enabledExtensionCount = 2;
    ici.ppEnabledExtensionNames = instExts;
    VkInstance inst = VK_NULL_HANDLE;
    require(pCreateInst(&ici, nullptr, &inst) == VK_SUCCESS, "vkCreateInstance");

    #define IPROC(name) auto p##name = reinterpret_cast<PFN_vk##name>(pGetInstProc(inst, "vk" #name))
    IPROC(DestroyInstance); IPROC(EnumeratePhysicalDevices); IPROC(GetPhysicalDeviceProperties);
    IPROC(GetPhysicalDeviceFeatures2); IPROC(GetPhysicalDeviceQueueFamilyProperties2);
    IPROC(EnumerateDeviceExtensionProperties); IPROC(GetPhysicalDeviceMemoryProperties);
    IPROC(CreateDevice); IPROC(GetDeviceProcAddr); IPROC(GetPhysicalDeviceCalibrateableTimeDomainsKHR);
    #undef IPROC

    uint32_t devCnt = 0;
    pEnumeratePhysicalDevices(inst, &devCnt, nullptr);
    std::vector<VkPhysicalDevice> physList(devCnt);
    pEnumeratePhysicalDevices(inst, &devCnt, physList.data());
    VkPhysicalDevice phys = physList[0];

    VkPhysicalDeviceProperties props{};
    pGetPhysicalDeviceProperties(phys, &props);
    std::printf("=== ADRENO VULKAN QUEUE, CLOCK & HEAVY-3D CONTENTION PROBE ===\n");
    std::printf("Device: %s | API %u.%u.%u | timestampPeriod=%.3f ns\n",
                props.deviceName,
                VK_API_VERSION_MAJOR(props.apiVersion),
                VK_API_VERSION_MINOR(props.apiVersion),
                VK_API_VERSION_PATCH(props.apiVersion),
                props.limits.timestampPeriod);

    uint32_t qfCount = 0;
    pGetPhysicalDeviceQueueFamilyProperties2(phys, &qfCount, nullptr);
    std::vector<VkQueueFamilyProperties2> qf2(qfCount, {VK_STRUCTURE_TYPE_QUEUE_FAMILY_PROPERTIES_2});
    std::vector<VkQueueFamilyGlobalPriorityProperties> gpp(qfCount, {VK_STRUCTURE_TYPE_QUEUE_FAMILY_GLOBAL_PRIORITY_PROPERTIES});
    for (uint32_t i = 0; i < qfCount; ++i) qf2[i].pNext = &gpp[i];
    pGetPhysicalDeviceQueueFamilyProperties2(phys, &qfCount, qf2.data());
    std::printf("\n[1] Queue Families (%u total):\n", qfCount);
    uint32_t gfxFam = UINT32_MAX, compFam = UINT32_MAX;
    for (uint32_t i = 0; i < qfCount; ++i) {
        const auto& q = qf2[i].queueFamilyProperties;
        std::printf("  family %u: count=%u flags=0x%x (G=%d C=%d T=%d S=%d) tsBits=%u prioCount=%u\n",
                    i, q.queueCount, q.queueFlags,
                    int((q.queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0),
                    int((q.queueFlags & VK_QUEUE_COMPUTE_BIT) != 0),
                    int((q.queueFlags & VK_QUEUE_TRANSFER_BIT) != 0),
                    int((q.queueFlags & VK_QUEUE_SPARSE_BINDING_BIT) != 0),
                    q.timestampValidBits, gpp[i].priorityCount);
        if ((q.queueFlags & VK_QUEUE_GRAPHICS_BIT) && gfxFam == UINT32_MAX) gfxFam = i;
        if ((q.queueFlags & VK_QUEUE_COMPUTE_BIT) && !(q.queueFlags & VK_QUEUE_GRAPHICS_BIT) && compFam == UINT32_MAX) compFam = i;
    }

    uint32_t extCnt = 0;
    pEnumerateDeviceExtensionProperties(phys, nullptr, &extCnt, nullptr);
    std::vector<VkExtensionProperties> exts(extCnt);
    pEnumerateDeviceExtensionProperties(phys, nullptr, &extCnt, exts.data());
    auto hasExt = [&](const char* name) {
        for (const auto& e : exts) if (std::strcmp(e.extensionName, name) == 0) return true;
        return false;
    };
    VkPhysicalDevicePresentId2FeaturesKHR pid2f{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_2_FEATURES_KHR};
    VkPhysicalDevicePresentWait2FeaturesKHR pw2f{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_2_FEATURES_KHR, &pid2f};
    VkPhysicalDevicePresentIdFeaturesKHR pidf{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR, &pw2f};
    VkPhysicalDevicePresentWaitFeaturesKHR pwf{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR, &pidf};
    VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &pwf};
    pGetPhysicalDeviceFeatures2(phys, &f2);

    const bool hasCal = hasExt(VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME);
    std::printf("\n[2] Presentation & Timing Extensions:\n");
    std::printf("  VK_KHR_calibrated_timestamps : %d\n", int(hasCal));
    std::printf("  VK_KHR_present_id / wait     : ext=(%d,%d) feat=(%d,%d)\n",
                int(hasExt(VK_KHR_PRESENT_ID_EXTENSION_NAME)), int(hasExt(VK_KHR_PRESENT_WAIT_EXTENSION_NAME)),
                int(pidf.presentId), int(pwf.presentWait));
    std::printf("  VK_KHR_present_id2 / wait2   : ext=(%d,%d) feat=(%d,%d)\n",
                int(hasExt(VK_KHR_PRESENT_ID_2_EXTENSION_NAME)), int(hasExt(VK_KHR_PRESENT_WAIT_2_EXTENSION_NAME)),
                int(pid2f.presentId2), int(pw2f.presentWait2));
    std::printf("  VK_GOOGLE_display_timing     : %d\n", int(hasExt("VK_GOOGLE_display_timing")));
    std::printf("  VK_EXT_present_timing        : %d\n", int(hasExt("VK_EXT_present_timing")));

    std::vector<VkDeviceQueueCreateInfo> qcis;
    float prios[2] = {1.0f, 1.0f};
    const uint32_t gfxQCount = std::min<uint32_t>(2u, qf2[gfxFam].queueFamilyProperties.queueCount);
    VkDeviceQueueCreateInfo q0{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    q0.queueFamilyIndex = gfxFam; q0.queueCount = gfxQCount; q0.pQueuePriorities = prios;
    qcis.push_back(q0);
    if (compFam != UINT32_MAX) {
        VkDeviceQueueCreateInfo q1{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        q1.queueFamilyIndex = compFam; q1.queueCount = 1; q1.pQueuePriorities = prios;
        qcis.push_back(q1);
    }
    std::vector<const char*> devExts;
    if (hasCal) devExts.push_back(VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME);
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = uint32_t(qcis.size()); dci.pQueueCreateInfos = qcis.data();
    dci.enabledExtensionCount = uint32_t(devExts.size()); dci.ppEnabledExtensionNames = devExts.data();
    VkDevice dev = VK_NULL_HANDLE;
    require(pCreateDevice(phys, &dci, nullptr, &dev) == VK_SUCCESS, "vkCreateDevice");

    #define DPROC(name) auto p##name = reinterpret_cast<PFN_vk##name>(pGetDeviceProcAddr(dev, "vk" #name))
    DPROC(DestroyDevice); DPROC(GetDeviceQueue); DPROC(CreateCommandPool); DPROC(DestroyCommandPool);
    DPROC(AllocateCommandBuffers); DPROC(ResetCommandBuffer); DPROC(BeginCommandBuffer); DPROC(EndCommandBuffer);
    DPROC(CreateBuffer); DPROC(DestroyBuffer); DPROC(GetBufferMemoryRequirements); DPROC(AllocateMemory);
    DPROC(FreeMemory); DPROC(BindBufferMemory); DPROC(CreateImage); DPROC(DestroyImage);
    DPROC(GetImageMemoryRequirements); DPROC(BindImageMemory); DPROC(CreateImageView); DPROC(DestroyImageView);
    DPROC(CreateDescriptorSetLayout); DPROC(DestroyDescriptorSetLayout); DPROC(CreateDescriptorPool);
    DPROC(DestroyDescriptorPool); DPROC(AllocateDescriptorSets); DPROC(UpdateDescriptorSets);
    DPROC(CreatePipelineLayout); DPROC(DestroyPipelineLayout); DPROC(CreateShaderModule); DPROC(DestroyShaderModule);
    DPROC(CreateComputePipelines); DPROC(DestroyPipeline); DPROC(CmdBindPipeline); DPROC(CmdBindDescriptorSets);
    DPROC(CmdPushConstants); DPROC(CmdDispatch); DPROC(CmdPipelineBarrier); DPROC(CreateFence);
    DPROC(DestroyFence); DPROC(ResetFences); DPROC(WaitForFences); DPROC(QueueSubmit); DPROC(DeviceWaitIdle);
    DPROC(CreateQueryPool); DPROC(DestroyQueryPool); DPROC(CmdResetQueryPool); DPROC(CmdWriteTimestamp);
    DPROC(GetQueryPoolResults); DPROC(GetCalibratedTimestampsKHR);
    #undef DPROC

    if (hasCal && pGetPhysicalDeviceCalibrateableTimeDomainsKHR && pGetCalibratedTimestampsKHR) {
        uint32_t tdCnt = 0;
        pGetPhysicalDeviceCalibrateableTimeDomainsKHR(phys, &tdCnt, nullptr);
        std::vector<VkTimeDomainKHR> doms(tdCnt);
        pGetPhysicalDeviceCalibrateableTimeDomainsKHR(phys, &tdCnt, doms.data());
        bool hasDev = false, hasQpc = false;
        for (auto d : doms) {
            if (d == VK_TIME_DOMAIN_DEVICE_KHR) hasDev = true;
            if (d == VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR) hasQpc = true;
        }
        std::printf("\n[3] Calibrated Timestamps: domains=%u (DEVICE=%d QPC=%d)\n", tdCnt, int(hasDev), int(hasQpc));
        if (hasDev && hasQpc) {
            VkCalibratedTimestampInfoKHR info[2] = {
                {VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR, nullptr, VK_TIME_DOMAIN_DEVICE_KHR},
                {VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR, nullptr, VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR},
            };
            std::vector<double> devUs;
            for (int i = 0; i < 20; ++i) {
                uint64_t ts[2]{}, maxDevNs = 0;
                if (pGetCalibratedTimestampsKHR(dev, 2, info, ts, &maxDevNs) == VK_SUCCESS) {
                    devUs.push_back(double(maxDevNs) / 1000.0);
                }
            }
            const auto ds = calc_stats(devUs);
            std::printf("  maxDeviation (us): n=%zu p50=%.2f p95=%.2f max=%.2f\n", ds.n, ds.p50, ds.p95, ds.max);
        }
    }

    // Build real Vulkan compute pipeline (vkFlowPyr: 640x360 R8 -> 320x180 R8 storage images + SSBO)
    VkPhysicalDeviceMemoryProperties mp{};
    pGetPhysicalDeviceMemoryProperties(phys, &mp);
    auto findDevLocal = [&](uint32_t bits) -> uint32_t {
        for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
            if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) return i;
        }
        return 0;
    };
    uint32_t shareFams[2] = {gfxFam, compFam};
    auto makeImg = [&](uint32_t w, uint32_t h, VkImage& im, VkDeviceMemory& m, VkImageView& v) {
        VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ici.imageType = VK_IMAGE_TYPE_2D; ici.format = VK_FORMAT_R8_UNORM;
        ici.extent = {w, h, 1}; ici.mipLevels = 1; ici.arrayLayers = 1;
        ici.samples = VK_SAMPLE_COUNT_1_BIT; ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = VK_IMAGE_USAGE_STORAGE_BIT;
        if (compFam != UINT32_MAX) {
            ici.sharingMode = VK_SHARING_MODE_CONCURRENT;
            ici.queueFamilyIndexCount = 2; ici.pQueueFamilyIndices = shareFams;
        } else {
            ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        }
        require(pCreateImage(dev, &ici, nullptr, &im) == VK_SUCCESS, "vkCreateImage");
        VkMemoryRequirements mr{}; pGetImageMemoryRequirements(dev, im, &mr);
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, findDevLocal(mr.memoryTypeBits)};
        require(pAllocateMemory(dev, &mai, nullptr, &m) == VK_SUCCESS, "alloc img");
        require(pBindImageMemory(dev, im, m, 0) == VK_SUCCESS, "bind img");
        VkImageViewCreateInfo iv{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        iv.image = im; iv.viewType = VK_IMAGE_VIEW_TYPE_2D; iv.format = VK_FORMAT_R8_UNORM;
        iv.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        require(pCreateImageView(dev, &iv, nullptr, &v) == VK_SUCCESS, "imgView");
    };
    VkImage imSrc = VK_NULL_HANDLE, imDst = VK_NULL_HANDLE;
    VkDeviceMemory imSrcM = VK_NULL_HANDLE, imDstM = VK_NULL_HANDLE;
    VkImageView imSrcV = VK_NULL_HANDLE, imDstV = VK_NULL_HANDLE;
    makeImg(720, 440, imSrc, imSrcM, imSrcV);
    makeImg(400, 260, imDst, imDstM, imDstV);

    VkBuffer metaBuf = VK_NULL_HANDLE; VkDeviceMemory metaMem = VK_NULL_HANDLE;
    {
        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = 256; bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        if (compFam != UINT32_MAX) { bci.sharingMode = VK_SHARING_MODE_CONCURRENT; bci.queueFamilyIndexCount = 2; bci.pQueueFamilyIndices = shareFams; }
        require(pCreateBuffer(dev, &bci, nullptr, &metaBuf) == VK_SUCCESS, "metaBuf");
        VkMemoryRequirements mr{}; pGetBufferMemoryRequirements(dev, metaBuf, &mr);
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, findDevLocal(mr.memoryTypeBits)};
        require(pAllocateMemory(dev, &mai, nullptr, &metaMem) == VK_SUCCESS, "metaMem");
        require(pBindBufferMemory(dev, metaBuf, metaMem, 0) == VK_SUCCESS, "bindMeta");
    }

    VkDescriptorSetLayoutBinding binds[3]{};
    binds[0] = {0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    binds[1] = {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    binds[2] = {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo dslci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 3, binds};
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    require(pCreateDescriptorSetLayout(dev, &dslci, nullptr, &dsl) == VK_SUCCESS, "dsl");
    VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(PyrPC)};
    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &dsl, 1, &pcr};
    VkPipelineLayout pipeLayout = VK_NULL_HANDLE;
    require(pCreatePipelineLayout(dev, &plci, nullptr, &pipeLayout) == VK_SUCCESS, "pipeLayout");
    VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, sizeof(vkFlowPyr_spv), vkFlowPyr_spv};
    VkShaderModule sm = VK_NULL_HANDLE;
    require(pCreateShaderModule(dev, &smci, nullptr, &sm) == VK_SUCCESS, "shaderMod");
    VkComputePipelineCreateInfo cpci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    cpci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, sm, "main", nullptr};
    cpci.layout = pipeLayout;
    VkPipeline pipe = VK_NULL_HANDLE;
    require(pCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpci, nullptr, &pipe) == VK_SUCCESS, "computePipe");

    VkDescriptorPoolSize psizes[2] = {{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}};
    VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, 1, 2, psizes};
    VkDescriptorPool dpool = VK_NULL_HANDLE;
    require(pCreateDescriptorPool(dev, &dpci, nullptr, &dpool) == VK_SUCCESS, "dpool");
    VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, dpool, 1, &dsl};
    VkDescriptorSet dset = VK_NULL_HANDLE;
    require(pAllocateDescriptorSets(dev, &dsai, &dset) == VK_SUCCESS, "dset");
    VkDescriptorImageInfo di0{VK_NULL_HANDLE, imSrcV, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo di1{VK_NULL_HANDLE, imDstV, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorBufferInfo db2{metaBuf, 0, 256};
    VkWriteDescriptorSet ws[3] = {
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, dset, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &di0, nullptr, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, dset, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &di1, nullptr, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, dset, 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &db2, nullptr},
    };
    pUpdateDescriptorSets(dev, 3, ws, 0, nullptr);

    VkQueryPoolCreateInfo qpi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, nullptr, 0, VK_QUERY_TYPE_TIMESTAMP, 2, 0};
    VkQueryPool qp = VK_NULL_HANDLE;
    require(pCreateQueryPool(dev, &qpi, nullptr, &qp) == VK_SUCCESS, "vkCreateQueryPool");

    bool imgsInit = false;
    auto benchVkCompute = [&](uint32_t fam, uint32_t qidx, int iters, Stats& wallOut, Stats& gpuOut) {
        VkQueue q = VK_NULL_HANDLE;
        pGetDeviceQueue(dev, fam, qidx, &q);
        VkCommandPoolCreateInfo pl{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, fam};
        VkCommandPool pool = VK_NULL_HANDLE;
        require(pCreateCommandPool(dev, &pl, nullptr, &pool) == VK_SUCCESS, "pool");
        VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        require(pAllocateCommandBuffers(dev, &cbai, &cmd) == VK_SUCCESS, "cmd");
        VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        VkFence fen = VK_NULL_HANDLE;
        require(pCreateFence(dev, &fci, nullptr, &fen) == VK_SUCCESS, "fen");

        std::vector<double> wallS, gpuS;
        const double tickMs = double(props.limits.timestampPeriod) * 1e-6;
        PyrPC pc{640, 360, 40, 320, 180, 40, 0, 0, 0};
        for (int i = 0; i < iters + 4; ++i) {
            pResetFences(dev, 1, &fen);
            pResetCommandBuffer(cmd, 0);
            VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
            pBeginCommandBuffer(cmd, &bi);
            if (!imgsInit) {
                VkImageMemoryBarrier bs[2]{};
                for (int k = 0; k < 2; ++k) {
                    bs[k] = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, 0, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                             VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
                             k == 0 ? imSrc : imDst, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
                }
                pCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 2, bs);
                imgsInit = true;
            }
            pCmdResetQueryPool(cmd, qp, 0, 2);
            pCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, qp, 0);
            pCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
            pCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeLayout, 0, 1, &dset, 0, nullptr);
            pCmdPushConstants(cmd, pipeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
            pCmdDispatch(cmd, 50, 33, 1);
            pCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qp, 1);
            pEndCommandBuffer(cmd);
            VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cmd, 0, nullptr};
            const double t0 = now_ms();
            require(pQueueSubmit(q, 1, &si, fen) == VK_SUCCESS, "submit");
            require(pWaitForFences(dev, 1, &fen, VK_TRUE, 2000000000ull) == VK_SUCCESS, "wait");
            const double wdt = now_ms() - t0;
            uint64_t ts[2]{};
            double gdt = -1.0;
            if (pGetQueryPoolResults(dev, qp, 0, 2, sizeof(ts), ts, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
                gdt = double(ts[1] - ts[0]) * tickMs;
            }
            if (i >= 4) {
                wallS.push_back(wdt);
                if (gdt >= 0.0) gpuS.push_back(gdt);
            }
            Sleep(3);
        }
        pDestroyFence(dev, fen, nullptr);
        pDestroyCommandPool(dev, pool, nullptr);
        wallOut = calc_stats(std::move(wallS));
        gpuOut = calc_stats(std::move(gpuS));
    };

    ComPtr<ID3D12Device> d12;
    require(SUCCEEDED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&d12))), "D3D12CreateDevice");
    D3D12ComputeProbe dxDirect, dxCompute;
    dxDirect.init(d12.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
    dxCompute.init(d12.Get(), D3D12_COMMAND_LIST_TYPE_COMPUTE);

    const int kIters = 36;
    auto runRound = [&](const char* phase) {
        Stats vk0W{}, vk0G{}, vk1W{}, vk1G{}, vkCW{}, vkCG{};
        benchVkCompute(gfxFam, 0, kIters, vk0W, vk0G);
        if (gfxQCount >= 2) benchVkCompute(gfxFam, 1, kIters, vk1W, vk1G);
        if (compFam != UINT32_MAX) benchVkCompute(compFam, 0, kIters, vkCW, vkCG);
        const Stats dxDW = dxDirect.measure(kIters);
        const Stats dxCW = dxCompute.measure(kIters);

        std::printf("\n[4] Contention Phase: %s (real compute shader, n=%d)\n", phase, kIters);
        std::printf("  Vulkan fam%u/q0 (G+C)   : wall p50=%.3f p95=%.3f max=%.3f ms | gpu p50=%.3f p95=%.3f ms\n",
                    gfxFam, vk0W.p50, vk0W.p95, vk0W.max, vk0G.p50, vk0G.p95);
        if (gfxQCount >= 2) {
            std::printf("  Vulkan fam%u/q1 (G+C)   : wall p50=%.3f p95=%.3f max=%.3f ms | gpu p50=%.3f p95=%.3f ms\n",
                        gfxFam, vk1W.p50, vk1W.p95, vk1W.max, vk1G.p50, vk1G.p95);
        }
        if (compFam != UINT32_MAX) {
            std::printf("  Vulkan fam%u/q0 (COMP)  : wall p50=%.3f p95=%.3f max=%.3f ms | gpu p50=%.3f p95=%.3f ms\n",
                        compFam, vkCW.p50, vkCW.p95, vkCW.max, vkCG.p50, vkCG.p95);
        }
        std::printf("  DX12 DIRECT  (Node 0)  : wall p50=%.3f p95=%.3f max=%.3f ms\n", dxDW.p50, dxDW.p95, dxDW.max);
        std::printf("  DX12 COMPUTE (Node 1)  : wall p50=%.3f p95=%.3f max=%.3f ms\n", dxCW.p50, dxCW.p95, dxCW.max);
    };

    runRound("IDLE");

    {
        D3D12Heavy3DBlaster bSmall;
        bSmall.init(35); // ~1.5-2.5 ms per 3D submit (realistic multi-pass UE5 game)
        bSmall.draws_per_submit.store(1);
        bSmall.start();
        std::printf("\n[blaster3D-multipass] Separate D3D12Device 3D Graphics: %.2f ms/submit (depth=2)\n", bSmall.frame_ms_last.load());
        runRound("REALISTIC_MULTIPASS_3D_CONTENTION");
        bSmall.stop();
    }
    {
        D3D12Heavy3DBlaster bHeavy;
        bHeavy.init(180); // ~15-20 ms per 3D submit (heavy un-preemptible UE5 pass)
        bHeavy.draws_per_submit.store(2);
        bHeavy.start();
        std::printf("\n[blaster3D-heavy] Separate D3D12Device 3D Graphics: %.2f ms/submit (depth=2)\n", bHeavy.frame_ms_last.load());
        runRound("HEAVY_3D_RASTER_CONTENTION");
        bHeavy.stop();
    }

    pDeviceWaitIdle(dev);
    pDestroyQueryPool(dev, qp, nullptr);
    pDestroyDescriptorPool(dev, dpool, nullptr);
    pDestroyPipeline(dev, pipe, nullptr);
    pDestroyShaderModule(dev, sm, nullptr);
    pDestroyPipelineLayout(dev, pipeLayout, nullptr);
    pDestroyDescriptorSetLayout(dev, dsl, nullptr);
    pDestroyBuffer(dev, metaBuf, nullptr); pFreeMemory(dev, metaMem, nullptr);
    pDestroyImageView(dev, imSrcV, nullptr); pDestroyImage(dev, imSrc, nullptr); pFreeMemory(dev, imSrcM, nullptr);
    pDestroyImageView(dev, imDstV, nullptr); pDestroyImage(dev, imDst, nullptr); pFreeMemory(dev, imDstM, nullptr);
    pDestroyDevice(dev, nullptr);
    pDestroyInstance(inst, nullptr);
    FreeLibrary(vkLib);

    std::printf("\n[vk_queue_probe] COMPLETE\n");
    return 0;
}
