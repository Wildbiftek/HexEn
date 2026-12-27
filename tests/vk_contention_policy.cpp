// Host-only unit tests for platform-neutral hexen::vk_contention::Policy.
#include "vk_contention_policy.hpp"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>

namespace {

void check(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "[vk_contention_policy] FAIL: %s\n", msg);
        std::exit(1);
    }
}

void test_dcvs_downclock_immunity() {
    // At 60 Hz unloaded, Adreno DCVS downclocks GPU -> service=6.29 ms, gpu=5.52 ms => wait=0.77 ms.
    // Must stay strictly in Tier 0 (Light) with zero false offload!
    hexen::vk_contention::Policy pol;
    for (int i = 0; i < 120; ++i) {
        auto d = pol.observe(6.29, 5.52);
        check(d.tier == hexen::vk_contention::Tier::Light, "DCVS downclock must stay Tier 0");
        check(!d.offload_ion_lift && !d.use_single_submit, "DCVS must not offload or collapse submit");
    }
    check(pol.stats().transitions_up == 0, "Zero false up-transitions under DCVS");
}

void test_single_spike_rejection() {
    hexen::vk_contention::Policy pol;
    for (int i = 0; i < 30; ++i) pol.observe(1.1, 0.55);
    // 2 transient spikes of 14 ms must NOT trigger Tier 1 (enter_streak = 6)
    pol.observe(14.0, 1.5);
    pol.observe(14.0, 1.5);
    auto d = pol.observe(1.1, 0.55);
    check(d.tier == hexen::vk_contention::Tier::Light, "Short spike must not trigger Tier 1");
    check(pol.stats().transitions_up == 0, "Zero up-transitions on 2-frame spike");
}

void test_two_tier_ramp_and_hysteresis_recovery() {
    hexen::vk_contention::Policy pol;
    // Start unloaded (wait ~0.6 ms)
    for (int i = 0; i < 15; ++i) pol.observe(1.15, 0.55);
    check(pol.tier() == hexen::vk_contention::Tier::Light, "Starts Light");

    // Moderate contention: service=6.0 ms, gpu=1.55 ms => wait=4.45 ms -> should enter Tier 1 (OffloadLift)
    hexen::vk_contention::Decision d{};
    for (int i = 0; i < 20; ++i) d = pol.observe(6.0, 1.55);
    check(d.tier == hexen::vk_contention::Tier::OffloadLift, "Moderate contention enters Tier 1");
    check(d.offload_ion_lift && !d.use_single_submit, "Tier 1 offloads ION lift but keeps Split");

    // Hysteresis deadband (wait=2.5 ms, between exit 1.8 and enter 3.5) -> must stay Tier 1 with zero chatter!
    const uint64_t t_up = pol.stats().transitions_up;
    const uint64_t t_dn = pol.stats().transitions_down;
    for (int i = 0; i < 40; ++i) d = pol.observe(4.05, 1.55);
    check(d.tier == hexen::vk_contention::Tier::OffloadLift, "Deadband holds Tier 1");
    check(pol.stats().transitions_up == t_up && pol.stats().transitions_down == t_dn, "Zero deadband chatter");

    // Heavy Node-0 saturation: service=11.6 ms, gpu=1.53 ms => wait=10.07 ms -> must enter Tier 2!
    for (int i = 0; i < 20; ++i) d = pol.observe(11.6, 1.53);
    check(d.tier == hexen::vk_contention::Tier::SingleSubmitAndOffload, "Heavy contention enters Tier 2");
    check(d.offload_ion_lift && d.use_single_submit, "Tier 2 enables single-submit + CPU lift");

    // Rival load stops: service drops to 2.0 ms, gpu=1.52 ms => wait=0.48 ms -> must cleanly recover to Tier 0!
    for (int i = 0; i < 50; ++i) d = pol.observe(2.0, 1.52);
    check(d.tier == hexen::vk_contention::Tier::Light, "Recovers cleanly back to Tier 0");
    check(!d.offload_ion_lift && !d.use_single_submit, "Recovered Tier 0 restores Split + GPU ION lift");
    check(pol.stats().transitions_down >= 1, "Recorded clean down-transition");
}

void test_static_single_submit_and_invalid_samples() {
    hexen::vk_contention::Config cfg{};
    cfg.allow_dynamic_single_submit = false;
    hexen::vk_contention::Policy pol(cfg);

    // Invalid / NaN / suspend-spike samples must never corrupt EWMA
    pol.observe(std::numeric_limits<double>::quiet_NaN(), 1.0, true);
    pol.observe(-5.0, 1.0, true);
    pol.observe(900.0, 1.0, true);
    check(pol.stats().samples == 0, "Invalid samples ignored");

    // Under heavy contention when allow_dynamic_single_submit=false, caps at Tier 1 while respecting static_single_submit
    hexen::vk_contention::Decision d{};
    for (int i = 0; i < 30; ++i) d = pol.observe(12.0, 1.5, /*static_single_submit=*/true);
    check(d.tier == hexen::vk_contention::Tier::OffloadLift, "Caps at Tier 1 when dynamic single-submit disabled");
    check(d.offload_ion_lift && d.use_single_submit, "Honors static_single_submit=true");

    pol.reset();
    check(pol.tier() == hexen::vk_contention::Tier::Light, "reset() returns to Tier 0");
}

