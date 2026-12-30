#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "flow_steps.hpp"

using namespace hexen::flow_steps;

static int failures = 0;
#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        std::fprintf(stderr, "FAIL: %s (%s:%d)\n", (msg), __FILE__, __LINE__); \
        ++failures; \
    } \
} while (0)

static uint16_t float_to_half_portable(float v) {
#if defined(__aarch64__)
    __fp16 h = __fp16(v);
    uint16_t bits = 0;
    std::memcpy(&bits, &h, 2);
    return bits;
#else
    uint32_t u = 0;
    std::memcpy(&u, &v, 4);
    const uint32_t sign = (u >> 16u) & 0x8000u;
    int exp = int((u >> 23u) & 0xFFu) - 127 + 15;
    uint32_t mant = u & 0x007FFFFFu;
    if (exp <= 0) return uint16_t(sign);
    if (exp >= 31) return uint16_t(sign | 0x7C00u);
    return uint16_t(sign | (uint32_t(exp) << 10u) | (mant >> 13u));
#endif
}

static std::vector<float> make_textured_scene(int w, int h, float shift_x, float shift_y,
                                              float obj_x, float obj_y, float bright = 1.0f) {
    std::vector<float> rgb(size_t(w) * size_t(h) * 3u, 0.0f);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const float bx = float(x) - shift_x;
            const float by = float(y) - shift_y;
            float r = 0.45f + 0.25f * std::sin(bx * 0.17f) * std::cos(by * 0.13f) +
                      0.15f * std::sin((bx + by) * 0.29f);
            float g = 0.42f + 0.24f * std::cos(bx * 0.11f - by * 0.19f) +
                      0.14f * std::sin(bx * 0.37f);
            float b = 0.40f + 0.22f * std::sin(by * 0.23f) * std::cos(bx * 0.09f) +
                      0.12f * std::cos((bx - by) * 0.31f);
            if (float(x) >= obj_x && float(x) < obj_x + 48.0f &&
                float(y) >= obj_y && float(y) < obj_y + 48.0f) {
                const float ox = float(x) - obj_x;
                const float oy = float(y) - obj_y;
                r = 0.65f + 0.25f * std::sin(ox * 0.43f + oy * 0.19f);
                g = 0.25f + 0.22f * std::cos(ox * 0.29f - oy * 0.41f);
                b = 0.22f + 0.20f * std::sin(ox * 0.51f) * std::cos(oy * 0.33f);
            }
            const size_t i = (size_t(y) * size_t(w) + size_t(x)) * 3u;
            rgb[i + 0] = std::clamp(r * bright, 0.01f, 0.99f);
            rgb[i + 1] = std::clamp(g * bright, 0.01f, 0.99f);
            rgb[i + 2] = std::clamp(b * bright, 0.01f, 0.99f);
        }
    }
    return rgb;
}

