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
#include "flow_shader_cpu_ref.hpp"

namespace {

using namespace hexen::flow_steps;
using namespace hexen::motion_clip;
using namespace hexen::motion_match_eval;
using namespace hexen::flow_cpu_ref;

enum class CatchupMode {
    ShedOnly,
    R37Unscaled,
    TimeScaled,
    ExactPlusScaled,
    MeasuredDrawn,
    GpuFlowNoShed,
    R38GpuInline,   // r38 shipped: up to 4 exact GPU short steps, +-4 + catchup (unguided)
    R39GpuGuided,   // r39 shipped: up to 4 exact GPU short steps, Direct Step-Guided (+-1, legacy accept)
    R40GpuGuided,   // r40 Step 2: 16x16 still-safe guided (subtile/zero-step veto, 0.77/0.020, chain guard)
    R40Gpu8x8,      // r40 Step 3: 8x8 flow field (3 px sample spacing, 1:1 short steps, still-safe guided)
};

struct ModeConfig {
    std::string name;
    CatchupMode mode = CatchupMode::ShedOnly;
    int radius = 2;
    float max_scale = 2.5f;
    FlowCpuConfig flow_cfg{};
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

// Use shared exact C++ mirror from tests/flow_shader_cpu_ref.hpp!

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
        const bool is_gpu_steps = (cfg.mode == CatchupMode::GpuFlowNoShed ||
                                   cfg.mode == CatchupMode::R38GpuInline ||
                                   cfg.mode == CatchupMode::R39GpuGuided ||
                                   cfg.mode == CatchupMode::R40GpuGuided ||
                                   cfg.mode == CatchupMode::R40Gpu8x8);
        const size_t target_ingest = is_gpu_steps ? draw_idx : aln_idx;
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
                                        /*allow_one_step_extrap=*/(!is_gpu_steps));
        const float disp_x = chain_ok ? 0.0f : dm.cpu_dx;
        const float disp_y = chain_ok ? 0.0f : dm.cpu_dy;
        build_cpu_aligned_guide(proxies_f32[corr_idx].data(), w, h,
                                chain_ok ? &chain_field : nullptr, disp_x, disp_y, guide_rgb);

