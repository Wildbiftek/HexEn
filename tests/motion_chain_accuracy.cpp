// Synthetic Ground-Truth Motion Tracking Accuracy Benchmark (Step 1a / Step 3).
//
// Zero Windows or D3D types. Evaluates both:
//   1. Shipped DisplayAlignment::align matcher choice (global / legacy local / multilayer)
//   2. Multilayer flow always on
// across 640x360 and 384x224 grids, correction ages 4 and 7 frames, 18 motion scenarios
// plus 4 switch-on / false-trigger control scenes, over 5 dev seeds and 3 held-out seeds.
//
// "Lost" frame = >20% of visible (non-newly-revealed) object pixels have
//   |out_r - gt_r| + |out_g - gt_g| + |out_b - gt_b| > 0.09.

#ifndef HEXEN_MOTION_SCENES_ONLY
#include "universal_teacher_engine.hpp"
#include "effect_cadence.hpp"
#include "flow_steps.hpp"
#include "motion_match_eval.hpp"
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

#ifndef HEXEN_MOTION_SCENES_ONLY
using Engine = universal_teacher::UniversalTeacherEngine;
using LocalMotion = universal_teacher::LocalMotion;
using ProxyView = universal_teacher::ProxyView;
#endif

constexpr float kPi = 3.14159265358979323846f;
constexpr float kLostErrThresh = 0.09f;   // sum of RGB abs errors
constexpr float kLostFracThresh = 0.20f;  // >20% of visible object pixels

enum class Scenario : int {
    Steady = 0,
    Accel,
    Reverse,
    StopGo,
    Fast26,
    Grain,
    LowContrast,
    Brightness22,
    DroppedFrame,
    CamPan,
    CamZoom,
    CamRoll,
    GrowBend,
    SmallObj,
    TwoObjs,
    Pillar,
    StripesBg,
    StripesBoth,
    // Switch-on / false-trigger control scenes:
    SwitchOn3Pct,
    CtrlStillGrain,
    CtrlBlinkIcon,
    CtrlSlowLight,
    Count
};

const char* scenario_name(Scenario sc) {
    switch (sc) {
        case Scenario::Steady:         return "steady";
        case Scenario::Accel:          return "accel";
        case Scenario::Reverse:        return "reverse";
        case Scenario::StopGo:         return "stop_go";
        case Scenario::Fast26:         return "fast_26";
        case Scenario::Grain:          return "grain";
        case Scenario::LowContrast:    return "low_contrast";
        case Scenario::Brightness22:   return "brightness_22";
        case Scenario::DroppedFrame:   return "dropped_frame";
        case Scenario::CamPan:         return "cam_pan";
        case Scenario::CamZoom:        return "cam_zoom";
        case Scenario::CamRoll:        return "cam_roll";
        case Scenario::GrowBend:       return "grow_bend";
        case Scenario::SmallObj:       return "small_obj";
        case Scenario::TwoObjs:        return "two_objs";
        case Scenario::Pillar:         return "pillar";
        case Scenario::StripesBg:      return "stripes_bg";
        case Scenario::StripesBoth:    return "stripes_both";
        case Scenario::SwitchOn3Pct:   return "switchon_3pct";
        case Scenario::CtrlStillGrain: return "ctrl_still_grain";
        case Scenario::CtrlBlinkIcon:  return "ctrl_blink_icon";
        case Scenario::CtrlSlowLight:  return "ctrl_slow_light";
        default:                       return "unknown";
    }
}

bool is_control_scenario(Scenario sc) {
    return sc == Scenario::CtrlStillGrain || sc == Scenario::CtrlBlinkIcon || sc == Scenario::CtrlSlowLight;
}

bool is_core_motion_scenario(Scenario sc) {
    return int(sc) < int(Scenario::SwitchOn3Pct) &&
           sc != Scenario::Pillar && sc != Scenario::StripesBoth;
}

// Fast deterministic value-noise texture with multi-scale spatial detail (no flat blocks).
inline uint32_t hash_u32(uint32_t x) {
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return x;
}

inline float lattice_val(int ix, int iy, uint32_t seed) {
    uint32_t h = hash_u32(uint32_t(ix) * 374761393u ^ uint32_t(iy) * 668265263u ^ (seed * 1442695041u));
    return float(h & 0xFFFFu) * (1.0f / 65535.0f);
}

inline float smooth_noise(float x, float y, uint32_t seed) {
    const int x0 = int(std::floor(x)), y0 = int(std::floor(y));
    const float fx = x - float(x0), fy = y - float(y0);
    const float ux = fx * fx * (3.0f - 2.0f * fx);
    const float uy = fy * fy * (3.0f - 2.0f * fy);
    const float v00 = lattice_val(x0, y0, seed);
    const float v10 = lattice_val(x0 + 1, y0, seed);
    const float v01 = lattice_val(x0, y0 + 1, seed);
    const float v11 = lattice_val(x0 + 1, y0 + 1, seed);
    return (v00 * (1.0f - ux) + v10 * ux) * (1.0f - uy) +
           (v01 * (1.0f - ux) + v11 * ux) * uy;
}

inline void sample_bg_tex(float wx, float wy, uint32_t seed, bool striped, float contrast, float out[3]) {
    float r, g, b;
    if (striped) {
        const float ph = wx * 0.62f + wy * 0.14f + 0.35f * std::sin(wy * 0.08f + float(seed));
        const float s1 = 0.5f + 0.5f * std::sin(ph);
        const float s2 = smooth_noise(wx * 0.07f, wy * 0.07f, seed + 17u);
        r = 0.22f + 0.36f * s1 + 0.14f * s2;
        g = 0.20f + 0.34f * s1 + 0.14f * s2;
        b = 0.24f + 0.32f * s1 + 0.10f * s2;
    } else {
        const float n1 = smooth_noise(wx * 0.055f, wy * 0.055f, seed + 1u);
        const float n2 = smooth_noise(wx * 0.18f, wy * 0.18f, seed + 29u);
        const float n3 = smooth_noise(wx * 0.48f, wy * 0.48f, seed + 71u);
        const float checker = 0.5f + 0.5f * std::sin(wx * 0.21f + float(seed) * 0.3f) *
                                            std::cos(wy * 0.19f - float(seed) * 0.2f);
        const float base = 0.16f + 0.32f * n1 + 0.20f * n2 + 0.12f * n3 + 0.12f * checker;
        const float tint = smooth_noise(wx * 0.03f, wy * 0.03f, seed + 113u);
        r = base * (0.85f + 0.30f * tint);
        g = base * (0.90f + 0.16f * (1.0f - tint));
        b = base * (0.76f + 0.28f * (1.0f - tint));
    }
    const float mid = 0.42f;
    out[0] = std::clamp(mid + (r - mid) * contrast, 0.04f, 0.94f);
    out[1] = std::clamp(mid + (g - mid) * contrast, 0.04f, 0.94f);
    out[2] = std::clamp(mid + (b - mid) * contrast, 0.04f, 0.94f);
}

