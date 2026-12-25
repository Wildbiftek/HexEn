#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <map>
#include <string>

namespace hexen::vk_check {

struct VkSelfCheckEntry {
    bool passed = false;
    bool auto_eligible = false;
    bool hdr_ok = false;
    bool sdr_ok = false;
    bool degraded_ok = false;
    bool ion_coherent = false;
    double hdr_max_err = 0.0;
    double sdr_max_err = 0.0;
    double degraded_max_err = 0.0;
    uint32_t htp_arch = 0;
    uint32_t nonfinite = 0;
    std::string device_name;
    std::string checked_utc;
    std::string detail;
};

inline std::string make_vk_selfcheck_key(const std::string& driver_ver,
                                         const std::string& build_id,
                                         uint32_t htp_arch) {
    auto norm = [](const std::string& s) -> std::string {
        return s.empty() ? std::string("-") : s;
    };
    return norm(driver_ver) + "|" + norm(build_id) + "|v" + std::to_string(htp_arch);
}

// Cached offscreen Vulkan 1.4 Apex driver self-check policy:
// Keyed by (gpu_driver, build_id, htp_arch) so driver updates or new builds re-verify
// HDR FP16 shared-handle import, SDR BGRA8->RGBA8 shared-handle import, degraded-extension
// fallback (with optional VK_QCOM_* extensions disabled), and Snapdragon X (V73 / X1-85) gating.
class VkSelfCheckCache {
public:
    static constexpr double kHdrIdentityLimit = 0.002;
    static constexpr double kSdrIdentityLimit = 2.0 / 255.0;

    std::map<std::string, VkSelfCheckEntry> entries;

    static bool evaluate_entry(VkSelfCheckEntry& e) {
        const bool fin_ok = (e.nonfinite == 0);
        e.hdr_ok = fin_ok && std::isfinite(e.hdr_max_err) && e.hdr_max_err >= 0.0 && e.hdr_max_err <= kHdrIdentityLimit;
        e.sdr_ok = fin_ok && std::isfinite(e.sdr_max_err) && e.sdr_max_err >= 0.0 && e.sdr_max_err <= kSdrIdentityLimit;
        e.degraded_ok = fin_ok && std::isfinite(e.degraded_max_err) && e.degraded_max_err >= 0.0 &&
                        e.degraded_max_err <= kHdrIdentityLimit;
        e.passed = e.hdr_ok && e.sdr_ok && e.degraded_ok;
        // Snapdragon X (Hexagon V73 / X1-85) requires explicit manual validation before Auto eligibility
        // unless driver/silicon passes all three offscreen checks on V81+ (X2-90).
        e.auto_eligible = e.passed && (e.htp_arch >= 81u);
        return e.passed;
    }

    const VkSelfCheckEntry* find(const std::string& driver_ver,
                                 const std::string& build_id,
                                 uint32_t htp_arch) const {
        const auto it = entries.find(make_vk_selfcheck_key(driver_ver, build_id, htp_arch));
        return (it == entries.end()) ? nullptr : &it->second;
    }

    bool needs_check(const std::string& driver_ver,
                     const std::string& build_id,
                     uint32_t htp_arch) const {
        return find(driver_ver, build_id, htp_arch) == nullptr;
    }

    void record(const std::string& driver_ver,
                const std::string& build_id,
                uint32_t htp_arch,
                VkSelfCheckEntry entry) {
        entry.htp_arch = htp_arch;
        evaluate_entry(entry);
        entries[make_vk_selfcheck_key(driver_ver, build_id, htp_arch)] = std::move(entry);
    }

    void clear() { entries.clear(); }
};

}  // namespace hexen::vk_check
