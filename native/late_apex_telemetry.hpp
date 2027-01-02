#pragma once
// HexEn r41 Late Apex — Read-Only Shadow Telemetry & Long-Draw Preemption Forensics (Sections 9 & 12).
//
// Portable C++20 header (zero Windows/Vulkan/D3D12 dependencies; shared across Windows ARM64,
// Linux, Android, Vulkan 1.4 Apex, DX12 Overlap, and offline synthetic benchmarks).
//
// Design invariants:
// - ZERO production overhead when disabled (enabled_ == false: O(1) early return, zero allocations).
// - ZERO sorting on the hot path: all percentiles and causal summaries are computed lazily in
//   summarize() at session snapshot/shutdown.
// - STRICT compatibility filtering: a newer correction completing inside [cpu_submit_ms, gpu_start_ms]
//   is counted as a safe candidate ONLY when out_gidx, history_gen, and fovea_exposure_hash match
//   AND corr.source_capture_ms <= draw.source_capture_ms + 0.5 ms (NEVER applies a future frame's
//   correction to an earlier drawn frame!).
// - Separates the offline oracle bound (margin = 0 ms, knowing exact gpu_start_ms) from a
//   production-feasible bound (margin = 1.5 ms before gpu_start_ms for upload + command submit).

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <mutex>
#include <vector>

namespace hexen::late_apex {

inline uint64_t hash_fovea_exposure(bool foveated, int grid_w, int grid_h,
                                    float center_scale_x, float center_scale_y,
                                    float white_nits, bool hdr, int action) noexcept {
    // 64-bit FNV-1a over immutable visual-compatibility parameters.
    uint64_t h = 14695981039346656037ull;
    auto mix = [&](uint64_t v) {
        h ^= v;
        h *= 1099511628211ull;
    };
    mix(uint64_t(foveated ? 1u : 0u));
    mix(uint64_t(uint32_t(grid_w)));
    mix(uint64_t(uint32_t(grid_h)));
    mix(uint64_t(int64_t(std::llround(double(center_scale_x) * 1000.0))));
    mix(uint64_t(int64_t(std::llround(double(center_scale_y) * 1000.0))));
    mix(uint64_t(int64_t(std::llround(double(white_nits) * 10.0))));
    mix(uint64_t(hdr ? 1u : 0u));
    mix(uint64_t(uint32_t(action)));
    return h;
}

struct CorrectionEvent {
    uint64_t corr_gen = 0;            // monotonically increasing ready_seq
    uint64_t source_seq = 0;          // capture ordinal if known (0 if timestamp-only)
    double source_capture_ms = 0.0;   // capture timestamp (wall ms) of the source frame
    double npu_done_ms = 0.0;         // wall ms when Hexagon V81 published the correction
    int out_gidx = -1;                // preset / output grid index
    uint64_t history_gen = 0;         // target/model/cut generation
    uint64_t fovea_hash = 0;          // hash of foveation + exposure + HDR parameters
    bool ever_displayed = false;      // true once consumed by at least one real draw
    bool missed_first_draw = false;   // true if it completed during a draw's [submit, gpu_start] window
};

struct DrawMetaTag {
    uint64_t draw_seq = 0;
    uint64_t source_capture_seq = 0;
    double source_capture_ms = 0.0;
    uint64_t selected_corr_gen = 0;
    double selected_corr_source_ms = 0;
    int out_gidx = -1;
    uint64_t history_gen = 0;
    uint64_t fovea_hash = 0;
    // r43 Step 2a short-queue predictor inputs captured at submit time (-1.0 if unavailable):
    double prev_game_present_gap_ms = -1.0;
    std::array<double, 4> last4_s2g_ms{{-1.0, -1.0, -1.0, -1.0}};
    double la_wait_ms = 0.0;
};

struct PerFrameShadowRow {
    double cap_to_submit_ms = 0.0;
    double submit_to_gpu_ms = -1.0;
    double gpu_exec_ms = -1.0;
    double own_result_ready_rel_ms = -1.0;      // npu_done_ms - source_capture_ms (-1 if unseen/incompat)
    double own_ready_before_gpu_start_ms = -1e9;// gpu_start_ms - npu_done_ms (positive => GPU latch eligible!)
    std::array<double, 4> last4_s2g_ms{{-1.0, -1.0, -1.0, -1.0}};
    double prev_game_present_gap_ms = -1.0;
    double la_wait_ms = 0.0;
    bool gpu_ts_valid = false;
};

struct DrawCompleteEvent {
    DrawMetaTag meta{};
    double cpu_submit_ms = 0.0;
    double gpu_start_ms = 0.0;
    double gpu_end_ms = 0.0;
    double flow_gpu_ms = 0.0;
    double recon_gpu_ms = 0.0;
    double present_qpc_ms = 0.0;
    bool gpu_ts_valid = false;
};

struct ShadowSummary {
    bool enabled = false;
    uint64_t draws_total = 0;
    uint64_t draws_with_gpu_ts = 0;
    uint64_t draws_with_newer_oracle = 0;
    uint64_t draws_with_newer_feasible = 0;
    uint64_t draws_with_own_frame_oracle = 0;
    uint64_t draws_with_own_frame_feasible = 0;
    uint64_t rejected_incompatible_count = 0;
    uint64_t rejected_future_frame_count = 0;

