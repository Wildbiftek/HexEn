// Hardware verification of Step 2: Vulkan draw service & queue-wait timing at 24, 60, and 120 FPS.
// Proves on real Adreno silicon (both calibrated VK_KHR_calibrated_timestamps AND observed-fence
// fallback when the extension is hidden) that reported draw service stays flat on an idle GPU
// instead of growing with 3x frame interval, keeping vk_contention::Policy at Tier 0.

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#define VK_NO_PROTOTYPES
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <vulkan/vulkan.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

#include "vulkan_apex.hpp"
#include "vk_contention_policy.hpp"

using Microsoft::WRL::ComPtr;

namespace {

void hr_check(HRESULT hr, const char* what) {
    if (FAILED(hr)) throw std::runtime_error(std::string(what) + " failed");
}

HWND make_hidden_window(int w, int h) {
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"HexEnVkDrawTimingTest";
    RegisterClassW(&wc);
    RECT r{0, 0, w, h};
    AdjustWindowRect(&r, WS_POPUP, FALSE);
    HWND hw = CreateWindowExW(0, wc.lpszClassName, L"vk-draw-timing", WS_POPUP,
                              0, 0, r.right - r.left, r.bottom - r.top,
                              nullptr, nullptr, wc.hInstance, nullptr);
    if (!hw) throw std::runtime_error("CreateWindowExW failed");
    return hw;
}

double qpc_now_ms() {
    static double scale = []() {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return 1000.0 / double(f.QuadPart);
    }();
    LARGE_INTEGER t{};
    QueryPerformanceCounter(&t);
    return double(t.QuadPart) * scale;
}

double median_of(std::vector<double> v) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

struct RateResult {
    double fps = 0.0;
    double svc_med_ms = 0.0;
    double gpu_med_ms = 0.0;
    double qw_med_ms = 0.0;
    int final_tier = 0;
    uint64_t non_zero_tiers = 0;
    bool calibrated = false;
};

RateResult run_rate(ID3D11Device* dev, HWND hwnd, ID3D11Texture2D* tex,
                    const std::vector<uint16_t>& guide, const std::vector<uint16_t>& edit,
                    double targetFps, bool disableCalibrated) {
    const int W = 960, H = 540, GW = 384, GH = 224;
    hexen::vk_apex::Config cfg{};
    cfg.hdr = true;
    cfg.use_qcom_box = true;
    cfg.use_tile_memory = true;
    cfg.use_fifo_latest = true; // offscreen pacing controlled explicitly by sleep between submits
    cfg.present_wait_depth = 0;
    cfg.disable_calibrated_timestamps = disableCalibrated;

    hexen::vk_apex::Caps caps{};
    AsyncVk::DirectStats dstats{};
    AsyncVk::Trial tr{};
    auto vk = hexen::vk_apex::make_vulkan_apex(
        hwnd, dev, W, H, 0, 0, GW, GH, cfg, /*verify=*/false, 0, nullptr, &dstats, tr, &caps);

    if (disableCalibrated && vk->draw_timing_calibrated()) {
        throw std::runtime_error("disable_calibrated_timestamps failed to disable calibrated clock");
    }

    hexen::vk_contention::Policy pol;
    pol.configure(hexen::vk_contention::Config{});

    std::vector<double> svcs, gpus, qws;
    const double periodMs = 1000.0 / targetFps;
    const int nFrames = (targetFps <= 30.0) ? 24 : 36;

    double nextT = qpc_now_ms();
    for (int f = 0; f < nFrames; ++f) {
        const double now = qpc_now_ms();
        if (now < nextT) {
            const DWORD sl = DWORD(std::max(0.0, std::floor(nextT - now)));
            if (sl > 0) Sleep(sl);
            while (qpc_now_ms() < nextT) SwitchToThread();
        }
        nextT = qpc_now_ms() + periodMs;

        const int slot = vk->capture(tex, 0, 0, nullptr, nullptr);
        if (slot < 0) throw std::runtime_error("vk->capture failed");
        AsyncVk::Frame fr{};
        fr.width = W; fr.height = H; fr.outWidth = W; fr.outHeight = H;
        fr.action = 1; fr.hdr = 1; fr.white = 1.0f; fr.rounded = 1;
        fr.gain = 1.35f / 255.0f;
        fr.gridW = GW; fr.gridH = GH;
        vk->render_slot(slot, fr, guide.data(), edit.data(), uint64_t(f + 1));
        if (!vk->present(nullptr, {}, {}, nullptr, false)) {
            throw std::runtime_error("vk->present failed");
        }
        // Give fence-observer fallback a tiny moment on fast 120 FPS ticks before reading
        if (disableCalibrated) Sleep(2);
        vk->poll_completed_timestamps();

        const double svc = vk->last_draw_service_ms();
        const double gpu = vk->last_real_draw_gpu_ms();
        const double qw = vk->last_draw_queue_wait_ms();
        if (f >= 6 && svc > 0.0) {
            svcs.push_back(svc);
            if (gpu > 0.0) gpus.push_back(gpu);
            if (qw >= 0.0) qws.push_back(qw);
            pol.observe(svc, gpu, false, targetFps);
        }
    }
    vk->drain();

    RateResult r{};
    r.fps = targetFps;
    r.svc_med_ms = median_of(svcs);
    r.gpu_med_ms = median_of(gpus);
    r.qw_med_ms = median_of(qws);
    r.final_tier = int(pol.tier());
    r.non_zero_tiers = pol.stats().frames_tier1 + pol.stats().frames_tier2;
    r.calibrated = vk->draw_timing_calibrated();
    return r;
}

} // namespace

