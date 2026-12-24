#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <ctime>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <bcrypt.h>
#include <fstream>
#endif

namespace hexen::sync {

struct SyncSelfCheckEntry {
    bool passed = false;
    double worst_rms = 0.0;
    double worst_max = 0.0;
    std::string checked_utc;
    std::string detail;
};

inline std::string make_selfcheck_key(const std::string& driver_ver,
                                      const std::string& build_id,
                                      const std::string& preset_id) {
    auto norm = [](const std::string& s) -> std::string {
        return s.empty() ? std::string("-") : s;
    };
    return norm(driver_ver) + "|" + norm(build_id) + "|" + norm(preset_id);
}

class SyncSelfCheckCache {
public:
    static constexpr double kRmsLimit = 0.0005;
    static constexpr double kMaxLimit = 0.01;
    static constexpr double kSdrRmsLimit = 1.0 / 255.0;
    static constexpr double kSdrMaxLimit = 4.0 / 255.0;
    static constexpr int kFrames = 6;

    std::map<std::string, SyncSelfCheckEntry> entries;

    static bool metrics_pass(double worst_rms, double worst_max) {
        return std::isfinite(worst_rms) && std::isfinite(worst_max) &&
               worst_rms >= 0.0 && worst_max >= 0.0 &&
               worst_rms <= kRmsLimit && worst_max <= kMaxLimit;
    }

    static bool sdr_metrics_pass(double worst_rms, double worst_max) {
        return std::isfinite(worst_rms) && std::isfinite(worst_max) &&
               worst_rms >= 0.0 && worst_max >= 0.0 &&
               worst_rms <= kSdrRmsLimit && worst_max <= kSdrMaxLimit;
    }

    const SyncSelfCheckEntry* find(const std::string& driver_ver,
                                   const std::string& build_id,
                                   const std::string& preset_id) const {
        const auto it = entries.find(make_selfcheck_key(driver_ver, build_id, preset_id));
        return (it == entries.end()) ? nullptr : &it->second;
    }

    bool needs_check(const std::string& driver_ver,
                     const std::string& build_id,
                     const std::string& preset_id) const {
        return find(driver_ver, build_id, preset_id) == nullptr;
    }

    void record(const std::string& driver_ver,
                const std::string& build_id,
                const std::string& preset_id,
                const SyncSelfCheckEntry& entry) {
        entries[make_selfcheck_key(driver_ver, build_id, preset_id)] = entry;
    }

    void clear() { entries.clear(); }
};

// Deterministic 6-frame synthetic FP16 scRGB HDR test generator (linear RGBA floats,
// wrapped pan coordinates to keep luminance bounded across dark/mid/bright/HUD/specular regions).
inline void fill_synthetic_hdr_frame_f32(int frame_idx, int w, int h, std::vector<float>& out_rgba) {
    out_rgba.resize(size_t(w) * size_t(h) * 4u);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const float fx = float((x + frame_idx * 37) % w) / float(w);
            const float fy = float((y + frame_idx * 23) % h) / float(h);
            const bool hud = (y >= 20 && y < 36 && x >= 40 && x < 240);
            const bool peak = ((x / 32 + y / 32 + frame_idx) % 11) == 0;
            float r = 0.08f + 0.65f * fx + (peak ? 1.5f : 0.0f);
            float g = 0.06f + 0.55f * fy + (hud ? 1.1f : 0.0f);
            float b = 0.05f + 0.45f * std::fabs(std::sin(fx * 6.0f + float(frame_idx)));
            if (hud) {
                r = 1.15f;
                g = 1.15f;
                b = 1.15f;
            }
            const size_t idx = (size_t(y) * size_t(w) + size_t(x)) * 4u;
            out_rgba[idx + 0] = r;
            out_rgba[idx + 1] = g;
            out_rgba[idx + 2] = b;
            out_rgba[idx + 3] = 1.0f;
        }
    }
}

