#include "foveated_nr.hpp"

#include <cassert>
#include <cmath>
#include <cstdio>
#include <vector>

using namespace foveated;

int main() {
    // 1. Test 1x foveation (448->384, 512->384, 512->320) at 2880x1800:
    // Verify float32 GpuAxis matches double Axis::tables across every pixel and working texel.
    const int W = 2880, H = 1800;
    struct Case { int rw, rh, gw, gh, pct, ox, oy; bool dense, fixed; };
    const Case cases[] = {
        {448, 256, 384, 224, 60, 0, 0, false, false},
        {512, 288, 384, 224, 55, -5, 5, true, false},
        {512, 288, 320, 192, 50, 0, 0, false, true},
        {640, 360, 512, 288, 65, 4, -4, false, false},
    };
    double worst_fwd = 0.0;
    int max_inv_diff = 0;
    for (const auto& c : cases) {
        Layout lay{};
        Settings s(true, uint8_t(c.pct), uint8_t(c.pct), int8_t(c.ox), int8_t(c.oy));
        assert(lay.build(W, H, c.rw, c.rh, c.gw, c.gh, s, c.dense, c.fixed));

        Plan p{};
        p.first.graph = 0;
        p.first.density = 1;
        p.first.map = lay;
        const GpuWarp gw = make_gpu_warp(p, 0, 0, c.gw, c.gh, false);
        assert(!gw.g1_x.active() && gw.g2_x.active() && gw.g2_y.active());

        // Compare inverse downsample taps (a, b) against CPU Axis::tables
        std::vector<int> a(lay.x.work), b(lay.x.work), lo(W), hi(W);
        std::vector<float> fr(W);
        const int off_x = (c.gw - lay.x.work) / 2;
        lay.x.tables(W, off_x, c.gw, a, b, lo, hi, fr);
        for (int i = 0; i < lay.x.work; ++i) {
            const int ga = std::clamp(int(std::floor(gpu_eval_axis(gw.g2_x, i + 0.25f, true) * float(W) / gw.g2_x.reference)), 0, W - 1);
            const int gb = std::clamp(int(std::floor(gpu_eval_axis(gw.g2_x, i + 0.75f, true) * float(W) / gw.g2_x.reference)), 0, W - 1);
            max_inv_diff = std::max(max_inv_diff, std::max(std::abs(ga - a[i]), std::abs(gb - b[i])));
        }
        // Compare forward reconstruction coordinate against CPU Axis::tables
        for (int x = 0; x < W; ++x) {
            const float ref = float(lo[x]) + fr[x];
            const float got = std::clamp(gw.g2_x.off + gpu_eval_axis(gw.g2_x, (x + 0.5f) * gw.g2_x.reference / float(W), false) - 0.5f,
                                         0.0f, float(c.gw - 1));
            worst_fwd = std::max(worst_fwd, double(std::fabs(got - ref)));
        }
    }
    assert(max_inv_diff <= 1);
    assert(worst_fwd < 2e-3);

    // 2. Test 2x Async first-pass-only (g1 warped, g2 uniform).
    {
        Layout l1{};
        Settings s(true, 60, 60, 0, 0, 0, 0, Pair::First);
        assert(l1.build(W, H, 384, 224, 320, 192, s));
        Plan p{};
        p.first.graph = 0; p.first.density = 1; p.first.map = l1;
        p.second.graph = 1; p.second.density = -1;
        const GpuWarp gw = make_gpu_warp(p, 320, 192, 384, 224, true);
        assert(gw.g1_x.active() && gw.g1_y.active());
        assert(!gw.g2_x.active() && !gw.g2_y.active());
    }

    // 3. Test 2x Sync both-pass (g1 and g2 both warped).
    {
        Layout l1{}, l2{};
        Settings s(true, 60, 60, 0, 0, 0, 0, Pair::Both);
        assert(l1.build(W, H, 384, 224, 320, 192, s));
        assert(l2.build(W, H, 640, 360, 512, 288, s));
        Plan p{};
        p.first.graph = 0; p.first.density = 1; p.first.map = l1;
        p.second.graph = 1; p.second.density = 2; p.second.map = l2;
        const GpuWarp gw = make_gpu_warp(p, 320, 192, 384, 224, true);
        assert(gw.g1_x.active() && gw.g1_y.active());
        assert(gw.g2_x.active() && gw.g2_y.active());
    }

    std::printf("[gpu_foveation_math] all tests passed (max_inv_diff=%d px, worst_fwd=%.6f texels)\n",
                max_inv_diff, worst_fwd);
    return 0;
}
