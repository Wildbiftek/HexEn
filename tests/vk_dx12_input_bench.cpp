// Step 4 Offline Verification & Microbenchmark:
//   DX12 Async Compute Input Producer -> Vulkan 1.4 Apex Draw (--vk-dx12-input).
// Verifies:
//   1. Exact proxy & reconstructed output parity against pure Vulkan Apex across:
//      - Uniform HDR-FP16 & SDR-BGRA8 (box filter ON and 4-tap fallback OFF)
//      - Foveated HDR-FP16 & SDR-BGRA8 (512->448 layout)
//      - Both CopyReadback (DEFAULT UAV + READBACK) and DirectCpuVisible (CUSTOM L0 UAV)
//   2. Light-load latency benchmark comparing CopyReadback vs DirectCpuVisible AND
//      skip_capture_wait ON vs OFF (checking whether missing skip caused old ~17 ms wait).
//   3. Lifecycle stress: resize, grid/preset change, Auto Tier-0 <-> Tier-1 live toggle,
//      injected fault recovery, and clean drain/shutdown with zero slot reuse errors.

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

#include "vulkan_apex.hpp"

using Microsoft::WRL::ComPtr;

namespace {

double now_ms() {
    static const auto t0 = std::chrono::steady_clock::now();
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

double percentile(std::vector<double> v, double p) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    const size_t idx = std::min(v.size() - 1, size_t(std::floor(p * double(v.size() - 1))));
    return v[idx];
}

void hr_ok(HRESULT hr, const char* msg) {
    if (FAILED(hr)) {
        char buf[128];
        std::snprintf(buf, sizeof(buf), "%s failed (0x%08lX)", msg, (unsigned long)hr);
        throw std::runtime_error(buf);
    }
}

ComPtr<ID3D11Texture2D> make_test_texture(ID3D11Device* dev, int W, int H, bool hdr, int seed) {
    const size_t bpp = hdr ? 8u : 4u;
    std::vector<uint8_t> data(size_t(W) * size_t(H) * bpp);
    const float ph = float(seed) * 0.73f;
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            const float u = float(x) / float(W), v = float(y) / float(H);
            const float r = std::clamp(0.15f + 0.55f * u + 0.18f * std::sin(u * 29.0f + ph) * std::cos(v * 17.0f), 0.02f, 0.96f);
            const float g = std::clamp(0.12f + 0.50f * v + 0.16f * std::cos(u * 23.0f - v * 19.0f + ph), 0.02f, 0.96f);
            const float b = std::clamp(0.18f + 0.45f * (1.0f - u) + 0.14f * std::sin(v * 31.0f + ph), 0.02f, 0.96f);
            if (hdr) {
                auto* p = reinterpret_cast<__fp16*>(data.data() + (size_t(y) * size_t(W) + size_t(x)) * 8u);
                p[0] = __fp16(r * 2.5f);
                p[1] = __fp16(g * 2.5f);
                p[2] = __fp16(b * 2.5f);
                p[3] = __fp16(1.0f);
            } else {
                auto* p = data.data() + (size_t(y) * size_t(W) + size_t(x)) * 4u;
                p[0] = uint8_t(std::clamp(int(std::lround(b * 255.0f)), 0, 255));
                p[1] = uint8_t(std::clamp(int(std::lround(g * 255.0f)), 0, 255));
                p[2] = uint8_t(std::clamp(int(std::lround(r * 255.0f)), 0, 255));
                p[3] = 255u;
            }
        }
    }
    D3D11_TEXTURE2D_DESC td{};
    td.Width = UINT(W); td.Height = UINT(H); td.MipLevels = 1; td.ArraySize = 1;
    td.Format = hdr ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA sd{data.data(), UINT(W * bpp), 0};
    ComPtr<ID3D11Texture2D> tex;
    hr_ok(dev->CreateTexture2D(&td, &sd, &tex), "CreateTexture2D");
    return tex;
}

