#pragma once
// Platform-neutral two-tier Vulkan Node-0 contention policy (zero Windows/D3D/Vulkan types).
//
// Driven by hardware-isolated queue wait:
//   queue_wait_ms = max(0, proxy_service_ms - gpu_exec_ms)
// Subtracting GPU timestamp execution time keeps detection immune to GPU DCVS downclocking
// while accurately distinguishing unloaded execution (~0.4-1.1 ms wait) from heavy WDDM
// Node-0 3D game contention (~5-12 ms wait).
//
// Tiers (default ON for Vulkan; --no-vk-adaptive-contention to opt out):
//   Tier 0 (Light):
//     Split Early-Proxy + GPU ION Lift (lowest NPU offer latency & lowest CPU usage).
//   Tier 1 (OffloadLift):
//     Keep Split Early-Proxy, offload 14.06 MiB ION lift to Oryon CPU NEON (reclaims rival
//     game GPU bandwidth & reduces Vulkan submit size with zero rebuild).
//   Tier 2 (SingleSubmitAndOffload):
//     Collapse to zero-rebuild Dynamic Single-Submit (1 Node-0 submit/frame instead of 2) +
//     Oryon CPU NEON lift (slashes saturated p95 service latency under 100% 3D contention).
//     Gated to >= 40 FPS games (with 36 FPS exit hysteresis) so sub-40 FPS titles stay at
//     Tier 1 and avoid the single-submit Age95 penalty seen at ~28 FPS.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace hexen::vk_contention {

enum class Tier : int {
    Light = 0,
    OffloadLift = 1,
    SingleSubmitAndOffload = 2,
};

struct Config {
    double ewma_alpha = 0.25;
    double tier1_enter_wait_ms = 3.5;
    double tier1_exit_wait_ms = 1.8;
    double tier2_enter_wait_ms = 6.5;
    double tier2_exit_wait_ms = 3.2;
    int enter_streak = 6;
    int exit_streak = 20;
    double min_dwell_ms = 500.0; // Prevent flapping faster than 2 Hz when now_ms is supplied
    double tier2_fps_dwell_ms = 5000.0; // Prevent Tier-1 <-> Tier-2 flapping on games hovering near 40 FPS
    double tier2_min_fps = 42.0; // Require sustained >= 42 FPS to yield Tier-1 DX12 input to Tier-2 single-submit
    double tier2_exit_fps = 34.0; // Wide 8 FPS hysteresis deadband [34..42] prevents CryEngine-style boundary chatter
    double fps_ewma_alpha = 0.10; // ~10-frame harmonic interval EWMA resists 25/67 ms frame-time jitter
    bool allow_dynamic_single_submit = true;
};

struct Decision {
    Tier tier = Tier::Light;
    bool offload_ion_lift = false;
    bool use_single_submit = false;
    double queue_wait_ewma_ms = 0.0;
    double last_queue_wait_ms = 0.0;
    double game_fps_ewma = 0.0;
};

struct Stats {
    uint64_t samples = 0;
    uint64_t frames_tier0 = 0;
    uint64_t frames_tier1 = 0;
    uint64_t frames_tier2 = 0;
    uint64_t transitions_up = 0;
    uint64_t transitions_down = 0;
    uint64_t tier2_fps_blocked = 0;
    double peak_wait_ewma_ms = 0.0;
};

class Policy {
public:
    Policy() = default;
    explicit Policy(const Config& cfg) : cfg_(cfg) {}

    void configure(const Config& cfg) {
        cfg_ = cfg;
        reset();
    }

    const Config& config() const { return cfg_; }
    const Stats& stats() const { return stats_; }
    Tier tier() const { return tier_; }
    double ewma_wait_ms() const { return ewma_; }
    double ewma_fps() const { return (dt_initialized_ && dt_ewma_ms_ > 0.0) ? (1000.0 / dt_ewma_ms_) : 0.0; }

