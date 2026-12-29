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

void test_min_dwell_prevents_flapping_and_exits_fast() {
    hexen::vk_contention::Policy pol;
    double t_ms = 1000.0;
    const double dt = 16.6667; // 60 FPS
    // Enter Tier 1 cleanly under sustained contention (~5 ms wait)
    for (int i = 0; i < 12; ++i) {
        pol.observe(6.5, 1.5, false, 60.0, t_ms);
        t_ms += dt;
    }
    check(pol.tier() == hexen::vk_contention::Tier::OffloadLift, "Enters Tier 1");
    const double entered_at = t_ms;
    // Immediately drop to idle: dwell (500 ms) must prevent exiting before 500 ms!
    for (int i = 0; i < 22; ++i) { // ~366 ms < 500 ms dwell
        pol.observe(1.8, 1.5, false, 60.0, t_ms);
        t_ms += dt;
    }
    check(pol.tier() == hexen::vk_contention::Tier::OffloadLift, "Minimum 500 ms dwell prevents premature exit flap");
    // Continue idle past 500 ms dwell -> must exit cleanly well under 2000 ms!
    double exited_at = -1.0;
    for (int i = 0; i < 60; ++i) {
        pol.observe(1.8, 1.5, false, 60.0, t_ms);
        if (pol.tier() == hexen::vk_contention::Tier::Light) {
            exited_at = t_ms;
            break;
        }
        t_ms += dt;
    }
    check(exited_at > entered_at && (exited_at - entered_at) < 2000.0, "Returns to Tier 0 within 2 s after load removed");
}

void test_cryengine_jitter_no_tier2_flapping() {
    // Reproduce KCD II CryEngine Async: heavy Node-0 wait (~15 ms), median frame interval 25 ms (40 FPS)
    // mixed with periodic 66.7 ms spikes (~34 FPS average) over 30 s. Must stay strictly in Tier 1
    // with ZERO Tier-2 flaps!
    hexen::vk_contention::Policy pol;
    double t_ms = 1000.0;
    const double pattern_dt[] = {25.0, 25.0, 25.0, 25.0, 25.0, 66.7, 25.0, 25.0, 16.7, 50.0};
    for (int i = 0; i < 1000; ++i) {
        const double dt = pattern_dt[i % 10];
        pol.observe(18.0, 2.2, false, 1000.0 / dt, t_ms);
        t_ms += dt;
    }
    check(pol.tier() == hexen::vk_contention::Tier::OffloadLift, "CryEngine ~34 FPS jitter stays in Tier 1");
    check(pol.stats().frames_tier2 == 0, "CryEngine ~34 FPS jitter must produce zero Tier-2 frames");
    check(pol.stats().transitions_up == 1 && pol.stats().transitions_down == 0,
          "CryEngine jitter must have 1 clean Tier-0->1 entry and 0 flaps");

    // Even when FPS genuinely oscillates across [32, 46] every 1.5 s, the 5 s Tier-2 FPS dwell
    // bounds transitions tightly instead of flapping 20x/30s.
    hexen::vk_contention::Policy pol2;
    double t2 = 1000.0;
    for (int i = 0; i < 1000; ++i) {
        const bool fast = ((i / 60) % 2) == 0;
        const double fps = fast ? 46.0 : 31.0;
        pol2.observe(18.0, 2.2, false, fps, t2);
        t2 += 1000.0 / fps;
    }
    check(pol2.stats().transitions_up + pol2.stats().transitions_down <= 6,
          "5 s Tier-2 FPS dwell limits rapid cross-boundary oscillation");
}

