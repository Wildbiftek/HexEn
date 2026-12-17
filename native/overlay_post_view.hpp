#pragma once

// Lightweight, Windows-header-free ARM64 NEON L1-Hot Post-Compose Visual Effects for HexEn:
//   - Highlight / HUD White Text Protection Roll-Off (hud_guard)
//   - Live Neural Relighting X-Ray Views (xray_mode: 1 = 4x Signed Delta, 2 = AO Cyan / Bounce Amber Heatmap)
//   - Cursor-Tracking Split Wipe (split_mode = 4) & sheared hexagonal Cursor Neural Loupe (split_mode = 5)
// When all visual toggles are at their defaults (0 / false), has_post_pass() is false -> 0 extra instructions!

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace overlay_extras {

// Percentages travel together as a single atomic four-byte display snapshot.
struct ImageTuning {
    uint8_t lighting = 100, color = 100, detail = 100, highlights = 0;
    bool operator==(ImageTuning b) const {
        return lighting == b.lighting && color == b.color && detail == b.detail && highlights == b.highlights;
    }
    bool active() const { return !(*this == ImageTuning{}); }
};
static_assert(sizeof(ImageTuning) == 4);

// The wordmark's six vertices, normalized to a horizontal radius of 36.
// The leading point is above the midline, the trailing point below it.
// Inclusive spans are left unclipped until the row is composited.
struct SpeedHex {
    struct Span {
        int left=1,right=0;
        bool contains(int x) const { return x>=left && x<=right; }
    };
    static constexpr int height(int radius) { return std::max(1,(radius*17+18)/36); }
    static constexpr Span row(int cx,int dy,int radius) {
        const int h=height(radius);
        if(radius<1 || dy < -h || dy>h) return {};
        const int kink=h/3;
        auto cut=[&](int y) {
            return y<kink ? ((kink-y)*radius+3*h/2)/(3*h) :
                            ((y-kink)*radius+2*h)/(4*h);
        };
        return {cx-radius+cut(dy),cx+radius-cut(-dy)};
    }
};

struct OverlayPostView {
    ImageTuning image{};
    int split_mode = 0;   // 0=Off, 1=50%, 2=25%, 3=75%, 4=Cursor Wipe, 5=Cursor Loupe
    int split_x = 0;      // resolved vertical divider x for split_mode 1..4
    int cursor_x = 0;     // client-space cursor X for split_mode 4, 5
    int cursor_y = 0;     // client-space cursor Y for split_mode 5
    int loupe_half = 180; // horizontal radius of the logo aperture
    int xray_mode = 0;    // 0=Off, 1=Signed Relighting Delta (4x), 2=AO Cyan / Bounce Amber Heatmap
    bool hud_guard = false;
    int surface_lock = 0; // 0=Off (bit-exact neutral default), 1=Balanced (Async chroma+surface lock), 2=Strict (4-tap JBU corner lock)

    bool needs_full_row_enhance() const {
        return hud_guard || (xray_mode != 0) || (split_mode == 5);
    }

    bool has_post_pass() const {
        return hud_guard || (xray_mode != 0) || (split_mode == 5);
    }

    static inline uint8_t clamp_u8_i(int v) {
        return uint8_t(v < 0 ? 0 : (v > 255 ? 255 : v));
    }

    static inline uint8_t clamp_u8_f(float v) {
        int iv = int(std::lrintf(v));
        return clamp_u8_i(iv);
    }

    static inline void copy_raw_opaque_span(const uint8_t* sp, uint8_t* dp, int x0, int x1) {
        if (x0 >= x1) return;
        const uint32_t* s32 = reinterpret_cast<const uint32_t*>(sp);
        uint32_t* d32 = reinterpret_cast<uint32_t*>(dp);
        int x = x0;
#if defined(__ARM_NEON) || defined(__aarch64__)
        const uint32x4_t v_a = vdupq_n_u32(0xFF000000u);
        for (; x + 4 <= x1; x += 4) {
            vst1q_u32(d32 + x, vorrq_u32(vld1q_u32(s32 + x), v_a));
        }
#endif
        for (; x < x1; ++x) d32[x] = s32[x] | 0xFF000000u;
    }

    static inline void apply_hud_guard_row(int w, const uint8_t* sp, uint8_t* dp) {
        int x = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
        const uint8x8_t v_alpha = vdup_n_u8(255);
        const float16x8_t v_zero = vdupq_n_f16((__fp16)0.0f);
        const float16x8_t v_one = vdupq_n_f16((__fp16)1.0f);
        const float16x8_t v_255 = vdupq_n_f16((__fp16)255.0f);
        const float16x8_t v_205 = vdupq_n_f16((__fp16)205.0f);
        const float16x8_t v_inv42 = vdupq_n_f16((__fp16)(1.0f / 42.0f));
        const float16x8_t v_48 = vdupq_n_f16((__fp16)48.0f);
        const float16x8_t v_inv36 = vdupq_n_f16((__fp16)(1.0f / 36.0f));
        const float16x8_t v_238 = vdupq_n_f16((__fp16)238.0f);
        const float16x8_t v_inv17 = vdupq_n_f16((__fp16)(1.0f / 17.0f));
        const float16x8_t v_088 = vdupq_n_f16((__fp16)0.88f);
        for (; x + 8 <= w; x += 8) {
            uint8x8x4_t s = vld4_u8(sp + x * 4);
            const uint8x8_t mx8 = vmax_u8(vmax_u8(s.val[0], s.val[1]), s.val[2]);
            // Fast skip: if all 8 pixels have max(R,G,B) <= 205, leave enhanced 3D pixels 100% bit-exact untouched!
            if (vmaxv_u8(mx8) <= 205u) continue;
            const uint8x8_t mn8 = vmin_u8(vmin_u8(s.val[0], s.val[1]), s.val[2]);
            const uint8x8_t sat8 = vsub_u8(mx8, mn8);

            const float16x8_t mx = vcvtq_f16_u16(vmovl_u8(mx8));
            const float16x8_t sat = vcvtq_f16_u16(vmovl_u8(sat8));
            const float16x8_t wb = vminq_f16(vmaxq_f16(vmulq_f16(vsubq_f16(mx, v_205), v_inv42), v_zero), v_one);
            const float16x8_t wn = vminq_f16(vmaxq_f16(vmulq_f16(vsubq_f16(v_48, sat), v_inv36), v_zero), v_one);
            const float16x8_t wp = vminq_f16(vmaxq_f16(vmulq_f16(vsubq_f16(mx, v_238), v_inv17), v_zero), v_one);
            const float16x8_t prot = vmaxq_f16(vmulq_f16(wb, wn), wp);
            const float16x8_t keep = vfmsq_f16(v_one, prot, v_088);

            uint8x8x4_t d = vld4_u8(dp + x * 4);
            for (int c = 0; c < 3; ++c) {
                const float16x8_t sc = vcvtq_f16_u16(vmovl_u8(s.val[c]));
                const float16x8_t dc = vcvtq_f16_u16(vmovl_u8(d.val[c]));
                const float16x8_t out_c = vfmaq_f16(sc, vsubq_f16(dc, sc), keep);
                d.val[c] = vqmovn_u16(vcvtq_u16_f16(vminq_f16(vmaxq_f16(vrndnq_f16(out_c), v_zero), v_255)));
            }
            d.val[3] = v_alpha;
            vst4_u8(dp + x * 4, d);
        }
#endif
        for (; x < w; ++x) {
            const int o = x * 4;
            const int sb = sp[o + 0], sg = sp[o + 1], sr = sp[o + 2];
            const int mx = std::max({sb, sg, sr});
            if (mx <= 205) continue;
            const int mn = std::min({sb, sg, sr});
            const int sat = mx - mn;
            const float wb = std::clamp((float(mx) - 205.0f) * (1.0f / 42.0f), 0.0f, 1.0f);
            const float wn = std::clamp((48.0f - float(sat)) * (1.0f / 36.0f), 0.0f, 1.0f);
            const float wp = std::clamp((float(mx) - 238.0f) * (1.0f / 17.0f), 0.0f, 1.0f);
            const float prot = std::max(wb * wn, wp);
            const float keep = 1.0f - 0.88f * prot;
            dp[o + 0] = clamp_u8_f(float(sb) + (float(dp[o + 0]) - float(sb)) * keep);
            dp[o + 1] = clamp_u8_f(float(sg) + (float(dp[o + 1]) - float(sg)) * keep);
            dp[o + 2] = clamp_u8_f(float(sr) + (float(dp[o + 2]) - float(sr)) * keep);
            dp[o + 3] = 255;
        }
    }

    static inline void render_xray_span(int mode, const uint8_t* sp, uint8_t* dp, int x0, int x1) {
        if (x0 >= x1 || mode <= 0) return;
        int x = x0;
        if (mode == 1) {
            // Mode 1: 4x Signed Relighting Map centered at neutral mid-gray (128)
#if defined(__ARM_NEON) || defined(__aarch64__)
            const uint8x8_t v_alpha = vdup_n_u8(255);
            const int16x8_t v_128 = vdupq_n_s16(128);
            for (; x + 8 <= x1; x += 8) {
                const uint8x8x4_t s = vld4_u8(sp + x * 4);
                uint8x8x4_t d = vld4_u8(dp + x * 4);
                for (int c = 0; c < 3; ++c) {
                    const int16x8_t diff = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(d.val[c])),
                                                     vreinterpretq_s16_u16(vmovl_u8(s.val[c])));
                    d.val[c] = vqmovun_s16(vaddq_s16(v_128, vshlq_n_s16(diff, 2)));
                }
                d.val[3] = v_alpha;
                vst4_u8(dp + x * 4, d);
            }
#endif
            for (; x < x1; ++x) {
                const int o = x * 4;
                dp[o + 0] = clamp_u8_i(128 + (int(dp[o + 0]) - int(sp[o + 0])) * 4);
                dp[o + 1] = clamp_u8_i(128 + (int(dp[o + 1]) - int(sp[o + 1])) * 4);
                dp[o + 2] = clamp_u8_i(128 + (int(dp[o + 2]) - int(sp[o + 2])) * 4);
                dp[o + 3] = 255;
            }
            return;
        }
        // Mode 2: Contact-AO (Cyan/Blue) vs Bounce-Light (Amber/Gold) Heatmap over 22% luma game silhouette
#if defined(__ARM_NEON) || defined(__aarch64__)
        const uint8x8_t v_alpha = vdup_n_u8(255);
        const float16x8_t v_zero = vdupq_n_f16((__fp16)0.0f);
        const float16x8_t v_one = vdupq_n_f16((__fp16)1.0f);
        const float16x8_t v_255 = vdupq_n_f16((__fp16)255.0f);
        const float16x8_t v_022 = vdupq_n_f16((__fp16)0.22f);
        const float16x8_t v_0114 = vdupq_n_f16((__fp16)0.114f);
        const float16x8_t v_0587 = vdupq_n_f16((__fp16)0.587f);
        const float16x8_t v_0299 = vdupq_n_f16((__fp16)0.299f);
        const float16x8_t v_025 = vdupq_n_f16((__fp16)0.25f);
        const float16x8_t v_050 = vdupq_n_f16((__fp16)0.50f);
        const float16x8_t v_inv16 = vdupq_n_f16((__fp16)(1.0f / 16.0f));
        const float16x8_t v_ao_g = vdupq_n_f16((__fp16)190.0f);
        const float16x8_t v_ao_r = vdupq_n_f16((__fp16)25.0f);
        const float16x8_t v_bn_b = vdupq_n_f16((__fp16)30.0f);
        const float16x8_t v_bn_g = vdupq_n_f16((__fp16)175.0f);
        for (; x + 8 <= x1; x += 8) {
            const uint8x8x4_t s = vld4_u8(sp + x * 4);
            uint8x8x4_t d = vld4_u8(dp + x * 4);
            const float16x8_t sb = vcvtq_f16_u16(vmovl_u8(s.val[0]));
            const float16x8_t sg = vcvtq_f16_u16(vmovl_u8(s.val[1]));
            const float16x8_t sr = vcvtq_f16_u16(vmovl_u8(s.val[2]));
            const float16x8_t db = vcvtq_f16_u16(vmovl_u8(d.val[0]));
            const float16x8_t dg = vcvtq_f16_u16(vmovl_u8(d.val[1]));
            const float16x8_t dr = vcvtq_f16_u16(vmovl_u8(d.val[2]));

            const float16x8_t base = vmulq_f16(v_022, vfmaq_f16(vfmaq_f16(vmulq_f16(sb, v_0114), sg, v_0587), sr, v_0299));
            const float16x8_t dl = vfmaq_f16(vfmaq_f16(vmulq_f16(vsubq_f16(db, sb), v_025),
                                                       vsubq_f16(dg, sg), v_050),
                                             vsubq_f16(dr, sr), v_025);
            const float16x8_t ao = vminq_f16(vmaxq_f16(vmulq_f16(vnegq_f16(dl), v_inv16), v_zero), v_one);
            const float16x8_t bn = vminq_f16(vmaxq_f16(vmulq_f16(dl, v_inv16), v_zero), v_one);

            const float16x8_t ob = vfmaq_f16(vfmaq_f16(base, ao, v_255), bn, v_bn_b);
            const float16x8_t og = vfmaq_f16(vfmaq_f16(base, ao, v_ao_g), bn, v_bn_g);
            const float16x8_t or_ = vfmaq_f16(vfmaq_f16(base, ao, v_ao_r), bn, v_255);
            d.val[0] = vqmovn_u16(vcvtq_u16_f16(vminq_f16(vmaxq_f16(vrndnq_f16(ob), v_zero), v_255)));
            d.val[1] = vqmovn_u16(vcvtq_u16_f16(vminq_f16(vmaxq_f16(vrndnq_f16(og), v_zero), v_255)));
            d.val[2] = vqmovn_u16(vcvtq_u16_f16(vminq_f16(vmaxq_f16(vrndnq_f16(or_), v_zero), v_255)));
            d.val[3] = v_alpha;
            vst4_u8(dp + x * 4, d);
        }
#endif
        for (; x < x1; ++x) {
            const int o = x * 4;
            const float sb = float(sp[o + 0]), sg = float(sp[o + 1]), sr = float(sp[o + 2]);
            const float db = float(dp[o + 0]), dg = float(dp[o + 1]), dr = float(dp[o + 2]);
            const float base = 0.22f * (0.114f * sb + 0.587f * sg + 0.299f * sr);
            const float dl = 0.25f * (db - sb) + 0.50f * (dg - sg) + 0.25f * (dr - sr);
            const float ao = std::clamp((-dl) * (1.0f / 16.0f), 0.0f, 1.0f);
            const float bn = std::clamp(dl * (1.0f / 16.0f), 0.0f, 1.0f);
            dp[o + 0] = clamp_u8_f(base + ao * 255.0f + bn * 30.0f);
            dp[o + 1] = clamp_u8_f(base + ao * 190.0f + bn * 175.0f);
            dp[o + 2] = clamp_u8_f(base + ao * 25.0f  + bn * 255.0f);
            dp[o + 3] = 255;
        }
    }

    // Called per row y while sp and dp are hot in L1 cache.
    void apply_row_neon(int y, int w, const uint8_t* sp, uint8_t* dp, int eff_split_x) const {
        if (hud_guard) {
            apply_hud_guard_row(w, sp, dp);
        }
        if (split_mode == 5) {
            const int dy=y-cursor_y;
            const auto mask=SpeedHex::row(cursor_x,dy,loupe_half);
            const int left=std::clamp(mask.left,0,w);
            const int end=std::clamp(mask.right+1,0,w);
            if (xray_mode==0) {
                if (left>=end) copy_raw_opaque_span(sp,dp,0,w);
                else {
                    copy_raw_opaque_span(sp,dp,0,left);
                    copy_raw_opaque_span(sp,dp,end,w);
                }
            } else if (left<end) {
                // Match the full-row heatmap's FP16 groups and its FP32 tail.
                // Restore the up to seven extra pixels at either end of the span.
                const int a=left&~7, b=std::max(end,std::min(w,(end+7)&~7));
                uint8_t before[32],after[32];
                std::memcpy(before,dp+4*a,(left-a)*4);
                std::memcpy(after,dp+4*end,(b-end)*4);
                render_xray_span(xray_mode,sp,dp,a,b);
                std::memcpy(dp+4*a,before,(left-a)*4);
                std::memcpy(dp+4*end,after,(b-end)*4);
            }
            // Two concentric one-pixel contours. Clipping at the viewport
            // must never introduce a vertical edge through the aperture.
            auto* pixels=reinterpret_cast<uint32_t*>(dp);
            auto contour=[&](int r,uint32_t color) {
                const auto edge=SpeedHex::row(cursor_x,dy,r);
                if (edge.right<edge.left) return;
                if (std::abs(dy)==SpeedHex::height(r)) {
                    std::fill(pixels+std::clamp(edge.left,0,w),pixels+std::clamp(edge.right+1,0,w),color);
                } else {
                    if (edge.left>=0 && edge.left<w) pixels[edge.left]=color;
                    if (edge.right>=0 && edge.right<w) pixels[edge.right]=color;
                }
            };
            contour(loupe_half+2,0xFF52DAFFu);
            contour(loupe_half,0xFF141820u);
            return;
        }

        const bool has_split = (eff_split_x > 0 && eff_split_x < w);
        if (xray_mode > 0) {
            render_xray_span(xray_mode, sp, dp, has_split ? eff_split_x : 0, w);
        }
        if (has_split) {
            copy_raw_opaque_span(sp, dp, 0, eff_split_x);
            uint32_t* d32 = reinterpret_cast<uint32_t*>(dp);
            if (eff_split_x - 1 >= 0) d32[eff_split_x - 1] = 0xFF141820u;
            d32[eff_split_x] = 0xFF52DAFFu;
        }
    }

    // ========================================================================
    // 16-bit scRGB FP16 (RGBA16F) Post-Compose Visual Effects
    // ========================================================================

    static inline void write_rgba16f_pixel(uint8_t* dp, int x, float r, float g, float b) {
        __fp16* p = reinterpret_cast<__fp16*>(dp) + size_t(x) * 4;
        p[0] = (__fp16)r;
        p[1] = (__fp16)g;
        p[2] = (__fp16)b;
        p[3] = (__fp16)1.0f;
    }

    static inline void copy_raw_opaque_span_rgba16f(const uint8_t* sp, uint8_t* dp, int x0, int x1) {
        if (x0 >= x1) return;
        const uint64_t* s64 = reinterpret_cast<const uint64_t*>(sp);
        uint64_t* d64 = reinterpret_cast<uint64_t*>(dp);
        constexpr uint64_t kRgbMask   = 0x0000FFFFFFFFFFFFull;
        constexpr uint64_t kAlphaOne  = 0x3C00000000000000ull; // __fp16(1.0f) == 0x3C00 in channel 3
        int x = x0;
#if defined(__ARM_NEON) || defined(__aarch64__)
        const uint64x2_t v_mask = vdupq_n_u64(kRgbMask);
        const uint64x2_t v_aone = vdupq_n_u64(kAlphaOne);
        for (; x + 2 <= x1; x += 2) {
            vst1q_u64(d64 + x, vorrq_u64(vandq_u64(vld1q_u64(s64 + x), v_mask), v_aone));
        }
#endif
        for (; x < x1; ++x) d64[x] = (s64[x] & kRgbMask) | kAlphaOne;
    }

    static inline void apply_hud_guard_row_rgba16f(int w, const uint8_t* sp, uint8_t* dp, float sdr_white_scale) {
        const float inv_w = 1.0f / std::max(0.5f, sdr_white_scale);
        const __fp16* sf = reinterpret_cast<const __fp16*>(sp);
        __fp16* df = reinterpret_cast<__fp16*>(dp);
        int x = 0;
#if defined(__aarch64__)
        const float16x8_t v_zero  = vdupq_n_f16((__fp16)0.0f);
        const float16x8_t v_one   = vdupq_n_f16((__fp16)1.0f);
        const float16x8_t v_inv_w = vdupq_n_f16((__fp16)inv_w);
        const float16x8_t v_060   = vdupq_n_f16((__fp16)0.60f);
        const float16x8_t v_inv35 = vdupq_n_f16((__fp16)(1.0f / 0.35f));
        const float16x8_t v_025   = vdupq_n_f16((__fp16)0.25f);
        const float16x8_t v_inv20 = vdupq_n_f16((__fp16)(1.0f / 0.20f));
        const float16x8_t v_085   = vdupq_n_f16((__fp16)0.85f);
        const float16x8_t v_inv15 = vdupq_n_f16((__fp16)(1.0f / 0.15f));
        const float16x8_t v_088   = vdupq_n_f16((__fp16)0.88f);
        for (; x + 8 <= w; x += 8) {
            const float16x8x4_t s = vld4q_f16(sf + x * 4);
            const float16x8_t mx = vmulq_f16(vmaxq_f16(vmaxq_f16(s.val[0], s.val[1]), s.val[2]), v_inv_w);
            // Fast skip: if all 8 pixels are below 0.60x SDR paper white, leave 3D pixels bit-exact untouched.
            if (float(vmaxvq_f16(mx)) <= 0.60f) continue;
            const float16x8_t mn = vmaxq_f16(vmulq_f16(vminq_f16(vminq_f16(s.val[0], s.val[1]), s.val[2]), v_inv_w), v_zero);
            const float16x8_t sat = vmaxq_f16(vsubq_f16(mx, mn), v_zero);
            const float16x8_t wb = vminq_f16(vmaxq_f16(vmulq_f16(vsubq_f16(mx, v_060), v_inv35), v_zero), v_one);
            const float16x8_t wn = vminq_f16(vmaxq_f16(vmulq_f16(vsubq_f16(v_025, sat), v_inv20), v_zero), v_one);
            const float16x8_t wp = vminq_f16(vmaxq_f16(vmulq_f16(vsubq_f16(mx, v_085), v_inv15), v_zero), v_one);
            const float16x8_t prot = vmaxq_f16(vmulq_f16(wb, wn), wp);
            const float16x8_t keep = vfmsq_f16(v_one, prot, v_088);
            float16x8x4_t d = vld4q_f16(df + x * 4);
            d.val[0] = vfmaq_f16(s.val[0], vsubq_f16(d.val[0], s.val[0]), keep);
            d.val[1] = vfmaq_f16(s.val[1], vsubq_f16(d.val[1], s.val[1]), keep);
            d.val[2] = vfmaq_f16(s.val[2], vsubq_f16(d.val[2], s.val[2]), keep);
            d.val[3] = v_one;
            vst4q_f16(df + x * 4, d);
        }
#endif
        for (; x < w; ++x) {
            const int o = x * 4;
            const float sr = float(sf[o + 0]), sg = float(sf[o + 1]), sb = float(sf[o + 2]);
            const float mx = std::max({sr, sg, sb}) * inv_w;
            if (mx <= 0.60f) continue;
            const float mn = std::max(0.0f, std::min({sr, sg, sb}) * inv_w);
            const float sat = std::max(0.0f, mx - mn);
            const float wb = std::clamp((mx - 0.60f) / 0.35f, 0.0f, 1.0f);
            const float wn = std::clamp((0.25f - sat) / 0.20f, 0.0f, 1.0f);
            const float wp = std::clamp((mx - 0.85f) / 0.15f, 0.0f, 1.0f);
            const float prot = std::max(wb * wn, wp);
            const float keep = 1.0f - 0.88f * prot;
            df[o + 0] = (__fp16)(sr + (float(df[o + 0]) - sr) * keep);
            df[o + 1] = (__fp16)(sg + (float(df[o + 1]) - sg) * keep);
            df[o + 2] = (__fp16)(sb + (float(df[o + 2]) - sb) * keep);
            df[o + 3] = (__fp16)1.0f;
        }
    }

    static inline void render_xray_span_rgba16f(int mode, const uint8_t* sp, uint8_t* dp,
                                                int x0, int x1, float sdr_white_scale) {
        if (x0 >= x1 || mode <= 0) return;
        const float ws = std::max(0.5f, sdr_white_scale);
        const float iws = 1.0f / ws;
        const __fp16* sf = reinterpret_cast<const __fp16*>(sp);
        __fp16* df = reinterpret_cast<__fp16*>(dp);
        int x = x0;
        if (mode == 1) {
#if defined(__aarch64__)
            const float16x8_t v_zero = vdupq_n_f16((__fp16)0.0f);
            const float16x8_t v_one  = vdupq_n_f16((__fp16)1.0f);
            const float16x8_t v_mid  = vdupq_n_f16((__fp16)0.214f);
            const float16x8_t v_4    = vdupq_n_f16((__fp16)4.0f);
            const float16x8_t v_ws   = vdupq_n_f16((__fp16)ws);
            const float16x8_t v_iws  = vdupq_n_f16((__fp16)iws);
            const float16x8_t v_cap  = vdupq_n_f16((__fp16)1.5f);
            for (; x + 8 <= x1; x += 8) {
                const float16x8x4_t s = vld4q_f16(sf + x * 4);
                float16x8x4_t d = vld4q_f16(df + x * 4);
                for (int c = 0; c < 3; ++c) {
                    const float16x8_t diff = vmulq_f16(vsubq_f16(d.val[c], s.val[c]), v_iws);
                    const float16x8_t v = vminq_f16(vmaxq_f16(vfmaq_f16(v_mid, diff, v_4), v_zero), v_cap);
                    d.val[c] = vmulq_f16(v, v_ws);
                }
                d.val[3] = v_one;
                vst4q_f16(df + x * 4, d);
            }
#endif
            for (; x < x1; ++x) {
                const int o = x * 4;
                for (int c = 0; c < 3; ++c) {
                    const float diff = (float(df[o + c]) - float(sf[o + c])) * iws;
                    df[o + c] = (__fp16)(std::clamp(0.214f + diff * 4.0f, 0.0f, 1.5f) * ws);
                }
                df[o + 3] = (__fp16)1.0f;
            }
            return;
        }
#if defined(__aarch64__)
        const float16x8_t v_zero = vdupq_n_f16((__fp16)0.0f);
        const float16x8_t v_one  = vdupq_n_f16((__fp16)1.0f);
        const float16x8_t v_ws   = vdupq_n_f16((__fp16)ws);
        const float16x8_t v_iws  = vdupq_n_f16((__fp16)iws);
        const float16x8_t v_008  = vdupq_n_f16((__fp16)0.08f);
        const float16x8_t v_040  = vdupq_n_f16((__fp16)0.40f);
        const float16x8_t v_lr   = vdupq_n_f16((__fp16)0.2126f);
        const float16x8_t v_lg   = vdupq_n_f16((__fp16)0.7152f);
        const float16x8_t v_lb   = vdupq_n_f16((__fp16)0.0722f);
        const float16x8_t v_025  = vdupq_n_f16((__fp16)0.25f);
        const float16x8_t v_050  = vdupq_n_f16((__fp16)0.50f);
        const float16x8_t v_8    = vdupq_n_f16((__fp16)8.0f);
        const float16x8_t v_aor  = vdupq_n_f16((__fp16)0.03f);
        const float16x8_t v_aog  = vdupq_n_f16((__fp16)0.55f);
        const float16x8_t v_bng  = vdupq_n_f16((__fp16)0.45f);
        const float16x8_t v_bnb  = vdupq_n_f16((__fp16)0.04f);
        for (; x + 8 <= x1; x += 8) {
            const float16x8x4_t s = vld4q_f16(sf + x * 4);
            float16x8x4_t d = vld4q_f16(df + x * 4);
            const float16x8_t lum = vmulq_f16(vfmaq_f16(vfmaq_f16(vmulq_f16(s.val[0], v_lr), s.val[1], v_lg), s.val[2], v_lb), v_iws);
            const float16x8_t base = vminq_f16(vmaxq_f16(vmulq_f16(lum, v_008), v_zero), v_040);
            const float16x8_t dl = vmulq_f16(
                vfmaq_f16(vfmaq_f16(vmulq_f16(vsubq_f16(d.val[0], s.val[0]), v_025),
                                    vsubq_f16(d.val[1], s.val[1]), v_050),
                          vsubq_f16(d.val[2], s.val[2]), v_025),
                v_iws);
            const float16x8_t ao = vminq_f16(vmaxq_f16(vmulq_f16(vnegq_f16(dl), v_8), v_zero), v_one);
            const float16x8_t bn = vminq_f16(vmaxq_f16(vmulq_f16(dl, v_8), v_zero), v_one);
            d.val[0] = vmulq_f16(vfmaq_f16(vfmaq_f16(base, ao, v_aor), bn, v_one), v_ws);
            d.val[1] = vmulq_f16(vfmaq_f16(vfmaq_f16(base, ao, v_aog), bn, v_bng), v_ws);
            d.val[2] = vmulq_f16(vfmaq_f16(vfmaq_f16(base, ao, v_one), bn, v_bnb), v_ws);
            d.val[3] = v_one;
            vst4q_f16(df + x * 4, d);
        }
#endif
        for (; x < x1; ++x) {
            const int o = x * 4;
            const float sr = float(sf[o + 0]), sg = float(sf[o + 1]), sb = float(sf[o + 2]);
            const float dr = float(df[o + 0]), dg = float(df[o + 1]), db = float(df[o + 2]);
            const float base = std::clamp(0.08f * (0.2126f * sr + 0.7152f * sg + 0.0722f * sb) * iws, 0.0f, 0.40f);
            const float dl = (0.25f * (dr - sr) + 0.50f * (dg - sg) + 0.25f * (db - sb)) * iws;
            const float ao = std::clamp((-dl) * 8.0f, 0.0f, 1.0f);
            const float bn = std::clamp(dl * 8.0f, 0.0f, 1.0f);
            df[o + 0] = (__fp16)((base + ao * 0.03f + bn * 1.00f) * ws);
            df[o + 1] = (__fp16)((base + ao * 0.55f + bn * 0.45f) * ws);
            df[o + 2] = (__fp16)((base + ao * 1.00f + bn * 0.04f) * ws);
            df[o + 3] = (__fp16)1.0f;
        }
    }

    void apply_row_rgba16f(int y, int w, const uint8_t* sp, uint8_t* dp,
                           int eff_split_x, float sdr_white_scale) const {
        const float ws = std::max(0.5f, sdr_white_scale);
        if (hud_guard) {
            apply_hud_guard_row_rgba16f(w, sp, dp, ws);
        }
        const float cyan_r = 0.085f * ws, cyan_g = 0.700f * ws, cyan_b = 1.000f * ws;
        const float dark_r = 0.007f * ws, dark_g = 0.009f * ws, dark_b = 0.015f * ws;
        if (split_mode == 5) {
            const int dy = y - cursor_y;
            const auto mask = SpeedHex::row(cursor_x, dy, loupe_half);
            const int left = std::clamp(mask.left, 0, w);
            const int end  = std::clamp(mask.right + 1, 0, w);
            if (xray_mode == 0) {
                if (left >= end) copy_raw_opaque_span_rgba16f(sp, dp, 0, w);
                else {
                    copy_raw_opaque_span_rgba16f(sp, dp, 0, left);
                    copy_raw_opaque_span_rgba16f(sp, dp, end, w);
                }
            } else if (left < end) {
                render_xray_span_rgba16f(xray_mode, sp, dp, left, end, ws);
            }
            auto contour = [&](int r, float cr, float cg, float cb) {
                const auto edge = SpeedHex::row(cursor_x, dy, r);
                if (edge.right < edge.left) return;
                if (std::abs(dy) == SpeedHex::height(r)) {
                    const int x0 = std::clamp(edge.left, 0, w);
                    const int x1 = std::clamp(edge.right + 1, 0, w);
                    for (int px = x0; px < x1; ++px) write_rgba16f_pixel(dp, px, cr, cg, cb);
                } else {
                    if (edge.left  >= 0 && edge.left  < w) write_rgba16f_pixel(dp, edge.left,  cr, cg, cb);
                    if (edge.right >= 0 && edge.right < w) write_rgba16f_pixel(dp, edge.right, cr, cg, cb);
                }
            };
            contour(loupe_half + 2, cyan_r, cyan_g, cyan_b);
            contour(loupe_half,     dark_r, dark_g, dark_b);
            return;
        }
        const bool has_split = (eff_split_x > 0 && eff_split_x < w);
        if (xray_mode > 0) {
            render_xray_span_rgba16f(xray_mode, sp, dp, has_split ? eff_split_x : 0, w, ws);
        }
        if (has_split) {
            copy_raw_opaque_span_rgba16f(sp, dp, 0, eff_split_x);
            if (eff_split_x - 1 >= 0) write_rgba16f_pixel(dp, eff_split_x - 1, dark_r, dark_g, dark_b);
            write_rgba16f_pixel(dp, eff_split_x, cyan_r, cyan_g, cyan_b);
        }
    }
};

}  // namespace overlay_extras
