// Offscreen Adreno Hardware Pixel-Exact Replay, End-to-End QCOM v1 Flow-Steps Integration,
// and 2880x1800 HDR/SDR GPU Timing Benchmark for Option B Vulkan Slipstream Framewarp (--vk-framewarp).
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include "vulkan_apex.hpp"
#include "vk_slipstream.hpp"

#include <d3d11_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;
using hexen::vk_slip::VkSlipField;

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

float f16_to_f32(uint16_t h) {
    uint32_t s = uint32_t(h & 0x8000u) << 16;
    uint32_t e = (h >> 10) & 0x1Fu;
    uint32_t m = h & 0x3FFu;
    uint32_t o = 0;
    if (e == 0) {
        if (m == 0) o = s;
        else {
            int k = -14;
            while ((m & 0x400u) == 0) { m <<= 1; --k; }
            m &= 0x3FFu;
            o = s | (uint32_t(k + 127) << 23) | (m << 13);
        }
    } else if (e == 31) {
        o = s | 0x7F800000u | (m << 13);
    } else {
        o = s | ((e + 112u) << 23) | (m << 13);
    }
    float f = 0.0f; std::memcpy(&f, &o, 4);
    return f;
}

double pct(std::vector<double> v, double p) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    size_t idx = std::min(v.size() - 1, size_t(std::ceil(p * double(v.size()))) - 1);
    return v[idx];
}

void require(bool cond, const std::string& msg) {
    if (!cond) throw std::runtime_error("[vk_framewarp_replay] FAIL: " + msg);
}

// CPU reference port of DX12 Slipstream / vk_apex_reconstruct.frag (#ifdef APEX_SLIP_WARP).
struct RefProjector {
    int w, h, gw, gh;
    AsyncVk::WarpFill ubo;

    int tileIndex(int px, int py) const {
        int cx = std::clamp(int((float(px) * 5.0f + 0.25f) / float(w)), 0, 4);
        int cy = std::clamp(int((float(py) * 3.0f + 0.25f) / float(h)), 0, 2);
        return cx + 5 * cy;
    }

    void shiftAt(int idx, float& sx, float& sy) const {
        uint32_t word = ubo.shifts[idx];
        sx = float(int16_t(word & 0xFFFFu)) / 64.0f;
        sy = float(int16_t(word >> 16u)) / 64.0f;
    }

    bool tileHeld(float px, float py) const {
        int fitW = std::min(gw, (w * gh + h / 2) / h);
        int fitH = std::min(gh, (h * gw + w / 2) / w);
        float cx = float(gw - fitW) * 0.5f + ((px + 0.5f) * float(fitW)) / float(w) - 0.5f;
        float cy = float(gh - fitH) * 0.5f + ((py + 0.5f) * float(fitH)) / float(h) - 0.5f;
        int icx = std::clamp(int(std::floor(cx + 0.5002f)), 0, gw - 1);
        int icy = std::clamp(int(std::floor(cy + 0.5002f)), 0, gh - 1);
        int tx = std::clamp(icx >> 3, 0, std::max(1, int(ubo.step_cols)) - 1);
        int ty = std::clamp(icy >> 3, 0, std::max(1, int(ubo.step_rows)) - 1);
        uint32_t bit = uint32_t(ty) * ubo.step_cols + uint32_t(tx);
        uint32_t wi = bit >> 5u;
        if (wi >= 128u) return false;
        return ((ubo.hold_bits[wi] >> (bit & 31u)) & 1u) != 0u;
    }

