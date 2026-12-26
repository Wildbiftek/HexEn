// Offscreen Real Dx12Hybrid Production Contention Benchmark (2880x1800 HDR 1x_640, Adreno X2-90).
// Benchmarks exact shipping DX12 Overlap (11on12 direct WGC ring + Compute area_proxy +
// refine flow + reconstruct + swapchain Present) standalone and beside preempt_producer --mode dx12-gfx.
// Measures BeginRenderPass(DISCARD), host_grid (WriteToSubresource L0), defer_join (join_at_draw),
// high_proxy priority, and per-stage GPU timestamps via Dx12QueueTrace!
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
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include "third_party/json.hpp"
using Json = nlohmann::json;
using Microsoft::WRL::ComPtr;
#include "gpu_readback.hpp"
#include "hybrid_shader.hpp"
#include "dx12_hybrid.hpp"

namespace {

uint16_t f32_to_f16(float f) {
    uint32_t x = 0; std::memcpy(&x, &f, 4);
    uint32_t s = (x >> 16) & 0x8000u;
    int32_t e = int32_t((x >> 23) & 0xFFu) - 127 + 15;
    uint32_t m = x & 0x7FFFFFu;
    if (e <= 0) return uint16_t(s);
    if (e >= 31) return uint16_t(s | 0x7C00u);
    return uint16_t(s | (uint32_t(e) << 10) | (m >> 13));
}

double qpc_ms() {
    static double scale = [] {
        LARGE_INTEGER f{}; QueryPerformanceFrequency(&f);
        return 1000.0 / double(f.QuadPart);
    }();
    LARGE_INTEGER t{}; QueryPerformanceCounter(&t);
    return double(t.QuadPart) * scale;
}

double pct(std::vector<double> v, double p) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    size_t idx = std::min(v.size() - 1, size_t(std::ceil(p * v.size())) - 1);
    return v[idx];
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

struct Opts {
    std::string name = "dx12_default";
    bool hdr = true;
    int width = 2880, height = 1800;
    int g1w = 0, g1h = 0, g2w = 640, g2h = 360;
    bool render_pass = true;
    bool grid_ring = false;
    bool host_grid = false;
    bool discard = false;
    bool defer_join = false;
    bool high_proxy = false;
    bool compute_flow = false;
    bool area_proxy = true;
    bool run_flow = true;
    int depth = 2; // 1 = drain per frame; 2 = pipelined 3-slot ring
    double pace_ms = 0.0;
    int warmup = 15;
    int iters = 90;
};

ComPtr<ID3DBlob> compile_hlsl(const char* entry, const char* profile, bool area_proxy, bool is_cs) {
    std::vector<D3D_SHADER_MACRO> defs;
    defs.push_back({"HEXEN_LIVE", "1"});
    if (is_cs) defs.push_back({"HEXEN_COMPUTE_PROXY", "1"});
    if (area_proxy) defs.push_back({"HEXEN_AREA_PROXY", "1"});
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

} // namespace

int main(int argc, char** argv) try {
    Opts o{};
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto need = [&]() -> std::string {
            if (i + 1 >= argc) throw std::runtime_error("Missing value for " + a);
            return argv[++i];
        };
        if (a == "--name") o.name = need();
        else if (a == "--hdr") o.hdr = std::atoi(need().c_str()) != 0;
        else if (a == "--render-pass") o.render_pass = std::atoi(need().c_str()) != 0;
        else if (a == "--grid-ring") o.grid_ring = std::atoi(need().c_str()) != 0;
        else if (a == "--host-grid") o.host_grid = std::atoi(need().c_str()) != 0;
        else if (a == "--discard") o.discard = std::atoi(need().c_str()) != 0;
        else if (a == "--defer-join") o.defer_join = std::atoi(need().c_str()) != 0;
        else if (a == "--high-proxy") o.high_proxy = std::atoi(need().c_str()) != 0;
        else if (a == "--compute-flow") o.compute_flow = std::atoi(need().c_str()) != 0;
        else if (a == "--area-proxy") o.area_proxy = std::atoi(need().c_str()) != 0;
        else if (a == "--run-flow") o.run_flow = std::atoi(need().c_str()) != 0;
        else if (a == "--depth") o.depth = std::clamp(std::atoi(need().c_str()), 1, 2);
        else if (a == "--pace-ms") o.pace_ms = std::max(0.0, std::atof(need().c_str()));
        else if (a == "--warmup") o.warmup = std::max(2, std::atoi(need().c_str()));
        else if (a == "--iters") o.iters = std::max(10, std::atoi(need().c_str()));
        else throw std::runtime_error("Unknown arg: " + a);
    }
    if (o.host_grid) o.grid_ring = true;

