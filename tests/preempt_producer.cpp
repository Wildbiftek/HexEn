// Model-free GPU contention producer for two-process scheduling & preemption granularity studies.
// Supports DX12 (direct/compute/copy) and optional native Qualcomm Vulkan (gfx/async compute).
// Bounds outstanding batches via fence ring, supports chunk splitting & high-res timer headroom pacing.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#ifdef HEXEN_HAS_VULKAN
#define VK_NO_PROTOTYPES
#endif
#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#ifdef HEXEN_HAS_VULKAN
#include <vulkan/vulkan.h>
#endif
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>
#include "json.hpp"
#include "hexen_cooperative.hpp"
#ifdef HEXEN_HAS_VULKAN
#include "vk_priority_audit.hpp"
#endif

using Json = nlohmann::json;
using Microsoft::WRL::ComPtr;

namespace {

uint64_t fnv1a_varied(const uint8_t* data, size_t bytes, size_t& out_varied) {
    uint64_t h = 14695981039346656037ULL;
    out_varied = 0;
    const uint8_t b0 = bytes ? data[0] : 0;
    for (size_t i = 0; i < bytes; ++i) {
        h ^= uint64_t(data[i]);
        h *= 1099511628211ULL;
        if (data[i] != b0) ++out_varied;
    }
    return h;
}

double signed_ts_delta(uint64_t a, uint64_t b, uint32_t valid_bits) {
    if (valid_bits == 0) return double(a) - double(b);
    const uint64_t mask = (valid_bits >= 64) ? ~0ULL : ((1ULL << valid_bits) - 1ULL);
    const uint64_t half = (valid_bits >= 64) ? (1ULL << 63) : (1ULL << (valid_bits - 1));
    const uint64_t diff = (a - b) & mask;
    if (diff >= half) return -double(((~diff) + 1ULL) & mask);
    return double(diff);
}

struct TraceRow {
    uint64_t seq = 0;
    int64_t submit_qpc = 0;
    int64_t submit_after_qpc = 0;
    int64_t fence_wake_qpc = 0;
    uint64_t gpu_start_ts = 0;
    uint64_t gpu_end_ts = 0;
    double gpu_batch_ms = 0.0;
    uint64_t cal_dev = 0;
    uint64_t cal_qpc = 0;
    UINT chunks = 0;
    UINT units = 0;
};

void write_trace_csv(const std::string& path, const std::vector<TraceRow>& rows) {
    if (path.empty()) return;
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    f << "seq,submit_qpc,submit_after_qpc,fence_wake_qpc,gpu_start_ts,gpu_end_ts,gpu_batch_ms,cal_dev,cal_qpc,chunks,units\n";
    for (const auto& r : rows) {
        f << r.seq << "," << r.submit_qpc << "," << r.submit_after_qpc << "," << r.fence_wake_qpc << ","
          << r.gpu_start_ts << "," << r.gpu_end_ts << "," << r.gpu_batch_ms << ","
          << r.cal_dev << "," << r.cal_qpc << "," << r.chunks << "," << r.units << "\n";
    }
}

bool is_valid_workload(const std::string& w) {
    return w == "default" || w == "matched_cs" || w == "bandwidth" || w == "copy" || w == "gfx_draw";
}

int64_t qpc_now() {
    LARGE_INTEGER t{};
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

int64_t qpc_hz() {
    LARGE_INTEGER f{};
    QueryPerformanceFrequency(&f);
    return f.QuadPart;
}

void hr_check(HRESULT hr, const char* what) {
    if (FAILED(hr)) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%s failed (0x%08lx)", what, static_cast<unsigned long>(hr));
        throw std::runtime_error(buf);
    }
}

Json stats_json(std::vector<double> vals) {
    if (vals.empty()) return {{"n", 0}};
    std::sort(vals.begin(), vals.end());
    double sum = 0.0;
    for (double v : vals) sum += v;
    auto pct = [&](double p) {
        size_t idx = std::min(vals.size() - 1, size_t(std::ceil(p * vals.size())) - 1);
        return vals[idx];
    };
    return {
        {"n", vals.size()},
        {"mean", sum / double(vals.size())},
        {"p50", pct(0.50)},
        {"p95", pct(0.95)},
        {"p99", pct(0.99)},
        {"max", vals.back()},
    };
}

constexpr UINT kWorkUnitsPerBatch = 32; // Must be divisible by supported chunk counts (1,2,4,8,16,32)
constexpr UINT kTexSize = 1024;
constexpr UINT kLoopIters = 56;

const char* kDx12Hlsl = R"(
cbuffer Params : register(b0) {
    uint iters;
    uint seed;
    uint pad0;
    uint pad1;
};

float4 vs_main(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}

float4 ps_main(float4 pos : SV_Position) : SV_Target {
    float4 v = float4(pos.xy / 1024.0, pos.yx / 1024.0) + float(seed & 15) * 0.001;
    for (uint i = 0; i < iters; ++i) {
        v = frac(mad(v, 1.811, v.yzwx + 0.125));
        v = frac(mad(v.wxyz, 1.373, v + 0.0625));
    }
    return v;
}

RWTexture2D<float4> uav_out : register(u0);
Texture2D<float4> bw_src : register(t0);

[numthreads(8, 8, 1)]
void cs_main(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= 1024 || tid.y >= 1024) return;
    float4 v = float4(float2(tid.xy) / 1024.0, float2(tid.yx) / 1024.0) + float(seed & 15) * 0.001;
    for (uint i = 0; i < iters; ++i) {
        v = frac(mad(v, 1.811, v.yzwx + 0.125));
        v = frac(mad(v.wxyz, 1.373, v + 0.0625));
    }
    uav_out[tid.xy] = v;
}

[numthreads(8, 8, 1)]
void bw_main(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= 2048 || tid.y >= 2048) return;
    float4 s = bw_src.Load(int3(tid.xy, 0));
    float bias = float((seed + tid.x + tid.y) & 15) * (1.0 / 255.0);
    uav_out[tid.xy] = frac(s + float4(bias, 0.0625, 0.125, 0.25));
}
)";

struct Config {
    std::string mode = "dx12-gfx"; // dx12-gfx, dx12-compute, dx12-copy, vk-gfx, vk-async, vk-dozen-async
    std::string priority = "default"; // vk: default|low|medium|high; dx12: default|normal|high
    std::string workload = "default"; // default|matched_cs|bandwidth|copy|gfx_draw
    bool cooperative = false;
    bool allow_dozen_diag = false;
    UINT window=0, rate=0;
    UINT chunks = 4;               // Command-list submissions per batch
    UINT depth = 2;                // Max in-flight batches
    double duty = 100.0;           // 10..100 (% active GPU target via waitable timer pacing)
    double seconds = 4.5;
    std::string ready_file;
    std::string out_file;
    std::string trace_csv;
};

class HighResSpacer {
public:
    HighResSpacer() {
        timer_ = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                        TIMER_MODIFY_STATE | SYNCHRONIZE);
    }
    ~HighResSpacer() { if (timer_) CloseHandle(timer_); }
    void sleep_ms(double ms) const {
        if (ms <= 0.15) return;
        if (timer_) {
            LARGE_INTEGER due{};
            due.QuadPart = -LONGLONG(ms * 10000.0);
            if (SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE)) {
                WaitForSingleObject(timer_, DWORD(ms + 50.0));
                return;
            }
        }
        Sleep(DWORD(std::max(1.0, ms)));
    }
private:
    HANDLE timer_ = nullptr;
};

void signal_ready(const Config& cfg, int64_t start_qpc, int64_t hz) {
    if (!cfg.ready_file.empty()) {
        std::ofstream f(cfg.ready_file, std::ios::binary | std::ios::trunc);
        f << GetCurrentProcessId() << " " << start_qpc << " " << hz << "\n";
    }
    std::printf("READY %lu %lld %lld\n", static_cast<unsigned long>(GetCurrentProcessId()),
                static_cast<long long>(start_qpc), static_cast<long long>(hz));
    std::fflush(stdout);
}