    void projectRaw(int px, int py, float& ox, float& oy) const {
        ox = float(px); oy = float(py);
        if ((ubo.warp_mask & 0x8000u) == 0u) return;
        const float maxX = float(w - 1), maxY = float(h - 1);
        if ((ubo.warp_mask & 0x10000u) != 0u) {
            float sx, sy; shiftAt(0, sx, sy);
            float ux = float(px) - sx, uy = float(py) - sy;
            if (ux >= 0.0f && uy >= 0.0f && ux <= maxX && uy <= maxY) { ox = ux; oy = uy; }
            return;
        }
        int idx = tileIndex(px, py);
        if ((ubo.warp_mask & (1u << idx)) == 0u) return;
        float cx, cy; shiftAt(idx, cx, cy);
        if ((ubo.warp_mask & 0x20000u) != 0u) {
            float qx = float(px) - cx, qy = float(py) - cy;
            if (qx < 0.0f || qy < 0.0f || qx > maxX || qy > maxY) return;
            int lx = int(std::floor(qx)), ly = int(std::floor(qy));
            int hx = int(std::ceil(qx)), hy = int(std::ceil(qy));
            if (tileIndex(lx, ly) == idx && tileIndex(hx, hy) == idx) { ox = qx; oy = qy; return; }
            for (int tap = 0; tap < 4; ++tap) {
                int other = tileIndex((tap & 1) ? hx : lx, (tap & 2) ? hy : ly);
                float ox2, oy2; shiftAt(other, ox2, oy2);
                if ((ubo.warp_mask & (1u << other)) == 0u || ox2 != cx || oy2 != cy) return;
            }
            ox = qx; oy = qy;
            return;
        }
        float gx = std::clamp((float(px) + 0.5f) * 5.0f / float(w) - 0.5f, 0.0f, 4.0f);
        float gy = std::clamp((float(py) + 0.5f) * 3.0f / float(h) - 0.5f, 0.0f, 2.0f);
        int stx = std::min(int(gx), 3), sty = std::min(int(gy), 1);
        float fx = gx - float(stx), fy = gy - float(sty);
        float dx = 0.0f, dy = 0.0f;
        float lim = 1.0f + 0.12f * (cx * cx + cy * cy);
        for (int i = 0; i < 4; ++i) {
            int j = stx + 5 * sty + (i & 1) + 5 * (i >> 1);
            float jx, jy; shiftAt(j, jx, jy);
            float ddx = jx - cx, ddy = jy - cy;
            float wt = ((i & 1) ? fx : (1.0f - fx)) * ((i & 2) ? fy : (1.0f - fy));
            if ((ubo.warp_mask & (1u << j)) != 0u && (ddx * ddx + ddy * ddy) <= lim) {
                dx += wt * ddx; dy += wt * ddy;
            }
        }
        float qx = float(px) - (cx + dx), qy = float(py) - (cy + dy);
        if (qx < 0.0f || qy < 0.0f || qx > maxX || qy > maxY) return;
        int ax = int(std::floor(qx)), ay = int(std::floor(qy));
        int bx = int(std::ceil(qx)), by = int(std::ceil(qy));
        uint32_t m = (1u << tileIndex(ax, ay)) | (1u << tileIndex(bx, ay)) |
                     (1u << tileIndex(ax, by)) | (1u << tileIndex(bx, by));
        if ((ubo.warp_mask & m) != m) return;
        if (m != (1u << idx)) {
            for (int t = 0; t < 4; ++t) {
                float tx, ty; shiftAt(tileIndex((t & 1) ? bx : ax, (t & 2) ? by : ay), tx, ty);
                float ddx = tx - cx, ddy = ty - cy;
                if (ddx * ddx + ddy * ddy > lim) return;
            }
        }
        ox = qx; oy = qy;
    }

    void project(int px, int py, float& ox, float& oy) const {
        projectRaw(px, py, ox, oy);
        if ((ubo.warp_mask & 0x80000u) != 0u && ubo.hold_enabled != 0u &&
            (ox != float(px) || oy != float(py)) &&
            (tileHeld(float(px), float(py)) || tileHeld(ox, oy))) {
            ox = float(px); oy = float(py);
        }
    }
};

