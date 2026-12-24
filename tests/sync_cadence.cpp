#include <cassert>
#include <cmath>
#include <vector>
#include "sync_cadence.hpp"

int main() {
    using hexen::sync::CadenceLock;
    constexpr double k120HzMs = 1000.0 / 120.0;

    // 1. Solver checks at 120 Hz:
    {
        int k = 0, m = 0;
        // 60 FPS with 320->384 (~21 ms p95 work): must choose k=4, m=2 (never k=3!)
        assert(CadenceLock::solve_pair(16.6667, k120HzMs, 21.2, k, m));
        assert(k == 4 && m == 2);

        // 60 FPS with 1x_384 (~11 ms p95 work): must choose k=2, m=1
        assert(CadenceLock::solve_pair(16.6667, k120HzMs, 11.0, k, m));
        assert(k == 2 && m == 1);

        // 60 FPS with 15.3 ms work + 1.5 ms spare = 16.8 > 16.67: too tight for k=2, picks k=4, m=2
        assert(CadenceLock::solve_pair(16.6667, k120HzMs, 15.3, k, m));
        assert(k == 4 && m == 2);

        // 30 FPS with 22 ms work: must choose k=4, m=1
        assert(CadenceLock::solve_pair(33.3333, k120HzMs, 22.0, k, m));
        assert(k == 4 && m == 1);

        // Never k=3 on 60 FPS even if work is large (e.g. 22 ms): cannot match 3*8.33=25 ms to 60 FPS
        for (double w : {5.0, 11.0, 16.0, 22.0, 23.0}) {
            if (CadenceLock::solve_pair(16.6667, k120HzMs, w, k, m)) {
                assert(k != 3);
            }
        }

        // Irregular 48 FPS (20.83 ms): 20.83 matches none of 1..4 refreshes within 2% for m=1..4 -> unlocked
        assert(!CadenceLock::solve_pair(20.8333, k120HzMs, 14.0, k, m));
    }

    // 2. Full CadenceLock lifecycle on 60 FPS with 320->384 (k=4, m=2), including WGC skip ingestion:
    {
        CadenceLock lock;
        double ts = 1000.0;
        for (int i = 0; i < 10; ++i) {
            ts += 16.6667;
            auto d = lock.decide({ts}, 0, k120HzMs);
            if (i < 8) {
                assert(!d.locked && d.action == CadenceLock::Action::Take && d.sync_interval == 1);
                lock.observe_work(21.0);
            } else if (i == 8) {
                assert(d.locked && d.k == 4 && d.m == 2 && d.action == CadenceLock::Action::Take);
                assert(d.sync_interval == 4);
                lock.observe_work(21.0);
            } else {
                // First source frame after Take must be Skip (m=2)
                assert(d.locked && d.action == CadenceLock::Action::Skip);
            }
        }
        // Next frame should be Take (m=2)
        ts += 16.6667;
        auto d2 = lock.decide({ts}, 0, k120HzMs);
        assert(d2.locked && d2.action == CadenceLock::Action::Take && d2.sync_interval == 4);
        lock.observe_work(21.0);

        // If a frame fell behind (1 dropped frame included in wgc_stamps_ms + dropped=1), jump to newest Take!
        double ts_drop = ts + 16.6667;
        double ts_new = ts_drop + 16.6667;
        auto d3 = lock.decide({ts_drop, ts_new}, 1, k120HzMs);
        assert(d3.locked && d3.action == CadenceLock::Action::Take && d3.sync_interval == 4);
        lock.observe_work(21.0);

        // Single outlier interval does not unlock
        ts = ts_new + 25.0;
        auto d4 = lock.decide({ts}, 0, k120HzMs);
        assert(d4.locked);

        // Four consecutive wandering intervals (e.g. drops to ~46 FPS / 21.7 ms) MUST unlock
        for (int w = 0; w < 4; ++w) {
            ts += 21.7;
            d4 = lock.decide({ts}, 0, k120HzMs);
        }
        assert(!d4.locked && d4.action == CadenceLock::Action::Take && d4.sync_interval == 1);
        assert(lock.stats().unlocks == 1);
    }

    // 3. Miss rate > 2% unlocks (1/50 = 2% stays locked; 2 misses in <= 50 frames unlocks)
    {
        CadenceLock lock;
        double ts = 5000.0;
        for (int i = 0; i < 9; ++i) {
            ts += 16.6667;
            auto d = lock.decide({ts}, 0, k120HzMs);
            lock.observe_work(11.0);
        }
        assert(lock.is_locked() && lock.locked_k() == 2 && lock.locked_m() == 1);
        // 1 miss out of 20 frames -> stay locked until a 2nd miss proves >2%
        ts += 16.6667;
        assert(lock.decide({ts}, 0, k120HzMs).action == CadenceLock::Action::Take);
        lock.observe_work(20.0); // > 2 * 8.333
        assert(lock.is_locked());
        for (int i = 0; i < 19; ++i) {
            ts += 16.6667;
            assert(lock.decide({ts}, 0, k120HzMs).action == CadenceLock::Action::Take);
            lock.observe_work(11.0);
        }
        assert(lock.is_locked()); // 1/20 during warmup < 2 misses -> still locked; wait for 2nd miss
        ts += 16.6667;
        assert(lock.decide({ts}, 0, k120HzMs).action == CadenceLock::Action::Take);
        lock.observe_work(20.0); // 2nd miss in window (2/22 > 2%) -> unlocks!
        assert(!lock.is_locked());
        assert(lock.stats().unlocks == 1);
    }

    // 4. Step 4a Thermal Hot min_m=2 composition:
    // (2,1) lock upgrades smoothly to (4,2) with zero unlock, and stays locked at (4,2).
    {
        CadenceLock lock;
        double ts = 9000.0;
        for (int i = 0; i < 9; ++i) {
            ts += 16.6667;
            auto d = lock.decide({ts}, 0, k120HzMs, 1);
            lock.observe_work(11.0);
        }
        assert(lock.is_locked() && lock.locked_k() == 2 && lock.locked_m() == 1);
        const uint64_t unlocks_before = lock.stats().unlocks;

        ts += 16.6667;
        auto du = lock.decide({ts}, 0, k120HzMs, 2);
        assert(du.locked && du.k == 4 && du.m == 2 && du.sync_interval == 4 && du.action == CadenceLock::Action::Take);
        assert(lock.stats().unlocks == unlocks_before);
        ts += 16.6667;
        auto ds = lock.decide({ts}, 0, k120HzMs, 2);
        assert(ds.locked && ds.k == 4 && ds.m == 2 && ds.action == CadenceLock::Action::Skip);
        ts += 16.6667;
        auto dt = lock.decide({ts}, 0, k120HzMs, 2);
        assert(dt.locked && dt.k == 4 && dt.m == 2 && dt.action == CadenceLock::Action::Take);
    }
    return 0;
}
