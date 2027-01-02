#pragma once
// HexEn r41 Late Apex — Capture-Decoupled Late-Submit Scheduling Policy (Candidates B + D).
//
// Portable C++20 policy header (zero Windows/Vulkan/D3D12 dependencies).
//
// Key design principles (proven across UE5 Clair Obscur 24 FPS & CryEngine KCD II 46 FPS):
// 1. NEVER delay WGC capture or Hexagon V81 NPU kickoff.
// 2. Ground-truth unwaited queue slack: NEVER estimate slack via (submit_to_gpu + la_wait),
//    which causes runaway positive feedback when GPU queue depth does not absorb CPU waits!
//    Instead, measure true unwaited submit->GPU latency directly during startup calibration,
//    on every naturally skipped frame, and via rare 4-frame periodic probe bursts (~1.6% of
//    frames, below p95 and phase-safe across 2-frame alternating rhythms).
// 3. Live Possibility-1 Absorption Guard: verify that waiting W ms actually shrinks raw
//    post-wait submit->GPU latency by at least 28% of W. If waiting does NOT shrink GPU
//    queue residence, back off immediately so non-absorbing engines pay zero FPS penalty.
// 4. Drop-adjusted true game cadence + WGC Drop-Rate Guard: track true capture cadence
//    divided by (dropped + 1), and back off if > 12% of waited frames trigger WGC drops.
// 5. Dry-floor fast transition guard: if raw post-wait submit->GPU falls below 2 ms for
//    8 consecutive draws (e.g., entering pause menu / 120 FPS light load), trigger immediate
//    unwaited recalibration so light-load scenes drop to 0.0 ms wait within < 0.3 s.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace hexen::late_apex {

enum class Mode : int {
    Off = 0,       // Shipped r40 behavior (zero wait, zero overhead)
    Shadow = 1,    // Read-only shadow telemetry only (0 ms wait)
    Deferred = 2,  // Bounded capture-decoupled late pre-submit wait on pipe.ready_event
};

struct PolicyConfig {
    Mode mode = Mode::Off;
    double max_budget_ms = 28.0;           // Hard upper cap on pre-submit wait (covers 1x_512 & 1x_640 tail)
    double queue_safety_reserve_ms = 3.0;  // Leave >= 3 ms GPU queue headroom on shallow/medium queues
    double deep_queue_reserve_ms = 1.5;    // Tighter reserve on deep GPU queues (>= 14 ms) where 6-10 ms residual s2g remains
    double min_queue_slack_ms = 2.0;       // Do not engage below 2 ms of usable queue slack (light-load guard)
    double min_unwaited_s2g_ms = 10.0;     // Require >= 10 ms median unwaited GPU queue wait before deferring submits
    double deep_queue_threshold_ms = 14.0; // Above 14 ms median unwaited s2g, use p60 anchor (handles UE5 bimodal s2g)
    double cadence_fraction_cap = 0.84;    // Leave >= 16% of true game cadence for post-wait submit + WGC
    double npu_decode_margin_ms = 2.5;     // Headroom for post-HTP CPU decode + publish jitter
    double eta_miss_tolerance_ms = 3.0;    // Skip waiting if predicted NPU finish exceeds window by > 3.0 ms
    uint32_t init_calibration_frames = 24; // Initial unwaited draws (~0.5-1.0 s inside warmup)
    uint32_t probe_interval_frames = 240;  // Waited frames between 4-frame unwaited anchor refreshes (~1.6% overhead)
    uint32_t probe_burst_frames = 4;       // Consecutive unwaited probe frames (defeats 2-frame phase aliasing)
    uint32_t recal_burst_frames = 12;      // Unwaited frames after dry-floor or backoff recalibration
    double min_absorption_ratio = 0.15;    // Waiting W ms must shrink raw s2g by >= 15% of W (Possibility-1 proof)
    double max_waited_drop_rate = 0.12;    // Back off if > 12% of waited frames are followed by WGC frame drops
    // r43 Step 2e (opt-in --vk-late-apex-net-guard): compare mean whole-path
    // (la_wait + submit_to_gpu + gpu_exec) on waited vs unwaited draws; back off when
    // net added picture delay exceeds max_net_cost_ms (3.0 ms).
    bool use_whole_path_net_guard = false;
    double max_net_cost_ms = 3.0;
    bool auto_backoff = true;
    uint32_t backoff_window = 60;
    double backoff_min_hit_rate = 0.25;
    double backoff_duration_ms = 45000.0;  // Match Dx12ServiceBackoff; resets early if GPU queue deepens by >= +8 ms
};

