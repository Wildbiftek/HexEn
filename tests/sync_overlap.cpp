#include <cassert>
#include <stdexcept>
#include "sync_overlap.hpp"

int main() {
    using hexen::sync::OverlapSlotTracker;

    // 1. Slot tracker invariants: never reuse active_slot, always keep at most 1 waiting pending frame.
    {
        OverlapSlotTracker tr;
        assert(tr.in_use_mask() == 0u);

        tr.begin_active(0, 100);
        assert(tr.active_slot == 0);
        assert(tr.next_capture_mask() == (1u << 0));

        // Cannot stage on the active slot itself
        assert(!tr.stage_pending(0, 101));
        assert(tr.pending_slot == -1);

        // Stage next on slot 1
        assert(tr.stage_pending(1, 101));
        assert(tr.in_use_mask() == ((1u << 0) | (1u << 1)));
        assert(tr.replaced_pending == 0);

        // Replace stale pending with newer frame on slot 2 -> at most 1 frame waits, always newest
        assert(tr.stage_pending(2, 102));
        assert(tr.pending_slot == 2 && tr.pending_seq == 102);
        assert(tr.replaced_pending == 1);
        assert(tr.in_use_mask() == ((1u << 0) | (1u << 2)));

        // Finish active frame 0 and promote pending frame 2
        tr.finish_active();
        int next_s = -1;
        uint64_t next_id = 0;
        assert(tr.take_pending(next_s, next_id));
        assert(next_s == 2 && next_id == 102);
        assert(tr.active_slot == 2 && tr.pending_slot == -1);
        assert(tr.overlapped_frames == 1);

        // 30 FPS case: no next frame arrives -> take_pending returns false cleanly
        tr.finish_active();
        assert(!tr.take_pending(next_s, next_id));
        assert(tr.in_use_mask() == 0u);

        // Resize / reset clears active & pending without changing cumulative counters
        tr.begin_active(1, 103);
        tr.stage_pending(0, 104);
        tr.note_busy_skip();
        tr.reset();
        assert(tr.active_slot == -1 && tr.pending_slot == -1 && tr.in_use_mask() == 0u);
        assert(tr.busy_skips == 1 && tr.overlapped_frames == 1);
    }

#ifdef _WIN32
    // 2. Win32 SyncNpuThread: concurrent wait + exception propagation.
    {
        hexen::sync::SyncNpuThread worker(false);
        int value = 0;
        worker.start([&]() {
            Sleep(10);
            value = 42;
        });
        assert(WaitForSingleObject(worker.done_event(), 2000) == WAIT_OBJECT_0);
        worker.wait();
        assert(value == 42);

        bool threw = false;
        worker.start([&]() { throw std::runtime_error("injected sync overlap error"); });
        assert(WaitForSingleObject(worker.done_event(), 2000) == WAIT_OBJECT_0);
        try {
            worker.wait();
        } catch (const std::runtime_error&) {
            threw = true;
        }
        assert(threw);
    }
#endif
    return 0;
}
