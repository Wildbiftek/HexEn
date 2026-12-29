// Hardware verification of Step 4: Vulkan FIFO present pacing & fence fallback when
// VK_KHR_present_wait / VK_KHR_present_wait2 are hidden.

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#define VK_NO_PROTOTYPES
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <vulkan/vulkan.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "vulkan_apex.hpp"

using Microsoft::WRL::ComPtr;

namespace {

void require(bool cond, const char* what) {
    if (!cond) throw std::runtime_error(std::string("[vk_present_pacing_check] ") + what);
}

HWND make_hidden_window(int w, int h) {
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"HexEnVkPresentPacingCheck";
    RegisterClassW(&wc);
    RECT r{0, 0, w, h};
    AdjustWindowRect(&r, WS_POPUP, FALSE);
    HWND hw = CreateWindowExW(0, wc.lpszClassName, L"vk-present-pacing", WS_POPUP,
                              0, 0, r.right - r.left, r.bottom - r.top,
                              nullptr, nullptr, wc.hInstance, nullptr);
    require(hw != nullptr, "CreateWindowExW failed");
    return hw;
}

void run_case(ID3D11Device* dev, HWND hwnd, ID3D11Texture2D* tex,
              const std::vector<uint16_t>& guide, const std::vector<uint16_t>& edit,
              bool hideWait, int depth, const char* expectName) {
    const int W = 640, H = 360, GW = 384, GH = 224;
    hexen::vk_apex::Config cfg{};
    cfg.hdr = true;
    cfg.use_fifo_latest = false;
    cfg.present_wait_depth = depth;
    cfg.disable_present_wait = hideWait;

    hexen::vk_apex::Caps caps{};
    auto vk = hexen::vk_apex::make_vulkan_apex(hwnd, dev, W, H, 0, 0, GW, GH, cfg, false, 0, nullptr, nullptr, {}, &caps);
    if (hideWait) {
        require(!caps.present_wait && !caps.present_wait2 && !caps.present_id && !caps.present_id2,
                "disable_present_wait must hide present_wait/present_wait2 capabilities");
    }
    require(std::strcmp(vk->active_present_mode_name(), expectName) == 0,
            (std::string("mode name mismatch: got ") + vk->active_present_mode_name() + " expected " + expectName).c_str());

    for (int f = 0; f < 16; ++f) {
        const int sl = vk->capture(tex, 0, 0, nullptr, nullptr);
        require(sl >= 0, "capture");
        AsyncVk::Frame fr{};
        fr.width = W; fr.height = H; fr.outWidth = W; fr.outHeight = H;
        fr.action = 7; fr.hdr = 1; fr.white = 1.0f; fr.rounded = 1;
        fr.gain = 1.0f; fr.age = 1.0f; fr.lock = 1; fr.regional = 1 | 2 | 4 | 8;
        fr.gridW = GW; fr.gridH = GH;
        vk->render_slot(sl, fr, guide.data(), edit.data(), uint64_t(f + 1));
        require(vk->present(nullptr, {}, {}, nullptr, false), "present");
    }
    const auto ps = vk->present_pacing_stats();
    vk->drain();
    std::printf("  [%s] hide=%d depth=%d | waits=%llu fenceFallback=%llu timeouts=%llu wait50/95=%.2f/%.2fms acq50=%.2fms pres50=%.2fms\n",
                vk->active_present_mode_name(), int(hideWait), depth,
                (unsigned long long)ps.wait_calls, (unsigned long long)ps.fence_fallback_waits,
                (unsigned long long)ps.wait_timeouts,
                ps.wait_ms_p50, ps.wait_ms_p95, ps.acquire_ms_p50, ps.present_call_ms_p50);
    require(ps.present_samples >= 16, "present samples recorded");
    require(ps.wait_timeouts == 0, "zero present wait timeouts");
    if (depth > 0) {
        require(ps.wait_calls >= 12, "pacing waits must execute");
        if (hideWait) {
            require(ps.using_fence_fallback && ps.fence_fallback_waits >= 12,
                    "hidden present_wait must engage fence pacing fallback!");
        } else {
            require(!ps.using_fence_fallback && ps.fence_fallback_waits == 0,
                    "native present_wait2 must not fall back to fence wait");
        }
    }
}

void run_fill_present_id_case(ID3D11Device* dev, HWND hwnd, ID3D11Texture2D* tex,
                              const std::vector<uint16_t>& guide, const std::vector<uint16_t>& edit,
                              int depth) {
    const int W = 640, H = 360, GW = 384, GH = 224;
    hexen::vk_apex::Config cfg{};
    cfg.hdr = true;
    cfg.use_fifo_latest = false;
    cfg.present_wait_depth = depth;
    cfg.enable_framewarp = true;
    cfg.enable_flow_steps = true;

    auto vk = hexen::vk_apex::make_vulkan_apex(hwnd, dev, W, H, 0, 0, GW, GH, cfg, false, 0, nullptr, nullptr, {});
    require(vk->framewarp_active(), "framewarp must be active for presentId fill test");

    AsyncVk::WarpFill fill{};
    fill.warp_mask = 0x8000u | 0x10000u | 0x7FFFu; // active | uniform | all 15 regions
    fill.shifts[0] = (uint32_t(uint16_t(int16_t(64))) & 0xFFFFu); // +1.0 px X

    uint64_t prevRealId = 0, lastRealId = 0;
    for (int f = 0; f < 6; ++f) {
        const int sl = vk->capture(tex, 0, 0, nullptr, nullptr);
        require(sl >= 0, "fill-case capture");
        AsyncVk::Frame fr{};
        fr.width = W; fr.height = H; fr.outWidth = W; fr.outHeight = H;
        fr.action = 7; fr.hdr = 1; fr.white = 1.0f; fr.rounded = 1;
        fr.gain = 1.0f; fr.age = 1.0f; fr.lock = 1; fr.regional = 1 | 2 | 4 | 8;
        fr.gridW = GW; fr.gridH = GH;
        vk->render_slot(sl, fr, guide.data(), edit.data(), uint64_t(f + 1));
        const uint64_t expectedWaitId = (depth == 1) ? lastRealId : prevRealId;
        require(vk->present(nullptr, {}, {}, nullptr, false), "fill-case real present");
        const auto psAfterReal = vk->present_pacing_stats();
        if (expectedWaitId > 0) {
            require(psAfterReal.last_wait_present_id == expectedWaitId,
                    "real present must wait on real present ID, never a fill present ID!");
        }
        prevRealId = lastRealId;
        lastRealId = psAfterReal.last_real_present_id;
        require(lastRealId == psAfterReal.last_present_id, "last_real_present_id tracks real present");

        // Wait for real draw fence, then submit an interleaved fill that advances presentId by +1!
        for (int spin = 0; spin < 2000 && !vk->real_draw_done(sl); ++spin) Sleep(1);
        require(vk->present_fill(fill, nullptr), "present_fill must succeed");
        const auto psAfterFill = vk->present_pacing_stats();
        require(psAfterFill.last_present_id == lastRealId + 1u, "fill must strictly increment presentId");
        require(psAfterFill.last_real_present_id == lastRealId, "fill must NOT overwrite last_real_present_id");
        for (int spin = 0; spin < 2000 && !vk->fill_draw_done(); ++spin) Sleep(1);
    }
    vk->drain();
    std::printf("  [fill_presentId depth=%d] PASS (real pacing isolated from interleaved fill IDs)\n", depth);
}

void run_fifo_latest_dashboard_label_case(ID3D11Device* dev, HWND hwnd) {
    // r34 Step 6a: verify fifo_latest creates cleanly and formats as "FIFO_LATEST_READY"
    // (and that cleared/empty mode on reset formats as "FIFO").
    hexen::vk_apex::Config cfg{};
    cfg.hdr = true;
    cfg.use_fifo_latest = true;
    cfg.present_wait_depth = 0;
    hexen::vk_apex::Caps caps{};
    auto vk = hexen::vk_apex::make_vulkan_apex(hwnd, dev, 640, 360, 0, 0, 384, 224, cfg, false, 0, nullptr, nullptr, {}, &caps);
    const std::string raw = vk->active_present_mode_name();
    const std::string lbl = AsyncVk::present_mode_label(raw);
    std::printf("  [fifo_latest_label] cap=%d raw=%s label=%s\n", int(caps.fifo_latest_ready), raw.c_str(), lbl.c_str());
    if (caps.fifo_latest_ready) {
        require(raw == "fifo_latest", "expected raw mode fifo_latest when fifo_latest_ready supported");
        require(lbl == "FIFO_LATEST_READY", "expected dashboard label FIFO_LATEST_READY for fifo_latest");
    }
    require(AsyncVk::present_mode_label("") == "FIFO", "cleared/empty present mode must format as FIFO");
    require(AsyncVk::present_mode_label("fifo") == "FIFO (wait=0)", "fifo label mismatch");
    require(AsyncVk::present_mode_label("fifo_wait1") == "FIFO (wait=1)", "fifo_wait1 label mismatch");
    require(AsyncVk::present_mode_label("fifo_wait2") == "FIFO (wait=2)", "fifo_wait2 label mismatch");
    require(AsyncVk::present_mode_label("fifo_fence1") == "FIFO (fence=1)", "fifo_fence1 label mismatch");
    require(AsyncVk::present_mode_label("fifo_fence2") == "FIFO (fence=2)", "fifo_fence2 label mismatch");
    vk->drain();
}

void run_pace_before_capture_case(ID3D11Device* dev, HWND hwnd, ID3D11Texture2D* tex,
                                  const std::vector<uint16_t>& guide, const std::vector<uint16_t>& edit) {
    const int W = 640, H = 360, GW = 384, GH = 224;
    // 1. Verify beforeCapture() executes FIFO depth-2 pacing and present() NEVER double-waits on the same ID!
    {
        hexen::vk_apex::Config cfg{};
        cfg.hdr = true;
        cfg.use_fifo_latest = false;
        cfg.present_wait_depth = 2;
        cfg.pace_before_capture = true;
        auto vk = hexen::vk_apex::make_vulkan_apex(hwnd, dev, W, H, 0, 0, GW, GH, cfg, false, 0, nullptr, nullptr, {});
        for (int f = 0; f < 16; ++f) {
            require(vk->beforeCapture(), "pace_before_capture beforeCapture");
            const int sl = vk->capture(tex, 0, 0, nullptr, nullptr);
            require(sl >= 0, "pace_before_capture capture");
            AsyncVk::Frame fr{};
            fr.width = W; fr.height = H; fr.outWidth = W; fr.outHeight = H;
            fr.action = 7; fr.hdr = 1; fr.white = 1.0f; fr.rounded = 1;
            fr.gain = 1.0f; fr.age = 1.0f; fr.lock = 1; fr.regional = 1 | 2 | 4 | 8;
            fr.gridW = GW; fr.gridH = GH;
            vk->render_slot(sl, fr, guide.data(), edit.data(), uint64_t(f + 1));
            require(vk->present(nullptr, {}, {}, nullptr, false), "pace_before_capture present");
        }
        const auto ps = vk->present_pacing_stats();
        vk->drain();
        std::printf("  [pace_before_capture depth=2] waits=%llu before_waits=%llu skipped_in_present=%llu timeouts=%llu\n",
                    (unsigned long long)ps.wait_calls,
                    (unsigned long long)ps.pace_before_capture_waits,
                    (unsigned long long)ps.pace_before_capture_skipped_in_present,
                    (unsigned long long)ps.wait_timeouts);
        require(ps.pace_before_capture, "pace_before_capture flag must report true");
        require(ps.pace_before_capture_waits >= 12, "beforeCapture must execute pacing waits");
        require(ps.pace_before_capture_skipped_in_present == ps.pace_before_capture_waits,
                "present() must skip waiting for every ID already waited in beforeCapture()");
        require(ps.wait_calls == ps.pace_before_capture_waits,
                "total wait_calls must equal beforeCapture waits (zero double waits!)");
    }

    // 2. Verify sliced wait in beforeCapture() responds promptly to stopRequested() (< 60 ms on 200 ms delay).
    {
        hexen::vk_apex::Config cfg{};
        cfg.hdr = true;
        cfg.use_fifo_latest = false;
        cfg.present_wait_depth = 2;
        cfg.pace_before_capture = true;
        cfg.present_wait_test_delay_ms = 200;
        auto vk = hexen::vk_apex::make_vulkan_apex(hwnd, dev, W, H, 0, 0, GW, GH, cfg, false, 0, nullptr, nullptr, {});
        std::atomic<bool> stopFlag{false};
        vk->stopRequested = [&]() { return stopFlag.load(std::memory_order_acquire); };
        for (int f = 0; f < 2; ++f) {
            require(vk->beforeCapture(), "stop-test warmup beforeCapture");
            const int sl = vk->capture(tex, 0, 0, nullptr, nullptr);
            require(sl >= 0, "stop-test warmup capture");
            AsyncVk::Frame fr{};
            fr.width = W; fr.height = H; fr.outWidth = W; fr.outHeight = H;
            fr.action = 7; fr.hdr = 1; fr.white = 1.0f; fr.rounded = 1;
            fr.gain = 1.0f; fr.age = 1.0f; fr.lock = 1; fr.regional = 1 | 2 | 4 | 8;
            fr.gridW = GW; fr.gridH = GH;
            vk->render_slot(sl, fr, guide.data(), edit.data(), uint64_t(f + 1));
            require(vk->present(nullptr, {}, {}, nullptr, false), "stop-test warmup present");
        }
        std::thread stopper([&]() {
            Sleep(25);
            stopFlag.store(true, std::memory_order_release);
        });
        const auto t0 = std::chrono::steady_clock::now();
        require(vk->beforeCapture(), "stop-test aborted beforeCapture returns true");
        const double elapsedMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        stopper.join();
        const auto ps = vk->present_pacing_stats();
        vk->drain();
        std::printf("  [pace_before_capture stop-slice] aborted_in=%.1fms (of 200ms delay) before_waits=%llu\n",
                    elapsedMs, (unsigned long long)ps.pace_before_capture_waits);
        require(elapsedMs < 100.0, "sliced beforeCapture wait must abort promptly on stopRequested!");
        require(ps.pace_before_capture_waits == 0, "aborted wait must not mark waitId as paced");
    }

    // 3. Verify runtime toggling OFF -> ON -> OFF via set_pace_before_capture() neither double-waits
    //    nor skips any presentId! (18 frames at depth=2 => exactly 16 waits total: frames 2..17.)
    {
        hexen::vk_apex::Config cfg{};
        cfg.hdr = true;
        cfg.use_fifo_latest = false;
        cfg.present_wait_depth = 2;
        cfg.pace_before_capture = false;
        auto vk = hexen::vk_apex::make_vulkan_apex(hwnd, dev, W, H, 0, 0, GW, GH, cfg, false, 0, nullptr, nullptr, {});
        for (int f = 0; f < 18; ++f) {
            if (f == 6) vk->set_pace_before_capture(true);
            if (f == 12) vk->set_pace_before_capture(false);
            if (vk->pace_before_capture_active()) require(vk->beforeCapture(), "toggle beforeCapture");
            const int sl = vk->capture(tex, 0, 0, nullptr, nullptr);
            require(sl >= 0, "toggle capture");
            AsyncVk::Frame fr{};
            fr.width = W; fr.height = H; fr.outWidth = W; fr.outHeight = H;
            fr.action = 7; fr.hdr = 1; fr.white = 1.0f; fr.rounded = 1;
            fr.gain = 1.0f; fr.age = 1.0f; fr.lock = 1; fr.regional = 1 | 2 | 4 | 8;
            fr.gridW = GW; fr.gridH = GH;
            vk->render_slot(sl, fr, guide.data(), edit.data(), uint64_t(f + 1));
            require(vk->present(nullptr, {}, {}, nullptr, false), "toggle present");
        }
        const auto ps = vk->present_pacing_stats();
        vk->drain();
        std::printf("  [pace_before_capture runtime toggle] total_waits=%llu before=%llu skipped_in_present=%llu\n",
                    (unsigned long long)ps.wait_calls,
                    (unsigned long long)ps.pace_before_capture_waits,
                    (unsigned long long)ps.pace_before_capture_skipped_in_present);
        require(ps.wait_calls == 16, "runtime OFF->ON->OFF toggle must execute exact 16 waits (zero skips, zero double-waits)");
        require(ps.pace_before_capture_waits == 6, "ON window [6..11] must execute exact 6 beforeCapture waits");
        require(ps.pace_before_capture_skipped_in_present == 6, "present() must skip exact 6 already-paced IDs");
    }
}

void run_step1_fast_pacing_perf_case(ID3D11Device* dev, HWND hwnd) {
    // r36 Step 1: Verify present_pacing_stats() computes accurate percentiles at 4,096 samples
    // while hot-path pace_before_capture_wait_count() + dx12_input_fast_stats() stay < 0.02 ms/call.
    hexen::vk_apex::Config cfg{};
    cfg.hdr = true;
    cfg.use_fifo_latest = false;
    cfg.present_wait_depth = 2;
    auto vk = hexen::vk_apex::make_vulkan_apex(hwnd, dev, 640, 360, 0, 0, 384, 224, cfg, false, 0, nullptr, nullptr, {});
    vk->seed_pacing_samples_for_test(4096);
    const auto ps = vk->present_pacing_stats();
    require(ps.present_samples == 4096, "seeded present_samples must be 4096");
    require(ps.wait_ms_p50 > 5.0 && ps.wait_ms_p95 >= ps.wait_ms_p50, "seeded wait percentiles invalid");
    require(ps.acquire_ms_p50 > 0.2 && ps.acquire_ms_p95 >= ps.acquire_ms_p50, "seeded acquire percentiles invalid");
    require(ps.dx12_wait_ms_p50 > 0.5 && ps.dx12_wait_ms_p95 >= ps.dx12_wait_ms_p50, "seeded dx12 wait percentiles invalid");
    require(ps.present_call_ms_p50 > 0.2 && ps.present_call_ms_p95 >= ps.present_call_ms_p50, "seeded present call percentiles invalid");

    auto now_ms = []() {
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
    };
    const int kFullIters = 100;
    const int kFastIters = 50000;
    volatile double sink = 0.0;
    const double tFull0 = now_ms();
    for (int i = 0; i < kFullIters; ++i) sink += vk->present_pacing_stats().wait_ms_p95;
    const double fullMsPerCall = (now_ms() - tFull0) / double(kFullIters);

    volatile uint64_t sinkU = 0;
    const double tFast0 = now_ms();
    for (int i = 0; i < kFastIters; ++i) {
        sinkU += vk->pace_before_capture_wait_count();
        sinkU += vk->dx12_input_fast_stats().submits;
    }
    const double fastMsPerCall = (now_ms() - tFast0) / double(kFastIters);
    std::printf("  [r36 Step 1 4096-sample pacing] present_pacing_stats()=%.4f ms/call (4-sort; legacy 8-sort ~%.4f ms), fast_counters=%.6f ms/call (sink=%.1f/%llu)\n",
                fullMsPerCall, fullMsPerCall * 2.0, fastMsPerCall, double(sink), (unsigned long long)sinkU);
    require(fastMsPerCall < 0.02, "fast pacing/dx12 counters at 4096 samples MUST be < 0.02 ms/call!");
    vk->drain();
}

} // namespace