int main() {
    // 1. Pack / unpack roundtrip & mode parsing
    {
        for (int dx : {-40, -1, 0, 1, 40}) {
            for (int dy : {-40, -7, 0, 12, 40}) {
                for (bool acc : {false, true}) {
                    const uint32_t cost = acc ? 321u : 15000u;
                    const uint32_t p = pack_tile(dx, dy, acc, cost);
                    const auto u = unpack_tile(p);
                    CHECK(u.dx == dx && u.dy == dy && u.accepted == acc && u.cost == cost,
                          "pack/unpack roundtrip mismatch");
                }
            }
        }
        Mode m = Mode::Cpu;
        CHECK(parse_mode("off", m) && m == Mode::Off, "parse off");
        CHECK(parse_mode("record", m) && m == Mode::Record, "parse record");
        CHECK(parse_mode("cpu", m) && m == Mode::Cpu, "parse cpu");
        CHECK(parse_mode("gpu", m) && m == Mode::Gpu, "parse gpu");
        CHECK(!parse_mode("bogus", m), "reject unknown mode");
    }

    // 2. RGB32F vs RGBA16F LumaPyramid bit-exact parity
    {
        const int w = 160, h = 96;
        auto rgb = make_textured_scene(w, h, 3.0f, -2.0f, 40.0f, 24.0f, 1.0f);
        // Quantize RGB to fp16 so both inputs represent identical binary16 values.
        const size_t stride_px = 192;
        std::vector<uint16_t> rgba16(size_t(h) * stride_px * 4u, 0u);
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                for (int c = 0; c < 3; ++c) {
                    const uint16_t h16 = float_to_half_portable(rgb[(size_t(y) * w + x) * 3 + c]);
                    rgba16[(size_t(y) * stride_px + x) * 4 + c] = h16;
                    rgb[(size_t(y) * w + x) * 3 + c] = LumaPyramid::half_to_float_scalar(h16);
                }
                rgba16[(size_t(y) * stride_px + x) * 4 + 3] = float_to_half_portable(1.0f);
            }
        }
        LumaPyramid p32, p16;
        p32.build_from_rgb32f(rgb.data(), w, h);
        p16.build_from_rgba16f(rgba16.data(), stride_px * 8u, w, h);
        CHECK(p32.mean_luma == p16.mean_luma, "mean_luma RGB32F vs RGBA16F");
        for (int lev = 0; lev < 3; ++lev) {
            CHECK(p32.buf[lev] == p16.buf[lev], "LumaPyramid level RGB32F vs RGBA16F bit-exact");
        }
    }

    // 3. NEON sad8x8 vs scalar exact match
    {
        std::vector<uint8_t> a(16 * 16), b(16 * 16);
        for (size_t i = 0; i < a.size(); ++i) {
            a[i] = uint8_t((i * 73u + 19u) & 0xFFu);
            b[i] = uint8_t((i * 131u + 53u) & 0xFFu);
        }
        uint32_t ref_sad = 0;
        for (int y = 0; y < 8; ++y)
            for (int x = 0; x < 8; ++x)
                ref_sad += uint32_t(std::abs(int(a[y * 16 + x]) - int(b[y * 16 + x])));
        const uint32_t got_sad = CpuShortStepMatcher::sad8x8(a.data(), 16, b.data(), 16);
        CHECK(got_sad == ref_sad, "sad8x8 matches scalar reference");
    }

    // 4. 4-step chain tracking (by frame & by time) + +22% brightness jump + cluster trigger
    {
        const int w = 384, h = 224;
        StepChainHistory hist;
        for (int t = 0; t <= 4; ++t) {
            const float bright = (t >= 3) ? 1.22f : 1.0f;
            auto f = make_textured_scene(w, h, 0.0f, 0.0f, 80.0f + float(t) * 8.0f, 80.0f + float(t) * 2.0f, bright);
            const bool produced = hist.observe_cpu_frame(f.data(), w, h, uint64_t(t + 1), 100.0 + double(t) * 16.67);
            CHECK(produced == (t > 0), "step produced for t > 0");
        }
        ChainField cf_id, cf_time;
        CHECK(hist.build_chain_by_frame(1, 5, cf_id), "build_chain_by_frame 1->5");
        CHECK(hist.build_chain_by_time(100.0, 100.0 + 4.0 * 16.67, cf_time), "build_chain_by_time 1->5");
        CHECK(cf_id.valid_tiles == cf_time.valid_tiles && cf_id.dx == cf_time.dx,
              "frame and timestamp chain match identically");
        // Object moved from (80, 80) to (112, 88) => dx=+32, dy=+8 at center tile (tx=17, ty=14)
        const int tx = (112 + 24) / 8;
        const int ty = (88 + 24) / 8;
        const size_t idx = size_t(ty) * size_t(cf_id.cols) + size_t(tx);
        CHECK(cf_id.valid[idx] == 1, "object center tile valid across +22% brightness jump");
        CHECK(std::fabs(cf_id.dx[idx] - 32.0f) <= 2.0f && std::fabs(cf_id.dy[idx] - 8.0f) <= 2.0f,
              "object center chain displacement accurate (+32,+8)");
        // Background tile should be (0,0)
        const size_t bg_idx = size_t(3) * size_t(cf_id.cols) + size_t(3);
        CHECK(cf_id.valid[bg_idx] == 1 && std::fabs(cf_id.dx[bg_idx]) <= 1.0f && std::fabs(cf_id.dy[bg_idx]) <= 1.0f,
              "background tile stays near zero");
        // Coherent moving cluster triggers multilayer
        CHECK(StepChainHistory::should_trigger_multilayer(cf_id, 0.0f, 0.0f),
              "moving object triggers multilayer");
        // Recent steps since t=2 -> t=4 returns 2 steps in order
        const StepResult* recent[2]{};
        const int n_recent = hist.recent_steps_since(100.0 + 2.0 * 16.67, 100.0 + 4.0 * 16.67, recent, 2);
        CHECK(n_recent == 2 && recent[0]->from_frame == 3 && recent[1]->to_frame == 5,
              "recent_steps_since returns ordered 2 steps");
    }

    // 5. Chain drop rules: gap > 100 ms, missing frame_id, resize, cut
    {
        const int w = 160, h = 96;
        auto f0 = make_textured_scene(w, h, 0, 0, 40, 24);
        auto f1 = make_textured_scene(w, h, 2, 0, 42, 24);
        StepChainHistory hist;
        hist.observe_cpu_frame(f0.data(), w, h, 1, 10.0);
        hist.observe_cpu_frame(f1.data(), w, h, 2, 26.0);
        CHECK(hist.stats().steps_recorded == 1, "initial step recorded");

        // Gap > 100 ms drops chain
        hist.observe_cpu_frame(f0.data(), w, h, 3, 150.0);
        CHECK(hist.stats().chain_drops_gap == 1, "gap > 100 ms increments chain_drops_gap");
        ChainField cf;
        CHECK(!hist.build_chain_by_frame(1, 3, cf), "chain cannot bridge > 100 ms gap");

        // Missing frame_id (jump from 3 -> 5) drops chain
        hist.observe_cpu_frame(f1.data(), w, h, 5, 166.0);
        CHECK(hist.stats().chain_drops_missing == 1, "skipped frame_id increments chain_drops_missing");

        // Resize drops chain
        auto f_big = make_textured_scene(192, 112, 0, 0, 40, 24);
        hist.observe_cpu_frame(f_big.data(), 192, 112, 6, 182.0);
        CHECK(hist.stats().chain_drops_resize == 1, "resize increments chain_drops_resize");

        // Explicit cut drops chain
        hist.observe_cpu_frame(f_big.data(), 192, 112, 7, 198.0, /*is_cut=*/true);
        CHECK(hist.stats().chain_drops_cut == 1, "cut increments chain_drops_cut");
    }

    // 6. Still scene with isolated noisy tiles must NOT trigger multilayer
    {
        ChainField cf{};
        cf.width = 384; cf.height = 224; cf.cols = 48; cf.rows = 28;
        const size_t n = size_t(cf.cols) * size_t(cf.rows);
        cf.dx.assign(n, 0.0f);
        cf.dy.assign(n, 0.0f);
        cf.valid.assign(n, 1);
        cf.valid_tiles = uint32_t(n);
        // Scatter 10 non-adjacent outliers (isolated grain/icon flicker)
        for (int i = 0; i < 10; ++i) {
            const size_t idx = size_t(i * 2 + 2) * size_t(cf.cols) + size_t(i * 4 + 2);
            cf.dx[idx] = (i & 1) ? 8.0f : -8.0f;
            cf.dy[idx] = 5.0f;
        }
        CHECK(!StepChainHistory::should_trigger_multilayer(cf, 0.0f, 0.0f),
              "scattered non-adjacent outliers must not trigger multilayer");
    }

    // 7. AsyncCpuStepWorker: bit-exact parity vs sync observe_cpu_rgba16f, reset/generation
    //    isolation, and allow_one_step_extrap chain lookup
    {
        const int w = 384, h = 224;
        const size_t stride_px = 400;
        auto make_rgba16 = [&](const std::vector<float>& rgb) {
            std::vector<uint16_t> out(size_t(h) * stride_px * 4u, 0u);
            for (int y = 0; y < h; ++y) {
                for (int x = 0; x < w; ++x) {
                    for (int c = 0; c < 3; ++c) {
                        out[(size_t(y) * stride_px + x) * 4 + c] =
                            float_to_half_portable(rgb[(size_t(y) * w + x) * 3 + c]);
                    }
                    out[(size_t(y) * stride_px + x) * 4 + 3] = float_to_half_portable(1.0f);
                }
            }
            return out;
        };

        StepChainHistory sync_hist, async_hist;
        AsyncCpuStepWorker worker;
        for (int t = 0; t <= 4; ++t) {
            auto rgb = make_textured_scene(w, h, 0.0f, 0.0f, 80.0f + float(t) * 8.0f, 80.0f + float(t) * 2.0f, 1.0f);
            auto r16 = make_rgba16(rgb);
            const double ts = 200.0 + double(t) * 20.0;
            sync_hist.observe_cpu_rgba16f(r16.data(), stride_px * 8u, w, h, uint64_t(t + 1), ts);
            CHECK(worker.enqueue_rgba16f(r16.data(), stride_px * 8u, w, h, uint64_t(t + 1), ts),
                  "async worker enqueue succeeded");
            worker.wait_idle_for_test();
            bool got = false, cleared = false;
            worker.drain_into(async_hist, got, cleared);
            CHECK(got == (t > 0), "async worker drained expected step");
            CHECK(!cleared, "async worker did not falsely clear");
        }
        const auto* s_last = sync_hist.latest_step();
        const auto* a_last = async_hist.latest_step();
        CHECK(s_last && a_last && s_last->tiles == a_last->tiles,
              "AsyncCpuStepWorker tiles are bit-exact with synchronous observe_cpu_rgba16f");

        ChainField cf_sync, cf_async, cf_extrap;
        CHECK(sync_hist.build_chain_by_time(200.0, 280.0, cf_sync), "sync chain 200->280");
        CHECK(async_hist.build_chain_by_time(200.0, 280.0, cf_async), "async chain 200->280");
        CHECK(cf_sync.dx == cf_async.dx && cf_sync.dy == cf_async.dy && cf_sync.valid == cf_async.valid,
              "async chain matches sync chain identically");

        // 1-step forward velocity extrapolation when newest frame (t=5, 300 ms) is still in flight
        CHECK(!async_hist.build_chain_by_time(200.0, 300.0, cf_extrap, false),
              "exact build_chain_by_time rejects 20 ms ahead without extrap");
        CHECK(async_hist.build_chain_by_time(200.0, 300.0, cf_extrap, true),
              "allow_one_step_extrap bridges 1 in-flight step (200->300)");
        // At t=5, object center moved from (80,80) to (120,90) -> dx=+40, dy=+10
        const int tx5 = (120 + 24) / 8;
        const int ty5 = (90 + 24) / 8;
        const size_t idx5 = size_t(ty5) * size_t(cf_extrap.cols) + size_t(tx5);
        CHECK(cf_extrap.valid[idx5] == 1, "extrapolated object tile valid");
        CHECK(std::fabs(cf_extrap.dx[idx5] - 40.0f) <= 2.5f && std::fabs(cf_extrap.dy[idx5] - 10.0f) <= 2.5f,
              "extrapolated object displacement accurate (+40,+10)");

        // Reset bumps generation and discards any stale pre-reset compute cleanly
        worker.reset();
        async_hist.reset();
        auto r16_a = make_rgba16(make_textured_scene(w, h, 0.0f, 0.0f, 60.0f, 60.0f));
        auto r16_b = make_rgba16(make_textured_scene(w, h, 0.0f, 0.0f, 66.0f, 60.0f));
        worker.enqueue_rgba16f(r16_a.data(), stride_px * 8u, w, h, 10, 500.0);
        worker.enqueue_rgba16f(r16_b.data(), stride_px * 8u, w, h, 11, 520.0);
        worker.wait_idle_for_test();
        bool got2 = false, clr2 = false;
        CHECK(worker.drain_into(async_hist, got2, clr2) == 1 && got2,
              "worker resumes cleanly after reset");
        CHECK(async_hist.latest_step() && async_hist.latest_step()->from_frame == 10 &&
              async_hist.latest_step()->to_frame == 11,
              "post-reset step has fresh frame IDs");

        // r38 Step 2: Skipped frame (frame_id jump) and >100 ms gap MUST emit explicit clear
        // so stale tiles never linger in Vulkan's CPU step ring.
        auto r16_c = make_rgba16(make_textured_scene(w, h, 0.0f, 0.0f, 72.0f, 60.0f));
        worker.enqueue_rgba16f(r16_c.data(), stride_px * 8u, w, h, 15, 540.0); // skipped 12..14
        worker.wait_idle_for_test();
        bool got_skip = false, clr_skip = false;
        worker.drain_into(async_hist, got_skip, clr_skip);
        CHECK(clr_skip && !got_skip && !async_hist.latest_step(),
              "skipped frame emits explicit clear and purges stale step");

        // Re-seed two contiguous frames, then trigger >100 ms gap
        worker.enqueue_rgba16f(r16_a.data(), stride_px * 8u, w, h, 16, 560.0);
        worker.wait_idle_for_test();
        worker.drain_into(async_hist, got_skip, clr_skip);
        CHECK(got_skip && async_hist.latest_step() != nullptr, "contiguous step restored after skip");
        worker.enqueue_rgba16f(r16_b.data(), stride_px * 8u, w, h, 17, 720.0); // +160 ms gap > 100 ms
        worker.wait_idle_for_test();
        bool got_gap = false, clr_gap = false;
        worker.drain_into(async_hist, got_gap, clr_gap);
        CHECK(clr_gap && !got_gap && !async_hist.latest_step(),
              ">100 ms gap emits explicit clear and purges stale step");
        CHECK(worker.dropped_overflow() == 0u, "dropped_overflow accessor reports 0 on paced test");
        worker.stop();
    }

    if (failures > 0) {
        std::fprintf(stderr, "flow_steps unit tests FAILED (%d failures)\n", failures);
        return 1;
    }
    std::printf("flow_steps unit tests PASSED (7/7 groups)\n");
    return 0;
}
