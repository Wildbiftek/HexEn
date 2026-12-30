#pragma once

// Standalone platform-neutral frame-to-frame short-step optical flow and chain tracker.
// Zero Windows or D3D types so Android, Linux, and Windows Vulkan/CPU callers can share it.
//
// Whole-number-only 3-level 8x8 block SAD specification so the Vulkan VK_QCOM_image_processing
// (textureBlockMatchSADQCOM) GPU path matches the CPU reference bit-for-bit:
//   - L0: 8-bit BT.601 luma from proxy RGB: r8,g8,b8 = round(clamp(rgb,0,1)*255),
//         Y = (77*r8 + 150*g8 + 29*b8 + 128) >> 8
//   - L1 (half): exact 2x2 average (a + b + c + d + 2) >> 2 of unpadded L0
//   - L2 (quarter): exact 2x2 average (a + b + c + d + 2) >> 2 of unpadded L1
//   - Edge pixels repeated for 40 cells of padding at L0 (24 at L1, 16 at L2), matching GPU CLAMP_TO_EDGE.
//   - Cost = SAD(8x8) + 2*(|dx|+|dy|) at L2 & L1, + 1*(|dx|+|dy|) at L0 (in that level's pixels).
//   - Fixed candidate order, strict '<' (first wins ties). Reject if best_cost >= 1024.
//   - Brightness compensation: if |mean_cur - mean_prev| > 2 levels, match against exact integer
//     brightness-corrected previous luma pyramid.
//   - Displacement convention (matches LocalMotion::build_multilayer):
//       cur(x, y) matches prev(x - dx, y - dy)  (positive dx = object moved right from prev -> cur).

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace hexen::flow_steps {

enum class Mode : int {
    Off = 0,
    Record = 1,  // compute & log only, zero visual change
    Cpu = 2,     // CPU short steps + chain fed into LocalMotion
    Gpu = 3,     // Vulkan QCOM block-match short steps (CPU fallback if unsupported)
};

inline const char* mode_name(Mode m) {
    switch (m) {
        case Mode::Record: return "record";
        case Mode::Cpu:    return "cpu";
        case Mode::Gpu:    return "gpu";
        default:           return "off";
    }
}

inline bool parse_mode(const std::string& s, Mode& out) {
    if (s == "off" || s == "0" || s == "false") { out = Mode::Off; return true; }
    if (s == "record") { out = Mode::Record; return true; }
    if (s == "cpu") { out = Mode::Cpu; return true; }
    if (s == "gpu") { out = Mode::Gpu; return true; }
    return false;
}

// One packed 32-bit value per 8x8 tile (80x45x4 = 14,400 B at 640x360):
//   bits  0..7  : int8_t dx  (full-res cells, [-40..+40])
//   bits  8..15 : int8_t dy  (full-res cells, [-40..+40])
//   bit   16    : accepted   (1 if cost < 1024, 0 if rejected)
//   bits 17..31 : cost       (clamped to [0..32767])
inline uint32_t pack_tile(int dx, int dy, bool accepted, uint32_t cost) {
    const uint32_t ux = uint32_t(uint8_t(int8_t(std::clamp(dx, -127, 127))));
    const uint32_t uy = uint32_t(uint8_t(int8_t(std::clamp(dy, -127, 127))));
    const uint32_t ua = accepted ? 1u : 0u;
    const uint32_t uc = std::min(cost, 32767u);
    return ux | (uy << 8u) | (ua << 16u) | (uc << 17u);
}

struct UnpackedTile {
    int8_t dx = 0;
    int8_t dy = 0;
    bool accepted = false;
    uint16_t cost = 32767u;
};

inline UnpackedTile unpack_tile(uint32_t packed) {
    UnpackedTile t{};
    t.dx = int8_t(uint8_t(packed & 0xFFu));
    t.dy = int8_t(uint8_t((packed >> 8u) & 0xFFu));
    t.accepted = ((packed >> 16u) & 1u) != 0u;
    t.cost = uint16_t((packed >> 17u) & 0x7FFFu);
    return t;
}

struct BrightnessAdjust {
    bool active = false;
    bool ratio_mode = false;
    uint32_t scale_q8 = 256u;
    int32_t delta = 0;

    static BrightnessAdjust compute(uint32_t mean_prev, uint32_t mean_cur) {
        BrightnessAdjust a{};
        const int32_t diff = int32_t(mean_cur) - int32_t(mean_prev);
        if (diff >= -2 && diff <= 2) return a;
        a.active = true;
        a.delta = diff;
        if (mean_prev >= 8u && mean_cur >= 8u) {
            a.ratio_mode = true;
            const uint32_t q8 = (mean_cur * 256u + (mean_prev >> 1u)) / mean_prev;
            a.scale_q8 = std::clamp(q8, 128u, 512u);
        }
        return a;
    }

    inline uint8_t apply(uint8_t p) const {
        if (!active) return p;
        if (ratio_mode) {
            const uint32_t v = (uint32_t(p) * scale_q8 + 128u) >> 8u;
            return uint8_t(v > 255u ? 255u : v);
        }
        const int32_t v = int32_t(p) + delta;
        return uint8_t(v < 0 ? 0 : (v > 255 ? 255 : v));
    }
};

// 3-level padded 8-bit brightness pyramid (L0=full, L1=half, L2=quarter).
struct LumaPyramid {
    static constexpr int kPad0 = 40;
    static constexpr int kPad1 = 24;
    static constexpr int kPad2 = 16;

    int w[3] = {0, 0, 0};
    int h[3] = {0, 0, 0};
    int stride[3] = {0, 0, 0};
    int pad[3] = {kPad0, kPad1, kPad2};
    uint32_t mean_luma = 0;
    std::vector<uint8_t> buf[3];

    inline const uint8_t* ptr(int lev, int x, int y) const {
        return buf[lev].data() + size_t(y + pad[lev]) * size_t(stride[lev]) + size_t(x + pad[lev]);
    }

    static void fill_padding(std::vector<uint8_t>& img, int w, int h, int p) {
        const int st = w + 2 * p;
        for (int y = 0; y < h; ++y) {
            uint8_t* row = img.data() + size_t(y + p) * size_t(st);
            std::memset(row, row[p], size_t(p));
            std::memset(row + p + w, row[p + w - 1], size_t(p));
        }
        const uint8_t* top_src = img.data() + size_t(p) * size_t(st);
        for (int y = 0; y < p; ++y) {
            std::memcpy(img.data() + size_t(y) * size_t(st), top_src, size_t(st));
        }
        const uint8_t* bot_src = img.data() + size_t(p + h - 1) * size_t(st);
        for (int y = 0; y < p; ++y) {
            std::memcpy(img.data() + size_t(p + h + y) * size_t(st), bot_src, size_t(st));
        }
    }

    static void build_half_from_prev(const uint8_t* src_buf, int sw, int sh, int sp, int sstride,
                                     std::vector<uint8_t>& dst_buf, int dw, int dh, int dp, int dstride) {
        dst_buf.resize(size_t(dh + 2 * dp) * size_t(dstride));
        for (int y = 0; y < dh; ++y) {
            const int sy0 = y * 2;
            const int sy1 = std::min(sh - 1, sy0 + 1);
            const uint8_t* r0 = src_buf + size_t(sy0 + sp) * size_t(sstride) + size_t(sp);
            const uint8_t* r1 = src_buf + size_t(sy1 + sp) * size_t(sstride) + size_t(sp);
            uint8_t* dr = dst_buf.data() + size_t(y + dp) * size_t(dstride) + size_t(dp);
            int x = 0;
#if defined(__aarch64__)
            for (; x + 8 <= dw && (x * 2 + 15) < sw; x += 8) {
                const uint8x16_t a = vld1q_u8(r0 + x * 2);
                const uint8x16_t b = vld1q_u8(r1 + x * 2);
                // Exact (r0[2x] + r0[2x+1] + r1[2x] + r1[2x+1] + 2) >> 2
                const uint16x8_t sum = vaddq_u16(vpaddlq_u8(a), vpaddlq_u8(b));
                vst1_u8(dr + x, vrshrn_n_u16(sum, 2));
            }
#endif
            for (; x < dw; ++x) {
                const int sx0 = x * 2;
                const int sx1 = std::min(sw - 1, sx0 + 1);
                dr[x] = uint8_t((uint32_t(r0[sx0]) + uint32_t(r0[sx1]) +
                                 uint32_t(r1[sx0]) + uint32_t(r1[sx1]) + 2u) >> 2u);
            }
        }
        fill_padding(dst_buf, dw, dh, dp);
    }

    // Build all 3 levels from interleaved FP32 RGB proxy in [0, 1].
    void build_from_rgb32f(const float* rgb, int width, int height) {
        w[0] = width; h[0] = height; stride[0] = width + 2 * kPad0;
        w[1] = std::max(8, (width + 1) / 2); h[1] = std::max(8, (height + 1) / 2); stride[1] = w[1] + 2 * kPad1;
        w[2] = std::max(8, (w[1] + 1) / 2); h[2] = std::max(8, (h[1] + 1) / 2); stride[2] = w[2] + 2 * kPad2;

        buf[0].resize(size_t(height + 2 * kPad0) * size_t(stride[0]));
        uint64_t luma_sum = 0;

#if defined(__aarch64__)
        const float32x4_t v_zero = vdupq_n_f32(0.0f);
        const float32x4_t v_one = vdupq_n_f32(1.0f);
        const float32x4_t v_255 = vdupq_n_f32(255.0f);
        const float32x4_t v_half = vdupq_n_f32(0.5f);
        const uint8x8_t w_r = vdup_n_u8(77);
        const uint8x8_t w_g = vdup_n_u8(150);
        const uint8x8_t w_b = vdup_n_u8(29);
#endif
        for (int y = 0; y < height; ++y) {
            const float* src = rgb + size_t(y) * size_t(width) * 3u;
            uint8_t* dst = buf[0].data() + size_t(y + kPad0) * size_t(stride[0]) + size_t(kPad0);
            int x = 0;
#if defined(__aarch64__)
            uint32x4_t row_acc = vdupq_n_u32(0);
            for (; x + 8 <= width; x += 8) {
                const float32x4x3_t p0 = vld3q_f32(src + size_t(x) * 3u);
                const float32x4x3_t p1 = vld3q_f32(src + size_t(x + 4) * 3u);
                auto to_u8 = [&](float32x4_t a, float32x4_t b) -> uint8x8_t {
                    const float32x4_t ca = vfmaq_f32(v_half, vminq_f32(v_one, vmaxq_f32(v_zero, a)), v_255);
                    const float32x4_t cb = vfmaq_f32(v_half, vminq_f32(v_one, vmaxq_f32(v_zero, b)), v_255);
                    const uint16x8_t u16 = vcombine_u16(vqmovn_u32(vcvtq_u32_f32(ca)), vqmovn_u32(vcvtq_u32_f32(cb)));
                    return vqmovn_u16(u16);
                };
                const uint8x8_t r8 = to_u8(p0.val[0], p1.val[0]);
                const uint8x8_t g8 = to_u8(p0.val[1], p1.val[1]);
                const uint8x8_t b8 = to_u8(p0.val[2], p1.val[2]);
                uint16x8_t y16 = vmull_u8(r8, w_r);
                y16 = vmlal_u8(y16, g8, w_g);
                y16 = vmlal_u8(y16, b8, w_b);
                const uint8x8_t y8 = vrshrn_n_u16(y16, 8);
                vst1_u8(dst + x, y8);
                row_acc = vpadalq_u16(row_acc, vmovl_u8(y8));
            }
            luma_sum += vaddvq_u32(row_acc);
#endif
            for (; x < width; ++x) {
                const float rf = std::clamp(src[x * 3 + 0], 0.0f, 1.0f);
                const float gf = std::clamp(src[x * 3 + 1], 0.0f, 1.0f);
                const float bf = std::clamp(src[x * 3 + 2], 0.0f, 1.0f);
                const uint32_t r8 = std::min(255u, uint32_t(rf * 255.0f + 0.5f));
                const uint32_t g8 = std::min(255u, uint32_t(gf * 255.0f + 0.5f));
                const uint32_t b8 = std::min(255u, uint32_t(bf * 255.0f + 0.5f));
                const uint8_t y8 = uint8_t((77u * r8 + 150u * g8 + 29u * b8 + 128u) >> 8u);
                dst[x] = y8;
                luma_sum += y8;
            }
        }
        mean_luma = uint32_t(luma_sum / std::max<uint64_t>(1u, uint64_t(width) * uint64_t(height)));
        fill_padding(buf[0], width, height, kPad0);
        build_half_from_prev(buf[0].data(), w[0], h[0], kPad0, stride[0], buf[1], w[1], h[1], kPad1, stride[1]);
        build_half_from_prev(buf[1].data(), w[1], h[1], kPad1, stride[1], buf[2], w[2], h[2], kPad2, stride[2]);
    }

    // Portable IEEE-754 binary16 -> float32 helper (used on non-ARM64 targets).
    static inline float half_to_float_scalar(uint16_t h) {
        const uint32_t s = uint32_t(h & 0x8000u) << 16u;
        uint32_t e = (h >> 10u) & 0x1Fu;
        uint32_t m = h & 0x03FFu;
        uint32_t f = 0;
        if (e == 0u) {
            if (m != 0u) {
                e = 127u - 14u;
                while ((m & 0x0400u) == 0u) { m <<= 1u; --e; }
                m &= 0x03FFu;
                f = s | (e << 23u) | (m << 13u);
            } else {
                f = s;
            }
        } else if (e == 31u) {
            f = s | 0x7F800000u | (m << 13u);
        } else {
            f = s | ((e + (127u - 15u)) << 23u) | (m << 13u);
        }
        float out = 0.0f;
        std::memcpy(&out, &f, sizeof(out));
        return out;
    }

    // Stage 1: Extract unpadded L0 luma interior + mean_luma directly from mapped RGBA16F.
    // Designed for ultra-fast main-thread extraction (~0.10 ms NEON) before handing off
    // padding, L1/L2 downsample, and block matching to AsyncCpuStepWorker.
    void build_l0_from_rgba16f(const void* data, size_t row_pitch, int width, int height) {
        w[0] = width; h[0] = height; stride[0] = width + 2 * kPad0;
        w[1] = std::max(8, (width + 1) / 2); h[1] = std::max(8, (height + 1) / 2); stride[1] = w[1] + 2 * kPad1;
        w[2] = std::max(8, (w[1] + 1) / 2); h[2] = std::max(8, (h[1] + 1) / 2); stride[2] = w[2] + 2 * kPad2;

        buf[0].resize(size_t(height + 2 * kPad0) * size_t(stride[0]));
        uint64_t luma_sum = 0;

#if defined(__aarch64__)
        const float32x4_t v_zero = vdupq_n_f32(0.0f);
        const float32x4_t v_one = vdupq_n_f32(1.0f);
        const float32x4_t v_255 = vdupq_n_f32(255.0f);
        const float32x4_t v_half = vdupq_n_f32(0.5f);
        const uint8x8_t w_r = vdup_n_u8(77);
        const uint8x8_t w_g = vdup_n_u8(150);
        const uint8x8_t w_b = vdup_n_u8(29);
#endif
        const uint8_t* base = static_cast<const uint8_t*>(data);
        for (int y = 0; y < height; ++y) {
            uint8_t* dst = buf[0].data() + size_t(y + kPad0) * size_t(stride[0]) + size_t(kPad0);
            int x = 0;
#if defined(__aarch64__)
            const __fp16* src = reinterpret_cast<const __fp16*>(base + size_t(y) * row_pitch);
            uint32x4_t row_acc = vdupq_n_u32(0);
            auto to_u8 = [&](float16x8_t ch) -> uint8x8_t {
                const float32x4_t a = vcvt_f32_f16(vget_low_f16(ch));
                const float32x4_t b = vcvt_f32_f16(vget_high_f16(ch));
                const float32x4_t ca = vfmaq_f32(v_half, vminq_f32(v_one, vmaxq_f32(v_zero, a)), v_255);
                const float32x4_t cb = vfmaq_f32(v_half, vminq_f32(v_one, vmaxq_f32(v_zero, b)), v_255);
                const uint16x8_t u16 = vcombine_u16(vqmovn_u32(vcvtq_u32_f32(ca)), vqmovn_u32(vcvtq_u32_f32(cb)));
                return vqmovn_u16(u16);
            };
            for (; x + 8 <= width; x += 8) {
                const float16x8x4_t p = vld4q_f16(src + size_t(x) * 4u);
                const uint8x8_t r8 = to_u8(p.val[0]);
                const uint8x8_t g8 = to_u8(p.val[1]);
                const uint8x8_t b8 = to_u8(p.val[2]);
                uint16x8_t y16 = vmull_u8(r8, w_r);
                y16 = vmlal_u8(y16, g8, w_g);
                y16 = vmlal_u8(y16, b8, w_b);
                const uint8x8_t y8 = vrshrn_n_u16(y16, 8);
                vst1_u8(dst + x, y8);
                row_acc = vpadalq_u16(row_acc, vmovl_u8(y8));
            }
            luma_sum += vaddvq_u32(row_acc);
            for (; x < width; ++x) {
                const float rf = std::clamp(float(src[x * 4 + 0]), 0.0f, 1.0f);
                const float gf = std::clamp(float(src[x * 4 + 1]), 0.0f, 1.0f);
                const float bf = std::clamp(float(src[x * 4 + 2]), 0.0f, 1.0f);
                const uint32_t r8 = std::min(255u, uint32_t(rf * 255.0f + 0.5f));
                const uint32_t g8 = std::min(255u, uint32_t(gf * 255.0f + 0.5f));
                const uint32_t b8 = std::min(255u, uint32_t(bf * 255.0f + 0.5f));
                const uint8_t y8 = uint8_t((77u * r8 + 150u * g8 + 29u * b8 + 128u) >> 8u);
                dst[x] = y8;
                luma_sum += y8;
            }
#else
            const uint16_t* src = reinterpret_cast<const uint16_t*>(base + size_t(y) * row_pitch);
            for (; x < width; ++x) {
                const float rf = std::clamp(half_to_float_scalar(src[x * 4 + 0]), 0.0f, 1.0f);
                const float gf = std::clamp(half_to_float_scalar(src[x * 4 + 1]), 0.0f, 1.0f);
                const float bf = std::clamp(half_to_float_scalar(src[x * 4 + 2]), 0.0f, 1.0f);
                const uint32_t r8 = std::min(255u, uint32_t(rf * 255.0f + 0.5f));
                const uint32_t g8 = std::min(255u, uint32_t(gf * 255.0f + 0.5f));
                const uint32_t b8 = std::min(255u, uint32_t(bf * 255.0f + 0.5f));
                const uint8_t y8 = uint8_t((77u * r8 + 150u * g8 + 29u * b8 + 128u) >> 8u);
                dst[x] = y8;
                luma_sum += y8;
            }
#endif
        }
        mean_luma = uint32_t(luma_sum / std::max<uint64_t>(1u, uint64_t(width) * uint64_t(height)));
    }

    // Stage 2: Fill L0 clamp-to-edge padding and build L1 + L2 pyramid levels (worker-safe).
    void finish_from_l0() {
        fill_padding(buf[0], w[0], h[0], kPad0);
        build_half_from_prev(buf[0].data(), w[0], h[0], kPad0, stride[0], buf[1], w[1], h[1], kPad1, stride[1]);
        build_half_from_prev(buf[1].data(), w[1], h[1], kPad1, stride[1], buf[2], w[2], h[2], kPad2, stride[2]);
    }

    // Build all 3 levels directly from mapped RGBA16F proxy (bit-exact with build_from_rgb32f,
    // avoiding a 2.8 MB FP32 unpack when collecting skipped frames in Vulkan poll()).
    void build_from_rgba16f(const void* data, size_t row_pitch, int width, int height) {
        build_l0_from_rgba16f(data, row_pitch, width, height);
        finish_from_l0();
    }

    // Build brightness-adjusted copy (all 3 levels) from an existing LumaPyramid.
    void build_adjusted_copy(const LumaPyramid& src, const BrightnessAdjust& adj) {
        uint8_t lut[256];
        for (int i = 0; i < 256; ++i) lut[i] = adj.apply(uint8_t(i));
        for (int lev = 0; lev < 3; ++lev) {
            w[lev] = src.w[lev];
            h[lev] = src.h[lev];
            stride[lev] = src.stride[lev];
        }
        buf[0].resize(src.buf[0].size());
        const size_t n0 = src.buf[0].size();
        const uint8_t* sp0 = src.buf[0].data();
        uint8_t* dp0 = buf[0].data();
        for (size_t i = 0; i < n0; ++i) dp0[i] = lut[sp0[i]];
        // Rebuild L1 and L2 from adjusted L0 so 2x2 averages match GPU exactly.
        build_half_from_prev(buf[0].data(), w[0], h[0], kPad0, stride[0], buf[1], w[1], h[1], kPad1, stride[1]);
        build_half_from_prev(buf[1].data(), w[1], h[1], kPad1, stride[1], buf[2], w[2], h[2], kPad2, stride[2]);
        mean_luma = adj.apply(uint8_t(std::min(255u, src.mean_luma)));
    }
};

struct StepResult {
    int width = 0;
    int height = 0;
    int cols = 0;
    int rows = 0;
    uint64_t from_frame = 0;
    uint64_t to_frame = 0;
    double from_ms = 0.0;
    double to_ms = 0.0;
    bool brightness_compensated = false;
    uint32_t accepted_tiles = 0;
    std::vector<uint32_t> tiles;  // packed 32-bit tiles (cols * rows)
};

// Reference integer CPU short-step matcher (single-threaded ARM64 NEON, bit-exact with GPU).
class CpuShortStepMatcher {
public:
    static constexpr uint32_t kRejectCost = 1024u;
    static constexpr int kMaxFullDisp = 40;
    static constexpr int kMaxHalfDisp = 20;
    static constexpr int kMaxQuarterX = 8;
    static constexpr int kMaxQuarterY = 6;

    // Exact 8x8 integer SAD using ARM64 NEON (or scalar fallback).
    static inline uint32_t sad8x8(const uint8_t* c, int cstride, const uint8_t* p, int pstride) {
#if defined(__aarch64__)
        uint16x8_t acc = vabdl_u8(vld1_u8(c), vld1_u8(p));
        acc = vabal_u8(acc, vld1_u8(c + cstride * 1), vld1_u8(p + pstride * 1));
        acc = vabal_u8(acc, vld1_u8(c + cstride * 2), vld1_u8(p + pstride * 2));
        acc = vabal_u8(acc, vld1_u8(c + cstride * 3), vld1_u8(p + pstride * 3));
        acc = vabal_u8(acc, vld1_u8(c + cstride * 4), vld1_u8(p + pstride * 4));
        acc = vabal_u8(acc, vld1_u8(c + cstride * 5), vld1_u8(p + pstride * 5));
        acc = vabal_u8(acc, vld1_u8(c + cstride * 6), vld1_u8(p + pstride * 6));
        acc = vabal_u8(acc, vld1_u8(c + cstride * 7), vld1_u8(p + pstride * 7));
        return uint32_t(vaddlvq_u16(acc));
#else
        uint32_t sum = 0;
        for (int y = 0; y < 8; ++y) {
            const uint8_t* cr = c + y * cstride;
            const uint8_t* pr = p + y * pstride;
            for (int x = 0; x < 8; ++x) {
                const int d = int(cr[x]) - int(pr[x]);
                sum += uint32_t(d < 0 ? -d : d);
            }
        }
        return sum;
#endif
    }

    // Match `cur` against `prev` (with optional previous step result for fast-motion seeding).
    // Writes packed 32-bit tiles into `out`.
    void compute(const LumaPyramid& prev_raw, const LumaPyramid& cur,
                 const StepResult* last_step, StepResult& out) {
        const int w0 = cur.w[0], h0 = cur.h[0];
        const int c0 = (w0 + 7) / 8, r0 = (h0 + 7) / 8;
        const int c1 = (cur.w[1] + 7) / 8, r1 = (cur.h[1] + 7) / 8;
        const int c2 = (cur.w[2] + 7) / 8, r2 = (cur.h[2] + 7) / 8;

        const BrightnessAdjust adj = BrightnessAdjust::compute(prev_raw.mean_luma, cur.mean_luma);
        const LumaPyramid* prev_ptr = &prev_raw;
        if (adj.active) {
            adj_prev_.build_adjusted_copy(prev_raw, adj);
            prev_ptr = &adj_prev_;
        }
        const LumaPyramid& prev = *prev_ptr;
        out.width = w0;
        out.height = h0;
        out.cols = c0;
        out.rows = r0;
        out.brightness_compensated = adj.active;
        out.accepted_tiles = 0;
        out.tiles.assign(size_t(c0) * size_t(r0), pack_tile(0, 0, false, 32767u));

        const bool have_last = (last_step != nullptr && last_step->cols == c0 && last_step->rows == r0 &&
                                last_step->tiles.size() == size_t(c0) * size_t(r0));

        // --- Level 2 (Quarter size): search dx in [-8..+8], dy in [-6..+6], penalty = 2*(|dx|+|dy|) ---
        q_dx_.assign(size_t(c2) * size_t(r2), 0);
        q_dy_.assign(size_t(c2) * size_t(r2), 0);
        {
            const int cs = cur.stride[2], ps = prev.stride[2];
            for (int ty = 0; ty < r2; ++ty) {
                const int py = ty * 8;
                for (int tx = 0; tx < c2; ++tx) {
                    const int px = tx * 8;
                    const uint8_t* cblk = cur.ptr(2, px, py);
                    const uint8_t* pbase = prev.ptr(2, px, py);
#if defined(__aarch64__)
                    const uint8x8_t cr0 = vld1_u8(cblk + cs * 0), cr1 = vld1_u8(cblk + cs * 1);
                    const uint8x8_t cr2 = vld1_u8(cblk + cs * 2), cr3 = vld1_u8(cblk + cs * 3);
                    const uint8x8_t cr4 = vld1_u8(cblk + cs * 4), cr5 = vld1_u8(cblk + cs * 5);
                    const uint8x8_t cr6 = vld1_u8(cblk + cs * 6), cr7 = vld1_u8(cblk + cs * 7);
#endif
                    uint32_t best_cost = 0xFFFFFFFFu;
                    int best_dx = 0, best_dy = 0;
                    // Single unsigned candidate index j = 0..220 (17 x 13), matching GPU exactly!
                    for (uint32_t j = 0u; j < 221u; ++j) {
                        const int dx = int(j % 17u) - kMaxQuarterX;
                        const int dy = int(j / 17u) - kMaxQuarterY;
                        const uint8_t* pblk = pbase - dy * ps - dx;
                        uint32_t s;
#if defined(__aarch64__)
                        uint16x8_t acc = vabdl_u8(cr0, vld1_u8(pblk + ps * 0));
                        acc = vabal_u8(acc, cr1, vld1_u8(pblk + ps * 1));
                        acc = vabal_u8(acc, cr2, vld1_u8(pblk + ps * 2));
                        acc = vabal_u8(acc, cr3, vld1_u8(pblk + ps * 3));
                        acc = vabal_u8(acc, cr4, vld1_u8(pblk + ps * 4));
                        acc = vabal_u8(acc, cr5, vld1_u8(pblk + ps * 5));
                        acc = vabal_u8(acc, cr6, vld1_u8(pblk + ps * 6));
                        acc = vabal_u8(acc, cr7, vld1_u8(pblk + ps * 7));
                        s = uint32_t(vaddlvq_u16(acc));
#else
                        s = sad8x8(cblk, cs, pblk, ps);
#endif
                        const uint32_t pen = 2u * uint32_t((dx < 0 ? -dx : dx) + (dy < 0 ? -dy : dy));
                        const uint32_t cost = s + pen;
                        if (cost < best_cost) {
                            best_cost = cost;
                            best_dx = dx;
                            best_dy = dy;
                        }
                    }
                    q_dx_[size_t(ty) * size_t(c2) + size_t(tx)] = int8_t(best_dx);
                    q_dy_[size_t(ty) * size_t(c2) + size_t(tx)] = int8_t(best_dy);
                }
            }
        }

        // --- Level 1 (Half size): +-4 around 0, +-1 around 4 nearest quarter results, ---
        // --- plus +-3 around last step's motion if |last_dx|+|last_dy| > 12 cells.    ---
        h_dx_.assign(size_t(c1) * size_t(r1), 0);
        h_dy_.assign(size_t(c1) * size_t(r1), 0);
        {
            const int cs = cur.stride[1], ps = prev.stride[1];
            for (int ty = 0; ty < r1; ++ty) {
                const int py = ty * 8;
                const int qy0 = std::clamp((ty - 1) >> 1, 0, r2 - 1);
                const int qy1 = std::clamp((ty + 1) >> 1, 0, r2 - 1);
                for (int tx = 0; tx < c1; ++tx) {
                    const int px = tx * 8;
                    const int qx0 = std::clamp((tx - 1) >> 1, 0, c2 - 1);
                    const int qx1 = std::clamp((tx + 1) >> 1, 0, c2 - 1);
                    const uint8_t* cblk = cur.ptr(1, px, py);
                    const uint8_t* pbase = prev.ptr(1, px, py);
#if defined(__aarch64__)
                    const uint8x8_t cr0 = vld1_u8(cblk + cs * 0), cr1 = vld1_u8(cblk + cs * 1);
                    const uint8x8_t cr2 = vld1_u8(cblk + cs * 2), cr3 = vld1_u8(cblk + cs * 3);
                    const uint8x8_t cr4 = vld1_u8(cblk + cs * 4), cr5 = vld1_u8(cblk + cs * 5);
                    const uint8x8_t cr6 = vld1_u8(cblk + cs * 6), cr7 = vld1_u8(cblk + cs * 7);
#endif
                    uint32_t best_cost = 0xFFFFFFFFu;
                    int best_dx = 0, best_dy = 0;
                    auto eval_h = [&](int dx, int dy) {
                        const uint8_t* pblk = pbase - dy * ps - dx;
                        uint32_t s;
#if defined(__aarch64__)
                        uint16x8_t acc = vabdl_u8(cr0, vld1_u8(pblk + ps * 0));
                        acc = vabal_u8(acc, cr1, vld1_u8(pblk + ps * 1));
                        acc = vabal_u8(acc, cr2, vld1_u8(pblk + ps * 2));
                        acc = vabal_u8(acc, cr3, vld1_u8(pblk + ps * 3));
                        acc = vabal_u8(acc, cr4, vld1_u8(pblk + ps * 4));
                        acc = vabal_u8(acc, cr5, vld1_u8(pblk + ps * 5));
                        acc = vabal_u8(acc, cr6, vld1_u8(pblk + ps * 6));
                        acc = vabal_u8(acc, cr7, vld1_u8(pblk + ps * 7));
                        s = uint32_t(vaddlvq_u16(acc));
#else
                        s = sad8x8(cblk, cs, pblk, ps);
#endif
                        const uint32_t pen = 2u * uint32_t((dx < 0 ? -dx : dx) + (dy < 0 ? -dy : dy));
                        const uint32_t cost = s + pen;
                        if (cost < best_cost) {
                            best_cost = cost;
                            best_dx = dx;
                            best_dy = dy;
                        }
                    };

                    // 1. +-4 around (0, 0) in fixed unsigned order j = 0..80 (all unique, zero dedup needed!)
                    for (uint32_t j = 0u; j < 81u; ++j) {
                        eval_h(int(j % 9u) - 4, int(j / 9u) - 4);
                    }
                    // 2. +-1 around the 4 nearest quarter-size results (scaled x2), skipping duplicates
                    //    (first-wins-ties is preserved bit-for-bit because strict '<' cannot beat an earlier equal score).
                    int extra_x[96], extra_y[96];
                    int n_extra = 0;
                    auto test_extra_h = [&](int dx, int dy) {
                        if (dx < -kMaxHalfDisp || dx > kMaxHalfDisp || dy < -kMaxHalfDisp || dy > kMaxHalfDisp) return;
                        if (dx >= -4 && dx <= 4 && dy >= -4 && dy <= 4) return;  // already tested in pass 1!
                        for (int k = 0; k < n_extra; ++k) {
                            if (extra_x[k] == dx && extra_y[k] == dy) return;
                        }
                        if (n_extra < 96) { extra_x[n_extra] = dx; extra_y[n_extra] = dy; ++n_extra; }
                        eval_h(dx, dy);
                    };
                    const int qidx[4] = {
                        qy0 * c2 + qx0, qy0 * c2 + qx1,
                        qy1 * c2 + qx0, qy1 * c2 + qx1,
                    };
                    for (int n = 0; n < 4; ++n) {
                        const int cx = int(q_dx_[size_t(qidx[n])]) * 2;
                        const int cy = int(q_dy_[size_t(qidx[n])]) * 2;
                        // Fast skip if the entire 3x3 box lies strictly inside [-4..4] x [-4..4].
                        if (cx >= -3 && cx <= 3 && cy >= -3 && cy <= 3) continue;
                        for (uint32_t j = 0u; j < 9u; ++j) {
                            test_extra_h(cx + int(j % 3u) - 1, cy + int(j / 3u) - 1);
                        }
                    }
                    // 3. +-3 around last step's motion if it exceeds 12 full-res cells
                    if (have_last) {
                        const int fx = std::min(c0 - 1, tx * 2);
                        const int fy = std::min(r0 - 1, ty * 2);
                        const auto lt = unpack_tile(last_step->tiles[size_t(fy) * size_t(c0) + size_t(fx)]);
                        if (lt.accepted && (std::abs(int(lt.dx)) + std::abs(int(lt.dy)) > 12)) {
                            const int lhx = (int(lt.dx) >= 0) ? ((int(lt.dx) + 1) / 2) : ((int(lt.dx) - 1) / 2);
                            const int lhy = (int(lt.dy) >= 0) ? ((int(lt.dy) + 1) / 2) : ((int(lt.dy) - 1) / 2);
                            for (uint32_t j = 0u; j < 49u; ++j) {
                                test_extra_h(lhx + int(j % 7u) - 3, lhy + int(j / 7u) - 3);
                            }
                        }
                    }
                    h_dx_[size_t(ty) * size_t(c1) + size_t(tx)] = int8_t(best_dx);
                    h_dy_[size_t(ty) * size_t(c1) + size_t(tx)] = int8_t(best_dy);
                }
            }
        }

        // --- Level 0 (Full size): zero, last step, 4 nearest half results, then +-1 around best ---
        {
            const int cs = cur.stride[0], ps = prev.stride[0];
            uint32_t acc_cnt = 0;
            for (int ty = 0; ty < r0; ++ty) {
                const int py = ty * 8;
                const int hy0 = std::clamp((ty - 1) >> 1, 0, r1 - 1);
                const int hy1 = std::clamp((ty + 1) >> 1, 0, r1 - 1);
                for (int tx = 0; tx < c0; ++tx) {
                    const int px = tx * 8;
                    const int hx0 = std::clamp((tx - 1) >> 1, 0, c1 - 1);
                    const int hx1 = std::clamp((tx + 1) >> 1, 0, c1 - 1);
                    const uint8_t* cblk = cur.ptr(0, px, py);
                    const uint8_t* pbase = prev.ptr(0, px, py);
#if defined(__aarch64__)
                    const uint8x8_t cr0 = vld1_u8(cblk + cs * 0), cr1 = vld1_u8(cblk + cs * 1);
                    const uint8x8_t cr2 = vld1_u8(cblk + cs * 2), cr3 = vld1_u8(cblk + cs * 3);
                    const uint8x8_t cr4 = vld1_u8(cblk + cs * 4), cr5 = vld1_u8(cblk + cs * 5);
                    const uint8x8_t cr6 = vld1_u8(cblk + cs * 6), cr7 = vld1_u8(cblk + cs * 7);
#endif
                    uint32_t best_cost = 0xFFFFFFFFu;
                    int best_dx = 0, best_dy = 0;
                    int cand_x[16], cand_y[16];
                    int n_cand = 0;
                    auto test_f = [&](int dx, int dy) {
                        dx = std::clamp(dx, -kMaxFullDisp, kMaxFullDisp);
                        dy = std::clamp(dy, -kMaxFullDisp, kMaxFullDisp);
                        for (int k = 0; k < n_cand; ++k) {
                            if (cand_x[k] == dx && cand_y[k] == dy) return;
                        }
                        if (n_cand < 16) { cand_x[n_cand] = dx; cand_y[n_cand] = dy; ++n_cand; }
                        const uint8_t* pblk = pbase - dy * ps - dx;
                        uint32_t s;
#if defined(__aarch64__)
                        uint16x8_t acc = vabdl_u8(cr0, vld1_u8(pblk + ps * 0));
                        acc = vabal_u8(acc, cr1, vld1_u8(pblk + ps * 1));
                        acc = vabal_u8(acc, cr2, vld1_u8(pblk + ps * 2));
                        acc = vabal_u8(acc, cr3, vld1_u8(pblk + ps * 3));
                        acc = vabal_u8(acc, cr4, vld1_u8(pblk + ps * 4));
                        acc = vabal_u8(acc, cr5, vld1_u8(pblk + ps * 5));
                        acc = vabal_u8(acc, cr6, vld1_u8(pblk + ps * 6));
                        acc = vabal_u8(acc, cr7, vld1_u8(pblk + ps * 7));
                        s = uint32_t(vaddlvq_u16(acc));
#else
                        s = sad8x8(cblk, cs, pblk, ps);
#endif
                        const uint32_t pen = uint32_t((dx < 0 ? -dx : dx) + (dy < 0 ? -dy : dy));
                        const uint32_t cost = s + pen;
                        if (cost < best_cost) {
                            best_cost = cost;
                            best_dx = dx;
                            best_dy = dy;
                        }
                    };

                    // 1. Zero
                    test_f(0, 0);
                    // 2. Last step's motion
                    if (have_last) {
                        const auto lt = unpack_tile(last_step->tiles[size_t(ty) * size_t(c0) + size_t(tx)]);
                        if (lt.accepted) test_f(int(lt.dx), int(lt.dy));
                    }
                    // 3. 4 nearest half-size results (scaled x2)
                    const int hidx[4] = {
                        hy0 * c1 + hx0, hy0 * c1 + hx1,
                        hy1 * c1 + hx0, hy1 * c1 + hx1,
                    };
                    for (int n = 0; n < 4; ++n) {
                        test_f(int(h_dx_[size_t(hidx[n])]) * 2, int(h_dy_[size_t(hidx[n])]) * 2);
                    }
                    // 4. +-1 around the best of (1..3)
                    const int bx = best_dx, by = best_dy;
                    for (uint32_t j = 0u; j < 9u; ++j) {
                        if (j == 4u) continue;
                        test_f(bx + int(j % 3u) - 1, by + int(j / 3u) - 1);
                    }

                    const bool ok = (best_cost < kRejectCost);
                    if (ok) ++acc_cnt;
                    out.tiles[size_t(ty) * size_t(c0) + size_t(tx)] = pack_tile(best_dx, best_dy, ok, best_cost);
                }
            }
            out.accepted_tiles = acc_cnt;
        }
    }

private:
    LumaPyramid adj_prev_;
    std::vector<int8_t> q_dx_, q_dy_;
    std::vector<int8_t> h_dx_, h_dy_;
};

// Result of walking the frame-to-frame step chain back from cur_frame -> ref_frame.
struct ChainField {
    int width = 0;
    int height = 0;
    int cols = 0;
    int rows = 0;
    int steps_walked = 0;
    uint32_t valid_tiles = 0;
    std::vector<float> dx;     // cols * rows (full-res cells, cur - ref)
    std::vector<float> dy;     // cols * rows
    std::vector<uint8_t> valid;  // 1 if chain completed without OOB or rejected tile

    void clear() {
        width = height = cols = rows = steps_walked = 0;
        valid_tiles = 0;
        dx.clear(); dy.clear(); valid.clear();
    }
    bool empty() const { return valid_tiles == 0 || cols <= 0 || rows <= 0; }
};

struct ChainStats {
    uint64_t steps_recorded = 0;
    uint64_t step_tiles_total = 0;
    uint64_t step_tiles_accepted = 0;
    uint64_t chain_drops_cut = 0;
    uint64_t chain_drops_gap = 0;
    uint64_t chain_drops_missing = 0;
    uint64_t chain_drops_resize = 0;
    uint64_t chains_requested = 0;
    uint64_t chains_built = 0;
    uint64_t chain_tiles_valid = 0;
    uint64_t chain_tiles_total = 0;
    uint64_t chain_triggers = 0;
    uint64_t chain_proposals_total = 0;
    uint64_t chain_proposals_color_ok = 0;
    std::vector<double> step_ms;

    void reset() { *this = {}; }
};

// Stores recent consecutive frame-to-frame short steps and walks chains back to any
// recent correction frame (by frame_id or timestamp), dropping cleanly on cuts/gaps/resizes.
class StepChainHistory {
public:
    static constexpr size_t kCapacity = 16u;
    static constexpr double kMaxGapMs = 100.0;

    void reset() {
        has_prev_luma_ = false;
        prev_frame_id_ = 0;
        prev_time_ms_ = 0.0;
        w_ = h_ = 0;
        ring_count_ = 0;
        ring_head_ = 0;
    }

    void reset_with_cut() {
        ++stats_.chain_drops_cut;
        reset();
    }

    const ChainStats& stats() const { return stats_; }
    ChainStats& mutable_stats() { return stats_; }

    // CPU path: observe every captured frame proxy in ascending capture order.
    bool observe_cpu_frame(const float* rgb, int width, int height,
                           uint64_t frame_id, double time_ms, bool is_cut = false) {
        if (!rgb || width < 64 || height < 64) return false;
        if (!prepare_cpu_frame(width, height, frame_id, time_ms, is_cut)) return false;
        cur_luma_.build_from_rgb32f(rgb, width, height);
        return finish_cpu_frame(width, height, frame_id, time_ms);
    }

    // Zero-copy CPU path directly from mapped RGBA16F grid2 proxy (used in Vulkan poll()).
    bool observe_cpu_rgba16f(const void* data, size_t row_pitch, int width, int height,
                             uint64_t frame_id, double time_ms, bool is_cut = false) {
        if (!data || width < 64 || height < 64) return false;
        if (!prepare_cpu_frame(width, height, frame_id, time_ms, is_cut)) return false;
        cur_luma_.build_from_rgba16f(data, row_pitch, width, height);
        return finish_cpu_frame(width, height, frame_id, time_ms);
    }

    // Collect up to `max_steps` newest contiguous steps since `from_ms` (oldest-first),
    // used by Step 5 measured catch-up to accumulate 0..2 short steps since CPU's measured frame.
    int recent_steps_since(double from_ms, double to_ms, const StepResult** out_steps, int max_steps) const {
        if (ring_count_ == 0 || max_steps <= 0 || to_ms <= from_ms + 0.5) return 0;
        const StepResult* rev[kCapacity]{};
        int n = 0;
        uint64_t need_to = 0;
        bool started = false;
        for (size_t k = 0; k < ring_count_ && n < max_steps; ++k) {
            const size_t idx = (ring_head_ + kCapacity - 1u - k) % kCapacity;
            const StepResult& s = ring_[idx];
            if (!started) {
                if (std::fabs(s.to_ms - to_ms) <= 2.5) {
                    started = true;
                    need_to = s.to_frame;
                } else {
                    continue;
                }
            }
            if (s.to_frame != need_to) break;
            if ((s.to_ms - s.from_ms) > kMaxGapMs || s.width != w_ || s.height != h_) return 0;
            rev[n++] = &s;
            need_to = s.from_frame;
            if (std::fabs(s.from_ms - from_ms) <= 2.5) {
                for (int i = 0; i < n; ++i) out_steps[i] = rev[n - 1 - i];
                return n;
            }
            if (s.from_ms < from_ms - 2.5) return 0;
        }
        return 0;
    }

    // GPU path: ingest a pre-computed packed 32-bit tile step from Vulkan in capture order.
    bool ingest_gpu_step(int width, int height, uint64_t from_frame, uint64_t to_frame,
                         double from_ms, double to_ms,
                         const uint32_t* packed_tiles, size_t tile_count,
                         bool brightness_comp = false, bool is_cut = false) {
        const int cols = (width + 7) / 8;
        const int rows = (height + 7) / 8;
        if (!packed_tiles || tile_count != size_t(cols) * size_t(rows)) return false;
        if (is_cut) {
            reset_with_cut();
            return false;
        }
        if (ring_count_ > 0) {
            const StepResult* last = latest_step();
            if (width != w_ || height != h_) {
                ++stats_.chain_drops_resize;
                reset();
            } else if (!last || from_frame != last->to_frame || to_frame <= from_frame ||
                       (to_ms - from_ms) > kMaxGapMs || to_ms < from_ms) {
                if (to_ms - from_ms > kMaxGapMs) ++stats_.chain_drops_gap;
                else ++stats_.chain_drops_missing;
                reset();
            }
        } else if ((to_ms - from_ms) > kMaxGapMs || to_ms < from_ms) {
            ++stats_.chain_drops_gap;
            reset();
            return false;
        }

        StepResult& dst = ring_[ring_head_];
        dst.width = width;
        dst.height = height;
        dst.cols = cols;
        dst.rows = rows;
        dst.from_frame = from_frame;
        dst.to_frame = to_frame;
        dst.from_ms = from_ms;
        dst.to_ms = to_ms;
        dst.brightness_compensated = brightness_comp;
        dst.tiles.assign(packed_tiles, packed_tiles + tile_count);
        uint32_t acc = 0;
        for (size_t i = 0; i < tile_count; ++i) {
            if ((packed_tiles[i] >> 16u) & 1u) ++acc;
        }
        dst.accepted_tiles = acc;
        w_ = width;
        h_ = height;
        prev_frame_id_ = to_frame;
        prev_time_ms_ = to_ms;
        record_step_stats_and_advance(dst);
        return true;
    }

    const StepResult* latest_step() const {
        if (ring_count_ == 0) return nullptr;
        const size_t idx = (ring_head_ + kCapacity - 1u) % kCapacity;
        return &ring_[idx];
    }

    // Build chained motion field from `cur_frame` back to `ref_frame` (by exact frame IDs,
    // or by timestamps within 1.5 ms if frame IDs aren't matched).
    bool build_chain_by_frame(uint64_t ref_frame, uint64_t cur_frame, ChainField& out) {
        out.clear();
        ++stats_.chains_requested;
        if (ring_count_ == 0 || cur_frame <= ref_frame) return false;

        // Collect contiguous steps walking backward from cur_frame -> ref_frame.
        const StepResult* seq[kCapacity]{};
        int n_steps = 0;
        uint64_t need_to = cur_frame;
        for (size_t k = 0; k < ring_count_; ++k) {
            const size_t idx = (ring_head_ + kCapacity - 1u - k) % kCapacity;
            const StepResult& s = ring_[idx];
            if (s.to_frame != need_to) {
                if (s.to_frame > need_to) continue;
                break;  // gap in frame IDs!
            }
            if ((s.to_ms - s.from_ms) > kMaxGapMs || s.width != w_ || s.height != h_) {
                return false;
            }
            seq[n_steps++] = &s;
            need_to = s.from_frame;
            if (need_to == ref_frame) break;
        }
        if (need_to != ref_frame || n_steps <= 0) {
            return false;
        }
        return walk_chain(seq, n_steps, out);
    }

    // Async CPU worker path: ingest a completed StepResult produced on AsyncCpuStepWorker.
    bool ingest_cpu_step(StepResult&& step, double step_ms) {
        if (step.tiles.empty() || step.cols <= 0 || step.rows <= 0 ||
            step.tiles.size() != size_t(step.cols) * size_t(step.rows)) {
            return false;
        }
        if (ring_count_ > 0) {
            const StepResult* last = latest_step();
            if (step.width != w_ || step.height != h_) {
                ++stats_.chain_drops_resize;
                reset();
            } else if (!last || step.from_frame != last->to_frame || step.to_frame <= step.from_frame ||
                       (step.to_ms - step.from_ms) > kMaxGapMs || step.to_ms < step.from_ms) {
                if (step.to_ms - step.from_ms > kMaxGapMs) ++stats_.chain_drops_gap;
                else ++stats_.chain_drops_missing;
                reset();
            }
        } else if ((step.to_ms - step.from_ms) > kMaxGapMs || step.to_ms < step.from_ms) {
            ++stats_.chain_drops_gap;
            reset();
            return false;
        }

        StepResult& dst = ring_[ring_head_];
        dst = std::move(step);
        w_ = dst.width;
        h_ = dst.height;
        prev_frame_id_ = dst.to_frame;
        prev_time_ms_ = dst.to_ms;
        if (step_ms >= 0.0 && stats_.step_ms.size() < 20000u) {
            stats_.step_ms.push_back(step_ms);
        }
        record_step_stats_and_advance(dst);
        return latest_step() != nullptr;
    }

    // Timestamp-based chain lookup for live overlay where ref_ms = effect->capture_ms and
    // cur_ms = gpu->last / current display proxy timestamp.
    // When allow_one_step_extrap is true and the newest frame is still computing on
    // AsyncCpuStepWorker (<= 45 ms ahead of latest_step()->to_ms), walks the exact chain
    // [ref_ms .. latest->to_ms] and projects 1 velocity step forward from latest_step()
    // without blocking the main display thread.
    bool build_chain_by_time(double ref_ms, double cur_ms, ChainField& out,
                             bool allow_one_step_extrap = false) {
        out.clear();
        ++stats_.chains_requested;
        if (ring_count_ == 0 || cur_ms <= ref_ms + 0.5) return false;

        // Find step whose to_ms is closest to cur_ms (within 2.5 ms) and walk back until
        // from_ms reaches ref_ms (within 2.5 ms).
        const StepResult* seq[kCapacity]{};
        int n_steps = 0;
        bool started = false;
        uint64_t need_to = 0;
        for (size_t k = 0; k < ring_count_; ++k) {
            const size_t idx = (ring_head_ + kCapacity - 1u - k) % kCapacity;
            const StepResult& s = ring_[idx];
            if (!started) {
                if (std::fabs(s.to_ms - cur_ms) <= 2.5) {
                    started = true;
                    need_to = s.to_frame;
                } else {
                    continue;
                }
            }
            if (s.to_frame != need_to) break;  // missing step!
            if ((s.to_ms - s.from_ms) > kMaxGapMs || s.width != w_ || s.height != h_) return false;
            seq[n_steps++] = &s;
            need_to = s.from_frame;
            if (std::fabs(s.from_ms - ref_ms) <= 2.5) {
                return walk_chain(seq, n_steps, out);
            }
            if (s.from_ms < ref_ms - 2.5) break;
        }

        if (!allow_one_step_extrap) return false;
        const StepResult* latest = latest_step();
        if (!latest || cur_ms <= latest->to_ms + 2.5 || (cur_ms - latest->to_ms) > 45.0) return false;
        if (latest->to_ms <= ref_ms + 0.5) return false;

        n_steps = 0;
        need_to = latest->to_frame;
        for (size_t k = 0; k < ring_count_; ++k) {
            const size_t idx = (ring_head_ + kCapacity - 1u - k) % kCapacity;
            const StepResult& s = ring_[idx];
            if (s.to_frame != need_to) break;
            if ((s.to_ms - s.from_ms) > kMaxGapMs || s.width != w_ || s.height != h_) return false;
            seq[n_steps++] = &s;
            need_to = s.from_frame;
            if (std::fabs(s.from_ms - ref_ms) <= 2.5) {
                if (!walk_chain(seq, n_steps, out)) return false;
                const double base_dt = std::max(4.0, latest->to_ms - latest->from_ms);
                const float dt_ratio = std::clamp(float((cur_ms - latest->to_ms) / base_dt), 0.25f, 1.5f);
                const int cols = out.cols, rows = out.rows;
                const size_t n = size_t(cols) * size_t(rows);
                std::vector<float> nx(n, 0.0f), ny(n, 0.0f);
                std::vector<uint8_t> nv(n, 0);
                uint32_t valid_cnt = 0;
                for (int ty = 0; ty < rows; ++ty) {
                    const float sy = std::min(float(out.height - 1), float(ty * 8 + 4));
                    for (int tx = 0; tx < cols; ++tx) {
                        const size_t i = size_t(ty) * size_t(cols) + size_t(tx);
                        const auto lt = unpack_tile(latest->tiles[i]);
                        if (!lt.accepted) continue;
                        const float vx = float(lt.dx) * dt_ratio;
                        const float vy = float(lt.dy) * dt_ratio;
                        const float sx = std::min(float(out.width - 1), float(tx * 8 + 4));
                        const int px = int(std::floor(sx - vx)) >> 3;
                        const int py = int(std::floor(sy - vy)) >> 3;
                        if (px < 0 || px >= cols || py < 0 || py >= rows) continue;
                        const size_t pi = size_t(py) * size_t(cols) + size_t(px);
                        if (!out.valid[pi]) continue;
                        nx[i] = out.dx[pi] + vx;
                        ny[i] = out.dy[pi] + vy;
                        nv[i] = 1;
                        ++valid_cnt;
                    }
                }
                if (valid_cnt == 0) {
                    out.clear();
                    return false;
                }
                out.dx.swap(nx);
                out.dy.swap(ny);
                out.valid.swap(nv);
                out.valid_tiles = valid_cnt;
                out.steps_walked = n_steps + 1;
                return true;
            }
            if (s.from_ms < ref_ms - 2.5) break;
        }
        return false;
    }

    // Step 3d switch-on decision:
    // Returns true when >= 4 4-connected (or >= 3 coherent) neighbouring tiles have a valid chain
    // differing from the whole-picture shift (global_dx, global_dy) by > 2.5 cells AND agreeing
    // with each other in direction/magnitude (suppresses isolated grain/blinking-icon false matches).
    static bool should_trigger_multilayer(const ChainField& chain, float global_dx, float global_dy,
                                          int min_cluster_tiles = 4, float diff_thresh = 2.5f) {
        if (chain.empty()) return false;
        const int cols = chain.cols, rows = chain.rows;
        const size_t n = size_t(cols) * size_t(rows);
        std::vector<uint8_t> cand(n, 0);
        int cand_count = 0;
        for (size_t i = 0; i < n; ++i) {
            if (!chain.valid[i]) continue;
            const float ddx = chain.dx[i] - global_dx;
            const float ddy = chain.dy[i] - global_dy;
            if (ddx * ddx + ddy * ddy > diff_thresh * diff_thresh) {
                cand[i] = 1;
                ++cand_count;
            }
        }
        if (cand_count < min_cluster_tiles) return false;

        // Connected-component BFS over 4-connected neighbors with tight mutual vector agreement
        // (|dvx| + |dvy| <= max(2.0, 0.25 * |v|)) so random grain/blinking edges never form a cluster.
        std::vector<uint8_t> vis(n, 0);
        std::vector<int> q;
        q.reserve(32);
        static constexpr int kD4[4][2] = {{-1, 0}, {1, 0}, {0, -1}, {0, 1}};
        for (int y = 0; y < rows; ++y) {
            for (int x = 0; x < cols; ++x) {
                const size_t start = size_t(y) * size_t(cols) + size_t(x);
                if (!cand[start] || vis[start]) continue;
                vis[start] = 1;
                q.clear();
                q.push_back(int(start));
                size_t head = 0;
                while (head < q.size()) {
                    const int cur = q[head++];
                    const int cx = cur % cols, cy = cur / cols;
                    const float vx = chain.dx[size_t(cur)], vy = chain.dy[size_t(cur)];
                    const float tol = std::max(2.0f, 0.25f * (std::fabs(vx) + std::fabs(vy)));
                    for (const auto& d : kD4) {
                        const int nx = cx + d[0], ny = cy + d[1];
                        if (nx < 0 || nx >= cols || ny < 0 || ny >= rows) continue;
                        const size_t ni = size_t(ny) * size_t(cols) + size_t(nx);
                        if (!cand[ni] || vis[ni]) continue;
                        if (std::fabs(chain.dx[ni] - vx) + std::fabs(chain.dy[ni] - vy) <= tol) {
                            vis[ni] = 1;
                            q.push_back(int(ni));
                            if (int(q.size()) >= min_cluster_tiles) return true;
                        }
                    }
                }
            }
        }
        return false;
    }

private:
    bool prepare_cpu_frame(int width, int height, uint64_t frame_id, double time_ms, bool is_cut) {
        if (is_cut) {
            reset_with_cut();
        }
        if (has_prev_luma_) {
            if (width != w_ || height != h_) {
                ++stats_.chain_drops_resize;
                reset();
            } else if (frame_id != prev_frame_id_ + 1u ||
                       (time_ms - prev_time_ms_) > kMaxGapMs || time_ms < prev_time_ms_) {
                if (time_ms - prev_time_ms_ > kMaxGapMs) ++stats_.chain_drops_gap;
                else ++stats_.chain_drops_missing;
                reset();
            }
        }
        return true;
    }

    bool finish_cpu_frame(int width, int height, uint64_t frame_id, double time_ms) {
        bool produced = false;
        if (has_prev_luma_) {
            const StepResult* last = latest_step();
            StepResult& dst = ring_[ring_head_];
            matcher_.compute(prev_luma_, cur_luma_, last, dst);
            dst.from_frame = prev_frame_id_;
            dst.to_frame = frame_id;
            dst.from_ms = prev_time_ms_;
            dst.to_ms = time_ms;
            record_step_stats_and_advance(dst);
            produced = true;
        }
        std::swap(prev_luma_, cur_luma_);
        has_prev_luma_ = true;
        prev_frame_id_ = frame_id;
        prev_time_ms_ = time_ms;
        w_ = width;
        h_ = height;
        return produced;
    }

    void record_step_stats_and_advance(const StepResult& s) {
        const size_t n = s.tiles.size();
        ++stats_.steps_recorded;
        stats_.step_tiles_total += uint64_t(n);
        stats_.step_tiles_accepted += uint64_t(s.accepted_tiles);
        // Drop chain on unmistakable scene cut (< 20% of tiles accepted).
        if (n > 0 && s.accepted_tiles * 5u < uint32_t(n)) {
            ++stats_.chain_drops_cut;
            ring_count_ = 0;
            ring_head_ = 0;
            return;
        }
        ring_head_ = (ring_head_ + 1u) % kCapacity;
        if (ring_count_ < kCapacity) ++ring_count_;
    }

    bool walk_chain(const StepResult* const* seq, int n_steps, ChainField& out) {
        const int w = seq[0]->width, h = seq[0]->height;
        const int cols = seq[0]->cols, rows = seq[0]->rows;
        const size_t n = size_t(cols) * size_t(rows);
        out.width = w;
        out.height = h;
        out.cols = cols;
        out.rows = rows;
        out.steps_walked = n_steps;
        out.dx.assign(n, 0.0f);
        out.dy.assign(n, 0.0f);
        out.valid.assign(n, 0);

        uint32_t valid_cnt = 0;
        for (int ty = 0; ty < rows; ++ty) {
            const float start_y = std::min(float(h - 1), float(ty * 8 + 4));
            for (int tx = 0; tx < cols; ++tx) {
                const float start_x = std::min(float(w - 1), float(tx * 8 + 4));
                float fx = start_x, fy = start_y;
                bool ok = true;
                for (int s = 0; s < n_steps; ++s) {
                    const int ix = int(std::floor(fx)) >> 3;
                    const int iy = int(std::floor(fy)) >> 3;
                    if (ix < 0 || ix >= cols || iy < 0 || iy >= rows) {
                        ok = false;
                        break;
                    }
                    const auto t = unpack_tile(seq[s]->tiles[size_t(iy) * size_t(cols) + size_t(ix)]);
                    if (!t.accepted) {
                        ok = false;
                        break;
                    }
                    fx -= float(t.dx);
                    fy -= float(t.dy);
                    if (fx < 0.0f || fx >= float(w) || fy < 0.0f || fy >= float(h)) {
                        ok = false;
                        break;
                    }
                }
                const size_t i = size_t(ty) * size_t(cols) + size_t(tx);
                if (ok) {
                    out.dx[i] = start_x - fx;
                    out.dy[i] = start_y - fy;
                    out.valid[i] = 1;
                    ++valid_cnt;
                }
            }
        }
        out.valid_tiles = valid_cnt;
        ++stats_.chains_built;
        stats_.chain_tiles_valid += uint64_t(valid_cnt);
        stats_.chain_tiles_total += uint64_t(n);
        return valid_cnt > 0;
    }

    CpuShortStepMatcher matcher_;
    LumaPyramid prev_luma_, cur_luma_;
    bool has_prev_luma_ = false;
    uint64_t prev_frame_id_ = 0;
    double prev_time_ms_ = 0.0;
    int w_ = 0, h_ = 0;
    std::array<StepResult, kCapacity> ring_;
    size_t ring_count_ = 0;
    size_t ring_head_ = 0;
    ChainStats stats_;
};

// Lock-free-style background worker that offloads L0 padding, L1/L2 downsample, and
// 3-level 8x8 integer SAD block matching (~1.0-1.8 ms) off the main display/capture thread.
// Main thread only extracts L0 (~0.10 ms NEON) into a pooled LumaPyramid (zero steady-state
// heap allocations) and drains finished StepResults on the main thread for StepChainHistory
// and Vulkan SSBO upload (push_cpu_flow_step). Platform-neutral C++20 (Windows/Android/Linux).
class AsyncCpuStepWorker {
public:
    static constexpr size_t kMaxPending = 3u;
    static constexpr size_t kMaxCompleted = 8u;
    static constexpr size_t kMaxPooledPyrs = 6u;

    AsyncCpuStepWorker() = default;
    ~AsyncCpuStepWorker() { stop(); }
    AsyncCpuStepWorker(const AsyncCpuStepWorker&) = delete;
    AsyncCpuStepWorker& operator=(const AsyncCpuStepWorker&) = delete;

    void stop() {
        {
            std::lock_guard<std::mutex> lk(mu_);
            stop_ = true;
            pending_.clear();
            completed_.clear();
        }
        cv_.notify_all();
        if (worker_.joinable()) worker_.join();
        started_ = false;
        stop_ = false;
        working_ = false;
    }

    // Non-blocking reset: bumps generation so any in-flight worker compute is discarded
    // cleanly without ever stalling the main display thread.
    void reset() {
        std::lock_guard<std::mutex> lk(mu_);
        ++generation_;
        while (!pending_.empty()) {
            recycle_locked(std::move(pending_.front().pyr));
            pending_.pop_front();
        }
        completed_.clear();
        cv_.notify_one();
    }

    // Extract L0 on the caller thread (~0.10 ms NEON) and enqueue to the background thread.
    // Never blocks waiting for the worker; drops oldest pending job if full.
    bool enqueue_rgba16f(const void* data, size_t row_pitch, int width, int height,
                         uint64_t frame_id, double time_ms, bool is_cut = false) {
        if (!data || width < 64 || height < 64) return false;
        LumaPyramid pyr;
        uint64_t gen = 0;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (!started_) {
                stop_ = false;
                worker_ = std::thread([this]() { worker_loop(); });
                started_ = true;
            }
            if (!free_pyrs_.empty()) {
                pyr = std::move(free_pyrs_.back());
                free_pyrs_.pop_back();
            }
            gen = generation_;
        }
        // Extract L0 outside lock so the worker is never blocked on main-thread NEON work.
        pyr.build_l0_from_rgba16f(data, row_pitch, width, height);
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (gen != generation_) {
                recycle_locked(std::move(pyr));
                return false;
            }
            if (pending_.size() >= kMaxPending) {
                recycle_locked(std::move(pending_.front().pyr));
                pending_.pop_front();
                ++dropped_overflow_;
            }
            PendingJob job{};
            job.pyr = std::move(pyr);
            job.width = width;
            job.height = height;
            job.frame_id = frame_id;
            job.time_ms = time_ms;
            job.is_cut = is_cut;
            job.generation = gen;
            pending_.push_back(std::move(job));
        }
        cv_.notify_one();
        return true;
    }

    // Non-blocking drain on the main thread: moves all completed steps into `history`,
    // invoking `on_step(*history.latest_step())` for each accepted step and `on_clear()`
    // whenever a cut/reset clears the ring.
    template <typename OnStep, typename OnClear>
    int drain_into_cb(StepChainHistory& history, OnStep&& on_step, OnClear&& on_clear) {
        std::deque<CompletedEvent> local;
        uint64_t cur_gen = 0;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (completed_.empty()) return 0;
            cur_gen = generation_;
            local.swap(completed_);
        }
        int processed = 0;
        for (auto& ev : local) {
            if (ev.generation != cur_gen) continue;
            ++processed;
            if (ev.explicit_cut) {
                history.reset_with_cut();
                on_clear();
                continue;
            }
            if (history.ingest_cpu_step(std::move(ev.step), ev.compute_ms)) {
                if (const auto* ls = history.latest_step()) on_step(*ls);
            } else if (!history.latest_step()) {
                on_clear();
            }
        }
        return processed;
    }

    // Convenience overload without callbacks (returns count of events processed).
    int drain_into(StepChainHistory& history, bool& out_got_step, bool& out_cleared) {
        out_got_step = false;
        out_cleared = false;
        return drain_into_cb(
            history,
            [&](const StepResult&) { out_got_step = true; out_cleared = false; },
            [&]() { out_cleared = true; out_got_step = false; });
    }

    // Deterministic wait helper for unit tests only (never called on live display thread).
    void wait_idle_for_test() {
        std::unique_lock<std::mutex> lk(mu_);
        idle_cv_.wait(lk, [&]() { return pending_.empty() && !working_; });
    }

    uint64_t dropped_overflow() const {
        std::lock_guard<std::mutex> lk(mu_);
        return dropped_overflow_;
    }