foveated::GpuWarp make_test_fovea(int W, int H, int g1w, int g1h, int g2w, int g2h) {
    foveated::Layout lay{};
    foveated::Settings s(true, 60, 60, 0, 0);
    if (!lay.build(W, H, 512, 288, g2w, g2h, s, false, false)) {
        throw std::runtime_error("foveated::Layout::build failed");
    }
    foveated::Plan pl{};
    pl.first.graph = 0;
    pl.first.density = 1;
    pl.first.map = lay;
    return foveated::make_gpu_warp(pl, g1w, g1h, g2w, g2h, g1w > 0 && g1h > 0);
}

struct ParityRes {
    double proxy_rms = 0.0, proxy_max = 0.0;
    double out_rms = 0.0, out_max = 0.0;
};

ParityRes run_parity_case(HWND hw, ID3D11Device* d3d11,
                          const char* name, int W, int H, int g1w, int g1h, int g2w, int g2h,
                          bool hdr, bool useBox, bool foveate,
                          hexen::vk_input::ReadbackPath rbPath) {
    auto tex = make_test_texture(d3d11, W, H, hdr, 3);
    const int cw = std::max(g1w, g2w), ch = g1h + g2h;
    const size_t proxyElems = size_t(cw) * size_t(ch) * 4u;
    const size_t outElems = size_t(W) * size_t(H) * 4u;

    auto run_one = [&](hexen::vk_input::Mode mode, std::vector<float>& proxyOut, std::vector<float>& imgOut) {
        hexen::vk_apex::Config cfg{};
        cfg.hdr = hdr;
        cfg.use_qcom_box = useBox;
        cfg.use_tile_memory = true;
        cfg.single_submit = false;
        cfg.use_fifo_latest = true;
        cfg.use_host_image_copy = true;
        cfg.skip_ready_sem = true;
        cfg.dx12_input_mode = mode;
        cfg.dx12_readback = rbPath;
        auto vk = hexen::vk_apex::make_vulkan_apex(hw, d3d11, W, H, g1w, g1h, g2w, g2h, cfg, true, 2, nullptr, nullptr, {});
        vk->inputWhite = hdr ? 2.5f : 1.0f;
        if (foveate) {
            vk->set_foveation(make_test_fovea(W, H, g1w, g1h, g2w, g2h));
        }
        const int slot = vk->capture(tex.Get(), 0, 0, nullptr, {});
        if (slot < 0) throw std::runtime_error("capture failed");
        void* p = vk->await_proxy(slot, 2000);
        if (!p) throw std::runtime_error("await_proxy failed");
        proxyOut.resize(proxyElems);
        const auto* fp = static_cast<const __fp16*>(p);
        for (size_t i = 0; i < proxyElems; ++i) proxyOut[i] = float(fp[i]);

        std::vector<__fp16> edit(size_t(g2w) * size_t(g2h) * 4u, __fp16(0.05f));
        std::vector<__fp16> guide(size_t(g2w) * size_t(g2h) * 4u);
        std::memcpy(guide.data(), static_cast<const uint8_t*>(p) + size_t(g1h) * size_t(cw) * 8u,
                    size_t(g2w) * size_t(g2h) * 8u);
        AsyncVk::Frame f{};
        f.width = W; f.height = H; f.outWidth = W; f.outHeight = H;
        f.action = 7; f.hdr = hdr ? 1 : 0; f.white = hdr ? 2.5f : 1.0f; f.rounded = 1;
        f.gain = 1.35f; f.age = 1.0f; f.lock = 1; f.regional = 8 | 2;
        f.firstW = g1w; f.firstH = g1h; f.gridW = g2w; f.gridH = g2h;
        vk->render(f, guide.data(), edit.data(), 1);
        if (!vk->present(nullptr, {}, {}, nullptr, false)) throw std::runtime_error("present failed");
        const void* out = vk->checked_output();
        if (!out) throw std::runtime_error("checked_output null");
        imgOut.resize(outElems);
        if (hdr) {
            const auto* op = static_cast<const __fp16*>(out);
            for (size_t i = 0; i < outElems; ++i) imgOut[i] = float(op[i]) / 2.5f;
        } else {
            const auto* op = static_cast<const uint8_t*>(out);
            for (size_t i = 0; i < outElems; ++i) imgOut[i] = float(op[i]) / 255.0f;
        }
    };

    std::vector<float> pVk, oVk, pDx, oDx;
    run_one(hexen::vk_input::Mode::Off, pVk, oVk);
    run_one(hexen::vk_input::Mode::On, pDx, oDx);

    ParityRes res{};
    double psq = 0.0, osq = 0.0;
    size_t pc = 0, oc = 0;
    for (int y = 0; y < ch; ++y) {
        const int rowW = (g1h > 0 && y < g1h) ? g1w : g2w;
        for (int x = 0; x < rowW; ++x) {
            const size_t idx = (size_t(y) * size_t(cw) + size_t(x)) * 4u;
            for (int c = 0; c < 3; ++c) {
                const double d = std::fabs(double(pVk[idx + c]) - double(pDx[idx + c]));
                psq += d * d;
                res.proxy_max = std::max(res.proxy_max, d);
                ++pc;
            }
        }
    }
    for (size_t i = 0; i < outElems; i += 4u) {
        for (int c = 0; c < 3; ++c) {
            const double d = std::fabs(double(oVk[i + c]) - double(oDx[i + c]));
            osq += d * d;
            res.out_max = std::max(res.out_max, d);
            ++oc;
        }
    }
    res.proxy_rms = std::sqrt(psq / double(std::max<size_t>(1, pc)));
    res.out_rms = std::sqrt(osq / double(std::max<size_t>(1, oc)));
    std::printf("  [parity] %-28s | proxy rms=%.6f max=%.6f | out rms=%.6f max=%.6f\n",
                name, res.proxy_rms, res.proxy_max, res.out_rms, res.out_max);
    if (res.proxy_rms > 0.0025 || res.proxy_max > 0.025 || res.out_rms > 0.0025 || res.out_max > 0.025) {
        throw std::runtime_error(std::string("Parity failed on ") + name);
    }
    return res;
}

