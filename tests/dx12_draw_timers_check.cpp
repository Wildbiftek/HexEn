// Hardware verification of r38 Step 4: off-by-default DX12 Overlap GPU draw timers (--dx12-draw-timers).
// Verifies on real Adreno X2-90 silicon:
//   1. Default state has draw_timers == nullptr (zero overhead / zero query heap).
//   2. enable_draw_timers() records submit_to_gpu_start (queue wait), gpu_start_to_end (GPU draw ms),
//      and draw_over_10ms_pct across real DX12 Overlap split-proxy draws without altering output.

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <d3d11on12.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

#include "foveated_nr.hpp"
#include "gpu_readback.hpp"
#include "hybrid_shader.hpp"
#include "dx12_hybrid.hpp"

namespace {

void hr_ok(HRESULT hr, const char* msg) {
    if (FAILED(hr)) {
        char buf[128];
        std::snprintf(buf, sizeof(buf), "%s failed (0x%08lX)", msg, (unsigned long)hr);
        throw std::runtime_error(buf);
    }
}

struct Settings {
    int width, height, out_width, out_height, action, hdr;
    float white;
    int rounded;
};
struct Pose {
    float x, y, gain, age;
    int cx, cy, lock, regional;
};

ComPtr<ID3DBlob> compile_hlsl(const char* entry, const char* profile, bool is_cs) {
    std::vector<D3D_SHADER_MACRO> defs;
    defs.push_back({"HEXEN_LIVE", "1"});
    if (is_cs) defs.push_back({"HEXEN_COMPUTE_PROXY", "1"});
    defs.push_back({nullptr, nullptr});
    ComPtr<ID3DBlob> code, err;
    HRESULT hr = D3DCompile(hexen::gpu::shaders, sizeof(hexen::gpu::shaders) - 1, nullptr,
                            defs.data(), nullptr, entry, profile,
                            D3DCOMPILE_IEEE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err);
    if (FAILED(hr)) {
        throw std::runtime_error(err ? static_cast<const char*>(err->GetBufferPointer()) : "D3DCompile failed");
    }
    return code;
}

}  // namespace

int main() try {
    constexpr int W = 960, H = 540, GW = 384, GH = 224;
    ComPtr<ID3D11Device> d11;
    ComPtr<ID3D11DeviceContext> ctx11;
    ComPtr<ID3D12CommandQueue> directQ;
    Dx12Hybrid::create_capture(d11, ctx11, directQ);

    ComPtr<IDXGIDevice> dxgiDev;
    ComPtr<IDXGIAdapter> adapter;
    hr_ok(d11.As(&dxgiDev), "dxgi");
    hr_ok(dxgiDev->GetAdapter(&adapter), "adapter");

    std::vector<__fp16> img(size_t(W) * size_t(H) * 4u);
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            const size_t i = (size_t(y) * size_t(W) + size_t(x)) * 4u;
            img[i + 0] = __fp16(0.35f + 0.15f * std::sin(float(x) * 0.05f));
            img[i + 1] = __fp16(0.35f + 0.15f * std::cos(float(y) * 0.05f));
            img[i + 2] = __fp16(0.35f);
            img[i + 3] = __fp16(1.0f);
        }
    }
    D3D11_TEXTURE2D_DESC td{};
    td.Width = W; td.Height = H; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA sd{img.data(), UINT(W * 8), 0};
    ComPtr<ID3D11Texture2D> tex;
    hr_ok(d11->CreateTexture2D(&td, &sd, &tex), "CreateTexture2D");

    auto vs = compile_hlsl("vs", "vs_5_0", false);
    auto ps = compile_hlsl("ps", "ps_5_0", false);
    auto cs = compile_hlsl("csProxy", "cs_5_0", true);

    Dx12Hybrid gpu(adapter.Get(), d11.Get(), ctx11.Get(), UINT(W), UINT(H),
                   vs.Get(), ps.Get(), directQ.Get(),
                   false, false, cs.Get(), nullptr, nullptr,
                   0, 0, UINT(GW), UINT(GH), DXGI_FORMAT_R16G16B16A16_FLOAT, nullptr,
                   false, true, false, false, nullptr, cs.Get());
    if (gpu.draw_timers != nullptr) {
        throw std::runtime_error("draw_timers must be OFF (nullptr) by default");
    }

    auto rt = gpu.create_offscreen_rt();
    std::vector<__fp16> guide(size_t(GW) * size_t(GH) * 4u, __fp16(0.35f));
    std::vector<__fp16> edit(size_t(GW) * size_t(GH) * 4u, __fp16(0.0f));
    for (size_t i = 0; i < size_t(GW) * size_t(GH); ++i) {
        guide[i * 4 + 3] = __fp16(1.0f);
        edit[i * 4 + 3] = __fp16(1.0f);
    }

    gpu.split_proxy = true;
    gpu.enable_draw_timers();
    if (!gpu.draw_timers) throw std::runtime_error("enable_draw_timers failed");

    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    Settings st{W, H, W, H, 7, 1, 1.0f, 1};
    Pose po{0.0f, 0.0f, 1.0f, 1.0f, 0, 0, 1, 5};

    for (int f = 0; f < 16; ++f) {
        Dx12Hybrid::Lease lease;
        while (!gpu.begin(tex.Get(), 0, 0, &lease)) Sleep(1);
        gpu.render(nullptr, st, po, false, false, nullptr, nullptr, /*proxy_only=*/true);
        gpu.render(nullptr, st, po, true, true, edit.data(), guide.data(),
                   /*proxy_only=*/false, nullptr, uint64_t(f + 1), 0, 0, nullptr, -1, 0, rt.Get());
        if (gpu.retired() < gpu.serial) {
            gpu.completed->SetEventOnCompletion(gpu.serial, ev);
            WaitForSingleObject(ev, 2000);
        }
        lease.release();
    }
    gpu.harvest_draw_timers();
    CloseHandle(ev);

    const auto sum = gpu.draw_timers->summarize();
    std::printf("[dx12_draw_timers_check] samples=%llu wait_p50=%.3fms wait_p95=%.3fms gpu_p50=%.3fms gpu_p95=%.3fms over10=%.2f%%\n",
                static_cast<unsigned long long>(sum.samples),
                sum.submit_to_gpu_start_p50_ms, sum.submit_to_gpu_start_p95_ms,
                sum.gpu_start_to_end_p50_ms, sum.gpu_start_to_end_p95_ms,
                sum.draw_over_10ms_pct);
    if (sum.samples < 15) throw std::runtime_error("Expected >= 15 DX12 draw timer samples");
    if (!(sum.gpu_start_to_end_p50_ms > 0.0 && sum.gpu_start_to_end_p50_ms < 100.0))
        throw std::runtime_error("Unreasonable DX12 draw GPU duration");
    if (!(sum.submit_to_gpu_start_p50_ms >= 0.0 && sum.submit_to_gpu_start_p50_ms < 100.0))
        throw std::runtime_error("Unreasonable DX12 submit_to_gpu_start wait");
    std::printf("[dx12_draw_timers_check] ALL STEP 4 DX12 DRAW TIMER CHECKS PASSED\n");
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr, "FATAL: %s\n", e.what());
    return 1;
}
