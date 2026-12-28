#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <mutex>
#include <vector>

namespace overlay_extras {
// Unified SoC Power-Band Thresholds (shared between ThermalPacingGovernor and Framewarp PowerGate)
struct PowerBandLimits {
    static constexpr double kOffWatts = 45.0;
    static constexpr double kHardOffWatts = 48.0;
    static constexpr double kOnWatts = 42.0;
    static constexpr int kCoolSamplesNeeded = 2;
    static constexpr double kMinOnMs = 4000.0;
    static constexpr double kStaleMs = 3000.0;
};

// Thermally Aware SoC & Hexagon V81 Pacing Governor
// -----------------------------------------------------------------------------
enum class ThermalState : int {
    Cool = 0,
    Warm = 1,
    Hot = 2,
};

inline const char* thermal_state_label(ThermalState s) {
    switch (s) {
        case ThermalState::Warm: return "Warm";
        case ThermalState::Hot:  return "Hot";
        default:                 return "Cool";
    }
}

struct ThermalPacingDecision {
    ThermalState state = ThermalState::Cool;
    bool want_share_cpu = false;
    bool want_duty_cycle = true;
    double cap_npu_hz = 0.0;      // 0 = uncapped
    int cap_frame_stride = 1;     // 1 = every game frame, 2 = every 2nd game frame (integer cadence)
    int recommended_poll_us = -1; // -1 = keep preset/default polling
    bool relative_cap_reverted = false; // true on tick when Async Hot relative cap reverted to 45 Hz (<2 W saved)
};

// Rolling median-before vs median-after SoC watt-savings guard.
// Shared by Async relative Hot cap and Sync Hot 1/2 stride so a single noisy
// telemetry sample cannot falsely satisfy the >= 2 W savings requirement.
struct MedianWattSavingsGuard {
    static constexpr double kMinWattSavingsW = 2.0;
    static constexpr double kVerifyWindowMs = 10000.0;   // 10 s window to verify >= 2 W median drop
    static constexpr double kCooldownMs = 300000.0;      // 5 min wait before retrying after revert
    static constexpr double kPreMaxAgeMs = 15000.0;      // drop stale pre-throttle samples older than 15 s
    static constexpr size_t kPreCap = 6;
    static constexpr size_t kDuringCap = 16;

    struct Sample {
        double t_ms = 0.0;
        double watts = 0.0;
    };

    uint64_t reverted_count = 0;

    static double median_of(std::vector<double> vals) {
        if (vals.empty()) return -1.0;
        std::sort(vals.begin(), vals.end());
        const size_t n = vals.size();
        return (n & 1u) ? vals[n / 2] : 0.5 * (vals[n / 2 - 1] + vals[n / 2]);
    }

    void reset() {
        pre_.clear();
        during_.clear();
        active_ = false;
        verified_ = false;
        baseline_median_w_ = -1.0;
        engaged_ms_ = -1.0;
        cooldown_until_ms_ = -1.0;
        last_watts_ = -1.0;
    }

    void clear_pre() {
        pre_.clear();
    }

    void deactivate() {
        active_ = false;
        verified_ = false;
        baseline_median_w_ = -1.0;
        engaged_ms_ = -1.0;
        during_.clear();
    }

    bool active() const { return active_; }
    bool verified() const { return verified_; }
    double baseline_median_w() const { return baseline_median_w_; }

    bool in_cooldown(double now_ms_val) const {
        return now_ms_val > 0.0 && cooldown_until_ms_ > 0.0 && now_ms_val < cooldown_until_ms_;
    }

    void observe_pre(double now_ms_val, double soc_watts) {
        if (!std::isfinite(soc_watts) || soc_watts <= 0.5) return;
        last_watts_ = soc_watts;
        if (now_ms_val > 0.0) {
            pre_.erase(std::remove_if(pre_.begin(), pre_.end(), [&](const Sample& s) {
                return s.t_ms > 0.0 && (now_ms_val - s.t_ms) > kPreMaxAgeMs;
            }), pre_.end());
        }
        if (pre_.size() == kPreCap) pre_.erase(pre_.begin());
        pre_.push_back({now_ms_val, soc_watts});
    }

