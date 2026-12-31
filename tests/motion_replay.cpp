// Offline Real-Frame & Synthetic Motion Catch-Up Replay Tool (HexEn r38 Steps 1 & 2).
//
// Runs the REAL shipping CpuShortStepMatcher, StepChainHistory, exact C++ mirror of
// vk_apex_flow.comp catch-up logic, and the REAL hexen::motion_match_eval::Evaluator
// on either:
//   --self-test             Generated textured scenes (steady uneven dt, accel/decel + stops,
//                           and .hxmclip binary round-trip verification)
//   --clip <path.hxmclip>   Recorded real game compact proxy clips (local git-ignored results/)
//
// Modes compared on identical frames and identical tiles:
//   shed_only               No catch-up (primary [-4..+4] GPU flow refine only)
//   r37_unscaled            Lagged CPU step, unscaled 1..2 steps, radius=2 (exact r37 behavior)
//   time_scaled_c15..c30    Single CPU step scaled by clamp(dt_gap/dt_step, 0, max_scale), radius=2
//   exact_plus_scaled       Exact measured step(aligned->aligned+1) when available + scaled extrap
//   time_scaled_r4 / _r6    Time-scaled catch-up with wider search radius 4 and 6
//   measured_drawn          Realistic best reference: step measured directly on drawn frame t
//   gpu_flow_noshed         GPU flow ON / shedding OFF reference (zero worker lag, exact GPU steps)

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include "flow_steps.hpp"
#include "motion_clip.hpp"
#include "motion_match_eval.hpp"

