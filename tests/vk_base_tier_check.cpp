// Step 6 Offscreen A/B Verification: Vulkan 1.4 Apex vs --vk-base-tier (Vulkan 1.3 + QCOM ip1).
//
// Proves on Adreno X2-90 silicon (does NOT prove real Snapdragon X hardware or speed):
//   1. --vk-base-tier hides Vulkan 1.4 features, ip2, tile_memory_heap, external_memory_host,
//      host_image_copy, unified_image_layouts, fifo_latest_ready, and uses VK_KHR_push_descriptor.
//   2. Starts cleanly and draws the same picture as full Vulkan 1.4 (both HDR FP16 & SDR BGRA8),
//      reporting exact pixel/channel diffs.
//   3. GPU short steps under --vk-base-tier still match the CPU reference (0 mv/acc mismatches).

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
#include "flow_steps.hpp"

using Microsoft::WRL::ComPtr;

namespace {

void hr_check(HRESULT hr, const char* what) {
    if (FAILED(hr)) throw std::runtime_error(std::string(what) + " failed");
}

HWND make_hidden_window(int w, int h) {
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"HexEnVkBaseTierTest";
    RegisterClassW(&wc);
    RECT r{0, 0, w, h};
    AdjustWindowRect(&r, WS_POPUP, FALSE);
    HWND hw = CreateWindowExW(0, wc.lpszClassName, L"vk-base-tier", WS_POPUP,
                              0, 0, r.right - r.left, r.bottom - r.top,
                              nullptr, nullptr, wc.hInstance, nullptr);
    if (!hw) throw std::runtime_error("CreateWindowExW failed");
    return hw;
}

ComPtr<ID3D11Texture2D> make_scene_tex(ID3D11Device* dev, int w, int h, bool hdr, int shift_x) {
    D3D11_TEXTURE2D_DESC td{};
    td.Width = UINT(w); td.Height = UINT(h); td.MipLevels = 1; td.ArraySize = 1;
    td.Format = hdr ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    if (hdr) {
        std::vector<__fp16> px(size_t(w) * h * 4u);
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                const float sx = float(x - shift_x), sy = float(y);
                float r = 0.35f + 0.25f * std::sin(sx * 0.09f) * std::cos(sy * 0.07f);
                float g = 0.40f + 0.22f * std::cos(sx * 0.06f - sy * 0.11f);
                float b = 0.32f + 0.20f * std::sin((sx + sy) * 0.08f);
                if (x >= 160 + shift_x && x < 288 + shift_x && y >= 100 && y < 228) {
                    const float ox = float(x - (160 + shift_x)), oy = float(y - 100);
                    r = 0.70f + 0.20f * std::sin(ox * 0.31f + oy * 0.17f);
                    g = 0.25f + 0.18f * std::cos(ox * 0.23f - oy * 0.37f);
                    b = 0.22f + 0.18f * std::sin(ox * 0.43f) * std::cos(oy * 0.29f);
                }
                const size_t i = (size_t(y) * w + x) * 4u;
                px[i + 0] = __fp16(r); px[i + 1] = __fp16(g); px[i + 2] = __fp16(b); px[i + 3] = __fp16(1.0f);
            }
        }
        D3D11_SUBRESOURCE_DATA sd{px.data(), UINT(w * 8), 0};
        ComPtr<ID3D11Texture2D> t;
        hr_check(dev->CreateTexture2D(&td, &sd, &t), "CreateTex(HDR)");
        return t;
    } else {
        std::vector<uint8_t> px(size_t(w) * h * 4u);
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                const float sx = float(x - shift_x), sy = float(y);
                float r = 0.35f + 0.25f * std::sin(sx * 0.09f) * std::cos(sy * 0.07f);
                float g = 0.40f + 0.22f * std::cos(sx * 0.06f - sy * 0.11f);
                float b = 0.32f + 0.20f * std::sin((sx + sy) * 0.08f);
                if (x >= 160 + shift_x && x < 288 + shift_x && y >= 100 && y < 228) {
                    const float ox = float(x - (160 + shift_x)), oy = float(y - 100);
                    r = 0.70f + 0.20f * std::sin(ox * 0.31f + oy * 0.17f);
                    g = 0.25f + 0.18f * std::cos(ox * 0.23f - oy * 0.37f);
                    b = 0.22f + 0.18f * std::sin(ox * 0.43f) * std::cos(oy * 0.29f);
                }
                const size_t i = (size_t(y) * w + x) * 4u;
                px[i + 0] = uint8_t(std::clamp(b, 0.0f, 1.0f) * 255.0f + 0.5f);
                px[i + 1] = uint8_t(std::clamp(g, 0.0f, 1.0f) * 255.0f + 0.5f);
                px[i + 2] = uint8_t(std::clamp(r, 0.0f, 1.0f) * 255.0f + 0.5f);
                px[i + 3] = 255u;
            }
        }
        D3D11_SUBRESOURCE_DATA sd{px.data(), UINT(w * 4), 0};
        ComPtr<ID3D11Texture2D> t;
        hr_check(dev->CreateTexture2D(&td, &sd, &t), "CreateTex(SDR)");
        return t;
    }
}

