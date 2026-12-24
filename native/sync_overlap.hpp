#pragma once
#include <cstdint>
#include <exception>
#include <functional>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <condition_variable>
#include <mutex>
#include <thread>
#endif

namespace hexen::sync {

// Bounded slot tracker for pipelining at most ONE newer Matched Sync capture on
// an idle DX12 slot while Hexagon V81 runs inference on the active slot.
struct OverlapSlotTracker {
    static constexpr unsigned kNumSlots = 3u;

    int active_slot = -1;
    int pending_slot = -1;
    uint64_t active_seq = 0;
    uint64_t pending_seq = 0;

    uint64_t overlapped_frames = 0;
    uint64_t replaced_pending = 0;
    uint64_t busy_skips = 0;

    unsigned in_use_mask() const {
        unsigned m = 0u;
        if (active_slot >= 0 && active_slot < int(kNumSlots)) m |= (1u << unsigned(active_slot));
        if (pending_slot >= 0 && pending_slot < int(kNumSlots)) m |= (1u << unsigned(pending_slot));
        return m;
    }

    // Mask passed to begin() when preparing the NEXT slot during active NPU work
    // (after caller has already released any previous stale pending_slot).
    unsigned next_capture_mask() const {
        unsigned m = 0u;
        if (active_slot >= 0 && active_slot < int(kNumSlots)) m |= (1u << unsigned(active_slot));
        return m;
    }

    void begin_active(int slot, uint64_t seq) {
        if (slot < 0 || slot >= int(kNumSlots)) return;
        active_slot = slot;
        active_seq = seq;
    }

    bool stage_pending(int slot, uint64_t seq) {
        if (slot < 0 || slot >= int(kNumSlots) || slot == active_slot) return false;
        if (pending_slot >= 0) ++replaced_pending;
        pending_slot = slot;
        pending_seq = seq;
        return true;
    }

    bool take_pending(int& out_slot, uint64_t& out_seq) {
        if (pending_slot < 0) return false;
        out_slot = pending_slot;
        out_seq = pending_seq;
        active_slot = pending_slot;
        active_seq = pending_seq;
        pending_slot = -1;
        pending_seq = 0;
        ++overlapped_frames;
        return true;
    }

    void clear_pending() {
        pending_slot = -1;
        pending_seq = 0;
    }

    void finish_active() {
        active_slot = -1;
        active_seq = 0;
    }

    void note_busy_skip() {
        ++busy_skips;
    }

    void reset() {
        active_slot = -1;
        pending_slot = -1;
        active_seq = 0;
        pending_seq = 0;
    }
};

#ifdef _WIN32
// Dedicated single-shot inference runner so the worker/capture thread can enqueue
// the next frame's GPU proxy work while Hexagon V81 runs synchronously on a
// separate thread. Never touches D3D11/D3D12/WGC/SwapChain.
class SyncNpuThread {
public:
    explicit SyncNpuThread(bool high_prio = true) {
        done_ev_ = CreateEventW(nullptr, TRUE, TRUE, nullptr);
        thr_ = std::thread([this, high_prio]() {
            if (high_prio) {
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
            }
            for (;;) {
                std::function<void()> fn;
                {
                    std::unique_lock<std::mutex> lk(mu_);
                    cv_.wait(lk, [&]() { return stop_ || has_job_; });
                    if (stop_) break;
                    fn = std::move(job_);
                }
                std::exception_ptr ep;
                try {
                    if (fn) fn();
                } catch (...) {
                    ep = std::current_exception();
                }
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    err_ = ep;
                    has_job_ = false;
                    busy_ = false;
                    if (done_ev_) SetEvent(done_ev_);
                }
                done_cv_.notify_all();
            }
        });
    }

    ~SyncNpuThread() {
        wait_no_throw();
        {
            std::lock_guard<std::mutex> lk(mu_);
            stop_ = true;
        }
        cv_.notify_all();
        if (thr_.joinable()) thr_.join();
        if (done_ev_) {
            CloseHandle(done_ev_);
            done_ev_ = nullptr;
        }
    }

    SyncNpuThread(const SyncNpuThread&) = delete;
    SyncNpuThread& operator=(const SyncNpuThread&) = delete;

    HANDLE done_event() const { return done_ev_; }

    void start(std::function<void()> fn) {
        wait_no_throw();
        {
            std::lock_guard<std::mutex> lk(mu_);
            job_ = std::move(fn);
            err_ = nullptr;
            has_job_ = true;
            busy_ = true;
            if (done_ev_) ResetEvent(done_ev_);
        }
        cv_.notify_one();
    }

    void wait() {
        std::unique_lock<std::mutex> lk(mu_);
        done_cv_.wait(lk, [&]() { return !busy_; });
        if (err_) {
            auto ep = err_;
            err_ = nullptr;
            std::rethrow_exception(ep);
        }
    }

private:
    void wait_no_throw() noexcept {
        std::unique_lock<std::mutex> lk(mu_);
        done_cv_.wait(lk, [&]() { return !busy_; });
        err_ = nullptr;
    }

    std::mutex mu_;
    std::condition_variable cv_;
    std::condition_variable done_cv_;
    std::function<void()> job_;
    std::exception_ptr err_;
    HANDLE done_ev_ = nullptr;
    bool has_job_ = false;
    bool busy_ = false;
    bool stop_ = false;
    std::thread thr_;
};
#endif

} // namespace hexen::sync
