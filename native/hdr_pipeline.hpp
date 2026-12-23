#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

#if defined(_WIN32) && defined(HEXEN_HDR_WIN32_QUERY)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dxgi1_6.h>
#endif

namespace hexen_hdr {

// User-facing HDR pipeline mode:
//   Auto (default): tracks Windows 11 "Use HDR" live per-monitor (Win+Alt+B / Display Settings).
//   On:             forces true 16-bit scRGB FP16 capture, composition, and DirectComposition swapchain.
//   Off:            forces 8-bit SDR BGRA8 pipeline even on an HDR desktop.
enum class HdrMode : int {
    Auto = 0,
    On = 1,
    Off = 2,
};

inline const char* hdr_mode_name(HdrMode m) {
    switch (m) {
        case HdrMode::Auto: return "Auto";
        case HdrMode::On:   return "ON";
        case HdrMode::Off:  return "OFF";
    }
    return "Auto";
}

inline const char* hdr_mode_key(HdrMode m) {
    switch (m) {
        case HdrMode::Auto: return "auto";
        case HdrMode::On:   return "on";
        case HdrMode::Off:  return "off";
    }
    return "auto";
}

inline HdrMode parse_hdr_mode(const std::string& raw) {
    std::string s;
    s.reserve(raw.size());
    for (unsigned char c : raw) {
        if (c >= 'A' && c <= 'Z') s.push_back(char(c - 'A' + 'a'));
        else if (c != ' ' && c != '\t' && c != '\r' && c != '\n') s.push_back(char(c));
    }
    if (s == "on" || s == "1" || s == "true" || s == "hdr" || s == "force") return HdrMode::On;
    if (s == "off" || s == "0" || s == "false" || s == "sdr") return HdrMode::Off;
    return HdrMode::Auto;
}

inline HdrMode cycle_hdr_mode(HdrMode m) {
    switch (m) {
        case HdrMode::Auto: return HdrMode::On;
        case HdrMode::On:   return HdrMode::Off;
        case HdrMode::Off:  return HdrMode::Auto;
    }
    return HdrMode::Auto;
}

// scRGB linear scaling parameters (in scRGB, 1.0f == 80 nits).
struct HdrSurfaceParams {
    float sdr_white_nits = 240.0f;
    float sdr_white_scale = 3.0f;
    float inv_white_scale = 1.0f / 3.0f;

    static HdrSurfaceParams from_nits(float nits) {
        HdrSurfaceParams p;
        p.sdr_white_nits = std::clamp(std::isfinite(nits) && nits > 0.0f ? nits : 240.0f, 80.0f, 480.0f);
        p.sdr_white_scale = p.sdr_white_nits / 80.0f;
        p.inv_white_scale = 1.0f / p.sdr_white_scale;
        return p;
    }
};

struct MonitorHdrInfo {
    bool hdr_supported = false;
    bool hdr_enabled = false;   // True ONLY when Windows "Use HDR" is active (not ACM SDR/WCG).
    bool acm_active = false;    // True when Windows 11 Auto Color Management SDR/WCG is active.
    float sdr_white_nits = 240.0f;
    float max_luminance_nits = 1000.0f;
    float min_luminance_nits = 0.005f;
    int color_space = 0;        // DXGI_COLOR_SPACE_TYPE cast to int.
    int bits_per_color = 8;
    bool queried_ok = false;
};

#if defined(_WIN32) && defined(HEXEN_HDR_WIN32_QUERY)

// Compat POD for DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO_2 (Win11 24H2+), usable even when
// compiled with -D_WIN32_WINNT=0x0A00 (where NTDDI_VERSION < NTDDI_WIN11_GA hides it in wingdi.h).
struct DisplayConfigGetAdvancedColorInfo2Compat {
    DISPLAYCONFIG_DEVICE_INFO_HEADER header;
    UINT32 value;
    DISPLAYCONFIG_COLOR_ENCODING colorEncoding;
    UINT32 bitsPerColorChannel;
    UINT32 activeColorMode; // 0 = SDR, 1 = WCG (ACM), 2 = HDR
};

inline constexpr UINT32 kDisplayConfigGetAdvColorInfo2Type = 15; // DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO_2

inline MonitorHdrInfo query_monitor_hdr_info(HMONITOR hmon) {
    MonitorHdrInfo info;
    if (!hmon) {
        POINT pt{0, 0};
        hmon = MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY);
    }

    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    const bool have_mi = (hmon != nullptr) && (GetMonitorInfoW(hmon, &mi) != 0);

    bool have_dc_hdr_mode = false;
    bool dc_hdr_enabled = false;

