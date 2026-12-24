#include <cassert>
#include "overlap_recovery.hpp"

int main() {
    using namespace hexen::resilience;

    // 1. Cause classification: NPU errors must never blame DX12; only unsupported disables permanently.
    assert(classify_failure("graphExecute:g_384 QNN=14001") == FailureCause::NpuError);
    assert(classify_failure("Injected overlap fault [npu_error]") == FailureCause::NpuError);
    assert(classify_failure("Invalid input format") == FailureCause::CaptureOrDisplay);
    assert(classify_failure("DX12 presentation stalled", false, false, true, false) == FailureCause::SlotStall);
    assert(classify_failure("ResizeBuffers failed DXGI_ERROR_DEVICE_REMOVED") == FailureCause::DeviceRemoved);
    assert(classify_failure("Window WGC lost display") == FailureCause::CaptureOrDisplay);
    assert(classify_failure("Wrong proxy queue", false, true, false, false) == FailureCause::Dx12Unsupported);

    // 2. Single transient fault -> suspends with 30s backoff, waits for quiet moment, recovers to Overlap.
    OverlapRecoveryPolicy pol;
    assert(pol.can_use_dx12());
    assert(!pol.record_fault(FailureCause::NpuError, "QNN=14001", 1000.0, 1));
    assert(pol.can_use_dx12()); // NPU fault never disabled DX12

    assert(pol.record_fault(FailureCause::CaptureOrDisplay, "WGC display change", 1000.0, 1));
    assert(!pol.can_use_dx12());
    assert(pol.overlap_suspended && !pol.session_dx12_disabled);
    assert(pol.next_retry_after_ms == 31000.0);

    // Still locked out before 30s or without a quiet moment
    assert(!pol.try_begin_retry(20000.0, {true, false, false}));
    assert(!pol.try_begin_retry(32000.0, {false, false, false}));
    // Quiet moment after 30s triggers Retry #1
    assert(pol.try_begin_retry(32000.0, {false, true, false}));
    assert(pol.retries_used == 1);
    assert(pol.can_use_dx12());

    // 3. Repeating fault -> exponential backoff (60s -> 120s) and settles permanently on DX11 after 3 retries.
    assert(pol.record_fault(FailureCause::SlotStall, "DX12 presentation stalled", 40000.0, 1));
    assert(pol.next_retry_after_ms == 40000.0 + 60000.0); // 60s
    assert(!pol.try_begin_retry(99000.0, {false, false, true}));
    assert(pol.try_begin_retry(100000.0, {false, false, true}));
    assert(pol.retries_used == 2);

    assert(pol.record_fault(FailureCause::DeviceRemoved, "DXGI_ERROR_DEVICE_RESET", 110000.0, 2));
    assert(pol.next_retry_after_ms == 110000.0 + 120000.0); // 120s
    assert(pol.try_begin_retry(230000.0, {true, false, false}));
    assert(pol.retries_used == 3);

    // 4th fault exhausts 3-retry limit -> permanently disabled for session
    assert(pol.record_fault(FailureCause::SlotStall, "DX12 presentation stalled", 240000.0, 2));
    assert(pol.session_dx12_disabled);
    assert(!pol.can_use_dx12());
    assert(!pol.try_begin_retry(999999.0, {true, true, true}));

    // 4. Unlock/resume clears exhausted state and grants 1 retry; unsupported never recovers.
    assert(pol.on_unlock_or_resume(300000.0));
    assert(pol.can_use_dx12());
    assert(pol.retries_used == 2);

    // Exhaust again -> then verify Dx12Unsupported stays dead even across unlock/resume.
    assert(pol.record_fault(FailureCause::Dx12Unsupported, "Wrong proxy queue", 310000.0, 3));
    assert(pol.permanent_dx12_unsupported && pol.session_dx12_disabled);
    assert(!pol.on_unlock_or_resume(400000.0));
    assert(!pol.can_use_dx12());

    // 5. Growing outer display recovery delays prevent quick exit on 15*250ms loop.
    assert(pol.outer_recovery_delay_ms(1) == 250);
    assert(pol.outer_recovery_delay_ms(2) == 500);
    assert(pol.outer_recovery_delay_ms(3) == 1000);
    assert(pol.outer_recovery_delay_ms(4) == 2000);
    assert(pol.outer_recovery_delay_ms(5) == 4000);
    assert(pol.outer_recovery_delay_ms(6) == 5000);
    assert(pol.outer_recovery_delay_ms(15) == 5000);

    // 6. Fault-injection CLI parser handles <cause> and <cause>:<count>.
    FailureCause pc{};
    int pcnt = 0;
    assert(parse_fault_spec("slot_stall:4", pc, pcnt) && pc == FailureCause::SlotStall && pcnt == 4);
    assert(parse_fault_spec("npu", pc, pcnt) && pc == FailureCause::NpuError && pcnt == 1);
    assert(!parse_fault_spec("invalid_cause", pc, pcnt));
    // 7. Replenish 1 DX12 retry after each 10 healthy minutes (600000 ms).
    OverlapRecoveryPolicy rep_pol;
    assert(rep_pol.record_fault(FailureCause::SlotStall, "DX12 presentation stalled", 1000.0, 1));
    assert(rep_pol.try_begin_retry(32000.0, {true, false, false}));
    assert(rep_pol.record_fault(FailureCause::SlotStall, "DX12 presentation stalled", 40000.0, 1));
    assert(rep_pol.try_begin_retry(100000.0, {true, false, false}));
    assert(rep_pol.retries_used == 2);
    assert(!rep_pol.note_healthy_tick(100000.0));
    assert(!rep_pol.note_healthy_tick(699999.0));
    assert(rep_pol.note_healthy_tick(700000.0) && rep_pol.retries_used == 1 && rep_pol.retries_replenished == 1);
    assert(rep_pol.note_healthy_tick(1300000.0) && rep_pol.retries_used == 0 && rep_pol.retries_replenished == 2);
    assert(!rep_pol.note_healthy_tick(1900000.0) && rep_pol.retries_used == 0);
    return 0;
}
