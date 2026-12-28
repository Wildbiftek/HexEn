#pragma once

#include <windows.h>
#include <shellapi.h>
#include <wincodec.h>
#include <wrl/client.h>
#include "overlay_post_view.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <functional>
#include <utility>
#include <string>
#include <vector>

namespace unified_panel {

// Lock-free seqlock environment + live 32x18 screen mini-map sampled from the live game/desktop
// frame (~6 us, zero GPU readback). Drives real-time crystal refraction & Fresnel reflection on
// the carved ruby X emblem, plus dynamic surrounding-screen speculars on the Loupe.
class ScreenSpecularEnv {
public:
    static constexpr int kMapW = 32;
    static constexpr int kMapH = 18;
    static constexpr int kUnderN = 32;

    struct Snapshot {
        float top_r = 0.34f, top_g = 0.81f, top_b = 1.00f;    // default studio cyan sky
        float bot_r = 1.00f, bot_g = 0.50f, bot_b = 0.21f;    // default studio warm ember
        float left_r = 0.44f, left_g = 0.78f, left_b = 0.96f;
        float right_r = 0.96f, right_g = 0.54f, right_b = 0.26f;
        float peak_r = 1.00f, peak_g = 0.95f, peak_b = 0.88f;
        float peak_x = 0.42f, peak_y = -0.52f;                // normalized [-1..1] brightest light direction
        float peak_strength = 0.48f;                          // 0..1 dynamic specular intensity
        bool live = false;
        bool under_live = false;
        uint32_t generation = 0;
        std::array<uint8_t, size_t(kMapW) * size_t(kMapH) * 3u> env_map{};
        std::array<uint8_t, size_t(kUnderN) * size_t(kUnderN) * 3u> under_patch{};

        void sample_under(float u, float v, float& out_r, float& out_g, float& out_b) const {
            if (!under_live) { sample_map(u, v, out_r, out_g, out_b); return; }
            const float fx = std::clamp(u, 0.0f, 1.0f) * float(kUnderN - 1);
            const float fy = std::clamp(v, 0.0f, 1.0f) * float(kUnderN - 1);
            const int x0 = std::clamp(int(fx), 0, kUnderN - 1), y0 = std::clamp(int(fy), 0, kUnderN - 1);
            const int x1 = std::min(kUnderN - 1, x0 + 1), y1 = std::min(kUnderN - 1, y0 + 1);
            const float wx = fx - float(x0), wy = fy - float(y0);
            const float w00 = (1.f - wx) * (1.f - wy), w10 = wx * (1.f - wy);
            const float w01 = (1.f - wx) * wy, w11 = wx * wy;
            const uint8_t* p00 = under_patch.data() + (size_t(y0) * kUnderN + size_t(x0)) * 3u;
            const uint8_t* p10 = under_patch.data() + (size_t(y0) * kUnderN + size_t(x1)) * 3u;
            const uint8_t* p01 = under_patch.data() + (size_t(y1) * kUnderN + size_t(x0)) * 3u;
            const uint8_t* p11 = under_patch.data() + (size_t(y1) * kUnderN + size_t(x1)) * 3u;
            constexpr float inv255 = 1.0f / 255.0f;
            out_r = (p00[0] * w00 + p10[0] * w10 + p01[0] * w01 + p11[0] * w11) * inv255;
            out_g = (p00[1] * w00 + p10[1] * w10 + p01[1] * w01 + p11[1] * w11) * inv255;
            out_b = (p00[2] * w00 + p10[2] * w10 + p01[2] * w01 + p11[2] * w11) * inv255;
        }

        // Fast bilinear lookup into the live 32x18 screen mini-map (or moody gothic studio dome when idle).
        void sample_map(float u, float v, float& out_r, float& out_g, float& out_b) const {
            u = std::clamp(u, 0.0f, 1.0f);
            v = std::clamp(v, 0.0f, 1.0f);
            if (!live) {
                // Dark gothic sanctuary studio lighting (overhead pale steel skylight + diagonal warm ember torch).
                const float sky = std::clamp(1.0f - v * 1.15f, 0.0f, 1.0f);
                const float key = std::exp(-((u - 0.72f) * (u - 0.72f) * 9.0f + (v - 0.22f) * (v - 0.22f) * 9.0f));
                const float rim = std::exp(-((u - 0.18f) * (u - 0.18f) * 11.0f + (v - 0.76f) * (v - 0.76f) * 11.0f));
                out_r = std::clamp(0.14f + 0.26f * sky + 0.95f * key + 0.70f * rim, 0.0f, 1.0f);
                out_g = std::clamp(0.18f + 0.42f * sky + 0.76f * key + 0.26f * rim, 0.0f, 1.0f);
                out_b = std::clamp(0.26f + 0.58f * sky + 0.48f * key + 0.14f * rim, 0.0f, 1.0f);
                return;
            }
            const float fx = u * float(kMapW - 1);
            const float fy = v * float(kMapH - 1);
            const int x0 = std::clamp(int(fx), 0, kMapW - 1);
            const int y0 = std::clamp(int(fy), 0, kMapH - 1);
            const int x1 = std::min(kMapW - 1, x0 + 1);
            const int y1 = std::min(kMapH - 1, y0 + 1);
            const float wx = fx - float(x0), wy = fy - float(y0);
            const float w00 = (1.f - wx) * (1.f - wy), w10 = wx * (1.f - wy);
            const float w01 = (1.f - wx) * wy, w11 = wx * wy;
            const uint8_t* p00 = env_map.data() + (size_t(y0) * kMapW + size_t(x0)) * 3u;
            const uint8_t* p10 = env_map.data() + (size_t(y0) * kMapW + size_t(x1)) * 3u;
            const uint8_t* p01 = env_map.data() + (size_t(y1) * kMapW + size_t(x0)) * 3u;
            const uint8_t* p11 = env_map.data() + (size_t(y1) * kMapW + size_t(x1)) * 3u;
            constexpr float inv255 = 1.0f / 255.0f;
            out_r = (p00[0] * w00 + p10[0] * w10 + p01[0] * w01 + p11[0] * w11) * inv255;
            out_g = (p00[1] * w00 + p10[1] * w10 + p01[1] * w01 + p11[1] * w11) * inv255;
            out_b = (p00[2] * w00 + p10[2] * w10 + p01[2] * w01 + p11[2] * w11) * inv255;
        }
    };

    void set_under_target(float u, float v, float du, float dv) {
        under_u_.store(std::clamp(u, 0.0f, 1.0f), std::memory_order_relaxed);
        under_v_.store(std::clamp(v, 0.0f, 1.0f), std::memory_order_relaxed);
        under_du_.store(std::clamp(du, 0.04f, 0.40f), std::memory_order_relaxed);
        under_dv_.store(std::clamp(dv, 0.06f, 0.45f), std::memory_order_relaxed);
    }

    Snapshot read() const {
        Snapshot out{};
        for (int tries = 0; tries < 4; ++tries) {
            const uint32_t s0 = seq_.load(std::memory_order_acquire);
            if (s0 & 1u) continue;
            out = data_;
            std::atomic_thread_fence(std::memory_order_acquire);
            if (seq_.load(std::memory_order_relaxed) == s0) return out;
        }
        return Snapshot{};
    }

    // Sample 32x18 live environment map + directional peaks from an FP32 RGB proxy grid (~5 us, zero GPU work).
    void update_from_proxy_rgb3(const float* rgb, int w, int h) {
        if (!rgb || w < 8 || h < 4) return;
        float tr = 0, tg = 0, tb = 0, br = 0, bg = 0, bb = 0;
        float lr = 0, lg = 0, lb = 0, rr = 0, rg = 0, rb = 0;
        float best_l = -1.f, pr = 1.f, pg = 1.f, pb = 1.f, px = 0.3f, py = -0.5f;
        int tc = 0, bc = 0, lc = 0, rc = 0;
        const float map_a = smooth_.live ? 0.28f : 1.0f;
        for (int gy = 0; gy < kMapH; ++gy) {
            const int y = ((gy * 2 + 1) * h) / (2 * kMapH);
            const float ny = (float(gy) + 0.5f) * (2.0f / float(kMapH)) - 1.0f;
            for (int gx = 0; gx < kMapW; ++gx) {
                const int x = ((gx * 2 + 1) * w) / (2 * kMapW);
                const float nx = (float(gx) + 0.5f) * (2.0f / float(kMapW)) - 1.0f;
                const float* p = rgb + (size_t(y) * size_t(w) + size_t(x)) * 3u;
                const float r = std::clamp(p[0], 0.0f, 1.5f);
                const float g = std::clamp(p[1], 0.0f, 1.5f);
                const float b = std::clamp(p[2], 0.0f, 1.5f);
                const size_t mi = (size_t(gy) * kMapW + size_t(gx)) * 3u;
                map_ema_[mi + 0] += (std::clamp(r, 0.0f, 1.0f) - map_ema_[mi + 0]) * map_a;
                map_ema_[mi + 1] += (std::clamp(g, 0.0f, 1.0f) - map_ema_[mi + 1]) * map_a;
                map_ema_[mi + 2] += (std::clamp(b, 0.0f, 1.0f) - map_ema_[mi + 2]) * map_a;
                smooth_.env_map[mi + 0] = uint8_t(map_ema_[mi + 0] * 255.0f + 0.5f);
                smooth_.env_map[mi + 1] = uint8_t(map_ema_[mi + 1] * 255.0f + 0.5f);
                smooth_.env_map[mi + 2] = uint8_t(map_ema_[mi + 2] * 255.0f + 0.5f);

                if (gy < kMapH / 2) { tr += r; tg += g; tb += b; ++tc; }
                else                { br += r; bg += g; bb += b; ++bc; }
                if (gx < kMapW / 2) { lr += r; lg += g; lb += b; ++lc; }
                else                { rr += r; rg += g; rb += b; ++rc; }
                const float lum = 0.2126f * r + 0.7152f * g + 0.0722f * b;
                if (lum > best_l) { best_l = lum; pr = r; pg = g; pb = b; px = nx; py = ny; }
            }
        }
        // Crisp 32x32 local crop directly beneath the X emblem (~2 us, zero GPU readback!)
        {
            const float cu = under_u_.load(std::memory_order_relaxed);
            const float cv = under_v_.load(std::memory_order_relaxed);
            const float hu = std::max(0.06f, under_du_.load(std::memory_order_relaxed) * 0.90f);
            const float hv = std::max(0.08f, under_dv_.load(std::memory_order_relaxed) * 0.90f);
            for (int uy = 0; uy < kUnderN; ++uy) {
                const float v = std::clamp(cv + ((float(uy) + 0.5f) / float(kUnderN) * 2.0f - 1.0f) * hv, 0.0f, 1.0f);
                const int y = std::clamp(int(v * float(h - 1)), 0, h - 1);
                for (int ux = 0; ux < kUnderN; ++ux) {
                    const float u = std::clamp(cu + ((float(ux) + 0.5f) / float(kUnderN) * 2.0f - 1.0f) * hu, 0.0f, 1.0f);
                    const int x = std::clamp(int(u * float(w - 1)), 0, w - 1);
                    const float* p = rgb + (size_t(y) * size_t(w) + size_t(x)) * 3u;
                    const size_t ui = (size_t(uy) * kUnderN + size_t(ux)) * 3u;
                    smooth_.under_patch[ui + 0] = uint8_t(std::clamp(p[0], 0.0f, 1.0f) * 255.0f + 0.5f);
                    smooth_.under_patch[ui + 1] = uint8_t(std::clamp(p[1], 0.0f, 1.0f) * 255.0f + 0.5f);
                    smooth_.under_patch[ui + 2] = uint8_t(std::clamp(p[2], 0.0f, 1.0f) * 255.0f + 0.5f);
                }
            }
            smooth_.under_live = true;
        }
        commit_sample(tr / std::max(1, tc), tg / std::max(1, tc), tb / std::max(1, tc),
                      br / std::max(1, bc), bg / std::max(1, bc), bb / std::max(1, bc),
                      lr / std::max(1, lc), lg / std::max(1, lc), lb / std::max(1, lc),
                      rr / std::max(1, rc), rg / std::max(1, rc), rb / std::max(1, rc),
                      pr, pg, pb, px, py, best_l);
    }

    // Sample 32x18 live environment map + directional peaks from an 8-bit BGRA frame (CPU/DX11/Lens path).
    void update_from_bgra(const uint8_t* bgra, int pitch_bytes, int w, int h) {
        if (!bgra || w < 8 || h < 4 || pitch_bytes < w * 4) return;
        float tr = 0, tg = 0, tb = 0, br = 0, bg = 0, bb = 0;
        float lr = 0, lg = 0, lb = 0, rr = 0, rg = 0, rb = 0;
        float best_l = -1.f, pr = 1.f, pg = 1.f, pb = 1.f, px = 0.3f, py = -0.5f;
        int tc = 0, bc = 0, lc = 0, rc = 0;
        constexpr float inv255 = 1.0f / 255.0f;
        const float map_a = smooth_.live ? 0.28f : 1.0f;
        for (int gy = 0; gy < kMapH; ++gy) {
            const int y = ((gy * 2 + 1) * h) / (2 * kMapH);
            const float ny = (float(gy) + 0.5f) * (2.0f / float(kMapH)) - 1.0f;
            const uint8_t* row = bgra + size_t(y) * size_t(pitch_bytes);
            for (int gx = 0; gx < kMapW; ++gx) {
                const int x = ((gx * 2 + 1) * w) / (2 * kMapW);
                const float nx = (float(gx) + 0.5f) * (2.0f / float(kMapW)) - 1.0f;
                const uint8_t* p = row + size_t(x) * 4u;
                const float b = float(p[0]) * inv255;
                const float g = float(p[1]) * inv255;
                const float r = float(p[2]) * inv255;
                const size_t mi = (size_t(gy) * kMapW + size_t(gx)) * 3u;
                map_ema_[mi + 0] += (r - map_ema_[mi + 0]) * map_a;
                map_ema_[mi + 1] += (g - map_ema_[mi + 1]) * map_a;
                map_ema_[mi + 2] += (b - map_ema_[mi + 2]) * map_a;
                smooth_.env_map[mi + 0] = uint8_t(map_ema_[mi + 0] * 255.0f + 0.5f);
                smooth_.env_map[mi + 1] = uint8_t(map_ema_[mi + 1] * 255.0f + 0.5f);
                smooth_.env_map[mi + 2] = uint8_t(map_ema_[mi + 2] * 255.0f + 0.5f);

                if (gy < kMapH / 2) { tr += r; tg += g; tb += b; ++tc; }
                else                { br += r; bg += g; bb += b; ++bc; }
                if (gx < kMapW / 2) { lr += r; lg += g; lb += b; ++lc; }
                else                { rr += r; rg += g; rb += b; ++rc; }
                const float lum = 0.2126f * r + 0.7152f * g + 0.0722f * b;
                if (lum > best_l) { best_l = lum; pr = r; pg = g; pb = b; px = nx; py = ny; }
            }
        }
        {
            const float cu = under_u_.load(std::memory_order_relaxed);
            const float cv = under_v_.load(std::memory_order_relaxed);
            const float hu = std::max(0.06f, under_du_.load(std::memory_order_relaxed) * 0.90f);
            const float hv = std::max(0.08f, under_dv_.load(std::memory_order_relaxed) * 0.90f);
            for (int uy = 0; uy < kUnderN; ++uy) {
                const float v = std::clamp(cv + ((float(uy) + 0.5f) / float(kUnderN) * 2.0f - 1.0f) * hv, 0.0f, 1.0f);
                const int y = std::clamp(int(v * float(h - 1)), 0, h - 1);
                const uint8_t* row = bgra + size_t(y) * size_t(pitch_bytes);
                for (int ux = 0; ux < kUnderN; ++ux) {
                    const float u = std::clamp(cu + ((float(ux) + 0.5f) / float(kUnderN) * 2.0f - 1.0f) * hu, 0.0f, 1.0f);
                    const int x = std::clamp(int(u * float(w - 1)), 0, w - 1);
                    const uint8_t* p = row + size_t(x) * 4u;
                    const size_t ui = (size_t(uy) * kUnderN + size_t(ux)) * 3u;
                    smooth_.under_patch[ui + 0] = p[2];
                    smooth_.under_patch[ui + 1] = p[1];
                    smooth_.under_patch[ui + 2] = p[0];
                }
            }
            smooth_.under_live = true;
        }
        commit_sample(tr / std::max(1, tc), tg / std::max(1, tc), tb / std::max(1, tc),
                      br / std::max(1, bc), bg / std::max(1, bc), bb / std::max(1, bc),
                      lr / std::max(1, lc), lg / std::max(1, lc), lb / std::max(1, lc),
                      rr / std::max(1, rc), rg / std::max(1, rc), rb / std::max(1, rc),
                      pr, pg, pb, px, py, best_l);
    }

    static inline void boost_specular_tint(float& r, float& g, float& b) {
        const float mx = std::max({r, g, b, 0.001f});
        const float avg = (r + g + b) * (1.0f / 3.0f);
        // Gently boost chromaticity & lift dark rooms so speculars stay crisp and lively.
        r = std::clamp(avg + (r - avg) * 1.45f, 0.0f, 1.0f);
        g = std::clamp(avg + (g - avg) * 1.45f, 0.0f, 1.0f);
        b = std::clamp(avg + (b - avg) * 1.45f, 0.0f, 1.0f);
        const float lift = std::clamp(0.45f / std::max(mx, 0.22f), 0.85f, 2.1f);
        r = std::clamp(r * lift, 0.08f, 1.0f);
        g = std::clamp(g * lift, 0.08f, 1.0f);
        b = std::clamp(b * lift, 0.08f, 1.0f);
    }

private:
    void commit_sample(float tr, float tg, float tb, float br, float bg, float bb,
                       float lr, float lg, float lb, float rr, float rg, float rb,
                       float pr, float pg, float pb, float px, float py, float best_l) {
        boost_specular_tint(tr, tg, tb);
        boost_specular_tint(br, bg, bb);
        boost_specular_tint(lr, lg, lb);
        boost_specular_tint(rr, rg, rb);
        boost_specular_tint(pr, pg, pb);
        const float pstr = std::clamp(best_l * 1.05f, 0.18f, 1.0f);
        const float a = smooth_.live ? 0.16f : 1.0f;
        auto ema = [&](float& dst, float v) { dst += (v - dst) * a; };
        ema(smooth_.top_r, tr); ema(smooth_.top_g, tg); ema(smooth_.top_b, tb);
        ema(smooth_.bot_r, br); ema(smooth_.bot_g, bg); ema(smooth_.bot_b, bb);
        ema(smooth_.left_r, lr); ema(smooth_.left_g, lg); ema(smooth_.left_b, lb);
        ema(smooth_.right_r, rr); ema(smooth_.right_g, rg); ema(smooth_.right_b, rb);
        ema(smooth_.peak_r, pr); ema(smooth_.peak_g, pg); ema(smooth_.peak_b, pb);
        ema(smooth_.peak_x, px); ema(smooth_.peak_y, py);
        ema(smooth_.peak_strength, pstr);
        smooth_.live = true;
        ++smooth_.generation;

        const uint32_t s = seq_.load(std::memory_order_relaxed);
        seq_.store(s + 1u, std::memory_order_release);
        data_ = smooth_;
        seq_.store(s + 2u, std::memory_order_release);
    }

    std::atomic<uint32_t> seq_{0};
    std::atomic<float> under_u_{0.14f}, under_v_{0.14f}, under_du_{0.08f}, under_dv_{0.10f};
    Snapshot data_{};
    Snapshot smooth_{};
    std::array<float, size_t(kMapW) * size_t(kMapH) * 3u> map_ema_{};
};

// The glass and flame margins have half-turn symmetry. Align the midpoint
// of the whole aperture with the panel, independent of the sheared facets.
// Sizes change coverage in desktop pixels, never the image scale.
struct LensShape {
    using Hex = overlay_extras::SpeedHex;
    static constexpr int margin = 48, lip = 34;
    static constexpr int radiusFor(int width) { return std::max(1, width / 2 - margin); }
    static SIZE fit(int panel, float scale, int maxWidth, int maxHeight) {
        // Use up to 24 px of decorative padding before shrinking the glass.
        const int scaled_r = int(std::floor(double(panel) * double(scale) * 18.0 + 12.0)) / 25;
        const int r = std::min({scaled_r, maxWidth / 2 - margin,
                                ((maxHeight / 2 - 10) * 36 + 17) / 17});
        if (r < 40) return {};
        return {2 * (r + margin), 2 * std::min(maxHeight / 2, Hex::height(r) + std::clamp(r / 10, lip, 84))};
    }
    static Hex::Span face(int cx, int dy, int r) {
        auto span = Hex::row(cx, dy, r);
        // Full and Compact are both multiples of four. Round the flat facet
        // independently of the two slants to keep the exact requested width.
        if (std::abs(dy) == Hex::height(r)) {
            const int width = 4 * ((r * 25 + 36) / 72);
            if (dy > 0) span.right = span.left + width - 1;
            else span.left = span.right - width + 1;
        }
        return span;
    }
    static constexpr int anchor(int width) { return width / 2; }
    static bool intersects(RECT window, RECT capture) {
        RECT hit{};
        if (!IntersectRect(&hit, &window, &capture)) return false;
        int cx = (window.right - window.left) / 2, cy = (window.bottom - window.top) / 2;
        int r = radiusFor(window.right - window.left);
        if (hit.left <= window.left + cx && hit.right > window.left + cx &&
            hit.top <= window.top + cy && hit.bottom > window.top + cy) return true;
        for (int y = hit.top - window.top; y < hit.bottom - window.top; ++y) {
            const auto span = face(cx, y - cy, r);
            if (span.left <= span.right && window.left + span.left < hit.right &&
                window.left + span.right >= hit.left) return true;
        }
        return false;
    }
};

// The worker hands off the completed surface by swapping buffers. The UI
// samples it in desktop coordinates, even when capture has gone idle.
class LensFeed {
public:
    struct Sample {
        std::shared_ptr<const std::vector<uint8_t>> pixels;
        size_t origin = 0;
        int pitch = 0;
        const uint8_t* row(int x, int y) const {
            return pixels->data() + 4 * (origin + size_t(y - area.top) * pitch + x - area.left);
        }
        RECT area{};
        uint64_t sequence = 0;
        int passes = 0;
        float boost = 0;
        uint32_t at(int x, int y) const {
            if (x < area.left || x >= area.right || y < area.top || y >= area.bottom) return 0;
            uint32_t raw;
            std::memcpy(&raw, row(x, y), 4);
            return raw | 0xff000000;
        }
    };
    static constexpr UINT ready = WM_APP + 524;
    std::atomic<bool> wanted{false}, available{false};
    std::function<void()> changed; // UI thread only

    void request(RECT screen, HWND listener = nullptr) {
        const bool on = !IsRectEmpty(&screen);
        bool reevaluate = true;
        {
            std::lock_guard<std::mutex> guard(mu);
            if (window != listener) pending = false;
            window = listener;
            if (EqualRect(&screen, &viewport) && wanted.load() == on) return;
            if (on && wanted.load() && !IsRectEmpty(&target))
                reevaluate = LensShape::intersects(viewport, target) != LensShape::intersects(screen, target);
            viewport = screen;
            ++sequence;
            wanted.store(on);
            if (!on) {
                available.store(false);
                source = {};
                surface.reset(); spare.reset();
            }
        }
        if (reevaluate && changed) changed();
    }
    bool overlaps(int x, int y, int w, int h) {
        if (!wanted.load()) return false;
        std::lock_guard<std::mutex> guard(mu);
        target = {x, y, x + w, y + h};
        return LensShape::intersects(viewport, target);
    }
    // Crop hint for zero-stutter HDR lens tonemapping: only tonemap the exact dirty rows
    // around the active loupe viewport (+ headroom margin for drag & local specular sampling).
    bool crop_hint(int screen_x, int screen_y, int w, int h, RECT& local_rc, int margin = 96) {
        if (!wanted.load() || w < 1 || h < 1) return false;
        RECT vp{};
        {
            std::lock_guard<std::mutex> guard(mu);
            if (!wanted.load() || IsRectEmpty(&viewport)) return false;
            vp = viewport;
        }
        RECT expanded{vp.left - margin, vp.top - margin, vp.right + margin, vp.bottom + margin};
        RECT cap{screen_x, screen_y, screen_x + w, screen_y + h};
        RECT hit{};
        if (!IntersectRect(&hit, &expanded, &cap)) return false;
        local_rc = {hit.left - screen_x, hit.top - screen_y, hit.right - screen_x, hit.bottom - screen_y};
        return local_rc.right > local_rc.left && local_rc.bottom > local_rc.top;
    }
    void invalidate() {
        std::lock_guard<std::mutex> guard(mu);
        if (!available.exchange(false)) return;
        surface.reset(); spare.reset();
        source = {};
        ++sequence;
        notify();
    }
    void publish(std::vector<uint8_t>& bgra, int w, int h, int screen_x, int screen_y, int passes, float boost) {
        const size_t bytes = bgra.size();
        if (!wanted.load() || w < 1 || h < 1 || bytes / 4 / size_t(w) < size_t(h)) return;
        {
            std::lock_guard<std::mutex> guard(mu);
            if (!wanted.load()) return;
            if (surface && surface.use_count() > 1) {
                if (spare && spare.use_count() > 1) spare.reset();
                surface.swap(spare);
            }
            if (!surface) surface = std::make_shared<std::vector<uint8_t>>();
            surface->swap(bgra);
            frame_passes = passes;
            frame_boost = boost;
            source = {screen_x, screen_y, screen_x + w, screen_y + h};
            ++sequence;
            available.store(true);
            notify();
        }
        bgra.resize(bytes);
    }
    bool read(Sample& copy) {
        std::lock_guard<std::mutex> guard(mu);
        pending = false;
        RECT hit{};
        if (!available.load() || !IntersectRect(&hit, &source, &viewport)) {
            copy = {};
            return false;
        }
        if (copy.sequence == sequence) return true;
        copy.pitch = source.right - source.left;
        copy.origin = size_t(hit.top - source.top) * copy.pitch + hit.left - source.left;
        copy.pixels = surface;
        OffsetRect(&hit, -viewport.left, -viewport.top);
        copy.area = hit;
        copy.sequence = sequence;
        copy.passes = frame_passes;
        copy.boost = frame_boost;
        return true;
    }
    void clear() { request({}); }
private:
    void notify() {
        if (window && !pending) pending = PostMessageW(window, ready, 0, 0) != FALSE;
    }
    std::mutex mu;
    RECT viewport{}, source{}, target{};
    std::shared_ptr<std::vector<uint8_t>> surface, spare;
    uint64_t sequence = 0;
    int frame_passes = 0;
    float frame_boost = 0;
    HWND window = nullptr;
    bool pending = false;
};

// Real Windows icon graphic (native/hexen.ico, 256x256 RGBA) rendered via true 3D multi-bounce
// faceted gem raytracing on a forged dark-chrome hex setting:
//   - Morphological closing seals icon specular holes so the crystal mask is 100% solid (zero craters)
//   - 5 analytical convex 3D crystal polyhedra (8-fold brilliant core + 4 full-length marquise blades)
//   - Exact slab plane intersection (intersect_plane) + analytical micro-bevel cut-edge catchlights
//   - Multi-bounce internal Fresnel/Snell Total Internal Reflection (split_light + gather_internal)
//     with 3-wavelength RGB chromatic dispersion & deep pigeon-blood ruby Beer-Lambert absorption
//   - Live surrounding screen/desktop HDR dome (pow(l, 4) contrast) + iconic unclipped crimson halo
struct EmblemArt {
    static constexpr int M = 256;
    static constexpr int PAD = 44;         // Zero-padded outer gutter so Gaussian X glow NEVER clips!
    static constexpr int MP = M + 2 * PAD; // 344x344 padded master canvas
    static constexpr float kGlowFrac = 0.28f; // Extra transparent glow margin around artwork bbox
    struct ScreenPos {
        float u, v;                        // normalized monitor center of the emblem [0..1]
        float du, dv;                      // normalized monitor width/height covered by emblem
        static constexpr ScreenPos fallback() { return {0.14f, 0.14f, 0.08f, 0.10f}; }
    };
    struct SweepState {
        float yaw;                         // 3D gem reflection/refraction yaw (rad, 1:1 coupled to X motion)
        float pitch;                       // 3D gem reflection/refraction pitch (rad, 1:1 coupled to Y motion)
        float energy;                      // 0.10 idle .. 1.35 active motion energy
        float loupe_retract;               // 0.0 = folded hex bezel nested in logo; 1.0 = THE Loupe unfolded!
        bool dormant = false;              // true when full-screen effect is ON: zero shaders, extinguished glow!
        static constexpr SweepState idle() { return {-0.22f, 0.08f, 0.10f, 0.0f, false}; }
    };
    struct UnderPatch {
        const uint32_t* bgra = nullptr;    // Optional live desktop/window BGRA32 patch directly behind X
        int w = 0, h = 0;
        inline void sample(float u, float v, float& r, float& g, float& b) const {
            const float fx = std::clamp(u, 0.0f, 1.0f) * float(w - 1);
            const float fy = std::clamp(v, 0.0f, 1.0f) * float(h - 1);
            const int x0 = std::clamp(int(fx), 0, w - 1), y0 = std::clamp(int(fy), 0, h - 1);
            const int x1 = std::min(w - 1, x0 + 1), y1 = std::min(h - 1, y0 + 1);
            const float wx = fx - float(x0), wy = fy - float(y0);
            const float w00 = (1.f - wx) * (1.f - wy), w10 = wx * (1.f - wy);
            const float w01 = (1.f - wx) * wy, w11 = wx * wy;
            const uint32_t c00 = bgra[y0 * w + x0], c10 = bgra[y0 * w + x1];
            const uint32_t c01 = bgra[y1 * w + x0], c11 = bgra[y1 * w + x1];
            constexpr float inv255 = 1.0f / 255.0f;
            r = (((c00 >> 16) & 255) * w00 + ((c10 >> 16) & 255) * w10 + ((c01 >> 16) & 255) * w01 + ((c11 >> 16) & 255) * w11) * inv255;
            g = (((c00 >>  8) & 255) * w00 + ((c10 >>  8) & 255) * w10 + ((c01 >>  8) & 255) * w01 + ((c11 >>  8) & 255) * w11) * inv255;
            b = (( c00        & 255) * w00 + ( c10        & 255) * w10 + ( c01        & 255) * w01 + ( c11        & 255) * w11) * inv255;
        }
    };

