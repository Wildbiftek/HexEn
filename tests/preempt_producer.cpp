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

using Json = nlohmann::json;
using Microsoft::WRL::ComPtr;

namespace {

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
)";

struct Config {
    std::string mode = "dx12-gfx"; // dx12-gfx, dx12-compute, dx12-copy, vk-gfx, vk-async
    bool cooperative = false;
    UINT chunks = 4;               // Command-list submissions per batch
    UINT depth = 2;                // Max in-flight batches
    double duty = 100.0;           // 10..100 (% active GPU target via waitable timer pacing)
    double seconds = 4.5;
    std::string ready_file;
    std::string out_file;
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

    const D3D12_COMMAND_LIST_TYPE qtype = is_gfx ? D3D12_COMMAND_LIST_TYPE_DIRECT
                                                 : (is_cs ? D3D12_COMMAND_LIST_TYPE_COMPUTE
                                                          : D3D12_COMMAND_LIST_TYPE_COPY);

    ComPtr<ID3D12Device> dev;
    hr_check(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)), "D3D12CreateDevice");

    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = qtype;
    ComPtr<ID3D12CommandQueue> queue;
    hr_check(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)), "CreateCommandQueue");

    UINT64 gpu_hz = 0;
    hr_check(queue->GetTimestampFrequency(&gpu_hz), "GetTimestampFrequency");
    if (!gpu_hz) throw std::runtime_error("Zero GPU timestamp frequency");

    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso;
    ComPtr<ID3D12DescriptorHeap> rtv_heap, uav_heap;

    if (is_gfx || is_cs) {
        D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0};
        D3D12_ROOT_PARAMETER params[2]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants = {0, 0, 4};
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable = {1, &range};
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_ROOT_SIGNATURE_DESC rs{is_cs ? 2u : 1u, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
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

        if (is_gfx) {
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
            auto cs = compile("cs_main", "cs_5_0");
            D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
            pd.pRootSignature = root.Get();
            pd.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
            hr_check(dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso)), "CreateCsPSO");
        }
    }

    auto make_tex = [&](DXGI_FORMAT fmt, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES st) {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC td{};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = is_copy ? 2048 : kTexSize;
        td.Height = is_copy ? 2048 : kTexSize;
        td.DepthOrArraySize = td.MipLevels = td.SampleDesc.Count = 1;
        td.Format = fmt;
        td.Flags = flags;
        ComPtr<ID3D12Resource> t;
        hr_check(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, st, nullptr, IID_PPV_ARGS(&t)), "tex");
        return t;
    };

    const D3D12_RESOURCE_STATES init_st = is_gfx ? D3D12_RESOURCE_STATE_RENDER_TARGET
                                                 : (is_cs ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_COMMON);
    auto target_tex = make_tex(DXGI_FORMAT_R8G8B8A8_UNORM,
                               is_gfx ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET
                                      : (is_cs ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE),
                               init_st);
    ComPtr<ID3D12Resource> copy_src;
    if (is_copy) {
        copy_src = make_tex(DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON);
        // Initialize copy_src to known non-zero pattern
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
        hr_check(cl->Close(), "init close");
        ID3D12CommandList* ll[] = {cl.Get()};
        queue->ExecuteCommandLists(1, ll);
        ComPtr<ID3D12Fence> f;
        hr_check(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&f)), "init f");
        queue->Signal(f.Get(), 1);
        HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        f->SetEventOnCompletion(1, ev);
        WaitForSingleObject(ev, 2000);
        CloseHandle(ev);
    }

    D3D12_CPU_DESCRIPTOR_HANDLE rtv_h{};
    if (is_gfx) {
        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        hr_check(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtv_heap)), "rtv heap");
        rtv_h = rtv_heap->GetCPUDescriptorHandleForHeapStart();
        dev->CreateRenderTargetView(target_tex.Get(), nullptr, rtv_h);
    } else if (is_cs) {
        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
        hr_check(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&uav_heap)), "uav heap");
        D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
        ud.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        dev->CreateUnorderedAccessView(target_tex.Get(), nullptr, &ud, uav_heap->GetCPUDescriptorHandleForHeapStart());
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
        if (is_gfx) {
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
        } else if (is_cs) {
            cmd->SetComputeRootSignature(root.Get());
            ID3D12DescriptorHeap* heaps[] = {uav_heap.Get()};
            cmd->SetDescriptorHeaps(1, heaps);
            cmd->SetComputeRootDescriptorTable(1, uav_heap->GetGPUDescriptorHandleForHeapStart());
            UINT consts[4] = {kLoopIters, 1u, 0u, 0u};
            cmd->SetComputeRoot32BitConstants(0, 4, consts, 0);
            D3D12_RESOURCE_BARRIER uav_b{};
            uav_b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            uav_b.UAV.pResource = target_tex.Get();
            for (UINT u = 0; u < units_per_chunk; ++u) {
                cmd->Dispatch(kTexSize / 8, kTexSize / 8, 1);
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
    HighResSpacer spacer;
    double ema_gpu_ms = 8.0;

    auto wait_slot = [&](UINT s) {
        if (ring[s].fence_val == 0) return;
        if (fence->GetCompletedValue() < ring[s].fence_val) {
            hr_check(fence->SetEventOnCompletion(ring[s].fence_val, ev), "wait set");
            if (WaitForSingleObject(ev, 2000) != WAIT_OBJECT_0) throw std::runtime_error("Producer fence timeout");
        }
        if (have_gpu_ts && ts_ptr) {
            UINT64 t0 = ts_ptr[2 * s], t1 = ts_ptr[2 * s + 1];
            if (t1 >= t0) {
                double ms = double(t1 - t0) * 1000.0 / double(gpu_hz);
                gpu_batch_ms.push_back(ms);
                ema_gpu_ms = 0.8 * ema_gpu_ms + 0.2 * ms;
            }
        }
        ring[s].fence_val = 0;
    };

    auto issue_batch = [&](UINT s) {
        if (have_gpu_ts) {
            ID3D12CommandList* bl[] = {ring[s].cl_begin.Get()};
            queue->ExecuteCommandLists(1, bl);
        }
        if (cfg.cooperative) {
            ID3D12CommandList* lists[kWorkUnitsPerBatch];
            for (UINT c=0; c<per_batch; ++c) lists[c]=chunk_lists[s*per_batch+c].Get();
            if (!hexen::coop::submit_groups(queue.Get(),lists,per_batch,cfg.chunks))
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
    };

    // Warmup 3 batches so shader & clocks stabilize
    for (UINT w = 0; w < 3; ++w) {
        UINT s = w % cfg.depth;
        wait_slot(s);
        issue_batch(s);
    }
    for (UINT s = 0; s < cfg.depth; ++s) wait_slot(s);
    gpu_batch_ms.clear();

    const int64_t hz = qpc_hz();
    const int64_t t_start = qpc_now();
    signal_ready(cfg, t_start, hz);

    UINT64 batches = 0;
    const int64_t dur_ticks = int64_t(cfg.seconds * double(hz));
    while (qpc_now() - t_start < dur_ticks) {
        UINT s = UINT(batches % cfg.depth);
        wait_slot(s);
        const int64_t b0 = qpc_now();
        issue_batch(s);
        ++batches;
        if (cfg.duty < 99.5) {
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

    // Compute simple pixel checksum outside timing window
    uint64_t checksum = 0;
    {
        const UINT w = is_copy ? 2048 : kTexSize;
        const UINT pitch = (w * 4 + 255u) & ~255u;
        D3D12_HEAP_PROPERTIES rhp{};
        rhp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC rbd{};
        rbd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rbd.Width = uint64_t(pitch) * w;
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
        dl.PlacedFootprint = {0, {DXGI_FORMAT_R8G8B8A8_UNORM, w, w, 1, pitch}};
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
        for (UINT y = 0; y < w; y += 16)
            for (UINT x = 0; x < w; x += 16) {
                uint32_t v = 0;
                std::memcpy(&v, m + size_t(y) * pitch + size_t(x) * 4, 4);
                checksum = checksum * 1315423911ULL + v;
            }
        rb->Unmap(0, nullptr);
    }

    const double wall_ms = double(t_end - t_start) * 1000.0 / double(hz);
    double gpu_sum_ms = 0.0;
    for (double x : gpu_batch_ms) gpu_sum_ms += x;
    return {
        {"api", "dx12"},
        {"cooperative", cfg.cooperative}, {"lists_per_batch", per_batch},
        {"mode", cfg.mode},
        {"chunks", cfg.chunks},
        {"units_per_batch", kWorkUnitsPerBatch},
        {"depth", cfg.depth},
        {"target_duty_pct", cfg.duty},
        {"achieved_duty_pct", wall_ms > 0 ? (gpu_sum_ms * 100.0 / wall_ms) : 0.0},
        {"batches", batches},
        {"batches_per_s", double(batches) * 1000.0 / wall_ms},
        {"chunks_per_s", double(batches * cfg.chunks) * 1000.0 / wall_ms},
        {"wall_ms", wall_ms},
        {"start_qpc", t_start},
        {"end_qpc", t_end},
        {"hz", hz},
        {"realized_gpu_ms", stats_json(gpu_batch_ms)},
        {"checksum", checksum},
    };
}

#ifdef HEXEN_HAS_VULKAN
#include "producer_spv.hpp"
Json run_vk(const Config& cfg) {
    const bool async_q = (cfg.mode == "vk-async");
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
    app.apiVersion = std::min(loader, uint32_t(VK_API_VERSION_1_3));
    VkInstanceCreateInfo ic{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ic.pApplicationInfo = &app;
    VCHECK(vkCreateInstance(&ic, nullptr, &instance));
    VFUNC(vkDestroyInstance);
    undo.push_back([=] { vkDestroyInstance(instance, nullptr); FreeLibrary(dll); });

    VFUNC(vkEnumeratePhysicalDevices);
    VFUNC(vkGetPhysicalDeviceProperties2);
    VFUNC(vkGetPhysicalDeviceQueueFamilyProperties);
    VFUNC(vkGetPhysicalDeviceMemoryProperties);
    VFUNC(vkCreateDevice);

    ComPtr<IDXGIFactory1> fac;
    ComPtr<IDXGIAdapter1> ad;
    DXGI_ADAPTER_DESC1 dxd{};
    hr_check(CreateDXGIFactory1(IID_PPV_ARGS(&fac)), "dxgi");
    hr_check(fac->EnumAdapters1(0, &ad), "enum ad");
    hr_check(ad->GetDesc1(&dxd), "ad desc");

    uint32_t n = 0;
    VCHECK(vkEnumeratePhysicalDevices(instance, &n, nullptr));
    std::vector<VkPhysicalDevice> pds(n);
    VCHECK(vkEnumeratePhysicalDevices(instance, &n, pds.data()));
    VkPhysicalDevice pd{};
    VkPhysicalDeviceIDProperties ident{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
    VkPhysicalDeviceProperties2 prop2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &ident};
    for (auto d : pds) {
        vkGetPhysicalDeviceProperties2(d, &prop2);
        if (prop2.properties.vendorID == 0x5143 && ident.deviceLUIDValid &&
            std::memcmp(ident.deviceLUID, &dxd.AdapterLuid, 8) == 0) {
            pd = d;
            break;
        }
    }
    if (!pd) throw std::runtime_error("Native Qualcomm Vulkan device not found");
    const double ts_period_ns = prop2.properties.limits.timestampPeriod;

    vkGetPhysicalDeviceQueueFamilyProperties(pd, &n, nullptr);
    std::vector<VkQueueFamilyProperties> qps(n);
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &n, qps.data());
    uint32_t family = UINT32_MAX;
    for (uint32_t i = 0; i < n; ++i) {
        const bool is_gfx = (qps[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0;
        if ((qps[i].queueFlags & VK_QUEUE_COMPUTE_BIT) && (is_gfx != async_q)) {
            family = i;
            break;
        }
    }
    if (family == UINT32_MAX) throw std::runtime_error("Requested Vulkan family unavailable");

    float qprio = 0.5f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = family;
    qci.queueCount = 1;
    qci.pQueuePriorities = &qprio;
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    VkDevice device{};
    VCHECK(vkCreateDevice(pd, &dci, nullptr, &device));
    VFUNC(vkDestroyDevice);
    VFUNC(vkDeviceWaitIdle);
    undo.push_back([=] { vkDeviceWaitIdle(device); vkDestroyDevice(device, nullptr); });

    VFUNC(vkGetDeviceQueue); VFUNC(vkCreateImage); VFUNC(vkDestroyImage);
    VFUNC(vkGetImageMemoryRequirements); VFUNC(vkAllocateMemory); VFUNC(vkFreeMemory); VFUNC(vkBindImageMemory);
    VFUNC(vkCreateImageView); VFUNC(vkDestroyImageView);
    VFUNC(vkCreateShaderModule); VFUNC(vkDestroyShaderModule);
    VFUNC(vkCreateDescriptorSetLayout); VFUNC(vkDestroyDescriptorSetLayout);
    VFUNC(vkCreatePipelineLayout); VFUNC(vkDestroyPipelineLayout);
    VFUNC(vkCreateComputePipelines); VFUNC(vkDestroyPipeline);
    VFUNC(vkCreateDescriptorPool); VFUNC(vkDestroyDescriptorPool);
    VFUNC(vkAllocateDescriptorSets); VFUNC(vkUpdateDescriptorSets);
    VFUNC(vkCreateCommandPool); VFUNC(vkDestroyCommandPool);
    VFUNC(vkAllocateCommandBuffers); VFUNC(vkBeginCommandBuffer); VFUNC(vkEndCommandBuffer);
    VFUNC(vkCmdPipelineBarrier); VFUNC(vkCmdBindPipeline); VFUNC(vkCmdBindDescriptorSets); VFUNC(vkCmdDispatch);
    VFUNC(vkCreateQueryPool); VFUNC(vkDestroyQueryPool); VFUNC(vkCmdResetQueryPool);
    VFUNC(vkCmdWriteTimestamp); VFUNC(vkGetQueryPoolResults);
    VFUNC(vkCreateFence); VFUNC(vkDestroyFence); VFUNC(vkWaitForFences); VFUNC(vkResetFences);
    VFUNC(vkQueueSubmit);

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

    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = VK_FORMAT_R8G8B8A8_UNORM;
    ii.extent = {2048, 2048, 1};
    ii.mipLevels = 1;
    ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    VkImage img{};
    VCHECK(vkCreateImage(device, &ii, nullptr, &img));
    VkMemoryRequirements ireq{};
    vkGetImageMemoryRequirements(device, img, &ireq);
    auto imem = alloc_mem(ireq, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    undo.push_back([=] { vkDestroyImage(device, img, nullptr); });
    VCHECK(vkBindImageMemory(device, img, imem, 0));

    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = img;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = ii.format;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageView iv{};
    VCHECK(vkCreateImageView(device, &vi, nullptr, &iv));
    undo.push_back([=] { vkDestroyImageView(device, iv, nullptr); });

    VkDescriptorSetLayoutBinding bind{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT};
    VkDescriptorSetLayoutCreateInfo dsl_i{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 1, &bind};
    VkDescriptorSetLayout dsl{};
    VCHECK(vkCreateDescriptorSetLayout(device, &dsl_i, nullptr, &dsl));
    undo.push_back([=] { vkDestroyDescriptorSetLayout(device, dsl, nullptr); });

    VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &dsl};
    VkPipelineLayout pl{};
    VCHECK(vkCreatePipelineLayout(device, &pli, nullptr, &pl));
    undo.push_back([=] { vkDestroyPipelineLayout(device, pl, nullptr); });

    VkShaderModuleCreateInfo smi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, sizeof(kernel), kernel};
    VkShaderModule sm{};
    VCHECK(vkCreateShaderModule(device, &smi, nullptr, &sm));
    undo.push_back([=] { vkDestroyShaderModule(device, sm, nullptr); });

    VkComputePipelineCreateInfo cpi{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    cpi.layout = pl;
    cpi.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, sm, "main"};
    VkPipeline pipe{};
    VCHECK(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &cpi, nullptr, &pipe));
    undo.push_back([=] { vkDestroyPipeline(device, pipe, nullptr); });

    VkDescriptorPoolSize dps{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1};
    VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, 1, 1, &dps};
    VkDescriptorPool dp{};
    VCHECK(vkCreateDescriptorPool(device, &dpi, nullptr, &dp));
    undo.push_back([=] { vkDestroyDescriptorPool(device, dp, nullptr); });

    VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, dp, 1, &dsl};
    VkDescriptorSet ds{};
    VCHECK(vkAllocateDescriptorSets(device, &dsai, &ds));
    VkDescriptorImageInfo dii{VK_NULL_HANDLE, iv, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet wds{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &dii};
    vkUpdateDescriptorSets(device, 1, &wds, 0, nullptr);

    VkCommandPoolCreateInfo cp_i{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, 0, family};
    VkCommandPool cpool{};
    VCHECK(vkCreateCommandPool(device, &cp_i, nullptr, &cpool));
    undo.push_back([=] { vkDestroyCommandPool(device, cpool, nullptr); });

    VkQueryPoolCreateInfo qp_i{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    qp_i.queryType = VK_QUERY_TYPE_TIMESTAMP;
    qp_i.queryCount = cfg.depth * 2;
    VkQueryPool qpool{};
    VCHECK(vkCreateQueryPool(device, &qp_i, nullptr, &qpool));
    undo.push_back([=] { vkDestroyQueryPool(device, qpool, nullptr); });

    // producer.comp takes ~11ms per full 256x256 dispatch; 4 dispatches = ~45ms/batch or 1 dispatch at chunks=1..4 -> scale groups!
    // Dispatch 128x128 workgroups (1/4 area per dispatch, ~3ms) x 4 units = ~12ms total, split into chunks=1,2,4
    const UINT vk_total_units = 4;
    const UINT vk_chunks = std::min(cfg.chunks, vk_total_units);
    const UINT per_chunk = vk_total_units / vk_chunks;
    std::vector<VkCommandBuffer> cbs(vk_chunks + cfg.depth * 2);
    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, cpool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, uint32_t(cbs.size())};
    VCHECK(vkAllocateCommandBuffers(device, &cbai, cbs.data()));

    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    VkImageMemoryBarrier bar{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    bar.srcQueueFamilyIndex = bar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bar.image = img;
    bar.subresourceRange = vi.subresourceRange;
    bar.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    bar.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    bar.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    bar.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    for (UINT c = 0; c < vk_chunks; ++c) {
        auto cmd = cbs[c];
        VCHECK(vkBeginCommandBuffer(cmd, &bi));
        for (UINT u = 0; u < per_chunk; ++u) {
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                 0, 0, nullptr, 0, nullptr, 1, &bar);
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &ds, 0, nullptr);
            vkCmdDispatch(cmd, 128, 128, 1);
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
        vkCmdWriteTimestamp(ecmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, qpool, 2 * s + 1);
        VCHECK(vkEndCommandBuffer(ecmd));
    }

    std::vector<VkFence> fences(cfg.depth);
    std::vector<bool> busy(cfg.depth, false);
    for (UINT s = 0; s < cfg.depth; ++s) {
        VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        VCHECK(vkCreateFence(device, &fci, nullptr, &fences[s]));
        undo.push_back([=] { vkDestroyFence(device, fences[s], nullptr); });
    }

    std::vector<double> gpu_batch_ms;
    HighResSpacer spacer;
    const uint64_t ts_mask = (qps[family].timestampValidBits >= 64) ? ~0ULL : ((1ULL << qps[family].timestampValidBits) - 1ULL);

    auto wait_vk = [&](UINT s) {
        if (!busy[s]) return;
        VCHECK(vkWaitForFences(device, 1, &fences[s], VK_TRUE, 2000000000ULL));
        VCHECK(vkResetFences(device, 1, &fences[s]));
        uint64_t ts[2]{};
        if (vkGetQueryPoolResults(device, qpool, 2 * s, 2, sizeof(ts), ts, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
            uint64_t dt = (ts[1] - ts[0]) & ts_mask;
            gpu_batch_ms.push_back(double(dt) * ts_period_ns / 1e6);
        }
        busy[s] = false;
    };
    auto issue_vk = [&](UINT s) {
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
        VCHECK(vkQueueSubmit(device ? queue : queue, 1, &esi, fences[s]));
        busy[s] = true;
    };

    for (UINT w = 0; w < 2; ++w) {
        UINT s = w % cfg.depth;
        wait_vk(s);
        issue_vk(s);
    }
    for (UINT s = 0; s < cfg.depth; ++s) wait_vk(s);
    gpu_batch_ms.clear();

    const int64_t hz = qpc_hz();
    const int64_t t_start = qpc_now();
    signal_ready(cfg, t_start, hz);

    UINT64 batches = 0;
    const int64_t dur_ticks = int64_t(cfg.seconds * double(hz));
    while (qpc_now() - t_start < dur_ticks) {
        UINT s = UINT(batches % cfg.depth);
        wait_vk(s);
        const int64_t b0 = qpc_now();
        issue_vk(s);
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

    const double wall_ms = double(t_end - t_start) * 1000.0 / double(hz);
    double gpu_sum = 0.0;
    for (double x : gpu_batch_ms) gpu_sum += x;
    return {
        {"api", "vulkan"},
        {"mode", cfg.mode},
        {"family", family},
        {"chunks", vk_chunks},
        {"units_per_batch", vk_total_units},
        {"depth", cfg.depth},
        {"target_duty_pct", cfg.duty},
        {"achieved_duty_pct", wall_ms > 0 ? (gpu_sum * 100.0 / wall_ms) : 0.0},
        {"batches", batches},
        {"batches_per_s", double(batches) * 1000.0 / wall_ms},
        {"chunks_per_s", double(batches * vk_chunks) * 1000.0 / wall_ms},
        {"wall_ms", wall_ms},
        {"start_qpc", t_start},
        {"end_qpc", t_end},
        {"hz", hz},
        {"realized_gpu_ms", stats_json(gpu_batch_ms)},
        {"checksum", 1},
    };
}
#endif

} // namespace

int main(int argc, char** argv) try {
    Config cfg;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--mode" && i + 1 < argc) cfg.mode = argv[++i];
        else if (a == "--cooperative") cfg.cooperative=true;
        else if (a == "--chunks" && i + 1 < argc) cfg.chunks = std::max(1, std::atoi(argv[++i]));
        else if (a == "--depth" && i + 1 < argc) cfg.depth = std::clamp(std::atoi(argv[++i]), 1, 8);
        else if (a == "--duty" && i + 1 < argc) cfg.duty = std::clamp(std::atof(argv[++i]), 10.0, 100.0);
        else if (a == "--seconds" && i + 1 < argc) cfg.seconds = std::clamp(std::atof(argv[++i]), 0.5, 60.0);
        else if (a == "--ready-file" && i + 1 < argc) cfg.ready_file = argv[++i];
        else if (a == "--out" && i + 1 < argc) cfg.out_file = argv[++i];
        else throw std::runtime_error("Unknown arg: " + a);
    }
    if (cfg.cooperative && cfg.mode!="dx12-gfx") throw std::runtime_error("Cooperative mode requires graphics");
    if (kWorkUnitsPerBatch % cfg.chunks != 0 && cfg.mode.find("dx12-") == 0) {
        throw std::runtime_error("--chunks must divide " + std::to_string(kWorkUnitsPerBatch));
    }

    Json out;
    if (cfg.mode.find("dx12-") == 0) out = run_dx12(cfg);
#ifdef HEXEN_HAS_VULKAN
    else if (cfg.mode == "vk-gfx" || cfg.mode == "vk-async") out = run_vk(cfg);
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