inline void sample_obj_tex(float u, float v, uint32_t seed, int obj_id, bool striped, float contrast, float out[3]) {
    float r, g, b;
    if (striped) {
        const float ph = u * 0.65f + v * 0.12f + float(obj_id) * 1.3f;
        const float s1 = 0.5f + 0.5f * std::sin(ph);
        const float n = smooth_noise(u * 0.14f, v * 0.14f, seed + 201u + uint32_t(obj_id) * 31u);
        r = 0.16f + 0.22f * s1 + 0.14f * n;
        g = 0.36f + 0.38f * s1 + 0.12f * n;
        b = 0.20f + 0.26f * (1.0f - s1) + 0.12f * n;
    } else {
        const float n1 = smooth_noise(u * 0.09f, v * 0.09f, seed + 307u + uint32_t(obj_id) * 41u);
        const float n2 = smooth_noise(u * 0.28f, v * 0.28f, seed + 409u + uint32_t(obj_id) * 53u);
        const float ring = 0.5f + 0.5f * std::sin((u * 0.31f + v * 0.27f) + float(seed) * 0.17f);
        if (obj_id == 0) {
            // Distinct textured emerald/gold object (like KCD 2 green sleeves)
            r = 0.14f + 0.24f * n1 + 0.16f * n2 + 0.10f * ring;
            g = 0.38f + 0.30f * n1 + 0.16f * n2 + 0.10f * ring;
            b = 0.18f + 0.20f * (1.0f - n1) + 0.14f * n2;
        } else {
            // Second distinct textured cobalt/crimson object
            r = 0.42f + 0.28f * n1 + 0.14f * n2 + 0.10f * ring;
            g = 0.16f + 0.18f * n2 + 0.10f * (1.0f - ring);
            b = 0.36f + 0.32f * (1.0f - n1) + 0.14f * n2;
        }
    }
    const float mid = 0.44f;
    out[0] = std::clamp(mid + (r - mid) * contrast, 0.04f, 0.95f);
    out[1] = std::clamp(mid + (g - mid) * contrast, 0.04f, 0.95f);
    out[2] = std::clamp(mid + (b - mid) * contrast, 0.04f, 0.95f);
}

struct ObjPose {
    bool active = false;
    float cx = 0.f, cy = 0.f;
    float hw = 0.f, hh = 0.f;  // half-width, half-height
    float scale = 1.f;
    float bend_amp = 0.f;
    float bend_phase = 0.f;
    float edit[3]{-0.08f, +0.14f, -0.07f};
};

struct CamPose {
    float pan_x = 0.f, pan_y = 0.f;
    float zoom = 1.f;
    float roll = 0.f;
    float bright_mul = 1.f;
};

struct FrameState {
    CamPose cam;
    ObjPose obj[2];
    bool has_pillar = false;
    float pillar_x0 = 0.f, pillar_x1 = 0.f;
    bool blink_on = false;
    float grain_amp = 0.f;
    float contrast = 1.f;
    bool stripes_bg = false;
    bool stripes_obj = false;
};

// Map screen (x, y) -> background world (wx, wy)
inline void screen_to_world(float x, float y, int w, int h, const CamPose& c, float& wx, float& wy) {
    const float mx = 0.5f * float(w), my = 0.5f * float(h);
    const float dx = (x - mx) / c.zoom;
    const float dy = (y - my) / c.zoom;
    const float cr = std::cos(-c.roll), sr = std::sin(-c.roll);
    wx = (dx * cr - dy * sr) + mx + c.pan_x;
    wy = (dx * sr + dy * cr) + my + c.pan_y;
}

// Inverse: world (wx, wy) -> screen (x, y)
inline void world_to_screen(float wx, float wy, int w, int h, const CamPose& c, float& sx, float& sy) {
    const float mx = 0.5f * float(w), my = 0.5f * float(h);
    const float rx = wx - mx - c.pan_x;
    const float ry = wy - my - c.pan_y;
    const float cr = std::cos(c.roll), sr = std::sin(c.roll);
    sx = (rx * cr - ry * sr) * c.zoom + mx;
    sy = (rx * sr + ry * cr) * c.zoom + my;
}

// Check if screen (x, y) hits object `o`; if so return local (u, v) in [-hw, hw] x [-hh, hh]
inline bool hit_object(float x, float y, const ObjPose& o, float& u, float& v) {
    if (!o.active) return false;
    const float dy = (y - o.cy) / o.scale;
    if (std::fabs(dy) > o.hh) return false;
    const float bend = o.bend_amp * std::sin(dy * 0.085f + o.bend_phase);
    const float dx = (x - o.cx - bend) / o.scale;
    if (std::fabs(dx) > o.hw) return false;
    // Slight rounded corners so silhouette isn't purely axis-aligned box
    const float nx = dx / o.hw, ny = dy / o.hh;
    if (nx * nx + ny * ny > 1.38f) return false;
    u = dx;
    v = dy;
    return true;
}

inline void obj_local_to_screen(float u, float v, const ObjPose& o, float& sx, float& sy) {
    const float bend = o.bend_amp * std::sin(v * 0.085f + o.bend_phase);
    sx = o.cx + u * o.scale + bend;
    sy = o.cy + v * o.scale;
}

struct RenderedFrame {
    std::vector<float> proxy;
    std::vector<float> edit;
    std::vector<int8_t> layer;  // 0=bg, 1=obj0, 2=obj1, 3=pillar, 4=blink_hud
    std::vector<float> loc_u;
    std::vector<float> loc_v;
    FrameState state;
    double time_ms = 0.0;
};

