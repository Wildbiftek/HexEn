#include "vk_ion_ring.hpp"

#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <random>
#include <vector>

namespace {

using hexen::vk_ion::IonSlotRing;
using hexen::vk_ion::SlotState;
using hexen::vk_ion::SlotToken;

// Exact pre-fix r29 (4ed5045) unticketed ring logic, used strictly inside this
// test to verify that our randomized harness reproduces BOTH reported bugs:
//   Bug 1: capture-slot reuse clobbers an active GpuWriting buffer owned by a
//          newer frame -> dual ownership and GPU-write / NPU-read overlap.
//   Bug 2: commit_ion_ready_locked leaves a buffer stuck in state 2 with
//          pending_ion_slot == -1 (orphaned until reset).
struct LegacyR29Ring {
    int ion_ring_gidx = -1;
    int ion_slot_state[3] = {0, 0, 0};
    int pending_ion_slot = -1;
    int pending_ion_gidx = -1;

    void reset(int gidx) {
        ion_ring_gidx = gidx;
        for (int i = 0; i < 3; ++i) ion_slot_state[i] = 0;
        pending_ion_slot = -1;
        pending_ion_gidx = -1;
    }

    int acquire_write() {
        if (ion_ring_gidx < 0) return -1;
        for (int i = 0; i < 3; ++i) {
            if (ion_slot_state[i] == 0) {
                ion_slot_state[i] = 1;
                return i;
            }
        }
        return -1;
    }

    void release(int slot) {
        if (slot >= 0 && slot < 3) {
            if (pending_ion_slot == slot) {
                pending_ion_slot = -1;
                pending_ion_gidx = -1;
            }
            ion_slot_state[slot] = 0;
        }
    }

    void capture_slot_reuse_cleanup(int prev_s, int armed_s) {
        if (prev_s >= 0 && prev_s != armed_s) {
            if (ion_slot_state[prev_s] == 1) ion_slot_state[prev_s] = 0;
        }
    }

    void commit_ready(int slot, int gidx) {
        if (pending_ion_slot >= 0 && pending_ion_slot != slot) {
            ion_slot_state[pending_ion_slot] = 0;
        }
        if (slot >= 0 && slot < 3 && gidx >= 0 && gidx == ion_ring_gidx && ion_slot_state[slot] == 1) {
            ion_slot_state[slot] = 2;
            pending_ion_slot = slot;
            pending_ion_gidx = gidx;
        } else {
            if (slot >= 0 && slot < 3 && ion_slot_state[slot] == 1) ion_slot_state[slot] = 0;
            pending_ion_slot = -1;
            pending_ion_gidx = -1;
        }
    }

