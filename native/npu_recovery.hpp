#pragma once

#include <algorithm>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

namespace hexen::resilience {

struct NpuExecutionError : std::runtime_error {
    uint64_t qnn_rc = 0;
    bool injected = false;
    explicit NpuExecutionError(const std::string& msg, uint64_t rc = 0, bool is_injected = false)
        : std::runtime_error(msg), qnn_rc(rc), injected(is_injected) {}
};

struct NpuInjectionSpec {
    uint64_t trigger_call = 0; // 0 = disabled; 1-based QNN call index for first failure
    bool permanent = false;
    uint64_t repeat_count = 0; // 0 = single failure; >0 = fail every trigger_call inferences up to repeat_count times
    uint64_t period_calls = 0;

    uint64_t faults_fired = 0;
    uint64_t rebuilds_seen = 0;
    uint64_t reload_fail_remaining = 0;
    uint64_t reload_faults_fired = 0;

    bool enabled() const { return trigger_call > 0 || reload_fail_remaining > 0; }

    bool should_fail_reload() {
        if (reload_fail_remaining == 0) return false;
        --reload_fail_remaining;
        ++reload_faults_fired;
        return true;
    }

    // Called at each inference step using 1-based global_call (or calls since last rebuild).
    bool should_fail(uint64_t global_call, uint64_t calls_since_rebuild) {
        if (trigger_call == 0) return false;
        if (permanent) {
            // Fail at trigger_call, and immediately on the first inference after each rebuild.
            if (global_call >= trigger_call && (rebuilds_seen == 0 || calls_since_rebuild >= 1)) {
                ++faults_fired;
                return true;
            }
            return false;
        }
        const uint64_t max_faults = (repeat_count > 0) ? repeat_count : 1u;
        if (faults_fired >= max_faults) return false;
        const uint64_t step = (period_calls > 0) ? period_calls : trigger_call;
        if (rebuilds_seen == 0) {
            if (global_call >= trigger_call) {
                ++faults_fired;
                return true;
            }
            return false;
        }
        if (calls_since_rebuild >= step) {
            ++faults_fired;
            return true;
        }
        return false;
    }

    void note_rebuild() { ++rebuilds_seen; }
};

inline bool parse_npu_injection_spec(const std::string& raw, NpuInjectionSpec& out) {
    if (raw.empty()) return false;
    NpuInjectionSpec spec{};
    auto parse_u64 = [](const std::string& tok, uint64_t& dst) -> bool {
        if (tok.empty()) return false;
        for (char ch : tok) {
            if (ch < '0' || ch > '9') return false;
        }
        try {
            dst = std::stoull(tok);
            return dst > 0;
        } catch (...) {
            return false;
        }
    };
    if (raw.rfind("reload:", 0) == 0) {
        if (!parse_u64(raw.substr(7), spec.reload_fail_remaining)) return false;
        out = spec;
        return true;
    }
    size_t p1 = raw.find(':');
    if (p1 == std::string::npos) {
        if (!parse_u64(raw, spec.trigger_call)) return false;
        out = spec;
        return true;
    }
    if (!parse_u64(raw.substr(0, p1), spec.trigger_call)) return false;
    const std::string rest = raw.substr(p1 + 1);
    if (rest == "permanent") {
        spec.permanent = true;
        out = spec;
        return true;
    }
    if (rest.rfind("reload:", 0) == 0) {
        if (!parse_u64(rest.substr(7), spec.reload_fail_remaining)) return false;
        out = spec;
        return true;
    }
    if (rest.rfind("repeat:", 0) == 0) {
        const std::string rep = rest.substr(7);
        size_t p2 = rep.find(':');
        if (p2 == std::string::npos) {
            if (!parse_u64(rep, spec.repeat_count)) return false;
            spec.period_calls = spec.trigger_call;
        } else {
            if (!parse_u64(rep.substr(0, p2), spec.repeat_count)) return false;
            if (!parse_u64(rep.substr(p2 + 1), spec.period_calls)) return false;
        }
        out = spec;
        return true;
    }
    return false;
}

struct NpuRecoveryPolicy {
    static constexpr int kDefaultMaxRebuilds = 3;
    static constexpr int kDefaultMaxRebuildsPerWindow = 3;
    static constexpr double kDefaultRebuildWindowMs = 600000.0; // 10 minutes

