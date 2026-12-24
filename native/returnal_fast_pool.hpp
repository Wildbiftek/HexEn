#pragma once

#include <atomic>
#include <algorithm>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace returnal_fast {

// Owner-thread feedback. Leave room for capture, presentation and the game.
// Try one fewer helper only after sustained headroom. Two expensive frames
// restore the normal budget, with a longer hold before the next trial.
struct SharedBudget {
    int helpers = 3, light = 0, heavy = 0, hold = 0, samples = 0;
    void observe(double compose_ms, double period_ms) {
        if (!(period_ms >= 4 && period_ms <= 50 && compose_ms > 0)) {
            *this = {};
            return;
        }
        const double budget = std::clamp(period_ms, 8.0, 16.67);
        if (helpers == 3) {
            if (hold) { --hold; return; }
            if (compose_ms < budget * .30) ++light;
            if (++samples == 24) {
                if (light >= 22) helpers = 2;
                samples = light = 0;
            }
        } else {
            heavy = compose_ms > budget * .38 ? heavy + 1 : 0;
            if (heavy >= 2 || compose_ms > budget * .5) {
                helpers = 3;
                heavy = 0;
                hold = 96;
            }
        }
    }
};

// Low-latency reusable worker pool for parallel bands and CPU/NPU overlap.
// All worker threads stay resident across frames and park cleanly when idle.
class ThreadPool {
public:
    explicit ThreadPool(int threads, bool track=false) : count_(threads > 1 ? threads : 1), count_batches_(track) {
        if (count_ > 1) {
            try {
                workers_.reserve(size_t(count_ - 1));
                for (int id = 1; id < count_; ++id)
                    workers_.emplace_back([this, id] { worker_loop(id); });
            } catch (...) {
                stop();
                throw;
            }
        }
    }

    ~ThreadPool() { stop(); }

    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;

    int size() const { return count_; }
    // Producer-only experiment. Retain the logical band layout and summation
    // order. No helper notification is necessary for these synchronous jobs.
    uint64_t inline_batches() const { return inline_batches_; }
    uint64_t worker_wakes() const { return worker_wakes_.load(std::memory_order_relaxed); }
    template<typename Fn> void small_job(bool inline_job, Fn&& fn) {
        struct Restore {
            bool& flag;
            bool saved;
            ~Restore() { flag=saved; }
        } restore{inline_jobs_,inline_jobs_};
        inline_jobs_=inline_job;
        fn();
    }
    size_t batches() const { return batches_; }

    // Owner thread only, between jobs. Limit simultaneous helpers, not the
    // logical band count. A late helper is never required to start a band.
    void set_share_cpu(bool on) {
        share_cpu_ = on;
        if (!on) budget_ = {};
    }
    bool share_cpu() const { return share_cpu_; }
    void set_balance_compose(bool on) { balance_compose_ = on; }

    // A logical band owns one scratch buffer for the entire callback.
    // Claim smaller strips within that callback without waking extra helpers.
    template<class Fn>
    void compose_rows(int height, Fn&& fn) {
        if (!balance_compose_ || !share_cpu_ || count_ == 1) {
            parallel_for([&](int band, int n) {
                fn(band, height * band / n, height * (band + 1) / n);
            });
            return;
        }
        const int strips = 2 * count_;
        std::atomic<int> next{0};
        parallel_for([&](int band, int) {
            for (;;) {
                const int i = next.fetch_add(1, std::memory_order_relaxed);
                if (i >= strips) break;
                fn(band, height * i / strips, height * (i + 1) / strips);
            }
        });
    }

    bool observe_shared_cost(double compose_ms, double period_ms) {
        if (!share_cpu_ || count_ < 4) return false;
        budget_.observe(compose_ms, period_ms);
        return budget_.helpers == 2;
    }

    // Run `fn(band, count_)` synchronously across all `count_` threads (band 0 on caller).
    template <typename Fn>
    void parallel_for(Fn&& fn) {
        if (count_ == 1) {
            fn(0, 1);
            return;
        }
        if(count_batches_) ++batches_;
        if(inline_jobs_) {
            ++inline_batches_;
            for(int band=0;band<count_;++band) fn(band,count_);
            return;
        }
        auto task = [&](int band) { fn(band, count_); };
        if (share_cpu_) dispatch_shared(task);
        else dispatch_sync(task);
    }

    // Launch `fn(band, worker_count)` asynchronously on background workers 1..(count_-1)
    // so the calling thread can run another task (e.g. Hexagon NPU graph.execute()).
    // Must be paired with wait_async() before any subsequent pool call.
    template <typename Fn>
    void launch_async_workers(Fn&& fn) {
        if (count_ == 1) {
            fn(0, 1);
            return;
        }
        const int bg = count_ - 1;
        async_fn_ = [f = std::forward<Fn>(fn), bg](int id) { f(id - 1, bg); };
        current_fn_ = &async_fn_;
        remaining_.store(bg, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ++generation_;
        }
        cv_.notify_all();
    }

