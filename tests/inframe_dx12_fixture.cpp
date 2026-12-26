// Standalone x64 D3D12 in-frame fixed-edit reconstruction fixture (Item 3a).
// Renders the 32-strip HDR scene (matching tests/coop_window.cpp) either
// alone (`baseline`) or followed on the same direct queue by HexEn's real
// `reconstruct()` pass from native/hybrid_shader.hpp right before Present.
// No game, no NPU, no ReShade. Lab evaluation only (installable=false).
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

#include "hybrid_shader.hpp"
#include "json.hpp"

using Json = nlohmann::json;
using Microsoft::WRL::ComPtr;

namespace {

constexpr int kWidth = 2880;
constexpr int kHeight = 1800;
constexpr int kGridW = 384;
constexpr int kGridH = 224;
constexpr UINT kSlots = 3;
constexpr DXGI_FORMAT kHdrFmt = DXGI_FORMAT_R16G16B16A16_FLOAT;

void check(HRESULT hr, const char* op) {
    if (FAILED(hr)) {
        char buf[128];
        std::snprintf(buf, sizeof(buf), "%s failed (HRESULT 0x%08lx)", op, static_cast<unsigned long>(hr));
        throw std::runtime_error(buf);
    }
}

int64_t qpc_now() {
    LARGE_INTEGER v{};
    QueryPerformanceCounter(&v);
    return v.QuadPart;
}

int64_t qpc_hz() {
    static const int64_t hz = []() {
        LARGE_INTEGER v{};
        QueryPerformanceFrequency(&v);
        return v.QuadPart;
    }();
    return hz;
}

float half_to_float(uint16_t h) {
    uint32_t s = uint32_t(h & 0x8000u) << 16;
    uint32_t e = (h >> 10) & 0x1Fu;
    uint32_t m = h & 0x03FFu;
    uint32_t f = 0;
    if (e == 0) {
        if (m == 0) {
            f = s;
        } else {
            e = 1;
            while ((m & 0x0400u) == 0) {
                m <<= 1;
                --e;
            }
            m &= 0x03FFu;
            f = s | ((e + (127u - 15u)) << 23) | (m << 13);
        }
    } else if (e == 31u) {
        f = s | 0x7F800000u | (m << 13);
    } else {
        f = s | ((e + (127u - 15u)) << 23) | (m << 13);
    }
    float out = 0.0f;
    std::memcpy(&out, &f, sizeof(out));
    return out;
}

uint16_t float_to_half(float v) {
    uint32_t f = 0;
    std::memcpy(&f, &v, sizeof(f));
    uint32_t s = (f >> 16) & 0x8000u;
    uint32_t em = f & 0x7FFFFFFFu;
    if (em >= 0x7F800000u) {
        return uint16_t(s | 0x7C00u | ((em & 0x007FFFFFu) ? 0x0200u : 0u));
    }
    if (em > 0x477FE000u) {
        return uint16_t(s | 0x7BFFu);
    }
    if (em < 0x38800000u) {
        int shift = 126 - int(em >> 23);
        if (shift >= 24) return uint16_t(s);
        uint32_t mant = (em & 0x007FFFFFu) | 0x00800000u;
        uint32_t half_m = (mant >> shift);
        return uint16_t(s | half_m);
    }
    uint32_t exp = ((em >> 23) - 112u) << 10;
    uint32_t mant = (em & 0x007FFFFFu) >> 13;
    return uint16_t(s | exp | mant);
}

Json stats_json(std::vector<double> v) {
    if (v.empty()) {
        return {{"n", 0}, {"mean", nullptr}, {"p50", nullptr}, {"p95", nullptr}, {"p99", nullptr}, {"max", nullptr}};
    }
    std::sort(v.begin(), v.end());
    double sum = 0.0;
    for (double x : v) sum += x;
    auto pct = [&](double q) {
        size_t idx = static_cast<size_t>(std::ceil(v.size() * q));
        if (idx == 0) idx = 1;
        return v[std::min(idx - 1, v.size() - 1)];
    };
    return {
        {"n", int(v.size())},
        {"mean", sum / double(v.size())},
        {"p50", pct(0.50)},
        {"p95", pct(0.95)},
        {"p99", pct(0.99)},
        {"max", v.back()},
    };
}

const char kSceneShader[] = R"(
cbuffer State : register(b0) { float t; uint loops; };
float4 vs(uint n : SV_VertexID) : SV_POSITION {
    return float4(n == 1 ? 3 : -1, n == 2 ? 3 : -1, 0, 1);
}
float4 ps(float4 p : SV_POSITION) : SV_Target {
    float2 uv = p.xy / float2(2880, 1800);
    float4 v = float4(uv, uv.yx) + .05;
    [loop] for (uint i = 0; i < loops; i++) {
        v = frac(mad(v, 1.811, v.yzwx + .125));
        v = frac(mad(v.wxyz, 1.373, v + .0625));
    }
    float2 a = uv - float2(.5 + .26 * sin(t * 1.8), .5 + .22 * cos(t * 2.2));
    float band = smoothstep(.15, .25, cos(uv.x * 75 + uv.y * 18 - t * 3));
    float3 c = lerp(float3(.04, .10, .18), float3(.16, .48, .50), band) * (.5 + uv.y);
    c += float3(2, .72, .05) * (1 - smoothstep(.12, .13, length(a * float2(1.6, 1))));
    c += .02 * v.rgb;
    return float4(c, 1);
}
)";