    void reset() {
        tier_ = Tier::Light;
        ewma_ = 0.0;
        last_wait_ = 0.0;
        initialized_ = false;
        dt_ewma_ms_ = 0.0;
        dt_initialized_ = false;
        up_streak_ = 0;
        down_streak_ = 0;
        low_fps_streak_ = 0;
        last_transition_ms_ = -1e9;
        last_tier2_transition_ms_ = -1e9;
    }

    void reset_all() {
        reset();
        stats_ = Stats{};
    }

    Decision current(bool static_single_submit = false) const {
        Decision d{};
        d.tier = tier_;
        d.offload_ion_lift = (tier_ >= Tier::OffloadLift);
        d.use_single_submit = static_single_submit ||
                              (cfg_.allow_dynamic_single_submit && tier_ >= Tier::SingleSubmitAndOffload);
        d.queue_wait_ewma_ms = ewma_;
        d.last_queue_wait_ms = last_wait_;
        d.game_fps_ewma = ewma_fps();
        return d;
    }

    // Observe one retired frame's wall service time, hardware GPU execution time, and optional game FPS.
    // Smooths frame interval (dt_ms = 1000/game_fps) rather than instantaneous FPS so bursty WGC
    // arrivals (e.g. alternating 8.3 ms / 50 ms = 34.3 FPS) never overestimate FPS via Jensen's inequality.
    // Ignores non-finite, non-positive, or >500 ms outlier samples (e.g., suspend/resume).
    // Passing game_fps <= 0 leaves Tier-2 FPS gating unconstrained (for legacy/unit callers without FPS).
    Decision observe(double service_ms, double gpu_exec_ms, bool static_single_submit = false,
                     double game_fps = 0.0, double now_ms = -1.0) {
        if (std::isfinite(game_fps) && game_fps >= 2.0 && game_fps <= 2000.0) {
            const double dt_ms = 1000.0 / game_fps;
            const double falpha = std::clamp(cfg_.fps_ewma_alpha, 0.05, 1.0);
            dt_ewma_ms_ = dt_initialized_ ? (falpha * dt_ms + (1.0 - falpha) * dt_ewma_ms_) : dt_ms;
            dt_initialized_ = true;
        }
        if (!std::isfinite(service_ms) || service_ms <= 0.0 || service_ms > 500.0) {
            return current(static_single_submit);
        }
        const double gpu = (std::isfinite(gpu_exec_ms) && gpu_exec_ms > 0.0 && gpu_exec_ms < 500.0)
            ? gpu_exec_ms : 0.0;
        const double wait_ms = std::clamp(service_ms - gpu, 0.0, 200.0);
        last_wait_ = wait_ms;

        const double alpha = std::clamp(cfg_.ewma_alpha, 0.05, 1.0);
        ewma_ = initialized_ ? (alpha * wait_ms + (1.0 - alpha) * ewma_) : wait_ms;
        initialized_ = true;

        ++stats_.samples;
        if (ewma_ > stats_.peak_wait_ewma_ms) stats_.peak_wait_ewma_ms = ewma_;

        const int enter_n = std::max(1, cfg_.enter_streak);
        const int exit_n = std::max(1, cfg_.exit_streak);
        const bool dwell_ok = (now_ms < 0.0) || (cfg_.min_dwell_ms <= 0.0) ||
                              ((now_ms - last_transition_ms_) >= cfg_.min_dwell_ms);
        const bool tier2_dwell_ok = (now_ms < 0.0) || (cfg_.tier2_fps_dwell_ms <= 0.0) ||
                                    ((now_ms - last_tier2_transition_ms_) >= cfg_.tier2_fps_dwell_ms);
        const double cur_fps = ewma_fps();
        const bool fps_allows_tier2 = !dt_initialized_ || (cur_fps >= cfg_.tier2_min_fps);
        const bool fps_below_exit = dt_initialized_ && (cur_fps < cfg_.tier2_exit_fps);

        if (tier_ == Tier::Light) {
            down_streak_ = 0;
            low_fps_streak_ = 0;
            if (ewma_ >= cfg_.tier1_enter_wait_ms) {
                ++up_streak_;
                if (up_streak_ >= enter_n && dwell_ok) {
                    if (cfg_.allow_dynamic_single_submit && ewma_ >= cfg_.tier2_enter_wait_ms) {
                        if (fps_allows_tier2) {
                            tier_ = Tier::SingleSubmitAndOffload;
                            if (now_ms >= 0.0) last_tier2_transition_ms_ = now_ms;
                        } else {
                            tier_ = Tier::OffloadLift;
                            ++stats_.tier2_fps_blocked;
                        }
                    } else {
                        tier_ = Tier::OffloadLift;
                    }
                    up_streak_ = 0;
                    ++stats_.transitions_up;
                    if (now_ms >= 0.0) last_transition_ms_ = now_ms;
                }
            } else {
                up_streak_ = 0;
            }
        } else if (tier_ == Tier::OffloadLift) {
            low_fps_streak_ = 0;
            if (cfg_.allow_dynamic_single_submit && ewma_ >= cfg_.tier2_enter_wait_ms) {
                if (fps_allows_tier2) {
                    down_streak_ = 0;
                    ++up_streak_;
                    if (up_streak_ >= enter_n && dwell_ok && tier2_dwell_ok) {
                        tier_ = Tier::SingleSubmitAndOffload;
                        up_streak_ = 0;
                        ++stats_.transitions_up;
                        if (now_ms >= 0.0) {
                            last_transition_ms_ = now_ms;
                            last_tier2_transition_ms_ = now_ms;
                        }
                    }
                } else {
                    up_streak_ = 0;
                    down_streak_ = 0;
                    ++stats_.tier2_fps_blocked;
                }
            } else if (ewma_ <= cfg_.tier1_exit_wait_ms) {
                up_streak_ = 0;
                ++down_streak_;
                if (down_streak_ >= exit_n && dwell_ok) {
                    tier_ = Tier::Light;
                    down_streak_ = 0;
                    ++stats_.transitions_down;
                    if (now_ms >= 0.0) last_transition_ms_ = now_ms;
                }
            } else {
                up_streak_ = 0;
                down_streak_ = 0;
            }
        } else { // Tier::SingleSubmitAndOffload
            up_streak_ = 0;
            if (fps_below_exit) {
                down_streak_ = 0;
                ++low_fps_streak_;
                if (low_fps_streak_ >= enter_n && dwell_ok && tier2_dwell_ok) {
                    tier_ = Tier::OffloadLift;
                    low_fps_streak_ = 0;
                    ++stats_.transitions_down;
                    ++stats_.tier2_fps_blocked;
                    if (now_ms >= 0.0) {
                        last_transition_ms_ = now_ms;
                        last_tier2_transition_ms_ = now_ms;
                    }
                }
            } else if (ewma_ <= cfg_.tier2_exit_wait_ms) {
                low_fps_streak_ = 0;
                ++down_streak_;
                if (down_streak_ >= exit_n && dwell_ok) {
                    tier_ = (ewma_ <= cfg_.tier1_exit_wait_ms) ? Tier::Light : Tier::OffloadLift;
                    down_streak_ = 0;
                    ++stats_.transitions_down;
                    if (now_ms >= 0.0) {
                        last_transition_ms_ = now_ms;
                        last_tier2_transition_ms_ = now_ms;
                    }
                }
            } else {
                low_fps_streak_ = 0;
                down_streak_ = 0;
            }
        }

        if (tier_ == Tier::Light) ++stats_.frames_tier0;
        else if (tier_ == Tier::OffloadLift) ++stats_.frames_tier1;
        else ++stats_.frames_tier2;

        return current(static_single_submit);
    }

private:
    Config cfg_{};
    Tier tier_ = Tier::Light;
    double ewma_ = 0.0;
    double last_wait_ = 0.0;
    bool initialized_ = false;
    double dt_ewma_ms_ = 0.0;
    bool dt_initialized_ = false;
    int up_streak_ = 0;
    int down_streak_ = 0;
    int low_fps_streak_ = 0;
    double last_transition_ms_ = -1e9;
    double last_tier2_transition_ms_ = -1e9;
    Stats stats_{};
};