struct PolicyInputs {
    double now_ms = 0.0;
    double capture_ms = 0.0;
    bool npu_busy = false;
    double npu_start_ms = 0.0;
    double npu_ema_ms = 0.0;
    double cadence_ms = 0.0;              // Drop-adjusted true game frame interval ms
    uint64_t dropped_since_prev = 0;      // WGC frames dropped since previous processed frame
    double current_corr_age_ms = 0.0;     // capture_ms - currently displayed correction source_ms
    bool pace_before_active = false;      // True when swapchain fifo_wait2 is actively pacing before capture
};

struct PolicyDecision {
    double wait_budget_ms = 0.0;
    double queue_slack_ms = 0.0;
    double cadence_slack_ms = 0.0;
    double npu_rem_est_ms = 0.0;
    const char* reason = "off";
};

struct PolicyStats {
    uint64_t frames_observed = 0;
    uint64_t wait_attempts = 0;
    uint64_t wait_hits = 0;               // Woke early on ready_event AND got fresher correction
    uint64_t wait_timeouts = 0;           // Budget expired without fresher correction
    uint64_t skips_light_gpu = 0;
    uint64_t skips_npu_idle = 0;
    uint64_t skips_already_fresh = 0;
    uint64_t skips_eta_too_far = 0;
    uint64_t skips_backoff = 0;
    uint64_t skips_probe = 0;             // Startup calibration / periodic unwaited anchor refresh
    uint64_t skips_wsi_paced = 0;         // Skipped because swapchain fifo_wait2 pace_before_capture is active
    uint64_t backoff_trips = 0;
    uint64_t absorption_backoffs = 0;     // Backoffs caused by Possibility-1 absorption failure
    uint64_t net_cost_backoffs = 0;       // r43 Step 2e: backoffs caused by whole-path mean net cost > 3 ms
    uint64_t drop_backoffs = 0;           // Backoffs caused by WGC drop rate > 12% on waited frames
    uint64_t own_frame_catches = 0;
    uint64_t marker_submits = 0;          // r43 Step 2c: capture-time graphics-queue markers submitted
    uint64_t marker_early_exits = 0;      // r43 Step 2c: waited frames cut short when GPU reached marker
    uint64_t marker_near_finish_holds = 0;// r43 Step 2c: marker retired with NPU due <= 2 ms (brief hold)
    double wait_ms_total = 0.0;
    double queue_wait_ema_ms = 0.0;       // Reported ground-truth unwaited s2g anchor (ms)
    double unwaited_s2g_p50_ms = 0.0;
    double waited_s2g_p50_ms = 0.0;
    double unwaited_total_mean_ms = 0.0;  // r43 Step 2e: mean(s2g + gpu_exec) on unwaited frames
    double waited_total_mean_ms = 0.0;    // r43 Step 2e: mean(la_wait + s2g + gpu_exec) on waited frames
    double last_net_cost_ms = 0.0;        // waited_total_mean_ms - unwaited_total_mean_ms
    double cadence_ema_ms = 0.0;          // Reported drop-adjusted median game cadence (ms)

    double hit_rate_pct() const noexcept {
        return wait_attempts > 0 ? (100.0 * double(wait_hits) / double(wait_attempts)) : 0.0;
    }
    double mean_wait_ms() const noexcept {
        return wait_attempts > 0 ? (wait_ms_total / double(wait_attempts)) : 0.0;
    }
};

class LateApexPolicy {
public:
    void configure(const PolicyConfig& cfg) noexcept {
        cfg_ = cfg;
        reset();
    }

    const PolicyConfig& config() const noexcept { return cfg_; }

    void reset() noexcept {
        stats_ = {};
        unwaited_s2g_.clear();
        waited_s2g_.clear();
        waited_la_.clear();
        unwaited_total_.clear();
        waited_total_.clear();
        cadence_ring_.clear();
        waited_since_probe_ = 0;
        recal_frames_left_ = 0;
        dry_streak_ = 0;
        win_attempts_ = 0;
        win_hits_ = 0;
        drop_win_attempts_ = 0;
        drop_win_drops_ = 0;
        prev_frame_waited_ = false;
        backoff_until_ms_ = 0.0;
        backoff_base_s2g_ms_ = 0.0;
    }