struct SettingsCB {
    int sourceSize[2];
    int outputSize[2];
    int action;
    int hdrMode;
    float white;
    int reserved;
};
struct AlignmentCB {
    float displacement[2];
    float editGain;
    float ageWeight;
    int origin[2];
    int lockMode;
    int regional;
};
struct GridViewCB {
    int grid1[2];
    int grid2[2];
    int splitX;
    int splitMode;
    int viewPad[2];
};

// Scalar C++ oracle matching native/hybrid_shader.hpp reconstruct() for verify mode.
void scalar_reconstruct(
    const float base[3], int px, int py,
    const std::vector<float>& edits_f, const std::vector<float>& guides_f,
    float out[3]) {
    const float white = 2.0f;
    const float edit_gain = 1.35f;
    auto percept = [&](float v) {
        float x = std::max(v / white, 0.0f);
        float t = std::min(x, 1.0f - 0.0625f / std::max(x - 0.5f, 0.25f));
        return std::min(12.92f * t, 1.138f * std::sqrt(t) - 0.138f * t);
    };
    auto inv_curve = [&](float p) { return p * p * (0.758f + 0.242f * p); };

    float native_p[3] = {percept(base[0]), percept(base[1]), percept(base[2])};
    int fit_w = std::min(kGridW, (kWidth * kGridH + kHeight / 2) / kHeight);
    int fit_h = std::min(kGridH, (kHeight * kGridW + kWidth / 2) / kWidth);
    float cx = 0.5f * float(kGridW - fit_w) + (float(px) + 0.5f) * (float(fit_w) / float(kWidth)) - 0.5f;
    float cy = 0.5f * float(kGridH - fit_h) + (float(py) + 0.5f) * (float(fit_h) / float(kHeight)) - 0.5f;
    cx = std::clamp(cx, 0.0f, float(kGridW - 1));
    cy = std::clamp(cy, 0.0f, float(kGridH - 1));
    int sx = int(cx), sy = int(cy);
    float fx = cx - float(sx), fy = cy - float(sy);

    float total = 0.0f, best = 0.0f;
    float sum[3] = {0.0f, 0.0f, 0.0f};
    for (int k = 0; k < 4; ++k) {
        int qx = k % 2, qy = k / 2;
        int ux = std::min(sx + qx, kGridW - 1);
        int uy = std::min(sy + qy, kGridH - 1);
        size_t off = (size_t(uy) * kGridW + size_t(ux)) * 4;
        float diff2 = 0.0f;
        float pmax = 0.0f;
        for (int c = 0; c < 3; ++c) {
            float d = (native_p[c] - guides_f[off + c]) * 7.416198487f;
            diff2 += d * d;
            pmax = std::max(pmax, std::max(native_p[c], guides_f[off + c]));
        }
        float lden = 1.0f + 0.9f * std::max(0.0f, pmax - 0.25f);
        float lden2 = lden * lden;
        float range = lden2 / (lden2 + diff2);
        float spx = qx ? fx : (1.0f - fx);
        float spy = qy ? fy : (1.0f - fy);
        float wt = spx * spy * range;
        for (int c = 0; c < 3; ++c) sum[c] += edits_f[off + c] * wt;
        best = std::max(best, range);
        total += wt;
    }
    if (total <= 0.0f) {
        for (int c = 0; c < 3; ++c) out[c] = base[c];
        return;
    }
    float conf = std::clamp(3.5f * total, 0.0f, 1.0f) * best;
    float delta[3];
    for (int c = 0; c < 3; ++c) delta[c] = sum[c] * edit_gain / (total + 1e-6f);
    float lum = 0.25f * delta[0] + 0.5f * delta[1] + 0.25f * delta[2];
    for (int c = 0; c < 3; ++c) delta[c] = (lum + (delta[c] - lum) * conf) * conf;
    float peak = std::clamp(std::max({base[0], base[1], base[2]}) / white, 0.0f, 512.0f);
    float gain = (peak <= 1.0f) ? 1.0f : std::min(2.0f, std::sqrt(peak)) / (1.0f + 0.35f * (peak - 1.0f));
    for (int c = 0; c < 3; ++c) {
        float np1 = std::max(0.0f, native_p[c] + delta[c]);
        out[c] = std::max(std::min(0.0f, base[c]), base[c] + white * gain * (inv_curve(np1) - inv_curve(native_p[c])));
    }
}

struct Slot {
    ComPtr<ID3D12Resource> target;
    ComPtr<ID3D12Resource> scene;
    ComPtr<ID3D12Resource> ts_readback;
    const UINT64* ts_ptr = nullptr;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> lists[32];
    ComPtr<ID3D12GraphicsCommandList> inline_list;
    D3D12_CPU_DESCRIPTOR_HANDLE target_rtv{};
    D3D12_CPU_DESCRIPTOR_HANDLE scene_rtv{};
    UINT64 fence_val = 0;
};

struct Config {
    std::string mode = "inline";
    int groups = 8;
    int loops = 320;
    int seconds = 12;
    bool offscreen = false;
    bool verify = false;
    bool non_zero_edits = true;
};

