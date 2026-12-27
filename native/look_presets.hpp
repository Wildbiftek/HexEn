#pragma once

// Wilsjo2-inspired neural conditioning look presets & safe bounds for HexEn.
//
// Lane 11 (Local Tone) and Lane 12 (Local Structure) are verified at 0.000% U16
// input/output saturation on Hexagon V81 across [0.50, 1.35]. Lane 10 (Style)
// remains CLI-only (--nr-style) because aggressive positive values can underflow
// Preset A's quantized head.

#include "overlay_post_view.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <string>

namespace hexen::look {

static constexpr int kMinTonePct = 50;
static constexpr int kMaxTonePct = 135;
static constexpr int kMinStructurePct = 50;
static constexpr int kMaxStructurePct = 135;

inline constexpr int clamp_tone_pct(int pct) {
    return std::clamp(pct, kMinTonePct, kMaxTonePct);
}

inline constexpr int clamp_structure_pct(int pct) {
    return std::clamp(pct, kMinStructurePct, kMaxStructurePct);
}

inline int float_to_pct(float v, int lo, int hi) {
    return std::clamp(int(std::lround(double(v) * 100.0)), lo, hi);
}

inline float pct_to_float(int pct, int lo, int hi) {
    return float(std::clamp(pct, lo, hi)) * 0.01f;
}

struct Preset {
    const char* id;
    const char* name;
    const char* subtitle;
    int tone_pct;
    int structure_pct;
    int boost_idx; // Index into kBoostCycle = {1.00f, 1.35f, 1.75f, 0.75f}
    overlay_extras::ImageTuning image;
};

inline constexpr std::array<Preset, 3> kPresets = {{
    {
        "standard",
        "Standard",
        "Tone 100%  ·  Structure 100%  ·  Boost 1.35×",
        100,
        100,
        1,
        overlay_extras::ImageTuning{100, 100, 100, 0},
    },
    {
        "natural",
        "Natural",
        "Tone 90%  ·  Structure 80%  ·  Boost 1.00×",
        90,
        80,
        0,
        overlay_extras::ImageTuning{100, 95, 95, 10},
    },
    {
        "cinematic",
        "Cinematic",
        "Tone 80%  ·  Structure 50%  ·  Boost 1.35×",
        80,
        50,
        1,
        overlay_extras::ImageTuning{108, 100, 100, 25},
    },
}};

inline int match_preset(int tone_pct, int structure_pct, int boost_idx, overlay_extras::ImageTuning image) {
    for (int i = 0; i < int(kPresets.size()); ++i) {
        const auto& p = kPresets[size_t(i)];
        if (p.tone_pct == tone_pct && p.structure_pct == structure_pct &&
            p.boost_idx == boost_idx && p.image == image) {
            return i;
        }
    }
    return -1;
}

inline constexpr int next_preset_index(int current_idx) {
    if (current_idx < 0 || current_idx + 1 >= int(kPresets.size())) return 0;
    return current_idx + 1;
}

inline const char* preset_name(int idx) {
    if (idx >= 0 && idx < int(kPresets.size())) return kPresets[size_t(idx)].name;
    return "Custom";
}

inline std::string preset_subtitle(int idx, int tone_pct, int structure_pct) {
    if (idx >= 0 && idx < int(kPresets.size())) return kPresets[size_t(idx)].subtitle;
    return "Tone " + std::to_string(clamp_tone_pct(tone_pct)) + "%  ·  Structure " +
           std::to_string(clamp_structure_pct(structure_pct)) + "%  ·  Click to cycle";
}

} // namespace hexen::look