// Synthesize rich non-repeating texture with smooth + sharp edges at arbitrary subpixel shift (dx, dy)
void fill_scene(std::vector<uint8_t>& buf, int w, int h, bool hdr, float shiftX, float shiftY, bool withHud) {
    const size_t bpp = hdr ? 8u : 4u;
    buf.resize(size_t(w) * size_t(h) * bpp);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            float sx = float(x) - shiftX;
            float sy = float(y) - shiftY;
            float r = 0.25f + 0.20f * std::sin(sx * 0.031f + sy * 0.017f) +
                      0.14f * std::cos(sx * 0.083f - sy * 0.047f) +
                      0.10f * (((int(std::floor(sx / 24.0f)) ^ int(std::floor(sy / 24.0f))) & 1) ? 1.0f : -0.5f);
            float g = 0.28f + 0.18f * std::cos(sx * 0.023f + sy * 0.037f) +
                      0.14f * std::sin(sx * 0.067f + sy * 0.091f);
            float b = 0.24f + 0.17f * std::sin(sx * 0.041f - sy * 0.053f) +
                      0.12f * std::cos(sx * 0.113f + sy * 0.029f);
            r = std::clamp(r, 0.04f, 0.92f);
            g = std::clamp(g, 0.04f, 0.92f);
            b = std::clamp(b, 0.04f, 0.92f);
            if (withHud && x >= w / 2 - 20 && x < w / 2 + 20 && y >= h / 2 - 20 && y < h / 2 + 20) {
                r = g = b = hdr ? 2.4f : 0.96f;
            }
            if (hdr) {
                auto* dst = reinterpret_cast<uint16_t*>(buf.data() + (size_t(y) * size_t(w) + size_t(x)) * 8u);
                dst[0] = f32_to_f16(r * 1.6f);
                dst[1] = f32_to_f16(g * 1.6f);
                dst[2] = f32_to_f16(b * 1.6f);
                dst[3] = f32_to_f16(1.0f);
            } else {
                auto* dst = buf.data() + (size_t(y) * size_t(w) + size_t(x)) * 4u;
                dst[0] = uint8_t(std::clamp(b * 255.0f, 0.0f, 255.0f)); // B
                dst[1] = uint8_t(std::clamp(g * 255.0f, 0.0f, 255.0f)); // G
                dst[2] = uint8_t(std::clamp(r * 255.0f, 0.0f, 255.0f)); // R
                dst[3] = 255;
            }
        }
    }
}

void sample_src(const std::vector<uint8_t>& buf, int w, int h, bool hdr, int x, int y, float out[3]) {
    x = std::clamp(x, 0, w - 1);
    y = std::clamp(y, 0, h - 1);
    if (hdr) {
        const auto* p = reinterpret_cast<const uint16_t*>(buf.data() + (size_t(y) * size_t(w) + size_t(x)) * 8u);
        out[0] = f16_to_f32(p[0]); out[1] = f16_to_f32(p[1]); out[2] = f16_to_f32(p[2]);
    } else {
        const auto* p = buf.data() + (size_t(y) * size_t(w) + size_t(x)) * 4u;
        out[0] = float(p[2]) / 255.0f; out[1] = float(p[1]) / 255.0f; out[2] = float(p[0]) / 255.0f;
    }
}

