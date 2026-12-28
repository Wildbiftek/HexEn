#pragma once
// Platform-neutral cross-governor priority arbiter (zero Windows / D3D / Vulkan types).
//
// Coordinates HexEn's five existing policy headers without replacing them, preventing
// conflicting feedback loops across Oryon, Adreno, Hexagon, and the display subsystem:
//   Priority 0 (Thermal / Safety)      : ThermalPacingGovernor & PowerGate (45 W ceiling / Hot / Battery)
//   Priority 1 (Real-Frame Protection) : vk_contention::Policy (Tier 1/2 Node-0 saturation)
//   Priority 2 (Feature Compatibility) : Async + Local Motion + Full Rate + Uniform output grid
//   Priority 3 (Optional Smoothness)   : VkSlipPacer / Slipstream Framewarp & AutoPresetGovernor
//
// Also computes authoritative, honest runtime status strings and power reserve for the
// Modern Dashboard without ever presenting unconfirmed API submits as confirmed displays.

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>

#include "vk_contention_policy.hpp"
#include "vk_slipstream.hpp"

namespace hexen::soc_governor {

struct Snapshot {
    // Renderer & pipeline state
    bool vk_active = false;
    bool dx12_overlap_active = false;
    bool sync_mode = false;
    bool local_motion = false;
    bool full_rate = true;
    bool foveation_active = false;
    bool output_grid_warped = false;
    bool vk_framewarp_flag = false;
    bool vk_framewarp_foveate_flag = false;
    bool framewarp_enabled = false;
    bool framewarp_configured = false;

    // Power & thermal state
    int ac_line = -1;                 // -1 unknown, 0 battery, 1 AC
    double soc_watts = -1.0;          // < 0 unavailable
    double power_sample_ms = 0.0;
    double now_ms = 0.0;
    bool thermal_guard = true;
    int thermal_state = 0;            // 0=Cool, 1=Warm, 2=Hot
    bool thermal_pacing_active = false;
    double cold_qnn_ms = 0.0;         // <= 0 if missing or not captured while Cool
    bool cold_baseline_from_cool = false; // true iff cold_qnn_ms was sampled in ThermalState::Cool
    double async_step_down_limit_ms = 18.2; // AutoPresetGovernor::async_step_down_limit_ms(median_interval)
    int power_hold_latched = -1;      // slipstream::Governor::Hold, -1 if none

