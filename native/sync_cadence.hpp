#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <vector>

namespace hexen::sync {

// Integer refresh-cadence lock for Sync mode (--sync-cadence).
// Estimates game cadence from true WGC arrival timestamps (including skipped
// frames), checks rolling work time (excluding wait and Present), and chooses an
// integer (k refreshes per m game frames) only when k*refresh matches m*game
// within 2% and p95 work fits with >= 1.5 ms spare. Never uses timer waits:
// pacing comes solely from selecting every m-th game frame and DXGI Present1(k).
class CadenceLock {
public:
    enum class Action : int {
        Take = 0,
        Skip = 1,
    };

    struct Decision {
        Action action = Action::Take;
        uint32_t sync_interval = 1u;
        bool locked = false;
        int k = 1;
        int m = 1;
        double game_ms = 0.0;
        double work_p95_ms = 0.0;
    };

    struct Stats {
        uint64_t locked_frames = 0;
        uint64_t unlocked_frames = 0;
        uint64_t skipped_frames = 0;
        uint64_t locks = 0;
        uint64_t unlocks = 0;
        int last_k = 1;
        int last_m = 1;
        double last_game_ms = 0.0;
        double last_refresh_ms = 0.0;
        double last_work_p95_ms = 0.0;
    };

    static constexpr double kTolerance = 0.02;          // 2% cadence tolerance
    static constexpr double kSpareMs = 1.5;             // >= 1.5 ms headroom in k*refresh
    static constexpr size_t kMinSteadyIntervals = 8;    // 8 consecutive steady intervals to lock
    static constexpr size_t kMinWorkSamples = 8;        // need >= 8 work timings to size p95
    static constexpr int kMaxWanderStreak = 4;          // 4 consecutive >2% game intervals unlock
    static constexpr size_t kWorkRingCap = 32;
    static constexpr size_t kWgcRingCap = 32;
    static constexpr size_t kMissWindowCap = 50;
    static constexpr size_t kMinMissWindowForUnlock = 20;

    void reset() {
        locked_ = false;
        k_ = 1;
        m_ = 1;
        target_game_ms_ = 0.0;
        refresh_ms_ = 0.0;
        last_wgc_ms_ = 0.0;
        steady_ref_ms_ = 0.0;
        steady_sum_ms_ = 0.0;
        steady_count_ = 0;
        wander_streak_ = 0;
        source_frames_since_present_ = 0;
        wgc_intervals_.clear();
        work_samples_.clear();
        miss_window_.clear();
        stats_ = {};
    }

    bool is_locked() const { return locked_; }
    int locked_k() const { return locked_ ? k_ : 1; }
    int locked_m() const { return locked_ ? m_ : 1; }
    const Stats& stats() const { return stats_; }

    // Record Sync host+NPU processing time (excluding capture wait and Present).
    // Also tracks whether this frame overran the locked k-refresh budget.
    void observe_work(double work_ms) {
        if (!std::isfinite(work_ms) || work_ms < 0.0) return;
        if (work_samples_.size() == kWorkRingCap) work_samples_.erase(work_samples_.begin());
        work_samples_.push_back(work_ms);
        stats_.last_work_p95_ms = work_p95_ms();

        if (!locked_) return;
        const bool miss = (refresh_ms_ > 0.0) && (work_ms > double(k_) * refresh_ms_);
        if (miss_window_.size() == kMissWindowCap) miss_window_.erase(miss_window_.begin());
        miss_window_.push_back(miss ? uint8_t(1) : uint8_t(0));
        if (miss_exceeds_limit()) {
            unlock_internal();
        }
    }

    // Solve integer (k, m) with k in 1..4, m in min_m..4 maximizing kept frame rate (smallest m).
    static bool solve_pair(double game_ms, double refresh_ms, double work_p95_ms, int& out_k, int& out_m, int min_m = 1) {
        if (!(game_ms >= 3.0 && game_ms <= 250.0 && refresh_ms >= 3.0 && refresh_ms <= 25.0)) return false;
        for (int m = std::clamp(min_m, 1, 4); m <= 4; ++m) {
            const double target_ms = double(m) * game_ms;
            for (int k = 1; k <= 4; ++k) {
                const double held_ms = double(k) * refresh_ms;
                const double rel_err = std::fabs(held_ms - target_ms) / target_ms;
                if (rel_err <= kTolerance && (work_p95_ms + kSpareMs) <= held_ms) {
                    out_k = k;
                    out_m = m;
                    return true;
                }
            }
        }
        return false;
    }

