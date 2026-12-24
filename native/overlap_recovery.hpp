#pragma once

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <string>

namespace hexen::resilience {

enum class FailureCause : int {
    CaptureOrDisplay = 0,
    SlotStall = 1,
    DeviceRemoved = 2,
    NpuError = 3,
    Dx12Unsupported = 4,
};

inline const char* cause_key(FailureCause c) {
    switch (c) {
        case FailureCause::CaptureOrDisplay: return "capture_or_display";
        case FailureCause::SlotStall:        return "slot_stall";
        case FailureCause::DeviceRemoved:    return "device_removed";
        case FailureCause::NpuError:         return "npu_error";
        case FailureCause::Dx12Unsupported:  return "dx12_unsupported";
        default:                             return "capture_or_display";
    }
}

inline const char* cause_label(FailureCause c) {
    switch (c) {
        case FailureCause::CaptureOrDisplay: return "Capture or display change";
        case FailureCause::SlotStall:        return "DX12 presentation stall";
        case FailureCause::DeviceRemoved:    return "GPU device reset or removed";
        case FailureCause::NpuError:         return "Hexagon NPU execution fault";
        case FailureCause::Dx12Unsupported:  return "DX12 hybrid unsupported";
        default:                             return "Capture or display change";
    }
}

inline bool parse_cause_key(const std::string& raw, FailureCause& out) {
    std::string s;
    s.reserve(raw.size());
    for (char ch : raw) s.push_back(char(std::tolower(static_cast<unsigned char>(ch))));
    if (s == "capture" || s == "display" || s == "capture_or_display") {
        out = FailureCause::CaptureOrDisplay;
        return true;
    }
    if (s == "slot" || s == "stall" || s == "slot_stall") {
        out = FailureCause::SlotStall;
        return true;
    }
    if (s == "device" || s == "tdr" || s == "device_removed") {
        out = FailureCause::DeviceRemoved;
        return true;
    }
    if (s == "npu" || s == "npu_error") {
        out = FailureCause::NpuError;
        return true;
    }
    if (s == "dx12" || s == "unsupported" || s == "dx12_unsupported") {
        out = FailureCause::Dx12Unsupported;
        return true;
    }
    return false;
}

inline FailureCause classify_failure(const std::string& msg,
                                     bool is_npu_error = false,
                                     bool is_dx12_init_error = false,
                                     bool is_slot_stall = false,
                                     bool is_device_removed = false) {
    if (is_npu_error) return FailureCause::NpuError;
    std::string low;
    low.reserve(msg.size());
    for (char ch : msg) low.push_back(char(std::tolower(static_cast<unsigned char>(ch))));

    if (low.find("qnn=") != std::string::npos ||
        low.find("graphexecute") != std::string::npos ||
        low.find("npu_injected") != std::string::npos ||
        low.find("npu_error") != std::string::npos ||
        low.find("npu fault") != std::string::npos ||
        low.find("hexagon npu") != std::string::npos ||
        low.find("worker error") != std::string::npos) {
        return FailureCause::NpuError;
    }
    if (is_device_removed ||
        low.find("device_removed") != std::string::npos ||
        low.find("device removed") != std::string::npos ||
        low.find("device_reset") != std::string::npos ||
        low.find("device reset") != std::string::npos ||
        low.find("0x887a0005") != std::string::npos ||
        low.find("0x887a0007") != std::string::npos) {
        return FailureCause::DeviceRemoved;
    }
    if (is_slot_stall ||
        low.find("dx12 presentation stalled") != std::string::npos ||
        low.find("dx12 presentation lost its wait handle") != std::string::npos) {
        return FailureCause::SlotStall;
    }
    if (is_dx12_init_error ||
        low.find("wrong proxy queue") != std::string::npos ||
        low.find("createcommandqueue") != std::string::npos ||
        low.find("d3d12createdevice") != std::string::npos ||
        low.find("dx12 unsupported") != std::string::npos) {
        return FailureCause::Dx12Unsupported;
    }
    return FailureCause::CaptureOrDisplay;
}

inline bool parse_fault_spec(const std::string& raw, FailureCause& out_cause, int& out_count) {
    if (raw.empty()) return false;
    const auto sep = raw.find(':');
    const std::string head = (sep == std::string::npos) ? raw : raw.substr(0, sep);
    if (!parse_cause_key(head, out_cause)) return false;
    if (sep == std::string::npos) {
        out_count = 1;
        return true;
    }
    try {
        out_count = std::max(1, std::stoi(raw.substr(sep + 1)));
        return true;
    } catch (...) {
        return false;
    }
}

struct QuietMomentSignals {
    bool effect_paused = false;
    bool game_refocused = false;
    bool target_changed = false;

    bool any() const { return effect_paused || game_refocused || target_changed; }
};

struct OverlapRecoveryPolicy {
    static constexpr int kDefaultMaxRetries = 3;
    static constexpr double kDefaultBaseBackoffMs = 30000.0;
    static constexpr double kHealthyReplenishMs = 600000.0; // 10 healthy minutes earns 1 retry back
    static constexpr int kMaxOuterRecoveries = 15;
    static constexpr int kMaxOuterDelayMs = 5000;

    int max_retries = kDefaultMaxRetries;
    double base_backoff_ms = kDefaultBaseBackoffMs;

