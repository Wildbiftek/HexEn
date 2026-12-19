#pragma once
#include "effect_cadence.hpp"

namespace hexen {
// Public choices are Auto and Compatible. The last two values preserve
// reproducible r13 comparison arms without adding extra player switches.
enum class Output { Auto, Compatible, LabPadded, LabOpaque };
inline bool wants_gpu(Output p) { return p!=Output::Compatible; }
inline bool wants_opaque(Output p) { return p==Output::Auto || p==Output::LabOpaque; }
inline Output next_output(Output p) {
    return p==Output::Compatible ? Output::Auto : Output::Compatible;
}
inline bool exact_window(Output p,bool gpu,bool hdr_window,bool async_single,
                         bool queue_ok,bool excluded,bool failed) {
    return wants_opaque(p) && (gpu || p==Output::Auto) && hdr_window && async_single &&
           queue_ok && excluded && !failed;
}
inline const char* output_name(Output p) {
    switch(p) {
        case Output::Compatible: return "Compatible";
        case Output::LabPadded: return "Padded test";
        case Output::LabOpaque: return "Opaque test";
        default: return "Auto";
    }
}
inline const char* active_output(bool gpu,bool opaque) {
    if (gpu) return opaque ? "Hybrid / opaque DXGI" : "Hybrid / padded";
    return opaque ? "CPU / opaque DXGI" : "CPU / padded";
}
inline const char* update_label(Rate r) {
    switch(r) {
        case Rate::Half: return "1/2 test";
        case Rate::Quarter: return "1/4 test";
        case Rate::Adaptive: return "Adaptive";
        default: return "Quality";
    }
}
inline Rate next_rate(Rate r) {
    return r==Rate::Full ? Rate::Adaptive : Rate::Full;
}
} // namespace hexen
