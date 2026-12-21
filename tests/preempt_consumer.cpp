// Sparse latency-sensitive probe consumer for two-process & in-process scheduling studies.
// Strictly reports submission-to-first-GPU-marker as observed_service_delay_ms (never claims preemption without ETW).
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
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <iostream>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>
#include "hybrid_shader.hpp"
#include "json.hpp"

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

std::string hex_hr(HRESULT hr) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "0x%08lx", static_cast<unsigned long>(hr));
    return buf;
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

struct Config {
    std::string api = "dx12";      // dx12 | vk
    std::string queue = "direct";  // direct | compute | copy | vk-gfx | vk-async
    std::string priority = "normal"; // normal | high | vk-medium | vk-high (NEVER REALTIME)
    std::string work = "marker";   // marker | tiny_xfer | hybrid_draw
    std::string in_process_load = "none"; // none | dx12-gfx | dx12-compute
    uint32_t seed = 42;
    double seconds = 3.5;
    double min_gap_ms = 8.0;
    double max_gap_ms = 22.0;
    std::string csv_path;
};

const char* kInProcHlsl = R"(
cbuffer P : register(b0) { uint iters; uint p0; uint p1; uint p2; };
float4 vs_main(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}
float4 ps_main(float4 pos : SV_Position) : SV_Target {
    float4 v = float4(pos.xy / 1024.0, pos.yx / 1024.0);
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
    float4 v = float4(float2(tid.xy) / 1024.0, float2(tid.yx) / 1024.0);
    for (uint i = 0; i < iters; ++i) {
        v = frac(mad(v, 1.811, v.yzwx + 0.125));
        v = frac(mad(v.wxyz, 1.373, v + 0.0625));
    }
    uav_out[tid.xy] = v;
}
)";

struct SampleRow {
    int64_t submit_qpc = 0;
    double submit_overhead_ms = 0.0;
    double observed_service_delay_ms = 0.0;
    double gpu_exec_ms = 0.0;
    double cpu_fence_wait_ms = 0.0;
    bool timed_out = false;
};

Json summarize_samples(const Config& cfg, const std::vector<SampleRow>& rows, const Json& meta, int64_t t0, int64_t t1) {
    std::vector<double> svc, gexec, cwait, suboh;
    int timeouts = 0, m120_1 = 0, m120_2 = 0, m60_1 = 0, m60_2 = 0;
    for (const auto& r : rows) {
        if (r.timed_out) { ++timeouts; continue; }
        svc.push_back(r.observed_service_delay_ms);
        gexec.push_back(r.gpu_exec_ms);
        cwait.push_back(r.cpu_fence_wait_ms);
        suboh.push_back(r.submit_overhead_ms);
        if (r.cpu_fence_wait_ms > (1000.0 / 120.0)) ++m120_1;
        if (r.cpu_fence_wait_ms > (2000.0 / 120.0)) ++m120_2;
        if (r.cpu_fence_wait_ms > (1000.0 / 60.0))  ++m60_1;
        if (r.cpu_fence_wait_ms > (2000.0 / 60.0))  ++m60_2;
    }
    const double denom = std::max(1.0, double(svc.size()));
    if (!cfg.csv_path.empty()) {
        std::ofstream f(cfg.csv_path, std::ios::binary | std::ios::trunc);
        f << "submit_qpc,submit_overhead_ms,observed_service_delay_ms,gpu_exec_ms,cpu_fence_wait_ms,timed_out\n";
        for (const auto& r : rows) {
            f << r.submit_qpc << "," << r.submit_overhead_ms << "," << r.observed_service_delay_ms << ","
              << r.gpu_exec_ms << "," << r.cpu_fence_wait_ms << "," << (r.timed_out ? 1 : 0) << "\n";
        }
    }
    Json j = meta;
    j["start_qpc"] = t0;
    j["end_qpc"] = t1;
    j["hz"] = qpc_hz();
    j["sample_count"] = rows.size();
    j["valid_samples"] = svc.size();
    j["timeouts"] = timeouts;
    j["observed_service_delay_ms"] = stats_json(svc);
    j["gpu_exec_ms"] = stats_json(gexec);
    j["cpu_fence_wait_ms"] = stats_json(cwait);
    j["submit_overhead_ms"] = stats_json(suboh);
    j["miss_120hz_1x_pct"] = 100.0 * m120_1 / denom;
    j["miss_120hz_2x_pct"] = 100.0 * m120_2 / denom;
    j["miss_60hz_1x_pct"] = 100.0 * m60_1 / denom;
    j["miss_60hz_2x_pct"] = 100.0 * m60_2 / denom;
    return j;
}