// Async DX12-input self-backoff policy (platform-neutral, zero Windows/Vulkan types).
// Protects games whose GPU workload heavily contends DX12 Node-1 compute (e.g. CryEngine / KCD II
// at 22 W GPU, where DX12 compute service_ms_p50 hits 8-21 ms and draw miss rate hits 6-14%,
// costing ~7% game FPS) while staying 100% active on fast DX12-input games (e.g. Clair Obscur,
// where service_ms_p50 is 1.5-1.7 ms and miss rate is 0.4-1.3%).
struct Dx12BackoffConfig {
    int window_size = 48;                // Rolling frame window (~1.5 s at 33 FPS)
    int min_window_frames = 48;          // Minimum frames probed before triggering backoff
    int trigger_streak = 6;              // Consecutive over-limit observations required
    double max_service_p50_ms = 7.5;     // Step aside if rolling DX12 service median >= 7.5 ms
    double max_miss_rate = 0.08;         // Step aside if rolling (late_fb + busy) / attempts >= 8%
    double initial_backoff_ms = 45000.0; // 45 s Pure Vulkan step-aside on first trigger
    double max_backoff_ms = 120000.0;    // Exponential backoff cap (45 s -> 90 s -> 120 s)
};

class Dx12ServiceBackoff {
public:
    Dx12ServiceBackoff() = default;
    explicit Dx12ServiceBackoff(const Dx12BackoffConfig& cfg) : cfg_(cfg) {}