private:
    struct PendingJob {
        LumaPyramid pyr;
        int width = 0;
        int height = 0;
        uint64_t frame_id = 0;
        double time_ms = 0.0;
        bool is_cut = false;
        uint64_t generation = 0;
    };

    struct CompletedEvent {
        StepResult step;
        double compute_ms = 0.0;
        uint64_t generation = 0;
        bool explicit_cut = false;
    };

    void recycle_locked(LumaPyramid&& pyr) {
        if (free_pyrs_.size() < kMaxPooledPyrs) {
            free_pyrs_.push_back(std::move(pyr));
        }
    }

    void worker_loop() {
        CpuShortStepMatcher matcher;
        LumaPyramid prev_luma;
        StepResult last_step;
        bool has_prev_luma = false;
        bool has_last_step = false;
        uint64_t prev_frame_id = 0;
        double prev_time_ms = 0.0;
        int prev_w = 0, prev_h = 0;
        uint64_t worker_gen = 0;

        for (;;) {
            PendingJob job;
            {
                std::unique_lock<std::mutex> lk(mu_);
                working_ = false;
                idle_cv_.notify_all();
                cv_.wait(lk, [&]() { return stop_ || !pending_.empty(); });
                if (stop_) break;
                job = std::move(pending_.front());
                pending_.pop_front();
                working_ = true;
            }

            if (job.generation != worker_gen) {
                has_prev_luma = false;
                has_last_step = false;
                prev_frame_id = 0;
                prev_time_ms = 0.0;
                prev_w = prev_h = 0;
                worker_gen = job.generation;
            }

            if (job.is_cut) {
                has_prev_luma = false;
                has_last_step = false;
                prev_frame_id = 0;
                prev_time_ms = 0.0;
                prev_w = prev_h = 0;
                std::lock_guard<std::mutex> lk(mu_);
                if (job.generation == generation_) {
                    if (completed_.size() >= kMaxCompleted) completed_.pop_front();
                    CompletedEvent ev{};
                    ev.generation = job.generation;
                    ev.explicit_cut = true;
                    completed_.push_back(std::move(ev));
                }
            }

            if (has_prev_luma) {
                if (job.width != prev_w || job.height != prev_h ||
                    job.frame_id != prev_frame_id + 1u ||
                    (job.time_ms - prev_time_ms) > StepChainHistory::kMaxGapMs ||
                    job.time_ms < prev_time_ms) {
                    has_prev_luma = false;
                    has_last_step = false;
                    // r38 Step 2: Emit explicit clear event so stale tiles do NOT linger
                    // in Vulkan's CPU step ring after a skipped frame or >100 ms gap.
                    std::lock_guard<std::mutex> lk(mu_);
                    if (job.generation == generation_) {
                        if (completed_.size() >= kMaxCompleted) completed_.pop_front();
                        CompletedEvent ev{};
                        ev.generation = job.generation;
                        ev.explicit_cut = true;
                        completed_.push_back(std::move(ev));
                    }
                }
            }

            const auto t0 = std::chrono::steady_clock::now();
            job.pyr.finish_from_l0();

            bool produced = false;
            StepResult res;
            if (has_prev_luma) {
                matcher.compute(prev_luma, job.pyr, has_last_step ? &last_step : nullptr, res);
                res.from_frame = prev_frame_id;
                res.to_frame = job.frame_id;
                res.from_ms = prev_time_ms;
                res.to_ms = job.time_ms;
                const size_t n = res.tiles.size();
                if (n > 0 && res.accepted_tiles * 5u < uint32_t(n)) {
                    has_last_step = false;
                } else {
                    last_step = res;
                    has_last_step = true;
                }
                produced = true;
            }
            const auto t1 = std::chrono::steady_clock::now();
            const double compute_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();

            LumaPyramid old_prev = std::move(prev_luma);
            prev_luma = std::move(job.pyr);
            has_prev_luma = true;
            prev_frame_id = job.frame_id;
            prev_time_ms = job.time_ms;
            prev_w = job.width;
            prev_h = job.height;

            {
                std::lock_guard<std::mutex> lk(mu_);
                if (!old_prev.buf[0].empty()) recycle_locked(std::move(old_prev));
                if (produced && job.generation == generation_) {
                    if (completed_.size() >= kMaxCompleted) completed_.pop_front();
                    CompletedEvent ev{};
                    ev.step = std::move(res);
                    ev.compute_ms = compute_ms;
                    ev.generation = job.generation;
                    completed_.push_back(std::move(ev));
                }
            }
        }
    }

    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::condition_variable idle_cv_;
    std::thread worker_;
    bool started_ = false;
    bool stop_ = false;
    bool working_ = false;
    uint64_t generation_ = 1u;
    uint64_t dropped_overflow_ = 0u;
    std::deque<PendingJob> pending_;
    std::deque<CompletedEvent> completed_;
    std::vector<LumaPyramid> free_pyrs_;
};

}  // namespace hexen::flow_steps
