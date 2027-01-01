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
    // 1. Clair Obscur profile: service ~1.35 ms, ~1% steady miss rate PLUS periodic 6-frame
    //    late bursts AND periodic 10-frame game-stutter bursts (svc=30-65 ms, 0 late draws — the
    //    exact pattern that caused 36 false trips/hr under p95>=15ms!) over 10,000 frames
    //    -> ZERO backoffs, ZERO re-probes!
    {
        hexen::vk_contention::Dx12ServiceBackoff bo;
        uint64_t sub = 0, lfb = 0, busy = 0, svc_n = 0;
        double t = 1000.0;
        for (int i = 0; i < 10000; ++i) {
            ++sub;
            ++svc_n;
            const bool stutter10 = (i >= 100) && ((i % 400) < 10); // 10-frame game stutter (svc=35ms, 0 misses)
            const bool burst6 = (i >= 250) && ((i % 600) < 6);     // 6-frame late burst (6/120 = 5% < 9.5%)
            double svc = 1.35;
            if (stutter10) {
                svc = 35.0;
            } else if (burst6) {
                ++lfb;
                svc = 16.0;
            } else if (i % 150 == 149) {
                ++lfb;
                svc = 4.2;
            }
            const bool backed = bo.observe(sub, lfb, busy, svc_n, svc, t);
            check(!backed, "Clair Obscur with game stutters & 6-frame bursts must NEVER false-trip DX12 backoff");
            t += 40.0;
        }
        check(bo.total_backoffs() == 0 && bo.total_reprobes() == 0,
              "Zero backoffs & re-probes on Clair Obscur stutter + burst profile");
    }

    // 1b. Post-shedding KCD II healthy profile (service p50=2.84 ms, p95=5.79 ms, ~16.5% benign
    //     4-6 ms late draws, 0.3% busy skips -> beat Pure Vulkan 7/7 in r37 Step 3): MUST stay
    //     Active with ZERO false backoffs!
    {
        hexen::vk_contention::Dx12ServiceBackoff bo;
        uint64_t sub = 0, lfb = 0, busy = 0, svc_n = 0;
        double t = 1000.0;
        for (int i = 0; i < 3600; ++i) {
            const bool is_late = (i % 6 == 0);   // ~16.7% benign 4-6 ms draws
            const bool is_busy = (i % 300 == 5); // ~0.3% busy skips
            if (is_busy) {
                ++busy;
            } else {
                ++sub;
                ++svc_n;
                if (is_late) ++lfb;
            }
            const bool backed = bo.observe(sub, lfb, busy, svc_n, is_late ? 5.2 : 2.84, t);
            check(!backed, "Post-shedding KCD II (2.84 ms p50, 16.7% benign late draws) must stay Active");
            t += 24.4;
        }
        check(bo.total_backoffs() == 0, "Zero false backoffs on healthy post-shedding KCD II");
    }

    // 2. Truly contended/stalled DX12 compute profile (~35% real miss rate = late_fb + busy_skips):
    //    triggers within ~2.4-3.0 s, holds for 30 s, opens brief ~1.5 s re-probe, backs off to
    //    60 s -> 90 s, keeps cumulative probing duty <= 5%, and clears immediately on Tier-0 load clear.
    {
        hexen::vk_contention::Dx12ServiceBackoff bo;
        uint64_t sub = 0, lfb = 0, busy = 0, svc_n = 0;
        double t = 1000.0;
        int triggered_at = -1;
        for (int i = 0; i < 140; ++i) {
            const bool is_late = (i % 4 == 0);  // 25.0% late draws
            const bool is_busy = (i % 10 == 3); // 10.0% busy skips -> 35.0% total misses (>30% threshold)
            if (is_busy) {
                ++busy;
            } else {
                ++sub;
                ++svc_n;
                if (is_late) ++lfb;
            }
            if (bo.observe(sub, lfb, busy, svc_n, is_late ? 35.0 : 3.1, t)) {
                triggered_at = i;
                break;
            }
            t += 30.0;
        }
        check(triggered_at >= 79 && triggered_at <= 98, "Stalled DX12 profile (35% misses) triggers within ~2.4-3.0 s");
        check(bo.total_backoffs() == 1 && bo.is_backed_off(t + 29000.0), "Stays backed off for full 30 s");
        check(!bo.is_backed_off(t + 30500.0), "First re-probe opens after 30 s");

        // Re-probe #1 fails within <= 1.5 s -> exponential backoff to 60 s
        t += 30500.0;
        const double rp1_start = t;
        bool second_tripped = false;
        for (int i = 0; i < 80; ++i) {
            const bool is_late = (i % 4 == 0);
            const bool is_busy = (i % 10 == 3);
            if (is_busy) { ++busy; } else { ++sub; ++svc_n; if (is_late) ++lfb; }
            if (bo.observe(sub, lfb, busy, svc_n, is_late ? 35.0 : 3.1, t)) {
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
            const bool is_late = (i % 4 == 0);
            const bool is_busy = (i % 10 == 3);
            if (is_busy) { ++busy; } else { ++sub; ++svc_n; if (is_late) ++lfb; }
            if (bo.observe(sub, lfb, busy, svc_n, is_late ? 35.0 : 3.1, t)) {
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
        for (int i = 0; i < 120; ++i) {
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

    // 4. High miss rate alone (fast 3.5 ms service, 33.3% busy+late misses > 30%) triggers backoff.
    {
        hexen::vk_contention::Dx12ServiceBackoff bo;
        uint64_t sub = 0, lfb = 0, busy = 0, svc_n = 0;
        double t = 1000.0;
        bool tripped = false;
        for (int i = 0; i < 120; ++i) {
            if (i % 3 == 0) {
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
        check(tripped && bo.total_backoffs() == 1, "High miss rate (33.3%) triggers backoff even with 3.5 ms service");
    }
}

void test_pace_before_policy() {
    using namespace hexen::vk_contention;

    // 1. Unloaded 60/120 Hz (wait ~0.002 ms): MUST stay OFF with 0 false triggers.
    {
        PaceBeforePolicy pb;
        double t = 1000.0;
        for (int i = 0; i < 400; ++i) {
            const bool active = pb.observe(0.002, false, t);
            check(!active, "Idle 60/120 Hz must keep pace_before OFF");
            t += 16.67;
        }
        check(pb.auto_on_transitions() == 0 && pb.active_frames() == 0, "Zero false triggers at idle");
    }

    // 2. Clair Obscur 25 FPS clustered stutter bursts (6 consecutive 28 ms waits every 180 frames = 3.3%
    //    overall, the exact pattern that flapped w=64 6%/2%): MUST stay strictly OFF with 0 flips!
    {
        PaceBeforePolicy pb;
        double t = 1000.0;
        for (int i = 0; i < 1200; ++i) {
            const bool burst = (i % 180) < 6;
            const double w = burst ? 28.0 : 0.01;
            const bool active = pb.observe(w, false, t);
            check(!active, "Clair Obscur clustered 6-frame stutter bursts must keep pace_before OFF");
            t += 40.0;
        }
        check(pb.auto_on_transitions() == 0 && pb.auto_off_transitions() == 0,
              "Zero flips on Clair Obscur clustered stutter bursts");
    }

    // 3. Moderate sustained WSI backpressure (20% wait>5ms, then easing to 11% inside [8%, 15%] deadband):
    //    engages once after min_enter_frames=120 and holds steady inside hysteresis deadband with 0 flaps.
    {
        PaceBeforePolicy pb;
        double t = 1000.0;
        bool engaged = false;
        for (int i = 0; i < 600; ++i) {
            const double w = engaged
                ? ((i % 9 == 0) ? 18.0 : 0.02)  // ~11.1% inside (8%..15%) deadband
                : ((i % 5 == 0) ? 28.0 : 0.02); // 20% >= 15% enter threshold
            engaged = pb.observe(w, false, t);
            t += 30.0;
        }
        check(engaged, "Sustained 20% WSI wait backpressure must engage pace_before");
        check(pb.auto_on_transitions() == 1 && pb.auto_off_transitions() == 0,
              "Holds steady inside [8%, 15%] hysteresis deadband with zero flapping");
    }

    // 4. KCD II 34 FPS (43-50% wait>5ms) -> engages right after min_enter_frames=120 (~3.5 s), holds
    //    rock-solid with 0 off-flips, then exits cleanly after 5 s dwell + full 240-frame cool window!
    {
        PaceBeforePolicy pb;
        double t = 1000.0;
        int engage_frame = -1;
        for (int i = 0; i < 360; ++i) {
            const double w = (i % 2 == 0) ? 44.0 : 0.05;
            if (pb.observe(w, false, t) && engage_frame < 0) engage_frame = i;
            t += 29.4;
        }
        check(engage_frame >= 119 && engage_frame <= 125, "KCD II engages right after min_enter_frames=120 (~3.5 s)");
        check(pb.active() && pb.auto_on_transitions() == 1 && pb.auto_off_transitions() == 0,
              "KCD II stays locked ON without flapping");

        // Load clears: 0.002 ms waits -> must honor 5 s ON dwell and 240-frame window before cleanly exiting!
        const double t_clear = t;
        bool exited = false;
        double exit_elapsed = 0.0;
        for (int i = 0; i < 600; ++i) {
            const bool active = pb.observe(0.002, false, t);
            if (!active) {
                exited = true;
                exit_elapsed = t - t_clear;
                break;
            }
            t += 16.67;
        }
        check(exited, "Returns to OFF when WSI wait pressure disappears");
        check(exit_elapsed >= 3000.0 && exit_elapsed <= 8000.0, "Clean dwell-bounded exit");
        check(pb.auto_off_transitions() == 1, "Recorded single clean exit");
    }
}

void test_honest_source_fps_with_drops() {
    using namespace hexen::vk_contention;
    // 1. Direct helper checks
    check(std::fabs(honest_source_fps(1000.0 / 45.0, 0) - 45.0) < 0.01, "0 drops at 45 FPS");
    check(std::fabs(honest_source_fps(2.0 * (1000.0 / 45.0), 1) - 45.0) < 0.01, "1 drop at 45 FPS recovers 45 FPS");
    check(std::fabs(honest_source_fps(3.0 * (1000.0 / 60.0), 2) - 60.0) < 0.01, "2 drops at 60 FPS recovers 60 FPS");
    check(honest_source_fps(1500.0, 1) == 0.0, "Pause > 1000 ms is ignored");
    check(honest_source_fps(-5.0, 0) == 0.0, "Negative dt is ignored");

    // 2. 45 FPS game while HexEn captures at 22.5 FPS (1 WGC frame dropped per capture):
    //    Old unadjusted dt=44.44 ms read 22.5 FPS and permanently blocked Tier 2;
    //    honest_source_fps(44.44, 1) recovers 45.0 FPS so Tier 2 engages cleanly!
    {
        Policy pol;
        Decision d{};
        for (int i = 0; i < 30; ++i) {
            const double fps = honest_source_fps(44.444444, 1);
            d = pol.observe(11.6, 1.53, false, fps);
        }
        check(d.tier == Tier::SingleSubmitAndOffload, "45 FPS game with 1 drop/capture enters Tier 2");
        check(std::fabs(d.game_fps_ewma - 45.0) < 0.2, "Gate EWMA tracks honest 45 FPS");
        check(pol.stats().fps_ewma_samples == 30, "Gate FPS sample counter populated");
        check(std::fabs((pol.stats().fps_ewma_sum / double(pol.stats().fps_ewma_samples)) - 45.0) < 0.2,
              "Gate mean FPS matches honest 45 FPS");
    }

    // 3. 28 FPS game with 0 drops still caps strictly at Tier 1.
    {
        Policy pol;
        Decision d{};
        for (int i = 0; i < 30; ++i) {
            const double fps = honest_source_fps(1000.0 / 28.0, 0);
            d = pol.observe(11.6, 1.53, false, fps);
        }
        check(d.tier == Tier::OffloadLift && pol.stats().frames_tier2 == 0,
              "28 FPS game with 0 drops remains strictly capped at Tier 1");
    }
}

void test_flow_shed_hold() {
    using namespace hexen::vk_contention;
    // 1. hold_ms == 0 (default): transparent pass-through, counts every flip accurately.
    {
        FlowShedHold h;
        h.configure(0.0);
        double t = 0.0;
        for (int i = 0; i < 10; ++i) {
            const bool want = (i % 2) == 1;
            const bool out = h.observe(want, t);
            check(out == want, "hold=0 must pass through raw shedding state");
            t += 250.0; // 2 Hz flip
        }
        check(h.switches() == 9, "hold=0 must record all 9 flips");
        check(h.suspended_frames() == 5, "hold=0 must count 5 suspended frames");
    }
    // 2. hold_ms == 2000: suppresses 2 Hz borderline chatter cleanly.
    {
        FlowShedHold h;
        h.configure(2000.0);
        double t = 0.0;
        check(h.observe(false, t) == false, "initial false");
        t += 16.67;
        check(h.observe(true, t) == true, "enter shed immediately");
        check(h.switches() == 1, "1 switch on enter");
        for (int i = 0; i < 60; ++i) { // ~1000 ms of false requests while held
            t += 16.67;
            check(h.observe(false, t) == true, "held true inside 2000 ms window");
        }
        t += 1100.0; // >2000 ms since enter
        check(h.observe(false, t) == false, "exits cleanly once hold window elapses");
        check(h.switches() == 2, "2 total switches across enter + exit");
    }
}

void test_adaptive_dx12_wait() {
    using namespace hexen::vk_contention;
    // 1. Clair Obscur profile (svc p50 ~1.1 ms, p95 ~2.05 ms, 26 FPS):
    //    Starts at 6 ms, decays slowly (-1 ms / 3 s) to 3 ms (2.05 + 0.55 + 0.35 = 2.95 <= 3.0),
    //    and holds steady with 0 rises.
    {
        AdaptiveDx12Wait aw;
        check(aw.current_wait_ms() == 6, "starts at safe 6 ms");
        double t = 0.0;
        uint64_t cap = 6;
        for (int i = 1; i <= 400; ++i) { // ~15.4 s at 26 FPS
            const double svc = (i % 20 == 0) ? 2.05 : 1.15;
            cap = aw.observe(uint64_t(i), svc, 0, t);
            if (i < 48) check(cap == 6, "must not decay before min_samples_decay=48");
            t += 38.46;
        }
        check(cap == 3, "Clair Obscur profile settles cleanly to 3 ms");
        check(aw.decays() == 3 && aw.rises() == 0, "exact 6->5->4->3 slow decay with zero flapping");
    }

    // 2. KCD II live profile (svc p50 ~2.4 ms, p95 jittering 4.94-5.44 ms + rare late draws, 45 FPS):
    //    Must stay locked at max_wait_ms=6 with ZERO rises and ZERO decays (regression test for r40 KCD II flapping!).
    {
        AdaptiveDx12Wait aw;
        double t = 0.0;
        uint64_t late = 0;
        uint64_t cap = 6;
        for (int i = 1; i <= 1400; ++i) { // ~31 s at 45 FPS
            const double hi_p95 = ((i / 120) % 2 == 0) ? 5.44 : 4.94;
            const double svc = (i % 15 == 0) ? hi_p95 : ((i % 5 == 0) ? 3.8 : 2.38);
            if (i % 350 == 0) ++late; // ~0.28% benign late draws
            cap = aw.observe(uint64_t(i), svc, late, t);
            check(cap == 6, "KCD II 4.94-5.44 ms p95 must stay locked at 6 ms");
            t += 22.22;
        }
        check(aw.decays() == 0 && aw.rises() == 0, "zero flapping on live KCD II profile");
    }

    // 3. Isolated single late draw on Clair Obscur does NOT immediately bump, while >=2 late draws
    //    within 2 s bump promptly, cap cleanly at max_wait_ms=6, and decay back to 3 ms when clean.
    {
        AdaptiveDx12Wait aw;
        double t = 0.0;
        uint64_t late = 0;
        for (int i = 1; i <= 400; ++i) { aw.observe(uint64_t(i), 1.8, late, t); t += 38.46; }
        check(aw.current_wait_ms() == 3, "settled at 3 ms before spike");
        // Single isolated late draw is debounced (holds at 3 ms)
        ++late;
        const uint64_t after_one = aw.observe(401, 4.2, late, t);
        check(after_one == 3, "isolated single late draw does not flap cap");
        // Second late draw within 2 s bumps 3 -> 4 ms immediately!
        t += 200.0;
        ++late;
        const uint64_t after_two = aw.observe(402, 4.2, late, t);
        check(after_two == 4, "two late draws within 2 s bump cap 3 -> 4 ms");
        // Repeated extreme late draws saturate at max_wait_ms=6 (never 7 or 8 ms)
        for (int k = 0; k < 12; ++k) {
            t += 100.0;
            ++late;
            aw.observe(uint64_t(403 + k), 12.0, late, t);
        }
        check(aw.current_wait_ms() == 6, "hard ceiling at max_wait_ms=6");
        // Clear spikes and run ~30 s of clean 1.1 ms frames -> must decay back down to 3 ms (or 2 ms)!
        for (int k = 0; k < 800; ++k) {
            t += 38.46;
            aw.observe(uint64_t(415 + k), 1.1, late, t);
        }
        check(aw.current_wait_ms() <= 3, "decays smoothly back to <=3 ms after spikes clear");
    }

    // 4. Boundary jitter around 5<->6 transition (4.15..4.40 ms deadband) does NOT flap!
    {
        AdaptiveDx12Wait aw;
        double t = 0.0;
        // Start clean at 3.80 ms so it decays 6 -> 5 cleanly (3.80 + 0.55 + 0.35 = 4.70 <= 5.0)
        for (int i = 1; i <= 250; ++i) { aw.observe(uint64_t(i), 3.80, 0, t); t += 23.25; }
        check(aw.current_wait_ms() == 5, "3.80 ms p95 decays cleanly to 5 ms");
        const uint64_t d0 = aw.decays(), r0 = aw.rises();
        // Now jitter inside [4.15, 4.40]: below rise threshold (4.45), above decay threshold (4.10)
        for (int i = 251; i <= 600; ++i) {
            aw.observe(uint64_t(i), (i % 2 == 0) ? 4.15 : 4.40, 0, t);
            t += 23.25;
        }
        check(aw.current_wait_ms() == 5 && aw.decays() == d0 && aw.rises() == r0,
              "0.35 ms hysteresis deadband prevents 5 <-> 6 boundary flapping");
    }

    // 5. Invalid / NaN / suspend samples ignored; counter reset handled cleanly.
    {
        AdaptiveDx12Wait aw;
        aw.observe(1, 2.0, 0, 0.0);
        aw.observe(2, std::numeric_limits<double>::quiet_NaN(), 0, 40.0);
        aw.observe(3, -5.0, 0, 80.0);
        aw.observe(4, 900.0, 0, 120.0);
        check(aw.current_wait_ms() == 6, "invalid samples do not perturb cap");
    }
}

void test_draw_late_depth1_policy() {
    using namespace hexen::vk_contention;
    DrawLateDepth1Policy pol;
    check(!pol.want_depth1(), "starts at depth 2");
    for (int i = 0; i < 20; ++i) {
        check(!pol.observe_draw_gpu_ms(1.8), "on-time 1.8 ms draws stay at depth 2");
    }
    check(pol.triggers() == 0, "no triggers on healthy draws");
    // Late 62 ms preempted draw triggers temporary depth-1 hold for 3 clean draws
    check(pol.observe_draw_gpu_ms(62.0), "62 ms draw triggers depth-1 hold");
    check(pol.triggers() == 1 && pol.hold_remaining() == 3, "hold initialized to 3 frames");
    // Borderline 8 ms draw neither re-triggers nor decays hold
    check(pol.observe_draw_gpu_ms(8.0), "8 ms draw keeps hold");
    check(pol.hold_remaining() == 3, "8 ms does not decrement hold");
    // Three clean 1.8 ms draws return cleanly to depth 2
    check(pol.observe_draw_gpu_ms(1.8) && pol.hold_remaining() == 2, "clean 1/3");
    check(pol.observe_draw_gpu_ms(1.8) && pol.hold_remaining() == 1, "clean 2/3");
    check(!pol.observe_draw_gpu_ms(1.8) && pol.hold_remaining() == 0, "clean 3/3 returns to depth 2");
    check(pol.triggers() == 1, "single trigger count across entire episode");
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
    test_pace_before_policy();
    test_honest_source_fps_with_drops();
    test_flow_shed_hold();
    test_adaptive_dx12_wait();
    test_draw_late_depth1_policy();
    std::printf("[vk_contention_policy] ALL TESTS PASSED\n");
    return 0;
}
