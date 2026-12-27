#pragma once

#include <cstdint>

namespace hexen::auto_hysteresis {

// Prevents Automatic Quality (auto_gov / calibrated governor) from thrashing DX12/Vulkan
// grid/ION layouts on borderline frame times while keeping thermal Hot step-downs responsive
// and manual preset switches instantaneous.
class GpuPresetHysteresis {
public:
    static constexpr double kMinSwitchMs = 8000.0;
    static constexpr double kUrgentDownMs = 2500.0;
    static constexpr int kConfirmUpSamples = 2;

    void reset() {
        last_switch_ms_ = -1e9;
        pending_preset_ = -1;
        pending_count_ = 0;
        committed_preset_ = -1;
    }

    void note_manual_commit(int preset_idx, double now_ms) {
        committed_preset_ = preset_idx;
        last_switch_ms_ = now_ms;
        pending_preset_ = -1;
        pending_count_ = 0;
    }

    bool allow_switch(double now_ms, int current_preset, int proposed_preset,
                      bool gpu_active, bool is_step_up, bool urgent_thermal_down = false) {
        if (proposed_preset < 0 || proposed_preset == current_preset) {
            pending_preset_ = -1;
            pending_count_ = 0;
            return false;
        }
        if (!gpu_active) {
            committed_preset_ = proposed_preset;
            last_switch_ms_ = now_ms;
            pending_preset_ = -1;
            pending_count_ = 0;
            return true;
        }
        const double min_wait = urgent_thermal_down ? kUrgentDownMs : kMinSwitchMs;
        if (committed_preset_ >= 0 && (now_ms - last_switch_ms_) < min_wait) {
            return false;
        }
        if (is_step_up && !urgent_thermal_down) {
            if (pending_preset_ == proposed_preset) {
                ++pending_count_;
            } else {
                pending_preset_ = proposed_preset;
                pending_count_ = 1;
            }
            if (pending_count_ < kConfirmUpSamples) return false;
        }
        committed_preset_ = proposed_preset;
        last_switch_ms_ = now_ms;
        pending_preset_ = -1;
        pending_count_ = 0;
        return true;
    }

    int committed_preset() const { return committed_preset_; }
    double last_switch_ms() const { return last_switch_ms_; }

private:
    double last_switch_ms_ = -1e9;
    int pending_preset_ = -1;
    int pending_count_ = 0;
    int committed_preset_ = -1;
};

}  // namespace hexen::auto_hysteresis
