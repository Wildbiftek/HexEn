#pragma once
// Platform-neutral per-frame lifecycle telemetry (zero Windows / D3D types).
// Captures common monotonic millisecond timestamps + optional GPU execution times
// across DX12, Vulkan, and CPU renderers in both Async and Sync modes, with zero
// overhead when disabled.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace hexen::lifecycle {

enum class Backend : uint8_t {
    Cpu = 0,
    Dx12 = 1,
    Vulkan = 2,
};

inline const char* backend_name(Backend b) {
    switch (b) {
        case Backend::Dx12: return "dx12";
        case Backend::Vulkan: return "vulkan";
        default: return "cpu";
    }
}

enum class Mode : uint8_t {
    Async = 0,
    Sync = 1,
};

inline const char* mode_name(Mode m) {
    return m == Mode::Sync ? "sync" : "async";
}

struct Record {
    uint64_t source_seq = 0;       // Monotonic captured source-frame ordinal
    uint64_t correction_seq = 0;   // Monotonic NPU correction ordinal displayed on this present
    uint64_t present_seq = 0;      // Monotonic overlay presentation ordinal
    Backend backend = Backend::Cpu;
    Mode mode = Mode::Async;
    bool is_fill = false;          // True for optional Framewarp midpoint fill
    bool reused_correction = false;// True when Async/Sync reused an earlier correction
    bool sync_overlapped = false;  // True when Sync overlapped capture+proxy with previous NPU

    // Common monotonic wall-clock timestamps (ms, 0.0 = not applicable/unavailable).
    double source_ready_ms = 0.0;   // Capture source-frame timestamp (WGC/DXGI)
    double capture_accept_ms = 0.0; // Worker began processing frame
    double proxy_submit_ms = 0.0;   // GPU proxy prep submitted (or CPU downsample start)
    double proxy_done_ms = 0.0;     // GPU/CPU proxy available for feature prep
    double pack_done_ms = 0.0;      // CPU feature prep / ION lift ready for Hexagon
    double npu_start_ms = 0.0;      // Hexagon Execute begin
    double npu_done_ms = 0.0;       // Hexagon Execute complete + decode ready
    double draw_submit_ms = 0.0;    // Overlay draw command buffer submitted
    double present_return_ms = 0.0; // Swapchain Present / vkQueuePresentKHR returned

    // Calibrated GPU execution durations and draw queue timing (ms, < 0.0 = unavailable).
    double gpu_proxy_ms = -1.0;
    double gpu_draw_ms = -1.0;
    double gpu_draw_queue_wait_ms = -1.0;
    double gpu_draw_service_ms = -1.0;

    static double span_ms(double a, double b) {
        return (a > 0.0 && b >= a) ? (b - a) : -1.0;
    }

    // Derived stage spans (returns < 0.0 if either endpoint is unavailable).
    double capture_wait_ms() const { return span_ms(source_ready_ms, capture_accept_ms); }
    double proxy_wall_ms() const {
        const double start = (proxy_submit_ms > 0.0) ? proxy_submit_ms : capture_accept_ms;
        return span_ms(start, proxy_done_ms);
    }
    double proxy_queue_wait_ms() const {
        const double w = proxy_wall_ms();
        if (w < 0.0 || gpu_proxy_ms < 0.0) return -1.0;
        return std::max(0.0, w - gpu_proxy_ms);
    }
    double pack_ms() const { return span_ms(proxy_done_ms, pack_done_ms); }
    double npu_wait_ms() const { return span_ms(pack_done_ms, npu_start_ms); }
    double npu_exec_ms() const { return span_ms(npu_start_ms, npu_done_ms); }
    double post_npu_to_draw_ms() const { return span_ms(npu_done_ms, draw_submit_ms); }
    double present_call_ms() const { return span_ms(draw_submit_ms, present_return_ms); }
    double total_age_ms() const { return span_ms(source_ready_ms, present_return_ms); }
    double worker_wall_ms() const { return span_ms(capture_accept_ms, present_return_ms); }
};

struct StageStats {
    uint64_t count = 0;
    double p50 = 0.0;
    double p95 = 0.0;
    double p99 = 0.0;
    double max = 0.0;
    double mean = 0.0;

    static StageStats from_samples(std::vector<double> vals) {
        StageStats s{};
        vals.erase(std::remove_if(vals.begin(), vals.end(),
                                  [](double v) { return !(std::isfinite(v) && v >= 0.0); }),
                   vals.end());
        if (vals.empty()) return s;
        std::sort(vals.begin(), vals.end());
        s.count = uint64_t(vals.size());
        double sum = 0.0;
        for (double v : vals) sum += v;
        s.mean = sum / double(vals.size());
        auto pct = [&](double q) -> double {
            const size_t idx = std::min(vals.size() - 1,
                                        size_t(std::ceil(q * double(vals.size()))) - 1);
            return vals[idx];
        };
        s.p50 = pct(0.50);
        s.p95 = pct(0.95);
        s.p99 = pct(0.99);
        s.max = vals.back();
        return s;
    }
};