ComPtr<ID3D12Resource> create_tex(
    ID3D12Device* dev, UINT w, UINT h, D3D12_RESOURCE_FLAGS flags,
    D3D12_RESOURCE_STATES initial, D3D12_HEAP_TYPE heap_type = D3D12_HEAP_TYPE_DEFAULT) {
    D3D12_HEAP_PROPERTIES hp{heap_type};
    D3D12_RESOURCE_DESC d{
        D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, w, h, 1, 1, kHdrFmt, {1, 0},
        D3D12_TEXTURE_LAYOUT_UNKNOWN, flags,
    };
    ComPtr<ID3D12Resource> res;
    check(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, initial, nullptr, IID_PPV_ARGS(&res)),
          "CreateCommittedResource tex");
    return res;
}

ComPtr<ID3D12Resource> create_buf(ID3D12Device* dev, UINT64 bytes, D3D12_HEAP_TYPE heap_type,
                                  D3D12_RESOURCE_STATES initial, void** mapped = nullptr) {
    D3D12_HEAP_PROPERTIES hp{heap_type};
    D3D12_RESOURCE_DESC d{
        D3D12_RESOURCE_DIMENSION_BUFFER, 0, bytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
        D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE,
    };
    ComPtr<ID3D12Resource> res;
    check(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, initial, nullptr, IID_PPV_ARGS(&res)),
          "CreateCommittedResource buf");
    if (mapped) check(res->Map(0, nullptr, mapped), "Map buf");
    return res;
}

struct RunOutput {
    Json metrics;
    std::vector<uint16_t> first_frame_fp16;
    std::vector<float> edits_f;
    std::vector<float> guides_f;
};

