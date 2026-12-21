#pragma once
#include "camera_alignment.hpp"
#include <array>
#include <cstdint>

namespace hexen::camera {
// Replay-only. Ticks are QPC converted to integer microseconds, never wall time.
// Each result is relative to the immutable, unwarped B. A previous virtual
// view cannot be a base. Rendering twice never consumes deltas or accumulates drift.
struct RealBase {
    uint64_t epoch;
    int64_t capture_us;
    bool unrestricted;
};
struct Calibration {
    uint64_t epoch;
    int64_t input_delay_us;
    float yaw_per_count, pitch_per_count;
    bool verified;
};
struct LatePose {
    float yaw = 0, pitch = 0;
    bool active = false;
};
class ResidualWindow {
    struct Sample {
        int64_t time, x, y;
    };
    std::array<Sample, 256> ring{};
    unsigned head = 0, count = 0;
    uint64_t epoch = 0;
    bool enabled = false;
    const Sample &back(unsigned n = 0) const { return ring[(head - 1 - n) % ring.size()]; }

  public:
    void stop() { *this = {}; }
    void start(uint64_t generation, int64_t time) {
        stop();
        epoch = generation;
        enabled = true;
        ring[0] = {time, 0, 0};
        head = count = 1;
    }
    void add(uint64_t generation, int64_t time, int x, int y) {
        if (!enabled)
            return;
        if (epoch != generation || time < back().time || std::abs(double(x)) > 4096 ||
            std::abs(double(y)) > 4096) {
            stop();
            return;
        }
        auto previous = back();
        ring[head++ % ring.size()] = {time, previous.x + x, previous.y + y};
        if (count < ring.size())
            ++count;
    }
    LatePose resolve(RealBase b, Calibration c, int64_t submit_us) const {
        if (!enabled || !c.verified || !b.unrestricted || b.epoch != epoch || c.epoch != epoch ||
            c.input_delay_us < 0 || c.input_delay_us > 80000 || submit_us < b.capture_us ||
            submit_us - b.capture_us > 60000 || back().time > submit_us)
            return {};
        const int64_t seen = b.capture_us - c.input_delay_us;
        for (unsigned i = 0; i < count; ++i) {
            auto s = back(i);
            if (s.time > seen)
                continue;
            float y = (back().x - s.x) * c.yaw_per_count, p = (back().y - s.y) * c.pitch_per_count;
            if (!(std::abs(y) + std::abs(p) <= .025f) || (y == 0 && p == 0))
                return {};
            return {y, p, true};
        }
        return {}; // Evicted the anchor. Do not integrate an incomplete interval.
    }
};
} // namespace hexen::camera
