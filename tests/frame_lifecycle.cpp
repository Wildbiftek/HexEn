// Unit tests for platform-neutral per-frame lifecycle telemetry (native/frame_lifecycle.hpp).
#include "frame_lifecycle.hpp"
#include <cassert>
#include <cmath>
#include <cstdio>

static bool near(double a, double b, double eps = 1e-6) {
    return std::fabs(a - b) <= eps;
}

int main() {
    using namespace hexen::lifecycle;

    // 1. Disabled log drops silently with zero stored samples.
    {
        Log log(16);
        assert(!log.enabled);
        Record r{};
        r.source_ready_ms = 100.0;
        r.present_return_ms = 115.0;
        log.push(r);
        assert(log.records().empty());
        assert(log.dropped() == 0);
    }

    // 2. Sync critical-path decomposition + GPU queue wait separation.
    {
        Log log(64);
        log.reset(true, 0.012);
        for (int i = 0; i < 20; ++i) {
            Record r{};
            r.source_seq = uint64_t(i + 1);
            r.correction_seq = uint64_t(i + 1);
            r.backend = Backend::Vulkan;
            r.mode = Mode::Sync;
            r.sync_overlapped = (i % 2 == 1);
            const double t0 = 1000.0 + double(i) * 33.33;
            const double spike = (i == 19) ? 40.0 : 0.0; // simulate 1 p95 Node-0 stall!
            r.source_ready_ms   = t0;
            r.capture_accept_ms = t0 + 1.0;
            r.proxy_submit_ms   = t0 + 1.2;
            r.proxy_done_ms     = t0 + 1.2 + 0.6 + spike; // 0.6 ms normal, 40.6 ms on spike
            r.pack_done_ms      = r.proxy_done_ms + 0.1;
            r.npu_start_ms      = r.pack_done_ms + 0.2;
            r.npu_done_ms       = r.npu_start_ms + 9.0;
            r.draw_submit_ms    = r.npu_done_ms + 0.4;
            r.present_return_ms = r.draw_submit_ms + 0.8;
            r.gpu_proxy_ms      = 0.25;
            r.gpu_draw_ms       = 1.10;
            r.gpu_draw_queue_wait_ms = 0.40;
            r.gpu_draw_service_ms    = 1.50;
            log.push(r);
        }
        // Add 2 fill records to verify separate real vs fill filtering.
        for (int j = 0; j < 2; ++j) {
            Record f{};
            f.source_seq = 100 + j;
            f.backend = Backend::Vulkan;
            f.mode = Mode::Async;
            f.is_fill = true;
            f.source_ready_ms = 2000.0 + j * 16.0;
            f.draw_submit_ms = f.source_ready_ms + 16.0;
            f.present_return_ms = f.draw_submit_ms + 0.5;
            f.gpu_draw_ms = 4.2;
            log.push(f);
        }

        const auto real = log.summarize(/*include_real=*/true, /*include_fills=*/false);
        assert(real.total_records == 22);
        assert(real.real_records == 20);
        assert(real.fill_records == 2);
        assert(real.overlapped_records == 10);
        assert(near(real.clock_uncertainty_ms, 0.012));

        assert(real.capture_wait.count == 20 && near(real.capture_wait.p50, 1.0));
        assert(real.proxy_wall.count == 20 && near(real.proxy_wall.p50, 0.6) && near(real.proxy_wall.max, 40.6));
        assert(real.proxy_queue_wait.count == 20 && near(real.proxy_queue_wait.p50, 0.35) && near(real.proxy_queue_wait.max, 40.35));
        assert(real.pack.count == 20 && near(real.pack.p50, 0.1));
        assert(real.npu_wait.count == 20 && near(real.npu_wait.p50, 0.2));
        assert(real.npu_exec.count == 20 && near(real.npu_exec.p50, 9.0));
        assert(real.post_npu_to_draw.count == 20 && near(real.post_npu_to_draw.p50, 0.4));
        assert(real.draw_queue_wait.count == 20 && near(real.draw_queue_wait.p50, 0.40));
        assert(real.draw_service.count == 20 && near(real.draw_service.p50, 1.50));
        assert(real.present_call.count == 20 && near(real.present_call.p50, 0.8));
        assert(real.total_age.count == 20 && near(real.total_age.p50, 12.3) && near(real.total_age.max, 52.3));

        const auto fills = log.summarize(/*include_real=*/false, /*include_fills=*/true);
        assert(fills.present_call.count == 2 && near(fills.present_call.p50, 0.5));
        assert(fills.draw_gpu.count == 2 && near(fills.draw_gpu.p50, 4.2));
        assert(fills.npu_exec.count == 0);
    }

    // 3. Capacity bound enforcement and negative/missing timestamp rejection.
    {
        Log log(4);
        log.reset(true);
        for (int i = 0; i < 7; ++i) {
            Record r{};
            r.source_ready_ms = 500.0;
            r.capture_accept_ms = 499.0; // invalid reversed timestamp -> ignored (< 0)
            r.present_return_ms = 510.0;
            log.push(r);
        }
        assert(log.records().size() == 4);
        assert(log.dropped() == 3);
        const auto s = log.summarize();
        assert(s.capture_wait.count == 0);
        assert(s.total_age.count == 4 && near(s.total_age.p50, 10.0));
    }

    std::printf("[frame_lifecycle] ALL UNIT TESTS PASSED\n");
    return 0;
}
