#include "gpu_auto_hysteresis.hpp"

#include <cassert>
#include <cstdio>

using hexen::auto_hysteresis::GpuPresetHysteresis;

int main() {
    GpuPresetHysteresis h;

    // 1. CPU path switches immediately without GPU dwell delay.
    assert(h.allow_switch(1000.0, 2, 3, false, true, false));
    assert(h.allow_switch(1200.0, 3, 2, false, false, false));

    // 2. Manual commit arms the 8 s GPU dwell timer.
    h.reset();
    h.note_manual_commit(4, 10000.0);
    assert(!h.allow_switch(12000.0, 4, 3, true, false, false));  // 2 s < 8 s
    assert(!h.allow_switch(17999.0, 4, 3, true, false, false));  // 7.999 s < 8 s
    // Urgent thermal step-down allowed after 2.5 s.
    assert(h.allow_switch(12600.0, 4, 3, true, false, true));
    assert(h.committed_preset() == 3);

    // 3. Step-up on GPU requires 8 s dwell AND 2 consecutive confirmations.
    assert(!h.allow_switch(20000.0, 3, 4, true, true, false));  // 7.4 s < 8 s
    assert(!h.allow_switch(21000.0, 3, 4, true, true, false));  // 1st confirmation -> wait
    assert(h.allow_switch(21100.0, 3, 4, true, true, false));   // 2nd confirmation -> commit!
    assert(h.committed_preset() == 4);

    // 4. Changing proposal resets confirmation streak.
    assert(!h.allow_switch(30000.0, 4, 5, true, true, false));  // 1st for 5
    assert(!h.allow_switch(30100.0, 4, 6, true, true, false));  // switched to 6 -> count=1
    assert(h.allow_switch(30200.0, 4, 6, true, true, false));   // 2nd for 6 -> commit!
    assert(h.committed_preset() == 6);

    // 5. No-op proposals never fire and clear streak.
    assert(!h.allow_switch(40000.0, 6, 6, true, true, false));
    assert(!h.allow_switch(40100.0, 6, -1, true, false, false));

    std::printf("[gpu_auto_hysteresis] all tests passed\n");
    return 0;
}
