// Host-only unit tests for cross-governor priority arbiter (native/soc_governor.hpp).
#include "soc_governor.hpp"

#include <cassert>
#include <cmath>
#include <cstdio>

using namespace hexen::soc_governor;
using Tier = hexen::vk_contention::Tier;
using Veto = hexen::vk_slip::VkSlipPacer::Veto;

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
        const auto d = arbitrate(s);
        assert(!d.allow_vk_framewarp_fill);
        assert(d.thermal_suppresses_extras);
        assert(d.hold_auto_preset_step_down); // prevents AutoPresetGovernor double-penalizing!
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

    std::printf("[soc_governor] ALL UNIT TESTS PASSED\n");
    return 0;
}
