#pragma once

#include "overlap_recovery.hpp"
#include "presentation_policy.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace hexen::resilience {

enum class VkFaultKind : int {
    None = 0,
    FenceTimeout = 1,
    DeviceLost = 2,
    PresentFailed = 3,
    CaptureOrDisplay = 4,
    NpuError = 5,
    VkUnsupported = 6,
};

inline const char* vk_fault_key(VkFaultKind k) {
    switch (k) {
        case VkFaultKind::FenceTimeout:     return "timeout";
        case VkFaultKind::DeviceLost:       return "device_lost";
        case VkFaultKind::PresentFailed:    return "present_fail";
        case VkFaultKind::CaptureOrDisplay: return "capture_or_display";
        case VkFaultKind::NpuError:         return "npu_error";
        case VkFaultKind::VkUnsupported:    return "vk_unsupported";
        default:                            return "none";
    }
}

inline const char* vk_fault_label(VkFaultKind k) {
    switch (k) {
        case VkFaultKind::FenceTimeout:     return "Vulkan fence stall (>2s)";
        case VkFaultKind::DeviceLost:       return "Vulkan GPU device lost";
        case VkFaultKind::PresentFailed:    return "Vulkan acquire/present rebuild limit";
        case VkFaultKind::CaptureOrDisplay: return "Capture or display change";
        case VkFaultKind::NpuError:         return "Hexagon NPU execution fault";
        case VkFaultKind::VkUnsupported:    return "Vulkan 1.4 Apex unsupported";
        default:                            return "Vulkan fault";
    }
}

inline VkFaultKind classify_vk_failure(const std::string& msg,
                                       bool is_npu_error = false,
                                       bool is_vk_init_error = false,
                                       bool is_fence_timeout = false,
                                       bool is_device_lost = false,
                                       bool is_present_failed = false) {
    if (is_npu_error) return VkFaultKind::NpuError;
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
        return VkFaultKind::NpuError;
    }
    if (is_device_lost ||
        low.find("vk_error_device_lost") != std::string::npos ||
        low.find("device lost") != std::string::npos ||
        low.find("device_lost") != std::string::npos ||
        low.find("vk_injected_device_lost") != std::string::npos ||
        low.find("(-4)") != std::string::npos) {
        return VkFaultKind::DeviceLost;
    }
    if (is_fence_timeout ||
        low.find("fence wait stalled") != std::string::npos ||
        low.find("vk_timeout") != std::string::npos ||
        low.find("vk_injected_timeout") != std::string::npos) {
        return VkFaultKind::FenceTimeout;
    }
    if (is_present_failed ||
        low.find("present rebuild limit") != std::string::npos ||
        low.find("vk_injected_present_fail") != std::string::npos ||
        low.find("vk_error_out_of_date") != std::string::npos ||
        low.find("vk_error_surface_lost") != std::string::npos) {
        return VkFaultKind::PresentFailed;
    }
    if (is_vk_init_error ||
        low.find("vulkan-1.dll") != std::string::npos ||
        low.find("no vulkan 1.4") != std::string::npos ||
        low.find("vkcreateinstance") != std::string::npos ||
        low.find("vkcreatedevice") != std::string::npos ||
        low.find("vk unsupported") != std::string::npos) {
        return VkFaultKind::VkUnsupported;
    }
    return VkFaultKind::CaptureOrDisplay;
}

struct VkFaultInjectionSpec {
    VkFaultKind kind = VkFaultKind::None;
    int remaining = 0;
    int after_frames = 0;  // optional warm-up frames before first trigger
    int frames_seen = 0;

    bool active() const { return kind != VkFaultKind::None && remaining > 0; }

    bool consume(VkFaultKind site) {
        if (kind != site || remaining <= 0) return false;
        if (frames_seen < after_frames) {
            ++frames_seen;
            return false;
        }
        --remaining;
        return true;
    }
};

