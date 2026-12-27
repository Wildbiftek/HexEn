#include <cassert>
#include <cmath>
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
    // Default relative_rate_caps=true: 15.0 ms -> 85% of 66.67 Hz = 56.67 Hz (<= 60 Hz cap).
    d = gov.evaluate(4500.0, 40.0, 1, 15.0);
    assert(d.state == ThermalState::Warm && d.cap_frame_stride == 1 &&
           std::abs(d.cap_npu_hz - (1000.0 / 15.0) * 0.85) < 1e-6);

    // Enter Hot after 2 samples >= 48 W and dwell >= 3000 ms -> stride 2 (every 2nd game frame)
    // Default relative_rate_caps=true: 15.0 ms -> 65% of 66.67 Hz = 43.33 Hz (<= 45 Hz cap).
    d = gov.evaluate(6000.0, 49.0, 1, 15.0);
    assert(d.state == ThermalState::Warm); // streak=1 and dwell<3s
    d = gov.evaluate(8000.0, 49.0, 1, 15.0);
    assert(d.state == ThermalState::Hot && d.cap_frame_stride == 2 &&
           std::abs(d.cap_npu_hz - (1000.0 / 15.0) * 0.65) < 1e-6);

    // Hysteresis holds Hot at 44 W (> 43 W)
    d = gov.evaluate(11500.0, 44.0, 1, 15.0);
    assert(d.state == ThermalState::Hot && d.cap_frame_stride == 2);

    // Cool down below 43 W for 2 samples -> leaves Hot back to Warm (stride 1)
    gov.evaluate(13500.0, 41.0, 1, 15.0);
    d = gov.evaluate(15500.0, 41.0, 1, 15.0);
    assert(d.state == ThermalState::Warm && d.cap_frame_stride == 1);

    // Snapdragon X (Hexagon V73) power bands: Warm >= 24 W, Hot >= 32 W on AC (15-32 W TDP envelope).
    ThermalPacingGovernor gov_v73;
    gov_v73.set_htp_arch(73u);
    gov_v73.reset(0);
    d = gov_v73.evaluate(1000.0, 19.0, 1, 22.0);
    assert(d.state == ThermalState::Cool && d.want_duty_cycle);
    d = gov_v73.evaluate(4500.0, 26.0, 1, 22.0);
    assert(d.state == ThermalState::Warm && d.recommended_poll_us == 250);
    gov_v73.evaluate(6000.0, 33.0, 1, 23.0);
    d = gov_v73.evaluate(8000.0, 33.0, 1, 23.0);
    assert(d.state == ThermalState::Hot && d.cap_frame_stride == 2);
    gov_v73.evaluate(11500.0, 26.0, 1, 22.0);
    d = gov_v73.evaluate(13500.0, 26.0, 1, 22.0);
    assert(d.state == ThermalState::Warm);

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

    // Step 4a AutoPresetGovernor: Hot in Sync steps down even when proc time <= 16.5 ms,
    // refuses to step up when proc time is very low, and detects lighter presets.
    assert(!AutoPresetGovernor::has_lighter_preset(ladder, 0));
    assert(AutoPresetGovernor::has_lighter_preset(ladder, 1));
    assert(AutoPresetGovernor::has_lighter_preset(ladder, 2));
    ag.reset();
    assert(ag.evaluate(ladder, 1, true, 8.0, 12.0, 2000.0, false, true) == 0); // Hot steps down
    ag.reset();
    assert(ag.evaluate(ladder, 0, true, 4.0, 8.0, 2000.0, true, true) == -1);  // Hot blocks step-up at lightest

    // Step 4a SyncThermalPacer: Cool/Warm are inert; Hot prefers interrupt poll, Auto step-down,
    // or integer 1/2 WGC stride on >= ~49 FPS sources (<= 20.5 ms 12-sample mean, release >= 24.0 ms).
    SyncThermalPacer pacer;
    assert(!pacer.evaluate_capture(true, ThermalState::Cool, false, false).stride_active);
    assert(!pacer.evaluate_capture(true, ThermalState::Warm, false, false).stride_active);

    // Feed 60 FPS source timestamps (16.67 ms): 13 timestamps -> 12 intervals (meets kMinIntervalSamples=12)
    for (int i = 0; i < 13; ++i) pacer.observe_source_stamps({1000.0 + i * 16.6667}, 1000.0 + i * 16.6667);
    // Hot with Auto step-down available -> override_poll_us = 0, no frame stride
    auto sd = pacer.evaluate_capture(true, ThermalState::Hot, true, false, 0);
    assert(sd.override_poll_us == 0 && !sd.stride_active && !sd.skip_frame && sd.min_cadence_m == 1);

    // Hot at 60 FPS without Auto step-down -> engages stride_active, first frame Take, then Skip/Take/Skip
    sd = pacer.evaluate_capture(true, ThermalState::Hot, false, false, 0);
    assert(sd.override_poll_us == 0 && sd.stride_active && !sd.skip_frame); // Take #1 on transition
    sd = pacer.evaluate_capture(true, ThermalState::Hot, false, false, 0);
    assert(sd.override_poll_us == 0 && sd.stride_active && sd.skip_frame);  // Skip
    sd = pacer.evaluate_capture(true, ThermalState::Hot, false, false, 0);
    assert(sd.override_poll_us == 0 && sd.stride_active && !sd.skip_frame); // Take
    // Dropped WGC frame on Skip turns immediately into Take
    sd = pacer.evaluate_capture(true, ThermalState::Hot, false, false, 1);
    assert(sd.stride_active && !sd.skip_frame);
    // With --sync-cadence active -> defers to CadenceLock via min_cadence_m=2
    sd = pacer.evaluate_capture(true, ThermalState::Hot, false, true, 0);
    assert(sd.override_poll_us == 0 && sd.stride_active && !sd.skip_frame && sd.min_cadence_m == 2);

    // Hysteresis holds at 22.5 ms (< 24.0 ms) and releases once >= 24.0 ms (25.0 ms)
    SyncThermalPacer pacer_hyst;
    for (int i = 0; i < 13; ++i) pacer_hyst.observe_source_stamps({1000.0 + i * 16.6667}, 1000.0 + i * 16.6667);
    assert(pacer_hyst.evaluate_capture(true, ThermalState::Hot, false, false).stride_active);
    double ts_h = 1000.0 + 12.0 * 16.6667;
    for (int i = 0; i < 16; ++i) {
        ts_h += 22.5;
        pacer_hyst.observe_source_stamps({ts_h}, ts_h);
    }
    assert(pacer_hyst.would_stride(false)); // stays engaged below 24.0 ms
    for (int i = 0; i < 16; ++i) {
        ts_h += 25.0;
        pacer_hyst.observe_source_stamps({ts_h}, ts_h);
    }
    assert(!pacer_hyst.would_stride(false)); // releases once >= 24.0 ms

    // Regression: 120 Hz WGC-quantized ~36.7 FPS stream (~27.4 ms mean with frequent 25.0 ms 3-tick runs)
    // must use interrupt poll (0 us) ONLY and NEVER engage 1/2 stride.
    SyncThermalPacer pacer_36;
    const double q120[] = {25.0, 25.0, 33.3333, 25.0, 33.3333, 16.6667, 41.6667};
    double ts_36 = 5000.0;
    pacer_36.observe_source_stamps({ts_36}, ts_36);
    for (int i = 0; i < 32; ++i) {
        ts_36 += q120[i % 7];
        pacer_36.observe_source_stamps({ts_36}, ts_36);
        auto d36 = pacer_36.evaluate_capture(true, ThermalState::Hot, false, false, 0);
        assert(d36.override_poll_us == 0 && !d36.stride_active && !d36.skip_frame && d36.min_cadence_m == 1);
    }

    // Heavy 24-30 FPS game (33.33 ms): Hot uses interrupt poll (0 us) only, never 1/2 stride
    SyncThermalPacer pacer_slow;
    for (int i = 0; i < 14; ++i) pacer_slow.observe_source_stamps({2000.0 + i * 33.3333}, 2000.0 + i * 33.3333);
    sd = pacer_slow.evaluate_capture(true, ThermalState::Hot, false, false);
    assert(sd.override_poll_us == 0 && !sd.stride_active && !sd.skip_frame && sd.min_cadence_m == 1);

    // action_enabled=false remains inert
    assert(pacer.evaluate_capture(false, ThermalState::Hot, false, false).override_poll_us == -1);

    // Step 3a: Relative Async rate caps (default ON, --no-thermal-relative-caps opt-out):
    // 85% Warm / 65% Hot of preset max rate, never above 60 / 45 Hz, and 0 cap overhead while Cool.
    {
        ThermalPacingGovernor g640;
        assert(g640.relative_rate_caps == true);
        g640.reset(0);
        // 1x_640 (~21.5 ms -> ~46.51 Hz max): Cool = 0.0 (uncapped), Warm = 39.53 Hz (< 60), Hot = 30.23 Hz (< 45)
        for (int i = 0; i < 12; ++i) g640.observe_qnn(0, 21.5);
        auto dc = g640.evaluate(1000.0, 32.0, 1, 21.5);
        assert(dc.state == ThermalState::Cool && dc.cap_npu_hz == 0.0 && dc.cap_frame_stride == 1);
        auto dw = g640.evaluate(4500.0, 40.0, 1, 21.5);
        assert(dw.state == ThermalState::Warm && dw.cap_npu_hz > 39.0 && dw.cap_npu_hz < 40.0);
        g640.evaluate(6000.0, 49.0, 1, 21.5);
        auto dh = g640.evaluate(8000.0, 49.0, 1, 21.5);
        assert(dh.state == ThermalState::Hot && dh.cap_npu_hz > 30.0 && dh.cap_npu_hz < 30.6);

        // Fast preset 1x_384 (~9.0 ms -> ~111 Hz max): clamped to legacy 60 Hz Warm / 45 Hz Hot caps!
        ThermalPacingGovernor g384;
        assert(g384.relative_rate_caps == true);
        g384.reset(1);
        for (int i = 0; i < 12; ++i) g384.observe_qnn(1, 9.0);
        auto dw3 = g384.evaluate(4500.0, 40.0, 1, 9.0);
        assert(dw3.state == ThermalState::Warm && dw3.cap_npu_hz == 60.0);
        g384.evaluate(6000.0, 49.0, 1, 9.0);
        auto dh3 = g384.evaluate(8000.0, 49.0, 1, 9.0);
        assert(dh3.state == ThermalState::Hot && dh3.cap_npu_hz == 45.0);

        // Opt-out (--no-thermal-relative-caps -> relative_rate_caps == false) keeps legacy fixed 60 / 45 Hz even at 21.5 ms.
        ThermalPacingGovernor gleg;
        gleg.reset(0);
        gleg.relative_rate_caps = false;
        for (int i = 0; i < 12; ++i) gleg.observe_qnn(0, 21.5);
        auto dwl = gleg.evaluate(4500.0, 40.0, 1, 21.5);
        assert(dwl.state == ThermalState::Warm && dwl.cap_npu_hz == 60.0);
        gleg.evaluate(6000.0, 49.0, 1, 21.5);
        auto dhl = gleg.evaluate(8000.0, 49.0, 1, 21.5);
        assert(dhl.state == ThermalState::Hot && dhl.cap_npu_hz == 45.0);
    }

    // Step 3c: Sync Hot 1/2-rate watt-savings guard:
    // If halving doesn't save >= 2.0 W within 10 s, undo it and wait 5 min (300 s) before retrying.
    {
        SyncThermalPacer ps;
        for (int i = 0; i < 13; ++i) ps.observe_source_stamps({1000.0 + i * 16.6667}, 1000.0 + i * 16.6667);
        ps.observe_soc_watts(2000.0, 50.0);  // baseline 50.0 W right before halving engages
        auto d1 = ps.evaluate_capture(true, ThermalState::Hot, false, false, 0, 2000.0);
        assert(d1.stride_active && !d1.skip_frame);
        // Only drops 1.2 W (48.8 W) across 10 s -> MUST revert at t=12000 ms and start 5 min cooldown!
        assert(!ps.observe_soc_watts(6000.0, 49.0));
        assert(!ps.observe_soc_watts(10000.0, 48.8));
        assert(ps.observe_soc_watts(12000.0, 48.9));  // >= 10 s with < 2 W drop -> revert!
        assert(ps.reverted_for_low_savings == 1);
        assert(ps.in_ineffective_cooldown(12001.0));
        // During 5-minute cooldown, Hot keeps interrupt poll only and does NOT halve!
        auto d_cd = ps.evaluate_capture(true, ThermalState::Hot, false, false, 0, 150000.0);
        assert(!d_cd.stride_active && !d_cd.skip_frame && d_cd.override_poll_us == 0);
        // After 5 minutes (12000 + 300000 = 312000), halving is allowed again!
        ps.observe_soc_watts(312500.0, 50.0);
        auto d_retry = ps.evaluate_capture(true, ThermalState::Hot, false, false, 0, 312500.0);
        assert(d_retry.stride_active);
        // If halving DOES save >= 2.0 W (50.0 -> 47.5 W), it stays active past 10 s!
        assert(!ps.observe_soc_watts(316000.0, 47.5));
        assert(!ps.observe_soc_watts(325000.0, 47.8));
        assert(ps.reverted_for_low_savings == 1);
        auto d_keep = ps.evaluate_capture(true, ThermalState::Hot, false, false, 0, 326000.0);
        assert(d_keep.stride_active);
    }

    // Step 1b (r32): Median-before vs median-after noise rejection in BOTH Sync and Async!
    // A single noisy low sample (44.0 W) surrounded by ~49.2 W samples must NOT falsely pass >= 2 W.
    {
        SyncThermalPacer pnoise;
        for (int i = 0; i < 13; ++i) pnoise.observe_source_stamps({1000.0 + i * 16.6667}, 1000.0 + i * 16.6667);
        pnoise.observe_soc_watts(1000.0, 50.0);
        pnoise.observe_soc_watts(2000.0, 50.2);
        auto dn = pnoise.evaluate_capture(true, ThermalState::Hot, false, false, 0, 2000.0);
        assert(dn.stride_active);
        // Noisy dip at 4000 ms (44.0 W) followed by 49.2, 49.4, 49.3, 49.5 -> median 49.3 (0.8 W < 2 W) -> MUST revert!
        assert(!pnoise.observe_soc_watts(4000.0, 44.0));
        assert(!pnoise.observe_soc_watts(6000.0, 49.2));
        assert(!pnoise.observe_soc_watts(8000.0, 49.4));
        assert(!pnoise.observe_soc_watts(10000.0, 49.3));
        assert(pnoise.observe_soc_watts(12000.0, 49.5));
        assert(pnoise.reverted_for_low_savings == 1);
    }

    // Step 1b (r32): Async Hot relative cap watt-savings guard (2 W median, 10 s window, 5 min cooldown -> fallback 45 Hz).
    // Also confirms pre-Hot Cool samples (15 W) do NOT poison the Hot baseline median!
    {
        ThermalPacingGovernor ga;
        ga.reset(0);
        for (int i = 0; i < 12; ++i) ga.observe_qnn(0, 31.0); // 2x_512_640 -> 65% Hot = ~20.97 Hz (< 45 Hz)
        // Sit Cool at 15 W first (must NOT poison Hot baseline!)
        assert(ga.evaluate(1000.0, 15.0, 1, 31.0).state == ThermalState::Cool);
        assert(ga.evaluate(3000.0, 15.0, 1, 31.0).state == ThermalState::Cool);
        // Ramp into Hot at 52.0 W (streak 1 -> Warm, streak 2 -> Hot -> relative cap ~20.97 Hz engages)
        assert(ga.evaluate(6000.0, 52.0, 1, 31.0).state == ThermalState::Warm);
        auto d_hot0 = ga.evaluate(10000.0, 52.0, 1, 31.0);
        assert(d_hot0.state == ThermalState::Hot && d_hot0.cap_npu_hz < 22.0 && !d_hot0.relative_cap_reverted);
        // One noisy 47.0 W sample amidst 51.5 W readings -> median 51.5 W (0.5 W drop < 2 W) -> revert to 45 Hz at t=20000!
        assert(ga.evaluate(12000.0, 47.0, 1, 31.0).cap_npu_hz < 22.0);
        assert(ga.evaluate(14000.0, 51.5, 1, 31.0).cap_npu_hz < 22.0);
        assert(ga.evaluate(16000.0, 51.6, 1, 31.0).cap_npu_hz < 22.0);
        assert(ga.evaluate(18000.0, 51.4, 1, 31.0).cap_npu_hz < 22.0);
        auto d_rev = ga.evaluate(20000.0, 51.5, 1, 31.0);
        assert(d_rev.state == ThermalState::Hot && d_rev.cap_npu_hz == 45.0 && d_rev.relative_cap_reverted);
        assert(ga.async_rel_guard.reverted_count == 1);
        assert(ga.async_rel_guard.in_cooldown(20001.0));
        // During 5-min cooldown, stays on legacy 45 Hz cap
        auto d_cd = ga.evaluate(150000.0, 52.0, 1, 31.0);
        assert(d_cd.state == ThermalState::Hot && d_cd.cap_npu_hz == 45.0 && !d_cd.relative_cap_reverted);
        // After 5 min (20000 + 300000 = 320000), retries relative cap using fresh Hot baseline (52.0 W)!
        ga.evaluate(318000.0, 52.0, 1, 31.0);
        auto d_retry = ga.evaluate(321000.0, 52.0, 1, 31.0);
        assert(d_retry.state == ThermalState::Hot && d_retry.cap_npu_hz < 22.0 && !d_retry.relative_cap_reverted);
        // Real >= 2.0 W median savings (52.0 -> 49.0 W) keeps relative cap active past 10 s!
        assert(ga.evaluate(323000.0, 49.2, 1, 31.0).cap_npu_hz < 22.0);
        assert(ga.evaluate(327000.0, 48.9, 1, 31.0).cap_npu_hz < 22.0);
        auto d_ok = ga.evaluate(332000.0, 49.0, 1, 31.0);
        assert(d_ok.state == ThermalState::Hot && d_ok.cap_npu_hz < 22.0 && !d_ok.relative_cap_reverted);
        assert(ga.async_rel_guard.verified());
        assert(ga.async_rel_guard.reverted_count == 1);
    }

    // Step 3 (r32): FPS-aware Async AutoPresetGovernor thresholds:
    //   down > max(18.2, 0.85 * min(interval, 35)), up <= max(15.0, 0.70 * min(interval, 35)).
    //   No interval (0) or 60 FPS -> legacy 18.2 / 15.0 ms. Sync limits untouched (16.5 / 13.8 ms).
    {
        // Preset B 1x ladder (realistic GOPs & Hexagon V81 NPU ms):
        //   0: 1x_320 (15.2 GOP, 6.4 ms)
        //   1: 1x_384 (24.0 GOP, 8.9 ms)
        //   2: 1x_448 (31.0 GOP, 10.8 ms)
        //   3: 1x_512 (38.6 GOP, 14.0 ms)
        //   4: 1x_640 (58.9 GOP, 21.7 ms)
        const std::vector<DummyPreset> b1x{
            {false, false, 15.2}, {false, false, 24.0}, {false, false, 31.0},
            {false, false, 38.6}, {false, false, 58.9},
        };
        const double b1x_ms[] = {6.4, 8.9, 10.8, 14.0, 21.7};

        // 1) 27 FPS (37.0 ms -> clamped 35.0 ms -> down=29.75 ms, up=24.50 ms): 1x_640 (21.7 ms) HOLDS!
        AutoPresetGovernor g27;
        for (int step = 0; step < 20; ++step) {
            const int nxt = g27.evaluate(b1x, 4, false, b1x_ms[4], b1x_ms[4] + 2.0, 1000.0 + step * 2000.0, false, false, 37.0);
            assert(nxt == -1);
        }
        // Starting on 1x_512 at 27 FPS -> steps UP to 1x_640 and holds without bouncing!
        g27.reset();
        int cur = 3;
        int switches = 0;
        for (int step = 0; step < 30; ++step) {
            const int nxt = g27.evaluate(b1x, cur, false, b1x_ms[cur], b1x_ms[cur] + 2.0, 1000.0 + step * 2000.0, false, false, 37.0);
            if (nxt >= 0) { cur = nxt; ++switches; }
        }
        assert(cur == 4 && switches == 1);

        // 2) 60 FPS (16.67 ms) AND no interval (0.0 ms): exact same 18.2 / 15.0 ms behavior -> 1x_640 steps down to 1x_512!
        for (double iv : {0.0, 16.6667}) {
            AutoPresetGovernor g60;
            assert(g60.evaluate(b1x, 4, false, 21.7, 23.0, 5000.0, true, false, iv) == 3);
            assert(g60.evaluate(b1x, 3, false, 14.0, 15.5, 9000.0, true, false, iv) == -1);
            assert(g60.evaluate(b1x, 3, false, 14.0, 15.5, 13000.0, true, false, iv) == -1);
        }

        // 3) No back-and-forth oscillation at 30, 40, or 45 FPS across 40 consecutive evaluations (both 1x and 2x ladders)!
        const std::vector<DummyPreset> b2x{
            {true, false, 39.2},  // 2x_320_384 (15.3 ms)
            {true, false, 55.0},  // 2x_384_448 (19.7 ms)
            {true, false, 62.6},  // 2x_384_512 (22.9 ms)
            {true, false, 97.5},  // 2x_512_640 (35.7 ms)
        };
        const double b2x_ms[] = {15.3, 19.7, 22.9, 35.7};

        for (double fps : {27.0, 30.0, 40.0, 45.0, 60.0}) {
            const double iv = 1000.0 / fps;
            // Test 1x ladder starting from top (1x_640) and from mid (1x_448)
            for (int start_idx : {4, 2}) {
                AutoPresetGovernor g;
                int idx = start_idx;
                int up_cnt = 0, down_cnt = 0;
                for (int k = 0; k < 40; ++k) {
                    const int nxt = g.evaluate(b1x, idx, false, b1x_ms[idx], b1x_ms[idx] + 2.0,
                                               1000.0 + k * 2000.0, false, false, iv);
                    if (nxt >= 0) {
                        if (nxt > idx) ++up_cnt;
                        else ++down_cnt;
                        idx = nxt;
                    }
                }
                // Monotonic convergence: never steps both up and down!
                assert(!(up_cnt > 0 && down_cnt > 0));
                if (fps <= 30.0) assert(idx == 4); // 1x_640 holds at 27 and 30 FPS
                if (fps >= 40.0) assert(idx == 3); // 1x_512 holds cleanly at 40, 45, 60 FPS
            }
            // Test 2x ladder starting from top (2x_512_640) and bottom (2x_320_384)
            for (int start_idx : {3, 0}) {
                AutoPresetGovernor g;
                int idx = start_idx;
                int up_cnt = 0, down_cnt = 0;
                for (int k = 0; k < 40; ++k) {
                    const int nxt = g.evaluate(b2x, idx, false, b2x_ms[idx], b2x_ms[idx] + 2.0,
                                               1000.0 + k * 2000.0, false, false, iv);
                    if (nxt >= 0) {
                        if (nxt > idx) ++up_cnt;
                        else ++down_cnt;
                        idx = nxt;
                    }
                }
                assert(!(up_cnt > 0 && down_cnt > 0));
            }
        }

        // 4) Sync limits MUST remain untouched (16.5 down / 13.8 up) even when interval=37 ms is passed!
        AutoPresetGovernor gsync;
        assert(gsync.evaluate(b1x, 4, true, 14.0, 17.0, 5000.0, true, false, 37.0) == 3);
        assert(gsync.evaluate(b1x, 3, true, 12.0, 14.0, 9000.0, true, false, 37.0) == -1);

        // 5) SourceIntervalTracker: returns 0 until >= 6 intervals, then accurate median ignoring outliers
        SourceIntervalTracker tr;
        double ts = 1000.0;
        tr.observe_stamps({ts}, ts);
        for (int i = 0; i < 5; ++i) {
            ts += 37.0;
            tr.observe_stamps({ts}, ts);
            assert(tr.median_ms() == 0.0);
        }
        ts += 37.0;
        tr.observe_stamps({ts}, ts);
        assert(std::abs(tr.median_ms() - 37.0) < 1e-6);
        ts += 150.0; // single spike ignored by median
        tr.observe_stamps({ts}, ts);
        assert(std::abs(tr.median_ms() - 37.0) < 1e-6);
    }
    return 0;
}