    ComPtr<ID3D11Device> d11;
    ComPtr<ID3D11DeviceContext> ctx11;
    ComPtr<ID3D12CommandQueue> directQ;
    Dx12Hybrid::create_capture(d11, ctx11, directQ);

    ComPtr<IDXGIDevice> dxgiDev;
    Dx12Hybrid::check(d11.As(&dxgiDev), "dxgi");
    ComPtr<IDXGIAdapter> adapter;
    Dx12Hybrid::check(dxgiDev->GetAdapter(&adapter), "adapter");
    ComPtr<IDXGIFactory2> factory;
    Dx12Hybrid::check(adapter->GetParent(IID_PPV_ARGS(&factory)), "factory");

    auto vs = compile_hlsl("vs", "vs_5_0", o.area_proxy, false);
    auto ps = compile_hlsl("ps", "ps_5_0", o.area_proxy, false);
    auto cs = compile_hlsl("csProxy", "cs_5_0", o.area_proxy, true);
    auto mid = o.area_proxy ? compile_hlsl("csAreaMid", "cs_5_0", true, true) : ComPtr<ID3DBlob>{};
    auto flowCs = o.compute_flow ? compile_hlsl("csFlow", "cs_5_0", o.area_proxy, true) : ComPtr<ID3DBlob>{};

    const DXGI_FORMAT outFmt = o.hdr ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;
    Dx12Hybrid gpu(adapter.Get(), d11.Get(), ctx11.Get(), UINT(o.width), UINT(o.height),
                   vs.Get(), ps.Get(), directQ.Get(),
                   /*high=*/false, /*isolate=*/false, cs.Get(), nullptr, nullptr,
                   UINT(o.g1w), UINT(o.g1h), UINT(o.g2w), UINT(o.g2h), outFmt, nullptr,
                   /*uma_proxy=*/false, o.grid_ring, o.host_grid, o.discard,
                   mid.Get(), cs.Get(), nullptr, nullptr, false, false, false, o.high_proxy, flowCs.Get());
    gpu.use_render_pass = o.render_pass;
    gpu.join_at_draw = o.defer_join;
    gpu.split_proxy = true;

    Dx12QueueTrace::Rows traceRows;
    gpu.trace = std::make_unique<Dx12QueueTrace>();
    gpu.trace->init(gpu, d11.Get(), traceRows, false);