        // Choose catch-up step buffer(s) and time scaling for this mode.
        int step_count = 0;
        const uint32_t* sbs[4]{nullptr, nullptr, nullptr, nullptr};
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
                sbs[0] = direct_step.tiles.data();
                step_count = 1;
            }
        } else if (cfg.mode == CatchupMode::GpuFlowNoShed) {
            // Exact consecutive GPU steps from aln_idx -> draw_idx (1 or 2 steps, zero lag).
            if (frame_gap == 1 && !consec_steps[draw_idx].tiles.empty()) {
                sbs[0] = consec_steps[draw_idx].tiles.data();
                step_count = 1;
            } else if (frame_gap >= 2 && !consec_steps[draw_idx].tiles.empty() &&
                       !consec_steps[draw_idx - 1].tiles.empty()) {
                sbs[0] = consec_steps[draw_idx].tiles.data();
                sbs[1] = consec_steps[draw_idx - 1].tiles.data();
                step_count = 2;
            }
        } else if (cfg.mode == CatchupMode::R38GpuInline ||
                   cfg.mode == CatchupMode::R39GpuGuided ||
                   cfg.mode == CatchupMode::R40GpuGuided ||
                   cfg.mode == CatchupMode::R40Gpu8x8) {
            // Exact r38/r39 GPU inline short steps: up to 4 consecutive steps draw_idx, draw_idx-1, ...
            const int want = std::min(4, frame_gap);
            int avail = 0;
            for (int k = 0; k < want; ++k) {
                if (draw_idx >= size_t(k) && !consec_steps[draw_idx - size_t(k)].tiles.empty()) {
                    sbs[avail++] = consec_steps[draw_idx - size_t(k)].tiles.data();
                } else {
                    break;
                }
            }
            step_count = avail;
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
                    sbs[0] = newest->tiles.data();
                    sbs[1] = prev ? prev->tiles.data() : newest->tiles.data();
                    step_count = std::min(2, std::min(frame_gap, prev ? 2 : 1));
                    ++st.steps_guessed;
                } else if (cfg.mode == CatchupMode::TimeScaled) {
                    const double gap_dt = std::max(0.0, draw_t - aln_t);
                    time_scale = std::clamp(float(gap_dt / step_dt), 0.0f, cfg.max_scale);
                    sbs[0] = newest->tiles.data();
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
                        sbs[0] = exact_s.tiles.data();  // exact aln -> aln+1
                        sbs[1] = exact_s.tiles.data();  // scaled extrap aln+1 -> draw
                        step_count = (time_scale > 0.05f) ? 2 : 1;
                        use_time_scale = true;
                        ++st.steps_guessed;
                    } else {
                        const double gap_dt = std::max(0.0, draw_t - aln_t);
                        time_scale = std::clamp(float(gap_dt / step_dt), 0.0f, cfg.max_scale);
                        sbs[0] = newest->tiles.data();
                        step_count = (time_scale > 0.05f) ? 1 : 0;
                        use_time_scale = true;
                        if (step_count > 0) ++st.steps_guessed;
                    }
                }
            }
        }

        FlowCpuConfig fcfg = cfg.flow_cfg;
        fcfg.step_guided = (cfg.mode == CatchupMode::R39GpuGuided ||
                            cfg.mode == CatchupMode::R40GpuGuided ||
                            cfg.mode == CatchupMode::R40Gpu8x8);
        fcfg.use_time_scale = use_time_scale;
        fcfg.time_scale = time_scale;
        fcfg.catchup_radius = cfg.radius;

        int flow_w = 0, flow_h = 0;
        const FlowCpuCounts fcnt = run_vk_flow_shader_cpu(
            proxies_f32[draw_idx].data(), guide_rgb.data(), nullptr, w, h,
            disp_x, disp_y, step_count, sbs, fcfg,
            flow_rgba16f, flow_w, flow_h, frame_gap);
        st.catchup_wins += fcnt.catchup_wins;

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
    FlowCpuConfig r40_16{};
    r40_16.step_guided = true;
    r40_16.require_complete_chain = true;
    FlowCpuConfig r40_8 = r40_16;
    r40_8.tile_size = 8;
    r40_8.sample_spacing = 3;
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
        {"r38_gpu_inline",  CatchupMode::R38GpuInline,    2, 2.5f},
        {"r39_gpu_guided",  CatchupMode::R39GpuGuided,    2, 2.5f, FlowCpuConfig::r39_legacy()},
        {"r40_gpu_guided",  CatchupMode::R40GpuGuided,    2, 2.5f, r40_16},
        {"r40_gpu_8x8",     CatchupMode::R40Gpu8x8,       2, 2.5f, r40_8},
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

    // 4. r40 Step 2 short-chain guard: needed_steps > 4 or needed_steps > avail must disable guided mode
    {
        const int w = 64, h = 64;
        std::vector<float> ref, cur;
        render_synthetic_scene(w, h, 0.0f, ref);
        render_synthetic_scene(w, h, -3.0f, cur); // dx=+3 shift (within +-4 fallback, NOT at bogus +24 step!)
        const uint32_t bogus_step = (uint32_t(uint8_t(int8_t(12))) & 0xFFu) | (1u << 16u);
        std::vector<uint32_t> sbuf(size_t((w + 7) / 8) * size_t((h + 7) / 8), bogus_step);
        const uint32_t* sbs[4] = {sbuf.data(), sbuf.data(), sbuf.data(), sbuf.data()};
        FlowCpuConfig guarded{};
        guarded.step_guided = true;
        guarded.require_complete_chain = true;
        std::vector<uint16_t> fl_short, fl_stale;
        int fw = 0, fh = 0;
        // Case A: needed=3, avail=2 (short history) -> guided MUST fall back to +-4 and recover dx=+3!
        const auto c_short = run_vk_flow_shader_cpu(cur.data(), ref.data(), nullptr, w, h, 0, 0, 2, sbs, guarded, fl_short, fw, fh, /*needed_steps_true=*/3);
        // Case B: needed=5, avail=4 (>4 frames old) -> guided MUST fall back to +-4 and recover dx=+3!
        const auto c_stale = run_vk_flow_shader_cpu(cur.data(), ref.data(), nullptr, w, h, 0, 0, 4, sbs, guarded, fl_stale, fw, fh, /*needed_steps_true=*/5);
        if (c_short.moved_tiles == 0 || c_stale.moved_tiles == 0) {
            std::fprintf(stderr, "FAIL: short-chain guard failed to fall back to +-4 (short=%llu stale=%llu)\n",
                         (unsigned long long)c_short.moved_tiles, (unsigned long long)c_stale.moved_tiles);
            return 1;
        }
        std::printf("[PASS] short-chain guard: needed=3/avail=2 (moved=%llu) and needed=5/avail=4 (moved=%llu) fell back cleanly\n",
                    (unsigned long long)c_short.moved_tiles, (unsigned long long)c_stale.moved_tiles);
    }

    // 5. r41 Step 0b: Comprehensive 8x8 synthetic edge-case matrix (Section 4.2):
    //    fractional motion, diagonal pan, HUD overlay, fg/bg parallax, thin lines + repeated texture,
    //    occlusion + hard scene cut, irregular intervals, and non-multiple-of-8 partial-tile dimensions.
    {
        auto render_rich_scene = [](int w, int h, float cam_x, float cam_y,
                                    bool hud, bool parallax_fg, float fg_shift,
                                    bool repeated_thin, bool hard_cut,
                                    std::vector<float>& out) {
            out.resize(size_t(w) * size_t(h) * 3u);
            for (int y = 0; y < h; ++y) {
                for (int x = 0; x < w; ++x) {
                    const float u = float(x) + cam_x + (hard_cut ? 500.0f : 0.0f);
                    const float v = float(y) + cam_y + (hard_cut ? 300.0f : 0.0f);
                    float r = 0.0f, g = 0.0f, b = 0.0f;
                    if (hard_cut) {
                        r = 0.55f + 0.35f * std::cos(u * 0.11f - v * 0.17f);
                        g = 0.25f + 0.20f * std::sin(u * 0.29f);
                        b = 0.65f + 0.25f * std::sin(v * 0.19f);
                    } else if (repeated_thin) {
                        const bool thin_v = (std::fmod(std::fabs(u), 16.0f) < 1.5f);
                        const bool thin_h = (std::fmod(std::fabs(v), 12.0f) < 1.5f);
                        const float chk = (((int(std::floor(u / 8.0f)) + int(std::floor(v / 8.0f))) & 1) ? 0.65f : 0.25f);
                        r = thin_v ? 0.95f : chk;
                        g = thin_h ? 0.95f : (0.5f * chk + 0.25f * std::sin(u * 0.07f));
                        b = (thin_v || thin_h) ? 0.90f : (0.35f + 0.25f * std::cos(v * 0.09f));
                    } else {
                        const float g1 = 0.5f + 0.5f * std::sin(u * 0.19f + std::sin(v * 0.11f) * 1.4f);
                        const float g2 = 0.5f + 0.5f * std::cos(v * 0.23f - std::sin(u * 0.07f) * 2.1f);
                        const float bricks = (((int(std::floor(u / 13.0f)) + int(std::floor(v / 9.0f))) & 1) ? 0.22f : -0.18f);
                        r = 0.18f + 0.42f * g1 + 0.18f * g2 + bricks;
                        g = 0.16f + 0.35f * g2 + 0.22f * g1 - 0.5f * bricks;
                        b = 0.14f + 0.28f * (g1 * g2) + 0.20f * std::sin((u + v) * 0.13f);
                    }
                    // Foreground parallax / occluding block moving independently of background
                    if (parallax_fg) {
                        const float bx0 = float(w) * 0.35f + fg_shift;
                        const float by0 = float(h) * 0.30f;
                        if (float(x) >= bx0 && float(x) < bx0 + 48.0f &&
                            float(y) >= by0 && float(y) < by0 + 48.0f) {
                            const float lu = float(x) - bx0, lv = float(y) - by0;
                            r = 0.78f - 0.35f * std::sin(lu * 0.31f + lv * 0.13f);
                            g = 0.30f + 0.35f * std::cos(lv * 0.29f);
                            b = 0.22f + 0.25f * std::sin((lu - lv) * 0.21f);
                        }
                    }
                    // Stationary high-contrast HUD bar in top-left corner (must NEVER drag!)
                    if (hud && x >= 8 && x < 96 && y >= 8 && y < 40) {
                        const bool glyph = (((x / 4) + (y / 4)) & 1) != 0 && (x % 8 < 5) && (y % 8 < 5);
                        r = glyph ? 0.96f : 0.08f;
                        g = glyph ? 0.96f : 0.10f;
                        b = glyph ? 0.92f : 0.12f;
                    }
                    const size_t idx = (size_t(y) * size_t(w) + size_t(x)) * 3u;
                    out[idx + 0] = std::clamp(r, 0.02f, 0.98f);
                    out[idx + 1] = std::clamp(g, 0.02f, 0.98f);
                    out[idx + 2] = std::clamp(b, 0.02f, 0.98f);
                }
            }
        };

        FlowCpuConfig r40_8{};
        r40_8.step_guided = true;
        r40_8.require_complete_chain = true;
        r40_8.tile_size = 8;
        r40_8.sample_spacing = 3;
        ModeConfig mc8{"r40_gpu_8x8", CatchupMode::R40Gpu8x8, 2, 2.5f, r40_8};
        ModeConfig mc38{"r38_gpu_inline", CatchupMode::R38GpuInline, 2, 2.5f};

        struct EdgeCase {
            const char* name;
            int w, h, n;
            float vx, vy;
            bool hud, parallax, repeated, cut_mid, irregular;
            double max_still_bad;
        };
        const EdgeCase cases[] = {
            {"fractional_0p5px",    192, 112, 16,  0.5f,  0.5f, false, false, false, false, false, 1.0},
            {"diagonal_hud_lock",   256, 144, 18,  4.0f, -3.0f, true,  false, false, false, false, 0.25},
            {"parallax_occlusion",  256, 144, 18,  3.0f,  0.0f, true,  true,  false, false, false, 1.0},
            {"thin_repeated_tex",   256, 144, 16,  5.0f,  0.0f, false, false, true,  false, false, 2.0},
            {"hard_cut_irregular",  224, 128, 18,  6.0f,  2.0f, true,  false, false, true,  true,  2.0},
            {"odd_dim_324x196",     324, 196, 14,  6.0f, -2.0f, true,  true,  false, false, false, 1.0},
            {"odd_dim_420x236",     420, 236, 14, -5.0f,  3.0f, true,  false, false, false, true,  1.0},
            {"odd_dim_508x284",     508, 284, 14,  7.0f,  0.0f, true,  true,  false, false, false, 1.0},
        };
        const double irreg_dts[5] = {12.0, 48.0, 16.0, 62.0, 22.0};
        for (const auto& ec : cases) {
            LoadedClip clip{};
            clip.grid_w = uint32_t(ec.w);
            clip.grid_h = uint32_t(ec.h);
            double t = 0.0;
            float cx = 0.0f, cy = 0.0f, fg = 0.0f;
            for (int i = 0; i < ec.n; ++i) {
                const bool cut = ec.cut_mid && (i >= ec.n / 2);
                const bool is_cut_edge = ec.cut_mid && (i == ec.n / 2);
                if (i > 0) {
                    t += ec.irregular ? irreg_dts[i % 5] : 24.0;
                    cx += ec.vx;
                    cy += ec.vy;
                    fg -= ec.vx * 1.5f;
                }
                std::vector<float> rgb;
                render_rich_scene(ec.w, ec.h, cx, cy, ec.hud, ec.parallax, fg, ec.repeated, cut, rgb);
                LoadedProxy lp{};
                lp.meta.seq = uint64_t(i + 1);
                lp.meta.capture_ms = t;
                lp.meta.is_cut = is_cut_edge ? 1u : 0u;
                lp.rgb16.resize(rgb.size());
                for (size_t k = 0; k < rgb.size(); ++k) lp.rgb16[k] = f32_to_fp16(rgb[k]);
                clip.seq_to_proxy[lp.meta.seq] = clip.proxies.size();
                clip.proxies.push_back(std::move(lp));
            }
            std::vector<std::vector<float>> f32s(clip.proxies.size());
            for (size_t i = 0; i < clip.proxies.size(); ++i) f32s[i] = clip.proxies[i].to_f32();
            auto steps = precompute_consecutive_steps(clip);
            const auto st38 = replay_mode(clip, f32s, steps, mc38, 1);
            const auto st8  = replay_mode(clip, f32s, steps, mc8, 1);
            std::printf("[EDGE %-18s %dx%d] r38 All/Mov/Stl=%5.2f/%5.2f/%4.2f%% -> 8x8=%5.2f/%5.2f/%4.2f%%\n",
                        ec.name, ec.w, ec.h,
                        st38.eval.overall.bad_pct(), st38.eval.overall.bad_moving_pct(), st38.eval.overall.bad_still_pct(),
                        st8.eval.overall.bad_pct(), st8.eval.overall.bad_moving_pct(), st8.eval.overall.bad_still_pct());
            if (st8.frames_evaluated == 0) {
                std::fprintf(stderr, "FAIL: edge case %s evaluated 0 frames\n", ec.name);
                return 1;
            }
            if (ec.hud && st8.eval.overall.bad_still_pct() > ec.max_still_bad) {
                std::fprintf(stderr, "FAIL: edge case %s bad_still_pct=%.2f%% > %.2f%%\n",
                             ec.name, st8.eval.overall.bad_still_pct(), ec.max_still_bad);
                return 1;
            }
            if (!ec.repeated && !ec.cut_mid && st8.eval.overall.bad_moving_pct() > st38.eval.overall.bad_moving_pct() + 1.0) {
                std::fprintf(stderr, "FAIL: edge case %s 8x8 regressed vs r38 (%.2f%% vs %.2f%%)\n",
                             ec.name, st8.eval.overall.bad_moving_pct(), st38.eval.overall.bad_moving_pct());
                return 1;
            }
        }
        std::printf("[PASS] r41 Step 0b: all 8 synthetic & partial-tile 8x8 edge cases verified\n");
    }

    std::printf("[motion_replay] ALL SELF-TESTS PASSED\n");
    return 0;
}

