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

// Convert elapsed WGC source timestamp delta and dropped-frame count into true game FPS.
// Dividing by (dropped_frames + 1) prevents WGC pool drops from making the gate read
// HexEn's slower capture rate instead of the game's true frame rate.
inline double honest_source_fps(double dt_total_ms, uint64_t dropped_frames) {
    if (!std::isfinite(dt_total_ms) || dt_total_ms <= 0.0 || dt_total_ms > 1000.0) return 0.0;
    const double dt_adj = dt_total_ms / (double(dropped_frames) + 1.0);
    if (!std::isfinite(dt_adj) || dt_adj < 0.5 || dt_adj > 500.0) return 0.0;
    return 1000.0 / dt_adj;
}

struct Stats {
    uint64_t samples = 0;
    uint64_t frames_tier0 = 0;
    uint64_t frames_tier1 = 0;
    uint64_t frames_tier2 = 0;
    uint64_t transitions_up = 0;
    uint64_t transitions_down = 0;
    uint64_t tier2_fps_blocked = 0;
    double peak_wait_ewma_ms = 0.0;
    double last_fps_ewma = 0.0;
    double fps_ewma_sum = 0.0;
    uint64_t fps_ewma_samples = 0;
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
        if (dt_initialized_ && cur_fps > 0.0) {
            stats_.last_fps_ewma = cur_fps;
            stats_.fps_ewma_sum += cur_fps;
            ++stats_.fps_ewma_samples;
        }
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
// Calibrated from 100% GPU-timestamped (GetClockCalibration) live AC data across both games:
//   - Clair Obscur (DX12 input wins +3.8 fresh/s, -57 ms age95): service p50=1.3-1.4 ms,
//     overall miss rate=(late+busy)/submits=0.14-1.50% (worst 120-frame burst <=7.5%).
//   - KCD II with flow shedding ON (r37 Step 3, 7/7 PRIMARY GATE PASS: +0.5-1.1 game FPS,
//     +3.1 fresh/s, -52.6 ms age95, -40.7 ms cAge95, -8.2 ms gap95, -10.3 ms pickup):
//     healthy DX12 compute runs service p50=2.84 ms, p95=5.79 ms, queue_wait=0.36 ms, with
//     12-17% benign 4-6 ms jobs crossing the 4 ms Async draw wait (cheap 0.14 ms inline fallback).
//     Pre-shedding r35 tuned max_miss_rate=9.5% when KCD II ran at 33 FPS with 35 ms stalls,
//     which falsely backed off healthy post-shedding KCD II.
// r37 Step 3: 120-frame rolling window + 30% miss threshold (or rolling service p50 >= 7.5 ms)
// keeps both Clair Obscur and post-shedding KCD II active while still stepping aside cleanly
// within ~2.5 s if DX12 Node-1 compute actually saturates or stalls.
struct Dx12BackoffConfig {
    int window_size = 120;               // Rolling frame window (~3.0-4.8 s at 25-40 FPS)
    int min_window_frames = 80;          // Minimum frames probed before initial backoff trigger (~2.0-3.0 s)
    int trigger_streak = 6;              // Consecutive over-limit observations required during normal Active
    double max_service_p50_ms = 7.5;     // Step aside if rolling DX12 service median >= 7.5 ms
    double max_miss_rate = 0.30;         // Step aside if rolling (late_fb + busy) / attempts >= 30% (>=36/120)
    double initial_backoff_ms = 30000.0; // 30 s Pure Vulkan step-aside on first trigger
    double max_backoff_ms = 90000.0;     // Exponential backoff cap (30 s -> 60 s -> 90 s)
    int reprobe_min_frames = 24;         // Minimum frames in a brief re-probe (~0.7-1.0 s)
    int reprobe_max_frames = 48;         // Hard cap on re-probe frames (~1.5 s at 32 FPS)
    double reprobe_max_ms = 1500.0;      // Hard time cap on a single re-probe (~1.5 s)
    double max_probe_duty = 0.05;        // Cap cumulative re-probe duty <= 5% when staying backed off
};

class Dx12ServiceBackoff {
public:
    enum class State : int {
        Active = 0,
        BackedOff = 1,
        Reprobing = 2,
    };

    Dx12ServiceBackoff() = default;
    explicit Dx12ServiceBackoff(const Dx12BackoffConfig& cfg) : cfg_(cfg) {}

    void configure(const Dx12BackoffConfig& cfg) {
        cfg_ = cfg;
        reset();
    }