struct RunOut {
    hexen::vk_apex::Caps caps{};
    std::vector<uint8_t> output_bytes;
    std::vector<uint32_t> gpu_step_tiles;
    std::vector<uint32_t> cpu_step_tiles;
    bool gpu_steps_active = false;
};

RunOut run_tier(ID3D11Device* d3d11, bool hdr, bool base_tier) {
    constexpr int W = 640, H = 360, GW = 384, GH = 224;
    HWND hw = make_hidden_window(W, H);
    RunOut out{};
    try {
        hexen::vk_apex::Config cfg{};
        cfg.hdr = hdr;
        cfg.use_qcom_box = true;
        cfg.use_tile_memory = true;
        cfg.single_submit = false;
        cfg.use_fifo_latest = true;
        cfg.use_host_image_copy = true;
        cfg.skip_ready_sem = true;
        cfg.enable_flow_steps = true;
        cfg.enable_flow_catchup = true;
        cfg.base_tier = base_tier;

        AsyncVk::DirectStats ds{};
        auto vk = hexen::vk_apex::make_vulkan_apex(
            hw, d3d11, W, H, 0, 0, GW, GH, cfg, /*verify=*/true, /*lane=*/2,
            nullptr, &ds, {}, &out.caps);
        out.gpu_steps_active = vk->flow_steps_gpu_active();

        // Non-trivial guide + edit grids so reconstruction, JBU, and residual flow are all exercised!
        std::vector<__fp16> guide(size_t(GW) * GH * 4u);
        std::vector<__fp16> edit(size_t(GW) * GH * 4u);
        for (int y = 0; y < GH; ++y) {
            for (int x = 0; x < GW; ++x) {
                const size_t i = (size_t(y) * GW + x) * 4u;
                const float fx = float(x) / float(GW), fy = float(y) / float(GH);
                guide[i + 0] = __fp16(0.35f + 0.20f * std::sin(fx * 18.0f));
                guide[i + 1] = __fp16(0.40f + 0.18f * std::cos(fy * 14.0f));
                guide[i + 2] = __fp16(0.32f + 0.16f * std::sin((fx + fy) * 16.0f));
                guide[i + 3] = __fp16(1.0f);
                edit[i + 0] = __fp16(0.08f);
                edit[i + 1] = __fp16(0.04f);
                edit[i + 2] = __fp16(-0.05f);
                edit[i + 3] = __fp16(0.0f);
            }
        }

        // Render 3 moving frames so short steps run on frames 0->1 and 1->2 (with hasLastStep=1)
        hexen::flow_steps::LumaPyramid cpu_prev, cpu_cur;
        hexen::flow_steps::CpuShortStepMatcher cpu_matcher;
        hexen::flow_steps::StepResult cpu_last, cpu_out;
        bool has_prev = false, has_last = false;

        for (int fidx = 0; fidx < 3; ++fidx) {
            auto tex = make_scene_tex(d3d11, W, H, hdr, fidx * 10);
            int slot = vk->capture(tex.Get(), 0, 0, nullptr, {});
            if (slot < 0) throw std::runtime_error("vk->capture returned < 0");

            // Wait for proxy completion and feed exact same proxy to CPU short-step matcher
            const void* proxy = nullptr;
            for (int spin = 0; spin < 4000 && !proxy; ++spin) {
                proxy = vk->completed(slot);
                if (!proxy) Sleep(1);
            }
            if (!proxy) throw std::runtime_error("vk->completed timed out");

            cpu_cur.build_from_rgba16f(proxy, size_t(GW) * 8u, GW, GH);
            if (has_prev) {
                cpu_matcher.compute(cpu_prev, cpu_cur, has_last ? &cpu_last : nullptr, cpu_out);
                cpu_last = cpu_out;
                has_last = true;
            }
            std::swap(cpu_prev, cpu_cur);
            has_prev = true;

            if (fidx == 2 && out.gpu_steps_active) {
                auto gv = vk->completed_flow_step(slot);
                if (!gv.valid) throw std::runtime_error("completed_flow_step invalid on frame 2");
                out.gpu_step_tiles.assign(gv.tiles, gv.tiles + gv.tile_count);
                out.cpu_step_tiles = cpu_out.tiles;
            }

            AsyncVk::Frame fr{};
            fr.width = W; fr.height = H; fr.outWidth = W; fr.outHeight = H;
            fr.action = 7; fr.hdr = hdr ? 1 : 0; fr.white = 1.0f; fr.rounded = 1;
            fr.dx = 0.0f; fr.dy = 0.0f; fr.gain = 1.0f; fr.age = 1.0f;
            fr.lock = 1; fr.regional = 1 | 2 | 4 | 8;  // regional + HUD guard + flow refine + continuous
            fr.gridW = GW; fr.gridH = GH;
            fr.pad[1] = (fidx >= 1) ? 1 : 0;
            vk->render(fr, guide.data(), edit.data(), uint64_t(fidx + 1));
            if (!vk->present(nullptr, {}, {}, nullptr, false)) {
                throw std::runtime_error("vk->present returned false");
            }
            if (fidx == 2) {
                const void* img = vk->checked_output();
                if (!img) throw std::runtime_error("checked_output returned null");
                const size_t nbytes = size_t(W) * H * (hdr ? 8u : 4u);
                out.output_bytes.resize(nbytes);
                std::memcpy(out.output_bytes.data(), img, nbytes);
            }
        }
        vk->drain();
    } catch (...) {
        DestroyWindow(hw);
        throw;
    }
    DestroyWindow(hw);
    return out;
}