inline bool parse_vk_fault_spec(const std::string& raw, VkFaultInjectionSpec& out) {
    if (raw.empty()) return false;
    std::string head = raw;
    std::string tail;
    const size_t colon = raw.find(':');
    if (colon != std::string::npos) {
        head = raw.substr(0, colon);
        tail = raw.substr(colon + 1);
    }
    std::string low;
    low.reserve(head.size());
    for (char ch : head) low.push_back(char(std::tolower(static_cast<unsigned char>(ch))));

    VkFaultKind k = VkFaultKind::None;
    if (low == "timeout" || low == "fence_timeout" || low == "fence-timeout" || low == "stall") {
        k = VkFaultKind::FenceTimeout;
    } else if (low == "device_lost" || low == "device-lost" || low == "devicelost" || low == "device") {
        k = VkFaultKind::DeviceLost;
    } else if (low == "present_fail" || low == "present-fail" || low == "failed_present" ||
               low == "failed-present" || low == "present") {
        k = VkFaultKind::PresentFailed;
    } else {
        return false;
    }

    int count = 1;
    int after = 0;
    if (!tail.empty()) {
        const size_t colon2 = tail.find(':');
        const std::string c_str = (colon2 == std::string::npos) ? tail : tail.substr(0, colon2);
        try {
            count = std::max(1, std::stoi(c_str));
            if (colon2 != std::string::npos) {
                after = std::max(0, std::stoi(tail.substr(colon2 + 1)));
            }
        } catch (...) {
            return false;
        }
    }
    out = VkFaultInjectionSpec{k, count, after, 0};
    return true;
}

// Short-step Vulkan fence wait policy:
// Treats a brief timeout as a transient stall (hiding the overlay after ~250 ms
// so the user never sees a frozen image) and escalates to a real fault only
// after ~2 s total wait or immediately on a real device error.
struct VkFenceStallConfig {
    uint64_t step_timeout_ns = 100000000ull;  // 100 ms short wait step
    double hide_after_ms = 250.0;             // hide overlay once stalled >= 250 ms
    double fault_after_ms = 2000.0;           // escalate to real fault after >= 2 s
};

enum class VkFenceWaitOutcome : int {
    Success = 0,
    StalledTimeout = 1,
    DeviceError = 2,
    Aborted = 3,
};

// wait_step(step_ns) returns: 0 = signaled (VK_SUCCESS), 1 = timeout (VK_TIMEOUT), <0 = device error.
template <class WaitStepFn, class NowMsFn, class HideFn, class StopFn>
inline VkFenceWaitOutcome wait_fence_with_stall_policy(WaitStepFn&& wait_step,
                                                       NowMsFn&& now_ms,
                                                       HideFn&& set_hidden,
                                                       StopFn&& is_stopped,
                                                       const VkFenceStallConfig& cfg = {},
                                                       double* out_stalled_ms = nullptr) {
    const double t0 = now_ms();
    bool hidden = false;
    for (;;) {
        if (is_stopped()) {
            if (out_stalled_ms) *out_stalled_ms = std::max(0.0, now_ms() - t0);
            return VkFenceWaitOutcome::Aborted;
        }
        const int rc = wait_step(cfg.step_timeout_ns);
        const double elapsed = std::max(0.0, now_ms() - t0);
        if (rc == 0) {
            if (hidden) set_hidden(false);
            if (out_stalled_ms) *out_stalled_ms = elapsed;
            return VkFenceWaitOutcome::Success;
        }
        if (rc < 0) {
            if (!hidden) set_hidden(true);
            if (out_stalled_ms) *out_stalled_ms = elapsed;
            return VkFenceWaitOutcome::DeviceError;
        }
        // Timeout step: treat as stall, hide overlay once past hide_after_ms,
        // and call it a real fault only after fault_after_ms.
        if (!hidden && elapsed >= cfg.hide_after_ms) {
            hidden = true;
            set_hidden(true);
        }
        if (elapsed >= cfg.fault_after_ms) {
            if (!hidden) set_hidden(true);
            if (out_stalled_ms) *out_stalled_ms = elapsed;
            return VkFenceWaitOutcome::StalledTimeout;
        }
    }
}

// Bounded acquire/present rebuild limiter: allows at most 3 rebuilds inside a
// rolling 60 s window with growing delays (150 -> 400 -> 1000 ms), then escalates
// to a real Vulkan fault so acquire/present failures can never spin indefinitely.
struct VkPresentRebuildTracker {
    static constexpr int kMaxRebuildsInWindow = 3;
    static constexpr double kWindowMs = 60000.0;

