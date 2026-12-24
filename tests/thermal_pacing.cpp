#include <cassert>
#include <vector>
#include "slipstream.hpp"
#include "thermal_pacing.hpp"

// Shared power-band constants must remain identical across Framewarp and ThermalPacingGovernor.
static_assert(slipstream::PowerGate::kOffWatts == overlay_extras::PowerBandLimits::kOffWatts);
static_assert(slipstream::PowerGate::kHardOffWatts == overlay_extras::PowerBandLimits::kHardOffWatts);
static_assert(slipstream::PowerGate::kOnWatts == overlay_extras::PowerBandLimits::kOnWatts);
static_assert(slipstream::PowerGate::kCoolSamplesNeeded == overlay_extras::PowerBandLimits::kCoolSamplesNeeded);
static_assert(slipstream::PowerGate::kMinOnMs == overlay_extras::PowerBandLimits::kMinOnMs);
static_assert(slipstream::PowerGate::kStaleMs == overlay_extras::PowerBandLimits::kStaleMs);

struct DummyPreset {
    bool is_2x = false;
    bool is_tile_ref = false;
    double gop = 0.0;
};

int main() {
    using namespace overlay_extras;
    ThermalPacingGovernor gov;
    gov.reset(0);

    // Cool at 32 W on AC -> stride 1
    auto d = gov.evaluate(1000.0, 32.0, 1, 14.0);
    assert(d.state == ThermalState::Cool && d.cap_frame_stride == 1 && d.cap_npu_hz == 0.0);

    // Enter Warm at >= 37 W -> stride 1 (avoids fractional beat against 30/60 FPS)
    d = gov.evaluate(4500.0, 40.0, 1, 15.0);
    assert(d.state == ThermalState::Warm && d.cap_frame_stride == 1 && d.cap_npu_hz == 60.0);

    // Enter Hot after 2 samples >= 48 W and dwell >= 3000 ms -> stride 2 (every 2nd game frame)
    d = gov.evaluate(6000.0, 49.0, 1, 15.0);
    assert(d.state == ThermalState::Warm); // streak=1 and dwell<3s
    d = gov.evaluate(8000.0, 49.0, 1, 15.0);
    assert(d.state == ThermalState::Hot && d.cap_frame_stride == 2 && d.cap_npu_hz == 45.0);

    // Hysteresis holds Hot at 44 W (> 43 W)
    d = gov.evaluate(11500.0, 44.0, 1, 15.0);
    assert(d.state == ThermalState::Hot && d.cap_frame_stride == 2);

    // Cool down below 43 W for 2 samples -> leaves Hot back to Warm (stride 1)
    gov.evaluate(13500.0, 41.0, 1, 15.0);
    d = gov.evaluate(15500.0, 41.0, 1, 15.0);
    assert(d.state == ThermalState::Warm && d.cap_frame_stride == 1);

    // Integer cadence gate: off by default, strict 1/2 parity when enabled,
    // idempotent across duplicate prepare->select checks on the same frame timestamp.
    ThermalCadenceGate gate;
    assert(gate.allow(false, 2, false, 100.0));
    assert(gate.allow(false, 2, false, 133.3));
    gate.reset();
    assert(gate.allow(true, 2, false, 200.0));   // frame 1 -> accept
    assert(gate.allow(true, 2, false, 200.0));   // same frame recheck -> keep accept
    assert(!gate.allow(true, 2, false, 233.3));  // frame 2 -> skip
    assert(!gate.allow(true, 2, false, 233.3));  // same frame recheck -> keep skip
    assert(gate.allow(true, 2, true, 233.3));    // abort resubmit always allowed
    assert(gate.allow(true, 2, false, 266.6));   // frame 3 -> accept

    // Shared PowerGate honors unified PowerBandLimits
    slipstream::PowerGate pg;
    assert(pg.evaluate(1, 45.5, 5000.0, 5100.0, false) == slipstream::PowerGate::Ceiling);
    assert(pg.evaluate(1, 43.0, 7000.0, 7100.0, false) == slipstream::PowerGate::Rearm);
    assert(pg.evaluate(1, 41.0, 9000.0, 9100.0, false) == slipstream::PowerGate::Rearm);
    assert(pg.evaluate(1, 41.0, 11000.0, 11100.0, false) == slipstream::PowerGate::Ready);

    // Step 4b: CPU Sync AutoPresetGovernor stays on 1x_384 when processing time is 12 ms
    // even if wall time including Present/admission wait is 33.3 ms.
    AutoPresetGovernor ag;
    std::vector<DummyPreset> ladder{{false, false, 15.0}, {false, false, 24.0}, {false, false, 38.0}};
    const double proc_ms = sync_processing_ms(1.0, 9.0, 0.5, 1.5); // 12.0 ms
    assert(proc_ms == 12.0);
    assert(ag.evaluate(ladder, 1, true, 9.0, proc_ms, 5000.0, true) == -1);
    // Passing wall time with wait (33.3 ms > 16.5 ms) would falsely downshift to index 0:
    assert(ag.evaluate(ladder, 1, true, 9.0, 33.3, 10000.0, true) == 0);
    return 0;
}
