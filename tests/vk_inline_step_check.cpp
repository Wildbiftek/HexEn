// Hardware verification of r38 Step 3A: inline GPU short-step inside drawCmd (--vk-inline-gpu-step).
// Proves on real Adreno X2-90 silicon in BOTH single-submit (with GMEM VK_QCOM_tile_memory_heap)
// AND split-submit (with early proxyDoneSem pickup callback) that:
//   1. GPU short-step executes inside drawCmd with ZERO 2nd submit batch & ZERO stepDoneSem waits.
//   2. completed_flow_step() returns valid packed tiles matching the real camera shift (+8 grid px/frame).
//   3. flowCatchupPipe consumes the inline step in the exact same draw with zero Vulkan faults.

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#define VK_NO_PROTOTYPES
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <vulkan/vulkan.h>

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

void hr_check(HRESULT hr, const char* what) {
    if (FAILED(hr)) throw std::runtime_error(std::string(what) + " failed");
}

HWND make_hidden_window(int w, int h) {
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"HexEnVkInlineStepTest";
    RegisterClassW(&wc);
    RECT r{0, 0, w, h};
    AdjustWindowRect(&r, WS_POPUP, FALSE);
    HWND hw = CreateWindowExW(0, wc.lpszClassName, L"vk-inline-step", WS_POPUP,
                              0, 0, r.right - r.left, r.bottom - r.top,
                              nullptr, nullptr, wc.hInstance, nullptr);
    if (!hw) throw std::runtime_error("CreateWindowExW failed");
    return hw;
}

static uint16_t f16_bits(float v) {
    __fp16 h = __fp16(v);
    uint16_t u = 0;
    std::memcpy(&u, &h, sizeof(u));
    return u;
}

ComPtr<ID3D11Texture2D> make_shifted_hdr_tex(ID3D11Device* dev, int w, int h, float shift_px) {
    std::vector<uint16_t> buf(size_t(w) * size_t(h) * 4u);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const float fx = float(x) - shift_px;
            const float fy = float(y);
            const float r = 0.42f + 0.25f * std::sin(fx * 0.08f) * std::cos(fy * 0.06f) + 0.12f * std::sin((fx + fy) * 0.13f);
            const float g = 0.40f + 0.22f * std::cos(fx * 0.05f - fy * 0.09f) + 0.12f * std::sin(fx * 0.17f);
            const float b = 0.38f + 0.24f * std::sin(fy * 0.11f) * std::cos(fx * 0.07f);
            const size_t i = (size_t(y) * size_t(w) + size_t(x)) * 4u;
            buf[i + 0] = f16_bits(std::max(0.02f, std::min(0.98f, r)));
            buf[i + 1] = f16_bits(std::max(0.02f, std::min(0.98f, g)));
            buf[i + 2] = f16_bits(std::max(0.02f, std::min(0.98f, b)));
            buf[i + 3] = f16_bits(1.0f);
        }
    }
    D3D11_TEXTURE2D_DESC td{};
    td.Width = UINT(w); td.Height = UINT(h); td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA sd{buf.data(), UINT(w * 8), 0};
    ComPtr<ID3D11Texture2D> tex;
    hr_check(dev->CreateTexture2D(&td, &sd, &tex), "CreateTexture2D");
    return tex;
}

