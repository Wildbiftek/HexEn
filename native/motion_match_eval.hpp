#pragma once
// Universal, matcher-agnostic motion alignment quality evaluator (HexEn r37 Step 1).
//
// Scores how well the correction's source frame, warped by the FINAL motion field
// (global, legacy_local, multilayer, and/or Vulkan GPU flow + flowCatchup), matches
// the current frame on identical non-overlapping 8x8 tiles using the exact same
// exposure-invariant patch8_cost (0.50 Census + 0.35 Zero-Mean Luma + 0.15 Raw Luma)
// and threshold (0.22) across every arm.
//
// Still vs moving tile classification depends ONLY on the unwarped (ref, cur) inputs
// at zero shift (patch8_cost(ref, cur, 0, 0) >= 0.10), so it is strictly independent
// of which matcher ran.
//
// Zero Windows/D3D/Vulkan dependencies (portable across Windows ARM64, Linux, Android).

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#define HEXEN_MME_NEON 1
#else
#define HEXEN_MME_NEON 0
#endif

namespace hexen::motion_match_eval {

static constexpr int   kTileSize         = 8;
static constexpr float kMovingZeroThresh = 0.10f; // patch8_cost(ref, cur, 0, 0) >= 0.10 => moving tile
static constexpr float kBadMatchThresh   = 0.22f; // patch8_cost(warped, cur, 0, 0) >= 0.22 => bad match

struct AgeBucket {
    uint64_t frames               = 0;
    uint64_t tiles_total          = 0;
    uint64_t tiles_bad            = 0;
    uint64_t tiles_gave_up        = 0;
    uint64_t tiles_moving         = 0;
    uint64_t tiles_moving_bad     = 0;
    uint64_t tiles_moving_gave_up = 0;
    uint64_t tiles_still          = 0;
    uint64_t tiles_still_bad      = 0;
    uint64_t tiles_still_gave_up  = 0;
    double   moving_cost_sum      = 0.0;
    uint64_t moving_cost_cnt      = 0;
    double   still_cost_sum       = 0.0;
    uint64_t still_cost_cnt       = 0;

    void merge(const AgeBucket& o) {
        frames               += o.frames;
        tiles_total          += o.tiles_total;
        tiles_bad            += o.tiles_bad;
        tiles_gave_up        += o.tiles_gave_up;
        tiles_moving         += o.tiles_moving;
        tiles_moving_bad     += o.tiles_moving_bad;
        tiles_moving_gave_up += o.tiles_moving_gave_up;
        tiles_still          += o.tiles_still;
        tiles_still_bad      += o.tiles_still_bad;
        tiles_still_gave_up  += o.tiles_still_gave_up;
        moving_cost_sum      += o.moving_cost_sum;
        moving_cost_cnt      += o.moving_cost_cnt;
        still_cost_sum       += o.still_cost_sum;
        still_cost_cnt       += o.still_cost_cnt;
    }

    double bad_pct() const {
        return tiles_total > 0 ? 100.0 * double(tiles_bad) / double(tiles_total) : 0.0;
    }
    double bad_moving_pct() const {
        return tiles_moving > 0 ? 100.0 * double(tiles_moving_bad) / double(tiles_moving) : 0.0;
    }
    double bad_still_pct() const {
        return tiles_still > 0 ? 100.0 * double(tiles_still_bad) / double(tiles_still) : 0.0;
    }
    double gave_up_pct() const {
        return tiles_total > 0 ? 100.0 * double(tiles_gave_up) / double(tiles_total) : 0.0;
    }
    double moving_share_pct() const {
        return tiles_total > 0 ? 100.0 * double(tiles_moving) / double(tiles_total) : 0.0;
    }
    double mean_cost_moving() const {
        return moving_cost_cnt > 0 ? moving_cost_sum / double(moving_cost_cnt) : 0.0;
    }
    double mean_cost_still() const {
        return still_cost_cnt > 0 ? still_cost_sum / double(still_cost_cnt) : 0.0;
    }
};

struct FrameScore {
    uint64_t tiles_total          = 0;
    uint64_t tiles_bad            = 0;
    uint64_t tiles_gave_up        = 0;
    uint64_t tiles_moving         = 0;
    uint64_t tiles_moving_bad     = 0;
    uint64_t tiles_moving_gave_up = 0;
    uint64_t tiles_still          = 0;
    uint64_t tiles_still_bad      = 0;
    uint64_t tiles_still_gave_up  = 0;
    double   eval_ms              = 0.0;
};

struct Summary {
    int stride = 0;
    uint64_t samples = 0;
    uint64_t gpu_flow_samples = 0;
    AgeBucket overall{};
    // 0: <40 ms, 1: 40-80 ms, 2: 80-120 ms, 3: >=120 ms
    std::array<AgeBucket, 4> by_age{};
    double eval_ms_p50  = 0.0;
    double eval_ms_p95  = 0.0;
    double eval_ms_mean = 0.0;