RunOutput execute_run(const Config& cfg, int frame_limit = -1) {
    const bool is_inline = (cfg.mode == "inline");
    if (cfg.groups <= 0 || cfg.groups > 32 || 32 % cfg.groups != 0)
        throw std::runtime_error("groups must divide 32");

    HWND hwnd = nullptr;
    WNDCLASSW wc{};
    if (!cfg.offscreen) {
        SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"HexEnInFrameLab";
        RegisterClassW(&wc);
        hwnd = CreateWindowW(wc.lpszClassName, L"HexEn InFrame Fixture", WS_POPUP | WS_VISIBLE,
                             0, 0, kWidth, kHeight, nullptr, nullptr, wc.hInstance, nullptr);
        if (!hwnd) throw std::runtime_error("CreateWindowW failed");
        SetForegroundWindow(hwnd);
    }

    ComPtr<IDXGIFactory4> factory;
    check(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)), "CreateDXGIFactory2");
    ComPtr<ID3D12Device> dev;
    check(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)), "D3D12CreateDevice");

    D3D12_COMMAND_QUEUE_DESC qd{};
    ComPtr<ID3D12CommandQueue> queue;
    check(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)), "CreateCommandQueue");
    UINT64 gpu_hz = 0;
    check(queue->GetTimestampFrequency(&gpu_hz), "GetTimestampFrequency");

    ComPtr<IDXGISwapChain3> swap;
    if (!cfg.offscreen) {
        DXGI_SWAP_CHAIN_DESC1 sd{};
        sd.Width = kWidth;
        sd.Height = kHeight;
        sd.Format = kHdrFmt;
        sd.BufferCount = kSlots;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.SampleDesc.Count = 1;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        ComPtr<IDXGISwapChain1> sc1;
        check(factory->CreateSwapChainForHwnd(queue.Get(), hwnd, &sd, nullptr, nullptr, &sc1),
              "CreateSwapChainForHwnd");
        check(sc1.As(&swap), "IDXGISwapChain3");
        check(swap->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709), "SetColorSpace1");
    }

    // 1. Scene pipeline (identical 32-strip shader to coop_window.cpp)
    ComPtr<ID3D12RootSignature> scene_root;
    ComPtr<ID3D12PipelineState> scene_pso;
    {
        D3D12_ROOT_PARAMETER p{};
        p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        p.Constants = {0, 0, 2};
        D3D12_ROOT_SIGNATURE_DESC rs{1, &p};
        ComPtr<ID3DBlob> blob, vs, ps, err;
        check(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err), "scene rs");
        check(dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&scene_root)),
              "scene root");
        auto comp = [&](const char* ep, const char* tgt, ID3DBlob** out) {
            HRESULT hr = D3DCompile(kSceneShader, sizeof(kSceneShader) - 1, nullptr, nullptr, nullptr, ep, tgt,
                                    D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, out, &err);
            if (FAILED(hr) && err) std::fprintf(stderr, "%s\n", static_cast<const char*>(err->GetBufferPointer()));
            check(hr, ep);
        };
        comp("vs", "vs_5_0", &vs);
        comp("ps", "ps_5_0", &ps);
        D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
        d.pRootSignature = scene_root.Get();
        d.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
        d.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
        d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        d.RasterizerState.DepthClipEnable = TRUE;
        d.BlendState.RenderTarget[0].RenderTargetWriteMask = 15;
        d.SampleMask = UINT_MAX;
        d.SampleDesc.Count = 1;
        d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        d.NumRenderTargets = 1;
        d.RTVFormats[0] = kHdrFmt;
        check(dev->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&scene_pso)), "scene pso");
    }

    // 2. Inline reconstruction pipeline (real psFinal from native/hybrid_shader.hpp)
    ComPtr<ID3D12RootSignature> inline_root;
    ComPtr<ID3D12PipelineState> inline_pso;
    ComPtr<ID3D12Resource> edit_tex, guide_tex, flow_tex;
    std::vector<float> edits_f(size_t(kGridW) * kGridH * 4, 0.0f);
    std::vector<float> guides_f(size_t(kGridW) * kGridH * 4, 0.0f);

    if (is_inline) {
        D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 5, 0, 0, 0};
        D3D12_ROOT_PARAMETER params[4]{};
        for (UINT i = 0; i < 3; ++i) {
            params[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            params[i].Constants = {i, 0, 8};
            params[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        }
        params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[3].DescriptorTable = {1, &range};
        params[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_ROOT_SIGNATURE_DESC rs{4, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        ComPtr<ID3DBlob> blob, vs, ps, err;
        check(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err), "inline rs");
        check(dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&inline_root)),
              "inline root");
        const D3D_SHADER_MACRO defs[] = {{"HEXEN_LIVE", "1"}, {nullptr, nullptr}};
        auto comp = [&](const char* ep, const char* tgt, ID3DBlob** out) {
            HRESULT hr = D3DCompile(hexen::gpu::shaders, sizeof(hexen::gpu::shaders) - 1, "hybrid_shader.hpp",
                                    defs, nullptr, ep, tgt,
                                    D3DCOMPILE_IEEE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, out, &err);
            if (FAILED(hr) && err) std::fprintf(stderr, "%s\n", static_cast<const char*>(err->GetBufferPointer()));
            check(hr, ep);
        };
        comp("vs", "vs_5_0", &vs);
        comp("psFinal", "ps_5_0", &ps);
        D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
        d.pRootSignature = inline_root.Get();
        d.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
        d.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
        d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        d.RasterizerState.DepthClipEnable = TRUE;
        auto& rt = d.BlendState.RenderTarget[0];
        rt.SrcBlend = rt.SrcBlendAlpha = D3D12_BLEND_ONE;
        rt.DestBlend = rt.DestBlendAlpha = D3D12_BLEND_ZERO;
        rt.BlendOp = rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        d.SampleMask = UINT_MAX;
        d.SampleDesc.Count = 1;
        d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        d.NumRenderTargets = 1;
        d.RTVFormats[0] = kHdrFmt;
        check(dev->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&inline_pso)), "inline pso");

        edit_tex = create_tex(dev.Get(), kGridW, kGridH, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
        guide_tex = create_tex(dev.Get(), kGridW, kGridH, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
        flow_tex = create_tex(dev.Get(), (kGridW + 15) / 16, (kGridH + 15) / 16, D3D12_RESOURCE_FLAG_NONE,
                              D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    }

    // Heaps: RTV (target + optional scene), SRV (5 per slot for inline), Timestamp query (4 per slot)
    D3D12_DESCRIPTOR_HEAP_DESC rtv_hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, kSlots * 2};
    ComPtr<ID3D12DescriptorHeap> rtv_heap;
    check(dev->CreateDescriptorHeap(&rtv_hd, IID_PPV_ARGS(&rtv_heap)), "rtv heap");
    const UINT rtv_inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

    ComPtr<ID3D12DescriptorHeap> srv_heap;
    const UINT srv_inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    if (is_inline) {
        D3D12_DESCRIPTOR_HEAP_DESC shd{
            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kSlots * 5, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
        check(dev->CreateDescriptorHeap(&shd, IID_PPV_ARGS(&srv_heap)), "srv heap");
    }

    ComPtr<ID3D12QueryHeap> query_heap;
    D3D12_QUERY_HEAP_DESC qhd{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, kSlots * 4, 0};
    check(dev->CreateQueryHeap(&qhd, IID_PPV_ARGS(&query_heap)), "query heap");

    Slot slots[kSlots];
    const D3D12_RESOURCE_STATES target_base_state =
        cfg.offscreen ? D3D12_RESOURCE_STATE_COMMON : D3D12_RESOURCE_STATE_PRESENT;

    for (UINT i = 0; i < kSlots; ++i) {
        auto& s = slots[i];
        if (cfg.offscreen) {
            s.target = create_tex(dev.Get(), kWidth, kHeight, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                                  target_base_state);
        } else {
            check(swap->GetBuffer(i, IID_PPV_ARGS(&s.target)), "GetBuffer");
        }
        s.target_rtv = rtv_heap->GetCPUDescriptorHandleForHeapStart();
        s.target_rtv.ptr += SIZE_T(i * 2) * rtv_inc;
        dev->CreateRenderTargetView(s.target.Get(), nullptr, s.target_rtv);

        if (is_inline) {
            s.scene = create_tex(dev.Get(), kWidth, kHeight, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                                 D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            s.scene_rtv = rtv_heap->GetCPUDescriptorHandleForHeapStart();
            s.scene_rtv.ptr += SIZE_T(i * 2 + 1) * rtv_inc;
            dev->CreateRenderTargetView(s.scene.Get(), nullptr, s.scene_rtv);

            ID3D12Resource* srvs[5] = {s.scene.Get(), edit_tex.Get(), guide_tex.Get(), guide_tex.Get(), flow_tex.Get()};
            for (UINT k = 0; k < 5; ++k) {
                D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
                sd.Format = kHdrFmt;
                sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                sd.Texture2D.MipLevels = 1;
                auto dst = srv_heap->GetCPUDescriptorHandleForHeapStart();
                dst.ptr += SIZE_T(i * 5 + k) * srv_inc;
                dev->CreateShaderResourceView(srvs[k], &sd, dst);
            }
        }

        void* ts_mapped = nullptr;
        s.ts_readback = create_buf(dev.Get(), 4 * sizeof(UINT64), D3D12_HEAP_TYPE_READBACK,
                                   D3D12_RESOURCE_STATE_COPY_DEST, &ts_mapped);
        s.ts_ptr = static_cast<const UINT64*>(ts_mapped);

        check(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s.allocator)), "alloc");
        for (auto& l : s.lists) {
            check(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, s.allocator.Get(), nullptr, IID_PPV_ARGS(&l)),
                  "strip list");
            check(l->Close(), "close strip");
        }
        check(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, s.allocator.Get(), nullptr,
                                     IID_PPV_ARGS(&s.inline_list)),
              "inline list");
        check(s.inline_list->Close(), "close inline");
    }

    ComPtr<ID3D12Fence> fence;
    check(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "fence");
    HANDLE fence_ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!fence_ev) throw std::runtime_error("CreateEventW failed");

    UINT timeouts = 0;
    auto wait_fence = [&](UINT64 v) {
        if (fence->GetCompletedValue() < v) {
            check(fence->SetEventOnCompletion(v, fence_ev), "SetEventOnCompletion");
            DWORD rc = WaitForSingleObject(fence_ev, 3000);
            if (rc == WAIT_TIMEOUT) {
                ++timeouts;
                throw std::runtime_error("GPU fence timeout");
            }
            if (rc != WAIT_OBJECT_0) throw std::runtime_error("WaitForSingleObject failed");
        }
    };

    // Upload static fixed edits + guides once before entering the frame loop (inline mode).
    const UINT grid_pitch = ((kGridW * 8u + 255u) & ~255u);
    const UINT grid_bytes = grid_pitch * kGridH;
    ComPtr<ID3D12Resource> grid_upload;
    ComPtr<ID3D12Resource> verify_readback;
    void* verify_mapped = nullptr;
    const UINT full_pitch = ((UINT(kWidth) * 8u + 255u) & ~255u);
    if (cfg.verify) {
        verify_readback = create_buf(dev.Get(), UINT64(full_pitch) * kHeight, D3D12_HEAP_TYPE_READBACK,
                                     D3D12_RESOURCE_STATE_COPY_DEST, &verify_mapped);
    }

    UINT64 serial = 0;
    if (is_inline) {
        void* up_ptr = nullptr;
        grid_upload = create_buf(dev.Get(), grid_bytes * 2u, D3D12_HEAP_TYPE_UPLOAD,
                                 D3D12_RESOURCE_STATE_GENERIC_READ, &up_ptr);
        BYTE* dst_b = static_cast<BYTE*>(up_ptr);
        for (int y = 0; y < kGridH; ++y) {
            std::vector<uint16_t> erow(kGridW * 4, 0), grow(kGridW * 4, 0);
            for (int x = 0; x < kGridW; ++x) {
                size_t idx = (size_t(y) * kGridW + size_t(x)) * 4;
                // Sample-aligned scene-like guide in perceptual domain [0.05..0.85].
                float r = 0.08f + 0.65f * (float(x) / float(kGridW - 1));
                float g = 0.12f + 0.60f * (float(y) / float(kGridH - 1));
                float b = 0.10f + 0.40f * std::sin(float(x + y) * 0.05f) * 0.5f + 0.2f;
                float a = 1.0f;
                // In --verify mode populate synthetic perceptual guide; we also match true scene in verify below.
                guides_f[idx + 0] = r;
                guides_f[idx + 1] = g;
                guides_f[idx + 2] = b;
                guides_f[idx + 3] = a;
                float ed0 = cfg.non_zero_edits ? (0.045f * std::sin(float(x) * 0.09f + float(y) * 0.07f)) : 0.0f;
                float ed1 = cfg.non_zero_edits ? (-0.025f * std::cos(float(x) * 0.05f - float(y) * 0.08f)) : 0.0f;
                float ed2 = cfg.non_zero_edits ? (0.030f * std::sin(float(x - y) * 0.04f)) : 0.0f;
                edits_f[idx + 0] = ed0;
                edits_f[idx + 1] = ed1;
                edits_f[idx + 2] = ed2;
                edits_f[idx + 3] = 0.0f;
                for (int c = 0; c < 4; ++c) {
                    erow[x * 4 + c] = float_to_half(edits_f[idx + c]);
                    grow[x * 4 + c] = float_to_half(guides_f[idx + c]);
                    edits_f[idx + c] = half_to_float(erow[x * 4 + c]);
                    guides_f[idx + c] = half_to_float(grow[x * 4 + c]);
                }
            }
            std::memcpy(dst_b + size_t(y) * grid_pitch, erow.data(), kGridW * 8);
            std::memcpy(dst_b + grid_bytes + size_t(y) * grid_pitch, grow.data(), kGridW * 8);
        }
        auto& s0 = slots[0];
        auto* cmd = s0.inline_list.Get();
        check(s0.allocator->Reset(), "up alloc");
        check(cmd->Reset(s0.allocator.Get(), nullptr), "up reset");
        auto copy_grid = [&](ID3D12Resource* dst, UINT off) {
            D3D12_TEXTURE_COPY_LOCATION src_l{}, dst_l{};
            src_l.pResource = grid_upload.Get();
            src_l.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            src_l.PlacedFootprint = {off, {kHdrFmt, kGridW, kGridH, 1, grid_pitch}};
            dst_l.pResource = dst;
            dst_l.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            cmd->CopyTextureRegion(&dst_l, 0, 0, 0, &src_l, nullptr);
            D3D12_RESOURCE_BARRIER b{};
            b.Transition = {dst, 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
            cmd->ResourceBarrier(1, &b);
        };
        copy_grid(edit_tex.Get(), 0);
        copy_grid(guide_tex.Get(), grid_bytes);
        check(cmd->Close(), "up close");
        ID3D12CommandList* l[] = {cmd};
        queue->ExecuteCommandLists(1, l);
        check(queue->Signal(fence.Get(), ++serial), "up sig");
        wait_fence(serial);
    }

    const int64_t hz = qpc_hz();
    const int64_t start_qpc = qpc_now();
    std::vector<int64_t> frame_ticks;
    std::vector<double> cpu_record_submit_ms, scene_gpu_ms, reconstruct_gpu_ms, inline_gap_plus_rec_ms, total_gpu_ms;
    std::vector<uint16_t> first_frame_fp16;

    int frame_idx = 0;
    const int step_size = 32 / cfg.groups;
    const D3D12_VIEWPORT full_vp{0, 0, float(kWidth), float(kHeight), 0, 1};
    const D3D12_RECT full_rect{0, 0, kWidth, kHeight};

    auto want_continue = [&]() {
        if (frame_limit > 0) return frame_idx < frame_limit;
        return (qpc_now() - start_qpc) < int64_t(cfg.seconds) * hz;
    };

    while (want_continue()) {
        if (hwnd) {
            MSG msg{};
            bool closed = false;
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_CLOSE || msg.message == WM_QUIT) closed = true;
                else DispatchMessageW(&msg);
            }
            if (closed) break;
        }

        const UINT slot_idx = cfg.offscreen ? UINT(frame_idx % int(kSlots)) : swap->GetCurrentBackBufferIndex();
        Slot& s = slots[slot_idx];
        const bool slot_has_samples = (s.fence_val > 0);
        wait_fence(s.fence_val);

        if (slot_has_samples && frame_limit < 0 && frame_idx >= int(kSlots) + 6) {
            const UINT64 t0 = s.ts_ptr[0];
            const UINT64 t1 = s.ts_ptr[1];
            const double sc_ms = double(t1 - t0) * 1000.0 / double(gpu_hz);
            scene_gpu_ms.push_back(sc_ms);
            if (is_inline) {
                const UINT64 t2 = s.ts_ptr[2];
                const UINT64 t3 = s.ts_ptr[3];
                const double r_ms = double(t3 - t2) * 1000.0 / double(gpu_hz);
                const double g_ms = double(t3 - t1) * 1000.0 / double(gpu_hz);
                const double tot_ms = double(t3 - t0) * 1000.0 / double(gpu_hz);
                reconstruct_gpu_ms.push_back(r_ms);
                inline_gap_plus_rec_ms.push_back(g_ms);
                total_gpu_ms.push_back(tot_ms);
            } else {
                total_gpu_ms.push_back(sc_ms);
            }
        }

        check(s.allocator->Reset(), "reset slot alloc");
        ID3D12Resource* scene_dst = is_inline ? s.scene.Get() : s.target.Get();
        const D3D12_CPU_DESCRIPTOR_HANDLE scene_rtv = is_inline ? s.scene_rtv : s.target_rtv;
        const D3D12_RESOURCE_STATES scene_before =
            is_inline ? D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE : target_base_state;

        struct { float t; UINT n; } scene_cb{
            cfg.verify ? 0.5f : float(double(qpc_now() - start_qpc) / double(hz)),
            UINT(cfg.loops),
        };

        const int64_t sub0 = qpc_now();
        ID3D12CommandList* cmd_ptrs[32];
        for (int i = 0; i < 32; ++i) {
            auto* l = s.lists[i].Get();
            cmd_ptrs[i] = l;
            check(l->Reset(s.allocator.Get(), scene_pso.Get()), "reset strip");
            if (i == 0) {
                l->EndQuery(query_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot_idx * 4 + 0);
                D3D12_RESOURCE_BARRIER b{};
                b.Transition = {scene_dst, 0, scene_before, D3D12_RESOURCE_STATE_RENDER_TARGET};
                l->ResourceBarrier(1, &b);
            }
            D3D12_RECT rect{i * (kWidth / 32), 0, (i + 1) * (kWidth / 32), kHeight};
            l->RSSetViewports(1, &full_vp);
            l->RSSetScissorRects(1, &rect);
            l->OMSetRenderTargets(1, &scene_rtv, FALSE, nullptr);
            l->SetGraphicsRootSignature(scene_root.Get());
            l->SetGraphicsRoot32BitConstants(0, 2, &scene_cb, 0);
            l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            l->DrawInstanced(3, 1, 0, 0);
            if (i == 31) {
                D3D12_RESOURCE_BARRIER b{};
                b.Transition = {scene_dst, 0, D3D12_RESOURCE_STATE_RENDER_TARGET, scene_before};
                l->ResourceBarrier(1, &b);
                l->EndQuery(query_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot_idx * 4 + 1);
                if (!is_inline) {
                    l->ResolveQueryData(query_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot_idx * 4, 2,
                                        s.ts_readback.Get(), 0);
                }
            }
            check(l->Close(), "close strip");
        }

        for (int i = 0; i < 32; i += step_size) {
            queue->ExecuteCommandLists(UINT(step_size), cmd_ptrs + i);
        }

        if (is_inline) {
            auto* l = s.inline_list.Get();
            check(l->Reset(s.allocator.Get(), inline_pso.Get()), "reset inline");
            l->SetGraphicsRootSignature(inline_root.Get());
            ID3D12DescriptorHeap* heaps[] = {srv_heap.Get()};
            l->SetDescriptorHeaps(1, heaps);
            l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            l->RSSetViewports(1, &full_vp);
            l->RSSetScissorRects(1, &full_rect);

            D3D12_RESOURCE_BARRIER b{};
            b.Transition = {s.target.Get(), 0, target_base_state, D3D12_RESOURCE_STATE_RENDER_TARGET};
            l->ResourceBarrier(1, &b);
            l->OMSetRenderTargets(1, &s.target_rtv, FALSE, nullptr);

            SettingsCB scb{{kWidth, kHeight}, {kWidth, kHeight}, 7, 1, 2.0f, 0};
            AlignmentCB acb{{0.0f, 0.0f}, 1.35f, 1.0f, {0, 0}, 1, 0};
            GridViewCB gcb{{0, 0}, {kGridW, kGridH}, 0, 0, {0, 0}};
            l->SetGraphicsRoot32BitConstants(0, 8, &scb, 0);
            l->SetGraphicsRoot32BitConstants(1, 8, &acb, 0);
            l->SetGraphicsRoot32BitConstants(2, 8, &gcb, 0);
            auto tbl = srv_heap->GetGPUDescriptorHandleForHeapStart();
            tbl.ptr += SIZE_T(slot_idx * 5) * srv_inc;
            l->SetGraphicsRootDescriptorTable(3, tbl);

            l->EndQuery(query_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot_idx * 4 + 2);
            l->DrawInstanced(3, 1, 0, 0);
            l->EndQuery(query_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot_idx * 4 + 3);

            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            l->ResourceBarrier(1, &b);
            l->ResolveQueryData(query_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot_idx * 4, 4,
                                s.ts_readback.Get(), 0);
            check(l->Close(), "close inline");
            ID3D12CommandList* rec_lists[] = {l};
            queue->ExecuteCommandLists(1, rec_lists);
        }

        const int64_t pres_qpc = qpc_now();
        cpu_record_submit_ms.push_back(double(pres_qpc - sub0) * 1000.0 / double(hz));
        if (!cfg.offscreen) check(swap->Present(0, 0), "Present");
        frame_ticks.push_back(pres_qpc);
        check(queue->Signal(fence.Get(), ++serial), "signal frame");
        s.fence_val = serial;

        if (cfg.verify && frame_idx == 0) {
            wait_fence(serial);
            auto* l = s.inline_list.Get();
            check(s.allocator->Reset(), "verify alloc");
            check(l->Reset(s.allocator.Get(), nullptr), "verify reset");
            D3D12_RESOURCE_BARRIER b{};
            b.Transition = {s.target.Get(), 0, target_base_state, D3D12_RESOURCE_STATE_COPY_SOURCE};
            l->ResourceBarrier(1, &b);
            D3D12_TEXTURE_COPY_LOCATION src_l{}, dst_l{};
            src_l.pResource = s.target.Get();
            src_l.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dst_l.pResource = verify_readback.Get();
            dst_l.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            dst_l.PlacedFootprint = {0, {kHdrFmt, kWidth, kHeight, 1, full_pitch}};
            l->CopyTextureRegion(&dst_l, 0, 0, 0, &src_l, nullptr);
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            l->ResourceBarrier(1, &b);
            check(l->Close(), "verify close");
            ID3D12CommandList* rl[] = {l};
            queue->ExecuteCommandLists(1, rl);
            check(queue->Signal(fence.Get(), ++serial), "verify sig");
            wait_fence(serial);
            first_frame_fp16.resize(size_t(kWidth) * kHeight * 4);
            const BYTE* rb = static_cast<const BYTE*>(verify_mapped);
            for (int y = 0; y < kHeight; ++y) {
                std::memcpy(first_frame_fp16.data() + size_t(y) * kWidth * 4, rb + size_t(y) * full_pitch, kWidth * 8);
            }
        }
        ++frame_idx;
    }

    for (const auto& s : slots) wait_fence(s.fence_val);
    CloseHandle(fence_ev);
    if (hwnd) DestroyWindow(hwnd);

    std::vector<double> intervals_ms;
    const size_t skip = std::min<size_t>(6, frame_ticks.size() > 1 ? frame_ticks.size() - 1 : 0);
    for (size_t i = skip + 1; i < frame_ticks.size(); ++i) {
        intervals_ms.push_back(double(frame_ticks[i] - frame_ticks[i - 1]) * 1000.0 / double(hz));
    }
    double fps = 0.0;
    if (frame_ticks.size() > skip + 2) {
        double dt_s = double(frame_ticks.back() - frame_ticks[skip]) / double(hz);
        if (dt_s > 0.0) fps = double(frame_ticks.size() - 1 - skip) / dt_s;
    }

    Json metrics = {
        {"mode", cfg.mode},
        {"offscreen", cfg.offscreen},
        {"groups", cfg.groups},
        {"loops", cfg.loops},
        {"seconds", cfg.seconds},
        {"frames", frame_idx},
        {"fps", fps},
        {"timeouts", timeouts},
        {"frame_interval_ms", stats_json(intervals_ms)},
        {"cpu_record_submit_ms", stats_json(cpu_record_submit_ms)},
        {"scene_gpu_ms", stats_json(scene_gpu_ms)},
        {"reconstruct_gpu_ms", stats_json(reconstruct_gpu_ms)},
        {"inline_gap_plus_rec_ms", stats_json(inline_gap_plus_rec_ms)},
        {"total_gpu_ms", stats_json(total_gpu_ms)},
        {"installable", false},
    };
    return {metrics, std::move(first_frame_fp16), std::move(edits_f), std::move(guides_f)};
}