    void reset() {
        clear_window();
        state_ = State::Active;
        prev_initialized_ = false;
        prev_submits_ = 0;
        prev_late_fb_ = 0;
        prev_busy_ = 0;
        prev_svc_samples_ = 0;
        backed_off_until_ms_ = -1e9;
        first_backoff_ms_ = -1.0;
        reprobe_start_ms_ = -1.0;
        reprobe_frames_ = 0;
        total_reprobe_ms_ = 0.0;
        total_reprobe_frames_ = 0;
        total_reprobes_ = 0;
        reprobe_recoveries_ = 0;
        consecutive_backoffs_ = 0;
        total_backoffs_ = 0;
        last_p50_ms_ = 0.0;
        last_miss_rate_ = 0.0;
    }

    // Call when GPU contention returns to Tier 0 (load removed / scene change) so the next
    // heavy 3D scene gets an immediate fresh probe instead of waiting out a stale backoff.
    void on_load_cleared() {
        clear_window();
        state_ = State::Active;
        backed_off_until_ms_ = -1e9;
        reprobe_start_ms_ = -1.0;
        reprobe_frames_ = 0;
        consecutive_backoffs_ = 0;
    }

    bool is_backed_off(double now_ms) const {
        return state_ == State::BackedOff && now_ms < backed_off_until_ms_;
    }

    bool is_reprobing() const { return state_ == State::Reprobing; }
    State state() const { return state_; }
    uint64_t total_backoffs() const { return total_backoffs_; }
    uint64_t total_reprobes() const { return total_reprobes_; }
    uint64_t reprobe_recoveries() const { return reprobe_recoveries_; }
    uint64_t total_reprobe_frames() const { return total_reprobe_frames_; }
    double total_reprobe_ms() const { return total_reprobe_ms_; }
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

        if (state_ == State::BackedOff) {
            if (now_ms < backed_off_until_ms_) {
                prev_submits_ = submits;
                prev_late_fb_ = late_fb;
                prev_busy_ = busy_skips;
                prev_svc_samples_ = svc_samples;
                return true;
            }
            // Backoff window just expired: open a clean, bounded brief re-probe (1-2 s) and
            // re-baseline cumulative counters so pre-backoff trailing frames never contaminate it!
            clear_window();
            state_ = State::Reprobing;
            reprobe_start_ms_ = now_ms;
            reprobe_frames_ = 0;
            ++total_reprobes_;
            prev_submits_ = submits;
            prev_late_fb_ = late_fb;
            prev_busy_ = busy_skips;
            prev_svc_samples_ = svc_samples;
            return false;
        }

        const uint64_t d_sub = submits - prev_submits_;
        const uint64_t d_lfb = late_fb - prev_late_fb_;
        const uint64_t d_busy = busy_skips - prev_busy_;
        const uint64_t d_svc = svc_samples - prev_svc_samples_;
        prev_submits_ = submits;
        prev_late_fb_ = late_fb;
        prev_busy_ = busy_skips;
        prev_svc_samples_ = svc_samples;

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

        auto eval_service_p50 = [&](size_t min_p50_n) -> bool {
            if (svc_ring_.size() < min_p50_n) return false;
            std::vector<double> tmp = svc_ring_;
            const size_t mid = tmp.size() / 2u;
            std::nth_element(tmp.begin(), tmp.begin() + mid, tmp.end());
            last_p50_ms_ = tmp[mid];
            return last_p50_ms_ >= cfg_.max_service_p50_ms;
        };