    static const char* age_label(int idx) {
        switch (idx) {
            case 0: return "lt_40ms";
            case 1: return "40_80ms";
            case 2: return "80_120ms";
            default: return "ge_120ms";
        }
    }
};

namespace detail {

inline float fp16_to_f32(uint16_t h) {
#if HEXEN_MME_NEON
    __fp16 f;
    std::memcpy(&f, &h, sizeof(f));
    return float(f);
#else
    const uint32_t sign = uint32_t(h & 0x8000u) << 16;
    const uint32_t exp  = (h >> 10) & 0x1Fu;
    const uint32_t mant = h & 0x03FFu;
    uint32_t bits = 0;
    if (exp == 0) {
        if (mant == 0) {
            bits = sign;
        } else {
            uint32_t m = mant;
            int e = -14;
            while ((m & 0x0400u) == 0) { m <<= 1; --e; }
            m &= 0x03FFu;
            bits = sign | (uint32_t(e + 127) << 23) | (m << 13);
        }
    } else if (exp == 31) {
        bits = sign | 0x7F800000u | (mant << 13);
    } else {
        bits = sign | ((exp + 112u) << 23) | (mant << 13);
    }
    float out = 0.0f;
    std::memcpy(&out, &bits, sizeof(out));
    return out;
#endif
}

struct LumaCensus {
    int w = 0, h = 0;
    std::vector<uint8_t> luma;
    std::vector<uint8_t> census;