    void begin(double now_ms_val, double fallback_watts = -1.0) {
        std::vector<double> vals;
        vals.reserve(pre_.size());
        for (const auto& s : pre_) {
            if (now_ms_val <= 0.0 || s.t_ms <= 0.0 || (now_ms_val - s.t_ms) <= kPreMaxAgeMs) {
                vals.push_back(s.watts);
            }
        }
        double base = median_of(vals);
        if (base <= 0.5) {
            if (std::isfinite(fallback_watts) && fallback_watts > 0.5) base = fallback_watts;
            else if (std::isfinite(last_watts_) && last_watts_ > 0.5) base = last_watts_;
        }
        baseline_median_w_ = base;
        engaged_ms_ = (now_ms_val > 0.0) ? now_ms_val : -1.0;
        during_.clear();
        active_ = true;
        verified_ = false;
    }

    // Returns true if the active throttle should be reverted (< 2 W median savings over 10 s).
    bool observe_active(double now_ms_val, double soc_watts) {
        if (!active_ || !std::isfinite(soc_watts) || soc_watts <= 0.5) return false;
        last_watts_ = soc_watts;
        if (baseline_median_w_ <= 0.5) {
            baseline_median_w_ = soc_watts;
            if (engaged_ms_ < 0.0 && now_ms_val > 0.0) engaged_ms_ = now_ms_val;
            return false;
        }
        if (engaged_ms_ < 0.0 && now_ms_val > 0.0) {
            engaged_ms_ = now_ms_val;
        }
        if (verified_) return false;
        if (during_.size() == kDuringCap) during_.erase(during_.begin());
        during_.push_back(soc_watts);
        if (engaged_ms_ < 0.0 || now_ms_val <= 0.0 || (now_ms_val - engaged_ms_) < kVerifyWindowMs) {
            return false;
        }
        const double during_med = median_of(during_);
        if (during_med > 0.5 && (baseline_median_w_ - during_med) >= kMinWattSavingsW) {
            verified_ = true;
            return false;
        }
        deactivate();
        cooldown_until_ms_ = now_ms_val + kCooldownMs;
        ++reverted_count;
        return true;
    }

private:
    std::vector<Sample> pre_;
    std::vector<double> during_;
    bool active_ = false;
    bool verified_ = false;
    double baseline_median_w_ = -1.0;
    double engaged_ms_ = -1.0;
    double cooldown_until_ms_ = -1.0;
    double last_watts_ = -1.0;
};

struct ThermalCadenceGate {
    uint64_t frame_counter = 0;
    double last_frame_ms = -1.0;
    bool last_decision = true;
    std::mutex mu;

    void reset() {
        std::lock_guard<std::mutex> lk(mu);
        frame_counter = 0;
        last_frame_ms = -1.0;
        last_decision = true;
    }

    // Decides once per unique captured frame timestamp (preserving decision across
    // prepare_proxy -> select_hybrid calls on the same frame) whether NPU submission
    // should proceed under an integer frame stride (1 = every frame, 2 = every 2nd frame).
    bool allow(bool cadence_mode, int stride, bool resubmit, double frame_ms) {
        std::lock_guard<std::mutex> lk(mu);
        const int eff_stride = cadence_mode ? std::max(1, stride) : 1;
        if (frame_ms <= 0.0 || frame_ms > last_frame_ms + 0.01) {
            if (frame_ms > 0.0) last_frame_ms = frame_ms;
            ++frame_counter;
            last_decision = resubmit || eff_stride <= 1 || ((frame_counter % uint64_t(eff_stride)) == 1);
            return last_decision;
        }
        return resubmit ? true : last_decision;
    }
};

struct ThermalPowerProfile {
    double ac_warm_w = 37.0;
    double ac_cool_w = 33.0;
    double ac_hot_w = 48.0;
    double ac_leave_hot_w = 43.0;
    double bat_hot_w = 28.0;
    double bat_leave_hot_w = 24.0;
    double duty_qnn_max_ms = 17.5;