    struct Vec3 {
        float x, y, z;
        Vec3 operator+(const Vec3& o) const { return {x + o.x, y + o.y, z + o.z}; }
        Vec3 operator-(const Vec3& o) const { return {x - o.x, y - o.y, z - o.z}; }
        Vec3 operator-() const { return {-x, -y, -z}; }
        Vec3 operator*(float s) const { return {x * s, y * s, z * s}; }
    };
    static inline float vdot(const Vec3& a, const Vec3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
    static inline Vec3 vnorm(const Vec3& v) {
        const float l = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
        return (l > 1e-7f) ? Vec3{v.x / l, v.y / l, v.z / l} : Vec3{0.0f, 0.0f, 1.0f};
    }

    struct Mat3 {
        float m[3][3];
        inline Vec3 mul_t(const Vec3& v) const {
            return {
                m[0][0] * v.x + m[1][0] * v.y + m[2][0] * v.z,
                m[0][1] * v.x + m[1][1] * v.y + m[2][1] * v.z,
                m[0][2] * v.x + m[1][2] * v.y + m[2][2] * v.z
            };
        }
    };
    static inline Mat3 rot_yx(float yaw, float pitch) {
        const float cb = std::cos(yaw), sb = std::sin(yaw);
        const float ca = std::cos(pitch), sa = std::sin(pitch);
        return {{
            { cb,  sb * sa, -sb * ca },
            { 0.f, ca,       sa      },
            { sb, -cb * sa,  cb * ca }
        }};
    }

    static inline float fast_exp_neg(float x) {
        if (x <= 0.0f) return 1.0f;
        if (x >= 14.0f) return 0.0f;
        float t = 1.0f + x * (0.25f + x * (0.03125f + x * 0.0026041667f));
        t *= t;
        t *= t;
        return 1.0f / t;
    }

    // Closed convex 3D faceted crystal polyhedron: dot(p, n_i) <= d_i
    // Exact analytical slab intersection (intersect_plane) -> razor-sharp flat facets, zero raymarching!
    struct ConvexGem {
        static constexpr int kMaxPlanes = 36;
        int count = 0;
        float nx[kMaxPlanes]{}, ny[kMaxPlanes]{}, nz[kMaxPlanes]{}, d[kMaxPlanes]{};
        float min_x = -2.f, max_x = 2.f, min_y = -2.f, max_y = 2.f;

        void add_plane(Vec3 n_raw, float offset) {
            if (count >= kMaxPlanes) return;
            Vec3 n = vnorm(n_raw);
            nx[count] = n.x; ny[count] = n.y; nz[count] = n.z; d[count] = offset;
            ++count;
        }

        // Sleek full-length marquise/dagger-cut brilliant ruby blade:
        //   - 18 front crown facets (narrow diamond spine + stepped chevron kites + chiseled flanks)
        //   - 16 stepped back pavilion facets cut near the TIR critical angle for kaleidoscopic internal fire!
        static ConvexGem make_marquise_blade(float ox, float oy, float ax, float ay, float arm_len, float max_w, float roll) {
            ConvexGem g;
            const float px = -ay, py = ax;
            const float cr = std::cos(roll), sr = std::sin(roll);
            const Vec3 eu{ax, ay, 0.0f};
            const Vec3 ev{px * cr, py * cr, sr};
            const Vec3 ez{-px * sr, -py * sr, cr};
            const float L = arm_len * 0.68f;
            const Vec3 c{ox + ax * (arm_len * 0.44f), oy + ay * (arm_len * 0.44f), 0.02f};
            const float W = max_w;
            const float Hc = 0.24f;
            const float Hp = 0.36f;

            auto add_s = [&](float su, float sv, float sz, float loff) {
                const float H = (sz >= 0.0f) ? Hc : Hp;
                Vec3 nl{su / L, sv / W, sz / H};
                const float l = std::sqrt(nl.x * nl.x + nl.y * nl.y + nl.z * nl.z);
                Vec3 nw = vnorm(eu * nl.x + ev * nl.y + ez * nl.z);
                g.add_plane(nw, loff / std::max(1e-5f, l) + vdot(c, nw));
            };

            // Front Crown (18 planes) — sleek razor-tipped marquise dagger silhouette!
            add_s( 0.00f,  0.00f, 1.00f, 0.86f);
            add_s( 0.34f,  0.00f, 0.94f, 0.85f);
            add_s(-0.32f,  0.00f, 0.94f, 0.86f);
            add_s( 0.62f,  0.00f, 0.78f, 0.95f);
            add_s( 0.18f,  0.54f, 0.82f, 0.84f);
            add_s( 0.18f, -0.54f, 0.82f, 0.84f);
            add_s(-0.24f,  0.56f, 0.80f, 0.86f);
            add_s(-0.24f, -0.56f, 0.80f, 0.86f);
            add_s( 0.08f,  0.80f, 0.59f, 0.90f);
            add_s( 0.08f, -0.80f, 0.59f, 0.90f);
            add_s( 0.44f,  0.76f, 0.48f, 0.88f);
            add_s( 0.44f, -0.76f, 0.48f, 0.88f);
            add_s(-0.42f,  0.74f, 0.52f, 0.96f);
            add_s(-0.42f, -0.74f, 0.52f, 0.96f);
            add_s( 0.56f,  0.80f, 0.22f, 0.88f);
            add_s( 0.56f, -0.80f, 0.22f, 0.88f);
            add_s( 0.12f,  0.97f, 0.20f, 0.98f);
            add_s( 0.12f, -0.97f, 0.20f, 0.98f);

            // Back Pavilion (16 stepped TIR internal mirror planes)
            add_s( 0.08f,  0.72f, -0.70f, 0.94f);
            add_s( 0.08f, -0.72f, -0.70f, 0.94f);
            add_s( 0.34f,  0.68f, -0.66f, 0.92f);
            add_s( 0.34f, -0.68f, -0.66f, 0.92f);
            add_s(-0.28f,  0.68f, -0.68f, 0.96f);
            add_s(-0.28f, -0.68f, -0.68f, 0.96f);
            add_s( 0.56f,  0.66f, -0.50f, 0.90f);
            add_s( 0.56f, -0.66f, -0.50f, 0.90f);
            add_s(-0.50f,  0.64f, -0.58f, 1.00f);
            add_s(-0.50f, -0.64f, -0.58f, 1.00f);
            add_s( 0.20f,  0.88f, -0.44f, 0.98f);
            add_s( 0.20f, -0.88f, -0.44f, 0.98f);
            add_s(-0.22f,  0.88f, -0.44f, 1.02f);
            add_s(-0.22f, -0.88f, -0.44f, 1.02f);
            add_s( 0.62f,  0.72f, -0.32f, 0.94f);
            add_s( 0.00f,  0.00f, -1.00f, 0.90f);

            const float x0 = ox - std::abs(px) * W * 1.5f - std::abs(ax) * 0.30f;
            const float x1 = ox + ax * arm_len * 1.28f;
            const float y0 = oy - std::abs(py) * W * 1.5f - std::abs(ay) * 0.30f;
            const float y1 = oy + ay * arm_len * 1.28f;
            g.min_x = std::min(x0, x1) - W * 1.45f;
            g.max_x = std::max(x0, x1) + W * 1.45f;
            g.min_y = std::min(y0, y1) - W * 1.45f;
            g.max_y = std::max(y0, y1) + W * 1.45f;
            return g;
        }

        // 8-fold brilliant-cut central diamond/ruby nexus (26 planes: table + 8 star + 8 bezel + 8 pavilion + culet)
        static ConvexGem make_brilliant_core(float cx, float cy, float R, float Hc, float Hp) {
            ConvexGem g;
            const Vec3 c{cx, cy, 0.06f};
            auto add_s = [&](float sx, float sy, float sz, float loff) {
                const float H = (sz >= 0.0f) ? Hc : Hp;
                Vec3 nl{sx / R, sy / R, sz / H};
                const float l = std::sqrt(nl.x * nl.x + nl.y * nl.y + nl.z * nl.z);
                Vec3 nw = nl * (1.0f / std::max(1e-5f, l));
                g.add_plane(nw, loff / std::max(1e-5f, l) + vdot(c, nw));
            };
            add_s(0.0f, 0.0f, 1.0f, 0.56f);
            for (int k = 0; k < 8; ++k) {
                const float a = float(k) * 0.78539816f;
                add_s(std::cos(a) * 0.50f, std::sin(a) * 0.50f, 0.87f, 0.79f);
            }
            for (int k = 0; k < 8; ++k) {
                const float a = float(k) * 0.78539816f + 0.39269908f;
                add_s(std::cos(a) * 0.86f, std::sin(a) * 0.86f, 0.56f, 0.98f);
            }
            for (int k = 0; k < 8; ++k) {
                const float a = float(k) * 0.78539816f + 0.39269908f;
                add_s(std::cos(a) * 0.78f, std::sin(a) * 0.78f, -0.74f, 0.98f);
            }
            add_s(0.0f, 0.0f, -1.0f, 0.92f);
            g.min_x = cx - R * 1.35f; g.max_x = cx + R * 1.35f;
            g.min_y = cy - R * 1.35f; g.max_y = cy + R * 1.35f;
            return g;
        }

        // Exact analytical slab intersection + 2nd-closest near plane for razor micro-bevel edge glints
        inline bool intersect(const Vec3& dir, const Vec3& pos,
                              float& near_t, float& near2_t,
                              Vec3& near_n, Vec3& near2_n) const {
            near_t = -1e5f;
            near2_t = -1e5f;
            float far_t = 1e5f;
            near_n = {0.0f, 0.0f, 1.0f};
            near2_n = {0.0f, 0.0f, 1.0f};
            for (int i = 0; i < count; ++i) {
                const float negheight = d[i] - (pos.x * nx[i] + pos.y * ny[i] + pos.z * nz[i]);
                const float slope = dir.x * nx[i] + dir.y * ny[i] + dir.z * nz[i];
                if (std::abs(slope) < 1e-7f) {
                    if (negheight < 0.0f) return false;
                    continue;
                }
                const float t = negheight / slope;
                if (slope < 0.0f) {
                    if (t > near_t) {
                        near2_t = near_t; near2_n = near_n;
                        near_t = t; near_n = {nx[i], ny[i], nz[i]};
                    } else if (t > near2_t) {
                        near2_t = t; near2_n = {nx[i], ny[i], nz[i]};
                    }
                } else {
                    if (t < far_t) far_t = t;
                }
                if (far_t < 0.0f || near_t > far_t) return false;
            }
            return far_t >= 0.0f && near_t <= far_t;
        }

        // Fast exit-only intersection when tracing internal TIR bounces inside the crystal
        inline bool intersect_exit(const Vec3& dir, const Vec3& pos, float& far_t, Vec3& far_n) const {
            far_t = 1e5f;
            far_n = {0.0f, 0.0f, -1.0f};
            for (int i = 0; i < count; ++i) {
                const float slope = dir.x * nx[i] + dir.y * ny[i] + dir.z * nz[i];
                if (slope > 1e-6f) {
                    const float negheight = d[i] - (pos.x * nx[i] + pos.y * ny[i] + pos.z * nz[i]);
                    const float t = negheight / slope;
                    if (t < far_t) { far_t = t; far_n = {nx[i], ny[i], nz[i]}; }
                }
            }
            return far_t > 1e-5f && far_t < 1e4f;
        }
    };

    // Reflection + Snell refraction + Schlick Fresnel + Total Internal Reflection (exact Shadertoy split_light!)
    static inline void split_light(const Vec3& incoming, const Vec3& normal, float eta,
                                   Vec3& reflected, Vec3& refracted, float& refl_frac) {
        const float dni = vdot(incoming, normal);
        reflected = incoming - normal * (2.0f * dni);
        const float k = 1.0f - eta * eta * (1.0f - dni * dni);
        if (k > 0.0f) {
            refracted = incoming * eta - normal * (eta * dni + std::sqrt(k));
            const float r0_n = (1.0f - eta) / (1.0f + eta);
            const float f0 = r0_n * r0_n;
            const float omc = std::clamp(1.0f + dni, 0.0f, 1.0f);
            const float omc2 = omc * omc;
            refl_frac = f0 + (1.0f - f0) * (omc2 * omc2 * omc);
        } else {
            refracted = reflected;
            refl_frac = 1.0f;
        }
    }

    // High-contrast HDR jewelry dome combining live screen/desktop env_map (pow(l, 4) contrast expansion!)
    // with razor-sharp studio spotlights & softbox bars so small angle changes snap individual facets alive!
    static inline Vec3 sample_gem_env(const Vec3& dir, const ScreenSpecularEnv::Snapshot& env) {
        auto spot = [&](float lx, float ly, float lz, float sharp) {
            const float d = dir.x * lx + dir.y * ly + dir.z * lz;
            if (d <= 0.35f) return 0.0f;
            return fast_exp_neg((1.0f - d) * sharp);
        };

        const float s0 = spot( 0.58f, -0.54f,  0.61f, 95.0f) * 13.5f + spot( 0.58f, -0.54f,  0.61f, 22.0f) * 1.0f;
        const float s1 = spot(-0.70f, -0.32f,  0.64f, 110.0f) * 12.0f + spot(-0.70f, -0.32f,  0.64f, 26.0f) * 0.85f;
        const float s2 = spot( 0.16f,  0.78f,  0.60f, 90.0f) * 10.0f;
        const float s3 = spot(-0.24f, -0.84f,  0.49f, 120.0f) * 11.0f;

        const float b0 = spot(-0.34f,  0.26f, -0.90f, 44.0f) * 9.0f;
        const float b1 = spot( 0.64f, -0.44f, -0.63f, 52.0f) * 10.0f;
        const float b2 = spot(-0.68f, -0.48f, -0.55f, 56.0f) * 8.5f;
        const float b3 = spot( 0.22f,  0.70f, -0.68f, 48.0f) * 8.0f;
        const float b4 = spot(-0.08f, -0.38f, -0.92f, 60.0f) * 7.5f;

        const float bar1 = fast_exp_neg((dir.y + 0.22f) * (dir.y + 0.22f) * 165.0f) *
                           fast_exp_neg((dir.x - 0.30f) * (dir.x - 0.30f) * 5.0f) * 5.2f;
        const float bar2 = fast_exp_neg((dir.x + 0.45f) * (dir.x + 0.45f) * 155.0f) *
                           fast_exp_neg((dir.y + 0.08f) * (dir.y + 0.08f) * 5.5f) * 4.5f;

        const float kr = 0.65f + 0.35f * env.peak_r;
        const float kg = 0.60f + 0.36f * env.peak_g;
        const float kb = 0.56f + 0.36f * env.peak_b;

        float r = 0.025f + s0 * kr + s1 * 0.90f + s2 * 1.00f + s3 * 0.96f
                + (b0 + b1 + b2 + b3 + b4) * 1.15f + bar1 * kr + bar2 * 0.92f;
        float g = 0.015f + s0 * kg + s1 * 0.96f + s2 * 0.68f + s3 * 0.92f
                + (b0 * 0.42f + b1 * 0.56f + b2 * 0.48f + b3 * 0.40f + b4 * 0.55f) + bar1 * kg + bar2 * 0.96f;
        float b = 0.015f + s0 * kb + s1 * 1.00f + s2 * 0.52f + s3 * 0.98f
                + (b0 * 0.30f + b1 * 0.46f + b2 * 0.62f + b3 * 0.32f + b4 * 0.48f) + bar1 * kb + bar2 * 1.00f;

        if (env.live) {
            float er = 0.0f, eg = 0.0f, eb = 0.0f;
            env.sample_map(0.5f + 0.5f * dir.x, 0.5f + 0.5f * dir.y, er, eg, eb);
            const float el = (er + eg + eb) * (1.0f / 3.0f);
            const float el2 = el * el;
            const float e_scale = (el > 1e-4f) ? (el2 * el2 * 4.2f / el) : 0.0f;
            r += er * e_scale;
            g += eg * e_scale;
            b += eb * e_scale;
        }
        return {r, g, b};
    }

    // Exact O(N) 1D Felzenszwalb-Huttenlocher squared Euclidean Distance Transform -> silky zero-blotch shader glow!
    static void edt_1d(const float* f, float* d, int n, std::vector<int>& v, std::vector<float>& z) {
        int k = 0;
        v[0] = 0; z[0] = -1e20f; z[1] = 1e20f;
        for (int q = 1; q < n; ++q) {
            float s = ((f[q] + float(q * q)) - (f[v[k]] + float(v[k] * v[k]))) / float(2 * q - 2 * v[k]);
            while (s <= z[k]) {
                --k;
                s = ((f[q] + float(q * q)) - (f[v[k]] + float(v[k] * v[k]))) / float(2 * q - 2 * v[k]);
            }
            ++k; v[k] = q; z[k] = s; z[k + 1] = 1e20f;
        }
        k = 0;
        for (int q = 0; q < n; ++q) {
            while (z[k + 1] < float(q)) ++k;
            const float dq = float(q - v[k]);
            d[q] = dq * dq + f[v[k]];
        }
    }

    static void compute_edt_2d(const std::vector<uint8_t>& mask, int W, int H, std::vector<float>& out_dist) {
        constexpr float kInf = 1e12f;
        std::vector<float> tmp(size_t(W) * size_t(H), kInf);
        const int lim = std::max(W, H);
        std::vector<float> f(lim), d(lim), z(lim + 1);
        std::vector<int> v(lim);
        for (int x = 0; x < W; ++x) {
            for (int y = 0; y < H; ++y) f[y] = mask[size_t(y) * size_t(W) + size_t(x)] ? 0.0f : kInf;
            edt_1d(f.data(), d.data(), H, v, z);
            for (int y = 0; y < H; ++y) tmp[size_t(y) * size_t(W) + size_t(x)] = d[y];
        }
        out_dist.resize(size_t(W) * size_t(H));
        for (int y = 0; y < H; ++y) {
            for (int x = 0; x < W; ++x) f[x] = tmp[size_t(y) * size_t(W) + size_t(x)];
            edt_1d(f.data(), d.data(), W, v, z);
            for (int x = 0; x < W; ++x) out_dist[size_t(y) * size_t(W) + size_t(x)] = std::sqrt(std::max(0.0f, d[x]));
        }
    }

    // Multi-bounce internal crystal raytracer (gather_light + Beer-Lambert ruby absorption +
    // real prismatically distorted refraction of what is directly beneath the X!)
    static inline float gather_internal(const ConvexGem& gem, Vec3 dir, Vec3 pos,
                                        float eta, const Mat3& env_rot, float sigma_abs,
                                        int channel, int max_bounces,
                                        const ScreenSpecularEnv::Snapshot& env,
                                        float base_u, float base_v,
                                        const UnderPatch* under_patch, bool has_under) {
        auto pick = [&](const Vec3& c) { return channel == 0 ? c.x : (channel == 1 ? c.y : c.z); };
        float light = 0.0f;
        float fraction = 1.0f;
        float path_len = 0.0f;

        for (int i = 0; i < max_bounces; ++i) {
            if (fraction < 0.02f) break;
            float far_t = 0.0f;
            Vec3 far_n{};
            if (!gem.intersect_exit(dir, pos, far_t, far_n)) break;
            pos = pos + dir * far_t;
            path_len += far_t;

            Vec3 refl_d, refr_d;
            float refl_f = 0.0f;
            split_light(dir, -far_n, eta, refl_d, refr_d, refl_f);
            if (refl_f < 0.999f) {
                const float transmit = fast_exp_neg(path_len * sigma_abs);
                float exit_c = pick(sample_gem_env(env_rot.mul_t(refr_d), env));
                // Live Snell-distorted view of what is directly beneath the ruby X!
                if (has_under && refr_d.z < 0.18f) {
                    const float bend = 0.24f + 0.14f * float(i);
                    const float su = base_u + refr_d.x * bend;
                    const float sv = base_v + refr_d.y * bend;
                    float ur = 0.0f, ug = 0.0f, ub = 0.0f;
                    if (under_patch && under_patch->bgra) under_patch->sample(su, sv, ur, ug, ub);
                    else env.sample_under(su, sv, ur, ug, ub);
                    const float bc = (channel == 0) ? ur : ((channel == 1) ? ug : ub);
                    // Clearer ruby window for bright refracted scene details directly beneath!
                    const float under_tr = (channel == 0) ? transmit : fast_exp_neg(path_len * 3.85f);
                    light += (bc * 1.38f + bc * bc * 0.95f) * (1.0f - refl_f) * fraction * under_tr;
                    exit_c *= 0.78f;
                }
                light += exit_c * (1.0f - refl_f) * fraction * transmit;
            }
            dir = refl_d;
            fraction *= refl_f;
        }
        if (fraction > 0.025f) {
            const float transmit = fast_exp_neg((path_len + 0.28f) * sigma_abs);
            if (transmit > 0.002f) {
                light += pick(sample_gem_env(env_rot.mul_t(dir), env)) * fraction * transmit * 0.45f;
            }
        }
        return light;
    }

    struct Master {
        bool ready = false;
        // Tight artwork bounds in MP coordinates (excluding transparent glow gutter)
        float art_x0 = float(PAD), art_y0 = float(PAD);
        float art_x1 = float(PAD + M - 1), art_y1 = float(PAD + M - 1);
        float gem_cx = float(MP) * 0.5f, gem_cy = float(MP) * 0.5f;
        float gem_inv_rx = 2.0f / float(M), gem_inv_ry = 2.0f / float(M);
        float cx_x = float(MP) * 0.5f, cy_x = float(MP) * 0.5f; // exact red-X centroid for nexus
        std::vector<uint32_t> rgba;        // BGRA unpremultiplied padded master (original X & outline cleanly purged!)
        std::vector<float> sdf;            // Exact smooth SDF of the 3D gem-shader X (+outside, -inside)
        std::vector<float> green_dist;     // Exact 2D Euclidean distance from the green concentric rings (MP space)
        std::vector<uint8_t> green_mask;   // 0..255 smooth green-ring mask (ignites conspicuously when Effect ON!)
        std::vector<uint8_t> dormant_shade;// Pre-baked matte 3D crystal facet shading for zero-shader Effect-ON mode
        std::vector<uint8_t> chrome;       // 0..255 forged metallic sheared hex setting
        std::vector<uint8_t> hex_frame;    // 0..255 entire nested Loupe hex frame (retracts cleanly on unfold!)
        std::vector<int8_t> nx, ny;        // -127..127 bezel normal for forged chrome setting
        std::array<ConvexGem, 5> gems{};   // 1 brilliant core + 4 full-length marquise dagger blades!
    };

    static const Master& master() {
        static const Master m = build_master();
        return m;
    }

    static bool load_icon_256(std::vector<uint32_t>& out) {
        HICON hicon = static_cast<HICON>(LoadImageW(
            GetModuleHandleW(nullptr), MAKEINTRESOURCEW(101), IMAGE_ICON, M, M, LR_DEFAULTCOLOR));
#ifdef HEXEN_PANEL_TESTS
        if (!hicon) {
            hicon = static_cast<HICON>(LoadImageW(
                nullptr, L"native\\hexen.ico", IMAGE_ICON, M, M, LR_LOADFROMFILE | LR_DEFAULTCOLOR));
        }
#endif
        if (!hicon) return false;
        ICONINFO ii{};
        bool ok = false;
        if (GetIconInfo(hicon, &ii)) {
            if (ii.hbmColor) {
                HDC dc = CreateCompatibleDC(nullptr);
                if (dc) {
                    BITMAPINFO bi{};
                    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                    bi.bmiHeader.biWidth = M;
                    bi.bmiHeader.biHeight = -M;
                    bi.bmiHeader.biPlanes = 1;
                    bi.bmiHeader.biBitCount = 32;
                    bi.bmiHeader.biCompression = BI_RGB;
                    out.resize(M * M);
                    ok = GetDIBits(dc, ii.hbmColor, 0, M, out.data(), &bi, DIB_RGB_COLORS) == M;
                    DeleteDC(dc);
                }
            }
            if (ii.hbmColor) DeleteObject(ii.hbmColor);
            if (ii.hbmMask) DeleteObject(ii.hbmMask);
        }
        DestroyIcon(hicon);
        return ok;
    }

    static Master build_master() {
        Master m;
        std::vector<uint32_t> raw;
        if (!load_icon_256(raw)) return m;
        m.ready = true;
        m.rgba.assign(MP * MP, 0u);
        m.sdf.assign(MP * MP, 64.0f);
        m.green_dist.assign(MP * MP, 128.0f);
        m.green_mask.assign(MP * MP, 0);
        m.dormant_shade.assign(MP * MP, 0);
        m.chrome.assign(MP * MP, 0);
        m.hex_frame.assign(MP * MP, 0);
        m.nx.assign(MP * MP, 0);
        m.ny.assign(MP * MP, 0);

        // 1. Place the 256x256 icon inside the 344x344 zero-padded canvas and classify hex bezel,
        //    green rings, and high-confidence red X pixels (ignoring warm gold chrome glints!).
        int bx0 = MP - 1, by0 = MP - 1, bx1 = 0, by1 = 0;
        std::vector<float> lum(MP * MP, 0.f);
        std::vector<uint8_t> orig_x(MP * MP, 0);
        std::vector<uint8_t> green_buf(MP * MP, 0);
        std::vector<int> hex_min_x(MP, MP), hex_max_x(MP, -1);
        double sum_xw = 0.0, sum_x = 0.0, sum_y = 0.0;

        for (int sy = 0; sy < M; ++sy) {
            for (int sx = 0; sx < M; ++sx) {
                const uint32_t c = raw[sy * M + sx];
                const int px = sx + PAD, py = sy + PAD;
                const int i = py * MP + px;
                const int b = c & 255, g = (c >> 8) & 255, r = (c >> 16) & 255, a = (c >> 24) & 255;
                lum[i] = (0.299f * r + 0.587f * g + 0.114f * b) * (a / 255.0f);
                if (a < 8) continue;
                const bool is_green = (g - std::max(r, b)) > 16;
                green_buf[i] = is_green ? 1 : 0;
                if (is_green) {
                    const float gm = std::clamp(float(g - std::max(r, b)) * (1.0f / 68.0f), 0.0f, 1.0f) *
                                     std::clamp(float(a) * (1.0f / 180.0f), 0.0f, 1.0f);
                    m.green_mask[i] = uint8_t(gm * 255.0f + 0.5f);
                }

                const int red_dom = r - std::max(g, b);
                const int maxc = std::max({r, g, b});
                const int minc = std::min({r, g, b});
                const int sat = maxc - minc;

                // Pure crimson/ruby X body (strictly rejects warm orange/gold chrome reflections where g > 130 & red_dom < 90)
                const bool is_crimson_x = !is_green && a > 95 &&
                                          ((red_dom > 52 && g < 155) || (r > 190 && g > 70 && b < 95 && (r - b) > 125 && (r - g) > 45));
                if (is_crimson_x) {
                    orig_x[i] = 1;
                    sum_xw += double(a);
                    sum_x += double(px) * double(a);
                    sum_y += double(py) * double(a);
                }

                const bool is_red_any = !is_green && (red_dom > 18 && g < 155);
                if (a > 100 && (is_crimson_x || is_green || !is_red_any)) {
                    bx0 = std::min(bx0, px); bx1 = std::max(bx1, px);
                    by0 = std::min(by0, py); by1 = std::max(by1, py);
                }

                // Exact horizontal bounds of the sheared-hex bezel & green rings (never includes the 4 outer X tips!)
                const bool hex_seed = (is_green && a > 80) ||
                                      (!is_red_any && a > 125 && maxc > 68 && sat < 72) ||
                                      (!is_red_any && a > 220 && r <= 34 && g <= 34 && b <= 38);
                if (hex_seed) {
                    hex_min_x[py] = std::min(hex_min_x[py], px);
                    hex_max_x[py] = std::max(hex_max_x[py], px);
                }

                m.rgba[i] = c;
                const float cm = (!is_green && !is_crimson_x && maxc > 68)
                    ? std::clamp((maxc - 64) / 110.0f * (sat < 110 ? 1.0f : 0.65f), 0.0f, 1.0f)
                    : 0.0f;
                m.chrome[i] = uint8_t(cm * 255.0f + 0.5f);
                if (!is_green && !is_crimson_x && !is_red_any && a > 24) {
                    m.hex_frame[i] = uint8_t(std::clamp((a - 24) * 2, 0, 255));
                }
            }
        }
        if (bx1 > bx0 && by1 > by0) {
            m.art_x0 = float(bx0); m.art_x1 = float(bx1);
            m.art_y0 = float(by0); m.art_y1 = float(by1);
        }
        if (sum_xw > 10.0) {
            m.cx_x = float(sum_x / sum_xw);
            m.cy_x = float(sum_y / sum_xw);
        } else {
            m.cx_x = 0.5f * (m.art_x0 + m.art_x1);
            m.cy_x = 0.5f * (m.art_y0 + m.art_y1);
        }

        // 2. Build the 5 analytical 3D faceted crystal polyhedra aligned to the exact HexEn X icon arms!
        const float cx_m = 0.5f * (m.art_x0 + m.art_x1), cy_m = 0.5f * (m.art_y0 + m.art_y1);
        const float inv_rx = 2.0f / std::max(1.0f, m.art_x1 - m.art_x0);
        const float inv_ry = 2.0f / std::max(1.0f, m.art_y1 - m.art_y0);
        m.gem_cx = cx_m; m.gem_cy = cy_m;
        m.gem_inv_rx = inv_rx; m.gem_inv_ry = inv_ry;
        const float nx_rx = (m.cx_x - cx_m) * inv_rx;
        const float nx_ry = (m.cy_x - cy_m) * inv_ry;

        m.gems[0] = ConvexGem::make_brilliant_core(nx_rx, nx_ry, 0.19f, 0.22f, 0.30f);
        const float arm_sx[4] = {-1.0f,  1.0f, -1.0f,  1.0f};
        const float arm_sy[4] = {-1.0f, -1.0f,  1.0f,  1.0f};
        const float rolls[4]  = { 0.08f, -0.08f, -0.07f, 0.07f };
        for (int a = 0; a < 4; ++a) {
            double sx = 0.0, sy = 0.0, sw = 0.0;
            float max_r = 1.0f;
            for (int y = 0; y < MP; ++y) {
                for (int x = 0; x < MP; ++x) {
                    if (!orig_x[y * MP + x]) continue;
                    const float rx = (float(x) - cx_m) * inv_rx - nx_rx;
                    const float ry = (float(y) - cy_m) * inv_ry - nx_ry;
                    if (rx * arm_sx[a] > 0.16f && ry * arm_sy[a] > 0.16f) {
                        const float rd = std::hypot(rx, ry);
                        sx += double(rx) * rd; sy += double(ry) * rd; sw += rd;
                        if (rd > max_r) max_r = rd;
                    }
                }
            }
            float ax = float(sx / std::max(1e-4, sw));
            float ay = float(sy / std::max(1e-4, sw));
            const float al = std::max(1e-4f, std::hypot(ax, ay));
            ax /= al; ay /= al;
            m.gems[a + 1] = ConvexGem::make_marquise_blade(nx_rx, nx_ry, ax, ay, max_r * 0.96f, 0.175f, rolls[a]);
        }

        // 3. Derive the exact X silhouette DIRECTLY from the 5 3D gem polyhedra (m.gems[0..4])!
        //    This guarantees ZERO leftover outline of the original raster X outside the gem shader,
        //    AND pre-bakes matte 3D crystal facet shading for zero-shader Dormant (Effect-ON) mode!
        std::vector<uint8_t> gem_solid(MP * MP, 0), gem_inv(MP * MP, 1);
        const Vec3 dorm_key = vnorm({0.42f, -0.52f, 0.74f});
        const Vec3 dorm_rim = vnorm({-0.55f, 0.45f, 0.70f});
        for (int y = 0; y < MP; ++y) {
            const float ry = (float(y) - cy_m) * inv_ry;
            for (int x = 0; x < MP; ++x) {
                const float rx = (float(x) - cx_m) * inv_rx;
                const Vec3 ray_dir = vnorm({rx * 0.16f, ry * 0.16f, -1.0f});
                const Vec3 ray_pos = Vec3{rx, ry, 0.0f} - ray_dir * 3.0f;
                int best_g = -1;
                float best_near = 1e5f, best_edge = 1e5f;
                Vec3 best_n{0.0f, 0.0f, 1.0f};
                for (int gi = 0; gi < 5; ++gi) {
                    const auto& g = m.gems[gi];
                    if (rx < g.min_x || rx > g.max_x || ry < g.min_y || ry > g.max_y) continue;
                    float nt = 0.0f, n2t = 0.0f;
                    Vec3 nn{}, n2n{};
                    if (g.intersect(ray_dir, ray_pos, nt, n2t, nn, n2n)) {
                        if (nt > 0.0f && nt < best_near) {
                            best_edge = std::min(best_near - nt, nt - n2t);
                            best_near = nt; best_n = nn; best_g = gi;
                        } else if (nt > 0.0f && nt - best_near < best_edge) {
                            best_edge = nt - best_near;
                        }
                    }
                }
                const int i = y * MP + x;
                if (best_g >= 0) {
                    gem_solid[i] = 1;
                    gem_inv[i] = 0;
                    m.rgba[i] = 0u; m.chrome[i] = 0; m.hex_frame[i] = 0;
                    bx0 = std::min(bx0, x); bx1 = std::max(bx1, x);
                    by0 = std::min(by0, y); by1 = std::max(by1, y);
                    const float ndl = std::max(0.0f, vdot(best_n, dorm_key));
                    const float ndr = std::max(0.0f, vdot(best_n, dorm_rim));
                    const float edge_l = (best_edge < 0.016f) ? (1.0f - best_edge * (1.0f / 0.016f)) * 0.24f : 0.0f;
                    const float sh = std::clamp(0.18f + 0.56f * ndl + 0.18f * ndr + edge_l, 0.0f, 1.0f);
                    m.dormant_shade[i] = uint8_t(sh * 255.0f + 0.5f);
                }
            }
        }
        if (bx1 > bx0 && by1 > by0) {
            m.art_x0 = float(bx0); m.art_x1 = float(bx1);
            m.art_y0 = float(by0); m.art_y1 = float(by1);
        }

        // 4. Exact 2D Euclidean SDF of the 3D gem-shader X and distance field of the green rings!
        std::vector<float> sdf_out, sdf_in;
        compute_edt_2d(gem_solid, MP, MP, sdf_out);
        compute_edt_2d(gem_inv, MP, MP, sdf_in);
        compute_edt_2d(green_buf, MP, MP, m.green_dist);
        std::vector<float> raw_sdf(MP * MP, 0.0f), hbuf(MP * MP, 0.0f);
        for (int i = 0; i < MP * MP; ++i) raw_sdf[i] = sdf_out[i] - sdf_in[i];
        for (int y = 0; y < MP; ++y) {
            for (int x = 0; x < MP; ++x) {
                const int xl = std::max(0, x - 1), xr = std::min(MP - 1, x + 1);
                hbuf[y * MP + x] = 0.25f * raw_sdf[y * MP + xl] + 0.50f * raw_sdf[y * MP + x] + 0.25f * raw_sdf[y * MP + xr];
            }
        }
        for (int y = 0; y < MP; ++y) {
            const int yt = std::max(0, y - 1), yb = std::min(MP - 1, y + 1);
            for (int x = 0; x < MP; ++x) {
                m.sdf[y * MP + x] = 0.25f * hbuf[yt * MP + x] + 0.50f * hbuf[y * MP + x] + 0.25f * hbuf[yb * MP + x];
            }
        }

        // 4b. Completely purge every remaining pixel of the original raster X & its outline from m.rgba!
        //     Outside the sheared-hex hull: 100% erased. Inside the hex hull: any remaining crimson/red
        //     fringe of the original X outside our gem polyhedra becomes clean obsidian glass or silver chrome!
        for (int y = 0; y < MP; ++y) {
            const bool row_has_hex = (hex_max_x[y] >= hex_min_x[y]);
            const int hx0 = row_has_hex ? (hex_min_x[y] - 2) : MP;
            const int hx1 = row_has_hex ? (hex_max_x[y] + 2) : -1;
            for (int x = 0; x < MP; ++x) {
                const int i = y * MP + x;
                const uint32_t c = m.rgba[i];
                if (!c) continue;
                if (!row_has_hex || x < hx0 || x > hx1) {
                    m.rgba[i] = 0u;
                    m.chrome[i] = 0;
                    m.hex_frame[i] = 0;
                    continue;
                }
                if (green_buf[i]) continue;
                const int b = c & 255, g = (c >> 8) & 255, r = (c >> 16) & 255, a = (c >> 24) & 255;
                const int red_dom = r - std::max(g, b);
                const bool is_old_x_remnant = orig_x[i] ||
                    (sdf_out[i] <= 18.0f && (red_dom > 12 || (r > b + 16 && r > g + 12)) && g < 135);
                if (is_old_x_remnant) {
                    const bool deep_inside_hex = (x > hx0 + 11 && x < hx1 - 11 && y > int(m.art_y0) + 18 && y < int(m.art_y1) - 18);
                    if (deep_inside_hex && a > 165) {
                        m.rgba[i] = (uint32_t(a) << 24) | 0x000a0c10u;
                        m.chrome[i] = 0;
                        m.hex_frame[i] = 255;
                    } else if (a < 210 || orig_x[i]) {
                        m.rgba[i] = 0u;
                        m.chrome[i] = 0;
                        m.hex_frame[i] = 0;
                    } else {
                        const int nr = std::min(r, std::max(g, b));
                        m.rgba[i] = (uint32_t(a) << 24) | (uint32_t(nr) << 16) | (uint32_t(g) << 8) | uint32_t(b);
                        m.hex_frame[i] = 255;
                    }
                } else {
                    // Every remaining non-green pixel inside the hex hull belongs to the nested Loupe bezel
                    // (including warm gold/amber chrome reflections) so unfolding retracts 100% cleanly!
                    m.hex_frame[i] = 255;
                }
            }
        }

        // 5. Chrome bezel normals for the forged hex setting
        for (int y = 2; y < MP - 2; ++y) {
            for (int x = 2; x < MP - 2; ++x) {
                const int idx = y * MP + x;
                if (gem_solid[idx]) continue;
                const float gx = (lum[idx + 1] - lum[idx - 1]) * 0.5f +
                                 (lum[idx - MP + 1] - lum[idx - MP - 1] + lum[idx + MP + 1] - lum[idx + MP - 1]) * 0.25f;
                const float gy = (lum[idx + MP] - lum[idx - MP]) * 0.5f +
                                 (lum[idx + MP - 1] - lum[idx - MP - 1] + lum[idx + MP + 1] - lum[idx - MP + 1]) * 0.25f;
                const float rx = (float(x) - cx_m) * inv_rx;
                const float ry = (float(y) - cy_m) * inv_ry;
                float nx = gx * 0.024f + rx * 0.35f;
                float ny = gy * 0.024f + ry * 0.35f;
                const float nlen = std::sqrt(nx * nx + ny * ny + 0.35f);
                m.nx[idx] = int8_t(std::clamp(nx / nlen, -1.0f, 1.0f) * 127.0f);
                m.ny[idx] = int8_t(std::clamp(ny / nlen, -1.0f, 1.0f) * 127.0f);
            }
        }
        return m;
    }

    // Render premultiplied PBGRA32 3D raytraced faceted blood-ruby crystal emblem into (w x h):
    //   - Clean analytical Euclidean SDF shader glow driven dynamically by the live 3D light angle (zero blotch!)
    //   - Multi-bounce internal Fresnel/Snell TIR + RGB chromatic dispersion + distorted view of what's beneath!
    //   - Smoothly retracts the nested chrome hex bezel when THE Loupe unfolds (loupe_retract 0 -> 1)
    static void render(uint32_t* out, int w, int h, const ScreenSpecularEnv::Snapshot& env,
                       float pulse = 0.0f, int glow_pad = -1, ScreenPos pos = ScreenPos::fallback(),
                       SweepState sw = SweepState::idle(), const UnderPatch* under_patch = nullptr) {
        (void)pos;
        if (!out || w <= 0 || h <= 0) return;
        const auto& m = master();
        if (!m.ready) {
            std::fill_n(out, size_t(w) * size_t(h), 0u);
            return;
        }
        const float energy = std::clamp(sw.energy, 0.05f, 1.45f);
        const float breathe = 0.94f + 0.06f * std::sin(pulse);
        const float retract = std::clamp(sw.loupe_retract, 0.0f, 1.0f);
        const int gp = (glow_pad >= 0) ? glow_pad : std::max(8, int(std::lround(std::min(w, h) * 0.16f)));
        const float art_w_dst = std::max(8.0f, float(w - 2 * gp));
        const float art_h_dst = std::max(8.0f, float(h - 2 * gp));
        const float art_w_src = std::max(1.0f, m.art_x1 - m.art_x0);
        const float art_h_src = std::max(1.0f, m.art_y1 - m.art_y0);
        const float scale = std::min(art_w_dst / art_w_src, art_h_dst / art_h_src);
        const float inv_scale = 1.0f / std::max(1e-4f, scale);
        const float cx_dst = float(w) * 0.5f, cy_dst = float(h) * 0.5f;
        const float cx_src = (m.art_x0 + m.art_x1) * 0.5f;
        const float cy_src = (m.art_y0 + m.art_y1) * 0.5f;
        const float inv_w = 1.0f / float(std::max(1, w)), inv_h = 1.0f / float(std::max(1, h));
        const float nexus_rx = (m.cx_x - m.gem_cx) * m.gem_inv_rx;
        const float nexus_ry = (m.cy_x - m.gem_cy) * m.gem_inv_ry;

        // 3D HDR light-dome rotation + periodic viewing parallax driven 1:1 by motion!
        const Mat3 env_rot = rot_yx(sw.yaw, sw.pitch);
        const float vx_tilt = std::sin(sw.yaw) * 0.21f;
        const float vy_tilt = std::sin(sw.pitch) * 0.17f;
        // Live rotated key-light vector drives directional optical bloom on the X shader glow!
        const Vec3 key_dir = env_rot.mul_t(vnorm({0.58f, -0.54f, 0.61f}));

        // Chrome hex bezel highlight vector
        const float lx = std::clamp(env.peak_x * 0.65f + std::cos(-0.62f + sw.yaw) * 0.55f, -1.2f, 1.2f);
        const float ly = std::clamp(env.peak_y * 0.65f + std::sin(-0.62f + sw.pitch) * 0.55f, -1.2f, 1.2f);
        const float llen = std::sqrt(lx * lx + ly * ly + 0.50f);
        const float hx0 = lx / llen, hy0 = ly / llen, hz0 = 0.71f / llen + 1.0f;
        const float hlen = std::sqrt(hx0 * hx0 + hy0 * hy0 + hz0 * hz0);
        const float hx = hx0 / hlen, hy = hy0 / hlen, hz = hz0 / hlen;

        const bool has_under = (under_patch && under_patch->bgra && under_patch->w >= 8 && under_patch->h >= 8)
                            || env.under_live;

        // High-dispersion Ruby-Diamond IORs & deep pigeon-blood ruby Beer-Lambert absorption
        constexpr float kEtaR = 2.26f, kEtaG = 2.34f, kEtaB = 2.43f;
        constexpr float kAbsR = 0.62f, kAbsG = 8.80f, kAbsB = 10.6f;
        const float glow_power = (0.86f + 0.14f * std::min(energy, 1.0f)) * breathe;
        const float gr_tint = std::clamp(0.96f * 0.88f + env.peak_r * 0.12f, 0.0f, 1.0f);
        const float gg_tint = std::clamp(0.055f * 0.86f + env.peak_g * 0.09f, 0.0f, 1.0f);
        const float gb_tint = std::clamp(0.032f * 0.86f + env.peak_b * 0.07f, 0.0f, 1.0f);

        for (int y = 0; y < h; ++y) {
            const float fy = cy_src + ((float(y) + 0.5f) - cy_dst) * inv_scale;
            const bool y_in = (fy >= 0.0f && fy <= float(MP - 1));
            const int iy0 = std::clamp(int(std::floor(fy)), 0, MP - 1);
            const int iy1 = std::min(MP - 1, iy0 + 1);
            const float wy = std::clamp(fy - float(iy0), 0.0f, 1.0f);
            const float rel_y = (fy - m.gem_cy) * m.gem_inv_ry;
            const float under_v = (float(y) + 0.5f) * inv_h;
            const float edge_y = std::clamp(float(std::min(y, h - 1 - y)) / 8.0f, 0.0f, 1.0f);

            for (int x = 0; x < w; ++x) {
                if (!y_in) { out[y * w + x] = 0; continue; }
                const float fx = cx_src + ((float(x) + 0.5f) - cx_dst) * inv_scale;
                if (fx < 0.0f || fx > float(MP - 1)) { out[y * w + x] = 0; continue; }
                const int ix0 = std::clamp(int(std::floor(fx)), 0, MP - 1);
                const int ix1 = std::min(MP - 1, ix0 + 1);
                const float wx = std::clamp(fx - float(ix0), 0.0f, 1.0f);

                const int i00 = iy0 * MP + ix0, i10 = iy0 * MP + ix1;
                const int i01 = iy1 * MP + ix0, i11 = iy1 * MP + ix1;
                const float w00 = (1.f - wx) * (1.f - wy), w10 = wx * (1.f - wy);
                const float w01 = (1.f - wx) * wy, w11 = wx * wy;

                auto bilerp_u8 = [&](const std::vector<uint8_t>& v) {
                    return (v[i00] * w00 + v[i10] * w10 + v[i01] * w01 + v[i11] * w11) * (1.0f / 255.0f);
                };
                auto bilerp_ch = [&](int shift) {
                    return (((m.rgba[i00] >> shift) & 255) * w00 + ((m.rgba[i10] >> shift) & 255) * w10 +
                            ((m.rgba[i01] >> shift) & 255) * w01 + ((m.rgba[i11] >> shift) & 255) * w11) * (1.0f / 255.0f);
                };

                const float sdf = m.sdf[i00] * w00 + m.sdf[i10] * w10 + m.sdf[i01] * w01 + m.sdf[i11] * w11;
                const float d_g = m.green_dist[i00] * w00 + m.green_dist[i10] * w10 + m.green_dist[i01] * w01 + m.green_dist[i11] * w11;
                const float gm = bilerp_u8(m.green_mask);
                const float ba = bilerp_ch(24);
                const float xm = std::clamp(0.55f - sdf * 0.85f, 0.0f, 1.0f);
                const float edge_x = std::clamp(float(std::min(x, w - 1 - x)) / 8.0f, 0.0f, 1.0f);
                const float bf = edge_x * edge_y;

                // === EFFECT-ON MODE (0% CPU timer): ONLY GREEN PARTS GLOW CONSPICUOUSLY! ===
                // Crisp unlit obsidian-ruby X & chrome bezel (ZERO red glow) + blazing neon-emerald
                // concentric rings & silky multi-scale analytical emerald SDF bloom aura!
                if (sw.dormant) {
                    if (ba < 0.004f && xm < 0.004f && d_g > 150.0f) { out[y * w + x] = 0; continue; }
                    const float g_tight = fast_exp_neg(d_g * 0.18f);
                    const float g_mid   = fast_exp_neg(d_g * 0.068f);
                    const float g_wide  = fast_exp_neg(d_g * 0.038f);
                    const float g_fade  = std::clamp((135.0f - d_g) * (1.0f / 45.0f), 0.0f, 1.0f);
                    const float glow_i  = (g_tight * 0.96f + g_mid * 0.78f + g_wide * 0.38f) * g_fade * bf * bf;
                    const float glow_a  = std::clamp(glow_i * 0.96f, 0.0f, 0.92f);
                    const float hr = std::clamp(0.08f + 0.38f * g_tight * g_tight, 0.0f, 1.0f);
                    const float hg = 1.00f;
                    const float hb = std::clamp(0.32f + 0.28f * g_tight * g_tight, 0.0f, 1.0f);

                    if (ba < 0.004f && xm < 0.004f) {
                        if (glow_a < 0.004f) { out[y * w + x] = 0; continue; }
                        const float pr = hr * glow_a, pg = hg * glow_a, pb = hb * glow_a;
                        out[y * w + x] = (uint32_t(glow_a * 255.0f + 0.5f) << 24) |
                                         (uint32_t(pr * 255.0f + 0.5f) << 16) |
                                         (uint32_t(pg * 255.0f + 0.5f) << 8) |
                                         uint32_t(pb * 255.0f + 0.5f);
                        continue;
                    }

                    float fr = bilerp_ch(16), fg = bilerp_ch(8), fb = bilerp_ch(0), fa = ba;
                    const float hfm = bilerp_u8(m.hex_frame);
                    if (retract > 0.005f && hfm > 0.02f) {
                        fa *= std::clamp(1.0f - retract * hfm, 0.0f, 1.0f);
                    }
                    // Crisp dark chrome/obsidian setting flooded inside the cavity by emerald ring light
                    const float lum_bg = 0.299f * fr + 0.587f * fg + 0.114f * fb;
                    float br = (fr * 0.55f + lum_bg * 0.45f) * 0.66f;
                    float bg = (fg * 0.55f + lum_bg * 0.45f) * 0.66f;
                    float bb = (fb * 0.60f + lum_bg * 0.40f) * 0.70f;
                    const float cavity_glow = (g_tight * 0.72f + g_mid * 0.48f) * (1.0f - xm);
                    br = std::clamp(br + cavity_glow * 0.16f, 0.0f, 1.0f);
                    bg = std::clamp(bg + cavity_glow * 1.00f, 0.0f, 1.0f);
                    bb = std::clamp(bb + cavity_glow * 0.36f, 0.0f, 1.0f);

                    // Ignite ONLY the green concentric rings into vivid neon-emerald / white-lime light!
                    if (gm > 0.02f) {
                        const float k = std::clamp(gm * 1.48f, 0.0f, 1.0f);
                        const float hi = std::clamp(fg * 1.48f, 0.0f, 1.0f);
                        const float nr = std::clamp(0.28f + 0.64f * hi * hi, 0.0f, 1.0f);
                        const float ng = 1.00f;
                        const float nb = std::clamp(0.22f + 0.50f * hi * hi, 0.0f, 1.0f);
                        br = br * (1.0f - k) + nr * k;
                        bg = bg * (1.0f - k) + ng * k;
                        bb = bb * (1.0f - k) + nb * k;
                    }
                    fr = br; fg = bg; fb = bb;

                    if (xm > 0.01f) {
                        // Crisp unlit 3D faceted obsidian-ruby X (ZERO red glow!) with subtle emerald
                        // backlight rim only where the X passes directly across the glowing green rings.
                        const float sh = bilerp_u8(m.dormant_shade);
                        const float d_in = std::max(0.0f, -sdf);
                        const float rim = fast_exp_neg(d_in * 0.72f);
                        const float g_rim = rim * g_tight * 0.24f;
                        const float xr = std::clamp(0.11f + 0.34f * sh + g_rim * 0.16f, 0.0f, 1.0f);
                        const float xg = std::clamp(0.024f + 0.058f * sh + g_rim * 0.96f, 0.0f, 1.0f);
                        const float xb = std::clamp(0.032f + 0.070f * sh + g_rim * 0.36f, 0.0f, 1.0f);
                        fa = fa * (1.0f - xm) + xm;
                        fr = fr * (1.0f - xm) + xr * xm;
                        fg = fg * (1.0f - xm) + xg * xm;
                        fb = fb * (1.0f - xm) + xb * xm;
                    }
                    const float pr_fg = std::clamp(fr, 0.0f, 1.0f) * fa;
                    const float pg_fg = std::clamp(fg, 0.0f, 1.0f) * fa;
                    const float pb_fg = std::clamp(fb, 0.0f, 1.0f) * fa;
                    const float inv_fa = 1.0f - fa;
                    const float out_a = std::clamp(fa + glow_a * inv_fa, 0.0f, 1.0f);
                    const float out_r = std::clamp(pr_fg + hr * glow_a * inv_fa, 0.0f, out_a);
                    const float out_g = std::clamp(pg_fg + hg * glow_a * inv_fa, 0.0f, out_a);
                    const float out_b = std::clamp(pb_fg + hb * glow_a * inv_fa, 0.0f, out_a);
                    out[y * w + x] = (uint32_t(out_a * 255.0f + 0.5f) << 24) |
                                     (uint32_t(out_r * 255.0f + 0.5f) << 16) |
                                     (uint32_t(out_g * 255.0f + 0.5f) << 8) |
                                     uint32_t(out_b * 255.0f + 0.5f);
                    continue;
                }

                // === EFFECT-OFF MODE: NOT GLOWING (unlit dark-sage green rings, zero outer glow!) ===
                if (ba < 0.004f && xm < 0.004f) { out[y * w + x] = 0; continue; }

                const float rel_x = (fx - m.gem_cx) * m.gem_inv_rx;
                const float glow_a = 0.0f;
                const float gr = 0.0f, gg = 0.0f, gb = 0.0f;
                (void)key_dir; (void)glow_power; (void)gr_tint; (void)gg_tint; (void)gb_tint; (void)bf; (void)nexus_rx; (void)nexus_ry;

                float fr = bilerp_ch(16), fg = bilerp_ch(8), fb = bilerp_ch(0), fa = ba;
                const float cm = bilerp_u8(m.chrome);
                const float hfm = bilerp_u8(m.hex_frame);

                // Extinguish the green concentric rings when Effect is OFF (unlit muted dark-sage)
                if (gm > 0.02f) {
                    const float k = std::clamp(gm * 1.50f, 0.0f, 1.0f);
                    const float lum_g = 0.299f * fr + 0.587f * fg + 0.114f * fb;
                    fr = fr * (1.0f - k) + (lum_g * 0.36f) * k;
                    fg = fg * (1.0f - k) + (lum_g * 0.42f) * k;
                    fb = fb * (1.0f - k) + (lum_g * 0.36f) * k;
                }

                // When THE Loupe unfolds out of the top-left logo, smoothly retract its nested sheared-hex bezel!
                if (retract > 0.005f && hfm > 0.02f) {
                    fa *= std::clamp(1.0f - retract * hfm, 0.0f, 1.0f);
                }

                // 1. Forged dark-chrome hex setting (when nested/folded): catches crisp live reflections!
                if (cm > 0.02f && fa > 0.02f) {
                    const float cnx = (m.nx[i00] * w00 + m.nx[i10] * w10 + m.nx[i01] * w01 + m.nx[i11] * w11) * (1.0f / 127.0f);
                    const float cny = (m.ny[i00] * w00 + m.ny[i10] * w10 + m.ny[i01] * w01 + m.ny[i11] * w11) * (1.0f / 127.0f);
                    const float cnz = std::sqrt(std::max(0.06f, 1.0f - cnx * cnx - cny * cny));
                    float env_r = 0.0f, env_g = 0.0f, env_b = 0.0f;
                    env.sample_map(0.5f + cnx * cnz * 1.15f, 0.5f + cny * cnz * 1.15f, env_r, env_g, env_b);
                    const float ndh = std::max(0.0f, cnx * hx + cny * hy + cnz * hz);
                    const float h2 = ndh * ndh, h4 = h2 * h2, h8 = h4 * h4;
                    const float spec_c = h8 * h8 * h4 * (1.05f + 1.20f * env.peak_strength);
                    const float env_w = cm * (env.live ? 0.62f : 0.44f);
                    fr = fr * (0.88f - env_w * 0.42f) + env_r * env_w * 0.95f + env.peak_r * (spec_c * cm);
                    fg = fg * (0.88f - env_w * 0.42f) + env_g * env_w * 0.95f + env.peak_g * (spec_c * cm);
                    fb = fb * (0.90f - env_w * 0.42f) + env_b * env_w * 0.98f + env.peak_b * (spec_c * cm);
                }

                // 2. True 3D Multi-Bounce Faceted Blood-Ruby Crystal X + Distorted What's-Beneath!
                if (xm > 0.01f) {
                    const float under_u = (float(x) + 0.5f) * inv_w;
                    const Vec3 ray_dir = vnorm({rel_x * 0.16f + vx_tilt, rel_y * 0.16f + vy_tilt, -1.0f});
                    const Vec3 ray_pos = Vec3{rel_x, rel_y, 0.0f} - ray_dir * 3.0f;

                    int best_g = -1;
                    float best_near = 1e5f, best_edge = 1e5f;
                    Vec3 best_n{0.0f, 0.0f, 1.0f}, best_n2{0.0f, 0.0f, 1.0f};
                    for (int gi = 0; gi < 5; ++gi) {
                        const auto& g = m.gems[gi];
                        if (rel_x < g.min_x || rel_x > g.max_x || rel_y < g.min_y || rel_y > g.max_y) continue;
                        float nt = 0.0f, n2t = 0.0f;
                        Vec3 nn{}, n2n{};
                        if (g.intersect(ray_dir, ray_pos, nt, n2t, nn, n2n)) {
                            if (nt > 0.0f && nt < best_near) {
                                best_edge = std::min(best_near - nt, nt - n2t);
                                best_near = nt; best_n = nn; best_n2 = n2n; best_g = gi;
                            } else if (nt > 0.0f && nt - best_near < best_edge) {
                                best_edge = nt - best_near;
                                best_n2 = nn;
                            }
                        }
                    }

                    float lr = 0.0f, lg = 0.0f, lb = 0.0f;
                    if (best_g >= 0) {
                        const Vec3 hit_pos = ray_pos + ray_dir * best_near;
                        const auto& g = m.gems[best_g];

                        Vec3 refl_out{}, refr_r{}, refr_g{}, refr_b{};
                        float rf_r = 0.0f, rf_g = 0.0f, rf_b = 0.0f;
                        split_light(ray_dir, best_n, 1.0f / kEtaR, refl_out, refr_r, rf_r);
                        split_light(ray_dir, best_n, 1.0f / kEtaG, refl_out, refr_g, rf_g);
                        split_light(ray_dir, best_n, 1.0f / kEtaB, refl_out, refr_b, rf_b);

                        const Vec3 outer_env = sample_gem_env(env_rot.mul_t(refl_out), env);
                        const float omc = std::clamp(1.0f + vdot(ray_dir, best_n), 0.0f, 1.0f);
                        const float omc2 = omc * omc;
                        const float f_ruby = 0.077f + 0.923f * (omc2 * omc2 * omc);
                        const float oe_l = (outer_env.x + outer_env.y + outer_env.z) * (1.0f / 3.0f);
                        const float out_w = f_ruby * std::clamp(oe_l * 0.45f, 0.25f, 1.55f);
                        lr = outer_env.x * out_w;
                        lg = outer_env.y * out_w * 0.92f;
                        lb = outer_env.z * out_w * 0.92f;

                        if (best_edge < 0.015f) {
                            const float ew = 1.0f - best_edge * (1.0f / 0.015f);
                            const Vec3 edge_n = vnorm(best_n + best_n2);
                            const Vec3 edge_r = ray_dir - edge_n * (2.0f * vdot(ray_dir, edge_n));
                            const Vec3 edge_env = sample_gem_env(env_rot.mul_t(edge_r), env);
                            const float eg = ew * ew * 0.42f;
                            lr += edge_env.x * eg;
                            lg += edge_env.y * eg * 0.85f;
                            lb += edge_env.z * eg * 0.85f;
                        }

                        lr += gather_internal(g, refr_r, hit_pos, kEtaR, env_rot, kAbsR, 0, 5, env, under_u, under_v, under_patch, has_under) * (1.0f - rf_r) * 1.45f;
                        lg += gather_internal(g, refr_g, hit_pos, kEtaG, env_rot, kAbsG, 1, 2, env, under_u, under_v, under_patch, has_under) * (1.0f - rf_g) * 1.45f;
                        lb += gather_internal(g, refr_b, hit_pos, kEtaB, env_rot, kAbsB, 2, 2, env, under_u, under_v, under_patch, has_under) * (1.0f - rf_b) * 1.45f;

                        lr += 0.06f; lg += 0.004f; lb += 0.006f;
                    } else {
                        const Vec3 rim_n = vnorm({rel_x * 0.6f, rel_y * 0.6f, 0.7f});
                        Vec3 refl_d{}, refr_d{};
                        float rf = 0.0f;
                        split_light(ray_dir, rim_n, 1.0f / kEtaR, refl_d, refr_d, rf);
                        const Vec3 e0 = sample_gem_env(env_rot.mul_t(refl_d), env);
                        lr = 0.55f + e0.x * rf * 0.45f;
                        lg = 0.04f + e0.y * rf * 0.45f;
                        lb = 0.03f + e0.z * rf * 0.45f;
                    }

                    // Crisp physical bevel definition on unlit Effect-OFF ruby crystal (no fiery glow!)
                    const float d_in = std::max(0.0f, -sdf);
                    const float xrim = fast_exp_neg(d_in * 0.85f);
                    lr = lr * 0.72f + xrim * 0.14f;
                    lg = lg * 0.72f + xrim * 0.03f;
                    lb = lb * 0.72f + xrim * 0.03f;
                    (void)breathe;

                    const float xr = std::clamp(lr / (1.0f + lr * 0.48f), 0.0f, 1.0f);
                    const float xg = std::clamp(lg / (1.0f + lg * 0.48f), 0.0f, 1.0f);
                    const float xb = std::clamp(lb / (1.0f + lb * 0.48f), 0.0f, 1.0f);

                    fa = fa * (1.0f - xm) + xm;
                    fr = fr * (1.0f - xm) + xr * xm;
                    fg = fg * (1.0f - xm) + xg * xm;
                    fb = fb * (1.0f - xm) + xb * xm;
                }

                // 3. Composite crisp crystal & icon over the silky analytical SDF shader glow!
                const float pr_fg = std::clamp(fr, 0.0f, 1.0f) * fa;
                const float pg_fg = std::clamp(fg, 0.0f, 1.0f) * fa;
                const float pb_fg = std::clamp(fb, 0.0f, 1.0f) * fa;
                const float inv_fa = 1.0f - fa;
                const float out_a = std::clamp(fa + glow_a * inv_fa, 0.0f, 1.0f);
                const float out_r = std::clamp(pr_fg + gr * glow_a * inv_fa, 0.0f, out_a);
                const float out_g = std::clamp(pg_fg + gg * glow_a * inv_fa, 0.0f, out_a);
                const float out_b = std::clamp(pb_fg + gb * glow_a * inv_fa, 0.0f, out_a);

                out[y * w + x] = (uint32_t(out_a * 255.0f + 0.5f) << 24) |
                                 (uint32_t(out_r * 255.0f + 0.5f) << 16) |
                                 (uint32_t(out_g * 255.0f + 0.5f) << 8) |
                                 uint32_t(out_b * 255.0f + 0.5f);
            }
        }
    }
};

// Owned, click-through per-pixel-alpha popup that makes the real HexEn Windows icon
// dramatically protrude above the top-left of the HUD panel with a 44-facet glowing ruby crystal X
// whose caustic sweep velocity & direction directly track HUD movement and 2D Lucas-Kanade optical
// flow beneath the X (both in live games and on desktop/video behind the HUD!).
class PanelEmblem {
public:
    HWND window = nullptr;
    ~PanelEmblem() { destroy(); }