FrameState make_frame_state(Scenario sc, int t, int w, int h, uint32_t seed) {
    FrameState st{};
    const float sx = float(w) / 640.0f;
    const float sy = float(h) / 360.0f;
    // Seed-dependent slight start jitter so each seed explores distinct textures & positions
    const float jx = (lattice_val(int(seed), 1, 91u) - 0.5f) * 28.0f * sx;
    const float jy = (lattice_val(int(seed), 2, 91u) - 0.5f) * 24.0f * sy;
    const float dir = (seed % 2u == 0u) ? 1.0f : -1.0f;

    // Effective time index (handles dropped frame by skipping a tick)
    float tf = float(t);
    if (sc == Scenario::DroppedFrame) {
        // Every 3rd step after t=4 advances by 2 frames instead of 1
        int extra = 0;
        for (int k = 1; k <= t; ++k) {
            if (k >= 5 && (k % 3 == 0)) ++extra;
        }
        tf = float(t + extra);
    }

    st.obj[0].active = !is_control_scenario(sc);
    st.obj[0].hw = 42.0f * sx;
    st.obj[0].hh = 56.0f * sy;
    st.obj[0].cx = float(w) * (dir > 0 ? 0.24f : 0.76f) + jx;
    st.obj[0].cy = float(h) * 0.50f + jy;
    st.obj[0].edit[0] = -0.09f; st.obj[0].edit[1] = +0.15f; st.obj[0].edit[2] = -0.07f;

    switch (sc) {
        case Scenario::Steady:
            st.obj[0].cx += dir * 10.0f * sx * tf;
            st.obj[0].cy += 1.6f * sy * tf;
            break;
        case Scenario::Accel: {
            // Velocity increases from 3c/f up to ~20c/f
            const float dist = 3.0f * tf + 0.55f * tf * tf;
            st.obj[0].cx = float(w) * (dir > 0 ? 0.14f : 0.86f) + jx + dir * dist * sx;
            st.obj[0].cy += 1.0f * sy * tf;
            break;
        }
        case Scenario::Reverse: {
            const float turn = 10.0f;
            const float pos = (tf <= turn) ? (12.0f * tf) : (12.0f * turn - 12.0f * (tf - turn));
            st.obj[0].cx = float(w) * (dir > 0 ? 0.22f : 0.78f) + jx + dir * pos * sx;
            break;
        }
        case Scenario::StopGo: {
            float pos = 0.0f;
            for (int k = 1; k <= t; ++k) {
                const bool stopped = (k >= 8 && k <= 10) || (k >= 15 && k <= 16);
                if (!stopped) pos += 14.0f;
            }
            st.obj[0].cx = float(w) * (dir > 0 ? 0.18f : 0.82f) + jx + dir * pos * sx;
            break;
        }
        case Scenario::Fast26: {
            // Exact 26 cells/frame horizontal motion (oscillating smoothly near edges so object stays visible)
            const float step = 26.0f;
            st.obj[0].hw = std::max(18.0f, 36.0f * sx);
            st.obj[0].hh = std::max(26.0f, 52.0f * sy);
            const float min_x = st.obj[0].hw + 14.0f;
            const float max_x = float(w) - st.obj[0].hw - 14.0f;
            const float span = std::max(40.0f, max_x - min_x);
            float pos = float(t) * step + (lattice_val(int(seed), 5, 91u) * 20.0f);
            // Triangle wave across [min_x, max_x] at exact speed 26 cells/frame
            const float period = 2.0f * span;
            float ph = std::fmod(pos, period);
            if (ph > span) ph = period - ph;
            st.obj[0].cx = (dir > 0) ? (min_x + ph) : (max_x - ph);
            break;
        }
        case Scenario::Grain:
            st.grain_amp = 0.036f;
            st.obj[0].cx += dir * 10.0f * sx * tf;
            break;
        case Scenario::LowContrast:
            st.contrast = 0.26f;
            st.obj[0].cx += dir * 10.0f * sx * tf;
            break;
        case Scenario::Brightness22: {
            // Alternating +22% / -22% global exposure steps every 3 frames
            const int blk = (t / 3) % 3;
            st.cam.bright_mul = (blk == 0) ? 1.00f : (blk == 1 ? 1.22f : 0.78f);
            st.obj[0].cx += dir * 10.0f * sx * tf;
            break;
        }
        case Scenario::DroppedFrame:
            st.obj[0].cx = float(w) * (dir > 0 ? 0.16f : 0.84f) + jx + dir * 9.5f * sx * tf;
            break;
        case Scenario::CamPan:
            st.cam.pan_x = dir * 9.5f * sx * tf;
            st.cam.pan_y = 1.8f * sy * tf;
            // Object moves counter to camera pan in screen space
            st.obj[0].cx = float(w) * (dir > 0 ? 0.74f : 0.26f) + jx - dir * 8.5f * sx * tf;
            break;
        case Scenario::CamZoom:
            st.cam.zoom = 1.0f + 0.015f * tf;
            st.obj[0].cx += dir * 9.0f * sx * tf;
            break;
        case Scenario::CamRoll:
            st.cam.roll = dir * (1.15f * kPi / 180.0f) * tf;
            st.obj[0].cx += dir * 9.0f * sx * tf;
            break;
        case Scenario::GrowBend:
            st.obj[0].scale = 0.82f + 0.025f * tf;
            st.obj[0].bend_amp = 4.5f * sx * std::sin(0.35f * tf);
            st.obj[0].bend_phase = 0.28f * tf;
            st.obj[0].cx += dir * 9.0f * sx * tf;
            break;
        case Scenario::SmallObj:
            // Exact 36x100 cells at 640x360 (scaled proportionally at 384x224)
            st.obj[0].hw = 18.0f * sx;
            st.obj[0].hh = 50.0f * sy;
            st.obj[0].cx = float(w) * (dir > 0 ? 0.20f : 0.80f) + jx + dir * 12.0f * sx * tf;
            break;
        case Scenario::TwoObjs:
            st.obj[0].hw = 34.0f * sx; st.obj[0].hh = 48.0f * sy;
            st.obj[0].cx = float(w) * 0.18f + jx + 11.0f * sx * tf;
            st.obj[0].cy = float(h) * 0.42f + jy * 0.5f;
            st.obj[1].active = true;
            st.obj[1].hw = 34.0f * sx; st.obj[1].hh = 48.0f * sy;
            st.obj[1].cx = float(w) * 0.82f - jx - 10.5f * sx * tf;
            st.obj[1].cy = float(h) * 0.58f - jy * 0.5f;
            st.obj[1].edit[0] = +0.13f; st.obj[1].edit[1] = -0.09f; st.obj[1].edit[2] = +0.11f;
            break;
        case Scenario::Pillar:
            st.has_pillar = true;
            st.pillar_x0 = float(w) * 0.45f;
            st.pillar_x1 = float(w) * 0.55f;
            st.obj[0].cx = float(w) * (dir > 0 ? 0.18f : 0.82f) + jx + dir * 11.0f * sx * tf;
            break;
        case Scenario::StripesBg:
            st.stripes_bg = true;
            st.obj[0].cx += dir * 11.0f * sx * tf;
            break;
        case Scenario::StripesBoth:
            st.stripes_bg = true;
            st.stripes_obj = true;
            st.obj[0].cx += dir * 11.0f * sx * tf;
            break;
        case Scenario::SwitchOn3Pct:
            // Object occupying ~3.3% of frame area moving 14 cells/frame on still camera
            // At 640x360 (230,400 cells): 3.3% ~= 7,600 cells -> 76x100 (hw=38, hh=50)
            st.obj[0].hw = 38.0f * sx;
            st.obj[0].hh = 50.0f * sy;
            st.obj[0].cx = float(w) * (dir > 0 ? 0.20f : 0.80f) + jx + dir * 14.0f * sx * tf;
            break;
        case Scenario::CtrlStillGrain:
            st.grain_amp = 0.032f;
            break;
        case Scenario::CtrlBlinkIcon:
            st.blink_on = ((t / 2) % 2) == 1;
            break;
        case Scenario::CtrlSlowLight:
            st.cam.bright_mul = 0.88f + 0.014f * tf;
            break;
        default:
            break;
    }
    return st;
}