Json run_dx12_consumer(const Config& cfg) {
    ComPtr<ID3D12Device> dev;
    hr_check(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)), "dev");

    D3D12_COMMAND_LIST_TYPE qtype = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (cfg.queue == "compute") qtype = D3D12_COMMAND_LIST_TYPE_COMPUTE;
    else if (cfg.queue == "copy") qtype = D3D12_COMMAND_LIST_TYPE_COPY;
    else if (cfg.queue != "direct") throw std::runtime_error("Unsupported DX12 queue: " + cfg.queue);

    if (cfg.priority != "normal" && cfg.priority != "high")
        throw std::runtime_error("Invalid DX12 priority (allowed: normal, high)");
    const INT req_prio = (cfg.priority == "high") ? D3D12_COMMAND_QUEUE_PRIORITY_HIGH : D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;

    D3D12_FEATURE_DATA_COMMAND_QUEUE_PRIORITY pchk{qtype, static_cast<UINT>(req_prio), FALSE};
    HRESULT pchk_hr = dev->CheckFeatureSupport(D3D12_FEATURE_COMMAND_QUEUE_PRIORITY, &pchk, sizeof(pchk));

    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = qtype;
    qd.Priority = req_prio;
    ComPtr<ID3D12CommandQueue> queue;
    HRESULT qcr_hr = dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue));
    if (FAILED(qcr_hr)) {
        return {
            {"api", "dx12"}, {"queue", cfg.queue}, {"work", cfg.work}, {"in_process_load", cfg.in_process_load},
            {"requested_priority", cfg.priority}, {"priority_supported", bool(SUCCEEDED(pchk_hr) && pchk.PriorityForTypeIsSupported)},
            {"priority_denied", true}, {"priority_result", hex_hr(qcr_hr)}, {"valid_samples", 0},
        };
    }
    const INT act_prio = queue->GetDesc().Priority;
    UINT64 gpu_hz = 0;
    hr_check(queue->GetTimestampFrequency(&gpu_hz), "gpu_hz");
    if (!gpu_hz) throw std::runtime_error("Zero GPU frequency");

    ComPtr<ID3D12Fence> fence;
    hr_check(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "fence");
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!ev) throw std::runtime_error("ev");

    ComPtr<ID3D12QueryHeap> qheap;
    D3D12_QUERY_HEAP_DESC qhd{qtype == D3D12_COMMAND_LIST_TYPE_COPY ? D3D12_QUERY_HEAP_TYPE_COPY_QUEUE_TIMESTAMP
                                                                    : D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 2, 0};
    hr_check(dev->CreateQueryHeap(&qhd, IID_PPV_ARGS(&qheap)), "qheap");

    ComPtr<ID3D12Resource> ts_buf, xfer_src, xfer_dst;
    D3D12_HEAP_PROPERTIES rhp{D3D12_HEAP_TYPE_READBACK}, uhp{D3D12_HEAP_TYPE_UPLOAD}, dhp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, 65536, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    hr_check(dev->CreateCommittedResource(&rhp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&ts_buf)), "ts_buf");
    const UINT64* ts_ptr = nullptr;
    {
        void* p = nullptr;
        hr_check(ts_buf->Map(0, nullptr, &p), "ts map");
        ts_ptr = static_cast<const UINT64*>(p);
    }

    if (cfg.work == "tiny_xfer") {
        hr_check(dev->CreateCommittedResource(&uhp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&xfer_src)), "xsrc");
        hr_check(dev->CreateCommittedResource(&dhp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&xfer_dst)), "xdst");
    }

    // Optional hybrid_draw setup (2880x1800 RGBA16F reconstruct shader from hybrid_shader.hpp)
    ComPtr<ID3D12RootSignature> hyb_root;
    ComPtr<ID3D12PipelineState> hyb_pso;
    ComPtr<ID3D12DescriptorHeap> hyb_srv, hyb_rtv;
    std::vector<ComPtr<ID3D12Resource>> hyb_res;
    if (cfg.work == "hybrid_draw") {
        if (qtype != D3D12_COMMAND_LIST_TYPE_DIRECT) throw std::runtime_error("hybrid_draw requires direct queue");
        D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 5, 0, 0, 0};
        D3D12_ROOT_PARAMETER param[4]{};
        for (UINT i = 0; i < 3; i++) {
            param[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            param[i].Constants = {i, 0, 8};
            param[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        }
        param[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        param[3].DescriptorTable = {1, &range};
        param[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_ROOT_SIGNATURE_DESC rs{4, param, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        ComPtr<ID3DBlob> rsb, rserr, vs, ps, cerr;
        hr_check(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &rsb, &rserr), "hyb rs");
        hr_check(dev->CreateRootSignature(0, rsb->GetBufferPointer(), rsb->GetBufferSize(), IID_PPV_ARGS(&hyb_root)), "hyb root");
        auto comp = [&](const char* ep, const char* tgt) {
            ComPtr<ID3DBlob> b, e;
            const D3D_SHADER_MACRO macros[] = {{"HEXEN_LIVE", "1"}, {nullptr, nullptr}};
            HRESULT hr = D3DCompile(hexen::gpu::shaders, sizeof(hexen::gpu::shaders) - 1, "hybrid_shader.hpp",
                                    macros, nullptr, ep, tgt,
                                    D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_IEEE_STRICTNESS, 0, &b, &e);
            if (FAILED(hr)) {
                std::string msg = e ? std::string(static_cast<const char*>(e->GetBufferPointer()), e->GetBufferSize()) : "";
                throw std::runtime_error("hybrid shader compile failed: " + msg);
            }
            return b;
        };
        vs = comp("vs", "vs_5_0");
        ps = comp("ps", "ps_5_0");
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = hyb_root.Get();
        pd.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
        pd.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
        pd.SampleMask = UINT_MAX;
        pd.SampleDesc.Count = 1;
        pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pd.NumRenderTargets = 1;
        pd.RTVFormats[0] = DXGI_FORMAT_R16G16B16A16_FLOAT;
        pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        hr_check(dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&hyb_pso)), "hyb pso");

        D3D12_DESCRIPTOR_HEAP_DESC shd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 5, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
        D3D12_DESCRIPTOR_HEAP_DESC rhd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        hr_check(dev->CreateDescriptorHeap(&shd, IID_PPV_ARGS(&hyb_srv)), "hyb srv");
        hr_check(dev->CreateDescriptorHeap(&rhd, IID_PPV_ARGS(&hyb_rtv)), "hyb rtv");

        auto mk = [&](UINT w, UINT h, bool rt) {
            D3D12_RESOURCE_DESC td{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, w, h, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT,
                                  {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, rt ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET : D3D12_RESOURCE_FLAG_NONE};
            ComPtr<ID3D12Resource> res;
            hr_check(dev->CreateCommittedResource(&dhp, D3D12_HEAP_FLAG_NONE, &td,
                     rt ? D3D12_RESOURCE_STATE_RENDER_TARGET : D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                     nullptr, IID_PPV_ARGS(&res)), "hyb tex");
            hyb_res.push_back(res);
            return res;
        };
        auto rt_out = mk(2880, 1800, true);
        auto t0 = mk(2880, 1800, false), t1 = mk(384, 224, false), t2 = mk(384, 224, false),
             t3 = mk(384, 416, false), t4 = mk(24, 14, false);
        dev->CreateRenderTargetView(rt_out.Get(), nullptr, hyb_rtv->GetCPUDescriptorHandleForHeapStart());
        ID3D12Resource* ts[5] = {t0.Get(), t1.Get(), t2.Get(), t3.Get(), t4.Get()};
        UINT inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Texture2D.MipLevels = 1;
        for (UINT k = 0; k < 5; ++k) {
            auto h = hyb_srv->GetCPUDescriptorHandleForHeapStart();
            h.ptr += k * inc;
            dev->CreateShaderResourceView(ts[k], &sd, h);
        }
    }

    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> cmd;
    hr_check(dev->CreateCommandAllocator(qtype, IID_PPV_ARGS(&alloc)), "alloc");
    hr_check(dev->CreateCommandList(0, qtype, alloc.Get(), hyb_pso.Get(), IID_PPV_ARGS(&cmd)), "cmd");
    cmd->EndQuery(qheap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
    if (cfg.work == "tiny_xfer") {
        cmd->CopyBufferRegion(xfer_dst.Get(), 0, xfer_src.Get(), 0, 65536);
    } else if (cfg.work == "hybrid_draw") {
        struct Settings { int w, h, ow, oh, action, hdr; float hdrScale; int split; };
        struct Pose { float dx, dy, boost, strength; int cx, cy, surfaceLock, jbu; };
        Settings dp{2880, 1800, 2880, 1800, 7, 1, 2.0f, 1};
        Pose pose{0.0f, 0.0f, 1.35f, 1.0f, 0, 0, 1, 2};
        uint32_t gv[8] = {320, 192, 384, 224, 0, 0, 0, 0};
        cmd->SetGraphicsRootSignature(hyb_root.Get());
        ID3D12DescriptorHeap* heaps[] = {hyb_srv.Get()};
        cmd->SetDescriptorHeaps(1, heaps);
        D3D12_VIEWPORT vp{0, 0, 2880.0f, 1800.0f, 0, 1};
        D3D12_RECT sc{0, 0, 2880, 1800};
        cmd->RSSetViewports(1, &vp);
        cmd->RSSetScissorRects(1, &sc);
        auto rth = hyb_rtv->GetCPUDescriptorHandleForHeapStart();
        cmd->OMSetRenderTargets(1, &rth, FALSE, nullptr);
        cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        cmd->SetGraphicsRoot32BitConstants(0, 8, &dp, 0);
        cmd->SetGraphicsRoot32BitConstants(1, 8, &pose, 0);
        cmd->SetGraphicsRoot32BitConstants(2, 8, gv, 0);
        cmd->SetGraphicsRootDescriptorTable(3, hyb_srv->GetGPUDescriptorHandleForHeapStart());
        cmd->DrawInstanced(3, 1, 0, 0);
    }
    cmd->EndQuery(qheap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
    cmd->ResolveQueryData(qheap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, ts_buf.Get(), 0);
    hr_check(cmd->Close(), "cmd close");

    // Optional in-process producer thread (same device, NORMAL queue) to distinguish in-process vs cross-process
    volatile LONG stop_load = 0;
    HANDLE load_thread = nullptr;
    HANDLE load_ready = nullptr;
    if (cfg.in_process_load != "none") {
        struct LoadCtx {
            ID3D12Device* dev;
            std::string mode;
            volatile LONG* stop;
            HANDLE ready;
        };
        load_ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        auto* ctx = new LoadCtx{dev.Get(), cfg.in_process_load, &stop_load, load_ready};
        load_thread = CreateThread(nullptr, 0, [](LPVOID lp) -> DWORD {
            std::unique_ptr<LoadCtx> c(static_cast<LoadCtx*>(lp));
            const bool is_cs = (c->mode == "dx12-compute");
            const auto qt = is_cs ? D3D12_COMMAND_LIST_TYPE_COMPUTE : D3D12_COMMAND_LIST_TYPE_DIRECT;
            D3D12_COMMAND_QUEUE_DESC qd{qt, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0};
            ComPtr<ID3D12CommandQueue> lq;
            if (FAILED(c->dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&lq)))) { SetEvent(c->ready); return 1; }
            D3D12_DESCRIPTOR_RANGE rng{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0};
            D3D12_ROOT_PARAMETER p[2]{};
            p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            p[0].Constants = {0, 0, 4};
            p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            p[1].DescriptorTable = {1, &rng};
            D3D12_ROOT_SIGNATURE_DESC rsd{is_cs ? 2u : 1u, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
            ComPtr<ID3DBlob> rsb, rse, code, ce, vs, ps;
            if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rsb, &rse))) { SetEvent(c->ready); return 1; }
            ComPtr<ID3D12RootSignature> rs;
            c->dev->CreateRootSignature(0, rsb->GetBufferPointer(), rsb->GetBufferSize(), IID_PPV_ARGS(&rs));
            ComPtr<ID3D12PipelineState> pso;
            D3D12_HEAP_PROPERTIES dhp{D3D12_HEAP_TYPE_DEFAULT};
            D3D12_RESOURCE_DESC td{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 1024, 1024, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0},
                                  D3D12_TEXTURE_LAYOUT_UNKNOWN, is_cs ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
            ComPtr<ID3D12Resource> tex;
            c->dev->CreateCommittedResource(&dhp, D3D12_HEAP_FLAG_NONE, &td,
                                            is_cs ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_RENDER_TARGET,
                                            nullptr, IID_PPV_ARGS(&tex));
            ComPtr<ID3D12DescriptorHeap> heap;
            if (is_cs) {
                D3DCompile(kInProcHlsl, std::strlen(kInProcHlsl), "inproc", nullptr, nullptr, "cs_main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &ce);
                D3D12_COMPUTE_PIPELINE_STATE_DESC pd{rs.Get(), {code->GetBufferPointer(), code->GetBufferSize()}};
                c->dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso));
                D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
                c->dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap));
                D3D12_UNORDERED_ACCESS_VIEW_DESC ud{DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_UAV_DIMENSION_TEXTURE2D};
                c->dev->CreateUnorderedAccessView(tex.Get(), nullptr, &ud, heap->GetCPUDescriptorHandleForHeapStart());
            } else {
                D3DCompile(kInProcHlsl, std::strlen(kInProcHlsl), "inproc", nullptr, nullptr, "vs_main", "vs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &vs, &ce);
                D3DCompile(kInProcHlsl, std::strlen(kInProcHlsl), "inproc", nullptr, nullptr, "ps_main", "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &ps, &ce);
                D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
                pd.pRootSignature = rs.Get();
                pd.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
                pd.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
                pd.SampleMask = UINT_MAX; pd.SampleDesc.Count = 1;
                pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID; pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
                pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE; pd.NumRenderTargets = 1;
                pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM; pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
                c->dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso));
                D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
                c->dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap));
                c->dev->CreateRenderTargetView(tex.Get(), nullptr, heap->GetCPUDescriptorHandleForHeapStart());
            }
            ComPtr<ID3D12CommandAllocator> al[4];
            ComPtr<ID3D12GraphicsCommandList> cl[4];
            for (int ch = 0; ch < 4; ++ch) {
                c->dev->CreateCommandAllocator(qt, IID_PPV_ARGS(&al[ch]));
                c->dev->CreateCommandList(0, qt, al[ch].Get(), pso.Get(), IID_PPV_ARGS(&cl[ch]));
                UINT cts[4] = {56, UINT(ch + 1), 0, 0};
                if (is_cs) {
                    cl[ch]->SetComputeRootSignature(rs.Get());
                    ID3D12DescriptorHeap* hs[] = {heap.Get()};
                    cl[ch]->SetDescriptorHeaps(1, hs);
                    cl[ch]->SetComputeRootDescriptorTable(1, heap->GetGPUDescriptorHandleForHeapStart());
                    cl[ch]->SetComputeRoot32BitConstants(0, 4, cts, 0);
                    D3D12_RESOURCE_BARRIER b{}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; b.UAV.pResource = tex.Get();
                    for (int u = 0; u < 8; ++u) { cl[ch]->Dispatch(128, 128, 1); cl[ch]->ResourceBarrier(1, &b); }
                } else {
                    cl[ch]->SetGraphicsRootSignature(rs.Get());
                    D3D12_VIEWPORT vp{0, 0, 1024, 1024, 0, 1}; D3D12_RECT sc{0, 0, 1024, 1024};
                    cl[ch]->RSSetViewports(1, &vp); cl[ch]->RSSetScissorRects(1, &sc);
                    auto rth = heap->GetCPUDescriptorHandleForHeapStart();
                    cl[ch]->OMSetRenderTargets(1, &rth, FALSE, nullptr);
                    cl[ch]->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                    cl[ch]->SetGraphicsRoot32BitConstants(0, 4, cts, 0);
                    for (int u = 0; u < 8; ++u) cl[ch]->DrawInstanced(3, 1, 0, 0);
                }
                cl[ch]->Close();
            }
            ComPtr<ID3D12Fence> lf;
            c->dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&lf));
            HANDLE lev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            UINT64 fvals[2]{0, 0}, nxt = 1;
            int slot = 0;
            SetEvent(c->ready);
            while (InterlockedCompareExchange(c->stop, 0, 0) == 0) {
                if (fvals[slot] && lf->GetCompletedValue() < fvals[slot]) {
                    lf->SetEventOnCompletion(fvals[slot], lev);
                    WaitForSingleObject(lev, 2000);
                }
                for (int ch = 0; ch < 4; ++ch) {
                    ID3D12CommandList* ll[] = {cl[ch].Get()};
                    lq->ExecuteCommandLists(1, ll);
                }
                fvals[slot] = nxt++;
                lq->Signal(lf.Get(), fvals[slot]);
                slot ^= 1;
            }
            for (int i = 0; i < 2; ++i) if (fvals[i] && lf->GetCompletedValue() < fvals[i]) {
                lf->SetEventOnCompletion(fvals[i], lev);
                WaitForSingleObject(lev, 2000);
            }
            CloseHandle(lev);
            return 0;
        }, ctx, 0, nullptr);
        WaitForSingleObject(load_ready, 5000);
        CloseHandle(load_ready);
        Sleep(150);
    }

    const int64_t hz = qpc_hz();
    UINT64 seq = 1;
    auto run_probe = [&]() -> SampleRow {
        SampleRow row{};
        UINT64 gpu_cal = 0, cpu_cal = 0;
        hr_check(queue->GetClockCalibration(&gpu_cal, &cpu_cal), "cal");
        const int64_t t0 = qpc_now();
        ID3D12CommandList* ll[] = {cmd.Get()};
        queue->ExecuteCommandLists(1, ll);
        const UINT64 v = seq++;
        hr_check(queue->Signal(fence.Get(), v), "sig");
        const int64_t t_after = qpc_now();
        hr_check(fence->SetEventOnCompletion(v, ev), "set_ev");
        const DWORD w = WaitForSingleObject(ev, 1500);
        const int64_t t_wake = qpc_now();
        row.submit_qpc = t0;
        row.submit_overhead_ms = double(t_after - t0) * 1000.0 / double(hz);
        if (w != WAIT_OBJECT_0) {
            row.timed_out = true;
            return row;
        }
        const UINT64 gt0 = ts_ptr[0], gt1 = ts_ptr[1];
        const double qpc_t0 = double(cpu_cal) + (double(gt0) - double(gpu_cal)) * double(hz) / double(gpu_hz);
        const double qpc_t1 = double(cpu_cal) + (double(gt1) - double(gpu_cal)) * double(hz) / double(gpu_hz);
        row.observed_service_delay_ms = std::max(0.0, (qpc_t0 - double(t0)) * 1000.0 / double(hz));
        row.gpu_exec_ms = std::max(0.0, (qpc_t1 - qpc_t0) * 1000.0 / double(hz));
        row.cpu_fence_wait_ms = std::max(0.0, double(t_wake - t0) * 1000.0 / double(hz));
        return row;
    };

    // Warmup
    for (int i = 0; i < 6; ++i) run_probe();

    std::mt19937 rng(cfg.seed);
    std::uniform_real_distribution<double> gap_dist(cfg.min_gap_ms, cfg.max_gap_ms);
    HighResSpacer spacer;

    std::vector<SampleRow> rows;
    const int64_t t_start = qpc_now();
    const int64_t dur = int64_t(cfg.seconds * double(hz));
    while (qpc_now() - t_start < dur) {
        rows.push_back(run_probe());
        spacer.sleep_ms(gap_dist(rng));
    }
    const int64_t t_end = qpc_now();

    if (load_thread) {
        InterlockedExchange(&stop_load, 1);
        WaitForSingleObject(load_thread, 4000);
        CloseHandle(load_thread);
    }
    CloseHandle(ev);

    Json meta = {
        {"api", "dx12"},
        {"queue", cfg.queue},
        {"work", cfg.work},
        {"in_process_load", cfg.in_process_load},
        {"requested_priority", cfg.priority},
        {"requested_priority_raw", req_prio},
        {"actual_priority_raw", act_prio},
        {"priority_supported", bool(SUCCEEDED(pchk_hr) && pchk.PriorityForTypeIsSupported)},
        {"priority_denied", false},
        {"priority_result", hex_hr(qcr_hr)},
        {"clock_source", "ID3D12CommandQueue::GetClockCalibration"},
    };
    return summarize_samples(cfg, rows, meta, t_start, t_end);
}