    // Hidden offscreen popup HWND + CreateSwapChainForHwnd (identical to vk_apex_contention_bench;
    // avoids unbound DComp 60 ms Present throttle while never showing a visible window!)
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"HexEnDx12OverlapBenchWnd";
    RegisterClassW(&wc);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"HexEn DX12 Overlap Bench", WS_POPUP,
                                0, 0, o.width, o.height, nullptr, nullptr, wc.hInstance, nullptr);

    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Width = UINT(o.width);
    sd.Height = UINT(o.height);
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.Format = outFmt;
    sd.SampleDesc.Count = 1;
    sd.BufferCount = 3;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    sd.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
    ComPtr<IDXGISwapChain1> chain;
    Dx12Hybrid::check(factory->CreateSwapChainForHwnd(gpu.queue.Get(), hwnd, &sd, nullptr, nullptr, &chain), "swapchain");

    // 3-buffer direct 11on12 source texture ring (identical to live 3-buffer WGC!)
    const size_t bpp = o.hdr ? 8u : 4u;
    std::vector<uint8_t> pix(size_t(o.width) * size_t(o.height) * bpp);
    std::array<ComPtr<ID3D11Texture2D>, 3> srcRing;
    for (int k = 0; k < 3; ++k) {
        const float sh = float(k) * 0.03f;
        for (int y = 0; y < o.height; ++y) {
            const float fy = float(y) / float(o.height);
            for (int x = 0; x < o.width; ++x) {
                const float fx = float(x) / float(o.width);
                float r = 0.14f + 0.45f * fx + sh;
                float g = 0.12f + 0.38f * fy;
                float b = 0.18f + 0.24f * ((((x + k * 8) / 32 + y / 32) & 1) ? 1.0f : 0.0f);
                if (x >= 80 && x < 260 && y >= 60 && y < 104) { r = g = b = o.hdr ? 1.4f : 0.96f; }
                if (o.hdr) {
                    auto* dst = reinterpret_cast<uint16_t*>(pix.data() + (size_t(y) * size_t(o.width) + size_t(x)) * 8u);
                    dst[0] = f32_to_f16(r * 2.0f); dst[1] = f32_to_f16(g * 2.0f);
                    dst[2] = f32_to_f16(b * 2.0f); dst[3] = f32_to_f16(1.0f);
                } else {
                    auto* dst = pix.data() + (size_t(y) * size_t(o.width) + size_t(x)) * 4u;
                    dst[0] = uint8_t(std::clamp(b * 255.0f, 0.0f, 255.0f));
                    dst[1] = uint8_t(std::clamp(g * 255.0f, 0.0f, 255.0f));
                    dst[2] = uint8_t(std::clamp(r * 255.0f, 0.0f, 255.0f));
                    dst[3] = 255;
                }
            }
        }
        D3D11_TEXTURE2D_DESC td{UINT(o.width), UINT(o.height), 1, 1, outFmt, {1, 0},
                                D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0};
        D3D11_SUBRESOURCE_DATA init{pix.data(), UINT(o.width * bpp), 0};
        Dx12Hybrid::check(d11->CreateTexture2D(&td, &init, &srcRing[size_t(k)]), "srcTex");
    }

    const size_t cells = size_t(o.g2w) * size_t(o.g2h);
    std::vector<uint16_t> guideF16(cells * 4), editF16(cells * 4);
    for (int y = 0; y < o.g2h; ++y) {
        for (int x = 0; x < o.g2w; ++x) {
            size_t idx = (size_t(y) * size_t(o.g2w) + size_t(x)) * 4;
            bool occ = (x >= o.g2w / 2 && x < o.g2w / 2 + 12);
            guideF16[idx + 0] = f32_to_f16(0.25f + 0.50f * float(x) / float(o.g2w));
            guideF16[idx + 1] = f32_to_f16(0.20f + 0.45f * float(y) / float(o.g2h));
            guideF16[idx + 2] = f32_to_f16(0.28f);
            guideF16[idx + 3] = f32_to_f16(occ ? 0.0f : 1.0f);
            editF16[idx + 0] = f32_to_f16(0.06f);
            editF16[idx + 1] = f32_to_f16(0.04f);
            editF16[idx + 2] = f32_to_f16(-0.02f);
            editF16[idx + 3] = f32_to_f16(1.0f);
        }
    }

    HANDLE fenceEv = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HANDLE paceTimer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                              TIMER_MODIFY_STATE | SYNCHRONIZE);
    auto wait_fence = [&](ID3D12Fence* f, uint64_t val) {
        if (f->GetCompletedValue() >= val) return;
        f->SetEventOnCompletion(val, fenceEv);
        WaitForSingleObject(fenceEv, 5000);
    };
    auto sleep_precise = [&](double ms) {
        if (ms <= 0.15) return;
        if (paceTimer) {
            LARGE_INTEGER due{}; due.QuadPart = -LONGLONG(ms * 10000.0);
            if (SetWaitableTimer(paceTimer, &due, 0, nullptr, nullptr, FALSE)) {
                WaitForSingleObject(paceTimer, DWORD(ms + 25.0));
                return;
            }
        }
        Sleep(DWORD(std::max(1.0, ms)));
    };

    Settings st{o.width, o.height, o.width, o.height, 7, o.hdr ? 1 : 0, o.hdr ? 2.0f : 1.0f, 1};
    Pose ps0{0.0f, 0.0f, 1.35f, 1.0f, 0, 0, 1, 1 | 2 | 8};

    std::vector<double> wallMs, cpuSubmitUs;
    wallMs.reserve(size_t(o.iters));
    cpuSubmitUs.reserve(size_t(o.iters));
    double steadyT0 = 0.0, steadyT1 = 0.0;
    double nextArrival = qpc_ms();
    uint64_t lateFrames = 0;

    for (int i = 0; i < o.warmup + o.iters; ++i) {
        if (o.pace_ms > 0.0) {
            const double now = qpc_ms();
            if (now < nextArrival) sleep_precise(nextArrival - now);
            else if (i >= o.warmup && (now - nextArrival) > 2.0) { ++lateFrames; nextArrival = now; }
            nextArrival += o.pace_ms;
        }
        if (i == o.warmup) steadyT0 = qpc_ms();
        const double t0 = qpc_ms();
        Dx12Hybrid::Lease lease;
        while (!gpu.begin(srcRing[size_t(i % 3)].Get(), 0, 0, &lease)) {
            const uint64_t cur = gpu.retired();
            wait_fence(gpu.completed.Get(), cur + 1);
        }
        const double ts0 = qpc_ms();
        gpu.render(chain.Get(), st, ps0, true, false, nullptr, nullptr, /*proxy_only=*/true);
        const uint64_t ver = uint64_t(10 + (i / 2));
        gpu.render(chain.Get(), st, ps0, true, o.run_flow, editF16.data(), guideF16.data(),
                   /*proxy_only=*/false, nullptr, ver);
        const double ts1 = qpc_ms();
        lease.release();
        chain->Present(0, DXGI_PRESENT_ALLOW_TEARING);
        if (gpu.trace) gpu.trace->present();
        if (o.depth == 1) {
            wait_fence(gpu.completed.Get(), gpu.serial);
        }
        const double dt = qpc_ms() - t0;
        if (i >= o.warmup) {
            wallMs.push_back(dt);
            cpuSubmitUs.push_back((ts1 - ts0) * 1000.0);
        }
    }
    wait_fence(gpu.completed.Get(), gpu.serial);
    if (gpu.proxy_done) wait_fence(gpu.proxy_done.Get(), gpu.serial);
    steadyT1 = qpc_ms();
    if (gpu.trace) {
        for (UINT si = 0; si < Dx12Hybrid::slots; ++si) gpu.trace->collect(si, ctx11.Get());
    }

    std::vector<double> proxyGpuMs, drawGpuMs, totGpuMs;
    const size_t startRow = std::min(size_t(o.warmup), traceRows.size());
    for (size_t r = startRow; r < traceRows.size(); ++r) {
        const auto& row = traceRows[r];
        if (row.size() < 9) continue;
        const double pStart = row[4], pEnd = row[5], dStart = row[7], dEnd = row[8];
        if (pStart > 0 && pEnd > pStart) proxyGpuMs.push_back(pEnd - pStart);
        if (dStart > 0 && dEnd > dStart) drawGpuMs.push_back(dEnd - dStart);
        if (pStart > 0 && pEnd > pStart && dStart > 0 && dEnd > dStart)
            totGpuMs.push_back((pEnd - pStart) + (dEnd - dStart));
    }

    const double wallSec = std::max(1e-6, (steadyT1 - steadyT0) / 1000.0);
    Json out = {
        {"name", o.name},
        {"hdr", o.hdr},
        {"depth", o.depth},
        {"pace_ms", o.pace_ms},
        {"render_pass_cfg", o.render_pass},
        {"render_passes_tier", int(gpu.render_passes_tier)},
        {"list4_active", bool(gpu.ring[0].list4)},
        {"grid_ring", gpu.grid_ring},
        {"host_grid", gpu.host_grid},
        {"host_grid_fallback", gpu.host_grid_fallback},
        {"defer_join", gpu.join_at_draw},
        {"deferred_draws", gpu.deferred_draws},
        {"deferred_waits", gpu.deferred_waits},
        {"high_proxy", o.high_proxy},
        {"compute_flow", bool(gpu.flow_pso)},
        {"run_flow", o.run_flow},
        {"grid_uploads", gpu.grid_uploads},
        {"grid_reuses", gpu.grid_reuses},
        {"host_grid_writes", gpu.host_grid_writes},
        {"iters", o.iters},
        {"late_frames", lateFrames},
        {"fps", double(o.iters) / wallSec},
        {"wall_p50_ms", pct(wallMs, 0.50)},
        {"wall_p95_ms", pct(wallMs, 0.95)},
        {"cpu_submit_p50_us", pct(cpuSubmitUs, 0.50)},
        {"proxy_gpu_p50_ms", pct(proxyGpuMs, 0.50)},
        {"draw_gpu_p50_ms", pct(drawGpuMs, 0.50)},
        {"draw_gpu_p95_ms", pct(drawGpuMs, 0.95)},
        {"total_gpu_p50_ms", pct(totGpuMs, 0.50)},
        {"total_gpu_p95_ms", pct(totGpuMs, 0.95)},
    };
    if (paceTimer) CloseHandle(paceTimer);
    CloseHandle(fenceEv);
    std::cout << out.dump() << std::endl;
    chain.Reset();
    for (auto& s : srcRing) s.Reset();
    ctx11->Flush();
    gpu.trace.reset();
    DestroyWindow(hwnd);
    return 0;
} catch (const std::exception& ex) {
    std::cerr << "FATAL: " << ex.what() << "\n";
    return 1;
}
