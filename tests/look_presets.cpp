#include "look_presets.hpp"

#include <cassert>
#include <cmath>
#include <cstdio>
#include <string>

int main() {
    using namespace hexen::look;

    // 1. Safe clamping bounds match V81 verified [50%, 135%] range.
    assert(clamp_tone_pct(10) == 50);
    assert(clamp_tone_pct(100) == 100);
    assert(clamp_tone_pct(200) == 135);
    assert(clamp_structure_pct(0) == 50);
    assert(clamp_structure_pct(80) == 80);
    assert(clamp_structure_pct(999) == 135);
    assert(std::fabs(pct_to_float(80, kMinTonePct, kMaxTonePct) - 0.80f) < 1e-6f);
    assert(float_to_pct(0.80f, kMinTonePct, kMaxTonePct) == 80);

    // 2. Every built-in preset round-trips via match_preset() and satisfies bounds.
    for (int i = 0; i < int(kPresets.size()); ++i) {
        const auto& p = kPresets[size_t(i)];
        assert(p.tone_pct == clamp_tone_pct(p.tone_pct));
        assert(p.structure_pct == clamp_structure_pct(p.structure_pct));
        assert(p.boost_idx >= 0 && p.boost_idx <= 3);
        assert(match_preset(p.tone_pct, p.structure_pct, p.boost_idx, p.image) == i);
        assert(std::string(preset_name(i)) == p.name);
        assert(preset_subtitle(i, p.tone_pct, p.structure_pct) == p.subtitle);
    }

    // 3. Verify wilsjo2 Cinematic and Natural values explicitly.
    assert(std::string(kPresets[0].name) == "Standard");
    assert(kPresets[0].tone_pct == 100 && kPresets[0].structure_pct == 100 && !kPresets[0].image.active());
    assert(std::string(kPresets[1].name) == "Natural");
    assert(kPresets[1].tone_pct == 90 && kPresets[1].structure_pct == 80 && kPresets[1].boost_idx == 0);
    assert(std::string(kPresets[2].name) == "Cinematic");
    assert(kPresets[2].tone_pct == 80 && kPresets[2].structure_pct == 50 && kPresets[2].boost_idx == 1);

    // 4. Custom detection and cycling.
    assert(match_preset(95, 100, 1, overlay_extras::ImageTuning{}) == -1);
    assert(std::string(preset_name(-1)) == "Custom");
    assert(preset_subtitle(-1, 95, 70).find("Tone 95%") != std::string::npos);
    assert(preset_subtitle(-1, 95, 70).find("Structure 70%") != std::string::npos);
    assert(next_preset_index(-1) == 0);
    assert(next_preset_index(0) == 1);
    assert(next_preset_index(1) == 2);
    assert(next_preset_index(2) == 0);

    std::puts("[look_presets] all tests passed");
    return 0;
}