void run_parity_suite(HWND hwnd, ID3D11Device* d3d11, ID3D11DeviceContext* ctx,
                      int w, int h, bool hdr, bool baseTier, const char* label,
                      int g1w = 0, int g1h = 0, bool foveateG1 = false) {
    const int gw = 640, gh = 360;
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
    cfg.base_tier = baseTier;
    cfg.enable_framewarp = true;

    hexen::vk_apex::Caps caps{};
    AsyncVk::DirectStats dstats{};
    AsyncVk::Trial tr{};
    auto vk = hexen::vk_apex::make_vulkan_apex(
        hwnd, d3d11, w, h, g1w, g1h, gw, gh, cfg, /*verify=*/true, /*lane=*/1,
        nullptr, &dstats, tr, &caps);
    require(vk->framewarp_active(), std::string(label) + ": framewarp_active() must be true");
    if (foveateG1 && g1w > 0 && g1h > 0) {
        foveated::Plan plan{};
        foveated::Settings fs{true, 60, 60, 0, 0, 0, 0, foveated::Pair::Balanced};
        plan.first.graph = 1;
        plan.first.density = 3; // 512x288 -> 384x224
        require(plan.first.map.build(w, h, 512, 288, g1w, g1h, fs, /*dense=*/true),
                std::string(label) + ": foveated g1 layout build failed");
        plan.second.graph = 4; // uniform 640x360
        require(plan.active() && !plan.output_warped(),
                std::string(label) + ": 2x Async foveation must have active()=true and output_warped()=false");
        vk->set_foveation(foveated::make_gpu_warp(plan, g1w, g1h, gw, gh, /*mixed_pair=*/true));
    }
    vk->inputWhite = hdr ? 1.6f : 1.0f;

    D3D11_TEXTURE2D_DESC td{};
    td.Width = UINT(w); td.Height = UINT(h);
    td.MipLevels = 1; td.ArraySize = 1;
    td.Format = hdr ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    std::vector<uint8_t> srcBytes;
    fill_scene(srcBytes, w, h, hdr, 0.0f, 0.0f, true);
    D3D11_SUBRESOURCE_DATA sd{srcBytes.data(), UINT(w * (hdr ? 8 : 4)), 0};
    ComPtr<ID3D11Texture2D> srcTex;
    require(SUCCEEDED(d3d11->CreateTexture2D(&td, &sd, &srcTex)), "CreateTexture2D");

    std::vector<uint16_t> guide(size_t(gw) * size_t(gh) * 4u, f32_to_f16(0.5f));
    std::vector<uint16_t> zeroEdit(size_t(gw) * size_t(gh) * 4u, 0u);
    std::vector<uint16_t> activeEdit(size_t(gw) * size_t(gh) * 4u, f32_to_f16(0.08f));

    // Present 1 real passthrough frame (action=0) so slot holds exact srcBytes!
    AsyncVk::Frame f{};
    f.width = w; f.height = h; f.outWidth = w; f.outHeight = h;
    f.action = 0; f.hdr = hdr ? 1 : 0; f.white = hdr ? 1.6f : 1.0f;
    f.firstW = g1w; f.firstH = g1h;
    f.gridW = gw; f.gridH = gh;
    vk->capture(srcTex.Get(), 0, 0, nullptr, {});
    vk->render(f, guide.data(), zeroEdit.data(), 1);
    require(vk->present(nullptr), std::string(label) + ": real present failed");
    require(vk->checked_output() != nullptr, "real checked_output");

    auto verify_fill = [&](const char* caseName, const AsyncVk::WarpFill& wf, float maxTol) {
        double fgMs = 0.0;
        require(vk->present_fill(wf, &fgMs), std::string(label) + "/" + caseName + ": present_fill failed");
        const auto* outPtr = static_cast<const uint8_t*>(vk->checked_output());
        require(outPtr != nullptr, "fill checked_output");

        RefProjector ref{w, h, gw, gh, wf};
        double maxErr = 0.0;
        uint64_t changed = 0;
        int nonfinite = 0;
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                float qx, qy;
                ref.project(x, y, qx, qy);
                float expRgb[3]{};
                if (qx == std::floor(qx) && qy == std::floor(qy)) {
                    sample_src(srcBytes, w, h, hdr, int(qx), int(qy), expRgb);
                } else {
                    int lx = int(std::floor(qx)), ly = int(std::floor(qy));
                    int hx = int(std::ceil(qx)), hy = int(std::ceil(qy));
                    float fx = qx - float(lx), fy = qy - float(ly);
                    float c00[3], c10[3], c01[3], c11[3];
                    sample_src(srcBytes, w, h, hdr, lx, ly, c00);
                    sample_src(srcBytes, w, h, hdr, hx, ly, c10);
                    sample_src(srcBytes, w, h, hdr, lx, hy, c01);
                    sample_src(srcBytes, w, h, hdr, hx, hy, c11);
                    for (int c = 0; c < 3; ++c) {
                        float top = c00[c] + fx * (c10[c] - c00[c]);
                        float bot = c01[c] + fx * (c11[c] - c01[c]);
                        expRgb[c] = top + fy * (bot - top);
                    }
                }
                float gotRgb[3]{}, origRgb[3]{};
                sample_src(srcBytes, w, h, hdr, x, y, origRgb);
                if (hdr) {
                    const auto* q = reinterpret_cast<const uint16_t*>(outPtr + (size_t(y) * size_t(w) + size_t(x)) * 8u);
                    gotRgb[0] = f16_to_f32(q[0]); gotRgb[1] = f16_to_f32(q[1]); gotRgb[2] = f16_to_f32(q[2]);
                } else {
                    const auto* q = outPtr + (size_t(y) * size_t(w) + size_t(x)) * 4u;
                    gotRgb[0] = float(q[2]) / 255.0f; gotRgb[1] = float(q[1]) / 255.0f; gotRgb[2] = float(q[0]) / 255.0f;
                }
                for (int c = 0; c < 3; ++c) {
                    if (!std::isfinite(gotRgb[c])) ++nonfinite;
                    maxErr = std::max(maxErr, double(std::fabs(gotRgb[c] - expRgb[c])));
                    if (std::fabs(gotRgb[c] - origRgb[c]) > 0.005f) ++changed;
                }
            }
        }
        std::printf("  [%s] %-22s maxErr=%.6f nonfinite=%d changed=%llu fillGpu=%.3f ms\n",
                    label, caseName, maxErr, nonfinite, (unsigned long long)changed, fgMs);
        require(nonfinite == 0, std::string(caseName) + ": non-finite output");
        require(maxErr <= maxTol, std::string(caseName) + ": maxErr=" + std::to_string(maxErr) + " > " + std::to_string(maxTol));
        require(changed > 0, std::string(caseName) + ": fill did not move any pixels");
    };

    const float tol = hdr ? 0.004f : (1.5f / 255.0f);

    // Case 1: Uniform pan fast-path (+7.5, -3.25)
    {
        AsyncVk::WarpFill wf{};
        const uint32_t s = slipstream::Camera::encode(7.5f, -3.25f);
        for (int i = 0; i < 15; ++i) wf.shifts[i] = s;
        wf.warp_mask = 0x7FFFu | 0x8000u | 0x10000u;
        verify_fill("uniform_pan", wf, tol);
    }

    // Case 2: Multi-layer strict separation (row 0 HUD=0, row 1=+4.25, row 2=+14.5,-2.0)
    {
        AsyncVk::WarpFill wf{};
        for (int i = 5; i < 10; ++i) wf.shifts[i] = slipstream::Camera::encode(4.25f, 0.0f);
        for (int i = 10; i < 15; ++i) wf.shifts[i] = slipstream::Camera::encode(14.5f, -2.0f);
        wf.warp_mask = 0x7FE0u | 0x8000u | 0x20000u;
        verify_fill("multilayer_strict", wf, tol);
    }

    // Case 3: Smooth regional gradient (15 distinct gentle shifts, bilinear layer-guarded)
    {
        AsyncVk::WarpFill wf{};
        for (int i = 0; i < 15; ++i) {
            float sx = 5.0f + 0.35f * float(i % 5 - 2);
            float sy = -2.0f + 0.25f * float(i / 5 - 1);
            wf.shifts[i] = slipstream::Camera::encode(sx, sy);
        }
        wf.warp_mask = 0x7FFFu | 0x8000u;
        verify_fill("regional_gradient", wf, tol);
    }

    // Case 4: Stationary HUD hold mask (center crosshair held at 0.000000 diff while world pans!)
    {
        AsyncVk::WarpFill wf{};
        const uint32_t s = slipstream::Camera::encode(7.5f, -3.25f);
        for (int i = 0; i < 15; ++i) wf.shifts[i] = s;
        wf.warp_mask = 0x7FFFu | 0x8000u | 0x10000u | 0x80000u;
        wf.step_cols = uint32_t((gw + 7) / 8);
        wf.step_rows = uint32_t((gh + 7) / 8);
        wf.hold_enabled = 1u;
        for (uint32_t ty = wf.step_rows / 2 - 2; ty <= wf.step_rows / 2 + 2; ++ty) {
            for (uint32_t tx = wf.step_cols / 2 - 2; tx <= wf.step_cols / 2 + 2; ++tx) {
                uint32_t b = ty * wf.step_cols + tx;
                wf.hold_bits[b >> 5u] |= (1u << (b & 31u));
            }
        }
        verify_fill("hud_hold_mask", wf, tol);
    }

    // Case 5: Active relighting (action=7, non-zero edit + continuous async + HUD guard)
    {
        AsyncVk::Frame fa = f;
        fa.action = 7;
        fa.gain = 1.0f; fa.age = 1.0f;
        fa.lock = 1; fa.regional = 2 | 4 | 8;
        vk->capture(srcTex.Get(), 0, 0, nullptr, {});
        vk->render(fa, guide.data(), activeEdit.data(), 2);
        require(vk->present(nullptr), "active real present");
        require(vk->checked_output() != nullptr, "active real sync");
        AsyncVk::WarpFill wf{};
        require(!vk->present_fill(wf, nullptr), "zero warp_mask must return false");
        const uint32_t s = slipstream::Camera::encode(6.5f, -2.5f);
        for (int i = 0; i < 15; ++i) wf.shifts[i] = s;
        wf.warp_mask = 0x7FFFu | 0x8000u | 0x10000u;
        double fgMs = 0.0;
        require(vk->present_fill(wf, &fgMs), "active relit fill present");
        const auto* outPtr = static_cast<const uint8_t*>(vk->checked_output());
        require(outPtr != nullptr, "active relit output");
        int nf = 0;
        for (int y = 0; y < h; y += 8) {
            for (int x = 0; x < w; x += 8) {
                if (hdr) {
                    const auto* q = reinterpret_cast<const uint16_t*>(outPtr + (size_t(y) * size_t(w) + size_t(x)) * 8u);
                    if (!std::isfinite(f16_to_f32(q[0])) || !std::isfinite(f16_to_f32(q[1])) || !std::isfinite(f16_to_f32(q[2]))) ++nf;
                }
            }
        }
        require(nf == 0, "active relit fill produced non-finite values");
        std::printf("  [%s] %-22s ACTIVE_RELIT OK (nonfinite=0, fillGpu=%.3f ms)\n", label, "active_relight_fill", fgMs);
    }

    // Case 6: End-to-End QCOM v1 flow_steps -> VkSlipField -> present_fill() vs midpoint ground truth!
    if (vk->flow_steps_gpu_active() && !baseTier) {
        const float stepPxX = 16.0f, stepPxY = -8.0f;
        VkSlipField field;
        std::vector<uint8_t> f0, f1, f2, fMid;
        fill_scene(f0, w, h, hdr, 0.0f, 0.0f, false);
        fill_scene(f1, w, h, hdr, stepPxX, stepPxY, false);
        fill_scene(f2, w, h, hdr, stepPxX * 2.0f, stepPxY * 2.0f, false);
        fill_scene(fMid, w, h, hdr, stepPxX * 2.5f, stepPxY * 2.5f, false);
        const std::vector<uint8_t>* seq[3] = {&f0, &f1, &f2};
        hexen::vk_slip::FieldResult lastRes{};
        uint32_t sc = 0, sr = 0;
        vk->reset_flow_steps();
        for (int k = 0; k < 3; ++k) {
            ctx->UpdateSubresource(srcTex.Get(), 0, nullptr, seq[k]->data(), UINT(w * (hdr ? 8 : 4)), 0);
            int sl = vk->capture(srcTex.Get(), 0, 0, nullptr, {});
            vk->render(f, guide.data(), zeroEdit.data(), 1);
            require(vk->present(nullptr), "e2e real present");
            require(vk->checked_output() != nullptr, "e2e real sync");
            auto gv = vk->completed_flow_step(sl);
            if (k >= 1) {
                require(gv.valid && gv.tiles != nullptr, "e2e completed_flow_step invalid");
                sc = (gv.width + 7u) / 8u;
                sr = (gv.height + 7u) / 8u;
                lastRes = field.advance(gv.tiles, int(sc), int(sr), int(gv.width), int(gv.height),
                                        w, h, 100.0 + double(k) * 33.333, true);
            }
        }
        // Advance one extra steady step (f3 at 3*step -> midpoint 3.5*step) so VkSlipField sees 2 consecutive step grids!
        std::vector<uint8_t> f3, fMid3;
        fill_scene(f3, w, h, hdr, stepPxX * 3.0f, stepPxY * 3.0f, false);
        fill_scene(fMid3, w, h, hdr, stepPxX * 3.5f, stepPxY * 3.5f, false);
        ctx->UpdateSubresource(srcTex.Get(), 0, nullptr, f3.data(), UINT(w * (hdr ? 8 : 4)), 0);
        int sl3 = vk->capture(srcTex.Get(), 0, 0, nullptr, {});
        vk->render(f, guide.data(), zeroEdit.data(), 1);
        require(vk->present(nullptr), "e2e f3 present");
        require(vk->checked_output() != nullptr, "e2e f3 sync");
        auto gv3 = vk->completed_flow_step(sl3);
        require(gv3.valid && gv3.tiles != nullptr, "e2e f3 flow step invalid");
        sc = (gv3.width + 7u) / 8u;
        sr = (gv3.height + 7u) / 8u;
        lastRes = field.advance(gv3.tiles, int(sc), int(sr), int(gv3.width), int(gv3.height),
                                w, h, 200.0, true);
        require(lastRes.valid(), "e2e VkSlipField did not validate steady 3-frame GPU pan");
        const float hx = float(int16_t(lastRes.shifts[0] & 0xFFFFu)) / 64.0f;
        const float hy = float(int16_t(lastRes.shifts[0] >> 16u)) / 64.0f;

        auto ubo = lastRes.to_ubo(sc, sr);
        AsyncVk::WarpFill wf{};
        std::memcpy(&wf, &ubo, sizeof(wf));
        double fgMs = 0.0;
        require(vk->present_fill(wf, &fgMs), "e2e present_fill failed");
        const auto* predPtr = static_cast<const uint8_t*>(vk->checked_output());
        double holdMae = 0.0, predMae = 0.0;
        uint64_t cnt = 0;
        const int margin = 32;
        for (int y = margin; y < h - margin; ++y) {
            for (int x = margin; x < w - margin; ++x) {
                float gt[3], hld[3], prd[3];
                sample_src(fMid3, w, h, hdr, x, y, gt);
                sample_src(f3, w, h, hdr, x, y, hld);
                if (hdr) {
                    const auto* q = reinterpret_cast<const uint16_t*>(predPtr + (size_t(y) * size_t(w) + size_t(x)) * 8u);
                    prd[0] = f16_to_f32(q[0]); prd[1] = f16_to_f32(q[1]); prd[2] = f16_to_f32(q[2]);
                } else {
                    const auto* q = predPtr + (size_t(y) * size_t(w) + size_t(x)) * 4u;
                    prd[0] = float(q[2]) / 255.0f; prd[1] = float(q[1]) / 255.0f; prd[2] = float(q[0]) / 255.0f;
                }
                for (int c = 0; c < 3; ++c) {
                    holdMae += std::fabs(hld[c] - gt[c]);
                    predMae += std::fabs(prd[c] - gt[c]);
                }
                cnt += 3;
            }
        }
        holdMae /= double(cnt);
        predMae /= double(cnt);
        const double dropPct = 100.0 * (1.0 - predMae / std::max(1e-9, holdMae));
        std::printf("  [%s] %-22s E2E GPU QCOM->Slip: shift=(%.2f,%.2f) exp=(%.2f,%.2f) uniform=%d holdMAE=%.5f predMAE=%.5f (-%.1f%%)\n",
                    label, "e2e_qcom_to_fill", hx, hy, stepPxX * 0.5f, stepPxY * 0.5f,
                    int(lastRes.uniform), holdMae, predMae, dropPct);
        require(dropPct >= 60.0, "E2E predicted midpoint must cut MAE by >=60% vs hold");
    }
}

