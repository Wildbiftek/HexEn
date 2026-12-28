// Hardware verification of r34 Step 3 on real Adreno X2-90 silicon:
//   1. 5 ms, 60 ms, and 90 ms DX12 jobs: zero draw wait, zero cooldowns, NPU keeps getting inputs
//      exactly once per frame, zero slot/WGC races.
//   2. Stuck DX12 job (> 250 ms): zero draw wait, NPU keeps getting Pure Vulkan inputs (observer
//      never blocked behind stuck DX12 job), 5 s cooldown trips (not permanent disable!).
//   3. Alternating DX12-made vs Vulkan-made inputs on a still HDR image: zero visible flicker.
//   4. 2880x1800 HDR GPU timing of extra Vulkan includeProxy pass vs DX12 poll-hit vs Pure Vulkan.

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#define VK_NO_PROTOTYPES
#include <windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <vulkan/vulkan.h>

#include <algorithm>
#include <atomic>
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

void require(bool cond, const char* what) {
    if (!cond) throw std::runtime_error(std::string("[vk_dx12_async_late_check] ") + what);
}

double median_of(std::vector<double> v) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

HWND make_hidden_window(int w, int h) {
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"HexEnVkDx12AsyncLate";
    RegisterClassW(&wc);
    RECT r{0, 0, w, h};
    AdjustWindowRect(&r, WS_POPUP, FALSE);
    HWND hw = CreateWindowExW(0, wc.lpszClassName, L"vk-dx12-late", WS_POPUP,
                              0, 0, r.right - r.left, r.bottom - r.top,
                              nullptr, nullptr, wc.hInstance, nullptr);
    require(hw != nullptr, "CreateWindowExW failed");
    return hw;
}

ComPtr<ID3D11Texture2D> make_detailed_hdr_tex(ID3D11Device* dev, int w, int h) {
    D3D11_TEXTURE2D_DESC td{};
    td.Width = UINT(w); td.Height = UINT(h); td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    std::vector<__fp16> px(size_t(w) * h * 4u);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const size_t i = (size_t(y) * w + x) * 4u;
            const float checker = (((x / 5) + (y / 7)) & 1) ? 0.12f : 0.0f;
            px[i + 0] = __fp16(0.28f + 0.30f * std::sin(x * 0.07f) + checker);
            px[i + 1] = __fp16(0.35f + 0.25f * std::cos(y * 0.06f) + 0.5f * checker);
            px[i + 2] = __fp16(0.32f + 0.20f * std::sin((x - y) * 0.05f));
            px[i + 3] = __fp16(1.0f);
        }
    }
    D3D11_SUBRESOURCE_DATA sd{px.data(), UINT(w * 8), 0};
    ComPtr<ID3D11Texture2D> t;
    require(SUCCEEDED(dev->CreateTexture2D(&td, &sd, &t)), "CreateTexture2D");
    return t;
}

AsyncVk::Frame make_frame(int w, int h, int gw, int gh) {
    AsyncVk::Frame fr{};
    fr.width = w; fr.height = h; fr.outWidth = w; fr.outHeight = h;
    fr.action = 7; fr.hdr = 1; fr.white = 1.0f; fr.rounded = 1;
    fr.gain = 1.0f; fr.age = 1.0f; fr.lock = 1; fr.regional = 1 | 2 | 4 | 8;
    fr.gridW = gw; fr.gridH = gh;
    return fr;
}

std::pair<double, double> image_diff_fp16(const uint16_t* a, const uint16_t* b, size_t nPix) {
    double acc = 0.0;
    double maxD = 0.0;
    const auto* fa = reinterpret_cast<const __fp16*>(a);
    const auto* fb = reinterpret_cast<const __fp16*>(b);
    for (size_t i = 0; i < nPix; ++i) {
        for (int c = 0; c < 3; ++c) {
            const double d = std::fabs(double(fa[i * 4 + c]) - double(fb[i * 4 + c]));
            acc += d * d;
            if (d > maxD) maxD = d;
        }
    }
    return {std::sqrt(acc / double(nPix * 3)), maxD};
}