    void create(HWND parent, ScreenSpecularEnv* env_src) {
        owner_ = parent;
        env_ = env_src;
        QueryPerformanceFrequency(&qpc_freq_);
        QueryPerformanceCounter(&last_qpc_);
        WNDCLASSEXW wc{sizeof(wc)};
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpfnWndProc = proc;
        wc.lpszClassName = L"HexEnPanelEmblem";
        RegisterClassExW(&wc);
        window = CreateWindowExW(
            WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST,
            wc.lpszClassName, L"HexEn emblem", WS_POPUP,
            0, 0, 1, 1, owner_, nullptr, wc.hInstance, this);
        if (window) SetWindowDisplayAffinity(window, WDA_EXCLUDEFROMCAPTURE);
    }

    void destroy() {
        show(false);
        release_surface();
        release_desk_sampler();
        if (window) DestroyWindow(window);
        window = nullptr;
        owner_ = nullptr;
    }

    bool shown() const { return visible_; }

    // Exact screen rect of the top-left logo artwork (excluding the transparent outer shader glow gutter)
    // Used as the origin/target anchor for THE Loupe's unfold/fold animation!
    RECT art_screen_rect() const {
        if (width_ < 16 || height_ < 16) return {};
        return {pos_x_ + glow_pad_, pos_y_ + glow_pad_, pos_x_ + width_ - glow_pad_, pos_y_ + height_ - glow_pad_};
    }

    // Smoothly retract/restore the nested sheared-hex Loupe bezel inside the top-left logo
    // so visually there is only ONE Loupe ("THE Loupe") unfolding out of and back into the logo!
    void set_loupe_deployed(bool deployed) {
        const float target = deployed ? 1.0f : 0.0f;
        if (std::abs(loupe_target_ - target) < 0.01f) return;
        loupe_target_ = target;
        if (effect_active_) loupe_retract_ = target;
        if (window && visible_ && width_ >= 16) {
            render_and_commit(width_, height_, false);
        }
    }

    // When the full-screen neural effect is ON, extinguish all shaders, glow, and timers
    // on the X emblem (0.00% CPU overhead during gameplay); restore instantly when OFF!
    void set_effect_active(bool on) {
        if (effect_active_ == on) return;
        effect_active_ = on;
        if (on) {
            if (window) KillTimer(window, 1);
            vel_yaw_ = 0.0f; vel_pitch_ = 0.0f; motion_energy_ = 0.0f;
            loupe_retract_ = loupe_target_;
        } else {
            have_under_ref_ = false;
            have_desk_ref_ = false;
            QueryPerformanceCounter(&last_qpc_);
            last_drag_qpc_ = last_qpc_;
            last_move_qpc_ = last_qpc_;
            if (window && visible_) SetTimer(window, 1, 16, nullptr);
        }
        if (window && visible_ && width_ >= 16) {
            render_and_commit(width_, height_, false);
        }
    }

    void show(bool on) {
        if (!window || visible_ == on) return;
        visible_ = on;
        if (on) {
            ShowWindow(window, SW_SHOWNOACTIVATE);
            SetWindowDisplayAffinity(window, WDA_EXCLUDEFROMCAPTURE);
            last_env_gen_ = ~0u;
            have_under_ref_ = false;
            have_desk_ref_ = false;
            QueryPerformanceCounter(&last_qpc_);
            last_drag_qpc_ = last_qpc_;
            last_move_qpc_ = last_qpc_;
            last_render_qpc_ = {};
            if (!effect_active_) SetTimer(window, 1, 16, nullptr);
        } else {
            KillTimer(window, 1);
            ShowWindow(window, SW_HIDE);
        }
    }

