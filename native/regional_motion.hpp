#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <vector>
#ifdef __aarch64__
#include <arm_neon.h>
#endif

namespace hexen {
// No waiting. Expire a missing alignment input independently of slower
// inference. Only extend reuse when both regional checks are running.
inline float hybrid_age_weight(double age, double guide_age, double period, double work,
                               bool same_input, bool protected_motion) {
    if (!std::isfinite(age) || age<0 || !std::isfinite(guide_age) || guide_age<0 ||
        !std::isfinite(period) || !std::isfinite(work)) return 0;
    const double base=std::clamp(3.*period+45.,70.,160.);
    if (guide_age>base) return 0;
    if (same_input || age<=base) return 1;
    if (!protected_motion) return 0;
    // A result can be one producer period old on arrival and stay current
    // for a second period. Reserve two capture intervals for asynchronous I/O.
    const double limit=std::min(160., 2.*std::clamp(work,0.,60.)+2.*period+18.);
    if (age>=limit) return 0;
    return float(std::min(1., (limit-age)/std::min(16.,limit-base)));
}

// Distinguish a continuous camera pan/turn in the same scene from a true scene
// cut (menu open, dialogue cut, teleport, fade to black) using interior mean RGB
// and a coarse 16-bin luminance histogram (~20 us on 384x224).
inline bool is_continuous_scene(const float* ref, const float* cur, int w, int h) {
    if (!ref || !cur || w < 32 || h < 24) return false;
    const int mx = std::max(1, w / 10);
    const int my = std::max(1, h / 10);
    const int sx = std::max(1, (w - 2 * mx) / 48);
    const int sy = std::max(1, (h - 2 * my) / 28);
    float sum_a[3]{}, sum_b[3]{};
    uint32_t ha[16]{}, hb[16]{};
    uint32_t count = 0;
    for (int y = my; y < h - my; y += sy) {
        const float* ra = ref + size_t(y) * size_t(w) * 3;
        const float* rb = cur + size_t(y) * size_t(w) * 3;
        for (int x = mx; x < w - mx; x += sx) {
            const float* a = ra + size_t(x) * 3;
            const float* b = rb + size_t(x) * 3;
            const float la = 0.25f * a[0] + 0.50f * a[1] + 0.25f * a[2];
            const float lb = 0.25f * b[0] + 0.50f * b[1] + 0.25f * b[2];
            if (!std::isfinite(la) || !std::isfinite(lb)) return false;
            sum_a[0] += a[0]; sum_a[1] += a[1]; sum_a[2] += a[2];
            sum_b[0] += b[0]; sum_b[1] += b[1]; sum_b[2] += b[2];
            ++ha[std::clamp(int(la * 15.999f), 0, 15)];
            ++hb[std::clamp(int(lb * 15.999f), 0, 15)];
            ++count;
        }
    }
    if (count < 64) return false;
    const float inv = 1.0f / float(count);
    const float mean_l1 = std::fabs(sum_a[0] - sum_b[0]) * inv +
                          std::fabs(sum_a[1] - sum_b[1]) * inv +
                          std::fabs(sum_a[2] - sum_b[2]) * inv;
    if (mean_l1 > 0.22f) return false;
    float hist_l1 = 0.0f;
    for (int i = 0; i < 16; ++i) {
        hist_l1 += std::fabs(float(ha[i]) - float(hb[i])) * inv;
    }
    return hist_l1 < 0.48f;
}

// Continuous-scene Async age curve: preserves the exact hybrid_age_weight curve
// within normal latency, and holds a monotonically smooth ambient floor (never
// dipping toward 0 right before the limit and snapping back up to 0.72!) through
// longer inference / GPU contention spikes (e.g. 71-block Preset A) on continuous scenes.
inline float continuous_async_age_weight(double age, double guide_age, double period, double work,
                                         bool same_input, bool protected_motion, bool continuous_scene) {
    const float base_w = hybrid_age_weight(age, guide_age, period, work, same_input, protected_motion);
    if (!continuous_scene || !std::isfinite(age) || age < 0.0 ||
        !std::isfinite(guide_age) || guide_age < 0.0 || guide_age > 240.0) {
        return base_w;
    }
    const float floor_w = (age <= 340.0) ? 0.72f
                        : (age >= 450.0) ? 0.0f
                                         : float(0.72 * (450.0 - age) / 110.0);
    return std::max(base_w, floor_w);
}

// Display-only scratch in guide coordinates. The estimator and the mask
// never write to a published effect or advance neural history.
class RegionGuard {
    static constexpr int edge = 8;
    std::vector<unsigned char> keep;
    static float distance(const float* a, const float* b) {
        return std::abs(a[0] - b[0]) + std::abs(a[1] - b[1]) + std::abs(a[2] - b[2]);
    }