#ifdef HEXEN_HAS_VULKAN
Json run_vk_consumer(const Config& cfg) {
    const bool async_q = (cfg.queue == "vk-async");
    if (!async_q && cfg.queue != "vk-gfx") throw std::runtime_error("Invalid Vulkan queue: " + cfg.queue);
    VkQueueGlobalPriority req_p = VK_QUEUE_GLOBAL_PRIORITY_MEDIUM;
    if (cfg.priority == "vk-high" || cfg.priority == "high") req_p = VK_QUEUE_GLOBAL_PRIORITY_HIGH;
    else if (cfg.priority != "vk-medium" && cfg.priority != "normal")
        throw std::runtime_error("Invalid Vulkan priority (allowed: vk-medium, vk-high; NEVER REALTIME)");

    std::vector<std::function<void()>> undo;
    struct Guard {
        std::vector<std::function<void()>>& u;
        ~Guard() { while (!u.empty()) { u.back()(); u.pop_back(); } }
    } guard{undo};

    auto dll = LoadLibraryExW(L"vulkan-1.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!dll) throw std::runtime_error("vulkan-1.dll unavailable");
    auto get = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(dll, "vkGetInstanceProcAddr"));
    if (!get) throw std::runtime_error("Missing vkGetInstanceProcAddr");
#define VKCHK(call) do { VkResult r_ = (call); if (r_ != VK_SUCCESS) throw std::runtime_error(std::string(#call) + " " + std::to_string(int(r_))); } while (0)
#define VKFN(fn) auto fn = reinterpret_cast<PFN_##fn>(get(instance, #fn)); if (!fn) throw std::runtime_error(#fn)

    VkInstance instance{};
    auto vkEnumVer = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(get(nullptr, "vkEnumerateInstanceVersion"));
    uint32_t loader = VK_API_VERSION_1_2;
    if (vkEnumVer) vkEnumVer(&loader);
    auto vkCreateInstance = reinterpret_cast<PFN_vkCreateInstance>(get(nullptr, "vkCreateInstance"));
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.apiVersion = std::min(loader, uint32_t(VK_API_VERSION_1_4));
    VkInstanceCreateInfo ic{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ic.pApplicationInfo = &app;
    VKCHK(vkCreateInstance(&ic, nullptr, &instance));
    VKFN(vkDestroyInstance);
    undo.push_back([=] { vkDestroyInstance(instance, nullptr); FreeLibrary(dll); });

    VKFN(vkEnumeratePhysicalDevices);
    VKFN(vkGetPhysicalDeviceProperties2);
    VKFN(vkGetPhysicalDeviceQueueFamilyProperties);
    VKFN(vkGetPhysicalDeviceMemoryProperties);
    VKFN(vkEnumerateDeviceExtensionProperties);
    VKFN(vkCreateDevice);

    ComPtr<IDXGIFactory1> fac;
    ComPtr<IDXGIAdapter1> ad;
    DXGI_ADAPTER_DESC1 dxd{};
    hr_check(CreateDXGIFactory1(IID_PPV_ARGS(&fac)), "dxgi");
    hr_check(fac->EnumAdapters1(0, &ad), "enum ad");
    hr_check(ad->GetDesc1(&dxd), "ad desc");

    uint32_t n = 0;
    VKCHK(vkEnumeratePhysicalDevices(instance, &n, nullptr));
    std::vector<VkPhysicalDevice> pds(n);
    VKCHK(vkEnumeratePhysicalDevices(instance, &n, pds.data()));
    VkPhysicalDevice pd{};
    VkPhysicalDeviceIDProperties ident{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
    VkPhysicalDeviceDriverProperties drv{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES, &ident};
    VkPhysicalDeviceProperties2 prop2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &drv};
    for (auto d : pds) {
        vkGetPhysicalDeviceProperties2(d, &prop2);
        if (prop2.properties.vendorID == 0x5143 && ident.deviceLUIDValid &&
            std::memcmp(ident.deviceLUID, &dxd.AdapterLuid, 8) == 0 &&
            std::strcmp(drv.driverName, "Dozen") != 0) {
            pd = d;
            break;
        }
    }
    if (!pd) throw std::runtime_error("Native Qualcomm Vulkan ICD not found");
    const double ts_period_ns = prop2.properties.limits.timestampPeriod;
    uint64_t icd_luid = 0;
    std::memcpy(&icd_luid, ident.deviceLUID, 8);
    const Json vk_icd_info = {
        {"device_name", prop2.properties.deviceName},
        {"vendor_id", prop2.properties.vendorID},
        {"device_id", prop2.properties.deviceID},
        {"driver_version", prop2.properties.driverVersion},
        {"api_version", prop2.properties.apiVersion},
        {"driver_name", drv.driverName},
        {"driver_info", drv.driverInfo},
        {"luid", icd_luid},
        {"icd_kind", "native_qualcomm"},
    };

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
    if (family == UINT32_MAX) throw std::runtime_error("Requested Vulkan family missing");

    VKCHK(vkEnumerateDeviceExtensionProperties(pd, nullptr, &n, nullptr));
    std::vector<VkExtensionProperties> exts(n);
    VKCHK(vkEnumerateDeviceExtensionProperties(pd, nullptr, &n, exts.data()));
    auto has_ext = [&](const char* k) {
        return std::any_of(exts.begin(), exts.end(), [&](const auto& e) { return std::strcmp(e.extensionName, k) == 0; });
    };

    std::vector<const char*> dev_exts;
    if (has_ext("VK_KHR_global_priority") && prop2.properties.apiVersion < VK_API_VERSION_1_4)
        dev_exts.push_back("VK_KHR_global_priority");
    const bool cal_khr = has_ext("VK_KHR_calibrated_timestamps");
    const bool cal_ext = !cal_khr && has_ext("VK_EXT_calibrated_timestamps");
    if (cal_khr) dev_exts.push_back("VK_KHR_calibrated_timestamps");
    else if (cal_ext) dev_exts.push_back("VK_EXT_calibrated_timestamps");

    float local_p = 0.5f;
    VkDeviceQueueGlobalPriorityCreateInfo gpci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_GLOBAL_PRIORITY_CREATE_INFO, nullptr, req_p};
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, &gpci};
    qci.queueFamilyIndex = family;
    qci.queueCount = 1;
    qci.pQueuePriorities = &local_p;
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = uint32_t(dev_exts.size());
    dci.ppEnabledExtensionNames = dev_exts.data();
    VkDevice device{};
    VkResult cr_res = vkCreateDevice(pd, &dci, nullptr, &device);
    if (cr_res != VK_SUCCESS) {
        return {
            {"api", "vulkan"}, {"queue", cfg.queue}, {"work", cfg.work}, {"in_process_load", cfg.in_process_load},
            {"requested_priority", cfg.priority}, {"requested_priority_raw", int(req_p)},
            {"priority_denied", true}, {"vk_result", int(cr_res)}, {"valid_samples", 0},
        };
    }

    VKFN(vkGetDeviceProcAddr);
    auto vkDestroyDevice = reinterpret_cast<PFN_vkDestroyDevice>(vkGetDeviceProcAddr(device, "vkDestroyDevice"));
    auto vkDeviceWaitIdle = reinterpret_cast<PFN_vkDeviceWaitIdle>(vkGetDeviceProcAddr(device, "vkDeviceWaitIdle"));
    undo.push_back([=] { vkDeviceWaitIdle(device); vkDestroyDevice(device, nullptr); });