    double hit_rate_oracle_pct = 0.0;
    double hit_rate_feasible_pct = 0.0;
    double own_frame_hit_oracle_pct = 0.0;
    double own_frame_hit_feasible_pct = 0.0;

    // Baseline vs. projected source correction age (at draw submission)
    double base_age_p50_ms = 0.0;
    double base_age_p95_ms = 0.0;
    double oracle_age_p50_ms = 0.0;
    double oracle_age_p95_ms = 0.0;
    double feasible_age_p50_ms = 0.0;
    double feasible_age_p95_ms = 0.0;

    // Recoverable age across hits (and across all draws)
    double recoverable_oracle_mean_all_ms = 0.0;
    double recoverable_oracle_p50_hit_ms = 0.0;
    double recoverable_oracle_p95_hit_ms = 0.0;
    double recoverable_feasible_mean_all_ms = 0.0;
    double recoverable_feasible_p50_hit_ms = 0.0;
    double recoverable_feasible_p95_hit_ms = 0.0;

    // Inference utilization & avoided motion work
    uint64_t corrections_published = 0;
    uint64_t corrections_displayed = 0;
    uint64_t corrections_superseded_unused = 0;
    double unused_inference_pct = 0.0;
    uint64_t missed_first_draw_count = 0;
    uint64_t avoided_catchup_steps_oracle = 0;
    uint64_t avoided_catchup_steps_feasible = 0;

    // Section 12: Long GPU execution spans & preemption forensics
    uint64_t long_draws_over_10ms = 0;
    double long_draw_pct = 0.0;
    uint64_t recon_preempted_count = 0;
    double recon_preempted_pct = 0.0;
    uint64_t flow_stalled_count = 0;
    double submit_to_gpu_p50_ms = 0.0;
    double submit_to_gpu_p95_ms = 0.0;
    double gpu_exec_p50_ms = 0.0;
    double gpu_exec_p95_ms = 0.0;
    double recon_p50_ms = 0.0;
    double recon_p95_ms = 0.0;
    double long_draw_recon_p50_ms = 0.0;
    double long_draw_recon_p95_ms = 0.0;
    double long_draw_queue_wait_p50_ms = 0.0;
    double normal_draw_queue_wait_p50_ms = 0.0;
    double inter_submit_gap_p50_ms = 0.0;
    double prev_end_to_gpu_start_p50_ms = 0.0;

    // r43 Step 2a: Short-queue (<10 ms) & counterfactual GPU-side late-latch rates
    uint64_t short_queue_draws_under_10ms = 0;
    double short_queue_under_10ms_pct = 0.0;
    uint64_t gpu_latch_own_0ms = 0;
    uint64_t gpu_latch_own_2ms = 0;
    uint64_t gpu_latch_own_4ms = 0;
    double gpu_latch_own_0ms_pct = 0.0;
    double gpu_latch_own_2ms_pct = 0.0;
    double gpu_latch_own_4ms_pct = 0.0;
};

class ShadowTracker {
public:
    static constexpr double kFeasibleMarginMs = 1.5;   // CPU upload + cmd record/submit headroom
    static constexpr double kOwnFrameTolMs    = 2.0;   // Same capture source tolerance
    static constexpr double kFutureFrameTolMs = 0.5;   // Clock quantization tolerance for <= source_ms
    static constexpr size_t kMaxCorrRing      = 256;
    static constexpr size_t kMaxDrawSamples   = 8192;