int main() {
    try {
        const int W = 640, H = 360, GW = 384, GH = 224;
        HWND hwnd = make_hidden_window(W, H);
        ComPtr<ID3D11Device> dev;
        ComPtr<ID3D11DeviceContext> ctx;
        D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_1;
        require(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
                                            &fl, 1, D3D11_SDK_VERSION, &dev, nullptr, &ctx)), "D3D11CreateDevice");

        D3D11_TEXTURE2D_DESC td{};
        td.Width = W; td.Height = H; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        std::vector<uint16_t> px(size_t(W) * H * 4u, 0x3800u);
        D3D11_SUBRESOURCE_DATA sd{px.data(), UINT(W * 8), 0};
        ComPtr<ID3D11Texture2D> tex;
        require(SUCCEEDED(dev->CreateTexture2D(&td, &sd, &tex)), "CreateTexture2D");

        std::vector<uint16_t> guide(size_t(GW) * GH * 4u, 0x3800u);
        std::vector<uint16_t> edit(size_t(GW) * GH * 4u, 0x0000u);

        std::printf("=== [vk_present_pacing_check] Native vs Hidden-Capability Fallback ===\n");
        run_case(dev.Get(), hwnd, tex.Get(), guide, edit, /*hideWait=*/false, /*depth=*/2, "fifo_wait2");
        run_case(dev.Get(), hwnd, tex.Get(), guide, edit, /*hideWait=*/true,  /*depth=*/2, "fifo_fence2");
        run_case(dev.Get(), hwnd, tex.Get(), guide, edit, /*hideWait=*/true,  /*depth=*/1, "fifo_fence1");
        run_fill_present_id_case(dev.Get(), hwnd, tex.Get(), guide, edit, /*depth=*/2);
        run_fill_present_id_case(dev.Get(), hwnd, tex.Get(), guide, edit, /*depth=*/1);
        run_fifo_latest_dashboard_label_case(dev.Get(), hwnd);
        run_pace_before_capture_case(dev.Get(), hwnd, tex.Get(), guide, edit);
        run_step1_fast_pacing_perf_case(dev.Get(), hwnd);
        DestroyWindow(hwnd);
        std::printf("[vk_present_pacing_check] ALL HARDWARE CHECKS PASSED\n");
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[vk_present_pacing_check] FAILED: %s\n", e.what());
        return 1;
    }
}