RenderedFrame render_frame(Scenario sc, int t, int w, int h, uint32_t seed) {
    RenderedFrame rf;
    rf.state = make_frame_state(sc, t, w, h, seed);
    rf.time_ms = double(t) * (1000.0 / 60.0);
    const size_t n = size_t(w) * size_t(h);
    rf.proxy.resize(n * 3u);
    rf.edit.resize(n * 3u);
    rf.layer.assign(n, 0);
    rf.loc_u.assign(n, 0.f);
    rf.loc_v.assign(n, 0.f);

    const auto& st = rf.state;
    const uint32_t gseed = seed * 977u + uint32_t(t) * 7919u;
    const int icon_w = std::max(10, int(std::lround(20.0f * float(w) / 640.0f)));

    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const size_t idx = size_t(y) * size_t(w) + size_t(x);
            float rgb[3]{}, ed[3]{};
            int8_t lay = 0;
            float lu = 0.f, lv = 0.f;

            // Background world coordinates
            float wx = 0.f, wy = 0.f;
            screen_to_world(float(x), float(y), w, h, st.cam, wx, wy);
            sample_bg_tex(wx, wy, seed, st.stripes_bg, st.contrast, rgb);
            const float bg_mod = 0.015f * std::sin(wx * 0.03f) * std::cos(wy * 0.03f);
            ed[0] = +0.06f + bg_mod;
            ed[1] = +0.03f + bg_mod;
            ed[2] = -0.04f - bg_mod;
            lu = wx; lv = wy;

            // Moving objects (obj1 drawn on top of obj0 if overlapping)
            for (int oi = 0; oi < 2; ++oi) {
                float u = 0.f, v = 0.f;
                if (hit_object(float(x), float(y), st.obj[oi], u, v)) {
                    sample_obj_tex(u, v, seed, oi, st.stripes_obj, st.contrast, rgb);
                    const float omod = 0.015f * std::sin(u * 0.08f) * std::cos(v * 0.08f);
                    ed[0] = st.obj[oi].edit[0] + omod;
                    ed[1] = st.obj[oi].edit[1] + omod;
                    ed[2] = st.obj[oi].edit[2] - omod;
                    lay = int8_t(oi + 1);
                    lu = u; lv = v;
                }
            }

            // Static foreground occluding pillar
            if (st.has_pillar && float(x) >= st.pillar_x0 && float(x) <= st.pillar_x1) {
                sample_bg_tex(float(x) * 1.4f + 123.0f, float(y) * 1.4f + 47.0f, seed + 555u, false, st.contrast, rgb);
                ed[0] = +0.04f; ed[1] = -0.02f; ed[2] = +0.05f;
                lay = 3;
                lu = float(x); lv = float(y);
            }

            // Blinking HUD icon (top-right corner) for CtrlBlinkIcon
            if (sc == Scenario::CtrlBlinkIcon && x >= w - icon_w - 16 && x < w - 16 && y >= 16 && y < 16 + icon_w) {
                if (st.blink_on) {
                    rgb[0] = 0.90f; rgb[1] = 0.84f; rgb[2] = 0.22f;
                } else {
                    rgb[0] = 0.14f; rgb[1] = 0.16f; rgb[2] = 0.20f;
                }
                ed[0] = 0.0f; ed[1] = 0.0f; ed[2] = 0.0f;
                lay = 4;
            }

            // Brightness modulation & per-frame grain
            float gn = 0.f;
            if (st.grain_amp > 0.f) {
                const uint32_t gh = hash_u32(uint32_t(idx) ^ gseed);
                gn = (float(gh & 0xFFFFu) * (2.0f / 65535.0f) - 1.0f) * st.grain_amp;
            }
            for (int c = 0; c < 3; ++c) {
                rf.proxy[idx * 3u + c] = std::clamp(rgb[c] * st.cam.bright_mul + gn, 0.01f, 0.99f);
                rf.edit[idx * 3u + c] = ed[c];
            }
            rf.layer[idx] = lay;
            rf.loc_u[idx] = lu;
            rf.loc_v[idx] = lv;
        }
    }
    return rf;
}

inline void sample_bilinear_rgb3(const float* img, int w, int h, float fx, float fy, float out[3]) {
    const float cx = std::clamp(fx, 0.0f, float(w - 1));
    const float cy = std::clamp(fy, 0.0f, float(h - 1));
    const int x0 = int(std::floor(cx)), y0 = int(std::floor(cy));
    const int x1 = std::min(w - 1, x0 + 1), y1 = std::min(h - 1, y0 + 1);
    const float ax = cx - float(x0), ay = cy - float(y0);
    const float w00 = (1.0f - ay) * (1.0f - ax), w01 = (1.0f - ay) * ax;
    const float w10 = ay * (1.0f - ax), w11 = ay * ax;
    const float* r0 = img + size_t(y0) * size_t(w) * 3u;
    const float* r1 = img + size_t(y1) * size_t(w) * 3u;
    for (int c = 0; c < 3; ++c) {
        out[c] = r0[x0 * 3 + c] * w00 + r0[x1 * 3 + c] * w01 +
                 r1[x0 * 3 + c] * w10 + r1[x1 * 3 + c] * w11;
    }
}

#ifndef HEXEN_MOTION_SCENES_ONLY
// Replicates the exact shipped DisplayAlignment::align matcher-selection tree
// from native/universal_hexagon_overlay.cpp so accuracy tests match production 1:1.
struct ShippedAligner {
    LocalMotion field;
    int multilayer_hold = 0;
    float smooth_weight = 1.0f;

    struct Outcome {
        bool accept = true;
        bool ambient_only = false;
        bool used_multilayer = false;
        bool used_legacy_local = false;
        int dx = 0, dy = 0;
        float sub_dx = 0.0f, sub_dy = 0.0f;
        const LocalMotion* motion = nullptr;
        double ml_ms = 0.0;
    };