    void set_enabled(bool enable) {
        std::lock_guard<std::mutex> lk(mu_);
        enabled_ = enable;
    }

    bool enabled() const noexcept {
        return enabled_;
    }

    void reset(bool enable = false) {
        std::lock_guard<std::mutex> lk(mu_);
        enabled_ = enable;
        corr_ring_.clear();
        draws_.clear();
        total_corr_published_ = 0;
        total_corr_displayed_ = 0;
        total_corr_superseded_unused_ = 0;
        total_missed_first_draw_ = 0;
        last_cpu_submit_ms_ = 0.0;
        last_gpu_end_ms_ = 0.0;
        has_prev_draw_ = false;
    }

    // Called from NPU producer thread when Hexagon V81 publishes a new completed correction.
    void record_npu_completion(const CorrectionEvent& ev) {
        if (!enabled_) return;
        std::lock_guard<std::mutex> lk(mu_);
        if (!enabled_) return;
        ++total_corr_published_;
        if (corr_ring_.size() >= kMaxCorrRing) {
            // Retire oldest ring entry into lifetime displayed/unused counters before evicting.
            retire_oldest_locked();
        }
        CorrectionEvent copy = ev;
        copy.ever_displayed = false;
        copy.missed_first_draw = false;
        corr_ring_.push_back(copy);
    }

