// Unit tests for native/late_apex_policy.hpp (HexEn r41 Step 2, Candidates B + D).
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

int main() {
    // 1. Off and Shadow modes MUST always return 0 ms wait
    {
        LateApexPolicy p;
        PolicyConfig cfg{};
        cfg.mode = Mode::Off;
        p.configure(cfg);
        PolicyInputs in{104.6, 100.0, true, 101.8, 22.0, 28.0, 42.0, 42.0};
        CHECK(p.decide(in).wait_budget_ms == 0.0, "Off mode must never wait");
        cfg.mode = Mode::Shadow;
        p.configure(cfg);
        CHECK(p.decide(in).wait_budget_ms == 0.0, "Shadow mode must never wait");
    }

    // 2. Idle / light-load GPU (60 & 120 FPS, queue wait 0.5..1.5 ms): MUST always return 0 ms!
    {
        LateApexPolicy p;
        PolicyConfig cfg{};
        cfg.mode = Mode::Deferred;
        p.configure(cfg);
        for (int i = 0; i < 30; ++i) {
            const double cap = double(i) * 16.67;
            PolicyInputs in{cap + 2.0, cap, true, cap + 1.0, 14.5, 0.8, 16.67, 16.67};
            const auto d = p.decide(in);
            CHECK(d.wait_budget_ms == 0.0, "light-load GPU must not wait (got %.2f ms)", d.wait_budget_ms);
        }
        CHECK(p.stats().skips_light_gpu == 30, "expected 30 light-GPU skips");
        std::printf("[PASS] Light-load 60/120 FPS GPU stays strictly at 0.0 ms wait\n");
    }

    // 3. Clair Obscur regime (42 ms cadence, 28 ms queue wait, 22 ms uni / 14.5 ms fov NPU):
    //    MUST open a safe window that catches Frame N's OWN zero-age correction!
    {
        LateApexPolicy p;
        PolicyConfig cfg{};
        cfg.mode = Mode::Deferred;
        p.configure(cfg);
        for (double npu_ms : {14.5, 21.5}) {
            p.reset();
            PolicyInputs in{104.6, 100.0, true, 101.8, npu_ms, 28.2, 42.0, 42.0};
            const auto d = p.decide(in);
            const double needed = (npu_ms - 2.8); // remaining time until NPU finishes
            CHECK(d.wait_budget_ms >= needed && d.wait_budget_ms <= cfg.max_budget_ms,
                  "Clair regime (npu=%.1f) budget=%.2f ms must cover needed=%.2f ms",
                  npu_ms, d.wait_budget_ms, needed);
            p.observe_outcome(true, true, needed, 104.6 + needed);
            CHECK(p.stats().own_frame_catches == 1 && p.stats().hit_rate_pct() > 99.0,
                  "own-frame catch tracking failed");
        }
        std::printf("[PASS] Clair Obscur regime opens bounded window covering both 1x_512 and 1x_640\n");
    }

    // 4. KCD II regime (20 ms cadence, 8 ms queue wait, 22 ms NPU):
    //    - When Hexagon just started (rem ~ 21 ms >> 4 ms queue slack): MUST skip (0 ms wasted)!
    //    - When Hexagon is 3 ms from finishing Frame N-1: MUST wait ~4 ms and catch it!
    {
        LateApexPolicy p;
        PolicyConfig cfg{};
        cfg.mode = Mode::Deferred;
        p.configure(cfg);
        // Case A: Hexagon just started 1 ms ago -> rem ~ 23.5 ms > safe_window (~4 ms) -> SKIP!
        PolicyInputs far_in{206.0, 200.0, true, 205.0, 22.0, 8.0, 20.0, 40.0};
        const auto d_far = p.decide(far_in);
        CHECK(d_far.wait_budget_ms == 0.0 && p.stats().skips_eta_too_far == 1,
              "must skip waiting when NPU ETA far exceeds safe window (got %.2f ms)", d_far.wait_budget_ms);

        // Case B: Hexagon started 21 ms ago -> rem ~ 3.5 ms <= safe_window (~4 ms) -> WAIT!
        PolicyInputs close_in{226.0, 220.0, true, 205.0, 22.0, 8.0, 20.0, 40.0};
        const auto d_close = p.decide(close_in);
        CHECK(d_close.wait_budget_ms >= 3.0 && d_close.wait_budget_ms <= 5.0,
              "must wait cleanly when NPU is close to finishing (got %.2f ms)", d_close.wait_budget_ms);
        std::printf("[PASS] KCD II regime skips far-ETA (0 ms) and catches close-ETA (%.2f ms)\n",
                    d_close.wait_budget_ms);
    }

    // 5. Already-fresh correction (< 4 ms age) skips cleanly
    {
        LateApexPolicy p;
        PolicyConfig cfg{};
        cfg.mode = Mode::Deferred;
        p.configure(cfg);
        PolicyInputs in{104.6, 100.0, true, 101.8, 14.5, 28.0, 42.0, 1.5};
        CHECK(p.decide(in).wait_budget_ms == 0.0 && p.stats().skips_already_fresh == 1,
              "already-fresh correction must skip waiting");
    }

    // 6. Auto-backoff guard trips after 60 misses and recovers after 15 s
    {
        LateApexPolicy p;
        PolicyConfig cfg{};
        cfg.mode = Mode::Deferred;
        cfg.backoff_window = 20;
        cfg.backoff_duration_ms = 15000.0;
        p.configure(cfg);
        double t = 1000.0;
        for (int i = 0; i < 20; ++i) {
            PolicyInputs in{t + 4.0, t, true, t + 1.0, 14.5, 28.0, 42.0, 42.0};
            const auto d = p.decide(in);
            CHECK(d.wait_budget_ms > 0.0, "should attempt before backoff trips");
            p.observe_outcome(false, false, d.wait_budget_ms, t + 20.0);
            t += 42.0;
        }
        CHECK(p.stats().backoff_trips == 1, "expected 1 backoff trip after 20/20 timeouts");
        // Immediately during backoff -> MUST skip!
        PolicyInputs in_bo{t + 4.0, t, true, t + 1.0, 14.5, 28.0, 42.0, 42.0};
        CHECK(p.decide(in_bo).wait_budget_ms == 0.0 && p.stats().skips_backoff == 1,
              "must skip during active backoff");
        // After 16 s -> MUST re-probe!
        t += 16000.0;
        PolicyInputs in_re{t + 4.0, t, true, t + 1.0, 14.5, 28.0, 42.0, 42.0};
        CHECK(p.decide(in_re).wait_budget_ms > 0.0, "must re-probe after backoff expires");
        std::printf("[PASS] Auto-backoff tripped cleanly and re-probed after cooldown\n");
    }

    std::printf("[late_apex_policy_test] ALL TESTS PASSED\n");
    return 0;
}