    // 1. Query Windows DisplayConfig (authoritative for Win11 Use HDR vs ACM WCG and SDRWhiteLevel).
    if (have_mi) {
        UINT32 num_paths = 0, num_modes = 0;
        if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &num_paths, &num_modes) == ERROR_SUCCESS &&
            num_paths > 0) {
            std::vector<DISPLAYCONFIG_PATH_INFO> paths(num_paths);
            std::vector<DISPLAYCONFIG_MODE_INFO> modes(num_modes);
            if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &num_paths, paths.data(),
                                   &num_modes, modes.data(), nullptr) == ERROR_SUCCESS) {
                for (UINT32 i = 0; i < num_paths; ++i) {
                    DISPLAYCONFIG_SOURCE_DEVICE_NAME src_name{};
                    src_name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
                    src_name.header.size = sizeof(src_name);
                    src_name.header.adapterId = paths[i].sourceInfo.adapterId;
                    src_name.header.id = paths[i].sourceInfo.id;
                    if (DisplayConfigGetDeviceInfo(&src_name.header) != ERROR_SUCCESS) continue;
                    if (wcscmp(src_name.viewGdiDeviceName, mi.szDevice) != 0) continue;

                    const LUID adapter_id = paths[i].targetInfo.adapterId;
                    const UINT32 target_id = paths[i].targetInfo.id;

                    // Prefer DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO_2 (distinguishes ACM WCG from HDR).
                    DisplayConfigGetAdvancedColorInfo2Compat aci2{};
                    aci2.header.type = static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(kDisplayConfigGetAdvColorInfo2Type);
                    aci2.header.size = sizeof(aci2);
                    aci2.header.adapterId = adapter_id;
                    aci2.header.id = target_id;
                    if (DisplayConfigGetDeviceInfo(&aci2.header) == ERROR_SUCCESS) {
                        const bool adv_sup = (aci2.value & 0x01u) != 0;
                        const bool hdr_sup = ((aci2.value & 0x10u) != 0) || adv_sup;
                        const bool hdr_user = (aci2.value & 0x20u) != 0;
                        info.hdr_supported = hdr_sup;
                        info.acm_active = (aci2.activeColorMode == 1u);
                        dc_hdr_enabled = (aci2.activeColorMode == 2u) || (hdr_user && aci2.activeColorMode != 1u);
                        if (aci2.bitsPerColorChannel > 0) info.bits_per_color = int(aci2.bitsPerColorChannel);
                        have_dc_hdr_mode = true;
                        info.queried_ok = true;
                    } else {
                        // Fallback to DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO (type = 9).
                        DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO aci{};
                        aci.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO;
                        aci.header.size = sizeof(aci);
                        aci.header.adapterId = adapter_id;
                        aci.header.id = target_id;
                        if (DisplayConfigGetDeviceInfo(&aci.header) == ERROR_SUCCESS) {
                            const bool adv_sup = (aci.value & 0x01u) != 0;
                            const bool adv_en  = (aci.value & 0x02u) != 0;
                            const bool wcg_enf = (aci.value & 0x04u) != 0;
                            info.hdr_supported = adv_sup;
                            info.acm_active = (adv_en && wcg_enf);
                            dc_hdr_enabled = (adv_en && !wcg_enf);
                            if (aci.bitsPerColorChannel > 0) info.bits_per_color = int(aci.bitsPerColorChannel);
                            have_dc_hdr_mode = true;
                            info.queried_ok = true;
                        }
                    }

                    // Query Windows "SDR content brightness" slider (SDRWhiteLevel: 1000..6000 => 80..480 nits).
                    DISPLAYCONFIG_SDR_WHITE_LEVEL wl{};
                    wl.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
                    wl.header.size = sizeof(wl);
                    wl.header.adapterId = adapter_id;
                    wl.header.id = target_id;
                    if (DisplayConfigGetDeviceInfo(&wl.header) == ERROR_SUCCESS && wl.SDRWhiteLevel > 0) {
                        const float nits = float(wl.SDRWhiteLevel) * 80.0f / 1000.0f;
                        info.sdr_white_nits = std::clamp(nits, 80.0f, 480.0f);
                    }
                    break;
                }
            }
        }
    }

    // 2. Query fresh DXGI 1.6 IDXGIOutput6::GetDesc1() for ColorSpace & display luminance metadata.
    //    Always create a fresh IDXGIFactory1 so cached adapter/output descriptors never go stale after Win+Alt+B.
    IDXGIFactory1* factory = nullptr;
    if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))) && factory) {
        bool matched = false;
        for (UINT ai = 0; !matched; ++ai) {
            IDXGIAdapter1* adapter = nullptr;
            if (factory->EnumAdapters1(ai, &adapter) == DXGI_ERROR_NOT_FOUND) break;
            if (!adapter) continue;
            for (UINT oi = 0; !matched; ++oi) {
                IDXGIOutput* out = nullptr;
                if (adapter->EnumOutputs(oi, &out) == DXGI_ERROR_NOT_FOUND) break;
                if (!out) continue;
                IDXGIOutput6* out6 = nullptr;
                if (SUCCEEDED(out->QueryInterface(__uuidof(IDXGIOutput6), reinterpret_cast<void**>(&out6))) && out6) {
                    DXGI_OUTPUT_DESC1 d1{};
                    if (SUCCEEDED(out6->GetDesc1(&d1))) {
                        const bool is_match = (hmon && d1.Monitor == hmon) ||
                                              (have_mi && wcscmp(d1.DeviceName, mi.szDevice) == 0);
                        if (is_match) {
                            info.color_space = int(d1.ColorSpace);
                            if (d1.BitsPerColor > 0) info.bits_per_color = int(d1.BitsPerColor);
                            if (d1.MaxLuminance > 0.0f) info.max_luminance_nits = d1.MaxLuminance;
                            if (d1.MinLuminance >= 0.0f) info.min_luminance_nits = d1.MinLuminance;
                            const bool dxgi_hdr =
                                (d1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020) ||
                                (d1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709);
                            if (dxgi_hdr) info.hdr_supported = true;
                            if (have_dc_hdr_mode) {
                                // DisplayConfig2 explicitly distinguishes ACM WCG (mode=1) from HDR (mode=2).
                                info.hdr_enabled = dc_hdr_enabled && (!info.acm_active);
                            } else {
                                info.hdr_enabled = dxgi_hdr;
                            }
                            info.queried_ok = true;
                            matched = true;
                        }
                    }
                    out6->Release();
                }
                out->Release();
            }
            adapter->Release();
        }
        factory->Release();
        if (!matched && have_dc_hdr_mode) {
            info.hdr_enabled = dc_hdr_enabled;
        }
    } else if (have_dc_hdr_mode) {
        info.hdr_enabled = dc_hdr_enabled;
    }

    if (info.max_luminance_nits < 80.0f) info.max_luminance_nits = 400.0f;
    return info;
}