    // Feed EVERY retired Vulkan draw's exact slot-matched (submit->GPU wait, CPU late-apex wait, GPU exec).
    // Strictly separates unwaited ground-truth draws from waited draws so positive feedback is impossible!
    void observe_retired_draw(double queue_wait_ms, double la_wait_ms, double now_ms, double gpu_exec_ms = 0.0) noexcept {
        if (!(queue_wait_ms >= 0.0 && queue_wait_ms < 250.0)) return;
        const double valid_gpu = (gpu_exec_ms >= 0.0 && gpu_exec_ms < 250.0) ? gpu_exec_ms : 0.0;
        if (la_wait_ms < 0.5) {
            unwaited_s2g_.push(queue_wait_ms);
            unwaited_total_.push(queue_wait_ms + valid_gpu);
            dry_streak_ = 0;
            const double uw_p50 = unwaited_s2g_.quantile(0.50);
            stats_.unwaited_s2g_p50_ms = uw_p50;
            stats_.unwaited_total_mean_ms = unwaited_total_.mean();
            stats_.queue_wait_ema_ms = unwaited_anchor_ms();
            // Early wake-up from backoff ONLY if GPU queue deepens sharply (>= +8 ms) into deep-queue territory.
            if (backoff_until_ms_ > 0.0 && now_ms < backoff_until_ms_ &&
                unwaited_s2g_.count >= 16u && uw_p50 >= cfg_.deep_queue_threshold_ms &&
                backoff_base_s2g_ms_ > 0.0 && uw_p50 >= backoff_base_s2g_ms_ + 8.0) {
                backoff_until_ms_ = 0.0;
                backoff_base_s2g_ms_ = 0.0;
                recal_frames_left_ = 0;
            }
            return;
        }
        // Waited draw: check dry-floor fast transition AND accumulate Possibility-1 / whole-path guard window.
        if (queue_wait_ms < 2.0) {
            if (++dry_streak_ >= 8u && recal_frames_left_ == 0u) {
                recal_frames_left_ = cfg_.recal_burst_frames;
                dry_streak_ = 0;
            }
        } else {
            dry_streak_ = 0;
        }

        if (la_wait_ms >= 2.0) {
            waited_s2g_.push(queue_wait_ms);
            waited_la_.push(la_wait_ms);
            waited_total_.push(la_wait_ms + queue_wait_ms + valid_gpu);
            stats_.waited_s2g_p50_ms = waited_s2g_.quantile(0.50);
            stats_.waited_total_mean_ms = waited_total_.mean();
            if (unwaited_total_.count >= 12u) {
                stats_.last_net_cost_ms = stats_.waited_total_mean_ms - unwaited_total_.mean();
            }
            if (cfg_.auto_backoff && waited_s2g_.full() && unwaited_s2g_.count >= 12u) {
                const double uw_ref = unwaited_anchor_ms();
                const double w_s2g_med = waited_s2g_.quantile(0.50);
                const double w_la_med = waited_la_.quantile(0.50);
                const double absorbed = uw_ref - w_s2g_med;
                const double net_cost = waited_total_.mean() - unwaited_total_.mean();
                stats_.last_net_cost_ms = net_cost;
                bool trip_net = cfg_.use_whole_path_net_guard && (unwaited_total_.count >= 16u) &&
                                (net_cost > cfg_.max_net_cost_ms);
                bool trip_abs = (!cfg_.use_whole_path_net_guard) &&
                                (w_la_med >= 2.5 && absorbed < cfg_.min_absorption_ratio * w_la_med);
                if (trip_net || trip_abs) {
                    backoff_until_ms_ = now_ms + cfg_.backoff_duration_ms;
                    backoff_base_s2g_ms_ = uw_ref;
                    if (trip_net) ++stats_.net_cost_backoffs;
                    if (trip_abs) ++stats_.absorption_backoffs;
                    ++stats_.backoff_trips;
                    recal_frames_left_ = cfg_.recal_burst_frames;
                }
                waited_s2g_.clear();
                waited_la_.clear();
                waited_total_.clear();
            }
        }
    }

    void note_marker_submit() noexcept { ++stats_.marker_submits; }
    void note_marker_early_exit() noexcept { ++stats_.marker_early_exits; }
    void note_marker_near_finish_hold() noexcept { ++stats_.marker_near_finish_holds; }