    std::vector<double> timestamps_ms;
    uint64_t total_rebuilds = 0;

    static int delay_for_attempt(int attempt_1based) {
        switch (attempt_1based) {
            case 1:  return 150;
            case 2:  return 400;
            default: return 1000;
        }
    }

    void reset() { timestamps_ms.clear(); }

    void prune(double now_ms_val) {
        timestamps_ms.erase(
            std::remove_if(timestamps_ms.begin(), timestamps_ms.end(),
                           [&](double ts) { return (now_ms_val - ts) > kWindowMs; }),
            timestamps_ms.end());
    }

    int recent_count(double now_ms_val) {
        prune(now_ms_val);
        return int(timestamps_ms.size());
    }

    // Returns true if another bounded rebuild is permitted (with *out_delay_ms set),
    // or false if 3 rebuilds already occurred within the last 60 s (-> escalate to fault).
    bool try_record_rebuild(double now_ms_val, int* out_delay_ms = nullptr) {
        prune(now_ms_val);
        if (int(timestamps_ms.size()) >= kMaxRebuildsInWindow) {
            if (out_delay_ms) *out_delay_ms = 0;
            return false;
        }
        timestamps_ms.push_back(now_ms_val);
        ++total_rebuilds;
        if (out_delay_ms) *out_delay_ms = delay_for_attempt(int(timestamps_ms.size()));
        return true;
    }
};

// Independent Vulkan recovery policy (separate counters from OverlapRecoveryPolicy
// so a Vulkan fault never consumes DX12 Overlap retries).
struct VkRecoveryPolicy {
    static constexpr int kDefaultMaxRetries = 3;
    static constexpr double kDefaultBaseBackoffMs = 30000.0;
    static constexpr double kHealthyReplenishMs = 600000.0;  // 10 healthy minutes gives 1 retry back

    int max_retries = kDefaultMaxRetries;
    double base_backoff_ms = kDefaultBaseBackoffMs;

    int retries_used = 0;
    int total_faults = 0;
    uint64_t unlock_resume_resets = 0;
    uint64_t retries_replenished = 0;
    uint64_t fence_stalls_recovered = 0;

    bool vk_suspended = false;
    bool session_vk_disabled = false;
    bool permanent_vk_unsupported = false;
    bool vk_ever_succeeded = false;
    VkFaultKind last_kind = VkFaultKind::None;
    std::string last_error;

    double suspended_at_ms = 0.0;
    double next_retry_after_ms = 0.0;
    double healthy_since_ms = -1.0;
    uint64_t generation_at_suspend = 0;

    VkPresentRebuildTracker present_rebuilds;

    void reset_for_renderer_selection() {
        retries_used = 0;
        total_faults = 0;
        vk_suspended = false;
        session_vk_disabled = false;
        permanent_vk_unsupported = false;
        last_kind = VkFaultKind::None;
        last_error.clear();
        suspended_at_ms = 0.0;
        next_retry_after_ms = 0.0;
        healthy_since_ms = -1.0;
        generation_at_suspend = 0;
        present_rebuilds.reset();
    }

    bool can_use_vk() const {
        return !session_vk_disabled && !permanent_vk_unsupported && !vk_suspended;
    }

    // Returns true if this fault suspends/disables Vulkan; NPU faults never blame Vulkan.
    bool record_fault(VkFaultKind kind, const std::string& msg, double now_ms_val, uint64_t target_gen) {
        if (kind == VkFaultKind::None) return false;
        last_kind = kind;
        last_error = msg;
        if (kind == VkFaultKind::NpuError) {
            return false;
        }
        healthy_since_ms = -1.0;
        ++total_faults;
        if (kind == VkFaultKind::VkUnsupported) {
            permanent_vk_unsupported = true;
            session_vk_disabled = true;
            vk_suspended = true;
            return true;
        }
        if (retries_used >= max_retries) {
            session_vk_disabled = true;
            vk_suspended = true;
            return true;
        }
        vk_suspended = true;
        suspended_at_ms = now_ms_val;
        generation_at_suspend = target_gen;
        const double scale = double(1 << std::min(retries_used, 6));
        next_retry_after_ms = now_ms_val + base_backoff_ms * scale;
        return true;
    }

