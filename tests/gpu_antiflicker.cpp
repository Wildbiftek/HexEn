#include "gpu_antiflicker.hpp"

#include <cassert>
#include <cmath>
#include <cstdio>
#include <vector>

int main() {
    using hexen::antiflicker::TimeEditFilter;
    constexpr int W = 32, H = 18;
    constexpr size_t N = size_t(W) * size_t(H) * 3u;

    // 1. Exact elapsed-time equivalence between 30 FPS (1 step of 33.33 ms)
    //    and 120 FPS (4 steps of 8.333 ms) on a static scene!
    {
        std::vector<float> guide(N, 0.45f);
        std::vector<float> e0(N, 0.02f), e1(N, 0.06f);
        TimeEditFilter f30(45.0f), f120(45.0f);
        bool ch = false;
        f30.update(1, 0.0, W, H, guide.data(), e0.data(), 0, 0, &ch);
        f120.update(1, 0.0, W, H, guide.data(), e0.data(), 0, 0, &ch);

        // Advance both to t = 33.333 ms after keyframe 2 arrives:
        const float* o30 = f30.update(2, 33.3333, W, H, guide.data(), e1.data(), 0, 0, &ch);
        const float* o120 = nullptr;
        for (int k = 1; k <= 4; ++k) {
            o120 = f120.update(2, double(k) * (33.3333 / 4.0), W, H, guide.data(), e1.data(), 0, 0, &ch);
        }
        assert(std::fabs(o30[0] - o120[0]) < 1e-4f);
        // Both must be smoothly between 0.02 and 0.06 (not jumped 100%!)
        assert(o30[0] > 0.03f && o30[0] < 0.055f);
    }

    // 2. Hard scene cut resets instantaneously on frame 0 (0.0 error).
    {
        std::vector<float> gA(N, 0.20f), gB(N, 0.80f);
        std::vector<float> eA(N, -0.05f), eB(N, +0.09f);
        TimeEditFilter flt(45.0f);
        flt.update(1, 0.0, W, H, gA.data(), eA.data(), 0, 0);
        const float* oB = flt.update(2, 8.333, W, H, gB.data(), eB.data(), 0, 0);
        for (size_t i = 0; i < N; ++i) assert(std::fabs(oB[i] - eB[i]) < 1e-6f);
    }

    // 3. Real global light change resets instantaneously (0 ms lag).
    {
        std::vector<float> g0(N, 0.30f), g1(N, 0.42f);  // +0.12 real brightness step
        std::vector<float> e0(N, 0.02f), e1(N, 0.14f);
        TimeEditFilter flt(45.0f);
        flt.update(1, 0.0, W, H, g0.data(), e0.data(), 0, 0);
        const float* o1 = flt.update(2, 8.333, W, H, g1.data(), e1.data(), 0, 0);
        assert(std::fabs(o1[0] - 0.14f) < 1e-5f);
    }

    // 4. Moving object leaves ZERO trails in newly uncovered cells while smoothing static background.
    {
        std::vector<float> g0(N, 0.30f), g1(N, 0.30f);
        std::vector<float> e0(N, 0.02f), e1(N, 0.05f);
        // Cell (5, 5) was bright green object in keyframe 1, uncovered background in keyframe 2:
        const size_t obj_idx = (5u * W + 5u) * 3u;
        g0[obj_idx + 1] = 0.85f;
        e0[obj_idx + 1] = 0.15f;
        TimeEditFilter flt(45.0f);
        flt.update(1, 0.0, W, H, g0.data(), e0.data(), 0, 0);
        const float* o1 = flt.update(2, 8.333, W, H, g1.data(), e1.data(), 0, 0);
        // Uncovered cell snaps instantaneously to e1 (0 trail!):
        assert(std::fabs(o1[obj_idx + 1] - 0.05f) < 1e-5f);
        // Static background cell (0, 0) smoothly blends (well below 0.05 on first 8.33 ms tick):
        assert(o1[0] < 0.032f);
    }

    std::printf("[gpu_antiflicker] ALL TESTS PASSED\n");
    return 0;
}