    // Ingest all WGC timestamps observed during drain_latest (including dropped ones)
    // and return Take/Skip plus the Present1 SyncInterval for this frame.
    Decision decide(const std::vector<double>& wgc_stamps_ms, size_t dropped_count, double refresh_ms, int min_m = 1) {
        min_m = std::clamp(min_m, 1, 4);
        if (refresh_ms >= 3.0 && refresh_ms <= 25.0) {
            refresh_ms_ = refresh_ms;
            stats_.last_refresh_ms = refresh_ms;
        }
        ingest_wgc(wgc_stamps_ms);

        // Count true source frames represented by this wakeup (1 returned + any dropped).
        const uint64_t arrived_frames = 1ull + uint64_t(dropped_count);
        source_frames_since_present_ += arrived_frames;

        const double g_ms = median_wgc_ms();
        const double wp95 = work_p95_ms();
        stats_.last_game_ms = g_ms;
        stats_.last_work_p95_ms = wp95;

        bool just_locked = false;
        if (locked_ && m_ < min_m) {
            int cand_k = 1, cand_m = 1;
            if (solve_pair(target_game_ms_, refresh_ms_, wp95, cand_k, cand_m, min_m)) {
                k_ = cand_k;
                m_ = cand_m;
                miss_window_.clear();
                source_frames_since_present_ = 0;
                ++stats_.locks;
                just_locked = true;
            } else {
                unlock_internal();
            }
        }
        if (!locked_) {
            just_locked = try_lock(g_ms, wp95, min_m);
        }

        if (!locked_) {
            source_frames_since_present_ = 0;
            ++stats_.unlocked_frames;
            stats_.last_k = 1;
            stats_.last_m = 1;
            return {Action::Take, 1u, false, 1, 1, g_ms, wp95};
        }

        if (!just_locked && m_ > 1 && source_frames_since_present_ < uint64_t(m_)) {
            ++stats_.skipped_frames;
            return {Action::Skip, uint32_t(k_), true, k_, m_, target_game_ms_, wp95};
        }

        // At m-th frame or behind (>= m): jump straight to the newest frame.
        source_frames_since_present_ = 0;
        ++stats_.locked_frames;
        stats_.last_k = k_;
        stats_.last_m = m_;
        return {Action::Take, uint32_t(k_), true, k_, m_, target_game_ms_, wp95};
    }

    double work_p95_ms() const {
        if (work_samples_.empty()) return 0.0;
        std::vector<double> sorted = work_samples_;
        std::sort(sorted.begin(), sorted.end());
        const double rank = 0.95 * double(sorted.size() - 1);
        const size_t lo = size_t(std::floor(rank));
        const size_t hi = std::min(sorted.size() - 1, lo + 1);
        const double frac = rank - double(lo);
        return sorted[lo] + frac * (sorted[hi] - sorted[lo]);
    }

    double median_wgc_ms() const {
        if (wgc_intervals_.empty()) return 0.0;
        std::vector<double> sorted = wgc_intervals_;
        std::sort(sorted.begin(), sorted.end());
        const size_t n = sorted.size();
        return (n & 1u) ? sorted[n / 2] : 0.5 * (sorted[n / 2 - 1] + sorted[n / 2]);
    }

private:
    void ingest_wgc(const std::vector<double>& stamps_ms) {
        for (double s : stamps_ms) {
            if (!std::isfinite(s) || s <= 0.0) continue;
            if (last_wgc_ms_ > 0.0 && s > last_wgc_ms_) {
                const double dt = s - last_wgc_ms_;
                if (dt >= 3.0 && dt <= 250.0) {
                    if (wgc_intervals_.size() == kWgcRingCap) wgc_intervals_.erase(wgc_intervals_.begin());
                    wgc_intervals_.push_back(dt);

                    if (locked_) {
                        const bool wander = std::fabs(dt - target_game_ms_) > kTolerance * target_game_ms_;
                        if (wander) {
                            if (++wander_streak_ >= kMaxWanderStreak) {
                                unlock_internal();
                            }
                        } else {
                            wander_streak_ = 0;
                        }
                    }

                    if (!locked_) {
                        if (steady_count_ == 0 ||
                            std::fabs(dt - steady_ref_ms_) > kTolerance * steady_ref_ms_) {
                            steady_ref_ms_ = dt;
                            steady_sum_ms_ = dt;
                            steady_count_ = 1;
                        } else {
                            steady_sum_ms_ += dt;
                            ++steady_count_;
                            steady_ref_ms_ = steady_sum_ms_ / double(steady_count_);
                        }
                    }
                }
            }
            if (s > last_wgc_ms_) last_wgc_ms_ = s;
        }
    }

    bool try_lock(double game_ms, double wp95, int min_m = 1) {
        if (steady_count_ < kMinSteadyIntervals || work_samples_.size() < kMinWorkSamples) return false;
        int cand_k = 1, cand_m = 1;
        if (!solve_pair(game_ms, refresh_ms_, wp95, cand_k, cand_m, min_m)) return false;
        locked_ = true;
        k_ = cand_k;
        m_ = cand_m;
        target_game_ms_ = game_ms;
        wander_streak_ = 0;
        miss_window_.clear();
        ++stats_.locks;
        return true;
    }

    bool miss_exceeds_limit() const {
        if (miss_window_.size() < kMinMissWindowForUnlock) return false;
        size_t misses = 0;
        for (uint8_t v : miss_window_) misses += v;
        if (miss_window_.size() < kMissWindowCap && misses < 2) return false;
        return misses * 50u > miss_window_.size();
    }

    void unlock_internal() {
        if (!locked_) return;
        locked_ = false;
        k_ = 1;
        m_ = 1;
        target_game_ms_ = 0.0;
        steady_ref_ms_ = 0.0;
        steady_sum_ms_ = 0.0;
        steady_count_ = 0;
        wander_streak_ = 0;
        miss_window_.clear();
        source_frames_since_present_ = 0;
        ++stats_.unlocks;
    }

    bool locked_ = false;
    int k_ = 1;
    int m_ = 1;
    double target_game_ms_ = 0.0;
    double refresh_ms_ = 0.0;
    double last_wgc_ms_ = 0.0;
    double steady_ref_ms_ = 0.0;
    double steady_sum_ms_ = 0.0;
    size_t steady_count_ = 0;
    int wander_streak_ = 0;
    uint64_t source_frames_since_present_ = 0;
    std::vector<double> wgc_intervals_;
    std::vector<double> work_samples_;
    std::vector<uint8_t> miss_window_;
    Stats stats_;
};

} // namespace hexen::sync