    // Anchor the crisp emblem artwork at (art_ox, art_oy) of size (art_w x art_h), while expanding
    // the click-through per-pixel-alpha window outward by `glow_pad` on all 4 sides so the fiery X
    // bloom NEVER clips at any edge! Dragging the overlay drives reversible 1:1 optical parallax!
    void place(RECT owner_rc, int art_w, int art_h, int art_ox, int art_oy) {
        if (!window || !visible_ || art_w < 16 || art_h < 16) return;
        const int gpad = std::max(14, int(std::lround(float(art_h) * EmblemArt::kGlowFrac)));
        const int w_px = art_w + 2 * gpad;
        const int h_px = art_h + 2 * gpad;
        const int x = owner_rc.left + art_ox - gpad;
        const int y = owner_rc.top + art_oy - gpad;
        const bool size_changed = (w_px != width_ || h_px != height_ || gpad != glow_pad_);
        const bool pos_changed = (x != pos_x_ || y != pos_y_);
        const float dx = float(x - pos_x_);
        const float dy = float(y - pos_y_);
        const bool had_pos = (width_ >= 16);
        pos_x_ = x; pos_y_ = y;
        glow_pad_ = gpad;
        art_w_ = art_w;

        if (pos_changed && had_pos) {
            const float dist = std::hypot(dx, dy);
            if (dist > 0.25f && dist < 800.0f) {
                LARGE_INTEGER now{};
                QueryPerformanceCounter(&now);
                const float dt_move = (qpc_freq_.QuadPart > 0)
                    ? std::clamp(float(double(now.QuadPart - last_move_qpc_.QuadPart) / double(qpc_freq_.QuadPart)), 0.004f, 0.20f)
                    : 0.016f;
                last_move_qpc_ = now;
                last_drag_qpc_ = now;

                // Exact 1:1 reversible 3D reflection/refraction angle coupling: dragging the HUD smoothly
                // rotates the gem's 3D light dome & viewing parallax in lockstep with your hand!
                const float rad_per_px = 2.35f / std::max(44.0f, float(art_w));
                const float d_yaw = -dx * rad_per_px;
                const float d_pitch = -dy * rad_per_px;
                yaw_ += d_yaw;
                pitch_ += d_pitch;

                const float vy = std::clamp(d_yaw / dt_move, -14.0f, 14.0f);
                const float vp = std::clamp(d_pitch / dt_move, -14.0f, 14.0f);
                vel_yaw_ += (vy - vel_yaw_) * 0.55f;
                vel_pitch_ += (vp - vel_pitch_) * 0.55f;
                const float speed_norm = std::clamp(std::hypot(vy, vp) * 0.25f, 0.08f, 1.25f);
                motion_energy_ = std::max(motion_energy_ * 0.75f, speed_norm);
                have_desk_ref_ = false;
            }
        }

        if (size_changed || last_env_gen_ == ~0u) {
            render_and_commit(w_px, h_px, true);
        } else if (pos_changed) {
            if (effect_active_) {
                SetWindowPos(window, nullptr, x, y, 0, 0, SWP_NOACTIVATE | SWP_NOSIZE | SWP_NOZORDER);
                return;
            }
            LARGE_INTEGER now{};
            QueryPerformanceCounter(&now);
            const double since_ms = (qpc_freq_.QuadPart > 0)
                ? (double(now.QuadPart - last_render_qpc_.QuadPart) * 1000.0 / double(qpc_freq_.QuadPart))
                : 16.0;
            if (since_ms >= 14.0) {
                render_and_commit(width_, height_, true);
            } else {
                SetWindowPos(window, nullptr, x, y, 0, 0, SWP_NOACTIVATE | SWP_NOSIZE | SWP_NOZORDER);
            }
        }
    }

    void refresh_speculars() {
        if (!window || !visible_ || width_ < 16 || effect_active_) return;
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        float dt = (qpc_freq_.QuadPart > 0)
            ? float(double(now.QuadPart - last_qpc_.QuadPart) / double(qpc_freq_.QuadPart))
            : 0.016f;
        last_qpc_ = now;
        dt = std::clamp(dt, 0.004f, 0.08f);

        const auto env_snap = env_ ? env_->read() : ScreenSpecularEnv::Snapshot{};
        const auto spos = compute_screen_pos(width_, height_);
        const double drag_age_ms = (qpc_freq_.QuadPart > 0)
            ? (double(now.QuadPart - last_drag_qpc_.QuadPart) * 1000.0 / double(qpc_freq_.QuadPart))
            : 200.0;

        if (env_snap.live) {
            if (env_snap.generation != last_env_gen_ && drag_age_ms > 60.0) {
                sample_live_under_x_flow(env_snap, spos);
            }
        } else {
            const uint32_t desk_stride = (motion_energy_ > 0.06f) ? 2u : 5u;
            if ((++desk_div_ % desk_stride) == 0u && drag_age_ms > 70.0) {
                sample_desktop_under_x_flow();
            }
        }

        const bool retract_anim = std::abs(loupe_retract_ - loupe_target_) > 0.005f;
        if (retract_anim) {
            const float step = std::min(1.0f, dt * 8.5f);
            loupe_retract_ += (loupe_target_ - loupe_retract_) * step;
            if (std::abs(loupe_retract_ - loupe_target_) < 0.01f) loupe_retract_ = loupe_target_;
        }

        const bool active_motion = retract_anim || (motion_energy_ > 0.03f || std::hypot(vel_yaw_, vel_pitch_) > 0.04f);
        if (active_motion) {
            pulse_ += dt * (0.9f + 0.7f * motion_energy_);
            if (drag_age_ms > 35.0) {
                yaw_ += vel_yaw_ * dt;
                pitch_ += vel_pitch_ * dt;
            }
            const float damp_v = std::exp(-dt * 12.0f); // ~58 ms half-life: stops crisp right with your hand/video!
            const float damp_e = std::exp(-dt * 5.8f);  // ~120 ms settle back to calm jewel idle
            vel_yaw_ *= damp_v;
            vel_pitch_ *= damp_v;
            motion_energy_ *= damp_e;
            if (std::hypot(vel_yaw_, vel_pitch_) < 0.025f) { vel_yaw_ = 0.0f; vel_pitch_ = 0.0f; }
            if (motion_energy_ < 0.03f) motion_energy_ = 0.0f;
            idle_div_ = 0;
        } else {
            if ((++idle_div_ % 7u) != 0u) return;
            pulse_ += 0.08f;
            yaw_ += 0.0045f;
        }
        constexpr float kTwoPi = 6.2831853f;
        if (pulse_ > kTwoPi) pulse_ -= kTwoPi;
        if (yaw_ > kTwoPi * 4.0f || yaw_ < -kTwoPi * 4.0f) yaw_ -= std::floor(yaw_ / kTwoPi) * kTwoPi;
        if (pitch_ > kTwoPi * 4.0f || pitch_ < -kTwoPi * 4.0f) pitch_ -= std::floor(pitch_ / kTwoPi) * kTwoPi;
        last_env_gen_ = env_snap.generation;
        render_and_commit(width_, height_, false);
    }

private:
    static constexpr int kDeskN = 64;   // Crisp 64x64 live under-X refraction patch on desktop/video!
    static constexpr int kFlowN = 24;   // 24x24 optical-flow downsample grid for clean Lucas-Kanade!

    void release_surface() {
        if (prior_bmp_) SelectObject(dc_, prior_bmp_);
        if (bmp_) DeleteObject(bmp_);
        if (dc_) DeleteDC(dc_);
        prior_bmp_ = nullptr; bmp_ = nullptr; dc_ = nullptr; pixels_ = nullptr;
        width_ = height_ = 0;
    }

    void release_desk_sampler() {
        if (desk_prior_bmp_) SelectObject(desk_dc_, desk_prior_bmp_);
        if (desk_bmp_) DeleteObject(desk_bmp_);
        if (desk_dc_) DeleteDC(desk_dc_);
        desk_prior_bmp_ = nullptr; desk_bmp_ = nullptr; desk_dc_ = nullptr; desk_px_ = nullptr;
    }

    void apply_under_x_flow(float vx_widths, float vy_widths, float flux, float dt_sec, float flux_thresh) {
        const float flow_dist = std::hypot(vx_widths, vy_widths);
        float d_yaw = 0.0f, d_pitch = 0.0f;
        if (flow_dist > 0.008f) {
            d_yaw = std::clamp(vx_widths * 2.20f, -0.75f, 0.75f);
            d_pitch = std::clamp(vy_widths * 2.20f, -0.75f, 0.75f);
        } else if (flux > flux_thresh) {
            d_yaw = std::clamp((flux - flux_thresh) * 1.45f, 0.0f, 0.45f);
            d_pitch = d_yaw * 0.35f;
        }
        const float d_mag = std::hypot(d_yaw, d_pitch);
        if (d_mag > 0.004f) {
            yaw_ += d_yaw * 0.55f;
            pitch_ += d_pitch * 0.55f;
            const float inv_dt = 1.0f / std::max(0.016f, dt_sec);
            const float vy = std::clamp(d_yaw * inv_dt, -12.0f, 12.0f);
            const float vp = std::clamp(d_pitch * inv_dt, -12.0f, 12.0f);
            vel_yaw_ += (vy - vel_yaw_) * 0.65f;
            vel_pitch_ += (vp - vel_pitch_) * 0.65f;
            const float speed_e = std::clamp(std::hypot(vy, vp) * 0.25f + std::max(0.0f, flux - flux_thresh) * 3.2f, 0.08f, 1.25f);
            motion_energy_ = std::max(motion_energy_ * 0.72f, speed_e);
        }
    }

    static void lucas_kanade_flow(const float* prev, const float* cur, int N,
                                  float& out_vx, float& out_vy, float& out_flux) {
        double sxx = 0.0, sxy = 0.0, syy = 0.0, sxt = 0.0, syt = 0.0, fsum = 0.0;
        int cnt = 0;
        for (int y = 1; y < N - 1; ++y) {
            for (int x = 1; x < N - 1; ++x) {
                const int i = y * N + x;
                const float ix = 0.25f * ((cur[i + 1] - cur[i - 1]) + (prev[i + 1] - prev[i - 1]));
                const float iy = 0.25f * ((cur[i + N] - cur[i - N]) + (prev[i + N] - prev[i - N]));
                const float it = cur[i] - prev[i];
                fsum += std::abs(it);
                ++cnt;
                if (std::abs(it) < 0.006f) continue;
                sxx += double(ix) * ix;
                sxy += double(ix) * iy;
                syy += double(iy) * iy;
                sxt += double(ix) * it;
                syt += double(iy) * it;
            }
        }
        out_flux = (cnt > 0) ? float(fsum / double(cnt)) : 0.0f;
        const double reg = 0.015 * double(std::max(1, cnt)) * 0.04;
        const double a = sxx + reg, c = syy + reg;
        const double det = a * c - sxy * sxy;
        if (det > 1e-6 && out_flux > 0.008f) {
            out_vx = std::clamp(float((-c * sxt + sxy * syt) / det), -3.5f, 3.5f);
            out_vy = std::clamp(float((sxy * sxt - a * syt) / det), -3.5f, 3.5f);
        } else {
            out_vx = 0.0f; out_vy = 0.0f;
        }
    }

    void sample_live_under_x_flow(const ScreenSpecularEnv::Snapshot& snap, const EmblemArt::ScreenPos& spos) {
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        const float dt_s = (have_under_ref_ && qpc_freq_.QuadPart > 0)
            ? std::clamp(float(double(now.QuadPart - last_under_qpc_.QuadPart) / double(qpc_freq_.QuadPart)), 0.016f, 0.25f)
            : 0.033f;
        last_under_qpc_ = now;

        const float step_u = std::max(1.0f / float(ScreenSpecularEnv::kMapW - 1), spos.du * 0.50f);
        const float step_v = std::max(1.0f / float(ScreenSpecularEnv::kMapH - 1), spos.dv * 0.50f);
        std::array<float, 25> cur{};
        for (int gy = 0; gy < 5; ++gy) {
            const float v = std::clamp(spos.v + (float(gy) - 2.0f) * step_v, 0.0f, 1.0f);
            for (int gx = 0; gx < 5; ++gx) {
                const float u = std::clamp(spos.u + (float(gx) - 2.0f) * step_u, 0.0f, 1.0f);
                float r = 0, g = 0, b = 0;
                snap.sample_map(u, v, r, g, b);
                cur[gy * 5 + gx] = 0.299f * r + 0.587f * g + 0.114f * b;
            }
        }
        if (have_under_ref_) {
            float vx = 0, vy = 0, flux = 0;
            lucas_kanade_flow(prev_under_.data(), cur.data(), 5, vx, vy, flux);
            const float ux_to_widths = step_u / std::max(0.02f, spos.du);
            const float uy_to_widths = step_v / std::max(0.02f, spos.dv);
            apply_under_x_flow(vx * ux_to_widths, vy * uy_to_widths, flux, dt_s, 0.018f);
        }
        prev_under_ = cur;
        have_under_ref_ = true;
    }

    bool capture_desktop_under_x() {
        if (!window || width_ < 16 || height_ < 16) return false;
        if (owner_ && IsIconic(owner_)) return false;
        // Never poke GDI GetDC(nullptr) while a Direct3D Exclusive Fullscreen game owns the display!
        QUERY_USER_NOTIFICATION_STATE quns = QUNS_ACCEPTS_NOTIFICATIONS;
        if (SUCCEEDED(SHQueryUserNotificationState(&quns)) && quns == QUNS_RUNNING_D3D_FULL_SCREEN) {
            return false;
        }
        if (!desk_dc_) {
            desk_dc_ = CreateCompatibleDC(nullptr);
            if (!desk_dc_) return false;
            BITMAPINFO bi{};
            bi.bmiHeader = {sizeof(BITMAPINFOHEADER), kDeskN, -kDeskN, 1, 32, BI_RGB};
            void* p = nullptr;
            desk_bmp_ = CreateDIBSection(desk_dc_, &bi, DIB_RGB_COLORS, &p, nullptr, 0);
            if (!desk_bmp_) { release_desk_sampler(); return false; }
            desk_px_ = static_cast<uint32_t*>(p);
            desk_prior_bmp_ = SelectObject(desk_dc_, desk_bmp_);
        }
        HDC sdc = GetDC(nullptr);
        if (!sdc) return false;
        SetStretchBltMode(desk_dc_, COLORONCOLOR);
        const BOOL ok = StretchBlt(desk_dc_, 0, 0, kDeskN, kDeskN, sdc, pos_x_, pos_y_, width_, height_, SRCCOPY);
        ReleaseDC(nullptr, sdc);
        return ok != FALSE && desk_px_ != nullptr;
    }

    void sample_desktop_under_x_flow() {
        if (!capture_desktop_under_x()) return;

        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        const float dt_s = (have_desk_ref_ && qpc_freq_.QuadPart > 0)
            ? std::clamp(float(double(now.QuadPart - last_desk_qpc_.QuadPart) / double(qpc_freq_.QuadPart)), 0.025f, 0.25f)
            : 0.064f;
        last_desk_qpc_ = now;

        float best_l = -1.0f, pr = 0.80f, pg = 0.88f, pb = 1.0f, px = 0.42f, py = -0.52f;
        constexpr float inv255 = 1.0f / 255.0f;
        std::array<float, kFlowN * kFlowN> cur{};
        for (int y = 0; y < kFlowN; ++y) {
            const int sy = (y * kDeskN) / kFlowN;
            const float ny = (float(y) + 0.5f) * (2.0f / float(kFlowN)) - 1.0f;
            for (int x = 0; x < kFlowN; ++x) {
                const int sx = (x * kDeskN) / kFlowN;
                const float nx = (float(x) + 0.5f) * (2.0f / float(kFlowN)) - 1.0f;
                const uint32_t c = desk_px_[sy * kDeskN + sx];
                const float b = float(c & 255) * inv255;
                const float g = float((c >> 8) & 255) * inv255;
                const float r = float((c >> 16) & 255) * inv255;
                const float l = 0.299f * r + 0.587f * g + 0.114f * b;
                cur[y * kFlowN + x] = l;
                if (l > best_l) { best_l = l; pr = r; pg = g; pb = b; px = nx; py = ny; }
            }
        }
        if (have_desk_ref_) {
            float vx = 0, vy = 0, flux = 0;
            lucas_kanade_flow(prev_desk_.data(), cur.data(), kFlowN, vx, vy, flux);
            const float cell_to_widths = float(width_) / (float(kFlowN) * std::max(44.0f, float(art_w_)));
            apply_under_x_flow(vx * cell_to_widths, vy * cell_to_widths, flux, dt_s, 0.020f);
        }
        prev_desk_ = cur;
        have_desk_ref_ = true;

        ScreenSpecularEnv::boost_specular_tint(pr, pg, pb);
        const float a = desk_snap_.live ? 0.28f : 1.0f;
        desk_snap_.peak_r += (pr - desk_snap_.peak_r) * a;
        desk_snap_.peak_g += (pg - desk_snap_.peak_g) * a;
        desk_snap_.peak_b += (pb - desk_snap_.peak_b) * a;
        desk_snap_.peak_x += (px - desk_snap_.peak_x) * a;
        desk_snap_.peak_y += (py - desk_snap_.peak_y) * a;
        desk_snap_.peak_strength += (std::clamp(best_l * 1.05f, 0.25f, 1.0f) - desk_snap_.peak_strength) * a;
        for (int my = 0; my < ScreenSpecularEnv::kMapH; ++my) {
            const int sy2 = (my * kDeskN) / ScreenSpecularEnv::kMapH;
            for (int mx = 0; mx < ScreenSpecularEnv::kMapW; ++mx) {
                const int sx2 = (mx * kDeskN) / ScreenSpecularEnv::kMapW;
                const uint32_t c = desk_px_[sy2 * kDeskN + sx2];
                const size_t mi = (size_t(my) * ScreenSpecularEnv::kMapW + size_t(mx)) * 3u;
                desk_snap_.env_map[mi + 0] = uint8_t((c >> 16) & 255);
                desk_snap_.env_map[mi + 1] = uint8_t((c >> 8) & 255);
                desk_snap_.env_map[mi + 2] = uint8_t(c & 255);
            }
        }
        desk_snap_.live = true;
    }

    EmblemArt::ScreenPos compute_screen_pos(int w, int h) const {
        EmblemArt::ScreenPos spos = EmblemArt::ScreenPos::fallback();
        MONITORINFO mi{sizeof(mi)};
        if (window && GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &mi)) {
            const float mw = std::max(1.0f, float(mi.rcMonitor.right - mi.rcMonitor.left));
            const float mh = std::max(1.0f, float(mi.rcMonitor.bottom - mi.rcMonitor.top));
            spos.u = std::clamp((float(pos_x_ - mi.rcMonitor.left) + float(w) * 0.5f) / mw, 0.0f, 1.0f);
            spos.v = std::clamp((float(pos_y_ - mi.rcMonitor.top) + float(h) * 0.5f) / mh, 0.0f, 1.0f);
            spos.du = std::clamp(float(w - 2 * glow_pad_) / mw, 0.02f, 0.35f);
            spos.dv = std::clamp(float(h - 2 * glow_pad_) / mh, 0.02f, 0.35f);
        }
        return spos;
    }

    void render_and_commit(int w, int h, bool move_pos) {
        if (w != width_ || h != height_ || !bmp_) {
            release_surface();
            dc_ = CreateCompatibleDC(nullptr);
            if (!dc_) return;
            BITMAPINFO bi{};
            bi.bmiHeader = {sizeof(BITMAPINFOHEADER), w, -h, 1, 32, BI_RGB};
            void* p = nullptr;
            bmp_ = CreateDIBSection(dc_, &bi, DIB_RGB_COLORS, &p, nullptr, 0);
            if (!bmp_) { release_surface(); return; }
            pixels_ = static_cast<uint32_t*>(p);
            prior_bmp_ = SelectObject(dc_, bmp_);
            width_ = w; height_ = h;
        }
        auto snap = (!effect_active_ && env_) ? env_->read() : ScreenSpecularEnv::Snapshot{};
        last_env_gen_ = snap.generation;
        const auto mon_pos = compute_screen_pos(w, h);
        if (!effect_active_) {
            if (env_) env_->set_under_target(mon_pos.u, mon_pos.v, mon_pos.du, mon_pos.dv);
            if (!snap.live && (move_pos || !desk_px_)) {
                capture_desktop_under_x();
            }
        }
        const bool using_desk = (!effect_active_ && !snap.live && desk_snap_.live);
        const auto& active_env = using_desk ? desk_snap_ : snap;
        const EmblemArt::ScreenPos spos = using_desk
            ? EmblemArt::ScreenPos{0.5f, 0.5f, 0.72f, 0.72f}
            : mon_pos;
        const EmblemArt::SweepState sw{
            yaw_, pitch_,
            0.10f + motion_energy_,
            loupe_retract_,
            effect_active_
        };
        EmblemArt::UnderPatch up{};
        const EmblemArt::UnderPatch* up_ptr = nullptr;
        if (!effect_active_ && !snap.live && desk_px_) {
            up = {desk_px_, kDeskN, kDeskN};
            up_ptr = &up;
        }
        EmblemArt::render(pixels_, w, h, active_env, pulse_, glow_pad_, spos, sw, up_ptr);
        QueryPerformanceCounter(&last_render_qpc_);
        SIZE sz{w, h};
        POINT src{};
        POINT dst{pos_x_, pos_y_};
        BLENDFUNCTION bf{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
        UpdateLayeredWindow(window, nullptr, move_pos ? &dst : nullptr, &sz, dc_, &src, 0, &bf, ULW_ALPHA);
    }

    static LRESULT CALLBACK proc(HWND win, UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == WM_NCCREATE) {
            SetWindowLongPtrW(win, GWLP_USERDATA,
                reinterpret_cast<LONG_PTR>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams));
        }
        auto* self = reinterpret_cast<PanelEmblem*>(GetWindowLongPtrW(win, GWLP_USERDATA));
        if (!self) return DefWindowProcW(win, msg, wp, lp);
        if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
        if (msg == WM_TIMER && wp == 1) { self->refresh_speculars(); return 0; }
        return DefWindowProcW(win, msg, wp, lp);
    }

    HWND owner_ = nullptr;
    ScreenSpecularEnv* env_ = nullptr;
    HDC dc_ = nullptr;
    HBITMAP bmp_ = nullptr;
    HGDIOBJ prior_bmp_ = nullptr;
    uint32_t* pixels_ = nullptr;
    int width_ = 0, height_ = 0;
    int art_w_ = 116;
    int pos_x_ = 0, pos_y_ = 0;
    int glow_pad_ = 16;
    bool visible_ = false;
    bool effect_active_ = false;
    uint32_t last_env_gen_ = ~0u;
    uint32_t idle_div_ = 0;
    uint32_t desk_div_ = 0;
    float pulse_ = 0.0f;
    float yaw_ = -0.22f;
    float pitch_ = 0.08f;
    float vel_yaw_ = 0.0f;
    float vel_pitch_ = 0.0f;
    float motion_energy_ = 0.0f;
    float loupe_retract_ = 0.0f;
    float loupe_target_ = 0.0f;
    LARGE_INTEGER qpc_freq_{}, last_qpc_{}, last_drag_qpc_{}, last_move_qpc_{};
    LARGE_INTEGER last_render_qpc_{}, last_under_qpc_{}, last_desk_qpc_{};
    bool have_under_ref_ = false;
    std::array<float, 25> prev_under_{};
    HDC desk_dc_ = nullptr;
    HBITMAP desk_bmp_ = nullptr;
    HGDIOBJ desk_prior_bmp_ = nullptr;
    uint32_t* desk_px_ = nullptr;
    bool have_desk_ref_ = false;
    std::array<float, kFlowN * kFlowN> prev_desk_{};
    ScreenSpecularEnv::Snapshot desk_snap_{};
};

// The bezel uses just the flame plume from the wordmark. The glass and
// specular highlights support both exact 1:1 mode (unit tests) and exaggerated
// real-lens convex refraction + RGB chromatic dispersion + dynamic screen speculars.
struct LensArt : LensShape {
    static constexpr int texture_w = 346, texture_h = 396;
    static constexpr int kBevelFacets = 18; // 6 straight hex edges x 3 unbroken smooth flat step tiers
    struct Band { int y, begin, end; };
    struct OpticalEntry {
        int16_t dx_q6 = 0, dy_q6 = 0; // Q6 (1/64 px!) signed offset from (x,y) -> 4x finer subpixel quality
        int8_t disp_x_q3 = 0, disp_y_q3 = 0; // Q3 (1/8 px) radial chromatic dispersion (R = -disp, B = +disp)
        uint8_t dome_glint = 0;       // curved top dome specular weight
        uint8_t edge_dark = 0;        // subtle glass thickness depth + inner optical meniscus near bevel rim
    };
    static_assert(sizeof(OpticalEntry) == 8, "OpticalEntry must stay 8-byte aligned");
    struct BevelGemPixel {
        uint16_t x, y;
        uint8_t facet_id;             // 0..17: (edge 0..5) * 3 + (tier 0..2), zero triangle subdivision!
        uint8_t edge_flash;           // Razor 6-corner miter & continuous bevel crease catchlight (0..255)
        uint8_t cov;                  // Outer/inner anti-aliased crystal bevel coverage (0..255)
        uint8_t depth_t;              // Position across bevel (0 = outer lip, 255 = inner lens)
    };
    struct BakedCache {
        int w = 0, h = 0;
        bool artwork = false;
        std::vector<uint32_t> backing;
        std::vector<Band> bands;
        std::vector<OpticalEntry> opt; // indexed y*w+x for inside pixels
        std::vector<BevelGemPixel> bevel_gems;
        std::array<EmblemArt::Vec3, kBevelFacets> facet_fn{};
        std::array<EmblemArt::Vec3, kBevelFacets> facet_pn{};
    };

    std::vector<uint32_t> backing;
    std::vector<Band> bands;
    std::vector<OpticalEntry> opt_lut;
    std::vector<BevelGemPixel> bevel_gems;
    std::array<EmblemArt::Vec3, kBevelFacets> facet_fn{};
    std::array<EmblemArt::Vec3, kBevelFacets> facet_pn{};
    RECT last_live_area_{};
    uint32_t* last_out_ptr_ = nullptr;
    bool last_was_dormant_ = false;
    int width = 0, height = 0;
    bool artwork = false;

    static bool load(uint32_t* pixels) {
        struct Apartment {
            HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
            ~Apartment() { if (SUCCEEDED(hr)) CoUninitialize(); }
        } apartment;
        using Microsoft::WRL::ComPtr;
        ComPtr<IWICImagingFactory> factory;
        ComPtr<IWICBitmapDecoder> decoder;
        ComPtr<IWICStream> stream;
        ComPtr<IWICBitmapFrameDecode> frame;
        ComPtr<IWICFormatConverter> format;
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                    IID_PPV_ARGS(factory.GetAddressOf())))) return false;
        auto module = GetModuleHandleW(nullptr);
        auto resource = FindResourceW(module, MAKEINTRESOURCEW(102), MAKEINTRESOURCEW(10));
        if (resource) {
            auto data = static_cast<BYTE*>(LockResource(LoadResource(module, resource)));
            if (!data || FAILED(factory->CreateStream(&stream)) ||
                FAILED(stream->InitializeFromMemory(data, SizeofResource(module, resource))) ||
                FAILED(factory->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnLoad, &decoder)))
                return false;
        }
#ifdef HEXEN_PANEL_TESTS
        else if (FAILED(factory->CreateDecoderFromFilename(L"docs\\images\\hexen_logo_wordmark.png",
                   nullptr, GENERIC_READ, WICDecodeMetadataCacheOnLoad, &decoder))) return false;
#else
        else return false;
