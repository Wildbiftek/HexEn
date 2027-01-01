// Unit tests for native/correction_ring.hpp (HexEn r41 Step 2, Candidate A).
#include <cstdio>
#include <cstdlib>
#include "correction_ring.hpp"
#include "late_apex_telemetry.hpp"

using namespace hexen::late_apex;

#define CHECK(cond, msg, ...) do { \
    if (!(cond)) { \
        std::fprintf(stderr, "FAIL [%s:%d]: " msg "\n", __FILE__, __LINE__, ##__VA_ARGS__); \
        return 1; \
    } \
} while (0)

int main() {
    const uint64_t h_uni = hash_fovea_exposure(false, 640, 360, 1.0f, 1.0f, 1000.0f, true, 7);
    const uint64_t h_fov = hash_fovea_exposure(true,  512, 288, 0.6f, 0.6f, 1000.0f, true, 7);
    constexpr uint64_t kBytes = 640ull * 360ull * 8ull * 2ull; // guide + edit RGBA16F

    // 1. Zero-copy ring reuse across 3 consecutive draw slots displaying the same correction version
    {
        CorrectionRing<4> ring;
        bool reused = false;
        int s0 = ring.acquire_write_slot(/*corr_gen=*/10, /*completed_draw=*/0, kBytes, reused);
        CHECK(s0 == 0 && !reused, "first upload must allocate slot 0");
        ring.commit_upload(s0, {10, 100, 1000.0, 1022.0, 0, 1, h_uni, true}, kBytes);

        // Next 2 draws use the exact same corr_gen=10: MUST reuse slot 0 with 0 uploads!
        int s1 = ring.acquire_write_slot(10, 0, kBytes, reused);
        CHECK(s1 == 0 && reused, "second draw with same corr_gen must reuse slot 0");
        int s2 = ring.acquire_write_slot(10, 0, kBytes, reused);
        CHECK(s2 == 0 && reused, "third draw with same corr_gen must reuse slot 0");

        const auto led = ring.ledger();
        CHECK(led.uploads_performed == 1 && led.uploads_reused == 2 &&
              led.bytes_uploaded == kBytes && led.bytes_saved_by_reuse == 2 * kBytes,
              "ledger mismatch: up=%llu reuse=%llu",
              (unsigned long long)led.uploads_performed, (unsigned long long)led.uploads_reused);
        std::printf("[PASS] Zero-copy ring reuse: 1 upload, 2 reuses, saved %.2f MiB\n",
                    double(led.bytes_saved_by_reuse) / (1024.0 * 1024.0));
    }

    // 2. Strict GPU reader fence retirement: NEVER overwrite a slot still pinned by an unretired draw!
    {
        CorrectionRing<4> ring;
        bool reused = false;
        for (int i = 0; i < 4; ++i) {
            int s = ring.acquire_write_slot(uint64_t(i + 1), /*completed=*/0, kBytes, reused);
            CHECK(s == i && !reused, "expected slot %d, got %d", i, s);
            ring.commit_upload(s, {uint64_t(i + 1), uint64_t(i + 1), double(i + 1) * 20.0,
                                   double(i + 1) * 20.0 + 15.0, 0, 1, h_uni, true}, kBytes);
            ring.pin_slot(s, uint64_t(i + 1)); // draw_seq 1..4 in flight
        }
        // All 4 slots pinned (reader draw_seq 1..4), completed_draw_seq = 0 -> MUST return -1!
        int blocked = ring.acquire_write_slot(5, /*completed=*/0, kBytes, reused);
        CHECK(blocked == -1 && !reused && ring.ledger().write_slot_busy_fallbacks == 1,
              "must refuse overwrite when all 4 slots have in-flight readers (got %d)", blocked);

        // Once draw_seq 1 retires (completed=1), slot 0 becomes safe to reuse!
        int free0 = ring.acquire_write_slot(5, /*completed=*/1, kBytes, reused);
        CHECK(free0 == 0 && !reused, "expected slot 0 retired after draw 1 completed, got %d", free0);
        std::printf("[PASS] Strict GPU reader retirement prevents all in-flight overwrites\n");
    }

    // 3. Causal non-future & compatibility selection
    {
        CorrectionRing<4> ring;
        bool reused = false;
        // Slot 0: older valid gen=1 (src=100 ms, h_uni)
        int s = ring.acquire_write_slot(1, 0, kBytes, reused);
        ring.commit_upload(s, {1, 10, 100.0, 120.0, 0, 1, h_uni, true}, kBytes);
        // Slot 1: newer valid gen=2 (src=140 ms, h_uni)
        s = ring.acquire_write_slot(2, 0, kBytes, reused);
        ring.commit_upload(s, {2, 11, 140.0, 160.0, 0, 1, h_uni, true}, kBytes);
        // Slot 2: even newer gen=3 but incompatible fovea_hash (h_fov)
        s = ring.acquire_write_slot(3, 0, kBytes, reused);
        ring.commit_upload(s, {3, 11, 140.0, 161.0, 0, 1, h_fov, true}, kBytes);
        // Slot 3: even newer gen=4 but FUTURE source frame (src=180 ms, seq=12 > draw seq=11!)
        s = ring.acquire_write_slot(4, 0, kBytes, reused);
        ring.commit_upload(s, {4, 12, 180.0, 162.0, 0, 1, h_uni, true}, kBytes);

        DrawSelectRequest req{};
        req.draw_seq = 50;
        req.source_seq = 11;
        req.source_capture_ms = 140.0;
        req.out_gidx = 0;
        req.history_gen = 1;
        req.fovea_hash = h_uni;

        CorrSlotMeta picked{};
        int idx = ring.select_and_pin(req, &picked);
        CHECK(idx == 1 && picked.corr_gen == 2,
              "must select newest compatible non-future gen=2 (slot 1), got slot=%d gen=%llu",
              idx, (unsigned long long)picked.corr_gen);
        CHECK(ring.slot_state(1).last_reader_draw_seq == 50, "selected slot must be pinned to draw_seq=50");
        CHECK(ring.ledger().rejected_incompatible == 1 && ring.ledger().rejected_future_frame == 1,
              "expected 1 incompat + 1 future reject, got %llu / %llu",
              (unsigned long long)ring.ledger().rejected_incompatible,
              (unsigned long long)ring.ledger().rejected_future_frame);

        // invalidate_contents() clears validity while preserving in-flight reader fence pin!
        ring.invalidate_contents();
        CHECK(!ring.slot_state(1).valid && ring.slot_state(1).last_reader_draw_seq == 50,
              "invalidate_contents must preserve reader pin until GPU retires draw_seq=50");
        std::printf("[PASS] Causal non-future, compatibility filtering & resize-safe invalidation verified\n");
    }

    std::printf("[correction_ring_test] ALL TESTS PASSED\n");
    return 0;
}