    void wait_async() {
        if (count_ == 1) return;
        wait_remaining();
        current_fn_ = nullptr;
        async_fn_ = nullptr;
    }

private:
    // Lock-free band claiming during cooperative dispatch eliminates per-band
    // mutex contention while preserving strict task lifetime boundaries.
    void run_shared_lockfree(std::function<void(int)>* fn, int count) {
        int done_local = 0;
        for (;;) {
            const int band = atomic_next_band_.fetch_add(1, std::memory_order_relaxed);
            if (band >= count) break;
            (*fn)(band);
            ++done_local;
        }
        const bool last_work = (done_local > 0) &&
            (atomic_unfinished_.fetch_sub(done_local, std::memory_order_acq_rel) == done_local);
        const bool last_helper =
            (atomic_active_helpers_.fetch_sub(1, std::memory_order_acq_rel) == 1);
        if (last_work || last_helper) {
            std::lock_guard<std::mutex> notify_lk(mutex_);
            shared_done_.notify_one();
        }
    }

    void dispatch_shared(std::function<void(int)> task) {
        const int count = count_;
        const int wake = std::min(count - 1, budget_.helpers);
        std::unique_lock<std::mutex> lock(mutex_);
        atomic_next_band_.store(1, std::memory_order_relaxed);
        atomic_unfinished_.store(count, std::memory_order_release);
        atomic_active_helpers_.store(0, std::memory_order_relaxed);
        helpers_ = wake;
        shared_task_ = &task;
        ++generation_;
        lock.unlock();
        for (int i = 0; i < wake; ++i) cv_.notify_one();

        int done_local = 1;
        task(0);
        for (;;) {
            const int band = atomic_next_band_.fetch_add(1, std::memory_order_relaxed);
            if (band >= count) break;
            task(band);
            ++done_local;
        }
        atomic_unfinished_.fetch_sub(done_local, std::memory_order_acq_rel);

        lock.lock();
        // Prevent any late helper from entering this generation while we drain.
        helpers_ = 0;
        if (atomic_unfinished_.load(std::memory_order_acquire) != 0 ||
            atomic_active_helpers_.load(std::memory_order_acquire) != 0) {
            shared_done_.wait(lock, [this] {
                return atomic_unfinished_.load(std::memory_order_acquire) == 0 &&
                       atomic_active_helpers_.load(std::memory_order_acquire) == 0;
            });
        }
        // A helper waking after this point must skip this generation, not
        // fall through to the separate fixed-band callback.
        shared_task_ = nullptr;
        shared_finished_ = generation_;
    }

    void dispatch_sync(std::function<void(int)> task) {
        current_fn_ = &task;
        const int bg = count_ - 1;
        remaining_.store(bg, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ++generation_;
        }
        cv_.notify_all();
        task(0);
        wait_remaining();
        current_fn_ = nullptr;
    }

    void wait_remaining() {
        // Brief spin before sleeping avoids kernel wakeup latency without starving live games.
        for (int spin = 0; spin < 200; ++spin) {
            if (remaining_.load(std::memory_order_acquire) == 0) return;
            #if defined(__aarch64__)
            asm volatile("yield" ::: "memory");
            #endif
        }
        std::unique_lock<std::mutex> lock(done_mutex_);
        done_cv_.wait(lock, [this] { return remaining_.load(std::memory_order_acquire) == 0; });
    }

    void stop() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopping_ = true;
            ++generation_;
        }
        cv_.notify_all();
        for (auto& t : workers_)
            if (t.joinable()) t.join();
        workers_.clear();
    }

    void worker_loop(int id) {
        #ifdef _WIN32
        // Yield CPU priority to foreground games so overlay never causes game frame-time stutter.
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        #endif
        size_t seen = 0;
        for (;;) {
            {
                std::unique_lock<std::mutex> lock(mutex_);
                // Count completed condition waits, excluding jobs already queued
                // when the worker reached the lock and shutdown notifications.
                const bool parked=count_batches_ && generation_==seen;
                cv_.wait(lock, [this, seen] { return stopping_ || generation_ != seen; });
                if (stopping_) return;
                if(parked) worker_wakes_.fetch_add(1,std::memory_order_relaxed);
                seen = generation_;
                if (shared_task_) {
                    if (helpers_ > 0) {
                        --helpers_;
                        atomic_active_helpers_.fetch_add(1, std::memory_order_relaxed);
                        auto* fn = shared_task_;
                        const int count = count_;
                        lock.unlock();
                        run_shared_lockfree(fn, count);
                    }
                    continue;
                }
                if (seen == shared_finished_) continue;
            }
            (*current_fn_)(id);
            if (remaining_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                std::lock_guard<std::mutex> lock(done_mutex_);
                done_cv_.notify_one();
            }
        }
    }

    int count_;
    std::vector<std::thread> workers_;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::mutex done_mutex_;
    std::condition_variable done_cv_;
    size_t generation_ = 0;
    size_t shared_finished_ = 0;
    size_t batches_=0;
    uint64_t inline_batches_=0;
    const bool count_batches_;
    std::atomic<uint64_t> worker_wakes_{0};
    bool inline_jobs_=false;
    bool share_cpu_ = false;
    SharedBudget budget_;
    bool balance_compose_ = false;
    int helpers_ = 0;
    std::atomic<int> atomic_next_band_{0};
    std::atomic<int> atomic_unfinished_{0};
    std::atomic<int> atomic_active_helpers_{0};
    std::function<void(int)>* shared_task_ = nullptr;
    std::condition_variable shared_done_;
    bool stopping_ = false;
    std::atomic<int> remaining_{0};
    std::function<void(int)>* current_fn_ = nullptr;
    std::function<void(int)> async_fn_;
};

} // namespace returnal_fast