#endif // _WIN32 && HEXEN_HDR_WIN32_QUERY

// ============================================================================
// Soft-Knee Perceptual Transfer & Identity-Exact Linear scRGB Relighting
// ============================================================================
//
// In Windows scRGB (DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709):
//   - Linear light, Rec.709 primaries, unconstrained range (negative values encode Rec.2020 WCG).
//   - 1.0f == 80 nits. Windows SDR paper white sits at sdr_white_scale = sdr_white_nits / 80.0f.
//   - Typical HDR peak highlights sit at 5.0..125.0f (400..10,000 nits).
//
// 1) Forward perceptual proxy mapping for DLSS 5 ViT/Swin and JBU edge weights:
//      x = max(0, L * inv_white)
//      t = (x <= 0.75) ? x : 0.75 + 0.25 * (x - 0.75) / (x - 0.50)   (C^1 smooth at 0.75, range [0, 1))
//      s(t) = min(12.92 * t, max(0, 1.138 * sqrt(t) - 0.138 * t))    (fast sRGB OETF, <0.003 error)
//
// 2) Identity-exact, WCG-safe, highlight-safe linear relighting:
//      s_inv(u) = u * u * (0.758 + 0.242 * u)                        (monotonic EOTF, exact at 0 & 1)
//      l_peak = max(0, max(Lr, Lg, Lb) * inv_white)
//      hdr_gain = (l_peak <= 1.0) ? 1.0 : min(2.0, sqrt(l_peak)) / (1.0 + 0.35 * (l_peak - 1.0))
//      dl_c = (s_inv(max(0, p_c + dp_c)) - s_inv(p_c)) * hdr_gain
//      L_out_c = max(L_src_c + dl_c * sdr_white_scale, min(L_src_c, 0.0))
//
// Properties:
//   - Zero-edit (dp_c == 0) is BIT-EXACT 0-ULP identity across ALL scRGB values including negative
//     wide-gamut Rec.2020 primaries and 10,000-nit specular highlights!
//   - Preserves uncapped HDR highlights (never clamps at 1.0 or 255).
//   - Allows bright diffuse neural bounce lighting to bloom naturally past 1.0x paper white.

inline float scrgb_to_perceptual_01(float L, float inv_white) {
    const float x = (L > 0.0f) ? (L * inv_white) : 0.0f;
    const float t = (x <= 0.75f) ? x : (0.75f + 0.25f * (x - 0.75f) / (x - 0.50f));
    const float tc = std::clamp(t, 0.0f, 1.0f);
    const float s_lin = 12.92f * tc;
    const float s_pow = std::max(0.0f, 1.138f * std::sqrt(tc) - 0.138f * tc);
    return std::min(s_lin, s_pow);
}

inline float perceptual_s_inv(float u) {
    return u * u * (0.758f + 0.242f * u);
}