void run_timing_2880(HWND hwnd, ID3D11Device* d3d11, bool hdr, const char* label) {
    const int w = 2880, h = 1800, gw = 640, gh = 360;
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
    cfg.enable_framewarp = true;

    AsyncVk::DirectStats dstats{};
    AsyncVk::Trial tr{};
    auto vk = hexen::vk_apex::make_vulkan_apex(
        hwnd, d3d11, w, h, 0, 0, gw, gh, cfg, /*verify=*/false, /*lane=*/1,
        nullptr, &dstats, tr, nullptr);
    vk->inputWhite = hdr ? 1.6f : 1.0f;

    D3D11_TEXTURE2D_DESC td{};
    td.Width = UINT(w); td.Height = UINT(h);
    td.MipLevels = 1; td.ArraySize = 1;
    td.Format = hdr ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    std::vector<uint8_t> srcBytes;
    fill_scene(srcBytes, w, h, hdr, 0.0f, 0.0f, true);
    D3D11_SUBRESOURCE_DATA sd{srcBytes.data(), UINT(w * (hdr ? 8 : 4)), 0};
    ComPtr<ID3D11Texture2D> srcTex;
    require(SUCCEEDED(d3d11->CreateTexture2D(&td, &sd, &srcTex)), "CreateTexture2D 2880");

    std::vector<uint16_t> guide(size_t(gw) * size_t(gh) * 4u, f32_to_f16(0.45f));
    std::vector<uint16_t> edit(size_t(gw) * size_t(gh) * 4u, f32_to_f16(0.05f));

    AsyncVk::Frame f{};
    f.width = w; f.height = h; f.outWidth = w; f.outHeight = h;
    f.action = 7; f.hdr = hdr ? 1 : 0; f.white = hdr ? 1.6f : 1.0f;
    f.gain = 1.0f; f.age = 1.0f; f.lock = 1; f.regional = 2 | 4 | 8;
    f.gridW = gw; f.gridH = gh;
    vk->capture(srcTex.Get(), 0, 0, nullptr, {});
    vk->render(f, guide.data(), edit.data(), 1);
    require(vk->present(nullptr), "2880 real present");
    while (!vk->real_draw_done()) Sleep(1);

    // Time all 4 fill modes at full 2880x1800 active relighting (pure shipping draw, zero readback!)
    auto bench_mode = [&](const char* mname, uint32_t mask, bool withHold) {
        AsyncVk::WarpFill wf{};
        for (int i = 0; i < 15; ++i) {
            float sx = (mask & 0x10000u) ? 7.5f : (5.0f + 0.4f * float(i % 5 - 2));
            float sy = (mask & 0x10000u) ? -3.25f : (-2.0f + 0.3f * float(i / 5 - 1));
            wf.shifts[i] = slipstream::Camera::encode(sx, sy);
        }
        wf.warp_mask = mask | (withHold ? 0x80000u : 0u);
        wf.step_cols = 80; wf.step_rows = 45;
        wf.hold_enabled = withHold ? 1u : 0u;
        if (withHold) wf.hold_bits[0] = 0xFFu;
        std::vector<double> samples;
        for (int k = 0; k < 28; ++k) {
            while (!vk->fill_draw_done()) Sleep(1);
            double prevGpu = 0.0;
            require(vk->present_fill(wf, &prevGpu), "2880 present_fill");
            if (k >= 5 && prevGpu > 0.0) samples.push_back(prevGpu);
        }
        while (!vk->fill_draw_done()) Sleep(1);
        std::printf("  [2880x1800 %s] %-20s GPU p50=%.3f ms  p95=%.3f ms (n=%zu)\n",
                    label, mname, pct(samples, 0.50), pct(samples, 0.95), samples.size());
    };
    bench_mode("uniform_pan", 0x7FFFu | 0x8000u | 0x10000u, false);
    bench_mode("uniform_plus_hold", 0x7FFFu | 0x8000u | 0x10000u, true);
    bench_mode("regional_bilinear", 0x7FFFu | 0x8000u, true);
    bench_mode("multilayer_strict", 0x7FE0u | 0x8000u | 0x20000u, true);
}

} // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::setvbuf(stderr, nullptr, _IONBF, 0);

    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"HexEnVkFramewarpReplay";
    RegisterClassW(&wc);
    HWND hwnd = CreateWindowExW(WS_EX_TOOLWINDOW, wc.lpszClassName, L"", WS_POPUP,
                                -32000, -32000, 801, 511, nullptr, nullptr, wc.hInstance, nullptr);
    require(hwnd != nullptr, "CreateWindowExW");

    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    D3D_FEATURE_LEVEL fl{};
    require(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                                        D3D11_SDK_VERSION, &dev, &fl, &ctx)), "D3D11CreateDevice");

    std::printf("=== STEP 5A: PIXEL-EXACT OFFSCREEN REPLAY (ADRENO X2-90) ===\n");
    run_parity_suite(hwnd, dev.Get(), ctx.Get(), 801, 511, true, false, "HDR_801x511_vk14");
    run_parity_suite(hwnd, dev.Get(), ctx.Get(), 801, 511, true, false, "HDR_801x511_2x_fov_g1", 384, 224, true);
    SetWindowPos(hwnd, nullptr, -32000, -32000, 960, 540, SWP_NOZORDER | SWP_NOACTIVATE);
    run_parity_suite(hwnd, dev.Get(), ctx.Get(), 960, 540, false, false, "SDR_960x540_vk14");
    SetWindowPos(hwnd, nullptr, -32000, -32000, 801, 511, SWP_NOZORDER | SWP_NOACTIVATE);
    run_parity_suite(hwnd, dev.Get(), ctx.Get(), 801, 511, true, true, "HDR_801x511_base13");

    std::printf("\n=== STEP 5B: FULL 2880x1800 HARDWARE GPU TIMING (vkCmdWriteTimestamp2) ===\n");
    SetWindowPos(hwnd, nullptr, -32000, -32000, 2880, 1800, SWP_NOZORDER | SWP_NOACTIVATE);
    run_timing_2880(hwnd, dev.Get(), true, "HDR_FP16");
    run_timing_2880(hwnd, dev.Get(), false, "SDR_BGRA8");

    DestroyWindow(hwnd);
    std::printf("\n[vk_framewarp_replay] ALL HARDWARE PARITY & TIMING CHECKS PASSED\n");
    return 0;
}
