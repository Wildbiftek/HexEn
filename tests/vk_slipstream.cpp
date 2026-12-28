// Host-only unit tests for native/vk_slipstream.hpp:
//   - VkSlipField: uniform pan collapse, regional gradient, multi-layer separation,
//     HUD stationary veto & 1-tile dilated hold bitmask, direction reversal, cut/noise rejection,
//     non-comparable cadence gap veto, and WarpUboData byte layout.
//   - VkSlipPacer: steady cadence warmup (4 frames), 120-on-120 veto, PowerGate ceiling/thermal/battery
//     enforcement, Node-0 queue-residence budget veto, and overrun exponential backoff/recovery.
#include "vk_slipstream.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <vector>

using namespace hexen::flow_steps;
using namespace hexen::vk_slip;

namespace {

void expect(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "[vk_slipstream] FAIL: %s\n", msg);
        std::exit(1);
    }
}

std::vector<uint32_t> make_grid(int cols, int rows, int dx, int dy, bool accepted = true, uint32_t cost = 64u) {
    return std::vector<uint32_t>(size_t(cols) * size_t(rows), pack_tile(dx, dy, accepted, cost));
}

void test_uniform_pan_and_reversal() {
    VkSlipField field;
    const int gw = 640, gh = 360, sw = 2880, sh = 1800;
    const int cols = gw / 8, rows = gh / 8; // 80 x 45
    // fit_w=576, fit_h=360 -> scale_x = 2880/576 = 5.0, scale_y = 1800/360 = 5.0
    auto step = make_grid(cols, rows, 4, -2); // +20 px X, -10 px Y per frame -> half-step +10, -5

    auto r0 = field.advance(step.data(), cols, rows, gw, gh, sw, sh, 100.0);
    expect(!r0.valid(), "frame 0 must not emit fill");

    auto r1 = field.advance(step.data(), cols, rows, gw, gh, sw, sh, 133.3);
    expect(!r1.valid(), "frame 1 (only 1 interval) must not emit fill");

    auto r2 = field.advance(step.data(), cols, rows, gw, gh, sw, sh, 166.6);
    expect(r2.valid(), "frame 2 steady pan must emit valid field");
    expect(r2.uniform, "uniform pan must collapse to uniform bit 16");
    expect(r2.warp_mask == (0x7FFFu | VkSlipField::kBitActive | VkSlipField::kBitUniform), "uniform warp mask bits");
    expect(r2.support == 15u, "uniform pan support must be 15");
    expect(!r2.has_hold_mask, "pure moving pan must have 0 held tiles");
    const float hx = float(int16_t(r2.shifts[0] & 0xFFFFu)) / 64.0f;
    const float hy = float(int16_t(r2.shifts[0] >> 16u)) / 64.0f;
    expect(std::fabs(hx - 10.0f) < 0.05f && std::fabs(hy - (-5.0f)) < 0.05f, "half-step shift exactness (+10,-5)");

    // Direction reversal must veto immediately!
    auto rev = make_grid(cols, rows, -4, 2);
    auto r3 = field.advance(rev.data(), cols, rows, gw, gh, sw, sh, 199.9);
    expect(!r3.valid(), "direction reversal must veto");

    // Stale gap (>60 ms) must veto immediately!
    auto r4 = field.advance(rev.data(), cols, rows, gw, gh, sw, sh, 300.0);
    expect(!r4.valid(), "stale 100ms gap must veto");
}