#endif
        WICRect crop{968, 60, texture_w, texture_h};
        if (FAILED(decoder->GetFrame(0, &frame)) || FAILED(factory->CreateFormatConverter(&format)) ||
            FAILED(format->Initialize(frame.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone,
                   nullptr, 0., WICBitmapPaletteTypeCustom))) return false;
        return SUCCEEDED(format->CopyPixels(&crop, texture_w * 4, texture_w * texture_h * 4, reinterpret_cast<BYTE*>(pixels)));
    }
    static uint32_t mix(uint32_t a, uint32_t b, float t) {
        const unsigned weight = unsigned(std::clamp(t, 0.f, 1.f) * 256.f + .5f);
        constexpr uint32_t mask = 0x00ff00ff;
        auto pair = [&](int k) {
            return ((((a >> k) & mask) * (256 - weight) + ((b >> k) & mask) * weight + 0x00800080) >> 8) & mask;
        };
        return pair(0) | (pair(8) << 8);
    }
    static std::vector<uint32_t> load_flame_texture() {
        std::vector<uint32_t> tex(texture_w * texture_h);
        if (!load(tex.data())) return {};
        for (int i = 0; i < texture_w * texture_h; ++i) {
            const unsigned c = tex[i];
            const int red = (c >> 16) & 255, green = (c >> 8) & 255, blue = c & 255;
            const int a = std::clamp(std::min({red - 6, red - green + 12, red - blue - 8}) * 12, 0, 255);
            tex[i] = attenuate((std::min(255u, unsigned(red * 2)) << 24) | (c & 0xffffff), a);
        }
        return tex;
    }
    void flames(int sw, int sh, const uint32_t* tex) {
        const int cx = sw / 2, cy = sh / 2, r = radiusFor(sw) + 3;
        const float hh = float(Hex::height(r));
        if (cx <= r || cy <= hh) return;
        auto sample = [&](float u, float v) {
            u = std::clamp(u - 968, 0.f, float(texture_w - 2));
            v = std::clamp(v - 60, 0.f, float(texture_h - 2));
            const uint32_t* p = tex + int(v) * texture_w + int(u);
            return mix(mix(p[0], p[1], u - int(u)), mix(p[texture_w], p[texture_w + 1], u - int(u)), v - int(v));
        };
        for (int y = 0; y < sh; ++y) for (int sign : {-1, 1}) {
            const float dy = float(sign * (y - cy)), t = std::clamp(dy / hh, -1.f, 1.f);
            const float side = r * (1.f - std::max((1.f / 3 + t) / 3, (-t - 1.f / 3) / 4));
            const float sy = std::abs(dy) <= hh ? 267 + 120 * t :
                dy < 0 ? 147 - 82 * (-dy - hh) / (cy - hh) : 387 + 68 * (dy - hh) / (cy - hh);
            const float edge = sy <= 225 ? 1186 + std::max(0.f, sy - 147) * 42 / 78 :
                                           1228 - std::min(162.f, sy - 225) * 111 / 162;
            const float stretch = (1306 - edge) / (cx - side);
            const int from = std::abs(dy) <= hh ? std::max(1, int(side) - 3) : 1;
            for (int dx = from; dx < cx; ++dx) {
                const int x = cx + sign * dx;
                const float sx = dx < side ? 968 + dx * (edge + 4 - 968) / side : edge + 4 + (dx - side) * stretch;
                auto color = sample(sx, sy);
                if (stretch > 1.5f && dx >= side)
                    color = mix(sample(sx - stretch * .25f, sy), sample(sx + stretch * .25f, sy), .5f);
                const int fade = std::min({x, sw - 1 - x, y, sh - 1 - y, 10});
                backing[y * sw + x] = attenuate(color, unsigned(255 * fade * std::min(1.f, 4.f * dx / sw) / 10));
            }
        }
    }

    // 2-slot static LRU cache so toggling 1x <-> 2.5x has 0.00 ms re-bake stutter forever!
    static std::array<BakedCache, 2>& cache_slots() {
        static std::array<BakedCache, 2> slots;
        return slots;
    }

    void prepare(int sw, int sh) {
        if (width == sw && height == sh) return;
        last_live_area_ = {};
        last_out_ptr_ = nullptr;
        last_was_dormant_ = false;
        auto& slots = cache_slots();
        for (auto& s : slots) {
            if (s.w == sw && s.h == sh) {
                width = sw; height = sh;
                artwork = s.artwork;
                backing = s.backing;
                bands = s.bands;
                opt_lut = s.opt;
                bevel_gems = s.bevel_gems;
                facet_fn = s.facet_fn;
                facet_pn = s.facet_pn;
                return;
            }
        }
        width = sw; height = sh;
        backing.assign(size_t(sw) * size_t(sh), 0);
        static const auto plume = load_flame_texture();
        artwork = !plume.empty();
        if (artwork) flames(sw, sh, plume.data());
        finish(sw, sh);
        build_optical_lut(sw, sh);

        // Save into LRU cache (evict slot 1, shift slot 0 -> 1)
        slots[1] = std::move(slots[0]);
        slots[0] = {sw, sh, artwork, backing, bands, opt_lut, bevel_gems, facet_fn, facet_pn};
    }

    bool unchanged(const LensFeed::Sample& a, const LensFeed::Sample& b) const {
        if (!width || !height || !a.pixels || !b.pixels || !EqualRect(&a.area, &b.area)) return false;
        const int r = radiusFor(width);
        const int rows = a.area.bottom - a.area.top;
        for (int i = 0; i < rows; ++i) {
            const int y = a.area.top + (rows / 2 + i) % rows;
            auto s = face(width / 2, y - height / 2, r);
            const int x = std::max(s.left, int(a.area.left));
            const int end = std::min(s.right + 1, int(a.area.right));
            if (x < end && std::memcmp(a.row(x, y), b.row(x, y), size_t(end - x) * 4)) return false;
        }
        return true;
    }

    static void blend(uint32_t* dst, const uint32_t* ink, const uint8_t* raw, int n) {
#if defined(__ARM_NEON) || defined(__aarch64__)
        for (; n >= 8; n -= 8, dst += 8, ink += 8, raw += 32) {
            auto src = vld4_u8(reinterpret_cast<const uint8_t*>(ink));
            auto bg = vld4_u8(raw);
            bg.val[3] = vdup_n_u8(255);
            const auto inv = vmvn_u8(src.val[3]);
            for (int c = 0; c < 3; ++c) {
                auto v = vmlal_u8(vdupq_n_u16(128), bg.val[c], inv);
                bg.val[c] = vadd_u8(src.val[c], vshrn_n_u16(vsraq_n_u16(v, v, 8), 8));
            }
            vst4_u8(reinterpret_cast<uint8_t*>(dst), bg);
        }
#endif
        while (n-- > 0) {
            uint32_t pixel;
            std::memcpy(&pixel, raw, 4);
            *dst++ = over(*ink++, pixel | 0xff000000u);
            raw += 4;
        }
    }

    // Sample local perimeter pixels around the Loupe and blend with global screen lighting
    // so dragging the Loupe across torchlight / sky / foliage lights up its crystal rim immediately.
    static ScreenSpecularEnv::Snapshot local_lens_env(const LensFeed::Sample* live, int sw, int sh,
                                                      const ScreenSpecularEnv::Snapshot& global) {
        if (!live || !live->pixels || IsRectEmpty(&live->area)) return global;
        const int ax0 = live->area.left, ay0 = live->area.top;
        const int ax1 = live->area.right - 1, ay1 = live->area.bottom - 1;
        if (ax1 <= ax0 + 8 || ay1 <= ay0 + 8) return global;
        float tr = 0, tg = 0, tb = 0, br = 0, bg = 0, bb = 0;
        float lr = 0, lg = 0, lb = 0, rr = 0, rg = 0, rb = 0;
        float best_l = -1.f, pr = global.peak_r, pg = global.peak_g, pb = global.peak_b;
        float px = global.peak_x, py = global.peak_y;
        constexpr float inv255 = 1.0f / 255.0f;
        auto tap = [&](int x, int y, float& ar, float& ag, float& ab) {
            x = std::clamp(x, ax0, ax1);
            y = std::clamp(y, ay0, ay1);
            const uint8_t* p = live->row(x, y);
            const float b = p[0] * inv255, g = p[1] * inv255, r = p[2] * inv255;
            ar += r; ag += g; ab += b;
            const float lum = 0.2126f * r + 0.7152f * g + 0.0722f * b;
            if (lum > best_l) {
                best_l = lum; pr = r; pg = g; pb = b;
                px = (float(x) / std::max(1, sw)) * 2.0f - 1.0f;
                py = (float(y) / std::max(1, sh)) * 2.0f - 1.0f;
            }
        };
        const int cx = (ax0 + ax1) / 2, cy = (ay0 + ay1) / 2;
        const int dx = std::max(1, (ax1 - ax0) / 5), dy = std::max(1, (ay1 - ay0) / 5);
        for (int k = -1; k <= 1; ++k) {
            tap(cx + k * dx, ay0 + 4, tr, tg, tb);
            tap(cx + k * dx, ay1 - 4, br, bg, bb);
            tap(ax0 + 4, cy + k * dy, lr, lg, lb);
            tap(ax1 - 4, cy + k * dy, rr, rg, rb);
        }
        tr /= 3.f; tg /= 3.f; tb /= 3.f; br /= 3.f; bg /= 3.f; bb /= 3.f;
        lr /= 3.f; lg /= 3.f; lb /= 3.f; rr /= 3.f; rg /= 3.f; rb /= 3.f;
        ScreenSpecularEnv::boost_specular_tint(tr, tg, tb);
        ScreenSpecularEnv::boost_specular_tint(br, bg, bb);
        ScreenSpecularEnv::boost_specular_tint(lr, lg, lb);
        ScreenSpecularEnv::boost_specular_tint(rr, rg, rb);
        ScreenSpecularEnv::boost_specular_tint(pr, pg, pb);

        ScreenSpecularEnv::Snapshot s = global;
        const float lw = global.live ? 0.65f : 0.78f;
        auto mixv = [&](float& dst, float v) { dst = dst * (1.f - lw) + v * lw; };
        mixv(s.top_r, tr); mixv(s.top_g, tg); mixv(s.top_b, tb);
        mixv(s.bot_r, br); mixv(s.bot_g, bg); mixv(s.bot_b, bb);
        mixv(s.left_r, lr); mixv(s.left_g, lg); mixv(s.left_b, lb);
        mixv(s.right_r, rr); mixv(s.right_g, rg); mixv(s.right_b, rb);
        if (best_l > 0.35f) {
            mixv(s.peak_r, pr); mixv(s.peak_g, pg); mixv(s.peak_b, pb);
            mixv(s.peak_x, px); mixv(s.peak_y, py);
            s.peak_strength = std::max(s.peak_strength, std::clamp(best_l * 1.1f, 0.25f, 1.0f));
        }
        s.live = true;
        return s;
    }

    // Exact 1:1 draw (for unit tests) OR exaggerated convex optical lens + 3D multi-bounce faceted
    // crystal gem bevels showing a prismatically distorted version of what's directly beneath!
    // When dormant==true (effect ON), disables all optical/gem shaders and extinguishes the glow!
    void draw(uint32_t* out, int sw, int sh, const LensFeed::Sample* live, bool fresh = true,
              bool optical = false, const ScreenSpecularEnv::Snapshot* env_in = nullptr,
              float gleam = -2.0f, float yaw = -0.22f, float pitch = 0.08f, bool dormant = false) {
        if (sw < 80 || sh < 40) { std::fill_n(out, size_t(sw) * size_t(sh), 0u); return; }
        prepare(sw, sh);
        if (!optical) {
            if (fresh || !live) std::copy(backing.begin(), backing.end(), out);
            if (!live) return;
            auto band = bands.begin();
            const int cx = sw / 2, cy = sh / 2, radius = radiusFor(sw);
            for (int y = 0; y < sh; ++y) {
                const auto span = face(cx, y - cy, radius);
                if (span.right < span.left) continue;
                uint32_t* line = out + y * sw;
                const uint32_t* ink = backing.data() + y * sw;
                const int left = span.left, right = span.right + 1;
                int start = std::clamp(int(live->area.left), left, right);
                int end = std::clamp(int(live->area.right), start, right);
                if (y < live->area.top || y >= live->area.bottom) start = end = left;
                if (!fresh) {
                    std::copy(ink + left, ink + start, line + left);
                    std::copy(ink + end, ink + right, line + end);
                }
                auto clear_glass = [&](int first, int limit) {
                    if (first >= limit) return;
                    const auto* src = live->row(first, y);
                    for (int x = first; x < limit; ++x) {
                        uint32_t raw;
                        std::memcpy(&raw, src + (x - first) * 4, 4);
                        line[x] = raw | 0xff000000;
                    }
                };
                for (; band != bands.end() && band->y == y; ++band) {
                    const int first = std::max(start, band->begin);
                    const int limit = std::min(end, band->end);
                    if (first >= limit) continue;
                    clear_glass(start, first);
                    blend(line + first, ink + first, live->row(first, y), limit - first);
                    start = limit;
                }
                clear_glass(start, end);
            }
            return;
        }

        // === DORMANT / EFFECT-ON LOUPE: ZERO SHADERS, EXTINGUISHED UNLIT FRAME ===
        if (dormant) {
            last_was_dormant_ = true;
            const size_t total = size_t(sw) * size_t(sh);
            for (size_t i = 0; i < total; ++i) {
                const uint32_t p = backing[i];
                const uint32_t a = (p >> 24) & 255u;
                if (a < 8u) { out[i] = 0u; continue; }
                const uint32_t r = (p >> 16) & 255u, g = (p >> 8) & 255u, b = p & 255u;
                // Extinguish bright flame plumes outside the bevel while keeping an unlit charcoal bezel
                const uint32_t l = (r * 77u + g * 150u + b * 29u) >> 8;
                const uint32_t da = (a < 110u) ? ((a * 55u) >> 8) : a;
                const uint32_t dr = ((r * 35u + l * 65u) * da) / (255u * 290u);
                const uint32_t dg = ((g * 35u + l * 65u) * da) / (255u * 285u);
                const uint32_t db = ((b * 40u + l * 60u) * da) / (255u * 265u);
                out[i] = (da << 24) | (std::min(da, dr) << 16) | (std::min(da, dg) << 8) | std::min(da, db);
            }
            if (live && live->pixels && !IsRectEmpty(&live->area)) {
                const int cx0 = sw / 2, cy0 = sh / 2, rad = radiusFor(sw);
                for (int y = std::max(0, int(live->area.top)); y < std::min(sh, int(live->area.bottom)); ++y) {
                    const auto span = face(cx0, y - cy0, rad);
                    if (span.right < span.left) continue;
                    const int s = std::max(span.left, int(live->area.left));
                    const int e = std::min(span.right + 1, int(live->area.right));
                    if (s >= e) continue;
                    const uint8_t* src = live->row(s, y);
                    uint32_t* line = out + size_t(y) * size_t(sw);
                    for (int x = s; x < e; ++x) {
                        uint32_t raw;
                        std::memcpy(&raw, src + size_t(x - s) * 4u, 4);
                        line[x] = raw | 0xff000000u;
                    }
                }
            }
            return;
        }

        // === EXAGGERATED REAL-LENS + SMOOTH FLAT EMERALD-CUT GEM BEVELS (OPTIMIZED FOR 2.5x) ===
        bool has_live = (live && live->pixels && !IsRectEmpty(&live->area) &&
                         live->pitch > 0 &&
                         live->area.right > live->area.left + 1 && live->area.bottom > live->area.top + 1);
        const int ax0 = has_live ? int(live->area.left) : 0;
        const int ay0 = has_live ? int(live->area.top) : 0;
        const int ax1 = has_live ? int(live->area.right - 1) : 0;
        const int ay1 = has_live ? int(live->area.bottom - 1) : 0;
        if (has_live) {
            const size_t need_bytes = (live->origin + size_t(ay1 - ay0) * size_t(live->pitch) + size_t(ax1 - ax0) + 1u) * 4u;
            if (live->pixels->size() < need_bytes) has_live = false;
        }
        const RECT cur_area = has_live ? live->area : RECT{};
        // Skip the 5 MB full-backing copy on steady !fresh frames (only outer flame/bevel changes when area changes)
        if (fresh || last_was_dormant_ || out != last_out_ptr_ || !EqualRect(&cur_area, &last_live_area_)) {
            std::copy(backing.begin(), backing.end(), out);
            last_live_area_ = cur_area;
            last_out_ptr_ = out;
            last_was_dormant_ = false;
        }

        const ScreenSpecularEnv::Snapshot base_env = env_in ? *env_in : ScreenSpecularEnv::Snapshot{};
        const ScreenSpecularEnv::Snapshot env = local_lens_env(live, sw, sh, base_env);

        const int cx = sw / 2, cy = sh / 2, radius = radiusFor(sw);
        const float lx = env.peak_x, ly = env.peak_y;
        const float llen = std::sqrt(lx * lx + ly * ly + 0.64f);
        const float dlx = lx / llen, dly = ly / llen, dlz = 0.80f / llen;
        const int top_r = int(env.top_r * 255.f), top_g = int(env.top_g * 255.f), top_b = int(env.top_b * 255.f);
        const int bot_r = int(env.bot_r * 255.f), bot_g = int(env.bot_g * 255.f), bot_b = int(env.bot_b * 255.f);
        const int pk_r = int(env.peak_r * 255.f), pk_g = int(env.peak_g * 255.f), pk_b = int(env.peak_b * 255.f);
        const float pk_str = 0.45f + 0.75f * env.peak_strength;

        const uint8_t* base_px = has_live ? (live->pixels->data() + live->origin * 4u) : nullptr;
        const int pitch_px = has_live ? live->pitch : 0;
        const ptrdiff_t pitch_b = ptrdiff_t(pitch_px) * 4;
        const int max_ix = ax1 - 1;
        const int max_iy = ay1 - 1;

        // Exact rounded 12-bit Q6 (1/64 px) bilinear sampler — zero stepping or truncation banding!
        auto sample_ch_q6_clamped = [=](int x_q6, int y_q6, int ch) -> int {
            int ix = x_q6 >> 6, iy = y_q6 >> 6;
            int fx = x_q6 & 63, fy = y_q6 & 63;
            if (ix < ax0) { ix = ax0; fx = 0; } else if (ix > max_ix) { ix = max_ix; fx = 63; }
            if (iy < ay0) { iy = ay0; fy = 0; } else if (iy > max_iy) { iy = max_iy; fy = 63; }
            const uint8_t* r0 = base_px + ptrdiff_t(iy - ay0) * pitch_b + ptrdiff_t(ix - ax0) * 4 + ch;
            const uint8_t* r1 = r0 + pitch_b;
            const int a = int(r0[0]) * (64 - fx) + int(r0[4]) * fx;
            const int b = int(r1[0]) * (64 - fx) + int(r1[4]) * fx;
            return (a * (64 - fy) + b * fy + 2048) >> 12;
        };

        // 1. High-precision Q6 (1/64 px) exact-rounded convex optical dome inside the sheared-hex aperture!
        if (has_live) {
            const bool has_gleam = (gleam > -1.2f && gleam < 1.6f);
            const int sr_top = (top_r * 3 + pk_r) >> 2;
            const int sg_top = (top_g * 3 + pk_g) >> 2;
            const int sb_top = (top_b * 3 + pk_b) >> 2;
            const int dlx_q8 = int(std::lround(dlx * 256.0f));
            const int dly_q8 = int(std::lround(dly * 256.0f));
            const int dlz_term = int(std::lround(0.72f * dlz * 127.0f * 256.0f));
            constexpr int kNdlThresh = 23409; // 0.72 * 127 * 256
            const int sp_scale = int(std::lround(72.0f * pk_str));
            const float inv_r = 1.0f / float(std::max(1, radius));
            const int y_start = std::max(0, ay0);
            const int y_end = std::min(sh - 1, ay1);
            const int hh_ap = std::max(1, Hex::height(radius));
            // When live->area covers the full Loupe (the 99% on-screen case), every aperture ray stays
            // strictly inside [ax0..max_ix] x [ay0..max_iy] because LensShape margin >= 34 px!
            const bool fast_inbounds = (ax0 <= 16 && ay0 <= 16 && ax1 >= sw - 17 && ay1 >= sh - 17);

            auto sample_ch_q6_fast = [=](int x_q6, int y_q6, int ch) -> int {
                const int ix = x_q6 >> 6, iy = y_q6 >> 6;
                const int fx = x_q6 & 63, fy = y_q6 & 63;
                const uint8_t* r0 = base_px + ptrdiff_t(iy - ay0) * pitch_b + ptrdiff_t(ix - ax0) * 4 + ch;
                const uint8_t* r1 = r0 + pitch_b;
                const int a = int(r0[0]) * (64 - fx) + int(r0[4]) * fx;
                const int b = int(r1[0]) * (64 - fx) + int(r1[4]) * fx;
                return (a * (64 - fy) + b * fy + 2048) >> 12;
            };

            auto run_aperture_rows = [&](int row_begin, int row_end) {
                for (int y = row_begin; y < row_end; ++y) {
                    const auto span = face(cx, y - cy, radius);
                    if (span.right < span.left) continue;
                    const int left = std::max(span.left, ax0);
                    const int right = std::min(span.right + 1, ax1 + 1);
                    if (left >= right) continue;
                    uint32_t* line = out + size_t(y) * size_t(sw);
                    const OpticalEntry* orow = opt_lut.data() + size_t(y) * size_t(sw);
                    const float ny_gl = float(y - cy) * inv_r;
                    const int y_q6_base = y << 6;
                    // Hoist convex dome normal ny and linear nx slope per row (zero memory loads!)
                    const int row_ny = std::clamp(((y - cy) * 104) / hh_ap, -120, 120);
                    const int row_mid = (span.left + span.right) >> 1;
                    const int row_half_w = std::max(1, (span.right - span.left) >> 1);
                    const int row_nx_step = (104 * 256) / row_half_w; // Q8 nx step per pixel
                    const int row_ndl_base = row_ny * dly_q8 + dlz_term;
                    const int row_ca = (row_ny > 70) ? (((row_ny - 70) * 78) >> 7) : 0;
                    const int row_ca_r = (bot_r * row_ca) >> 10;
                    const int row_ca_g = (bot_g * row_ca) >> 10;
                    const int row_ca_b = (bot_b * row_ca) >> 10;

                    for (int x = left; x < right; ++x) {
                        const auto& oe = orow[x];
                        const int gx_q6 = (x << 6) + int(oe.dx_q6);
                        const int gy_q6 = y_q6_base + int(oe.dy_q6);
                        const int cur_nx = std::clamp(((x - row_mid) * row_nx_step) >> 8, -120, 120);
                        const int ndl_q15 = cur_nx * dlx_q8 + row_ndl_base;
                        int b_val, g_val, r_val;
                        if ((oe.disp_x_q3 | oe.disp_y_q3) == 0) {
                            int ix = gx_q6 >> 6, iy = gy_q6 >> 6;
                            int fx = gx_q6 & 63, fy = gy_q6 & 63;
                            if (!fast_inbounds) {
                                if (ix < ax0) { ix = ax0; fx = 0; } else if (ix > max_ix) { ix = max_ix; fx = 63; }
                                if (iy < ay0) { iy = ay0; fy = 0; } else if (iy > max_iy) { iy = max_iy; fy = 63; }
                            }
                            const uint8_t* r0 = base_px + ptrdiff_t(iy - ay0) * pitch_b + ptrdiff_t(ix - ax0) * 4;
                            const uint8_t* r1 = r0 + pitch_b;
                            const int ifx = 64 - fx, ify = 64 - fy;
                            const int w00 = ifx * ify, w10 = fx * ify, w01 = ifx * fy, w11 = fx * fy;
                            b_val = (int(r0[0]) * w00 + int(r0[4]) * w10 + int(r1[0]) * w01 + int(r1[4]) * w11 + 2048) >> 12;
                            g_val = (int(r0[1]) * w00 + int(r0[5]) * w10 + int(r1[1]) * w01 + int(r1[5]) * w11 + 2048) >> 12;
                            r_val = (int(r0[2]) * w00 + int(r0[6]) * w10 + int(r1[2]) * w01 + int(r1[6]) * w11 + 2048) >> 12;
                            if (!has_gleam && oe.edge_dark == 0 && oe.dome_glint == 0 && ndl_q15 <= kNdlThresh && row_ca == 0) {
                                line[x] = 0xff000000u | (uint32_t(r_val) << 16) | (uint32_t(g_val) << 8) | uint32_t(b_val);
                                continue;
                            }
                        } else {
                            const int dx_q6 = int(oe.disp_x_q3) << 3;
                            const int dy_q6 = int(oe.disp_y_q3) << 3;
                            if (fast_inbounds) {
                                r_val = sample_ch_q6_fast(gx_q6 - dx_q6, gy_q6 - dy_q6, 2);
                                g_val = sample_ch_q6_fast(gx_q6,         gy_q6,         1);
                                b_val = sample_ch_q6_fast(gx_q6 + dx_q6, gy_q6 + dy_q6, 0);
                            } else {
                                r_val = sample_ch_q6_clamped(gx_q6 - dx_q6, gy_q6 - dy_q6, 2);
                                g_val = sample_ch_q6_clamped(gx_q6,         gy_q6,         1);
                                b_val = sample_ch_q6_clamped(gx_q6 + dx_q6, gy_q6 + dy_q6, 0);
                            }
                        }

                        if (oe.edge_dark > 0) {
                            const int keep = 256 - int(oe.edge_dark);
                            r_val = (r_val * keep) >> 8;
                            g_val = (g_val * keep) >> 8;
                            b_val = (b_val * keep) >> 8;
                        }
                        if (oe.dome_glint > 0) {
                            const int dg = int(oe.dome_glint);
                            r_val = std::min(255, r_val + ((sr_top * dg) >> 10));
                            g_val = std::min(255, g_val + ((sg_top * dg) >> 10));
                            b_val = std::min(255, b_val + ((sb_top * dg) >> 10));
                        }
                        if (ndl_q15 > kNdlThresh) {
                            const int t_q8 = std::min(256, ((ndl_q15 - kNdlThresh) * 29) >> 10);
                            const int t3 = (t_q8 * t_q8 * t_q8) >> 16;
                            const int sp = (t3 * sp_scale) >> 8;
                            r_val = std::min(255, r_val + ((pk_r * sp) >> 8));
                            g_val = std::min(255, g_val + ((pk_g * sp) >> 8));
                            b_val = std::min(255, b_val + ((pk_b * sp) >> 8));
                        }
                        if (row_ca > 0) {
                            r_val = std::min(255, r_val + row_ca_r);
                            g_val = std::min(255, g_val + row_ca_g);
                            b_val = std::min(255, b_val + row_ca_b);
                        }
                        if (has_gleam) {
                            const float diag = float(x - cx) * inv_r * 0.72f + ny_gl * 0.55f;
                            const float gd = std::abs(diag - gleam);
                            if (gd < 0.24f) {
                                const float gt = 1.0f - gd * (1.0f / 0.24f);
                                const int ga = int(gt * gt * 125.0f);
                                r_val = std::min(255, r_val + ((pk_r * ga + 255 * ga) >> 9));
                                g_val = std::min(255, g_val + ((pk_g * ga + 255 * ga) >> 9));
                                b_val = std::min(255, b_val + ((pk_b * ga + 255 * ga) >> 9));
                            }
                        }

                        line[x] = 0xff000000u | (uint32_t(r_val) << 16) | (uint32_t(g_val) << 8) | uint32_t(b_val);
                    }
                }
            };

            const int total_rows = y_end - y_start + 1;
            if (sw * sh > 250000 && total_rows >= 64) {
                // Zero-lifecycle OS threadpool 4-way parallel fan-out for 1.5x & 2.5x Loupe (~3.5x faster!)
                struct SliceCtx {
                    decltype(run_aperture_rows)* fn;
                    int y0, y1, strips;
                    std::atomic<int> next{1};
                } ctx{&run_aperture_rows, y_start, y_end + 1, 4};
                auto tp_cb = [](PTP_CALLBACK_INSTANCE, PVOID p, PTP_WORK) {
                    auto* c = static_cast<SliceCtx*>(p);
                    const int id = c->next.fetch_add(1, std::memory_order_relaxed);
                    if (id >= c->strips) return;
                    const int span_r = c->y1 - c->y0;
                    const int r0 = c->y0 + (span_r * id) / c->strips;
                    const int r1 = c->y0 + (span_r * (id + 1)) / c->strips;
                    (*c->fn)(r0, r1);
                };
                if (PTP_WORK work = CreateThreadpoolWork(tp_cb, &ctx, nullptr)) {
                    for (int t = 1; t < ctx.strips; ++t) SubmitThreadpoolWork(work);
                    run_aperture_rows(y_start, y_start + total_rows / ctx.strips);
                    WaitForThreadpoolWorkCallbacks(work, FALSE);
                    CloseThreadpoolWork(work);
                } else {
                    run_aperture_rows(y_start, y_end + 1);
                }
            } else {
                run_aperture_rows(y_start, y_end + 1);
            }
        }

        // 2. Smooth Flat Emerald-Cut Crystal Gem Bevels (18 precomputed flat facet LUTs per frame!):
        //    Each of the 6 hex sides is ONE unbroken mirror-flat prism bar with clean outer/inner chamfers
        //    (zero repeating triangles!) and pure-integer RGB-dispersed live refraction (~60x faster at 2.5x!).
        const auto env_rot = EmblemArt::rot_yx(yaw, pitch);
        const float vx_tilt = std::sin(yaw) * 0.18f;
        const float vy_tilt = std::sin(pitch) * 0.14f;
        const float bevel_w = std::clamp(float(radius) * 0.105f, 10.0f, 38.0f);
        const float bend_primary = bevel_w * 1.45f;
        const float bend_tir = bevel_w * 2.15f;
        constexpr float kEtaR = 2.08f, kEtaG = 2.18f, kEtaB = 2.30f;

        struct FacetLut {
            int base_r, base_g, base_b;       // Q8 static Fresnel outer reflection + env transmission
            int pri_w[3];                     // Q8 primary live-pixel refraction weight (R, G, B)
            int tir_w[3];                     // Q8 pavilion TIR live-pixel weight (R, G, B)
            int pri_dx_q4[3], pri_dy_q4[3];   // Q4 RGB-dispersed primary refraction offset
            int tir_dx_q4[3], tir_dy_q4[3];   // Q4 RGB-dispersed TIR refraction offset
            int edge_gain_q8;                 // Q8 miter & continuous crease catchlight
            int sheen_r, sheen_g, sheen_b;    // Q8 subtle smooth perspective sheen along flat prism bar
        };
        std::array<FacetLut, kBevelFacets> fluts{};
        const EmblemArt::Vec3 ray_base = EmblemArt::vnorm({vx_tilt, vy_tilt, -1.0f});

        for (int f = 0; f < kBevelFacets; ++f) {
            const auto& front_n = facet_fn[size_t(f)];
            const auto& back_n  = facet_pn[size_t(f)];
            EmblemArt::Vec3 refl_out{}, refr[3]{};
            float rf[3]{};
            const float etas[3] = {kEtaR, kEtaG, kEtaB};
            for (int c = 0; c < 3; ++c) {
                EmblemArt::split_light(ray_base, front_n, 1.0f / etas[c], refl_out, refr[c], rf[c]);
            }
            const auto raw_outer = EmblemArt::sample_gem_env(env_rot.mul_t(refl_out), env);
            // Soft-compress blazing studio peaks so directly-lit flat crystal bars still reveal refracted detail
            auto soft_env = [](float v) { return v / (1.0f + 0.55f * v); };
            const EmblemArt::Vec3 outer_env{soft_env(raw_outer.x), soft_env(raw_outer.y), soft_env(raw_outer.z)};
            const float rf_avg = (rf[0] + rf[1] + rf[2]) * (1.0f / 3.0f);
            const float oe_l = (outer_env.x + outer_env.y + outer_env.z) * (1.0f / 3.0f);
            const float out_w = (0.10f + 0.72f * rf_avg) * std::clamp(oe_l * 0.48f, 0.16f, 0.95f);
            float br[3] = {outer_env.x * out_w, outer_env.y * out_w, outer_env.z * out_w};
            const float ch_tint[3] = {0.93f, 0.93f, 0.98f};

            auto& fl = fluts[size_t(f)];
            for (int c = 0; c < 3; ++c) {
                EmblemArt::Vec3 r_refl{}, r_exit{};
                float f_in = 0.0f;
                EmblemArt::split_light(refr[c], -back_n, etas[c], r_refl, r_exit, f_in);
                auto pick = [&](const EmblemArt::Vec3& v) { return c == 0 ? v.x : (c == 1 ? v.y : v.z); };
                const float trans = (1.0f - rf[c]) * ch_tint[c];
                float pw = 0.0f, tw = 0.0f;
                if (f_in < 0.999f) {
                    const float ec = pick(EmblemArt::sample_gem_env(env_rot.mul_t(r_exit), env));
                    if (has_live) {
                        pw = 1.25f * (1.0f - f_in) * trans;
                        br[c] += ec * 0.28f * (1.0f - f_in) * trans;
                    } else {
                        br[c] += ec * 0.86f * (1.0f - f_in) * trans;
                    }
                    fl.pri_dx_q4[c] = int(std::lround(r_exit.x * bend_primary * 64.0f));
                    fl.pri_dy_q4[c] = int(std::lround(r_exit.y * bend_primary * 64.0f));
                }
                if (f_in > 0.02f) {
                    const float ec = pick(EmblemArt::sample_gem_env(env_rot.mul_t(r_refl), env));
                    if (has_live) {
                        tw = 0.72f * f_in * trans;
                        br[c] += ec * 0.58f * f_in * trans;
                    } else {
                        br[c] += ec * 0.92f * f_in * trans;
                    }
                    fl.tir_dx_q4[c] = int(std::lround(r_refl.x * bend_tir * 64.0f));
                    fl.tir_dy_q4[c] = int(std::lround(r_refl.y * bend_tir * 64.0f));
                }
                fl.pri_w[c] = int(std::lround(pw * 256.0f));
                fl.tir_w[c] = int(std::lround(tw * 256.0f));
            }
            fl.base_r = int(std::lround(br[0] * 256.0f));
            fl.base_g = int(std::lround(br[1] * 256.0f));
            fl.base_b = int(std::lround(br[2] * 256.0f));
            fl.edge_gain_q8 = int(std::lround((0.26f + 0.34f * std::min(1.5f, oe_l)) * 256.0f));
            const float sh_gain = 0.14f + 0.14f * std::min(1.4f, oe_l);
            fl.sheen_r = int(std::lround((0.55f * outer_env.x + 0.45f * env.peak_r) * sh_gain * 256.0f));
            fl.sheen_g = int(std::lround((0.55f * outer_env.y + 0.45f * env.peak_g) * sh_gain * 256.0f));
            fl.sheen_b = int(std::lround((0.55f * outer_env.z + 0.45f * env.peak_b) * sh_gain * 256.0f));
        }

        // 512-byte exact integer Reinhard tone-map LUT: x / (1 + 0.34*x) -> 0..255 (zero sdiv per pixel!)
        static const std::array<uint8_t, 512> kToneLut = [] {
            std::array<uint8_t, 512> t{};
            for (int v = 0; v < 512; ++v) {
                const int m = (v * 255) / (256 + ((v * 87) >> 8));
                t[size_t(v)] = uint8_t(m > 255 ? 255 : m);
            }
            return t;
        }();
        auto tm = [&](int v) -> uint32_t {
            if (v <= 0) return 0u;
            return (v >= 511) ? 255u : uint32_t(kToneLut[size_t(v)]);
        };

        // Smooth directional sheen axis gliding cleanly across each flat prism bar as the Loupe moves
        const float sh_ang = yaw * 1.15f + pitch * 0.65f + 0.52f;
        const int sh_kx = int(std::lround(std::cos(sh_ang) * 256.0f / float(std::max(1, radius))));
        const int sh_ky = int(std::lround(std::sin(sh_ang) * 256.0f / float(std::max(1, radius))));

        auto run_bevel_range = [&](size_t b0, size_t b1) {
            for (size_t i = b0; i < b1; ++i) {
                const auto& bg = bevel_gems[i];
                const auto& fl = fluts[size_t(bg.facet_id)];
                // Subtle smooth optical sheen across the flat crystal surface (zero triangles, zero facets!)
                const int proj = ((int(bg.x) - cx) * sh_kx + (int(bg.y) - cy) * sh_ky) >> 1;
                const int sheen_t = std::max(0, 256 - std::abs(proj));
                const int sheen_w = (sheen_t * sheen_t) >> 8; // smooth bell highlight 0..256

                int lr = fl.base_r + ((fl.sheen_r * sheen_w) >> 8);
                int lg = fl.base_g + ((fl.sheen_g * sheen_w) >> 8);
                int lb = fl.base_b + ((fl.sheen_b * sheen_w) >> 8);

                if (has_live) {
                    const int x_q6 = int(bg.x) << 6;
                    const int y_q6 = int(bg.y) << 6;
                    const int ct = 220 + ((int(bg.depth_t) * 36) >> 8); // 0.86..1.00 depth gradient
                    if (fl.pri_w[0] > 4 || fl.pri_w[1] > 4 || fl.pri_w[2] > 4) {
                        const int sr = sample_ch_q6_clamped(x_q6 + fl.pri_dx_q4[0], y_q6 + fl.pri_dy_q4[0], 2);
                        const int sg = sample_ch_q6_clamped(x_q6 + fl.pri_dx_q4[1], y_q6 + fl.pri_dy_q4[1], 1);
                        const int sb = sample_ch_q6_clamped(x_q6 + fl.pri_dx_q4[2], y_q6 + fl.pri_dy_q4[2], 0);
                        lr += (((sr * fl.pri_w[0]) >> 8) * ct) >> 8;
                        lg += (((sg * fl.pri_w[1]) >> 8) * ct) >> 8;
                        lb += (((sb * fl.pri_w[2]) >> 8) * ct) >> 8;
                    }
                    if (fl.tir_w[0] > 4 || fl.tir_w[1] > 4 || fl.tir_w[2] > 4) {
                        const int sr = sample_ch_q6_clamped(x_q6 + fl.tir_dx_q4[0], y_q6 + fl.tir_dy_q4[0], 2);
                        const int sg = sample_ch_q6_clamped(x_q6 + fl.tir_dx_q4[1], y_q6 + fl.tir_dy_q4[1], 1);
                        const int sb = sample_ch_q6_clamped(x_q6 + fl.tir_dx_q4[2], y_q6 + fl.tir_dy_q4[2], 0);
                        lr += (((sr * fl.tir_w[0]) >> 8) * ct) >> 8;
                        lg += (((sg * fl.tir_w[1]) >> 8) * ct) >> 8;
                        lb += (((sb * fl.tir_w[2]) >> 8) * ct) >> 8;
                    }
                }

                if (bg.edge_flash > 4) {
                    const int ef2 = (int(bg.edge_flash) * int(bg.edge_flash)) >> 8;
                    const int eg = (ef2 * fl.edge_gain_q8) >> 8;
                    lr += eg + (eg >> 4);
                    lg += eg;
                    lb += eg + (eg >> 3);
                }

                const uint32_t xr = tm(lr), xg = tm(lg), xb = tm(lb);
                const size_t idx = size_t(bg.y) * size_t(sw) + size_t(bg.x);
                if (bg.cov >= 254) {
                    out[idx] = 0xff000000u | (xr << 16) | (xg << 8) | xb;
                } else {
                    const uint32_t a = bg.cov;
                    const uint32_t gem_px = (a << 24) | (((xr * a + 128u) >> 8) << 16) |
                                            (((xg * a + 128u) >> 8) << 8) | ((xb * a + 128u) >> 8);
                    // Always composite against immutable backing[idx] so !fresh frames never double-blend!
                    out[idx] = over(gem_px, backing[idx]);
                }
            }
        };

        const size_t nb = bevel_gems.size();
        if (nb >= 48000u) {
            struct BevelCtx {
                decltype(run_bevel_range)* fn;
                size_t total;
                int strips;
                std::atomic<int> next{1};
            } bctx{&run_bevel_range, nb, 4};
            auto b_cb = [](PTP_CALLBACK_INSTANCE, PVOID p, PTP_WORK) {
                auto* c = static_cast<BevelCtx*>(p);
                const int id = c->next.fetch_add(1, std::memory_order_relaxed);
                if (id >= c->strips) return;
                (*c->fn)((c->total * size_t(id)) / size_t(c->strips),
                         (c->total * size_t(id + 1)) / size_t(c->strips));
            };
            if (PTP_WORK work = CreateThreadpoolWork(b_cb, &bctx, nullptr)) {
                for (int t = 1; t < bctx.strips; ++t) SubmitThreadpoolWork(work);
                run_bevel_range(0, nb / size_t(bctx.strips));
                WaitForThreadpoolWorkCallbacks(work, FALSE);
                CloseThreadpoolWork(work);
            } else {
                run_bevel_range(0, nb);
            }
        } else {
            run_bevel_range(0, nb);
        }
    }

    static uint32_t attenuate(uint32_t pixel, unsigned factor) {
        constexpr uint32_t mask = 0x00ff00ffu;
        auto pair = [&](uint32_t v) {
            uint32_t t = (v & mask) * factor + 0x00800080u;
            return ((t + ((t >> 8) & mask)) >> 8) & mask;
        };
        return pair(pixel) | (pair(pixel >> 8) << 8);
    }
    static uint32_t over(uint32_t tint, uint32_t scene) {
        return tint + attenuate(scene, 255 - (tint >> 24));
    }
    static float coverage(float d) {
        const float t = std::clamp(.5f + d * .8f, 0.f, 1.f);
        return t * t * (3 - 2 * t);
    }
    static float smooth_min(float a, float b, float radius) {
        const float v = std::max(0.f, radius - std::abs(a - b));
        return std::min(a, b) - .25f * v * v / radius;
    }
    static float falloff(float x) {
        const float t = std::max(0.f, 1.f - x * x);
        return t * t;
    }
    static uint32_t facet(int dx, int dy, int r, int h, uint32_t fire) {
        const float width = std::clamp(r * .074f, 7.f, 35.f);
        const float kink = float(h / 3);
        const float longSlope = float(r) / (3 * h), shortSlope = float(r) / (4 * h);
        const float d[6] = {float(h + dy), float(h - dy),
            (r + dx - (kink - dy) * longSlope) * .817f, (r - dx - (kink + dy) * longSlope) * .817f,
            (r + dx - (dy - kink) * shortSlope) * .884f, (r - dx - (-dy - kink) * shortSlope) * .884f};
        const float rim = 3.3f + .003f * r;
        float nearest = d[0], next = 1.e6f;
        for (int i = 1; i < 6; ++i) {
            next = std::min(next, std::max(nearest, d[i]));
            nearest = std::min(nearest, d[i]);
        }
        if (nearest < -rim - 1.0f) return fire;
        if (nearest > width + 5) return 0;
        const float bend = std::clamp((nearest + rim) / (width + rim), 0.f, 1.f);
        const float depth = smooth_min(nearest, next, 3.f + .5f * width * bend);
        const float x = float(dx) / r, y = float(dy) / h;
        const float sky = std::clamp(.45f - .59f * y + .12f * x, 0.f, 1.f);
        const float focus = falloff((x + .26f * y + .12f) * 1.94f);
        const float beam = falloff((x + .42f * y + .69f) * 4.3f) + falloff((x + .3f * y - .68f) * 5.f);
        const uint32_t hue = mix(0xffff8036, 0xff56ceff, sky);
        const uint32_t white = mix(0xffffe4ba, 0xffe4fbff, sky);
        const uint32_t ink = mix(0xff48172a, 0xff0c254d, sky);
        const float flash = std::min(1.f, focus + .68f * beam);
        const float t = std::clamp((depth + rim) / (width + rim), 0.f, 1.f);
        const float glare = falloff((depth + rim * .45f) / (1.7f + rim * .21f));
        uint32_t lip = mix(ink, hue, .27f + .36f * flash);
        lip = mix(lip, white, glare * (.70f + .30f * flash));
        const float hairline = coverage(.52f - std::abs(depth + rim * .61f));
        lip = mix(lip, 0xffffffff, hairline * (.28f + .66f * flash));
        lip = mix(fire, lip, coverage(depth + rim));
        if (depth < -.5f) return lip;
        const float edge = falloff((t - .22f) * 4.3f);
        const float returnLight = falloff((t - .69f) * 4.1f);
        uint32_t pane = attenuate(ink, unsigned(142 * falloff((t - .45f) * 2.65f)));
        pane = over(attenuate(hue, unsigned((43 + 94 * flash) * returnLight)), pane);
        pane = over(attenuate(white, unsigned((52 + 66 * sky + 63 * beam) * edge)), pane);
        const float crest = falloff((depth - width * .54f) / (1.1f + width * .019f));
        pane = over(attenuate(white, unsigned(crest * (45 + 140 * flash))), pane);
        return mix(lip, pane, coverage(depth - .6f));
    }
    void build_optical_lut(int sw, int sh) {
        opt_lut.assign(size_t(sw) * size_t(sh), OpticalEntry{});
        const int cx = sw / 2, cy = sh / 2, r = radiusFor(sw), hh = Hex::height(r);
        const float inv_hh = 1.0f / float(std::max(1, hh));
        for (int y = 0; y < sh; ++y) {
            const int dy = y - cy;
            const auto span = face(cx, dy, r);
            if (span.right < span.left) continue;
            const float half_w = std::max(1.0f, 0.5f * float(span.right - span.left));
            const float row_mid = 0.5f * float(span.left + span.right);
            const float yn = float(dy) * inv_hh;
            for (int x = span.left; x <= span.right; ++x) {
                const float xn = (float(x) - row_mid) / half_w;
                // Smooth sheared-hex radial coordinate rho in [0..1]
                const float hex_rho = std::clamp(std::max(std::abs(yn), std::hypot(xn * 0.86f, yn * 0.62f)), 0.0f, 1.0f);
                const float rho = std::clamp(0.55f * hex_rho + 0.45f * std::min(1.0f, std::hypot(xn, yn)), 0.0f, 1.0f);
                const float rho2 = rho * rho;
                // Precision aspheric convex crystal lens: 1.27x crisp center magnification with smooth rim roll-off
                // (edge slope <= 1.33x eliminates rim aliasing on fine text while preserving lush dome curvature!)
                const float warp = 0.79f + 0.11f * rho2 + 0.08f * rho2 * rho2;
                const float sx = float(cx) + float(x - cx) * warp;
                const float sy = float(cy) + float(dy) * warp;

                OpticalEntry e{};
                e.dx_q6 = int16_t(std::clamp(int(std::lround((sx - float(x)) * 64.0f)), -32700, 32700));
                e.dy_q6 = int16_t(std::clamp(int(std::lround((sy - float(y)) * 64.0f)), -32700, 32700));

                // Smooth prismatic chromatic dispersion starting past 68% radius (Q3 = 1/8 px precision!)
                if (rho > 0.68f) {
                    const float dt = (rho - 0.68f) * (1.0f / 0.32f);
                    const float dpx = 2.2f * dt * dt;
                    const float rlen = std::max(1e-4f, std::hypot(float(x - cx), float(dy)));
                    e.disp_x_q3 = int8_t(std::clamp(int(std::lround(dpx * float(x - cx) / rlen * 8.0f)), -120, 120));
                    e.disp_y_q3 = int8_t(std::clamp(int(std::lround(dpx * float(dy) / rlen * 8.0f)), -120, 120));
                }

                // Curved upper glossy lens reflection crescent + soft optical meniscus rim depth
                float dg = 0.0f;
                if (yn < -0.10f) {
                    const float v = -yn;
                    const float u = xn - 0.36f * v + 0.14f * v * v;
                    dg = std::clamp((v - 0.10f) * 1.45f, 0.0f, 1.0f) *
                         (165.0f * falloff((u + 0.48f) * 2.4f) + 95.0f * falloff((u - 0.16f) * 2.1f));
                }
                e.dome_glint = uint8_t(std::clamp(dg, 0.0f, 255.0f));
                e.edge_dark = rho > 0.84f ? uint8_t(std::clamp(((rho - 0.84f) * (1.0f / 0.16f)) * 46.0f, 0.0f, 56.0f)) : 0;
                opt_lut[size_t(y) * size_t(sw) + size_t(x)] = e;
            }
        }
    }

    void finish(int sw, int sh) {
        bands.clear();
        bevel_gems.clear();
        const int cx = sw / 2, cy = sh / 2, r = radiusFor(sw), hh = Hex::height(r);
        const float kink = float(hh / 3);
        const float longSlope = float(r) / float(std::max(1, 3 * hh));
        const float shortSlope = float(r) / float(std::max(1, 4 * hh));
        const float bevel_w = std::clamp(float(r) * 0.105f, 10.0f, 38.0f);
        const float outer_rim = 3.6f + 0.003f * float(r);
        const EmblemArt::Vec3 edge_out[6] = {
            EmblemArt::vnorm({ 0.0f, -1.0f, 0.0f}),
            EmblemArt::vnorm({ 0.0f,  1.0f, 0.0f}),
            EmblemArt::vnorm({-1.0f, -longSlope,  0.0f}),
            EmblemArt::vnorm({ 1.0f,  longSlope,  0.0f}),
            EmblemArt::vnorm({-1.0f,  shortSlope, 0.0f}),
            EmblemArt::vnorm({ 1.0f, -shortSlope, 0.0f})
        };
        // Precompute the 18 smooth, unbroken emerald-cut step-bevel normals (6 sides x 3 flat tiers):
        //   tier 0 = outer chamfer, tier 1 = wide smooth flat main prism slab, tier 2 = inner chamfer.
        //   Zero tangential triangle subdivision along any edge!
        static constexpr float kTierOut[3] = { 0.76f,  0.26f, -0.64f};
        static constexpr float kTierZ[3]   = { 0.65f,  0.96f,  0.77f};
        for (int e = 0; e < 6; ++e) {
            for (int t = 0; t < 3; ++t) {
                const size_t fi = size_t(e * 3 + t);
                facet_fn[fi] = EmblemArt::vnorm(edge_out[e] * kTierOut[t] + EmblemArt::Vec3{0.0f, 0.0f, kTierZ[t]});
                facet_pn[fi] = EmblemArt::vnorm(edge_out[e] * (-kTierOut[t] * 0.85f) + EmblemArt::Vec3{0.0f, 0.0f, -0.70f});
            }
        }
        const float inv_bevel_span = 1.0f / (bevel_w + outer_rim);

        for (int y = 0; y < sh; ++y) {
            const int dy = y - cy;
            const auto span = face(cx, dy, r);
            const auto outer = Hex::row(cx, dy, r + 56);
            int begin = -1;
            for (int x = std::max(0, outer.left); x <= std::min(sw - 1, outer.right); ++x) {
                auto& px = backing[y * sw + x];
                const int dx = x - cx;
                const bool inside = span.contains(x);
                const int edge = std::min({x - span.left, span.right - x, hh - std::abs(dy)});
                if (!inside || edge < 52) px = facet(dx, dy, r, hh, inside ? 0 : px);
                else px = 0;
                float light = 0;
                if (inside && dy < -hh / 5) {
                    const float v = -float(dy) / hh;
                    const float u = float(dx) / r - .48f * v + .16f * v * v;
                    const float fade = (v - .20f) * 1.25f;
                    light = fade * (50 * falloff((u + .66f) / .16f) + 35 * falloff((u + .46f) / .019f)
                         + 13 * falloff((u - .18f) / .4f) + 11 * falloff((u + .03f) / .055f));
                }
                if (std::abs(std::abs(dy) - hh) < 24) {
                    const int s = dy < 0 ? 1 : -1;
                    const float a = std::abs(dx - s * (r + 5) * 5.f / 6);
                    const float b = std::abs(dy + s * (hh + 2.f));
                    light = std::min(255.f, std::max({light, 260 - 6 * a - 108 * b,
                        224 - 112 * a - 20 * b, 268 - 7 * (a * a + b * b)}));
                }
                if (light > 0) px = over(attenuate(0xffffffff, unsigned(light)), px);

                // Smooth, continuous flat emerald-cut prism crystal bezel along all 6 hex sides!
                const float d6[6] = {
                    float(hh + dy),
                    float(hh - dy),
                    (float(r + dx) - (kink - float(dy)) * longSlope) * 0.817f,
                    (float(r - dx) - (kink + float(dy)) * longSlope) * 0.817f,
                    (float(r + dx) - (float(dy) - kink) * shortSlope) * 0.884f,
                    (float(r - dx) - (-float(dy) - kink) * shortSlope) * 0.884f
                };
                int best_i = 0;
                float nearest = d6[0], next = 1e6f;
                for (int i = 1; i < 6; ++i) {
                    if (d6[i] < nearest) { next = nearest; nearest = d6[i]; best_i = i; }
                    else if (d6[i] < next) { next = d6[i]; }
                }
                if (nearest >= -outer_rim - 1.2f && nearest <= bevel_w + 1.2f) {
                    const float bt = std::clamp((nearest + outer_rim) * inv_bevel_span, 0.0f, 1.0f);
                    const int tier = (bt < 0.20f) ? 0 : (bt < 0.80f ? 1 : 2);
                    // Crisp specular catchlights ONLY along the 6 miter corners and 2 unbroken step creases
                    const float miter_d = (next - nearest) * 0.68f;
                    const float crease_d = std::min(std::abs(bt - 0.20f), std::abs(bt - 0.80f)) * (bevel_w + outer_rim);
                    const float edge_dist = std::min(miter_d, crease_d);
                    const float out_cov = std::clamp((nearest + outer_rim + 0.8f) * 0.85f, 0.0f, 1.0f);
                    const float in_cov = std::clamp((bevel_w + 0.8f - nearest) * 0.85f, 0.0f, 1.0f);
                    const float cov = std::min(out_cov, in_cov);
                    const float ef = (edge_dist < 1.55f) ? (1.0f - edge_dist * (1.0f / 1.55f)) : 0.0f;
                    if (cov > 0.02f) {
                        BevelGemPixel gp{};
                        gp.x = uint16_t(x);
                        gp.y = uint16_t(y);
                        gp.facet_id = uint8_t(best_i * 3 + tier);
                        gp.edge_flash = uint8_t(ef * 255.0f + 0.5f);
                        gp.cov = uint8_t(cov * 255.0f + 0.5f);
                        gp.depth_t = uint8_t(bt * 255.0f + 0.5f);
                        bevel_gems.push_back(gp);
                    }
                }

                const bool tinted = inside && px != 0;
                if (tinted && begin < 0) begin = x;
                if (!tinted && begin >= 0) {
                    bands.push_back({y, begin, x});
                    begin = -1;
                }
            }
        }
    }
};