    void reset() {
        field.clear_path();
        field.clear_temporal_coarse();
        multilayer_hold = 0;
        smooth_weight = 1.0f;
    }

    Outcome align(const Engine& engine, const std::vector<float>& ref, const std::vector<float>& edit,
                  ProxyView cur, double key_ms, double target_ms, returnal_fast::ThreadPool& pool,
                  bool force_multilayer, uint64_t ref_seq = 0,
                  const hexen::flow_steps::ChainField* chain = nullptr) {
        Outcome out{};
        const int gw = engine.grid_w(), gh = engine.grid_h();
        bool recovered = false;
        float weight = 1.0f;
        out.accept = engine.align_display(ref, cur, out.dx, out.dy, /*local=*/true, pan::Mode::Off,
                                          &recovered, &weight, &out.sub_dx, &out.sub_dy);
        if (out.accept && hexen::RegionGuard::refine(ref.data(), cur.data(), gw, gh, out.dx, out.dy)) {
            out.sub_dx = out.sub_dy = 0.0f;
        } else if (!out.accept && hexen::RegionGuard::recover(ref.data(), cur.data(), gw, gh, out.dx, out.dy)) {
            out.accept = true;
            out.sub_dx = out.sub_dy = 0.0f;
        }
        if (out.accept && (out.dx || out.dy)) {
            hexen::RegionGuard::phase(ref.data(), cur.data(), gw, gh, out.dx, out.dy, out.sub_dx, out.sub_dy);
        }

        if (force_multilayer) {
            const int gdx = out.accept ? out.dx : 0;
            const int gdy = out.accept ? out.dy : 0;
            field.estimate_coarse(ref, cur, gw, gh, gdx, gdy, pool, key_ms, target_ms, nullptr, ref_seq);
            const auto t0 = std::chrono::steady_clock::now();
            if (field.build_multilayer(ref, edit, cur, gw, gh, gdx, gdy, pool, ref_seq, chain)) {
                out.ml_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
                out.accept = true;
                out.ambient_only = false;
                out.used_multilayer = true;
                out.dx = out.dy = 0;
                out.sub_dx = out.sub_dy = 0.0f;
                out.motion = &field;
            }
            return out;
        }

        bool use_ml = false;
        const bool chain_available = (chain != nullptr && !chain->empty());
        if (!out.accept) {
            const bool continuous_via_chain = chain_available &&
                (uint64_t(chain->valid_tiles) * 10u >= uint64_t(chain->cols) * uint64_t(chain->rows) * 3u);
            if (continuous_via_chain || hexen::is_continuous_scene(ref.data(), cur.data(), gw, gh)) {
                const auto coarse = field.estimate_coarse(ref, cur, gw, gh, 0, 0, pool, key_ms, target_ms, nullptr, ref_seq);
                if (coarse.coherent || continuous_via_chain) {
                    out.accept = true;
                    out.ambient_only = false;
                    recovered = true;
                    out.dx = coarse.median_dx;
                    out.dy = coarse.median_dy;
                    out.sub_dx = out.sub_dy = 0.0f;
                    smooth_weight = std::min(1.0f, std::max(0.90f, smooth_weight + 0.12f));
                    use_ml = true;
                }
                if (!use_ml) {
                    out.accept = true;
                    out.ambient_only = true;
                    out.dx = out.dy = 0;
                    out.sub_dx = out.sub_dy = 0.0f;
                    field.clear_temporal_coarse();
                    multilayer_hold = 0;
                    return out;
                }
            } else {
                field.clear_temporal_coarse();
                multilayer_hold = 0;
                return out;
            }
        }

        if (use_ml) {
            multilayer_hold = 6;
        } else if (chain_available &&
                   hexen::flow_steps::StepChainHistory::should_trigger_multilayer(
                       *chain, float(out.dx) + out.sub_dx, float(out.dy) + out.sub_dy)) {
            // Step 3d: >=3 coherent neighbouring tiles differ from global shift by >2 cells.
            // Ensure coarse blocks exist for build_multilayer, skipping has_parallax/has_lens_motion gate.
            field.estimate_coarse(ref, cur, gw, gh, out.dx, out.dy, pool, key_ms, target_ms, nullptr, ref_seq);
            use_ml = true;
            multilayer_hold = 6;
        } else if (multilayer_hold > 0 || recovered || std::abs(out.dx) >= 10 || std::abs(out.dy) >= 6 ||
                   LocalMotion::has_local_mismatch(ref, cur, gw, gh, out.dx, out.dy)) {
            const auto coarse = field.estimate_coarse(ref, cur, gw, gh, out.dx, out.dy, pool,
                                                      key_ms, target_ms, nullptr, ref_seq);
            if (coarse.has_parallax || coarse.has_lens_motion) {
                use_ml = true;
                multilayer_hold = 6;
            } else if (multilayer_hold > 0 && coarse.coherent) {
                --multilayer_hold;
                use_ml = true;
            } else {
                multilayer_hold = 0;
            }
        }

        if (use_ml) {
            const auto t0 = std::chrono::steady_clock::now();
            if (field.build_multilayer(ref, edit, cur, gw, gh, out.dx, out.dy, pool, ref_seq, chain)) {
                out.ml_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
                out.used_multilayer = true;
                out.dx = out.dy = 0;
                out.sub_dx = out.sub_dy = 0.0f;
                out.motion = &field;
            }
        } else {
            if (field.build(ref, edit, cur, gw, gh, out.dx, out.dy, pool, 0.0, target_ms, nullptr, nullptr)) {
                out.used_legacy_local = true;
                out.motion = &field;
            }
        }
        return out;
    }
};

struct AccStats {
    int total_frames = 0;
    int lost_frames = 0;
    int ml_on_frames = 0;
    double bg_err_sum = 0.0;
    uint64_t bg_cnt = 0;
    double ml_ms_sum = 0.0;
    int ml_ms_cnt = 0;
    uint64_t hidden_tiles = 0;
    uint64_t weak_tiles = 0;
    uint64_t total_tiles = 0;

    double step_ms_sum = 0.0;
    int step_ms_cnt = 0;

    hexen::motion_match_eval::AgeBucket mme_all{};
    std::array<hexen::motion_match_eval::AgeBucket, 4> mme_age{};
    double mme_eval_ms_sum = 0.0;
    int mme_eval_cnt = 0;