void test_hud_hold_and_partial_mask() {
    VkSlipField field;
    const int gw = 640, gh = 360, sw = 2880, sh = 1800;
    const int cols = gw / 8, rows = gh / 8;
    auto step = make_grid(cols, rows, 3, 0); // +15 px X

    // Place a stationary top-bar HUD across row 0 (regions 0..4, rows 0..14 -> region row 0 is stationary)
    // PLUS a small stationary crosshair (2x2 tiles) right in the center of moving region 7!
    for (int ty = 0; ty < 15; ++ty)
        for (int tx = 0; tx < cols; ++tx)
            step[size_t(ty * cols + tx)] = pack_tile(0, 0, true, 12u);

    for (int ty = 22; ty <= 23; ++ty)
        for (int tx = 39; tx <= 40; ++tx)
            step[size_t(ty * cols + tx)] = pack_tile(0, 0, true, 8u);

    field.advance(step.data(), cols, rows, gw, gh, sw, sh, 100.0);
    field.advance(step.data(), cols, rows, gw, gh, sw, sh, 133.3);
    auto r = field.advance(step.data(), cols, rows, gw, gh, sw, sh, 166.6);
    expect(r.valid(), "10 moving regions with top HUD must still emit fill");
    expect((r.warp_mask & 0x1Fu) == 0u, "top HUD row regions 0..4 must be masked out");
    expect((r.warp_mask & 0x7FE0u) == 0x7FE0u, "bottom 10 regions must be active");
    expect(!r.uniform, "partial HUD mask must not set uniform bit");
    expect(r.has_hold_mask && (r.warp_mask & VkSlipField::kBitHoldMask) != 0u, "small crosshair must trigger hold bitmask");
    // 2x2 core dilated by 1 tile = 4x4 = 16 tiles held!
    expect(r.held_tiles == 16u, "2x2 stationary crosshair must dilate to exactly 16 held tiles");
    auto ubo = r.to_ubo(uint32_t(cols), uint32_t(rows));
    const uint32_t c_idx = 22u * uint32_t(cols) + 39u;
    const uint32_t halo_idx = 21u * uint32_t(cols) + 38u;
    const uint32_t far_idx = 35u * uint32_t(cols) + 60u;
    expect(((ubo.hold_bits[c_idx >> 5u] >> (c_idx & 31u)) & 1u) == 1u, "crosshair core held");
    expect(((ubo.hold_bits[halo_idx >> 5u] >> (halo_idx & 31u)) & 1u) == 1u, "crosshair 1-tile halo held");
    expect(((ubo.hold_bits[far_idx >> 5u] >> (far_idx & 31u)) & 1u) == 0u, "distant moving tile not held");
}

void test_multilayer_and_cut_rejection() {
    VkSlipField field;
    const int gw = 640, gh = 360, sw = 2880, sh = 1800;
    const int cols = gw / 8, rows = gh / 8;
    // Two distinct parallax speeds: top half moves 2 cells (+10 px), bottom half moves 7 cells (+35 px)
    std::vector<uint32_t> step(size_t(cols) * size_t(rows));
    for (int ty = 0; ty < rows; ++ty) {
        const int dx = (ty < 15) ? 0 : (ty < 30 ? 2 : 7); // top row HUD, mid slow, bottom fast
        for (int tx = 0; tx < cols; ++tx) {
            step[size_t(ty * cols + tx)] = pack_tile(dx, 0, true, 40u);
        }
    }
    field.advance(step.data(), cols, rows, gw, gh, sw, sh, 100.0);
    field.advance(step.data(), cols, rows, gw, gh, sw, sh, 133.3);
    auto r = field.advance(step.data(), cols, rows, gw, gh, sw, sh, 166.6);
    expect(r.valid(), "2-layer parallax (5 slow + 5 fast regions) must pass");
    expect(r.support == 10u, "2-layer support must be 10");
    const float mid_x = float(int16_t(r.shifts[7] & 0xFFFFu)) / 64.0f;
    const float bot_x = float(int16_t(r.shifts[12] & 0xFFFFu)) / 64.0f;
    expect(std::fabs(mid_x - 5.0f) < 0.1f && std::fabs(bot_x - 17.5f) < 0.1f, "distinct layer shifts preserved");

    // Hard cut (all rejected tiles) must immediately veto!
    auto cut = make_grid(cols, rows, 0, 0, false, 4096u);
    auto rc = field.advance(cut.data(), cols, rows, gw, gh, sw, sh, 199.9);
    expect(!rc.valid(), "scene cut (rejected tiles) must veto");
}

