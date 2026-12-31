#pragma once
// Exact C++ CPU reference mirror of native/vk_apex_flow.comp (HexEn r39/r40).
// Shared by tests/motion_replay.cpp (offline real-clip replay) and
// tests/vk_flow_catchup_bench.cpp (bit/tile parity verification against real Adreno SPIR-V).

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace hexen::flow_cpu_ref {

inline uint16_t pack_fp16(float f) {
#if defined(__ARM_NEON) || defined(__aarch64__)
    __fp16 h = static_cast<__fp16>(f);
    uint16_t bits = 0;
    __builtin_memcpy(&bits, &h, 2);
    return bits;
#else
    uint32_t x = 0;
    __builtin_memcpy(&x, &f, 4);
    const uint32_t sign = (x >> 16) & 0x8000u;
    int exp = int((x >> 23) & 0xFFu) - 127 + 15;
    uint32_t mant = x & 0x7FFFFFu;
    if (exp <= 0) {
        if (exp < -10) return uint16_t(sign);
        mant |= 0x800000u;
        const int shift = 14 - exp;
        return uint16_t(sign | ((mant + (1u << (shift - 1))) >> shift));
    }
    if (exp >= 31) return uint16_t(sign | 0x7C00u);
    return uint16_t(sign | (uint32_t(exp) << 10) | ((mant + 0x1000u) >> 13));
#endif
}

struct FlowCpuConfig {
    bool step_guided = false;       // r39 Direct Step-Guided Flow (+-1 around chained GPU stepDelta)
    bool use_time_scale = false;    // r38 opt-in time scaling (kept OFF)
    float time_scale = 1.0f;
    int catchup_radius = 2;         // non-guided catch-up radius (2..6)
    int tile_size = 16;             // 16 (r38/r39) or 8 (r40 Step 3 experiment)
    int sample_spacing = 6;         // 3x3 patch sample spacing (6 for 16x16; 3/4/6 for 8x8)
    bool require_complete_chain = false; // r40 Step 2: suppress guided if needed_steps > max_steps or short history

    // Guided accept test parameters (defaults = r40 Step 2/3 still-safe vk_apex_flow.comp):
    float guided_ratio = 0.77f;         // best < initial * guided_ratio
    float guided_abs_margin = 0.020f;   // best < initial - guided_abs_margin
    float guided_max_cost = 1.15f;      // best < guided_max_cost
    bool guided_zero_step_veto = true;  // r40 Step 2: if stepDelta==(0,0), output (0,0) without +-1 jitter
    bool guided_subtile_zero_veto = true; // r40 Step 2 (16x16 only): veto dragging if any 8x8 sub-tile is (0,0)
    float guided_runner_margin = 0.0f;  // optional runner - best >= guided_runner_margin (0 = disabled)
    float guided_zero_margin_abs = 0.0f;// optional extra abs margin vs initial (0 = disabled)
    // Optional stricter test when tile already matches fairly well at zero motion (initial < low_init_thresh):
    float guided_low_init_thresh = 0.0f;
    float guided_low_init_ratio = 0.77f;
    float guided_low_init_margin = 0.020f;
    float guided_low_init_max_cost = 1.15f;
    float guided_still_floor = 0.05f;   // initial < guided_still_floor => instant still short-circuit
    bool guided_include_zero_in_runner = false; // track initial in runner-up margin if runner_margin > 0

    static FlowCpuConfig r39_legacy() {
        FlowCpuConfig c{};
        c.step_guided = true;
        c.guided_ratio = 0.85f;
        c.guided_abs_margin = 0.015f;
        c.guided_max_cost = 1.15f;
        c.guided_zero_step_veto = false;
        c.guided_subtile_zero_veto = false;
        return c;
    }
};

struct FlowCpuCounts {
    uint64_t still_tiles = 0;
    uint64_t moved_tiles = 0;
    uint64_t gave_up_tiles = 0;
    uint64_t catchup_wins = 0;
};

inline bool sample_guide_rgba(const float* guide_rgb, const float* guide_alpha,
                              int w, int h, int x, int y, float out[4]) {
    if (x < 0 || y < 0 || x >= w || y >= h) {
        out[0] = out[1] = out[2] = out[3] = 0.0f;
        return false;
    }
    const size_t p = size_t(y) * size_t(w) + size_t(x);
    out[0] = guide_rgb[p * 3u + 0u];
    out[1] = guide_rgb[p * 3u + 1u];
    out[2] = guide_rgb[p * 3u + 2u];
    out[3] = guide_alpha ? guide_alpha[p] : 1.0f;
    return true;
}

inline FlowCpuCounts run_vk_flow_shader_cpu(
    const float* cur_rgb, const float* guide_rgb, const float* guide_alpha,
    int w, int h, float disp_x, float disp_y,
    int step_count,
    const uint32_t* const step_tiles[4],
    const FlowCpuConfig& cfg,
    std::vector<uint16_t>& flow_rgba16f,
    int& flow_w, int& flow_h,
    int needed_steps_true = -1) {
    const int ts = (cfg.tile_size == 8) ? 8 : 16;
    const int spacing = std::max(1, cfg.sample_spacing);
    flow_w = (w + ts - 1) / ts;
    flow_h = (h + ts - 1) / ts;
    flow_rgba16f.assign(size_t(flow_w) * size_t(flow_h) * 4u, 0u);

    const int step_cols = (w + 7) / 8;
    const int step_rows = (h + 7) / 8;
    const int prior_x = int(std::lround(disp_x));
    const int prior_y = int(std::lround(disp_y));
    const int kHalf = 4;
    const int kSpan = 9;
    const int kCount = 81;
    const int kZeroIdx = 40;
    const int cRad = std::clamp(cfg.catchup_radius, 2, 6);
    const int cSpan = 2 * cRad + 1;
    const int cCount = cSpan * cSpan;

    const int clamped_steps = std::clamp(step_count, 0, 4);
    const bool chain_complete = (!cfg.require_complete_chain) ||
        (needed_steps_true < 0) ||
        (needed_steps_true >= 1 && needed_steps_true <= 4 && clamped_steps == needed_steps_true);
    const bool eff_guided = cfg.step_guided && chain_complete;

    FlowCpuCounts counts{};

    for (int ty = 0; ty < flow_h; ++ty) {
        for (int tx = 0; tx < flow_w; ++tx) {
            const int half_t = ts / 2;
            const int cx = std::min(tx * ts + half_t, std::max(0, w - (spacing + 1)));
            const int cy = std::min(ty * ts + half_t, std::max(0, h - (spacing + 1)));

            float nowP[9][3];
            int spx[9], spy[9];
            for (int j = 0; j < 9; ++j) {
                const int px = std::clamp(cx + (j % 3 - 1) * spacing, 0, w - 1);
                const int py = std::clamp(cy + (j / 3 - 1) * spacing, 0, h - 1);
                spx[j] = px;
                spy[j] = py;
                const size_t idx = (size_t(py) * size_t(w) + size_t(px)) * 3u;
                nowP[j][0] = cur_rgb[idx + 0];
                nowP[j][1] = cur_rgb[idx + 1];
                nowP[j][2] = cur_rgb[idx + 2];
            }

            // Evaluate (0,0) first (exact vk_apex_flow.comp order).
            float initial = 0.0f;
            for (int j = 0; j < 9; ++j) {
                float ref[4];
                sample_guide_rgba(guide_rgb, guide_alpha, w, h, spx[j] - prior_x, spy[j] - prior_y, ref);
                const float err = std::fabs(nowP[j][0] - ref[0]) +
                                  std::fabs(nowP[j][1] - ref[1]) +
                                  std::fabs(nowP[j][2] - ref[2]);
                initial += (ref[3] > 0.5f) ? std::min(0.25f, err) : 0.25f;
            }

            const bool is_still = (initial < cfg.guided_still_floor);
            if (is_still) {
                ++counts.still_tiles;
                continue;
            }

            bool handled_direct = false;
            bool won_catchup = false;
            float best = initial;
            float runner = 1e4f;
            int chosen_x = 0, chosen_y = 0;

            // Chain 1..4 GPU short steps backwards from drawn frame -> aligned frame.
            bool step_ok = false;
            bool sub_has_zero = false;
            int step_dx = 0, step_dy = 0;
            if (clamped_steps > 0 && step_tiles && step_tiles[0]) {
                int pos_x = cx, pos_y = cy;
                step_ok = true;

                uint32_t bestP0 = 0u;
                uint32_t bestC0 = 0xFFFFFFFFu;
                if (ts == 8) {
                    const int rx = std::clamp(tx, 0, step_cols - 1);
                    const int ry = std::clamp(ty, 0, step_rows - 1);
                    const uint32_t p = step_tiles[0][size_t(ry) * size_t(step_cols) + size_t(rx)];
                    if (((p >> 16u) & 1u) != 0u) {
                        bestP0 = p;
                        bestC0 = (p >> 17u) & 0x7FFFu;
                    }
                } else {
                    const int sub_x = std::clamp(tx * 2, 0, step_cols - 1);
                    const int sub_y = std::clamp(ty * 2, 0, step_rows - 1);
                    for (int sy = 0; sy < 2; ++sy) {
                        const int ry = std::min(sub_y + sy, step_rows - 1);
                        for (int sx = 0; sx < 2; ++sx) {
                            const int rx = std::min(sub_x + sx, step_cols - 1);
                            const uint32_t p = step_tiles[0][size_t(ry) * size_t(step_cols) + size_t(rx)];
                            if (((p >> 16u) & 1u) != 0u) {
                                if ((p & 0xFFFFu) == 0u) sub_has_zero = true;
                                const uint32_t c = (p >> 17u) & 0x7FFFu;
                                if (c < bestC0) { bestC0 = c; bestP0 = p; }
                            }
                        }
                    }
                }
                if (bestC0 == 0xFFFFFFFFu) {
                    step_ok = false;
                } else {
                    int vx0 = int(int8_t(bestP0 & 0xFFu));
                    int vy0 = int(int8_t((bestP0 >> 8u) & 0xFFu));
                    if (cfg.use_time_scale && clamped_steps == 1) {
                        vx0 = int(std::lround(float(vx0) * cfg.time_scale));
                        vy0 = int(std::lround(float(vy0) * cfg.time_scale));
                    }
                    pos_x -= vx0;
                    pos_y -= vy0;
                    if (pos_x < 0 || pos_y < 0 || pos_x >= w || pos_y >= h) step_ok = false;
                }

                for (int s = 1; s < clamped_steps && step_ok; ++s) {
                    if (!step_tiles[s]) { step_ok = false; break; }
                    const int stx = std::clamp(pos_x / 8, 0, step_cols - 1);
                    const int sty = std::clamp(pos_y / 8, 0, step_rows - 1);
                    const uint32_t pk = step_tiles[s][size_t(sty) * size_t(step_cols) + size_t(stx)];
                    if (((pk >> 16u) & 1u) == 0u) {
                        step_ok = false;
                    } else {
                        int vxk = int(int8_t(pk & 0xFFu));
                        int vyk = int(int8_t((pk >> 8u) & 0xFFu));
                        if (cfg.use_time_scale && s == 1 && clamped_steps == 2) {
                            vxk = int(std::lround(float(vxk) * cfg.time_scale));
                            vyk = int(std::lround(float(vyk) * cfg.time_scale));
                        }
                        pos_x -= vxk;
                        pos_y -= vyk;
                        if (pos_x < 0 || pos_y < 0 || pos_x >= w || pos_y >= h) step_ok = false;
                    }
                }
                step_dx = cx - pos_x;
                step_dy = cy - pos_y;
            }

            // r39/r40 Direct Step-Guided fast path (+-1 around chained GPU stepDelta).
            if (eff_guided && step_ok) {
                handled_direct = true;
                float g_runner = cfg.guided_include_zero_in_runner ? initial : 1e4f;
                const bool veto_still =
                    (cfg.guided_subtile_zero_veto && ts == 16 && sub_has_zero) ||
                    (cfg.guided_zero_step_veto && step_dx == 0 && step_dy == 0);
                if (!veto_still) {
                    for (int k = 0; k < 9; ++k) {
                        const int d2x = (k % 3) - 1;
                        const int d2y = (k / 3) - 1;
                        const int dx = step_dx + d2x;
                        const int dy = step_dy + d2y;
                        if (dx == 0 && dy == 0) continue;
                        float cost = 0.0f;
                        for (int j = 0; j < 9; ++j) {
                            float ref[4];
                            sample_guide_rgba(guide_rgb, guide_alpha, w, h,
                                              spx[j] - prior_x - dx, spy[j] - prior_y - dy, ref);
                            const float err = std::fabs(nowP[j][0] - ref[0]) +
                                              std::fabs(nowP[j][1] - ref[1]) +
                                              std::fabs(nowP[j][2] - ref[2]);
                            cost += (ref[3] > 0.5f) ? std::min(0.25f, err) : 0.25f;
                        }
                        cost += 0.008f * float(std::abs(d2x) + std::abs(d2y));
                        if (cost < best) {
                            g_runner = best;
                            best = cost;
                            chosen_x = dx;
                            chosen_y = dy;
                            won_catchup = true;
                        } else {
                            g_runner = std::min(g_runner, cost);
                        }
                    }
                }

                float ratio = cfg.guided_ratio;
                float margin = std::max(cfg.guided_abs_margin, cfg.guided_zero_margin_abs);
                float max_cost = cfg.guided_max_cost;
                if (cfg.guided_low_init_thresh > 0.0f && initial < cfg.guided_low_init_thresh) {
                    ratio = cfg.guided_low_init_ratio;
                    margin = cfg.guided_low_init_margin;
                    max_cost = cfg.guided_low_init_max_cost;
                }
                const float req = std::min(initial * ratio, initial - margin);
                const bool runner_ok = (cfg.guided_runner_margin <= 0.0f) ||
                                       ((g_runner - best) >= cfg.guided_runner_margin);
                if ((chosen_x != 0 || chosen_y != 0) && best < req && best < max_cost && runner_ok) {
                    const float out_dx = float(prior_x + chosen_x) - disp_x;
                    const float out_dy = float(prior_y + chosen_y) - disp_y;
                    const size_t fi = (size_t(ty) * size_t(flow_w) + size_t(tx)) * 4u;
                    flow_rgba16f[fi + 0] = pack_fp16(out_dx);
                    flow_rgba16f[fi + 1] = pack_fp16(out_dy);
                    ++counts.moved_tiles;
                    if (won_catchup) ++counts.catchup_wins;
                } else {
                    ++counts.gave_up_tiles;
                }
            }

            if (!handled_direct) {
                for (int i = 0; i < kCount; ++i) {
                    if (i == kZeroIdx) continue;
                    const int dx = (i % kSpan) - kHalf;
                    const int dy = (i / kSpan) - kHalf;
                    float cost = 0.0f;
                    for (int j = 0; j < 9; ++j) {
                        float ref[4];
                        sample_guide_rgba(guide_rgb, guide_alpha, w, h,
                                          spx[j] - prior_x - dx, spy[j] - prior_y - dy, ref);
                        const float err = std::fabs(nowP[j][0] - ref[0]) +
                                          std::fabs(nowP[j][1] - ref[1]) +
                                          std::fabs(nowP[j][2] - ref[2]);
                        cost += (ref[3] > 0.5f) ? std::min(0.25f, err) : 0.25f;
                    }
                    cost += 0.012f * float(std::abs(dx) + std::abs(dy));
                    if (cost < best) {
                        runner = best;
                        best = cost;
                        chosen_x = dx;
                        chosen_y = dy;
                    } else {
                        runner = std::min(runner, cost);
                    }
                }

                const int min_mag = std::max(0, kHalf - cRad);
                if (!eff_guided && step_ok && (std::abs(step_dx) > min_mag || std::abs(step_dy) > min_mag)) {
                    for (int k = 0; k < cCount; ++k) {
                        const int d2x = (k % cSpan) - cRad;
                        const int d2y = (k / cSpan) - cRad;
                        const int dx = step_dx + d2x;
                        const int dy = step_dy + d2y;
                        if (std::abs(dx) <= kHalf && std::abs(dy) <= kHalf) continue;
                        float cost = 0.0f;
                        for (int j = 0; j < 9; ++j) {
                            float ref[4];
                            sample_guide_rgba(guide_rgb, guide_alpha, w, h,
                                              spx[j] - prior_x - dx, spy[j] - prior_y - dy, ref);
                            const float err = std::fabs(nowP[j][0] - ref[0]) +
                                              std::fabs(nowP[j][1] - ref[1]) +
                                              std::fabs(nowP[j][2] - ref[2]);
                            cost += (ref[3] > 0.5f) ? std::min(0.25f, err) : 0.25f;
                        }
                        cost += 0.012f * float(std::abs(d2x) + std::abs(d2y));
                        if (cost < best) {
                            runner = best;
                            best = cost;
                            chosen_x = dx;
                            chosen_y = dy;
                            won_catchup = true;
                        } else {
                            runner = std::min(runner, cost);
                        }
                    }
                }

                if (best >= 0.77f * initial || best > 0.82f || (runner - best) < 0.020f) {
                    ++counts.gave_up_tiles;
                } else {
                    const float out_dx = float(prior_x + chosen_x) - disp_x;
                    const float out_dy = float(prior_y + chosen_y) - disp_y;
                    const size_t fi = (size_t(ty) * size_t(flow_w) + size_t(tx)) * 4u;
                    flow_rgba16f[fi + 0] = pack_fp16(out_dx);
                    flow_rgba16f[fi + 1] = pack_fp16(out_dy);
                    ++counts.moved_tiles;
                    if (won_catchup) ++counts.catchup_wins;
                }
            }
        }
    }
    return counts;
}

} // namespace hexen::flow_cpu_ref
