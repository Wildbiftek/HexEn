#pragma once

#include <array>
#include <cstdint>

namespace hexen::vk_ion {

enum class SlotState : int {
    Free = 0,
    GpuWriting = 1,
    GpuReady = 2,
    HtpExecuting = 3,
};

struct SlotToken {
    int slot = -1;
    uint64_t ticket = 0;
    uint64_t ring_gen = 0;

    bool valid() const { return slot >= 0 && slot < 3 && ticket != 0 && ring_gen != 0; }
    bool operator==(const SlotToken& o) const {
        return slot == o.slot && ticket == o.ticket && ring_gen == o.ring_gen;
    }
    bool operator!=(const SlotToken& o) const { return !(*this == o); }
};

// Ownership-tracked 3-slot ring shared between the Vulkan GPU ION lift writer
// and the Hexagon V81 HTP producer thread. Every lease carries a monotonic
// capture ticket plus the ring generation active at acquisition time; free,
// commit, and release operations only act when the caller's token matches the
// slot's current owner.
class IonSlotRing {
public:
    static constexpr int kSlots = 3;

    struct SlotInfo {
        SlotState state = SlotState::Free;
        uint64_t ticket = 0;
        uint64_t ring_gen = 0;
        int wp_milli = 1000;
    };

    int ring_gidx() const { return ring_gidx_; }
    uint64_t ring_gen() const { return ring_gen_; }

    SlotState state_of(int slot) const {
        return (slot >= 0 && slot < kSlots) ? slots_[size_t(slot)].state : SlotState::Free;
    }

    SlotInfo info_of(int slot) const {
        return (slot >= 0 && slot < kSlots) ? slots_[size_t(slot)] : SlotInfo{};
    }

    int pending_slot() const { return pending_slot_; }

    bool all_free() const {
        if (pending_slot_ >= 0) return false;
        for (const auto& s : slots_) {
            if (s.state != SlotState::Free) return false;
        }
        return true;
    }

    // Advance the ring generation and switch to new_gidx (-1 disables new writes).
    // Any unconsumed GpuReady pending slot is freed immediately because neither
    // GPU nor NPU is actively accessing it.
    // Active HtpExecuting slots ALWAYS stay reserved until their owner calls
    // release_htp(). Active GpuWriting slots stay reserved until their owner
    // releases or commits them, unless gpu_drained==true (caller has already
    // drained or destroyed the Vulkan device so no GPU writes remain in flight).
    void reset(int new_gidx, bool gpu_drained = false) {
        ++ring_gen_;
        if (ring_gen_ == 0) ring_gen_ = 1;
        ring_gidx_ = new_gidx;
        discard_pending();
        if (gpu_drained) {
            for (auto& s : slots_) {
                if (s.state == SlotState::GpuWriting) {
                    clear_slot(s);
                }
            }
        }
    }

    SlotToken acquire_write(int wp_milli) {
        if (ring_gidx_ < 0) return {};
        for (int i = 0; i < kSlots; ++i) {
            auto& s = slots_[size_t(i)];
            if (s.state == SlotState::Free) {
                ++next_ticket_;
                if (next_ticket_ == 0) next_ticket_ = 1;
                s.state = SlotState::GpuWriting;
                s.ticket = next_ticket_;
                s.ring_gen = ring_gen_;
                s.wp_milli = wp_milli;
                return {i, s.ticket, s.ring_gen};
            }
        }
        return {};
    }

    // Release a GpuWriting slot only if tok matches its current owner.
    bool release_write(SlotToken tok) {
        if (!tok.valid()) return false;
        auto& s = slots_[size_t(tok.slot)];
        if (s.state != SlotState::GpuWriting || s.ticket != tok.ticket || s.ring_gen != tok.ring_gen) {
            return false;
        }
        clear_slot(s);
        return true;
    }

