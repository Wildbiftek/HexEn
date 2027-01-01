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
#include "vk_contention_policy.hpp"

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
        require(st.fallbacks == 1, "Stuck DX12 job (> 180 ms) must trip cooldown EXACTLY ONCE (no double-count)!");
        require(st.busy_skips >= 1, "Subsequent captures while DX12 job is unfinished must skip non-blockingly!");
        require(pickups.load() >= uint64_t(N - 3) && pickups.load() <= uint64_t(N),
                "NPU must keep receiving Pure Vulkan inputs while DX12 job is stuck!");
        require(!activeDuringCooldown, "dx12_input_active() MUST return false during cooldown (Step 4)!");
        require(!permDisabled, "Stuck job must trip cooldown, NOT permanently disable DX12!");
    }

    // Default 6 ms bounded Async draw wait on a 60 ms job: bounds draw wait tightly, records late_fb
    // WITHOUT incrementing timeouts or tripping cooldown, and keeps feeding NPU!
    {
        hexen::vk_apex::Config cfg{};
        cfg.hdr = true;
        cfg.use_fifo_latest = true;
        cfg.present_wait_depth = 0;
        cfg.dx12_input_mode = hexen::vk_input::Mode::On;
        // Exercise default cfg.dx12_async_draw_wait_ms == 6
        require(cfg.dx12_async_draw_wait_ms == 6, "default dx12_async_draw_wait_ms must be 6 ms");
        cfg.dx12_stuck_timeout_ms = 250;
        cfg.dx12_cooldown_ms = 5000.0;
        cfg.dx12_test_delay_ms = 60;
        auto vk = hexen::vk_apex::make_vulkan_apex(hwnd, dev, W, H, 0, 0, GW, GH, cfg, false, 0, nullptr, nullptr, {});

        HANDLE wakeEv = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        require(wakeEv != nullptr, "CreateEventW(w6)");
        std::atomic<uint64_t> pickups{0};
        const int N = 12;
        for (int f = 0; f < N; ++f) {
            const int sl = vk->capture(tex, 0, 0, nullptr, nullptr);
            require(sl >= 0, "w6 capture returned -1");
            vk->render_slot(sl, fr, guide.data(), edit.data(), uint64_t(f + 1));
            require(vk->present(wakeEv, [&pickups](const void* p) {
                if (p) pickups.fetch_add(1, std::memory_order_relaxed);
            }, {}, nullptr, false), "w6 present");
            Sleep(16);
        }
        Sleep(120);
        const auto pacing = vk->present_pacing_stats();
        const auto st = vk->dx12_input_stats();
        vk->drain();
        CloseHandle(wakeEv);

        std::printf("  [w6+60ms    ] submits=%llu late_fb=%llu busy=%llu timeouts=%llu fallbacks=%llu | "
                    "dx12_wait_max=%.3fms (>40ms=%llu) | pickups=%llu/%d\n",
                    (unsigned long long)st.submits, (unsigned long long)st.late_draw_fallbacks,
                    (unsigned long long)st.busy_skips, (unsigned long long)st.timeouts,
                    (unsigned long long)st.fallbacks,
                    pacing.dx12_wait_ms_max, (unsigned long long)pacing.dx12_wait_over_40ms,
                    (unsigned long long)pickups.load(), N);
        require(pacing.dx12_wait_ms_max < 25.0 && pacing.dx12_wait_over_40ms == 0,
                "6 ms bounded Async wait must stay well below 25 ms even on 60 ms job!");
        require(st.late_draw_fallbacks >= 1 && st.timeouts == 0 && st.fallbacks == 0,
                "6 ms bounded Async late fallback must NOT count as timeout or trip cooldown!");
        require(pickups.load() >= uint64_t(N - 2) && pickups.load() <= uint64_t(N),
                "NPU must keep receiving inputs under 6 ms bounded Async wait");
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

// r35 Step 2: Verify early DX12 observer arming under real fifo_wait2 (use_fifo_latest=false,
// present_wait_depth=2) with a delayed present across all 6 cases:
//   1) ready before present()
//   2) ready during the present wait (MUST deliver BEFORE vkWaitForPresent2KHR returns!)
//   3) late at draw (4 ms draw wait + 60 ms DX12 job -> Vulkan includeProxy shares delivered flag)
//   4) stuck DX12 job (> stuck timeout -> Pure Vulkan keeps delivering 1x/frame)
//   5) injected DX12 fault (Timeout & DeviceLost -> inline Pure Vulkan fallback, 1x/frame)
//   6) early return after arming (injectFault(4) simulating OUT_OF_DATE -> safe delivery, reuse & shutdown)
void test_step2_early_pickup_fifo_wait2(ID3D11Device* dev, HWND hwnd, ID3D11Texture2D* tex,
                                        const std::vector<uint16_t>& guide, const std::vector<uint16_t>& edit) {
    const int W = 640, H = 360, GW = 384, GH = 224;
    const AsyncVk::Frame fr = make_frame(W, H, GW, GH);
    LARGE_INTEGER qpf{};
    QueryPerformanceFrequency(&qpf);
    auto now_ms = [&]() -> double {
        LARGE_INTEGER q{};
        QueryPerformanceCounter(&q);
        return double(q.QuadPart) * 1000.0 / double(qpf.QuadPart);
    };

    auto make_w2_cfg = [&](uint64_t dxDelayMs, uint64_t presDelayMs,
                           hexen::vk_input::FaultInject fi = hexen::vk_input::FaultInject::None,
                           int fiAfter = 0) {
        hexen::vk_apex::Config cfg{};
        cfg.hdr = true;
        cfg.use_fifo_latest = false;
        cfg.present_wait_depth = 2;
        cfg.dx12_input_mode = hexen::vk_input::Mode::On;
        cfg.dx12_async_draw_wait_ms = 4;
        cfg.dx12_stuck_timeout_ms = 180;
        cfg.dx12_cooldown_ms = 500.0;
        cfg.dx12_test_delay_ms = dxDelayMs;
        cfg.present_wait_test_delay_ms = presDelayMs;
        cfg.dx12_fault_inject = fi;
        cfg.dx12_fault_after_frames = fiAfter;
        return cfg;
    };

    // Case 1: Ready BEFORE present() (sleep 12 ms after capture so ~1.5 ms DX12 job finishes pre-present)
    {
        auto vk = hexen::vk_apex::make_vulkan_apex(hwnd, dev, W, H, 0, 0, GW, GH, make_w2_cfg(0, 20), false, 0, nullptr, nullptr, {});
        HANDLE wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        const int N = 8;
        std::vector<std::atomic<int>> perFrame(N);
        std::vector<std::atomic<double>> delivAt(N);
        for (auto& a : perFrame) a.store(0);
        for (auto& a : delivAt) a.store(0.0);
        int earlyBeforeWaitEnd = 0;
        for (int f = 0; f < N; ++f) {
            const int sl = vk->capture(tex, 0, 0, nullptr, nullptr);
            require(sl >= 0, "step2 case1 capture");
            Sleep(12); // ensure DX12 finishes BEFORE present()!
            vk->render_slot(sl, fr, guide.data(), edit.data(), uint64_t(f + 1));
            const double t0 = now_ms();
            require(vk->present(wake, [&perFrame, f, &delivAt, &now_ms](const void* p) {
                require(p != nullptr, "step2 case1 null proxy");
                perFrame[f].fetch_add(1, std::memory_order_relaxed);
                delivAt[f].store(now_ms(), std::memory_order_release);
            }, {}, nullptr, false), "step2 case1 present");
            const double t1 = now_ms();
            if (f >= 2 && (t1 - t0) >= 15.0) {
                const double td = delivAt[f].load(std::memory_order_acquire);
                if (td > 0.0 && td < t1 - 5.0) ++earlyBeforeWaitEnd;
            }
        }
        Sleep(40);
        vk->drain();
        CloseHandle(wake);
        for (int f = 0; f < N; ++f) {
            require(perFrame[f].load() == 1, "step2 case1: must deliver EXACTLY once per frame!");
        }
        std::printf("  [step2 fifo_wait2 ready-before-present] deliveries=%d/%d (exact 1/frame) early_during_wait=%d/%d\n",
                    N, N, earlyBeforeWaitEnd, N - 2);
        require(earlyBeforeWaitEnd >= N - 3, "step2 case1: ready-before-present must deliver before present wait finishes!");
    }

    // Case 2: Ready DURING present wait (20 ms delayed fifo_wait2 present, 4 ms DX12 job)
    {
        auto vk = hexen::vk_apex::make_vulkan_apex(hwnd, dev, W, H, 0, 0, GW, GH, make_w2_cfg(4, 22), false, 0, nullptr, nullptr, {});
        HANDLE wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        const int N = 8;
        std::vector<std::atomic<int>> perFrame(N);
        std::vector<std::atomic<double>> delivAt(N);
        for (auto& a : perFrame) a.store(0);
        for (auto& a : delivAt) a.store(0.0);
        int deliveredDuringWait = 0;
        double worstPickupFromPresStart = 0.0;
        for (int f = 0; f < N; ++f) {
            const int sl = vk->capture(tex, 0, 0, nullptr, nullptr);
            require(sl >= 0, "step2 case2 capture");
            vk->render_slot(sl, fr, guide.data(), edit.data(), uint64_t(f + 1));
            const double t0 = now_ms();
            require(vk->present(wake, [&perFrame, f, &delivAt, &now_ms](const void* p) {
                require(p != nullptr, "step2 case2 null proxy");
                perFrame[f].fetch_add(1, std::memory_order_relaxed);
                delivAt[f].store(now_ms(), std::memory_order_release);
            }, {}, nullptr, false), "step2 case2 present");
            const double t1 = now_ms();
            if (f < 2) {
                // Depth-2 FIFO hasn't started waiting yet on f=0,1; allow the 4 ms DX12 job to complete
                // before queuing the next frame so it isn't superseded in the latest-frame NPU handoff.
                Sleep(20);
            } else {
                require((t1 - t0) >= 18.0, "step2 case2: fifo_wait2 delayed present must actually wait >= 18 ms!");
                const double td = delivAt[f].load(std::memory_order_acquire);
                if (td > 0.0) {
                    const double lat = td - t0;
                    if (lat > worstPickupFromPresStart) worstPickupFromPresStart = lat;
                    if (td < t1 - 5.0) ++deliveredDuringWait;
                }
            }
        }
        Sleep(40);
        vk->drain();
        CloseHandle(wake);
        for (int f = 0; f < N; ++f) {
            require(perFrame[f].load() == 1, "step2 case2: must deliver EXACTLY once per frame!");
        }
        std::printf("  [step2 fifo_wait2 ready-during-wait   ] deliveries=%d/%d (exact 1/frame) delivered_during_wait=%d/%d worst_lat=%.2fms\n",
                    N, N, deliveredDuringWait, N - 2, worstPickupFromPresStart);
        require(deliveredDuringWait >= N - 3, "step2 case2: DX12 job completing during present wait MUST deliver before wait ends!");
    }

    // Case 3: Late at draw under fifo_wait2 (60 ms DX12 job, 4 ms draw wait -> includeProxy shares delivered flag!)
    {
        auto vk = hexen::vk_apex::make_vulkan_apex(hwnd, dev, W, H, 0, 0, GW, GH, make_w2_cfg(60, 12), false, 0, nullptr, nullptr, {});
        HANDLE wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        const int N = 10;
        std::vector<std::atomic<int>> perFrame(N);
        for (auto& a : perFrame) a.store(0);
        for (int f = 0; f < N; ++f) {
            const int sl = vk->capture(tex, 0, 0, nullptr, nullptr);
            require(sl >= 0, "step2 case3 capture");
            vk->render_slot(sl, fr, guide.data(), edit.data(), uint64_t(f + 1));
            require(vk->present(wake, [&perFrame, f](const void* p) {
                require(p != nullptr, "step2 case3 null proxy");
                perFrame[f].fetch_add(1, std::memory_order_relaxed);
            }, {}, nullptr, false), "step2 case3 present");
            Sleep(10);
        }
        Sleep(120);
        const auto st = vk->dx12_input_stats();
        vk->drain();
        CloseHandle(wake);
        int deliveredFrames = 0;
        for (int f = 0; f < N; ++f) {
            const int c = perFrame[f].load();
            require(c <= 1, "step2 case3: duplicate delivery detected!");
            if (c == 1) ++deliveredFrames;
        }
        std::printf("  [step2 fifo_wait2 late-at-draw        ] delivered=%d/%d (max 1/frame) late_fb=%llu fallbacks=%llu\n",
                    deliveredFrames, N, (unsigned long long)st.late_draw_fallbacks, (unsigned long long)st.fallbacks);
        require(deliveredFrames >= N - 1 && st.late_draw_fallbacks >= 1 && st.fallbacks == 0,
                "step2 case3: late-at-draw under fifo_wait2 must deliver 1x/frame with 0 cooldowns");
    }

    // Case 4: Stuck DX12 job under fifo_wait2 (340 ms DX12 job, 180 ms stuck timeout)
    {
        auto vk = hexen::vk_apex::make_vulkan_apex(hwnd, dev, W, H, 0, 0, GW, GH, make_w2_cfg(340, 10), false, 0, nullptr, nullptr, {});
        HANDLE wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        const int N = 14;
        std::vector<std::atomic<int>> perFrame(N);
        for (auto& a : perFrame) a.store(0);
        for (int f = 0; f < N; ++f) {
            const int sl = vk->capture(tex, 0, 0, nullptr, nullptr);
            require(sl >= 0, "step2 case4 capture");
            vk->render_slot(sl, fr, guide.data(), edit.data(), uint64_t(f + 1));
            require(vk->present(wake, [&perFrame, f](const void* p) {
                require(p != nullptr, "step2 case4 null proxy");
                perFrame[f].fetch_add(1, std::memory_order_relaxed);
            }, {}, nullptr, false), "step2 case4 present");
            Sleep(12);
        }
        Sleep(100);
        const auto st = vk->dx12_input_stats();
        vk->drain();
        CloseHandle(wake);
        int deliveredFrames = 0;
        for (int f = 0; f < N; ++f) {
            const int c = perFrame[f].load();
            require(c <= 1, "step2 case4: duplicate delivery on stuck job!");
            if (c == 1) ++deliveredFrames;
        }
        std::printf("  [step2 fifo_wait2 stuck-job           ] delivered=%d/%d (max 1/frame) fallbacks=%llu busy=%llu\n",
                    deliveredFrames, N, (unsigned long long)st.fallbacks, (unsigned long long)st.busy_skips);
        require(deliveredFrames >= N - 2 && st.fallbacks == 1 && !vk->dx12_input_permanently_disabled(),
                "step2 case4: stuck job under fifo_wait2 must count cooldown EXACTLY ONCE");
    }

    // Case 5: Injected faults (Timeout and DeviceLost) under fifo_wait2
    for (auto fk : {hexen::vk_input::FaultInject::Timeout, hexen::vk_input::FaultInject::DeviceLost}) {
        auto vk = hexen::vk_apex::make_vulkan_apex(hwnd, dev, W, H, 0, 0, GW, GH, make_w2_cfg(0, 10, fk, 3), false, 0, nullptr, nullptr, {});
        HANDLE wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        const int N = 8;
        std::vector<std::atomic<int>> perFrame(N);
        for (auto& a : perFrame) a.store(0);
        for (int f = 0; f < N; ++f) {
            const int sl = vk->capture(tex, 0, 0, nullptr, nullptr);
            require(sl >= 0, "step2 case5 capture");
            vk->render_slot(sl, fr, guide.data(), edit.data(), uint64_t(f + 1));
            require(vk->present(wake, [&perFrame, f](const void* p) {
                require(p != nullptr, "step2 case5 null proxy");
                perFrame[f].fetch_add(1, std::memory_order_relaxed);
            }, {}, nullptr, false), "step2 case5 present");
            Sleep(10);
        }
        Sleep(80);
        const auto st = vk->dx12_input_stats();
        vk->drain();
        CloseHandle(wake);
        for (int f = 0; f < N; ++f) {
            require(perFrame[f].load() == 1, "step2 case5: injected fault must still deliver EXACTLY once per frame!");
        }
        std::printf("  [step2 fifo_wait2 fault=%-11s   ] deliveries=%d/%d (exact 1/frame) fallbacks=%llu perm_disabled=%d\n",
                    fk == hexen::vk_input::FaultInject::Timeout ? "timeout" : "device_lost",
                    N, N, (unsigned long long)st.fallbacks, int(vk->dx12_input_permanently_disabled()));
        require(st.fallbacks >= 1, "step2 case5: fault must be recorded");
        if (fk == hexen::vk_input::FaultInject::DeviceLost) {
            require(vk->dx12_input_permanently_disabled(), "DeviceLost must permanently disable DX12");
        } else {
            require(!vk->dx12_input_permanently_disabled(), "Timeout must NOT permanently disable DX12");
        }
    }

    // Case 6: Early return AFTER early arming (simulating OUT_OF_DATE / resize during present wait)
    {
        auto vk = hexen::vk_apex::make_vulkan_apex(hwnd, dev, W, H, 0, 0, GW, GH, make_w2_cfg(8, 12), false, 0, nullptr, nullptr, {});
        HANDLE wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        std::atomic<bool> triggerEarlyReturn{false};
        vk->injectFault = [&triggerEarlyReturn](int stage) -> bool {
            if (stage == 4 && triggerEarlyReturn.exchange(false)) return true;
            return false;
        };
        const int N = 8;
        std::vector<std::atomic<int>> perFrame(N);
        for (auto& a : perFrame) a.store(0);
        std::atomic<int> leasesReleased{0};
        for (int f = 0; f < N; ++f) {
            const int sl = vk->capture(tex, 0, 0, nullptr, nullptr);
            require(sl >= 0, "step2 case6 capture");
            vk->hold_slot(sl, [&leasesReleased]() { leasesReleased.fetch_add(1, std::memory_order_relaxed); }, 3);
            vk->render_slot(sl, fr, guide.data(), edit.data(), uint64_t(f + 1));
            const bool expectAbort = (f == 3 || f == 6);
            if (expectAbort) triggerEarlyReturn.store(true);
            const bool ok = vk->present(wake, [&perFrame, f](const void* p) {
                require(p != nullptr, "step2 case6 null proxy");
                perFrame[f].fetch_add(1, std::memory_order_relaxed);
            }, {}, nullptr, false);
            require(ok == !expectAbort, "step2 case6 early-return status mismatch");
            Sleep(16);
        }
        Sleep(80);
        vk->drain();
        CloseHandle(wake);
        for (int f = 0; f < N; ++f) {
            require(perFrame[f].load() == 1, "step2 case6: early-return frame must still deliver EXACTLY once!");
        }
        require(leasesReleased.load() == N, "step2 case6: every WGC lease (including early-return frames) must release cleanly!");
        std::printf("  [step2 fifo_wait2 early-return        ] deliveries=%d/%d (exact 1/frame) leases_released=%d/%d\n",
                    N, N, leasesReleased.load(), N);
    }
}

double test_now_ms() {
    static LARGE_INTEGER freq = []() { LARGE_INTEGER f{}; QueryPerformanceFrequency(&f); return f; }();
    LARGE_INTEGER q{};
    QueryPerformanceCounter(&q);
    return double(q.QuadPart) * 1000.0 / double(freq.QuadPart);
}

void test_step3_gpu_timestamp_service_timer(ID3D11Device* dev, HWND hwnd, ID3D11Texture2D* tex,
                                            const std::vector<uint16_t>& guide, const std::vector<uint16_t>& edit) {
    constexpr int W = 640, H = 360, GW = 384, GH = 224;
    AsyncVk::Frame fr{};
    fr.width = W; fr.height = H; fr.outWidth = W; fr.outHeight = H;
    fr.gridW = GW; fr.gridH = GH; fr.hdr = 1; fr.white = 1.0f;

    // 5a: Worst-case delayed first look (wake=nullptr so first DX12 poll happens ONLY after
    // vkWaitForPresent2KHR + present_wait_test_delay_ms of 0, 8, 15, 20 ms!).
    // Stabilize Adreno DVFS P-state before hold=0 so a cold idle clock on the first arm
    // (~2.5-3.5 ms gpu_p50) cannot artificially inflate baseSvcP50 relative to warm arms (~0.39 ms).
    {
        hexen::vk_apex::Config wcfg{};
        wcfg.hdr = true;
        wcfg.use_fifo_latest = false;
        wcfg.present_wait_depth = 2;
        wcfg.present_wait_test_delay_ms = 0;
        wcfg.dx12_input_mode = hexen::vk_input::Mode::On;
        wcfg.dx12_async_draw_wait_ms = 4;
        auto wvk = hexen::vk_apex::make_vulkan_apex(hwnd, dev, W, H, 0, 0, GW, GH, wcfg, false, 0, nullptr, nullptr, {});
        for (int f = 0; f < 30; ++f) {
            const int sl = wvk->capture(tex, 0, 0, nullptr, nullptr);
            require(sl >= 0, "step3 5a warmup capture");
            wvk->render_slot(sl, fr, guide.data(), edit.data(), uint64_t(f + 1));
            require(wvk->present(nullptr, {}, {}, nullptr, false), "step3 5a warmup present");
        }
        wvk->drain();
    }
    double baseSvcP50 = 0.0;
    uint64_t totalGpuStamps = 0;
    for (int holdMs : {0, 8, 15, 20}) {
        hexen::vk_apex::Config cfg{};
        cfg.hdr = true;
        cfg.use_fifo_latest = false;
        cfg.present_wait_depth = 2;
        cfg.present_wait_test_delay_ms = uint64_t(holdMs);
        cfg.dx12_input_mode = hexen::vk_input::Mode::On;
        cfg.dx12_async_draw_wait_ms = 4;
        auto vk = hexen::vk_apex::make_vulkan_apex(hwnd, dev, W, H, 0, 0, GW, GH, cfg, false, 0, nullptr, nullptr, {});
        hexen::vk_contention::Dx12ServiceBackoff bo;
        const int N = 60;
        for (int f = 0; f < N; ++f) {
            const double ft0 = test_now_ms();
            const int sl = vk->capture(tex, 0, 0, nullptr, nullptr);
            require(sl >= 0, "step3 5a capture");
            vk->render_slot(sl, fr, guide.data(), edit.data(), uint64_t(f + 1));
            require(vk->present(nullptr, {}, {}, nullptr, false), "step3 5a present");
            const auto st = vk->dx12_input_stats();
            bo.observe(st.submits, st.late_draw_fallbacks, st.busy_skips,
                       st.backoff_service_samples, st.last_backoff_service_ms, test_now_ms());
            // Keep submission cadence constant (~36 Hz / 28 ms period) across hold=0/8/15/20 ms so
            // hold=0 doesn't run unthrottled back-to-back behind Vulkan draws on Adreno Node-0.
            const double rem = 28.0 - (test_now_ms() - ft0);
            if (rem >= 1.0) Sleep(DWORD(rem));
        }
        const auto st = vk->dx12_input_stats();
        vk->drain();
        if (holdMs == 0) baseSvcP50 = st.service_ms_p50;
        totalGpuStamps += st.service_gpu_stamp_samples;
        std::printf("  [step3 Adreno dx12 hold=%2dms (wake=null)] svc_p50=%.2fms (delta=%+.2fms) gpu_p50=%.2fms "
                    "gpu_stamps=%llu fb=%llu fb_post=%llu bo_samples=%llu trips=%llu\n",
                    holdMs, st.service_ms_p50, st.service_ms_p50 - baseSvcP50, st.gpu_ms_p50,
                    (unsigned long long)st.service_gpu_stamp_samples,
                    (unsigned long long)st.service_fallback_samples,
                    (unsigned long long)st.service_fallback_post_wait_samples,
                    (unsigned long long)st.backoff_service_samples,
                    (unsigned long long)bo.total_backoffs());
        require(bo.total_backoffs() == 0, "step3 5a: Dx12ServiceBackoff MUST NOT trip under delayed first look!");
        if (st.service_gpu_stamp_samples >= 40) {
            require(std::fabs(st.service_ms_p50 - baseSvcP50) <= 1.0,
                    "step3 5a: Adreno GPU-stamped service_ms_p50 drifted > 1.0 ms under delayed first look!");
        }
    }
    // Also verify real-wake (Step 2 early observer) at 20 ms present wait works cleanly on Adreno
    {
        hexen::vk_apex::Config cfg{};
        cfg.hdr = true;
        cfg.use_fifo_latest = false;
        cfg.present_wait_depth = 2;
        cfg.present_wait_test_delay_ms = 20;
        cfg.dx12_input_mode = hexen::vk_input::Mode::On;
        cfg.dx12_async_draw_wait_ms = 4;
        auto vk = hexen::vk_apex::make_vulkan_apex(hwnd, dev, W, H, 0, 0, GW, GH, cfg, false, 0, nullptr, nullptr, {});
        HANDLE wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        hexen::vk_contention::Dx12ServiceBackoff bo;
        const int N = 60;
        for (int f = 0; f < N; ++f) {
            const int sl = vk->capture(tex, 0, 0, nullptr, nullptr);
            require(sl >= 0, "step3 5a-wake capture");
            vk->render_slot(sl, fr, guide.data(), edit.data(), uint64_t(f + 1));
            require(vk->present(wake, [](const void*) {}, {}, nullptr, false), "step3 5a-wake present");
            const auto st = vk->dx12_input_stats();
            bo.observe(st.submits, st.late_draw_fallbacks, st.busy_skips,
                       st.backoff_service_samples, st.last_backoff_service_ms, test_now_ms());
        }
        const auto st = vk->dx12_input_stats();
        vk->drain();
        CloseHandle(wake);
        std::printf("  [step3 Adreno dx12 hold=20ms (early wake)] svc_p50=%.2fms (delta=%+.2fms) gpu_stamps=%llu fb=%llu bo_samples=%llu trips=%llu\n",
                    st.service_ms_p50, st.service_ms_p50 - baseSvcP50,
                    (unsigned long long)st.service_gpu_stamp_samples,
                    (unsigned long long)st.service_fallback_samples,
                    (unsigned long long)st.backoff_service_samples,
                    (unsigned long long)bo.total_backoffs());
        require(bo.total_backoffs() == 0, "step3 5a-wake: backoff must not trip");
        require(st.backoff_service_samples >= 50, "step3 5a-wake: early observer must produce clean samples");
        require(std::fabs(st.service_ms_p50 - baseSvcP50) <= 1.0,
                "step3 5a-wake: service_ms_p50 drifted > 1.0 ms with 20 ms present wait!");
    }
    std::printf("  [step3 Adreno GetClockCalibration summary] total_gpu_stamps=%llu (active=%s)\n",
                (unsigned long long)totalGpuStamps, totalGpuStamps > 0 ? "YES" : "NO (early observer fallback)");

    // 5b: Pure Vulkan lastProxyServiceMs fallback (!drawClock.valid()) with 20 ms FIFO present wait!
    // Must stay near true proxy service time (< 8 ms), NEVER inflated by the 20 ms present wait.
    {
        hexen::vk_apex::Config cfg{};
        cfg.hdr = true;
        cfg.use_fifo_latest = false;
        cfg.present_wait_depth = 2;
        cfg.present_wait_test_delay_ms = 20;
        cfg.disable_calibrated_timestamps = true;
        cfg.dx12_input_mode = hexen::vk_input::Mode::Off;
        auto vk = hexen::vk_apex::make_vulkan_apex(hwnd, dev, W, H, 0, 0, GW, GH, cfg, false, 0, nullptr, nullptr, {});
        require(!vk->draw_timing_calibrated(), "step3 5b: expected calibrated timestamps disabled");
        HANDLE wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        std::vector<double> samples;
        for (int f = 0; f < 30; ++f) {
            const int sl = vk->capture(tex, 0, 0, nullptr, nullptr);
            require(sl >= 0, "step3 5b capture");
            vk->render_slot(sl, fr, guide.data(), edit.data(), uint64_t(f + 1));
            require(vk->present(wake, [](const void*) {}, {}, nullptr, false), "step3 5b present");
            if (f >= 6) {
                const double ps = vk->last_proxy_service_ms();
                if (ps > 0.0) samples.push_back(ps);
            }
        }
        vk->drain();
        CloseHandle(wake);
        require(!samples.empty(), "step3 5b: expected lastProxyServiceMs fallback samples");
        std::sort(samples.begin(), samples.end());
        const double med = samples[samples.size() / 2];
        const double p95 = samples[std::min(samples.size() - 1, (samples.size() * 95) / 100)];
        std::printf("  [step3 Adreno pure-vk !drawClock hold=20ms] proxy_svc_med=%.2fms p95=%.2fms (n=%zu)\n",
                    med, p95, samples.size());
        require(med < 8.0, "step3 5b: Pure Vulkan fallback lastProxyServiceMs was inflated by the 20 ms present wait!");
    }
}

void test_step8_non_front_lease_retirement(ID3D11Device* dev, HWND hwnd,
                                           const std::vector<uint16_t>& guide, const std::vector<uint16_t>& edit) {
    // Use real SHARED_NTHANDLE D3D11 textures + non-null DirectStats so direct WGC leases enter
    // wgcLeases identically to live gameplay!
    // Frame 0 submits a stuck DX12 job (450 ms) and holds lease 0 at the front of wgcLeases.
    // Frames 1..3 run Pure Vulkan (because job 0 is still in flight) and hold leases 1..3 BEHIND lease 0.
    // Verify retireLeases() releases finished leases 1..3 IMMEDIATELY while lease 0 stays held!
    constexpr int W = 640, H = 360, GW = 384, GH = 224;
    AsyncVk::Frame fr{};
    fr.width = W; fr.height = H; fr.outWidth = W; fr.outHeight = H;
    fr.gridW = GW; fr.gridH = GH; fr.hdr = 1; fr.white = 1.0f;

    std::vector<ComPtr<ID3D11Texture2D>> wgcPool(4);
    for (int i = 0; i < 4; ++i) {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = W; td.Height = H; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        td.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
        std::vector<uint16_t> px(size_t(W) * H * 4u, uint16_t(0x3800u + i * 0x100u));
        D3D11_SUBRESOURCE_DATA sd{px.data(), UINT(W * 8), 0};
        require(SUCCEEDED(dev->CreateTexture2D(&td, &sd, &wgcPool[size_t(i)])), "step8 shared WGC tex");
    }

    hexen::vk_apex::Config cfg{};
    cfg.hdr = true;
    cfg.use_fifo_latest = true;
    cfg.present_wait_depth = 0;
    cfg.dx12_input_mode = hexen::vk_input::Mode::On;
    cfg.dx12_async_draw_wait_ms = 0;
    cfg.dx12_stuck_timeout_ms = 180;
    cfg.dx12_cooldown_ms = 5000.0;
    cfg.dx12_test_delay_ms = 450;
    AsyncVk::DirectStats dstats{};
    auto vk = hexen::vk_apex::make_vulkan_apex(hwnd, dev, W, H, 0, 0, GW, GH, cfg, false, 0, nullptr, &dstats, {});

    constexpr int N = 4;
    std::atomic<int> releasedMask{0};
    for (int f = 0; f < N; ++f) {
        // Mask out slot 0 on frames 1..3 so capture doesn't stall waiting for slot 0's stuck DX12 job!
        const uint32_t mask = (f == 0) ? 0u : 1u;
        const int sl = vk->capture_masked(wgcPool[size_t(f)].Get(), 0, 0, nullptr, nullptr, mask);
        require(sl >= 0, "step8 capture_masked");
        vk->hold_slot(sl, [&releasedMask, f]() {
            releasedMask.fetch_or(1 << f, std::memory_order_acq_rel);
        }, 4);
        vk->render_slot(sl, fr, guide.data(), edit.data(), uint64_t(f + 1));
        require(vk->present(nullptr, {}, {}, nullptr, false), "step8 present");
        Sleep(15);
    }
    // Wait ~60 ms for Pure Vulkan draws 1..3 to finish while frame 0's 450 ms DX12 job is STILL running!
    Sleep(60);
    vk->beforeCapture();
    const int maskMid = releasedMask.load(std::memory_order_acquire);
    int behindReleased = 0;
    for (int f = 1; f < N; ++f) {
        if (maskMid & (1 << f)) ++behindReleased;
    }
    const bool frontHeldMid = ((maskMid & 1) == 0);
    // Wait past dx12_stuck_timeout_ms (180 ms) while job 0 (450 ms) is STILL stuck -> poll trips cooldown ONCE!
    Sleep(150);
    vk->beforeCapture();
    // Now let frame 0's 450 ms DX12 job complete and verify lease 0 releases cleanly too!
    Sleep(300);
    vk->beforeCapture();
    const auto st = vk->dx12_input_stats();
    vk->drain();
    const int maskEnd = releasedMask.load(std::memory_order_acquire);
    int totalReleased = 0;
    for (int f = 0; f < N; ++f) {
        if (maskEnd & (1 << f)) ++totalReleased;
    }
    std::printf("  [step8 non-front retireLeases] imports=%llu front_held_while_stuck=%d behind_released_while_stuck=%d/%d "
                "total_released=%d/%d fallbacks=%llu\n",
                (unsigned long long)dstats.imports, int(frontHeldMid), behindReleased, N - 1, totalReleased, N,
                (unsigned long long)st.fallbacks);
    require(dstats.imports >= 3, "step8: expected real direct WGC SHARED_NTHANDLE imports");
    require(frontHeldMid, "step8: front lease 0 must stay held while DX12 job 0 is still running!");
    require(behindReleased == N - 1, "step8: ALL finished leases BEHIND stuck front lease must retire without blocking!");
    require(totalReleased == N, "step8: all leases must release cleanly after DX12 job 0 completes!");
    require(st.fallbacks == 1, "step8: stuck job must trigger cooldown EXACTLY ONCE!");
}

// r42 Step 4: Verify select()-before-dx12_wait overlaps CPU alignment with Node-1 DX12 compute
// (and leaves NPU pickup, late-draw rate, and service timing completely intact).
void test_r42_step4_select_dx12_overlap(ID3D11Device* dev, HWND hwnd, ID3D11Texture2D* tex,
                                        const std::vector<uint16_t>& guide,
                                        const std::vector<uint16_t>& edit) {
    struct TimerGuard {
        HMODULE winmm = LoadLibraryW(L"winmm.dll");
        using Fn = UINT(WINAPI*)(UINT);
        Fn endFn = nullptr;
        TimerGuard() {
            if (winmm) {
                auto beginFn = reinterpret_cast<Fn>(GetProcAddress(winmm, "timeBeginPeriod"));
                endFn = reinterpret_cast<Fn>(GetProcAddress(winmm, "timeEndPeriod"));
                if (beginFn) beginFn(1);
            }
        }
        ~TimerGuard() {
            if (endFn) endFn(1);
            if (winmm) FreeLibrary(winmm);
        }
    } tg;
    const int W = 640, H = 360, GW = 384, GH = 224;
    AsyncVk::Frame fr{};
    fr.width = W; fr.height = H; fr.outWidth = W; fr.outHeight = H;
    fr.action = 7; fr.hdr = 1; fr.white = 1.0f; fr.gain = 1.0f; fr.age = 1.0f;
    fr.firstW = GW; fr.firstH = GH; fr.gridW = GW; fr.gridH = GH;

    auto runCase = [&](bool overlapOn) -> std::pair<double, double> {
        hexen::vk_apex::Config cfg{};
        cfg.hdr = true;
        cfg.use_fifo_latest = true;
        cfg.present_wait_depth = 0;
        cfg.dx12_input_mode = hexen::vk_input::Mode::On;
        cfg.dx12_async_draw_wait_ms = 18;
        cfg.dx12_test_delay_ms = 6;
        cfg.overlap_select_dx12_wait = overlapOn;
        auto vk = hexen::vk_apex::make_vulkan_apex(hwnd, dev, W, H, 0, 0, GW, GH, cfg, false, 0, nullptr, nullptr, {});

        HANDLE wakeEv = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        require(wakeEv != nullptr, "CreateEventW(r42_step4)");
        std::atomic<uint64_t> pickups{0};
        const int N = 16;
        for (int f = 0; f < N; ++f) {
            const int sl = vk->capture(tex, 0, 0, nullptr, nullptr);
            require(sl >= 0, "r42_step4 capture");
            vk->render_slot(sl, fr, guide.data(), edit.data(), uint64_t(f + 1));
            require(vk->present(wakeEv, [&pickups](const void* p) {
                if (p) pickups.fetch_add(1, std::memory_order_relaxed);
            }, [&]() -> bool {
                // Simulate ~9 ms Oryon CPU alignment running inside select()
                LARGE_INTEGER freq{}, t0{}, t1{};
                QueryPerformanceFrequency(&freq);
                QueryPerformanceCounter(&t0);
                const double targetMs = 9.0;
                for (;;) {
                    QueryPerformanceCounter(&t1);
                    if (double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(freq.QuadPart) >= targetMs) break;
                    SwitchToThread();
                }
                vk->render_slot(sl, fr, guide.data(), edit.data(), uint64_t(f + 1));
                return true;
            }, nullptr, false), "r42_step4 present");
            Sleep(12);
        }
        Sleep(80);
        const auto c2s = vk->c2s_breakdown_stats();
        const auto st = vk->dx12_input_stats();
        vk->drain();
        CloseHandle(wakeEv);
        std::printf("  [overlap=%d] dx12_wait_p50=%.2fms select_p50=%.2fms total_c2s_p50=%.2fms "
                    "late_fb=%llu pickups=%llu/%d\n",
                    int(overlapOn), c2s.dx12_wait.p50_ms, c2s.select_wait.p50_ms, c2s.total_c2s.p50_ms,
                    (unsigned long long)st.late_draw_fallbacks, (unsigned long long)pickups.load(), N);
        require(st.late_draw_fallbacks == 0, "r42_step4: unexpected late draw fallback");
        require(pickups.load() >= uint64_t(N - 1) && pickups.load() <= uint64_t(N),
                "r42_step4: NPU pickups must stay 1-per-frame");
        return {c2s.dx12_wait.p50_ms, c2s.total_c2s.p50_ms};
    };

    const auto [serialDxWait, serialC2s] = runCase(false);
    const auto [ovlDxWait, ovlC2s] = runCase(true);
    require(serialDxWait >= 4.0, "r42_step4: expected serial dx12_wait >= 4.0 ms under 6 ms test delay");
    require(ovlDxWait <= 1.5, "r42_step4: overlapped dx12_wait must drop <= 1.5 ms behind 9 ms select()");
    require(serialC2s - ovlC2s >= 4.0, "r42_step4: overlapped total_c2s must improve by >= 4.0 ms");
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

        std::printf("\n=== [vk_dx12_async_late_check] 4. r35 Step 2 Early Pickup under fifo_wait2 (6 Cases) ===\n");
        test_step2_early_pickup_fifo_wait2(dev.Get(), hwnd, tex640.Get(), guide384, edit384);

        std::printf("\n=== [vk_dx12_async_late_check] 5. r35 Step 3 Adreno X2-90 GPU Timestamp DX12 Timer & Proxy Fallback ===\n");
        test_step3_gpu_timestamp_service_timer(dev.Get(), hwnd, tex640.Get(), guide384, edit384);

        std::printf("\n=== [vk_dx12_async_late_check] 6. r35 Step 8 Non-Front Lease Retirement & Cooldown Dedup ===\n");
        test_step8_non_front_lease_retirement(dev.Get(), hwnd, guide384, edit384);

        std::printf("\n=== [vk_dx12_async_late_check] 7. r42 Step 4 select()-before-dx12_wait Overlap ===\n");
        test_r42_step4_select_dx12_overlap(dev.Get(), hwnd, tex640.Get(), guide384, edit384);

        DestroyWindow(hwnd);
        std::printf("\n[vk_dx12_async_late_check] ALL HARDWARE CHECKS PASSED\n");
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[vk_dx12_async_late_check] FAILED: %s\n", e.what());
        return 1;
    }
}