void test_fps_tier2_gate_and_unloaded_60hz() {
    // 1. Sub-40 FPS game (e.g. 28 FPS Clair Obscur) under heavy 10 ms Node-0 wait:
    //    MUST enter Tier-1 (Oryon NEON ION-lift offload) and stay strictly capped at Tier-1 (never Tier-2).
    {
        hexen::vk_contention::Policy pol;
        hexen::vk_contention::Decision d{};
        for (int i = 0; i < 60; ++i) {
            d = pol.observe(11.6, 1.53, false, 28.0);
        }
        check(d.tier == hexen::vk_contention::Tier::OffloadLift, "<40 FPS caps at Tier 1");
        check(d.offload_ion_lift && !d.use_single_submit, "<40 FPS offloads lift without single-submit");
        check(pol.stats().frames_tier2 == 0, "<40 FPS must record zero Tier-2 frames");
        check(pol.stats().tier2_fps_blocked > 0, "<40 FPS records Tier-2 FPS gate blocks");
    }

    // 2. >= 40 FPS game (60 FPS) under heavy 10 ms Node-0 wait enters Tier-2, holds inside [36..40]
    //    hysteresis band (38 FPS), and steps cleanly down to Tier-1 if game FPS drops to 30 FPS.
    {
        hexen::vk_contention::Policy pol;
        hexen::vk_contention::Decision d{};
        for (int i = 0; i < 20; ++i) {
            d = pol.observe(11.6, 1.53, false, 60.0);
        }
        check(d.tier == hexen::vk_contention::Tier::SingleSubmitAndOffload, ">=40 FPS allows Tier 2");
        check(d.offload_ion_lift && d.use_single_submit, "Tier 2 active at 60 FPS");

        // Deadband hysteresis at 38 FPS (> 36 FPS exit): stays in Tier 2 with zero chatter
        const uint64_t dn_before = pol.stats().transitions_down;
        for (int i = 0; i < 30; ++i) {
            d = pol.observe(11.6, 1.53, false, 38.0);
        }
        check(d.tier == hexen::vk_contention::Tier::SingleSubmitAndOffload, "38 FPS deadband holds Tier 2");
        check(pol.stats().transitions_down == dn_before, "No chatter in FPS deadband");

        // Heavy combat drops game to 30 FPS (< 36 FPS exit) -> cleanly steps back down to Tier 1!
        for (int i = 0; i < 20; ++i) {
            d = pol.observe(11.6, 1.53, false, 30.0);
        }
        check(d.tier == hexen::vk_contention::Tier::OffloadLift, "Drop to 30 FPS steps down to Tier 1");
        check(d.offload_ion_lift && !d.use_single_submit, "Stepped down cleanly from single-submit");
    }

    // 4. Bursty WGC arrivals (alternating 8.33 ms = 120 FPS and 50.0 ms = 20 FPS -> true 34.3 FPS):
    //    Interval-smoothed harmonic FPS stays ~34.3 FPS (< 40 FPS), preventing false Tier-2 via Jensen's inequality!
    {
        hexen::vk_contention::Policy pol;
        hexen::vk_contention::Decision d{};
        for (int i = 0; i < 60; ++i) {
            const double burst_fps = (i % 2 == 0) ? (1000.0 / 50.0) : (1000.0 / 8.3333);
            d = pol.observe(11.6, 1.53, false, burst_fps);
        }
        check(d.tier == hexen::vk_contention::Tier::OffloadLift, "Bursty 34.3 FPS must cap at Tier 1");
        check(pol.stats().frames_tier2 == 0, "Bursty 34.3 FPS must never enter Tier 2");
        check(d.game_fps_ewma < 38.0, "Harmonic FPS tracks true ~34.3 FPS, not 70 FPS arithmetic mean");
    }

    // 3. Unloaded 60 Hz (low wait ~0.7 ms) stays strictly in Tier-0 with zero false triggers.
    {
        hexen::vk_contention::Policy pol;
        for (int i = 0; i < 200; ++i) {
            auto d = pol.observe(1.4, 0.7, false, 60.0);
            check(d.tier == hexen::vk_contention::Tier::Light, "Unloaded 60 Hz stays Tier 0");
            check(!d.offload_ion_lift && !d.use_single_submit, "Unloaded 60 Hz has zero offload/piggyback");
        }
        check(pol.stats().transitions_up == 0 && pol.stats().frames_tier1 == 0 && pol.stats().frames_tier2 == 0,
              "Zero false contention triggers at unloaded 60 Hz");
    }
}

} // namespace

int main() {
    test_dcvs_downclock_immunity();
    test_single_spike_rejection();
    test_two_tier_ramp_and_hysteresis_recovery();
    test_static_single_submit_and_invalid_samples();
    test_fps_tier2_gate_and_unloaded_60hz();
    std::printf("[vk_contention_policy] ALL TESTS PASSED\n");
    return 0;
}