Json run_dx12(const Config& cfg) {
    const bool is_gfx = (cfg.mode == "dx12-gfx");
    const bool is_cs = (cfg.mode == "dx12-compute");
    const bool is_copy = (cfg.mode == "dx12-copy");
    if (!is_gfx && !is_cs && !is_copy) throw std::runtime_error("Invalid dx12 mode");

    std::string p_low;
    for (unsigned char c : cfg.priority) p_low.push_back(char(std::tolower(c)));
    if (p_low == "realtime") throw std::runtime_error("REALTIME priority is prohibited");
    if (p_low != "default" && p_low != "normal" && p_low != "high")
        throw std::runtime_error("Invalid DX12 priority (allowed: default, normal, high): " + cfg.priority);

    const bool op_gfx = (cfg.workload == "default") ? is_gfx : (cfg.workload == "gfx_draw");
    const bool op_cs = (cfg.workload == "default") ? is_cs : (cfg.workload == "matched_cs");
    const bool op_bw = (cfg.workload == "bandwidth");
    const bool op_copy = (cfg.workload == "default") ? is_copy : (cfg.workload == "copy");
    if (op_gfx && !is_gfx) throw std::runtime_error("gfx_draw requires dx12-gfx");
    if ((op_cs || op_bw) && is_copy) throw std::runtime_error(cfg.workload + " not supported on dx12-copy");

    const D3D12_COMMAND_LIST_TYPE qtype = is_gfx ? D3D12_COMMAND_LIST_TYPE_DIRECT
                                                 : (is_cs ? D3D12_COMMAND_LIST_TYPE_COMPUTE
                                                          : D3D12_COMMAND_LIST_TYPE_COPY);
    const INT req_prio = (p_low == "high") ? D3D12_COMMAND_QUEUE_PRIORITY_HIGH : D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;

    ComPtr<ID3D12Device> dev;
    hr_check(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)), "D3D12CreateDevice");

    D3D12_FEATURE_DATA_COMMAND_QUEUE_PRIORITY pchk{qtype, static_cast<UINT>(req_prio), FALSE};
    HRESULT pchk_hr = dev->CheckFeatureSupport(D3D12_FEATURE_COMMAND_QUEUE_PRIORITY, &pchk, sizeof(pchk));

    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = qtype;
    qd.Priority = req_prio;
    ComPtr<ID3D12CommandQueue> queue;
    HRESULT qcr_hr = dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue));
    if (FAILED(qcr_hr)) {
        return {
            {"api", "dx12"}, {"pid", static_cast<uint64_t>(GetCurrentProcessId())},
            {"mode", cfg.mode}, {"workload", cfg.workload}, {"requested_priority", cfg.priority},
            {"priority_supported", bool(SUCCEEDED(pchk_hr) && pchk.PriorityForTypeIsSupported)},
            {"priority_denied", true}, {"batches", 0}, {"timeouts", 0},
        };
    }
    const INT act_prio = queue->GetDesc().Priority;

    UINT64 gpu_hz = 0;
    hr_check(queue->GetTimestampFrequency(&gpu_hz), "GetTimestampFrequency");
    if (!gpu_hz) throw std::runtime_error("Zero GPU timestamp frequency");

    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso;
    ComPtr<ID3D12DescriptorHeap> rtv_heap, uav_heap;

    if (op_gfx || op_cs || op_bw) {
        D3D12_DESCRIPTOR_RANGE ranges[2]{};
        ranges[0] = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0};
        ranges[1] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 1};
        D3D12_ROOT_PARAMETER params[2]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants = {0, 0, 4};
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable = {op_bw ? 2u : 1u, ranges};
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_ROOT_SIGNATURE_DESC rs{(op_cs || op_bw) ? 2u : 1u, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        ComPtr<ID3DBlob> blob, err;
        hr_check(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err), "SerializeRS");
        hr_check(dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)), "CreateRS");

        auto compile = [&](const char* entry, const char* target) {
            ComPtr<ID3DBlob> code, c_err;
            HRESULT hr = D3DCompile(kDx12Hlsl, std::strlen(kDx12Hlsl), "preempt_dx12.hlsl", nullptr, nullptr,
                                    entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &c_err);
            if (FAILED(hr)) {
                std::string msg = c_err ? std::string(static_cast<const char*>(c_err->GetBufferPointer()), c_err->GetBufferSize()) : "";
                throw std::runtime_error("Shader compile failed: " + msg);
            }
            return code;
        };

        if (op_gfx) {
            auto vs = compile("vs_main", "vs_5_0");
            auto ps = compile("ps_main", "ps_5_0");
            D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
            pd.pRootSignature = root.Get();
            pd.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
            pd.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
            pd.SampleMask = UINT_MAX;
            pd.SampleDesc.Count = 1;
            pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
            pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
            pd.RasterizerState.DepthClipEnable = FALSE;
            auto& rt = pd.BlendState.RenderTarget[0];
            rt.SrcBlend = rt.SrcBlendAlpha = D3D12_BLEND_ONE;
            rt.DestBlend = rt.DestBlendAlpha = D3D12_BLEND_ZERO;
            rt.BlendOp = rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
            rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
            pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            pd.NumRenderTargets = 1;
            pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
            hr_check(dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso)), "CreateGfxPSO");
        } else {
            auto cs = compile(op_bw ? "bw_main" : "cs_main", "cs_5_0");
            D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
            pd.pRootSignature = root.Get();
            pd.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
            hr_check(dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso)), "CreateCsPSO");
        }
    }

    const UINT tex_dim = (op_bw || op_copy) ? 2048u : kTexSize;
    auto make_tex = [&](DXGI_FORMAT fmt, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES st) {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC td{};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = tex_dim;
        td.Height = tex_dim;
        td.DepthOrArraySize = td.MipLevels = td.SampleDesc.Count = 1;
        td.Format = fmt;
        td.Flags = flags;
        ComPtr<ID3D12Resource> t;
        hr_check(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, st, nullptr, IID_PPV_ARGS(&t)), "tex");
        return t;
    };

    const D3D12_RESOURCE_STATES init_st = op_gfx ? D3D12_RESOURCE_STATE_RENDER_TARGET
                                                 : ((op_cs || op_bw) ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_COMMON);
    auto target_tex = make_tex(DXGI_FORMAT_R8G8B8A8_UNORM,
                               op_gfx ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET
                                      : ((op_cs || op_bw) ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE),
                               init_st);
    ComPtr<ID3D12Resource> copy_src;
    if (op_copy || op_bw) {
        copy_src = make_tex(DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON);
        const UINT bytes = 2048 * 2048 * 4;
        D3D12_HEAP_PROPERTIES uhp{};
        uhp.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC ud{};
        ud.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        ud.Width = bytes;
        ud.Height = ud.DepthOrArraySize = ud.MipLevels = ud.SampleDesc.Count = 1;
        ud.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> up;
        hr_check(dev->CreateCommittedResource(&uhp, D3D12_HEAP_FLAG_NONE, &ud, D3D12_RESOURCE_STATE_GENERIC_READ,
                                              nullptr, IID_PPV_ARGS(&up)), "init up");
        BYTE* p = nullptr;
        D3D12_RANGE none{0, 0};
        hr_check(up->Map(0, &none, reinterpret_cast<void**>(&p)), "init map");
        for (UINT y = 0; y < 2048; ++y)
            for (UINT x = 0; x < 2048; ++x) {
                size_t o = (size_t(y) * 2048 + x) * 4;
                p[o + 0] = BYTE((x ^ y) & 255);
                p[o + 1] = BYTE((x + 3 * y) & 255);
                p[o + 2] = BYTE(0x5A);
                p[o + 3] = 255;
            }
        up->Unmap(0, nullptr);
        ComPtr<ID3D12CommandAllocator> al;
        ComPtr<ID3D12GraphicsCommandList> cl;
        hr_check(dev->CreateCommandAllocator(qtype, IID_PPV_ARGS(&al)), "init alloc");
        hr_check(dev->CreateCommandList(0, qtype, al.Get(), nullptr, IID_PPV_ARGS(&cl)), "init cl");
        D3D12_TEXTURE_COPY_LOCATION sl{}, dl{};
        sl.pResource = up.Get();
        sl.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        sl.PlacedFootprint = {0, {DXGI_FORMAT_R8G8B8A8_UNORM, 2048, 2048, 1, 2048 * 4}};
        dl.pResource = copy_src.Get();
        cl->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);
        if (op_bw) {
            D3D12_RESOURCE_BARRIER sb{};
            sb.Transition = {copy_src.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
            cl->ResourceBarrier(1, &sb);
        }
        hr_check(cl->Close(), "init close");
        ID3D12CommandList* ll[] = {cl.Get()};
        queue->ExecuteCommandLists(1, ll);
        ComPtr<ID3D12Fence> f;
        hr_check(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&f)), "init f");
        queue->Signal(f.Get(), 1);
        HANDLE cev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        f->SetEventOnCompletion(1, cev);
        WaitForSingleObject(cev, 2000);
        CloseHandle(cev);
    }

    D3D12_CPU_DESCRIPTOR_HANDLE rtv_h{};
    if (op_gfx) {
        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        hr_check(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtv_heap)), "rtv heap");
        rtv_h = rtv_heap->GetCPUDescriptorHandleForHeapStart();
        dev->CreateRenderTargetView(target_tex.Get(), nullptr, rtv_h);
    } else if (op_cs || op_bw) {
        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, op_bw ? 2u : 1u, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
        hr_check(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&uav_heap)), "uav heap");
        D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
        ud.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        auto h0 = uav_heap->GetCPUDescriptorHandleForHeapStart();
        dev->CreateUnorderedAccessView(target_tex.Get(), nullptr, &ud, h0);
        if (op_bw) {
            UINT inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
            sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            sd.Texture2D.MipLevels = 1;
            auto h1 = h0;
            h1.ptr += inc;
            dev->CreateShaderResourceView(copy_src.Get(), &sd, h1);
        }
    }

    // D3D12 COPY queues require COPY_QUEUE_TIMESTAMP when querying timestamps? Check safely!
    D3D12_QUERY_HEAP_DESC qhd{};
    qhd.Type = is_copy ? D3D12_QUERY_HEAP_TYPE_COPY_QUEUE_TIMESTAMP : D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    qhd.Count = cfg.depth * 2;
    ComPtr<ID3D12QueryHeap> qheap;
    bool have_gpu_ts = SUCCEEDED(dev->CreateQueryHeap(&qhd, IID_PPV_ARGS(&qheap)));

    ComPtr<ID3D12Resource> ts_buf;
    const UINT64* ts_ptr = nullptr;
    if (have_gpu_ts) {
        D3D12_HEAP_PROPERTIES rhp{};
        rhp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC rbd{};
        rbd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rbd.Width = cfg.depth * 2 * sizeof(UINT64);
        rbd.Height = rbd.DepthOrArraySize = rbd.MipLevels = rbd.SampleDesc.Count = 1;
        rbd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        hr_check(dev->CreateCommittedResource(&rhp, D3D12_HEAP_FLAG_NONE, &rbd, D3D12_RESOURCE_STATE_COPY_DEST,
                                              nullptr, IID_PPV_ARGS(&ts_buf)), "ts_buf");
        void* p = nullptr;
        hr_check(ts_buf->Map(0, nullptr, &p), "ts map");
        ts_ptr = static_cast<const UINT64*>(p);
    }

    // The cooperative trial records one list per draw across every arm.
    // Only the host's ExecuteCommandLists boundaries change.
    const UINT per_batch = cfg.cooperative ? kWorkUnitsPerBatch : cfg.chunks;
    const UINT units_per_chunk = kWorkUnitsPerBatch / per_batch;
    // A GPU can still be reading lists from the previous batch. Each
    // fence-retired ring slot owns its complete set of recorded chunks.
    const UINT list_count = cfg.depth * per_batch;
    std::vector<ComPtr<ID3D12CommandAllocator>> chunk_allocs(list_count);
    std::vector<ComPtr<ID3D12GraphicsCommandList>> chunk_lists(list_count);
    for (UINT c = 0; c < list_count; ++c) {
        hr_check(dev->CreateCommandAllocator(qtype, IID_PPV_ARGS(&chunk_allocs[c])), "chunk alloc");
        hr_check(dev->CreateCommandList(0, qtype, chunk_allocs[c].Get(), pso.Get(), IID_PPV_ARGS(&chunk_lists[c])), "chunk list");
        auto* cmd = chunk_lists[c].Get();
        if (op_gfx) {
            cmd->SetGraphicsRootSignature(root.Get());
            D3D12_VIEWPORT vp{0, 0, float(kTexSize), float(kTexSize), 0, 1};
            D3D12_RECT sc{0, 0, LONG(kTexSize), LONG(kTexSize)};
            cmd->RSSetViewports(1, &vp);
            cmd->RSSetScissorRects(1, &sc);
            cmd->OMSetRenderTargets(1, &rtv_h, FALSE, nullptr);
            cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            UINT consts[4] = {kLoopIters, 1u, 0u, 0u};
            cmd->SetGraphicsRoot32BitConstants(0, 4, consts, 0);
            for (UINT u = 0; u < units_per_chunk; ++u) cmd->DrawInstanced(3, 1, 0, 0);
        } else if (op_cs || op_bw) {
            cmd->SetComputeRootSignature(root.Get());
            ID3D12DescriptorHeap* heaps[] = {uav_heap.Get()};
            cmd->SetDescriptorHeaps(1, heaps);
            cmd->SetComputeRootDescriptorTable(1, uav_heap->GetGPUDescriptorHandleForHeapStart());
            UINT consts[4] = {kLoopIters, 1u, 0u, 0u};
            cmd->SetComputeRoot32BitConstants(0, 4, consts, 0);
            D3D12_RESOURCE_BARRIER uav_b{};
            uav_b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            uav_b.UAV.pResource = target_tex.Get();
            const UINT disp = tex_dim / 8;
            for (UINT u = 0; u < units_per_chunk; ++u) {
                cmd->Dispatch(disp, disp, 1);
                cmd->ResourceBarrier(1, &uav_b);
            }
        } else {
            D3D12_RESOURCE_BARRIER b1{};
            b1.Transition = {target_tex.Get(), 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
            D3D12_RESOURCE_BARRIER b2{};
            b2.Transition = {target_tex.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON};
            D3D12_TEXTURE_COPY_LOCATION sl{}, dl{};
            sl.pResource = copy_src.Get();
            dl.pResource = target_tex.Get();
            cmd->ResourceBarrier(1, &b1);
            for (UINT u = 0; u < units_per_chunk; ++u) cmd->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);
            cmd->ResourceBarrier(1, &b2);
        }
        hr_check(cmd->Close(), "chunk close");
    }

    // Per-in-flight-slot start/end timestamp command lists (tiny overhead, isolated per batch slot)
    struct SlotSync {
        ComPtr<ID3D12CommandAllocator> al_begin, al_end;
        ComPtr<ID3D12GraphicsCommandList> cl_begin, cl_end;
        UINT64 fence_val = 0;
        UINT64 seq = 0;
        int64_t submit_qpc = 0;
        int64_t submit_after_qpc = 0;
        UINT64 cal_gpu = 0;
        UINT64 cal_cpu = 0;
    };
    std::vector<SlotSync> ring(cfg.depth);
    for (UINT s = 0; s < cfg.depth; ++s) {
        if (!have_gpu_ts) continue;
        hr_check(dev->CreateCommandAllocator(qtype, IID_PPV_ARGS(&ring[s].al_begin)), "ts ba");
        hr_check(dev->CreateCommandList(0, qtype, ring[s].al_begin.Get(), nullptr, IID_PPV_ARGS(&ring[s].cl_begin)), "ts bl");
        ring[s].cl_begin->EndQuery(qheap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 2 * s);
        hr_check(ring[s].cl_begin->Close(), "ts bc");

        hr_check(dev->CreateCommandAllocator(qtype, IID_PPV_ARGS(&ring[s].al_end)), "ts ea");
        hr_check(dev->CreateCommandList(0, qtype, ring[s].al_end.Get(), nullptr, IID_PPV_ARGS(&ring[s].cl_end)), "ts el");
        ring[s].cl_end->EndQuery(qheap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 2 * s + 1);
        ring[s].cl_end->ResolveQueryData(qheap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 2 * s, 2,
                                         ts_buf.Get(), 2 * s * sizeof(UINT64));
        hr_check(ring[s].cl_end->Close(), "ts ec");
    }

    ComPtr<ID3D12Fence> fence;
    hr_check(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "fence");
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!ev) throw std::runtime_error("CreateEvent failed");

    UINT64 next_fence = 1;
    std::vector<double> gpu_batch_ms;
    std::vector<TraceRow> trace_rows;
    HighResSpacer spacer;
    double ema_gpu_ms = 8.0;
    int timeouts = 0;
    bool record_trace = false;
    bool have_first_cal = false;
    UINT64 first_cal_gpu = 0, first_cal_cpu = 0, last_cal_gpu = 0, last_cal_cpu = 0;

    auto wait_slot = [&](UINT s) {
        if (ring[s].fence_val == 0) return;
        bool ok = true;
        if (fence->GetCompletedValue() < ring[s].fence_val) {
            hr_check(fence->SetEventOnCompletion(ring[s].fence_val, ev), "wait set");
            if (WaitForSingleObject(ev, 2000) != WAIT_OBJECT_0) {
                ++timeouts;
                ok = false;
            }
        }
        const int64_t t_wake = qpc_now();
        if (ok && have_gpu_ts && ts_ptr) {
            UINT64 t0 = ts_ptr[2 * s], t1 = ts_ptr[2 * s + 1];
            if (t1 >= t0) {
                double ms = double(t1 - t0) * 1000.0 / double(gpu_hz);
                gpu_batch_ms.push_back(ms);
                ema_gpu_ms = 0.8 * ema_gpu_ms + 0.2 * ms;
                if (record_trace) {
                    trace_rows.push_back({ring[s].seq, ring[s].submit_qpc, ring[s].submit_after_qpc, t_wake,
                                          t0, t1, ms, ring[s].cal_gpu, ring[s].cal_cpu, per_batch, kWorkUnitsPerBatch});
                }
            }
        }
        ring[s].fence_val = 0;
    };

    hexen::coop::DirectWindow limiter;
    if (cfg.window && !limiter.start(queue.Get(),cfg.window,1000))
        throw std::runtime_error("Cannot pace DX12 groups");
    auto issue_batch = [&](UINT s, UINT64 seq_num) {
        UINT64 gcal = 0, ccal = 0;
        if (record_trace && queue->GetClockCalibration(&gcal, &ccal) == S_OK) {
            if (!have_first_cal) { first_cal_gpu = gcal; first_cal_cpu = ccal; have_first_cal = true; }
            last_cal_gpu = gcal; last_cal_cpu = ccal;
        }
        ring[s].seq = seq_num;
        ring[s].cal_gpu = gcal;
        ring[s].cal_cpu = ccal;
        ring[s].submit_qpc = qpc_now();
        if (have_gpu_ts) {
            ID3D12CommandList* bl[] = {ring[s].cl_begin.Get()};
            queue->ExecuteCommandLists(1, bl);
        }
        if (cfg.cooperative) {
            ID3D12CommandList* lists[kWorkUnitsPerBatch];
            for (UINT c=0; c<per_batch; ++c) lists[c]=chunk_lists[s*per_batch+c].Get();
            if (cfg.window) {
                UINT issued=0;
                if (limiter.submit(lists,per_batch,cfg.chunks,issued)!=hexen::coop::Status::active || issued!=per_batch) {
                    ring[s].fence_val = next_fence++;
                    hr_check(queue->Signal(fence.Get(),ring[s].fence_val),"partial fence");
                    wait_slot(s);
                    throw std::runtime_error("Group pacing failed");
                }
            } else if (!hexen::coop::submit_groups(queue.Get(),lists,per_batch,cfg.chunks))
                throw std::runtime_error("Invalid independent list group");
        } else for (UINT c = 0; c < cfg.chunks; ++c) {
            ID3D12CommandList* cl[] = {chunk_lists[s * cfg.chunks + c].Get()};
            queue->ExecuteCommandLists(1, cl);
        }
        if (have_gpu_ts) {
            ID3D12CommandList* el[] = {ring[s].cl_end.Get()};
            queue->ExecuteCommandLists(1, el);
        }
        ring[s].fence_val = next_fence++;
        hr_check(queue->Signal(fence.Get(), ring[s].fence_val), "signal");
        ring[s].submit_after_qpc = qpc_now();
    };

    // Warmup 3 batches so shader & clocks stabilize
    for (UINT w = 0; w < 3; ++w) {
        UINT s = w % cfg.depth;
        wait_slot(s);
        issue_batch(s, 0);
    }
    for (UINT s = 0; s < cfg.depth; ++s) wait_slot(s);
    gpu_batch_ms.clear();
    record_trace = true;

    const int64_t hz = qpc_hz();
    const int64_t t_start = qpc_now();
    signal_ready(cfg, t_start, hz);

    UINT64 batches = 0;
    const int64_t dur_ticks = int64_t(cfg.seconds * double(hz));
    while (qpc_now() - t_start < dur_ticks && timeouts < 3) {
        UINT s = UINT(batches % cfg.depth);
        wait_slot(s);
        const int64_t b0 = qpc_now();
        issue_batch(s, batches + 1);
        ++batches;
        if (cfg.rate) {
            const double target=double(batches)*1000./cfg.rate;
            spacer.sleep_ms(target-double(qpc_now()-t_start)*1000./hz);
        } else if (cfg.duty < 99.5) {
            // Wait for this batch if duty pacing requested, then sleep for idle portion
            wait_slot(s);
            const double elapsed_ms = double(qpc_now() - b0) * 1000.0 / double(hz);
            const double target_period = (gpu_batch_ms.empty() ? ema_gpu_ms : gpu_batch_ms.back()) / (cfg.duty / 100.0);
            if (target_period > elapsed_ms) spacer.sleep_ms(target_period - elapsed_ms);
        }
    }
    for (UINT s = 0; s < cfg.depth; ++s) wait_slot(s);
    const int64_t t_end = qpc_now();
    CloseHandle(ev);
    write_trace_csv(cfg.trace_csv, trace_rows);

    // Compute FNV-1a checksum & varied byte verification outside timing window
    uint64_t checksum = 0;
    size_t varied_bytes = 0;
    const size_t total_bytes = size_t(tex_dim) * tex_dim * 4;
    if (timeouts == 0) {
        const UINT pitch = (tex_dim * 4 + 255u) & ~255u;
        D3D12_HEAP_PROPERTIES rhp{};
        rhp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC rbd{};
        rbd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rbd.Width = uint64_t(pitch) * tex_dim;
        rbd.Height = rbd.DepthOrArraySize = rbd.MipLevels = rbd.SampleDesc.Count = 1;
        rbd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> rb;
        hr_check(dev->CreateCommittedResource(&rhp, D3D12_HEAP_FLAG_NONE, &rbd, D3D12_RESOURCE_STATE_COPY_DEST,
                                              nullptr, IID_PPV_ARGS(&rb)), "chk rb");
        ComPtr<ID3D12CommandAllocator> cal;
        ComPtr<ID3D12GraphicsCommandList> ccl;
        hr_check(dev->CreateCommandAllocator(qtype, IID_PPV_ARGS(&cal)), "chk al");
        hr_check(dev->CreateCommandList(0, qtype, cal.Get(), nullptr, IID_PPV_ARGS(&ccl)), "chk cl");
        if (init_st != D3D12_RESOURCE_STATE_COPY_SOURCE) {
            D3D12_RESOURCE_BARRIER b{};
            b.Transition = {target_tex.Get(), 0, init_st, D3D12_RESOURCE_STATE_COPY_SOURCE};
            ccl->ResourceBarrier(1, &b);
        }
        D3D12_TEXTURE_COPY_LOCATION sl{}, dl{};
        sl.pResource = target_tex.Get();
        dl.pResource = rb.Get();
        dl.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dl.PlacedFootprint = {0, {DXGI_FORMAT_R8G8B8A8_UNORM, tex_dim, tex_dim, 1, pitch}};
        ccl->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);
        hr_check(ccl->Close(), "chk close");
        ID3D12CommandList* ll[] = {ccl.Get()};
        queue->ExecuteCommandLists(1, ll);
        HANDLE cev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        queue->Signal(fence.Get(), next_fence);
        fence->SetEventOnCompletion(next_fence, cev);
        WaitForSingleObject(cev, 2000);
        CloseHandle(cev);
        BYTE* m = nullptr;
        hr_check(rb->Map(0, nullptr, reinterpret_cast<void**>(&m)), "chk map");
        std::vector<uint8_t> packed(total_bytes);
        for (UINT y = 0; y < tex_dim; ++y) {
            std::memcpy(packed.data() + size_t(y) * tex_dim * 4, m + size_t(y) * pitch, size_t(tex_dim) * 4);
        }
        rb->Unmap(0, nullptr);
        checksum = fnv1a_varied(packed.data(), packed.size(), varied_bytes);
    }
    const bool checksum_verified = (varied_bytes >= total_bytes / 2);
    double clock_drift_ms = 0.0;
    if (have_first_cal && last_cal_cpu > first_cal_cpu) {
        const double dqpc_ms = double(last_cal_cpu - first_cal_cpu) * 1000.0 / double(hz);
        const double dgpu_ms = double(last_cal_gpu - first_cal_gpu) * 1000.0 / double(gpu_hz);
        clock_drift_ms = dgpu_ms - dqpc_ms;
    }

    const double wall_ms = double(t_end - t_start) * 1000.0 / double(hz);
    double gpu_sum_ms = 0.0;
    for (double x : gpu_batch_ms) gpu_sum_ms += x;
    return {
        {"api", "dx12"},
        {"pid", static_cast<uint64_t>(GetCurrentProcessId())},
        {"window",cfg.window}, {"rate",cfg.rate}, {"cooperative", cfg.cooperative}, {"lists_per_batch", per_batch},
        {"mode", cfg.mode},
        {"workload", cfg.workload},
        {"requested_priority", cfg.priority},
        {"requested_priority_raw", req_prio},
        {"actual_priority_raw", act_prio},
        {"priority_supported", bool(SUCCEEDED(pchk_hr) && pchk.PriorityForTypeIsSupported)},
        {"priority_denied", false},
        {"chunks", cfg.chunks},
        {"units_per_batch", kWorkUnitsPerBatch},
        {"depth", cfg.depth},
        {"target_duty_pct", cfg.duty},
        {"achieved_duty_pct", wall_ms > 0 ? (gpu_sum_ms * 100.0 / wall_ms) : 0.0},
        {"batches", batches},
        {"batches_per_s", double(batches) * 1000.0 / wall_ms},
        {"chunks_per_s", double(batches * cfg.chunks) * 1000.0 / wall_ms},
        {"timeouts", timeouts},
        {"timestamp_valid_bits", have_gpu_ts ? 64 : 0},
        {"clock_drift_ms", clock_drift_ms},
        {"wall_ms", wall_ms},
        {"start_qpc", t_start},
        {"end_qpc", t_end},
        {"hz", hz},
        {"realized_gpu_ms", stats_json(gpu_batch_ms)},
        {"checksum", checksum},
        {"checksum_varied_bytes", varied_bytes},
        {"checksum_total_bytes", total_bytes},
        {"checksum_verified", checksum_verified},
    };
}