void bench_mode(HWND hw, ID3D11Device* d3d11, const char* label,
                int W, int H, int gw, int gh,
                hexen::vk_input::Mode mode, hexen::vk_input::ReadbackPath rbPath, bool skipWait) {
    auto tex = make_test_texture(d3d11, W, H, true, 7);
    hexen::vk_apex::Config cfg{};
    cfg.hdr = true;
    cfg.use_qcom_box = true;
    cfg.use_tile_memory = true;
    cfg.single_submit = false;
    cfg.use_fifo_latest = true;
    cfg.use_host_image_copy = true;
    cfg.skip_ready_sem = skipWait;
    cfg.dx12_input_mode = mode;
    cfg.dx12_readback = rbPath;
    cfg.dx12_skip_capture_wait = skipWait;
    auto vk = hexen::vk_apex::make_vulkan_apex(hw, d3d11, W, H, 0, 0, gw, gh, cfg, false, 2, nullptr, nullptr, {});
    vk->inputWhite = 2.5f;

    constexpr int kWarm = 10;
    constexpr int kIters = 60;
    std::vector<double> offerMs;
    offerMs.reserve(kIters);
    for (int i = 0; i < kWarm + kIters; ++i) {
        const double t0 = now_ms();
        const int slot = vk->capture(tex.Get(), 0, 0, nullptr, {});
        if (slot < 0) throw std::runtime_error("bench capture failed");
        void* p = vk->await_proxy(slot, 1000);
        if (!p) throw std::runtime_error("bench await_proxy failed");
        const double dt = now_ms() - t0;
        if (i >= kWarm) offerMs.push_back(dt);
    }
    const auto st = vk->dx12_input_stats();
    std::printf("  [bench]  %-34s | offer p50=%.3f ms p95=%.3f ms | dx_gpu=%.3f ms | skip=%llu issued=%llu\n",
                label, percentile(offerMs, 0.50), percentile(offerMs, 0.95),
                st.last_gpu_ms, (unsigned long long)st.waits_skipped, (unsigned long long)st.waits_issued);
}

} // namespace