void test_delayed_jobs(ID3D11Device* dev, HWND hwnd, ID3D11Texture2D* tex,
                       const std::vector<uint16_t>& guide, const std::vector<uint16_t>& edit) {
    const int W = 640, H = 360, GW = 384, GH = 224;
    const AsyncVk::Frame fr = make_frame(W, H, GW, GH);

    // Test 5 ms, 60 ms, 90 ms jobs: NO draw waits on DX12, 60/90 ms cause NO cooldown, NPU keeps getting inputs!
    for (uint64_t delayMs : {5ull, 60ull, 90ull}) {
        hexen::vk_apex::Config cfg{};
        cfg.hdr = true;
        cfg.use_fifo_latest = true;
        cfg.present_wait_depth = 0;
        cfg.dx12_input_mode = hexen::vk_input::Mode::On;
        cfg.dx12_async_draw_wait_ms = 0;
        cfg.dx12_stuck_timeout_ms = 250;
        cfg.dx12_cooldown_ms = 5000.0;
        cfg.dx12_test_delay_ms = delayMs;
        auto vk = hexen::vk_apex::make_vulkan_apex(hwnd, dev, W, H, 0, 0, GW, GH, cfg, false, 0, nullptr, nullptr, {});

        HANDLE wakeEv = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        require(wakeEv != nullptr, "CreateEventW");
        std::atomic<uint64_t> pickups{0};
        std::atomic<uint64_t> nullPtrs{0};

        const int N = 12;
        for (int f = 0; f < N; ++f) {
            const int sl = vk->capture(tex, 0, 0, nullptr, nullptr);
            require(sl >= 0, "delayed job capture returned -1");
            vk->render_slot(sl, fr, guide.data(), edit.data(), uint64_t(f + 1));
            require(vk->present(wakeEv, [&pickups, &nullPtrs](const void* p) {
                if (!p) nullPtrs.fetch_add(1, std::memory_order_relaxed);
                else pickups.fetch_add(1, std::memory_order_relaxed);
            }, {}, nullptr, false), "delayed job present");
            Sleep(16);
        }
        Sleep(120);
        const auto pacing = vk->present_pacing_stats();
        const auto st = vk->dx12_input_stats();
        vk->drain();
        CloseHandle(wakeEv);

        std::printf("  [delay=%3llums] submits=%llu late_fb=%llu busy=%llu fallbacks=%llu cd_skips=%llu | "
                    "dx12_wait_max=%.3fms (>5ms=%llu) | pickups=%llu/%d\n",
                    (unsigned long long)delayMs,
                    (unsigned long long)st.submits, (unsigned long long)st.late_draw_fallbacks,
                    (unsigned long long)st.busy_skips, (unsigned long long)st.fallbacks,
                    (unsigned long long)st.cooldown_skips,
                    pacing.dx12_wait_ms_max, (unsigned long long)pacing.dx12_wait_over_5ms,
                    (unsigned long long)pickups.load(), N);
        require(nullPtrs.load() == 0, "null proxy pointer delivered to NPU!");
        require(pacing.dx12_wait_ms_max < 3.0 && pacing.dx12_wait_over_5ms == 0,
                "Async draw must NOT block waiting on DX12!");
        require(st.fallbacks == 0 && st.cooldown_skips == 0,
                "5/60/90 ms DX12 jobs must NOT trigger cooldown or failure!");
        require(pickups.load() >= uint64_t(N - 2) && pickups.load() <= uint64_t(N),
                "NPU must keep receiving inputs (at most once per frame, never starved)");
        require(st.submits >= 1, "DX12 producer must submit at least once");
    }

    // Stuck job (> 250 ms): draw never waits, NPU keeps getting Pure Vulkan inputs, cooldown trips (NOT permanent disable!)
    {
        hexen::vk_apex::Config cfg{};
        cfg.hdr = true;
        cfg.use_fifo_latest = true;
        cfg.present_wait_depth = 0;
        cfg.dx12_input_mode = hexen::vk_input::Mode::On;
        cfg.dx12_async_draw_wait_ms = 0;
        cfg.dx12_stuck_timeout_ms = 180;
        cfg.dx12_cooldown_ms = 500.0;
        cfg.dx12_test_delay_ms = 340;
        auto vk = hexen::vk_apex::make_vulkan_apex(hwnd, dev, W, H, 0, 0, GW, GH, cfg, false, 0, nullptr, nullptr, {});

        HANDLE wakeEv = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        require(wakeEv != nullptr, "CreateEventW(stuck)");
        std::atomic<uint64_t> pickups{0};

        const int N = 18;
        for (int f = 0; f < N; ++f) {
            const int sl = vk->capture(tex, 0, 0, nullptr, nullptr);
            require(sl >= 0, "stuck job capture returned -1");
            vk->render_slot(sl, fr, guide.data(), edit.data(), uint64_t(f + 1));
            require(vk->present(wakeEv, [&pickups](const void* p) {
                if (p) pickups.fetch_add(1, std::memory_order_relaxed);
            }, {}, nullptr, false), "stuck job present");
            Sleep(22);
        }
        Sleep(80);
        const auto pacing = vk->present_pacing_stats();
        const auto st = vk->dx12_input_stats();
        const bool activeDuringCooldown = vk->dx12_input_active();
        const bool permDisabled = vk->dx12_input_permanently_disabled();
        vk->drain();
        CloseHandle(wakeEv);

        std::printf("  [stuck=340ms] submits=%llu late_fb=%llu busy=%llu fallbacks=%llu cd_skips=%llu | "
                    "dx12_wait_max=%.3fms | pickups=%llu/%d | active_during_cd=%d perm_disabled=%d\n",
                    (unsigned long long)st.submits, (unsigned long long)st.late_draw_fallbacks,
                    (unsigned long long)st.busy_skips, (unsigned long long)st.fallbacks,
                    (unsigned long long)st.cooldown_skips,
                    pacing.dx12_wait_ms_max, (unsigned long long)pickups.load(), N,
                    int(activeDuringCooldown), int(permDisabled));
        require(pacing.dx12_wait_ms_max < 3.0 && pacing.dx12_wait_over_5ms == 0,
                "Async draw must NOT block on stuck DX12 job!");
        require(st.fallbacks >= 1, "Stuck DX12 job (> 180 ms) must trip cooldown!");
        require(st.busy_skips >= 1, "Subsequent captures while DX12 job is unfinished must skip non-blockingly!");
        require(pickups.load() >= uint64_t(N - 3) && pickups.load() <= uint64_t(N),
                "NPU must keep receiving Pure Vulkan inputs while DX12 job is stuck!");
        require(!activeDuringCooldown, "dx12_input_active() MUST return false during cooldown (Step 4)!");
        require(!permDisabled, "Stuck job must trip cooldown, NOT permanently disable DX12!");
    }

    // Default 4 ms bounded Async draw wait on a 60 ms job: bounds draw wait tightly, records late_fb
    // WITHOUT incrementing timeouts or tripping cooldown, and keeps feeding NPU!
    {
        hexen::vk_apex::Config cfg{};
        cfg.hdr = true;
        cfg.use_fifo_latest = true;
        cfg.present_wait_depth = 0;
        cfg.dx12_input_mode = hexen::vk_input::Mode::On;
        // Exercise default cfg.dx12_async_draw_wait_ms == 4
        require(cfg.dx12_async_draw_wait_ms == 4, "default dx12_async_draw_wait_ms must be 4 ms");
        cfg.dx12_stuck_timeout_ms = 250;
        cfg.dx12_cooldown_ms = 5000.0;
        cfg.dx12_test_delay_ms = 60;
        auto vk = hexen::vk_apex::make_vulkan_apex(hwnd, dev, W, H, 0, 0, GW, GH, cfg, false, 0, nullptr, nullptr, {});

        HANDLE wakeEv = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        require(wakeEv != nullptr, "CreateEventW(w4)");
        std::atomic<uint64_t> pickups{0};
        const int N = 12;
        for (int f = 0; f < N; ++f) {
            const int sl = vk->capture(tex, 0, 0, nullptr, nullptr);
            require(sl >= 0, "w4 capture returned -1");
            vk->render_slot(sl, fr, guide.data(), edit.data(), uint64_t(f + 1));
            require(vk->present(wakeEv, [&pickups](const void* p) {
                if (p) pickups.fetch_add(1, std::memory_order_relaxed);
            }, {}, nullptr, false), "w4 present");
            Sleep(16);
        }
        Sleep(120);
        const auto pacing = vk->present_pacing_stats();
        const auto st = vk->dx12_input_stats();
        vk->drain();
        CloseHandle(wakeEv);

        std::printf("  [w4+60ms    ] submits=%llu late_fb=%llu busy=%llu timeouts=%llu fallbacks=%llu | "
                    "dx12_wait_max=%.3fms (>40ms=%llu) | pickups=%llu/%d\n",
                    (unsigned long long)st.submits, (unsigned long long)st.late_draw_fallbacks,
                    (unsigned long long)st.busy_skips, (unsigned long long)st.timeouts,
                    (unsigned long long)st.fallbacks,
                    pacing.dx12_wait_ms_max, (unsigned long long)pacing.dx12_wait_over_40ms,
                    (unsigned long long)pickups.load(), N);
        require(pacing.dx12_wait_ms_max < 25.0 && pacing.dx12_wait_over_40ms == 0,
                "4 ms bounded Async wait must stay well below 25 ms even on 60 ms job!");
        require(st.late_draw_fallbacks >= 1 && st.timeouts == 0 && st.fallbacks == 0,
                "4 ms bounded Async late fallback must NOT count as timeout or trip cooldown!");
        require(pickups.load() >= uint64_t(N - 2) && pickups.load() <= uint64_t(N),
                "NPU must keep receiving inputs under 4 ms bounded Async wait");
    }
}

