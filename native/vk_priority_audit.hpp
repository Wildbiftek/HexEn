#pragma once
// Auditable native Qualcomm Vulkan ICD, queue-family, and global-priority helper.
// Never falls back silently from LOW/HIGH to MEDIUM or selects translation layers.
#include <vulkan/vulkan.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

#include "json.hpp"

namespace hexen::vk_audit {

using Json = nlohmann::json;

inline std::string decode_vk_version(uint32_t v) {
    return std::to_string(VK_API_VERSION_MAJOR(v)) + "." +
           std::to_string(VK_API_VERSION_MINOR(v)) + "." +
           std::to_string(VK_API_VERSION_PATCH(v));
}

inline const char* global_priority_name(VkQueueGlobalPriority p) {
    switch (int(p)) {
        case VK_QUEUE_GLOBAL_PRIORITY_LOW:      return "LOW";
        case VK_QUEUE_GLOBAL_PRIORITY_MEDIUM:   return "MEDIUM";
        case VK_QUEUE_GLOBAL_PRIORITY_HIGH:     return "HIGH";
        case VK_QUEUE_GLOBAL_PRIORITY_REALTIME: return "REALTIME";
        default: return "UNKNOWN";
    }
}

inline const char* vk_result_name(VkResult r) {
    switch (int(r)) {
        case VK_SUCCESS:                       return "VK_SUCCESS";
        case VK_ERROR_OUT_OF_HOST_MEMORY:      return "VK_ERROR_OUT_OF_HOST_MEMORY";
        case VK_ERROR_OUT_OF_DEVICE_MEMORY:    return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
        case VK_ERROR_INITIALIZATION_FAILED:   return "VK_ERROR_INITIALIZATION_FAILED";
        case VK_ERROR_EXTENSION_NOT_PRESENT:   return "VK_ERROR_EXTENSION_NOT_PRESENT";
        case VK_ERROR_FEATURE_NOT_PRESENT:     return "VK_ERROR_FEATURE_NOT_PRESENT";
        case VK_ERROR_FORMAT_NOT_SUPPORTED:    return "VK_ERROR_FORMAT_NOT_SUPPORTED";
        case VK_ERROR_NOT_PERMITTED:           return "VK_ERROR_NOT_PERMITTED";
        case VK_ERROR_TOO_MANY_OBJECTS:        return "VK_ERROR_TOO_MANY_OBJECTS";
        case VK_ERROR_DEVICE_LOST:             return "VK_ERROR_DEVICE_LOST";
        default: return "VK_ERROR_OTHER";
    }
}

inline std::vector<std::string> queue_flag_names(VkQueueFlags flags) {
    std::vector<std::string> out;
    if (flags & VK_QUEUE_GRAPHICS_BIT) out.emplace_back("GRAPHICS");
    if (flags & VK_QUEUE_COMPUTE_BIT) out.emplace_back("COMPUTE");
    if (flags & VK_QUEUE_TRANSFER_BIT) out.emplace_back("TRANSFER");
    if (flags & VK_QUEUE_SPARSE_BINDING_BIT) out.emplace_back("SPARSE_BINDING");
    if (flags & VK_QUEUE_PROTECTED_BIT) out.emplace_back("PROTECTED");
#ifdef VK_QUEUE_VIDEO_DECODE_BIT_KHR
    if (flags & VK_QUEUE_VIDEO_DECODE_BIT_KHR) out.emplace_back("VIDEO_DECODE");
#endif
#ifdef VK_QUEUE_OPTICAL_FLOW_BIT_NV
    if (flags & VK_QUEUE_OPTICAL_FLOW_BIT_NV) out.emplace_back("OPTICAL_FLOW");
#endif
    return out;
}

struct PriorityRequest {
    std::string label;
    VkQueueGlobalPriority raw = VK_QUEUE_GLOBAL_PRIORITY_MEDIUM;
    bool explicit_global = false;
};

inline PriorityRequest parse_global_priority(const std::string& raw_arg) {
    std::string s;
    s.reserve(raw_arg.size());
    for (unsigned char ch : raw_arg) s.push_back(char(std::tolower(ch)));
    if (s == "realtime" || s == "vk-realtime" || s == "vk_queue_global_priority_realtime") {
        throw std::runtime_error("REALTIME global priority is prohibited");
    }
    if (s == "default" || s == "vk-default" || s == "implicit" || s == "implicit-default") {
        return {"default", VK_QUEUE_GLOBAL_PRIORITY_MEDIUM, false};
    }
    if (s == "low" || s == "vk-low" || s == "vk_low") {
        return {"low", VK_QUEUE_GLOBAL_PRIORITY_LOW, true};
    }
    if (s == "medium" || s == "med" || s == "vk-medium" || s == "vk_medium" || s == "normal") {
        return {"medium", VK_QUEUE_GLOBAL_PRIORITY_MEDIUM, true};
    }
    if (s == "high" || s == "vk-high" || s == "vk_high") {
        return {"high", VK_QUEUE_GLOBAL_PRIORITY_HIGH, true};
    }
    throw std::runtime_error("Unsupported Vulkan global priority: " + raw_arg);
}

inline bool is_translation_layer_name(const char* dev_name, const char* drv_name) {
    if (drv_name && std::strstr(drv_name, "Dozen") != nullptr) return true;
    if (dev_name && std::strstr(dev_name, "Microsoft Direct3D12") != nullptr) return true;
    return false;
}

struct SelectedDevice {
    VkPhysicalDevice pd = VK_NULL_HANDLE;
    uint32_t api_version = 0;
    double timestamp_period_ns = 0.0;
    Json icd_json;
};

inline SelectedDevice select_native_qualcomm_device(
    VkInstance instance,
    PFN_vkGetInstanceProcAddr get_proc,
    const uint8_t* expected_luid_8b = nullptr) {
    auto pEnum = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(get_proc(instance, "vkEnumeratePhysicalDevices"));
    auto pProps2 = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(get_proc(instance, "vkGetPhysicalDeviceProperties2"));
    if (!pEnum || !pProps2) throw std::runtime_error("Missing Vulkan device enumeration entry points");

    uint32_t n = 0;
    if (pEnum(instance, &n, nullptr) != VK_SUCCESS || n == 0) {
        throw std::runtime_error("No Vulkan physical devices enumerated");
    }
    std::vector<VkPhysicalDevice> pds(n);
    if (pEnum(instance, &n, pds.data()) != VK_SUCCESS) {
        throw std::runtime_error("vkEnumeratePhysicalDevices failed");
    }

    SelectedDevice selected;
    Json rejected = Json::array();

    for (auto d : pds) {
        VkPhysicalDeviceIDProperties ident{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
        VkPhysicalDeviceDriverProperties drv{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES, &ident};
        VkPhysicalDeviceProperties2 prop2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &drv};
        pProps2(d, &prop2);

        const bool trans = is_translation_layer_name(prop2.properties.deviceName, drv.driverName);
        const bool luid_ok = !expected_luid_8b ||
                             (ident.deviceLUIDValid && std::memcmp(ident.deviceLUID, expected_luid_8b, 8) == 0);
        uint64_t dev_luid = 0;
        if (ident.deviceLUIDValid) std::memcpy(&dev_luid, ident.deviceLUID, 8);

        const std::string icd_kind = trans
            ? "translation_layer"
            : (prop2.properties.vendorID == 0x5143 ? "native_qualcomm" : "other");

        Json entry = {
            {"device_name", prop2.properties.deviceName},
            {"vendor_id", prop2.properties.vendorID},
            {"device_id", prop2.properties.deviceID},
            {"driver_id", int(drv.driverID)},
            {"driver_name", drv.driverName},
            {"driver_info", drv.driverInfo},
            {"driver_version", prop2.properties.driverVersion},
            {"api_version", prop2.properties.apiVersion},
            {"api_decoded", decode_vk_version(prop2.properties.apiVersion)},
            {"luid_valid", bool(ident.deviceLUIDValid)},
            {"luid", dev_luid},
            {"luid_matches_dxgi", luid_ok},
            {"device_uuid", std::vector<uint8_t>(ident.deviceUUID, ident.deviceUUID + VK_UUID_SIZE)},
            {"driver_uuid", std::vector<uint8_t>(ident.driverUUID, ident.driverUUID + VK_UUID_SIZE)},
            {"icd_kind", icd_kind},
        };

        if (!trans && icd_kind == "native_qualcomm" && luid_ok && !selected.pd) {
            selected.pd = d;
            selected.api_version = prop2.properties.apiVersion;
            selected.timestamp_period_ns = double(prop2.properties.limits.timestampPeriod);
            selected.icd_json = entry;
        } else {
            entry["rejection_reason"] = trans
                ? "translation_layer"
                : (icd_kind != "native_qualcomm" ? "non_qualcomm_vendor" : (!luid_ok ? "luid_mismatch" : "duplicate_native"));
            rejected.push_back(entry);
        }
    }

    if (!selected.pd) {
        throw std::runtime_error("Native Qualcomm Vulkan ICD not found on DXGI adapter LUID");
    }
    selected.icd_json["rejected_adapters"] = rejected;
    return selected;
}

inline SelectedDevice select_dozen_diagnostic_device(
    VkInstance instance,
    PFN_vkGetInstanceProcAddr get_proc,
    const uint8_t* expected_luid_8b = nullptr) {
    auto pEnum = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(get_proc(instance, "vkEnumeratePhysicalDevices"));
    auto pProps2 = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(get_proc(instance, "vkGetPhysicalDeviceProperties2"));
    if (!pEnum || !pProps2) throw std::runtime_error("Missing Vulkan device enumeration entry points");

    uint32_t n = 0;
    if (pEnum(instance, &n, nullptr) != VK_SUCCESS || n == 0) {
        throw std::runtime_error("No Vulkan physical devices enumerated");
    }
    std::vector<VkPhysicalDevice> pds(n);
    if (pEnum(instance, &n, pds.data()) != VK_SUCCESS) {
        throw std::runtime_error("vkEnumeratePhysicalDevices failed");
    }

    SelectedDevice selected;
    Json rejected = Json::array();

    for (auto d : pds) {
        VkPhysicalDeviceIDProperties ident{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
        VkPhysicalDeviceDriverProperties drv{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES, &ident};
        VkPhysicalDeviceProperties2 prop2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &drv};
        pProps2(d, &prop2);

        const bool trans = is_translation_layer_name(prop2.properties.deviceName, drv.driverName);
        const bool luid_ok = !expected_luid_8b ||
                             (ident.deviceLUIDValid && std::memcmp(ident.deviceLUID, expected_luid_8b, 8) == 0);
        uint64_t dev_luid = 0;
        if (ident.deviceLUIDValid) std::memcpy(&dev_luid, ident.deviceLUID, 8);
        const std::string icd_kind = trans
            ? "translation_layer"
            : (prop2.properties.vendorID == 0x5143 ? "native_qualcomm" : "other");

        Json entry = {
            {"device_name", prop2.properties.deviceName},
            {"vendor_id", prop2.properties.vendorID},
            {"device_id", prop2.properties.deviceID},
            {"driver_id", int(drv.driverID)},
            {"driver_name", drv.driverName},
            {"driver_info", drv.driverInfo},
            {"driver_version", prop2.properties.driverVersion},
            {"api_version", prop2.properties.apiVersion},
            {"api_decoded", decode_vk_version(prop2.properties.apiVersion)},
            {"luid_valid", bool(ident.deviceLUIDValid)},
            {"luid", dev_luid},
            {"luid_matches_dxgi", luid_ok},
            {"device_uuid", std::vector<uint8_t>(ident.deviceUUID, ident.deviceUUID + VK_UUID_SIZE)},
            {"driver_uuid", std::vector<uint8_t>(ident.driverUUID, ident.driverUUID + VK_UUID_SIZE)},
            {"icd_kind", icd_kind},
            {"diagnostic_dozen", true},
            {"installable", false},
        };

        if (trans && luid_ok && !selected.pd) {
            selected.pd = d;
            selected.api_version = prop2.properties.apiVersion;
            selected.timestamp_period_ns = double(prop2.properties.limits.timestampPeriod);
            selected.icd_json = entry;
        } else {
            entry["rejection_reason"] = !trans ? "not_translation_layer" : (!luid_ok ? "luid_mismatch" : "duplicate_dozen");
            rejected.push_back(entry);
        }
    }

    if (!selected.pd) {
        throw std::runtime_error("Dozen Vulkan diagnostic ICD not found on DXGI adapter LUID");
    }
    selected.icd_json["rejected_adapters"] = rejected;
    return selected;
}

struct FamilySelection {
    uint32_t selected_family = UINT32_MAX;
    bool exact_compute_transfer_no_gfx = false;
    VkQueueFlags selected_flags = 0;
    VkQueueFlags extra_flags = 0;
    uint32_t queue_count = 0;
    uint32_t timestamp_valid_bits = 0;
    bool has_global_priority_query = false;
    bool has_khr_global_priority = false;
    bool has_ext_global_priority = false;
    std::vector<int> supported_priorities_raw;
    std::vector<std::string> supported_priorities;
    Json families_json = Json::array();
};

inline FamilySelection enumerate_and_select_family(
    VkInstance instance,
    PFN_vkGetInstanceProcAddr get_proc,
    VkPhysicalDevice pd,
    uint32_t dev_api_version,
    bool want_compute_only) {
    auto pQFP = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(
        get_proc(instance, "vkGetPhysicalDeviceQueueFamilyProperties"));
    auto pQFP2 = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties2>(
        get_proc(instance, "vkGetPhysicalDeviceQueueFamilyProperties2"));
    auto pFeat2 = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(
        get_proc(instance, "vkGetPhysicalDeviceFeatures2"));
    auto pExt = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(
        get_proc(instance, "vkEnumerateDeviceExtensionProperties"));
    if (!pQFP || !pExt) throw std::runtime_error("Missing Vulkan queue/extension query functions");

    uint32_t ext_n = 0;
    if (pExt(pd, nullptr, &ext_n, nullptr) != VK_SUCCESS) throw std::runtime_error("Extension count failed");
    std::vector<VkExtensionProperties> exts(ext_n);
    if (pExt(pd, nullptr, &ext_n, exts.data()) != VK_SUCCESS) throw std::runtime_error("Extension enum failed");
    auto has_ext = [&](const char* k) {
        return std::any_of(exts.begin(), exts.end(), [&](const auto& e) { return std::strcmp(e.extensionName, k) == 0; });
    };

    FamilySelection fs;
    fs.has_khr_global_priority = has_ext("VK_KHR_global_priority");
    fs.has_ext_global_priority = has_ext("VK_EXT_global_priority");
    const bool has_gp_any = (dev_api_version >= VK_API_VERSION_1_4) ||
                            fs.has_khr_global_priority ||
                            fs.has_ext_global_priority ||
                            has_ext("VK_EXT_global_priority_query");

    if (pFeat2 && has_gp_any) {
        VkPhysicalDeviceGlobalPriorityQueryFeatures gp_feat{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GLOBAL_PRIORITY_QUERY_FEATURES};
        VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &gp_feat};
        pFeat2(pd, &f2);
        fs.has_global_priority_query = bool(gp_feat.globalPriorityQuery);
    }