    void configure(const Dx12BackoffConfig& cfg) {
        cfg_ = cfg;
        reset();
    }

    void reset() {
        clear_window();
        prev_initialized_ = false;
        prev_submits_ = 0;
        prev_late_fb_ = 0;
        prev_busy_ = 0;
        prev_svc_samples_ = 0;
        backed_off_until_ms_ = -1e9;
        was_backed_off_ = false;
        consecutive_backoffs_ = 0;
        total_backoffs_ = 0;
        last_p50_ms_ = 0.0;
        last_miss_rate_ = 0.0;
    }

    // Call when GPU contention returns to Tier 0 (load removed / scene change) so the next
    // heavy 3D scene gets an immediate fresh probe instead of waiting out a stale backoff.
    void on_load_cleared() {
        clear_window();
        backed_off_until_ms_ = -1e9;
        was_backed_off_ = false;
        consecutive_backoffs_ = 0;
    }

    bool is_backed_off(double now_ms) const {
        return now_ms < backed_off_until_ms_;
    }

    uint64_t total_backoffs() const { return total_backoffs_; }
    int consecutive_backoffs() const { return consecutive_backoffs_; }
    double last_window_p50_ms() const { return last_p50_ms_; }
    double last_window_miss_rate() const { return last_miss_rate_; }

