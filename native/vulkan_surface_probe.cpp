// Optional Windows Vulkan WSI, preemption/global priority, QCOM extension, and host-memory capability check. No capture or swapchain.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define VK_NO_PROTOTYPES
#define VK_USE_PLATFORM_WIN32_KHR
#include <windows.h>
#include <vulkan/vulkan.h>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>
#include "json.hpp"

using Json = nlohmann::json;

namespace {

void check(VkResult status) {
    if (status != VK_SUCCESS)
        throw std::runtime_error("VkResult " + std::to_string(int(status)));
}

std::string decode_vk_version(uint32_t v) {
    return std::to_string(VK_API_VERSION_MAJOR(v)) + "." +
           std::to_string(VK_API_VERSION_MINOR(v)) + "." +
           std::to_string(VK_API_VERSION_PATCH(v));
}

const char* global_priority_name(VkQueueGlobalPriority p) {
    switch (int(p)) {
        case VK_QUEUE_GLOBAL_PRIORITY_LOW:      return "LOW";
        case VK_QUEUE_GLOBAL_PRIORITY_MEDIUM:   return "MEDIUM";
        case VK_QUEUE_GLOBAL_PRIORITY_HIGH:     return "HIGH";
        case VK_QUEUE_GLOBAL_PRIORITY_REALTIME: return "REALTIME";
        default: return "UNKNOWN";
    }
}

const char* time_domain_name(VkTimeDomainKHR td) {
    switch (int(td)) {
        case VK_TIME_DOMAIN_DEVICE_KHR:                    return "DEVICE";
        case VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR:           return "CLOCK_MONOTONIC";
        case VK_TIME_DOMAIN_CLOCK_MONOTONIC_RAW_KHR:       return "CLOCK_MONOTONIC_RAW";
        case VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR: return "QUERY_PERFORMANCE_COUNTER";
#ifdef VK_TIME_DOMAIN_PRESENT_STAGE_LOCAL_EXT
        case VK_TIME_DOMAIN_PRESENT_STAGE_LOCAL_EXT:       return "PRESENT_STAGE_LOCAL";
#endif
#ifdef VK_TIME_DOMAIN_SWAPCHAIN_LOCAL_EXT
        case VK_TIME_DOMAIN_SWAPCHAIN_LOCAL_EXT:           return "SWAPCHAIN_LOCAL";
#endif
        default: return "OTHER";
    }
}

const char* vk_result_name(VkResult r) {
    switch (int(r)) {
        case VK_SUCCESS:                       return "VK_SUCCESS";
        case VK_ERROR_INITIALIZATION_FAILED:   return "VK_ERROR_INITIALIZATION_FAILED";
        case VK_ERROR_EXTENSION_NOT_PRESENT:   return "VK_ERROR_EXTENSION_NOT_PRESENT";
        case VK_ERROR_FEATURE_NOT_PRESENT:     return "VK_ERROR_FEATURE_NOT_PRESENT";
        case VK_ERROR_NOT_PERMITTED:           return "VK_ERROR_NOT_PERMITTED";
        case VK_ERROR_TOO_MANY_OBJECTS:        return "VK_ERROR_TOO_MANY_OBJECTS";
        default: return "VK_ERROR_OTHER";
    }
}

} // namespace