    uint32_t qn = 0;
    pQFP(pd, &qn, nullptr);
    if (qn == 0) throw std::runtime_error("Physical device exposes zero queue families");
    std::vector<VkQueueFamilyProperties> qps(qn);
    pQFP(pd, &qn, qps.data());

    std::vector<VkQueueFamilyGlobalPriorityProperties> gpp(
        qn, {VK_STRUCTURE_TYPE_QUEUE_FAMILY_GLOBAL_PRIORITY_PROPERTIES});
    std::vector<VkQueueFamilyProperties2> q2(qn, {VK_STRUCTURE_TYPE_QUEUE_FAMILY_PROPERTIES_2});
    if (pQFP2) {
        for (uint32_t i = 0; i < qn; ++i) {
            if (has_gp_any) q2[i].pNext = &gpp[i];
        }
        pQFP2(pd, &qn, q2.data());
    }

    const VkQueueFlags ct_mask = VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT;
    uint32_t fallback_async = UINT32_MAX;

    for (uint32_t i = 0; i < qn; ++i) {
        const auto& qp = pQFP2 ? q2[i].queueFamilyProperties : qps[i];
        const VkQueueFlags flags = qp.queueFlags;
        std::vector<int> praw;
        std::vector<std::string> pnames;
        if (pQFP2 && has_gp_any) {
            for (uint32_t j = 0; j < gpp[i].priorityCount && j < VK_MAX_GLOBAL_PRIORITY_SIZE; ++j) {
                praw.push_back(int(gpp[i].priorities[j]));
                pnames.emplace_back(global_priority_name(gpp[i].priorities[j]));
            }
        }
        const bool is_exact_ct_no_gfx = !(flags & VK_QUEUE_GRAPHICS_BIT) && ((flags & ct_mask) == ct_mask) &&
                                        ((flags & ~ct_mask) == 0);
        const bool is_no_gfx_compute = !(flags & VK_QUEUE_GRAPHICS_BIT) && (flags & VK_QUEUE_COMPUTE_BIT);
        fs.families_json.push_back({
            {"family", i},
            {"flags", flags},
            {"flag_names", queue_flag_names(flags)},
            {"queue_count", qp.queueCount},
            {"timestamp_valid_bits", qp.timestampValidBits},
            {"exact_compute_transfer_no_gfx", is_exact_ct_no_gfx},
            {"extra_flags_beyond_compute_transfer", (flags & VK_QUEUE_COMPUTE_BIT) && !(flags & VK_QUEUE_GRAPHICS_BIT) ? (flags & ~ct_mask) : 0},
            {"supported_priorities_raw", praw},
            {"supported_priorities", pnames},
        });

        if (want_compute_only) {
            if (is_exact_ct_no_gfx && fs.selected_family == UINT32_MAX) {
                fs.selected_family = i;
                fs.exact_compute_transfer_no_gfx = true;
            } else if (is_no_gfx_compute && fallback_async == UINT32_MAX) {
                fallback_async = i;
            }
        } else {
            if ((flags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) == (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT) &&
                fs.selected_family == UINT32_MAX) {
                fs.selected_family = i;
            }
        }
    }

