#include "vk_recovery.hpp"
#include "vk_selfcheck.hpp"
#include "frame_pipeline.hpp"

#include <cassert>
#include <cstdio>
#include <vector>

namespace {

using namespace hexen::resilience;

void test_fence_stall_policy() {
    VkFenceStallConfig cfg{};
    cfg.step_timeout_ns = 100000000ull;  // 100 ms
    cfg.hide_after_ms = 250.0;
    cfg.fault_after_ms = 2000.0;

    // 1. Transient 600 ms stall: hides overlay at >=250 ms, keeps waiting, recovers at 600 ms and unhides!
    {
        double sim_ms = 1000.0;
        std::vector<std::pair<double, bool>> hide_events;
        int steps = 0;
        double stalled = 0.0;
        auto outcome = wait_fence_with_stall_policy(
            [&](uint64_t) -> int {
                ++steps;
                sim_ms += 100.0;
                return (steps >= 6) ? 0 : 1;  // signals at +600 ms
            },
            [&]() { return sim_ms; },
            [&](bool h) { hide_events.push_back({sim_ms - 1000.0, h}); },
            []() { return false; },
            cfg,
            &stalled);
        assert(outcome == VkFenceWaitOutcome::Success);
        assert(steps == 6);
        assert(stalled == 600.0);
        // Must hide at 300 ms (first step >= 250 ms) and unhide on recovery at 600 ms.
        assert(hide_events.size() == 2);
        assert(hide_events[0].first == 300.0 && hide_events[0].second == true);
        assert(hide_events[1].first == 600.0 && hide_events[1].second == false);
    }

    // 2. Permanent stall: hides at >=250 ms, stays hidden, escalates to StalledTimeout at >=2000 ms.
    {
        double sim_ms = 5000.0;
        bool currently_hidden = false;
        int hide_calls = 0;
        double stalled = 0.0;
        auto outcome = wait_fence_with_stall_policy(
            [&](uint64_t) -> int {
                sim_ms += 100.0;
                return 1;  // perpetual timeout
            },
            [&]() { return sim_ms; },
            [&](bool h) {
                currently_hidden = h;
                ++hide_calls;
            },
            []() { return false; },
            cfg,
            &stalled);
        assert(outcome == VkFenceWaitOutcome::StalledTimeout);
        assert(currently_hidden);
        assert(hide_calls == 1);
        assert(stalled == 2000.0);
    }

    // 3. Real device error (VK_ERROR_DEVICE_LOST): fails immediately on step 1 and hides overlay!
    {
        double sim_ms = 100.0;
        bool currently_hidden = false;
        int steps = 0;
        auto outcome = wait_fence_with_stall_policy(
            [&](uint64_t) -> int {
                ++steps;
                sim_ms += 5.0;
                return -4;  // VK_ERROR_DEVICE_LOST
            },
            [&]() { return sim_ms; },
            [&](bool h) { currently_hidden = h; },
            []() { return false; },
            cfg);
        assert(outcome == VkFenceWaitOutcome::DeviceError);
        assert(steps == 1);
        assert(currently_hidden);
    }
}

void test_present_rebuild_limiter() {
    VkPresentRebuildTracker tr;
    int delay = 0;
    assert(tr.try_record_rebuild(1000.0, &delay) && delay == 150);
    assert(tr.try_record_rebuild(5000.0, &delay) && delay == 400);
    assert(tr.try_record_rebuild(20000.0, &delay) && delay == 1000);
    // 4th rebuild within 60 s window -> rejected (-> escalate to real Vulkan fault)
    assert(!tr.try_record_rebuild(55000.0, &delay) && delay == 0);

    // Once first timestamp ages past 60 s (1000 + 60001 = 61001), 1 slot opens again
    assert(tr.try_record_rebuild(62000.0, &delay) && delay == 1000);
    assert(!tr.try_record_rebuild(63000.0, &delay));
}

void test_vk_recovery_policy_and_cascade_independence() {
    VkRecoveryPolicy vk_pol;
    OverlapRecoveryPolicy dx_pol;

    // 1. NPU fault must NEVER blame Vulkan or DX12.
    assert(classify_vk_failure("graphExecute:g_640 QNN=14001") == VkFaultKind::NpuError);
    assert(!vk_pol.record_fault(VkFaultKind::NpuError, "QNN=14001", 1000.0, 1));
    assert(vk_pol.can_use_vk());
    assert(vk_pol.total_faults == 0);

    // 2. Single Vulkan fault -> falls back to DX12 Overlap on qualifying window, or DX11 otherwise,
    //    WITHOUT consuming any DX12 Overlap retry!
    assert(vk_pol.record_fault(VkFaultKind::FenceTimeout, "Vulkan fence wait stalled >2000ms (VK_TIMEOUT)", 1000.0, 1));
    assert(!vk_pol.can_use_vk());
    assert(vk_pol.vk_suspended && !vk_pol.session_vk_disabled);
    assert(vk_pol.next_retry_after_ms == 31000.0);
    assert(dx_pol.retries_used == 0 && dx_pol.total_faults == 0 && dx_pol.can_use_dx12());

    // Cascade check: qualifying window cascades Vulkan -> Auto -> DX12 Overlap.
    const auto eff = effective_output_with_vk_fallback(hexen::Output::Vulkan, /*vk_failed=*/true);
    assert(eff == hexen::Output::Auto);
    hexen::pipeline::Renderer qualified_win{eff, true, true, true, false};
    assert(qualified_win.dx12() && qualified_win.overlap(true, 2));
    // Non-qualifying window (e.g. !exact or dx12_failed) cascades to DX11.
    hexen::pipeline::Renderer nonqual_win{eff, true, true, false, false};
    assert(!nonqual_win.dx12());
    hexen::pipeline::Renderer dx12_dead{eff, true, true, true, true};
    assert(!dx12_dead.dx12());

    // 3. Quiet moment + backoff retry returns to Vulkan.
    assert(!vk_pol.try_begin_retry(20000.0, {true, false, false}));
    assert(!vk_pol.try_begin_retry(32000.0, {false, false, false}));
    assert(vk_pol.try_begin_retry(32000.0, {false, true, false}));
    assert(vk_pol.retries_used == 1 && vk_pol.can_use_vk());

    // 4. 10 healthy minutes earns 1 Vulkan retry back (matching overlap_recovery.hpp).
    assert(!vk_pol.note_healthy_tick(32000.0));
    assert(!vk_pol.note_healthy_tick(631999.0));
    assert(vk_pol.note_healthy_tick(632000.0));
    assert(vk_pol.retries_used == 0 && vk_pol.retries_replenished == 1);

    // 5. Repeating fault hits 3-retry cap (30s -> 60s -> 120s) and settles on fallback.
    double t = 700000.0;
    assert(vk_pol.record_fault(VkFaultKind::DeviceLost, "VK_ERROR_DEVICE_LOST", t, 1));
    assert(vk_pol.next_retry_after_ms == t + 30000.0);
    t += 30000.0;
    assert(vk_pol.try_begin_retry(t, {true, false, false}) && vk_pol.retries_used == 1);

    assert(vk_pol.record_fault(VkFaultKind::PresentFailed, "present rebuild limit", t, 1));
    assert(vk_pol.next_retry_after_ms == t + 60000.0);
    t += 60000.0;
    assert(vk_pol.try_begin_retry(t, {false, false, true}) && vk_pol.retries_used == 2);

    assert(vk_pol.record_fault(VkFaultKind::DeviceLost, "VK_ERROR_DEVICE_LOST", t, 2));
    assert(vk_pol.next_retry_after_ms == t + 120000.0);
    t += 120000.0;
    assert(vk_pol.try_begin_retry(t, {false, true, false}) && vk_pol.retries_used == 3);

    // 4th fault exhausts 3-retry limit -> session_vk_disabled, DX12 retries STILL untouched!
    assert(vk_pol.record_fault(VkFaultKind::DeviceLost, "VK_ERROR_DEVICE_LOST", t, 2));
    assert(vk_pol.session_vk_disabled && !vk_pol.can_use_vk());
    assert(!vk_pol.try_begin_retry(t + 999999.0, {true, true, true}));
    assert(dx_pol.retries_used == 0 && dx_pol.total_faults == 0);

    // 6. Unlock/resume resets lockout and grants 1 retry; VkUnsupported stays disabled.
    assert(vk_pol.on_unlock_or_resume(t + 5000.0));
    assert(vk_pol.can_use_vk() && vk_pol.retries_used == 2);
    assert(vk_pol.record_fault(VkFaultKind::VkUnsupported, "No Vulkan 1.4 device", t + 6000.0, 3));
    assert(vk_pol.permanent_vk_unsupported && vk_pol.session_vk_disabled);
    assert(!vk_pol.on_unlock_or_resume(t + 7000.0));
    assert(!vk_pol.can_use_vk());
}

void test_fault_spec_parser() {
    VkFaultInjectionSpec spec{};
    assert(parse_vk_fault_spec("timeout", spec) && spec.kind == VkFaultKind::FenceTimeout && spec.remaining == 1);
    assert(parse_vk_fault_spec("device_lost:4", spec) && spec.kind == VkFaultKind::DeviceLost && spec.remaining == 4);
    assert(parse_vk_fault_spec("device-lost:2:10", spec) && spec.kind == VkFaultKind::DeviceLost &&
           spec.remaining == 2 && spec.after_frames == 10);
    assert(parse_vk_fault_spec("present_fail:5", spec) && spec.kind == VkFaultKind::PresentFailed && spec.remaining == 5);
    assert(!parse_vk_fault_spec("bogus", spec));
    assert(!parse_vk_fault_spec("", spec));
}

void test_vk_ion_coherency_selfcheck_contract() {
    using namespace hexen::vk_check;
    // 1. Extension advertisement alone must NEVER mark ion_coherent or zero_copy_safe!
    VkSelfCheckEntry e{};
    e.htp_arch = 81;
    e.ion_report.ext_external_memory_host = true;
    VkSelfCheckCache::evaluate_entry(e);
    assert(e.passed);
    assert(!e.ion_report.zero_copy_safe);
    assert(!e.ion_coherent);

    // 2. Full coherent hardware verification passes with cache_maintenance_required == false
    e.ion_report.ion_heap_available = true;
    e.ion_report.ion_heap_id = 25;
    e.ion_report.host_ptr_import_ok = true;
    e.ion_report.supported_mem_type_bits = 0x12;
    e.ion_report.selected_mem_type_index = 4;
    e.ion_report.host_visible = true;
    e.ion_report.host_cached = false;
    e.ion_report.host_coherent = true;
    e.ion_report.vk_mapped_same_ptr = true;
    e.ion_report.qnn_registered = true;
    e.ion_report.cross_device_verified = true;
    e.ion_report.verified_mismatches = 0;
    VkSelfCheckCache::evaluate_entry(e);
    assert(e.ion_report.zero_copy_safe);
    assert(!e.ion_report.cache_maintenance_required);
    assert(e.ion_coherent);

    // 3. Non-coherent HOST_VISIBLE verified memory requires cache maintenance and keeps ion_coherent == false
    e.ion_report.host_coherent = false;
    e.ion_report.host_cached = true;
    VkSelfCheckCache::evaluate_entry(e);
    assert(e.ion_report.zero_copy_safe);
    assert(e.ion_report.cache_maintenance_required);
    assert(!e.ion_coherent);

    // 4. Any cross-device mismatch or aliased map immediately disables zero_copy_safe
    e.ion_report.host_coherent = true;
    e.ion_report.verified_mismatches = 1;
    VkSelfCheckCache::evaluate_entry(e);
    assert(!e.ion_report.zero_copy_safe && !e.ion_coherent);

    e.ion_report.verified_mismatches = 0;
    e.ion_report.vk_mapped_same_ptr = false;
    VkSelfCheckCache::evaluate_entry(e);
    assert(!e.ion_report.zero_copy_safe && !e.ion_coherent);
}

}  // namespace

int main() {
    test_fence_stall_policy();
    test_present_rebuild_limiter();
    test_vk_recovery_policy_and_cascade_independence();
    test_fault_spec_parser();
    test_vk_ion_coherency_selfcheck_contract();
    std::printf("[vk_recovery] ALL TESTS PASSED\n");
    return 0;
}