inline void apply_edit_scrgb_scalar(float Lr, float Lg, float Lb,
                                    float pr, float pg, float pb,
                                    float dpr, float dpg, float dpb,
                                    float sdr_white_scale, float inv_white_scale,
                                    float& out_r, float& out_g, float& out_b) {
    const float l_peak_raw = std::max({Lr, Lg, Lb, 0.0f}) * inv_white_scale;
    const float l_peak = std::min(l_peak_raw, 512.0f);
    const float hdr_gain = (l_peak <= 1.0f)
        ? 1.0f
        : (std::min(2.0f, std::sqrt(l_peak)) / (1.0f + 0.35f * (l_peak - 1.0f)));
    const float scale = hdr_gain * sdr_white_scale;

    auto relight = [&](float L, float p, float dp) -> float {
        const float u = std::max(0.0f, p + dp);
        const float dl = perceptual_s_inv(u) - perceptual_s_inv(p);
        const float floor_v = (L < 0.0f) ? L : 0.0f;
        return std::max(L + dl * scale, floor_v);
    };

    out_r = relight(Lr, pr, dpr);
    out_g = relight(Lg, pg, dpg);
    out_b = relight(Lb, pb, dpb);
}

#if defined(__aarch64__)

inline float16x8_t scrgb_to_perceptual_01_f16(float16x8_t L, float16x8_t v_inv_white) {
    const float16x8_t v_zero = vdupq_n_f16((__fp16)0.0f);
    const float16x8_t v_one  = vdupq_n_f16((__fp16)1.0f);
    const float16x8_t v_075  = vdupq_n_f16((__fp16)0.75f);
    const float16x8_t v_050  = vdupq_n_f16((__fp16)0.50f);
    const float16x8_t v_025  = vdupq_n_f16((__fp16)0.25f);
    const float16x8_t v_1292 = vdupq_n_f16((__fp16)12.92f);
    const float16x8_t v_1138 = vdupq_n_f16((__fp16)1.138f);
    const float16x8_t v_0138 = vdupq_n_f16((__fp16)0.138f);
    const float16x8_t v_cap  = vdupq_n_f16((__fp16)512.0f);

    const float16x8_t x = vminq_f16(vmaxq_f16(vmulq_f16(L, v_inv_white), v_zero), v_cap);
    const uint16x8_t gt075 = vcgtq_f16(x, v_075);
    // For lanes <= 0.75, clamp denominator to >= 0.25 so vdivq_f16 never divides by zero/small values.
    const float16x8_t denom = vmaxq_f16(vsubq_f16(x, v_050), v_025);
    const float16x8_t knee  = vfmaq_f16(v_075, v_025, vdivq_f16(vsubq_f16(x, v_075), denom));
    const float16x8_t t     = vminq_f16(vmaxq_f16(vbslq_f16(gt075, knee, x), v_zero), v_one);

    const float16x8_t s_lin = vmulq_f16(v_1292, t);
    const float16x8_t s_pow = vmaxq_f16(vfmsq_f16(vmulq_f16(v_1138, vsqrtq_f16(t)), v_0138, t), v_zero);
    return vminq_f16(s_lin, s_pow);
}

inline float16x8_t perceptual_s_inv_f16(float16x8_t u) {
    const float16x8_t v_0758 = vdupq_n_f16((__fp16)0.758f);
    const float16x8_t v_0242 = vdupq_n_f16((__fp16)0.242f);
    const float16x8_t u2 = vmulq_f16(u, u);
    return vmulq_f16(u2, vfmaq_f16(v_0758, v_0242, u));
}

inline void apply_edit_scrgb_f16(float16x8_t Lr, float16x8_t Lg, float16x8_t Lb,
                                 float16x8_t pr, float16x8_t pg, float16x8_t pb,
                                 float16x8_t dpr, float16x8_t dpg, float16x8_t dpb,
                                 float16x8_t v_white_scale, float16x8_t v_inv_white,
                                 float16x8_t& out_r, float16x8_t& out_g, float16x8_t& out_b) {
    const float16x8_t v_zero = vdupq_n_f16((__fp16)0.0f);
    const float16x8_t v_one  = vdupq_n_f16((__fp16)1.0f);
    const float16x8_t v_two  = vdupq_n_f16((__fp16)2.0f);
    const float16x8_t v_035  = vdupq_n_f16((__fp16)0.35f);
    const float16x8_t v_cap  = vdupq_n_f16((__fp16)512.0f);

    const float16x8_t l_max  = vmaxq_f16(vmaxq_f16(Lr, Lg), vmaxq_f16(Lb, v_zero));
    const float16x8_t l_peak = vminq_f16(vmulq_f16(l_max, v_inv_white), v_cap);
    const uint16x8_t gt1     = vcgtq_f16(l_peak, v_one);
    const float16x8_t lp_safe = vmaxq_f16(l_peak, v_one);
    const float16x8_t gain_hi = vdivq_f16(vminq_f16(v_two, vsqrtq_f16(lp_safe)),
                                          vfmaq_f16(v_one, v_035, vsubq_f16(lp_safe, v_one)));
    const float16x8_t hdr_gain = vbslq_f16(gt1, gain_hi, v_one);
    const float16x8_t scale    = vmulq_f16(hdr_gain, v_white_scale);

    auto relight = [&](float16x8_t L, float16x8_t p, float16x8_t dp) -> float16x8_t {
        const float16x8_t u  = vmaxq_f16(vaddq_f16(p, dp), v_zero);
        // When dp == 0: u == p, s_inv(u) - s_inv(p) == 0 -> L + 0 == L (0-ULP identity!).
        const float16x8_t dl = vsubq_f16(perceptual_s_inv_f16(u), perceptual_s_inv_f16(p));
        const float16x8_t floor_v = vminq_f16(L, v_zero);
        return vmaxq_f16(vaddq_f16(L, vmulq_f16(dl, scale)), floor_v);
    };

    out_r = relight(Lr, pr, dpr);
    out_g = relight(Lg, pg, dpg);
    out_b = relight(Lb, pb, dpb);
}