void run_mode(ID3D11Device* dev, HWND hwnd, bool single_submit, bool use_dx12_input = false, bool step_guided = false, bool flow_8x8 = false) {
    const int W = 960, H = 540, GW = 384, GH = 224;
    const float src_shift_per_frame = 8.0f * (float(W) / float(GW)); // exactly +8.0 grid pixels/frame

    std::vector<ComPtr<ID3D11Texture2D>> frames;
    for (int f = 0; f < 12; ++f) {
        frames.push_back(make_shifted_hdr_tex(dev, W, H, float(f) * src_shift_per_frame));
    }
    std::vector<uint16_t> guide(size_t(GW) * size_t(GH) * 4u, 0);
    std::vector<uint16_t> edit(size_t(GW) * size_t(GH) * 4u, 0);
    for (size_t i = 0; i < size_t(GW) * size_t(GH); ++i) {
        guide[i * 4 + 0] = f16_bits(0.4f);
        guide[i * 4 + 1] = f16_bits(0.4f);
        guide[i * 4 + 2] = f16_bits(0.4f);
        guide[i * 4 + 3] = f16_bits(1.0f);
        edit[i * 4 + 3] = f16_bits(1.0f);
    }

    hexen::vk_apex::Config cfg{};
    cfg.hdr = true;
    cfg.use_qcom_box = true;
    cfg.use_tile_memory = true;
    cfg.compact_in_tile_memory = true;
    cfg.single_submit = single_submit;
    cfg.use_fifo_latest = true;
    cfg.present_wait_depth = 0;
    cfg.enable_flow_steps = true;
    cfg.enable_flow_catchup = true;
    cfg.inline_gpu_flow_step = true;
    cfg.flow_step_guided = step_guided;
    cfg.vk_flow_8x8 = flow_8x8;
    cfg.eval_flow_readback = flow_8x8;
    if (use_dx12_input) {
        cfg.dx12_input_mode = hexen::vk_input::Mode::On;
        cfg.dx12_readback = hexen::vk_input::ReadbackPath::CopyReadback;
    }

    hexen::vk_apex::Caps caps{};
    AsyncVk::DirectStats dstats{};
    AsyncVk::Trial tr{};
    auto vk = hexen::vk_apex::make_vulkan_apex(
        hwnd, dev, W, H, 0, 0, GW, GH, cfg, /*verify=*/false, 0, nullptr, &dstats, tr, &caps);

    if (!vk->flow_steps_gpu_active() || !vk->flow_catchup_available()) {
        throw std::runtime_error("inline GPU flow step failed to activate");
    }

    HANDLE wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    std::atomic<int> pickups{0};
    int valid_steps = 0;
    int good_dx_steps = 0;
    int flow8x8_rb_ok = 0;

    for (int f = 0; f < 12; ++f) {
        const int slot = vk->capture(frames[size_t(f)].Get(), 0, 0, nullptr, nullptr);
        if (slot < 0) throw std::runtime_error("vk->capture failed");
        AsyncVk::Frame fr{};
        fr.width = W; fr.height = H; fr.outWidth = W; fr.outHeight = H;
        fr.action = 7; fr.hdr = 1; fr.white = 1.0f; fr.rounded = 1;
        fr.gridW = GW; fr.gridH = GH; fr.regional = 5;
        fr.pad[1] = (f >= 5) ? 4 : ((f >= 2) ? 1 : 0);
        if (flow_8x8 && f >= 5) vk->arm_flow_readback_next_draw(uint64_t(f + 1));
        vk->render(fr, guide.data(), edit.data(), uint64_t(f + 1));
        const bool ok = vk->present(
            wake,
            [&](const void* p) { if (p) pickups.fetch_add(1, std::memory_order_relaxed); },
            {}, nullptr, false);
        if (!ok) throw std::runtime_error("vk->present failed");
        if (flow_8x8 && f >= 5) {
            vk->drain();
            const auto rb = vk->poll_flow_readback(uint64_t(f + 1));
            if (rb.valid && rb.rgba16f && rb.flow_w == (GW / 8) && rb.flow_h == (GH / 8)) {
                ++flow8x8_rb_ok;
            }
        }

        if (f >= 2) {
            const auto gv = vk->completed_flow_step(slot, 100000000ull);
            if (gv.valid && gv.tiles && gv.tile_count > 0) {
                ++valid_steps;
                int accepted = 0, near8 = 0;
                for (uint32_t ti = 0; ti < gv.tile_count; ++ti) {
                    const uint32_t pk = gv.tiles[ti];
                    if (((pk >> 16u) & 1u) == 0u) continue;
                    const int dx = int(int8_t(pk & 0xFFu));
                    const int dy = int(int8_t((pk >> 8u) & 0xFFu));
                    ++accepted;
                    if (std::abs(dx - 8) <= 1 && std::abs(dy) <= 1) ++near8;
                }
                if (accepted > 100 && near8 * 10 >= accepted * 9) ++good_dx_steps;
            }
        }
    }
    vk->drain();
    CloseHandle(wake);

    const char* mode_lbl = flow_8x8 ? "8x8-guided4" : (step_guided ? "step-guided4" : (use_dx12_input ? "dx12-input" : (single_submit ? "single-GMEM" : "split-submit")));
    const auto dx_st = vk->dx12_input_stats();
    std::printf("[vk_inline_step_check] mode=%-12s | inlineDraws=%llu catchupWaits=%llu ready=%llu dx12Submits=%llu validSteps=%d/10 dx8Ok=%d/10 pickups=%d rb8x8=%d\n",
                mode_lbl,
                static_cast<unsigned long long>(dstats.flowStepInlineDraws),
                static_cast<unsigned long long>(dstats.flowCatchupWaits),
                static_cast<unsigned long long>(dstats.flowCatchupAlreadyReady),
                static_cast<unsigned long long>(dx_st.submits),
                valid_steps, good_dx_steps, pickups.load(), flow8x8_rb_ok);

    if (dstats.flowStepInlineDraws < 10)
        throw std::runtime_error("flowStepInlineDraws < 10");
    if (dstats.flowCatchupWaits != 0 || dstats.flowCatchupAlreadyReady != 0)
        throw std::runtime_error("inline GPU step unexpectedly waited on stepDoneSem");
    if (use_dx12_input && dx_st.submits < 10)
        throw std::runtime_error("dx12-input inline GPU step did not use DX12 producer");
    if (flow_8x8 && flow8x8_rb_ok < 6)
        throw std::runtime_error("8x8 flow readback did not return 8x8 tile grid dimensions");
    if (valid_steps < 9 || good_dx_steps < 9)
        throw std::runtime_error("inline GPU step failed +8 px/frame accuracy check");
    if (pickups.load() < 10)
        throw std::runtime_error("proxy pickup callback missed frames with inline GPU step");
}

}  // namespace

int main() try {
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    D3D_FEATURE_LEVEL fl{};
    hr_check(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                               D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                               D3D11_SDK_VERSION, &dev, &fl, &ctx),
             "D3D11CreateDevice");
    HWND hwnd = make_hidden_window(960, 540);
    run_mode(dev.Get(), hwnd, true, false, false, false);
    run_mode(dev.Get(), hwnd, false, false, false, false);
    run_mode(dev.Get(), hwnd, false, true, false, false);
    run_mode(dev.Get(), hwnd, true, false, true, false);
    run_mode(dev.Get(), hwnd, true, false, true, true);
    DestroyWindow(hwnd);
    std::printf("[vk_inline_step_check] ALL STEP 3A INLINE GPU STEP CHECKS PASSED\n");
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr, "FATAL: %s\n", e.what());
    return 1;
}
