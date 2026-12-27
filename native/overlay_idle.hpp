#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>

namespace overlay_extras {

inline constexpr int default_deadline_hz = 60;

inline int saved_deadline_hz(int hz, int fallback = default_deadline_hz) {
    return hz == 0 || (hz >= 15 && hz <= 240) ? hz : fallback;
}

inline int next_deadline_hz(int hz) {
    for (int rate : {30, 40, 45, 60, 72, 90, 120, 144, 165, 240})
        if (rate > hz) return rate;
    return 30;
}

enum class DeadlineState { Burst, Duty, Fallback, Idle, Unavailable };

// A hit permits reuse of the last raw U16 output only. The host still runs
// temporal decoding and composition for the current frame. Callers retain
// ownership of both proxy buffers and invalidate on pause or reconfiguration.
struct LastNpuInput {
    int preset = -1;
    uint64_t execution = 0;
    int wp_milli = 1000;
    int boost_milli = 1000;
    bool wp_active = false;
    bool legacy_bright = false;
    int tone_milli = 1000;
    int structure_milli = 1000;

    bool matches(int next, uint64_t current, const std::vector<float>& previous,
                 const std::vector<float>& input, int cur_wp_milli = 1000,
                 int cur_boost_milli = 1000, bool cur_wp_active = false,
                 bool cur_legacy_bright = false,
                 int cur_tone_milli = 1000, int cur_structure_milli = 1000) const {
        return preset >= 0 && preset == next && execution == current && wp_milli == cur_wp_milli &&
               wp_active == cur_wp_active && legacy_bright == cur_legacy_bright &&
               tone_milli == cur_tone_milli && structure_milli == cur_structure_milli &&
               (!wp_active || boost_milli == cur_boost_milli) &&
               !input.empty() && previous.size() == input.size() &&
               std::memcmp(previous.data(), input.data(), input.size() * sizeof(float)) == 0;
    }
};

// Select a fixed timeout once per preset. Explicit command line values
// (including zero) and mixed-grid chains keep their original policy.
inline uint32_t preset_poll_us(uint32_t base, bool use_defaults, bool short_320, bool same_grid_pair,
                               bool staged_single_640 = false, bool is_v73 = false) {
    if (!use_defaults) return base;
    if (is_v73) return std::min(base, 250u);
    if (staged_single_640) return 250u;
    return short_320 && same_grid_pair ? 800u : base;
}

// Qualify against actual sync work, excluding cached edits and time waiting
// for the display. A failed trial stays on BURST until the next preset.
struct NpuDeadline {
    static constexpr int window = 32;
    int samples = 0, late = 0;
    double sum_qnn = 0, worst = 0, second = 0;
    double baseline_qnn = 0, baseline_tail = 0;
    bool blocked = false;

    bool observe(bool duty, double budget, double elapsed, double qnn) {
        if (blocked || budget <= 0) return false;
        if (qnn <= 0) return duty;
        ++samples;
        sum_qnn += qnn;
        if (elapsed > budget) ++late;
        if (elapsed >= worst) { second = worst; worst = elapsed; }
        else second = std::max(second, elapsed);
        if (duty && late >= 2) {
            blocked = true;
            return false;
        }
        if (samples < window) return duty;
        // Second slowest of 32 is nearest-rank p95. Leave room for wakeup
        // and bound QNN regression even on a very loose frame budget.
        const double mean = sum_qnn / window;
        bool next = duty;
        if (!duty && second + 0.75 <= budget && late == 0) {
            baseline_qnn = mean;
            baseline_tail = second;
            next = true;
        } else if (duty && (mean > baseline_qnn + 0.20 || second > baseline_tail + 0.50)) {
            blocked = true;
            next = false;
        }
        samples = late = 0;
        sum_qnn = worst = second = 0;
        return next;
    }
};

// Owned by the display thread. The async producer restores active votes
// immediately before execution. Never start the idle timer while it is busy.
class NpuIdleTimer {
public:
    static constexpr double delay_ms = 500.0;

    void reset() { since_ms_ = -1.0; }

    bool ready(double now_ms, bool outstanding_work) {
        if (outstanding_work) {
            reset();
            return false;
        }
        if (since_ms_ < 0.0) since_ms_ = now_ms;
        return remaining_ms(now_ms) <= 0.0;
    }

    double remaining_ms(double now_ms) const {
        return since_ms_ < 0.0 ? delay_ms : std::max(0.0, delay_ms - (now_ms - since_ms_));
    }

private:
    double since_ms_ = -1.0;
};

} // namespace overlay_extras