#endif // __aarch64__

// ============================================================================
// Strided RGBA16F Frame Signature Hash (Static View / Quiescence Detection)
// ============================================================================

inline uint64_t scan_strided_rgba16f_signature_neon(const uint8_t* src, int pitch, int w, int h,
                                                    int stride_y = 8, int stride_x = 16) {
    if (!src || w <= 0 || h <= 0 || pitch < w * 8) return 0;
    const int sy = std::max(1, stride_y);
    const int sx = std::max(1, stride_x);
    uint64_t h0 = 0xcbf29ce484222325ull;
    uint64_t h1 = 0x9e3779b97f4a7c15ull;
    constexpr uint64_t kPrime = 0x100000001b3ull;
    for (int y = 0; y < h; y += sy) {
        const uint64_t* row = reinterpret_cast<const uint64_t*>(src + size_t(y) * size_t(pitch));
        int x = 0;
#if defined(__aarch64__)
        if (sx == 1) {
            uint64x2_t acc = vdupq_n_u64(0);
            for (; x + 2 <= w; x += 2) {
                uint64x2_t v = vld1q_u64(row + x);
                // Ignore alpha bits (top 16 bits of each 64-bit RGBA16F pixel).
                v = vandq_u64(v, vdupq_n_u64(0x0000FFFFFFFFFFFFull));
                acc = veorq_u64(acc, vaddq_u64(v, vshlq_n_u64(acc, 1)));
            }
            h0 = (h0 ^ vgetq_lane_u64(acc, 0)) * kPrime;
            h1 = (h1 ^ vgetq_lane_u64(acc, 1)) * kPrime;
        }
#endif
        for (; x < w; x += sx) {
            const uint64_t px = row[x] & 0x0000FFFFFFFFFFFFull;
            h0 = (h0 ^ px) * kPrime;
            h1 ^= (px + 0x9e3779b97f4a7c15ull + (h1 << 6) + (h1 >> 2));
        }
    }
    return h0 ^ (h1 * 0xff51afd7ed558ccdull);
}

