#pragma once

// Ownership transitions do not depend on any accelerator SDK.
#include <stddef.h>
#include <stdint.h>

namespace qnn_ion_shm {

enum class SlotState {
    Free = 0,
    GpuWriting = 1,
    HtpReady = 2,
    HtpRunning = 3,
    DisplayReading = 4,
    TimedOut = 5,
};

struct RingSlot {
    uint64_t frame_id = 0;
    uint64_t generation = 0;
    SlotState state = SlotState::Free;
    uint32_t reader_count = 0;
    uint64_t acquire_fence = 0;
    uint64_t release_fence = 0;
    bool stale = false;
};

// Bounded explicit GPU -> HTP -> Display slot-ring state machine.
// Enforces DroidDeck-style ownership: no premature reuse while readers or timed-out
// accelerator work hold a slot, timeout NEVER masquerades as completion, and stale
// generation results are discarded cleanly on resize or HTP restart.
template <size_t N = 3>
class ExplicitSlotRing {
public:
    static_assert(N >= 2, "Ring requires at least 2 slots");

    explicit ExplicitSlotRing(uint64_t initial_generation = 1) : generation_(initial_generation) {
        reset(initial_generation);
    }

    uint64_t generation() const { return generation_; }
    size_t capacity() const { return N; }
    struct InvalidSlot {};
    const RingSlot& slot(size_t idx) const {
        if (idx >= N) throw InvalidSlot{};
        return slots_[idx];
    }

    void reset(uint64_t new_generation) {
        generation_ = new_generation;
        cursor_ = 0;
        for (auto& s : slots_) {
            s = RingSlot{};
            s.generation = new_generation;
        }
    }

    // On resize or soft reset while an accelerator or display reader still holds a slot,
    // advance generation so in-flight completions are marked stale rather than overwriting free state.
    void bump_generation() {
        ++generation_;
        for (auto& s : slots_) {
            if (s.state == SlotState::HtpReady) {
                s = RingSlot{};
                s.generation = generation_;
            } else if (s.state != SlotState::Free) {
                s.stale = true;
            }
        }
    }

    // Acquire a writable GPU slot, advancing cursor. Returns -1 if all slots are busy/held/timed-out.
    int acquire_writable() {
        for (size_t step = 0; step < N; ++step) {
            size_t idx = (cursor_ + step) % N;
            auto& s = slots_[idx];
            if (s.state == SlotState::Free && s.reader_count == 0) {
                s.frame_id = 0;
                s.generation = generation_;
                s.state = SlotState::GpuWriting;
                s.acquire_fence = 0;
                s.release_fence = 0;
                s.stale = false;
                cursor_ = (idx + 1) % N;
                return int(idx);
            }
        }
        return -1;
    }

    bool mark_gpu_complete(size_t idx, uint64_t frame_id, uint64_t gen, uint64_t acquire_fence, bool timed_out) {
        if (idx >= N) return false;
        auto& s = slots_[idx];
        if (s.state != SlotState::GpuWriting) return false;
        if (timed_out) {
            s.state = SlotState::TimedOut;
            return false;
        }
        if (s.stale || gen != generation_) {
            s = RingSlot{};
            s.generation = generation_;
            return false;
        }
        s.frame_id = frame_id;
        s.acquire_fence = acquire_fence;
        s.state = SlotState::HtpReady;
        return true;
    }

    // Claim newest HtpReady slot for current generation.
    int claim_newest_for_htp() {
        int best = -1;
        uint64_t best_frame = 0;
        for (size_t i = 0; i < N; ++i) {
            const auto& s = slots_[i];
            if (s.state == SlotState::HtpReady && !s.stale && s.generation == generation_) {
                if (best < 0 || s.frame_id > best_frame) {
                    best = int(i);
                    best_frame = s.frame_id;
                }
            }
        }
        if (best >= 0) slots_[size_t(best)].state = SlotState::HtpRunning;
        return best;
    }

    bool complete_htp(size_t idx, uint64_t gen, uint64_t release_fence, bool timed_out) {
        if (idx >= N) return false;
        auto& s = slots_[idx];
        if (s.state != SlotState::HtpRunning) return false;
        if (timed_out) {
            s.state = SlotState::TimedOut;
            return false;
        }
        if (s.stale || gen != generation_ || s.generation != generation_) {
            if (s.reader_count == 0) {
                s = RingSlot{};
                s.generation = generation_;
            }
            return false;
        }
        s.release_fence = release_fence;
        s.state = SlotState::DisplayReading;
        return true;
    }

    // Acknowledge late completion of a timed-out job once fence/reset finishes.
    void recover_timed_out(size_t idx) {
        if (idx >= N) return;
        auto& s = slots_[idx];
        if (s.state == SlotState::TimedOut && s.reader_count == 0) {
            s = RingSlot{};
            s.generation = generation_;
        }
    }

    bool begin_display_read(size_t idx, uint64_t gen) {
        if (idx >= N) return false;
        auto& s = slots_[idx];
        if (s.state != SlotState::DisplayReading || s.stale || gen != generation_) return false;
        ++s.reader_count;
        return true;
    }

    void end_display_read(size_t idx) {
        if (idx >= N) return;
        auto& s = slots_[idx];
        if (s.reader_count > 0) --s.reader_count;
        if (s.reader_count == 0 && s.state == SlotState::DisplayReading) {
            s = RingSlot{};
            s.generation = generation_;
        }
    }

private:
    RingSlot slots_[N]{};
    uint64_t generation_ = 1;
    size_t cursor_ = 0;
};

} // namespace qnn_ion_shm
