#pragma once
#include "effect_cadence.hpp"
#include <string>

namespace hexen {
// Conservative UI policy. Driver floors are the project validation baseline,
// not a statement of hardware impossibility on older driver releases.
struct FeatureProfile {
    unsigned arch;
    bool adreno_ready, npu_ready, hdr_texture;
    // Single-pass V73 gets stronger lighting without paying for a second pass.
    int initial_boost_index() const { return arch==73 ? 2 : 1; }
    std::string initial_preset(const std::string& family) const {
        if(family=="preset-b") return arch==81 ? "2x_320_384" : "1x_384";
        if(family=="preset-a") return arch==81 ? "1x_384" : "1x_320";
        return {};
    }
    bool auto_output() const { return arch==81 && adreno_ready && hdr_texture; }
    bool sparse_motion() const { return arch==81 && npu_ready; }
    static bool sync_midpoints(int queue,bool mailbox,bool waitable) {
        return (queue==0 || queue==2) && !mailbox && waitable;
    }
    const char* name() const {
        return arch==73?"Snapdragon X / V73 preview":arch==81?"Snapdragon X2 / V81":"Unknown / compatible";
    }
    bool matches(const std::string& target) const {
        return target.empty() || !arch || (arch==73 && target=="v73") || (arch==81 && target=="v81");
    }
};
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
        case Rate::AdaptiveHalf: return "Half+";
        default: return "Quality";
    }
}
inline Rate next_rate(Rate r) {
    return r==Rate::Full ? Rate::Adaptive : r==Rate::Adaptive ? Rate::AdaptiveHalf : Rate::Full;
}
} // namespace hexen