struct Summary {
    uint64_t total_records = 0;
    uint64_t real_records = 0;
    uint64_t fill_records = 0;
    uint64_t overlapped_records = 0;
    double clock_uncertainty_ms = 0.0;

    StageStats capture_wait;
    StageStats proxy_wall;
    StageStats proxy_gpu;
    StageStats proxy_queue_wait;
    StageStats pack;
    StageStats npu_wait;
    StageStats npu_exec;
    StageStats post_npu_to_draw;
    StageStats draw_gpu;
    StageStats draw_queue_wait;
    StageStats draw_service;
    StageStats present_call;
    StageStats worker_wall;
    StageStats total_age;
};

class Log {
public:
    static constexpr size_t kDefaultMaxSamples = 4096;

    bool enabled = false;
    double clock_uncertainty_ms = 0.0;

    explicit Log(size_t max_samples = kDefaultMaxSamples) : max_samples_(max_samples) {}

    void clear() {
        records_.clear();
        dropped_ = 0;
        next_present_seq_ = 0;
    }

    void reset(bool enable, double uncertainty_ms = 0.0) {
        clear();
        enabled = enable;
        clock_uncertainty_ms = uncertainty_ms;
        if (enabled && records_.capacity() < std::min<size_t>(max_samples_, 1024)) {
            records_.reserve(std::min<size_t>(max_samples_, 1024));
        }
    }

    // Zero-cost inline fast path when disabled.
    void push(Record r) {
        if (!enabled) return;
        if (r.present_seq == 0) r.present_seq = ++next_present_seq_;
        else next_present_seq_ = std::max(next_present_seq_, r.present_seq);
        if (records_.size() < max_samples_) {
            records_.push_back(r);
        } else {
            ++dropped_;
        }
    }

    uint64_t dropped() const { return dropped_; }
    const std::vector<Record>& records() const { return records_; }

    Summary summarize(bool include_real = true, bool include_fills = false) const {
        Summary out{};
        out.clock_uncertainty_ms = clock_uncertainty_ms;
        std::vector<double> cap_w, prx_w, prx_g, prx_q, pck, nw, ne, post, drw_g, drw_qw, drw_svc, prs, wrk, tot;
        for (const auto& r : records_) {
            ++out.total_records;
            if (r.is_fill) ++out.fill_records;
            else ++out.real_records;
            if (r.sync_overlapped) ++out.overlapped_records;
            if (r.is_fill && !include_fills) continue;
            if (!r.is_fill && !include_real) continue;
            auto add = [](std::vector<double>& v, double x) {
                if (std::isfinite(x) && x >= 0.0) v.push_back(x);
            };
            add(cap_w, r.capture_wait_ms());
            add(prx_w, r.proxy_wall_ms());
            add(prx_g, r.gpu_proxy_ms);
            add(prx_q, r.proxy_queue_wait_ms());
            add(pck, r.pack_ms());
            add(nw, r.npu_wait_ms());
            add(ne, r.npu_exec_ms());
            add(post, r.post_npu_to_draw_ms());
            add(drw_g, r.gpu_draw_ms);
            add(drw_qw, r.gpu_draw_queue_wait_ms);
            add(drw_svc, r.gpu_draw_service_ms);
            add(prs, r.present_call_ms());
            add(wrk, r.worker_wall_ms());
            add(tot, r.total_age_ms());
        }
        out.capture_wait = StageStats::from_samples(std::move(cap_w));
        out.proxy_wall = StageStats::from_samples(std::move(prx_w));
        out.proxy_gpu = StageStats::from_samples(std::move(prx_g));
        out.proxy_queue_wait = StageStats::from_samples(std::move(prx_q));
        out.pack = StageStats::from_samples(std::move(pck));
        out.npu_wait = StageStats::from_samples(std::move(nw));
        out.npu_exec = StageStats::from_samples(std::move(ne));
        out.post_npu_to_draw = StageStats::from_samples(std::move(post));
        out.draw_gpu = StageStats::from_samples(std::move(drw_g));
        out.draw_queue_wait = StageStats::from_samples(std::move(drw_qw));
        out.draw_service = StageStats::from_samples(std::move(drw_svc));
        out.present_call = StageStats::from_samples(std::move(prs));
        out.worker_wall = StageStats::from_samples(std::move(wrk));
        out.total_age = StageStats::from_samples(std::move(tot));
        return out;
    }

private:
    size_t max_samples_ = kDefaultMaxSamples;
    std::vector<Record> records_;
    uint64_t dropped_ = 0;
    uint64_t next_present_seq_ = 0;
};

} // namespace hexen::lifecycle