#ifdef HEXEN_HAS_VULKAN
#include "producer_spv.hpp"
#ifdef HEXEN_HAS_LPAC_SHADERS
#include "lpac_matched_cs_spv.hpp"
#include "lpac_bw_cs_spv.hpp"
#include "lpac_gfx_vert_spv.hpp"
#include "lpac_gfx_frag_spv.hpp"
#endif

Json run_vk(const Config& cfg) {
    const bool is_dozen = (cfg.mode == "vk-dozen-async");
    if (is_dozen && !cfg.allow_dozen_diag) {
        throw std::runtime_error("vk-dozen-async requires --allow-dozen-diagnostic");
    }
    const bool async_q = (cfg.mode == "vk-async" || is_dozen);
    const bool op_default = (cfg.workload == "default");
    const bool op_cs = (cfg.workload == "matched_cs");
    const bool op_bw = (cfg.workload == "bandwidth");
    const bool op_copy = (cfg.workload == "copy");
    const bool op_gfx = (cfg.workload == "gfx_draw");
    if (op_gfx && async_q) throw std::runtime_error("gfx_draw requires graphics queue (vk-gfx)");
#ifndef HEXEN_HAS_LPAC_SHADERS
    if (op_cs || op_bw || op_gfx) {
        throw std::runtime_error("preempt_producer built without HEXEN_HAS_LPAC_SHADERS for workload " + cfg.workload);
    }
#endif
    const hexen::vk_audit::PriorityRequest preq = hexen::vk_audit::parse_global_priority(cfg.priority);

    std::vector<std::function<void()>> undo;
    struct Guard {
        std::vector<std::function<void()>>& u;
        ~Guard() { while (!u.empty()) { u.back()(); u.pop_back(); } }
    } guard{undo};

    auto dll = LoadLibraryExW(L"vulkan-1.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!dll) throw std::runtime_error("vulkan-1.dll unavailable");
    auto get = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(dll, "vkGetInstanceProcAddr"));
    if (!get) throw std::runtime_error("Missing vkGetInstanceProcAddr");
#define VCHECK(call) do { VkResult r_ = (call); if (r_ != VK_SUCCESS) throw std::runtime_error(std::string(#call) + " " + std::to_string(int(r_))); } while (0)
#define VFUNC(fn) auto fn = reinterpret_cast<PFN_##fn>(get(instance, #fn)); if (!fn) throw std::runtime_error(#fn)

    VkInstance instance{};
    auto vkEnumVer = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(get(nullptr, "vkEnumerateInstanceVersion"));
    uint32_t loader = VK_API_VERSION_1_2;
    if (vkEnumVer) vkEnumVer(&loader);
    auto vkCreateInstance = reinterpret_cast<PFN_vkCreateInstance>(get(nullptr, "vkCreateInstance"));
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.apiVersion = std::min(loader, uint32_t(VK_API_VERSION_1_4));
    VkInstanceCreateInfo ic{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ic.pApplicationInfo = &app;
    VCHECK(vkCreateInstance(&ic, nullptr, &instance));
    VFUNC(vkDestroyInstance);
    undo.push_back([=] { vkDestroyInstance(instance, nullptr); FreeLibrary(dll); });

    ComPtr<IDXGIFactory1> fac;
    ComPtr<IDXGIAdapter1> ad;
    DXGI_ADAPTER_DESC1 dxd{};
    hr_check(CreateDXGIFactory1(IID_PPV_ARGS(&fac)), "dxgi");
    hr_check(fac->EnumAdapters1(0, &ad), "enum ad");
    hr_check(ad->GetDesc1(&dxd), "ad desc");

    const hexen::vk_audit::SelectedDevice sel_dev = is_dozen
        ? hexen::vk_audit::select_dozen_diagnostic_device(instance, get, reinterpret_cast<const uint8_t*>(&dxd.AdapterLuid))
        : hexen::vk_audit::select_native_qualcomm_device(instance, get, reinterpret_cast<const uint8_t*>(&dxd.AdapterLuid));
    const VkPhysicalDevice pd = sel_dev.pd;
    const double ts_period_ns = sel_dev.timestamp_period_ns;
    const hexen::vk_audit::FamilySelection fam_sel =
        hexen::vk_audit::enumerate_and_select_family(instance, get, pd, sel_dev.api_version, async_q);
    const uint32_t family = fam_sel.selected_family;

    VFUNC(vkEnumerateDeviceExtensionProperties);
    VFUNC(vkGetPhysicalDeviceMemoryProperties);
    VFUNC(vkCreateDevice);

    uint32_t ext_n = 0;
    VCHECK(vkEnumerateDeviceExtensionProperties(pd, nullptr, &ext_n, nullptr));
    std::vector<VkExtensionProperties> exts(ext_n);
    VCHECK(vkEnumerateDeviceExtensionProperties(pd, nullptr, &ext_n, exts.data()));
    auto has_ext = [&](const char* k) {
        return std::any_of(exts.begin(), exts.end(), [&](const auto& e) { return std::strcmp(e.extensionName, k) == 0; });
    };

    std::vector<const char*> dev_exts;
    hexen::vk_audit::PriorityChainState pcs{preq};
    pcs.append_device_extensions(sel_dev.api_version, fam_sel, dev_exts);
    const bool cal_khr = has_ext("VK_KHR_calibrated_timestamps");
    const bool cal_ext = !cal_khr && has_ext("VK_EXT_calibrated_timestamps");
    if (cal_khr) dev_exts.push_back("VK_KHR_calibrated_timestamps");
    else if (cal_ext) dev_exts.push_back("VK_EXT_calibrated_timestamps");
    pcs.prepare_queue(fam_sel, 1);

    if (preq.explicit_global && pcs.priority_route == "unavailable") {
        Json audit = pcs.build_audit_json(sel_dev, fam_sel, async_q, 0, VK_ERROR_EXTENSION_NOT_PRESENT);
        return {
            {"api", "vulkan"}, {"pid", static_cast<uint64_t>(GetCurrentProcessId())},
            {"mode", cfg.mode}, {"workload", cfg.workload}, {"family", family},
            {"requested_priority", cfg.priority}, {"priority_denied", true},
            {"vk_audit", audit}, {"batches", 0}, {"timeouts", 0},
            {"checksum", 0}, {"checksum_verified", false},
        };
    }

    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &pcs.qci;
    dci.enabledExtensionCount = uint32_t(dev_exts.size());
    dci.ppEnabledExtensionNames = dev_exts.data();
    VkDevice device{};
    VkResult cr_res = vkCreateDevice(pd, &dci, nullptr, &device);
    Json audit = pcs.build_audit_json(sel_dev, fam_sel, async_q, 0, cr_res);
    if (cr_res != VK_SUCCESS) {
        return {
            {"api", "vulkan"}, {"pid", static_cast<uint64_t>(GetCurrentProcessId())},
            {"mode", cfg.mode}, {"workload", cfg.workload}, {"family", family},
            {"requested_priority", cfg.priority}, {"priority_denied", true},
            {"vk_audit", audit}, {"batches", 0}, {"timeouts", 0},
            {"checksum", 0}, {"checksum_verified", false},
        };
    }

    VFUNC(vkGetDeviceProcAddr);
    auto vkDestroyDevice = reinterpret_cast<PFN_vkDestroyDevice>(vkGetDeviceProcAddr(device, "vkDestroyDevice"));
    auto vkDeviceWaitIdle = reinterpret_cast<PFN_vkDeviceWaitIdle>(vkGetDeviceProcAddr(device, "vkDeviceWaitIdle"));
    undo.push_back([=] { vkDeviceWaitIdle(device); vkDestroyDevice(device, nullptr); });

#define VKDFN(fn) auto fn = reinterpret_cast<PFN_##fn>(vkGetDeviceProcAddr(device, #fn)); if (!fn) throw std::runtime_error(#fn)
    VKDFN(vkGetDeviceQueue); VKDFN(vkCreateImage); VKDFN(vkDestroyImage);
    VKDFN(vkGetImageMemoryRequirements); VKDFN(vkAllocateMemory); VKDFN(vkFreeMemory); VKDFN(vkBindImageMemory);
    VKDFN(vkCreateBuffer); VKDFN(vkDestroyBuffer); VKDFN(vkGetBufferMemoryRequirements); VKDFN(vkBindBufferMemory);
    VKDFN(vkMapMemory); VKDFN(vkUnmapMemory);
    VKDFN(vkCreateImageView); VKDFN(vkDestroyImageView);
    VKDFN(vkCreateShaderModule); VKDFN(vkDestroyShaderModule);
    VKDFN(vkCreateDescriptorSetLayout); VKDFN(vkDestroyDescriptorSetLayout);
    VKDFN(vkCreatePipelineLayout); VKDFN(vkDestroyPipelineLayout);
    VKDFN(vkCreateComputePipelines); VKDFN(vkCreateGraphicsPipelines); VKDFN(vkDestroyPipeline);
    VKDFN(vkCreateRenderPass); VKDFN(vkDestroyRenderPass);
    VKDFN(vkCreateFramebuffer); VKDFN(vkDestroyFramebuffer);
    VKDFN(vkCreateDescriptorPool); VKDFN(vkDestroyDescriptorPool);
    VKDFN(vkAllocateDescriptorSets); VKDFN(vkUpdateDescriptorSets);
    VKDFN(vkCreateCommandPool); VKDFN(vkDestroyCommandPool);
    VKDFN(vkAllocateCommandBuffers); VKDFN(vkBeginCommandBuffer); VKDFN(vkEndCommandBuffer);
    VKDFN(vkCmdPipelineBarrier); VKDFN(vkCmdBindPipeline); VKDFN(vkCmdBindDescriptorSets);
    VKDFN(vkCmdPushConstants); VKDFN(vkCmdDispatch); VKDFN(vkCmdCopyImage);
    VKDFN(vkCmdCopyBufferToImage); VKDFN(vkCmdCopyImageToBuffer);
    VKDFN(vkCmdBeginRenderPass); VKDFN(vkCmdEndRenderPass); VKDFN(vkCmdDraw);
    VKDFN(vkCreateQueryPool); VKDFN(vkDestroyQueryPool); VKDFN(vkCmdResetQueryPool);
    VKDFN(vkCmdWriteTimestamp); VKDFN(vkGetQueryPoolResults);
    VKDFN(vkCreateFence); VKDFN(vkDestroyFence); VKDFN(vkWaitForFences); VKDFN(vkResetFences);
    VKDFN(vkQueueSubmit);

    auto vkGetCalTsKhr = cal_khr ? reinterpret_cast<PFN_vkGetCalibratedTimestampsKHR>(vkGetDeviceProcAddr(device, "vkGetCalibratedTimestampsKHR")) : nullptr;
    auto vkGetCalTsExt = cal_ext ? reinterpret_cast<PFN_vkGetCalibratedTimestampsEXT>(vkGetDeviceProcAddr(device, "vkGetCalibratedTimestampsEXT")) : nullptr;

    VkQueue queue{};
    vkGetDeviceQueue(device, family, 0, &queue);

    VkPhysicalDeviceMemoryProperties mp{};
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    auto alloc_mem = [&](VkMemoryRequirements r, VkMemoryPropertyFlags pf) {
        for (uint32_t i = 0; i < mp.memoryTypeCount; ++i)
            if ((r.memoryTypeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & pf) == pf) {
                VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, r.size, i};
                VkDeviceMemory mem{};
                VCHECK(vkAllocateMemory(device, &mai, nullptr, &mem));
                undo.push_back([=] { vkFreeMemory(device, mem, nullptr); });
                return mem;
            }
        throw std::runtime_error("Memory type missing");
    };
    auto create_img = [&](uint32_t w, VkImageUsageFlags usage, VkImageView* out_view) {
        VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ii.imageType = VK_IMAGE_TYPE_2D;
        ii.format = VK_FORMAT_R8G8B8A8_UNORM;
        ii.extent = {w, w, 1};
        ii.mipLevels = 1;
        ii.arrayLayers = 1;
        ii.samples = VK_SAMPLE_COUNT_1_BIT;
        ii.usage = usage;
        VkImage im{};
        VCHECK(vkCreateImage(device, &ii, nullptr, &im));
        VkMemoryRequirements ireq{};
        vkGetImageMemoryRequirements(device, im, &ireq);
        auto imem = alloc_mem(ireq, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        undo.push_back([=] { vkDestroyImage(device, im, nullptr); });
        VCHECK(vkBindImageMemory(device, im, imem, 0));
        if (out_view) {
            VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            vi.image = im;
            vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
            vi.format = ii.format;
            vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            VCHECK(vkCreateImageView(device, &vi, nullptr, out_view));
            VkImageView v = *out_view;
            undo.push_back([=] { vkDestroyImageView(device, v, nullptr); });
        }
        return im;
    };
    auto create_buf = [&](VkDeviceSize sz, VkBufferUsageFlags usage, VkMemoryPropertyFlags pf, VkDeviceMemory* out_mem) {
        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = sz;
        bci.usage = usage;
        VkBuffer buf{};
        VCHECK(vkCreateBuffer(device, &bci, nullptr, &buf));
        VkMemoryRequirements mr{};
        vkGetBufferMemoryRequirements(device, buf, &mr);
        VkDeviceMemory mem = alloc_mem(mr, pf);
        VCHECK(vkBindBufferMemory(device, buf, mem, 0));
        undo.push_back([=] { vkDestroyBuffer(device, buf, nullptr); });
        if (out_mem) *out_mem = mem;
        return buf;
    };

    const uint32_t img_dim = (op_default || op_bw || op_copy) ? 2048u : 1024u;
    const uint32_t read_dim = (op_bw || op_copy) ? 2048u : 1024u;
    VkImageUsageFlags dst_usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    if (op_copy) dst_usage |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    else if (op_gfx) dst_usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    else dst_usage |= VK_IMAGE_USAGE_STORAGE_BIT;

    VkImageView dst_iv = VK_NULL_HANDLE, src_iv = VK_NULL_HANDLE;
    VkImage dst_img = create_img(img_dim, dst_usage, op_copy ? nullptr : &dst_iv);
    VkImage src_img = VK_NULL_HANDLE;
    if (op_bw || op_copy) {
        src_img = create_img(2048u, VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                             (op_bw ? VK_IMAGE_USAGE_STORAGE_BIT : 0u), op_bw ? &src_iv : nullptr);
    }

    VkCommandPoolCreateInfo cp_i{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, 0, family};
    VkCommandPool cpool{};
    VCHECK(vkCreateCommandPool(device, &cp_i, nullptr, &cpool));
    undo.push_back([=] { vkDestroyCommandPool(device, cpool, nullptr); });

    // Initialize image layouts & deterministic source pattern before entering recording/timing
    {
        VkBuffer up_buf = VK_NULL_HANDLE;
        VkDeviceMemory up_mem = VK_NULL_HANDLE;
        if (op_bw || op_copy) {
            const size_t up_bytes = 2048ULL * 2048ULL * 4ULL;
            up_buf = create_buf(up_bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &up_mem);
            void* mapped = nullptr;
            VCHECK(vkMapMemory(device, up_mem, 0, up_bytes, 0, &mapped));
            uint8_t* p = static_cast<uint8_t*>(mapped);
            for (UINT y = 0; y < 2048; ++y)
                for (UINT x = 0; x < 2048; ++x) {
                    size_t o = (size_t(y) * 2048 + x) * 4;
                    p[o + 0] = uint8_t((x ^ y) & 255);
                    p[o + 1] = uint8_t((x + 3 * y) & 255);
                    p[o + 2] = uint8_t(0x5A);
                    p[o + 3] = 255;
                }
            vkUnmapMemory(device, up_mem);
        }
        VkCommandBuffer icb{};
        VkCommandBufferAllocateInfo iai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, cpool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
        VCHECK(vkAllocateCommandBuffers(device, &iai, &icb));
        VkCommandBufferBeginInfo ibi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        VCHECK(vkBeginCommandBuffer(icb, &ibi));
        auto trans_img = [&](VkImage im, VkImageLayout old_l, VkImageLayout new_l,
                             VkAccessFlags src_a, VkAccessFlags dst_a,
                             VkPipelineStageFlags src_s, VkPipelineStageFlags dst_s) {
            VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = im;
            b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            b.oldLayout = old_l;
            b.newLayout = new_l;
            b.srcAccessMask = src_a;
            b.dstAccessMask = dst_a;
            vkCmdPipelineBarrier(icb, src_s, dst_s, 0, 0, nullptr, 0, nullptr, 1, &b);
        };
        if (op_bw || op_copy) {
            trans_img(src_img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                      0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
            VkBufferImageCopy region{};
            region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.imageExtent = {2048, 2048, 1};
            vkCmdCopyBufferToImage(icb, up_buf, src_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
            trans_img(src_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                      op_bw ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                      VK_ACCESS_TRANSFER_WRITE_BIT,
                      op_bw ? VK_ACCESS_SHADER_READ_BIT : VK_ACCESS_TRANSFER_READ_BIT,
                      VK_PIPELINE_STAGE_TRANSFER_BIT,
                      op_bw ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT : VK_PIPELINE_STAGE_TRANSFER_BIT);
        }
        trans_img(dst_img, VK_IMAGE_LAYOUT_UNDEFINED,
                  op_copy ? VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL
                          : (op_gfx ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL),
                  0,
                  op_copy ? VK_ACCESS_TRANSFER_WRITE_BIT
                          : (op_gfx ? VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT : VK_ACCESS_SHADER_WRITE_BIT),
                  VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                  op_copy ? VK_PIPELINE_STAGE_TRANSFER_BIT
                          : (op_gfx ? VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT : VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT));
        VCHECK(vkEndCommandBuffer(icb));
        VkFence inf{};
        VkFenceCreateInfo ifci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        VCHECK(vkCreateFence(device, &ifci, nullptr, &inf));
        VkSubmitInfo isi{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        isi.commandBufferCount = 1;
        isi.pCommandBuffers = &icb;
        VCHECK(vkQueueSubmit(queue, 1, &isi, inf));
        VCHECK(vkWaitForFences(device, 1, &inf, VK_TRUE, 4000000000ULL));
        vkDestroyFence(device, inf, nullptr);
    }

    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    VkPipelineLayout pl = VK_NULL_HANDLE;
    VkPipeline pipe = VK_NULL_HANDLE;
    VkRenderPass rp = VK_NULL_HANDLE;
    VkFramebuffer fb = VK_NULL_HANDLE;
    VkDescriptorPool dp = VK_NULL_HANDLE;
    VkDescriptorSet ds = VK_NULL_HANDLE;

    auto mk_sm = [&](const uint32_t* words, size_t byte_sz) {
        VkShaderModuleCreateInfo smi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, byte_sz, words};
        VkShaderModule sm{};
        VCHECK(vkCreateShaderModule(device, &smi, nullptr, &sm));
        undo.push_back([=] { vkDestroyShaderModule(device, sm, nullptr); });
        return sm;
    };

    if (op_gfx) {
#ifdef HEXEN_HAS_LPAC_SHADERS
        VkAttachmentDescription att{};
        att.format = VK_FORMAT_R8G8B8A8_UNORM;
        att.samples = VK_SAMPLE_COUNT_1_BIT;
        att.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        att.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        att.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        VkSubpassDescription sub{};
        sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        sub.colorAttachmentCount = 1;
        sub.pColorAttachments = &ref;
        VkRenderPassCreateInfo rpi{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, nullptr, 0, 1, &att, 1, &sub};
        VCHECK(vkCreateRenderPass(device, &rpi, nullptr, &rp));
        undo.push_back([=] { vkDestroyRenderPass(device, rp, nullptr); });
        VkFramebufferCreateInfo fbi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, nullptr, 0, rp, 1, &dst_iv, 1024, 1024, 1};
        VCHECK(vkCreateFramebuffer(device, &fbi, nullptr, &fb));
        undo.push_back([=] { vkDestroyFramebuffer(device, fb, nullptr); });

        VkPushConstantRange pcr{VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16};
        VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 0, nullptr, 1, &pcr};
        VCHECK(vkCreatePipelineLayout(device, &pli, nullptr, &pl));
        undo.push_back([=] { vkDestroyPipelineLayout(device, pl, nullptr); });

        VkShaderModule vs = mk_sm(kLpacGfxVertSpv, sizeof(kLpacGfxVertSpv));
        VkShaderModule fs = mk_sm(kLpacGfxFragSpv, sizeof(kLpacGfxFragSpv));
        VkPipelineShaderStageCreateInfo stg[2] = {
            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vs, "main"},
            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs, "main"},
        };
        VkPipelineVertexInputStateCreateInfo vis{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo ias{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        ias.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        VkViewport vp{0.0f, 0.0f, 1024.0f, 1024.0f, 0.0f, 1.0f};
        VkRect2D sc{{0, 0}, {1024, 1024}};
        VkPipelineViewportStateCreateInfo vps{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, nullptr, 0, 1, &vp, 1, &sc};
        VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        rs.polygonMode = VK_POLYGON_MODE_FILL;
        rs.cullMode = VK_CULL_MODE_NONE;
        rs.lineWidth = 1.0f;
        VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineColorBlendAttachmentState cba{};
        cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
        VkPipelineColorBlendStateCreateInfo cbs_i{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        cbs_i.attachmentCount = 1;
        cbs_i.pAttachments = &cba;
        VkGraphicsPipelineCreateInfo gpi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        gpi.stageCount = 2; gpi.pStages = stg;
        gpi.pVertexInputState = &vis; gpi.pInputAssemblyState = &ias;
        gpi.pViewportState = &vps; gpi.pRasterizationState = &rs;
        gpi.pMultisampleState = &ms; gpi.pColorBlendState = &cbs_i;
        gpi.layout = pl; gpi.renderPass = rp;
        VCHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &gpi, nullptr, &pipe));
        undo.push_back([=] { vkDestroyPipeline(device, pipe, nullptr); });
#endif
    } else if (!op_copy) {
        std::vector<VkDescriptorSetLayoutBinding> binds;
        binds.push_back({0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT});
        if (op_bw) binds.push_back({1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT});
        VkDescriptorSetLayoutCreateInfo dsl_i{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, uint32_t(binds.size()), binds.data()};
        VCHECK(vkCreateDescriptorSetLayout(device, &dsl_i, nullptr, &dsl));
        undo.push_back([=] { vkDestroyDescriptorSetLayout(device, dsl, nullptr); });

        VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0, 16};
        VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &dsl, op_default ? 0u : 1u, op_default ? nullptr : &pcr};
        VCHECK(vkCreatePipelineLayout(device, &pli, nullptr, &pl));
        undo.push_back([=] { vkDestroyPipelineLayout(device, pl, nullptr); });

        VkShaderModule sm = VK_NULL_HANDLE;
        if (op_default) sm = mk_sm(kernel, sizeof(kernel));