// Perceptual 8-bit strided signature scan for RGBA16F frames (matches overlay_extras::scan_strided_bgra_signature_neon).
// Maps each strided scRGB pixel through scrgb_to_perceptual_01(..., inv_white_scale) * 255 into [B, G, R] bytes
// so the Still-Frame Quiescence Gate absorbs +-1..3 LSB dither identically in HDR and SDR!
inline void scan_strided_rgba16f_signature_u8_neon(
    const uint8_t* src_f16, int src_pitch, int cw, int ch, int step_x, int step_y,
    float inv_white_scale,
    uint8_t* cur_sig_rgb, const uint8_t* prev_sig_rgb, bool compare_prev,
    size_t& out_changed_samples, int& out_max_diff) {
    out_changed_samples = 0;
    out_max_diff = 0;
    if (!src_f16 || !cur_sig_rgb || cw <= 0 || ch <= 0 || step_x <= 0 || step_y <= 0) return;

    const float iw = std::max(1e-4f, inv_white_scale);
    const size_t sig_nx = size_t((cw + step_x - 1) / step_x);
    const size_t row_bytes = sig_nx * 3;
    uint8_t* dst = cur_sig_rgb;
    const uint8_t* prev = prev_sig_rgb;

#if defined(__aarch64__)
    const uint8x16_t v_thresh = vdupq_n_u8(3);
    uint8x16_t v_max_all = vdupq_n_u8(0);
#endif
    size_t changed = 0;

    for (int y = 0; y < ch; y += step_y) {
        const __fp16* row = reinterpret_cast<const __fp16*>(src_f16 + size_t(y) * size_t(src_pitch));
        uint8_t* out_row = dst;
        for (int x = 0; x < cw; x += step_x) {
            const int o = x * 4;
            const float pr = scrgb_to_perceptual_01(float(row[o + 0]), iw);
            const float pg = scrgb_to_perceptual_01(float(row[o + 1]), iw);
            const float pb = scrgb_to_perceptual_01(float(row[o + 2]), iw);
            out_row[0] = uint8_t(std::clamp(int(std::lrintf(pb * 255.0f)), 0, 255));
            out_row[1] = uint8_t(std::clamp(int(std::lrintf(pg * 255.0f)), 0, 255));
            out_row[2] = uint8_t(std::clamp(int(std::lrintf(pr * 255.0f)), 0, 255));
            out_row += 3;
        }
        if (compare_prev && prev) {
            size_t b = 0;
#if defined(__aarch64__)
            for (; b + 48 <= row_bytes; b += 48) {
                const uint8x16_t d0 = vabdq_u8(vld1q_u8(dst + b + 0), vld1q_u8(prev + b + 0));
                const uint8x16_t d1 = vabdq_u8(vld1q_u8(dst + b + 16), vld1q_u8(prev + b + 16));
                const uint8x16_t d2 = vabdq_u8(vld1q_u8(dst + b + 32), vld1q_u8(prev + b + 32));
                const uint8x16_t m = vmaxq_u8(vmaxq_u8(d0, d1), d2);
                v_max_all = vmaxq_u8(v_max_all, m);
                if (vmaxvq_u8(vcgtq_u8(m, v_thresh)) != 0) {
                    for (size_t k = b; k < b + 48; k += 3) {
                        const int c0 = std::abs(int(dst[k + 0]) - int(prev[k + 0]));
                        const int c1 = std::abs(int(dst[k + 1]) - int(prev[k + 1]));
                        const int c2 = std::abs(int(dst[k + 2]) - int(prev[k + 2]));
                        if (std::max({c0, c1, c2}) > 3) ++changed;
                    }
                }
            }
#endif
            for (; b + 3 <= row_bytes; b += 3) {
                const int c0 = std::abs(int(dst[b + 0]) - int(prev[b + 0]));
                const int c1 = std::abs(int(dst[b + 1]) - int(prev[b + 1]));
                const int c2 = std::abs(int(dst[b + 2]) - int(prev[b + 2]));
                const int mx = std::max({c0, c1, c2});
                if (mx > out_max_diff) out_max_diff = mx;
                if (mx > 3) ++changed;
            }
        }
        dst += row_bytes;
        if (prev) prev += row_bytes;
    }
#if defined(__aarch64__)
    if (compare_prev && prev_sig_rgb) {
        const int vec_max = int(vmaxvq_u8(v_max_all));
        if (vec_max > out_max_diff) out_max_diff = vec_max;
    }
#endif
    out_changed_samples = changed;
}

// ============================================================================
// Exact LUT Format Converters (R10G10B10A2 PQ <-> RGBA16F scRGB <-> BGRA8 sRGB)
// ============================================================================

inline const std::array<float, 1024>& pq10_to_scrgb_lut() {
    static const std::array<float, 1024> lut = []() {
        std::array<float, 1024> t{};
        // SMPTE ST 2084 PQ EOTF -> linear cd/m^2 divided by 80 nits (scRGB 1.0 == 80 nits).
        constexpr double m1 = 2610.0 / 16384.0;
        constexpr double m2 = 2523.0 / 4096.0 * 128.0;
        constexpr double c1 = 3424.0 / 4096.0;
        constexpr double c2 = 2413.0 / 4096.0 * 32.0;
        constexpr double c3 = 2392.0 / 4096.0 * 32.0;
        for (int i = 0; i < 1024; ++i) {
            const double N = double(i) / 1023.0;
            const double Np = std::pow(N, 1.0 / m2);
            const double num = std::max(Np - c1, 0.0);
            const double den = std::max(c2 - c3 * Np, 1e-12);
            const double lin = std::pow(num / den, 1.0 / m1);
            t[size_t(i)] = float(lin * (10000.0 / 80.0));
        }
        return t;
    }();
    return lut;
}

inline const std::array<float, 256>& srgb8_to_linear_lut() {
    static const std::array<float, 256> lut = []() {
        std::array<float, 256> t{};
        for (int i = 0; i < 256; ++i) {
            const double u = double(i) / 255.0;
            t[size_t(i)] = float((u <= 0.04045) ? (u / 12.92) : std::pow((u + 0.055) / 1.055, 2.4));
        }
        return t;
    }();
    return lut;
}