    void build_from_rgb(const float* rgb, int width, int height) {
        w = width;
        h = height;
        const size_t n = size_t(w) * size_t(h);
        luma.resize(n);
        census.resize(n);
        const int stride = w * 3;
        for (int y = 0; y < h; ++y) {
            const float* row = rgb + size_t(y) * size_t(stride);
            uint8_t* dst = luma.data() + size_t(y) * size_t(w);
            int x = 0;
#if HEXEN_MME_NEON
            const float32x4_t v_0 = vdupq_n_f32(0.0f), v_255 = vdupq_n_f32(255.0f);
            const float32x4_t v_q = vdupq_n_f32(63.75f), v_h = vdupq_n_f32(127.5f);
            for (; x + 8 <= w; x += 8) {
                const auto a = vld3q_f32(row + x * 3);
                const auto b = vld3q_f32(row + (x + 4) * 3);
                const auto la = vminq_f32(v_255, vmaxq_f32(v_0,
                    vfmaq_f32(vfmaq_f32(vmulq_f32(a.val[0], v_q), a.val[1], v_h), a.val[2], v_q)));
                const auto lb = vminq_f32(v_255, vmaxq_f32(v_0,
                    vfmaq_f32(vfmaq_f32(vmulq_f32(b.val[0], v_q), b.val[1], v_h), b.val[2], v_q)));
                const uint16x8_t u16 = vcombine_u16(
                    vqmovn_u32(vcvtnq_u32_f32(la)), vqmovn_u32(vcvtnq_u32_f32(lb)));
                vst1_u8(dst + x, vqmovn_u16(u16));
            }
#endif
            for (; x < w; ++x) {
                const float l = 0.25f * row[x * 3 + 0] + 0.50f * row[x * 3 + 1] + 0.25f * row[x * 3 + 2];
                dst[x] = uint8_t(std::clamp(int(std::lround(l * 255.0f)), 0, 255));
            }
        }
        // Radius-2 8-neighbor Census transform matching LocalMotion::build_census_level(L0, 2).
        static constexpr int ox[8] = {-2, 0, 2, -2, 2, -2, 0, 2};
        static constexpr int oy[8] = {-2, -2, -2, 0, 0, 2, 2, 2};
        for (int y = 0; y < h; ++y) {
            const uint8_t* r_up = luma.data() + size_t(std::max(0, y - 2)) * size_t(w);
            const uint8_t* r_md = luma.data() + size_t(y) * size_t(w);
            const uint8_t* r_dn = luma.data() + size_t(std::min(h - 1, y + 2)) * size_t(w);
            uint8_t* drow = census.data() + size_t(y) * size_t(w);
            for (int x = 0; x < w; ++x) {
                const int c = int(r_md[x]);
                uint8_t mask = 0;
                for (int k = 0; k < 8; ++k) {
                    const int nx = std::clamp(x + ox[k], 0, w - 1);
                    const uint8_t* rr = (oy[k] < 0) ? r_up : (oy[k] > 0 ? r_dn : r_md);
                    if (int(rr[nx]) > c) mask |= uint8_t(1u << k);
                }
                drow[x] = mask;
            }
        }
    }
};

// Identical 8x8 patch cost to LocalMotion::patch8_cost:
//   0.50 * Census Hamming + 0.35 * Zero-Mean Luma + 0.15 * Raw Luma.
inline float patch8_cost_aligned(const LumaCensus& a, const LumaCensus& b, int x0, int y0) {
    const int w = a.w;
    uint32_t cen_sum = 0;
    int sum_a = 0, sum_b = 0, raw_sum = 0;
    uint8_t abuf[64], bbuf[64];
#if HEXEN_MME_NEON
    uint16x8_t v_sum_a = vdupq_n_u16(0), v_sum_b = vdupq_n_u16(0), v_raw = vdupq_n_u16(0);
    for (int j = 0; j < 8; ++j) {
        const size_t off = size_t(y0 + j) * size_t(w) + size_t(x0);
        const uint8x8_t va = vld1_u8(a.luma.data() + off);
        const uint8x8_t vb = vld1_u8(b.luma.data() + off);
        vst1_u8(abuf + j * 8, va);
        vst1_u8(bbuf + j * 8, vb);
        v_sum_a = vaddw_u8(v_sum_a, va);
        v_sum_b = vaddw_u8(v_sum_b, vb);
        v_raw   = vaddw_u8(v_raw, vabd_u8(va, vb));
        cen_sum += vaddlv_u8(vcnt_u8(veor_u8(vld1_u8(a.census.data() + off), vld1_u8(b.census.data() + off))));
    }
    sum_a = int(vaddvq_u16(v_sum_a));
    sum_b = int(vaddvq_u16(v_sum_b));
    raw_sum = int(vaddvq_u16(v_raw));
#else
    for (int j = 0; j < 8; ++j) {
        const size_t off = size_t(y0 + j) * size_t(w) + size_t(x0);
        for (int i = 0; i < 8; ++i) {
            const uint8_t la = a.luma[off + i];
            const uint8_t lb = b.luma[off + i];
            abuf[j * 8 + i] = la;
            bbuf[j * 8 + i] = lb;
            sum_a += int(la);
            sum_b += int(lb);
            raw_sum += std::abs(int(la) - int(lb));
            cen_sum += uint32_t(__builtin_popcount(unsigned(a.census[off + i] ^ b.census[off + i])));
        }
    }
#endif
    const int mean_d = (sum_a - sum_b) / 64;
    int zm_acc = 0;
    for (int i = 0; i < 64; ++i) {
        zm_acc += std::abs(int(abuf[i]) - int(bbuf[i]) - mean_d);
    }
    const float cen_n = float(cen_sum) * (1.0f / 512.0f);
    const float zm_n  = float(zm_acc)  * (1.0f / (64.0f * 255.0f));
    const float raw_n = float(raw_sum) * (1.0f / (64.0f * 255.0f));
    return 0.50f * cen_n + 0.35f * zm_n + 0.15f * raw_n;
}

inline int age_bucket_index(double age_ms) {
    if (age_ms < 40.0) return 0;
    if (age_ms < 80.0) return 1;
    if (age_ms < 120.0) return 2;
    return 3;
}

inline bool is_occluded_sentinel_pixel(const float* p, const float* cur) {
    // Matches LocalMotion::build_multilayer() FB-occluded sentinel:
    //   prow[c] = (crow[c] > 0.5f) ? 0.0f : 1.0f  for all 3 channels.
    for (int c = 0; c < 3; ++c) {
        const float expect = (cur[c] > 0.5f) ? 0.0f : 1.0f;
        if (std::fabs(p[c] - expect) > 1e-4f) return false;
    }
    return true;
}

} // namespace detail

class Evaluator {
public:
    void reset(int sample_stride = 0) {
        stride_ = std::max(0, sample_stride);
        frame_counter_ = 0;
        samples_ = 0;
        gpu_flow_samples_ = 0;
        overall_ = {};
        for (auto& b : by_age_) b = {};
        eval_ms_.clear();
        eval_ms_sum_ = 0.0;
    }