// Lightweight RAII 1 ms Windows timer resolution guard (dynamically resolved from winmm.dll,
// zero extra link dependencies). Active ONLY during Loupe animations, VFX, or live dragging so
// SetTimer(8 ms) delivers true 120 Hz motion with 0 idle power impact.
struct TimerResGuard {
    bool active = false;
    ~TimerResGuard() { set(false); }
    void set(bool on) {
        if (active == on) return;
        using Fn = UINT(WINAPI*)(UINT);
        static Fn begin_fn = nullptr, end_fn = nullptr;
        static bool init = false;
        if (!init) {
            init = true;
            if (HMODULE m = LoadLibraryExW(L"winmm.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)) {
                begin_fn = reinterpret_cast<Fn>(GetProcAddress(m, "timeBeginPeriod"));
                end_fn   = reinterpret_cast<Fn>(GetProcAddress(m, "timeEndPeriod"));
            }
        }
        if (on && begin_fn) { begin_fn(1); active = true; }
        else if (!on && active && end_fn) { end_fn(1); active = false; }
    }
};

// Procedural IQ-Simplex FBM Flame + Incandescent Sparks (on Loupe unfold) and Extinguished
// Ember -> Curling Wispy Smoke (on Loupe fold). Runs at 1/3-res perimeter-masked (<0.5 ms).
struct LensVfx : LensShape {
    static constexpr float kUnfoldDurSec = 0.86f;
    static constexpr float kFoldGlassDurSec = 0.28f;
    static constexpr float kFoldTotalDurSec = 0.74f;

    static inline uint32_t hash_u32(uint32_t v) {
        v = (v ^ (v >> 16)) * 0x7feb352du;
        v = (v ^ (v >> 15)) * 0x846ca68bu;
        return v ^ (v >> 16);
    }
    static inline float hash01(uint32_t v) {
        return float(hash_u32(v) & 0xFFFFu) * (1.0f / 65535.0f);
    }

    // Exact IQ 2D Simplex Noise (K1 = (sqrt(3)-1)/2, K2 = (3-sqrt(3))/6, quartic kernel * 70)
    static inline float iq_simplex(float px, float py) {
        constexpr float K1 = 0.366025404f;
        constexpr float K2 = 0.211324865f;
        const float s = (px + py) * K1;
        const float ix = std::floor(px + s);
        const float iy = std::floor(py + s);
        const float u = (ix + iy) * K2;
        const float ax = px - ix + u, ay = py - iy + u;
        const float ox = (ax > ay) ? 1.0f : 0.0f;
        const float oy = 1.0f - ox;
        const float bx = ax - ox + K2, by = ay - oy + K2;
        const float cx = ax - 1.0f + 2.0f * K2, cy = ay - 1.0f + 2.0f * K2;

        auto grad_dot = [](int hx, int hy, float gx, float gy) -> float {
            uint32_t h1 = uint32_t(hx) * 374761393u + uint32_t(hy) * 668265263u;
            h1 = (h1 ^ (h1 >> 13)) * 1274126177u;
            h1 ^= (h1 >> 16);
            uint32_t h2 = h1 * 2246822519u;
            h2 ^= (h2 >> 13);
            const float rx = float(h1 & 0xFFFFu) * (2.0f / 65535.0f) - 1.0f;
            const float ry = float(h2 & 0xFFFFu) * (2.0f / 65535.0f) - 1.0f;
            return gx * rx + gy * ry;
        };

        const int iix = int(ix), iiy = int(iy), iox = int(ox), ioy = int(oy);
        float h0 = std::max(0.0f, 0.5f - (ax * ax + ay * ay));
        float h1 = std::max(0.0f, 0.5f - (bx * bx + by * by));
        float h2 = std::max(0.0f, 0.5f - (cx * cx + cy * cy));
        float n0 = h0 * h0; n0 = n0 * n0 * grad_dot(iix, iiy, ax, ay);
        float n1 = h1 * h1; n1 = n1 * n1 * grad_dot(iix + iox, iiy + ioy, bx, by);
        float n2 = h2 * h2; n2 = n2 * n2 * grad_dot(iix + 1, iiy + 1, cx, cy);
        return 70.0f * (n0 + n1 + n2);
    }

    // Exact 4-octave rotated FBM: mat2(1.6, 1.2, -1.2, 1.6)
    static inline float iq_fbm(float x, float y) {
        float f = 0.0f, amp = 0.5000f;
        for (int i = 0; i < 4; ++i) {
            f += amp * iq_simplex(x, y);
            const float nx = 1.6f * x - 1.2f * y;
            const float ny = 1.2f * x + 1.6f * y;
            x = nx; y = ny;
            amp *= 0.5f;
        }
        return 0.5f + 0.5f * f;
    }

    static inline float smoothstep(float e0, float e1, float x) {
        const float t = std::clamp((x - e0) / std::max(1e-5f, e1 - e0), 0.0f, 1.0f);
        return t * t * (3.0f - 2.0f * t);
    }

    // Signed distance OUTWARD from the Loupe's outer crystal bezel rim (<0 inside bezel/glass, >=0 in halo)
    static inline float hex_out_dist(float dx, float dy, int r, int hh, float outer_rim,
                                     float kink, float longSlope, float shortSlope) {
        const float d0 = float(hh) + dy;
        const float d1 = float(hh) - dy;
        const float d2 = (float(r) + dx - (kink - dy) * longSlope) * 0.817f;
        const float d3 = (float(r) - dx - (kink + dy) * longSlope) * 0.817f;
        const float d4 = (float(r) + dx - (dy - kink) * shortSlope) * 0.884f;
        const float d5 = (float(r) - dx - (-dy - kink) * shortSlope) * 0.884f;
        const float nearest = std::min({d0, d1, d2, d3, d4, d5});
        return -nearest - outer_rim;
    }

    // Additive-luminous premultiplied blend for fire & incandescent sparks (never clips cleanly)
    static inline uint32_t add_glow(uint32_t dst, float r, float g, float b, float a) {
        const uint32_t da = (dst >> 24) & 255u;
        const uint32_t dr = (dst >> 16) & 255u;
        const uint32_t dg = (dst >> 8)  & 255u;
        const uint32_t db = dst & 255u;
        const uint32_t sa = uint32_t(std::clamp(a * 255.0f, 0.0f, 255.0f));
        const uint32_t sr = uint32_t(std::clamp(r * a * 255.0f, 0.0f, 255.0f));
        const uint32_t sg = uint32_t(std::clamp(g * a * 255.0f, 0.0f, 255.0f));
        const uint32_t sb = uint32_t(std::clamp(b * a * 255.0f, 0.0f, 255.0f));
        const uint32_t na = std::min(255u, da + ((sa * (255u - da) + 128u) >> 8));
        const uint32_t nr = std::min(na, dr + sr);
        const uint32_t ng = std::min(na, dg + sg);
        const uint32_t nb = std::min(na, db + sb);
        return (na << 24) | (nr << 16) | (ng << 8) | nb;
    }

    // Sample a point + outward unit normal along the 6 sheared-hex bezel edges (u in [0..1))
    static void hex_perimeter_point(float u01, int cx, int cy, int r, int hh,
                                    float& ox, float& oy, float& nx, float& ny) {
        // 6 vertices of the sheared hex in clockwise order
        const float k = float(hh) / 3.0f;
        const float vx[6] = {
            -float(r) * (1.0f - 4.0f / 9.0f),  float(r) * (1.0f - 2.0f / 9.0f),
             float(r),                         float(r) * (1.0f - 4.0f / 9.0f),
            -float(r) * (1.0f - 2.0f / 9.0f), -float(r)
        };
        const float vy[6] = {
            -float(hh), -float(hh),  k,
             float(hh),  float(hh), -k
        };
        const float s = std::clamp(u01, 0.0f, 0.9999f) * 6.0f;
        const int seg = std::clamp(int(s), 0, 5);
        const float f = s - float(seg);
        const int nxt = (seg + 1) % 6;
        const float x0 = vx[seg], y0 = vy[seg], x1 = vx[nxt], y1 = vy[nxt];
        ox = float(cx) + x0 + (x1 - x0) * f;
        oy = float(cy) + y0 + (y1 - y0) * f;
        const float ex = x1 - x0, ey = y1 - y0;
        const float elen = std::max(1e-4f, std::hypot(ex, ey));
        // Clockwise edge normal pointing outward (in top-down +Y coords, right-hand normal is (ey, -ex))
        nx =  ey / elen;
        ny = -ex / elen;
    }

    static void draw_spark_streak(uint32_t* out, int w, int h,
                                  float x0, float y0, float x1, float y1,
                                  float radius, float r, float g, float b, float alpha) {
        if (alpha <= 0.01f) return;
        const int pad = int(std::ceil(radius + 1.5f));
        const int bx0 = std::max(0, int(std::floor(std::min(x0, x1))) - pad);
        const int bx1 = std::min(w - 1, int(std::ceil(std::max(x0, x1))) + pad);
        const int by0 = std::max(0, int(std::floor(std::min(y0, y1))) - pad);
        const int by1 = std::min(h - 1, int(std::ceil(std::max(y0, y1))) + pad);
        const float vx = x1 - x0, vy = y1 - y0;
        const float len2 = std::max(1e-4f, vx * vx + vy * vy);
        const float inv_r = 1.0f / std::max(0.5f, radius);
        for (int y = by0; y <= by1; ++y) {
            uint32_t* row = out + size_t(y) * size_t(w);
            const float mf_y = std::min(1.0f, float(std::min(y, h - 1 - y)) * (1.0f / 8.0f));
            for (int x = bx0; x <= bx1; ++x) {
                const float px = float(x) - x0, py = float(y) - y0;
                const float proj = std::clamp((px * vx + py * vy) / len2, 0.0f, 1.0f);
                const float dx = px - vx * proj, dy = py - vy * proj;
                const float d = std::hypot(dx, dy) * inv_r;
                if (d >= 1.0f) continue;
                const float mf_x = std::min(1.0f, float(std::min(x, w - 1 - x)) * (1.0f / 8.0f));
                const float core = (1.0f - d * d);
                const float taper = 0.25f + 0.75f * (1.0f - proj); // hottest at leading head (proj=0)
                const float wgt = core * core * taper * alpha * std::min(mf_x, mf_y);
                if (wgt <= 0.005f) continue;
                // Hot incandescent head shifts slightly toward white-yellow at proj ~ 0
                const float hot = (1.0f - proj) * core * 0.45f;
                row[x] = add_glow(row[x],
                                  std::min(1.0f, r + hot),
                                  std::min(1.0f, g + hot * 0.90f),
                                  std::min(1.0f, b + hot * 0.65f),
                                  wgt);
            }
        }
    }