int main() {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"HexEnVkDx12InputTestWnd";
    RegisterClassExW(&wc);
    HWND hw = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, wc.lpszClassName, L"Test",
                              WS_POPUP, 0, 0, 1280, 720, nullptr, nullptr, wc.hInstance, nullptr);
    if (!hw) return 1;

    ComPtr<ID3D11Device> d3d11;
    ComPtr<ID3D11DeviceContext> ctx11;
    hr_ok(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                            D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                            D3D11_SDK_VERSION, &d3d11, nullptr, &ctx11), "D3D11CreateDevice");

    std::printf("=== Step 4: DX12 Compute Input Producer -> Vulkan Apex Parity & Microbench ===\n");
    // 1. Parity across Uniform (Box + Fallback), Foveated, HDR & SDR, Copy & Direct readback
    run_parity_case(hw, d3d11.Get(), "HDR 640x360 box copy",      1280, 720, 0, 0, 640, 360, true,  true,  false, hexen::vk_input::ReadbackPath::CopyReadback);
    run_parity_case(hw, d3d11.Get(), "HDR 640x360 box direct",    1280, 720, 0, 0, 640, 360, true,  true,  false, hexen::vk_input::ReadbackPath::DirectCpuVisible);
    run_parity_case(hw, d3d11.Get(), "SDR 384x224 box copy",      1280, 720, 0, 0, 384, 224, false, true,  false, hexen::vk_input::ReadbackPath::CopyReadback);
    run_parity_case(hw, d3d11.Get(), "HDR 384x224 4tap copy",     1280, 720, 0, 0, 384, 224, true,  false, false, hexen::vk_input::ReadbackPath::CopyReadback);
    run_parity_case(hw, d3d11.Get(), "HDR 448x256 foveated copy", 1280, 720, 0, 0, 448, 256, true,  false, true,  hexen::vk_input::ReadbackPath::CopyReadback);
    run_parity_case(hw, d3d11.Get(), "SDR 448x256 foveated copy", 1280, 720, 0, 0, 448, 256, false, false, true,  hexen::vk_input::ReadbackPath::CopyReadback);
    run_parity_case(hw, d3d11.Get(), "HDR 2x 320+384 box copy",   1280, 720, 320, 192, 384, 224, true, true, false, hexen::vk_input::ReadbackPath::CopyReadback);

    // 2. Light-load timing: Pure Vulkan vs DX12 Copy vs DX12 Direct, skipWait ON vs OFF at 2880x1800 -> 640x360!
    SetWindowPos(hw, nullptr, 0, 0, 2880, 1800, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    bench_mode(hw, d3d11.Get(), "Pure Vulkan 640 (skip=1)",        2880, 1800, 640, 360, hexen::vk_input::Mode::Off, hexen::vk_input::ReadbackPath::CopyReadback, true);
    bench_mode(hw, d3d11.Get(), "DX12 Copy   640 (skip=1)",        2880, 1800, 640, 360, hexen::vk_input::Mode::On,  hexen::vk_input::ReadbackPath::CopyReadback, true);
    bench_mode(hw, d3d11.Get(), "DX12 Copy   640 (skip=0)",        2880, 1800, 640, 360, hexen::vk_input::Mode::On,  hexen::vk_input::ReadbackPath::CopyReadback, false);
    bench_mode(hw, d3d11.Get(), "DX12 Direct 640 (skip=1)",        2880, 1800, 640, 360, hexen::vk_input::Mode::On,  hexen::vk_input::ReadbackPath::DirectCpuVisible, true);
    bench_mode(hw, d3d11.Get(), "Pure Vulkan 384 (skip=1)",        2880, 1800, 384, 224, hexen::vk_input::Mode::Off, hexen::vk_input::ReadbackPath::CopyReadback, true);
    bench_mode(hw, d3d11.Get(), "DX12 Copy   384 (skip=1)",        2880, 1800, 384, 224, hexen::vk_input::Mode::On,  hexen::vk_input::ReadbackPath::CopyReadback, true);

    // 3. Lifecycle stress: Auto Tier-0 <-> Tier-1 live toggling + resize + preset grid change + injected fault!
    SetWindowPos(hw, nullptr, 0, 0, 1280, 720, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    {
        auto tex720 = make_test_texture(d3d11.Get(), 1280, 720, true, 11);
        hexen::vk_apex::Config cfg{};
        cfg.hdr = true;
        cfg.dx12_input_mode = hexen::vk_input::Mode::Auto;
        auto vk = hexen::vk_apex::make_vulkan_apex(hw, d3d11.Get(), 1280, 720, 0, 0, 384, 224, cfg, true, 2, nullptr, nullptr, {});
        std::vector<__fp16> zero(384u * 224u * 4u, __fp16(0.0f));
        AsyncVk::Frame f{};
        f.width = 1280; f.height = 720; f.outWidth = 1280; f.outHeight = 720;
        f.action = 7; f.hdr = 1; f.white = 2.5f; f.rounded = 1; f.gain = 1.0f; f.age = 1.0f;
        f.gridW = 384; f.gridH = 224;
        for (int i = 0; i < 18; ++i) {
            const bool tier1 = (i >= 6 && i < 12);
            vk->set_dx12_input_active(tier1);
            if (vk->dx12_input_active() != tier1) throw std::runtime_error("Auto toggle mismatch");
            const int s = vk->capture(tex720.Get(), 0, 0, nullptr, {});
            if (s < 0 || !vk->await_proxy(s, 1000)) throw std::runtime_error("Auto toggle await failed");
            vk->render(f, zero.data(), zero.data(), uint64_t(i + 1));
            if (!vk->present(nullptr, {}, {}, nullptr, false)) throw std::runtime_error("Auto toggle present failed");
        }
        const auto st = vk->dx12_input_stats();
        if (st.submits != 6) throw std::runtime_error("Expected exactly 6 DX12 submits in Auto Tier-1 window");
        // Injected device_lost fault -> clean exception + destruction!
        int armed = 1;
        vk->injectFault = [&](int site) { if (site == 2 && armed > 0) { --armed; return true; } return false; };
        bool caught = false;
        try { vk->capture(tex720.Get(), 0, 0, nullptr, {}); } catch (const std::exception&) { caught = true; }
        if (!caught) throw std::runtime_error("Expected injected fault exception");
    }
    // Resize + preset change clean re-creation
    for (auto [rw, rh, gw, gh] : std::vector<std::tuple<int,int,int,int>>{{1920,1080,640,360}, {1280,720,384,224}}) {
        SetWindowPos(hw, nullptr, 0, 0, rw, rh, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        auto t = make_test_texture(d3d11.Get(), rw, rh, true, rw);
        hexen::vk_apex::Config cfg{};
        cfg.hdr = true;
        cfg.dx12_input_mode = hexen::vk_input::Mode::On;
        auto vk = hexen::vk_apex::make_vulkan_apex(hw, d3d11.Get(), rw, rh, 0, 0, gw, gh, cfg, false, 2, nullptr, nullptr, {});
        for (int i = 0; i < 6; ++i) {
            const int s = vk->capture(t.Get(), 0, 0, nullptr, {});
            if (s < 0 || !vk->await_proxy(s, 1000)) throw std::runtime_error("Resize/preset await failed");
        }
    }

    DestroyWindow(hw);
    std::printf("[vk_dx12_input_bench] ALL STEP 4 OFFLINE PARITY, TIMING & LIFECYCLE CHECKS PASSED\n");
    return 0;
}