    if (want_compute_only && fs.selected_family == UINT32_MAX && fallback_async != UINT32_MAX) {
        fs.selected_family = fallback_async;
        fs.exact_compute_transfer_no_gfx = false;
    }
    if (fs.selected_family == UINT32_MAX) {
        throw std::runtime_error(want_compute_only ? "No compute-only Vulkan queue family available"
                                                   : "No graphics+compute Vulkan queue family available");
    }

    const auto& sel = fs.families_json[fs.selected_family];
    fs.selected_flags = sel["flags"].get<VkQueueFlags>();
    fs.extra_flags = want_compute_only ? (fs.selected_flags & ~ct_mask) : 0;
    fs.queue_count = sel["queue_count"].get<uint32_t>();
    fs.timestamp_valid_bits = sel["timestamp_valid_bits"].get<uint32_t>();
    fs.supported_priorities_raw = sel["supported_priorities_raw"].get<std::vector<int>>();
    fs.supported_priorities = sel["supported_priorities"].get<std::vector<std::string>>();
    return fs;
}

struct PriorityChainState {
    PriorityRequest req;
    float local_priority = 0.5f;
    bool advertised_supported = false;
    std::string priority_route = "implicit_default";
    VkDeviceQueueGlobalPriorityCreateInfo gpci{
        VK_STRUCTURE_TYPE_DEVICE_QUEUE_GLOBAL_PRIORITY_CREATE_INFO, nullptr, VK_QUEUE_GLOBAL_PRIORITY_MEDIUM};
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};

    void append_device_extensions(uint32_t dev_api_version, const FamilySelection& fs, std::vector<const char*>& out_exts) {
        if (!req.explicit_global) {
            priority_route = "implicit_default";
            advertised_supported = true;
            return;
        }
        advertised_supported = std::find(fs.supported_priorities_raw.begin(),
                                         fs.supported_priorities_raw.end(),
                                         int(req.raw)) != fs.supported_priorities_raw.end();
        if (dev_api_version >= VK_API_VERSION_1_4) {
            priority_route = "core_1_4";
        } else if (fs.has_khr_global_priority) {
            priority_route = "VK_KHR_global_priority";
            out_exts.push_back("VK_KHR_global_priority");
        } else if (fs.has_ext_global_priority) {
            priority_route = "VK_EXT_global_priority";
            out_exts.push_back("VK_EXT_global_priority");
        } else {
            priority_route = "unavailable";
        }
    }

    void prepare_queue(const FamilySelection& fs, uint32_t queue_count = 1) {
        qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        qci.queueFamilyIndex = fs.selected_family;
        qci.queueCount = queue_count;
        qci.pQueuePriorities = &local_priority;
        if (req.explicit_global) {
            gpci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_GLOBAL_PRIORITY_CREATE_INFO, nullptr, req.raw};
            qci.pNext = &gpci;
        }
    }

    Json build_audit_json(
        const SelectedDevice& dev,
        const FamilySelection& fs,
        bool want_compute_only,
        uint32_t selected_queue_index,
        VkResult create_result) const {
        const std::string status = (create_result == VK_SUCCESS)
            ? (req.explicit_global && priority_route == "unavailable" ? "unsupported" : "ok")
            : (create_result == VK_ERROR_NOT_PERMITTED ? "denied"
               : ((create_result == VK_ERROR_FEATURE_NOT_PRESENT || create_result == VK_ERROR_EXTENSION_NOT_PRESENT)
                  ? "unsupported" : "failed"));
        const bool lpac_cand = want_compute_only && req.explicit_global &&
                               req.raw == VK_QUEUE_GLOBAL_PRIORITY_LOW &&
                               fs.exact_compute_transfer_no_gfx &&
                               create_result == VK_SUCCESS;
        return {
            {"icd", dev.icd_json},
            {"families", fs.families_json},
            {"selected_family", fs.selected_family},
            {"selected_queue_index", selected_queue_index},
            {"selected_flags", fs.selected_flags},
            {"selected_flag_names", queue_flag_names(fs.selected_flags)},
            {"want_compute_only", want_compute_only},
            {"exact_compute_transfer_no_gfx", fs.exact_compute_transfer_no_gfx},
            {"extra_flags", fs.extra_flags},
            {"timestamp_valid_bits", fs.timestamp_valid_bits},
            {"global_priority_query_supported", fs.has_global_priority_query},
            {"requested_priority", req.label},
            {"requested_priority_raw", req.explicit_global ? int(req.raw) : -1},
            {"explicit_global_priority", req.explicit_global},
            {"local_priority", local_priority},
            {"advertised_supported", advertised_supported},
            {"supported_priorities", fs.supported_priorities},
            {"supported_priorities_raw", fs.supported_priorities_raw},
            {"priority_route", priority_route},
            {"vk_result", int(create_result)},
            {"vk_result_name", vk_result_name(create_result)},
            {"status", status},
            {"lpac_candidate", lpac_cand},
        };
    }
};

} // namespace hexen::vk_audit