    static constexpr ThermalPowerProfile for_htp_arch(uint32_t arch) {
        if (arch == 73u) {
            // Snapdragon X (1st-gen X1 Elite / X1 Plus / X1-26-100, Hexagon V73, 15-32 W TDP envelope).
            return ThermalPowerProfile{24.0, 20.0, 32.0, 28.0, 18.0, 15.0, 28.0};
        }
        // Snapdragon X2 (Hexagon V81, 45-60 W TDP envelope).
        return ThermalPowerProfile{37.0, 33.0, 48.0, 43.0, 28.0, 24.0, 17.5};
    }
};

struct ThermalPacingGovernor {
    ThermalPowerProfile power_profile = ThermalPowerProfile::for_htp_arch(81u);
    ThermalState state = ThermalState::Cool;
    double last_transition_ms = -1e9;
    int tracked_preset = -1;
    int baseline_samples = 0;
    double cold_qnn_ms = 0.0;
    double ema_qnn_ms = 0.0;
    int cool_baseline_samples = 0;
    double cool_baseline_qnn_ms = 0.0;
    bool confirmed_cool = false;
    int hot_streak = 0;
    int cool_streak = 0;
    bool duty_regressed = false;
    bool relative_rate_caps = false; // opt-in (--thermal-relative-caps): 85% Warm / 65% Hot of preset max rate (reverted default OFF after r32 live AC showed +0.25-0.29 W Hot savings < 2 W)
    MedianWattSavingsGuard async_rel_guard{};

    static constexpr double kWarmRelativeFrac = 0.85;
    static constexpr double kHotRelativeFrac = 0.65;
    static constexpr double kMinRelativeCapHz = 10.0;

    static double compute_relative_cap_hz(double qnn_ms, double frac, double legacy_cap_hz) {
        if (!std::isfinite(qnn_ms) || qnn_ms <= 0.5) return legacy_cap_hz;
        const double max_rate_hz = 1000.0 / qnn_ms;
        return std::clamp(max_rate_hz * frac, kMinRelativeCapHz, legacy_cap_hz);
    }

    void set_htp_arch(uint32_t arch) {
        power_profile = ThermalPowerProfile::for_htp_arch(arch);
    }

    bool has_cool_baseline() const {
        return cool_baseline_samples >= 4 && std::isfinite(cool_baseline_qnn_ms) && cool_baseline_qnn_ms > 0.5;
    }

    double valid_cool_baseline_ms() const {
        return has_cool_baseline() ? cool_baseline_qnn_ms : 0.0;
    }

    void reset(int preset_idx = -1) {
        tracked_preset = preset_idx;
        baseline_samples = 0;
        cold_qnn_ms = 0.0;
        ema_qnn_ms = 0.0;
        cool_baseline_samples = 0;
        cool_baseline_qnn_ms = 0.0;
        confirmed_cool = false;
        hot_streak = 0;
        cool_streak = 0;
        duty_regressed = false;
        state = ThermalState::Cool;
        last_transition_ms = -1e9;
        async_rel_guard.reset();
    }

    void select_preset(int preset_idx) {
        if (preset_idx != tracked_preset) {
            tracked_preset = preset_idx;
            baseline_samples = 0;
            cold_qnn_ms = 0.0;
            ema_qnn_ms = 0.0;
            cool_baseline_samples = 0;
            cool_baseline_qnn_ms = 0.0;
            hot_streak = 0;
            cool_streak = 0;
            duty_regressed = false;
        }
    }

    void observe_qnn(int preset_idx, double qnn_ms) {
        select_preset(preset_idx);
        if (!std::isfinite(qnn_ms) || qnn_ms <= 0.1) return;
        if (baseline_samples < 12) {
            ++baseline_samples;
            if (cold_qnn_ms <= 0.0 || qnn_ms < cold_qnn_ms) cold_qnn_ms = qnn_ms;
            ema_qnn_ms = (ema_qnn_ms <= 0.0) ? qnn_ms : (0.75 * ema_qnn_ms + 0.25 * qnn_ms);
        } else {
            ema_qnn_ms = 0.85 * ema_qnn_ms + 0.15 * qnn_ms;
        }
        // Only record a Cool-state baseline when evaluate() has confirmed Cool thermal state
        // (never from Warm/Hot or an unverified Warm/battery startup window).
        if (state == ThermalState::Cool && confirmed_cool && cool_baseline_samples < 12) {
            ++cool_baseline_samples;
            if (cool_baseline_qnn_ms <= 0.0 || qnn_ms < cool_baseline_qnn_ms) {
                cool_baseline_qnn_ms = qnn_ms;
            }
        }
    }