#ifdef HEXEN_HAS_LPAC_SHADERS
        else if (op_cs) sm = mk_sm(kLpacMatchedCsSpv, sizeof(kLpacMatchedCsSpv));
        else if (op_bw) sm = mk_sm(kLpacBwCsSpv, sizeof(kLpacBwCsSpv));
#endif
        VkComputePipelineCreateInfo cpi{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        cpi.layout = pl;
        cpi.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, sm, "main"};
        VCHECK(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &cpi, nullptr, &pipe));
        undo.push_back([=] { vkDestroyPipeline(device, pipe, nullptr); });

        VkDescriptorPoolSize dps{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, op_bw ? 2u : 1u};
        VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, 1, 1, &dps};
        VCHECK(vkCreateDescriptorPool(device, &dpi, nullptr, &dp));
        undo.push_back([=] { vkDestroyDescriptorPool(device, dp, nullptr); });

        VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, dp, 1, &dsl};
        VCHECK(vkAllocateDescriptorSets(device, &dsai, &ds));
        VkDescriptorImageInfo di0{VK_NULL_HANDLE, op_bw ? src_iv : dst_iv, VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo di1{VK_NULL_HANDLE, dst_iv, VK_IMAGE_LAYOUT_GENERAL};
        std::vector<VkWriteDescriptorSet> writes;
        writes.push_back({VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &di0});
        if (op_bw) writes.push_back({VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &di1});
        vkUpdateDescriptorSets(device, uint32_t(writes.size()), writes.data(), 0, nullptr);
    }

    VkQueryPoolCreateInfo qp_i{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    qp_i.queryType = VK_QUERY_TYPE_TIMESTAMP;
    qp_i.queryCount = cfg.depth * 2;
    VkQueryPool qpool{};
    VCHECK(vkCreateQueryPool(device, &qp_i, nullptr, &qpool));
    undo.push_back([=] { vkDestroyQueryPool(device, qpool, nullptr); });

    const UINT vk_total_units = op_default ? 4u : kWorkUnitsPerBatch;
    const UINT vk_chunks = std::min(cfg.chunks, vk_total_units);
    const UINT per_chunk = vk_total_units / vk_chunks;
    std::vector<VkCommandBuffer> cbs(vk_chunks + cfg.depth * 2);
    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, cpool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, uint32_t(cbs.size())};
    VCHECK(vkAllocateCommandBuffers(device, &cbai, cbs.data()));

    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    for (UINT c = 0; c < vk_chunks; ++c) {
        auto cmd = cbs[c];
        VCHECK(vkBeginCommandBuffer(cmd, &bi));
        for (UINT u = 0; u < per_chunk; ++u) {
            if (op_copy) {
                VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT};
                VkImageCopy icp{};
                icp.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                icp.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                icp.extent = {2048, 2048, 1};
                vkCmdCopyImage(cmd, src_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &icp);
                vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
            } else if (op_gfx) {
                VkRenderPassBeginInfo rpbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, nullptr, rp, fb, {{0, 0}, {1024, 1024}}};
                vkCmdBeginRenderPass(cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
                vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
                uint32_t pc[4] = {kLoopIters, 1u, 1024u, 1024u};
                vkCmdPushConstants(cmd, pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc), pc);
                vkCmdDraw(cmd, 3, 1, 0, 0);
                vkCmdEndRenderPass(cmd);
            } else {
                vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &ds, 0, nullptr);
                if (op_cs) {
                    uint32_t pc[4] = {kLoopIters, 1u, 1024u, 1024u};
                    vkCmdPushConstants(cmd, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), pc);
                } else if (op_bw) {
                    uint32_t pc[4] = {2048u, 2048u, 1u, 0u};
                    vkCmdPushConstants(cmd, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), pc);
                }
                const uint32_t gx = op_bw ? 256u : 128u;
                vkCmdDispatch(cmd, gx, gx, 1);
                VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_WRITE_BIT};
                vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
            }
        }
        VCHECK(vkEndCommandBuffer(cmd));
    }
    for (UINT s = 0; s < cfg.depth; ++s) {
        auto bcmd = cbs[vk_chunks + 2 * s];
        VCHECK(vkBeginCommandBuffer(bcmd, &bi));
        vkCmdResetQueryPool(bcmd, qpool, 2 * s, 2);
        vkCmdWriteTimestamp(bcmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, qpool, 2 * s);
        VCHECK(vkEndCommandBuffer(bcmd));

        auto ecmd = cbs[vk_chunks + 2 * s + 1];
        VCHECK(vkBeginCommandBuffer(ecmd, &bi));
        vkCmdWriteTimestamp(ecmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qpool, 2 * s + 1);
        VCHECK(vkEndCommandBuffer(ecmd));
    }

    struct VkSlotMeta {
        bool busy = false;
        UINT64 seq = 0;
        int64_t submit_qpc = 0;
        int64_t submit_after_qpc = 0;
        UINT64 cal_dev = 0;
        UINT64 cal_qpc = 0;
    };
    std::vector<VkFence> fences(cfg.depth);
    std::vector<VkSlotMeta> slots(cfg.depth);
    for (UINT s = 0; s < cfg.depth; ++s) {
        VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        VCHECK(vkCreateFence(device, &fci, nullptr, &fences[s]));
        undo.push_back([=] { vkDestroyFence(device, fences[s], nullptr); });
    }

    std::vector<double> gpu_batch_ms, max_devs_ms;
    std::vector<TraceRow> trace_rows;
    HighResSpacer spacer;
    const uint32_t ts_bits = fam_sel.timestamp_valid_bits;
    int timeouts = 0;
    bool device_lost = false;
    bool record_trace = false;
    bool have_first_cal = false;
    uint64_t first_cal_dev = 0, first_cal_qpc = 0, last_cal_dev = 0, last_cal_qpc = 0;

    auto wait_vk = [&](UINT s) {
        if (!slots[s].busy) return;
        VkResult wr = vkWaitForFences(device, 1, &fences[s], VK_TRUE, 2000000000ULL);
        const int64_t t_wake = qpc_now();
        if (wr == VK_TIMEOUT) {
            ++timeouts;
            slots[s].busy = false;
            return;
        }
        if (wr == VK_ERROR_DEVICE_LOST) {
            device_lost = true;
            slots[s].busy = false;
            return;
        }
        VCHECK(wr);
        VCHECK(vkResetFences(device, 1, &fences[s]));
        uint64_t ts[2]{};
        if (ts_bits > 0 &&
            vkGetQueryPoolResults(device, qpool, 2 * s, 2, sizeof(ts), ts, sizeof(uint64_t),
                                  VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS) {
            const double ms = std::max(0.0, signed_ts_delta(ts[1], ts[0], ts_bits) * ts_period_ns / 1e6);
            gpu_batch_ms.push_back(ms);
            if (record_trace) {
                trace_rows.push_back({slots[s].seq, slots[s].submit_qpc, slots[s].submit_after_qpc, t_wake,
                                      ts[0], ts[1], ms, slots[s].cal_dev, slots[s].cal_qpc, vk_chunks, vk_total_units});
            }
        }
        slots[s].busy = false;
    };
    auto issue_vk = [&](UINT s, UINT64 seq_num) {
        uint64_t cdev = 0, cqpc = 0;
        if (record_trace && (vkGetCalTsKhr || vkGetCalTsExt)) {
            VkCalibratedTimestampInfoKHR infos[2] = {
                {VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR, nullptr, VK_TIME_DOMAIN_DEVICE_KHR},
                {VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR, nullptr, VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR},
            };
            uint64_t ts[2]{}, mdev = 0;
            VkResult cr = vkGetCalTsKhr ? vkGetCalTsKhr(device, 2, infos, ts, &mdev)
                                        : vkGetCalTsExt(device, 2, infos, ts, &mdev);
            if (cr == VK_SUCCESS) {
                cdev = ts[0]; cqpc = ts[1];
                max_devs_ms.push_back(double(mdev) / 1e6);
                if (!have_first_cal) { first_cal_dev = cdev; first_cal_qpc = cqpc; have_first_cal = true; }
                last_cal_dev = cdev; last_cal_qpc = cqpc;
            }
        }
        slots[s].seq = seq_num;
        slots[s].cal_dev = cdev;
        slots[s].cal_qpc = cqpc;
        slots[s].submit_qpc = qpc_now();
        VkSubmitInfo bsi{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        bsi.commandBufferCount = 1;
        bsi.pCommandBuffers = &cbs[vk_chunks + 2 * s];
        VCHECK(vkQueueSubmit(queue, 1, &bsi, VK_NULL_HANDLE));
        for (UINT c = 0; c < vk_chunks; ++c) {
            VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
            si.commandBufferCount = 1;
            si.pCommandBuffers = &cbs[c];
            VCHECK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE));
        }
        VkSubmitInfo esi{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        esi.commandBufferCount = 1;
        esi.pCommandBuffers = &cbs[vk_chunks + 2 * s + 1];
        VCHECK(vkQueueSubmit(queue, 1, &esi, fences[s]));
        slots[s].submit_after_qpc = qpc_now();
        slots[s].busy = true;
    };

    for (UINT w = 0; w < 2; ++w) {
        UINT s = w % cfg.depth;
        wait_vk(s);
        issue_vk(s, 0);
    }
    for (UINT s = 0; s < cfg.depth; ++s) wait_vk(s);
    gpu_batch_ms.clear();
    max_devs_ms.clear();
    record_trace = true;

    const int64_t hz = qpc_hz();
    const int64_t t_start = qpc_now();
    signal_ready(cfg, t_start, hz);

    UINT64 batches = 0;
    const int64_t dur_ticks = int64_t(cfg.seconds * double(hz));
    while (qpc_now() - t_start < dur_ticks && timeouts < 3 && !device_lost) {
        UINT s = UINT(batches % cfg.depth);
        wait_vk(s);
        if (device_lost || timeouts >= 3) break;
        const int64_t b0 = qpc_now();
        issue_vk(s, batches + 1);
        ++batches;
        if (cfg.duty < 99.5 && !gpu_batch_ms.empty()) {
            wait_vk(s);
            const double elapsed_ms = double(qpc_now() - b0) * 1000.0 / double(hz);
            const double target_period = gpu_batch_ms.back() / (cfg.duty / 100.0);
            if (target_period > elapsed_ms) spacer.sleep_ms(target_period - elapsed_ms);
        }
    }
    for (UINT s = 0; s < cfg.depth; ++s) wait_vk(s);
    const int64_t t_end = qpc_now();
    write_trace_csv(cfg.trace_csv, trace_rows);

    uint64_t checksum = 0;
    size_t varied_bytes = 0;
    const size_t read_bytes = size_t(read_dim) * read_dim * 4;
    if (timeouts == 0 && !device_lost) {
        VkDeviceMemory rb_mem = VK_NULL_HANDLE;
        VkBuffer rb_buf = create_buf(read_bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &rb_mem);
        VkCommandBuffer rcb{};
        VkCommandBufferAllocateInfo rai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, cpool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
        VCHECK(vkAllocateCommandBuffers(device, &rai, &rcb));
        VkCommandBufferBeginInfo rbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        VCHECK(vkBeginCommandBuffer(rcb, &rbi));
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = dst_img;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        b.oldLayout = op_copy ? VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL
                              : (op_gfx ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL);
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        b.srcAccessMask = op_copy ? VK_ACCESS_TRANSFER_WRITE_BIT
                                  : (op_gfx ? VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT : VK_ACCESS_SHADER_WRITE_BIT);
        b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        vkCmdPipelineBarrier(rcb,
                             op_copy ? VK_PIPELINE_STAGE_TRANSFER_BIT
                                     : (op_gfx ? VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT : VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT),
                             VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
        VkBufferImageCopy region{};
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageExtent = {read_dim, read_dim, 1};
        vkCmdCopyImageToBuffer(rcb, dst_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb_buf, 1, &region);
        VCHECK(vkEndCommandBuffer(rcb));
        VkFence rf{};
        VkFenceCreateInfo rfci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        VCHECK(vkCreateFence(device, &rfci, nullptr, &rf));
        VkSubmitInfo rsi{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        rsi.commandBufferCount = 1;
        rsi.pCommandBuffers = &rcb;
        VCHECK(vkQueueSubmit(queue, 1, &rsi, rf));
        VCHECK(vkWaitForFences(device, 1, &rf, VK_TRUE, 4000000000ULL));
        vkDestroyFence(device, rf, nullptr);
        void* mapped = nullptr;
        VCHECK(vkMapMemory(device, rb_mem, 0, read_bytes, 0, &mapped));
        checksum = fnv1a_varied(static_cast<const uint8_t*>(mapped), read_bytes, varied_bytes);
        vkUnmapMemory(device, rb_mem);
    }
    const bool checksum_verified = (varied_bytes >= read_bytes / 2);
    double clock_drift_ms = 0.0;
    if (have_first_cal && last_cal_qpc > first_cal_qpc && ts_bits > 0) {
        const double dqpc_ms = double(last_cal_qpc - first_cal_qpc) * 1000.0 / double(hz);
        const double ddev_ms = signed_ts_delta(last_cal_dev, first_cal_dev, ts_bits) * ts_period_ns / 1e6;
        clock_drift_ms = ddev_ms - dqpc_ms;
    }

    const double wall_ms = double(t_end - t_start) * 1000.0 / double(hz);
    double gpu_sum = 0.0;
    for (double x : gpu_batch_ms) gpu_sum += x;
    return {
        {"api", "vulkan"},
        {"diagnostic_dozen", is_dozen},
        {"installable", false},
        {"pid", static_cast<uint64_t>(GetCurrentProcessId())},
        {"mode", cfg.mode},
        {"workload", cfg.workload},
        {"family", family},
        {"requested_priority", cfg.priority},
        {"priority_denied", false},
        {"vk_audit", audit},
        {"chunks", vk_chunks},
        {"units_per_batch", vk_total_units},
        {"depth", cfg.depth},
        {"target_duty_pct", cfg.duty},
        {"achieved_duty_pct", wall_ms > 0 ? (gpu_sum * 100.0 / wall_ms) : 0.0},
        {"batches", batches},
        {"batches_per_s", double(batches) * 1000.0 / wall_ms},
        {"chunks_per_s", double(batches * vk_chunks) * 1000.0 / wall_ms},
        {"timeouts", timeouts},
        {"device_lost", device_lost},
        {"timestamp_valid_bits", ts_bits},
        {"calibration_max_deviation_ms", stats_json(max_devs_ms)},
        {"clock_drift_ms", clock_drift_ms},
        {"wall_ms", wall_ms},
        {"start_qpc", t_start},
        {"end_qpc", t_end},
        {"hz", hz},
        {"realized_gpu_ms", stats_json(gpu_batch_ms)},
        {"checksum", checksum},
        {"checksum_varied_bytes", varied_bytes},
        {"checksum_total_bytes", read_bytes},
        {"checksum_verified", checksum_verified},
    };
}
#endif

} // namespace

int main(int argc, char** argv) try {
    Config cfg;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--mode" && i + 1 < argc) cfg.mode = argv[++i];
        else if (a == "--priority" && i + 1 < argc) cfg.priority = argv[++i];
        else if (a == "--workload" && i + 1 < argc) cfg.workload = argv[++i];
        else if (a == "--trace-csv" && i + 1 < argc) cfg.trace_csv = argv[++i];
        else if (a == "--window" && i+1<argc) cfg.window=std::atoi(argv[++i]);
        else if (a == "--rate" && i+1<argc) cfg.rate=std::atoi(argv[++i]);
        else if (a == "--cooperative") cfg.cooperative=true;
        else if (a == "--allow-dozen-diagnostic") cfg.allow_dozen_diag = true;
        else if (a == "--chunks" && i + 1 < argc) cfg.chunks = std::max(1, std::atoi(argv[++i]));
        else if (a == "--depth" && i + 1 < argc) cfg.depth = std::clamp(std::atoi(argv[++i]), 1, 8);
        else if (a == "--duty" && i + 1 < argc) cfg.duty = std::clamp(std::atof(argv[++i]), 10.0, 100.0);
        else if (a == "--seconds" && i + 1 < argc) cfg.seconds = std::clamp(std::atof(argv[++i]), 0.5, 60.0);
        else if (a == "--ready-file" && i + 1 < argc) cfg.ready_file = argv[++i];
        else if (a == "--out" && i + 1 < argc) cfg.out_file = argv[++i];
        else throw std::runtime_error("Unknown arg: " + a);
    }
    if (!is_valid_workload(cfg.workload)) throw std::runtime_error("Invalid --workload: " + cfg.workload);
    if (cfg.window>8 || cfg.rate>240 || ((cfg.rate || cfg.window) && (!cfg.cooperative || cfg.duty!=100)))
        throw std::runtime_error("Invalid cooperative limits");
    if (cfg.cooperative && cfg.mode!="dx12-gfx") throw std::runtime_error("Cooperative mode requires graphics");
    if (kWorkUnitsPerBatch % cfg.chunks != 0 && (cfg.mode.find("dx12-") == 0 || cfg.workload != "default")) {
        throw std::runtime_error("--chunks must divide " + std::to_string(kWorkUnitsPerBatch));
    }

    Json out;
    if (cfg.mode.find("dx12-") == 0) out = run_dx12(cfg);
#ifdef HEXEN_HAS_VULKAN
    else if (cfg.mode == "vk-gfx" || cfg.mode == "vk-async" || cfg.mode == "vk-dozen-async") out = run_vk(cfg);
#endif
    else throw std::runtime_error("Unsupported mode: " + cfg.mode);

    const std::string dump = out.dump(2) + "\n";
    if (!cfg.out_file.empty()) {
        std::ofstream f(cfg.out_file, std::ios::binary | std::ios::trunc);
        f << dump;
    }
    std::cout << dump;
    std::cout.flush();
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << "\n";
    return 1;
}