    // Observe cumulative DX12 input producer counters once per Async frame while DX12 input is active.
    // Returns true if backed off (caller should step aside to Pure Vulkan).
    bool observe(uint64_t submits, uint64_t late_fb, uint64_t busy_skips,
                 uint64_t svc_samples, double last_svc_ms, double now_ms) {
        if (!prev_initialized_ || submits < prev_submits_ || late_fb < prev_late_fb_ ||
            busy_skips < prev_busy_ || svc_samples < prev_svc_samples_) {
            clear_window();
            prev_initialized_ = true;
            prev_submits_ = submits;
            prev_late_fb_ = late_fb;
            prev_busy_ = busy_skips;
            prev_svc_samples_ = svc_samples;
            return is_backed_off(now_ms);
        }

        const uint64_t d_sub = submits - prev_submits_;
        const uint64_t d_lfb = late_fb - prev_late_fb_;
        const uint64_t d_busy = busy_skips - prev_busy_;
        const uint64_t d_svc = svc_samples - prev_svc_samples_;
        prev_submits_ = submits;
        prev_late_fb_ = late_fb;
        prev_busy_ = busy_skips;
        prev_svc_samples_ = svc_samples;

        if (is_backed_off(now_ms)) {
            was_backed_off_ = true;
            return true;
        }
        if (was_backed_off_) {
            // Backoff window just expired: start a clean re-probe window.
            clear_window();
            was_backed_off_ = false;
        }

        const size_t wcap = size_t(std::max(8, cfg_.window_size));
        if (d_svc > 0 && std::isfinite(last_svc_ms) && last_svc_ms > 0.0 && last_svc_ms < 500.0) {
            if (svc_ring_.size() < wcap) svc_ring_.push_back(last_svc_ms);
            else svc_ring_[svc_write_ % wcap] = last_svc_ms;
            ++svc_write_;
        }

        const uint64_t misses = d_lfb + d_busy;
        const uint64_t attempts = std::max(d_sub + d_busy, misses);
        const uint64_t cap_push = std::min<uint64_t>(attempts, uint64_t(wcap));
        const uint64_t miss_push = std::min<uint64_t>(misses, cap_push);
        for (uint64_t i = 0; i < cap_push; ++i) {
            const uint8_t m = (i < miss_push) ? 1u : 0u;
            if (miss_ring_.size() < wcap) {
                miss_ring_.push_back(m);
                miss_sum_ += m;
            } else {
                const size_t idx = miss_write_ % wcap;
                miss_sum_ -= miss_ring_[idx];
                miss_ring_[idx] = m;
                miss_sum_ += m;
            }
            ++miss_write_;
        }

        const size_t min_w = size_t(std::max(4, cfg_.min_window_frames));
        if (miss_ring_.size() < min_w) return false;

        last_miss_rate_ = double(miss_sum_) / double(miss_ring_.size());
        bool svc_over = false;
        if (svc_ring_.size() >= (min_w / 2u)) {
            std::vector<double> tmp = svc_ring_;
            const size_t mid = tmp.size() / 2u;
            std::nth_element(tmp.begin(), tmp.begin() + mid, tmp.end());
            last_p50_ms_ = tmp[mid];
            svc_over = (last_p50_ms_ >= cfg_.max_service_p50_ms);
        }
        const bool miss_over = (last_miss_rate_ >= cfg_.max_miss_rate);

        if (svc_over || miss_over) {
            ++over_streak_;
            if (over_streak_ >= std::max(1, cfg_.trigger_streak)) {
                const double scale = std::pow(2.0, double(std::min(consecutive_backoffs_, 4)));
                const double dur = std::min(cfg_.max_backoff_ms, cfg_.initial_backoff_ms * scale);
                backed_off_until_ms_ = now_ms + dur;
                was_backed_off_ = true;
                ++consecutive_backoffs_;
                ++total_backoffs_;
                clear_window();
                return true;
            }
        } else {
            over_streak_ = 0;
            // Clear backoff escalation once a full healthy window completes well below both limits.
            if (miss_ring_.size() >= wcap &&
                last_miss_rate_ < (cfg_.max_miss_rate * 0.5) &&
                (svc_ring_.size() < (min_w / 2u) || last_p50_ms_ < (cfg_.max_service_p50_ms * 0.6))) {
                consecutive_backoffs_ = 0;
            }
        }
        return false;
    }

private:
    void clear_window() {
        svc_ring_.clear();
        svc_write_ = 0;
        miss_ring_.clear();
        miss_write_ = 0;
        miss_sum_ = 0;
        over_streak_ = 0;
    }

    Dx12BackoffConfig cfg_{};
    std::vector<double> svc_ring_;
    size_t svc_write_ = 0;
    std::vector<uint8_t> miss_ring_;
    size_t miss_write_ = 0;
    uint64_t miss_sum_ = 0;
    int over_streak_ = 0;
    bool prev_initialized_ = false;
    uint64_t prev_submits_ = 0;
    uint64_t prev_late_fb_ = 0;
    uint64_t prev_busy_ = 0;
    uint64_t prev_svc_samples_ = 0;
    double backed_off_until_ms_ = -1e9;
    bool was_backed_off_ = false;
    int consecutive_backoffs_ = 0;
    uint64_t total_backoffs_ = 0;
    double last_p50_ms_ = 0.0;
    double last_miss_rate_ = 0.0;
};

} // namespace hexen::vk_contention