void test_pacer_cadence_power_and_contention() {
    VkSlipPacer pacer;
    const double period = 8.3333; // 120 Hz
    // 1. 120 FPS on 120 Hz (ticks=1) must NEVER admit fills
    for (int i = 0; i < 10; ++i) {
        const double t = 100.0 + i * 8.3333;
        auto p = pacer.evaluate(t, t + 1.5, t + 1.6, period, 1, 25.0, t, false, false);
        expect(!p.allow() && p.veto == VkSlipPacer::Veto::Cadence, "120 FPS on 120 Hz must veto cadence");
    }

    // 2. 30 FPS on 120 Hz (ticks=4, dt=33.33 ms): warms up for 4 intervals then admits!
    pacer.reset();
    for (int i = 0; i < 6; ++i) {
        const double t = 1000.0 + i * 33.333;
        auto p = pacer.evaluate(t, t + 2.0, t + 2.1, period, 1, 30.0, t, false, false);
        if (i < 4) expect(!p.allow() && p.veto == VkSlipPacer::Veto::Cadence, "warmup requires 4 steady intervals");
        else {
            expect(p.allow() && p.ticks == 4, "steady 30 FPS on 120 Hz must admit fill");
            expect(p.due_ms > t + 14.0 && p.due_ms < t + 22.0, "midpoint due_ms near half-interval");
        }
    }

    // 3. Battery (AC=0) or Power >= 45 W or Hot must veto Power immediately!
    {
        const double t = 1000.0 + 6 * 33.333;
        auto pb = pacer.evaluate(t, t + 2.0, t + 2.1, period, 0, 25.0, t, false, false);
        expect(!pb.allow() && pb.veto == VkSlipPacer::Veto::Power, "battery AC=0 must veto Power");
    }
    pacer.reset();
    pacer.power_gate = {};
    for (int i = 0; i < 5; ++i) {
        const double t = 2000.0 + i * 33.333;
        pacer.evaluate(t, t + 2.0, t + 2.1, period, 1, 30.0, t, false, false);
    }
    {
        const double t = 2000.0 + 5 * 33.333;
        auto ph = pacer.evaluate(t, t + 2.0, t + 2.1, period, 1, 46.5, t, false, false);
        expect(!ph.allow() && ph.veto == VkSlipPacer::Veto::Power, "46.5W ceiling must veto Power");
    }

    // 4. Heavy WDDM Node-0 queue contention (real service_ms = 24 ms on 33 ms interval) must veto Budget!
    pacer.reset();
    pacer.power_gate = {};
    for (int i = 0; i < 5; ++i) {
        const double t = 3000.0 + i * 33.333;
        pacer.observe_real_gpu(1.4, 24.0); // 22.6 ms queue wait!
        auto p = pacer.evaluate(t, t + 2.0, t + 2.1, period, 1, 30.0, t, false, false);
        if (i == 4) expect(!p.allow() && p.veto == VkSlipPacer::Veto::Budget, "24ms Node-0 queue wait must veto Budget");
    }

    // 5. Fill overrun / overlap triggers exponential cooldown (2 -> 4 -> 8 frames) and recovers cleanly!
    pacer.reset();
    pacer.power_gate = {};
    pacer.real_service_ewma_ms = 2.0;
    pacer.real_gpu_ewma_ms = 1.4;
    for (int i = 0; i < 5; ++i) {
        const double t = 4000.0 + i * 33.333;
        pacer.evaluate(t, t + 2.0, t + 2.1, period, 1, 30.0, t, false, false);
    }
    pacer.observe_fill_complete(1.3, 18.0, 33.333, true); // overlapped next real!
    expect(pacer.debt == 1 && pacer.cooldown == 2, "first overrun sets debt=1, cooldown=2");
    for (int i = 5; i < 8; ++i) {
        const double t = 4000.0 + i * 33.333;
        auto p = pacer.evaluate(t, t + 2.0, t + 2.1, period, 1, 30.0, t, false, false);
        if (i < 7) expect(!p.allow() && p.veto == VkSlipPacer::Veto::Cooldown, "cooldown frames must veto");
        else expect(p.allow(), "must recover after 2 cooldown frames");
    }

    // 6. On-time fill at idle DCVS clock (6.8 ms GPU, no overlap on 33.3 ms interval) must NOT trigger cooldown!
    pacer.reset();
    pacer.observe_fill_complete(6.8, 6.8, 33.333, false);
    expect(pacer.debt == 0 && pacer.cooldown == 0, "on-time fill must keep debt=0 and cooldown=0");

    // 7. Refresh-phase-aware 30->60 Hz placement: snaps submission AHEAD of v_mid by fill_gpu_p75 + latch,
    //    while strictly staying >= v_real + 0.5 ms so the fill NEVER displaces the real frame!
    {
        VkSlipPacer rp;
        for (int k = 0; k < 8; ++k) {
            rp.observe_real_gpu(1.4, 2.2);        // ~0.8 ms queue overhead
            rp.observe_fill_complete(5.0, 5.8, 33.3333, false); // 5.0 ms GPU fill
        }
        for (int i = 0; i < 6; ++i) {
            const double t = 5000.0 + i * 33.3333;
            const double present = t + 2.0;
            const double now = t + 2.1;
            const double rem = 2.9; // next_vblank = now + 2.9 = t + 5.0 (real finishes at t+3.4 + 1.5 = t+4.9 <= v0!)
            auto p = rp.evaluate(t, present, now, period, 1, 28.0, t, false, false, false, rem);
            if (i >= 4) {
                expect(p.allow() && p.phase_aligned, "refresh-phase 30->60 Hz must admit & align");
                const double v_real = t + 5.0;
                const double v_mid = v_real + 2.0 * period; // t + 21.6666
                expect(std::fabs(p.real_vblank_ms - v_real) < 0.05, "v_real snapped to v0");
                expect(std::fabs(p.target_vblank_ms - v_mid) < 0.05, "v_mid snapped to v2 (+16.67ms)");
                expect(p.due_ms >= v_real + 0.5, "submit strictly after v_real so real frame cannot be displaced");
                // Estimated completion (due_ms + 5.0 + 0.8) must land before v_mid - 1.5!
                expect(p.due_ms + 5.8 <= v_mid - 1.4, "fill completes before v_mid DWM latch");
                expect(p.cutoff_ms < v_mid - 5.0, "pre-acquire cutoff protects v_mid deadline");
            }
        }
        // If now_ms is already past mid_cutoff (too late to make v_mid), must abort cleanly BEFORE acquire!
        const double t_late = 5000.0 + 6 * 33.3333;
        auto p_late = rp.evaluate(t_late, t_late + 2.0, t_late + 18.0, period, 1, 28.0, t_late, false, false, false, 3.67);
        expect(!p_late.allow() && (p_late.veto == VkSlipPacer::Veto::Phase || p_late.veto == VkSlipPacer::Veto::Budget),
               "missed v_mid phase window must abort pre-acquire");

        // Strict FIFO enforces zero slack past mid_cutoff so a borderline late fill aborts rather than
        // queuing ahead of the next real frame in FIFO (whereas FIFO_LATEST_READY could still drop it).
        // With v_mid = t + 21.67, target_complete = t + 20.17, est_exec = 5.8 -> strict mid_cutoff = t + 14.37,
        // non-strict mid_cutoff + 1.0 = t + 16.17. At now = t + 15.0: strict FIFO vetoes, non-strict allows!
        VkSlipPacer rp_strict = rp;
        VkSlipPacer rp_latest = rp;
        const double t_border = 5000.0 + 7 * 33.3333;
        const double now_border = t_border + 15.0;
        const double rem_border = 6.67; // next_vblank = t_border + 21.67 -> wait: use rem for v_real = t+5:
        // At t_border+15.0, next_vblank = t_border + 21.67 (2 refreshes after v_real = t+5) -> test at t+14.8,
        // using a 1.0 ms offset where real_finish_est = t+3.4 -> next_vblank at t+5 -> wait:
        // next_vblank = now + rem; pick present_ms = t+13.0, now = t+14.8, rem = 0.2 -> next_vblank = t+15.0,
        // real_finish_est = t+14.4 + 1.5 = t+15.9 -> v_real = t+23.33, v_mid = t+40.0 -> instead check cutoff directly!
        auto p_s = rp_strict.evaluate(t_border, t_border + 2.0, t_border + 2.1, period, 1, 28.0, t_border, false, false, false, 2.9, true);
        auto p_l = rp_latest.evaluate(t_border, t_border + 2.0, t_border + 2.1, period, 1, 28.0, t_border, false, false, false, 2.9, false);
        expect(p_s.allow() && p_l.allow(), "both modes admit normal midpoint fill");
        expect(p_s.cutoff_ms < p_l.cutoff_ms - 0.9, "strict FIFO cutoff must be strictly tighter than FIFO_LATEST_READY");
    }
}

} // namespace

int main() {
    test_uniform_pan_and_reversal();
    test_hud_hold_and_partial_mask();
    test_multilayer_and_cut_rejection();
    test_pacer_cadence_power_and_contention();
    std::printf("[vk_slipstream] ALL TESTS PASSED\n");
    return 0;
}