    // Only comparable full computations count. An old publication can briefly
    // survive a ladder change, and cached or partial work has a different cost.
    void consumed(int preset, bool fresh, bool full, double ms) {
        select_preset(preset);
        if (fresh && full) observe_qnn(preset, ms);
    }

    ThermalPacingDecision evaluate(double now_ms_val, double soc_watts, int ac_status, double last_qnn_ms,
                                   bool is_sync = false) {
        const bool on_battery = (ac_status == 0);
        const bool has_watts = (soc_watts > 0.5);
        const double creep = (cold_qnn_ms > 1.0 && baseline_samples >= 12) ? (ema_qnn_ms / cold_qnn_ms) : 1.0;

        // Guard against Duty-Cycle latency regressions when Cool.
        if (state == ThermalState::Cool && creep > 1.20) {
            duty_regressed = true;
        }

        const bool want_hot =
            (has_watts && (on_battery ? (soc_watts >= power_profile.bat_hot_w) : (soc_watts >= power_profile.ac_hot_w))) ||
            (creep >= 1.18);
        const bool want_warm =
            want_hot || on_battery ||
            (has_watts && soc_watts >= power_profile.ac_warm_w) ||
            (creep >= 1.10);

        const bool can_leave_hot =
            (!has_watts || soc_watts < (on_battery ? power_profile.bat_leave_hot_w : power_profile.ac_leave_hot_w)) &&
            (creep < 1.10);
        const bool can_leave_warm =
            !on_battery &&
            (!has_watts || soc_watts < power_profile.ac_cool_w) &&
            (creep < 1.06);

        if (want_hot) {
            ++hot_streak;
            cool_streak = 0;
        } else {
            hot_streak = 0;
            if ((state == ThermalState::Hot && can_leave_hot) ||
                (state == ThermalState::Warm && can_leave_warm)) {
                ++cool_streak;
            } else {
                cool_streak = 0;
            }
        }

        const bool dwell_ok = (now_ms_val - last_transition_ms) >= 3000.0;
        if (dwell_ok) {
            if (state != ThermalState::Hot && hot_streak >= 2) {
                state = ThermalState::Hot;
                last_transition_ms = now_ms_val;
                cool_streak = 0;
            } else if (state == ThermalState::Cool && want_warm) {
                state = ThermalState::Warm;
                last_transition_ms = now_ms_val;
                cool_streak = 0;
            } else if (state == ThermalState::Hot && cool_streak >= 2) {
                state = ThermalState::Warm;
                last_transition_ms = now_ms_val;
                cool_streak = 0;
            } else if (state == ThermalState::Warm && cool_streak >= 2) {
                state = ThermalState::Cool;
                last_transition_ms = now_ms_val;
                cool_streak = 0;
            }
        }

        ThermalPacingDecision d;
        d.state = state;
        confirmed_cool = (state == ThermalState::Cool) && !want_warm;
        const double ref_qnn_ms =
            (cold_qnn_ms > 0.5 && baseline_samples >= 4) ? cold_qnn_ms :
            (ema_qnn_ms > 0.5) ? ema_qnn_ms : last_qnn_ms;
        if (state == ThermalState::Hot) {
            d.want_share_cpu = true;
            d.want_duty_cycle = true;
            const double rel_hot_hz = compute_relative_cap_hz(ref_qnn_ms, kHotRelativeFrac, 45.0);
            const bool rel_stricter = relative_rate_caps && !is_sync && (rel_hot_hz < 44.99);
            if (rel_stricter && !async_rel_guard.in_cooldown(now_ms_val)) {
                if (!async_rel_guard.active()) {
                    if (has_watts) async_rel_guard.observe_pre(now_ms_val, soc_watts);
                    async_rel_guard.begin(now_ms_val, has_watts ? soc_watts : -1.0);
                    d.cap_npu_hz = rel_hot_hz;
                } else if (async_rel_guard.observe_active(now_ms_val, soc_watts)) {
                    d.cap_npu_hz = 45.0;
                    d.relative_cap_reverted = true;
                } else {
                    d.cap_npu_hz = rel_hot_hz;
                }
            } else {
                if (async_rel_guard.active()) async_rel_guard.deactivate();
                if (!is_sync && has_watts && want_hot) async_rel_guard.observe_pre(now_ms_val, soc_watts);
                d.cap_npu_hz = relative_rate_caps ? (rel_stricter ? 45.0 : rel_hot_hz) : 45.0;
            }
            d.cap_frame_stride = 2;
            d.recommended_poll_us = 0;
        } else if (state == ThermalState::Warm) {
            if (async_rel_guard.active()) async_rel_guard.deactivate();
            if (!is_sync && has_watts && want_hot) async_rel_guard.observe_pre(now_ms_val, soc_watts);
            else if (!want_hot) async_rel_guard.clear_pre();
            d.want_share_cpu = true;
            d.want_duty_cycle = true;
            d.cap_npu_hz = relative_rate_caps
                ? compute_relative_cap_hz(ref_qnn_ms, kWarmRelativeFrac, 60.0)
                : 60.0;
            d.cap_frame_stride = 1;
            d.recommended_poll_us = 250;
        } else {
            if (async_rel_guard.active()) async_rel_guard.deactivate();
            if (!want_hot) async_rel_guard.clear_pre();
            d.want_share_cpu = false;
            d.want_duty_cycle = !duty_regressed && (last_qnn_ms > 0.1 && last_qnn_ms <= power_profile.duty_qnn_max_ms);
            d.cap_npu_hz = 0.0;
            d.cap_frame_stride = 1;
            d.recommended_poll_us = -1;
        }
        return d;
    }
};

inline double sync_processing_ms(double pack_ms, double qnn_ms, double dec_ms, double comp_ms) {
    return std::max(0.0, pack_ms) + std::max(0.0, qnn_ms) + std::max(0.0, dec_ms) + std::max(0.0, comp_ms);
}

// Rolling median tracker for captured game frame intervals (used by Async AutoPresetGovernor).
struct SourceIntervalTracker {
    static constexpr size_t kRingCap = 16;
    static constexpr size_t kMinSamples = 6;