    void merge(const AccStats& o) {
        total_frames += o.total_frames;
        lost_frames += o.lost_frames;
        ml_on_frames += o.ml_on_frames;
        bg_err_sum += o.bg_err_sum;
        bg_cnt += o.bg_cnt;
        ml_ms_sum += o.ml_ms_sum;
        ml_ms_cnt += o.ml_ms_cnt;
        hidden_tiles += o.hidden_tiles;
        weak_tiles += o.weak_tiles;
        total_tiles += o.total_tiles;
        step_ms_sum += o.step_ms_sum;
        step_ms_cnt += o.step_ms_cnt;
        mme_all.merge(o.mme_all);
        for (size_t i = 0; i < 4; ++i) mme_age[i].merge(o.mme_age[i]);
        mme_eval_ms_sum += o.mme_eval_ms_sum;
        mme_eval_cnt += o.mme_eval_cnt;
    }

    double lost_pct() const { return total_frames > 0 ? 100.0 * double(lost_frames) / double(total_frames) : 0.0; }
    double ml_pct() const { return total_frames > 0 ? 100.0 * double(ml_on_frames) / double(total_frames) : 0.0; }
    double bg_mae255() const { return bg_cnt > 0 ? (bg_err_sum / double(bg_cnt)) * 255.0 : 0.0; }
};

AccStats evaluate_sequence(Scenario sc, int w, int h, int age, uint32_t seed, int n_eval,
                           bool force_multilayer, bool use_chain, returnal_fast::ThreadPool& pool,
                           bool eval_match = false) {
    Engine engine(Engine::CompositorCanvasTag{}, w, h);
    ShippedAligner aligner;
    hexen::flow_steps::StepChainHistory history;
    hexen::flow_steps::ChainField chain;
    hexen::motion_match_eval::Evaluator mme;
    if (eval_match) mme.reset(1);
    AccStats st{};

    const int total_t = age + n_eval;
    std::vector<RenderedFrame> frames;
    frames.reserve(size_t(total_t));
    for (int t = 0; t < total_t; ++t) {
        frames.push_back(render_frame(sc, t, w, h, seed));
    }

    const int stride = w * 3;
    for (int t = 0; t < total_t; ++t) {
        if (use_chain) {
            const auto ts0 = std::chrono::steady_clock::now();
            const bool did_step = history.observe_cpu_frame(
                frames[size_t(t)].proxy.data(), w, h, uint64_t(t + 1), frames[size_t(t)].time_ms);
            if (did_step) {
                st.step_ms_sum += std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - ts0).count();
                ++st.step_ms_cnt;
            }
        }
        if (t < age) continue;

        const auto& ref = frames[size_t(t - age)];
        const auto& cur = frames[size_t(t)];
        const hexen::flow_steps::ChainField* chain_ptr = nullptr;
        if (use_chain && history.build_chain_by_frame(uint64_t(t - age + 1), uint64_t(t + 1), chain)) {
            chain_ptr = &chain;
        }
        const auto out = aligner.align(engine, ref.proxy, ref.edit, ProxyView(cur.proxy),
                                       ref.time_ms, cur.time_ms, pool, force_multilayer,
                                       uint64_t(t - age + 1), chain_ptr);

        ++st.total_frames;
        if (out.used_multilayer) {
            ++st.ml_on_frames;
            st.ml_ms_sum += out.ml_ms;
            ++st.ml_ms_cnt;
            st.hidden_tiles += aligner.field.last_hidden_tiles();
            st.weak_tiles += aligner.field.last_weak_tiles();
            st.total_tiles += aligner.field.last_total_tiles();
        }
        if (eval_match) {
            auto guide_row = [&](int y) -> const float* {
                return out.motion ? out.motion->row(ref.proxy.data(), y, stride, true)
                                  : (ref.proxy.data() + size_t(y) * size_t(stride));
            };
            const double age_ms = std::max(0.0, cur.time_ms - ref.time_ms);
            const auto fs = mme.evaluate(
                ref.proxy.data(), guide_row, cur.proxy.data(), w, h,
                float(out.dx) + out.sub_dx, float(out.dy) + out.sub_dy,
                out.accept, out.ambient_only, age_ms);
            st.mme_eval_ms_sum += fs.eval_ms;
            ++st.mme_eval_cnt;
        }

        // Score every visible non-newly-revealed object pixel and background pixel.
        uint64_t obj_vis = 0, obj_bad = 0;
        for (int y = 0; y < h; ++y) {
            const float* out_row = out.motion ? out.motion->row(ref.edit.data(), y, stride, false) : nullptr;
            for (int x = 0; x < w; ++x) {
                const size_t idx = size_t(y) * size_t(w) + size_t(x);
                const int8_t lay = cur.layer[idx];
                if (lay == 3 || lay == 4) continue;  // static pillar or blinking icon

                // Find exact ground-truth pixel in ref frame; exclude newly revealed areas!
                float rx = 0.f, ry = 0.f;
                if (lay == 0) {
                    world_to_screen(cur.loc_u[idx], cur.loc_v[idx], w, h, ref.state.cam, rx, ry);
                } else {
                    obj_local_to_screen(cur.loc_u[idx], cur.loc_v[idx], ref.state.obj[lay - 1], rx, ry);
                }
                const int irx = int(std::lround(rx)), iry = int(std::lround(ry));
                if (irx < 0 || irx >= w || iry < 0 || iry >= h) continue;  // newly revealed from off-screen
                const size_t ridx = size_t(iry) * size_t(w) + size_t(irx);
                if (ref.layer[ridx] != lay) continue;  // newly revealed from behind another layer/pillar

                // Ground-truth edit = ref.edit at (rx, ry)
                float gt[3]{};
                sample_bilinear_rgb3(ref.edit.data(), w, h, rx, ry, gt);

                // Predicted warped edit
                float pred[3]{0.f, 0.f, 0.f};
                if (out_row) {
                    pred[0] = out_row[x * 3 + 0];
                    pred[1] = out_row[x * 3 + 1];
                    pred[2] = out_row[x * 3 + 2];
                } else if (out.accept && !out.ambient_only) {
                    sample_bilinear_rgb3(ref.edit.data(), w, h,
                                         float(x) - (float(out.dx) + out.sub_dx),
                                         float(y) - (float(out.dy) + out.sub_dy), pred);
                }

                const float sum_rgb_err = std::fabs(pred[0] - gt[0]) +
                                          std::fabs(pred[1] - gt[1]) +
                                          std::fabs(pred[2] - gt[2]);
                if (lay == 1 || lay == 2) {
                    ++obj_vis;
                    if (sum_rgb_err > kLostErrThresh) ++obj_bad;
                } else if (lay == 0 && ((x & 1) == 0 && (y & 1) == 0)) {
                    st.bg_err_sum += double(sum_rgb_err) / 3.0;
                    ++st.bg_cnt;
                }
            }
        }
        if (obj_vis > 0 && double(obj_bad) / double(obj_vis) > double(kLostFracThresh)) {
            ++st.lost_frames;
        }
    }
    if (eval_match) {
        const auto s = mme.summary();
        st.mme_all.merge(s.overall);
        for (size_t i = 0; i < 4; ++i) st.mme_age[i].merge(s.by_age[i]);
    }
    return st;
}

}  // namespace