    // Promote an owned GpuWriting slot to the single pending GpuReady slot.
    // - If tok does not match the slot's current GpuWriting owner, the ring is
    //   left completely untouched and false is returned (never orphans pending_slot_).
    // - If tok is owned in GpuWriting from an older ring_gen or mismatched gidx,
    //   that slot is cleanly released to Free and false is returned.
    // - Otherwise, any superseded pending GpuReady slot is freed and tok's slot
    //   becomes the new pending GpuReady slot.
    bool commit_ready(SlotToken tok, int gidx) {
        if (!tok.valid()) return false;
        auto& s = slots_[size_t(tok.slot)];
        if (s.state != SlotState::GpuWriting || s.ticket != tok.ticket || s.ring_gen != tok.ring_gen) {
            return false;
        }
        if (tok.ring_gen != ring_gen_ || gidx < 0 || gidx != ring_gidx_) {
            clear_slot(s);
            return false;
        }
        if (pending_slot_ >= 0 && pending_slot_ < kSlots) {
            auto& old_p = slots_[size_t(pending_slot_)];
            if (old_p.state == SlotState::GpuReady &&
                old_p.ticket == pending_ticket_ && old_p.ring_gen == pending_ring_gen_) {
                clear_slot(old_p);
            }
            pending_slot_ = -1;
            pending_gidx_ = -1;
            pending_wp_milli_ = 1000;
            pending_ticket_ = 0;
            pending_ring_gen_ = 0;
        }
        s.state = SlotState::GpuReady;
        pending_slot_ = tok.slot;
        pending_gidx_ = gidx;
        pending_wp_milli_ = s.wp_milli;
        pending_ticket_ = tok.ticket;
        pending_ring_gen_ = tok.ring_gen;
        return true;
    }

    void discard_pending() {
        if (pending_slot_ >= 0 && pending_slot_ < kSlots) {
            auto& p = slots_[size_t(pending_slot_)];
            if (p.state == SlotState::GpuReady &&
                p.ticket == pending_ticket_ && p.ring_gen == pending_ring_gen_) {
                clear_slot(p);
            }
        }
        pending_slot_ = -1;
        pending_gidx_ = -1;
        pending_wp_milli_ = 1000;
        pending_ticket_ = 0;
        pending_ring_gen_ = 0;
    }

    // Pop the single pending GpuReady slot for Hexagon HTP execution.
    SlotToken take_for_htp(int& out_gidx, int& out_wp_milli) {
        if (pending_slot_ < 0 || pending_slot_ >= kSlots) {
            out_gidx = -1;
            out_wp_milli = 1000;
            return {};
        }
        const int idx = pending_slot_;
        const int gidx = pending_gidx_;
        const int wp = pending_wp_milli_;
        const uint64_t tick = pending_ticket_;
        const uint64_t gen = pending_ring_gen_;
        pending_slot_ = -1;
        pending_gidx_ = -1;
        pending_wp_milli_ = 1000;
        pending_ticket_ = 0;
        pending_ring_gen_ = 0;

        auto& s = slots_[size_t(idx)];
        if (s.state != SlotState::GpuReady || s.ticket != tick || s.ring_gen != gen) {
            out_gidx = -1;
            out_wp_milli = 1000;
            return {};
        }
        ++next_ticket_;
        if (next_ticket_ == 0) next_ticket_ = 1;
        s.state = SlotState::HtpExecuting;
        s.ticket = next_ticket_;
        out_gidx = gidx;
        out_wp_milli = wp;
        return {idx, s.ticket, s.ring_gen};
    }

    // Release an HtpExecuting slot only if tok matches its current owner.
    bool release_htp(SlotToken tok) {
        if (!tok.valid()) return false;
        auto& s = slots_[size_t(tok.slot)];
        if (s.state != SlotState::HtpExecuting || s.ticket != tok.ticket || s.ring_gen != tok.ring_gen) {
            return false;
        }
        clear_slot(s);
        return true;
    }

    // Owner-checked release across any non-Free state.
    bool release_owner(SlotToken tok) {
        if (!tok.valid()) return false;
        auto& s = slots_[size_t(tok.slot)];
        if (s.state == SlotState::Free || s.ticket != tok.ticket || s.ring_gen != tok.ring_gen) {
            return false;
        }
        if (pending_slot_ == tok.slot && pending_ticket_ == tok.ticket && pending_ring_gen_ == tok.ring_gen) {
            pending_slot_ = -1;
            pending_gidx_ = -1;
            pending_wp_milli_ = 1000;
            pending_ticket_ = 0;
            pending_ring_gen_ = 0;
        }
        clear_slot(s);
        return true;
    }

private:
    static void clear_slot(SlotInfo& s) {
        s.state = SlotState::Free;
        s.ticket = 0;
        s.ring_gen = 0;
        s.wp_milli = 1000;
    }

    int ring_gidx_ = -1;
    uint64_t ring_gen_ = 1;
    uint64_t next_ticket_ = 0;
    std::array<SlotInfo, kSlots> slots_{};
    int pending_slot_ = -1;
    int pending_gidx_ = -1;
    int pending_wp_milli_ = 1000;
    uint64_t pending_ticket_ = 0;
    uint64_t pending_ring_gen_ = 0;
};

}  // namespace hexen::vk_ion