    void reset() {
        intervals_.clear();
        last_ts_ms_ = 0.0;
    }

    void observe_stamp(double ts_ms, double fallback_now_ms) {
        const double s = (std::isfinite(ts_ms) && ts_ms > 0.0) ? ts_ms : fallback_now_ms;
        if (!std::isfinite(s) || s <= 0.0) return;
        if (last_ts_ms_ > 0.0 && s > last_ts_ms_) {
            const double dt = s - last_ts_ms_;
            if (dt >= 3.0 && dt <= 250.0) {
                if (intervals_.size() == kRingCap) intervals_.erase(intervals_.begin());
                intervals_.push_back(dt);
            }
        }
        if (s > last_ts_ms_) last_ts_ms_ = s;
    }

    void observe_stamps(const std::vector<double>& stamps_ms, double fallback_now_ms) {
        bool any_positive = false;
        for (double s : stamps_ms) {
            if (std::isfinite(s) && s > 0.0) {
                any_positive = true;
                observe_stamp(s, fallback_now_ms);
            }
        }
        if (!any_positive) observe_stamp(0.0, fallback_now_ms);
    }

    double median_ms() const {
        if (intervals_.size() < kMinSamples) return 0.0;
        std::vector<double> sorted = intervals_;
        std::sort(sorted.begin(), sorted.end());
        const size_t n = sorted.size();
        return (n & 1u) ? sorted[n / 2] : 0.5 * (sorted[n / 2 - 1] + sorted[n / 2]);
    }