inline void fill_synthetic_sdr_frame_bgra8(int frame_idx, int w, int h, std::vector<uint8_t>& out_bgra) {
    out_bgra.resize(size_t(w) * size_t(h) * 4u);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const float fx = float((x + frame_idx * 37) % w) / float(w);
            const float fy = float((y + frame_idx * 23) % h) / float(h);
            const bool hud = (y >= 20 && y < 36 && x >= 40 && x < 240);
            const bool bright_patch = ((x / 32 + y / 32 + frame_idx) % 11) == 0;
            float r = 0.08f + 0.62f * fx + (bright_patch ? 0.24f : 0.0f);
            float g = 0.07f + 0.56f * fy + (bright_patch ? 0.14f : 0.0f);
            float b = 0.06f + 0.48f * std::fabs(std::sin(fx * 6.0f + float(frame_idx)));
            if (hud) {
                r = g = b = 245.0f / 255.0f;
            }
            const auto to_u8 = [](float v) -> uint8_t {
                const int iv = int(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f));
                return uint8_t(std::clamp(iv, 0, 255));
            };
            const size_t idx = (size_t(y) * size_t(w) + size_t(x)) * 4u;
            out_bgra[idx + 0] = to_u8(b);
            out_bgra[idx + 1] = to_u8(g);
            out_bgra[idx + 2] = to_u8(r);
            out_bgra[idx + 3] = 255u;
        }
    }
}

inline std::string utc_now_iso8601() {
    std::time_t now = std::time(nullptr);
    std::tm utc{};
#ifdef _WIN32
    gmtime_s(&utc, &now);
#else
    gmtime_r(&now, &utc);
#endif
    char buf[32]{};
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02dZ",
                  utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday,
                  utc.tm_hour, utc.tm_min, utc.tm_sec);
    return std::string(buf);
}

#ifdef _WIN32
inline std::string compute_exe_build_id() {
    static const std::string cached = []() -> std::string {
        wchar_t path_buf[MAX_PATH * 4]{};
        const DWORD len = GetModuleFileNameW(nullptr, path_buf, DWORD(sizeof(path_buf) / sizeof(path_buf[0])));
        if (len > 0 && len < sizeof(path_buf) / sizeof(path_buf[0])) {
            std::ifstream in(path_buf, std::ios::binary);
            if (in) {
                BCRYPT_ALG_HANDLE alg = nullptr;
                BCRYPT_HASH_HANDLE h = nullptr;
                if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) >= 0) {
                    DWORD obj_len = 0, cb = 0;
                    BCryptGetProperty(alg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&obj_len), sizeof(obj_len), &cb, 0);
                    std::vector<unsigned char> obj(obj_len);
                    unsigned char digest[32]{};
                    if (BCryptCreateHash(alg, &h, obj.data(), obj_len, nullptr, 0, 0) >= 0) {
                        std::vector<unsigned char> chunk(65536);
                        bool ok = true;
                        while (in) {
                            in.read(reinterpret_cast<char*>(chunk.data()), std::streamsize(chunk.size()));
                            const std::streamsize got = in.gcount();
                            if (got > 0 && BCryptHashData(h, chunk.data(), ULONG(got), 0) < 0) {
                                ok = false;
                                break;
                            }
                        }
                        if (ok && BCryptFinishHash(h, digest, sizeof(digest), 0) >= 0) {
                            BCryptDestroyHash(h);
                            BCryptCloseAlgorithmProvider(alg, 0);
                            static constexpr char kHex[] = "0123456789abcdef";
                            std::string out;
                            out.reserve(16);
                            for (int i = 0; i < 8; ++i) {
                                out.push_back(kHex[(digest[i] >> 4) & 0xF]);
                                out.push_back(kHex[digest[i] & 0xF]);
                            }
                            return out;
                        }
                        BCryptDestroyHash(h);
                    }
                    BCryptCloseAlgorithmProvider(alg, 0);
                }
            }
        }
        return std::string(__DATE__ " " __TIME__);
    }();
    return cached;
}
#endif

} // namespace hexen::sync
