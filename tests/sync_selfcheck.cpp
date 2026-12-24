#include "sync_selfcheck.hpp"
#include <cassert>
#include <cmath>
#include <limits>
#include <vector>

using hexen::sync::SyncSelfCheckCache;
using hexen::sync::SyncSelfCheckEntry;
using hexen::sync::fill_synthetic_hdr_frame_f32;
using hexen::sync::make_selfcheck_key;

int main() {
    // 1. Key formatting & uniqueness across driver, build, and preset.
    assert(make_selfcheck_key("32.0.195.0", "abcd1234", "2x_320_384") == "32.0.195.0|abcd1234|2x_320_384");
    assert(make_selfcheck_key("", "b1", "1x_384") == "-|b1|1x_384");

    // 2. Threshold validation matching sync_audit limits (RMS 0.0005, max 0.01).
    assert(SyncSelfCheckCache::metrics_pass(0.0, 0.0));
    assert(SyncSelfCheckCache::metrics_pass(0.0005, 0.01));
    assert(!SyncSelfCheckCache::metrics_pass(0.000501, 0.005));
    assert(!SyncSelfCheckCache::metrics_pass(0.0002, 0.0101));
    assert(!SyncSelfCheckCache::metrics_pass(-0.0001, 0.0));
    assert(!SyncSelfCheckCache::metrics_pass(std::numeric_limits<double>::quiet_NaN(), 0.0));

    // 3. Cache storage, lookup, and invalidation on driver, build, or preset change.
    SyncSelfCheckCache cache;
    assert(cache.needs_check("32.0.195.0", "build_a", "2x_320_384"));

    SyncSelfCheckEntry e_ok{true, 0.00038, 0.0058, "2026-12-24T09:00:00Z", "ok"};
    cache.record("32.0.195.0", "build_a", "2x_320_384", e_ok);
    assert(!cache.needs_check("32.0.195.0", "build_a", "2x_320_384"));
    const auto* got = cache.find("32.0.195.0", "build_a", "2x_320_384");
    assert(got != nullptr && got->passed && std::abs(got->worst_rms - 0.00038) < 1e-9);

    // Changing driver, HexEn build, or preset invalidates cache lookup.
    assert(cache.needs_check("32.0.196.0", "build_a", "2x_320_384"));
    assert(cache.needs_check("32.0.195.0", "build_b", "2x_320_384"));
    assert(cache.needs_check("32.0.195.0", "build_a", "1x_384"));

    // Failed check stays cached as passed=false.
    SyncSelfCheckEntry e_bad{false, 0.0021, 0.045, "2026-12-24T09:01:00Z", "rms exceeded"};
    cache.record("32.0.196.0", "build_a", "2x_320_384", e_bad);
    assert(!cache.needs_check("32.0.196.0", "build_a", "2x_320_384"));
    const auto* got_bad = cache.find("32.0.196.0", "build_a", "2x_320_384");
    assert(got_bad != nullptr && !got_bad->passed);

    // 4. Synthetic HDR frame generator produces bounded finite scRGB HDR pixels and varies by frame.
    std::vector<float> f0, f5;
    fill_synthetic_hdr_frame_f32(0, 640, 360, f0);
    fill_synthetic_hdr_frame_f32(5, 640, 360, f5);
    assert(f0.size() == 640u * 360u * 4u);
    float max_v = 0.0f;
    int diffs = 0;
    for (size_t i = 0; i < f0.size(); ++i) {
        assert(std::isfinite(f0[i]) && f0[i] >= 0.0f && f0[i] <= 2.5f);
        assert(std::isfinite(f5[i]) && f5[i] >= 0.0f && f5[i] <= 2.5f);
        max_v = std::max(max_v, f5[i]);
        if (std::abs(f0[i] - f5[i]) > 1e-4f) ++diffs;
    }
    assert(max_v > 1.5f); // Contains specular highlights > white.
    assert(diffs > 100000);

    // 5. SDR self-check limits and BGRA8 generator.
    assert(SyncSelfCheckCache::sdr_metrics_pass(1.0 / 255.0, 4.0 / 255.0));
    assert(!SyncSelfCheckCache::sdr_metrics_pass(1.05 / 255.0, 2.0 / 255.0));
    assert(!SyncSelfCheckCache::sdr_metrics_pass(0.5 / 255.0, 4.1 / 255.0));
    std::vector<uint8_t> s0, s5;
    hexen::sync::fill_synthetic_sdr_frame_bgra8(0, 640, 360, s0);
    hexen::sync::fill_synthetic_sdr_frame_bgra8(5, 640, 360, s5);
    assert(s0.size() == 640u * 360u * 4u);
    assert(s0[(24 * 640 + 60) * 4 + 3] == 255u);
    assert(s0 != s5);
    return 0;
}