namespace {

using namespace hexen::flow_steps;
using namespace hexen::motion_clip;
using namespace hexen::motion_match_eval;

enum class CatchupMode {
    ShedOnly,
    R37Unscaled,
    TimeScaled,
    ExactPlusScaled,
    MeasuredDrawn,
    GpuFlowNoShed,
};

struct ModeConfig {
    std::string name;
    CatchupMode mode = CatchupMode::ShedOnly;
    int radius = 2;
    float max_scale = 2.5f;
};

struct ReplayStats {
    std::string name;
    Summary eval{};
    uint64_t frames_evaluated = 0;
    uint64_t catchup_wins = 0;
    uint64_t steps_guessed = 0;
    uint64_t steps_too_old = 0;
    double step_age_sum_ms = 0.0;
};

// Bilinear sample RGB F32 image with zero outside bounds (matching guideAt / alpha=0 outside).
inline bool sample_guide(const float* guide_rgb, int w, int h, int x, int y, float out[3]) {
    if (x < 0 || y < 0 || x >= w || y >= h) {
        out[0] = out[1] = out[2] = 0.0f;
        return false;
    }
    const size_t idx = (size_t(y) * size_t(w) + size_t(x)) * 3u;
    out[0] = guide_rgb[idx + 0];
    out[1] = guide_rgb[idx + 1];
    out[2] = guide_rgb[idx + 2];
    return true;
}

// Warp ref_rgb using a ChainField (or global dx,dy) to construct the CPU-aligned guide image
// on frame `aligned_seq`, matching LiveHybrid's guide warp before GPU flow runs on frame `draw_seq`.
void build_cpu_aligned_guide(const float* ref_rgb, int w, int h,
                             const ChainField* chain, float global_dx, float global_dy,
                             std::vector<float>& guide_out) {
    guide_out.resize(size_t(w) * size_t(h) * 3u);
    const int cols = (w + 7) / 8;
    const int rows = (h + 7) / 8;
    for (int y = 0; y < h; ++y) {
        const int ty = std::min(rows - 1, y / 8);
        for (int x = 0; x < w; ++x) {
            float sx_off = global_dx;
            float sy_off = global_dy;
            if (chain && chain->cols == cols && chain->rows == rows &&
                chain->valid.size() == size_t(cols) * size_t(rows)) {
                const int tx = std::min(cols - 1, x / 8);
                const size_t ti = size_t(ty) * size_t(cols) + size_t(tx);
                if (chain->valid[ti]) {
                    sx_off = chain->dx[ti];
                    sy_off = chain->dy[ti];
                }
            }
            const float fx = float(x) - sx_off;
            const float fy = float(y) - sy_off;
            const int x0 = std::clamp(int(std::floor(fx)), 0, w - 1);
            const int y0 = std::clamp(int(std::floor(fy)), 0, h - 1);
            const int x1 = std::min(w - 1, x0 + 1);
            const int y1 = std::min(h - 1, y0 + 1);
            const float ax = std::clamp(fx - float(x0), 0.0f, 1.0f);
            const float ay = std::clamp(fy - float(y0), 0.0f, 1.0f);
            const size_t i00 = (size_t(y0) * size_t(w) + size_t(x0)) * 3u;
            const size_t i10 = (size_t(y0) * size_t(w) + size_t(x1)) * 3u;
            const size_t i01 = (size_t(y1) * size_t(w) + size_t(x0)) * 3u;
            const size_t i11 = (size_t(y1) * size_t(w) + size_t(x1)) * 3u;
            float* dst = guide_out.data() + (size_t(y) * size_t(w) + size_t(x)) * 3u;
            for (int c = 0; c < 3; ++c) {
                const float top = ref_rgb[i00 + c] * (1.0f - ax) + ref_rgb[i10 + c] * ax;
                const float bot = ref_rgb[i01 + c] * (1.0f - ax) + ref_rgb[i11 + c] * ax;
                dst[c] = top * (1.0f - ay) + bot * ay;
            }
        }
    }
}

// Exact C++ mirror of native/vk_apex_flow.comp (including primary [-4..+4] search,
// catch-up candidate synthesis, deduplication, and uniqueness/cost gave-up gate).
// Writes flow_rgba16f (16x16 tiles, 4 FP16 channels/tile with outDelta in RG).
uint64_t run_vk_flow_shader_cpu(const float* cur_rgb, const float* guide_rgb,
                                int w, int h, float disp_x, float disp_y,
                                int step_count,
                                const uint32_t* step_tiles0, const uint32_t* step_tiles1,
                                bool use_time_scale, float time_scale,
                                int catchup_radius,
                                std::vector<uint16_t>& flow_rgba16f,
                                int& flow_w, int& flow_h) {
    flow_w = (w + 15) / 16;
    flow_h = (h + 15) / 16;
    flow_rgba16f.assign(size_t(flow_w) * size_t(flow_h) * 4u, 0u);
    const int step_cols = (w + 7) / 8;
    const int step_rows = (h + 7) / 8;
    const int prior_x = int(std::lround(disp_x));
    const int prior_y = int(std::lround(disp_y));
    const int kHalf = 4;
    const int kSpan = 9;
    const int kCount = 81;
    const int kZeroIdx = 40;
    const int cRad = std::clamp(catchup_radius, 2, 6);
    const int cSpan = 2 * cRad + 1;
    const int cCount = cSpan * cSpan;
    uint64_t catchup_wins = 0;

    for (int ty = 0; ty < flow_h; ++ty) {
        for (int tx = 0; tx < flow_w; ++tx) {
            const int cx = std::min(tx * 16 + 8, w - 7);
            const int cy = std::min(ty * 16 + 8, h - 7);
            float nowP[9][3];
            int spx[9], spy[9];
            for (int j = 0; j < 9; ++j) {
                const int px = std::clamp(cx + (j % 3 - 1) * 6, 0, w - 1);
                const int py = std::clamp(cy + (j / 3 - 1) * 6, 0, h - 1);
                spx[j] = px;
                spy[j] = py;
                const size_t idx = (size_t(py) * size_t(w) + size_t(px)) * 3u;
                nowP[j][0] = cur_rgb[idx + 0];
                nowP[j][1] = cur_rgb[idx + 1];
                nowP[j][2] = cur_rgb[idx + 2];
            }

            float best = 1e4f;
            float runner = 1e4f;
            float initial = 0.0f;
            int chosen_x = 0, chosen_y = 0;
            bool is_still = false;
            bool won_catchup = false;

            for (int i = -1; i < kCount; ++i) {
                if (i == kZeroIdx) continue;
                const int dx = (i < 0) ? 0 : (i % kSpan - kHalf);
                const int dy = (i < 0) ? 0 : (i / kSpan - kHalf);
                float cost = 0.0f;
                for (int j = 0; j < 9; ++j) {
                    float ref[3];
                    const bool ok = sample_guide(guide_rgb, w, h, spx[j] - prior_x - dx, spy[j] - prior_y - dy, ref);
                    if (ok) {
                        const float err = std::fabs(nowP[j][0] - ref[0]) +
                                          std::fabs(nowP[j][1] - ref[1]) +
                                          std::fabs(nowP[j][2] - ref[2]);
                        cost += std::min(0.25f, err);
                    } else {
                        cost += 0.25f;
                    }
                }
                if (i < 0) {
                    initial = cost;
                    if (cost < 0.05f) {
                        is_still = true;
                        break;
                    }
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

            if (!is_still && step_count > 0 && step_tiles0) {
                int pos_x = cx, pos_y = cy;
                bool step_ok = true;
                const int sub_x = std::clamp(tx * 2, 0, step_cols - 1);
                const int sub_y = std::clamp(ty * 2, 0, step_rows - 1);
                uint32_t bestP0 = 0u;
                uint32_t bestC0 = 0xFFFFFFFFu;
                for (int sy = 0; sy < 2; ++sy) {
                    const int ry = std::min(sub_y + sy, step_rows - 1);
                    for (int sx = 0; sx < 2; ++sx) {
                        const int rx = std::min(sub_x + sx, step_cols - 1);
                        const uint32_t p = step_tiles0[size_t(ry) * size_t(step_cols) + size_t(rx)];
                        if (((p >> 16u) & 1u) != 0u) {
                            const uint32_t c = (p >> 17u) & 0x7FFFu;
                            if (c < bestC0) { bestC0 = c; bestP0 = p; }
                        }
                    }
                }
                if (bestC0 == 0xFFFFFFFFu) {
                    step_ok = false;
                } else {
                    const int8_t raw_x0 = int8_t(bestP0 & 0xFFu);
                    const int8_t raw_y0 = int8_t((bestP0 >> 8u) & 0xFFu);
                    int vx0 = int(raw_x0);
                    int vy0 = int(raw_y0);
                    if (use_time_scale && step_count == 1) {
                        vx0 = int(std::lround(float(raw_x0) * time_scale));
                        vy0 = int(std::lround(float(raw_y0) * time_scale));
                    }
                    pos_x -= vx0;
                    pos_y -= vy0;
                    if (pos_x < 0 || pos_y < 0 || pos_x >= w || pos_y >= h) step_ok = false;
                }

                if (step_ok && step_count == 2 && step_tiles1) {
                    const int st1x = std::clamp(pos_x / 8, 0, step_cols - 1);
                    const int st1y = std::clamp(pos_y / 8, 0, step_rows - 1);
                    const uint32_t p1 = step_tiles1[size_t(st1y) * size_t(step_cols) + size_t(st1x)];
                    if (((p1 >> 16u) & 1u) == 0u) {
                        step_ok = false;
                    } else {
                        const int8_t raw_x1 = int8_t(p1 & 0xFFu);
                        const int8_t raw_y1 = int8_t((p1 >> 8u) & 0xFFu);
                        int vx1 = int(raw_x1);
                        int vy1 = int(raw_y1);
                        if (use_time_scale) {
                            vx1 = int(std::lround(float(raw_x1) * time_scale));
                            vy1 = int(std::lround(float(raw_y1) * time_scale));
                        }
                        pos_x -= vx1;
                        pos_y -= vy1;
                        if (pos_x < 0 || pos_y < 0 || pos_x >= w || pos_y >= h) step_ok = false;
                    }
                }

                const int step_dx = cx - pos_x;
                const int step_dy = cy - pos_y;
                if (step_ok && (std::abs(step_dx) > (kHalf - cRad) || std::abs(step_dy) > (kHalf - cRad))) {
                    for (int k = 0; k < cCount; ++k) {
                        const int d2x = (k % cSpan) - cRad;
                        const int d2y = (k / cSpan) - cRad;
                        const int dx = step_dx + d2x;
                        const int dy = step_dy + d2y;
                        if (std::abs(dx) <= kHalf && std::abs(dy) <= kHalf) continue;
                        float cost = 0.0f;
                        for (int j = 0; j < 9; ++j) {
                            float ref[3];
                            const bool ok = sample_guide(guide_rgb, w, h, spx[j] - prior_x - dx, spy[j] - prior_y - dy, ref);
                            if (ok) {
                                const float err = std::fabs(nowP[j][0] - ref[0]) +
                                                  std::fabs(nowP[j][1] - ref[1]) +
                                                  std::fabs(nowP[j][2] - ref[2]);
                                cost += std::min(0.25f, err);
                            } else {
                                cost += 0.25f;
                            }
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
            }

            if (!is_still) {
                const bool gave_up = (best >= 0.77f * initial || best > 0.82f || (runner - best) < 0.020f);
                if (!gave_up) {
                    const float out_dx = float(prior_x + chosen_x) - disp_x;
                    const float out_dy = float(prior_y + chosen_y) - disp_y;
                    const size_t fi = (size_t(ty) * size_t(flow_w) + size_t(tx)) * 4u;
                    flow_rgba16f[fi + 0] = f32_to_fp16(out_dx);
                    flow_rgba16f[fi + 1] = f32_to_fp16(out_dy);
                    if (won_catchup) ++catchup_wins;
                }
            }
        }
    }
    return catchup_wins;
}

// Compute all consecutive real CpuShortStepMatcher steps across a LoadedClip's proxies.
std::vector<StepResult> precompute_consecutive_steps(const LoadedClip& clip) {
    const int w = int(clip.grid_w);
    const int h = int(clip.grid_h);
    std::vector<StepResult> steps(clip.proxies.size());
    CpuShortStepMatcher matcher;
    LumaPyramid prev_pyr, cur_pyr;
    bool has_prev = false;
    bool has_last_step = false;
    StepResult last_step;

    for (size_t i = 0; i < clip.proxies.size(); ++i) {
        const auto& p = clip.proxies[i];
        const auto f32 = p.to_f32();
        cur_pyr.build_from_rgb32f(f32.data(), w, h);
        if (has_prev && !p.meta.is_cut &&
            (p.meta.capture_ms - clip.proxies[i - 1].meta.capture_ms) <= StepChainHistory::kMaxGapMs &&
            p.meta.capture_ms >= clip.proxies[i - 1].meta.capture_ms) {
            StepResult res;
            matcher.compute(prev_pyr, cur_pyr, has_last_step ? &last_step : nullptr, res);
            res.from_frame = clip.proxies[i - 1].meta.seq;
            res.to_frame = p.meta.seq;
            res.from_ms = clip.proxies[i - 1].meta.capture_ms;
            res.to_ms = p.meta.capture_ms;
            const size_t n = res.tiles.size();
            if (n > 0 && res.accepted_tiles * 5u < uint32_t(n)) {
                has_last_step = false;
            } else {
                last_step = res;
                has_last_step = true;
            }
            steps[i] = std::move(res);
        } else {
            has_last_step = false;
        }
        prev_pyr = std::move(cur_pyr);
        has_prev = true;
    }
    return steps;
}

ReplayStats replay_mode(const LoadedClip& clip,
                        const std::vector<std::vector<float>>& proxies_f32,
                        const std::vector<StepResult>& consec_steps,
                        const ModeConfig& cfg,
                        int sample_stride = 1) {
    const int w = int(clip.grid_w);
    const int h = int(clip.grid_h);
    ReplayStats st{};
    st.name = cfg.name;
    Evaluator eval;
    eval.reset(std::max(1, sample_stride));

    // Build StepChainHistory progressively up to each draw's available frame.
    StepChainHistory history;
    size_t ingested_up_to = 0;
    CpuShortStepMatcher direct_matcher;
    LumaPyramid pyr_a, pyr_b;
    std::vector<float> guide_rgb;
    std::vector<uint16_t> flow_rgba16f;
    ChainField chain_field;

    // If the clip has no explicit DrawMeta records, synthesize a realistic 1-frame-lag Async schedule.
    std::vector<DrawMeta> draws = clip.draws;
    if (draws.empty() && clip.proxies.size() >= 6) {
        for (size_t i = 3; i < clip.proxies.size(); ++i) {
            DrawMeta dm{};
            const size_t corr_i = (i >= 4) ? (i - 2) : 0;
            const size_t aln_i = i - 1;
            dm.draw_seq = clip.proxies[i].meta.seq;
            dm.aligned_seq = clip.proxies[aln_i].meta.seq;
            dm.corr_seq = clip.proxies[corr_i].meta.seq;
            dm.draw_ms = clip.proxies[i].meta.capture_ms;
            dm.aligned_ms = clip.proxies[aln_i].meta.capture_ms;
            dm.corr_ms = clip.proxies[corr_i].meta.capture_ms;
            if (aln_i >= 1) {
                dm.step_from_seq = clip.proxies[aln_i - 1].meta.seq;
                dm.step_to_seq = clip.proxies[aln_i].meta.seq;
                dm.step_from_ms = clip.proxies[aln_i - 1].meta.capture_ms;
                dm.step_to_ms = clip.proxies[aln_i].meta.capture_ms;
            }
            dm.catchup_steps = 1;
            dm.flags = 1u;
            draws.push_back(dm);
        }
    }

    for (const auto& dm : draws) {
        if ((dm.flags & 1u) == 0u || (dm.flags & 2u) != 0u) continue; // skip unaccepted / ambient-only
        auto it_draw = clip.seq_to_proxy.find(dm.draw_seq);
        auto it_aln = clip.seq_to_proxy.find(dm.aligned_seq);
        if (it_draw == clip.seq_to_proxy.end() || it_aln == clip.seq_to_proxy.end()) continue;
        const size_t draw_idx = it_draw->second;
        const size_t aln_idx = it_aln->second;

        size_t corr_idx = SIZE_MAX;
        if (dm.corr_seq > 0) {
            auto it_c = clip.seq_to_proxy.find(dm.corr_seq);
            if (it_c != clip.seq_to_proxy.end()) corr_idx = it_c->second;
        }
        if (corr_idx == SIZE_MAX) {
            const auto* cp = clip.find_proxy_by_time(dm.corr_ms, 3.0);
            if (cp) corr_idx = clip.seq_to_proxy.at(cp->meta.seq);
        }
        if (corr_idx == SIZE_MAX || corr_idx > aln_idx || aln_idx > draw_idx) continue;

        // Ingest steps up to the frame available in this mode:
        // - GpuFlowNoShed: GPU flow steps are ready through draw_idx-1 (and draw_idx for catch-up)
        // - CPU-step modes: background worker has steps through aln_idx (or aln_idx-1 if lag)
        const size_t target_ingest = (cfg.mode == CatchupMode::GpuFlowNoShed)
            ? draw_idx
            : aln_idx;
        while (ingested_up_to <= target_ingest && ingested_up_to < consec_steps.size()) {
            const auto& sr = consec_steps[ingested_up_to];
            if (!sr.tiles.empty()) {
                history.ingest_gpu_step(sr.width, sr.height, sr.from_frame, sr.to_frame,
                                        sr.from_ms, sr.to_ms, sr.tiles.data(), uint32_t(sr.tiles.size()));
            }
            ++ingested_up_to;
        }

        // Build CPU-aligned guide from corr_idx -> aln_idx using real StepChainHistory.
        const bool chain_ok = (corr_idx < aln_idx) &&
            history.build_chain_by_time(clip.proxies[corr_idx].meta.capture_ms,
                                        clip.proxies[aln_idx].meta.capture_ms,
                                        chain_field,
                                        /*allow_one_step_extrap=*/(cfg.mode != CatchupMode::GpuFlowNoShed));
        const float disp_x = chain_ok ? 0.0f : dm.cpu_dx;
        const float disp_y = chain_ok ? 0.0f : dm.cpu_dy;
        build_cpu_aligned_guide(proxies_f32[corr_idx].data(), w, h,
                                chain_ok ? &chain_field : nullptr, disp_x, disp_y, guide_rgb);

        // Choose catch-up step buffer(s) and time scaling for this mode.
        int step_count = 0;
        const uint32_t* sb0 = nullptr;
        const uint32_t* sb1 = nullptr;
        bool use_time_scale = false;
        float time_scale = 1.0f;
        StepResult direct_step;
        const double draw_t = clip.proxies[draw_idx].meta.capture_ms;
        const double aln_t = clip.proxies[aln_idx].meta.capture_ms;
        const int frame_gap = int(draw_idx - aln_idx);

        if (cfg.mode == CatchupMode::ShedOnly || frame_gap <= 0) {
            step_count = 0;
        } else if (cfg.mode == CatchupMode::MeasuredDrawn) {
            // Realistic best reference: measure motion directly between aligned frame and drawn frame!
            pyr_a.build_from_rgb32f(proxies_f32[aln_idx].data(), w, h);
            pyr_b.build_from_rgb32f(proxies_f32[draw_idx].data(), w, h);
            direct_matcher.compute(pyr_a, pyr_b, nullptr, direct_step);
            if (!direct_step.tiles.empty()) {
                sb0 = direct_step.tiles.data();
                step_count = 1;
            }
        } else if (cfg.mode == CatchupMode::GpuFlowNoShed) {
            // Exact consecutive GPU steps from aln_idx -> draw_idx (1 or 2 steps, zero lag).
            if (frame_gap == 1 && !consec_steps[draw_idx].tiles.empty()) {
                sb0 = consec_steps[draw_idx].tiles.data();
                step_count = 1;
            } else if (frame_gap >= 2 && !consec_steps[draw_idx].tiles.empty() &&
                       !consec_steps[draw_idx - 1].tiles.empty()) {
                sb0 = consec_steps[draw_idx].tiles.data();
                sb1 = consec_steps[draw_idx - 1].tiles.data();
                step_count = 2;
            }
        } else {
            // CPU-step guess from latest step available at aligned frame (aln_idx).
            const StepResult* newest = (aln_idx < consec_steps.size() && !consec_steps[aln_idx].tiles.empty())
                ? &consec_steps[aln_idx] : nullptr;
            const StepResult* prev = (aln_idx >= 1 && !consec_steps[aln_idx - 1].tiles.empty())
                ? &consec_steps[aln_idx - 1] : nullptr;
            if (newest) {
                const double step_age_ms = std::max(0.0, draw_t - newest->to_ms);
                st.step_age_sum_ms += step_age_ms;
                const double step_dt = newest->to_ms - newest->from_ms;
                if (step_age_ms > 100.0 || step_dt <= 1.0) {
                    ++st.steps_too_old;
                    step_count = 0;
                } else if (cfg.mode == CatchupMode::R37Unscaled) {
                    sb0 = newest->tiles.data();
                    sb1 = prev ? prev->tiles.data() : newest->tiles.data();
                    step_count = std::min(2, std::min(frame_gap, prev ? 2 : 1));
                    ++st.steps_guessed;
                } else if (cfg.mode == CatchupMode::TimeScaled) {
                    const double gap_dt = std::max(0.0, draw_t - aln_t);
                    time_scale = std::clamp(float(gap_dt / step_dt), 0.0f, cfg.max_scale);
                    sb0 = newest->tiles.data();
                    step_count = (time_scale > 0.05f) ? 1 : 0;
                    use_time_scale = true;
                    if (step_count > 0) ++st.steps_guessed;
                } else if (cfg.mode == CatchupMode::ExactPlusScaled) {
                    if (frame_gap >= 2 && (aln_idx + 1) < consec_steps.size() &&
                        !consec_steps[aln_idx + 1].tiles.empty()) {
                        const auto& exact_s = consec_steps[aln_idx + 1];
                        const double rem_dt = std::max(0.0, draw_t - exact_s.to_ms);
                        const double ex_dt = std::max(1.0, exact_s.to_ms - exact_s.from_ms);
                        time_scale = std::clamp(float(rem_dt / ex_dt), 0.0f, cfg.max_scale);
                        sb0 = exact_s.tiles.data();  // exact aln -> aln+1
                        sb1 = exact_s.tiles.data();  // scaled extrap aln+1 -> draw
                        step_count = (time_scale > 0.05f) ? 2 : 1;
                        use_time_scale = true; // note: in this helper scales sb1 when step_count==2!
                        ++st.steps_guessed;
                    } else {
                        const double gap_dt = std::max(0.0, draw_t - aln_t);
                        time_scale = std::clamp(float(gap_dt / step_dt), 0.0f, cfg.max_scale);
                        sb0 = newest->tiles.data();
                        step_count = (time_scale > 0.05f) ? 1 : 0;
                        use_time_scale = true;
                        if (step_count > 0) ++st.steps_guessed;
                    }
                }
            }
        }

        int flow_w = 0, flow_h = 0;
        st.catchup_wins += run_vk_flow_shader_cpu(
            proxies_f32[draw_idx].data(), guide_rgb.data(), w, h,
            disp_x, disp_y, step_count, sb0, sb1,
            use_time_scale, time_scale, cfg.radius,
            flow_rgba16f, flow_w, flow_h);

        if (eval.should_sample()) {
            const float* g_ptr = guide_rgb.data();
            const int stride3 = w * 3;
            const double age_ms = std::max(0.0, draw_t - clip.proxies[corr_idx].meta.capture_ms);
            eval.evaluate(
                proxies_f32[corr_idx].data(),
                [g_ptr, stride3](int y) { return g_ptr + size_t(y) * size_t(stride3); },
                proxies_f32[draw_idx].data(),
                w, h, disp_x, disp_y, true, false, age_ms,
                flow_rgba16f.data(), flow_w, flow_h);
            ++st.frames_evaluated;
        }
    }
    st.eval = eval.summary();
    return st;
}

// Generate rich multi-frequency textured scene shifted horizontally by `cam_x` pixels.
void render_synthetic_scene(int w, int h, float cam_x, std::vector<float>& out_rgb) {
    out_rgb.resize(size_t(w) * size_t(h) * 3u);
    for (int y = 0; y < h; ++y) {
        const float fy = float(y);
        for (int x = 0; x < w; ++x) {
            const float u = float(x) + cam_x;
            // Multi-scale crisp architectural + foliage pattern so patches are uniquely matchable.
            const float g1 = 0.5f + 0.5f * std::sin(u * 0.19f + std::sin(fy * 0.11f) * 1.4f);
            const float g2 = 0.5f + 0.5f * std::cos(fy * 0.23f - std::sin(u * 0.07f) * 2.1f);
            const float bricks = (((int(std::floor(u / 13.0f)) + int(std::floor(fy / 9.0f))) & 1) ? 0.22f : -0.18f);
            const float edge = (std::fmod(std::fabs(u), 29.0f) < 2.2f || std::fmod(std::fabs(fy), 23.0f) < 2.0f) ? 0.25f : 0.0f;
            const float r = std::clamp(0.18f + 0.42f * g1 + 0.18f * g2 + bricks + edge, 0.02f, 0.98f);
            const float g = std::clamp(0.16f + 0.35f * g2 + 0.22f * g1 - 0.5f * bricks + 0.8f * edge, 0.02f, 0.98f);
            const float b = std::clamp(0.14f + 0.28f * (g1 * g2) + 0.20f * std::sin((u + fy) * 0.13f) + edge, 0.02f, 0.98f);
            const size_t idx = (size_t(y) * size_t(w) + size_t(x)) * 3u;
            out_rgb[idx + 0] = r;
            out_rgb[idx + 1] = g;
            out_rgb[idx + 2] = b;
        }
    }
}

LoadedClip build_synthetic_clip(const std::string& kind, int w, int h, int n_frames) {
    LoadedClip clip{};
    clip.grid_w = uint32_t(w);
    clip.grid_h = uint32_t(h);
    double t_ms = 0.0;
    float cam_x = 0.0f;
    // Nominal speed ~0.42 px/ms (~10 px per 24 ms frame)
    const double uneven_dts[6] = {15.0, 36.0, 16.0, 38.0, 18.0, 34.0};
    for (int i = 0; i < n_frames; ++i) {
        double dt = 24.0;
        float speed_px_per_ms = 0.42f;
        if (kind == "steady_uneven") {
            dt = uneven_dts[i % 6];
            speed_px_per_ms = 0.42f;
        } else if (kind == "accel_decel") {
            dt = 24.0;
            const int ph = i % 36;
            if (ph < 14) {
                const float u = float(ph) / 14.0f;
                speed_px_per_ms = 0.42f * (1.0f - 0.6f * std::cos(2.0f * 3.14159265f * u));
            } else if (ph < 18) {
                speed_px_per_ms = 0.0f; // short stop
            } else if (ph < 32) {
                const float u = float(ph - 18) / 14.0f;
                speed_px_per_ms = -0.42f * (1.0f - 0.6f * std::cos(2.0f * 3.14159265f * u));
            } else {
                speed_px_per_ms = 0.0f; // short stop
            }
        }
        if (i > 0) {
            t_ms += dt;
            cam_x += speed_px_per_ms * float(dt);
        }
        std::vector<float> rgb;
        render_synthetic_scene(w, h, cam_x, rgb);
        LoadedProxy lp{};
        lp.meta.seq = uint64_t(i + 1);
        lp.meta.capture_ms = t_ms;
        lp.meta.is_cut = 0;
        lp.rgb16.resize(rgb.size());
        for (size_t k = 0; k < rgb.size(); ++k) lp.rgb16[k] = f32_to_fp16(rgb[k]);
        clip.seq_to_proxy[lp.meta.seq] = clip.proxies.size();
        clip.proxies.push_back(std::move(lp));
    }
    return clip;
}

void print_table(const std::string& title, const std::vector<ReplayStats>& rows) {
    std::printf("\n=== %s ===\n", title.c_str());
    std::printf("%-22s | %7s | %8s | %8s | %7s | %8s | %7s | %7s\n",
                "Mode", "BadAll%", "BadMov%", "BadStl%", "GaveUp%", "CatchWin", "Guessed", "TooOld");
    std::printf("-----------------------+---------+----------+----------+---------+----------+---------+--------\n");
    for (const auto& r : rows) {
        std::printf("%-22s | %6.2f%% | %7.2f%% | %7.2f%% | %6.2f%% | %8llu | %7llu | %7llu\n",
                    r.name.c_str(),
                    r.eval.overall.bad_pct(),
                    r.eval.overall.bad_moving_pct(),
                    r.eval.overall.bad_still_pct(),
                    r.eval.overall.gave_up_pct(),
                    static_cast<unsigned long long>(r.catchup_wins),
                    static_cast<unsigned long long>(r.steps_guessed),
                    static_cast<unsigned long long>(r.steps_too_old));
    }
}

std::vector<ModeConfig> default_modes() {
    return {
        {"shed_only",       CatchupMode::ShedOnly,        2, 2.5f},
        {"r37_unscaled",    CatchupMode::R37Unscaled,     2, 2.5f},
        {"unscaled_r4",     CatchupMode::R37Unscaled,     4, 2.5f},
        {"unscaled_r6",     CatchupMode::R37Unscaled,     6, 2.5f},
        {"time_scaled_c15", CatchupMode::TimeScaled,      2, 1.5f},
        {"time_scaled_c20", CatchupMode::TimeScaled,      2, 2.0f},
        {"time_scaled_c25", CatchupMode::TimeScaled,      2, 2.5f},
        {"time_scaled_c30", CatchupMode::TimeScaled,      2, 3.0f},
        {"exact_plus_scal", CatchupMode::ExactPlusScaled, 2, 2.5f},
        {"time_scaled_r4",  CatchupMode::TimeScaled,      4, 2.5f},
        {"time_scaled_r6",  CatchupMode::TimeScaled,      6, 2.5f},
        {"measured_drawn",  CatchupMode::MeasuredDrawn,   2, 2.5f},
        {"gpu_flow_noshed", CatchupMode::GpuFlowNoShed,   2, 2.5f},
    };
}

void print_step_dt_diagnostics(const LoadedClip& clip, const std::vector<StepResult>& steps) {
    // Measure per-frame median (dx, dy) of accepted tiles and test whether real pixel motion
    // scales with capture_ms interval dt or stays closer to constant-per-frame.
    std::vector<double> dts, mags, dxs;
    std::vector<double> err_unscaled, err_scaled, err_zero;
    int within2_u = 0, within2_s = 0, within4_u = 0, within4_s = 0, total_pairs = 0;
    auto median_dx_dy = [](const StepResult& sr, double& mdx, double& mdy) -> bool {
        if (sr.tiles.empty()) return false;
        std::vector<int> xs, ys;
        xs.reserve(sr.tiles.size());
        ys.reserve(sr.tiles.size());
        for (uint32_t p : sr.tiles) {
            if (((p >> 16u) & 1u) != 0u) {
                xs.push_back(int(int8_t(p & 0xFFu)));
                ys.push_back(int(int8_t((p >> 8u) & 0xFFu)));
            }
        }
        if (xs.size() < 20) return false;
        std::sort(xs.begin(), xs.end());
        std::sort(ys.begin(), ys.end());
        mdx = double(xs[xs.size() / 2]);
        mdy = double(ys[ys.size() / 2]);
        return true;
    };
    std::vector<double> f_dx(steps.size(), 0.0), f_dy(steps.size(), 0.0), f_dt(steps.size(), 0.0);
    std::vector<bool> f_ok(steps.size(), false);
    for (size_t i = 1; i < steps.size(); ++i) {
        double mdx = 0.0, mdy = 0.0;
        const double dt = steps[i].to_ms - steps[i].from_ms;
        if (dt > 1.0 && dt <= 100.0 && median_dx_dy(steps[i], mdx, mdy)) {
            f_dx[i] = mdx; f_dy[i] = mdy; f_dt[i] = dt; f_ok[i] = true;
            const double mag = std::hypot(mdx, mdy);
            if (mag >= 2.0) {
                dts.push_back(dt);
                mags.push_back(mag);
                dxs.push_back(mdx);
            }
        }
    }
    for (size_t i = 2; i < steps.size(); ++i) {
        if (!f_ok[i] || !f_ok[i - 1]) continue;
        const double mag = std::hypot(f_dx[i], f_dy[i]);
        if (mag < 2.0) continue; // moving frames only
        const double ratio = std::clamp(f_dt[i] / f_dt[i - 1], 0.0, 2.5);
        const double eu = std::hypot(f_dx[i] - f_dx[i - 1], f_dy[i] - f_dy[i - 1]);
        const double es = std::hypot(f_dx[i] - f_dx[i - 1] * ratio, f_dy[i] - f_dy[i - 1] * ratio);
        const double ez = mag;
        err_unscaled.push_back(eu);
        err_scaled.push_back(es);
        err_zero.push_back(ez);
        if (std::fabs(f_dx[i] - f_dx[i - 1]) <= 2.0 && std::fabs(f_dy[i] - f_dy[i - 1]) <= 2.0) ++within2_u;
        if (std::fabs(f_dx[i] - std::round(f_dx[i - 1] * ratio)) <= 2.0 &&
            std::fabs(f_dy[i] - std::round(f_dy[i - 1] * ratio)) <= 2.0) ++within2_s;
        if (std::fabs(f_dx[i] - f_dx[i - 1]) <= 4.0 && std::fabs(f_dy[i] - f_dy[i - 1]) <= 4.0) ++within4_u;
        if (std::fabs(f_dx[i] - std::round(f_dx[i - 1] * ratio)) <= 4.0 &&
            std::fabs(f_dy[i] - std::round(f_dy[i - 1] * ratio)) <= 4.0) ++within4_s;
        ++total_pairs;
    }
    double pearson_r = 0.0;
    if (dts.size() >= 10) {
        double mt = 0, mm = 0;
        for (size_t i = 0; i < dts.size(); ++i) { mt += dts[i]; mm += mags[i]; }
        mt /= double(dts.size()); mm /= double(mags.size());
        double num = 0, dt2 = 0, dm2 = 0;
        for (size_t i = 0; i < dts.size(); ++i) {
            num += (dts[i] - mt) * (mags[i] - mm);
            dt2 += (dts[i] - mt) * (dts[i] - mt);
            dm2 += (mags[i] - mm) * (mags[i] - mm);
        }
        if (dt2 > 1e-9 && dm2 > 1e-9) pearson_r = num / std::sqrt(dt2 * dm2);
    }
    auto avg = [](const std::vector<double>& v) {
        if (v.empty()) return 0.0;
        double s = 0; for (double x : v) s += x; return s / double(v.size());
    };
    auto p50 = [](std::vector<double> v) {
        if (v.empty()) return 0.0;
        std::sort(v.begin(), v.end()); return v[v.size() / 2];
    };
    std::printf("[step-vs-dt] moving_pairs=%d | corr(|step|, dt)=%+.3f | median |step|=%.2f px (dt p50=%.1f ms)\n",
                total_pairs, pearson_r, p50(mags), p50(dts));
    if (total_pairs > 0) {
        std::printf("[step-vs-dt] pred MAE: unscaled=%.2f px vs time_scaled=%.2f px (zero=%.2f px) | "
                    "within +-2px: unscaled=%.1f%% vs scaled=%.1f%% | within +-4px: unscaled=%.1f%% vs scaled=%.1f%%\n",
                    avg(err_unscaled), avg(err_scaled), avg(err_zero),
                    100.0 * within2_u / total_pairs, 100.0 * within2_s / total_pairs,
                    100.0 * within4_u / total_pairs, 100.0 * within4_s / total_pairs);
    }
}

int run_self_test() {
    // 1. Verify .hxmclip round-trip I/O
    {
        LoadedClip syn = build_synthetic_clip("steady_uneven", 160, 96, 8);
        const std::string tmp_path = "tmp_motion_replay_selftest.hxmclip";
        {
            ClipWriter wr;
            if (!wr.open(tmp_path, syn.grid_w, syn.grid_h, 100)) {
                std::fprintf(stderr, "FAIL: could not open temp clip %s\n", tmp_path.c_str());
                return 1;
            }
            for (const auto& p : syn.proxies) {
                wr.write_proxy_fp16(p.meta.seq, p.meta.capture_ms, p.rgb16.data(), syn.grid_w, syn.grid_h, false);
            }
            DrawMeta dm{};
            dm.draw_seq = 5; dm.aligned_seq = 4; dm.corr_seq = 2; dm.flags = 1u;
            wr.write_draw(dm);
        }
        LoadedClip rd;
        if (!rd.load(tmp_path) || rd.proxies.size() != syn.proxies.size() || rd.draws.size() != 1) {
            std::fprintf(stderr, "FAIL: .hxmclip round-trip load mismatch\n");
            std::remove(tmp_path.c_str());
            return 1;
        }
        std::remove(tmp_path.c_str());
        std::printf("[PASS] .hxmclip round-trip I/O (%zu proxies, %zu draw)\n", rd.proxies.size(), rd.draws.size());
    }

    // 2. Synthetic steady pan with uneven frame times
    {
        LoadedClip clip = build_synthetic_clip("steady_uneven", 256, 144, 42);
        std::vector<std::vector<float>> f32s(clip.proxies.size());
        for (size_t i = 0; i < clip.proxies.size(); ++i) f32s[i] = clip.proxies[i].to_f32();
        auto steps = precompute_consecutive_steps(clip);
        std::vector<ReplayStats> rows;
        for (const auto& mc : default_modes()) {
            rows.push_back(replay_mode(clip, f32s, steps, mc, 1));
        }
        print_table("GENERATED SCENE: steady_uneven_dt (256x144, 15..38 ms dt)", rows);
        const double r37_bad = rows[1].eval.overall.bad_moving_pct();
        const double ts_bad  = rows[6].eval.overall.bad_moving_pct();
        const double md_bad  = rows[11].eval.overall.bad_moving_pct();
        if (!(ts_bad < r37_bad - 5.0)) {
            std::fprintf(stderr, "FAIL: expected time_scaled (%.2f%%) to clearly beat r37 (%.2f%%) on steady_uneven\n",
                         ts_bad, r37_bad);
            return 1;
        }
        if (!(md_bad <= ts_bad + 2.0)) {
            std::fprintf(stderr, "FAIL: expected measured_drawn (%.2f%%) <= time_scaled (%.2f%%)\n", md_bad, ts_bad);
            return 1;
        }
        std::printf("[PASS] steady_uneven_dt: r37=%.2f%% -> time_scaled=%.2f%% -> measured_drawn=%.2f%%\n",
                    r37_bad, ts_bad, md_bad);
    }

    // 3. Synthetic accel/decel + stops + reversals
    {
        LoadedClip clip = build_synthetic_clip("accel_decel", 256, 144, 48);
        std::vector<std::vector<float>> f32s(clip.proxies.size());
        for (size_t i = 0; i < clip.proxies.size(); ++i) f32s[i] = clip.proxies[i].to_f32();
        auto steps = precompute_consecutive_steps(clip);
        std::vector<ReplayStats> rows;
        for (const auto& mc : default_modes()) {
            rows.push_back(replay_mode(clip, f32s, steps, mc, 1));
        }
        print_table("GENERATED SCENE: accel_decel_stops (256x144, 0.4x..1.6x + stops + rev)", rows);
        const double r37_all = rows[1].eval.overall.bad_pct();
        const double r4_all  = rows[9].eval.overall.bad_pct();
        const double md_all  = rows[11].eval.overall.bad_pct();
        if (!(md_all <= r37_all && r4_all <= r37_all + 0.5)) {
            std::fprintf(stderr, "FAIL: accel_decel ordering unexpected (r37=%.2f%% r4=%.2f%% md=%.2f%%)\n",
                         r37_all, r4_all, md_all);
            return 1;
        }
        std::printf("[PASS] accel_decel_stops: r37_all=%.2f%% -> r4_all=%.2f%% -> measured_drawn=%.2f%%\n",
                    r37_all, r4_all, md_all);
    }

    std::printf("[motion_replay] ALL SELF-TESTS PASSED\n");
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    bool self_test = false;
    std::string clip_path;
    std::string json_out;
    int stride = 1;
    for (int i = 1; i < argc; ++i) {
        std::string a(argv[i]);
        if (a == "--self-test") self_test = true;
        else if (a == "--clip" && i + 1 < argc) clip_path = argv[++i];
        else if (a == "--json-out" && i + 1 < argc) json_out = argv[++i];
        else if (a == "--stride" && i + 1 < argc) stride = std::max(1, std::atoi(argv[++i]));
    }
    if (self_test || clip_path.empty()) {
        return run_self_test();
    }

    LoadedClip clip;
    if (!clip.load(clip_path)) {
        std::fprintf(stderr, "ERROR: failed to load clip %s\n", clip_path.c_str());
        return 2;
    }
    std::printf("[motion_replay] Loaded %s (%ux%u, %zu proxies, %zu draws)\n",
                clip_path.c_str(), clip.grid_w, clip.grid_h, clip.proxies.size(), clip.draws.size());
    std::vector<std::vector<float>> f32s(clip.proxies.size());
    for (size_t i = 0; i < clip.proxies.size(); ++i) f32s[i] = clip.proxies[i].to_f32();
    auto steps = precompute_consecutive_steps(clip);
    print_step_dt_diagnostics(clip, steps);
    std::vector<ReplayStats> rows;
    for (const auto& mc : default_modes()) {
        rows.push_back(replay_mode(clip, f32s, steps, mc, stride));
    }
    print_table("REAL-FRAME REPLAY: " + clip_path, rows);

    if (!json_out.empty()) {
        std::string safe_clip = clip_path;
        std::replace(safe_clip.begin(), safe_clip.end(), '\\', '/');
        std::ofstream ofs(json_out, std::ios::trunc);
        ofs << "{\n  \"clip\": \"" << safe_clip << "\",\n"
            << "  \"grid_w\": " << clip.grid_w << ", \"grid_h\": " << clip.grid_h << ",\n"
            << "  \"proxies\": " << clip.proxies.size() << ", \"draws\": " << clip.draws.size() << ",\n"
            << "  \"modes\": [\n";
        for (size_t i = 0; i < rows.size(); ++i) {
            const auto& r = rows[i];
            ofs << "    {\"name\": \"" << r.name << "\""
                << ", \"bad_pct\": " << std::fixed << std::setprecision(3) << r.eval.overall.bad_pct()
                << ", \"bad_moving_pct\": " << r.eval.overall.bad_moving_pct()
                << ", \"bad_still_pct\": " << r.eval.overall.bad_still_pct()
                << ", \"gave_up_pct\": " << r.eval.overall.gave_up_pct()
                << ", \"catchup_wins\": " << r.catchup_wins
                << ", \"steps_guessed\": " << r.steps_guessed
                << ", \"steps_too_old\": " << r.steps_too_old
                << ", \"frames_evaluated\": " << r.frames_evaluated
                << "}" << (i + 1 < rows.size() ? "," : "") << "\n";
        }
        ofs << "  ]\n}\n";
        std::printf("[motion_replay] Wrote JSON -> %s\n", json_out.c_str());
    }
    return 0;
}
