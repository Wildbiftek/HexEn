// Unit tests for native/late_apex_policy.hpp (HexEn r41 Step 2e, Unwaited Anchor + Absorption Guard).
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include "late_apex_policy.hpp"

using namespace hexen::late_apex;

#define CHECK(cond, msg, ...) do { \
    if (!(cond)) { \
        std::fprintf(stderr, "FAIL [%s:%d]: " msg "\n", __FILE__, __LINE__, ##__VA_ARGS__); \
        return 1; \
    } \
} while (0)

static void seed_unwaited(LateApexPolicy& p, int n, double s2g_ms, double t0 = 0.0) {
    for (int i = 0; i < n; ++i) {
        p.observe_retired_draw(s2g_ms, 0.0, t0 + double(i) * 20.0);
    }
}

int main() {
    // 1. Off and Shadow modes MUST always return 0 ms wait
    {
        LateApexPolicy p;
        PolicyConfig cfg{};
        cfg.mode = Mode::Off;
        p.configure(cfg);
        seed_unwaited(p, 24, 28.0);
        PolicyInputs in{104.6, 100.0, true, 101.8, 22.0, 42.0, 0, 42.0};
        CHECK(p.decide(in).wait_budget_ms == 0.0, "Off mode must never wait");
        cfg.mode = Mode::Shadow;
        p.configure(cfg);
        seed_unwaited(p, 24, 28.0);
        CHECK(p.decide(in).wait_budget_ms == 0.0, "Shadow mode must never wait");
    }

    // 2. Idle / light-load GPU (60 & 120 FPS, unwaited s2g 0.8 ms): MUST always return 0 ms!
    {
        LateApexPolicy p;
        PolicyConfig cfg{};
        cfg.mode = Mode::Deferred;
        p.configure(cfg);
        seed_unwaited(p, 24, 0.8);
        for (int i = 0; i < 30; ++i) {
            const double cap = double(i) * 16.67;
            PolicyInputs in{cap + 2.0, cap, true, cap + 1.0, 14.5, 16.67, 0, 16.67};
            const auto d = p.decide(in);
            CHECK(d.wait_budget_ms == 0.0, "light-load GPU must not wait (got %.2f ms)", d.wait_budget_ms);
            p.observe_retired_draw(0.8, 0.0, cap + 10.0);
        }
        CHECK(p.stats().skips_light_gpu == 30, "expected 30 light-GPU skips");
        std::printf("[PASS] Light-load 60/120 FPS GPU stays strictly at 0.0 ms wait\n");
    }

    // 3. Clair Obscur regime (42 ms cadence, 28-30 ms unwaited s2g, Possibility-1 holds):
    //    MUST sustain steady-state waiting across 60 frames with ZERO absorption backoff AND
    //    ZERO ping-pong, and handle 1x_640 25.5 ms tail spike!
    {
        LateApexPolicy p;
        PolicyConfig cfg{};
        cfg.mode = Mode::Deferred;
        p.configure(cfg);
        for (double npu_ms : {14.5, 22.0}) {
            p.reset();
            // Seed bimodal UE5 Clair Obscur unwaited distribution (~35% at 9 ms, ~65% at 28-33 ms -> p50=28, p60=30.5)
            for (int i = 0; i < 24; ++i) {
                const double s2g = (i % 3 == 0) ? 9.0 : (28.0 + double(i % 5));
                p.observe_retired_draw(s2g, 0.0, double(i) * 42.0);
            }
            for (int f = 0; f < 60; ++f) {
                const double cap = 2000.0 + double(f) * 42.0;
                PolicyInputs in{cap + 4.6, cap, true, cap + 1.8, npu_ms, 42.0, 0, 42.0};
                const auto d = p.decide(in);
                const double needed = (npu_ms - 2.8);
                CHECK(d.wait_budget_ms >= needed && d.wait_budget_ms <= cfg.max_budget_ms,
                      "Clair steady-state f=%d (npu=%.1f) failed! budget=%.2f < needed=%.2f reason=%s",
                      f, npu_ms, d.wait_budget_ms, needed, d.reason);
                p.observe_outcome(true, true, needed, cap + 4.6 + needed);
                // Possibility-1: waiting 'needed' ms shrinks raw s2g from ~29 ms down to (29 - needed) ms!
                p.observe_retired_draw(std::max(3.0, 29.0 - needed), needed, cap + 35.0);
            }
            CHECK(p.stats().own_frame_catches == 60 && p.stats().absorption_backoffs == 0 && p.stats().backoff_trips == 0,
                  "expected 60/60 steady-state own-frame catches with 0 backoffs");
        }
        // Tail spike check: 1x_640 22.5 ms QNN + 3.0 ms decode = 25.5 ms must not clip even under
        // 120 Hz vsync-quantized {33.33, 41.67} ms intervals (~26 FPS -> 38.0 ms true mean, 33.33 median)!
        p.reset();
        for (int i = 0; i < 24; ++i) {
            const double s2g = (i % 3 == 0) ? 9.0 : (28.5 + double(i % 4));
            p.observe_retired_draw(s2g, 0.0, double(i) * 38.0);
        }
        // Feed 15 quantized 120 Hz intervals: 8x 33.33 ms + 7x 41.67 ms (median=33.33, trimmed_mean=37.18 ms)
        for (int i = 0; i < 15; ++i) {
            const double qcad = (i % 2 == 0) ? 33.333 : 41.667;
            PolicyInputs qin{2000.0 + double(i) * 38.0 + 4.6, 2000.0 + double(i) * 38.0,
                             false, 0.0, 22.5, qcad, 0, 38.0, false};
            p.decide(qin);
        }
        PolicyInputs spike_in{3104.6, 3100.0, true, 3101.8, 22.5, 41.667, 0, 38.0, false};
        const auto d_spike = p.decide(spike_in);
        CHECK(d_spike.wait_budget_ms >= 25.5 && d_spike.wait_budget_ms <= cfg.max_budget_ms,
              "1x_640 tail spike under 120Hz quantized cadence must not clip below 25.5 ms (got %.2f ms, cad=%.2f)",
              d_spike.wait_budget_ms, p.stats().cadence_ema_ms);
        // Deep-queue reserve polish check: anchor=26.3 ms (p50>=14) uses 1.5 ms reserve -> queue_slack=24.8 ms!
        p.reset();
        seed_unwaited(p, 24, 26.3);
        PolicyInputs deep_in{4104.6, 4100.0, true, 4101.8, 22.5, 40.0, 0, 40.0, false};
        const auto d_deep = p.decide(deep_in);
        CHECK(d_deep.queue_slack_ms >= 24.7 && d_deep.wait_budget_ms >= 24.7,
              "deep-queue 1.5 ms reserve must grant >= 24.7 ms at anchor=26.3 (got slack=%.2f budget=%.2f)",
              d_deep.queue_slack_ms, d_deep.wait_budget_ms);
        std::printf("[PASS] Clair Obscur steady-state 60/60 + 120Hz quantized tail spike (cad=%.2f, budget=%.2f ms) + deep reserve (slack=%.2f ms)\n",
                    p.stats().cadence_ema_ms, d_spike.wait_budget_ms, d_deep.queue_slack_ms);
    }

    // 4. KCD II regime (21.8 ms cadence, 7.6 ms unwaited s2g with 12% 35 ms spikes, and active WSI pacing):
    //    - Shallow 7.6 ms queue (< 10 ms min_unwaited_s2g_ms): skips cleanly (0.0 ms) from frame 1!
    //    - Active pace_before_active (swapchain fifo_wait2 backpressure): skips cleanly (0.0 ms) even with deep s2g!
    //    - Mid-deep 12 ms non-absorbing GPU (waited s2g stays 12.5 ms >= unwaited 12 ms):
    //      Absorption Guard MUST trip backoff within 16 waited draws!
    {
        LateApexPolicy p;
        PolicyConfig cfg{};
        cfg.mode = Mode::Deferred;
        p.configure(cfg);
        for (int i = 0; i < 24; ++i) {
            const double s2g = (i % 8 == 0) ? 35.0 : ((i % 2 == 0) ? 7.6 : 5.4);
            p.observe_retired_draw(s2g, 0.0, double(i) * 21.8);
        }
        PolicyInputs kcd_in{206.0, 200.0, true, 195.0, 14.5, 21.8, 0, 40.0, false};
        const auto d_kcd = p.decide(kcd_in);
        CHECK(d_kcd.wait_budget_ms == 0.0 && p.stats().skips_light_gpu == 1,
              "KCD II 7.6 ms shallow queue must skip cleanly (got budget=%.2f)", d_kcd.wait_budget_ms);

        // Active WSI pace_before_capture must ALWAYS skip even on deep GPU queue!
        p.reset();
        seed_unwaited(p, 24, 28.0);
        PolicyInputs wsi_in{206.0, 200.0, true, 201.8, 14.5, 40.0, 0, 40.0, true};
        CHECK(p.decide(wsi_in).wait_budget_ms == 0.0 && p.stats().skips_wsi_paced == 1,
              "Active WSI pace_before_capture must skip Late Apex waiting");

        // Mid-deep 12 ms non-absorbing engine -> 32-frame Absorption Guard trips!
        p.reset();
        seed_unwaited(p, 24, 12.0);
        double t = 1000.0;
        for (int i = 0; i < 32; ++i) {
            PolicyInputs close_in{t + 4.0, t, true, t - 8.0, 14.5, 25.0, 0, 40.0, false};
            const auto d = p.decide(close_in);
            CHECK(d.wait_budget_ms > 0.0 && d.wait_budget_ms <= 9.5,
                  "12 ms queue wait must stay bounded <= 9.5 ms (got %.2f ms)", d.wait_budget_ms);
            p.observe_outcome(true, false, 6.0, t + 10.0);
            p.observe_retired_draw(12.2, 6.0, t + 20.0); // NON-ABSORBING! s2g did NOT shrink!
            t += 25.0;
        }
        CHECK(p.stats().absorption_backoffs == 1, "Possibility-1 Absorption Guard MUST trip within 32 draws!");
        PolicyInputs post_bo{t + 4.0, t, true, t - 8.0, 14.5, 25.0, 0, 40.0, false};
        CHECK(p.decide(post_bo).wait_budget_ms == 0.0 && p.stats().skips_backoff == 1,
              "Must hold 0.0 ms during absorption backoff");
        std::printf("[PASS] KCD II shallow-queue skip, WSI pace-before gate, and 32-draw Absorption Guard passed\n");
    }

    // 5. WGC Drop-Rate Guard trips within 16 waited frames if > 12% drop WGC
    {
        LateApexPolicy p;
        PolicyConfig cfg{};
        cfg.mode = Mode::Deferred;
        p.configure(cfg);
        seed_unwaited(p, 24, 28.0);
        double t = 2000.0;
        for (int i = 0; i < 17; ++i) {
            PolicyInputs in{t + 4.0, t, true, t + 1.0, 14.5, 40.0, (i > 0 && i % 4 == 0) ? 1ull : 0ull, 40.0, false};
            const auto d = p.decide(in);
            if (d.wait_budget_ms > 0.0) {
                p.observe_outcome(true, true, 14.0, t + 18.0);
                p.observe_retired_draw(14.0, 14.0, t + 32.0);
            }
            t += 40.0;
        }
        CHECK(p.stats().drop_backoffs == 1, "WGC Drop-Rate Guard MUST trip when 25%% of waited frames drop WGC");
        std::printf("[PASS] WGC Drop-Rate Guard tripped cleanly in 16 draws at 25%% drop rate\n");
    }

    // 6. Heavy -> Light Load transition (pause menu / 120 FPS): dry-floor recalibrates to 0.0 ms fast!
    {
        LateApexPolicy p;
        PolicyConfig cfg{};
        cfg.mode = Mode::Deferred;
        p.configure(cfg);
        seed_unwaited(p, 24, 28.0);
        double t = 3000.0;
        // 8 consecutive dry waited draws (s2g = 0.6 ms) trigger immediate 12-frame recalibration burst!
        for (int i = 0; i < 8; ++i) {
            p.observe_retired_draw(0.6, 15.0, t);
            t += 16.67;
        }
        int zero_waits = 0;
        for (int i = 0; i < 16; ++i) {
            PolicyInputs in{t + 2.0, t, true, t + 1.0, 14.5, 16.67, 0, 16.67};
            const auto d = p.decide(in);
            if (d.wait_budget_ms == 0.0) ++zero_waits;
            p.observe_retired_draw(0.6, 0.0, t + 4.0);
            t += 16.67;
        }
        CHECK(zero_waits >= 12, "Dry-floor recalibration must hold 0.0 ms during transition (got %d)", zero_waits);
        std::printf("[PASS] Heavy->Light GPU transition recalibrated via dry-floor guard (%d/16 zero-wait frames)\n", zero_waits);
    }

    // 7. Auto-backoff guard trips on low hit rate (< 25%) and recovers after cooldown
    {
        LateApexPolicy p;
        PolicyConfig cfg{};
        cfg.mode = Mode::Deferred;
        cfg.backoff_window = 20;
        cfg.backoff_duration_ms = 15000.0;
        p.configure(cfg);
        seed_unwaited(p, 24, 28.0);
        double t = 5000.0;
        for (int i = 0; i < 20; ++i) {
            PolicyInputs in{t + 4.0, t, true, t + 1.0, 14.5, 42.0, 0, 42.0};
            const auto d = p.decide(in);
            CHECK(d.wait_budget_ms > 0.0, "should attempt before backoff trips");
            p.observe_outcome(false, false, d.wait_budget_ms, t + 20.0);
            t += 42.0;
        }
        CHECK(p.stats().backoff_trips == 1, "expected 1 backoff trip after 20/20 timeouts");
        PolicyInputs in_bo{t + 4.0, t, true, t + 1.0, 14.5, 42.0, 0, 42.0};
        CHECK(p.decide(in_bo).wait_budget_ms == 0.0 && p.stats().skips_backoff == 1,
              "must skip during active backoff");
        t += 16000.0;
        // First recal_burst_frames frames after backoff re-probe unwaited truth, then waiting resumes!
        for (uint32_t k = 0; k < cfg.recal_burst_frames; ++k) {
            PolicyInputs in_rc{t + 4.0, t, true, t + 1.0, 14.5, 42.0, 0, 42.0};
            CHECK(p.decide(in_rc).wait_budget_ms == 0.0, "recal burst must be unwaited");
            p.observe_retired_draw(28.0, 0.0, t + 30.0);
            t += 42.0;
        }
        PolicyInputs in_re{t + 4.0, t, true, t + 1.0, 14.5, 42.0, 0, 42.0};
        CHECK(p.decide(in_re).wait_budget_ms > 0.0, "must re-engage cleanly after recal burst");
        std::printf("[PASS] Hit-rate backoff + post-cooldown unwaited recalibration passed\n");
    }

    // 8. r43 Step 2e: Whole-path mean net-cost guard (wait + s2g + gpu_exec) + bimodal probe stability
    {
        LateApexPolicy p;
        PolicyConfig cfg{};
        cfg.mode = Mode::Deferred;
        cfg.use_whole_path_net_guard = true;
        cfg.max_net_cost_ms = 3.0;
        cfg.probe_burst_frames = 12;
        p.configure(cfg);

        // Seed bimodal Clair Obscur unwaited distribution: 36% short (s2g=8 ms, gpu=2 ms -> total 10 ms),
        // 64% long (s2g=30 ms, gpu=6 ms -> total 36 ms). Mean unwaited whole-path = 26.6 ms.
        for (int i = 0; i < 32; ++i) {
            const bool is_short = (i % 3 == 0);
            p.observe_retired_draw(is_short ? 8.0 : 30.0, 0.0, double(i) * 40.0, is_short ? 2.0 : 6.0);
        }
        const double uw_mean = p.stats().unwaited_total_mean_ms;
        CHECK(uw_mean > 24.0 && uw_mean < 30.0, "expected bimodal unwaited mean ~27 ms (got %.2f)", uw_mean);

        // Case A: Good absorption (net added picture delay = +1.8 ms <= 3.0 ms) -> MUST NOT trip!
        double t = 2000.0;
        for (int i = 0; i < 32; ++i) {
            const bool is_short = (i % 3 == 0);
            const double la_w = is_short ? 5.0 : 14.0;
            const double s2g_w = is_short ? 5.0 : 16.0;
            const double gpu_w = 2.0; // preemption avoided!
            p.observe_retired_draw(s2g_w, la_w, t, gpu_w);
            t += 40.0;
        }
        CHECK(p.stats().net_cost_backoffs == 0 && p.stats().backoff_trips == 0,
              "whole-path net guard must NOT trip when net_cost <= 3.0 ms (got %.2f ms, bo=%llu)",
              p.stats().last_net_cost_ms, (unsigned long long)p.stats().net_cost_backoffs);

        // Case B: Poor absorption on short-queue frames (unfiltered 14 ms wait adds +5.5 ms net > 3.0 ms) -> MUST trip!
        for (int i = 0; i < 32; ++i) {
            const bool is_short = (i % 3 == 0);
            const double la_w = 14.0;
            const double s2g_w = is_short ? 8.0 : 21.0;
            const double gpu_w = 2.5;
            p.observe_retired_draw(s2g_w, la_w, t, gpu_w);
            t += 40.0;
        }
        CHECK(p.stats().net_cost_backoffs == 1 && p.stats().backoff_trips == 1,
              "whole-path net guard MUST trip when net_cost > 3.0 ms (got %.2f ms, bo=%llu)",
              p.stats().last_net_cost_ms, (unsigned long long)p.stats().net_cost_backoffs);
        std::printf("[PASS] r43 Step 2e whole-path mean net-cost guard (uw=%.2f, net=%.2f ms, bo=1) passed\n",
                    uw_mean, p.stats().last_net_cost_ms);
    }

    std::printf("[late_apex_policy_test] ALL TESTS PASSED\n");
    return 0;
}
