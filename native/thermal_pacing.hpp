#pragma once
#include <cmath>

namespace overlay_extras {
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
    int recommended_poll_us = -1; // -1 = keep preset/default polling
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
            d.recommended_poll_us = 0;
        } else if (state == ThermalState::Warm) {
            d.want_share_cpu = true;
            d.want_duty_cycle = true;
            d.cap_npu_hz = 60.0;
            d.recommended_poll_us = 250;
        } else {
            d.want_share_cpu = false;
            d.want_duty_cycle = !duty_regressed && (last_qnn_ms > 0.1 && last_qnn_ms <= 17.5);
            d.cap_npu_hz = 0.0;
            d.recommended_poll_us = -1;
        }
        return d;
    }
};
} // namespace overlay_extras