int main() try {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    auto dll = LoadLibraryExW(L"vulkan-1.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!dll)
        throw std::runtime_error("No native Vulkan loader");
    auto get = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(dll, "vkGetInstanceProcAddr"));
    if (!get)
        throw std::runtime_error("Missing Vulkan loader entry point");
    VkInstance instance = VK_NULL_HANDLE;
#define PROC(fn)                                                                                             \
    auto fn = reinterpret_cast<PFN_##fn>(get(instance, #fn));                                                \
    if (!fn)                                                                                                 \
    throw std::runtime_error(#fn)
#define OPT_PROC(fn) auto fn = reinterpret_cast<PFN_##fn>(get(instance, #fn))

    PROC(vkEnumerateInstanceExtensionProperties);
    PROC(vkCreateInstance);
    uint32_t n = 0;
    check(vkEnumerateInstanceExtensionProperties(nullptr, &n, nullptr));
    std::vector<VkExtensionProperties> extensions(n);
    check(vkEnumerateInstanceExtensionProperties(nullptr, &n, extensions.data()));
    auto has = [&](const char* key) {
        return std::any_of(extensions.begin(), extensions.end(),
                           [&](const auto& e) { return !std::strcmp(e.extensionName, key); });
    };
    std::vector<const char*> enabled = {"VK_KHR_surface", "VK_KHR_win32_surface"};
    if (has("VK_EXT_swapchain_colorspace"))
        enabled.push_back("VK_EXT_swapchain_colorspace");
    if (has("VK_KHR_get_physical_device_properties2"))
        enabled.push_back("VK_KHR_get_physical_device_properties2");
    if (has("VK_KHR_external_memory_capabilities"))
        enabled.push_back("VK_KHR_external_memory_capabilities");
    if (has("VK_KHR_external_semaphore_capabilities"))
        enabled.push_back("VK_KHR_external_semaphore_capabilities");
    if (has("VK_KHR_external_fence_capabilities"))
        enabled.push_back("VK_KHR_external_fence_capabilities");

    VkInstanceCreateInfo ci{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    auto version = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(get(nullptr, "vkEnumerateInstanceVersion"));
    uint32_t loader = VK_API_VERSION_1_0;
    if (version) check(version(&loader));
    app.apiVersion = std::min(loader, uint32_t(VK_API_VERSION_1_4));
    ci.pApplicationInfo = &app;
    ci.enabledExtensionCount = uint32_t(enabled.size());
    ci.ppEnabledExtensionNames = enabled.data();
    check(vkCreateInstance(&ci, nullptr, &instance));
    PROC(vkDestroyInstance);
    PROC(vkCreateWin32SurfaceKHR);
    PROC(vkDestroySurfaceKHR);
    PROC(vkEnumeratePhysicalDevices);
    PROC(vkGetPhysicalDeviceProperties);
    PROC(vkGetPhysicalDeviceSurfaceCapabilitiesKHR);
    PROC(vkGetPhysicalDeviceSurfaceFormatsKHR);
    PROC(vkGetPhysicalDeviceSurfaceSupportKHR);
    PROC(vkGetPhysicalDeviceQueueFamilyProperties);
    PROC(vkEnumerateDeviceExtensionProperties);
    PROC(vkCreateDevice);
    PROC(vkGetDeviceProcAddr);
    OPT_PROC(vkGetPhysicalDeviceProperties2);
    OPT_PROC(vkGetPhysicalDeviceFeatures2);
    OPT_PROC(vkGetPhysicalDeviceQueueFamilyProperties2);
    OPT_PROC(vkGetPhysicalDeviceMemoryProperties);
    OPT_PROC(vkGetPhysicalDeviceMemoryProperties2);
    OPT_PROC(vkGetPhysicalDeviceCalibrateableTimeDomainsKHR);
    OPT_PROC(vkGetPhysicalDeviceCalibrateableTimeDomainsEXT);

    VkWin32SurfaceCreateInfoKHR w{VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR};
    w.hinstance = GetModuleHandleW(nullptr);
    w.hwnd = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_NOREDIRECTIONBITMAP, L"STATIC",
                             L"HexEn WSI probe", WS_POPUP, 0, 0, GetSystemMetrics(SM_CXSCREEN),
                             GetSystemMetrics(SM_CYSCREEN), nullptr, nullptr, w.hinstance, nullptr);
    if (!w.hwnd)
        throw std::runtime_error("No Win32 surface window");
    VkSurfaceKHR surface{};
    check(vkCreateWin32SurfaceKHR(instance, &w, nullptr, &surface));
    check(vkEnumeratePhysicalDevices(instance, &n, nullptr));
    std::vector<VkPhysicalDevice> devices(n);
    check(vkEnumeratePhysicalDevices(instance, &n, devices.data()));
    Json result = Json::array();

    static const char* kProbeExts[] = {
        "VK_NV_optical_flow",
        "VK_QCOM_image_processing",
        "VK_QCOM_image_processing2",
        "VK_QCOM_image_processing3",
        "VK_QCOM_tile_memory_heap",
        "VK_KHR_external_memory_win32",
        "VK_KHR_external_semaphore_win32",
        "VK_KHR_external_fence_win32",
        "VK_KHR_timeline_semaphore",
        "VK_KHR_global_priority",
        "VK_EXT_global_priority",
        "VK_EXT_global_priority_query",
        "VK_EXT_external_memory_host",
        "VK_KHR_present_wait",
        "VK_KHR_present_id",
        "VK_KHR_calibrated_timestamps",
        "VK_EXT_calibrated_timestamps",
    };

    for (auto dev : devices) {
        VkPhysicalDeviceProperties properties{};
        vkGetPhysicalDeviceProperties(dev, &properties);
        vkGetPhysicalDeviceQueueFamilyProperties(dev, &n, nullptr);
        bool supported = false;
        for (uint32_t i = 0; i < n; ++i) {
            VkBool32 ok = 0;
            check(vkGetPhysicalDeviceSurfaceSupportKHR(dev, i, surface, &ok));
            supported |= bool(ok);
        }

        const std::string dev_name = properties.deviceName;
        const std::string icd_kind = (properties.vendorID == 0x5143) ? "native_qualcomm"
            : (dev_name.find("Microsoft Direct3D12") != std::string::npos ? "translation_layer" : "other");

        Json info = {
            {"name", dev_name},
            {"icd_kind", icd_kind},
            {"present", supported},
            {"vendor", properties.vendorID},
            {"device", properties.deviceID},
            {"loader", loader},
            {"loader_decoded", decode_vk_version(loader)},
            {"driver", properties.driverVersion},
            {"api", properties.apiVersion},
            {"api_decoded", decode_vk_version(properties.apiVersion)},
        };

        uint32_t count = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(dev, &count, nullptr);
        std::vector<VkQueueFamilyProperties> queues(count);
        vkGetPhysicalDeviceQueueFamilyProperties(dev, &count, queues.data());
        for (auto& q : queues) {
            info["queues"].push_back({
                {"flags", q.queueFlags},
                {"count", q.queueCount},
                {"timestamp_bits", q.timestampValidBits},
            });
        }

        check(vkEnumerateDeviceExtensionProperties(dev, nullptr, &n, nullptr));
        extensions.resize(n);
        check(vkEnumerateDeviceExtensionProperties(dev, nullptr, &n, extensions.data()));
        for (auto key : kProbeExts)
            info["advertised"][key] = has(key);

        if (app.apiVersion >= VK_API_VERSION_1_1 && properties.apiVersion >= VK_API_VERSION_1_1 &&
            vkGetPhysicalDeviceProperties2 && vkGetPhysicalDeviceFeatures2) {
            VkPhysicalDeviceIDProperties id{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
            VkPhysicalDeviceDriverProperties drv{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
            VkPhysicalDeviceExternalMemoryHostPropertiesEXT ext_host{
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT};
            VkPhysicalDeviceImageProcessingPropertiesQCOM ip_props{
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_PROCESSING_PROPERTIES_QCOM};
            VkPhysicalDeviceImageProcessing2PropertiesQCOM ip2_props{
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_PROCESSING_2_PROPERTIES_QCOM};
            VkPhysicalDeviceTileMemoryHeapPropertiesQCOM tile_props{
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TILE_MEMORY_HEAP_PROPERTIES_QCOM};

            VkPhysicalDeviceProperties2 p{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
            void** p_next = &p.pNext;
            auto link_prop = [&](auto& s) { *p_next = &s; p_next = &s.pNext; };
            link_prop(id);
            if (properties.apiVersion >= VK_API_VERSION_1_2 || has("VK_KHR_driver_properties"))
                link_prop(drv);
            if (has("VK_EXT_external_memory_host"))
                link_prop(ext_host);
            if (has("VK_QCOM_image_processing"))
                link_prop(ip_props);
            if (has("VK_QCOM_image_processing2"))
                link_prop(ip2_props);
            if (has("VK_QCOM_tile_memory_heap"))
                link_prop(tile_props);
            vkGetPhysicalDeviceProperties2(dev, &p);

            if (id.deviceLUIDValid) {
                uint64_t luid = 0;
                memcpy(&luid, id.deviceLUID, 8);
                info["luid"] = luid;
            }
            info["uuid"] = std::vector<uint8_t>(id.deviceUUID, id.deviceUUID + VK_UUID_SIZE);
            info["driver_properties"] = {
                {"driver_id", int(drv.driverID)},
                {"driver_name", drv.driverName},
                {"driver_info", drv.driverInfo},
                {"driver_uuid", std::vector<uint8_t>(id.driverUUID, id.driverUUID + VK_UUID_SIZE)},
            };

            if (has("VK_EXT_external_memory_host")) {
                info["external_memory_host"] = {
                    {"advertised", true},
                    {"min_imported_host_pointer_alignment", uint64_t(ext_host.minImportedHostPointerAlignment)},
                };
            } else {
                info["external_memory_host"] = {{"advertised", false}, {"min_imported_host_pointer_alignment", 0}};
            }

            // Features query chain
            VkPhysicalDeviceGlobalPriorityQueryFeatures gp_feat{
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GLOBAL_PRIORITY_QUERY_FEATURES};
            VkPhysicalDeviceOpticalFlowFeaturesNV flow{
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_OPTICAL_FLOW_FEATURES_NV};
            VkPhysicalDeviceImageProcessingFeaturesQCOM ip_feat{
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_PROCESSING_FEATURES_QCOM};
            VkPhysicalDeviceImageProcessing2FeaturesQCOM ip2_feat{
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_PROCESSING_2_FEATURES_QCOM};
            VkPhysicalDeviceImageProcessing3FeaturesQCOM ip3_feat{
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_PROCESSING_3_FEATURES_QCOM};
            VkPhysicalDeviceTileMemoryHeapFeaturesQCOM tile_feat{
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TILE_MEMORY_HEAP_FEATURES_QCOM};

            VkPhysicalDeviceFeatures2 f{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
            void** f_next = &f.pNext;
            auto link_feat = [&](auto& s) { *f_next = &s; f_next = &s.pNext; };
            const bool has_gp = properties.apiVersion >= VK_API_VERSION_1_4 ||
                has("VK_KHR_global_priority") || has("VK_EXT_global_priority_query");
            if (has_gp) link_feat(gp_feat);
            if (has("VK_NV_optical_flow")) link_feat(flow);
            if (has("VK_QCOM_image_processing")) link_feat(ip_feat);
            if (has("VK_QCOM_image_processing2")) link_feat(ip2_feat);
            if (has("VK_QCOM_image_processing3")) link_feat(ip3_feat);
            if (has("VK_QCOM_tile_memory_heap")) link_feat(tile_feat);
            vkGetPhysicalDeviceFeatures2(dev, &f);

            if (has("VK_NV_optical_flow")) info["optical_flow"] = bool(flow.opticalFlow);
            if (has("VK_QCOM_image_processing")) {
                info["block_match"] = bool(ip_feat.textureBlockMatch);
                info["qcom_image_processing"] = {
                    {"features", {
                        {"texture_sample_weighted", bool(ip_feat.textureSampleWeighted)},
                        {"texture_box_filter", bool(ip_feat.textureBoxFilter)},
                        {"texture_block_match", bool(ip_feat.textureBlockMatch)},
                        {"texture_block_match2", bool(ip2_feat.textureBlockMatch2)},
                        {"image_gather_linear", bool(ip3_feat.imageGatherLinear)},
                        {"image_gather_extended_modes", bool(ip3_feat.imageGatherExtendedModes)},
                        {"block_match_extended_clamp_to_edge", bool(ip3_feat.blockMatchExtendedClampToEdge)},
                    }},
                    {"properties", {
                        {"max_weight_filter_phases", ip_props.maxWeightFilterPhases},
                        {"max_weight_filter_dimension", {ip_props.maxWeightFilterDimension.width, ip_props.maxWeightFilterDimension.height}},
                        {"max_block_match_region", {ip_props.maxBlockMatchRegion.width, ip_props.maxBlockMatchRegion.height}},
                        {"max_box_filter_block_size", {ip_props.maxBoxFilterBlockSize.width, ip_props.maxBoxFilterBlockSize.height}},
                        {"max_block_match_window", {ip2_props.maxBlockMatchWindow.width, ip2_props.maxBlockMatchWindow.height}},
                    }},
                };
            }
            if (has("VK_QCOM_tile_memory_heap")) {
                info["tile_memory"] = bool(tile_feat.tileMemoryHeap);
                Json tile_heaps = Json::array();
                if (vkGetPhysicalDeviceMemoryProperties2) {
                    VkPhysicalDeviceMemoryProperties2 mp2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2};
                    vkGetPhysicalDeviceMemoryProperties2(dev, &mp2);
                    const auto& mp = mp2.memoryProperties;
                    for (uint32_t hi = 0; hi < mp.memoryHeapCount; ++hi) {
                        if (mp.memoryHeaps[hi].flags & VK_MEMORY_HEAP_TILE_MEMORY_BIT_QCOM) {
                            Json types = Json::array();
                            for (uint32_t ti = 0; ti < mp.memoryTypeCount; ++ti) {
                                if (mp.memoryTypes[ti].heapIndex == hi) {
                                    types.push_back({{"type_index", ti}, {"property_flags", mp.memoryTypes[ti].propertyFlags}});
                                }
                            }
                            tile_heaps.push_back({
                                {"heap_index", hi},
                                {"size_bytes", uint64_t(mp.memoryHeaps[hi].size)},
                                {"size_mib", double(mp.memoryHeaps[hi].size) / (1024.0 * 1024.0)},
                                {"flags", mp.memoryHeaps[hi].flags},
                                {"memory_types", types},
                            });
                        }
                    }
                }
                info["qcom_tile_memory_heap"] = {
                    {"feature_supported", bool(tile_feat.tileMemoryHeap)},
                    {"queue_submit_boundary", bool(tile_props.queueSubmitBoundary)},
                    {"tile_buffer_transfers", bool(tile_props.tileBufferTransfers)},
                    {"tile_heaps", tile_heaps},
                };
            }

            // Global priority per-family query + safe queue creation test (MEDIUM & HIGH only, NEVER REALTIME)
            Json gp_families = Json::array();
            if (vkGetPhysicalDeviceQueueFamilyProperties2 && count > 0) {
                std::vector<VkQueueFamilyGlobalPriorityProperties> gpp(
                    count, {VK_STRUCTURE_TYPE_QUEUE_FAMILY_GLOBAL_PRIORITY_PROPERTIES});
                std::vector<VkQueueFamilyProperties2> q2(count, {VK_STRUCTURE_TYPE_QUEUE_FAMILY_PROPERTIES_2});
                if (has_gp) {
                    for (uint32_t i = 0; i < count; ++i) q2[i].pNext = &gpp[i];
                }
                vkGetPhysicalDeviceQueueFamilyProperties2(dev, &count, q2.data());
                for (uint32_t i = 0; i < count; ++i) {
                    Json pnames = Json::array();
                    Json praw = Json::array();
                    if (has_gp) {
                        for (uint32_t j = 0; j < gpp[i].priorityCount && j < VK_MAX_GLOBAL_PRIORITY_SIZE; ++j) {
                            praw.push_back(int(gpp[i].priorities[j]));
                            pnames.push_back(global_priority_name(gpp[i].priorities[j]));
                        }
                    }
                    Json entry = {
                        {"family", i},
                        {"flags", queues[i].queueFlags},
                        {"supported_priorities", pnames},
                        {"supported_priorities_raw", praw},
                    };
                    if (icd_kind == "native_qualcomm" &&
                        (queues[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) &&
                        (properties.apiVersion >= VK_API_VERSION_1_4 || has("VK_KHR_global_priority") || has("VK_EXT_global_priority"))) {
                        Json test_res = Json::object();
                        const char* gp_ext = has("VK_KHR_global_priority") ? "VK_KHR_global_priority"
                                           : (has("VK_EXT_global_priority") ? "VK_EXT_global_priority" : nullptr);
                        for (VkQueueGlobalPriority req_p : {VK_QUEUE_GLOBAL_PRIORITY_MEDIUM, VK_QUEUE_GLOBAL_PRIORITY_HIGH}) {
                            float local_p = 0.5f;
                            VkDeviceQueueGlobalPriorityCreateInfo gci{
                                VK_STRUCTURE_TYPE_DEVICE_QUEUE_GLOBAL_PRIORITY_CREATE_INFO, nullptr, req_p};
                            VkDeviceQueueCreateInfo dq{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, &gci};
                            dq.queueFamilyIndex = i;
                            dq.queueCount = 1;
                            dq.pQueuePriorities = &local_p;
                            VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
                            dci.queueCreateInfoCount = 1;
                            dci.pQueueCreateInfos = &dq;
                            if (gp_ext && properties.apiVersion < VK_API_VERSION_1_4) {
                                dci.enabledExtensionCount = 1;
                                dci.ppEnabledExtensionNames = &gp_ext;
                            }
                            VkDevice test_dev = VK_NULL_HANDLE;
                            VkResult vr = vkCreateDevice(dev, &dci, nullptr, &test_dev);
                            if (vr == VK_SUCCESS && test_dev) {
                                auto destroy_dev = reinterpret_cast<PFN_vkDestroyDevice>(vkGetDeviceProcAddr(test_dev, "vkDestroyDevice"));
                                if (destroy_dev) destroy_dev(test_dev, nullptr);
                            }
                            test_res[global_priority_name(req_p)] = {
                                {"requested_raw", int(req_p)},
                                {"vk_result", int(vr)},
                                {"vk_result_name", vk_result_name(vr)},
                                {"created", vr == VK_SUCCESS},
                            };
                        }
                        entry["queue_creation_tests"] = test_res;
                    }
                    gp_families.push_back(entry);
                }
            }
            info["global_priority"] = {
                {"query_feature_supported", has_gp ? bool(gp_feat.globalPriorityQuery) : false},
                {"families", gp_families},
            };

            // Calibrated timestamps time domains
            Json td_names = Json::array();
            Json td_raw = Json::array();
            std::string td_source = "none";
            if (has("VK_KHR_calibrated_timestamps") && vkGetPhysicalDeviceCalibrateableTimeDomainsKHR) {
                uint32_t tc = 0;
                if (vkGetPhysicalDeviceCalibrateableTimeDomainsKHR(dev, &tc, nullptr) == VK_SUCCESS && tc > 0) {
                    std::vector<VkTimeDomainKHR> tds(tc);
                    if (vkGetPhysicalDeviceCalibrateableTimeDomainsKHR(dev, &tc, tds.data()) == VK_SUCCESS) {
                        td_source = "KHR";
                        for (auto t : tds) {
                            td_raw.push_back(int(t));
                            td_names.push_back(time_domain_name(t));
                        }
                    }
                }
            } else if (has("VK_EXT_calibrated_timestamps") && vkGetPhysicalDeviceCalibrateableTimeDomainsEXT) {
                uint32_t tc = 0;
                if (vkGetPhysicalDeviceCalibrateableTimeDomainsEXT(dev, &tc, nullptr) == VK_SUCCESS && tc > 0) {
                    std::vector<VkTimeDomainKHR> tds(tc);
                    if (vkGetPhysicalDeviceCalibrateableTimeDomainsEXT(dev, &tc, tds.data()) == VK_SUCCESS) {
                        td_source = "EXT";
                        for (auto t : tds) {
                            td_raw.push_back(int(t));
                            td_names.push_back(time_domain_name(t));
                        }
                    }
                }
            }
            info["calibrated_timestamps"] = {
                {"khr_advertised", has("VK_KHR_calibrated_timestamps")},
                {"ext_advertised", has("VK_EXT_calibrated_timestamps")},
                {"domain_source", td_source},
                {"time_domains", td_names},
                {"time_domains_raw", td_raw},
            };
        }

        if (supported) {
            VkSurfaceCapabilitiesKHR caps{};
            check(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(dev, surface, &caps));
            info["composite_alpha_mask"] = caps.supportedCompositeAlpha;
            info["premultiplied"] =
                bool(caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR);
            check(vkGetPhysicalDeviceSurfaceFormatsKHR(dev, surface, &n, nullptr));
            std::vector<VkSurfaceFormatKHR> formats(n);
            check(vkGetPhysicalDeviceSurfaceFormatsKHR(dev, surface, &n, formats.data()));
            info["fp16_scrgb"] = false;
            for (auto f : formats) {
                info["formats"].push_back({int(f.format), int(f.colorSpace)});
                if (f.format == VK_FORMAT_R16G16B16A16_SFLOAT &&
                    f.colorSpace == VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT)
                    info["fp16_scrgb"] = true;
            }
            info["usage"] = caps.supportedUsageFlags;
            PROC(vkGetPhysicalDeviceSurfacePresentModesKHR);
            check(vkGetPhysicalDeviceSurfacePresentModesKHR(dev, surface, &n, nullptr));
            std::vector<VkPresentModeKHR> modes(n);
            check(vkGetPhysicalDeviceSurfacePresentModesKHR(dev, surface, &n, modes.data()));
            for (auto mode : modes) info["present_modes"].push_back(int(mode));
            info["swapchain"] = has("VK_KHR_swapchain");
            info["external_memory_win32"] = has("VK_KHR_external_memory_win32");
        }
        result.push_back(info);
    }
    vkDestroySurfaceKHR(instance, surface, nullptr);
    DestroyWindow(w.hwnd);
    vkDestroyInstance(instance, nullptr);
    FreeLibrary(dll);
    std::cout << result.dump(2) << std::endl;
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << std::endl;
    return 1;
}