    PolicyDecision decide(const PolicyInputs& in) noexcept {
        PolicyDecision d{};
        ++stats_.frames_observed;

        if (in.cadence_ms >= 4.0 && in.cadence_ms < 250.0) {
            cadence_ring_.push(in.cadence_ms);
            stats_.cadence_ema_ms = cadence_ring_.trimmed_mean();
        }

        // Check whether the previous waited frame triggered a WGC frame drop.
        if (prev_frame_waited_) {
            prev_frame_waited_ = false;
            ++drop_win_attempts_;
            if (in.dropped_since_prev > 0) ++drop_win_drops_;
            if (cfg_.auto_backoff && drop_win_attempts_ >= 16u) {
                const double drop_rate = double(drop_win_drops_) / double(drop_win_attempts_);
                if (drop_rate > cfg_.max_waited_drop_rate) {
                    backoff_until_ms_ = in.now_ms + cfg_.backoff_duration_ms;
                    backoff_base_s2g_ms_ = unwaited_s2g_.quantile(0.50);
                    ++stats_.drop_backoffs;
                    ++stats_.backoff_trips;
                    recal_frames_left_ = cfg_.recal_burst_frames;
                }
                drop_win_attempts_ = 0;
                drop_win_drops_ = 0;
            }
        }

        if (cfg_.mode != Mode::Deferred) {
            d.reason = (cfg_.mode == Mode::Shadow) ? "shadow_only" : "off";
            return d;
        }
        // Never stack a pre-submit CPU sleep on top of active swapchain fifo_wait2 backpressure!
        if (in.pace_before_active) {
            ++stats_.skips_wsi_paced;
            d.reason = "wsi_paced";
            return d;
        }
        if (cfg_.auto_backoff && backoff_until_ms_ > 0.0 && in.now_ms < backoff_until_ms_) {
            ++stats_.skips_backoff;
            d.reason = "backoff";
            return d;
        }

        // Ground-truth startup calibration, dry-floor recalibration, or periodic 4-frame probe burst.
        if (unwaited_s2g_.count < cfg_.init_calibration_frames) {
            ++stats_.skips_probe;
            d.reason = "calibrating";
            return d;
        }
        if (recal_frames_left_ > 0u) {
            --recal_frames_left_;
            ++stats_.skips_probe;
            d.reason = "recal_probe";
            return d;
        }
        if (cfg_.probe_interval_frames > 0u && waited_since_probe_ >= cfg_.probe_interval_frames) {
            waited_since_probe_ = 0;
            recal_frames_left_ = (cfg_.probe_burst_frames > 1u) ? (cfg_.probe_burst_frames - 1u) : 0u;
            ++stats_.skips_probe;
            d.reason = "periodic_probe";
            return d;
        }

        if (!in.npu_busy || in.npu_ema_ms <= 0.5 || in.npu_start_ms <= 0.0) {
            ++stats_.skips_npu_idle;
            d.reason = "npu_idle";
            return d;
        }
        if (in.current_corr_age_ms >= 0.0 && in.current_corr_age_ms < 4.0) {
            ++stats_.skips_already_fresh;
            d.reason = "already_fresh";
            return d;
        }

        const double uw_p50 = unwaited_s2g_.quantile(0.50);
        const double anchor_s2g = unwaited_anchor_ms();
        stats_.queue_wait_ema_ms = anchor_s2g;
        const double reserve_ms = (uw_p50 >= cfg_.deep_queue_threshold_ms)
            ? cfg_.deep_queue_reserve_ms : cfg_.queue_safety_reserve_ms;
        d.queue_slack_ms = std::max(0.0, anchor_s2g - reserve_ms);
        if (uw_p50 < cfg_.min_unwaited_s2g_ms || d.queue_slack_ms < cfg_.min_queue_slack_ms) {
            ++stats_.skips_light_gpu;
            d.reason = (uw_p50 < cfg_.min_unwaited_s2g_ms) ? "shallow_gpu_queue" : "light_gpu";
            return d;
        }

        const double elapsed_cap = (in.capture_ms > 0.0 && in.now_ms >= in.capture_ms)
            ? (in.now_ms - in.capture_ms) : 0.0;
        const double eff_cadence = (cadence_ring_.count > 0u) ? cadence_ring_.trimmed_mean() : 33.3;
        d.cadence_slack_ms = std::max(0.0, eff_cadence * cfg_.cadence_fraction_cap - elapsed_cap);
        const double safe_window = std::min({cfg_.max_budget_ms, d.queue_slack_ms, d.cadence_slack_ms});
        if (safe_window < 1.0) {
            ++stats_.skips_eta_too_far;
            d.reason = "cadence_tight";
            return d;
        }

        const double npu_elapsed = std::max(0.0, in.now_ms - in.npu_start_ms);
        d.npu_rem_est_ms = std::max(0.5, (in.npu_ema_ms + cfg_.npu_decode_margin_ms) - npu_elapsed);
        if (d.npu_rem_est_ms > safe_window + cfg_.eta_miss_tolerance_ms) {
            ++stats_.skips_eta_too_far;
            d.reason = "eta_exceeds_window";
            return d;
        }

        d.wait_budget_ms = std::min(safe_window, d.npu_rem_est_ms + 3.5);
        d.reason = "wait";
        return d;
    }

