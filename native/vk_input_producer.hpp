#pragma once
// Platform-neutral input-producer interface for Vulkan Apex.
// Keeps zero Windows, DXGI, or Direct3D types so Android and Linux builds
// compile Vulkan Apex without any DX12 code.

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include "foveated_nr.hpp"

namespace hexen::vk_input {

// Thrown ONLY on true DX12 device removal / hang / reset (permanent session disable).
// Any other std::runtime_error from InputProducer triggers a temporary cooldown instead.
class DeviceRemovedError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

enum class Mode : int {
    Off = 0,  // Pure Vulkan compute proxy (default; always used on Android/Linux)
    Auto = 1, // Switch to external compute producer only while vk_contention Tier >= 1
    On = 2,   // Always use external compute producer when available
};

enum class ReadbackPath : int {
    CopyReadback = 0,     // GPU-local UAV buffer + CopyBufferRegion to cached READBACK buffer
    DirectCpuVisible = 1, // Shader writes directly to CPU-visible UMA CUSTOM/L0 UAV buffer
};

enum class FaultInject : int {
    None = 0,
    Init = 1,
    Timeout = 2,
    DeviceLost = 3,
};

inline const char* fault_inject_name(FaultInject f) {
    switch (f) {
        case FaultInject::Init:       return "init";
        case FaultInject::Timeout:    return "timeout";
        case FaultInject::DeviceLost: return "device_lost";
        default:                      return "none";
    }
}

inline const char* mode_name(Mode m) {
    switch (m) {
        case Mode::Auto: return "auto";
        case Mode::On:   return "on";
        default:         return "off";
    }
}

inline const char* readback_name(ReadbackPath p) {
    return (p == ReadbackPath::DirectCpuVisible) ? "direct" : "copy";
}

struct FrameDesc {
    int width = 0;
    int height = 0;
    int originX = 0;
    int originY = 0;
    int grid1W = 0;
    int grid1H = 0;
    int grid2W = 0;
    int grid2H = 0;
    bool hdr = true;
    float white = 1.0f;
    bool useAreaBox = true;
    bool foveateArea = false;
    foveated::GpuWarp fovea{};
    uint64_t captureFenceValue = 0;
    bool skipWaitIfSignaled = true;
};

struct ProducedSlot {
    int slot = -1;
    uint64_t ticket = 0;
    void* host_rgba16f = nullptr;
    size_t pitch_bytes = 0;
    double submit_wall_ms = 0.0;
    double gpu_exec_ms = 0.0;
    double service_ms = 0.0;
    bool service_used_gpu_stamp = false;
    bool service_valid_for_backoff = false;
    bool wait_skipped = false;
};

struct Stats {
    uint64_t submits = 0;
    uint64_t waits_skipped = 0;
    uint64_t waits_issued = 0;
    uint64_t timeouts = 0;
    uint64_t fallbacks = 0;
    uint64_t cooldown_skips = 0;
    uint64_t busy_skips = 0;
    uint64_t late_draw_fallbacks = 0;
    uint64_t service_samples = 0;
    uint64_t service_gpu_stamp_samples = 0;
    uint64_t service_fallback_samples = 0;
    uint64_t service_fallback_post_wait_samples = 0;
    uint64_t backoff_service_samples = 0;
    uint64_t auto_on_transitions = 0;
    uint64_t auto_off_transitions = 0;
    double last_gpu_ms = 0.0;
    double last_service_ms = 0.0;
    double last_backoff_service_ms = 0.0;
    double service_ms_p50 = 0.0;
    double service_ms_p95 = 0.0;
    double gpu_ms_p50 = 0.0;
    double gpu_ms_p95 = 0.0;
};

class InputProducer {
public:
    virtual ~InputProducer() = default;

    // Submit proxy generation for capture slot [0..2] from an opaque backend-owned native texture.
    // Returns false if the producer cannot consume this frame (caller falls back to Vulkan proxy).
    virtual bool submit(int slot, void* native_tex, const FrameDesc& desc,
                        uint64_t& out_ticket, bool& out_wait_skipped) = 0;

    // Non-blocking poll for completion of (slot, ticket).
    // after_present_wait: true when called after a FIFO present wait; fallback CPU first-look
    // samples taken after a present wait are counted separately and never feed backoff.
    virtual bool poll(int slot, uint64_t ticket, ProducedSlot& out,
                      bool after_present_wait = false) = 0;

    // Blocking wait up to timeout_ms for completion of (slot, ticket).
    virtual bool wait(int slot, uint64_t ticket, uint64_t timeout_ms, ProducedSlot& out,
                      bool count_timeout = true, bool after_present_wait = false) = 0;

    // Wait for all in-flight producer work to finish before releasing resources or destroying.
    virtual void drain() noexcept = 0;

    // Non-blocking job lifetime queries (Step 3: 1 unfinished job cap & safe lease retirement).
    virtual bool has_unfinished_job() const { return false; }
    virtual bool is_ticket_done(uint64_t /*ticket*/) const { return true; }
    // Test-only artificial GPU completion delay / forced fallback timer (0 / false in production).
    virtual void set_test_delay_ms(uint64_t /*delay_ms*/) {}
    virtual void set_force_fallback_timer(bool /*force*/) {}

    virtual ReadbackPath readback_path() const = 0;
    // O(1) counters + last service/GPU time without copying or sorting timing histories.
    // Use on the per-frame hot path (Dx12ServiceBackoff, policy checks).
    virtual Stats fast_stats() const { return stats(); }
    // Full snapshot including p50/p95 percentiles (call only on session dump or before reset).
    virtual Stats stats() const = 0;
    // Test-only helper to fill timing sample rings up to capacity for perf/percentile checks.
    virtual void seed_timing_samples_for_test(size_t /*count*/) {}
};

} // namespace hexen::vk_input