  public:
    int cleared = 0;
    // A localized reveal can dominate the ordinary global SAD. A second
    // chance requires coherent background support across the frame.
    static bool recover(const float* guide, const float* current, int w, int h, int& dx, int& dy) {
        if (!guide || !current || w < 96 || h < 64)
            return false;
        float best = 1e9f;
        int bx = 0, by = 0;
        // Try short displacements first so a good incumbent prunes the
        // remaining candidates early. Preserve left/up priority on ties.
        auto centered = [](int k) { return (k & 1) ? -(k + 1) / 2 : k / 2; };
        for (int ystep = 0; ystep <= 8; ++ystep)
            for (int xstep = 0; xstep <= 20; ++xstep) {
                const int i = centered(xstep), j = centered(ystep);
                float cost = .003f * (std::abs(i) + std::abs(j));
                for (int y = 10; y < h - 10 && cost <= best; y += 11)
                    for (int x = 12; x < w - 12; x += 11) {
                        float v = distance(guide + 3 * (y * w + x), current + 3 * ((y + j) * w + x + i));
                        if (!std::isfinite(v))
                            return false;
                        cost += std::min(v, .18f);
                    }
                if (cost < best || (cost == best && (j < by || (j == by && i < bx)))) {
                    best = cost;
                    bx = i;
                    by = j;
                }
            }
        int n = 0, hits = 0, bad = 0, texture = 0;
        int quadrants[4]{}, supported[4]{};
        for (int y = 8; y < h - 8; y += 4)
            for (int x = 12 + y % 3; x < w - 12; x += 4) {
                const auto a = guide + 3 * (y * w + x);
                float error = distance(a, current + 3 * ((y + by) * w + x + bx));
                int q = (x >= w / 2) + 2 * (y >= h / 2);
                ++n;
                ++quadrants[q];
                if (error < .10f) {
                    ++hits;
                    ++supported[q];
                    if (distance(a, a + 6) > .06f)
                        ++texture;
                }
                if (error > .35f)
                    ++bad;
            }
        // Reject ambiguous flat backgrounds, cuts and non-local disagreement.
        if (hits * 100 < n * 70 || bad * 100 > n * 21 || texture * 100 < n * 3)
            return false;
        for (int q = 0; q < 4; ++q)
            if (2 * supported[q] < quadrants[q])
                return false;
        dx = bx;
        dy = by;
        return true;
    }

    // A periodic edge can fool the first matcher even on an accepted pan.
    // Check a different lattice from both recovery passes. Require an
    // improvement in at least three quadrants before changing a usable fit.
    static bool refine(const float* guide, const float* current, int w, int h, int& dx, int& dy) {
        if (!guide || !current || w < 96 || h < 64 || dx < -20 || dx > 20 || dy < -20 || dy > 20)
            return false;
        auto score = [&](int u, int v, float* q) {
            int count = 0;
            float sum = 0;
            for (int y = 21; y < h - 20; y += 7)
                for (int x = 21 + y % 5; x < w - 20; x += 7) {
                    float d = distance(guide + 3 * (y * w + x), current + 3 * ((y + v) * w + x + u));
                    float err = std::min(d, .18f);
                    q[(x >= w / 2) + 2 * (y >= h / 2)] += err;
                    sum += err;
                    ++count;
                }
            return sum / count;
        };
        float base[4]{}, alt[4]{};
        float loss = score(dx, dy, base);
        if (!(loss > .012f)) return false;
        int bx = 0, by = 0;
        if (!recover(guide, current, w, h, bx, by) || (bx == dx && by == dy))
            return false;
        if (!(score(bx, by, alt) < .80f * loss)) return false;
        int wins = 0;
        for (int q = 0; q < 4; ++q)
            wins += alt[q] < .90f * base[q];
        if (wins < 3) return false;
        dx = bx;
        dy = by;
        return true;
    }

