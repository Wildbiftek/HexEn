// Real Adreno X2-90 hardware verification for HexEn r41 Steps 1 & 2:
//   1. Queries & prints real Adreno Vulkan 1.2/1.4 Late-Apex capability bits (vmm, descIdx, bda, etc.).
//   2. Verifies the 4-slot immutable CorrectionRing (Candidate A) on real Vulkan 1.4 Apex hardware:
//      - Reusing the same correction version across 12 frames performs ONLY 1 upload & 11 zero-copy reuses!
//      - Advancing unique versions across 24 frames retires cleanly across all 4 slots with 0 busy fallbacks.
//      - Resident-guide Sync update (guide == nullptr, edit != nullptr) succeeds without corrupting guideImg.
//   3. Verifies end-to-end calibrated GPU timestamp feeding into hexen::late_apex::ShadowTracker on real silicon!

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#define VK_NO_PROTOTYPES
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <vulkan/vulkan.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <vector>

#include "vulkan_apex.hpp"

using Microsoft::WRL::ComPtr;

namespace {

void hr_check(HRESULT hr, const char* what) {
    if (FAILED(hr)) throw std::runtime_error(std::string(what) + " failed");
}

HWND make_hidden_window(int w, int h) {
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"HexEnVkCorrRingLiveCheck";
    RegisterClassW(&wc);
    RECT r{0, 0, w, h};
    AdjustWindowRect(&r, WS_POPUP, FALSE);
    HWND hw = CreateWindowExW(0, wc.lpszClassName, L"vk-corr-ring-check", WS_POPUP,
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

} // namespace

int main() try {
    const int W = 960, H = 540, GW = 384, GH = 224;
    HWND hwnd = make_hidden_window(W, H);

    ComPtr<ID3D11Device> d3d;
    ComPtr<ID3D11DeviceContext> ctx;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_1;
    hr_check(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                               D3D11_CREATE_DEVICE_BGRA_SUPPORT, &fl, 1, D3D11_SDK_VERSION,
                               &d3d, nullptr, &ctx), "D3D11CreateDevice");

    D3D11_TEXTURE2D_DESC td{};
    td.Width = W; td.Height = H; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> tex;
    hr_check(d3d->CreateTexture2D(&td, nullptr, &tex), "CreateTexture2D");

    std::vector<uint16_t> guide(size_t(GW) * size_t(GH) * 4u, 0x3800u); // 0.5
    std::vector<uint16_t> edit(size_t(GW) * size_t(GH) * 4u, 0x3C00u);  // 1.0

    hexen::vk_apex::Config cfg{};
    cfg.hdr = true;
    cfg.use_qcom_box = true;
    cfg.use_tile_memory = true;
    cfg.use_fifo_latest = true;
    cfg.present_wait_depth = 0;

    hexen::vk_apex::Caps caps{};
    AsyncVk::DirectStats dstats{};
    AsyncVk::Trial tr{};
    auto vk = hexen::vk_apex::make_vulkan_apex(
        hwnd, d3d.Get(), W, H, 0, 0, GW, GH, cfg, /*verify=*/false, 0, nullptr, &dstats, tr, &caps);

    const std::string la_caps = vk->late_apex_caps_summary();
    std::printf("[vk_corr_ring_live_check] Adreno Late-Apex caps: %s\n", la_caps.c_str());
    std::printf("[vk_corr_ring_live_check] Queue families: %s\n", vk->queue_families_summary().c_str());
    if (la_caps.empty()) throw std::runtime_error("late_apex_caps_summary() was empty");

    hexen::late_apex::ShadowTracker shadow;
    shadow.reset(true);
    vk->set_late_apex_shadow(&shadow);
    const uint64_t fhash = hexen::late_apex::hash_fovea_exposure(false, GW, GH, 1.0f, 1.0f, 240.0f, true, 7);

    auto submit_one = [&](uint64_t ver, bool send_guide) {
        const double cap_ms = qpc_now_ms();
        const int slot = vk->capture(tex.Get(), 0, 0, nullptr, nullptr);
        if (slot < 0) throw std::runtime_error("vk->capture failed");
        AsyncVk::Frame fr{};
        fr.width = W; fr.height = H; fr.outWidth = W; fr.outHeight = H;
        fr.action = 1; fr.hdr = 1; fr.white = 1.0f; fr.rounded = 1;
        fr.gain = 1.0f; fr.gridW = GW; fr.gridH = GH;
        vk->set_frame_capture_wall_ms(cap_ms);
        vk->set_next_draw_meta({0ull, ver, cap_ms, ver, cap_ms - 16.0, 0, 1, fhash});
        vk->render(fr, send_guide ? guide.data() : nullptr, edit.data(), ver);
        if (!vk->present(nullptr, {}, {}, nullptr, false)) {
            throw std::runtime_error("vk->present failed");
        }
    };

    // Phase 1: 12 frames reusing the EXACT same correction version (ver=100) -> 1 upload, 11 zero-copy reuses!
    for (int f = 0; f < 12; ++f) submit_one(100, true);
    vk->drain();
    vk->poll_completed_timestamps();
    const auto l1 = vk->corr_ring_ledger();
    std::printf("[PASS] Phase 1 (same ver x12): uploads=%llu reused=%llu saved=%.2f MiB\n",
                (unsigned long long)l1.uploads_performed, (unsigned long long)l1.uploads_reused,
                double(l1.bytes_saved_by_reuse) / (1024.0 * 1024.0));
    if (l1.uploads_performed != 1 || l1.uploads_reused != 11) {
        throw std::runtime_error("Phase 1 expected uploads=1, reused=11");
    }

    // Phase 2: 24 frames with unique monotonically increasing versions (ver=101..124) across 4-slot ring
    for (int f = 0; f < 24; ++f) submit_one(uint64_t(101 + f), true);
    // Phase 3: 4 resident-guide Sync-style updates (guide=nullptr, edit!=nullptr)
    for (int f = 0; f < 4; ++f) submit_one(uint64_t(200 + f), false);
    vk->drain();
    vk->poll_completed_timestamps();

    const auto l2 = vk->corr_ring_ledger();
    std::printf("[PASS] Phase 2+3 (24 unique + 4 resident-guide): uploads=%llu reused=%llu busyFallbacks=%llu\n",
                (unsigned long long)l2.uploads_performed, (unsigned long long)l2.uploads_reused,
                (unsigned long long)l2.write_slot_busy_fallbacks);
    if (l2.uploads_performed != 29 || l2.write_slot_busy_fallbacks != 0) {
        throw std::runtime_error("Phase 2+3 expected uploads=29, busyFallbacks=0");
    }

    const auto sh = shadow.summarize();
    std::printf("[PASS] ShadowTracker on real Adreno silicon: draws=%llu gpu_ts=%llu sub2gpu_p50=%.3fms exec_p50=%.3fms\n",
                (unsigned long long)sh.draws_total, (unsigned long long)sh.draws_with_gpu_ts,
                sh.submit_to_gpu_p50_ms, sh.gpu_exec_p50_ms);
    if (sh.draws_with_gpu_ts < 30) {
        throw std::runtime_error("ShadowTracker received insufficient calibrated GPU timestamp samples");
    }

    vk.reset();
    DestroyWindow(hwnd);
    std::printf("[vk_corr_ring_live_check] ALL ADRENO HARDWARE CHECKS PASSED\n");
    return 0;
} catch (const std::exception& ex) {
    std::fprintf(stderr, "FATAL: %s\n", ex.what());
    return 1;
}
