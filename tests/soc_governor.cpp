// Host-only unit tests for cross-governor priority arbiter (native/soc_governor.hpp)
// AND end-to-end real-consumer tests through ThermalPacingGovernor, AutoPresetGovernor,
// vk_contention::Policy, and VkSlipPacer (Step 6).
#include "soc_governor.hpp"
#include "thermal_pacing.hpp"

#include <cassert>
#include <cmath>
#include <cstdio>
#include <vector>

using namespace hexen::soc_governor;
using Tier = hexen::vk_contention::Tier;
using Veto = hexen::vk_slip::VkSlipPacer::Veto;

struct MockPreset {
    int passes = 1;
    int width = 384;
    int height = 224;
    double gop = 1.0;
    bool is_tile_ref = false;
    bool is_2x = false;
};

static std::vector<MockPreset> mock_presets() {
    return {
        {1, 384, 224, 1.00},
        {1, 512, 288, 1.77},
        {1, 640, 360, 2.77},
    };
}

static Snapshot base_vk_ready() {
    Snapshot s{};
    s.vk_active = true;
    s.sync_mode = false;
    s.local_motion = true;
    s.full_rate = true;
    s.vk_framewarp_flag = true;
    s.framewarp_enabled = true;
    s.framewarp_configured = true;
    s.ac_line = 1;
    s.soc_watts = 28.5;
    s.power_sample_ms = 1000.0;
    s.now_ms = 1050.0;
    s.thermal_guard = true;
    s.thermal_state = 0;
    s.vk_contention_tier = Tier::Light;
    s.vk_last_veto = Veto::Ready;
    s.last_warp_ms = 1040.0;
    return s;
}

