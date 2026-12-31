#pragma once
// Windows-only DX12 Async Compute (WDDM Node 1) input producer for Vulkan Apex.
// Behind the platform-neutral hexen::vk_input::InputProducer interface so
// Android and Linux never include this header or any D3D12 code.

#ifdef _WIN32

#include "vk_input_producer.hpp"
#include <d3d11_4.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace hexen::vk_input {

namespace detail {

inline bool is_dx12_device_removed_hr(HRESULT hr) {
    return hr == DXGI_ERROR_DEVICE_REMOVED ||
           hr == DXGI_ERROR_DEVICE_HUNG ||
           hr == DXGI_ERROR_DEVICE_RESET ||
           hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR;
}

inline void dx_hr_check(HRESULT hr, const char* step, ID3D12Device* dev = nullptr) {
    if (FAILED(hr)) {
        bool removed = is_dx12_device_removed_hr(hr);
        if (!removed && dev) {
            const HRESULT reason = dev->GetDeviceRemovedReason();
            if (FAILED(reason)) removed = true;
        }
        char buf[160];
        std::snprintf(buf, sizeof(buf), "[vk-dx12-input] %s failed (HRESULT 0x%08lX)", step, (unsigned long)hr);
        if (removed) throw DeviceRemovedError(buf);
        throw std::runtime_error(buf);
    }
}

inline double dx_now_ms() {
    static const auto t0 = std::chrono::steady_clock::now();
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

// HLSL compute shaders matching vk_apex_proxy.comp across all modes:
//   - Separable 2-pass exact continuous box integral (csProxySepY [64,1,1] + csProxySepX [8,8,1]):
//     Used whenever all active grids use area box filtering (Uniform useAreaBox and/or Foveated
//     foveateArea). Mathematically identical to the 2D continuous box integral (<= 1 FP16 ULP,
//     ~0.00018 RMS) while eliminating 2D foveated corner wave divergence (4.5x faster on 512x288
//     foveated and 2.3x faster on 640x360 uniform on Adreno X2-90!).
//   - Single-pass fallback (csProxyVkMatch): exact 4-tap Load fallback when area filtering is off
//     (--vk-base-tier / --no-foveate-area) or mixed area/4-tap grids.
static constexpr const char kDx12VkProxyHlsl[] = R"HLSL(
cbuffer FrameCB : register(b0) {
    int2 sourceSize;
    int2 origin;
    int2 grid1;
    int2 grid2;
    int hdrMode;
    float invWhite;
    int useAreaBox;
    int foveateArea;
    float4 g1x0; float4 g1x1;
    float4 g1y0; float4 g1y1;
    float4 g2x0; float4 g2x1;
    float4 g2y0; float4 g2y1;
    float2 invTex;
    int2 sepSize;
};

Texture2D<float4> sourceTex : register(t0);
Texture2D<float4> sepTex : register(t1);
RWStructuredBuffer<uint2> outGrid : register(u0);
RWTexture2D<float4> sepOut : register(u1);
SamplerState linSamp : register(s0);

float fovAxis(float4 a0, float4 a1, float x, bool inv) {
    if (inv) x -= a0.z;
    float edge = clamp(x, a0.x, a0.y);
    float d = x - edge;
    float k = (d < 0.0) ? a1.x : a1.y;
    return edge + d / (1.0 + (inv ? -k : k) * abs(d)) + (inv ? 0.0 : a0.z);
}

// Exact continuous 2D box integral over source pixel rectangle [a.x, b.x) x [a.y, b.y)
// using hardware bilinear paired-texel taps (fallback path for mixed area/4-tap grids).
float3 sampleBoxExact(float2 a, float2 b) {
    float2 lo = clamp(a, float2(0.0, 0.0), float2(sourceSize));
    float2 hi = clamp(b, lo + 1e-4, float2(sourceSize));
    int x0 = clamp(int(floor(lo.x)), 0, sourceSize.x - 1);
    int x1 = clamp(int(floor(hi.x - 1e-5)), x0, sourceSize.x - 1);
    int y0 = clamp(int(floor(lo.y)), 0, sourceSize.y - 1);
    int y1 = clamp(int(floor(hi.y - 1e-5)), y0, sourceSize.y - 1);

    float3 acc = float3(0.0, 0.0, 0.0);
    float wTot = 0.0;
    [loop] for (int y = y0; y <= y1; y += 2) {
        float wy0 = max(0.0, min(hi.y, float(y + 1)) - max(lo.y, float(y)));
        float wy1 = (y + 1 <= y1) ? max(0.0, min(hi.y, float(y + 2)) - max(lo.y, float(y + 1))) : 0.0;
        float wys = wy0 + wy1;
        if (wys <= 0.0) continue;
        float vy = (float(origin.y) + float(y) + 0.5 + (wy1 / wys)) * invTex.y;

        float3 rowAcc = float3(0.0, 0.0, 0.0);
        float rowW = 0.0;
        [loop] for (int x = x0; x <= x1; x += 2) {
            float wx0 = max(0.0, min(hi.x, float(x + 1)) - max(lo.x, float(x)));
            float wx1 = (x + 1 <= x1) ? max(0.0, min(hi.x, float(x + 2)) - max(lo.x, float(x + 1))) : 0.0;
            float wxs = wx0 + wx1;
            if (wxs <= 0.0) continue;
            float ux = (float(origin.x) + float(x) + 0.5 + (wx1 / wxs)) * invTex.x;
            rowAcc += sourceTex.SampleLevel(linSamp, float2(ux, vy), 0).rgb * wxs;
            rowW += wxs;
        }
        acc += rowAcc * wys;
        wTot += rowW * wys;
    }
    return acc / max(wTot, 1e-6);
}

float3 percept(float3 v) {
    float3 x = max(v * invWhite, 0.0);
    float3 t = min(x, 1.0 - 0.0625 / max(x - 0.5, 0.25));
    return min(12.92 * t, 1.138 * sqrt(t) - 0.138 * t);
}

// Pass 1 of separable exact 2D box integral: vertical 1D exact box over [ly, hy) -> sepOut (sourceSize.x x totalH).
// [numthreads(64, 1, 1)]: all 64 lanes of an Adreno wave share identical yOut -> zero loop divergence & full X coalescing!
[numthreads(64, 1, 1)]
void csProxySepY(uint3 tid : SV_DispatchThreadID) {
    int sx = int(tid.x);
    int yOut = int(tid.y);
    int totalH = grid1.y + grid2.y;
    if (sx >= sourceSize.x || yOut >= totalH) return;

    bool first = (grid1.y > 0) && (yOut < grid1.y);
    int2 grid = first ? grid1 : grid2;
    int py = first ? yOut : (yOut - grid1.y);
    float4 ax1 = first ? g1x1 : g2x1;
    float4 ay0 = first ? g1y0 : g2y0;
    float4 ay1 = first ? g1y1 : g2y1;

    float ly, hy;
    if (ax1.z > 0.0 && ay1.z > 0.0) {
        int cy = clamp(py - int(ay1.w), 0, int(ay1.z) - 1);
        ly = fovAxis(ay0, ay1, float(cy), true) * float(sourceSize.y) / ay0.w;
        hy = fovAxis(ay0, ay1, float(cy) + 1.0, true) * float(sourceSize.y) / ay0.w;
    } else {
        int2 fit = min(grid, (sourceSize * grid.yx + sourceSize.yx / 2) / sourceSize.yx);
        int cy = clamp(py - (grid.y - fit.y) / 2, 0, fit.y - 1);
        float by = float(sourceSize.y) / float(fit.y);
        ly = float(cy) * by;
        hy = float(cy + 1) * by;
    }
    ly = clamp(ly, 0.0, float(sourceSize.y));
    hy = clamp(hy, ly + 1e-4, float(sourceSize.y));
    int y0 = clamp(int(floor(ly)), 0, sourceSize.y - 1);
    int y1 = clamp(int(floor(hy - 1e-5)), y0, sourceSize.y - 1);

    float ux = (float(origin.x) + float(sx) + 0.5) * invTex.x;
    float3 acc = float3(0.0, 0.0, 0.0);
    float wTot = 0.0;
    [loop] for (int y = y0; y <= y1; y += 2) {
        float wy0 = min(hy, float(y + 1)) - max(ly, float(y));
        float wy1 = (y + 1 <= y1) ? (min(hy, float(y + 2)) - max(ly, float(y + 1))) : 0.0;
        float wys = wy0 + wy1;
        float vy = (float(origin.y) + float(y) + 0.5 + wy1 / max(wys, 1e-6)) * invTex.y;
        acc += sourceTex.SampleLevel(linSamp, float2(ux, vy), 0).rgb * wys;
        wTot += wys;
    }
    sepOut[int2(sx, yOut)] = float4(acc / max(wTot, 1e-6), 1.0);
}

// Pass 2 of separable exact 2D box integral: horizontal 1D exact box over [lx, hx) from sepTex -> packed FP16 outGrid.
[numthreads(8, 8, 1)]
void csProxySepX(uint3 tid : SV_DispatchThreadID) {
    int2 id = int2(tid.xy);
    int stride = max(grid1.x, grid2.x);
    int totalH = grid1.y + grid2.y;
    if (id.x >= stride || id.y >= totalH) return;

    uint outIdx = uint(id.y) * uint(stride) + uint(id.x);
    bool first = (grid1.y > 0) && (id.y < grid1.y);
    int2 grid = first ? grid1 : grid2;
    if (first && id.x >= grid1.x) {
        outGrid[outIdx] = uint2(0, 0);
        return;
    }
    if (!first && id.x >= grid2.x) return;

    float4 ax0 = first ? g1x0 : g2x0;
    float4 ax1 = first ? g1x1 : g2x1;
    float4 ay1 = first ? g1y1 : g2y1;

    float lx, hx;
    if (ax1.z > 0.0 && ay1.z > 0.0) {
        int cx = clamp(id.x - int(ax1.w), 0, int(ax1.z) - 1);
        lx = fovAxis(ax0, ax1, float(cx), true) * float(sourceSize.x) / ax0.w;
        hx = fovAxis(ax0, ax1, float(cx) + 1.0, true) * float(sourceSize.x) / ax0.w;
    } else {
        int2 fit = min(grid, (sourceSize * grid.yx + sourceSize.yx / 2) / sourceSize.yx);
        int cx = clamp(id.x - (grid.x - fit.x) / 2, 0, fit.x - 1);
        float bx = float(sourceSize.x) / float(fit.x);
        lx = float(cx) * bx;
        hx = float(cx + 1) * bx;
    }
    lx = clamp(lx, 0.0, float(sourceSize.x));
    hx = clamp(hx, lx + 1e-4, float(sourceSize.x));
    int x0 = clamp(int(floor(lx)), 0, sourceSize.x - 1);
    int x1 = clamp(int(floor(hx - 1e-5)), x0, sourceSize.x - 1);

    float2 invSep = 1.0 / float2(max(sepSize.x, 1), max(sepSize.y, 1));
    float vy = (float(id.y) + 0.5) * invSep.y;
    float3 acc = float3(0.0, 0.0, 0.0);
    float wTot = 0.0;
    [loop] for (int x = x0; x <= x1; x += 2) {
        float wx0 = min(hx, float(x + 1)) - max(lx, float(x));
        float wx1 = (x + 1 <= x1) ? (min(hx, float(x + 2)) - max(lx, float(x + 1))) : 0.0;
        float wxs = wx0 + wx1;
        float ux = (float(x) + 0.5 + wx1 / max(wxs, 1e-6)) * invSep.x;
        acc += sepTex.SampleLevel(linSamp, float2(ux, vy), 0).rgb * wxs;
        wTot += wxs;
    }

    float3 s = acc / max(wTot, 1e-6);
    float3 outRgb = (hdrMode != 0) ? percept(s) : clamp(s, 0.0, 1.0);
    uint4 bits = f32tof16(float4(outRgb, 1.0));
    outGrid[outIdx] = uint2(bits.x | (bits.y << 16), bits.z | (bits.w << 16));
}

[numthreads(8, 8, 1)]
void csProxyVkMatch(uint3 tid : SV_DispatchThreadID) {
    int2 id = int2(tid.xy);
    int stride = max(grid1.x, grid2.x);
    int totalH = grid1.y + grid2.y;
    if (id.x >= stride || id.y >= totalH) return;

    uint outIdx = uint(id.y) * uint(stride) + uint(id.x);
    bool first = (grid1.y > 0) && (id.y < grid1.y);
    int2 grid = first ? grid1 : grid2;
    int2 p = id;
    if (first && p.x >= grid1.x) {
        outGrid[outIdx] = uint2(0, 0);
        return;
    }
    if (!first) {
        p.y -= grid1.y;
        if (p.x >= grid2.x || p.y >= grid2.y) return;
    }

    float4 ax0 = first ? g1x0 : g2x0;
    float4 ax1 = first ? g1x1 : g2x1;
    float4 ay0 = first ? g1y0 : g2y0;
    float4 ay1 = first ? g1y1 : g2y1;
    float3 s;
    if (ax1.z > 0.0 && ay1.z > 0.0) {
        int2 c = clamp(p - int2(ax1.w, ay1.w), int2(0, 0), int2(ax1.z, ay1.z) - 1);
        if (foveateArea != 0) {
            float2 a = float2(
                fovAxis(ax0, ax1, float(c.x), true) * float(sourceSize.x) / ax0.w,
                fovAxis(ay0, ay1, float(c.y), true) * float(sourceSize.y) / ay0.w
            );
            float2 b = float2(
                fovAxis(ax0, ax1, float(c.x) + 1.0, true) * float(sourceSize.x) / ax0.w,
                fovAxis(ay0, ay1, float(c.y) + 1.0, true) * float(sourceSize.y) / ay0.w
            );
            s = sampleBoxExact(a, b);
        } else {
            int2 p0 = clamp(int2(floor(float2(
                fovAxis(ax0, ax1, float(c.x) + 0.25, true) * float(sourceSize.x) / ax0.w,
                fovAxis(ay0, ay1, float(c.y) + 0.25, true) * float(sourceSize.y) / ay0.w
            ))), int2(0, 0), sourceSize - 1) + origin;
            int2 p1 = clamp(int2(floor(float2(
                fovAxis(ax0, ax1, float(c.x) + 0.75, true) * float(sourceSize.x) / ax0.w,
                fovAxis(ay0, ay1, float(c.y) + 0.75, true) * float(sourceSize.y) / ay0.w
            ))), int2(0, 0), sourceSize - 1) + origin;
            s = 0.25 * (
                sourceTex.Load(int3(p0.x, p0.y, 0)).rgb +
                sourceTex.Load(int3(p1.x, p0.y, 0)).rgb +
                sourceTex.Load(int3(p0.x, p1.y, 0)).rgb +
                sourceTex.Load(int3(p1.x, p1.y, 0)).rgb
            );
        }
    } else {
        int2 fit = min(grid, (sourceSize * grid.yx + sourceSize.yx / 2) / sourceSize.yx);
        int2 c = clamp(p - (grid - fit) / 2, int2(0, 0), fit - 1);
        if (useAreaBox != 0) {
            float2 box = float2(sourceSize) / float2(fit);
            float2 a = float2(c) * box;
            float2 b = float2(c + 1) * box;
            s = sampleBoxExact(a, b);
        } else {
            float2 invFit = 1.0 / float2(fit);
            int2 p0 = clamp(int2((float2(c) + 0.25) * invFit * float2(sourceSize)), int2(0, 0), sourceSize - 1) + origin;
            int2 p1 = clamp(int2((float2(c) + 0.75) * invFit * float2(sourceSize)), int2(0, 0), sourceSize - 1) + origin;
            s = 0.25 * (
                sourceTex.Load(int3(p0.x, p0.y, 0)).rgb +
                sourceTex.Load(int3(p1.x, p0.y, 0)).rgb +
                sourceTex.Load(int3(p0.x, p1.y, 0)).rgb +
                sourceTex.Load(int3(p1.x, p1.y, 0)).rgb
            );
        }
    }

    float3 outRgb = (hdrMode != 0) ? percept(s) : clamp(s, 0.0, 1.0);
    uint4 bits = f32tof16(float4(outRgb, 1.0));
    outGrid[outIdx] = uint2(bits.x | (bits.y << 16), bits.z | (bits.w << 16));
}
)HLSL";

struct alignas(256) FrameCBData {
    int32_t sourceSize[2];
    int32_t origin[2];
    int32_t grid1[2];
    int32_t grid2[2];
    int32_t hdrMode;
    float invWhite;
    int32_t useAreaBox;
    int32_t foveateArea;
    foveated::GpuWarp fovea;
    float invTex[2];
    int32_t sepSize[2];
};
static_assert(sizeof(FrameCBData) == 256);

struct Dx12VkProxyBlobs {
    Microsoft::WRL::ComPtr<ID3DBlob> singlePass;
    Microsoft::WRL::ComPtr<ID3DBlob> sepY;
    Microsoft::WRL::ComPtr<ID3DBlob> sepX;
};

inline Dx12VkProxyBlobs compile_dx12_vk_proxy_cs() {
    static std::mutex mu;
    static Dx12VkProxyBlobs cached;
    std::lock_guard<std::mutex> lk(mu);
    if (cached.singlePass && cached.sepY && cached.sepX) return cached;
    HMODULE dll = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    auto fn = dll ? reinterpret_cast<decltype(&D3DCompile)>(GetProcAddress(dll, "D3DCompile")) : nullptr;
    if (!fn) throw std::runtime_error("[vk-dx12-input] Missing d3dcompiler_47.dll");
    auto compile_one = [&](const char* entry) {
        Microsoft::WRL::ComPtr<ID3DBlob> blob, err;
        HRESULT hr = fn(kDx12VkProxyHlsl, sizeof(kDx12VkProxyHlsl) - 1, nullptr, nullptr, nullptr,
                        entry, "cs_5_0",
                        D3DCOMPILE_IEEE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blob, &err);
        if (FAILED(hr)) {
            std::string msg = err ? std::string(static_cast<const char*>(err->GetBufferPointer()), err->GetBufferSize()) : "";
            throw std::runtime_error(std::string("[vk-dx12-input] HLSL compile failed (") + entry + "): " + msg);
        }
        return blob;
    };
    cached.singlePass = compile_one("csProxyVkMatch");
    cached.sepY = compile_one("csProxySepY");
    cached.sepX = compile_one("csProxySepX");
    return cached;
}

class Dx12ComputeInputProducer final : public InputProducer {
public:
    Dx12ComputeInputProducer(ID3D12Device* dev, ID3D11Fence* captureFence11,
                             uint32_t compactW, uint32_t compactH,
                             ReadbackPath path,
                             bool singleInFlight = true)
        : dev_(dev), compactW_(compactW), compactH_(compactH), path_(path), singleInFlight_(singleInFlight) {
        if (!dev_ || !captureFence11 || compactW_ == 0 || compactH_ == 0) {
            throw std::runtime_error("[vk-dx12-input] Invalid init parameters");
        }
        gridBytes_ = uint64_t(compactW_) * uint64_t(compactH_) * 8ull;
        const uint64_t alignedBytes = (gridBytes_ + 255ull) & ~255ull;

        // Open shared capture fence (D3D11 -> D3D12)
        HANDLE fh = nullptr;
        dx_hr_check(captureFence11->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &fh), "CreateSharedHandle(captureFence)");
        HRESULT ohr = dev_->OpenSharedHandle(fh, IID_PPV_ARGS(&readyFence_));
        CloseHandle(fh);
        dx_hr_check(ohr, "OpenSharedHandle(readyFence)");