    size_t sample_count() const { return intervals_.size(); }

private:
    std::vector<double> intervals_;
    double last_ts_ms_ = 0.0;
};

// -----------------------------------------------------------------------------
// Feature #5: Auto-Cadence Preset Governor (Hysteresis-guarded 1x / 2x ladder stepper)
// -----------------------------------------------------------------------------
class AutoPresetGovernor {
public:
    void reset() {
        last_step_ms_ = 0.0;
        last_eval_ms_ = 0.0;
        up_streak_ = 0;
        down_streak_ = 0;
    }

    template <class Preset>
    static std::vector<int> build_ladder(const std::vector<Preset>& presets, int cur_idx) {
        std::vector<int> ladder;
        if (presets.size() < 2 || cur_idx < 0 || cur_idx >= int(presets.size())) return ladder;
        if (presets[size_t(cur_idx)].is_tile_ref) return ladder;
        const bool want_2x = presets[size_t(cur_idx)].is_2x;
        ladder.reserve(presets.size());
        for (int i = 0; i < int(presets.size()); ++i) {
            if (presets[size_t(i)].is_2x == want_2x && !presets[size_t(i)].is_tile_ref) ladder.push_back(i);
        }
        if (ladder.size() < 2) {
            ladder.clear();
            return ladder;
        }
        std::stable_sort(ladder.begin(), ladder.end(), [&](int a, int b) {
            const double ga = presets[size_t(a)].gop;
            const double gb = presets[size_t(b)].gop;
            if (ga > 0.0 && gb > 0.0 && std::fabs(ga - gb) > 1e-3) return ga < gb;
            return a < b;
        });
        return ladder;
    }

    static int find_ladder_pos(const std::vector<int>& ladder, int cur_idx) {
        for (int k = 0; k < int(ladder.size()); ++k) {
            if (ladder[size_t(k)] == cur_idx) return k;
        }
        return -1;
    }

    template <class Preset>
    static bool has_lighter_preset(const std::vector<Preset>& presets, int cur_idx) {
        const auto ladder = build_ladder(presets, cur_idx);
        return find_ladder_pos(ladder, cur_idx) > 0;
    }

    static double async_step_down_limit_ms(double median_source_interval_ms) {
        if (std::isfinite(median_source_interval_ms) && median_source_interval_ms > 0.0) {
            const double eff_iv = std::min(median_source_interval_ms, 35.0);
            return std::max(18.2, 0.85 * eff_iv);
        }
        return 18.2;
    }