void compare_mode(ID3D11Device* d3d11, bool hdr) {
    const auto full = run_tier(d3d11, hdr, /*base_tier=*/false);
    const auto base = run_tier(d3d11, hdr, /*base_tier=*/true);

    // Verify all 1.4 / X2-only features AND subgroup proxy path are truly hidden in base-tier
    if (!base.caps.base_tier_active || !base.caps.push_descriptor_khr ||
        base.caps.proxy_subgroup_ok ||
        base.caps.host_image_copy || base.caps.unified_image_layouts ||
        base.caps.qcom_tile_memory_heap || base.caps.qcom_block_match2 ||
        base.caps.external_memory_host || base.caps.fifo_latest_ready ||
        base.caps.present_id2 || base.caps.present_wait2) {
        throw std::runtime_error("base_tier failed to hide one or more Vulkan 1.4 / X2-only / subgroup capabilities");
    }
    if (!full.caps.proxy_subgroup_ok || full.caps.subgroup_size < 64u) {
        throw std::runtime_error("expected full X2-90 tier to pass subgroup capability & 8x8 workgroup check");
    }
    if (!base.gpu_steps_active || base.gpu_step_tiles.empty() ||
        base.gpu_step_tiles.size() != base.cpu_step_tiles.size()) {
        throw std::runtime_error("base_tier GPU short steps failed to run");
    }

    // Check short steps match CPU under --vk-base-tier
    uint64_t mv_diffs = 0, acc_cost_diffs = 0;
    for (size_t i = 0; i < base.gpu_step_tiles.size(); ++i) {
        const auto cu = hexen::flow_steps::unpack_tile(base.cpu_step_tiles[i]);
        const auto gu = hexen::flow_steps::unpack_tile(base.gpu_step_tiles[i]);
        if (cu.dx != gu.dx || cu.dy != gu.dy || cu.accepted != gu.accepted) ++mv_diffs;
        else if (cu.accepted && cu.cost != gu.cost) ++acc_cost_diffs;
    }

    // Compare rendered output pixels: full 1.4 vs base-tier 1.3
    double max_diff = 0.0, sum_sq = 0.0;
    uint64_t diff_ch = 0, total_ch = 0;
    if (hdr) {
        const auto* a = reinterpret_cast<const __fp16*>(full.output_bytes.data());
        const auto* b = reinterpret_cast<const __fp16*>(base.output_bytes.data());
        total_ch = full.output_bytes.size() / 2u;
        for (size_t i = 0; i < total_ch; ++i) {
            const double d = std::fabs(double(a[i]) - double(b[i]));
            if (d > max_diff) max_diff = d;
            if (d > 0.0) ++diff_ch;
            sum_sq += d * d;
        }
    } else {
        const auto* a = full.output_bytes.data();
        const auto* b = base.output_bytes.data();
        total_ch = full.output_bytes.size();
        for (size_t i = 0; i < total_ch; ++i) {
            const double d = std::fabs(double(a[i]) - double(b[i])) / 255.0;
            if (d > max_diff) max_diff = d;
            if (a[i] != b[i]) ++diff_ch;
            sum_sq += d * d;
        }
    }
    const double rms = std::sqrt(sum_sq / double(std::max<uint64_t>(1, total_ch)));

    std::printf(
        "[vk_base_tier] %-3s | full(api=%u.%u subgrp=%u(ok=%d,ctrl=%d,min=%u,max=%u,req=%u) hostCopy=%d tile=%d uil=%d flr=%d) vs base(api=%u.%u pushKHR=%d subgrpOk=%d req=%u hostCopy=%d tile=%d uil=%d flr=%d extHost=%d ip2=%d) | "
        "pixel diff_ch=%llu/%llu max=%.6f rms=%.6f | base_steps_vs_CPU mv/acc_diffs=%llu/%zu acc_cost=%llu\n",
        hdr ? "HDR" : "SDR",
        VK_API_VERSION_MAJOR(full.caps.api_version), VK_API_VERSION_MINOR(full.caps.api_version),
        full.caps.subgroup_size, int(full.caps.proxy_subgroup_ok),
        int(full.caps.subgroup_size_control), full.caps.min_subgroup_size,
        full.caps.max_subgroup_size, full.caps.proxy_required_subgroup_size,
        int(full.caps.host_image_copy), int(full.caps.qcom_tile_memory_heap),
        int(full.caps.unified_image_layouts), int(full.caps.fifo_latest_ready),
        VK_API_VERSION_MAJOR(base.caps.api_version), VK_API_VERSION_MINOR(base.caps.api_version),
        int(base.caps.push_descriptor_khr), int(base.caps.proxy_subgroup_ok), base.caps.proxy_required_subgroup_size,
        int(base.caps.host_image_copy),
        int(base.caps.qcom_tile_memory_heap), int(base.caps.unified_image_layouts),
        int(base.caps.fifo_latest_ready), int(base.caps.external_memory_host), int(base.caps.qcom_block_match2),
        (unsigned long long)diff_ch, (unsigned long long)total_ch, max_diff, rms,
        (unsigned long long)mv_diffs, base.gpu_step_tiles.size(), (unsigned long long)acc_cost_diffs);

    if (base.caps.proxy_required_subgroup_size != 0u) {
        throw std::runtime_error("base_tier must not request subgroup size");
    }
    if (full.caps.subgroup_size_control &&
        ((full.caps.required_subgroup_size_stages & VK_SHADER_STAGE_COMPUTE_BIT) != 0u) &&
        full.caps.max_subgroup_size >= 64u &&
        full.caps.proxy_required_subgroup_size < 64u) {
        throw std::runtime_error("full tier must request requiredSubgroupSize >= 64 when subgroupSizeControl supports COMPUTE >= 64");
    }
    if (max_diff > 0.002 || mv_diffs > 0) {
        throw std::runtime_error("vk_base_tier A/B output or short-step mismatch");
    }
}

