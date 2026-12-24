#include <cassert>
#include "npu_recovery.hpp"

int main() {
    using namespace hexen::resilience;

    // 1. Single NPU fault -> rebuilds with 500 ms delay -> healthy correction clears consecutive count.
    NpuRecoveryPolicy pol;
    int wait_ms = -1;
    assert(pol.on_fault("graphExecute:g_384 QNN=14001", 1000.0, &wait_ms));
    assert(wait_ms == 500);
    assert(pol.consecutive_rebuilds == 1 && !pol.degraded_passthrough);
    pol.on_rebuild_succeeded();
    pol.note_healthy_correction();
    assert(pol.consecutive_rebuilds == 0);
    assert(pol.total_rebuilds == 1);
    assert(pol.rebuilds_in_window(1000.0) == 1);

    // 1b. Rolling 3-rebuilds-in-10-minutes cap holds even with healthy corrections in between.
    {
        NpuRecoveryPolicy win_pol;
        int d = -1;
        assert(win_pol.on_fault("fault1", 10000.0, &d) && d == 500);
        win_pol.on_rebuild_succeeded();
        win_pol.note_healthy_correction();
        assert(win_pol.consecutive_rebuilds == 0);

        assert(win_pol.on_fault("fault2", 20000.0, &d) && d == 500);
        win_pol.on_rebuild_succeeded();
        win_pol.note_healthy_correction();

        assert(win_pol.on_fault("fault3", 30000.0, &d) && d == 500);
        win_pol.on_rebuild_succeeded();
        win_pol.note_healthy_correction();

        // 4th fault inside 10 minutes -> degraded passthrough despite healthy corrections!
        assert(!win_pol.on_fault("fault4", 40000.0, &d) && d == 0);
        assert(win_pol.degraded_passthrough);

        // Once unlocked / switched / toggled, budget clears and rebuilds work again; or after >10 min expires.
        win_pol.reset_on_unlock_or_switch();
        assert(!win_pol.degraded_passthrough && win_pol.rebuilds_in_window(41000.0) == 0);
        assert(win_pol.on_fault("fault_after_reset1", 100000.0, &d));
        assert(win_pol.on_fault("fault_after_reset2", 110000.0, &d));
        assert(win_pol.on_fault("fault_after_reset3", 120000.0, &d));
        assert(!win_pol.on_fault("fault_still_in_window", 700000.0, &d));
        win_pol.degraded_passthrough = false;
        win_pol.consecutive_rebuilds = 0;
        // At 700001 ms, entry at 100000 ms is >600000 ms old and expires -> slot frees!
        assert(win_pol.on_fault("fault_after_expiry", 700001.0, &d));
    }

    // 2. Repeating failure with healthy corrections in between sustains 50+ recoveries in the leak test
    // when the window cap is explicitly lifted for stress testing.
    NpuRecoveryPolicy leak_pol;
    leak_pol.max_rebuilds_per_window = 0;
    NpuInjectionSpec rep_spec{};
    rep_spec.trigger_call = 2;
    rep_spec.repeat_count = 50;
    rep_spec.period_calls = 2;
    uint64_t since_rebuild = 0;
    for (uint64_t g = 1; g <= 100; ++g) {
        ++since_rebuild;
        if (rep_spec.should_fail(g, since_rebuild)) {
            int d = 0;
            assert(leak_pol.on_fault("npu_injected", double(g) * 100.0, &d));
            leak_pol.on_rebuild_succeeded();
            rep_spec.note_rebuild();
            since_rebuild = 0;
        } else {
            leak_pol.note_healthy_correction();
        }
    }
    assert(rep_spec.faults_fired == 50);
    assert(leak_pol.total_rebuilds == 50);
    assert(!leak_pol.degraded_passthrough);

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
            if (perm_pol.on_fault("npu_injected permanent", double(g) * 1000.0, &d)) {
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

    // 5. CLI spec parser checks, including reload fault injection.
    NpuInjectionSpec parsed{};
    assert(parse_npu_injection_spec("5", parsed) && parsed.trigger_call == 5 && !parsed.permanent && parsed.repeat_count == 0 && parsed.reload_fail_remaining == 0);
    assert(parse_npu_injection_spec("3:permanent", parsed) && parsed.trigger_call == 3 && parsed.permanent);
    assert(parse_npu_injection_spec("4:repeat:50", parsed) && parsed.trigger_call == 4 && parsed.repeat_count == 50 && parsed.period_calls == 4);
    assert(parse_npu_injection_spec("5:repeat:50:2", parsed) && parsed.trigger_call == 5 && parsed.repeat_count == 50 && parsed.period_calls == 2);
    assert(parse_npu_injection_spec("reload:2", parsed) && parsed.enabled() && parsed.trigger_call == 0 && parsed.reload_fail_remaining == 2);
    assert(parse_npu_injection_spec("5:reload:3", parsed) && parsed.trigger_call == 5 && parsed.reload_fail_remaining == 3);
    assert(parsed.should_fail_reload() && parsed.reload_fail_remaining == 2 && parsed.reload_faults_fired == 1);
    assert(parsed.should_fail_reload() && parsed.should_fail_reload() && !parsed.should_fail_reload());
    assert(!parse_npu_injection_spec("", parsed));
    assert(!parse_npu_injection_spec("0:permanent", parsed));
    assert(!parse_npu_injection_spec("5:bogus", parsed));
    return 0;
}