    // Called when a draw retires and its calibrated GPU timestamps [gpu_start_ms, gpu_end_ms] are known.
    void record_draw_complete(const DrawCompleteEvent& ev) {
        if (!enabled_) return;
        std::lock_guard<std::mutex> lk(mu_);
        if (!enabled_) return;

        // Mark selected correction as displayed in the ring.
        if (ev.meta.selected_corr_gen > 0) {
            for (auto it = corr_ring_.rbegin(); it != corr_ring_.rend(); ++it) {
                if (it->corr_gen == ev.meta.selected_corr_gen) {
                    it->ever_displayed = true;
                    break;
                }
            }
        }

        DrawSample s{};
        s.gpu_ts_valid = ev.gpu_ts_valid &&
                         (ev.gpu_start_ms >= ev.cpu_submit_ms - 1.0) &&
                         (ev.gpu_end_ms >= ev.gpu_start_ms) &&
                         ((ev.gpu_end_ms - ev.cpu_submit_ms) < 500.0);
        s.submit_to_gpu_ms = s.gpu_ts_valid ? std::max(0.0, ev.gpu_start_ms - ev.cpu_submit_ms) : -1.0;
        s.gpu_exec_ms      = s.gpu_ts_valid ? std::max(0.0, ev.gpu_end_ms - ev.gpu_start_ms) : -1.0;
        s.flow_gpu_ms      = std::max(0.0, ev.flow_gpu_ms);
        s.recon_gpu_ms     = std::max(0.0, ev.recon_gpu_ms);
        s.cap_to_submit_ms = (ev.meta.source_capture_ms > 0.0 && ev.cpu_submit_ms >= ev.meta.source_capture_ms)
            ? (ev.cpu_submit_ms - ev.meta.source_capture_ms) : 0.0;
        s.last4_s2g_ms     = ev.meta.last4_s2g_ms;
        s.prev_game_present_gap_ms = ev.meta.prev_game_present_gap_ms;
        s.la_wait_ms       = ev.meta.la_wait_ms;

        // Locate this frame's OWN compatible correction (whether it finished before OR after gpu_start_ms)
        // for Step 2a own-result-ready timing and counterfactual GPU-latch shares (0/2/4 ms margins).
        if (ev.meta.source_capture_ms > 0.0) {
            for (auto it = corr_ring_.rbegin(); it != corr_ring_.rend(); ++it) {
                if (it->out_gidx != ev.meta.out_gidx ||
                    it->history_gen != ev.meta.history_gen ||
                    it->fovea_hash != ev.meta.fovea_hash) {
                    continue;
                }
                if (std::fabs(it->source_capture_ms - ev.meta.source_capture_ms) <= kOwnFrameTolMs) {
                    if (it->npu_done_ms >= ev.meta.source_capture_ms - 1.0 &&
                        it->npu_done_ms - ev.meta.source_capture_ms < 500.0) {
                        s.own_result_ready_rel_ms = std::max(0.0, it->npu_done_ms - ev.meta.source_capture_ms);
                        if (s.gpu_ts_valid) {
                            s.own_ready_before_gpu_start_ms = ev.gpu_start_ms - it->npu_done_ms;
                            s.has_own_ready_margin = true;
                        }
                    }
                    break;
                }
            }
        }

        if (has_prev_draw_ && ev.cpu_submit_ms >= last_cpu_submit_ms_) {
            const double isg = ev.cpu_submit_ms - last_cpu_submit_ms_;
            if (isg >= 0.0 && isg < 500.0) s.inter_submit_gap_ms = isg;
        }
        if (has_prev_draw_ && s.gpu_ts_valid && last_gpu_end_ms_ > 0.0) {
            const double gap = ev.gpu_start_ms - last_gpu_end_ms_;
            if (gap > -50.0 && gap < 500.0) s.prev_end_to_gpu_start_ms = gap;
        }
        if (ev.cpu_submit_ms > 0.0) {
            last_cpu_submit_ms_ = ev.cpu_submit_ms;
            if (s.gpu_ts_valid) last_gpu_end_ms_ = ev.gpu_end_ms;
            has_prev_draw_ = true;
        }

        const bool has_age = (ev.meta.source_capture_ms > 0.0 && ev.meta.selected_corr_source_ms > 0.0 &&
                              ev.meta.source_capture_ms >= ev.meta.selected_corr_source_ms);
        s.has_age = has_age;
        s.base_age_ms = has_age ? (ev.meta.source_capture_ms - ev.meta.selected_corr_source_ms) : 0.0;
        s.oracle_age_ms = s.base_age_ms;
        s.feasible_age_ms = s.base_age_ms;

        // Scan completed corrections for any newer, strictly compatible candidate completing in
        // [cpu_submit_ms, gpu_start_ms] (oracle) and [cpu_submit_ms, gpu_start_ms - margin] (feasible).
        if (s.gpu_ts_valid && ev.meta.selected_corr_gen > 0) {
            const double win_start = ev.cpu_submit_ms;
            const double win_oracle_end = ev.gpu_start_ms;
            const double win_feas_end = ev.gpu_start_ms - kFeasibleMarginMs;

            double best_oracle_src = ev.meta.selected_corr_source_ms;
            double best_feas_src   = ev.meta.selected_corr_source_ms;
            uint64_t best_oracle_gen = ev.meta.selected_corr_gen;
            uint64_t best_feas_gen   = ev.meta.selected_corr_gen;

            for (auto& c : corr_ring_) {
                if (c.corr_gen <= ev.meta.selected_corr_gen) continue;
                if (c.npu_done_ms < win_start || c.npu_done_ms > win_oracle_end) continue;

                // Strict compatibility gate
                if (c.out_gidx != ev.meta.out_gidx ||
                    c.history_gen != ev.meta.history_gen ||
                    c.fovea_hash != ev.meta.fovea_hash) {
                    ++s.rejected_incompatible;
                    continue;
                }
                // Causal non-future gate: never apply a future source frame's correction to an earlier draw!
                if (ev.meta.source_capture_ms > 0.0 &&
                    c.source_capture_ms > ev.meta.source_capture_ms + kFutureFrameTolMs) {
                    ++s.rejected_future_frame;
                    continue;
                }

                // Valid causal in-window candidate!
                c.missed_first_draw = true;
                if (c.corr_gen > best_oracle_gen && c.source_capture_ms >= best_oracle_src) {
                    best_oracle_gen = c.corr_gen;
                    best_oracle_src = c.source_capture_ms;
                }
                if (c.npu_done_ms <= win_feas_end &&
                    c.corr_gen > best_feas_gen && c.source_capture_ms >= best_feas_src) {
                    best_feas_gen = c.corr_gen;
                    best_feas_src = c.source_capture_ms;
                }
            }

            if (best_oracle_gen > ev.meta.selected_corr_gen) {
                s.hit_oracle = true;
                s.recoverable_oracle_ms = std::max(0.0, best_oracle_src - ev.meta.selected_corr_source_ms);
                s.oracle_age_ms = has_age ? std::max(0.0, ev.meta.source_capture_ms - best_oracle_src) : 0.0;
                if (ev.meta.source_capture_ms > 0.0 &&
                    std::fabs(ev.meta.source_capture_ms - best_oracle_src) <= kOwnFrameTolMs) {
                    s.own_frame_oracle = true;
                }
                const double cad = (s.inter_submit_gap_ms > 8.0) ? s.inter_submit_gap_ms : 25.0;
                s.avoided_steps_oracle = uint32_t(std::max<int64_t>(1, std::llround(s.recoverable_oracle_ms / cad)));
            }
            if (best_feas_gen > ev.meta.selected_corr_gen) {
                s.hit_feasible = true;
                s.recoverable_feasible_ms = std::max(0.0, best_feas_src - ev.meta.selected_corr_source_ms);
                s.feasible_age_ms = has_age ? std::max(0.0, ev.meta.source_capture_ms - best_feas_src) : 0.0;
                if (ev.meta.source_capture_ms > 0.0 &&
                    std::fabs(ev.meta.source_capture_ms - best_feas_src) <= kOwnFrameTolMs) {
                    s.own_frame_feasible = true;
                }
                const double cad = (s.inter_submit_gap_ms > 8.0) ? s.inter_submit_gap_ms : 25.0;
                s.avoided_steps_feasible = uint32_t(std::max<int64_t>(1, std::llround(s.recoverable_feasible_ms / cad)));
            }
        }

        if (draws_.size() < kMaxDrawSamples) {
            draws_.push_back(s);
        }
    }