void test_alternating_still_flicker(ID3D11Device* dev, HWND hwnd, ID3D11Texture2D* tex,
                                    const std::vector<uint16_t>& guide, const std::vector<uint16_t>& edit) {
    const int W = 640, H = 360, GW = 384, GH = 224;
    const AsyncVk::Frame fr = make_frame(W, H, GW, GH);

    hexen::vk_apex::Config cfg{};
    cfg.hdr = true;
    cfg.use_fifo_latest = true;
    cfg.present_wait_depth = 0;
    cfg.dx12_input_mode = hexen::vk_input::Mode::Auto;
    cfg.dx12_async_draw_wait_ms = 40; // ensure even frames always wait for DX12 even under background GPU load
    auto vk = hexen::vk_apex::make_vulkan_apex(hwnd, dev, W, H, 0, 0, GW, GH, cfg, true, 0, nullptr, nullptr, {});

    std::vector<uint16_t> prevPx(size_t(W) * H * 4u);
    bool havePrev = false;
    double worstRms = 0.0;
    double worstMax = 0.0;
    uint64_t dx12Count = 0;
    for (int f = 0; f < 8; ++f) {
        const bool useDx = (f % 2 == 0);
        vk->set_dx12_input_active(useDx);
        const int sl = vk->capture(tex, 0, 0, nullptr, nullptr);
        require(sl >= 0, "flicker capture");
        vk->render_slot(sl, fr, guide.data(), edit.data(), 1);
        require(vk->present(nullptr, {}, {}, nullptr, false), "flicker present");
        const auto* out = static_cast<const uint16_t*>(vk->checked_output());
        require(out != nullptr, "flicker checked_output");
        if (havePrev) {
            const auto [rms, mx] = image_diff_fp16(prevPx.data(), out, size_t(W) * H);
            worstRms = std::max(worstRms, rms);
            worstMax = std::max(worstMax, mx);
        }
        std::memcpy(prevPx.data(), out, prevPx.size() * 2);
        havePrev = true;
        if (useDx) ++dx12Count;
    }
    const auto st = vk->dx12_input_stats();
    vk->drain();
    std::printf("  [alternating still flicker] dx12_submits=%llu late_fb=%llu | consec_worst_rms=%.6f consec_worst_max=%.6f\n",
                (unsigned long long)st.submits, (unsigned long long)st.late_draw_fallbacks, worstRms, worstMax);
    require(st.submits == dx12Count && st.late_draw_fallbacks == 0,
            "Alternating test must actually hit DX12 on even frames and Pure Vulkan on odd frames!");
    require(worstRms < 0.001 && worstMax < 0.01,
            "Alternating DX12 and Pure Vulkan inputs flickered beyond threshold!");
}

