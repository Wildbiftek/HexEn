#pragma once
// Platform-neutral calibrated CPU<->GPU timestamp bridge for Vulkan.
// Contains zero Windows, DXGI, or Direct3D types so Android, Linux, and Windows
// share the exact same draw queue-wait and completion math.

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace hexen::vk_clock {

// Abstract host monotonic clock domain for VK_KHR_calibrated_timestamps.
enum class HostDomain : uint8_t {
    QueryPerformanceCounter = 0, // Windows: VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR
    ClockMonotonic = 1,          // Linux / Android: VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR
    ClockMonotonicRaw = 2,       // Linux optional: VK_TIME_DOMAIN_CLOCK_MONOTONIC_RAW_KHR
};

inline constexpr HostDomain default_host_domain() {
#ifdef _WIN32
    return HostDomain::QueryPerformanceCounter;
#else
    return HostDomain::ClockMonotonic;
#endif
}

struct SubmitTiming {
    double queue_wait_ms = -1.0; // GPU execution begin minus CPU submit time
    double gpu_exec_ms = -1.0;   // GPU execution end minus GPU execution begin
    double service_ms = -1.0;    // GPU execution end minus CPU submit time (>= gpu_exec_ms)
    bool valid = false;
};

// Signed shortest modular difference (sample - ref) modulo (mask + 1).
// Correctly handles 32-bit, 48-bit (Adreno), and 64-bit GPU timestamp counters across wraparound.
inline int64_t signed_mod_delta(uint64_t sample, uint64_t ref, uint64_t mask) {
    if (mask == ~0ull) {
        return int64_t(sample - ref);
    }
    const uint64_t d = (sample - ref) & mask;
    const uint64_t half = (mask >> 1) + 1ull;
    if (d >= half) {
        return -int64_t((mask - d) + 1ull);
    }
    return int64_t(d);
}

class CalibratedClock {
public:
    void configure(double gpu_tick_ms, uint64_t gpu_ts_mask, double host_tick_ms,
                   double refresh_interval_ms = 500.0) {
        gpu_tick_ms_ = gpu_tick_ms;
        gpu_ts_mask_ = (gpu_ts_mask == 0ull) ? ~0ull : gpu_ts_mask;
        host_tick_ms_ = host_tick_ms;
        refresh_interval_ms_ = std::max(50.0, refresh_interval_ms);
        valid_ = false;
        refresh_count_ = 0;
        last_refresh_host_ms_ = 0.0;
        max_dev_ms_ = -1.0;
    }

    void invalidate() { valid_ = false; }

    bool valid() const { return valid_ && gpu_tick_ms_ > 0.0 && host_tick_ms_ > 0.0; }
    double max_dev_ms() const { return max_dev_ms_; }
    uint64_t refresh_count() const { return refresh_count_; }

    bool needs_refresh(double now_host_ms) const {
        if (!valid_) return true;
        if (!(std::isfinite(now_host_ms) && now_host_ms >= 0.0)) return true;
        return (now_host_ms - last_refresh_host_ms_) >= refresh_interval_ms_ ||
               now_host_ms < last_refresh_host_ms_;
    }

    // Store a freshly calibrated (gpu_ts, host_ts) pair from vkGetCalibratedTimestampsKHR.
    // Rejects nonsensical calibration pairs (e.g. > 50 ms uncertainty).
    bool update(uint64_t gpu_ts, uint64_t host_ts, uint64_t max_dev_ns, double now_host_ms) {
        if (!(gpu_tick_ms_ > 0.0 && host_tick_ms_ > 0.0)) return false;
        const double dev_ms = double(max_dev_ns) * 1e-6;
        if (!std::isfinite(dev_ms) || dev_ms < 0.0 || dev_ms > 50.0) {
            return false;
        }
        gpu_ref_ = gpu_ts & gpu_ts_mask_;
        host_ref_ = host_ts;
        max_dev_ms_ = dev_ms;
        last_refresh_host_ms_ = now_host_ms;
        valid_ = true;
        ++refresh_count_;
        return true;
    }

    // Compute true per-submit queue wait and submit-to-completion service latency from:
    //   - submit_host_tick: host counter sampled right before vkQueueSubmit2
    //   - gpu_begin_ts:     TOP_OF_PIPE timestamp at start of draw command buffer
    //   - gpu_end_ts:       ALL_COMMANDS timestamp at end of draw command buffer
    // Independent of when the query pool results are later harvested on slot reuse!
    SubmitTiming compute_submit_timing(uint64_t submit_host_tick,
                                       uint64_t gpu_begin_ts,
                                       uint64_t gpu_end_ts) const {
        SubmitTiming out{};
        if (!valid() || submit_host_tick == 0ull) return out;

        const double gpu_exec = double((gpu_end_ts - gpu_begin_ts) & gpu_ts_mask_) * gpu_tick_ms_;
        if (!std::isfinite(gpu_exec) || gpu_exec < 0.0 || gpu_exec >= 500.0) {
            return out;
        }

        const double begin_rel_ms =
            double(signed_mod_delta(gpu_begin_ts & gpu_ts_mask_, gpu_ref_, gpu_ts_mask_)) * gpu_tick_ms_;
        const double end_rel_ms =
            double(signed_mod_delta(gpu_end_ts & gpu_ts_mask_, gpu_ref_, gpu_ts_mask_)) * gpu_tick_ms_;
        const double submit_rel_ms =
            double(int64_t(submit_host_tick - host_ref_)) * host_tick_ms_;

        const double raw_wait = begin_rel_ms - submit_rel_ms;
        const double raw_service = end_rel_ms - submit_rel_ms;

        // Allow small negative tolerance for sub-ms calibration skew; reject large clock jumps/resets.
        const double neg_tol = std::max(2.0, max_dev_ms_ * 2.0 + 0.5);
        if (!std::isfinite(raw_wait) || !std::isfinite(raw_service) ||
            raw_wait < -neg_tol || raw_wait >= 500.0 ||
            raw_service < -neg_tol || raw_service >= 500.0) {
            return out;
        }

        const double qw = std::max(0.0, raw_wait);
        const double svc = std::max(gpu_exec, std::max(qw + gpu_exec, raw_service));
        if (svc >= 500.0) return out;

        out.queue_wait_ms = qw;
        out.gpu_exec_ms = gpu_exec;
        out.service_ms = svc;
        out.valid = true;
        return out;
    }

private:
    double gpu_tick_ms_ = 0.0;
    uint64_t gpu_ts_mask_ = ~0ull;
    double host_tick_ms_ = 0.0;
    double refresh_interval_ms_ = 500.0;
    uint64_t gpu_ref_ = 0;
    uint64_t host_ref_ = 0;
    double max_dev_ms_ = -1.0;
    double last_refresh_host_ms_ = 0.0;
    uint64_t refresh_count_ = 0;
    bool valid_ = false;
};

} // namespace hexen::vk_clock