    int take_for_htp() {
        const int s = pending_ion_slot;
        if (s >= 0 && s < 3) {
            ion_slot_state[s] = 3;
            pending_ion_slot = -1;
            pending_ion_gidx = -1;
        }
        return s;
    }
};

void test_reproduce_legacy_bugs() {
    // 1. Reproduce Bug 1 (dual owner + GPU-write/NPU-read overlap on capture-slot reuse).
    {
        LegacyR29Ring legacy;
        legacy.reset(0);
        int vk_ion_slots[3] = {-1, -1, -1};

        // Frame 1 on vk_slot 0 acquires ION slot 0, finishes GPU, runs NPU, frees slot 0.
        int s1 = legacy.acquire_write();
        assert(s1 == 0);
        vk_ion_slots[0] = s1;
        legacy.commit_ready(s1, 0);
        int h1 = legacy.take_for_htp();
        assert(h1 == 0);
        legacy.release(h1);  // slot 0 is now free; vk_ion_slots[0] STILL remembers 0!

        // Frame 2 on vk_slot 1 acquires ION slot 0 and is STILL writing on the GPU!
        int s2 = legacy.acquire_write();
        assert(s2 == 0);
        vk_ion_slots[1] = s2;
        assert(legacy.ion_slot_state[0] == 1);

        // Frame 3 reuses vk_slot 0, acquires ION slot 1, then runs legacy cleanup on prev_s=0!
        int s3 = legacy.acquire_write();
        assert(s3 == 1);
        legacy.capture_slot_reuse_cleanup(vk_ion_slots[0], s3);
        vk_ion_slots[0] = s3;
        // Legacy bug: slot 0 was prematurely freed while Frame 2 is STILL writing to it!
        assert(legacy.ion_slot_state[0] == 0);

        // Frame 4 now acquires ION slot 0 -> TWO active GPU frames own slot 0 simultaneously!
        int s4 = legacy.acquire_write();
        assert(s4 == 0);
    }

    // 2. Reproduce Bug 2 (commit_ready leaves slot stuck in state 2 with pending_ion_slot == -1).
    {
        LegacyR29Ring legacy;
        legacy.reset(0);
        int s0 = legacy.acquire_write();
        assert(s0 == 0);
        legacy.commit_ready(s0, 0);
        assert(legacy.ion_slot_state[0] == 2 && legacy.pending_ion_slot == 0);

        // Second commit on the same already-ready slot (e.g. duplicate poll before overwrite):
        legacy.commit_ready(s0, 0);
        // Legacy bug: pending_ion_slot became -1 while ion_slot_state[0] stays leaked in state 2!
        assert(legacy.pending_ion_slot == -1);
        assert(legacy.ion_slot_state[0] == 2);
    }

    // 3. Also prove randomized fuzzing quickly triggers both legacy bugs.
    {
        LegacyR29Ring legacy;
        legacy.reset(0);
        std::mt19937_64 rng(0x5232395F42554753ULL);
        int vk_ion_slots[3] = {-1, -1, -1};
        int active_gpu_writers[3] = {0, 0, 0};
        int active_npu_readers[3] = {0, 0, 0};
        struct PendingJob {
            int slot;
            int vk_slot;
            int gpu_left;
            int pickup_left;
            bool drop_pickup;
            bool committed;
        };
        std::vector<PendingJob> jobs;
        int npu_slot = -1;
        int npu_left = 0;
        int vk_cur = 0;
        uint64_t dual_owner_hits = 0;
        uint64_t rw_overlap_hits = 0;
        uint64_t orphan_state2_hits = 0;

        for (int step = 0; step < 50000; ++step) {
            if ((rng() % 3) == 0) {
                vk_cur = (vk_cur + 1) % 3;
                int s = legacy.acquire_write();
                int prev_s = vk_ion_slots[vk_cur];
                legacy.capture_slot_reuse_cleanup(prev_s, s);
                vk_ion_slots[vk_cur] = s;
                if (s >= 0) {
                    if (active_gpu_writers[s] > 0) ++dual_owner_hits;
                    if (active_npu_readers[s] > 0) ++rw_overlap_hits;
                    ++active_gpu_writers[s];
                    jobs.push_back({s, vk_cur, int(1 + (rng() % 5)), int(rng() % 4), (rng() % 5) == 0, false});
                }
            }
            for (size_t i = 0; i < jobs.size();) {
                auto& j = jobs[i];
                if (j.gpu_left > 0) {
                    --j.gpu_left;
                    if (j.gpu_left == 0) --active_gpu_writers[j.slot];
                    ++i;
                    continue;
                }
                if (j.pickup_left > 0) {
                    --j.pickup_left;
                    ++i;
                    continue;
                }
                if (!j.drop_pickup) {
                    legacy.commit_ready(j.slot, 0);
                    if ((rng() % 4) == 0) legacy.commit_ready(j.slot, 0);  // duplicate poll
                }
                jobs.erase(jobs.begin() + ptrdiff_t(i));
            }
            if (npu_slot >= 0) {
                if (--npu_left <= 0) {
                    --active_npu_readers[npu_slot];
                    legacy.release(npu_slot);
                    npu_slot = -1;
                }
            } else if (legacy.pending_ion_slot >= 0 && (rng() % 2) == 0) {
                npu_slot = legacy.take_for_htp();
                if (npu_slot >= 0) {
                    if (active_gpu_writers[npu_slot] > 0) ++rw_overlap_hits;
                    ++active_npu_readers[npu_slot];
                    npu_left = int(1 + (rng() % 6));
                }
            }
            for (int s = 0; s < 3; ++s) {
                if (legacy.ion_slot_state[s] == 2 && legacy.pending_ion_slot != s) {
                    ++orphan_state2_hits;
                }
            }
        }
        assert(dual_owner_hits > 0);
        assert(orphan_state2_hits > 0);
        std::printf("[legacy-repro] dual_owner=%llu rw_overlap=%llu orphan_state2=%llu\n",
                    (unsigned long long)dual_owner_hits,
                    (unsigned long long)rw_overlap_hits,
                    (unsigned long long)orphan_state2_hits);
    }
}

void test_fixed_deterministic_cases() {
    // 1. Capture-slot reuse NEVER steals a buffer re-acquired by a newer frame.
    {
        IonSlotRing ring;
        ring.reset(0, true);
        std::array<SlotToken, 3> vk_tokens{};

        SlotToken t1 = ring.acquire_write(1000);
        assert(t1.valid() && t1.slot == 0);
        vk_tokens[0] = t1;
        assert(ring.commit_ready(t1, 0));
        int gidx = -1, wp = 0;
        SlotToken h1 = ring.take_for_htp(gidx, wp);
        assert(h1.valid() && h1.slot == t1.slot && h1.ring_gen == t1.ring_gen && h1.ticket != t1.ticket && gidx == 0 && wp == 1000);
        // Stale GPU token must NEVER release an active HTP lease (even via release_owner).
        assert(!ring.release_owner(t1));
        assert(!ring.release_htp(t1));
        assert(ring.release_htp(h1));
        assert(ring.state_of(0) == SlotState::Free);

        // Frame 2 on vk_slot 1 acquires slot 0 with a NEW ticket.
        SlotToken t2 = ring.acquire_write(1050);
        assert(t2.valid() && t2.slot == 0 && t2.ticket != t1.ticket);
        vk_tokens[1] = t2;

        // Frame 3 reuses vk_slot 0 and tries to release vk_tokens[0] (t1).
        SlotToken t3 = ring.acquire_write(1000);
        assert(t3.valid() && t3.slot == 1);
        assert(!ring.release_write(vk_tokens[0]));  // Stale ticket MUST NOT free t2!
        assert(ring.state_of(0) == SlotState::GpuWriting);
        assert(ring.info_of(0).ticket == t2.ticket);

        // Clean up both in-flight frames.
        assert(ring.release_write(t2));
        assert(ring.release_write(t3));
        assert(ring.all_free());
    }

    // 2. Duplicate/stale commit_ready NEVER orphans pending_slot.
    {
        IonSlotRing ring;
        ring.reset(2, true);
        SlotToken t0 = ring.acquire_write(980);
        assert(ring.commit_ready(t0, 2));
        assert(ring.pending_slot() == t0.slot);
        assert(ring.state_of(t0.slot) == SlotState::GpuReady);

        // Duplicate commit on same token is a strict no-op; pending_slot stays valid!
        assert(!ring.commit_ready(t0, 2));
        assert(ring.pending_slot() == t0.slot);
        assert(ring.state_of(t0.slot) == SlotState::GpuReady);

        // Commit with wrong ticket or wrong gen is also a strict no-op.
        SlotToken bogus{t0.slot, t0.ticket + 99, t0.ring_gen};
        assert(!ring.commit_ready(bogus, 2));
        assert(ring.pending_slot() == t0.slot);

        int gidx = -1, wp = 0;
        SlotToken h = ring.take_for_htp(gidx, wp);
        assert(h.valid() && h.slot == t0.slot && h.ring_gen == t0.ring_gen && h.ticket != t0.ticket && gidx == 2 && wp == 980);
        assert(ring.release_htp(h));
        assert(ring.all_free());
    }

    // 3. Mid-job reset protects active GPU writers and HTP readers, and drains cleanly.
    {
        IonSlotRing ring;
        ring.reset(0, true);
        SlotToken t_htp = ring.acquire_write(1000);
        assert(ring.commit_ready(t_htp, 0));
        int gidx = -1, wp = 0;
        SlotToken h_active = ring.take_for_htp(gidx, wp);
        assert(h_active.valid() && h_active.slot == t_htp.slot && h_active.ticket != t_htp.ticket);

        SlotToken t_ready = ring.acquire_write(1000);
        assert(ring.commit_ready(t_ready, 0));

        SlotToken t_writing = ring.acquire_write(1000);
        assert(t_writing.valid());

        // Reset mid-job (gpu_drained = false): GpuReady is freed immediately,
        // while HtpExecuting and GpuWriting stay owned by old_gen.
        ring.reset(1, false);
        assert(ring.state_of(t_ready.slot) == SlotState::Free);
        assert(ring.state_of(t_htp.slot) == SlotState::HtpExecuting);
        assert(ring.state_of(t_writing.slot) == SlotState::GpuWriting);
        assert(ring.pending_slot() == -1);

        // New generation can ONLY acquire the actually-free slot (t_ready.slot).
        SlotToken t_new = ring.acquire_write(1100);
        assert(t_new.valid() && t_new.slot == t_ready.slot && t_new.ring_gen == ring.ring_gen());

        // Old GPU writer finishes and calls commit_ready -> sees stale ring_gen, frees its own slot!
        assert(!ring.commit_ready(t_writing, 0));
        assert(ring.state_of(t_writing.slot) == SlotState::Free);

        // Old HTP finishes and releases its own slot (cannot touch t_new).
        assert(ring.release_htp(h_active));
        assert(ring.state_of(t_htp.slot) == SlotState::Free);
        assert(ring.state_of(t_new.slot) == SlotState::GpuWriting);

        // New generation commits, executes, and releases cleanly.
        assert(ring.commit_ready(t_new, 1));
        SlotToken h_new = ring.take_for_htp(gidx, wp);
        assert(h_new.valid() && h_new.slot == t_new.slot && h_new.ring_gen == t_new.ring_gen && h_new.ticket != t_new.ticket && gidx == 1 && wp == 1100);
        assert(ring.release_htp(h_new));
        assert(ring.all_free());
    }
}

void test_fixed_randomized_million_steps() {
    IonSlotRing ring;
    int current_gidx = 0;
    ring.reset(current_gidx, true);

    std::mt19937_64 rng(0x484558454E5F494FULL);

    // 3 Vulkan capture slots, mirroring AsyncVk's 3-slot swap/capture ring.
    // A capture slot cannot be reused until its previous GPU job has retired
    // (just like vkWaitForFences(s.drawFence) in vulkan_apex.cpp).
    struct CaptureSlot {
        SlotToken ion_tok{};
        int ion_gidx = -1;
        int gpu_remaining = 0;       // >0 while GPU proxy+ION lift is actively writing
        int pickup_remaining = -1;   // >=0 while pickup callback is scheduled after GPU completes
        bool drop_pickup = false;
        bool reject_duplicate = false;
        bool extra_stale_commit = false;
    };
    std::array<CaptureSlot, 3> cap{};
    int vk_cur = 0;

    // Ground-truth physical access trackers per ION buffer (0..2).
    std::array<uint64_t, 3> active_gpu_owner{0, 0, 0};
    std::array<uint64_t, 3> active_npu_owner{0, 0, 0};

    // Active NPU job (at most 1 HTP graphExecute at a time in the producer thread).
    SlotToken npu_tok{};
    int npu_remaining = 0;

    // Recently retired tokens used to fuzz stale/duplicate releases and commits.
    std::array<SlotToken, 8> stale_bag{};
    size_t stale_cursor = 0;
    auto remember_stale = [&](SlotToken tok) {
        if (tok.valid()) {
            stale_bag[stale_cursor % stale_bag.size()] = tok;
            ++stale_cursor;
        }
    };

    auto assert_invariants = [&]() {
        // Check pending_slot consistency and no orphaned state-2 slots.
        const int ps = ring.pending_slot();
        if (ps >= 0) {
            assert(ps < 3);
            assert(ring.state_of(ps) == SlotState::GpuReady);
            assert(active_gpu_owner[size_t(ps)] == 0);
            assert(active_npu_owner[size_t(ps)] == 0);
        }
        for (int s = 0; s < 3; ++s) {
            const auto st = ring.state_of(s);
            if (st == SlotState::GpuReady) {
                assert(ps == s);
            }
            // Never allow simultaneous GPU write and NPU read on the same buffer!
            assert(!(active_gpu_owner[size_t(s)] != 0 && active_npu_owner[size_t(s)] != 0));
            if (active_gpu_owner[size_t(s)] != 0) {
                assert(st == SlotState::GpuWriting);
                assert(ring.info_of(s).ticket == active_gpu_owner[size_t(s)]);
            }
            if (active_npu_owner[size_t(s)] != 0) {
                assert(st == SlotState::HtpExecuting);
                assert(ring.info_of(s).ticket == active_npu_owner[size_t(s)]);
            }
        }
    };

    constexpr int kTotalSteps = 1500000;
    uint64_t total_acquires = 0;
    uint64_t total_commits = 0;
    uint64_t total_htp_jobs = 0;
    uint64_t total_resets = 0;
    uint64_t total_dropped_pickups = 0;

    for (int step = 0; step < kTotalSteps; ++step) {
        // 1. Advance GPU writes on all 3 capture slots.
        for (int c = 0; c < 3; ++c) {
            auto& cs = cap[size_t(c)];
            if (cs.gpu_remaining > 0) {
                --cs.gpu_remaining;
                if (cs.gpu_remaining == 0 && cs.ion_tok.valid()) {
                    assert(active_gpu_owner[size_t(cs.ion_tok.slot)] == cs.ion_tok.ticket);
                    active_gpu_owner[size_t(cs.ion_tok.slot)] = 0;
                }
            }
        }

        // 2. Deliver pickups whose GPU write finished and pickup delay expired.
        for (int c = 0; c < 3; ++c) {
            auto& cs = cap[size_t(c)];
            if (cs.gpu_remaining == 0 && cs.pickup_remaining >= 0) {
                if (cs.pickup_remaining > 0) {
                    --cs.pickup_remaining;
                } else {
                    cs.pickup_remaining = -1;
                    if (cs.ion_tok.valid()) {
                        if (cs.drop_pickup) {
                            // Pickup never fired (e.g. observer overwritten or timed out).
                            // Token stays on capture slot and must be reclaimed on slot reuse!
                            ++total_dropped_pickups;
                        } else if (cs.reject_duplicate) {
                            // Duplicate/stale frame path calls release_write(tok).
                            ring.release_write(cs.ion_tok);
                            remember_stale(cs.ion_tok);
                        } else {
                            if (ring.commit_ready(cs.ion_tok, cs.ion_gidx)) {
                                ++total_commits;
                            }
                            if (cs.extra_stale_commit) {
                                // Duplicate poll / repeated callback must be a safe no-op.
                                assert(!ring.commit_ready(cs.ion_tok, cs.ion_gidx));
                            }
                            remember_stale(cs.ion_tok);
                        }
                    }
                }
            }
        }

        // 3. Advance active NPU job or pop next pending GpuReady slot.
        if (npu_tok.valid()) {
            if (--npu_remaining <= 0) {
                assert(active_npu_owner[size_t(npu_tok.slot)] == npu_tok.ticket);
                active_npu_owner[size_t(npu_tok.slot)] = 0;
                assert(ring.release_htp(npu_tok));
                remember_stale(npu_tok);
                npu_tok = {};
            }
        } else if ((rng() % 3) != 0) {
            int gidx = -1, wp = 1000;
            SlotToken h = ring.take_for_htp(gidx, wp);
            if (h.valid()) {
                assert(active_gpu_owner[size_t(h.slot)] == 0);
                assert(active_npu_owner[size_t(h.slot)] == 0);
                active_npu_owner[size_t(h.slot)] = h.ticket;
                npu_tok = h;
                npu_remaining = int(1 + (rng() % 7));
                ++total_htp_jobs;
            }
        }

        // 4. Occasionally pause (discard_pending) or reset the ring mid-job.
        const uint64_t r_ev = rng() % 1000;
        if (r_ev == 0) {
            ring.discard_pending();
        } else if (r_ev < 5) {
            // Mid-job reset while GPU writers and/or HTP reader are active!
            current_gidx = (rng() % 8 == 0) ? -1 : int(rng() % 3);
            ring.reset(current_gidx, /*gpu_drained=*/false);
            ++total_resets;
        } else if (current_gidx < 0 && r_ev < 50) {
            current_gidx = int(rng() % 3);
            ring.reset(current_gidx, /*gpu_drained=*/false);
            ++total_resets;
        }

        // 5. Try to start a new capture on the next Vulkan capture slot.
        if ((rng() % 2) == 0) {
            const int next_vk = (vk_cur + 1) % 3;
            auto& cs = cap[size_t(next_vk)];
            // Vulkan waits on drawFence before reusing a capture slot (gpu_remaining == 0).
            if (cs.gpu_remaining == 0) {
                vk_cur = next_vk;
                // If an old pickup was still waiting on this slot, observer fence sync
                // guarantees it either runs before reuse or gets dropped; model both.
                if (cs.pickup_remaining >= 0 && !cs.drop_pickup && (rng() % 2) == 0) {
                    if (cs.ion_tok.valid()) {
                        ring.commit_ready(cs.ion_tok, cs.ion_gidx);
                    }
                }
                cs.pickup_remaining = -1;

                // Release old slot ONLY if still owned by prev_tok (reclaims dropped pickups).
                const SlotToken prev_tok = cs.ion_tok;
                SlotToken armed = ring.acquire_write(950 + int(rng() % 150));

                // Model capture failure occasionally right after acquire_write.
                if (armed.valid() && (rng() % 37) == 0) {
                    assert(ring.release_write(armed));
                    armed = {};
                }

                // Ownership-checked cleanup of the previous frame on this capture slot.
                if (prev_tok.valid() && prev_tok != armed) {
                    ring.release_write(prev_tok);
                    remember_stale(prev_tok);
                }

                cs.ion_tok = armed;
                cs.ion_gidx = ring.ring_gidx();
                if (armed.valid()) {
                    // MUST NOT share an active buffer with any GPU writer or NPU reader!
                    assert(active_gpu_owner[size_t(armed.slot)] == 0);
                    assert(active_npu_owner[size_t(armed.slot)] == 0);
                    active_gpu_owner[size_t(armed.slot)] = armed.ticket;
                    cs.gpu_remaining = int(1 + (rng() % 6));
                    cs.pickup_remaining = int(rng() % 5);
                    cs.drop_pickup = ((rng() % 6) == 0);
                    cs.reject_duplicate = (!cs.drop_pickup && (rng() % 7) == 0);
                    cs.extra_stale_commit = ((rng() % 5) == 0);
                    ++total_acquires;
                } else {
                    cs.gpu_remaining = 0;
                    cs.pickup_remaining = -1;
                    cs.drop_pickup = false;
                }
            }
        }

        // 6. Randomly fire stale/bogus release_write, release_htp, or commit_ready calls.
        if ((rng() % 11) == 0) {
            const SlotToken bogus = stale_bag[rng() % stale_bag.size()];
            if (bogus.valid()) {
                const uint64_t mode = rng() % 4;
                if (mode == 0) ring.release_write(bogus);
                else if (mode == 1) ring.release_htp(bogus);
                else if (mode == 2) ring.release_owner(bogus);
                else ring.commit_ready(bogus, current_gidx);
            }
        }

        assert_invariants();
    }

    // Drain all in-flight GPU writes, pickups, capture-slot cleanups, and NPU work.
    for (int c = 0; c < 3; ++c) {
        auto& cs = cap[size_t(c)];
        if (cs.gpu_remaining > 0 && cs.ion_tok.valid()) {
            active_gpu_owner[size_t(cs.ion_tok.slot)] = 0;
            cs.gpu_remaining = 0;
        }
        if (cs.ion_tok.valid()) {
            ring.release_write(cs.ion_tok);
            cs.ion_tok = {};
        }
        cs.pickup_remaining = -1;
    }
    if (npu_tok.valid()) {
        active_npu_owner[size_t(npu_tok.slot)] = 0;
        assert(ring.release_htp(npu_tok));
        npu_tok = {};
    }
    ring.discard_pending();
    assert_invariants();
    assert(ring.all_free());

    std::printf(
        "[vk_ion_ring] PASS %d steps: acquires=%llu commits=%llu htp_jobs=%llu resets=%llu dropped_pickups=%llu all_free=1\n",
        kTotalSteps,
        (unsigned long long)total_acquires,
        (unsigned long long)total_commits,
        (unsigned long long)total_htp_jobs,
        (unsigned long long)total_resets,
        (unsigned long long)total_dropped_pickups);
}

}  // namespace

int main() {
    test_reproduce_legacy_bugs();
    test_fixed_deterministic_cases();
    test_fixed_randomized_million_steps();
    return 0;
}