        if (state_ == State::Reprobing) {
            ++reprobe_frames_;
            ++total_reprobe_frames_;
            const int min_rf = std::max(8, cfg_.reprobe_min_frames);
            const int max_rf = std::max(min_rf, cfg_.reprobe_max_frames);
            const double elapsed_probe = (reprobe_start_ms_ >= 0.0) ? std::max(0.0, now_ms - reprobe_start_ms_) : 0.0;
            const bool have_min = (int(miss_ring_.size()) >= min_rf) || (reprobe_frames_ >= min_rf);
            const bool reached_cap = (reprobe_frames_ >= max_rf) ||
                                     (cfg_.reprobe_max_ms > 0.0 && elapsed_probe >= cfg_.reprobe_max_ms);
            if (!have_min && !reached_cap) return false;

            last_miss_rate_ = miss_ring_.empty() ? 0.0 : (double(miss_sum_) / double(miss_ring_.size()));
            const bool svc_over = eval_service_p50(size_t(std::max(4, min_rf / 2)));
            const bool miss_over = (last_miss_rate_ >= cfg_.max_miss_rate);
            if (svc_over || miss_over) {
                ++over_streak_;
                if (reached_cap || over_streak_ >= std::max(1, cfg_.trigger_streak / 2)) {
                    total_reprobe_ms_ += elapsed_probe;
                    enter_backoff(now_ms, elapsed_probe);
                    return true;
                }
                return false;
            }
            over_streak_ = 0;
            if (reached_cap) {
                // Re-probe completed cleanly and stayed healthy -> return to DX12 input!
                total_reprobe_ms_ += elapsed_probe;
                state_ = State::Active;
                reprobe_start_ms_ = -1.0;
                reprobe_frames_ = 0;
                consecutive_backoffs_ = 0;
                ++reprobe_recoveries_;
                return false;
            }
            return false;
        }

        const size_t min_w = size_t(std::max(4, cfg_.min_window_frames));
        if (miss_ring_.size() < min_w) return false;

        last_miss_rate_ = double(miss_sum_) / double(miss_ring_.size());
        const bool svc_over = eval_service_p50(min_w / 2u);
        const bool miss_over = (last_miss_rate_ >= cfg_.max_miss_rate);