int main() {
    try {
        const int W = 960, H = 540, GW = 384, GH = 224;
        HWND hwnd = make_hidden_window(W, H);
        ComPtr<ID3D11Device> dev;
        ComPtr<ID3D11DeviceContext> ctx;
        D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_1;
        hr_check(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
                                   &fl, 1, D3D11_SDK_VERSION, &dev, nullptr, &ctx),
                 "D3D11CreateDevice");

        D3D11_TEXTURE2D_DESC td{};
        td.Width = W; td.Height = H; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        std::vector<uint16_t> px(size_t(W) * H * 4u, 0x3800u); // 0.5 FP16
        D3D11_SUBRESOURCE_DATA sd{px.data(), UINT(W * 8), 0};
        ComPtr<ID3D11Texture2D> tex;
        hr_check(dev->CreateTexture2D(&td, &sd, &tex), "CreateTexture2D");

        std::vector<uint16_t> guide(size_t(GW) * GH * 4u, 0x3800u);
        std::vector<uint16_t> edit(size_t(GW) * GH * 4u, 0x0000u);

        for (bool disableCal : {false, true}) {
            const char* modeName = disableCal ? "FENCE_FALLBACK" : "CALIBRATED_GPU";
            std::printf("\n=== [vk_draw_timing] Mode: %s ===\n", modeName);
            RateResult r24 = run_rate(dev.Get(), hwnd, tex.Get(), guide, edit, 24.0, disableCal);
            RateResult r60 = run_rate(dev.Get(), hwnd, tex.Get(), guide, edit, 60.0, disableCal);
            RateResult r120 = run_rate(dev.Get(), hwnd, tex.Get(), guide, edit, 120.0, disableCal);
            for (const auto& r : {r24, r60, r120}) {
                std::printf("  %3.0f FPS (cal=%d): svc_med=%.2fms gpu_med=%.2fms qw_med=%.2fms tier=%d nonZero=%llu\n",
                            r.fps, int(r.calibrated), r.svc_med_ms, r.gpu_med_ms, r.qw_med_ms,
                            r.final_tier, (unsigned long long)r.non_zero_tiers);
                if (!(r.svc_med_ms > 0.0 && r.svc_med_ms < 12.0)) {
                    throw std::runtime_error("Idle draw service out of flat bounds (> 12 ms or 0)!");
                }
                if (r.final_tier != 0 || r.non_zero_tiers > 0) {
                    throw std::runtime_error("Idle GPU tripped non-zero contention tier!");
                }
            }
            // Key Step 2 invariant: 24 FPS idle MUST NOT scale up with 3x frame interval (125 ms vs 25 ms)!
            if (r24.svc_med_ms > r120.svc_med_ms + 8.0) {
                throw std::runtime_error("Idle 24 FPS draw service grew with frame interval!");
            }
        }
        DestroyWindow(hwnd);
        std::printf("\n[vk_draw_timing] ALL HARDWARE CHECKS PASSED\n");
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[vk_draw_timing] FAILED: %s\n", e.what());
        return 1;
    }
}