#define VKDFN(fn) auto fn = reinterpret_cast<PFN_##fn>(vkGetDeviceProcAddr(device, #fn)); if (!fn) throw std::runtime_error(#fn)
    VKDFN(vkGetDeviceQueue); VKDFN(vkCreateCommandPool); VKDFN(vkDestroyCommandPool);
    VKDFN(vkAllocateCommandBuffers); VKDFN(vkBeginCommandBuffer); VKDFN(vkEndCommandBuffer);
    VKDFN(vkCreateQueryPool); VKDFN(vkDestroyQueryPool); VKDFN(vkCmdResetQueryPool);
    VKDFN(vkCmdWriteTimestamp); VKDFN(vkGetQueryPoolResults);
    VKDFN(vkCreateFence); VKDFN(vkDestroyFence); VKDFN(vkWaitForFences); VKDFN(vkResetFences);
    VKDFN(vkQueueSubmit);
    VKDFN(vkCreateBuffer); VKDFN(vkDestroyBuffer); VKDFN(vkGetBufferMemoryRequirements);
    VKDFN(vkAllocateMemory); VKDFN(vkFreeMemory); VKDFN(vkBindBufferMemory); VKDFN(vkCmdCopyBuffer);

    auto vkGetCalTsKhr = cal_khr ? reinterpret_cast<PFN_vkGetCalibratedTimestampsKHR>(vkGetDeviceProcAddr(device, "vkGetCalibratedTimestampsKHR")) : nullptr;
    auto vkGetCalTsExt = cal_ext ? reinterpret_cast<PFN_vkGetCalibratedTimestampsEXT>(vkGetDeviceProcAddr(device, "vkGetCalibratedTimestampsEXT")) : nullptr;

    VkQueue queue{};
    vkGetDeviceQueue(device, family, 0, &queue);

    VkPhysicalDeviceMemoryProperties mp{};
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    auto alloc_buf = [&](VkDeviceSize sz, VkBufferUsageFlags usage, VkMemoryPropertyFlags pf) {
        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = sz; bci.usage = usage;
        VkBuffer buf{};
        VKCHK(vkCreateBuffer(device, &bci, nullptr, &buf));
        VkMemoryRequirements mr{};
        vkGetBufferMemoryRequirements(device, buf, &mr);
        for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
            if ((mr.memoryTypeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & pf) == pf) {
                VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, i};
                VkDeviceMemory mem{};
                VKCHK(vkAllocateMemory(device, &mai, nullptr, &mem));
                VKCHK(vkBindBufferMemory(device, buf, mem, 0));
                undo.push_back([=] { vkDestroyBuffer(device, buf, nullptr); vkFreeMemory(device, mem, nullptr); });
                return buf;
            }
        }
        throw std::runtime_error("VK buffer memory missing");
    };

    VkBuffer xfer_src = VK_NULL_HANDLE, xfer_dst = VK_NULL_HANDLE;
    if (cfg.work == "tiny_xfer") {
        xfer_src = alloc_buf(65536, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        xfer_dst = alloc_buf(65536, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    }

    VkCommandPoolCreateInfo cp_i{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, 0, family};
    VkCommandPool cpool{};
    VKCHK(vkCreateCommandPool(device, &cp_i, nullptr, &cpool));
    undo.push_back([=] { vkDestroyCommandPool(device, cpool, nullptr); });

    VkQueryPoolCreateInfo qp_i{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    qp_i.queryType = VK_QUERY_TYPE_TIMESTAMP;
    qp_i.queryCount = 2;
    VkQueryPool qpool{};
    VKCHK(vkCreateQueryPool(device, &qp_i, nullptr, &qpool));
    undo.push_back([=] { vkDestroyQueryPool(device, qpool, nullptr); });

    VkCommandBuffer cmd{};
    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, cpool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VKCHK(vkAllocateCommandBuffers(device, &cbai, &cmd));

    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    VKCHK(vkBeginCommandBuffer(cmd, &bi));
    vkCmdResetQueryPool(cmd, qpool, 0, 2);
    vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, qpool, 0);
    if (cfg.work == "tiny_xfer") {
        VkBufferCopy cp{0, 0, 65536};
        vkCmdCopyBuffer(cmd, xfer_src, xfer_dst, 1, &cp);
    }
    vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qpool, 1);
    VKCHK(vkEndCommandBuffer(cmd));

    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence{};
    VKCHK(vkCreateFence(device, &fci, nullptr, &fence));
    undo.push_back([=] { vkDestroyFence(device, fence, nullptr); });

    const uint32_t ts_bits = qps[family].timestampValidBits;
    const uint64_t ts_mask = (ts_bits >= 64) ? ~0ULL : ((1ULL << ts_bits) - 1ULL);
    const int64_t hz = qpc_hz();
    std::vector<double> max_devs_ms;

    auto calibrate = [&](uint64_t& dev_cal, uint64_t& qpc_cal) -> bool {
        if (!vkGetCalTsKhr && !vkGetCalTsExt) return false;
        VkCalibratedTimestampInfoKHR infos[2] = {
            {VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR, nullptr, VK_TIME_DOMAIN_DEVICE_KHR},
            {VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR, nullptr, VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR},
        };
        uint64_t ts[2]{}, max_dev = 0;
        VkResult r = vkGetCalTsKhr ? vkGetCalTsKhr(device, 2, infos, ts, &max_dev)
                                   : vkGetCalTsExt(device, 2, infos, ts, &max_dev);
        if (r != VK_SUCCESS) return false;
        dev_cal = ts[0] & ts_mask;
        qpc_cal = ts[1];
        max_devs_ms.push_back(double(max_dev) / 1e6);
        return true;
    };

    auto run_vk_probe = [&]() -> SampleRow {
        SampleRow row{};
        uint64_t dev_cal = 0, qpc_cal = 0;
        const bool have_cal = calibrate(dev_cal, qpc_cal);
        const int64_t t0 = qpc_now();
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        VKCHK(vkQueueSubmit(queue, 1, &si, fence));
        const int64_t t_after = qpc_now();
        VkResult wr = vkWaitForFences(device, 1, &fence, VK_TRUE, 1500000000ULL);
        const int64_t t_wake = qpc_now();
        row.submit_qpc = t0;
        row.submit_overhead_ms = double(t_after - t0) * 1000.0 / double(hz);
        if (wr != VK_SUCCESS) {
            row.timed_out = true;
            return row;
        }
        VKCHK(vkResetFences(device, 1, &fence));
        uint64_t gts[2]{};
        VKCHK(vkGetQueryPoolResults(device, qpool, 0, 2, sizeof(gts), gts, sizeof(uint64_t),
                                    VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
        const uint64_t gt0 = gts[0] & ts_mask;
        const uint64_t dt_exec = (gts[1] - gts[0]) & ts_mask;
        row.gpu_exec_ms = double(dt_exec) * ts_period_ns / 1e6;
        row.cpu_fence_wait_ms = double(t_wake - t0) * 1000.0 / double(hz);
        if (have_cal) {
            const uint64_t d_start = (gt0 - dev_cal) & ts_mask;
            const double start_ms_from_cal = double(d_start) * ts_period_ns / 1e6;
            const double t0_ms_from_cal = double(int64_t(t0) - int64_t(qpc_cal)) * 1000.0 / double(hz);
            row.observed_service_delay_ms = std::max(0.0, start_ms_from_cal - t0_ms_from_cal);
        } else {
            row.observed_service_delay_ms = std::max(0.0, row.cpu_fence_wait_ms - row.gpu_exec_ms);
        }
        return row;
    };

    for (int i = 0; i < 6; ++i) run_vk_probe();
    std::mt19937 rng(cfg.seed);
    std::uniform_real_distribution<double> gap_dist(cfg.min_gap_ms, cfg.max_gap_ms);
    HighResSpacer spacer;
    std::vector<SampleRow> rows;
    const int64_t t_start = qpc_now();
    const int64_t dur = int64_t(cfg.seconds * double(hz));
    while (qpc_now() - t_start < dur) {
        rows.push_back(run_vk_probe());
        spacer.sleep_ms(gap_dist(rng));
    }
    const int64_t t_end = qpc_now();

    Json meta = {
        {"api", "vulkan"},
        {"queue", cfg.queue},
        {"family", family},
        {"work", cfg.work},
        {"in_process_load", cfg.in_process_load},
        {"requested_priority", cfg.priority},
        {"requested_priority_raw", int(req_p)},
        {"actual_priority_raw", int(req_p)},
        {"priority_denied", false},
        {"vk_result", int(cr_res)},
        {"vk_icd_info", vk_icd_info},
        {"clock_source", (vkGetCalTsKhr || vkGetCalTsExt) ? "vkGetCalibratedTimestamps(DEVICE+QPC)" : "fence_wait_upper_bound"},
        {"calibration_max_deviation_ms", stats_json(max_devs_ms)},
    };
    return summarize_samples(cfg, rows, meta, t_start, t_end);
}
#endif

} // namespace

int main(int argc, char** argv) try {
    Config cfg;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--api" && i + 1 < argc) cfg.api = argv[++i];
        else if (a == "--queue" && i + 1 < argc) cfg.queue = argv[++i];
        else if (a == "--priority" && i + 1 < argc) cfg.priority = argv[++i];
        else if (a == "--work" && i + 1 < argc) cfg.work = argv[++i];
        else if (a == "--in-process-load" && i + 1 < argc) cfg.in_process_load = argv[++i];
        else if (a == "--seed" && i + 1 < argc) cfg.seed = uint32_t(std::strtoul(argv[++i], nullptr, 10));
        else if (a == "--seconds" && i + 1 < argc) cfg.seconds = std::clamp(std::atof(argv[++i]), 0.5, 30.0);
        else if (a == "--csv" && i + 1 < argc) cfg.csv_path = argv[++i];
        else throw std::runtime_error("Unknown arg: " + a);
    }
    Json out;
    if (cfg.api == "dx12") out = run_dx12_consumer(cfg);
#ifdef HEXEN_HAS_VULKAN
    else if (cfg.api == "vk") out = run_vk_consumer(cfg);
#endif
    else throw std::runtime_error("Unsupported api: " + cfg.api);
    std::cout << out.dump(2) << "\n";
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << "\n";
    return 1;
}
