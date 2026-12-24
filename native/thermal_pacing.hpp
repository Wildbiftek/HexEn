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

struct ThermalPacingGovernor {
    ThermalState state = ThermalState::Cool;
    double last_transition_ms = -1e9;
    int tracked_preset = -1;
    int baseline_samples = 0;
    double cold_qnn_ms = 0.0;
    double ema_qnn_ms = 0.0;
    int hot_streak = 0;
    int cool_streak = 0;
    bool duty_regressed = false;

    void reset(int preset_idx = -1) {
        tracked_preset = preset_idx;
        baseline_samples = 0;
        cold_qnn_ms = 0.0;
        ema_qnn_ms = 0.0;
        hot_streak = 0;
        cool_streak = 0;
        duty_regressed = false;
        state = ThermalState::Cool;
        last_transition_ms = -1e9;
    }

    void select_preset(int preset_idx) {
        if (preset_idx != tracked_preset) {
            tracked_preset = preset_idx;
            baseline_samples = 0;
            cold_qnn_ms = 0.0;
            ema_qnn_ms = 0.0;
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
    }

    // Only comparable full computations count. An old publication can briefly
    // survive a ladder change, and cached or partial work has a different cost.
    void consumed(int preset, bool fresh, bool full, double ms) {
        select_preset(preset);
        if (fresh && full) observe_qnn(preset, ms);
    }

    ThermalPacingDecision evaluate(double now_ms_val, double soc_watts, int ac_status, double last_qnn_ms) {
        const bool on_battery = (ac_status == 0);
        const bool has_watts = (soc_watts > 0.5);
        const double creep = (cold_qnn_ms > 1.0 && baseline_samples >= 12) ? (ema_qnn_ms / cold_qnn_ms) : 1.0;

        // Guard against Duty-Cycle latency regressions when Cool.
        if (state == ThermalState::Cool && creep > 1.20) {
            duty_regressed = true;
        }

        const bool want_hot =
            (has_watts && (on_battery ? (soc_watts >= 28.0) : (soc_watts >= 48.0))) ||
            (creep >= 1.18);
        const bool want_warm =
            want_hot || on_battery ||
            (has_watts && soc_watts >= 37.0) ||
            (creep >= 1.10);

        const bool can_leave_hot =
            (!has_watts || soc_watts < (on_battery ? 24.0 : 43.0)) &&
            (creep < 1.10);
        const bool can_leave_warm =
            !on_battery &&
            (!has_watts || soc_watts < 33.0) &&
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
        if (state == ThermalState::Hot) {
            d.want_share_cpu = true;
            d.want_duty_cycle = true;
            d.cap_npu_hz = 45.0;
            d.cap_frame_stride = 2;
            d.recommended_poll_us = 0;
        } else if (state == ThermalState::Warm) {
            d.want_share_cpu = true;
            d.want_duty_cycle = true;
            d.cap_npu_hz = 60.0;
            d.cap_frame_stride = 1;
            d.recommended_poll_us = 250;
        } else {
            d.want_share_cpu = false;
            d.want_duty_cycle = !duty_regressed && (last_qnn_ms > 0.1 && last_qnn_ms <= 17.5);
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

    // Returns new preset index if a step should happen, or -1 if staying on cur_idx.
    // For Sync mode, rolling_proc_ms must be processing time only (excluding queue/Present waits).
    template <class Preset>
    int evaluate(const std::vector<Preset>& presets,
                 int cur_idx, bool is_sync,
                 double rolling_npu_ms, double rolling_proc_ms,
                 double now_ms_val, bool ignore_time_gate = false) {
        if (presets.size() < 2 || cur_idx < 0 || cur_idx >= int(presets.size())) return -1;
        if (presets[size_t(cur_idx)].is_tile_ref) return -1;
        if (rolling_npu_ms <= 0.1) return -1;
        if (!ignore_time_gate) {
            if (last_eval_ms_ > 0.0 && (now_ms_val - last_eval_ms_) < 1500.0) return -1;
            last_eval_ms_ = now_ms_val;
            if (last_step_ms_ > 0.0 && (now_ms_val - last_step_ms_) < 3000.0) return -1;
        }

        const bool want_2x = presets[size_t(cur_idx)].is_2x;
        std::vector<int> ladder;
        ladder.reserve(presets.size());
        for (int i = 0; i < int(presets.size()); ++i) {
            if (presets[size_t(i)].is_2x == want_2x && !presets[size_t(i)].is_tile_ref) ladder.push_back(i);
        }
        if (ladder.size() < 2) return -1;
        std::stable_sort(ladder.begin(), ladder.end(), [&](int a, int b) {
            const double ga = presets[size_t(a)].gop;
            const double gb = presets[size_t(b)].gop;
            if (ga > 0.0 && gb > 0.0 && std::fabs(ga - gb) > 1e-3) return ga < gb;
            return a < b;
        });

        int pos = -1;
        for (int k = 0; k < int(ladder.size()); ++k) {
            if (ladder[size_t(k)] == cur_idx) { pos = k; break; }
        }
        if (pos < 0) return -1;

        const bool overloaded = is_sync ? (rolling_proc_ms > 16.5) : (rolling_npu_ms > 18.2);
        if (overloaded) {
            up_streak_ = 0;
            if (pos > 0 && (++down_streak_ >= 1)) {
                down_streak_ = 0;
                last_step_ms_ = now_ms_val;
                return ladder[size_t(pos - 1)];
            }
            return -1;
        }
        down_streak_ = 0;

        if (pos + 1 < int(ladder.size())) {
            const int nxt_idx = ladder[size_t(pos + 1)];
            const double g_cur = presets[size_t(cur_idx)].gop;
            const double g_nxt = presets[size_t(nxt_idx)].gop;
            const double ratio = (g_cur > 0.0 && g_nxt > 0.0) ? (g_nxt / g_cur) : 1.35;
            const double proj_npu = rolling_npu_ms * ratio;
            const double host_overhead = std::max(0.0, rolling_proc_ms - rolling_npu_ms);
            const bool has_headroom = is_sync ? ((host_overhead + proj_npu) <= 13.8) : (proj_npu <= 15.0);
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
} // namespace overlay_extras