    bool can_retry_vk(double now_ms_val, const QuietMomentSignals& quiet) const {
        if (!vk_suspended || session_vk_disabled || permanent_vk_unsupported) {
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
        if (!can_retry_vk(now_ms_val, quiet)) {
            return false;
        }
        ++retries_used;
        vk_suspended = false;
        present_rebuilds.reset();
        return true;
    }

    bool note_healthy_tick(double now_ms_val) {
        if (vk_suspended || session_vk_disabled || permanent_vk_unsupported || retries_used <= 0) {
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
        if (retries_used == 0) {
            healthy_since_ms = -1.0;
        }
        return replenished;
    }

    // Unlock / sleep-resume clears session lockout (unless unsupported) and grants 1 retry.
    bool on_unlock_or_resume(double /*now_ms_val*/) {
        ++unlock_resume_resets;
        present_rebuilds.reset();
        if (permanent_vk_unsupported) return false;
        session_vk_disabled = false;
        vk_suspended = false;
        next_retry_after_ms = 0.0;
        healthy_since_ms = -1.0;
        if (retries_used >= max_retries) {
            retries_used = std::max(0, max_retries - 1);
        }
        return true;
    }

    std::string panel_reason_text(bool fallback_is_dx12) const {
        if (last_kind == VkFaultKind::None) return {};
        const char* label = vk_fault_label(last_kind);
        const char* target = fallback_is_dx12 ? "DX12 Overlap" : "DX11";
        if (permanent_vk_unsupported) {
            return std::string(label) + " — using " + target;
        }
        if (session_vk_disabled) {
            return std::string(label) + " — settled on " + target + " (" +
                   std::to_string(retries_used) + "/" + std::to_string(max_retries) + " retries)";
        }
        if (vk_suspended) {
            return std::string(label) + " — using " + target + " (retry " +
                   std::to_string(retries_used + 1) + "/" + std::to_string(max_retries) + " pending)";
        }
        return std::string(label);
    }
};

// Cascade helper: when the user selected Vulkan and Vulkan is currently failed/suspended,
// resolve the effective output policy to Auto so qualifying windows fall back to DX12 Overlap
// and non-qualifying windows (or DX12-failed sessions) fall back cleanly to DX11.
inline hexen::Output effective_output_with_vk_fallback(hexen::Output requested, bool vk_failed) {
    if (requested == hexen::Output::Vulkan && vk_failed) {
        return hexen::Output::Auto;
    }
    return requested;
}

// Thread-safe coordinator encapsulating Vulkan recovery policy, fault-injection
// hooks, quiet-moment retries, and bounded present rebuilds out of run_worker.
struct VkRecoveryCoordinator {
    std::atomic<bool> enabled{true};
    double retry_base_ms = VkRecoveryPolicy::kDefaultBaseBackoffMs;
    std::atomic<bool> refocus_seen{false};
    std::atomic<bool> unlock_resume_req{false};
    std::atomic<bool> stalled_hidden{false};
    mutable std::mutex mu;
    VkRecoveryPolicy policy;
    VkFaultInjectionSpec inject_spec{};

    struct RetryDecision {
        bool retry = false;
        int retry_idx = 0;
        int retry_max = VkRecoveryPolicy::kDefaultMaxRetries;
    };

    struct FaultDecision {
        VkFaultKind kind = VkFaultKind::None;
        bool blame_vk = false;
        bool suspend_vk = false;
        bool use_dx12_fallback = false;
        std::string toast_msg;
    };

    void apply_base_backoff() {
        std::lock_guard<std::mutex> lk(mu);
        policy.base_backoff_ms = retry_base_ms;
    }

    bool is_vk_init_phase() const {
        std::lock_guard<std::mutex> lk(mu);
        return !policy.vk_ever_succeeded;
    }

    void note_stall_recovered() {
        if (stalled_hidden.exchange(false, std::memory_order_acq_rel)) {
            std::lock_guard<std::mutex> lk(mu);
            ++policy.fence_stalls_recovered;
        }
    }

    bool consume_injected_fault(int site) {
        std::lock_guard<std::mutex> lk(mu);
        if (!inject_spec.active()) return false;
        const auto want = (site == 1) ? VkFaultKind::FenceTimeout
                        : (site == 2) ? VkFaultKind::DeviceLost
                        : (site == 3) ? VkFaultKind::PresentFailed
                                      : VkFaultKind::None;
        return inject_spec.consume(want);
    }

    bool on_unlock_or_resume(double now_ms_val) {
        if (!enabled.load(std::memory_order_relaxed)) return false;
        bool retry = false;
        {
            std::lock_guard<std::mutex> lk(mu);
            retry = policy.on_unlock_or_resume(now_ms_val);
        }
        unlock_resume_req.store(true, std::memory_order_release);
        return retry;
    }

    RetryDecision try_quiet_retry(double now_ms_val, bool effect_paused, bool other_refocus, uint64_t target_gen) {
        RetryDecision out{};
        if (!enabled.load(std::memory_order_relaxed)) return out;
        std::lock_guard<std::mutex> lk(mu);
        if (policy.vk_suspended && !policy.session_vk_disabled && !policy.permanent_vk_unsupported) {
            QuietMomentSignals quiet{
                effect_paused,
                refocus_seen.load(std::memory_order_relaxed) || other_refocus,
                target_gen != policy.generation_at_suspend,
            };
            out.retry = policy.try_begin_retry(now_ms_val, quiet);
            out.retry_idx = policy.retries_used;
            out.retry_max = policy.max_retries;
        }
        if (out.retry) refocus_seen.store(false, std::memory_order_release);
        return out;
    }

    bool try_record_present_rebuild(double now_ms_val, int* out_delay_ms) {
        if (!enabled.load(std::memory_order_relaxed)) {
            if (out_delay_ms) *out_delay_ms = 0;
            return true;
        }
        std::lock_guard<std::mutex> lk(mu);
        return policy.present_rebuilds.try_record_rebuild(now_ms_val, out_delay_ms);
    }

    void note_healthy_present(double now_ms_val, bool present_ok) {
        if (!enabled.load(std::memory_order_relaxed)) return;
        std::lock_guard<std::mutex> lk(mu);
        policy.vk_ever_succeeded = true;
        if (present_ok) policy.note_healthy_tick(now_ms_val);
    }

    FaultDecision handle_runtime_fault(const std::string& msg, bool is_npu_ex, bool is_vk_init,
                                       bool can_dx12_fallback, double now_ms_val, uint64_t gen_now) {
        FaultDecision out{};
        stalled_hidden.store(false, std::memory_order_relaxed);
        out.kind = classify_vk_failure(msg, is_npu_ex, is_vk_init, false, false, false);
        if (out.kind == VkFaultKind::NpuError) {
            out.blame_vk = false;
            out.toast_msg = vk_fault_label(out.kind);
            return out;
        }
        out.blame_vk = true;
        out.use_dx12_fallback = can_dx12_fallback;
        refocus_seen.store(false, std::memory_order_release);
        if (enabled.load(std::memory_order_relaxed)) {
            std::lock_guard<std::mutex> lk(mu);
            if (policy.record_fault(out.kind, msg, now_ms_val, gen_now)) {
                out.suspend_vk = true;
                out.toast_msg = policy.panel_reason_text(can_dx12_fallback);
            }
        } else {
            out.suspend_vk = true;
            out.toast_msg = can_dx12_fallback
                ? "Vulkan unavailable — falling back to DX12 Overlap"
                : "Vulkan unavailable — falling back to DX11";
        }
        return out;
    }

    void reset_for_selection() {
        std::lock_guard<std::mutex> lk(mu);
        policy.reset_for_renderer_selection();
    }

    std::string panel_reason(bool fallback_is_dx12) const {
        std::lock_guard<std::mutex> lk(mu);
        return policy.panel_reason_text(fallback_is_dx12);
    }
};

}  // namespace hexen::resilience