    // Compute full statistical summary lazily (ONLY at session end / snapshot, NEVER on hot path!).
    ShadowSummary summarize() const {
        std::lock_guard<std::mutex> lk(mu_);
        ShadowSummary out{};
        out.enabled = enabled_;
        out.draws_total = draws_.size();

        // Combine retired + live ring inference counts
        uint64_t disp = total_corr_displayed_;
        uint64_t unused = total_corr_superseded_unused_;
        uint64_t missed = total_missed_first_draw_;
        // Leave the most recent 2 entries out of "unused" because they may still be pending next draw
        const size_t settle_n = (corr_ring_.size() > 2) ? (corr_ring_.size() - 2) : 0;
        for (size_t i = 0; i < corr_ring_.size(); ++i) {
            const auto& c = corr_ring_[i];
            if (c.ever_displayed) ++disp;
            else if (i < settle_n) ++unused;
            if (c.missed_first_draw) ++missed;
        }
        out.corrections_published = total_corr_published_;
        out.corrections_displayed = disp;
        out.corrections_superseded_unused = unused;
        const uint64_t settled_tot = disp + unused;
        out.unused_inference_pct = settled_tot > 0 ? (100.0 * double(unused) / double(settled_tot)) : 0.0;
        out.missed_first_draw_count = missed;

        if (draws_.empty()) return out;

        std::vector<double> base_ages, oracle_ages, feas_ages;
        std::vector<double> recov_oracle_hits, recov_feas_hits;
        std::vector<double> sub_to_gpu, gpu_exec, recon_all, long_recon, long_qw, norm_qw, isg_all, prev_gap_all;
        double recov_oracle_sum = 0.0, recov_feas_sum = 0.0;

        for (const auto& d : draws_) {
            out.rejected_incompatible_count += d.rejected_incompatible;
            out.rejected_future_frame_count += d.rejected_future_frame;
            if (d.inter_submit_gap_ms >= 0.0) isg_all.push_back(d.inter_submit_gap_ms);
            if (!d.gpu_ts_valid) continue;

            ++out.draws_with_gpu_ts;
            sub_to_gpu.push_back(d.submit_to_gpu_ms);
            if (d.submit_to_gpu_ms < 10.0) ++out.short_queue_draws_under_10ms;
            if (d.has_own_ready_margin) {
                if (d.own_ready_before_gpu_start_ms >= 0.0) ++out.gpu_latch_own_0ms;
                if (d.own_ready_before_gpu_start_ms >= 2.0) ++out.gpu_latch_own_2ms;
                if (d.own_ready_before_gpu_start_ms >= 4.0) ++out.gpu_latch_own_4ms;
            }
            gpu_exec.push_back(d.gpu_exec_ms);
            if (d.recon_gpu_ms > 0.0) recon_all.push_back(d.recon_gpu_ms);
            if (d.prev_end_to_gpu_start_ms > -49.0) prev_gap_all.push_back(d.prev_end_to_gpu_start_ms);

            const bool is_long = (d.gpu_exec_ms > 10.0);
            if (is_long) {
                ++out.long_draws_over_10ms;
                long_qw.push_back(d.submit_to_gpu_ms);
                if (d.recon_gpu_ms > 0.0) long_recon.push_back(d.recon_gpu_ms);
                if (d.recon_gpu_ms > 10.0 && d.flow_gpu_ms < 2.0) ++out.recon_preempted_count;
                else if (d.flow_gpu_ms > 5.0) ++out.flow_stalled_count;
            } else {
                norm_qw.push_back(d.submit_to_gpu_ms);
            }

            if (d.has_age) {
                base_ages.push_back(d.base_age_ms);
                oracle_ages.push_back(d.oracle_age_ms);
                feas_ages.push_back(d.feasible_age_ms);
            }
            if (d.hit_oracle) {
                ++out.draws_with_newer_oracle;
                recov_oracle_sum += d.recoverable_oracle_ms;
                recov_oracle_hits.push_back(d.recoverable_oracle_ms);
                out.avoided_catchup_steps_oracle += d.avoided_steps_oracle;
                if (d.own_frame_oracle) ++out.draws_with_own_frame_oracle;
            }
            if (d.hit_feasible) {
                ++out.draws_with_newer_feasible;
                recov_feas_sum += d.recoverable_feasible_ms;
                recov_feas_hits.push_back(d.recoverable_feasible_ms);
                out.avoided_catchup_steps_feasible += d.avoided_steps_feasible;
                if (d.own_frame_feasible) ++out.draws_with_own_frame_feasible;
            }
        }

        auto pct = [](std::vector<double>& v, double q) -> double {
            if (v.empty()) return 0.0;
            std::sort(v.begin(), v.end());
            const size_t i = std::min(v.size() - 1, size_t(std::ceil(q * double(v.size()))) - 1);
            return v[i];
        };

        if (out.draws_with_gpu_ts > 0) {
            const double inv = 100.0 / double(out.draws_with_gpu_ts);
            out.hit_rate_oracle_pct = double(out.draws_with_newer_oracle) * inv;
            out.hit_rate_feasible_pct = double(out.draws_with_newer_feasible) * inv;
            out.own_frame_hit_oracle_pct = double(out.draws_with_own_frame_oracle) * inv;
            out.own_frame_hit_feasible_pct = double(out.draws_with_own_frame_feasible) * inv;
            out.recoverable_oracle_mean_all_ms = recov_oracle_sum / double(out.draws_with_gpu_ts);
            out.recoverable_feasible_mean_all_ms = recov_feas_sum / double(out.draws_with_gpu_ts);
            out.long_draw_pct = double(out.long_draws_over_10ms) * inv;
            out.recon_preempted_pct = double(out.recon_preempted_count) * inv;
            out.short_queue_under_10ms_pct = double(out.short_queue_draws_under_10ms) * inv;
            out.gpu_latch_own_0ms_pct = double(out.gpu_latch_own_0ms) * inv;
            out.gpu_latch_own_2ms_pct = double(out.gpu_latch_own_2ms) * inv;
            out.gpu_latch_own_4ms_pct = double(out.gpu_latch_own_4ms) * inv;
        }

        out.base_age_p50_ms = pct(base_ages, 0.50);
        out.base_age_p95_ms = pct(base_ages, 0.95);
        out.oracle_age_p50_ms = pct(oracle_ages, 0.50);
        out.oracle_age_p95_ms = pct(oracle_ages, 0.95);
        out.feasible_age_p50_ms = pct(feas_ages, 0.50);
        out.feasible_age_p95_ms = pct(feas_ages, 0.95);

        out.recoverable_oracle_p50_hit_ms = pct(recov_oracle_hits, 0.50);
        out.recoverable_oracle_p95_hit_ms = pct(recov_oracle_hits, 0.95);
        out.recoverable_feasible_p50_hit_ms = pct(recov_feas_hits, 0.50);
        out.recoverable_feasible_p95_hit_ms = pct(recov_feas_hits, 0.95);

        out.submit_to_gpu_p50_ms = pct(sub_to_gpu, 0.50);
        out.submit_to_gpu_p95_ms = pct(sub_to_gpu, 0.95);
        out.gpu_exec_p50_ms = pct(gpu_exec, 0.50);
        out.gpu_exec_p95_ms = pct(gpu_exec, 0.95);
        out.recon_p50_ms = pct(recon_all, 0.50);
        out.recon_p95_ms = pct(recon_all, 0.95);
        out.long_draw_recon_p50_ms = pct(long_recon, 0.50);
        out.long_draw_recon_p95_ms = pct(long_recon, 0.95);
        out.long_draw_queue_wait_p50_ms = pct(long_qw, 0.50);
        out.normal_draw_queue_wait_p50_ms = pct(norm_qw, 0.50);
        out.inter_submit_gap_p50_ms = pct(isg_all, 0.50);
        out.prev_end_to_gpu_start_p50_ms = pct(prev_gap_all, 0.50);
        return out;
    }