    int stride() const { return stride_; }
    bool enabled() const { return stride_ > 0; }

    // Returns true on every Nth frame when enabled (1st, 1+N, ...).
    bool should_sample() {
        if (stride_ <= 0) return false;
        const uint64_t idx = frame_counter_++;
        return (idx % uint64_t(stride_)) == 0ull;
    }

    // Score one frame given:
    //   ref_rgb     : unwarped correction source frame (w * h * 3 floats)
    //   guide_row   : callable (int y) -> const float* returning CPU-warped source row y (w * 3 floats)
    //   cur_rgb     : current frame compact RGB (w * h * 3 floats)
    //   disp_x/y    : global displacement applied on top of guide_row
    //   accept      : alignment accepted flag
    //   ambient_only: alignment fell back to ambient-only (no spatial warp)
    //   age_ms      : correction age in milliseconds
    //   gpu_flow_rgba16f / flow_w / flow_h: optional 16x16 GPU flowOut RGBA16F residual (dx, dy)
    //                 added on top of (disp_x, disp_y) when Vulkan GPU flow/catch-up ran.
    template <class GuideRowFn>
    FrameScore evaluate(const float* ref_rgb, GuideRowFn&& guide_row, const float* cur_rgb,
                        int w, int h, float disp_x, float disp_y,
                        bool accept, bool ambient_only, double age_ms,
                        const uint16_t* gpu_flow_rgba16f = nullptr,
                        int flow_w = 0, int flow_h = 0) {
        FrameScore fs{};
        if (!ref_rgb || !cur_rgb || w < kTileSize || h < kTileSize) return fs;
        const auto t0 = std::chrono::steady_clock::now();

        const int cols = w / kTileSize;
        const int rows = h / kTileSize;
        const int stride3 = w * 3;
        const bool has_gpu_flow = (gpu_flow_rgba16f != nullptr && flow_w > 0 && flow_h > 0);
        if (has_gpu_flow) ++gpu_flow_samples_;

        // Build L0 luma + Census for ref and cur (matcher-independent still vs moving classification).
        ref_lc_.build_from_rgb(ref_rgb, w, h);
        cur_lc_.build_from_rgb(cur_rgb, w, h);

        // Materialize the final warped guide image + per-tile gave-up bitmap.
        const bool frame_gave_up = (!accept || ambient_only);
        tile_gave_up_.assign(size_t(cols) * size_t(rows), frame_gave_up ? uint8_t(1) : uint8_t(0));
        if (!frame_gave_up) {
            warped_rgb_.resize(size_t(w) * size_t(h) * 3u);
            // Fast path: cache row pointers once so bilinear sampling is O(1) without virtual calls.
            guide_rows_.resize(size_t(h));
            for (int y = 0; y < h; ++y) guide_rows_[size_t(y)] = guide_row(y);

            const bool zero_shift = (!has_gpu_flow && std::fabs(disp_x) < 1e-4f && std::fabs(disp_y) < 1e-4f);
            for (int ty = 0; ty < rows; ++ty) {
                const int py0 = ty * kTileSize;
                for (int tx = 0; tx < cols; ++tx) {
                    const int px0 = tx * kTileSize;
                    float fx = disp_x, fy = disp_y;
                    if (has_gpu_flow) {
                        // flowImg is either 16x16 tiles (r38/r39) or 8x8 tiles (r40 Step 3).
                        // Distinguish explicitly via ceil(w/8) vs ceil(w/16) so tiny or non-divisible
                        // dimensions never misclassify a 16x16 flow buffer as 8x8.
                        const int expected_w8  = (w + 7) / 8;
                        const int expected_w16 = (w + 15) / 16;
                        const int flow_ts = (flow_w == expected_w8 && flow_w != expected_w16)
                            ? 8 : ((flow_w > expected_w16) ? 8 : 16);
                        const int ftx = std::min(flow_w - 1, px0 / flow_ts);
                        const int fty = std::min(flow_h - 1, py0 / flow_ts);
                        const uint16_t* fp = gpu_flow_rgba16f + (size_t(fty) * size_t(flow_w) + size_t(ftx)) * 4u;
                        const float gdx = detail::fp16_to_f32(fp[0]);
                        const float gdy = detail::fp16_to_f32(fp[1]);
                        if (std::isfinite(gdx) && std::isfinite(gdy)) {
                            fx += gdx;
                            fy += gdy;
                        }
                    }

                    int bad_px = 0;
                    for (int j = 0; j < kTileSize; ++j) {
                        const int y = py0 + j;
                        float* dst = warped_rgb_.data() + size_t(y) * size_t(stride3) + size_t(px0) * 3u;
                        const float* crow = cur_rgb + size_t(y) * size_t(stride3) + size_t(px0) * 3u;
                        if (zero_shift) {
                            const float* src = guide_rows_[size_t(y)] + size_t(px0) * 3u;
                            std::memcpy(dst, src, size_t(kTileSize) * 3u * sizeof(float));
                            for (int i = 0; i < kTileSize; ++i) {
                                if (detail::is_occluded_sentinel_pixel(dst + i * 3, crow + i * 3)) ++bad_px;
                            }
                        } else {
                            const float sy = float(y) - fy;
                            const bool y_oob = (sy < 0.0f || sy > float(h - 1));
                            const float cy = std::clamp(sy, 0.0f, float(h - 1));
                            const int y0i = int(cy);
                            const int y1i = std::min(h - 1, y0i + 1);
                            const float wy = cy - float(y0i);
                            const float* r0 = guide_rows_[size_t(y0i)];
                            const float* r1 = guide_rows_[size_t(y1i)];
                            for (int i = 0; i < kTileSize; ++i) {
                                const float sx = float(px0 + i) - fx;
                                const bool oob = y_oob || (sx < 0.0f || sx > float(w - 1));
                                const float cx = std::clamp(sx, 0.0f, float(w - 1));
                                const int x0i = int(cx);
                                const int x1i = std::min(w - 1, x0i + 1);
                                const float wx = cx - float(x0i);
                                const float* p00 = r0 + size_t(x0i) * 3u;
                                const float* p10 = r0 + size_t(x1i) * 3u;
                                const float* p01 = r1 + size_t(x0i) * 3u;
                                const float* p11 = r1 + size_t(x1i) * 3u;
                                float* dp = dst + i * 3;
                                for (int c = 0; c < 3; ++c) {
                                    const float top = p00[c] + (p10[c] - p00[c]) * wx;
                                    const float bot = p01[c] + (p11[c] - p01[c]) * wx;
                                    dp[c] = top + (bot - top) * wy;
                                }
                                if (oob || detail::is_occluded_sentinel_pixel(dp, crow + i * 3)) ++bad_px;
                            }
                        }
                    }
                    if (bad_px >= 16) {
                        tile_gave_up_[size_t(ty) * size_t(cols) + size_t(tx)] = 1;
                    }
                }
            }
            warped_lc_.build_from_rgb(warped_rgb_.data(), w, h);
        }

        AgeBucket fb{};
        fb.frames = 1;
        for (int ty = 0; ty < rows; ++ty) {
            const int py = ty * kTileSize;
            for (int tx = 0; tx < cols; ++tx) {
                const int px = tx * kTileSize;
                const float zero_cost = detail::patch8_cost_aligned(ref_lc_, cur_lc_, px, py);
                const bool moving = (zero_cost >= kMovingZeroThresh);
                const bool gave_up = (tile_gave_up_[size_t(ty) * size_t(cols) + size_t(tx)] != 0);
                const float w_cost = gave_up ? 1.0f : detail::patch8_cost_aligned(warped_lc_, cur_lc_, px, py);
                const bool bad = gave_up || (w_cost >= kBadMatchThresh);

                ++fb.tiles_total;
                if (bad) ++fb.tiles_bad;
                if (gave_up) ++fb.tiles_gave_up;
                if (moving) {
                    ++fb.tiles_moving;
                    if (bad) ++fb.tiles_moving_bad;
                    if (gave_up) ++fb.tiles_moving_gave_up;
                    if (!gave_up) { fb.moving_cost_sum += double(w_cost); ++fb.moving_cost_cnt; }
                } else {
                    ++fb.tiles_still;
                    if (bad) ++fb.tiles_still_bad;
                    if (gave_up) ++fb.tiles_still_gave_up;
                    if (!gave_up) { fb.still_cost_sum += double(w_cost); ++fb.still_cost_cnt; }
                }
            }
        }

        const double dt_ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - t0).count();
        ++samples_;
        overall_.merge(fb);
        by_age_[size_t(detail::age_bucket_index(age_ms))].merge(fb);
        eval_ms_sum_ += dt_ms;
        if (eval_ms_.size() < 4096u) eval_ms_.push_back(dt_ms);