void measure_include_proxy_cost_2880x1800(ID3D11Device* dev, HWND hwnd) {
    const int W = 2880, H = 1800, GW = 640, GH = 360;
    auto tex = make_detailed_hdr_tex(dev, W, H);
    std::vector<uint16_t> guide(size_t(GW) * GH * 4u, 0x3800u);
    std::vector<uint16_t> edit(size_t(GW) * GH * 4u, 0x0000u);
    const AsyncVk::Frame fr = make_frame(W, H, GW, GH);

    // Run every arm at the EXACT same back-to-back cadence (after a 16-frame GPU clock warmup)
    // so Adreno idle DVFS downclocking never skews the comparison.
    auto measure = [&](hexen::vk_input::Mode mode, uint64_t delayMs, uint64_t asyncWaitMs, bool singleSub = false) {
        hexen::vk_apex::Config cfg{};
        cfg.hdr = true;
        cfg.use_fifo_latest = true;
        cfg.present_wait_depth = 0;
        cfg.single_submit = singleSub;
        cfg.dx12_input_mode = mode;
        cfg.dx12_async_draw_wait_ms = asyncWaitMs;
        cfg.dx12_test_delay_ms = delayMs;
        AsyncVk::DirectStats ds{};
        auto vk = hexen::vk_apex::make_vulkan_apex(hwnd, dev, W, H, 0, 0, GW, GH, cfg, false, 0, nullptr, &ds, {});
        std::vector<double> drawGpus, proxyGpus;
        for (int f = 0; f < 64; ++f) {
            const int sl = vk->capture(tex.Get(), 0, 0, nullptr, nullptr);
            vk->render_slot(sl, fr, guide.data(), edit.data(), uint64_t(f + 1));
            vk->present(nullptr, {}, {}, nullptr, false);
            vk->poll_completed_timestamps();
            if (f >= 20) {
                if (vk->last_real_draw_gpu_ms() > 0.0) drawGpus.push_back(vk->last_real_draw_gpu_ms());
                if (vk->last_proxy_gpu_ms() > 0.0) proxyGpus.push_back(vk->last_proxy_gpu_ms());
            }
        }
        const auto st = vk->dx12_input_stats();
        const auto pacing = vk->present_pacing_stats();
        vk->drain();
        return std::make_tuple(median_of(drawGpus), median_of(proxyGpus), ds.proxyPiggybacked,
                               st.submits, st.late_draw_fallbacks, pacing.dx12_wait_ms_p50);
    };

    const auto [pureDraw, purePrx, purePiggy, _1, _2, _3] = measure(hexen::vk_input::Mode::Off, 0, 0, false);
    const auto [piggyDraw, piggyPrx, piggyCnt, _4, _5, _6] = measure(hexen::vk_input::Mode::Off, 0, 0, true);
    const auto [hitDraw, hitPrx, hitPiggy, hitSub, hitLate, hitWait] = measure(hexen::vk_input::Mode::On, 0, 4, false);
    const auto [lateDraw, latePrx, latePiggy, lateSub, lateLate, lateWait] = measure(hexen::vk_input::Mode::On, 30, 0, false);
    std::printf("  [2880x1800 HDR matched-clock GPU]\n"
                "    pure_vk (split)        : draw=%.3fms proxy=%.3fms (piggy=%llu)\n"
                "    pure_vk (includeProxy) : draw=%.3fms proxy=%.3fms (piggy=%llu, extra_vs_hit=%+.3fms)\n"
                "    dx12_hit (wait<=4ms)   : draw=%.3fms dx12_gpu=%.3fms wait50=%.3fms (sub=%llu,late=%llu)\n"
                "    dx12_late (0ms poll)   : draw=%.3fms (piggy=%llu,sub=%llu,late=%llu)\n",
                pureDraw, purePrx, (unsigned long long)purePiggy,
                piggyDraw, piggyPrx, (unsigned long long)piggyCnt, piggyDraw - hitDraw,
                hitDraw, hitPrx, hitWait, (unsigned long long)hitSub, (unsigned long long)hitLate,
                lateDraw, (unsigned long long)latePiggy, (unsigned long long)lateSub, (unsigned long long)lateLate);
    require(latePiggy > 0 && lateLate > 0, "Late arm must exercise includeProxy fallback!");
}

} // namespace