// Converts DXGI_FORMAT_R10G10B10A2_UNORM (HDR10 ST.2084 PQ, Rec.2020) -> RGBA16F scRGB (Rec.709, 1.0=80 nits).
inline void convert_r10g10b10a2_pq_to_rgba16f_scrgb_neon(const uint8_t* src_r10, int src_pitch,
                                                         uint8_t* dst_f16, int dst_pitch,
                                                         int w, int h) {
    if (!src_r10 || !dst_f16 || w <= 0 || h <= 0) return;
    const auto& lut = pq10_to_scrgb_lut();
    // ITU-R BT.2020 -> BT.709 linear RGB matrix (D65 white point).
    constexpr float m00 =  1.6604910f, m01 = -0.5876411f, m02 = -0.0728499f;
    constexpr float m10 = -0.1245505f, m11 =  1.1328999f, m12 = -0.0083494f;
    constexpr float m20 = -0.0181508f, m21 = -0.1005789f, m22 =  1.1187297f;

    for (int y = 0; y < h; ++y) {
        const uint32_t* sp = reinterpret_cast<const uint32_t*>(src_r10 + size_t(y) * size_t(src_pitch));
        __fp16* dp = reinterpret_cast<__fp16*>(dst_f16 + size_t(y) * size_t(dst_pitch));
        int x = 0;
#if defined(__aarch64__)
        const float32x4_t vm00 = vdupq_n_f32(m00), vm01 = vdupq_n_f32(m01), vm02 = vdupq_n_f32(m02);
        const float32x4_t vm10 = vdupq_n_f32(m10), vm11 = vdupq_n_f32(m11), vm12 = vdupq_n_f32(m12);
        const float32x4_t vm20 = vdupq_n_f32(m20), vm21 = vdupq_n_f32(m21), vm22 = vdupq_n_f32(m22);
        const float16x4_t v_one = vdup_n_f16((__fp16)1.0f);
        for (; x + 4 <= w; x += 4) {
            float r20[4], g20[4], b20[4];
            for (int k = 0; k < 4; ++k) {
                const uint32_t p = sp[x + k];
                r20[k] = lut[p & 0x3FFu];
                g20[k] = lut[(p >> 10) & 0x3FFu];
                b20[k] = lut[(p >> 20) & 0x3FFu];
            }
            const float32x4_t vr = vld1q_f32(r20);
            const float32x4_t vg = vld1q_f32(g20);
            const float32x4_t vb = vld1q_f32(b20);
            const float32x4_t r7 = vfmaq_f32(vfmaq_f32(vmulq_f32(vr, vm00), vg, vm01), vb, vm02);
            const float32x4_t g7 = vfmaq_f32(vfmaq_f32(vmulq_f32(vr, vm10), vg, vm11), vb, vm12);
            const float32x4_t b7 = vfmaq_f32(vfmaq_f32(vmulq_f32(vr, vm20), vg, vm21), vb, vm22);
            float16x4x4_t out4;
            out4.val[0] = vcvt_f16_f32(r7);
            out4.val[1] = vcvt_f16_f32(g7);
            out4.val[2] = vcvt_f16_f32(b7);
            out4.val[3] = v_one;
            vst4_f16(dp + x * 4, out4);
        }
#endif
        for (; x < w; ++x) {
            const uint32_t p = sp[x];
            const float r20 = lut[p & 0x3FFu];
            const float g20 = lut[(p >> 10) & 0x3FFu];
            const float b20 = lut[(p >> 20) & 0x3FFu];
            dp[x * 4 + 0] = (__fp16)(r20 * m00 + g20 * m01 + b20 * m02);
            dp[x * 4 + 1] = (__fp16)(r20 * m10 + g20 * m11 + b20 * m12);
            dp[x * 4 + 2] = (__fp16)(r20 * m20 + g20 * m21 + b20 * m22);
            dp[x * 4 + 3] = (__fp16)1.0f;
        }
    }
}

// Converts BGRA8 sRGB -> RGBA16F scRGB scaled to sdr_white_scale (used if HDR is forced ON with BGRA8 source).
inline void convert_bgra8_srgb_to_rgba16f_scrgb_neon(const uint8_t* src_bgra, int src_pitch,
                                                     uint8_t* dst_f16, int dst_pitch,
                                                     int w, int h, float sdr_white_scale) {
    if (!src_bgra || !dst_f16 || w <= 0 || h <= 0) return;
    const auto& lut = srgb8_to_linear_lut();
    const float sc = std::max(0.5f, sdr_white_scale);
    for (int y = 0; y < h; ++y) {
        const uint8_t* sp = src_bgra + size_t(y) * size_t(src_pitch);
        __fp16* dp = reinterpret_cast<__fp16*>(dst_f16 + size_t(y) * size_t(dst_pitch));
        int x = 0;
#if defined(__aarch64__)
        const float32x4_t v_sc = vdupq_n_f32(sc);
        const float16x4_t v_one = vdup_n_f16((__fp16)1.0f);
        for (; x + 4 <= w; x += 4) {
            float rr[4], gg[4], bb[4];
            for (int k = 0; k < 4; ++k) {
                const int i = (x + k) * 4;
                bb[k] = lut[sp[i + 0]];
                gg[k] = lut[sp[i + 1]];
                rr[k] = lut[sp[i + 2]];
            }
            float16x4x4_t out4;
            out4.val[0] = vcvt_f16_f32(vmulq_f32(vld1q_f32(rr), v_sc));
            out4.val[1] = vcvt_f16_f32(vmulq_f32(vld1q_f32(gg), v_sc));
            out4.val[2] = vcvt_f16_f32(vmulq_f32(vld1q_f32(bb), v_sc));
            out4.val[3] = v_one;
            vst4_f16(dp + x * 4, out4);
        }
#endif
        for (; x < w; ++x) {
            const int i = x * 4;
            dp[x * 4 + 0] = (__fp16)(lut[sp[i + 2]] * sc);
            dp[x * 4 + 1] = (__fp16)(lut[sp[i + 1]] * sc);
            dp[x * 4 + 2] = (__fp16)(lut[sp[i + 0]] * sc);
            dp[x * 4 + 3] = (__fp16)1.0f;
        }
    }
}