    // Estimate fractional displacement from the two sides of the clipped
    // error curve. Stagger the samples to avoid repeating texture phases.
    static bool phase(const float* guide, const float* current, int w, int h,
                      int dx, int dy, float& sx, float& sy) {
        if (!guide || !current || w < 96 || h < 64 || dx < -10 || dx > 10 || dy < -4 || dy > 4)
            return false;
        float c[5]{};
        const int offset[] = {0, -3, 3, -3*w, 3*w};
        int n = 0;
        for (int y = 9; y < h - 8; y += 5)
            for (int x = 13 + y % 3; x < w - 12; x += 5) {
                auto a = guide + 3 * (y * w + x);
                auto b = current + 3 * ((y + dy) * w + x + dx);
                for (int k = 0; k < 5; ++k)
                    c[k] += std::min(distance(a, b + offset[k]), .18f);
                ++n;
            }
        if (!(c[0] < .06f*n)) return false;
        if (c[0] == 0) {
            sx = sy = 0;
            return true;
        }
        auto fit = [&](float l, float r) {
            float rise = std::max(l,r)-c[0];
            if (!(rise > .008f*n && std::min(l,r) > .75f*c[0])) return 0.f;
            float step = std::clamp(.5f*(l-r)/rise,-.5f,.5f);
            return std::abs(step) > .12f ? step : 0.f;
        };
        if (std::max(c[1], c[2]) <= c[0]+.008f*n && std::max(c[3], c[4]) <= c[0]+.008f*n)
            return false;
        sx = fit(c[1], c[2]);
        sy = fit(c[3], c[4]);
        return true;
    }

    template <bool vector_rows=true, class Row>
    bool build(Row guide, const float* current, int w, int h, int dx, int dy) {
        if (!current || w <= 0 || h <= 0)
            return false;
        keep.assign(size_t(w) * h, 1);
        cleared = 0;
        for (int ty = 0; ty < h; ty += edge)
            for (int tx = 0; tx < w; tx += edge) {
                int x1 = std::min(w, tx + edge), y1 = std::min(h, ty + edge);
                int mismatch = 0;
#ifdef __aarch64__
                // A full interior tile has no border holes. Preserve the scalar
                // (|r|+|g|)+|b| order and count NaN as a mismatch.
                if constexpr (vector_rows) {
                    if (x1-tx==edge && tx+dx>=0 && x1+dx<=w && ty+dy>=0 && y1+dy<=h) {
                        uint32x4_t bad=vdupq_n_u32(0);
                        for (int y=ty;y<y1;++y) {
                            auto ref=guide(y)+3*tx;
                            auto cur=current+3*((y+dy)*w+tx+dx);
                            for (int offset:{0,12}) {
                                auto a=vld3q_f32(ref+offset), b=vld3q_f32(cur+offset);
                                auto rg=vaddq_f32(vabdq_f32(a.val[0],b.val[0]),vabdq_f32(a.val[1],b.val[1]));
                                auto rgb=vaddq_f32(rg,vabdq_f32(a.val[2],b.val[2]));
                                bad=vsubq_u32(bad,vmvnq_u32(vcltq_f32(rgb,vdupq_n_f32(.45f))));
                            }
                        }
                        if (5*vaddvq_u32(bad)>=unsigned(2*edge*(y1-ty))) {
                            for (int y=ty;y<y1;++y) std::fill_n(&keep[y*w+tx],edge,0);
                            cleared+=edge*(y1-ty);
                        }
                        continue;
                    }
                }
#endif
                for (int y = ty; y < y1; ++y) {
                    auto ref = guide(y);
                    for (int x = tx; x < x1; ++x) {
                        int u = x + dx, v = y + dy;
                        float d = (u < 0 || v < 0 || u >= w || v >= h)
                                      ? 3.f
                                      : distance(ref + 3 * x, current + 3 * (v * w + u));
                        if (!(d < .45f))
                            ++mismatch;
                        if (u < 0 || v < 0 || u >= w || v >= h)
                            keep[y * w + x] = 0;
                    }
                }
                const bool invalid = 5 * mismatch >= 2 * (x1 - tx) * (y1 - ty);
                for (int y = ty; y < y1; ++y)
                    for (int x = tx; x < x1; ++x) {
                        if (invalid)
                            keep[y * w + x] = 0;
                        cleared += !keep[y * w + x];
                    }
            }
        return cleared * 3 < w * h;
    }
    const std::vector<unsigned char>& visibility() const { return keep; }
    bool valid(size_t i) const { return i < keep.size() && keep[i]; }
#ifdef __aarch64__
    float16x4_t alpha(size_t i) const {
        float16x4_t a{};
        for (int k = 0; k < 4; ++k)
            a[k] = keep[i + k];
        return a;
    }
#endif
};
} // namespace hexen