    // Returns new preset index if a step should happen, or -1 if staying on cur_idx.
    // For Sync mode, rolling_proc_ms must be processing time only (excluding queue/Present waits).
    // For Async mode, optional median_source_interval_ms lets limits track the game's frame rate
    // (step down > max(18.2, 0.85 * min(interval, 35)), step up <= max(15.0, 0.70 * min(interval, 35))).
    template <class Preset>
    int evaluate(const std::vector<Preset>& presets,
                 int cur_idx, bool is_sync,
                 double rolling_npu_ms, double rolling_proc_ms,
                 double now_ms_val, bool ignore_time_gate = false,
                 bool thermal_hot = false,
                 double median_source_interval_ms = 0.0,
                 bool hold_step_down = false) {
        if (rolling_npu_ms <= 0.1) return -1;
        const auto ladder = build_ladder(presets, cur_idx);
        const int pos = find_ladder_pos(ladder, cur_idx);
        if (pos < 0) return -1;
        if (!ignore_time_gate) {
            if (last_eval_ms_ > 0.0 && (now_ms_val - last_eval_ms_) < 1500.0) return -1;
            last_eval_ms_ = now_ms_val;
            if (last_step_ms_ > 0.0 && (now_ms_val - last_step_ms_) < 3000.0) return -1;
        }

        const double async_down_ms = is_sync ? 18.2 : async_step_down_limit_ms(median_source_interval_ms);
        double async_up_ms = 15.0;
        if (!is_sync && std::isfinite(median_source_interval_ms) && median_source_interval_ms > 0.0) {
            const double eff_iv = std::min(median_source_interval_ms, 35.0);
            async_up_ms = std::max(15.0, 0.70 * eff_iv);
        }

        const bool overloaded = (is_sync && thermal_hot) ||
            (is_sync ? (rolling_proc_ms > 16.5) : (rolling_npu_ms > async_down_ms));
        if (overloaded) {
            up_streak_ = 0;
            // In Async mode, do not step down merely because Thermal Guard deliberately slowed NPU cadence.
            // In Sync mode, Hot step-down is the intended thermal response and is NEVER held.
            if (!is_sync && hold_step_down) {
                down_streak_ = 0;
                return -1;
            }
            if (pos > 0 && (++down_streak_ >= 1)) {
                down_streak_ = 0;
                last_step_ms_ = now_ms_val;
                return ladder[size_t(pos - 1)];
            }
            return -1;
        }
        down_streak_ = 0;

        if (!(is_sync && thermal_hot) && !(!is_sync && thermal_hot) && pos + 1 < int(ladder.size())) {
            const int nxt_idx = ladder[size_t(pos + 1)];
            const double g_cur = presets[size_t(cur_idx)].gop;
            const double g_nxt = presets[size_t(nxt_idx)].gop;
            const double ratio = (g_cur > 0.0 && g_nxt > 0.0) ? (g_nxt / g_cur) : 1.35;
            const double proj_npu = rolling_npu_ms * ratio;
            const double host_overhead = std::max(0.0, rolling_proc_ms - rolling_npu_ms);
            const bool has_headroom = is_sync ? ((host_overhead + proj_npu) <= 13.8) : (proj_npu <= async_up_ms);
            if (has_headroom) {
                if (++up_streak_ >= 2) {
                    up_streak_ = 0;
                    last_step_ms_ = now_ms_val;
                    return nxt_idx;
                }
            } else {
                up_streak_ = 0;
            }
        } else {
            up_streak_ = 0;
        }
        return -1;
    }

private:
    double last_step_ms_ = 0.0;
    double last_eval_ms_ = 0.0;
    int up_streak_ = 0;
    int down_streak_ = 0;
};

// Sync-mode ThermalState::Hot action controller: avoids Async's 45 Hz timer cap
// (which causes 16.7/33.3 ms beat judder at 60/120 Hz) and instead switches HTP
// completion to interrupt-only polling (0 us), prefers Auto-preset step-down on
// CPU Sync when lighter tiers remain, or applies an integer 1/2 WGC capture
// stride when sustained 12-sample mean period <= 20.5 ms (>= ~49 FPS, hysteresis release >= 24.0 ms).
struct SyncThermalPacer {
    static constexpr double kEngagePeriodMs = 20.5;
    static constexpr double kReleasePeriodMs = 24.0;
    static constexpr size_t kMinIntervalSamples = 12;
    static constexpr size_t kRingCap = 16;
    static constexpr double kMinWattSavingsW = 2.0;
    static constexpr double kVerifySavingsWindowMs = 10000.0;  // 10 s window to verify >= 2 W drop
    static constexpr double kIneffectiveCooldownMs = 300000.0; // 5 min wait before trying 1/2 stride again

    struct Decision {
        bool skip_frame = false;
        int min_cadence_m = 1;
        bool stride_active = false;
        int override_poll_us = -1;
    };

    uint64_t reverted_for_low_savings = 0;

    void reset() {
        intervals_.clear();
        last_ts_ms_ = 0.0;
        stride_active_ = false;
        frames_since_take_ = 0;
        last_soc_watts_ = -1.0;
        watt_guard_.reset();
    }

    bool in_ineffective_cooldown(double now_ms_val) const {
        return watt_guard_.in_cooldown(now_ms_val);
    }