    // Herald the Loupe's permanent painted flames on unfold:
    //  1) Smoothly ramps the static painted flames in from 0 -> 100% as the fire shader ignites them
    //  2) Runs an IQ-Simplex 4-octave FBM Fire Flame shader around the hex bevel perimeter
    //  3) Launches 48 glowing incandescent ember sparks flying outward & upward from the bevel!
    static void apply_unfold(uint32_t* out, int sw, int sh, float t_sec, uint32_t seed = 1u) {
        if (!out || sw < 32 || sh < 32 || t_sec < 0.0f || t_sec > kUnfoldDurSec) return;
        const int cx = sw / 2, cy = sh / 2, r = radiusFor(sw), hh = Hex::height(r);
        const float outer_rim = 3.6f + 0.003f * float(r);
        const float kink = float(hh / 3);
        const float longSlope = float(r) / float(std::max(1, 3 * hh));
        const float shortSlope = float(r) / float(std::max(1, 4 * hh));

        // 1. Fade in static painted flame plumes outside the crystal bezel so the fire shader heralds them!
        const float plume_fade = smoothstep(0.08f, 0.54f, t_sec);
        if (plume_fade < 0.995f) {
            const unsigned keep = unsigned(plume_fade * 255.0f + 0.5f);
            for (int y = 0; y < sh; ++y) {
                uint32_t* row = out + size_t(y) * size_t(sw);
                const float dy = float(y - cy);
                for (int x = 0; x < sw; ++x) {
                    if ((row[x] >> 24) == 0u) continue;
                    const float od = hex_out_dist(float(x - cx), dy, r, hh, outer_rim, kink, longSlope, shortSlope);
                    if (od > 1.5f) {
                        const float blend_t = std::min(1.0f, (od - 1.5f) * 0.35f);
                        const unsigned f = unsigned(255.0f * (1.0f - blend_t) + float(keep) * blend_t);
                        row[x] = LensArt::attenuate(row[x], f);
                    }
                }
            }
        }

        // 2. Sweeping IQ-Simplex 4-octave FBM Fire Flame Shader in the outer halo (1/4-res -> ~1.1 ms!)
        //    Elongated domain-warped flame tongues matching IQ's Fire Flame shader & heralding the painted wings!
        const float fire_env = smoothstep(0.00f, 0.12f, t_sec) * (1.0f - smoothstep(0.36f, 0.74f, t_sec));
        if (fire_env > 0.01f) {
            constexpr int kStep = 4;
            const int gw = (sw + kStep - 1) / kStep + 1;
            const int gh = (sh + kStep - 1) / kStep + 1;
            struct FlameCell { float r, g, b, a; };
            std::vector<FlameCell> grid(size_t(gw) * size_t(gh), FlameCell{0, 0, 0, 0});
            const float halo_w = std::clamp(float(r) * 0.17f, 44.0f, 76.0f);
            const float inv_f = 1.0f / std::max(46.0f, halo_w * 1.45f);
            const float seed_off = float(seed & 31u) * 3.17f;

            for (int gy = 0; gy < gh; ++gy) {
                const int py = std::min(sh - 1, gy * kStep);
                const float dy = float(py - cy);
                const float mf_y = std::min(1.0f, float(std::min(py, sh - 1 - py)) * (1.0f / 14.0f));
                if (mf_y <= 0.01f) continue;
                for (int gx = 0; gx < gw; ++gx) {
                    const int px = std::min(sw - 1, gx * kStep);
                    const float dx = float(px - cx);
                    const float od = hex_out_dist(dx, dy, r, hh, outer_rim, kink, longSlope, shortSlope);
                    if (od < -4.0f || od > halo_w * 1.45f) continue;
                    const float mf_x = std::min(1.0f, float(std::min(px, sw - 1 - px)) * (1.0f / 14.0f));
                    const float mfade = std::min(mf_x, mf_y);
                    if (mfade <= 0.01f) continue;

                    const float radial_l = std::max(1.0f, std::hypot(dx, dy));
                    // Stronger roaring fire wings along left/right flanks where the painted flames sweep!
                    const float flank_x = std::abs(dx) / radial_l;
                    const float flank = 0.52f + 0.72f * flank_x * flank_x;
                    const float up_boost = std::clamp(1.0f - (dy / float(std::max(1, hh))) * 0.28f, 0.72f, 1.32f);

                    // Domain-warped, vertically elongated IQ FBM (narrower X, taller Y -> real licking fire tongues!)
                    // Windows Y grows downward, so +T3 advects fire smoothly UPWARD!
                    const float ang = std::atan2(dy, dx);
                    const float tongue_var = 0.55f + 0.65f * iq_simplex(ang * 2.2f + seed_off, t_sec * 1.8f);
                    const float T3 = (3.4f + 1.4f * flank_x) * (t_sec * 1.75f);
                    const float qx = dx * inv_f * 1.45f + seed_off;
                    const float qy = dy * inv_f * 0.68f + T3 * 0.62f;
                    const float warp = iq_simplex(qx * 0.9f, qy * 0.9f);
                    const float n = iq_fbm(qx + warp * 0.55f, qy - warp * 0.25f);

                    const float reach = halo_w * flank * up_boost * std::clamp(0.65f + 0.65f * tongue_var, 0.45f, 1.35f);
                    const float v_out = std::clamp(std::max(0.0f, od) / std::max(12.0f, reach), 0.0f, 1.0f);

                    const float base = std::max(0.0f, v_out - n * 0.72f * (1.0f - 0.22f * v_out));
                    const float c = std::clamp(1.0f - 2.15f * std::pow(base, 1.18f), 0.0f, 1.0f);
                    const float v3 = v_out * v_out * v_out;
                    const float c1 = std::clamp(n * c * (1.72f - 0.96f * v3), 0.0f, 1.0f);
                    if (c1 <= 0.02f) continue;

                    // Exact IQ Fire Flame blackbody palette: molten white-gold core -> vivid orange -> crimson tip
                    const float c1_3 = c1 * c1 * c1;
                    const float c1_6 = c1_3 * c1_3;
                    const float fr = std::min(1.0f, 1.55f * c1);
                    const float fg = std::min(1.0f, 1.55f * c1_3);
                    const float fb = std::min(1.0f, c1_6);
                    const float rim_in = smoothstep(-3.0f, 2.5f, od);
                    const float fa = std::clamp(c * (1.0f - v3) * fire_env * mfade * rim_in * 0.96f, 0.0f, 1.0f);
                    grid[size_t(gy) * size_t(gw) + size_t(gx)] = {fr, fg, fb, fa};
                }
            }

            // Bilinearly composite coarse flame grid onto outer pixels
            for (int y = 0; y < sh; ++y) {
                const int gy0 = y / kStep, gy1 = std::min(gh - 1, gy0 + 1);
                const float fy = float(y - gy0 * kStep) * (1.0f / float(kStep));
                const FlameCell* r0 = grid.data() + size_t(gy0) * size_t(gw);
                const FlameCell* r1 = grid.data() + size_t(gy1) * size_t(gw);
                uint32_t* dst = out + size_t(y) * size_t(sw);
                for (int x = 0; x < sw; ++x) {
                    const int gx0 = x / kStep, gx1 = std::min(gw - 1, gx0 + 1);
                    const auto& c00 = r0[gx0]; const auto& c10 = r0[gx1];
                    const auto& c01 = r1[gx0]; const auto& c11 = r1[gx1];
                    if (c00.a + c10.a + c01.a + c11.a <= 0.004f) continue;
                    const float fx = float(x - gx0 * kStep) * (1.0f / float(kStep));
                    const float w00 = (1.0f - fx) * (1.0f - fy), w10 = fx * (1.0f - fy);
                    const float w01 = (1.0f - fx) * fy, w11 = fx * fy;
                    const float a = c00.a * w00 + c10.a * w10 + c01.a * w01 + c11.a * w11;
                    if (a <= 0.004f) continue;
                    const float fr = c00.r * w00 + c10.r * w10 + c01.r * w01 + c11.r * w11;
                    const float fg = c00.g * w00 + c10.g * w10 + c01.g * w01 + c11.g * w11;
                    const float fb = c00.b * w00 + c10.b * w10 + c01.b * w01 + c11.b * w11;
                    dst[x] = add_glow(dst[x], fr, fg, fb, a);
                }
            }
        }

        // 3. 60 Bold Incandescent Ember Sparks bursting outward & curving upward from the hex bevel!
        constexpr int kSparks = 60;
        const float size_k = std::clamp(float(r) / 360.0f, 0.75f, 1.85f);
        for (int i = 0; i < kSparks; ++i) {
            const uint32_t hbase = uint32_t(i) * 97u + seed * 313u + 17u;
            const float delay = hash01(hbase + 1u) * 0.14f;
            const float life  = 0.44f + hash01(hbase + 2u) * 0.42f;
            const float age   = t_sec - delay;
            if (age <= 0.0f || age >= life) continue;

            // Bias ~40% of sparks toward the 6 sharp miter corners & fiery flanks
            float u_perim = hash01(hbase + 3u);
            if (i < 24) u_perim = std::fmod(float(i % 6) / 6.0f + (hash01(hbase + 4u) - 0.5f) * 0.05f + 1.0f, 1.0f);
            float sx0 = 0.0f, sy0 = 0.0f, nx = 0.0f, ny = 0.0f;
            hex_perimeter_point(u_perim, cx, cy, r + int(outer_rim), hh + int(outer_rim), sx0, sy0, nx, ny);

            const float spd = (75.0f + hash01(hbase + 5u) * 165.0f) * size_k;
            const float spread = (hash01(hbase + 6u) - 0.5f) * 1.15f;
            const float cs = std::cos(spread), sn = std::sin(spread);
            const float vx0 = (nx * cs - ny * sn) * spd;
            const float vy0 = (nx * sn + ny * cs) * spd - 45.0f * size_k;
            const float curl = (hash01(hbase + 7u) - 0.5f) * 145.0f * size_k;
            const float buoy = -(110.0f + hash01(hbase + 8u) * 95.0f) * size_k; // strong upward thermal lift!

            constexpr float kDrag = 2.05f;
            const float e_drag = std::exp(-kDrag * age);
            const float d_int = (1.0f - e_drag) * (1.0f / kDrag);
            const float px = sx0 + vx0 * d_int + curl * age * age * 0.5f;
            const float py = sy0 + vy0 * d_int + buoy * age * age * 0.5f;
            const float vx = vx0 * e_drag + curl * age;
            const float vy = vy0 * e_drag + buoy * age;
            const float vlen = std::max(1e-3f, std::hypot(vx, vy));
            const float tail = std::clamp(vlen * 0.075f, 7.0f * size_k, 24.0f * size_k);
            const float tx = px - (vx / vlen) * tail;
            const float ty = py - (vy / vlen) * tail;

            const float u = age / life;
            const float alpha = smoothstep(0.0f, 0.06f, u) * (1.0f - u * u);
            // Cool from brilliant white-gold -> blazing amber-orange -> deep ember crimson
            const float cr = 1.0f;
            const float cg = std::clamp(0.98f - u * 0.80f, 0.16f, 0.98f);
            const float cb = std::clamp(0.84f - u * 1.45f, 0.04f, 0.84f);
            const float rad = (2.1f + hash01(hbase + 9u) * 1.7f) * size_k * (1.0f - 0.40f * u);
            draw_spark_streak(out, sw, sh, px, py, tx, ty, rad, cr, cg, cb, alpha);
        }
    }

    // Signal the end of the flames when the Loupe folds:
    // Lush, billowing, organically curled IQ-Simplex FBM smoke plumes rising from the extinguished
    // flame wings (breaking apart softly instead of a stiff hex ring!), with a brief dying ember glow!
    static void apply_fold_smoke(uint32_t* out, int dw, int dh,
                                 int hex_cx, int hex_cy, int hex_r, float t_sec, uint32_t seed = 1u) {
        if (!out || dw < 32 || dh < 32 || hex_r < 20 || t_sec < 0.0f || t_sec > kFoldTotalDurSec) return;
        const int hh = Hex::height(hex_r);
        const float outer_rim = 3.6f + 0.003f * float(hex_r);
        const float kink = float(hh / 3);
        const float longSlope = float(hex_r) / float(std::max(1, 3 * hh));
        const float shortSlope = float(hex_r) / float(std::max(1, 4 * hh));

        const float env_fade = smoothstep(0.00f, 0.12f, t_sec) * (1.0f - smoothstep(0.28f, kFoldTotalDurSec, t_sec));
        if (env_fade <= 0.01f) return;

        const float size_k = std::clamp(float(hex_r) / 360.0f, 0.75f, 1.85f);
        const float rise_px = t_sec * 105.0f * size_k;   // smoke billows steadily UP (-Y)
        const float spread_px = t_sec * 68.0f * size_k;  // plumes expand & curl apart naturally!
        const float drift_x = std::sin(t_sec * 3.8f + float(seed & 7u)) * 14.0f * size_k;
        const float band_in = -(22.0f + t_sec * 42.0f) * size_k;
        const float band_out = (68.0f * size_k) + spread_px;
        const float ember_env = std::max(0.0f, 1.0f - t_sec * (1.0f / 0.22f));
        const float ember2 = ember_env * ember_env;

        const int bx0 = std::max(0, hex_cx - hex_r - int(band_out) - 28);
        const int bx1 = std::min(dw - 1, hex_cx + hex_r + int(band_out) + 28);
        const int by0 = std::max(0, hex_cy - hh - int(rise_px + band_out) - 28);
        const int by1 = std::min(dh - 1, hex_cy + hh + int(band_out) + 20);
        if (bx1 <= bx0 + 4 || by1 <= by0 + 4) return;

        constexpr int kStep = 4;
        const int bw = bx1 - bx0 + 1, bh = by1 - by0 + 1;
        const int gw = (bw + kStep - 1) / kStep + 1;
        const int gh = (bh + kStep - 1) / kStep + 1;
        struct SmokeCell { float r, g, b, a; };
        std::vector<SmokeCell> grid(size_t(gw) * size_t(gh), SmokeCell{0, 0, 0, 0});
        // Low spatial frequency -> lush, big, silky billowing clouds (not speckled noise!)
        const float inv_s = 1.0f / std::max(68.0f, float(hex_r) * 0.34f);
        const float seed_off = float(seed & 31u) * 2.71f;

        for (int gy = 0; gy < gh; ++gy) {
            const int py = std::min(by1, by0 + gy * kStep);
            const float mf_y = std::min(1.0f, float(std::min(py, dh - 1 - py)) * (1.0f / 20.0f));
            if (mf_y <= 0.01f) continue;
            const float dy_s = float(py - hex_cy) + rise_px;
            for (int gx = 0; gx < gw; ++gx) {
                const int px = std::min(bx1, bx0 + gx * kStep);
                const float mf_x = std::min(1.0f, float(std::min(px, dw - 1 - px)) * (1.0f / 20.0f));
                const float mfade = std::min(mf_x, mf_y);
                if (mfade <= 0.01f) continue;
                const float dx_s = float(px - hex_cx) - drift_x;
                const float raw_od = hex_out_dist(dx_s, dy_s, hex_r, hh, outer_rim, kink, longSlope, shortSlope);
                if (raw_od < band_in - 32.0f * size_k || raw_od > band_out + 32.0f * size_k) continue;

                // 2-stage curling IQ-Simplex FBM: warps BOTH the smoke silhouette AND internal wisps
                // so the smoke organically breaks out of the hex shape into rising curling tendrils!
                const float qx = dx_s * inv_s + seed_off;
                const float qy = dy_s * inv_s * 0.85f + t_sec * 1.15f;
                const float w = iq_fbm(qx * 0.95f, qy * 0.95f);
                const float od = raw_od + (w - 0.50f) * (54.0f + t_sec * 52.0f) * size_k;
                if (od < band_in || od > band_out) continue;

                const float peak_od = 14.0f * size_k + spread_px * 0.30f;
                float band_m = (od < peak_od)
                    ? smoothstep(band_in, peak_od, od)
                    : (1.0f - smoothstep(peak_od, band_out, od));
                const float rlen = std::max(1.0f, std::hypot(dx_s, dy_s));
                const float flank_x = std::abs(dx_s) / rlen;
                const float flank = 0.50f + 0.68f * flank_x; // thickest plumes where the painted flame wings lived!
                band_m *= flank;
                if (band_m <= 0.02f) continue;

                const float s = iq_fbm(qx * 1.55f + (w - 0.5f) * 1.65f, qy * 1.55f + (w - 0.5f) * 1.45f);
                const float wisp = smoothstep(0.32f, 0.80f, s);
                const float a = std::clamp(wisp * band_m * env_fade * mfade * 0.86f, 0.0f, 0.86f);
                if (a <= 0.008f) continue;

                // Soft volumetric silver-slate smoke billows with warm dying-ember base glow
                const float light = std::clamp(0.46f + 0.38f * w - 0.14f * (dy_s / float(std::max(1, hh))), 0.28f, 0.84f);
                float sr = light * 0.88f;
                float sg = light * 0.91f;
                float sb = light * 0.96f;
                if (ember2 > 0.01f) {
                    const float base_prox = 1.0f - smoothstep(-8.0f, 36.0f * size_k, std::abs(raw_od));
                    const float em = ember2 * base_prox * 0.92f;
                    sr = std::min(1.0f, sr + em * 0.98f);
                    sg = std::min(1.0f, sg + em * 0.40f);
                    sb = std::min(1.0f, sb + em * 0.10f);
                }
                grid[size_t(gy) * size_t(gw) + size_t(gx)] = {sr, sg, sb, a};
            }
        }

        for (int y = by0; y <= by1; ++y) {
            const int ly = y - by0;
            const int gy0 = ly / kStep, gy1 = std::min(gh - 1, gy0 + 1);
            const float fy = float(ly - gy0 * kStep) * (1.0f / float(kStep));
            const SmokeCell* r0 = grid.data() + size_t(gy0) * size_t(gw);
            const SmokeCell* r1 = grid.data() + size_t(gy1) * size_t(gw);
            uint32_t* dst = out + size_t(y) * size_t(dw);
            for (int x = bx0; x <= bx1; ++x) {
                const int lx = x - bx0;
                const int gx0 = lx / kStep, gx1 = std::min(gw - 1, gx0 + 1);
                const auto& c00 = r0[gx0]; const auto& c10 = r0[gx1];
                const auto& c01 = r1[gx0]; const auto& c11 = r1[gx1];
                if (c00.a + c10.a + c01.a + c11.a <= 0.006f) continue;
                const float fx = float(lx - gx0 * kStep) * (1.0f / float(kStep));
                const float w00 = (1.0f - fx) * (1.0f - fy), w10 = fx * (1.0f - fy);
                const float w01 = (1.0f - fx) * fy, w11 = fx * fy;
                const float a = std::clamp(c00.a * w00 + c10.a * w10 + c01.a * w01 + c11.a * w11, 0.0f, 1.0f);
                if (a <= 0.006f) continue;
                const float sr = c00.r * w00 + c10.r * w10 + c01.r * w01 + c11.r * w11;
                const float sg = c00.g * w00 + c10.g * w10 + c01.g * w01 + c11.g * w11;
                const float sb = c00.b * w00 + c10.b * w10 + c01.b * w01 + c11.b * w11;
                const uint32_t ia = uint32_t(a * 255.0f + 0.5f);
                const uint32_t sm_px = (ia << 24) |
                                       (uint32_t(std::clamp(sr * a * 255.0f, 0.0f, float(ia))) << 16) |
                                       (uint32_t(std::clamp(sg * a * 255.0f, 0.0f, float(ia))) << 8) |
                                       uint32_t(std::clamp(sb * a * 255.0f, 0.0f, float(ia)));
                dst[x] = LensArt::over(sm_px, dst[x]);
            }
        }

        // Dying ember flecks drifting upward in the first beat of the smoke
        if (t_sec < 0.44f) {
            constexpr int kAsh = 20;
            for (int i = 0; i < kAsh; ++i) {
                const uint32_t hbase = uint32_t(i) * 131u + seed * 197u + 9u;
                const float life = 0.25f + hash01(hbase + 1u) * 0.19f;
                if (t_sec >= life) continue;
                float sx0 = 0.0f, sy0 = 0.0f, nx = 0.0f, ny = 0.0f;
                hex_perimeter_point(hash01(hbase + 2u), hex_cx, hex_cy,
                                    hex_r + int(outer_rim), hh + int(outer_rim), sx0, sy0, nx, ny);
                const float vx = (hash01(hbase + 3u) - 0.5f) * 38.0f * size_k + nx * 22.0f;
                const float vy = -(75.0f + hash01(hbase + 4u) * 75.0f) * size_k;
                const float px = sx0 + vx * t_sec + std::sin(t_sec * 10.0f + float(i)) * 5.0f;
                const float py = sy0 + vy * t_sec;
                const float u = t_sec / life;
                const float alpha = (1.0f - u * u) * 0.85f;
                draw_spark_streak(out, dw, dh, px, py, px - vx * 0.032f, py - vy * 0.032f,
                                  1.8f * size_k, 1.0f, 0.38f * (1.0f - u), 0.06f, alpha);
            }
        }
    }
};

// Two owned, non-activating popups keep the original panel hit areas intact.
// Upgraded with QPC-clocked 120 Hz zero-stutter spring-overshoot lens animations,
// 1.5x default / 2.5x zoom, Q6 optical refraction, and flame/spark/smoke VFX.
class PanelStrip {
public:
    static constexpr int tape_h = 32;
    static constexpr float kDefaultScale = 1.5f;
    static constexpr float kZoomScale = 2.5f;
    static constexpr UINT fold = WM_APP + 523, dock_change = WM_APP + 525;
    static constexpr UINT_PTR kAnimTimerId = 2;
    static constexpr UINT_PTR kFlushTimerId = 3;
    float scale = kDefaultScale;
    int headroom = 0, strip_h = tape_h;
    bool docked = true;
#ifdef HEXEN_PANEL_TESTS
    bool optical_lens = false;
    bool animate_lens = false;
#else
    bool optical_lens = true;
    bool animate_lens = true;
#endif
    ~PanelStrip() { release_glass(); release_ticker_fonts(); }
    void set_docked(bool attached) {
        if (!attached && docked && window) GetWindowRect(window, &floating);
        docked = attached;
    }
    HWND window = nullptr;
    void create(HWND parent, bool magnifier, LensFeed* source, HFONT body, ScreenSpecularEnv* env_src = nullptr) {
        owner = parent;
        lens = magnifier;
        feed = source;
        env = env_src;
        font = body;
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        qpc_inv_ms_ = f.QuadPart > 0 ? (1000.0 / double(f.QuadPart)) : 0.0;
        WNDCLASSEXW wc{sizeof(wc)};
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.style = CS_DBLCLKS;
        wc.lpfnWndProc = proc;
        wc.lpszClassName = L"HexEnPanelStrip";
        wc.hCursor = LoadCursorW(nullptr, IDC_HAND);
        RegisterClassExW(&wc);
        window = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED | WS_EX_TOPMOST,
            wc.lpszClassName, lens ? L"HexEn pixel loupe" : L"HexEn live marquee", WS_POPUP,
            0, 0, 1, 1, owner, nullptr, wc.hInstance, this);
        if (window) {
            if (!lens) SetLayeredWindowAttributes(window, 0, 255, LWA_ALPHA);
            SetWindowDisplayAffinity(window, WDA_EXCLUDEFROMCAPTURE);
        }
    }
    std::function<void(bool)> on_loupe_deployed;

    // Anchor THE Loupe's unfold/fold origin & Z-order directly to the top-left HexEn logo!
    void set_logo_anchor(HWND logo_win, RECT logo_rect) {
        logo_hwnd_ = logo_win;
        if (!IsRectEmpty(&logo_rect)) {
            logo_rect_ = logo_rect;
            if (anim_closing_) anim_to_ = logo_rect;
        }
    }

    // Turn off Loupe gem shaders and extinguish glow whenever the full-screen effect is active!
    void set_effect_active(bool on) {
        if (effect_active_ == on) return;
        effect_active_ = on;
        if (lens && window && visible && !anim_closing_ && !anim_active_) {
            RECT r{};
            if (GetWindowRect(window, &r) && !IsRectEmpty(&r)) {
                present_glass(r.right - r.left, r.bottom - r.top);
            }
        }
    }