int main() {
    // 1. Clean ready state: permits Vulkan Framewarp & reports exact power reserve (45 - 28.5 = 16.5 W).
    {
        const auto s = base_vk_ready();
        const auto d = arbitrate(s);
        assert(d.allow_vk_framewarp_fill);
        assert(!d.hold_auto_preset_step_down);
        assert(!d.thermal_suppresses_extras);
        assert(std::fabs(d.power_reserve_w - 16.5) < 1e-6);
        assert(d.framewarp_status.find("Active") != std::string::npos);
        assert(d.framewarp_status.find("16.5 W") != std::string::npos);
    }

    // 2. Priority 0 (Thermal/Power) overrides everything: Hot or >=45 W or Battery pauses fills.
    {
        auto s = base_vk_ready();
        s.thermal_state = 2; // Hot
        s.thermal_pacing_active = true;
        // Without a Cool-state baseline, Hot does NOT blindly hold Auto Quality step-down.
        const auto d_nobase = arbitrate(s);
        assert(!d_nobase.allow_vk_framewarp_fill);
        assert(d_nobase.thermal_suppresses_extras);
        assert(!d_nobase.hold_auto_preset_step_down);
        assert(d_nobase.framewarp_status == "Paused by thermal guard");

        // With a Cool-state baseline fitting the limit (14.0 ms <= 18.2 ms), Hot DOES hold step-down.
        s.cold_baseline_from_cool = true;
        s.cold_qnn_ms = 14.0;
        s.async_step_down_limit_ms = 18.2;
        const auto d = arbitrate(s);
        assert(!d.allow_vk_framewarp_fill);
        assert(d.thermal_suppresses_extras);
        assert(d.hold_auto_preset_step_down);
        assert(d.framewarp_status == "Paused by thermal guard");
    }
    {
        auto s = base_vk_ready();
        s.soc_watts = 47.2;
        const auto d = arbitrate(s);
        assert(!d.allow_vk_framewarp_fill);
        assert(d.power_reserve_w == 0.0);
        assert(d.framewarp_status == "Paused at 45 W SoC limit");
    }
    {
        auto s = base_vk_ready();
        s.ac_line = 0; // Battery
        const auto d = arbitrate(s);
        assert(!d.allow_vk_framewarp_fill);
        assert(d.framewarp_status == "Waiting for AC power");
    }

    // 3. Priority 1 (Node-0 contention Tier 1/2) suppresses optional Framewarp to protect real frames.
    {
        auto s = base_vk_ready();
        s.vk_contention_tier = Tier::OffloadLift;
        const auto d = arbitrate(s);
        assert(!d.allow_vk_framewarp_fill);
        assert(d.framewarp_status.find("Node 0") != std::string::npos);
    }

    // 4. Priority 2 (Foveation): 2x Async foveation blocked without --vk-framewarp-foveate,
    //    allowed when --vk-framewarp-foveate is set and output_grid_warped == false!
    {
        auto s = base_vk_ready();
        s.foveation_active = true;
        s.output_grid_warped = false;
        s.vk_framewarp_foveate_flag = false;
        s.framewarp_configured = false;
        const auto d_off = arbitrate(s);
        assert(!d_off.allow_vk_framewarp_fill);
        assert(d_off.framewarp_status == "Paused while Foveation is active");

        s.vk_framewarp_foveate_flag = true;
        s.framewarp_configured = true;
        const auto d_on = arbitrate(s);
        assert(d_on.allow_vk_framewarp_fill);
    }

    // 5. Honest standby reasons from VkSlipPacer::Veto (when last_warp_ms is stale).
    {
        auto s = base_vk_ready();
        s.last_warp_ms = 0.0;
        s.vk_last_veto = Veto::Phase;
        assert(arbitrate(s).framewarp_status == "Waiting for refresh phase window");
        s.vk_last_veto = Veto::Motion;
        assert(arbitrate(s).framewarp_status == "Awaiting steady camera pan");
        s.vk_last_veto = Veto::Budget;
        assert(arbitrate(s).framewarp_status == "GPU-limited (waiting for headroom)");
    }

    // 6. DX12 Overlap compatibility messages stay accurate.
    {
        Snapshot s{};
        s.vk_active = false;
        s.dx12_overlap_active = true;
        s.local_motion = true;
        s.foveation_active = true;
        s.framewarp_configured = false;
        assert(arbitrate(s).framewarp_status == "Paused while Foveation is active");
    }

    // 7. REAL CONSUMER (r34 Step 5 narrowed hold):
    //    ThermalPacingGovernor -> soc_governor::arbitrate -> AutoPresetGovernor (Async)
    //    a) 30 ms preset at 60 FPS while Warm MUST step down (even if sampled while Cool or Warm),
    //       because 30 ms > 18.2 ms step-down limit and 60/s cap never limits a 33/s preset.
    //    b) Missing baseline or baseline captured while Warm/battery MUST NOT hold.
    //    c) Fast preset (14.5 ms sampled while Cool) slowed only by Duty mode to 20.0 ms while Warm
    //       at 60 FPS MUST still hold (14.5 <= 18.2), then step down once Cool if still > 18.2 ms.
    {
        const auto presets = mock_presets();
        const double limit60 = overlay_extras::AutoPresetGovernor::async_step_down_limit_ms(16.67);
        assert(std::fabs(limit60 - 18.2) < 1e-6);

        // 7a. Heavy 30 ms preset at 60 FPS while Warm (Cool baseline = 30.0 ms > 18.2 ms): MUST step down!
        {
            overlay_extras::ThermalPacingGovernor tgov;
            tgov.reset(/*preset_idx=*/2);
            // Confirm Cool and collect 6 Cool samples at 30.0 ms
            tgov.evaluate(0.0, 26.0, 1, 30.0, false);
            for (int i = 0; i < 6; ++i) tgov.observe_qnn(2, 30.0);
            assert(tgov.has_cool_baseline());
            assert(std::fabs(tgov.valid_cool_baseline_ms() - 30.0) < 1e-6);
            // Enter Warm (44 W AC, or battery)
            tgov.evaluate(3100.0, 44.0, 1, 30.5, false);
            const auto td = tgov.evaluate(6200.0, 44.0, 1, 30.5, false);
            assert(td.state == overlay_extras::ThermalState::Warm);
            const bool pacing_active = (td.cap_npu_hz > 0.5) || (td.cap_frame_stride > 1) ||
                                       (td.state != overlay_extras::ThermalState::Cool && td.want_duty_cycle);
            assert(pacing_active);

            auto s = base_vk_ready();
            s.sync_mode = false;
            s.thermal_guard = true;
            s.thermal_state = int(td.state);
            s.thermal_pacing_active = pacing_active;
            s.cold_qnn_ms = tgov.valid_cool_baseline_ms();
            s.cold_baseline_from_cool = tgov.has_cool_baseline();
            s.async_step_down_limit_ms = limit60;
            const auto dec = arbitrate(s);
            assert(!dec.hold_auto_preset_step_down);

            overlay_extras::AutoPresetGovernor agov;
            const int stepped = agov.evaluate(presets, /*cur_idx=*/2, /*is_sync=*/false,
                                              /*rolling_npu_ms=*/30.5, /*rolling_proc_ms=*/32.0,
                                              /*now_ms=*/10000.0, /*ignore_time_gate=*/true,
                                              /*thermal_hot=*/dec.thermal_suppresses_extras,
                                              /*median_source_interval_ms=*/16.67,
                                              /*hold_step_down=*/dec.hold_auto_preset_step_down);
            assert(stepped == 1);
        }

        // 7b. Missing baseline or baseline captured while Warm/battery: MUST NOT hold even if 14 ms!
        {
            overlay_extras::ThermalPacingGovernor tgov;
            tgov.reset(/*preset_idx=*/2);
            // Started immediately on battery (Warm on first evaluate — never confirmed Cool!)
            const auto td = tgov.evaluate(0.0, 22.0, /*ac_status=*/0, 14.5, false);
            assert(td.state == overlay_extras::ThermalState::Warm);
            for (int i = 0; i < 8; ++i) tgov.observe_qnn(2, 14.5);
            assert(!tgov.has_cool_baseline());
            assert(tgov.valid_cool_baseline_ms() == 0.0);

            auto s = base_vk_ready();
            s.sync_mode = false;
            s.thermal_guard = true;
            s.thermal_state = int(td.state);
            s.thermal_pacing_active = true;
            s.cold_qnn_ms = tgov.valid_cool_baseline_ms();
            s.cold_baseline_from_cool = tgov.has_cool_baseline();
            s.async_step_down_limit_ms = limit60;
            const auto dec = arbitrate(s);
            assert(!dec.hold_auto_preset_step_down);

            overlay_extras::AutoPresetGovernor agov;
            const int stepped = agov.evaluate(presets, 2, false, 20.0, 22.0, 12000.0, true,
                                              dec.thermal_suppresses_extras, 16.67,
                                              dec.hold_auto_preset_step_down);
            assert(stepped == 1);
        }

        // 7c. Fast preset (14.5 ms sampled while Cool) slowed only by Duty mode to 20.0 ms while Warm
        //     at 60 FPS (18.2 ms limit): MUST STILL HOLD! Once Cool again, > 18.2 ms steps down normally.
        {
            overlay_extras::ThermalPacingGovernor tgov;
            tgov.reset(/*preset_idx=*/2);
            tgov.evaluate(0.0, 25.0, 1, 14.5, false); // confirms Cool
            for (int i = 0; i < 6; ++i) tgov.observe_qnn(2, 14.5);
            assert(tgov.has_cool_baseline());
            assert(std::fabs(tgov.valid_cool_baseline_ms() - 14.5) < 1e-6);

            // Enter Warm where Duty mode is engaged and slows the fast preset to 20.0 ms
            tgov.evaluate(3100.0, 44.0, 1, 20.0, false);
            const auto td = tgov.evaluate(6200.0, 44.0, 1, 20.0, false);
            assert(td.state == overlay_extras::ThermalState::Warm);
            assert(td.want_duty_cycle);
            const bool pacing_active = (td.cap_npu_hz > 0.5) || (td.cap_frame_stride > 1) ||
                                       (td.state != overlay_extras::ThermalState::Cool && td.want_duty_cycle);
            assert(pacing_active);

            auto s = base_vk_ready();
            s.sync_mode = false;
            s.thermal_guard = true;
            s.thermal_state = int(td.state);
            s.thermal_pacing_active = pacing_active;
            s.cold_qnn_ms = tgov.valid_cool_baseline_ms();
            s.cold_baseline_from_cool = tgov.has_cool_baseline();
            s.async_step_down_limit_ms = limit60;
            const auto dec = arbitrate(s);
            assert(dec.hold_auto_preset_step_down);

            overlay_extras::AutoPresetGovernor agov;
            const int held = agov.evaluate(presets, /*cur_idx=*/2, /*is_sync=*/false,
                                           /*rolling_npu_ms=*/20.0, /*rolling_proc_ms=*/22.0,
                                           /*now_ms=*/10000.0, /*ignore_time_gate=*/true,
                                           /*thermal_hot=*/dec.thermal_suppresses_extras,
                                           /*median_source_interval_ms=*/16.67,
                                           /*hold_step_down=*/dec.hold_auto_preset_step_down);
            assert(held == -1);

            // Once Cool / NOT thermal-pacing, hold clears and > 18.2 ms steps down!
            s.thermal_state = 0;
            s.thermal_pacing_active = false;
            const auto dec_cool = arbitrate(s);
            assert(!dec_cool.hold_auto_preset_step_down);
            const int stepped = agov.evaluate(presets, /*cur_idx=*/2, /*is_sync=*/false,
                                              20.0, 22.0, 15000.0, true,
                                              dec_cool.thermal_suppresses_extras, 16.67,
                                              dec_cool.hold_auto_preset_step_down);
            assert(stepped == 1);
        }

        // 7d. 30 FPS game (33.33 ms interval -> 28.33 ms limit): 22.0 ms Cool baseline fits at 30 FPS
        //     (holds if slowed to 29.5 ms while Warm), but does NOT fit at 60 FPS (steps down while Warm).
        {
            const double limit30 = overlay_extras::AutoPresetGovernor::async_step_down_limit_ms(33.33);
            assert(limit30 > 28.0 && limit30 < 28.5);
            auto s = base_vk_ready();
            s.sync_mode = false;
            s.thermal_guard = true;
            s.thermal_state = 1;
            s.thermal_pacing_active = true;
            s.cold_qnn_ms = 22.0;
            s.cold_baseline_from_cool = true;
            s.async_step_down_limit_ms = limit30;
            assert(arbitrate(s).hold_auto_preset_step_down);
            s.async_step_down_limit_ms = limit60;
            assert(!arbitrate(s).hold_auto_preset_step_down);
        }
    }

    // 8. REAL CONSUMER: Sync + Thermal Guard Hot MUST KEEP step-down (intended thermal response)!
    {
        const auto presets = mock_presets();
        auto s = base_vk_ready();
        s.sync_mode = true;
        s.thermal_guard = true;
        s.thermal_state = int(overlay_extras::ThermalState::Hot);
        s.thermal_pacing_active = true; // even if somehow set, Sync never holds step-down
        const auto dec = arbitrate(s);
        assert(!dec.hold_auto_preset_step_down);
        assert(dec.thermal_suppresses_extras);

        overlay_extras::AutoPresetGovernor agov;
        // Even with fast proc time (11.0 ms < 16.5 ms), Sync Hot must step down!
        const int stepped = agov.evaluate(presets, /*cur_idx=*/2, /*is_sync=*/true,
                                          /*rolling_npu_ms=*/9.0, /*rolling_proc_ms=*/11.0,
                                          /*now_ms=*/20000.0, /*ignore_time_gate=*/true,
                                          /*thermal_hot=*/dec.thermal_suppresses_extras,
                                          /*median_source_interval_ms=*/0.0,
                                          /*hold_step_down=*/dec.hold_auto_preset_step_down);
        assert(stepped == 1);
    }

    // 9. REAL CONSUMER: vk_contention::Policy -> soc_governor::arbitrate -> VkSlipPacer Framewarp gate
    {
        hexen::vk_contention::Policy cpol;
        hexen::vk_slip::VkSlipPacer pacer;
        const double period = 8.3333;
        // Warm up VkSlipPacer to Ready at 30 FPS on 120 Hz, light load
        for (int i = 0; i < 6; ++i) {
            const double t = 1000.0 + i * 33.3333;
            const auto cdec = cpol.observe(1.2, 0.8, false, 30.0, t);
            auto s = base_vk_ready();
            s.now_ms = t + 2.1;
            s.power_sample_ms = t;
            s.vk_contention_tier = cdec.tier;
            const auto sdec = arbitrate(s);
            assert(sdec.allow_vk_framewarp_fill);
            const auto plan = pacer.evaluate(t, t + 2.0, t + 2.1, period, 1, 30.0, t,
                                             sdec.thermal_suppresses_extras, false);
            if (i >= 4) assert(plan.allow());
        }
        // Now inject Node-0 contention into real vk_contention::Policy until it hits Tier::OffloadLift
        hexen::vk_contention::Decision cdec{};
        double t_cont = 1300.0;
        for (int i = 0; i < 40; ++i) {
            t_cont += 33.3333;
            cdec = cpol.observe(12.0, 1.0, false, 30.0, t_cont); // 11 ms Node-0 queue wait!
        }
        assert(cdec.tier >= Tier::OffloadLift);
        auto s = base_vk_ready();
        s.now_ms = t_cont + 2.1;
        s.power_sample_ms = t_cont;
        s.vk_contention_tier = cdec.tier;
        const auto sdec_cont = arbitrate(s);
        // Governor MUST block Framewarp with Veto::Budget (Priority 1) even though VkSlipPacer is otherwise warmed up!
        assert(!sdec_cont.allow_vk_framewarp_fill);
        assert(sdec_cont.vk_block_veto == Veto::Budget);

        // And Hot thermal must block Framewarp with Veto::Power (Priority 0) & thermal_suppresses_extras == true!
        s.vk_contention_tier = Tier::Light;
        s.thermal_state = 2;
        const auto sdec_hot = arbitrate(s);
        assert(!sdec_hot.allow_vk_framewarp_fill);
        assert(sdec_hot.thermal_suppresses_extras);
        assert(sdec_hot.vk_block_veto == Veto::Power);
    }

    // 10. r37 Step 5: Flow shedding with --vk-framewarp ON must engage when Framewarp is
    //     power-gated (>45 W) or GPU-vetoed (Tier >= 1), and lift when <45 W & Tier 0!
    {
        auto should_shed = [](bool shed_flag, Tier tier, bool fw_flag, const Decision& d) {
            const bool fw_allowed = fw_flag && d.allow_vk_framewarp_fill;
            return shed_flag && (tier >= Tier::OffloadLift) && !fw_allowed;
        };
        // Heavy game (KCD II ~48.8 W, Tier 1/2, --vk-framewarp ON): power-gated -> MUST shed!
        auto s_heavy = base_vk_ready();
        s_heavy.soc_watts = 48.8;
        s_heavy.vk_contention_tier = Tier::OffloadLift;
        const auto d_heavy = arbitrate(s_heavy);
        assert(!d_heavy.allow_vk_framewarp_fill);
        assert(should_shed(true, Tier::OffloadLift, true, d_heavy));

        // Light/medium 35 FPS game (34 W, Tier 0, --vk-framewarp ON): Framewarp active -> MUST NOT shed!
        auto s_light = base_vk_ready();
        s_light.soc_watts = 34.0;
        s_light.vk_contention_tier = Tier::Light;
        const auto d_light = arbitrate(s_light);
        assert(d_light.allow_vk_framewarp_fill);
        assert(!should_shed(true, Tier::Light, true, d_light));
    }

    std::printf("[soc_governor] ALL UNIT + REAL-CONSUMER TESTS PASSED\n");
    return 0;
}