    int retries_used = 0;
    int total_faults = 0;
    int consecutive_outer_recoveries = 0;
    uint64_t unlock_resume_resets = 0;
    uint64_t retries_replenished = 0;

    bool overlap_suspended = false;
    bool session_dx12_disabled = false;
    bool permanent_dx12_unsupported = false;
    bool overlap_ever_succeeded = false;
    FailureCause last_cause = FailureCause::CaptureOrDisplay;
    bool has_last_cause = false;
    std::string last_error;

    double suspended_at_ms = 0.0;
    double next_retry_after_ms = 0.0;
    double healthy_since_ms = -1.0;
    uint64_t generation_at_suspend = 0;

    void reset_for_renderer_selection() {
        retries_used = 0;
        total_faults = 0;
        consecutive_outer_recoveries = 0;
        overlap_suspended = false;
        session_dx12_disabled = false;
        permanent_dx12_unsupported = false;
        has_last_cause = false;
        last_error.clear();
        suspended_at_ms = 0.0;
        next_retry_after_ms = 0.0;
        healthy_since_ms = -1.0;
        generation_at_suspend = 0;
    }

    int outer_recovery_delay_ms(int attempt_num_1based) const {
        if (attempt_num_1based <= 1) return 250;
        int delay = 250;
        const int shifts = std::min(attempt_num_1based - 1, 6);
        for (int i = 0; i < shifts; ++i) {
            delay = std::min(kMaxOuterDelayMs, delay * 2);
        }
        return delay;
    }

    bool can_use_dx12() const {
        return !session_dx12_disabled && !permanent_dx12_unsupported && !overlap_suspended;
    }

    // Returns true if this fault suspends/disables Overlap; NPU faults never blame DX12.
    bool record_fault(FailureCause cause, const std::string& msg, double now_ms_val, uint64_t target_gen) {
        has_last_cause = true;
        last_cause = cause;
        last_error = msg;
        if (cause == FailureCause::NpuError) {
            return false;
        }
        healthy_since_ms = -1.0;
        ++total_faults;
        if (cause == FailureCause::Dx12Unsupported) {
            permanent_dx12_unsupported = true;
            session_dx12_disabled = true;
            overlap_suspended = true;
            return true;
        }
        if (retries_used >= max_retries) {
            session_dx12_disabled = true;
            overlap_suspended = true;
            return true;
        }
        overlap_suspended = true;
        suspended_at_ms = now_ms_val;
        generation_at_suspend = target_gen;
        const double scale = double(1 << std::min(retries_used, 6));
        next_retry_after_ms = now_ms_val + base_backoff_ms * scale;
        return true;
    }

    bool can_retry_overlap(double now_ms_val, const QuietMomentSignals& quiet) const {
        if (!overlap_suspended || session_dx12_disabled || permanent_dx12_unsupported) {
            return false;
        }
        if (retries_used >= max_retries) {
            return false;
        }
        if (now_ms_val < next_retry_after_ms) {
            return false;
        }
        return quiet.any();
    }

    bool try_begin_retry(double now_ms_val, const QuietMomentSignals& quiet) {
        if (!can_retry_overlap(now_ms_val, quiet)) {
            return false;
        }
        ++retries_used;
        overlap_suspended = false;
        return true;
    }

    void note_outer_recovery_success() {
        consecutive_outer_recoveries = 0;
    }

    bool note_healthy_tick(double now_ms_val) {
        if (overlap_suspended || session_dx12_disabled || permanent_dx12_unsupported || retries_used <= 0) {
            healthy_since_ms = -1.0;
            return false;
        }
        if (healthy_since_ms < 0.0) {
            healthy_since_ms = now_ms_val;
            return false;
        }
        bool replenished = false;
        while (retries_used > 0 && (now_ms_val - healthy_since_ms) >= kHealthyReplenishMs) {
            --retries_used;
            ++retries_replenished;
            healthy_since_ms += kHealthyReplenishMs;
            replenished = true;
        }
        if (retries_used <= 0) healthy_since_ms = -1.0;
        return replenished;
    }

    bool on_unlock_or_resume(double now_ms_val) {
        ++unlock_resume_resets;
        consecutive_outer_recoveries = 0;
        healthy_since_ms = -1.0;
        if (permanent_dx12_unsupported) {
            return false;
        }
        if (session_dx12_disabled) {
            // Allow one fresh retry after unlock/resume when retries had been exhausted.
            retries_used = std::max(0, max_retries - 1);
            session_dx12_disabled = false;
        } else {
            retries_used = 0;
        }
        overlap_suspended = false;
        next_retry_after_ms = now_ms_val;
        return true;
    }

    std::string panel_reason_text() const {
        if (!has_last_cause) return {};
        if (permanent_dx12_unsupported) {
            return std::string(cause_label(last_cause)) + " (disabled for session)";
        }
        if (session_dx12_disabled) {
            return std::string(cause_label(last_cause)) + " — using DX11 after " +
                   std::to_string(retries_used) + " retries";
        }
        if (overlap_suspended) {
            return std::string(cause_label(last_cause)) + " — retrying DX12 Overlap at next quiet moment";
        }
        return std::string(cause_label(last_cause));
    }
};

}  // namespace hexen::resilience