    void destroy() {
        hide_immediate();
        if (window) DestroyWindow(window);
        window = nullptr;
        feed = nullptr;
        env = nullptr;
        release_ticker_fonts();
    }
    bool shown() const { return visible && !anim_closing_; }
    void hide_immediate() {
        if (!window) return;
        visible = false;
        anim_active_ = false;
        anim_closing_ = false;
        anim_behind_logo_ = false;
        vfx_unfold_active_ = false;
        set_click_through(false);
        timer_res_.set(false);
        KillTimer(window, 1);
        KillTimer(window, kAnimTimerId);
        KillTimer(window, kFlushTimerId);
        pending_flush_ = false;
        if (GetCapture() == window) ReleaseCapture();
        ShowWindow(window, SW_HIDE);
        if (lens && feed) feed->clear();
        message.clear();
        if (lens) { frame = {}; release_glass(); art = {}; anim_src_pixels_.clear(); }
        hovering = has_frame = false;
        if (lens && on_loupe_deployed) on_loupe_deployed(false);
    }
    void show(bool on) {
        if (!window) return;
        if (on) {
            if (visible && !anim_closing_) return;
            const bool resume_from_close = (visible && anim_closing_);
            RECT current_rc{};
            if (resume_from_close) {
                current_rc = IsRectEmpty(&fold_last_glass_rc_) ? anim_from_ : fold_last_glass_rc_;
            }
            visible = true;
            anim_closing_ = false;
            anim_active_ = false;
            vfx_unfold_active_ = false;
            set_click_through(false);
            KillTimer(window, kAnimTimerId);
            if (lens && animate_lens) {
                if (on_loupe_deployed) on_loupe_deployed(true);
                start_open_anim(resume_from_close ? &current_rc : nullptr);
                // Show while explicitly preserving the behind-logo Z-order set by start_open_anim!
                if (anim_behind_logo_ && logo_hwnd_ && IsWindow(logo_hwnd_)) {
                    SetWindowPos(window, logo_hwnd_, 0, 0, 0, 0,
                                 SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
                } else {
                    ShowWindow(window, SW_SHOWNOACTIVATE);
                }
            } else {
                if (lens && on_loupe_deployed) on_loupe_deployed(true);
                place();
                ShowWindow(window, SW_SHOWNOACTIVATE);
            }
            last_time = GetTickCount64();
            if (!lens) SetTimer(window, 1, 40, nullptr);
            SetWindowDisplayAffinity(window, WDA_EXCLUDEFROMCAPTURE);
            if (!lens) InvalidateRect(window, nullptr, FALSE);
        } else {
            if (!visible || anim_closing_) return;
            if (lens && animate_lens && bitmap && !IsRectEmpty(&logo_rect_)) {
                // Slick reverse fold transition: snuff flames -> curling wispy smoke + tuck behind top-left X!
                if (GetCapture() == window) ReleaseCapture();
                if (feed) feed->clear();
                vfx_unfold_active_ = false;
                hovering = has_frame = false;
                start_close_anim();
                return;
            }
            hide_immediate();
        }
    }
    static RECT work_area(RECT bounds) {
        MONITORINFO info{sizeof(info)};
        if (GetMonitorInfoW(MonitorFromRect(&bounds, MONITOR_DEFAULTTONEAREST), &info))
            return info.rcWork;
        return {0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    }
    static RECT panel_area(RECT panel) {
        panel.bottom = std::min(panel.bottom, panel.top + 34);
        return work_area(panel);
    }
    RECT destination(RECT panel, bool attached) const {
        const RECT work = attached ? panel_area(panel) : work_area(floating);
        const int pw = panel.right - panel.left;
        const auto size = LensShape::fit(pw, scale, work.right - work.left,
            attached ? headroom : int(work.bottom - work.top));
        LONG x = attached ? panel.left + pw / 2 - LensShape::anchor(size.cx) :
            (floating.left + floating.right - size.cx) / 2;
        LONG y = attached ? panel.top - size.cy : (floating.top + floating.bottom - size.cy) / 2;
        x = std::clamp(x, work.left, work.right - size.cx);
        y = std::clamp(y, work.top, work.bottom - size.cy);
        return {x, y, x + size.cx, y + size.cy};
    }
    void place(bool allow_anim = false) {
        if (!window || !visible || anim_closing_) return;
        RECT r{};
        GetWindowRect(owner, &r);
        if (!lens) {
            const int th = strip_h > 0 ? strip_h : tape_h;
            SetWindowPos(window, nullptr, r.left, r.bottom, r.right - r.left, th, SWP_NOACTIVATE | SWP_NOZORDER);
            return;
        }
        RECT screen = destination(r, docked);
        if (IsRectEmpty(&screen)) return;
        if (!docked) floating = screen;

        // Do NOT cancel an in-flight unfold/scale animation when sync_strips calls place() for the same rect!
        if (anim_active_ && EqualRect(&last_rect_, &screen)) return;

        // Smooth zero-stutter QPC spring animation on scale (1x <-> 2.5x) or dock snap!
        if (allow_anim && animate_lens && bitmap && !IsRectEmpty(&last_rect_) && !EqualRect(&last_rect_, &screen)) {
            start_rect_anim(last_rect_, screen);
            return;
        }
        if (anim_active_) {
            // Live drag or panel move supersedes animation immediately with zero lag!
            KillTimer(window, kAnimTimerId);
            anim_active_ = false;
            if (!vfx_unfold_active_ && GetCapture() != window) timer_res_.set(false);
            if (anim_behind_logo_) {
                SetWindowPos(window, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE);
                anim_behind_logo_ = false;
            }
        }
        // 1:1 reversible 3D bevel gem rotation coupled directly to Loupe drag/movement!
        if (!IsRectEmpty(&last_rect_)) {
            const float dx = float(screen.left - last_rect_.left);
            const float dy = float(screen.top - last_rect_.top);
            if (std::abs(dx) + std::abs(dy) > 0.5f && std::abs(dx) + std::abs(dy) < 900.0f) {
                const float inv_w = 2.20f / std::max(140.0f, float(screen.right - screen.left));
                const float inv_h = 2.20f / std::max(100.0f, float(screen.bottom - screen.top));
                bevel_yaw_ -= dx * inv_w;
                bevel_pitch_ -= dy * inv_h;
                constexpr float kTwoPi = 6.2831853f;
                if (bevel_yaw_ > kTwoPi * 4.0f || bevel_yaw_ < -kTwoPi * 4.0f) bevel_yaw_ -= std::floor(bevel_yaw_ / kTwoPi) * kTwoPi;
                if (bevel_pitch_ > kTwoPi * 4.0f || bevel_pitch_ < -kTwoPi * 4.0f) bevel_pitch_ -= std::floor(bevel_pitch_ / kTwoPi) * kTwoPi;
            }
        }
        last_rect_ = screen;
        if (feed) feed->request(screen, window);
        const auto before = frame.sequence;
        has_frame = feed && feed->read(frame);
        RECT prior{};
        GetWindowRect(window, &prior);
        if (bitmap && EqualRect(&prior, &screen) && frame.sequence == before && !optical_lens) return;
        const int sw = screen.right - screen.left, sh = screen.bottom - screen.top;
        // During high-polling mouse drags (250-1000 Hz), pace full glass redraws at crisp 120 Hz
        // (7.5 ms) with a 1 ms-precision 4 ms flush timer so magnified pixels stay locked to cursor!
        if (optical_lens && bitmap && dib_w_ == sw && dib_h_ == sh &&
            GetCapture() == window && moved && (qpc_now_ms() - last_present_ms_) < 7.5) {
            if (!pending_flush_) {
                pending_flush_ = true;
                timer_res_.set(true);
                SetTimer(window, kFlushTimerId, 4, nullptr);
            }
            return;
        }
        POINT point{screen.left, screen.top};
        if (!present_glass(sw, sh, &point))
            InvalidateRect(window, nullptr, FALSE);
    }
    template<class T> void update(const T& t, bool enabled, bool lens_only = false) {
        if (lens) return;
        char rate[128], power[160];
        if (lens_only)
            std::snprintf(rate, sizeof(rate), "Lens only  ·  NPU %.1f ms  ·  %.0f fresh/s", t.npu_ms, t.fresh_hz);
        else if (enabled)
            std::snprintf(rate, sizeof(rate), "%.0f FPS  ·  NPU %.1f ms  ·  %.0f fresh/s",
                          t.fps, t.npu_ms, t.fresh_hz);
        else std::snprintf(rate, sizeof(rate), "Effect paused  ·  Ctrl+Alt+F8 to resume");
        std::string line;
        auto append = [&](const char* part) {
            if (!line.empty()) line += "  ·  ";
            line += part;
        };
        auto rail = [&](const char* name, double watts) {
            if (watts < 0) return;
            std::snprintf(power, sizeof(power), "%s %.1f W", name, watts);
            append(power);
        };
        rail("NPU", t.npu_watts);
        rail("SoC", t.soc_watts);
        if ((enabled || lens_only) && t.npu_watts >= .05 && t.sustained_tops > .05) {
            std::snprintf(power, sizeof(power), "%.2f TOPS/W", t.sustained_tops / t.npu_watts);
            append(power);
        }
        if (line.empty()) line = "Power readings unavailable  ·  See Diagnostics for details";
        char path[128];
        std::snprintf(path, sizeof(path), "%d × %d  ·  %s  ·  %.1f%% suppressed", t.width, t.height,
                      t.is_dxgi ? "DXGI" : "WGC", t.suppressed_pct);
        stats = {rate, line, t.width > 0 && t.height > 0 ? path : "Waiting for a capture source"};
        if (message.empty()) select_message();
    }
    void paint(HDC target, int w, int h) {
        if (w <= 0 || h <= 0) return;
        ensure_ticker_fonts(h);
        const bool tip = slot % 2;
        const COLORREF panel = RGB(21, 23, 26), well = hovering ? RGB(25, 28, 31) : RGB(16, 19, 22),
                       wire = RGB(71, 83, 93), border = RGB(77, 87, 98), seam = RGB(36, 42, 47),
                       white = RGB(241, 243, 246), muted = RGB(195, 205, 217),
                       lime = RGB(188, 246, 113), green = RGB(33, 45, 30), green_edge = RGB(62, 92, 46),
                       blue = RGB(118, 196, 255), blue_bg = RGB(24, 38, 52), blue_edge = RGB(62, 102, 136);
        const COLORREF accent = tip ? blue : lime, badge_bg = tip ? blue_bg : green, badge_edge = tip ? blue_edge : green_edge;
        auto sc = [&](int v) { return MulDiv(v, h, tape_h); };
        auto old_pen = SelectObject(target, GetStockObject(DC_PEN));
        auto old_brush = SelectObject(target, GetStockObject(DC_BRUSH));
        auto fill = [&](int a, int b, int c, int d, COLORREF ink) {
            RECT r{a, b, c, d};
            SetDCBrushColor(target, ink);
            FillRect(target, &r, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
        };
        auto round_box = [&](int a, int b, int c, int d, int radius, COLORREF bg, COLORREF edge) {
            SetDCPenColor(target, edge);
            SetDCBrushColor(target, bg);
            RoundRect(target, a, b, c, d, radius, radius);
        };
        fill(0, 0, w, h, wire);
        fill(1, 1, w - 1, h - 1, panel);
        fill(1, 0, w - 1, 1, seam);
        const int pad_x = sc(8), pad_y = sc(4), well_r = sc(8);
        round_box(pad_x, pad_y, w - pad_x, h - pad_y, well_r, well, hovering ? border : seam);
        const int badge_l = sc(12), badge_t = sc(6), badge_r = sc(84), badge_b = h - sc(6);
        if (badge_r + sc(20) < w) {
            round_box(badge_l, badge_t, badge_r, badge_b, sc(6), badge_bg, badge_edge);
            const int dot_s = std::max(4, sc(5)), dot_x = sc(19), dot_y = (h - dot_s) / 2;
            round_box(dot_x, dot_y, dot_x + dot_s, dot_y + dot_s, dot_s, accent, accent);
        }
        auto prev_font = SelectObject(target, badge_font ? badge_font : font);
        SetBkMode(target, TRANSPARENT);
        SetTextColor(target, accent);
        RECT badge_rc{sc(27), badge_t, badge_r - sc(4), badge_b};
        DrawTextW(target, tip ? L"TIP" : slot % 6 == 2 ? L"POWER" : slot % 6 == 4 ? L"INPUT" : L"LIVE", -1, &badge_rc,
                  DT_NOPREFIX | DT_SINGLELINE | DT_VCENTER | DT_CENTER);
        const std::wstring wmsg = to_wide_strip(message);
        SelectObject(target, body_font ? body_font : font);
        SIZE extent{};
        if (!wmsg.empty())
            GetTextExtentPoint32W(target, wmsg.data(), int(wmsg.size()), &extent);
        length = extent.cx;
        const int text_x = sc(94), text_r = w - sc(28);
        if (text_r > text_x && !wmsg.empty()) {
            SetTextColor(target, tip ? muted : white);
            RECT clip{text_x, pad_y, text_r, h - pad_y};
            ExtTextOutW(target, text_x - scroll, (h - extent.cy) / 2, ETO_CLIPPED, &clip,
                        wmsg.data(), UINT(wmsg.size()), nullptr);
        }
        if (hovering) {
            const int bw = std::max(2, sc(2)), bh = std::max(6, sc(10)), by = (h - bh) / 2, bx = w - sc(21);
            fill(bx, by, bx + bw, by + bh, accent);
            fill(bx + bw + std::max(2, sc(2)), by, bx + bw * 2 + std::max(2, sc(2)), by + bh, accent);
        } else {
            SelectObject(target, icon_font ? icon_font : font);
            SetTextColor(target, RGB(140, 152, 166));
            RECT chev{w - sc(25), pad_y, w - sc(10), h - pad_y};
            DrawTextW(target, L"›", -1, &chev, DT_NOPREFIX | DT_SINGLELINE | DT_VCENTER | DT_CENTER);
        }
        SelectObject(target, prev_font);
        SelectObject(target, old_brush);
        SelectObject(target, old_pen);
    }
#ifdef HEXEN_PANEL_TESTS
    friend struct PanelProbe;
#endif
private:
    HWND owner = nullptr;
    LensFeed* feed = nullptr;
    ScreenSpecularEnv* env = nullptr;
    LensFeed::Sample frame;
    LensArt art;
    HFONT font = nullptr;
    int cached_font_h = 0;
    HFONT badge_font = nullptr, body_font = nullptr, icon_font = nullptr;
    bool lens = false, visible = false, has_frame = false, hovering = false, moved = false;
    POINT down{};
    RECT floating{}, drag_start{}, last_rect_{};
    HDC glass_dc = nullptr;
    HBITMAP bitmap = nullptr;
    HGDIOBJ prior_bitmap = nullptr;
    uint32_t* glass_pixels = nullptr;
    int dib_w_ = 0, dib_h_ = 0;

    // Zero-stutter QPC spring-overshoot animation & Flame/Sparks/Smoke VFX state (120 Hz via 1 ms timer)
    double qpc_inv_ms_ = 0.0;
    TimerResGuard timer_res_;
    bool anim_active_ = false;
    bool anim_is_open_ = false;
    bool anim_closing_ = false;
    bool anim_behind_logo_ = false;
    bool effect_active_ = false;
    bool vfx_unfold_active_ = false;
    bool click_through_ = false;
    uint32_t vfx_seed_ = 1u;
    double anim_start_ms_ = 0.0;
    double anim_dur_ms_ = 320.0;
    double vfx_start_ms_ = 0.0;
    double last_present_ms_ = -1e9;
    bool pending_flush_ = false;
    RECT anim_from_{}, anim_to_{}, fold_union_{}, fold_last_glass_rc_{};
    int fold_hex_cx_ = 0, fold_hex_cy_ = 0, fold_hex_r_ = 0;
    HWND logo_hwnd_ = nullptr;
    RECT logo_rect_{};
    float bevel_yaw_ = -0.22f;
    float bevel_pitch_ = 0.08f;
    std::vector<uint32_t> anim_src_pixels_;
    int anim_src_w_ = 0, anim_src_h_ = 0;

    void set_click_through(bool on) {
        if (!window || click_through_ == on) return;
        click_through_ = on;
        const LONG_PTR ex = GetWindowLongPtrW(window, GWL_EXSTYLE);
        SetWindowLongPtrW(window, GWL_EXSTYLE, on ? (ex | WS_EX_TRANSPARENT) : (ex & ~WS_EX_TRANSPARENT));
    }

    double qpc_now_ms() const {
        LARGE_INTEGER t{};
        QueryPerformanceCounter(&t);
        return double(t.QuadPart) * qpc_inv_ms_;
    }

    // Lively underdamped optical spring (overshoots ~5%, settles butter-smooth in 1.0)
    static float spring_ease(float u) {
        if (u <= 0.0f) return 0.0f;
        if (u >= 1.0f) return 1.0f;
        const float env_d = std::exp(-6.8f * u);
        const float osc = std::cos(9.5f * u) + 0.40f * std::sin(9.5f * u);
        return 1.0f - env_d * osc;
    }

    // Smooth cubic ease-in-out for crisp fold tucking back behind the top-left logo
    static float fold_ease(float u) {
        u = std::clamp(u, 0.0f, 1.0f);
        return u < 0.5f ? (4.0f * u * u * u) : (1.0f - std::pow(-2.0f * u + 2.0f, 3.0f) * 0.5f);
    }

    void set_z_behind_logo(bool behind) {
        if (!window) return;
        if (behind && logo_hwnd_ && IsWindow(logo_hwnd_)) {
            SetWindowPos(window, logo_hwnd_, 0, 0, 0, 0, SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE);
            anim_behind_logo_ = true;
        } else {
            SetWindowPos(window, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE);
            anim_behind_logo_ = false;
        }
    }

    void start_open_anim(const RECT* from_override = nullptr) {
        RECT r{};
        GetWindowRect(owner, &r);
        RECT target = destination(r, docked);
        if (IsRectEmpty(&target)) return;
        if (!docked) floating = target;
        const int tw = target.right - target.left, th = target.bottom - target.top;
        if (feed) feed->request(target, window);
        has_frame = feed && feed->read(frame);
        art.prepare(tw, th);
        const auto env_snap = env ? env->read() : ScreenSpecularEnv::Snapshot{};
        anim_src_pixels_.resize(size_t(tw) * size_t(th));
        art.draw(anim_src_pixels_.data(), tw, th, has_frame ? &frame : nullptr, true, optical_lens, &env_snap, -1.0f, bevel_yaw_, bevel_pitch_, effect_active_);
        anim_src_w_ = tw; anim_src_h_ = th;

        if (from_override && !IsRectEmpty(from_override)) {
            anim_from_ = *from_override;
        } else if (!IsRectEmpty(&logo_rect_)) {
            // Unfold straight out from behind THE top-left logo's exact sheared-hex rect!
            anim_from_ = logo_rect_;
        } else {
            const int cx = (target.left + target.right) / 2, cy = target.bottom - th / 4;
            const int sw = std::max(64, int(tw * 0.46f)), sh = std::max(36, int(th * 0.46f));
            anim_from_ = {cx - sw / 2, cy - sh / 2, cx + sw / 2, cy + sh / 2};
        }
        anim_to_ = target;
        last_rect_ = target;
        anim_is_open_ = true;
        anim_closing_ = false;
        vfx_unfold_active_ = false;
        ++vfx_seed_;
        anim_dur_ms_ = 320.0; // Balanced weightier spring for the 1.5x default Loupe!
        anim_start_ms_ = qpc_now_ms();
        anim_active_ = true;
        timer_res_.set(true);
        // Start tucked BEHIND the top-left ruby X emblem, then sweep smoothly IN FRONT mid-flight!
        set_z_behind_logo(true);
        step_anim();
        SetTimer(window, kAnimTimerId, 8, nullptr);
    }

    void start_close_anim() {
        RECT cur{};
        GetWindowRect(window, &cur);
        if (IsRectEmpty(&cur)) cur = last_rect_;
        if (IsRectEmpty(&cur) || IsRectEmpty(&logo_rect_)) {
            hide_immediate();
            return;
        }
        // Snapshot the current glass DIB so the fold animation glides at 120 Hz with 0 ms overhead!
        if (glass_pixels && dib_w_ > 1 && dib_h_ > 1) {
            anim_src_w_ = dib_w_;
            anim_src_h_ = dib_h_;
            anim_src_pixels_.assign(glass_pixels, glass_pixels + size_t(dib_w_) * size_t(dib_h_));
        } else if (anim_src_pixels_.empty()) {
            hide_immediate();
            return;
        }
        anim_from_ = cur;
        anim_to_ = logo_rect_;
        fold_last_glass_rc_ = cur;

        // Build screen-fixed union canvas covering the Loupe (+ upward smoke headroom) AND top-left logo
        // so smoke billows straight upward from where the flames died while the glass tucks behind the X!
        const RECT work = work_area(cur);
        const int smoke_pad_top = effect_active_ ? 0 : 76;
        const int smoke_pad_side = effect_active_ ? 0 : 28;
        RECT smoke_box{
            cur.left - smoke_pad_side, cur.top - smoke_pad_top,
            cur.right + smoke_pad_side, cur.bottom + 16
        };
        fold_union_ = {
            std::max(work.left, std::min(smoke_box.left, logo_rect_.left)),
            std::max(work.top, std::min(smoke_box.top, logo_rect_.top)),
            std::min(work.right, std::max(smoke_box.right, logo_rect_.right)),
            std::min(work.bottom, std::max(smoke_box.bottom, logo_rect_.bottom))
        };
        fold_hex_cx_ = ((cur.left + cur.right) / 2) - fold_union_.left;
        fold_hex_cy_ = ((cur.top + cur.bottom) / 2) - fold_union_.top;
        fold_hex_r_  = LensShape::radiusFor(cur.right - cur.left);

        anim_is_open_ = false;
        anim_closing_ = true;
        vfx_unfold_active_ = false;
        ++vfx_seed_;
        anim_dur_ms_ = effect_active_ ? (LensVfx::kFoldGlassDurSec * 1000.0) : (LensVfx::kFoldTotalDurSec * 1000.0);
        anim_start_ms_ = qpc_now_ms();
        anim_active_ = true;
        timer_res_.set(true);
        // Start IN FRONT of the logo, then tuck cleanly BEHIND the top-left ruby X mid-flight!
        set_z_behind_logo(false);
        step_anim();
        SetTimer(window, kAnimTimerId, 8, nullptr);
    }

    void start_rect_anim(RECT from, RECT target) {
        const int tw = target.right - target.left, th = target.bottom - target.top;
        if (feed) feed->request(target, window);
        has_frame = feed && feed->read(frame);
        art.prepare(tw, th);
        const auto env_snap = env ? env->read() : ScreenSpecularEnv::Snapshot{};
        anim_src_pixels_.resize(size_t(tw) * size_t(th));
        art.draw(anim_src_pixels_.data(), tw, th, has_frame ? &frame : nullptr, true, optical_lens, &env_snap, -2.0f, bevel_yaw_, bevel_pitch_, effect_active_);
        anim_src_w_ = tw; anim_src_h_ = th;

        anim_from_ = from;
        anim_to_ = target;
        last_rect_ = target;
        anim_is_open_ = false;
        anim_closing_ = false;
        vfx_unfold_active_ = false;
        anim_dur_ms_ = 270.0;
        anim_start_ms_ = qpc_now_ms();
        anim_active_ = true;
        timer_res_.set(true);
        step_anim();
        SetTimer(window, kAnimTimerId, 8, nullptr);
    }

    void ensure_dib(int w, int h) {
        if (bitmap && dib_w_ == w && dib_h_ == h) return;
        release_glass();
        glass_dc = CreateCompatibleDC(nullptr);
        if (!glass_dc) return;
        BITMAPINFO bi{};
        bi.bmiHeader = {sizeof(BITMAPINFOHEADER), w, -h, 1, 32, BI_RGB};
        void* pixels = nullptr;
        bitmap = CreateDIBSection(glass_dc, &bi, DIB_RGB_COLORS, &pixels, nullptr, 0);
        if (!bitmap) { release_glass(); return; }
        glass_pixels = static_cast<uint32_t*>(pixels);
        prior_bitmap = SelectObject(glass_dc, bitmap);
        dib_w_ = w; dib_h_ = h;
    }

    static inline uint32_t swar_lerp(uint32_t a, uint32_t b, uint32_t w) {
        constexpr uint32_t kMask = 0x00ff00ffu;
        const uint32_t inv = 256u - w;
        const uint32_t rb = ((((a & kMask) * inv + (b & kMask) * w) + 0x00800080u) >> 8) & kMask;
        const uint32_t ag = (((((a >> 8) & kMask) * inv + ((b >> 8) & kMask) * w) + 0x00800080u) >> 8) & kMask;
        return rb | (ag << 8);
    }

    void step_anim() {
        if (!window || !visible) return;

        // Post-unfold live Ignition Herald VFX (IQ-Simplex fire shader + sparks on the docked live Loupe!)
        if (!anim_active_ && vfx_unfold_active_) {
            const float t_sec = float((qpc_now_ms() - vfx_start_ms_) * 0.001);
            if (effect_active_ || t_sec >= LensVfx::kUnfoldDurSec) {
                vfx_unfold_active_ = false;
                KillTimer(window, kAnimTimerId);
                if (GetCapture() != window) timer_res_.set(false);
                RECT r{};
                if (GetWindowRect(window, &r) && !IsRectEmpty(&r)) {
                    present_glass(r.right - r.left, r.bottom - r.top);
                }
                return;
            }
            if (feed) has_frame = feed->read(frame) || has_frame;
            RECT r{};
            if (GetWindowRect(window, &r) && !IsRectEmpty(&r)) {
                present_glass(r.right - r.left, r.bottom - r.top);
            }
            return;
        }

        if (!anim_active_) return;
        const double elapsed_ms = qpc_now_ms() - anim_start_ms_;
        const float t_sec = float(elapsed_ms * 0.001);
        const float u = std::clamp(float(elapsed_ms / anim_dur_ms_), 0.0f, 1.0f);
        if (u >= 1.0f) {
            if (anim_closing_) {
                hide_immediate();
                return;
            }
            const bool launch_unfold_vfx = anim_is_open_ && !effect_active_ && optical_lens;
            anim_active_ = false;
            anim_src_pixels_.clear();
            if (anim_behind_logo_) set_z_behind_logo(false);
            const int tw = anim_to_.right - anim_to_.left, th = anim_to_.bottom - anim_to_.top;
            if (feed) feed->request(anim_to_, window);
            has_frame = feed && feed->read(frame);
            if (launch_unfold_vfx) {
                vfx_unfold_active_ = true;
                vfx_start_ms_ = qpc_now_ms();
                // Keep kAnimTimerId (8 ms @ 1 ms timer res) running cleanly for the 0.86 s fire/spark herald!
            } else {
                KillTimer(window, kAnimTimerId);
                if (GetCapture() != window) timer_res_.set(false);
            }
            POINT pt{anim_to_.left, anim_to_.top};
            present_glass(tw, th, &pt, -2.0f);
            return;
        }

        auto lerpi = [](LONG a, LONG b, float t) { return LONG(std::lround(double(a) + double(b - a) * double(t))); };
        const float travel_d = std::hypot(
            float((anim_to_.left + anim_to_.right - anim_from_.left - anim_from_.right) / 2),
            float((anim_to_.top + anim_to_.bottom - anim_from_.top - anim_from_.bottom) / 2));
        const float arc_amp_x = std::clamp(travel_d * 0.12f, 22.0f, 48.0f);
        const float arc_amp_y = std::clamp(travel_d * 0.11f, 24.0f, 44.0f);

        // === FOLD ANIMATION: Glass tucks behind top-left X WHILE smoke billows up from extinguished flames! ===
        if (anim_closing_) {
            const int uw = fold_union_.right - fold_union_.left;
            const int uh = fold_union_.bottom - fold_union_.top;
            if (uw < 32 || uh < 32) { hide_immediate(); return; }
            const float u_glass = std::clamp(t_sec / LensVfx::kFoldGlassDurSec, 0.0f, 1.0f);
            const bool want_behind = (u_glass >= 0.48f);
            if (want_behind != anim_behind_logo_) set_z_behind_logo(want_behind);
            if (u_glass >= 0.78f && on_loupe_deployed) on_loupe_deployed(false);
            if (u_glass >= 1.0f) set_click_through(true); // Pass clicks straight through lingering smoke tail!

            ensure_dib(uw, uh);
            if (!glass_pixels) return;
            std::memset(glass_pixels, 0, size_t(uw) * size_t(uh) * 4u);

            // 1. Render shrinking crystal Loupe (with outer flames rapidly snuffing out over 0..0.11 s!)
            if (u_glass < 1.0f && anim_src_w_ >= 2 && anim_src_h_ >= 2 &&
                anim_src_pixels_.size() >= size_t(anim_src_w_) * size_t(anim_src_h_)) {
                const float s = fold_ease(u_glass);
                const int cw = std::max(44, int(lerpi(anim_from_.right - anim_from_.left, anim_to_.right - anim_to_.left, s)));
                const int ch = std::max(28, int(lerpi(anim_from_.bottom - anim_from_.top, anim_to_.bottom - anim_to_.top, s)));
                int cx = int(lerpi((anim_from_.left + anim_from_.right) / 2, (anim_to_.left + anim_to_.right) / 2, s));
                int cy = int(lerpi((anim_from_.top + anim_from_.bottom) / 2, (anim_to_.top + anim_to_.bottom) / 2, s));
                const float arc = std::sin(u_glass * 3.14159265f);
                cx += int(std::lround(arc * arc_amp_x * 0.85f));
                cy -= int(std::lround(arc * arc_amp_y));
                const int gx0 = cx - cw / 2 - fold_union_.left;
                const int gy0 = cy - ch / 2 - fold_union_.top;
                fold_last_glass_rc_ = {cx - cw / 2, cy - ch / 2, cx - cw / 2 + cw, cy - ch / 2 + ch};

                const float glass_alpha = std::clamp((1.0f - u_glass) * 5.2f, 0.0f, 1.0f);
                const unsigned ga_u = unsigned(glass_alpha * 255.0f + 0.5f);
                const float flame_snuff = std::max(0.0f, 1.0f - t_sec * (1.0f / 0.11f));
                const int max_ix = anim_src_w_ - 1, max_iy = anim_src_h_ - 1;
                const int sx_step = (max_ix << 16) / std::max(1, cw - 1);
                const int sy_step = (max_iy << 16) / std::max(1, ch - 1);
                const int y_beg = std::max(0, -gy0), y_end = std::min(ch, uh - gy0);
                const int x_beg = std::max(0, -gx0), x_end = std::min(cw, uw - gx0);
                for (int y = y_beg; y < y_end; ++y) {
                    const int sy = y * sy_step;
                    const int iy0 = std::clamp(sy >> 16, 0, max_iy), iy1 = std::min(max_iy, iy0 + 1);
                    const uint32_t wy = uint32_t((sy >> 8) & 255);
                    const uint32_t* r0 = anim_src_pixels_.data() + size_t(iy0) * size_t(anim_src_w_);
                    const uint32_t* r1 = anim_src_pixels_.data() + size_t(iy1) * size_t(anim_src_w_);
                    uint32_t* dst = glass_pixels + size_t(gy0 + y) * size_t(uw) + size_t(gx0);
                    for (int x = x_beg; x < x_end; ++x) {
                        const int sx = x * sx_step;
                        const int ix0 = std::clamp(sx >> 16, 0, max_ix), ix1 = std::min(max_ix, ix0 + 1);
                        const uint32_t wx = uint32_t((sx >> 8) & 255);
                        uint32_t px = swar_lerp(swar_lerp(r0[ix0], r0[ix1], wx), swar_lerp(r1[ix0], r1[ix1], wx), wy);
                        const uint32_t a = px >> 24;
                        if (a == 0u) continue;
                        // Rapidly extinguish translucent flame plumes (a < 235) as the Loupe folds!
                        unsigned att = ga_u;
                        if (a < 235u && flame_snuff < 0.99f) {
                            att = unsigned(float(att) * flame_snuff);
                        }
                        if (att == 0u) continue;
                        dst[x] = (att >= 255u) ? px : LensArt::attenuate(px, att);
                    }
                }
            }

            // 2. Render curling wispy IQ-Simplex smoke rising from the extinguished hex perimeter!
            if (!effect_active_ && optical_lens) {
                LensVfx::apply_fold_smoke(glass_pixels, uw, uh, fold_hex_cx_, fold_hex_cy_, fold_hex_r_, t_sec, vfx_seed_);
            }

            SIZE sz{uw, uh};
            POINT pt{fold_union_.left, fold_union_.top}, origin{};
            BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
            UpdateLayeredWindow(window, nullptr, &pt, &sz, glass_dc, &origin, 0, &blend, ULW_ALPHA);
            return;
        }

        // === UNFOLD / SCALE SPRING ANIMATION (1.5x default <-> 2.5x zoom or from behind top-left X) ===
        if (anim_is_open_) {
            const bool want_behind = (u < 0.44f);
            if (want_behind != anim_behind_logo_) set_z_behind_logo(want_behind);
        }

        const float s = spring_ease(u);
        const int cw = std::max(44, int(lerpi(anim_from_.right - anim_from_.left, anim_to_.right - anim_to_.left, s)));
        const int ch = std::max(28, int(lerpi(anim_from_.bottom - anim_from_.top, anim_to_.bottom - anim_to_.top, s)));
        int cx = int(lerpi((anim_from_.left + anim_from_.right) / 2, (anim_to_.left + anim_to_.right) / 2, s));
        int cy = int(lerpi((anim_from_.top + anim_from_.bottom) / 2, (anim_to_.top + anim_to_.bottom) / 2, s));

        if (anim_is_open_) {
            const float arc = std::sin(u * 3.14159265f);
            cx -= int(std::lround(arc * arc_amp_x));
            cy -= int(std::lround(arc * arc_amp_y));
        }
        const int x0 = cx - cw / 2, y0 = cy - ch / 2;

        // Zero-stutter pure-integer SWAR bilinear blit of the pre-rendered optical glass into (cw x ch) DIB!
        ensure_dib(cw, ch);
        if (!glass_pixels || anim_src_w_ < 2 || anim_src_h_ < 2 ||
            anim_src_pixels_.size() < size_t(anim_src_w_) * size_t(anim_src_h_)) return;
        const int max_ix = anim_src_w_ - 1;
        const int max_iy = anim_src_h_ - 1;
        const int sx_step = (max_ix << 16) / std::max(1, cw - 1);
        const int sy_step = (max_iy << 16) / std::max(1, ch - 1);
        int sy = 0;
        for (int y = 0; y < ch; ++y, sy += sy_step) {
            const int iy0 = std::clamp(sy >> 16, 0, max_iy);
            const int iy1 = std::min(max_iy, iy0 + 1);
            const uint32_t wy = uint32_t((sy >> 8) & 255);
            const uint32_t* r0 = anim_src_pixels_.data() + size_t(iy0) * size_t(anim_src_w_);
            const uint32_t* r1 = anim_src_pixels_.data() + size_t(iy1) * size_t(anim_src_w_);
            uint32_t* dst = glass_pixels + size_t(y) * size_t(cw);
            int sx = 0;
            for (int x = 0; x < cw; ++x, sx += sx_step) {
                const int ix0 = std::clamp(sx >> 16, 0, max_ix);
                const int ix1 = std::min(max_ix, ix0 + 1);
                const uint32_t wx = uint32_t((sx >> 8) & 255);
                const uint32_t top = swar_lerp(r0[ix0], r0[ix1], wx);
                const uint32_t bot = swar_lerp(r1[ix0], r1[ix1], wx);
                uint32_t px = swar_lerp(top, bot, wy);
                // Keep outer painted flames suppressed while unfolding so the ignition fire shader heralds them!
                if (anim_is_open_ && !effect_active_ && optical_lens && (px >> 24) < 235u) {
                    px = 0u;
                }
                dst[x] = px;
            }
        }
        BYTE alpha = 255;
        if (anim_is_open_) alpha = BYTE(std::clamp(int(std::min(1.0f, u * 6.5f) * 255.0f), 42, 255));
        SIZE sz{cw, ch};
        POINT pt{x0, y0}, origin{};
        BLENDFUNCTION blend{AC_SRC_OVER, 0, alpha, AC_SRC_ALPHA};
        UpdateLayeredWindow(window, nullptr, &pt, &sz, glass_dc, &origin, 0, &blend, ULW_ALPHA);
    }

    static std::wstring to_wide_strip(const std::string& text) {
        if (text.empty()) return {};
        const int need = MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), nullptr, 0);
        if (need <= 0) return {};
        std::wstring out(size_t(need), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), &out[0], need);
        return out;
    }
    void release_ticker_fonts() {
        if (badge_font) DeleteObject(badge_font);
        if (body_font) DeleteObject(body_font);
        if (icon_font) DeleteObject(icon_font);
        badge_font = body_font = icon_font = nullptr;
        cached_font_h = 0;
    }
    void ensure_ticker_fonts(int h) {
        if (h <= 0 || (cached_font_h == h && badge_font && body_font && icon_font)) return;
        release_ticker_fonts();
        badge_font = CreateFontW(-std::max(10, MulDiv(11, h, tape_h)), 0, 0, 0, 700, 0, 0, 0,
                                 DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        body_font = CreateFontW(-std::max(12, MulDiv(13, h, tape_h)), 0, 0, 0, 400, 0, 0, 0,
                                DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        icon_font = CreateFontW(-std::max(12, MulDiv(14, h, tape_h)), 0, 0, 0, 400, 0, 0, 0,
                                DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        cached_font_h = h;
    }
    int slot = 0, scroll = 0, length = 0;
    ULONGLONG elapsed = 0, last_time = 0;
    std::array<std::string, 3> stats;
    std::string message;

    void release_glass() {
        if (prior_bitmap) SelectObject(glass_dc, prior_bitmap);
        if (bitmap) DeleteObject(bitmap);
        if (glass_dc) DeleteDC(glass_dc);
        prior_bitmap = nullptr; bitmap = nullptr; glass_dc = nullptr; glass_pixels = nullptr;
        dib_w_ = dib_h_ = 0;
    }
    bool present_glass(int w, int h, POINT* destination = nullptr, float gleam = -2.0f) {
        if (w <= 0 || h <= 0) return false;
        const bool vfx_live = (vfx_unfold_active_ && !effect_active_ && optical_lens);
        // When unfold flame VFX modifies outer halo pixels, pass fresh=true so backing is cleanly restored each tick!
        const bool fresh = vfx_live || !bitmap || art.width != w || art.height != h || dib_w_ != w || dib_h_ != h;
        ensure_dib(w, h);
        if (!glass_pixels) return false;
        const auto env_snap = (!effect_active_ && env) ? env->read() : ScreenSpecularEnv::Snapshot{};
        art.draw(glass_pixels, w, h, has_frame ? &frame : nullptr, fresh, optical_lens, &env_snap, gleam, bevel_yaw_, bevel_pitch_, effect_active_);
        if (vfx_live) {
            const float t_vfx = float((qpc_now_ms() - vfx_start_ms_) * 0.001);
            LensVfx::apply_unfold(glass_pixels, w, h, t_vfx, vfx_seed_);
        }
        last_present_ms_ = qpc_now_ms();
        if (pending_flush_) {
            pending_flush_ = false;
            KillTimer(window, kFlushTimerId);
        }
        SIZE size{w, h};
        POINT origin{};
        BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
        return UpdateLayeredWindow(window, nullptr, destination, &size, glass_dc, &origin, 0, &blend, ULW_ALPHA) != FALSE;
    }

    void select_message() {
        static const char* tips[] = {
            "Fold the lens from the header or right-click the glass.",
            "Drag the glass to float. Double-click to dock it again.",
            "Hover here to pause. Click to skip to the next message.",
            "Right-click a slider to restore its default.",
            "Use Fovea and Outline P1 to see the protected center.",
            "Ctrl+Alt+N switches between the panel and the mini pill."
        };
        message = slot % 2 ? tips[slot / 2] : stats[(slot / 2) % 3];
        elapsed = 0;
        scroll = 0;
        length = 0;
        if (window) InvalidateRect(window, nullptr, FALSE);
    }
    void advance() { slot = (slot + 1) % 12; select_message(); }
    void tick(ULONGLONG now) {
        if (lens) {
            if (anim_active_) return; // 120 Hz spring/fold timer owns commits while animating
            const auto prior = frame;
            const bool fresh = feed && feed->read(frame);
            const bool repaint = fresh != has_frame ||
                (fresh && prior.sequence != frame.sequence && !art.unchanged(prior, frame));
            has_frame = fresh;
            if (repaint && !vfx_unfold_active_) {
                // Present every coalesced capture frame immediately (zero 16/31 ms timer choppiness!)
                RECT r{};
                GetWindowRect(window, &r);
                present_glass(r.right - r.left, r.bottom - r.top);
            }
        } else if (!hovering && GetCapture() != window) {
            elapsed += std::min<ULONGLONG>(now - last_time, 150);
            int next = elapsed < 1700 ? 0 : int((elapsed - 1700) / 21);
            if (next > length + 8) advance();
            else if (scroll != next) { scroll = next; InvalidateRect(window, nullptr, FALSE); }
        }
        last_time = now;
    }
    static LRESULT CALLBACK proc(HWND win, UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == WM_NCCREATE) SetWindowLongPtrW(win, GWLP_USERDATA,
            reinterpret_cast<LONG_PTR>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams));
        auto* self = reinterpret_cast<PanelStrip*>(GetWindowLongPtrW(win, GWLP_USERDATA));
        if (!self) return DefWindowProcW(win, msg, wp, lp);
        POINT pt{short(LOWORD(lp)), short(HIWORD(lp))};
        switch (msg) {
        case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
        case WM_ERASEBKGND: return 1;
        case LensFeed::ready:
            if (self->visible) self->tick(GetTickCount64());
            return 0;
        case WM_TIMER:
            if (wp == kAnimTimerId) { self->step_anim(); return 0; }
            if (wp == kFlushTimerId) {
                KillTimer(win, kFlushTimerId);
                self->pending_flush_ = false;
                if (self->visible && self->lens && !self->anim_active_) {
                    if (self->feed) self->has_frame = self->feed->read(self->frame);
                    RECT r{};
                    if (GetWindowRect(win, &r) && !IsRectEmpty(&r)) {
                        self->present_glass(r.right - r.left, r.bottom - r.top);
                    }
                }
                return 0;
            }
            if (self->visible) self->tick(GetTickCount64());
            return 0;
        case WM_RBUTTONDOWN:
            SendMessageW(self->owner, fold, self->lens ? 1 : 2, 0);
            return 0;
        case WM_SETCURSOR:
            if (self->lens) { SetCursor(LoadCursorW(nullptr, IDC_SIZEALL)); return TRUE; }
            break;
        case WM_LBUTTONDBLCLK:
            if (self->lens) {
                SendMessageW(self->owner, dock_change, 1, 0);
                return 0;
            }
            [[fallthrough]];
        case WM_LBUTTONDOWN:
            ClientToScreen(win, &pt);
            GetWindowRect(win, &self->drag_start);
            self->down = pt;
            self->moved = false;
            SetCapture(win);
            return 0;
        case WM_MOUSEMOVE:
            if (!self->hovering) {
                self->hovering = true;
                TRACKMOUSEEVENT t{sizeof(t), TME_LEAVE, win, 0};
                TrackMouseEvent(&t);
                if (!self->lens) InvalidateRect(win, nullptr, FALSE);
            }
            if (GetCapture() == win) {
                ClientToScreen(win, &pt);
                if (!self->moved && std::abs(pt.x - self->down.x) < 4 && std::abs(pt.y - self->down.y) < 4) return 0;
                self->moved = true;
                if (self->lens) {
                    self->docked = false;
                    self->floating = self->drag_start;
                    OffsetRect(&self->floating, pt.x - self->down.x, pt.y - self->down.y);
                    self->place(false);
                }
            }
            return 0;
        case WM_MOUSELEAVE:
            self->hovering = false;
            if (!self->lens) InvalidateRect(win, nullptr, FALSE);
            return 0;
        case WM_LBUTTONUP:
            if (GetCapture() != win) return 0;
            ReleaseCapture();
            if (self->lens) {
                if (!self->anim_active_ && !self->vfx_unfold_active_) self->timer_res_.set(false);
                if (self->moved) {
                    RECT panel{};
                    GetWindowRect(self->owner, &panel);
                    const RECT dock = self->destination(panel, true);
                    if (std::abs(self->floating.bottom - dock.bottom) <= 24 &&
                        std::abs(self->floating.left - dock.left) <= 36) self->docked = true;
                    SendMessageW(self->owner, dock_change, 0, 0);
                    if (self->pending_flush_ && !self->anim_active_) {
                        RECT r{};
                        if (GetWindowRect(win, &r) && !IsRectEmpty(&r)) {
                            self->present_glass(r.right - r.left, r.bottom - r.top);
                        }
                    }
                }
                return 0;
            }
            if (self->moved) return 0;
            self->advance();
            return 0;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC dc = BeginPaint(win, &ps);
            RECT r{};
            GetClientRect(win, &r);
            if (self->lens) {
                if (!self->anim_active_) self->present_glass(r.right, r.bottom);
                EndPaint(win, &ps);
                return 0;
            }
            HDC mem = CreateCompatibleDC(dc);
            BITMAPINFO bi{};
            bi.bmiHeader = {sizeof(BITMAPINFOHEADER), r.right, -r.bottom, 1, 32, BI_RGB};
            void* pixels = nullptr;
            HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &pixels, nullptr, 0);
            if (mem && bmp) {
                auto prev = SelectObject(mem, bmp);
                self->paint(mem, r.right, r.bottom);
                BitBlt(dc, 0, 0, r.right, r.bottom, mem, 0, 0, SRCCOPY);
                SelectObject(mem, prev);
            }
            if (bmp) DeleteObject(bmp);
            if (mem) DeleteDC(mem);
            EndPaint(win, &ps);
            return 0;
        }
        }
        return DefWindowProcW(win, msg, wp, lp);
    }
};
} // namespace unified_panel
