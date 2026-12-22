#pragma once
// Partitioned QnnPartition abort and sequence-retirement state machine.
// Kept free of QAIRT and Win32 SDK dependencies so host C++ and CI suites
// can exercise the exact production abort logic alongside mock QNN tests.

#include <atomic>
#include <cstdint>

namespace hexen {

struct PartitionAbortGate {
    static constexpr uint64_t kNoDispSeq = ~uint64_t(0);

    std::atomic<uint64_t> cut_valid_from_seq{0};
    std::atomic<uint64_t> latest_submitted_seq{0};
    std::atomic<double> latest_submitted_capture_ms{0.0};
    std::atomic<int> requested_preset{-1};

    // Display-thread-only state tracking which published disp_seq triggered a cut.
    uint64_t last_cut_disp_seq = kNoDispSeq;

    void note_requested_preset(int preset) {
        if (preset >= 0) {
            requested_preset.store(preset, std::memory_order_release);
        }
    }

    int current_requested_preset() const {
        return requested_preset.load(std::memory_order_acquire);
    }

    void note_submit(uint64_t seq, double capture_ms = 0.0, int preset = -1) {
        note_requested_preset(preset);
        if (capture_ms > 0.0) {
            latest_submitted_capture_ms.store(capture_ms, std::memory_order_release);
        }
        uint64_t prev = latest_submitted_seq.load(std::memory_order_relaxed);
        while (seq > prev && !latest_submitted_seq.compare_exchange_weak(
                                 prev, seq, std::memory_order_release, std::memory_order_relaxed)) {
        }
    }

    uint64_t next_unsubmitted_seq() const {
        return latest_submitted_seq.load(std::memory_order_acquire) + 1;
    }

    uint64_t first_post_cut_seq(bool current_already_submitted, double capture_ms = -1.0) const {
        const uint64_t latest = latest_submitted_seq.load(std::memory_order_acquire);
        if (current_already_submitted) return latest;
        if (capture_ms > 0.0 &&
            latest_submitted_capture_ms.load(std::memory_order_acquire) >= capture_ms &&
            latest > 0) {
            return latest;
        }
        return latest + 1;
    }

    // Advance cut_valid_from_seq at most once per distinct displayed correction.
    // first_post_cut_seq must be the sequence number of the newly captured post-cut
    // frame (already incremented if overlap/hybrid submitted before align(), else next).
    void observe_alignment(bool cut_detected,
                           uint64_t evaluated_disp_seq,
                           uint64_t first_post_cut_seq,
                           bool recovered = false) {
        if (evaluated_disp_seq == 0) return;
        if (cut_detected) {
            if (evaluated_disp_seq != last_cut_disp_seq) {
                last_cut_disp_seq = evaluated_disp_seq;
                uint64_t cur = cut_valid_from_seq.load(std::memory_order_acquire);
                while (first_post_cut_seq > cur &&
                       !cut_valid_from_seq.compare_exchange_weak(
                           cur, first_post_cut_seq, std::memory_order_acq_rel, std::memory_order_acquire)) {
                }
            }
        } else if (!recovered) {
            last_cut_disp_seq = kNoDispSeq;
        }
    }

    bool should_abort_for_cut(uint64_t job_seq) const {
        return job_seq < cut_valid_from_seq.load(std::memory_order_acquire);
    }

    void reset_cut_tracking() {
        cut_valid_from_seq.store(0, std::memory_order_release);
        last_cut_disp_seq = kNoDispSeq;
    }

    void reset() {
        reset_cut_tracking();
        latest_submitted_seq.store(0, std::memory_order_release);
        latest_submitted_capture_ms.store(0.0, std::memory_order_release);
        requested_preset.store(-1, std::memory_order_release);
    }
};

inline bool should_abort_partition_job(bool allow_part_abort,
                                       bool stop,
                                       uint64_t target_gen,
                                       uint64_t job_target_gen,
                                       int compare_preset,
                                       int job_preset,
                                       uint64_t job_seq,
                                       const PartitionAbortGate& gate) {
    if (!allow_part_abort) return false;
    if (stop) return true;
    if (target_gen != job_target_gen) return true;
    if (compare_preset >= 0 && compare_preset != job_preset) return true;
    if (gate.should_abort_for_cut(job_seq)) return true;
    return false;
}

struct PartitionSeqState {
    uint64_t pending_seq = 0;
    uint64_t finished_pending_seq = 0;
    uint64_t published_pending_seq = 0;
    uint64_t aborts_total = 0;
    bool last_finished_aborted = false;

    uint64_t on_submit() {
        return ++pending_seq;
    }

    void on_complete(uint64_t seq, bool aborted) {
        finished_pending_seq = seq;
        last_finished_aborted = aborted;
        if (aborted) {
            ++aborts_total;
        } else {
            published_pending_seq = seq;
        }
    }

    void on_flush() {
        finished_pending_seq = pending_seq;
        last_finished_aborted = false;
    }

    void on_reset() {
        pending_seq = 0;
        finished_pending_seq = 0;
        published_pending_seq = 0;
        last_finished_aborted = false;
    }

    bool can_join_frame(uint64_t disp_seq, uint64_t ready_seq) const {
        return pending_seq == finished_pending_seq && !last_finished_aborted &&
               disp_seq > 0 && ready_seq == disp_seq;
    }

    bool stage_ready(bool has_new_ready) const {
        return has_new_ready && pending_seq == finished_pending_seq && !last_finished_aborted;
    }

    bool has_pending_or_undisplayed(uint64_t ready_seq, uint64_t disp_seq) const {
        return (ready_seq > disp_seq) || (pending_seq != finished_pending_seq) ||
               (last_finished_aborted && pending_seq == finished_pending_seq);
    }

    bool needs_resubmit_after_abort() const {
        return last_finished_aborted && pending_seq == finished_pending_seq;
    }
};

} // namespace hexen