    // Export per-frame Step 2a shadow rows lazily at session write (zero hot-path cost).
    std::vector<PerFrameShadowRow> per_frame_rows() const {
        std::lock_guard<std::mutex> lk(mu_);
        std::vector<PerFrameShadowRow> out;
        if (!enabled_) return out;
        out.reserve(draws_.size());
        for (const auto& d : draws_) {
            if (!d.gpu_ts_valid) continue;
            PerFrameShadowRow r{};
            r.cap_to_submit_ms = d.cap_to_submit_ms;
            r.submit_to_gpu_ms = d.submit_to_gpu_ms;
            r.gpu_exec_ms = d.gpu_exec_ms;
            r.own_result_ready_rel_ms = d.own_result_ready_rel_ms;
            r.own_ready_before_gpu_start_ms = d.has_own_ready_margin ? d.own_ready_before_gpu_start_ms : -1e9;
            r.last4_s2g_ms = d.last4_s2g_ms;
            r.prev_game_present_gap_ms = d.prev_game_present_gap_ms;
            r.la_wait_ms = d.la_wait_ms;
            r.gpu_ts_valid = true;
            out.push_back(r);
        }
        return out;
    }

private:
    struct DrawSample {
        bool gpu_ts_valid = false;
        bool has_age = false;
        bool hit_oracle = false;
        bool hit_feasible = false;
        bool own_frame_oracle = false;
        bool own_frame_feasible = false;
        bool has_own_ready_margin = false;
        uint32_t rejected_incompatible = 0;
        uint32_t rejected_future_frame = 0;
        uint32_t avoided_steps_oracle = 0;
        uint32_t avoided_steps_feasible = 0;
        double base_age_ms = 0.0;
        double oracle_age_ms = 0.0;
        double feasible_age_ms = 0.0;
        double recoverable_oracle_ms = 0.0;
        double recoverable_feasible_ms = 0.0;
        double cap_to_submit_ms = 0.0;
        double submit_to_gpu_ms = -1.0;
        double gpu_exec_ms = -1.0;
        double flow_gpu_ms = 0.0;
        double recon_gpu_ms = 0.0;
        double own_result_ready_rel_ms = -1.0;
        double own_ready_before_gpu_start_ms = -1e9;
        std::array<double, 4> last4_s2g_ms{{-1.0, -1.0, -1.0, -1.0}};
        double prev_game_present_gap_ms = -1.0;
        double la_wait_ms = 0.0;
        double inter_submit_gap_ms = -1.0;
        double prev_end_to_gpu_start_ms = -100.0;
    };

    void retire_oldest_locked() {
        if (corr_ring_.empty()) return;
        const auto& old = corr_ring_.front();
        if (old.ever_displayed) ++total_corr_displayed_;
        else ++total_corr_superseded_unused_;
        if (old.missed_first_draw) ++total_missed_first_draw_;
        corr_ring_.erase(corr_ring_.begin());
    }

    mutable std::mutex mu_;
    bool enabled_ = false;
    std::vector<CorrectionEvent> corr_ring_;
    std::vector<DrawSample> draws_;
    uint64_t total_corr_published_ = 0;
    uint64_t total_corr_displayed_ = 0;
    uint64_t total_corr_superseded_unused_ = 0;
    uint64_t total_missed_first_draw_ = 0;
    double last_cpu_submit_ms_ = 0.0;
    double last_gpu_end_ms_ = 0.0;
    bool has_prev_draw_ = false;
};

} // namespace hexen::late_apex
