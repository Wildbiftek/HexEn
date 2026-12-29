// Unit tests for HexEn r37 Step 1 universal motion-match evaluator (native/motion_match_eval.hpp).
#include "motion_match_eval.hpp"
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace hexen::motion_match_eval;

namespace {

uint16_t f32_to_fp16(float v) {
#if HEXEN_MME_NEON
    __fp16 h = __fp16(v);
    uint16_t bits = 0;
    std::memcpy(&bits, &h, sizeof(bits));
    return bits;
#else
    uint32_t b = 0;
    std::memcpy(&b, &v, sizeof(b));
    uint32_t sign = (b >> 16) & 0x8000u;
    int exp = int((b >> 23) & 0xFFu) - 127 + 15;
    uint32_t mant = (b >> 13) & 0x03FFu;
    if (exp <= 0) return uint16_t(sign);
    if (exp >= 31) return uint16_t(sign | 0x7C00u);
    return uint16_t(sign | (uint32_t(exp) << 10) | mant);
#endif
}

std::vector<float> make_textured(int w, int h, float ox, float oy) {
    std::vector<float> img(size_t(w) * size_t(h) * 3u);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const float wx = float(x) - ox;
            const float wy = float(y) - oy;
            const float s1 = 0.5f + 0.5f * std::sin(wx * 0.37f + wy * 0.13f);
            const float s2 = 0.5f + 0.5f * std::cos(wy * 0.41f - wx * 0.19f);
            const float s3 = 0.5f + 0.5f * std::sin((wx + wy) * 0.71f);
            const size_t i = (size_t(y) * size_t(w) + size_t(x)) * 3u;
            img[i + 0] = 0.12f + 0.35f * s1 + 0.25f * s2 + 0.15f * s3;
            img[i + 1] = 0.10f + 0.30f * s2 + 0.30f * s3 + 0.15f * s1;
            img[i + 2] = 0.15f + 0.35f * s3 + 0.20f * s1 + 0.15f * s2;
        }
    }
    return img;
}

#define CHECK(cond, msg) do { if (!(cond)) { std::fprintf(stderr, "FAIL: %s\n", msg); return 1; } } while (0)

} // namespace