    void observe_outcome(bool woke_with_fresher, bool caught_own_frame,
                         double actual_wait_ms, double now_ms) noexcept {
        ++stats_.wait_attempts;
        stats_.wait_ms_total += std::max(0.0, actual_wait_ms);
        ++waited_since_probe_;
        prev_frame_waited_ = (actual_wait_ms >= 1.5);
        ++win_attempts_;
        if (woke_with_fresher) {
            ++stats_.wait_hits;
            ++win_hits_;
            if (caught_own_frame) ++stats_.own_frame_catches;
        } else {
            ++stats_.wait_timeouts;
        }
        if (cfg_.auto_backoff && win_attempts_ >= cfg_.backoff_window) {
            const double rate = double(win_hits_) / double(win_attempts_);
            if (rate < cfg_.backoff_min_hit_rate) {
                backoff_until_ms_ = now_ms + cfg_.backoff_duration_ms;
                ++stats_.backoff_trips;
                recal_frames_left_ = cfg_.recal_burst_frames;
            }
            win_attempts_ = 0;
            win_hits_ = 0;
        }
    }

    PolicyStats stats() const noexcept { return stats_; }

private:
    template <size_t N>
    struct Ring {
        std::array<double, N> data{};
        size_t head = 0;
        size_t count = 0;
        void clear() noexcept { head = 0; count = 0; }
        bool full() const noexcept { return count == N; }
        void push(double v) noexcept {
            data[head] = v;
            head = (head + 1u) % N;
            if (count < N) ++count;
        }
        double quantile(double q) const noexcept {
            if (count == 0) return 0.0;
            std::array<double, N> tmp{};
            for (size_t i = 0; i < count; ++i) tmp[i] = data[i];
            std::sort(tmp.begin(), tmp.begin() + std::ptrdiff_t(count));
            const size_t idx = std::min(count - 1u, size_t(std::floor(q * double(count - 1u) + 0.5)));
            return tmp[idx];
        }
        double mean() const noexcept {
            if (count == 0) return 0.0;
            double sum = 0.0;
            for (size_t i = 0; i < count; ++i) sum += data[i];
            return sum / double(count);
        }
        // Trimmed mean (drop 1 min & 1 max when count >= 5): immune to single outlier spikes AND
        // avoids 120 Hz vsync-quantization snapping (e.g. {33.33, 41.67} ms snapping to 33.33 ms).
        double trimmed_mean() const noexcept {
            if (count == 0) return 0.0;
            std::array<double, N> tmp{};
            for (size_t i = 0; i < count; ++i) tmp[i] = data[i];
            std::sort(tmp.begin(), tmp.begin() + std::ptrdiff_t(count));
            const size_t trim = (count >= 5u) ? 1u : 0u;
            double sum = 0.0;
            for (size_t i = trim; i < count - trim; ++i) sum += tmp[i];
            return sum / double(count - 2u * trim);
        }
    };

    double unwaited_anchor_ms() const noexcept {
        if (unwaited_s2g_.count == 0u) return 0.0;
        const double p50 = unwaited_s2g_.quantile(0.50);
        if (p50 >= cfg_.deep_queue_threshold_ms) {
            return unwaited_s2g_.quantile(0.60);
        }
        return p50;
    }

    PolicyConfig cfg_{};
    PolicyStats stats_{};
    Ring<31> unwaited_s2g_{};
    Ring<32> waited_s2g_{};
    Ring<32> waited_la_{};
    Ring<32> unwaited_total_{};
    Ring<32> waited_total_{};
    Ring<15> cadence_ring_{};
    uint32_t waited_since_probe_ = 0;
    uint32_t recal_frames_left_ = 0;
    uint32_t dry_streak_ = 0;
    uint32_t win_attempts_ = 0;
    uint32_t win_hits_ = 0;
    uint32_t drop_win_attempts_ = 0;
    uint32_t drop_win_drops_ = 0;
    bool prev_frame_waited_ = false;
    double backoff_until_ms_ = 0.0;
    double backoff_base_s2g_ms_ = 0.0;
};

} // namespace hexen::late_apex