        if (svc_over || miss_over) {
            ++over_streak_;
            if (over_streak_ >= std::max(1, cfg_.trigger_streak)) {
                enter_backoff(now_ms, 0.0);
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
    void enter_backoff(double now_ms, double last_probe_ms) {
        if (first_backoff_ms_ < 0.0) first_backoff_ms_ = now_ms;
        const double scale = std::pow(2.0, double(std::min(consecutive_backoffs_, 4)));
        double dur = std::min(cfg_.max_backoff_ms, cfg_.initial_backoff_ms * scale);
        // Bound cumulative re-probe duty <= max_probe_duty (default 5%) by ensuring each
        // subsequent backoff is at least last_probe_ms / max_probe_duty.
        if (last_probe_ms > 0.0 && cfg_.max_probe_duty > 0.0 && cfg_.max_probe_duty < 0.5) {
            const double min_dur_for_duty = last_probe_ms / cfg_.max_probe_duty;
            if (dur < min_dur_for_duty) dur = std::min(cfg_.max_backoff_ms, min_dur_for_duty);
        }
        backed_off_until_ms_ = now_ms + dur;
        state_ = State::BackedOff;
        reprobe_start_ms_ = -1.0;
        reprobe_frames_ = 0;
        ++consecutive_backoffs_;
        ++total_backoffs_;
        clear_window();
    }

    void clear_window() {
        svc_ring_.clear();
        svc_write_ = 0;
        miss_ring_.clear();
        miss_write_ = 0;
        miss_sum_ = 0;
        over_streak_ = 0;
    }

    Dx12BackoffConfig cfg_{};
    State state_ = State::Active;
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
    double first_backoff_ms_ = -1.0;
    double reprobe_start_ms_ = -1.0;
    int reprobe_frames_ = 0;
    double total_reprobe_ms_ = 0.0;
    uint64_t total_reprobe_frames_ = 0;
    uint64_t total_reprobes_ = 0;
    uint64_t reprobe_recoveries_ = 0;
    int consecutive_backoffs_ = 0;
    uint64_t total_backoffs_ = 0;
    double last_p50_ms_ = 0.0;
    double last_miss_rate_ = 0.0;
};

// r36 Step 5 / Track 2: Adaptive Vulkan Async pace-before-capture policy (platform-neutral, O(1),
// zero per-frame allocation or sorting).
// Tuned by replaying real saved r35 Clair Obscur & KCD II per-frame present_join wait traces:
//   - Real Clair Obscur wait>5ms events arrive in 4-6 frame stutter bursts (~3-7% overall);
//     a 64-frame window flapped 69-81x/10min, whereas a 240-frame window with 15% on / 8% off
//     over5_rate stays 0.0-2.2% active with 0-2 flips/10min.
//   - Real KCD II runs at 20-51% wait>5ms: engages cleanly after min_enter_frames=120 (~3.5 s)
//     and stays 97.9-99.4% active with 0 off-flips.
//   - Unloaded 60/120 Hz (0% wait>5ms): stays OFF and exits cleanly after 5 s dwell.
enum class PaceBeforeMode : int {
    Off = 0,
    Auto = 1,
    On = 2,
};

inline const char* pace_before_mode_name(PaceBeforeMode m) {
    switch (m) {
        case PaceBeforeMode::Auto: return "auto";
        case PaceBeforeMode::On:   return "on";
        default:                   return "off";
    }
}

struct PaceBeforeConfig {
    int window_size = 240;              // Rolling present-wait window (~7-9 s at 25-35 FPS)
    int min_enter_frames = 120;         // Minimum real presents before Auto can engage (~3.5-4.5 s)
    double over5_threshold_ms = 5.0;    // Present wait > 5 ms indicates real WSI backpressure
    double enter_over5_rate = 0.15;     // Engage when >= 15% of rolling window waited > 5 ms
    double enter_backed_off_rate = 0.12;// Or >= 12% when DX12 input already backed off
    double exit_over5_rate = 0.08;      // Exit when <= 8% of full rolling window waited > 5 ms
    int exit_streak = 2;                // Consecutive qualifying full-window frames before exiting
    double min_enter_dwell_ms = 2000.0; // Minimum OFF dwell before re-entering (0 on cold start)
    double min_exit_dwell_ms = 5000.0;  // Minimum ON dwell before exiting
};

class PaceBeforePolicy {
public:
    PaceBeforePolicy() = default;
    explicit PaceBeforePolicy(const PaceBeforeConfig& cfg) : cfg_(cfg) {}

    void configure(const PaceBeforeConfig& cfg) {
        cfg_ = cfg;
        reset();
    }

    void reset() {
        over5_ring_.clear();
        write_idx_ = 0;
        over5_sum_ = 0;
        active_ = false;
        exit_streak_ = 0;
        last_on_ms_ = -1e9;
        last_off_ms_ = -1e9;
        has_exited_once_ = false;
        auto_on_transitions_ = 0;
        auto_off_transitions_ = 0;
        active_frames_ = 0;
        last_over5_rate_ = 0.0;
    }

    bool active() const { return active_; }
    uint64_t auto_on_transitions() const { return auto_on_transitions_; }
    uint64_t auto_off_transitions() const { return auto_off_transitions_; }
    uint64_t active_frames() const { return active_frames_; }
    double last_over5_rate() const { return last_over5_rate_; }

    bool observe(double present_wait_ms, bool dx12_backed_off, double now_ms) {
        const size_t wcap = size_t(std::max(8, cfg_.window_size));
        if (over5_ring_.capacity() < wcap) over5_ring_.reserve(wcap);
        const double w = (std::isfinite(present_wait_ms) && present_wait_ms > 0.0)
            ? std::min(500.0, present_wait_ms)
            : 0.0;
        const uint8_t is_over = (w > cfg_.over5_threshold_ms) ? 1u : 0u;
        if (over5_ring_.size() < wcap) {
            over5_ring_.push_back(is_over);
            over5_sum_ += is_over;
        } else {
            over5_sum_ -= over5_ring_[write_idx_];
            over5_ring_[write_idx_] = is_over;
            over5_sum_ += is_over;
            write_idx_ = (write_idx_ + 1u) % wcap;
        }

        const size_t n = over5_ring_.size();
        last_over5_rate_ = double(over5_sum_) / double(std::max<size_t>(1u, n));

        if (!active_) {
            const size_t min_enter = size_t(std::max(4, cfg_.min_enter_frames));
            const bool dwell_ok = !has_exited_once_ || (now_ms - last_off_ms_ >= cfg_.min_enter_dwell_ms);
            if (n >= min_enter && dwell_ok) {
                const bool pressure = (last_over5_rate_ >= cfg_.enter_over5_rate);
                const bool bo_pressure = dx12_backed_off && (last_over5_rate_ >= cfg_.enter_backed_off_rate);
                if (pressure || bo_pressure) {
                    active_ = true;
                    ++auto_on_transitions_;
                    last_on_ms_ = now_ms;
                    exit_streak_ = 0;
                }
            }
        } else {
            ++active_frames_;
            const bool dwell_ok = (now_ms - last_on_ms_) >= cfg_.min_exit_dwell_ms;
            if (n >= wcap && dwell_ok && last_over5_rate_ <= cfg_.exit_over5_rate) {
                ++exit_streak_;
                if (exit_streak_ >= std::max(1, cfg_.exit_streak)) {
                    active_ = false;
                    ++auto_off_transitions_;
                    last_off_ms_ = now_ms;
                    has_exited_once_ = true;
                    exit_streak_ = 0;
                }
            } else {
                exit_streak_ = 0;
            }
        }
        return active_;
    }

private:
    PaceBeforeConfig cfg_{};
    std::vector<uint8_t> over5_ring_;
    size_t write_idx_ = 0;
    uint64_t over5_sum_ = 0;
    bool active_ = false;
    int exit_streak_ = 0;
    double last_on_ms_ = -1e9;
    double last_off_ms_ = -1e9;
    bool has_exited_once_ = false;
    uint64_t auto_on_transitions_ = 0;
    uint64_t auto_off_transitions_ = 0;
    uint64_t active_frames_ = 0;
    double last_over5_rate_ = 0.0;
};

// r37 Step 5: Optional minimum hold time & transition counter for GPU flow-step shedding.
// When hold_ms == 0 (default), acts as a transparent pass-through while accurately counting switches.
class FlowShedHold {
public:
    void configure(double hold_ms) {
        hold_ms_ = std::max(0.0, hold_ms);
        reset();
    }
    void reset() {
        active_ = false;
        initialized_ = false;
        last_switch_ms_ = -1e9;
        switches_ = 0;
        suspended_frames_ = 0;
    }
    bool observe(bool raw_want_shed, double now_ms) {
        if (!initialized_) {
            initialized_ = true;
            if (raw_want_shed) {
                active_ = true;
                ++switches_;
                last_switch_ms_ = now_ms;
            }
        } else if (raw_want_shed != active_) {
            if (hold_ms_ <= 0.0 || (now_ms - last_switch_ms_) >= hold_ms_) {
                active_ = raw_want_shed;
                ++switches_;
                last_switch_ms_ = now_ms;
            }
        }
        if (active_) ++suspended_frames_;
        return active_;
    }
    bool active() const { return active_; }
    double hold_ms() const { return hold_ms_; }
    uint64_t switches() const { return switches_; }
    uint64_t suspended_frames() const { return suspended_frames_; }

private:
    double hold_ms_ = 0.0;
    bool active_ = false;
    bool initialized_ = false;
    double last_switch_ms_ = -1e9;
    uint64_t switches_ = 0;
    uint64_t suspended_frames_ = 0;
};

// r40 Step 5: Adaptive Async DX12 input draw-wait cap (platform-neutral, zero heap alloc, O(1) hot path).
// Sets the bounded wait cap [min_wait_ms..max_wait_ms] from measured GPU-stamped DX12 compute service p95
// plus a small margin, debouncing isolated single-frame late draws and decaying slowly (-1 ms / 3 s) when clean:
//   - Clair Obscur (svc p95 ~1.8-2.1 ms): decays smoothly 6 -> 3 ms, halving worst-case draw wait
//   - KCD II       (svc p95 ~4.9-5.4 ms): holds steady at 6 ms (max_wait_ms=6) with 0 flaps & <=0.35% late draws
// Passing an explicit `--vk-dx12-async-wait <N>` disables adaptive mode and locks fixed N ms.
struct AdaptiveDx12WaitConfig {
    uint64_t initial_wait_ms = 6;        // Safe startup cap matching r39 default
    uint64_t min_wait_ms = 2;            // Floor (Clair Obscur light compute floor)
    uint64_t max_wait_ms = 6;            // Ceiling: 6 ms holds KCD II <=0.35% late draws without >10ms draw stalls
    double margin_ms = 0.55;             // Headroom above measured service p95 (p95<=2.1->3ms, p95>=4.5->6ms)
    double decay_hyst_ms = 0.35;         // Deadband before stepping down 1 ms (6->5 requires p95<=4.10 ms)
    int window_size = 64;                // Rolling window (<= 64, fixed stack array)
    int min_samples_decay = 48;          // Clean samples required before decaying below initial
    int eval_stride = 8;                 // Recompute p95 every N clean samples (or immediately on late draw)
    double decay_interval_ms = 3000.0;   // Slow decay: at most -1 ms every 3.0 s with zero late draws
    double rise_cooldown_ms = 1000.0;    // Debounce for p95-only rises
    double late_rise_window_ms = 2000.0; // Window for counting late-draw bursts
    int late_rise_threshold = 2;         // Require >=2 late draws within window to bump +1 ms immediately
};

class AdaptiveDx12Wait {
public:
    AdaptiveDx12Wait() = default;
    explicit AdaptiveDx12Wait(const AdaptiveDx12WaitConfig& cfg) : cfg_(cfg) { reset(); }

    void configure(const AdaptiveDx12WaitConfig& cfg) {
        cfg_ = cfg;
        reset();
    }

    void reset() {
        const uint64_t lo = std::min(cfg_.min_wait_ms, cfg_.max_wait_ms);
        const uint64_t hi = std::max(cfg_.min_wait_ms, cfg_.max_wait_ms);
        current_ms_ = std::clamp(cfg_.initial_wait_ms, lo, hi);
        count_ = 0;
        write_idx_ = 0;
        since_eval_ = 0;
        prev_init_ = false;
        prev_svc_samples_ = 0;
        prev_late_fb_ = 0;
        last_adjust_ms_ = -1e9;
        last_late_ms_ = -1e9;
        late_window_start_ms_ = -1e9;
        late_window_count_ = 0;
        last_p95_ms_ = 0.0;
        rises_ = 0;
        decays_ = 0;
    }

    uint64_t current_wait_ms() const { return current_ms_; }
    double last_service_p95_ms() const { return last_p95_ms_; }
    uint64_t rises() const { return rises_; }
    uint64_t decays() const { return decays_; }

    // Observe O(1) cumulative DX12 fast_stats counters once per frame while DX12 input is running.
    // Returns the updated bounded wait cap (ms).
    uint64_t observe(uint64_t svc_samples, double last_svc_ms, uint64_t late_fb, double now_ms) {
        const uint64_t lo = std::min(cfg_.min_wait_ms, cfg_.max_wait_ms);
        const uint64_t hi = std::max(cfg_.min_wait_ms, cfg_.max_wait_ms);
        if (!prev_init_ || svc_samples < prev_svc_samples_ || late_fb < prev_late_fb_) {
            prev_init_ = true;
            prev_svc_samples_ = svc_samples;
            prev_late_fb_ = late_fb;
            if (last_adjust_ms_ < -1e8) last_adjust_ms_ = now_ms;
            return current_ms_;
        }

        const uint64_t d_svc = svc_samples - prev_svc_samples_;
        const uint64_t d_late = late_fb - prev_late_fb_;
        prev_svc_samples_ = svc_samples;
        prev_late_fb_ = late_fb;

        const size_t wcap = size_t(std::clamp(cfg_.window_size, 8, 64));
        if (d_svc > 0 && std::isfinite(last_svc_ms) && last_svc_ms > 0.0 && last_svc_ms < 500.0) {
            ring_[write_idx_] = last_svc_ms;
            write_idx_ = (write_idx_ + 1u) % wcap;
            if (count_ < wcap) ++count_;
            ++since_eval_;
        }

        const bool late_hit = (d_late > 0);
        const int stride = std::max(1, cfg_.eval_stride);
        if (!late_hit && since_eval_ < stride &&
            (now_ms - last_adjust_ms_ < cfg_.decay_interval_ms || count_ < size_t(std::max(8, cfg_.min_samples_decay)))) {
            return current_ms_;
        }

        uint64_t target = current_ms_;
        if (count_ >= 8) {
            double tmp[64];
            for (size_t i = 0; i < count_; ++i) tmp[i] = ring_[i];
            const size_t k = std::min(count_ - 1u, size_t(std::ceil(0.95 * double(count_ - 1u))));
            std::nth_element(tmp, tmp + k, tmp + count_);
            last_p95_ms_ = tmp[k];
            const double raw_target = std::ceil(last_p95_ms_ + std::max(0.0, cfg_.margin_ms));
            target = std::clamp(uint64_t(std::max(0.0, raw_target)), lo, hi);
            since_eval_ = 0;
        }

        if (late_hit) {
            last_late_ms_ = now_ms;
            if (late_window_count_ == 0 || (now_ms - late_window_start_ms_) > cfg_.late_rise_window_ms) {
                late_window_start_ms_ = now_ms;
                late_window_count_ = int(d_late);
            } else {
                late_window_count_ += int(d_late);
            }
            if (late_window_count_ >= std::max(1, cfg_.late_rise_threshold)) {
                const uint64_t bumped = std::min(hi, std::max(current_ms_ + 1u, target));
                if (bumped > current_ms_) {
                    current_ms_ = bumped;
                    ++rises_;
                    last_adjust_ms_ = now_ms;
                }
                late_window_count_ = 0;
            }
            return current_ms_;
        }

        if (count_ >= 16 && target > current_ms_ && (now_ms - last_adjust_ms_) >= cfg_.rise_cooldown_ms) {
            current_ms_ = target;
            ++rises_;
            last_adjust_ms_ = now_ms;
            return current_ms_;
        }

        const size_t min_dec = size_t(std::clamp(cfg_.min_samples_decay, 8, int(wcap)));
        const bool decay_margin_ok = (current_ms_ > lo) &&
            ((last_p95_ms_ + std::max(0.0, cfg_.margin_ms) + std::max(0.0, cfg_.decay_hyst_ms)) <= double(current_ms_ - 1u));
        if (count_ >= min_dec && target < current_ms_ && decay_margin_ok &&
            (now_ms - last_adjust_ms_) >= cfg_.decay_interval_ms &&
            (now_ms - last_late_ms_) >= cfg_.decay_interval_ms) {
            current_ms_ = std::max(lo, current_ms_ - 1u);
            ++decays_;
            last_adjust_ms_ = now_ms;
        }
        return current_ms_;
    }

private:
    AdaptiveDx12WaitConfig cfg_{};
    double ring_[64]{};
    size_t count_ = 0;
    size_t write_idx_ = 0;
    int since_eval_ = 0;
    bool prev_init_ = false;
    uint64_t prev_svc_samples_ = 0;
    uint64_t prev_late_fb_ = 0;
    uint64_t current_ms_ = 6;
    double last_adjust_ms_ = -1e9;
    double last_late_ms_ = -1e9;
    double late_window_start_ms_ = -1e9;
    int late_window_count_ = 0;
    double last_p95_ms_ = 0.0;
    uint64_t rises_ = 0;
    uint64_t decays_ = 0;
};

// r40 Step 4b: Draw-time / unfinished-draw pacing trigger for Vulkan Async.
// When the previous draw is still unfinished on the GPU (Fence) or recent draw GPU time
// exceeded late_threshold_ms (LateDepth1), holds the next capture before draining WGC instead
// of queueing behind a stalled draw, and returns immediately to depth 2 once draws are on time.
enum class DrawPaceMode : int {
    Off = 0,
    Fence = 1,
    LateDepth1 = 2,
    Both = 3,
};

inline const char* draw_pace_mode_name(DrawPaceMode m) {
    switch (m) {
        case DrawPaceMode::Fence: return "fence";
        case DrawPaceMode::LateDepth1: return "late_depth1";
        case DrawPaceMode::Both: return "both";
        default: return "off";
    }
}

struct DrawLateDepth1Config {
    double late_threshold_ms = 10.0;  // Draw GPU duration indicating preemption/stall
    double clean_threshold_ms = 6.0;  // On-time draw GPU duration to step down hold
    int hold_frames = 3;              // Consecutive clean draws required to return to depth 2
};

class DrawLateDepth1Policy {
public:
    DrawLateDepth1Policy() = default;
    explicit DrawLateDepth1Policy(const DrawLateDepth1Config& cfg) : cfg_(cfg) {}

    void configure(const DrawLateDepth1Config& cfg) {
        cfg_ = cfg;
        reset();
    }

    void reset() {
        hold_remaining_ = 0;
        triggers_ = 0;
        active_frames_ = 0;
    }

    bool observe_draw_gpu_ms(double gpu_ms) {
        if (!std::isfinite(gpu_ms) || gpu_ms < 0.0 || gpu_ms > 500.0) {
            return hold_remaining_ > 0;
        }
        if (gpu_ms >= cfg_.late_threshold_ms) {
            if (hold_remaining_ == 0) ++triggers_;
            hold_remaining_ = std::max(1, cfg_.hold_frames);
        } else if (hold_remaining_ > 0 && gpu_ms <= cfg_.clean_threshold_ms) {
            --hold_remaining_;
        }
        if (hold_remaining_ > 0) ++active_frames_;
        return hold_remaining_ > 0;
    }

    bool want_depth1() const { return hold_remaining_ > 0; }
    int hold_remaining() const { return hold_remaining_; }
    uint64_t triggers() const { return triggers_; }
    uint64_t active_frames() const { return active_frames_; }

private:
    DrawLateDepth1Config cfg_{};
    int hold_remaining_ = 0;
    uint64_t triggers_ = 0;
    uint64_t active_frames_ = 0;
};

} // namespace hexen::vk_contention