    // Feed live SoC watts periodically (e.g. every 2 s from evaluate_thermal_guard).
    // Uses rolling medians before vs during the 10 s window so a single noisy low
    // sample cannot falsely verify >= 2 W savings.
    // Returns true if active Sync 1/2 halving was reverted because it failed to save >= 2 W within 10 s.
    bool observe_soc_watts(double now_ms_val, double soc_watts) {
        if (!std::isfinite(soc_watts) || soc_watts <= 0.5) return false;
        last_soc_watts_ = soc_watts;
        if (!stride_active_) {
            watt_guard_.observe_pre(now_ms_val, soc_watts);
            return false;
        }
        if (watt_guard_.observe_active(now_ms_val, soc_watts)) {
            stride_active_ = false;
            frames_since_take_ = 0;
            reverted_for_low_savings = watt_guard_.reverted_count;
            return true;
        }
        return false;
    }

    void observe_source_stamps(const std::vector<double>& stamps_ms, double fallback_now_ms) {
        auto ingest = [&](double s) {
            if (!std::isfinite(s) || s <= 0.0) return;
            if (last_ts_ms_ > 0.0 && s > last_ts_ms_) {
                const double dt = s - last_ts_ms_;
                if (dt >= 3.0 && dt <= 250.0) {
                    if (intervals_.size() == kRingCap) intervals_.erase(intervals_.begin());
                    intervals_.push_back(dt);
                }
            }
            if (s > last_ts_ms_) last_ts_ms_ = s;
        };
        bool any_positive = false;
        for (double s : stamps_ms) {
            if (std::isfinite(s) && s > 0.0) {
                any_positive = true;
                ingest(s);
            }
        }
        if (!any_positive) ingest(fallback_now_ms);
    }

    double median_source_ms() const {
        if (intervals_.empty()) return 0.0;
        std::vector<double> sorted = intervals_;
        std::sort(sorted.begin(), sorted.end());
        const size_t n = sorted.size();
        return (n & 1u) ? sorted[n / 2] : 0.5 * (sorted[n / 2 - 1] + sorted[n / 2]);
    }

    double mean_source_ms() const {
        if (intervals_.empty()) return 0.0;
        double sum = 0.0;
        for (double dt : intervals_) sum += dt;
        return sum / double(intervals_.size());
    }

    bool would_stride(bool auto_can_step_down, double now_ms_val = 0.0) const {
        if (auto_can_step_down || intervals_.size() < kMinIntervalSamples) return false;
        if (in_ineffective_cooldown(now_ms_val)) return false;
        const double avg = mean_source_ms();
        if (avg <= 0.0) return false;
        return stride_active_ ? (avg < kReleasePeriodMs) : (avg <= kEngagePeriodMs);
    }

    Decision evaluate_capture(bool action_enabled, ThermalState state, bool auto_can_step_down,
                              bool using_cadence_lock, size_t dropped_count = 0,
                              double now_ms_val = 0.0) {
        if (!action_enabled || state != ThermalState::Hot) {
            stride_active_ = false;
            frames_since_take_ = 0;
            watt_guard_.deactivate();
            return {};
        }
        if (auto_can_step_down || in_ineffective_cooldown(now_ms_val)) {
            stride_active_ = false;
            frames_since_take_ = 0;
            watt_guard_.deactivate();
            return {false, 1, false, 0};
        }
        const bool next_stride = would_stride(false, now_ms_val);
        const bool engaged_now = !stride_active_ && next_stride;
        stride_active_ = next_stride;
        if (!stride_active_) {
            frames_since_take_ = 0;
            watt_guard_.deactivate();
            return {false, 1, false, 0};
        }
        if (engaged_now) {
            frames_since_take_ = 2;
            watt_guard_.begin(now_ms_val, last_soc_watts_);
        }
        if (using_cadence_lock) {
            frames_since_take_ = 0;
            return {false, 2, true, 0};
        }
        frames_since_take_ += 1ull + uint64_t(dropped_count);
        if (frames_since_take_ < 2) {
            return {true, 1, true, 0};
        }
        frames_since_take_ = 0;
        return {false, 1, true, 0};
    }

private:
    std::vector<double> intervals_;
    double last_ts_ms_ = 0.0;
    bool stride_active_ = false;
    uint64_t frames_since_take_ = 0;
    double last_soc_watts_ = -1.0;
    MedianWattSavingsGuard watt_guard_{};
};
} // namespace overlay_extras
