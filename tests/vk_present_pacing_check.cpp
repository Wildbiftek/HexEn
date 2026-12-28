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

#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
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
        DestroyWindow(hwnd);
        std::printf("[vk_present_pacing_check] ALL HARDWARE CHECKS PASSED\n");
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[vk_present_pacing_check] FAILED: %s\n", e.what());
        return 1;
    }
}
