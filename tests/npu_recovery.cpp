#include <cassert>
#include "npu_recovery.hpp"

int main() {
    using namespace hexen::resilience;

    // 1. Single NPU fault -> rebuilds with 500 ms delay -> healthy correction clears consecutive count.
    NpuRecoveryPolicy pol;
    int wait_ms = -1;
    assert(pol.on_fault("graphExecute:g_384 QNN=14001", &wait_ms));
    assert(wait_ms == 500);
    assert(pol.consecutive_rebuilds == 1 && !pol.degraded_passthrough);
    pol.on_rebuild_succeeded();
    pol.note_healthy_correction();
    assert(pol.consecutive_rebuilds == 0);
    assert(pol.total_rebuilds == 1);

    // 2. Repeating failure with healthy corrections in between sustains 50+ recoveries cleanly.
    NpuInjectionSpec rep_spec{};
    rep_spec.trigger_call = 2;
    rep_spec.repeat_count = 50;
    rep_spec.period_calls = 2;
    uint64_t since_rebuild = 0;
    for (uint64_t g = 1; g <= 100; ++g) {
        ++since_rebuild;
        if (rep_spec.should_fail(g, since_rebuild)) {
            int d = 0;
            assert(pol.on_fault("npu_injected", &d));
            pol.on_rebuild_succeeded();
            rep_spec.note_rebuild();
            since_rebuild = 0;
        } else {
            pol.note_healthy_correction();
        }
    }
    assert(rep_spec.faults_fired == 50);
    assert(pol.total_rebuilds == 51);
    assert(!pol.degraded_passthrough);

    // 3. Permanent failure (no healthy corrections between faults) exhausts 3 rebuilds -> passthrough.
    NpuRecoveryPolicy perm_pol;
    NpuInjectionSpec perm_spec{};
    perm_spec.trigger_call = 3;
    perm_spec.permanent = true;

    int expected_delays[3] = {500, 1500, 3500};
    int seen_delays = 0;
    since_rebuild = 0;
    for (uint64_t g = 1; g <= 10; ++g) {
        ++since_rebuild;
        if (perm_spec.should_fail(g, since_rebuild)) {
            int d = -1;
            if (perm_pol.on_fault("npu_injected permanent", &d)) {
                assert(d == expected_delays[seen_delays++]);
                perm_pol.on_rebuild_succeeded();
                perm_spec.note_rebuild();
                since_rebuild = 0;
            } else {
                assert(perm_pol.degraded_passthrough);
            }
        } else {
            perm_pol.note_healthy_correction();
        }
    }
    assert(seen_delays == 3);
    assert(perm_pol.degraded_passthrough);
    assert(perm_pol.status_message() == "NPU unavailable — showing clean game picture");

    // 4. Reset on unlock/resume or family switch clears degraded state.
    perm_pol.reset_on_unlock_or_switch();
    assert(!perm_pol.degraded_passthrough && perm_pol.consecutive_rebuilds == 0);

    // 5. CLI spec parser checks.
    NpuInjectionSpec parsed{};
    assert(parse_npu_injection_spec("5", parsed) && parsed.trigger_call == 5 && !parsed.permanent && parsed.repeat_count == 0);
    assert(parse_npu_injection_spec("3:permanent", parsed) && parsed.trigger_call == 3 && parsed.permanent);
    assert(parse_npu_injection_spec("4:repeat:50", parsed) && parsed.trigger_call == 4 && parsed.repeat_count == 50 && parsed.period_calls == 4);
    assert(parse_npu_injection_spec("5:repeat:50:2", parsed) && parsed.trigger_call == 5 && parsed.repeat_count == 50 && parsed.period_calls == 2);
    assert(!parse_npu_injection_spec("", parsed));
    assert(!parse_npu_injection_spec("0:permanent", parsed));
    assert(!parse_npu_injection_spec("5:bogus", parsed));
    return 0;
}
