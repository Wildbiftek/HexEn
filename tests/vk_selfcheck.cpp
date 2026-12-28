#include "vk_selfcheck.hpp"

#include <cassert>
#include <cstdio>

int main() {
    using namespace hexen::vk_check;

    VkSelfCheckCache cache;
    assert(cache.needs_check("32.0.187.1", "buildA", 81u));

    // 1. Clean X2-90 / V81 entry passes all checks and is Auto-eligible.
    VkSelfCheckEntry e81{};
    e81.hdr_max_err = 0.0;
    e81.sdr_max_err = 0.0;
    e81.degraded_max_err = 0.0005;
    e81.ion_coherent = true;
    e81.device_name = "Adreno X2-90";
    cache.record("32.0.187.1", "buildA", 81u, e81);
    const auto* got = cache.find("32.0.187.1", "buildA", 81u);
    assert(got && got->passed && got->auto_eligible && got->hdr_ok && got->sdr_ok && got->degraded_ok);

    // 2. New driver version or new HexEn build invalidates the cache key cleanly.
    assert(cache.needs_check("32.0.199.0", "buildA", 81u));
    assert(cache.needs_check("32.0.187.1", "buildB", 81u));

    // 3. Snapdragon X / V73 passes manual Vulkan check but stays gated off Auto until validated.
    VkSelfCheckEntry e73 = e81;
    e73.device_name = "Adreno X1-85";
    cache.record("31.0.96.0", "buildA", 73u, e73);
    const auto* got73 = cache.find("31.0.96.0", "buildA", 73u);
    assert(got73 && got73->passed && !got73->auto_eligible);

    // 4. Broken SDR BGRA8->RGBA8 import fails the gate even when HDR passes.
    VkSelfCheckEntry bad_sdr = e81;
    bad_sdr.sdr_max_err = 0.5;
    cache.record("32.0.200.0", "buildA", 81u, bad_sdr);
    const auto* got_bad = cache.find("32.0.200.0", "buildA", 81u);
    assert(got_bad && !got_bad->passed && !got_bad->auto_eligible && got_bad->hdr_ok && !got_bad->sdr_ok);

    // 5. Broken degraded-extension fallback fails the gate.
    VkSelfCheckEntry bad_deg = e81;
    bad_deg.degraded_max_err = 0.05;
    cache.record("32.0.201.0", "buildA", 81u, bad_deg);
    const auto* got_deg = cache.find("32.0.201.0", "buildA", 81u);
    assert(got_deg && !got_deg->passed && !got_deg->degraded_ok);

    // 6. Step 7a: VkSyncSelfCheckPolicy persists Pass and ParityFail ONLY;
    //    TransientError (timeout/exception) is NOT persisted and retries with cooldown & cap.
    {
        std::map<std::string, bool> disk;
        VkSyncSelfCheckPolicy pol;
        const std::string key = make_vk_selfcheck_key("32.0.250.0", "buildX", 81u);
        bool cached_ok = false;

        // First attempt allowed at t=1000 ms
        assert(pol.should_run(disk, key, 1000.0, &cached_ok) && !cached_ok);
        // Transient exception -> MUST NOT persist to disk!
        assert(!pol.record_outcome(disk, key, VkSyncCheckOutcome::TransientError, 1000.0));
        assert(disk.find(key) == disk.end());
        // Within 15 s cooldown -> do not hammer GPU
        assert(!pol.should_run(disk, key, 5000.0, &cached_ok) && !cached_ok);
        // After cooldown -> retry #2 allowed
        assert(pol.should_run(disk, key, 17000.0, &cached_ok) && !cached_ok);
        // Second transient failure -> still NOT persisted, but retry cap (2) now stops session retries
        assert(!pol.record_outcome(disk, key, VkSyncCheckOutcome::TransientError, 17000.0));
        assert(disk.find(key) == disk.end());
        assert(!pol.should_run(disk, key, 100000.0, &cached_ok) && !cached_ok);

        // Next session (fresh policy, same disk cache): because transient failure wasn't persisted,
        // it tries again and on Pass persists true!
        VkSyncSelfCheckPolicy next_session;
        assert(next_session.should_run(disk, key, 1000.0, &cached_ok) && !cached_ok);
        assert(next_session.record_outcome(disk, key, VkSyncCheckOutcome::Pass, 1000.0));
        assert(disk[key] == true);
        assert(!next_session.should_run(disk, key, 2000.0, &cached_ok) && cached_ok);

        // Real ParityFail IS persisted as false and never retried on the same key!
        const std::string bad_key = make_vk_selfcheck_key("32.0.251.0", "buildX", 81u);
        assert(next_session.should_run(disk, bad_key, 1000.0, &cached_ok));
        assert(next_session.record_outcome(disk, bad_key, VkSyncCheckOutcome::ParityFail, 1000.0));
        assert(disk.count(bad_key) == 1 && disk[bad_key] == false);
        assert(!next_session.should_run(disk, bad_key, 999999.0, &cached_ok) && !cached_ok);
    }

    std::printf("[vk_selfcheck] ALL TESTS PASSED\n");
    return 0;
}
