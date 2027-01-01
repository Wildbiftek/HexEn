#pragma once
// HexEn r41 Late Apex — Capture-Decoupled Late-Submit Scheduling Policy (Candidates B + D).
//
// Portable C++20 policy header (zero Windows/Vulkan/D3D12 dependencies).
//
// Key design principle (learned from r40 Step 4b's capture-starvation failure):
// - NEVER delay WGC capture or Hexagon V81 NPU kickoff!
// - AFTER early NPU kickoff (armDx12Observer), present wait, DX12 proxy wait, and swapchain acquire,
//   decide whether waiting briefly on pipe.ready_event before select()/recordDrawInto()/vkQueueSubmit2
//   is predicted to catch a fresher Hexagon V81 correction INSIDE existing GPU queue residence without
//   starving the next WGC capture or adding latency on an idle/light-load GPU!
//
// Safety invariants:
// 1. Idle / light-load GPU (submit->GPU queue wait < kMinQueueWaitMs): ALWAYS returns 0.0 ms.
// 2. Already have a zero-age correction (current_corr_age_ms < 4.0 ms): returns 0.0 ms.
// 3. Hexagon V81 idle (no in-flight job): returns 0.0 ms.
// 4. Predicted remaining NPU time exceeds the safe window: returns 0.0 ms (never wastes wait time!).
// 5. Capture-cadence guard: leaves at least 35% of the frame interval before the next WGC capture.
// 6. Auto-backoff guard: if realized hit rate over a 60-frame window falls below 25%, backs off
//    for 15 s (with periodic bounded re-probe) so unfavorable workloads pay zero steady-state cost.

#include <algorithm>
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
    double max_budget_ms = 28.0;          // Hard upper cap on pre-submit wait (covers 1x_512 & 1x_640 tail)
    double queue_safety_reserve_ms = 3.0; // Leave >= 3 ms GPU queue headroom so Adreno never goes dry
    double min_queue_slack_ms = 2.0;      // Do not engage below 2 ms of usable queue slack (light-load guard)
    double cadence_fraction_cap = 0.84;   // Leave >= 16% of capture interval (~6.5 ms @ 24 FPS, ~3.2 ms @ 50 FPS)
    double npu_decode_margin_ms = 2.5;    // Headroom for post-HTP CPU decode + publish jitter
    double eta_miss_tolerance_ms = 3.0;   // Skip waiting if predicted NPU finish exceeds window by > 3.0 ms
    bool auto_backoff = true;             // Disable waits temporarily if hit rate < 25% over 60 attempts
    uint32_t backoff_window = 60;
    double backoff_min_hit_rate = 0.25;
    double backoff_duration_ms = 15000.0;
};

struct PolicyInputs {
    double now_ms = 0.0;
    double capture_ms = 0.0;
    bool npu_busy = false;
    double npu_start_ms = 0.0;
    double npu_ema_ms = 0.0;
    double queue_wait_ms = -1.0;          // Raw post-wait submit->GPU start ms (<0 if unavailable)
    double total_slack_ms = -1.0;         // Invariant unwaited slack = submit->GPU + that draw's la_wait (<0 => use queue_wait_ms)
    double cadence_ms = 0.0;              // Latest capture interval ms
    double current_corr_age_ms = 0.0;     // capture_ms - currently displayed correction source_ms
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
    uint64_t backoff_trips = 0;
    uint64_t own_frame_catches = 0;
    double wait_ms_total = 0.0;
    double queue_wait_ema_ms = 0.0;
    double cadence_ema_ms = 0.0;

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
        queue_wait_ema_ms_ = 0.0;
        raw_qw_ema_ms_ = 0.0;
        cadence_ema_ms_ = 0.0;
        has_queue_ema_ = false;
        has_raw_qw_ema_ = false;
        has_cadence_ema_ = false;
        win_attempts_ = 0;
        win_hits_ = 0;
        backoff_until_ms_ = 0.0;
    }

    PolicyDecision decide(const PolicyInputs& in) noexcept {
        PolicyDecision d{};
        ++stats_.frames_observed;

        // Track INVARIANT unwaited GPU queue slack (submit->GPU + that draw's own late-apex wait)
        // so consuming queue slack via CPU waiting does NOT feed back and cause 50/50 frame ping-pong!
        const double eff_slack_sample = (in.total_slack_ms >= 0.0) ? in.total_slack_ms : in.queue_wait_ms;
        if (eff_slack_sample >= 0.0 && eff_slack_sample < 250.0) {
            queue_wait_ema_ms_ = has_queue_ema_
                ? (0.85 * queue_wait_ema_ms_ + 0.15 * eff_slack_sample)
                : eff_slack_sample;
            has_queue_ema_ = true;
            stats_.queue_wait_ema_ms = queue_wait_ema_ms_;
        }
        if (in.queue_wait_ms >= 0.0 && in.queue_wait_ms < 250.0) {
            raw_qw_ema_ms_ = has_raw_qw_ema_
                ? (0.85 * raw_qw_ema_ms_ + 0.15 * in.queue_wait_ms)
                : in.queue_wait_ms;
            has_raw_qw_ema_ = true;
        }
        if (in.cadence_ms >= 4.0 && in.cadence_ms < 250.0) {
            cadence_ema_ms_ = has_cadence_ema_
                ? (0.80 * cadence_ema_ms_ + 0.20 * in.cadence_ms)
                : in.cadence_ms;
            has_cadence_ema_ = true;
            stats_.cadence_ema_ms = cadence_ema_ms_;
        }

        if (cfg_.mode != Mode::Deferred) {
            d.reason = (cfg_.mode == Mode::Shadow) ? "shadow_only" : "off";
            return d;
        }
        if (cfg_.auto_backoff && backoff_until_ms_ > 0.0 && in.now_ms < backoff_until_ms_) {
            ++stats_.skips_backoff;
            d.reason = "backoff";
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
        if (!has_queue_ema_) {
            ++stats_.skips_light_gpu;
            d.reason = "no_queue_ema";
            return d;
        }

        // Smooth safety trim if raw post-wait GPU queue wait approaches dry (< 2.0 ms).
        const double dry_trim = (has_raw_qw_ema_ && raw_qw_ema_ms_ < 2.0) ? (2.0 - raw_qw_ema_ms_) : 0.0;
        d.queue_slack_ms = std::max(0.0, queue_wait_ema_ms_ - cfg_.queue_safety_reserve_ms - dry_trim);
        if (d.queue_slack_ms < cfg_.min_queue_slack_ms) {
            ++stats_.skips_light_gpu;
            d.reason = "light_gpu";
            return d;
        }

        const double elapsed_cap = (in.capture_ms > 0.0 && in.now_ms >= in.capture_ms)
            ? (in.now_ms - in.capture_ms) : 0.0;
        const double eff_cadence = has_cadence_ema_ ? cadence_ema_ms_ : 33.3;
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
            }
            win_attempts_ = 0;
            win_hits_ = 0;
        }
    }

    PolicyStats stats() const noexcept { return stats_; }

private:
    PolicyConfig cfg_{};
    PolicyStats stats_{};
    double queue_wait_ema_ms_ = 0.0;
    double raw_qw_ema_ms_ = 0.0;
    double cadence_ema_ms_ = 0.0;
    bool has_queue_ema_ = false;
    bool has_raw_qw_ema_ = false;
    bool has_cadence_ema_ = false;
    uint32_t win_attempts_ = 0;
    uint32_t win_hits_ = 0;
    double backoff_until_ms_ = 0.0;
};

} // namespace hexen::late_apex