Json run_verify(const Config& base_cfg) {
    Config c_base = base_cfg;
    c_base.mode = "baseline";
    c_base.offscreen = true;
    c_base.verify = true;
    auto base_out = execute_run(c_base, 1);

    Config c_zero = base_cfg;
    c_zero.mode = "inline";
    c_zero.offscreen = true;
    c_zero.verify = true;
    c_zero.non_zero_edits = false;
    auto zero_out = execute_run(c_zero, 1);

    double max_zero_diff = 0.0;
    size_t nonfinite = 0;
    for (size_t i = 0; i < base_out.first_frame_fp16.size(); ++i) {
        float b = half_to_float(base_out.first_frame_fp16[i]);
        float z = half_to_float(zero_out.first_frame_fp16[i]);
        if (!std::isfinite(b) || !std::isfinite(z)) {
            ++nonfinite;
            continue;
        }
        max_zero_diff = std::max(max_zero_diff, double(std::abs(b - z)));
    }

    Config c_edit = base_cfg;
    c_edit.mode = "inline";
    c_edit.offscreen = true;
    c_edit.verify = true;
    c_edit.non_zero_edits = true;
    auto edit_out = execute_run(c_edit, 1);

    double max_oracle_err = 0.0, max_edit_delta = 0.0;
    size_t sampled = 0, oracle_over_tol = 0;
    for (int y = 0; y < kHeight; y += 5) {
        for (int x = 0; x < kWidth; x += 5) {
            size_t off = (size_t(y) * kWidth + size_t(x)) * 4;
            float base_rgb[3] = {
                half_to_float(base_out.first_frame_fp16[off + 0]),
                half_to_float(base_out.first_frame_fp16[off + 1]),
                half_to_float(base_out.first_frame_fp16[off + 2]),
            };
            float gpu_rgb[3] = {
                half_to_float(edit_out.first_frame_fp16[off + 0]),
                half_to_float(edit_out.first_frame_fp16[off + 1]),
                half_to_float(edit_out.first_frame_fp16[off + 2]),
            };
            float alpha = half_to_float(edit_out.first_frame_fp16[off + 3]);
            if (!std::isfinite(alpha) || std::abs(alpha - 1.0f) > 0.002f) ++oracle_over_tol;
            float ref_rgb[3]{};
            scalar_reconstruct(base_rgb, x, y, edit_out.edits_f, edit_out.guides_f, ref_rgb);
            for (int c = 0; c < 3; ++c) {
                if (!std::isfinite(gpu_rgb[c])) {
                    ++nonfinite;
                    continue;
                }
                double err = std::abs(double(gpu_rgb[c]) - double(ref_rgb[c]));
                max_oracle_err = std::max(max_oracle_err, err);
                if (err > 0.002) {
                    if (oracle_over_tol < 5) {
                        std::fprintf(stderr,
                                     "mismatch px=(%d,%d) c=%d base=(%.4f,%.4f,%.4f) gpu=(%.4f,%.4f,%.4f) ref=(%.4f,%.4f,%.4f)\n",
                                     x, y, c, base_rgb[0], base_rgb[1], base_rgb[2],
                                     gpu_rgb[0], gpu_rgb[1], gpu_rgb[2], ref_rgb[0], ref_rgb[1], ref_rgb[2]);
                    }
                    ++oracle_over_tol;
                }
                max_edit_delta = std::max(max_edit_delta, std::abs(double(gpu_rgb[c]) - double(base_rgb[c])));
            }
            ++sampled;
        }
    }

    const bool ok = (nonfinite == 0 && max_zero_diff == 0.0 && oracle_over_tol == 0 && max_edit_delta > 0.01);
    return {
        {"verify_ok", ok},
        {"nonfinite", nonfinite},
        {"zero_edit_max_abs_diff", max_zero_diff},
        {"sampled_pixels", sampled},
        {"oracle_over_0_002", oracle_over_tol},
        {"oracle_max_abs_err", max_oracle_err},
        {"max_edit_delta", max_edit_delta},
        {"installable", false},
    };
}

}  // namespace

int main(int argc, char** argv) try {
    Config cfg;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--mode" && i + 1 < argc) cfg.mode = argv[++i];
        else if (a == "--groups" && i + 1 < argc) cfg.groups = std::atoi(argv[++i]);
        else if (a == "--loops" && i + 1 < argc) cfg.loops = std::atoi(argv[++i]);
        else if (a == "--seconds" && i + 1 < argc) cfg.seconds = std::atoi(argv[++i]);
        else if (a == "--offscreen") cfg.offscreen = true;
        else if (a == "--verify") cfg.verify = true;
        else throw std::runtime_error("Unknown arg: " + a);
    }
    if (cfg.mode != "baseline" && cfg.mode != "inline") {
        throw std::runtime_error("--mode must be baseline or inline");
    }
    if (cfg.verify) {
        Json rep = run_verify(cfg);
        std::puts(rep.dump(2).c_str());
        return rep["verify_ok"].get<bool>() ? 0 : 2;
    }
    auto res = execute_run(cfg);
    std::puts(res.metrics.dump(2).c_str());
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr, "Error: %s\n", e.what());
    return 1;
}
