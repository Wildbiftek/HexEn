// Host unit tests for platform-neutral calibrated CPU<->GPU clock math (native/vk_clock.hpp)
// and idle-GPU contention policy behavior at 24, 60, and 120 FPS.
#include "vk_clock.hpp"
#include "vk_contention_policy.hpp"

#include <cassert>
#include <cmath>
#include <cstdio>

static bool near(double a, double b, double eps = 1e-4) {
    return std::fabs(a - b) <= eps;
}

int main() {
    using namespace hexen::vk_clock;
    using namespace hexen::vk_contention;

    // 1. Basic calibrated submit timing on Adreno 48-bit GPU clock (52.0833 ns/tick) + 10 MHz QPC.
    {
        CalibratedClock clk;
        const uint64_t mask48 = (1ull << 48) - 1ull;
        const double gpuTickMs = 52.0833333333e-6; // 19.2 MHz
        const double hostTickMs = 1e-4;            // 10 MHz QPC (0.1 us/tick)
        clk.configure(gpuTickMs, mask48, hostTickMs, 500.0);
        assert(!clk.valid());
        assert(clk.needs_refresh(100.0));

        const uint64_t gpuRef = 1000000ull;
        const uint64_t hostRef = 50000000ull;
        assert(clk.update(gpuRef, hostRef, /*max_dev_ns=*/10, /*now_host_ms=*/100.0));
        assert(clk.valid());
        assert(!clk.needs_refresh(400.0));
        assert(clk.needs_refresh(600.0));

        // Submit 10 ms after ref; GPU starts 0.5 ms later, executes for 1.3 ms -> service = 1.8 ms
        const uint64_t submitTick = hostRef + uint64_t(std::llround(10.0 / hostTickMs));
        const uint64_t gpuBegin = (gpuRef + uint64_t(std::llround(10.5 / gpuTickMs))) & mask48;
        const uint64_t gpuEnd   = (gpuBegin + uint64_t(std::llround(1.3 / gpuTickMs))) & mask48;

        const auto t = clk.compute_submit_timing(submitTick, gpuBegin, gpuEnd);
        assert(t.valid);
        assert(near(t.queue_wait_ms, 0.5, 0.01));
        assert(near(t.gpu_exec_ms, 1.3, 0.01));
        assert(near(t.service_ms, 1.8, 0.01));
    }

    // 2. Exact 48-bit GPU counter wraparound handling across boundary.
    {
        CalibratedClock clk;
        const uint64_t mask48 = (1ull << 48) - 1ull;
        const double gpuTickMs = 52.0833333333e-6;
        const double hostTickMs = 1e-4;
        clk.configure(gpuTickMs, mask48, hostTickMs, 500.0);

        const uint64_t gpuRef = mask48 - 5000ull; // ~0.26 ms before wrap!
        const uint64_t hostRef = 123456789ull;
        assert(clk.update(gpuRef, hostRef, 50, 200.0));

        const uint64_t submitTick = hostRef + uint64_t(std::llround(5.0 / hostTickMs));
        const uint64_t gpuBegin = (gpuRef + uint64_t(std::llround(5.7 / gpuTickMs))) & mask48;
        const uint64_t gpuEnd   = (gpuBegin + uint64_t(std::llround(2.1 / gpuTickMs))) & mask48;
        assert(gpuBegin < 1000000ull); // wrapped past 0!

        const auto t = clk.compute_submit_timing(submitTick, gpuBegin, gpuEnd);
        assert(t.valid);
        assert(near(t.queue_wait_ms, 0.7, 0.01));
        assert(near(t.gpu_exec_ms, 2.1, 0.01));
        assert(near(t.service_ms, 2.8, 0.01));
    }

    // 3. Outlier / bad calibration rejection.
    {
        CalibratedClock clk;
        clk.configure(5e-5, ~0ull, 1e-4, 500.0);
        // Reject > 50 ms calibration deviation
        assert(!clk.update(1000, 1000, 60000000ull, 100.0));
        assert(!clk.valid());
        assert(clk.update(1000, 1000, 100ull, 100.0));
        // Reject huge clock jump (> 500 ms)
        const auto bad = clk.compute_submit_timing(1000, 1000 + uint64_t(600.0 / 5e-5), 1000 + uint64_t(602.0 / 5e-5));
        assert(!bad.valid);
    }

    // 4. Idle GPU at 24, 60, and 120 FPS must report flat ~1.8 ms service and stay Tier 0!
    {
        CalibratedClock clk;
        const uint64_t mask48 = (1ull << 48) - 1ull;
        const double gpuTickMs = 52.0833333333e-6;
        const double hostTickMs = 1e-4;
        clk.configure(gpuTickMs, mask48, hostTickMs, 500.0);
        const uint64_t gpuRef = 900000ull;
        const uint64_t hostRef = 9000000ull;
        assert(clk.update(gpuRef, hostRef, 10, 0.0));

        for (double fps : {24.0, 60.0, 120.0}) {
            Policy pol;
            pol.configure(Config{});
            const double ivMs = 1000.0 / fps;
            for (int f = 0; f < 120; ++f) {
                const double tSubMs = double(f) * ivMs;
                const uint64_t subTick = hostRef + uint64_t(std::llround(tSubMs / hostTickMs));
                const uint64_t gBeg = (gpuRef + uint64_t(std::llround((tSubMs + 0.5) / gpuTickMs))) & mask48;
                const uint64_t gEnd = (gBeg + uint64_t(std::llround(1.3 / gpuTickMs))) & mask48;
                const auto timing = clk.compute_submit_timing(subTick, gBeg, gEnd);
                assert(timing.valid);
                assert(near(timing.service_ms, 1.8, 0.02));
                pol.observe(timing.service_ms, timing.gpu_exec_ms, false, fps);
            }
            assert(pol.tier() == Tier::Light);
            assert(pol.stats().frames_tier1 == 0 && pol.stats().frames_tier2 == 0);
        }
    }

    std::printf("[vk_clock] ALL UNIT TESTS PASSED\n");
    return 0;
}