    // Contention & live Framewarp state
    hexen::vk_contention::Tier vk_contention_tier = hexen::vk_contention::Tier::Light;
    hexen::vk_slip::VkSlipPacer::Veto vk_last_veto = hexen::vk_slip::VkSlipPacer::Veto::Cadence;
    double last_warp_ms = 0.0;
    uint64_t session_fills_submitted = 0;
};

struct Decision {
    // True when optional Vulkan Framewarp fills are permitted by cross-governor precedence.
    bool allow_vk_framewarp_fill = false;
    // True when Async AutoPresetGovernor should pause downward stepping because Thermal Guard
    // intentionally throttled NPU cadence (avoiding double-penalizing quality). Never true in Sync,
    // where stepping down while Hot is the intended thermal response.
    bool hold_auto_preset_step_down = false;
    // True when Thermal Guard Hot state should pause optional GPU extras.
    bool thermal_suppresses_extras = false;
    // Remaining SoC power headroom below the 45 W Framewarp ceiling (-1 if unknown).
    double power_reserve_w = -1.0;
    // Effective PowerGate hold state (-1 if compatibility blocked before Priority 0).
    int power_hold = -1;
    // Authoritative veto reason when allow_vk_framewarp_fill is false.
    hexen::vk_slip::VkSlipPacer::Veto vk_block_veto = hexen::vk_slip::VkSlipPacer::Veto::Ready;
    // Authoritative, honest status message for the Modern Dashboard.
    std::string framewarp_status;
};

inline double compute_power_reserve_w(double soc_watts, double ceiling_w = 45.0) {
    if (!std::isfinite(soc_watts) || soc_watts < 0.0) return -1.0;
    return std::max(0.0, ceiling_w - soc_watts);
}

inline Decision arbitrate(const Snapshot& s) {
    Decision d{};
    d.power_reserve_w = compute_power_reserve_w(s.soc_watts, 45.0);
    const bool hot = s.thermal_guard && (s.thermal_state >= 2);
    d.thermal_suppresses_extras = hot;

    // Async: hold AutoPresetGovernor step-down ONLY when Thermal Guard is actively pacing
    // AND a verified Cool-state baseline (cold_qnn_ms) fits within the active step-down limit,
    // proving the slowdown is Thermal Guard's doing (not an inherently heavy preset or Warm start).
    // Sync: KEEP thermal Hot step-down as the intended thermal response.
    const bool cold_fits_limit = s.cold_baseline_from_cool &&
        std::isfinite(s.cold_qnn_ms) && s.cold_qnn_ms > 0.1 &&
        std::isfinite(s.async_step_down_limit_ms) && s.async_step_down_limit_ms > 0.1 &&
        (s.cold_qnn_ms <= s.async_step_down_limit_ms);
    d.hold_auto_preset_step_down = !s.sync_mode && s.thermal_guard &&
        s.thermal_pacing_active && cold_fits_limit;

    using Veto = hexen::vk_slip::VkSlipPacer::Veto;

    // 1. Check renderer / feature compatibility (Priority 2)
    if (s.vk_active) {
        if (!s.vk_framewarp_flag) {
            d.vk_block_veto = Veto::Cadence;
            d.framewarp_status = "Enable --vk-framewarp for Vulkan Framewarp";
            return d;
        }
        if (s.sync_mode || !s.local_motion) {
            d.vk_block_veto = Veto::Cadence;
            d.framewarp_status = "Needs Async Vulkan and Local motion";
            return d;
        }
        const bool fov_blocked = s.vk_framewarp_foveate_flag ? s.output_grid_warped : s.foveation_active;
        if (!s.framewarp_configured || fov_blocked || !s.full_rate) {
            d.vk_block_veto = Veto::Cadence;
            d.framewarp_status = fov_blocked
                ? "Paused while Foveation is active"
                : "Needs Full rate and a uniform output grid";
            return d;
        }
    } else {
        if (!s.dx12_overlap_active || !s.local_motion) {
            d.vk_block_veto = Veto::Cadence;
            d.framewarp_status = "Needs Overlap and Local motion";
            return d;
        }
        if (!s.framewarp_configured) {
            d.vk_block_veto = Veto::Cadence;
            d.framewarp_status = s.foveation_active
                ? "Paused while Foveation is active"
                : "Needs Full rate and a 2x or >=512 preset";
            return d;
        }
    }

    // 2. Priority 0: Thermal & Power safety gate (45 W ceiling / AC / Hot)
    using Guard = slipstream::Governor;
    Guard::Hold h = Guard::hold(s.ac_line, s.soc_watts, s.power_sample_ms, s.now_ms, hot);
    if (s.power_hold_latched >= 0 && s.power_hold_latched < int(Guard::Ready)) {
        if (h == Guard::Rearm) h = Guard::Hold(s.power_hold_latched);
    } else if (h == Guard::Rearm) {
        h = Guard::Ready;
    }
    d.power_hold = int(h);
    switch (h) {
        case Guard::Supply:
            d.vk_block_veto = Veto::Power;
            d.framewarp_status = "Waiting for AC power";
            return d;
        case Guard::Telemetry:
            d.vk_block_veto = Veto::Power;
            d.framewarp_status = "Waiting for SoC power reading";
            return d;
        case Guard::Thermal:
            d.vk_block_veto = Veto::Power;
            d.framewarp_status = "Paused by thermal guard";
            return d;
        case Guard::Ceiling:
            d.vk_block_veto = Veto::Power;
            d.framewarp_status = "Paused at 45 W SoC limit";
            return d;
        case Guard::Rearm:
            d.vk_block_veto = Veto::Power;
            d.framewarp_status = "Cooling below 42 W";
            return d;
        case Guard::Ready:
            break;
    }

    // 3. Priority 1: Real-frame protection under Adreno Node-0 contention (Vulkan)
    if (s.vk_active && s.vk_contention_tier >= hexen::vk_contention::Tier::OffloadLift) {
        d.allow_vk_framewarp_fill = false;
        d.vk_block_veto = Veto::Budget;
        d.framewarp_status = "GPU-limited (protecting real frames on Node 0)";
        return d;
    }

    d.allow_vk_framewarp_fill = s.vk_active && s.framewarp_enabled && !d.thermal_suppresses_extras;
    if (!d.allow_vk_framewarp_fill) {
        d.vk_block_veto = d.thermal_suppresses_extras ? Veto::Power : Veto::Cadence;
    }

    // 4. Priority 3: Authoritative active / standby status (never claims "confirmed" without ETW/DXGI proof)
    if (s.last_warp_ms > 0.0 && s.last_warp_ms > s.now_ms - 500.0) {
        char buf[96];
        if (d.power_reserve_w >= 0.0) {
            std::snprintf(buf, sizeof(buf), "Active (%.1f W reserve)", d.power_reserve_w);
        } else {
            std::snprintf(buf, sizeof(buf), "Filling spare refreshes");
        }
        d.framewarp_status = buf;
        return d;
    }

    if (s.vk_active) {
        using V = hexen::vk_slip::VkSlipPacer::Veto;
        switch (s.vk_last_veto) {
            case V::Motion:   d.framewarp_status = "Awaiting steady camera pan"; break;
            case V::Budget:   d.framewarp_status = "GPU-limited (waiting for headroom)"; break;
            case V::Phase:    d.framewarp_status = "Waiting for refresh phase window"; break;
            case V::Cooldown: d.framewarp_status = "Cooling down after slow fill"; break;
            case V::RealBusy: d.framewarp_status = "Protecting in-flight real frame"; break;
            case V::Cadence:
            default:          d.framewarp_status = "Needs steady 30-40 FPS at 120 Hz"; break;
        }
    } else {
        d.framewarp_status = "Needs a steady 30 FPS pan at 120 Hz";
    }
    return d;
}

} // namespace hexen::soc_governor