int main() {
    const int w = 160, h = 96; // 20x12 = 240 tiles (8x8), 10x6 flow tiles (16x16)
    const int stride3 = w * 3;
    const auto ref = make_textured(w, h, 0.0f, 0.0f);
    const auto cur_still = ref;
    const auto cur_shift = make_textured(w, h, 6.0f, -4.0f);

    // 1. Disabled (stride == 0) never samples.
    {
        Evaluator ev;
        ev.reset(0);
        CHECK(!ev.enabled(), "stride 0 must be disabled");
        for (int i = 0; i < 32; ++i) CHECK(!ev.should_sample(), "stride 0 should_sample false");
    }

    // 2. Stride 8 samples exactly every 8th frame (0, 8, 16, 24).
    {
        Evaluator ev;
        ev.reset(8);
        int hits = 0;
        for (int i = 0; i < 32; ++i) if (ev.should_sample()) ++hits;
        CHECK(hits == 4, "stride 8 over 32 frames must hit 4 times");
    }

    // 3. Still frame -> 0% moving, 0% bad still, 0% gave_up.
    {
        Evaluator ev;
        ev.reset(1);
        auto gr = [&](int y) { return ref.data() + size_t(y) * size_t(stride3); };
        const auto fs = ev.evaluate(ref.data(), gr, cur_still.data(), w, h, 0.f, 0.f, true, false, 20.0);
        CHECK(fs.tiles_total == 240, "expected 240 tiles");
        CHECK(fs.tiles_moving == 0, "still frame must have 0 moving tiles");
        CHECK(fs.tiles_still_bad == 0, "still frame must have 0 bad still tiles");
        CHECK(fs.tiles_gave_up == 0, "still frame must have 0 gave_up tiles");
        const auto s = ev.summary();
        CHECK(s.by_age[0].frames == 1 && s.by_age[1].frames == 0, "20ms age must land in lt_40ms bucket");
    }

    // 4. Shifted frame: wrong shift (0,0) vs exact CPU shift (+6,-4) vs GPU flow residual (+6,-4).
    {
        Evaluator ev_wrong, ev_cpu, ev_gpu;
        ev_wrong.reset(1); ev_cpu.reset(1); ev_gpu.reset(1);
        auto gr = [&](int y) { return ref.data() + size_t(y) * size_t(stride3); };
        const auto fw = ev_wrong.evaluate(ref.data(), gr, cur_shift.data(), w, h, 0.f, 0.f, true, false, 55.0);
        const auto fc = ev_cpu.evaluate(ref.data(), gr, cur_shift.data(), w, h, 6.f, -4.f, true, false, 95.0);

        // GPU flowImg supplies (+4, -3) on top of CPU disp (+2, -1) => exact (+6, -4)!
        const int flow_w = (w + 15) / 16, flow_h = (h + 15) / 16;
        std::vector<uint16_t> flow_rgba(size_t(flow_w) * size_t(flow_h) * 4u, 0u);
        for (int i = 0; i < flow_w * flow_h; ++i) {
            flow_rgba[size_t(i) * 4u + 0] = f32_to_fp16(4.0f);
            flow_rgba[size_t(i) * 4u + 1] = f32_to_fp16(-3.0f);
        }
        const auto fg = ev_gpu.evaluate(ref.data(), gr, cur_shift.data(), w, h, 2.f, -1.f, true, false, 140.0,
                                        flow_rgba.data(), flow_w, flow_h);

        // Matcher-independent moving classification MUST be identical across all 3 evaluators!
        CHECK(fw.tiles_moving == fc.tiles_moving && fc.tiles_moving == fg.tiles_moving,
              "moving tile count must be strictly identical regardless of matcher");
        CHECK(fw.tiles_moving > 200, "shifted textured scene must classify majority as moving");
        const double bad_wrong = 100.0 * double(fw.tiles_moving_bad) / double(fw.tiles_moving);
        const double bad_cpu   = 100.0 * double(fc.tiles_moving_bad) / double(fc.tiles_moving);
        const double bad_gpu   = 100.0 * double(fg.tiles_moving_bad) / double(fg.tiles_moving);
        CHECK(bad_wrong > 85.0, "uncompensated shift must have >85% bad moving tiles");
        CHECK(bad_cpu < 20.0, "exact CPU shift must have low bad moving tiles (border OOB only)");
        CHECK(std::fabs(bad_cpu - bad_gpu) < 0.01, "GPU flow residual must match exact CPU shift");
        CHECK(ev_gpu.summary().gpu_flow_samples == 1, "gpu_flow_samples must count GPU flow frame");
        CHECK(ev_wrong.summary().by_age[1].frames == 1, "55ms must land in 40_80ms");
        CHECK(ev_cpu.summary().by_age[2].frames == 1, "95ms must land in 80_120ms");
        CHECK(ev_gpu.summary().by_age[3].frames == 1, "140ms must land in ge_120ms");
    }

    // 5. Rejected / ambient_only frame => 100% gave_up and 100% bad.
    {
        Evaluator ev;
        ev.reset(1);
        auto gr = [&](int y) { return ref.data() + size_t(y) * size_t(stride3); };
        const auto fs = ev.evaluate(ref.data(), gr, cur_shift.data(), w, h, 6.f, -4.f, false, false, 60.0);
        CHECK(fs.tiles_gave_up == fs.tiles_total && fs.tiles_bad == fs.tiles_total,
              "rejected frame must mark 100% tiles gave_up & bad");
    }

    // 6. Multilayer occluded sentinel pixels mark tile as gave_up.
    {
        std::vector<float> guide_occ = cur_still;
        // Poison tile (2, 2) with LocalMotion occluded sentinel (0 if cur>0.5 else 1).
        for (int j = 0; j < 8; ++j) {
            for (int i = 0; i < 8; ++i) {
                const size_t p = (size_t(16 + j) * size_t(w) + size_t(16 + i)) * 3u;
                for (int c = 0; c < 3; ++c) guide_occ[p + c] = (cur_still[p + c] > 0.5f) ? 0.0f : 1.0f;
            }
        }
        Evaluator ev;
        ev.reset(1);
        auto gr = [&](int y) { return guide_occ.data() + size_t(y) * size_t(stride3); };
        const auto fs = ev.evaluate(ref.data(), gr, cur_still.data(), w, h, 0.f, 0.f, true, false, 30.0);
        CHECK(fs.tiles_gave_up == 1 && fs.tiles_bad == 1, "poisoned sentinel tile must count as 1 gave_up & 1 bad");
    }

    std::printf("[motion_match_eval_test] ALL TESTS PASSED\n");
    return 0;
}