        dx_hr_check(dev_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&doneFence_)), "CreateFence(done)");

        // Dedicated Async Compute queue -> routes to WDDM Node 1 (independent of 3D game Node 0!)
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
        qd.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
        dx_hr_check(dev_->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue_)), "CreateCommandQueue(COMPUTE)");

        UINT64 freq = 0;
        if (SUCCEEDED(queue_->GetTimestampFrequency(&freq)) && freq > 0) {
            gpuTickMs_ = 1000.0 / double(freq);
        }

        // Check UMA support if DirectCpuVisible requested
        D3D12_FEATURE_DATA_ARCHITECTURE arch{};
        bool isUma = false, cacheCoherentUma = false;
        if (SUCCEEDED(dev_->CheckFeatureSupport(D3D12_FEATURE_ARCHITECTURE, &arch, sizeof(arch)))) {
            isUma = (arch.UMA != FALSE);
            cacheCoherentUma = (arch.CacheCoherentUMA != FALSE);
        }
        if (path_ == ReadbackPath::DirectCpuVisible && !isUma) {
            path_ = ReadbackPath::CopyReadback;
        }

        // Root signature:
        //   0: CBV (b0) FrameCB
        //   1: Descriptor table [t0 SRV (sourceTex), t1 SRV (sepTex), u0 UAV (outGrid), u1 UAV (sepOut)]
        //   Static sampler s0: linear clamp
        D3D12_DESCRIPTOR_RANGE ranges[2]{};
        ranges[0] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0};
        ranges[1] = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 2};
        D3D12_ROOT_PARAMETER params[2]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        params[0].Descriptor = {0, 0};
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable = {2, ranges};
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        D3D12_STATIC_SAMPLER_DESC samp{};
        samp.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        samp.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samp.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samp.ShaderRegister = 0;
        samp.RegisterSpace = 0;
        samp.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        D3D12_ROOT_SIGNATURE_DESC rsd{};
        rsd.NumParameters = 2;
        rsd.pParameters = params;
        rsd.NumStaticSamplers = 1;
        rsd.pStaticSamplers = &samp;
        Microsoft::WRL::ComPtr<ID3DBlob> sigBlob, errBlob;
        dx_hr_check(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sigBlob, &errBlob),
                    "D3D12SerializeRootSignature");
        dx_hr_check(dev_->CreateRootSignature(0, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(),
                    IID_PPV_ARGS(&rootSig_)), "CreateRootSignature");

        auto csBlobs = compile_dx12_vk_proxy_cs();
        auto mk_pso = [&](ID3DBlob* blob, Microsoft::WRL::ComPtr<ID3D12PipelineState>& out, const char* what) {
            D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
            psoDesc.pRootSignature = rootSig_.Get();
            psoDesc.CS = {blob->GetBufferPointer(), blob->GetBufferSize()};
            dx_hr_check(dev_->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(&out)), what);
        };
        mk_pso(csBlobs.singlePass.Get(), pso_, "CreateComputePipelineState(single)");
        mk_pso(csBlobs.sepY.Get(), psoSepY_, "CreateComputePipelineState(sepY)");
        mk_pso(csBlobs.sepX.Get(), psoSepX_, "CreateComputePipelineState(sepX)");

        // Descriptor heap: 3 slots x 4 descriptors ([0]=t0 src, [1]=t1 sepSRV, [2]=u0 outGrid, [3]=u1 sepUAV)
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.NumDescriptors = 12;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        dx_hr_check(dev_->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&descHeap_)), "CreateDescriptorHeap");
        descStride_ = dev_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

        // Timestamp query heap (2 timestamps x 3 slots) + 48-byte readback buffer
        if (gpuTickMs_ > 0.0) {
            D3D12_QUERY_HEAP_DESC qhd{};
            qhd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
            qhd.Count = 6;
            if (SUCCEEDED(dev_->CreateQueryHeap(&qhd, IID_PPV_ARGS(&tsHeap_)))) {
                D3D12_HEAP_PROPERTIES rhp{};
                rhp.Type = D3D12_HEAP_TYPE_READBACK;
                D3D12_RESOURCE_DESC rrd{};
                rrd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                rrd.Width = 6 * sizeof(uint64_t);
                rrd.Height = 1; rrd.DepthOrArraySize = 1; rrd.MipLevels = 1;
                rrd.SampleDesc.Count = 1; rrd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                if (SUCCEEDED(dev_->CreateCommittedResource(&rhp, D3D12_HEAP_FLAG_NONE, &rrd,
                                D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&tsReadback_)))) {
                    D3D12_RANGE rr{0, 6 * sizeof(uint64_t)};
                    tsReadback_->Map(0, &rr, reinterpret_cast<void**>(&tsMapped_));
                }
            }
        }

        const uint32_t numElems = compactW_ * compactH_;
        for (int i = 0; i < 3; ++i) {
            auto& s = slots_[i];
            dx_hr_check(dev_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE, IID_PPV_ARGS(&s.alloc)),
                        "CreateCommandAllocator");
            dx_hr_check(dev_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COMPUTE, s.alloc.Get(), pso_.Get(),
                        IID_PPV_ARGS(&s.list)), "CreateCommandList");
            dx_hr_check(s.list->Close(), "Close(init)");

            // Constant buffer (256 bytes UPLOAD)
            {
                D3D12_HEAP_PROPERTIES uhp{};
                uhp.Type = D3D12_HEAP_TYPE_UPLOAD;
                D3D12_RESOURCE_DESC crd{};
                crd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                crd.Width = sizeof(FrameCBData);
                crd.Height = 1; crd.DepthOrArraySize = 1; crd.MipLevels = 1;
                crd.SampleDesc.Count = 1; crd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                dx_hr_check(dev_->CreateCommittedResource(&uhp, D3D12_HEAP_FLAG_NONE, &crd,
                            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&s.cb)), "CreateCB");
                D3D12_RANGE emptyR{0, 0};
                dx_hr_check(s.cb->Map(0, &emptyR, &s.cbMapped), "Map(CB)");
            }

            // Output buffer(s)
            if (path_ == ReadbackPath::DirectCpuVisible) {
                D3D12_HEAP_PROPERTIES chp{};
                chp.Type = D3D12_HEAP_TYPE_CUSTOM;
                chp.CPUPageProperty = cacheCoherentUma ? D3D12_CPU_PAGE_PROPERTY_WRITE_BACK : D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE;
                chp.MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
                D3D12_RESOURCE_DESC brd{};
                brd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                brd.Width = alignedBytes;
                brd.Height = 1; brd.DepthOrArraySize = 1; brd.MipLevels = 1;
                brd.SampleDesc.Count = 1; brd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                brd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                HRESULT chr = dev_->CreateCommittedResource(&chp, D3D12_HEAP_FLAG_NONE, &brd,
                              D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&s.uavBuf));
                if (FAILED(chr) && chp.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_BACK) {
                    chp.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE;
                    chr = dev_->CreateCommittedResource(&chp, D3D12_HEAP_FLAG_NONE, &brd,
                          D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&s.uavBuf));
                }
                if (FAILED(chr)) {
                    // Clean fallback to CopyReadback if driver refuses CUSTOM UAV heap
                    path_ = ReadbackPath::CopyReadback;
                } else {
                    D3D12_RANGE rr{0, SIZE_T(gridBytes_)};
                    dx_hr_check(s.uavBuf->Map(0, &rr, &s.hostPtr), "Map(directUAV)");
                }
            }
            if (path_ == ReadbackPath::CopyReadback) {
                D3D12_HEAP_PROPERTIES dhp{};
                dhp.Type = D3D12_HEAP_TYPE_DEFAULT;
                D3D12_RESOURCE_DESC brd{};
                brd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                brd.Width = alignedBytes;
                brd.Height = 1; brd.DepthOrArraySize = 1; brd.MipLevels = 1;
                brd.SampleDesc.Count = 1; brd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                brd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                dx_hr_check(dev_->CreateCommittedResource(&dhp, D3D12_HEAP_FLAG_NONE, &brd,
                            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&s.uavBuf)), "CreateUAV");

                D3D12_HEAP_PROPERTIES rhp{};
                rhp.Type = D3D12_HEAP_TYPE_READBACK;
                brd.Flags = D3D12_RESOURCE_FLAG_NONE;
                dx_hr_check(dev_->CreateCommittedResource(&rhp, D3D12_HEAP_FLAG_NONE, &brd,
                            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&s.rbBuf)), "CreateReadback");
                D3D12_RANGE rr{0, SIZE_T(gridBytes_)};
                dx_hr_check(s.rbBuf->Map(0, &rr, &s.hostPtr), "Map(readback)");
            }

            // Create static UAV descriptor at slot * 4 + 2 (u0 = outGrid)
            D3D12_CPU_DESCRIPTOR_HANDLE uavH = descHeap_->GetCPUDescriptorHandleForHeapStart();
            uavH.ptr += SIZE_T(descStride_) * (size_t(i) * 4u + 2u);
            D3D12_UNORDERED_ACCESS_VIEW_DESC uavd{};
            uavd.Format = DXGI_FORMAT_UNKNOWN;
            uavd.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            uavd.Buffer.FirstElement = 0;
            uavd.Buffer.NumElements = numElems;
            uavd.Buffer.StructureByteStride = 8;
            dev_->CreateUnorderedAccessView(s.uavBuf.Get(), nullptr, &uavd, uavH);

            // Initialize t1 (sepTex SRV) & u1 (sepOut UAV) with valid null descriptors until ensureSepTexture()
            D3D12_CPU_DESCRIPTOR_HANDLE nullSrvH = descHeap_->GetCPUDescriptorHandleForHeapStart();
            nullSrvH.ptr += SIZE_T(descStride_) * (size_t(i) * 4u + 1u);
            D3D12_SHADER_RESOURCE_VIEW_DESC nsrv{};
            nsrv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            nsrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            nsrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            nsrv.Texture2D.MipLevels = 1;
            dev_->CreateShaderResourceView(nullptr, &nsrv, nullSrvH);

            D3D12_CPU_DESCRIPTOR_HANDLE nullUavH = descHeap_->GetCPUDescriptorHandleForHeapStart();
            nullUavH.ptr += SIZE_T(descStride_) * (size_t(i) * 4u + 3u);
            D3D12_UNORDERED_ACCESS_VIEW_DESC nuav{};
            nuav.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            nuav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            dev_->CreateUnorderedAccessView(nullptr, nullptr, &nuav, nullUavH);
        }
    }

    ~Dx12ComputeInputProducer() override {
        stopTestDelayThread();
        drain();
        for (auto& s : slots_) {
            if (s.cb && s.cbMapped) { s.cb->Unmap(0, nullptr); s.cbMapped = nullptr; }
            if (s.rbBuf && s.hostPtr) { s.rbBuf->Unmap(0, nullptr); s.hostPtr = nullptr; }
            else if (s.uavBuf && s.hostPtr && path_ == ReadbackPath::DirectCpuVisible) {
                s.uavBuf->Unmap(0, nullptr); s.hostPtr = nullptr;
            }
        }
        if (tsReadback_ && tsMapped_) { tsReadback_->Unmap(0, nullptr); tsMapped_ = nullptr; }
    }

    bool submit(int slotIdx, void* native_tex, const FrameDesc& desc,
                uint64_t& out_ticket, bool& out_wait_skipped) override {
        out_ticket = 0;
        out_wait_skipped = false;
        if (slotIdx < 0 || slotIdx >= 3 || !native_tex) return false;
        auto* srcRes = static_cast<ID3D12Resource*>(native_tex);
        auto& s = slots_[slotIdx];

        // Non-blocking busy check: allow at most ONE unfinished DX12 job (when singleInFlight_),
        // and never block up to 2000 ms waiting on a slot allocator!
        const uint64_t doneVal = doneFence_->GetCompletedValue();
        if (doneVal == UINT64_MAX) throw DeviceRemovedError("[vk-dx12-input] DX12 device removed");
        if ((singleInFlight_ && nextTicket_ > 0 && doneVal < nextTicket_) ||
            (s.ticket > 0 && doneVal < s.ticket)) {
            std::lock_guard<std::mutex> lk(statsMu_);
            ++stats_.busy_skips;
            return false;
        }

        // Determine whether all active grids use area box filtering -> 2-pass exact separable path!
        const bool g1Active = (desc.grid1W > 0 && desc.grid1H > 0);
        const bool g1Fov = g1Active && (desc.fovea.g1_x.active() && desc.fovea.g1_y.active());
        const bool g2Fov = (desc.fovea.g2_x.active() && desc.fovea.g2_y.active());
        const bool g1UsesArea = !g1Active || (g1Fov ? desc.foveateArea : desc.useAreaBox);
        const bool g2UsesArea = (g2Fov ? desc.foveateArea : desc.useAreaBox);
        const uint32_t totalGridH = uint32_t(std::max(0, desc.grid1H) + std::max(0, desc.grid2H));
        const bool useSeparable = g1UsesArea && g2UsesArea &&
                                  desc.width > 0 && desc.height > 0 &&
                                  totalGridH > 0 && totalGridH <= compactH_;
        if (useSeparable) {
            ensureSepTexture(uint32_t(desc.width));
        }

        // Update SRV descriptor at slotIdx * 4 + 0 (t0 = sourceTex)
        D3D12_CPU_DESCRIPTOR_HANDLE srvH = descHeap_->GetCPUDescriptorHandleForHeapStart();
        srvH.ptr += SIZE_T(descStride_) * (size_t(slotIdx) * 4u);
        D3D12_RESOURCE_DESC srd = srcRes->GetDesc();
        D3D12_SHADER_RESOURCE_VIEW_DESC srvd{};
        srvd.Format = srd.Format;
        srvd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srvd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srvd.Texture2D.MipLevels = 1;
        dev_->CreateShaderResourceView(srcRes, &srvd, srvH);

        // Fill CB (including precomputed invTex and separable intermediate dims)
        FrameCBData cb{};
        cb.sourceSize[0] = desc.width;
        cb.sourceSize[1] = desc.height;
        cb.origin[0] = desc.originX;
        cb.origin[1] = desc.originY;
        cb.grid1[0] = desc.grid1W;
        cb.grid1[1] = desc.grid1H;
        cb.grid2[0] = desc.grid2W;
        cb.grid2[1] = desc.grid2H;
        cb.hdrMode = desc.hdr ? 1 : 0;
        cb.invWhite = 1.0f / std::max(desc.white, 1e-4f);
        cb.useAreaBox = desc.useAreaBox ? 1 : 0;
        cb.foveateArea = desc.foveateArea ? 1 : 0;
        cb.fovea = desc.fovea;
        cb.invTex[0] = 1.0f / float(std::max<UINT64>(1u, srd.Width));
        cb.invTex[1] = 1.0f / float(std::max<UINT>(1u, srd.Height));
        cb.sepSize[0] = int32_t(sepW_);
        cb.sepSize[1] = int32_t(sepH_);
        std::memcpy(s.cbMapped, &cb, sizeof(cb));

        dx_hr_check(s.alloc->Reset(), "CommandAllocator::Reset", dev_);
        dx_hr_check(s.list->Reset(s.alloc.Get(), useSeparable ? psoSepY_.Get() : pso_.Get()), "CommandList::Reset", dev_);

        ID3D12DescriptorHeap* heaps[1] = {descHeap_.Get()};
        s.list->SetDescriptorHeaps(1, heaps);
        s.list->SetComputeRootSignature(rootSig_.Get());
        s.list->SetComputeRootConstantBufferView(0, s.cb->GetGPUVirtualAddress());
        D3D12_GPU_DESCRIPTOR_HANDLE gpuH = descHeap_->GetGPUDescriptorHandleForHeapStart();
        gpuH.ptr += SIZE_T(descStride_) * (size_t(slotIdx) * 4u);
        s.list->SetComputeRootDescriptorTable(1, gpuH);

        if (tsHeap_) {
            s.list->EndQuery(tsHeap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, UINT(slotIdx * 2));
        }

        // Transition source COMMON -> NON_PIXEL_SHADER_RESOURCE (+ sepTex COMMON -> UAV when separable)
        D3D12_RESOURCE_BARRIER bIn[2]{};
        UINT bInCnt = 1;
        bIn[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        bIn[0].Transition = {srcRes, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                             D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
        if (useSeparable) {
            bIn[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            bIn[1].Transition = {sepTex_.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                 D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
            bInCnt = 2;
        }
        s.list->ResourceBarrier(bInCnt, bIn);

        if (useSeparable) {
            s.list->Dispatch((uint32_t(desc.width) + 63u) / 64u, totalGridH, 1u);
            D3D12_RESOURCE_BARRIER bMid{};
            bMid.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            bMid.Transition = {sepTex_.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                               D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
            s.list->ResourceBarrier(1, &bMid);
            s.list->SetPipelineState(psoSepX_.Get());
            s.list->Dispatch((compactW_ + 7u) / 8u, (compactH_ + 7u) / 8u, 1u);
        } else {
            s.list->Dispatch((compactW_ + 7u) / 8u, (compactH_ + 7u) / 8u, 1u);
        }

        // Transition source (and sepTex) back to COMMON for Vulkan draw / WGC
        D3D12_RESOURCE_BARRIER bOut[3]{};
        UINT bOutCnt = 1;
        bOut[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        bOut[0].Transition = {srcRes, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                              D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON};
        if (useSeparable) {
            bOut[bOutCnt].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            bOut[bOutCnt].Transition = {sepTex_.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON};
            ++bOutCnt;
        }
        if (path_ == ReadbackPath::CopyReadback) {
            bOut[bOutCnt].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            bOut[bOutCnt].Transition = {s.uavBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
            ++bOutCnt;
        }
        s.list->ResourceBarrier(bOutCnt, bOut);

        if (path_ == ReadbackPath::CopyReadback) {
            s.list->CopyBufferRegion(s.rbBuf.Get(), 0, s.uavBuf.Get(), 0, gridBytes_);
            D3D12_RESOURCE_BARRIER bRestore{};
            bRestore.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            bRestore.Transition = {s.uavBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                   D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
            s.list->ResourceBarrier(1, &bRestore);
        }

        if (tsHeap_ && tsReadback_) {
            s.list->EndQuery(tsHeap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, UINT(slotIdx * 2 + 1));
            s.list->ResolveQueryData(tsHeap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP,
                                     UINT(slotIdx * 2), 2, tsReadback_.Get(),
                                     UINT64(slotIdx * 2) * sizeof(uint64_t));
        }
        dx_hr_check(s.list->Close(), "CommandList::Close", dev_);

        // Skip capture fence wait if D3D11 already retired captureFenceValue!
        bool waitCap = (desc.captureFenceValue > 0);
        if (waitCap && desc.skipWaitIfSignaled) {
            const uint64_t doneCap = readyFence_->GetCompletedValue();
            if (doneCap == UINT64_MAX) throw DeviceRemovedError("[vk-dx12-input] Capture device removed");
            if (doneCap >= desc.captureFenceValue) {
                waitCap = false;
                out_wait_skipped = true;
            }
        }
        if (waitCap) {
            dx_hr_check(queue_->Wait(readyFence_.Get(), desc.captureFenceValue), "Queue::Wait(readyFence)", dev_);
        }
        const uint64_t delayMs = testDelayMs_.load(std::memory_order_acquire);
        if (delayMs > 0) {
            ensureTestDelayFence();
            const uint64_t dval = ++testDelaySeq_;
            dx_hr_check(queue_->Wait(testDelayFence_.Get(), dval), "Queue::Wait(testDelayFence)", dev_);
            scheduleTestDelaySignal(dval, dx_now_ms() + double(delayMs));
        }

        ID3D12CommandList* cmdLists[1] = {s.list.Get()};
        const double submitMs = dx_now_ms();
        queue_->ExecuteCommandLists(1, cmdLists);
        const uint64_t ticket = ++nextTicket_;
        dx_hr_check(queue_->Signal(doneFence_.Get(), ticket), "Queue::Signal(doneFence)", dev_);

        s.ticket = ticket;
        s.submitWallMs = submitMs;
        s.waitSkipped = out_wait_skipped;
        out_ticket = ticket;
        {
            std::lock_guard<std::mutex> lk(statsMu_);
            s.recordedCompletion = false;
            ++stats_.submits;
            if (out_wait_skipped) ++stats_.waits_skipped;
            else if (desc.captureFenceValue > 0) ++stats_.waits_issued;
        }
        return true;
    }

    bool poll(int slotIdx, uint64_t ticket, ProducedSlot& out,
              bool after_present_wait = false) override {
        if (slotIdx < 0 || slotIdx >= 3 || ticket == 0) return false;
        auto& s = slots_[slotIdx];
        if (s.ticket != ticket) return false;
        const uint64_t completed = doneFence_->GetCompletedValue();
        if (completed == UINT64_MAX) throw DeviceRemovedError("[vk-dx12-input] DX12 device removed");
        if (completed < ticket) return false;
        fillProduced(slotIdx, out, after_present_wait);
        return true;
    }

    bool wait(int slotIdx, uint64_t ticket, uint64_t timeout_ms, ProducedSlot& out,
              bool count_timeout = true, bool after_present_wait = false) override {
        if (slotIdx < 0 || slotIdx >= 3 || ticket == 0) return false;
        auto& s = slots_[slotIdx];
        if (s.ticket != ticket) return false;
        const uint64_t completed = doneFence_->GetCompletedValue();
        if (completed == UINT64_MAX) throw DeviceRemovedError("[vk-dx12-input] DX12 device removed");
        if (completed < ticket) {
            // One auto-reset event per waiting thread, no mutex held while blocked,
            // and fence value re-checked after every wake so a prior timed-out job's
            // SetEventOnCompletion can never falsely satisfy a newer ticket.
            struct ThreadEvent {
                HANDLE h = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                ~ThreadEvent() { if (h) CloseHandle(h); }
            };
            thread_local ThreadEvent ev;
            if (!ev.h) throw std::runtime_error("[vk-dx12-input] CreateEventW(thread_local) failed");
            ResetEvent(ev.h);
            const double deadline = dx_now_ms() + double(std::min<uint64_t>(timeout_ms, 60000ull));
            dx_hr_check(doneFence_->SetEventOnCompletion(ticket, ev.h), "SetEventOnCompletion", dev_);
            for (;;) {
                const uint64_t v = doneFence_->GetCompletedValue();
                if (v == UINT64_MAX) throw DeviceRemovedError("[vk-dx12-input] DX12 device removed");
                if (v >= ticket) break;
                const double left = deadline - dx_now_ms();
                if (left <= 0.0) {
                    if (count_timeout) {
                        std::lock_guard<std::mutex> lk(statsMu_);
                        ++stats_.timeouts;
                    }
                    return false;
                }
                const DWORD waitMs = DWORD(std::max(1.0, std::ceil(left)));
                const DWORD wr = WaitForSingleObject(ev.h, waitMs);
                if (wr == WAIT_FAILED) {
                    throw std::runtime_error("[vk-dx12-input] WaitForSingleObject failed");
                }
            }
        }
        fillProduced(slotIdx, out, after_present_wait);
        return true;
    }

    bool has_unfinished_job() const override {
        if (!doneFence_ || nextTicket_ == 0) return false;
        const uint64_t v = doneFence_->GetCompletedValue();
        if (v == UINT64_MAX) return false;
        return v < nextTicket_;
    }

    bool is_ticket_done(uint64_t ticket) const override {
        if (ticket == 0 || !doneFence_) return true;
        const uint64_t v = doneFence_->GetCompletedValue();
        if (v == UINT64_MAX) return true;
        return v >= ticket;
    }

    void set_test_delay_ms(uint64_t delay_ms) override {
        testDelayMs_.store(delay_ms, std::memory_order_release);
    }

    void set_force_fallback_timer(bool force) override {
        forceFallbackTimer_.store(force, std::memory_order_release);
    }

    void drain() noexcept override {
        if (!doneFence_ || nextTicket_ == 0) return;
        const uint64_t target = nextTicket_;
        const uint64_t cur = doneFence_->GetCompletedValue();
        if (cur == UINT64_MAX || cur >= target) return;
        HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!ev) return;
        const double deadline = dx_now_ms() + 2000.0;
        if (SUCCEEDED(doneFence_->SetEventOnCompletion(target, ev))) {
            for (;;) {
                const uint64_t v = doneFence_->GetCompletedValue();
                if (v == UINT64_MAX || v >= target) break;
                const double left = deadline - dx_now_ms();
                if (left <= 0.0) break;
                if (WaitForSingleObject(ev, DWORD(std::max(1.0, std::ceil(left)))) == WAIT_FAILED) break;
            }
        }
        CloseHandle(ev);
    }

    ReadbackPath readback_path() const override { return path_; }

    Stats fast_stats() const override {
        std::lock_guard<std::mutex> lk(statsMu_);
        return stats_;
    }

    Stats stats() const override {
        Stats out{};
        std::vector<double> svcCopy;
        std::vector<double> gpuCopy;
        {
            std::lock_guard<std::mutex> lk(statsMu_);
            out = stats_;
            svcCopy = serviceSamples_;
            gpuCopy = gpuSamples_;
        }
        auto pct_pair = [](std::vector<double>& vals, double& p50, double& p95) {
            if (vals.empty()) { p50 = 0.0; p95 = 0.0; return; }
            std::sort(vals.begin(), vals.end());
            auto at = [&](double q) -> double {
                const size_t idx = std::min(vals.size() - 1,
                                            size_t(std::ceil(q * double(vals.size()))) - 1);
                return vals[idx];
            };
            p50 = at(0.50);
            p95 = at(0.95);
        };
        if (!svcCopy.empty()) pct_pair(svcCopy, out.service_ms_p50, out.service_ms_p95);
        if (!gpuCopy.empty()) pct_pair(gpuCopy, out.gpu_ms_p50, out.gpu_ms_p95);
        return out;
    }

    void seed_timing_samples_for_test(size_t count) override {
        std::lock_guard<std::mutex> lk(statsMu_);
        const size_t n = std::min(count, kMaxTimingSamples);
        serviceSamples_.clear();
        gpuSamples_.clear();
        serviceSamples_.reserve(n);
        gpuSamples_.reserve(n);
        uint32_t rng = 0x13579BDFu;
        for (size_t i = 0; i < n; ++i) {
            rng = rng * 1664525u + 1013904223u;
            const double svc = 1.0 + double(rng & 0xFFFu) * (15.0 / 4095.0);
            rng = rng * 1664525u + 1013904223u;
            const double gpu = 0.5 + double(rng & 0xFFFu) * (4.0 / 4095.0);
            serviceSamples_.push_back(svc);
            gpuSamples_.push_back(gpu);
        }
        serviceWriteIdx_ = n;
        gpuWriteIdx_ = n;
        if (n > 0) {
            stats_.last_service_ms = serviceSamples_.back();
            stats_.last_gpu_ms = gpuSamples_.back();
            stats_.service_samples = std::max<uint64_t>(stats_.service_samples, uint64_t(n));
        }
    }

private:
    static constexpr size_t kMaxTimingSamples = 4096;

    void fillProduced(int slotIdx, ProducedSlot& out, bool afterPresentWait) {
        auto& s = slots_[slotIdx];
        double gpuMs = 0.0;
        uint64_t gpuStart = 0;
        uint64_t gpuEnd = 0;
        if (tsMapped_ && gpuTickMs_ > 0.0) {
            gpuStart = tsMapped_[slotIdx * 2 + 0];
            gpuEnd = tsMapped_[slotIdx * 2 + 1];
            if (gpuEnd >= gpuStart) {
                const double d = double(gpuEnd - gpuStart) * gpuTickMs_;
                if (d >= 0.0 && d < 200.0) gpuMs = d;
            }
        }
        double svcMs = 0.0;
        bool usedGpuStamp = false;
        bool validForBackoff = false;
        {
            std::lock_guard<std::mutex> lk(statsMu_);
            if (!s.recordedCompletion) {
                s.recordedCompletion = true;
                double doneMs = dx_now_ms();
                // r35 Step 3: Time the GPU's end timestamp mapped to CPU wall clock via
                // GetClockCalibration(), NOT the first CPU look (which can lag behind a FIFO present wait).
                if (!forceFallbackTimer_.load(std::memory_order_acquire) &&
                    tsMapped_ && gpuTickMs_ > 0.0 && gpuEnd >= gpuStart && gpuEnd != 0) {
                    UINT64 gpuNow = 0, cpuNow = 0;
                    if (SUCCEEDED(queue_->GetClockCalibration(&gpuNow, &cpuNow))) {
                        LARGE_INTEGER qn{}, qf{};
                        QueryPerformanceCounter(&qn);
                        QueryPerformanceFrequency(&qf);
                        const double nowSample = dx_now_ms();
                        const double calMs =
                            nowSample - double(qn.QuadPart - LONGLONG(cpuNow)) * 1000.0 / double(qf.QuadPart);
                        const double endMs = calMs - double(int64_t(gpuNow - gpuEnd)) * gpuTickMs_;
                        // Allow small cross-domain calibration jitter (+/- 0.75 ms) and clamp into [submitWallMs, doneMs].
                        if (endMs >= (s.submitWallMs - 0.75) && endMs <= (doneMs + 0.75)) {
                            doneMs = std::clamp(endMs, s.submitWallMs, doneMs);
                            usedGpuStamp = true;
                        }
                    }
                }
                svcMs = std::max(0.0, doneMs - s.submitWallMs);
                // Fallback CPU first-look samples taken after a FIFO present wait are polluted by
                // the wait duration and MUST NOT feed Dx12ServiceBackoff or service percentiles!
                validForBackoff = usedGpuStamp || !afterPresentWait;
                s.recordedServiceMs = svcMs;
                s.recordedUsedGpuStamp = usedGpuStamp;
                s.recordedValidForBackoff = validForBackoff;
                stats_.last_gpu_ms = gpuMs;
                if (gpuMs > 0.0) {
                    if (gpuSamples_.size() < kMaxTimingSamples) {
                        gpuSamples_.push_back(gpuMs);
                    } else {
                        gpuSamples_[gpuWriteIdx_ % kMaxTimingSamples] = gpuMs;
                    }
                    ++gpuWriteIdx_;
                }
                if (usedGpuStamp) {
                    ++stats_.service_gpu_stamp_samples;
                } else {
                    ++stats_.service_fallback_samples;
                    if (afterPresentWait) ++stats_.service_fallback_post_wait_samples;
                }
                if (validForBackoff && svcMs < 500.0) {
                    stats_.last_service_ms = svcMs;
                    ++stats_.service_samples;
                    stats_.last_backoff_service_ms = svcMs;
                    ++stats_.backoff_service_samples;
                    if (serviceSamples_.size() < kMaxTimingSamples) {
                        serviceSamples_.push_back(svcMs);
                    } else {
                        serviceSamples_[serviceWriteIdx_ % kMaxTimingSamples] = svcMs;
                    }
                    ++serviceWriteIdx_;
                }
            } else {
                svcMs = s.recordedServiceMs;
                usedGpuStamp = s.recordedUsedGpuStamp;
                validForBackoff = s.recordedValidForBackoff;
            }
        }
        out.slot = slotIdx;
        out.ticket = s.ticket;
        out.host_rgba16f = s.hostPtr;
        out.pitch_bytes = size_t(compactW_) * 8u;
        out.submit_wall_ms = s.submitWallMs;
        out.gpu_exec_ms = gpuMs;
        out.service_ms = svcMs;
        out.service_used_gpu_stamp = usedGpuStamp;
        out.service_valid_for_backoff = validForBackoff;
        out.wait_skipped = s.waitSkipped;
    }

    struct Slot {
        Microsoft::WRL::ComPtr<ID3D12CommandAllocator> alloc;
        Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
        Microsoft::WRL::ComPtr<ID3D12Resource> cb;
        void* cbMapped = nullptr;
        Microsoft::WRL::ComPtr<ID3D12Resource> uavBuf;
        Microsoft::WRL::ComPtr<ID3D12Resource> rbBuf;
        void* hostPtr = nullptr;
        uint64_t ticket = 0;
        double submitWallMs = 0.0;
        bool waitSkipped = false;
        bool recordedCompletion = false;
        double recordedServiceMs = 0.0;
        bool recordedUsedGpuStamp = false;
        bool recordedValidForBackoff = false;
    };

    void ensureTestDelayFence() {
        if (testDelayFence_) return;
        dx_hr_check(dev_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&testDelayFence_)), "CreateFence(testDelay)", dev_);
        testDelayThread_ = std::thread([this]() {
            std::unique_lock<std::mutex> lk(testDelayMu_);
            for (;;) {
                if (testDelayQueue_.empty()) {
                    if (testDelayStop_) break;
                    testDelayCv_.wait(lk, [&]() { return testDelayStop_ || !testDelayQueue_.empty(); });
                    continue;
                }
                const auto next = testDelayQueue_.front();
                const double rem = next.dueMs - dx_now_ms();
                if (rem > 0.5 && !testDelayStop_) {
                    testDelayCv_.wait_for(lk, std::chrono::milliseconds(std::max<int64_t>(1, int64_t(std::ceil(rem)))));
                    continue;
                }
                testDelayQueue_.pop_front();
                lk.unlock();
                if (testDelayFence_) (void)testDelayFence_->Signal(next.val);
                lk.lock();
            }
        });
    }

    void scheduleTestDelaySignal(uint64_t val, double dueMs) {
        {
            std::lock_guard<std::mutex> lk(testDelayMu_);
            testDelayQueue_.push_back({val, dueMs});
        }
        testDelayCv_.notify_one();
    }

    void stopTestDelayThread() noexcept {
        if (!testDelayThread_.joinable()) return;
        {
            std::lock_guard<std::mutex> lk(testDelayMu_);
            testDelayStop_ = true;
            // Signal every pending test-delay fence immediately so drain() never hangs on shutdown!
            while (!testDelayQueue_.empty()) {
                const uint64_t v = testDelayQueue_.front().val;
                testDelayQueue_.pop_front();
                if (testDelayFence_) (void)testDelayFence_->Signal(v);
            }
        }
        testDelayCv_.notify_all();
        testDelayThread_.join();
    }

    struct DelayItem {
        uint64_t val = 0;
        double dueMs = 0.0;
    };

    ID3D12Device* dev_ = nullptr; // borrowed from Vulkan Apex interop device
    uint32_t compactW_ = 0, compactH_ = 0;
    uint64_t gridBytes_ = 0;
    ReadbackPath path_ = ReadbackPath::CopyReadback;
    bool singleInFlight_ = true;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue_;
    Microsoft::WRL::ComPtr<ID3D12Fence> readyFence_;
    Microsoft::WRL::ComPtr<ID3D12Fence> doneFence_;
    Microsoft::WRL::ComPtr<ID3D12Fence> testDelayFence_;
    std::atomic<uint64_t> testDelayMs_{0};
    std::atomic<bool> forceFallbackTimer_{false};
    uint64_t testDelaySeq_ = 0;
    std::mutex testDelayMu_;
    std::condition_variable testDelayCv_;
    std::deque<DelayItem> testDelayQueue_;
    bool testDelayStop_ = false;
    std::thread testDelayThread_;
    void ensureSepTexture(uint32_t w) {
        if (sepTex_ && sepW_ == w && sepH_ == compactH_) return;
        if (sepTex_) drain();
        sepTex_.Reset();
        D3D12_HEAP_PROPERTIES dhp{};
        dhp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC td{};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = w;
        td.Height = compactH_;
        td.DepthOrArraySize = 1;
        td.MipLevels = 1;
        td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        td.SampleDesc.Count = 1;
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        dx_hr_check(dev_->CreateCommittedResource(&dhp, D3D12_HEAP_FLAG_NONE, &td,
                    D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&sepTex_)),
                    "CreateSepTex", dev_);
        sepW_ = w;
        sepH_ = compactH_;

        D3D12_SHADER_RESOURCE_VIEW_DESC srvd{};
        srvd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        srvd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srvd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srvd.Texture2D.MipLevels = 1;

        D3D12_UNORDERED_ACCESS_VIEW_DESC uavd{};
        uavd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        uavd.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;

        for (int i = 0; i < 3; ++i) {
            D3D12_CPU_DESCRIPTOR_HANDLE srvH = descHeap_->GetCPUDescriptorHandleForHeapStart();
            srvH.ptr += SIZE_T(descStride_) * (size_t(i) * 4u + 1u);
            dev_->CreateShaderResourceView(sepTex_.Get(), &srvd, srvH);

            D3D12_CPU_DESCRIPTOR_HANDLE uavH = descHeap_->GetCPUDescriptorHandleForHeapStart();
            uavH.ptr += SIZE_T(descStride_) * (size_t(i) * 4u + 3u);
            dev_->CreateUnorderedAccessView(sepTex_.Get(), nullptr, &uavd, uavH);
        }
    }

    Microsoft::WRL::ComPtr<ID3D12RootSignature> rootSig_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pso_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> psoSepY_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> psoSepX_;
    Microsoft::WRL::ComPtr<ID3D12Resource> sepTex_;
    uint32_t sepW_ = 0, sepH_ = 0;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> descHeap_;
    UINT descStride_ = 0;
    Microsoft::WRL::ComPtr<ID3D12QueryHeap> tsHeap_;
    Microsoft::WRL::ComPtr<ID3D12Resource> tsReadback_;
    uint64_t* tsMapped_ = nullptr;
    double gpuTickMs_ = 0.0;
    Slot slots_[3];
    uint64_t nextTicket_ = 0;
    mutable std::mutex statsMu_;
    Stats stats_{};
    std::vector<double> serviceSamples_;
    std::vector<double> gpuSamples_;
    size_t serviceWriteIdx_ = 0;
    size_t gpuWriteIdx_ = 0;
};

} // namespace detail

inline std::unique_ptr<InputProducer> make_dx12_input_producer(
    ID3D12Device* dev, ID3D11Fence* captureFence11,
    uint32_t compactW, uint32_t compactH,
    ReadbackPath path = ReadbackPath::CopyReadback,
    bool singleInFlight = true) {
    return std::make_unique<detail::Dx12ComputeInputProducer>(dev, captureFence11, compactW, compactH, path, singleInFlight);
}

} // namespace hexen::vk_input

#endif // _WIN32