    int max_consecutive_rebuilds = kDefaultMaxRebuilds;
    int max_rebuilds_per_window = kDefaultMaxRebuildsPerWindow;
    double rebuild_window_ms = kDefaultRebuildWindowMs;
    int consecutive_rebuilds = 0;
    int healthy_calls_since_rebuild = 0;
    uint64_t total_faults = 0;
    uint64_t total_rebuilds = 0;
    bool degraded_passthrough = false;
    std::string last_error;
    std::vector<double> rebuild_timestamps_ms;

    static int retry_delay_ms(int attempt_1based) {
        switch (attempt_1based) {
            case 1: return 500;
            case 2: return 1500;
            default: return 3500;
        }
    }

    void prune_window(double now_ms_val) {
        if (rebuild_window_ms <= 0.0 || now_ms_val <= 0.0) return;
        rebuild_timestamps_ms.erase(
            std::remove_if(rebuild_timestamps_ms.begin(), rebuild_timestamps_ms.end(),
                           [&](double ts) { return ts > 0.0 && (now_ms_val - ts) > rebuild_window_ms; }),
            rebuild_timestamps_ms.end());
    }

    int rebuilds_in_window(double now_ms_val) {
        prune_window(now_ms_val);
        return int(rebuild_timestamps_ms.size());
    }

    void reset_on_unlock_or_switch() {
        consecutive_rebuilds = 0;
        healthy_calls_since_rebuild = 0;
        degraded_passthrough = false;
        last_error.clear();
        rebuild_timestamps_ms.clear();
    }

    void note_healthy_correction() {
        ++healthy_calls_since_rebuild;
        if (healthy_calls_since_rebuild >= 1) {
            // Reset immediate consecutive backoff only; keep the 10-minute window history
            // so a single healthy frame cannot mask an intermittent thrash loop.
            consecutive_rebuilds = 0;
        }
    }

    // Returns true if another rebuild attempt should proceed (and outputs wait_ms);
    // returns false once retries are exhausted -> enters clean degraded_passthrough.
    bool on_fault(const std::string& msg, double now_ms_val, int* out_delay_ms = nullptr) {
        ++total_faults;
        last_error = msg;
        prune_window(now_ms_val);
        const bool window_exhausted =
            (max_rebuilds_per_window > 0) && (int(rebuild_timestamps_ms.size()) >= max_rebuilds_per_window);
        if (degraded_passthrough || consecutive_rebuilds >= max_consecutive_rebuilds || window_exhausted) {
            degraded_passthrough = true;
            if (out_delay_ms) *out_delay_ms = 0;
            return false;
        }
        ++consecutive_rebuilds;
        rebuild_timestamps_ms.push_back(now_ms_val);
        healthy_calls_since_rebuild = 0;
        if (out_delay_ms) *out_delay_ms = retry_delay_ms(consecutive_rebuilds);
        return true;
    }

    bool on_fault(const std::string& msg, int* out_delay_ms = nullptr) {
        return on_fault(msg, 0.0, out_delay_ms);
    }

    void on_rebuild_succeeded() {
        ++total_rebuilds;
        healthy_calls_since_rebuild = 0;
        degraded_passthrough = false;
    }

    void on_rebuild_failed(const std::string& msg) {
        last_error = msg;
        healthy_calls_since_rebuild = 0;
        if (consecutive_rebuilds >= max_consecutive_rebuilds) {
            degraded_passthrough = true;
        }
    }

    std::string status_message() const {
        if (degraded_passthrough) {
            return "NPU unavailable — showing clean game picture";
        }
        if (consecutive_rebuilds > 0) {
            return "Recovering Hexagon NPU (" + std::to_string(consecutive_rebuilds) + "/" +
                   std::to_string(max_consecutive_rebuilds) + ")...";
        }
        return {};
    }
};

}  // namespace hexen::resilience