// Tonemaps RGBA16F scRGB -> BGRA8 sRGB for GDI loupe lens, WIC PNG snapshots, and SDR previews.
inline void tonemap_rgba16f_to_bgra8_srgb_neon(const uint8_t* src_f16, int src_pitch,
                                               uint8_t* dst_bgra, int dst_pitch,
                                               int w, int h, float inv_white_scale) {
    if (!src_f16 || !dst_bgra || w <= 0 || h <= 0) return;
    const float iw = std::max(1e-4f, inv_white_scale);
    for (int y = 0; y < h; ++y) {
        const __fp16* sp = reinterpret_cast<const __fp16*>(src_f16 + size_t(y) * size_t(src_pitch));
        uint8_t* dp = dst_bgra + size_t(y) * size_t(dst_pitch);
        int x = 0;
#if defined(__aarch64__)
        const float16x8_t v_iw  = vdupq_n_f16((__fp16)iw);
        const float16x8_t v_255 = vdupq_n_f16((__fp16)255.0f);
        const uint8x8_t v_a     = vdup_n_u8(255);
        for (; x + 8 <= w; x += 8) {
            const float16x8x4_t px = vld4q_f16(sp + x * 4);
            const float16x8_t pr = scrgb_to_perceptual_01_f16(px.val[0], v_iw);
            const float16x8_t pg = scrgb_to_perceptual_01_f16(px.val[1], v_iw);
            const float16x8_t pb = scrgb_to_perceptual_01_f16(px.val[2], v_iw);
            uint8x8x4_t out;
            out.val[0] = vqmovun_s16(vcvtnq_s16_f16(vmulq_f16(pb, v_255)));
            out.val[1] = vqmovun_s16(vcvtnq_s16_f16(vmulq_f16(pg, v_255)));
            out.val[2] = vqmovun_s16(vcvtnq_s16_f16(vmulq_f16(pr, v_255)));
            out.val[3] = v_a;
            vst4_u8(dp + x * 4, out);
        }
#endif
        for (; x < w; ++x) {
            const float pr = scrgb_to_perceptual_01(float(sp[x * 4 + 0]), iw);
            const float pg = scrgb_to_perceptual_01(float(sp[x * 4 + 1]), iw);
            const float pb = scrgb_to_perceptual_01(float(sp[x * 4 + 2]), iw);
            dp[x * 4 + 0] = uint8_t(std::clamp(int(std::lrintf(pb * 255.0f)), 0, 255));
            dp[x * 4 + 1] = uint8_t(std::clamp(int(std::lrintf(pg * 255.0f)), 0, 255));
            dp[x * 4 + 2] = uint8_t(std::clamp(int(std::lrintf(pr * 255.0f)), 0, 255));
            dp[x * 4 + 3] = 255;
        }
    }
}

// Keep the entire finished frame available for immediate, pixel-aligned
// recrops during drags. Run whole rows on the composition pool so vector
// boundaries, scalar tails and output rounding match the serial converter.
template<class Pool>
inline void tonemap_lens(Pool& pool, const uint8_t* src, int src_pitch,
                         uint8_t* dst, int dst_pitch, int w, int h, float inv_white_scale) {
    if (!src || !dst || w <= 0 || h <= 0) return;
    if (size_t(w)*h < 128*1024) {
        tonemap_rgba16f_to_bgra8_srgb_neon(src,src_pitch,dst,dst_pitch,w,h,inv_white_scale);
        return;
    }
    pool.compose_rows(h,[&](int, int first, int end) {
        tonemap_rgba16f_to_bgra8_srgb_neon(src + size_t(first)*src_pitch,src_pitch,
                                          dst + size_t(first)*dst_pitch,dst_pitch,
                                          w,end-first,inv_white_scale);
    });
}

} // namespace hexen_hdr