        fs.tiles_total          = fb.tiles_total;
        fs.tiles_bad            = fb.tiles_bad;
        fs.tiles_gave_up        = fb.tiles_gave_up;
        fs.tiles_moving         = fb.tiles_moving;
        fs.tiles_moving_bad     = fb.tiles_moving_bad;
        fs.tiles_moving_gave_up = fb.tiles_moving_gave_up;
        fs.tiles_still          = fb.tiles_still;
        fs.tiles_still_bad      = fb.tiles_still_bad;
        fs.tiles_still_gave_up  = fb.tiles_still_gave_up;
        fs.eval_ms              = dt_ms;
        return fs;
    }

    Summary summary() const {
        Summary s{};
        s.stride = stride_;
        s.samples = samples_;
        s.gpu_flow_samples = gpu_flow_samples_;
        s.overall = overall_;
        s.by_age = by_age_;
        if (!eval_ms_.empty()) {
            std::vector<double> tmp = eval_ms_;
            std::sort(tmp.begin(), tmp.end());
            auto pct = [&](double q) {
                const size_t idx = std::min(tmp.size() - 1, size_t(std::llround(double(tmp.size() - 1) * q)));
                return tmp[idx];
            };
            s.eval_ms_p50 = pct(0.50);
            s.eval_ms_p95 = pct(0.95);
            s.eval_ms_mean = eval_ms_sum_ / double(samples_);
        }
        return s;
    }

private:
    int stride_ = 0;
    uint64_t frame_counter_ = 0;
    uint64_t samples_ = 0;
    uint64_t gpu_flow_samples_ = 0;
    AgeBucket overall_{};
    std::array<AgeBucket, 4> by_age_{};
    std::vector<double> eval_ms_;
    double eval_ms_sum_ = 0.0;

    // Reusable scratch buffers (zero per-sample heap allocations after 1st sample).
    detail::LumaCensus ref_lc_;
    detail::LumaCensus cur_lc_;
    detail::LumaCensus warped_lc_;
    std::vector<float> warped_rgb_;
    std::vector<const float*> guide_rows_;
    std::vector<uint8_t> tile_gave_up_;
};

} // namespace hexen::motion_match_eval
