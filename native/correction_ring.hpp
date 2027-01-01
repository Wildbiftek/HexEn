#pragma once
// HexEn r41 Late Apex — Versioned Immutable Correction Ring (Candidate A, Section 10).
//
// Portable C++20 ownership & selection manager for a bounded N-slot (default 4-slot) immutable
// GPU correction resource ring. Decouples GPU correction storage from the 3-slot draw ring so:
//   1. A correction displayed across 2-3 frames is uploaded ONCE into an immutable slot and reused
//      across draw slots with ZERO redundant vkCopyMemoryToImage / upload copies.
//   2. Producer uploads target ONLY a retired slot (last_reader_draw_seq <= completed_draw_seq),
//      strictly guaranteeing ZERO in-flight GPU readers during host or transfer writes.
//   3. Consumer draws select the freshest strictly compatible slot (matching out_gidx, history_gen,
//      and fovea_exposure_hash, AND source_capture_ms <= draw.source_capture_ms + 0.5 ms so a future
//      source frame's correction can NEVER be applied to an earlier drawn frame!).
//   4. Tracks a live memory-traffic ledger (uploads, ring reuses, bytes uploaded vs saved).

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace hexen::late_apex {

struct CorrSlotMeta {
    uint64_t corr_gen = 0;            // Monotonically increasing correction version
    uint64_t source_seq = 0;          // Source capture ordinal (0 if timestamp-only)
    double source_capture_ms = 0.0;   // Wall ms when source frame was captured
    double npu_done_ms = 0.0;         // Wall ms when Hexagon V81 finished
    int out_gidx = -1;                // Output grid / preset index
    uint64_t history_gen = 0;         // Target / model / cut generation
    uint64_t fovea_hash = 0;          // Visual compatibility hash (foveation + exposure + HDR)
    bool has_guide = false;           // True if guide texture is populated in this slot
};

struct DrawSelectRequest {
    uint64_t draw_seq = 0;            // Monotonic draw submit sequence that will read the selected slot
    uint64_t source_seq = 0;          // Drawn frame capture ordinal (0 if timestamp-only)
    double source_capture_ms = 0.0;   // Drawn frame capture wall ms
    int out_gidx = -1;
    uint64_t history_gen = 0;
    uint64_t fovea_hash = 0;
    uint64_t preferred_corr_gen = 0;  // Optional exact version requested by legacy caller (0 = pick newest compatible)
};

struct RingLedger {
    uint64_t uploads_performed = 0;
    uint64_t uploads_reused = 0;
    uint64_t write_slot_busy_fallbacks = 0;
    uint64_t bytes_uploaded = 0;
    uint64_t bytes_saved_by_reuse = 0;
    uint64_t selects_ok = 0;
    uint64_t selects_miss = 0;
    uint64_t rejected_incompatible = 0;
    uint64_t rejected_future_frame = 0;
};

template <size_t kSlots = 4>
class CorrectionRing {
public:
    static_assert(kSlots >= 2 && kSlots <= 8, "CorrectionRing requires 2..8 slots");
    static constexpr size_t kSlotCount = kSlots;
    static constexpr double kFutureTolMs = 0.5;

    struct SlotState {
        bool valid = false;
        CorrSlotMeta meta{};
        uint64_t last_reader_draw_seq = 0; // Highest draw_seq pinned as a GPU reader of this slot
        uint64_t publish_order = 0;        // LRU tie-breaker for choosing oldest retired write slot
    };

    void reset() {
        for (auto& s : slots_) s = {};
        publish_counter_ = 0;
        ledger_ = {};
    }

    // Look up whether `corr_gen` is ALREADY resident & immutable in the ring.
    // Returns slot index [0..kSlots-1] or -1 if not present.
    int find_resident(uint64_t corr_gen) const noexcept {
        if (corr_gen == 0) return -1;
        for (size_t i = 0; i < kSlots; ++i) {
            if (slots_[i].valid && slots_[i].meta.corr_gen == corr_gen) {
                return int(i);
            }
        }
        return -1;
    }

    // Acquire a slot to upload `corr_gen` into:
    //   - If `corr_gen` is ALREADY resident in the ring, sets `out_already_resident = true`,
    //     records a zero-copy reuse in the memory ledger, and returns that slot immediately!
    //   - Otherwise picks the oldest RETIRED slot (last_reader_draw_seq <= completed_draw_seq)
    //     and returns it with `out_already_resident = false`.
    //   - If EVERY slot is still pinned by an unretired GPU draw, returns -1 (NEVER overwrites
    //     an in-flight GPU texture!).
    int acquire_write_slot(uint64_t corr_gen, uint64_t completed_draw_seq,
                           uint64_t upload_bytes, bool& out_already_resident) noexcept {
        out_already_resident = false;
        const int existing = find_resident(corr_gen);
        if (existing >= 0) {
            out_already_resident = true;
            ++ledger_.uploads_reused;
            ledger_.bytes_saved_by_reuse += upload_bytes;
            return existing;
        }

        // First prefer an unused/invalid slot
        for (size_t i = 0; i < kSlots; ++i) {
            if (!slots_[i].valid && slots_[i].last_reader_draw_seq <= completed_draw_seq) {
                return int(i);
            }
        }

        // Next pick the oldest retired valid slot (lowest publish_order)
        int best = -1;
        uint64_t oldest_pub = UINT64_MAX;
        for (size_t i = 0; i < kSlots; ++i) {
            if (slots_[i].last_reader_draw_seq <= completed_draw_seq) {
                if (slots_[i].publish_order < oldest_pub) {
                    oldest_pub = slots_[i].publish_order;
                    best = int(i);
                }
            }
        }
        if (best < 0) {
            ++ledger_.write_slot_busy_fallbacks;
        }
        return best;
    }

    // Mark a previously acquired write slot as published & immutable after upload finishes.
    void commit_upload(int slot, const CorrSlotMeta& meta, uint64_t upload_bytes) noexcept {
        if (slot < 0 || size_t(slot) >= kSlots) return;
        auto& s = slots_[size_t(slot)];
        s.valid = true;
        s.meta = meta;
        s.publish_order = ++publish_counter_;
        ++ledger_.uploads_performed;
        ledger_.bytes_uploaded += upload_bytes;
    }

    // Select the freshest strictly compatible immutable slot for `req` and pin it to `req.draw_seq`.
    // Returns slot index [0..kSlots-1] or -1 if no compatible slot is resident.
    int select_and_pin(const DrawSelectRequest& req, CorrSlotMeta* out_meta = nullptr) noexcept {
        int best = -1;
        uint64_t best_gen = 0;

        for (size_t i = 0; i < kSlots; ++i) {
            const auto& s = slots_[i];
            if (!s.valid || s.meta.corr_gen == 0) continue;

            if (req.preferred_corr_gen != 0 && s.meta.corr_gen != req.preferred_corr_gen) {
                continue;
            }
            if (s.meta.out_gidx != req.out_gidx ||
                s.meta.history_gen != req.history_gen ||
                s.meta.fovea_hash != req.fovea_hash) {
                ++ledger_.rejected_incompatible;
                continue;
            }
            // Strict causal non-future rule: NEVER apply a future source frame to an earlier draw!
            if (req.source_seq > 0 && s.meta.source_seq > 0 && s.meta.source_seq > req.source_seq) {
                ++ledger_.rejected_future_frame;
                continue;
            }
            if (req.source_capture_ms > 0.0 && s.meta.source_capture_ms > 0.0 &&
                s.meta.source_capture_ms > req.source_capture_ms + kFutureTolMs) {
                ++ledger_.rejected_future_frame;
                continue;
            }
            if (s.meta.corr_gen > best_gen) {
                best_gen = s.meta.corr_gen;
                best = int(i);
            }
        }

        if (best >= 0) {
            auto& s = slots_[size_t(best)];
            if (req.draw_seq > s.last_reader_draw_seq) {
                s.last_reader_draw_seq = req.draw_seq;
            }
            if (out_meta) *out_meta = s.meta;
            ++ledger_.selects_ok;
        } else {
            ++ledger_.selects_miss;
        }
        return best;
    }

    // Pin an explicit slot directly (for legacy version-only callers during staged migration).
    void pin_slot(int slot, uint64_t draw_seq) noexcept {
        if (slot < 0 || size_t(slot) >= kSlots) return;
        if (draw_seq > slots_[size_t(slot)].last_reader_draw_seq) {
            slots_[size_t(slot)].last_reader_draw_seq = draw_seq;
        }
    }

    // Invalidate all slots (e.g. swapchain / preset resize), keeping reader fence pins intact until retired.
    void invalidate_contents() noexcept {
        for (auto& s : slots_) {
            s.valid = false;
            s.meta = {};
        }
    }

    const SlotState& slot_state(size_t idx) const noexcept { return slots_[idx]; }
    RingLedger ledger() const noexcept { return ledger_; }

private:
    std::array<SlotState, kSlots> slots_{};
    uint64_t publish_counter_ = 0;
    RingLedger ledger_{};
};

} // namespace hexen::late_apex