void compare_foveated_area_no_subgroup(ID3D11Device* d3d11) {
    // Verify --foveate-area produces matching proxy pixels across:
    //   - full tier (vkApexProxyBox_spv, subgroup QCOM box)
    //   - base tier (vkApexProxyBoxNoSubgroup_spv, zero subgroup SPIR-V capabilities!)
    constexpr int W = 1280, H = 720, GW = 448, GH = 256;
    auto run_proxy = [&](bool base_tier) -> std::vector<float> {
        HWND hw = make_hidden_window(W, H);
        std::vector<float> out;
        try {
            hexen::vk_apex::Config cfg{};
            cfg.hdr = true;
            cfg.use_qcom_box = true;
            cfg.foveate_area = true;
            cfg.base_tier = base_tier;
            hexen::vk_apex::Caps caps{};
            auto vk = hexen::vk_apex::make_vulkan_apex(
                hw, d3d11, W, H, 0, 0, GW, GH, cfg, /*verify=*/true, /*lane=*/0,
                nullptr, nullptr, {}, &caps);
            if (base_tier && caps.proxy_subgroup_ok) {
                throw std::runtime_error("base_tier must disable subgroup proxy shader");
            }
            if (!base_tier && !caps.proxy_subgroup_ok) {
                throw std::runtime_error("full tier must enable subgroup proxy shader on X2-90");
            }
            foveated::Layout lay{};
            foveated::Settings fset(true, 60, 60, 0, 0);
            if (!lay.build(W, H, 512, 288, GW, GH, fset, /*dense=*/true, /*fixed_grid=*/false)) {
                throw std::runtime_error("foveated::Layout::build failed");
            }
            foveated::Plan pl{};
            pl.first.graph = 0;
            pl.first.density = 1;
            pl.first.map = lay;
            vk->set_foveation(foveated::make_gpu_warp(pl, 0, 0, GW, GH, false));
            auto tex = make_scene_tex(d3d11, W, H, true, 0);
            int slot = vk->capture(tex.Get(), 0, 0, nullptr, {});
            if (slot < 0) throw std::runtime_error("foveate-area capture failed");
            const void* proxy = nullptr;
            for (int spin = 0; spin < 4000 && !proxy; ++spin) {
                proxy = vk->completed(slot);
                if (!proxy) Sleep(1);
            }
            if (!proxy) throw std::runtime_error("foveate-area proxy timeout");
            const auto* fp = reinterpret_cast<const __fp16*>(proxy);
            out.resize(size_t(GW) * GH * 3u);
            for (size_t i = 0; i < size_t(GW) * GH; ++i) {
                out[i * 3 + 0] = float(fp[i * 4 + 0]);
                out[i * 3 + 1] = float(fp[i * 4 + 1]);
                out[i * 3 + 2] = float(fp[i * 4 + 2]);
            }
            vk->drain();
        } catch (...) {
            DestroyWindow(hw);
            throw;
        }
        DestroyWindow(hw);
        return out;
    };
    const auto a = run_proxy(false);
    const auto b = run_proxy(true);
    double max_d = 0.0, sum_sq = 0.0;
    for (size_t i = 0; i < a.size(); ++i) {
        const double d = std::fabs(double(a[i]) - double(b[i]));
        if (d > max_d) max_d = d;
        sum_sq += d * d;
    }
    const double rms = std::sqrt(sum_sq / double(a.size()));
    std::printf("[vk_base_tier] FOVEATE-AREA subgroup vs no-subgroup | max=%.6f rms=%.6f\n", max_d, rms);
    if (max_d >= 0.01 || rms >= 0.001) {
        throw std::runtime_error("foveate-area subgroup vs non-subgroup proxy mismatch");
    }
}

}  // namespace

int main() try {
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_1;
    hr_check(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                               D3D11_CREATE_DEVICE_BGRA_SUPPORT, &fl, 1, D3D11_SDK_VERSION,
                               &dev, nullptr, &ctx), "D3D11CreateDevice");
    compare_mode(dev.Get(), /*hdr=*/true);
    compare_mode(dev.Get(), /*hdr=*/false);
    compare_foveated_area_no_subgroup(dev.Get());
    std::printf("[vk_base_tier] ALL STEP 6 CHECKS PASSED (emulated on X2-90; real Snapdragon X hardware untested)\n");
    return 0;
} catch (const std::exception& ex) {
    std::fprintf(stderr, "FATAL: %s\n", ex.what());
    return 1;
}