int main(int argc, char** argv) try {
    std::string seed_group = "dev";  // dev (5), heldout (3), all (8)
    bool quick = false;
    bool use_chain = false;
    bool eval_match = false;
    int threads = 4;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--seeds" && i + 1 < argc) seed_group = argv[++i];
        else if (a == "--quick") quick = true;
        else if (a == "--chain") use_chain = true;
        else if (a == "--eval-match") eval_match = true;
        else if (a == "--threads" && i + 1 < argc) threads = std::max(1, std::atoi(argv[++i]));
    }

    std::vector<uint32_t> seeds;
    if (seed_group == "dev") seeds = {101, 102, 103, 104, 105};
    else if (seed_group == "heldout") seeds = {901, 902, 903};
    else seeds = {101, 102, 103, 104, 105, 901, 902, 903};

    if (quick) seeds = {101};
    const int n_eval = quick ? 3 : 9;

    returnal_fast::ThreadPool pool(threads);
    const std::array<std::pair<int, int>, 2> grids = {{{640, 360}, {384, 224}}};
    const std::array<int, 2> ages = {4, 7};

    if (eval_match) {
        std::printf("=== HEXEN R37 STEP 1 MOTION-MATCH EVALUATOR CHECK (seeds=%s[%zu], eval/seq=%d) ===\n",
                    seed_group.c_str(), seeds.size(), n_eval);
        for (const auto& [gw, gh] : grids) {
            AccStats off_core{}, on_core{}, off_ctrl{}, on_ctrl{};
            std::printf("\n--- GRID %dx%d (Chain OFF vs Chain ON on identical 8x8 patch8_cost >= 0.22) ---\n", gw, gh);
            std::printf("%-16s | %-28s | %-28s | Delta(mov)\n",
                        "Scenario", "Chain OFF: badMov / badStl / gu", "Chain ON : badMov / badStl / gu");
            std::printf("--------------------------------------------------------------------------------------------\n");
            for (int si = 0; si < int(Scenario::Count); ++si) {
                const Scenario sc = static_cast<Scenario>(si);
                AccStats sc_off{}, sc_on{};
                for (int age : ages) {
                    if (is_control_scenario(sc) && age != 4) continue;
                    for (uint32_t sd : seeds) {
                        sc_off.merge(evaluate_sequence(sc, gw, gh, age, sd, n_eval, false, false, pool, true));
                        sc_on.merge(evaluate_sequence(sc, gw, gh, age, sd, n_eval, false, true, pool, true));
                    }
                }
                if (is_core_motion_scenario(sc)) {
                    off_core.merge(sc_off);
                    on_core.merge(sc_on);
                } else if (is_control_scenario(sc)) {
                    off_ctrl.merge(sc_off);
                    on_ctrl.merge(sc_on);
                }
                const double d_mov = sc_on.mme_all.bad_moving_pct() - sc_off.mme_all.bad_moving_pct();
                std::printf("%-16s | %6.2f%% / %6.2f%% / %5.2f%%   | %6.2f%% / %6.2f%% / %5.2f%%   | %+6.2f%%\n",
                            scenario_name(sc),
                            sc_off.mme_all.bad_moving_pct(), sc_off.mme_all.bad_still_pct(), sc_off.mme_all.gave_up_pct(),
                            sc_on.mme_all.bad_moving_pct(),  sc_on.mme_all.bad_still_pct(),  sc_on.mme_all.gave_up_pct(),
                            d_mov);
            }
            const double off_mov = off_core.mme_all.bad_moving_pct();
            const double on_mov  = on_core.mme_all.bad_moving_pct();
            const double eval_ms = (off_core.mme_eval_cnt > 0) ? (off_core.mme_eval_ms_sum / double(off_core.mme_eval_cnt)) : 0.0;
            std::printf("--------------------------------------------------------------------------------------------\n");
            std::printf("CORE 16 SUMMARY  | OFF badMov=%.2f%% (cost=%.3f, gu=%.2f%%) | ON badMov=%.2f%% (cost=%.3f, gu=%.2f%%) | delta=%+.2f%% | eval=%.3f ms/frame\n",
                        off_mov, off_core.mme_all.mean_cost_moving(), off_core.mme_all.gave_up_pct(),
                        on_mov,  on_core.mme_all.mean_cost_moving(),  on_core.mme_all.gave_up_pct(),
                        on_mov - off_mov, eval_ms);
            std::printf("CONTROLS (still) | OFF badStl=%.2f%% | ON badStl=%.2f%%\n",
                        off_ctrl.mme_all.bad_still_pct(), on_ctrl.mme_all.bad_still_pct());
            for (int b = 0; b < 4; ++b) {
                if (off_core.mme_age[size_t(b)].frames == 0) continue;
                std::printf("  AGE %-8s   | OFF badMov=%.2f%% (n=%llu) | ON badMov=%.2f%% (n=%llu) | delta=%+.2f%%\n",
                            hexen::motion_match_eval::Summary::age_label(b),
                            off_core.mme_age[size_t(b)].bad_moving_pct(), (unsigned long long)off_core.mme_age[size_t(b)].frames,
                            on_core.mme_age[size_t(b)].bad_moving_pct(),  (unsigned long long)on_core.mme_age[size_t(b)].frames,
                            on_core.mme_age[size_t(b)].bad_moving_pct() - off_core.mme_age[size_t(b)].bad_moving_pct());
            }
            // Must clearly separate Chain ON from Chain OFF (lower bad_moving_pct on core motion scenes).
            if (!(on_mov + 2.0 < off_mov)) {
                std::fprintf(stderr, "[eval-match] FAIL: grid %dx%d did not separate Chain ON (%.2f%%) from Chain OFF (%.2f%%) by >=2.0%%\n",
                             gw, gh, on_mov, off_mov);
                return 1;
            }
            // Still controls must stay low (< 5% bad still tiles).
            if (off_ctrl.mme_all.bad_still_pct() > 5.0 || on_ctrl.mme_all.bad_still_pct() > 5.0) {
                std::fprintf(stderr, "[eval-match] FAIL: grid %dx%d control bad_still_pct too high (OFF=%.2f%% ON=%.2f%%)\n",
                             gw, gh, off_ctrl.mme_all.bad_still_pct(), on_ctrl.mme_all.bad_still_pct());
                return 1;
            }
        }
        std::printf("[eval-match] PASS: Step 1 evaluator cleanly separates Chain ON vs Chain OFF on both grids!\n");
        return 0;
    }

    std::printf("=== HEXEN MOTION CHAIN ACCURACY BENCHMARK (mode=%s, seeds=%s[%zu], eval/seq=%d, threads=%d) ===\n",
                use_chain ? "CHAIN_CPU" : "R29_BASE", seed_group.c_str(), seeds.size(), n_eval, threads);

    for (const auto& [gw, gh] : grids) {
        std::printf("\n--- GRID %dx%d ---\n", gw, gh);
        std::printf("%-16s | %-18s %-8s %-7s | %-18s %-8s %-7s\n",
                    "Scenario", "Shipped Lost", "ML_On%", "BgMAE", "AlwaysML Lost", "ML_ms", "BgMAE");
        std::printf("-----------------------------------------------------------------------------------------------\n");

        AccStats ship_all{}, ml_all{};
        AccStats ship_core{}, ml_core{};
        AccStats ship_pillar{}, ml_pillar{};
        AccStats ship_sb{}, ml_sb{};
        AccStats ship_sw3{}, ship_ctrl{};

        for (int si = 0; si < int(Scenario::Count); ++si) {
            const Scenario sc = static_cast<Scenario>(si);
            AccStats sc_ship{}, sc_ml{};
            for (int age : ages) {
                if (is_control_scenario(sc) && age != 4) continue;
                for (uint32_t sd : seeds) {
                    sc_ship.merge(evaluate_sequence(sc, gw, gh, age, sd, n_eval, false, use_chain, pool));
                    if (!is_control_scenario(sc) && sc != Scenario::SwitchOn3Pct) {
                        sc_ml.merge(evaluate_sequence(sc, gw, gh, age, sd, n_eval, true, use_chain, pool));
                    }
                }
            }

            if (int(sc) < int(Scenario::SwitchOn3Pct)) {
                ship_all.merge(sc_ship);
                ml_all.merge(sc_ml);
                if (is_core_motion_scenario(sc)) {
                    ship_core.merge(sc_ship);
                    ml_core.merge(sc_ml);
                } else if (sc == Scenario::Pillar) {
                    ship_pillar.merge(sc_ship);
                    ml_pillar.merge(sc_ml);
                } else if (sc == Scenario::StripesBoth) {
                    ship_sb.merge(sc_ship);
                    ml_sb.merge(sc_ml);
                }
            } else if (sc == Scenario::SwitchOn3Pct) {
                ship_sw3.merge(sc_ship);
            } else {
                ship_ctrl.merge(sc_ship);
            }

            const double avg_ml_ms = sc_ml.ml_ms_cnt > 0 ? sc_ml.ml_ms_sum / double(sc_ml.ml_ms_cnt) : 0.0;
            std::printf("%-16s | %4d/%-4d (%5.1f%%)  %5.1f%%  %6.2f | %4d/%-4d (%5.1f%%)  %5.2fms  %6.2f\n",
                        scenario_name(sc),
                        sc_ship.lost_frames, sc_ship.total_frames, sc_ship.lost_pct(),
                        sc_ship.ml_pct(), sc_ship.bg_mae255(),
                        sc_ml.lost_frames, sc_ml.total_frames, sc_ml.lost_pct(),
                        avg_ml_ms, sc_ml.bg_mae255());
        }

        std::printf("-----------------------------------------------------------------------------------------------\n");
        std::printf("ALL 18 SCENES    | %4d/%-4d (%5.1f%%)  %5.1f%%  %6.2f | %4d/%-4d (%5.1f%%)  %5.2fms  %6.2f\n",
                    ship_all.lost_frames, ship_all.total_frames, ship_all.lost_pct(),
                    ship_all.ml_pct(), ship_all.bg_mae255(),
                    ml_all.lost_frames, ml_all.total_frames, ml_all.lost_pct(),
                    ml_all.ml_ms_cnt > 0 ? ml_all.ml_ms_sum / double(ml_all.ml_ms_cnt) : 0.0,
                    ml_all.bg_mae255());
        std::printf("CORE 16 (noP/SB) | %4d/%-4d (%5.1f%%)  %5.1f%%  %6.2f | %4d/%-4d (%5.1f%%)  %5.2fms  %6.2f\n",
                    ship_core.lost_frames, ship_core.total_frames, ship_core.lost_pct(),
                    ship_core.ml_pct(), ship_core.bg_mae255(),
                    ml_core.lost_frames, ml_core.total_frames, ml_core.lost_pct(),
                    ml_core.ml_ms_cnt > 0 ? ml_core.ml_ms_sum / double(ml_core.ml_ms_cnt) : 0.0,
                    ml_core.bg_mae255());
        std::printf("PILLAR ONLY      | %4d/%-4d (%5.1f%%)  %5.1f%%  %6.2f | %4d/%-4d (%5.1f%%)\n",
                    ship_pillar.lost_frames, ship_pillar.total_frames, ship_pillar.lost_pct(),
                    ship_pillar.ml_pct(), ship_pillar.bg_mae255(),
                    ml_pillar.lost_frames, ml_pillar.total_frames, ml_pillar.lost_pct());
        std::printf("STRIPES-BOTH     | %4d/%-4d (%5.1f%%)  %5.1f%%  %6.2f | %4d/%-4d (%5.1f%%)\n",
                    ship_sb.lost_frames, ship_sb.total_frames, ship_sb.lost_pct(),
                    ship_sb.ml_pct(), ship_sb.bg_mae255(),
                    ml_sb.lost_frames, ml_sb.total_frames, ml_sb.lost_pct());
        std::printf("SWITCH-ON (>=3%%) | ML_on=%d/%d (%.1f%%) | FALSE-TRIGGERS (still/blink/light): %d/%d (%.1f%%)\n",
                    ship_sw3.ml_on_frames, ship_sw3.total_frames, ship_sw3.ml_pct(),
                    ship_ctrl.ml_on_frames, ship_ctrl.total_frames, ship_ctrl.ml_pct());
        if (use_chain && ship_all.step_ms_cnt > 0) {
            std::printf("CPU SHORT-STEP   | single-thread mean=%.3f ms/step (%d steps, incl. 8-bit luma + 3-level pyr)\n",
                        ship_all.step_ms_sum / double(ship_all.step_ms_cnt), ship_all.step_ms_cnt);
        }
    }
    return 0;
} catch (const std::exception& ex) {
    std::fprintf(stderr, "FATAL: %s\n", ex.what());
    return 1;
}
#else
}  // namespace
#endif