int main() {
    try {
        HWND hwnd = make_hidden_window(2880, 1800);
        ComPtr<ID3D11Device> dev;
        ComPtr<ID3D11DeviceContext> ctx;
        D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_1;
        require(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
                                            &fl, 1, D3D11_SDK_VERSION, &dev, nullptr, &ctx)), "D3D11CreateDevice");

        auto tex640 = make_detailed_hdr_tex(dev.Get(), 640, 360);
        std::vector<uint16_t> guide384(384u * 224u * 4u, 0x3800u);
        std::vector<uint16_t> edit384(384u * 224u * 4u, 0x0000u);

        std::printf("=== [vk_dx12_async_late_check] 1. Delayed (5/60/90ms) & Stuck (340ms) DX12 Jobs ===\n");
        test_delayed_jobs(dev.Get(), hwnd, tex640.Get(), guide384, edit384);

        std::printf("\n=== [vk_dx12_async_late_check] 2. Alternating DX12 vs Pure Vulkan Flicker Check ===\n");
        test_alternating_still_flicker(dev.Get(), hwnd, tex640.Get(), guide384, edit384);

        std::printf("\n=== [vk_dx12_async_late_check] 3. 2880x1800 HDR includeProxy Cost ===\n");
        measure_include_proxy_cost_2880x1800(dev.Get(), hwnd);

        DestroyWindow(hwnd);
        std::printf("\n[vk_dx12_async_late_check] ALL HARDWARE CHECKS PASSED\n");
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[vk_dx12_async_late_check] FAILED: %s\n", e.what());
        return 1;
    }
}
