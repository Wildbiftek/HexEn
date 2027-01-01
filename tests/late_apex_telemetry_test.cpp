// Unit tests for native/late_apex_telemetry.hpp (HexEn r41 Step 1, Sections 9 & 12).
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include "late_apex_telemetry.hpp"

using namespace hexen::late_apex;

#define CHECK(cond, msg, ...) do { \
    if (!(cond)) { \
        std::fprintf(stderr, "FAIL [%s:%d]: " msg "\n", __FILE__, __LINE__, ##__VA_ARGS__); \
        return 1; \
    } \
} while (0)

int main() {
    const uint64_t h_std = hash_fovea_exposure(false, 640, 360, 1.0f, 1.0f, 1000.0f, true, 7);
    const uint64_t h_fov = hash_fovea_exposure(true,  512, 288, 0.6f, 0.6f, 1000.0f, true, 7);
    CHECK(h_std != h_fov, "fovea hash must separate uniform vs foveated");

    // 1. Disabled tracker must be a pure no-op
    {
        ShadowTracker tr;
        tr.reset(false);
        tr.record_npu_completion({1, 1, 10.0, 32.0, 0, 1, h_std});
        DrawCompleteEvent ev{};
        ev.meta = {1, 2, 52.0, 1, 10.0, 0, 1, h_std};
        ev.cpu_submit_ms = 56.0; ev.gpu_start_ms = 84.0; ev.gpu_end_ms = 85.8; ev.gpu_ts_valid = true;
        tr.record_draw_complete(ev);
        const auto s = tr.summarize();
        CHECK(!s.enabled && s.draws_total == 0 && s.corrections_published == 0, "disabled tracker must record nothing");
    }

    // 2. Simulated Clair Obscur regime (24 FPS / 42 ms period, 28 ms submit->GPU, 22 ms Hexagon V81):
    //    Frame N's OWN correction finishes at t+23.8 ms, BEFORE Adreno starts executing Frame N's draw at t+32.8 ms!
    {
        ShadowTracker tr;
        tr.reset(true);
        for (int i = 1; i <= 40; ++i) {
            const double t_cap = double(i) * 42.0;
            // NPU starts at t_cap + 1.8 ms, finishes at t_cap + 23.8 ms
            tr.record_npu_completion({uint64_t(i), uint64_t(i), t_cap, t_cap + 23.8, 0, 1, h_std});
            if (i >= 2) {
                DrawCompleteEvent ev{};
                ev.meta = {
                    uint64_t(i), uint64_t(i), t_cap,
                    uint64_t(i - 1), double(i - 1) * 42.0, // r40 bound stale Frame N-1!
                    0, 1, h_std
                };
                ev.cpu_submit_ms = t_cap + 4.6;
                ev.gpu_start_ms  = t_cap + 32.8; // 28.2 ms queue residence
                // Inject 4 preempted long draws (10%): recon stretches to 28 ms while flow stays 0.11 ms
                const bool preempt = (i % 10 == 0);
                ev.flow_gpu_ms   = 0.11;
                ev.recon_gpu_ms  = preempt ? 28.0 : 1.50;
                ev.gpu_end_ms    = ev.gpu_start_ms + (preempt ? 28.2 : 1.75);
                ev.gpu_ts_valid  = true;
                tr.record_draw_complete(ev);
            }
        }
        const auto s = tr.summarize();
        CHECK(s.draws_with_gpu_ts == 39, "expected 39 draws, got %llu", (unsigned long long)s.draws_with_gpu_ts);
        CHECK(s.hit_rate_oracle_pct > 99.0 && s.hit_rate_feasible_pct > 99.0,
              "Clair regime must show ~100%% late-selection hit rate (got %.1f / %.1f)",
              s.hit_rate_oracle_pct, s.hit_rate_feasible_pct);
        CHECK(s.own_frame_hit_feasible_pct > 99.0,
              "Clair regime must detect own-frame zero-age hits (got %.1f%%)", s.own_frame_hit_feasible_pct);
        CHECK(std::fabs(s.base_age_p50_ms - 42.0) < 0.5 && s.feasible_age_p50_ms < 0.5,
              "Clair age must drop 42 -> 0 ms (got %.1f -> %.1f)", s.base_age_p50_ms, s.feasible_age_p50_ms);
        CHECK(s.long_draws_over_10ms == 4 && s.recon_preempted_count == 4 && s.flow_stalled_count == 0,
              "expected 4 recon-preempted draws, got long=%llu preempt=%llu flow=%llu",
              (unsigned long long)s.long_draws_over_10ms, (unsigned long long)s.recon_preempted_count,
              (unsigned long long)s.flow_stalled_count);
        std::printf("[PASS] Clair Obscur regime: hit=%.1f%% ownFrame=%.1f%% age %.1f->%.1fms preempt=%llu\n",
                    s.hit_rate_feasible_pct, s.own_frame_hit_feasible_pct,
                    s.base_age_p50_ms, s.feasible_age_p50_ms, (unsigned long long)s.recon_preempted_count);
    }

    // 3. Strict compatibility & causal non-future rejection test:
    //    - Mismatched out_gidx / history_gen / fovea_hash MUST be rejected
    //    - Future-frame correction (source_capture_ms > draw.source_capture_ms) MUST be rejected
    //    - Oracle vs feasible margin boundary (gpu_start - 0.5 ms hits oracle ONLY, not feasible!)
    {
        ShadowTracker tr;
        tr.reset(true);
        // Selected gen=1 (src=100.0). Draw is for frame src=140.0, submit=144.0, gpu_start=164.0.
        tr.record_npu_completion({1, 1, 100.0, 120.0, 0, 1, h_std});
        // Bad #1: incompatible fovea hash
        tr.record_npu_completion({2, 2, 140.0, 150.0, 0, 1, h_fov});
        // Bad #2: incompatible history_gen
        tr.record_npu_completion({3, 2, 140.0, 151.0, 0, 2, h_std});
        // Bad #3: incompatible out_gidx
        tr.record_npu_completion({4, 2, 140.0, 152.0, 1, 1, h_std});
        // Bad #4: FUTURE source frame (src=160.0 > draw src=140.0!)
        tr.record_npu_completion({5, 3, 160.0, 155.0, 0, 1, h_std});

        DrawCompleteEvent ev{};
        ev.meta = {10, 2, 140.0, 1, 100.0, 0, 1, h_std};
        ev.cpu_submit_ms = 144.0; ev.gpu_start_ms = 164.0; ev.gpu_end_ms = 165.8;
        ev.flow_gpu_ms = 0.1; ev.recon_gpu_ms = 1.6; ev.gpu_ts_valid = true;
        tr.record_draw_complete(ev);

        auto s = tr.summarize();
        CHECK(s.draws_with_newer_oracle == 0 && s.draws_with_newer_feasible == 0,
              "incompatible & future corrections must NEVER count as hits!");
        CHECK(s.rejected_incompatible_count == 3 && s.rejected_future_frame_count == 1,
              "expected 3 incompat + 1 future rejected, got %llu / %llu",
              (unsigned long long)s.rejected_incompatible_count, (unsigned long long)s.rejected_future_frame_count);

        // Now add a valid compatible correction completing at gpu_start - 0.5 ms (163.5):
        // must hit ORACLE, must NOT hit FEASIBLE (1.5 ms margin)!
        tr.record_npu_completion({6, 2, 140.0, 163.5, 0, 1, h_std});
        tr.record_draw_complete(ev);
        s = tr.summarize();
        CHECK(s.draws_with_newer_oracle == 1 && s.draws_with_newer_feasible == 0,
              "margin boundary must split oracle (1) vs feasible (0), got %llu / %llu",
              (unsigned long long)s.draws_with_newer_oracle, (unsigned long long)s.draws_with_newer_feasible);
        std::printf("[PASS] Compatibility, non-future & 1.5 ms feasibility margin verified\n");
    }

    // 4. Superseded / unused inference tracking
    {
        ShadowTracker tr;
        tr.reset(true);
        // Publish 10 corrections; only even ones get displayed by draws
        for (int i = 1; i <= 10; ++i) {
            tr.record_npu_completion({uint64_t(i), uint64_t(i), double(i) * 20.0, double(i) * 20.0 + 14.0, 0, 1, h_std});
            if (i % 2 == 0) {
                DrawCompleteEvent ev{};
                ev.meta = {uint64_t(i), uint64_t(i), double(i) * 20.0, uint64_t(i), double(i) * 20.0, 0, 1, h_std};
                ev.cpu_submit_ms = double(i) * 20.0 + 15.0;
                ev.gpu_start_ms = ev.cpu_submit_ms + 5.0;
                ev.gpu_end_ms = ev.gpu_start_ms + 1.5;
                ev.gpu_ts_valid = true;
                tr.record_draw_complete(ev);
            }
        }
        const auto s = tr.summarize();
        CHECK(s.corrections_published == 10 && s.corrections_displayed == 5 && s.corrections_superseded_unused >= 3,
              "expected unused inference detection (pub=%llu disp=%llu unused=%llu)",
              (unsigned long long)s.corrections_published, (unsigned long long)s.corrections_displayed,
              (unsigned long long)s.corrections_superseded_unused);
        CHECK(s.unused_inference_pct >= 30.0, "expected >=30%% unused inference, got %.1f%%", s.unused_inference_pct);
        std::printf("[PASS] Superseded unused inference tracking: pub=%llu disp=%llu unused=%llu (%.1f%%)\n",
                    (unsigned long long)s.corrections_published, (unsigned long long)s.corrections_displayed,
                    (unsigned long long)s.corrections_superseded_unused, s.unused_inference_pct);
    }

    std::printf("[late_apex_telemetry_test] ALL TESTS PASSED\n");
    return 0;
}