void test_dx12_service_backoff() {
    // 1. Clair Obscur profile: service ~1.35 ms (p95 ~3.2 ms), ~0.8% steady miss rate PLUS
    //    periodic 4-frame hitch bursts (the exact pattern that caused 12 false trips/hr under
    //    window=48 / 8%) over 10,000 frames (~6.6 min at 25 FPS) -> ZERO backoffs, ZERO re-probes!
    {
        hexen::vk_contention::Dx12ServiceBackoff bo;
        uint64_t sub = 0, lfb = 0, busy = 0, svc_n = 0;
        double t = 1000.0;
        for (int i = 0; i < 10000; ++i) {
            ++sub;
            ++svc_n;
            const bool burst4 = (i >= 200) && ((i % 500) < 4); // 4 consecutive late/slow frames every 500 frames (~20 s)
            double svc = 1.35;
            if (burst4) {
                ++lfb;
                svc = 16.0;
            } else if (i % 150 == 149) {
                ++lfb;
                svc = 4.2;
            } else if (i % 20 == 19) {
                svc = 3.2;
            }
            const bool backed = bo.observe(sub, lfb, busy, svc_n, svc, t);
            check(!backed, "Clair Obscur with periodic 4-frame bursts must NEVER false-trip DX12 backoff");
            t += 40.0;
        }
        check(bo.total_backoffs() == 0 && bo.total_reprobes() == 0,
              "Zero backoffs & re-probes on Clair Obscur burst profile");
    }

    // 2. KCD II real GPU-stamped contention profile (healthy p50=3.1 ms, but 11% late draws with
    //    35 ms tail spikes -> p95=35 ms): triggers within ~2.0-2.5 s, holds for 30 s, opens brief
    //    ~1.5 s re-probe, backs off to 60 s -> 90 s, keeps cumulative probing duty <= 5%, and clears
    //    immediately on Tier-0 load clear.
    {
        hexen::vk_contention::Dx12ServiceBackoff bo;
        uint64_t sub = 0, lfb = 0, busy = 0, svc_n = 0;
        double t = 1000.0;
        int triggered_at = -1;
        for (int i = 0; i < 120; ++i) {
            ++sub;
            ++svc_n;
            const bool tail = (i % 9 == 0); // 11.1% late draws with 35 ms service spikes
            if (tail) ++lfb;
            if (bo.observe(sub, lfb, busy, svc_n, tail ? 35.0 : 3.1, t)) {
                triggered_at = i;
                break;
            }
            t += 30.0;
        }
        check(triggered_at >= 63 && triggered_at <= 78, "KCD II real GPU-stamped profile triggers within ~2.0-2.4 s");
        check(bo.total_backoffs() == 1 && bo.is_backed_off(t + 29000.0), "Stays backed off for full 30 s");
        check(!bo.is_backed_off(t + 30500.0), "First re-probe opens after 30 s");

        // Re-probe #1 fails within <= 1.5 s -> exponential backoff to 60 s
        t += 30500.0;
        const double rp1_start = t;
        bool second_tripped = false;
        for (int i = 0; i < 80; ++i) {
            ++sub;
            ++svc_n;
            const bool tail = (i % 9 == 0);
            if (tail) ++lfb;
            if (bo.observe(sub, lfb, busy, svc_n, tail ? 35.0 : 3.1, t)) {
                second_tripped = true;
                break;
            }
            t += 30.0;
        }
        check(second_tripped && bo.total_backoffs() == 2 && bo.total_reprobes() == 1,
              "First failed re-probe increments total_reprobes & backs off");
        check((t - rp1_start) <= 1600.0, "Brief re-probe terminates within ~1.5 s");
        check(bo.is_backed_off(t + 58000.0) && !bo.is_backed_off(t + 60500.0),
              "Second backoff doubles to 60 s");

        // Simulate 150 s total elapsed (covering >= 2 re-probes!) and check bounded probing cost (<= 5%)
        t += 60500.0;
        bool third_tripped = false;
        for (int i = 0; i < 80; ++i) {
            ++sub;
            ++svc_n;
            const bool tail = (i % 9 == 0);
            if (tail) ++lfb;
            if (bo.observe(sub, lfb, busy, svc_n, tail ? 35.0 : 3.1, t)) {
                third_tripped = true;
                break;
            }
            t += 30.0;
        }
        check(third_tripped && bo.total_backoffs() == 3 && bo.total_reprobes() == 2,
              "Second re-probe triggers cleanly inside 150 s window");
        check(bo.is_backed_off(t + 88000.0) && !bo.is_backed_off(t + 90500.0),
              "Third backoff hits 90 s cap");
        const double duty = bo.total_reprobe_ms() / (t - 1000.0);
        check(duty <= 0.05, "Cumulative re-probe duty stays strictly <= 5%");

        // Load cleared (Tier 0) immediately clears backoff so next heavy scene gets a fresh probe!
        bo.on_load_cleared();
        check(!bo.is_backed_off(t + 1000.0) && bo.consecutive_backoffs() == 0,
              "on_load_cleared() clears backoff and escalation immediately");
    }

    // 3. Re-probe RECOVERY: after backing off under contention, GPU load eases to healthy 1.8 ms / 0% miss
    //    -> brief re-probe succeeds within ~1.5 s, returns to Active, and resets escalation!
    {
        hexen::vk_contention::Dx12ServiceBackoff bo;
        uint64_t sub = 0, lfb = 0, busy = 0, svc_n = 0;
        double t = 1000.0;
        for (int i = 0; i < 100; ++i) {
            ++sub; ++svc_n;
            if (bo.observe(sub, lfb, busy, svc_n, 12.0, t)) break;
            t += 30.0;
        }
        check(bo.total_backoffs() == 1, "Initial backoff triggered");
        // Advance past 30 s backoff; now DX12 compute is healthy (1.8 ms, 0% misses)!
        t += 31000.0;
        for (int i = 0; i < 60; ++i) {
            ++sub; ++svc_n;
            const bool backed = bo.observe(sub, lfb, busy, svc_n, 1.8, t);
            check(!backed, "Healthy re-probe must stay active and not re-trip");
            t += 30.0;
        }
        check(bo.state() == hexen::vk_contention::Dx12ServiceBackoff::State::Active,
              "Healthy brief re-probe returns to Active");
        check(bo.total_reprobes() == 1 && bo.reprobe_recoveries() == 1 && bo.consecutive_backoffs() == 0,
              "Healthy re-probe records recovery and resets backoff escalation");
    }

    // 4. High miss rate alone (fast 3.5 ms service, 12.5% busy+late misses) triggers backoff.
    {
        hexen::vk_contention::Dx12ServiceBackoff bo;
        uint64_t sub = 0, lfb = 0, busy = 0, svc_n = 0;
        double t = 1000.0;
        bool tripped = false;
        for (int i = 0; i < 100; ++i) {
            if (i % 8 == 0) {
                ++busy;
            } else {
                ++sub;
                ++svc_n;
            }
            if (bo.observe(sub, lfb, busy, svc_n, 3.5, t)) {
                tripped = true;
                break;
            }
            t += 30.0;
        }
        check(tripped && bo.total_backoffs() == 1, "High miss rate (12.5%) triggers backoff even with 3.5 ms service");
    }

    // 5. High p95 tail alone (healthy p50=3.0 ms, 0% misses, but 10% of frames at 25 ms -> p95 >= 15 ms).
    {
        hexen::vk_contention::Dx12ServiceBackoff bo;
        uint64_t sub = 0, lfb = 0, busy = 0, svc_n = 0;
        double t = 1000.0;
        bool tripped = false;
        for (int i = 0; i < 100; ++i) {
            ++sub; ++svc_n;
            const double svc = (i % 10 == 0) ? 25.0 : 3.0;
            if (bo.observe(sub, lfb, busy, svc_n, svc, t)) {
                tripped = true;
                break;
            }
            t += 30.0;
        }
        check(tripped && bo.total_backoffs() == 1 && bo.last_window_p95_ms() >= 15.0,
              "High service p95 (25 ms) triggers backoff even when p50=3.0 ms and miss rate=0%");
    }
}

} // namespace

int main() {
    test_dcvs_downclock_immunity();
    test_single_spike_rejection();
    test_two_tier_ramp_and_hysteresis_recovery();
    test_static_single_submit_and_invalid_samples();
    test_fps_tier2_gate_and_unloaded_60hz();
    test_min_dwell_prevents_flapping_and_exits_fast();
    test_cryengine_jitter_no_tier2_flapping();
    test_dx12_service_backoff();
    std::printf("[vk_contention_policy] ALL TESTS PASSED\n");
    return 0;
}
