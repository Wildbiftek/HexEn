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
    double tier2_min_fps = 40.0;
    double tier2_exit_fps = 36.0;
    double fps_ewma_alpha = 0.20;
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
                    if (up_streak_ >= enter_n && dwell_ok) {
                        tier_ = Tier::SingleSubmitAndOffload;
                        up_streak_ = 0;
                        ++stats_.transitions_up;
                        if (now_ms >= 0.0) last_transition_ms_ = now_ms;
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
                if (low_fps_streak_ >= enter_n && dwell_ok) {
                    tier_ = Tier::OffloadLift;
                    low_fps_streak_ = 0;
                    ++stats_.transitions_down;
                    ++stats_.tier2_fps_blocked;
                    if (now_ms >= 0.0) last_transition_ms_ = now_ms;
                }
            } else if (ewma_ <= cfg_.tier2_exit_wait_ms) {
                low_fps_streak_ = 0;
                ++down_streak_;
                if (down_streak_ >= exit_n && dwell_ok) {
                    tier_ = (ewma_ <= cfg_.tier1_exit_wait_ms) ? Tier::Light : Tier::OffloadLift;
                    down_streak_ = 0;
                    ++stats_.transitions_down;
                    if (now_ms >= 0.0) last_transition_ms_ = now_ms;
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
    Stats stats_{};
};

} // namespace hexen::vk_contention