// r41 Step 0b (Section 4.3 + Section 9): Residual mismatch attribution & causal Late-Apex freshness
// oracle on recorded real clips. Breaks down remaining r40 8x8 bad tiles by age bucket, frame gap,
// and failure cause (gave-up/OOB vs rejected-zero vs non-zero residual), and quantifies how much
// picture error disappears when Late Apex shifts corr_idx +1 frame fresher or to zero-age (draw_idx).
void run_residual_attribution(const LoadedClip& clip,
                              const std::vector<std::vector<float>>& proxies_f32,
                              const std::vector<StepResult>& consec_steps,
                              int sample_stride,
                              const std::string& label) {
    const int w = int(clip.grid_w);
    const int h = int(clip.grid_h);
    FlowCpuConfig r40_8{};
    r40_8.step_guided = true;
    r40_8.require_complete_chain = true;
    r40_8.tile_size = 8;
    r40_8.sample_spacing = 3;

    auto run_with_corr_advance = [&](int advance_frames, const char* tag, bool detailed) {
        Evaluator eval;
        eval.reset(std::max(1, sample_stride));
        StepChainHistory history;
        size_t ingested = 0;
        std::vector<float> guide_rgb;
        std::vector<uint16_t> flow_rgba16f;
        ChainField chain_field;

        // Per-gap buckets (0, 1, 2, 3, 4+ frames between corr_idx and draw_idx)
        std::array<AgeBucket, 5> by_gap{};
        // Per-cause counters on detailed baseline pass
        uint64_t bad_gave_up = 0, bad_zero_vec = 0, bad_nonzero_vec = 0;
        double age_sum_ms = 0.0;
        uint64_t frames_eval = 0;

        for (const auto& dm : clip.draws) {
            if ((dm.flags & 1u) == 0u || (dm.flags & 2u) != 0u) continue;
            auto it_draw = clip.seq_to_proxy.find(dm.draw_seq);
            auto it_aln = clip.seq_to_proxy.find(dm.aligned_seq);
            if (it_draw == clip.seq_to_proxy.end() || it_aln == clip.seq_to_proxy.end()) continue;
            const size_t draw_idx = it_draw->second;
            size_t aln_idx = it_aln->second;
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

            // Shift correction fresher for causal Late-Apex oracle
            if (advance_frames < 0) {
                // Zero-age oracle: correction produced from the drawn frame itself!
                corr_idx = draw_idx;
                aln_idx = draw_idx;
            } else if (advance_frames > 0) {
                corr_idx = std::min(draw_idx, corr_idx + size_t(advance_frames));
                if (aln_idx < corr_idx) aln_idx = corr_idx;
            }

            while (ingested <= draw_idx && ingested < consec_steps.size()) {
                const auto& sr = consec_steps[ingested];
                if (!sr.tiles.empty()) {
                    history.ingest_gpu_step(sr.width, sr.height, sr.from_frame, sr.to_frame,
                                            sr.from_ms, sr.to_ms, sr.tiles.data(), uint32_t(sr.tiles.size()));
                }
                ++ingested;
            }

            const bool chain_ok = (corr_idx < aln_idx) &&
                history.build_chain_by_time(clip.proxies[corr_idx].meta.capture_ms,
                                            clip.proxies[aln_idx].meta.capture_ms,
                                            chain_field, false);
            const float disp_x = (corr_idx == draw_idx || chain_ok) ? 0.0f : dm.cpu_dx;
            const float disp_y = (corr_idx == draw_idx || chain_ok) ? 0.0f : dm.cpu_dy;
            build_cpu_aligned_guide(proxies_f32[corr_idx].data(), w, h,
                                    chain_ok ? &chain_field : nullptr, disp_x, disp_y, guide_rgb);

            const int frame_gap = int(draw_idx - aln_idx);
            int step_count = 0;
            const uint32_t* sbs[4]{nullptr, nullptr, nullptr, nullptr};
            if (frame_gap > 0) {
                const int want = std::min(4, frame_gap);
                for (int k = 0; k < want; ++k) {
                    if (draw_idx >= size_t(k) && !consec_steps[draw_idx - size_t(k)].tiles.empty())
                        sbs[step_count++] = consec_steps[draw_idx - size_t(k)].tiles.data();
                    else break;
                }
            }
            int fw = 0, fh = 0;
            if (corr_idx < draw_idx) {
                run_vk_flow_shader_cpu(proxies_f32[draw_idx].data(), guide_rgb.data(), nullptr,
                                       w, h, disp_x, disp_y, step_count, sbs, r40_8,
                                       flow_rgba16f, fw, fh, frame_gap);
            } else {
                fw = (w + 7) / 8; fh = (h + 7) / 8;
                flow_rgba16f.assign(size_t(fw) * size_t(fh) * 4u, 0u);
            }

            if (eval.should_sample()) {
                const float* g_ptr = guide_rgb.data();
                const int stride3 = w * 3;
                const double age_ms = std::max(0.0, clip.proxies[draw_idx].meta.capture_ms - clip.proxies[corr_idx].meta.capture_ms);
                const FrameScore fs = eval.evaluate(
                    proxies_f32[corr_idx].data(),
                    [g_ptr, stride3](int y) { return g_ptr + size_t(y) * size_t(stride3); },
                    proxies_f32[draw_idx].data(),
                    w, h, disp_x, disp_y, true, false, age_ms,
                    flow_rgba16f.data(), fw, fh);
                age_sum_ms += age_ms;
                ++frames_eval;
                const int total_gap = std::min(4, int(draw_idx - corr_idx));
                AgeBucket& gb = by_gap[size_t(total_gap)];
                gb.frames += 1;
                gb.tiles_total += fs.tiles_total;
                gb.tiles_bad += fs.tiles_bad;
                gb.tiles_gave_up += fs.tiles_gave_up;
                gb.tiles_moving += fs.tiles_moving;
                gb.tiles_moving_bad += fs.tiles_moving_bad;
                gb.tiles_still += fs.tiles_still;
                gb.tiles_still_bad += fs.tiles_still_bad;
                if (detailed) {
                    bad_gave_up += fs.tiles_gave_up;
                    const uint64_t non_gu_bad = (fs.tiles_bad > fs.tiles_gave_up) ? (fs.tiles_bad - fs.tiles_gave_up) : 0;
                    // Estimate share of flow tiles that wrote (0,0) vs non-zero vector
                    uint64_t zf = 0, nz = 0;
                    for (int i = 0; i < fw * fh; ++i) {
                        const uint16_t hx = flow_rgba16f[size_t(i) * 4 + 0];
                        const uint16_t hy = flow_rgba16f[size_t(i) * 4 + 1];
                        if ((hx & 0x7FFFu) == 0 && (hy & 0x7FFFu) == 0) ++zf; else ++nz;
                    }
                    const double zfrac = (zf + nz > 0) ? double(zf) / double(zf + nz) : 0.0;
                    bad_zero_vec += uint64_t(std::llround(double(non_gu_bad) * zfrac));
                    bad_nonzero_vec += non_gu_bad - uint64_t(std::llround(double(non_gu_bad) * zfrac));
                }
            }
        }

        const auto sum = eval.summary();
        const double mean_age = frames_eval > 0 ? age_sum_ms / double(frames_eval) : 0.0;
        std::printf("  %-22s | ageMean=%5.1fms | BadAll=%5.2f%% | BadMov=%5.2f%% | BadStl=%5.3f%% | GaveUp=%5.2f%% | n=%llu\n",
                    tag, mean_age, sum.overall.bad_pct(), sum.overall.bad_moving_pct(),
                    sum.overall.bad_still_pct(), sum.overall.gave_up_pct(),
                    static_cast<unsigned long long>(frames_eval));
        if (detailed) {
            std::printf("    [by age bucket]   ");
            for (int i = 0; i < 4; ++i) {
                const auto& b = sum.by_age[size_t(i)];
                if (b.frames > 0)
                    std::printf("%s: n=%llu Mov=%.2f%% Stl=%.2f%%  ", Summary::age_label(i),
                                static_cast<unsigned long long>(b.frames), b.bad_moving_pct(), b.bad_still_pct());
            }
            std::printf("\n    [by corr->draw gap]");
            for (int g = 0; g < 5; ++g) {
                const auto& b = by_gap[size_t(g)];
                if (b.frames > 0)
                    std::printf(" gap=%d%s: n=%llu All=%.2f%% Mov=%.2f%%", g, g == 4 ? "+" : "",
                                static_cast<unsigned long long>(b.frames), b.bad_pct(), b.bad_moving_pct());
            }
            const uint64_t tb = bad_gave_up + bad_zero_vec + bad_nonzero_vec;
            if (tb > 0) {
                std::printf("\n    [bad cause est]   gave_up/OOB=%.1f%% | residual_bad=%.1f%% (zero-flow-share~%.1f%%, nonzero-vec~%.1f%%)\n",
                            100.0 * double(bad_gave_up) / double(tb),
                            100.0 * double(bad_zero_vec + bad_nonzero_vec) / double(tb),
                            100.0 * double(bad_zero_vec) / double(tb),
                            100.0 * double(bad_nonzero_vec) / double(tb));
            } else {
                std::printf("\n");
            }
        }
    };

    std::printf("\n=== RESIDUAL MISMATCH & LATE-APEX FRESHNESS ATTRIBUTION: %s ===\n", label.c_str());
    run_with_corr_advance(0,  "r40_8x8_recorded",     true);
    run_with_corr_advance(1,  "late_apex_+1_frame",   false);
    run_with_corr_advance(2,  "late_apex_+2_frames",  false);
    run_with_corr_advance(-1, "late_apex_zero_age",   false);
}

} // namespace

int main(int argc, char** argv) {
    bool self_test = false;
    bool attribute = false;
    std::string clip_path;
    std::string json_out;
    int stride = 1;
    for (int i = 1; i < argc; ++i) {
        std::string a(argv[i]);
        if (a == "--self-test") self_test = true;
        else if (a == "--attribute") attribute = true;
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
    if (attribute) {
        run_residual_attribution(clip, f32s, steps, stride, clip_path);
        return 0;
    }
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
