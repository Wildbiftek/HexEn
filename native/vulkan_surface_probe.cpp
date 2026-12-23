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
        "VK_AMD_buffer_marker",
        "VK_EXT_descriptor_heap",
        "VK_EXT_image_sliced_view_of_3d",
        "VK_EXT_present_mode_fifo_latest_ready",
        "VK_EXT_rgba10x6_formats",
        "VK_EXT_shader_uniform_buffer_unsized_array",
        "VK_KHR_internally_synchronized_queues",
        "VK_KHR_present_mode_fifo_latest_ready",
        "VK_QCOM_image_processing",
        "VK_QCOM_image_processing2",
        "VK_QCOM_image_processing3",
        "VK_QCOM_tile_memory_heap",
        "VK_QCOM_tile_shading",
        "VK_QCOM_tile_properties",
        "VK_QCOM_render_pass_store_ops",
        "VK_QCOM_render_pass_shader_resolve",
        "VK_QCOM_filter_cubic_weights",
        "VK_QCOM_cooperative_matrix_conversion",
        "VK_KHR_push_descriptor",
        "VK_EXT_host_image_copy",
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
        std::vector<std::string> qcom_exts;
        for (const auto& ext : extensions) {
            if (std::strncmp(ext.extensionName, "VK_QCOM_", 8) == 0)
                qcom_exts.emplace_back(ext.extensionName);
        }
        std::sort(qcom_exts.begin(), qcom_exts.end());
        info["qcom_extensions"] = qcom_exts;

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
#ifdef VK_QCOM_tile_shading
            VkPhysicalDeviceTileShadingPropertiesQCOM tile_shading_props{
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TILE_SHADING_PROPERTIES_QCOM};
#endif
#ifdef VK_KHR_push_descriptor
            VkPhysicalDevicePushDescriptorProperties push_desc_props{
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PUSH_DESCRIPTOR_PROPERTIES};
#endif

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
#ifdef VK_QCOM_tile_shading
            if (has("VK_QCOM_tile_shading"))
                link_prop(tile_shading_props);
#endif
#ifdef VK_KHR_push_descriptor
            if (has("VK_KHR_push_descriptor"))
                link_prop(push_desc_props);
#endif
            vkGetPhysicalDeviceProperties2(dev, &p);

            if (id.deviceLUIDValid) {
                uint64_t luid = 0;
                memcpy(&luid, id.deviceLUID, 8);
                info["luid"] = luid;
            }
            const bool is_trans = (std::strcmp(drv.driverName, "Dozen") == 0) ||
                                  (dev_name.find("Microsoft Direct3D12") != std::string::npos);
            const std::string resolved_icd_kind = is_trans
                ? "translation_layer"
                : (properties.vendorID == 0x5143 ? "native_qualcomm" : "other");
            info["icd_kind"] = resolved_icd_kind;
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
#ifdef VK_QCOM_tile_shading
            VkPhysicalDeviceTileShadingFeaturesQCOM tile_shading_feat{
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TILE_SHADING_FEATURES_QCOM};
#endif
#ifdef VK_QCOM_tile_properties
            VkPhysicalDeviceTilePropertiesFeaturesQCOM tile_prop_feat{
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TILE_PROPERTIES_FEATURES_QCOM};
#endif

            VkPhysicalDeviceFeatures2 f{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
            void** f_next = &f.pNext;
            auto link_feat = [&](auto& s) { *f_next = &s; f_next = &s.pNext; };
            const bool has_gp = properties.apiVersion >= VK_API_VERSION_1_4 ||
                has("VK_KHR_global_priority") || has("VK_EXT_global_priority_query");
            if (has_gp) link_feat(gp_feat);
            VkPhysicalDevicePresentModeFifoLatestReadyFeaturesKHR latest{
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_MODE_FIFO_LATEST_READY_FEATURES_KHR};
            if (has("VK_KHR_present_mode_fifo_latest_ready") || has("VK_EXT_present_mode_fifo_latest_ready"))
                link_feat(latest);
            if (has("VK_NV_optical_flow")) link_feat(flow);
            if (has("VK_QCOM_image_processing")) link_feat(ip_feat);
            if (has("VK_QCOM_image_processing2")) link_feat(ip2_feat);
            if (has("VK_QCOM_image_processing3")) link_feat(ip3_feat);
            if (has("VK_QCOM_tile_memory_heap")) link_feat(tile_feat);
#ifdef VK_QCOM_tile_shading
            if (has("VK_QCOM_tile_shading")) link_feat(tile_shading_feat);
#endif
#ifdef VK_QCOM_tile_properties
            if (has("VK_QCOM_tile_properties")) link_feat(tile_prop_feat);
#endif
            vkGetPhysicalDeviceFeatures2(dev, &f);

            info["fifo_latest_ready_feature"] = bool(latest.presentModeFifoLatestReady);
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
#ifdef VK_KHR_push_descriptor
            if (has("VK_KHR_push_descriptor")) {
                info["push_descriptor"] = {
                    {"max_push_descriptors", push_desc_props.maxPushDescriptors},
                };
            }
#endif
#ifdef VK_QCOM_tile_shading
            if (has("VK_QCOM_tile_shading")) {
                info["qcom_tile_shading"] = {
                    {"features", {
                        {"tile_shading", bool(tile_shading_feat.tileShading)},
                        {"fragment_stage", bool(tile_shading_feat.tileShadingFragmentStage)},
                        {"color_attachments", bool(tile_shading_feat.tileShadingColorAttachments)},
                        {"depth_attachments", bool(tile_shading_feat.tileShadingDepthAttachments)},
                        {"stencil_attachments", bool(tile_shading_feat.tileShadingStencilAttachments)},
                        {"input_attachments", bool(tile_shading_feat.tileShadingInputAttachments)},
                        {"sampled_attachments", bool(tile_shading_feat.tileShadingSampledAttachments)},
                        {"per_tile_draw", bool(tile_shading_feat.tileShadingPerTileDraw)},
                        {"per_tile_dispatch", bool(tile_shading_feat.tileShadingPerTileDispatch)},
                        {"dispatch_tile", bool(tile_shading_feat.tileShadingDispatchTile)},
                        {"apron", bool(tile_shading_feat.tileShadingApron)},
                        {"anisotropic_apron", bool(tile_shading_feat.tileShadingAnisotropicApron)},
                        {"atomic_ops", bool(tile_shading_feat.tileShadingAtomicOps)},
                        {"image_processing", bool(tile_shading_feat.tileShadingImageProcessing)},
                    }},
                    {"properties", {
                        {"max_apron_size", tile_shading_props.maxApronSize},
                        {"prefer_non_coherent", bool(tile_shading_props.preferNonCoherent)},
                        {"tile_granularity", {tile_shading_props.tileGranularity.width, tile_shading_props.tileGranularity.height}},
                        {"max_tile_shading_rate", {tile_shading_props.maxTileShadingRate.width, tile_shading_props.maxTileShadingRate.height}},
                    }},
                };
            }
#endif
#ifdef VK_QCOM_tile_properties
            if (has("VK_QCOM_tile_properties")) {
                Json tp_info = {{"feature_supported", bool(tile_prop_feat.tileProperties)}};
                if (icd_kind == "native_qualcomm" && tile_prop_feat.tileProperties && count > 0) {
                    float qp = 0.5f;
                    uint32_t gfam = 0;
                    for (uint32_t qi = 0; qi < count; ++qi) {
                        if (queues[qi].queueFlags & VK_QUEUE_GRAPHICS_BIT) { gfam = qi; break; }
                    }
                    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
                    qci.queueFamilyIndex = gfam; qci.queueCount = 1; qci.pQueuePriorities = &qp;
                    const char* tp_ext = VK_QCOM_TILE_PROPERTIES_EXTENSION_NAME;
                    VkDeviceCreateInfo tdci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &tile_prop_feat};
                    tdci.queueCreateInfoCount = 1; tdci.pQueueCreateInfos = &qci;
                    tdci.enabledExtensionCount = 1; tdci.ppEnabledExtensionNames = &tp_ext;
                    VkDevice tdev = VK_NULL_HANDLE;
                    if (vkCreateDevice(dev, &tdci, nullptr, &tdev) == VK_SUCCESS && tdev) {
                        auto d_fn = [&](const char* fn) { return vkGetDeviceProcAddr(tdev, fn); };
                        auto pDestroy = reinterpret_cast<PFN_vkDestroyDevice>(d_fn("vkDestroyDevice"));
                        auto pCreateImg = reinterpret_cast<PFN_vkCreateImage>(d_fn("vkCreateImage"));
                        auto pDestroyImg = reinterpret_cast<PFN_vkDestroyImage>(d_fn("vkDestroyImage"));
                        auto pGetReq = reinterpret_cast<PFN_vkGetImageMemoryRequirements>(d_fn("vkGetImageMemoryRequirements"));
                        auto pAllocMem = reinterpret_cast<PFN_vkAllocateMemory>(d_fn("vkAllocateMemory"));
                        auto pFreeMem = reinterpret_cast<PFN_vkFreeMemory>(d_fn("vkFreeMemory"));
                        auto pBindImg = reinterpret_cast<PFN_vkBindImageMemory>(d_fn("vkBindImageMemory"));
                        auto pCreateView = reinterpret_cast<PFN_vkCreateImageView>(d_fn("vkCreateImageView"));
                        auto pDestroyView = reinterpret_cast<PFN_vkDestroyImageView>(d_fn("vkDestroyImageView"));
                        auto pCreateRP = reinterpret_cast<PFN_vkCreateRenderPass>(d_fn("vkCreateRenderPass"));
                        auto pDestroyRP = reinterpret_cast<PFN_vkDestroyRenderPass>(d_fn("vkDestroyRenderPass"));
                        auto pCreateFB = reinterpret_cast<PFN_vkCreateFramebuffer>(d_fn("vkCreateFramebuffer"));
                        auto pDestroyFB = reinterpret_cast<PFN_vkDestroyFramebuffer>(d_fn("vkDestroyFramebuffer"));
                        auto pGetTile = reinterpret_cast<PFN_vkGetFramebufferTilePropertiesQCOM>(d_fn("vkGetFramebufferTilePropertiesQCOM"));
                        VkImage img = VK_NULL_HANDLE;
                        VkDeviceMemory mem = VK_NULL_HANDLE;
                        VkImageView view = VK_NULL_HANDLE;
                        VkRenderPass rp = VK_NULL_HANDLE;
                        VkFramebuffer fb = VK_NULL_HANDLE;
                        VkPhysicalDeviceMemoryProperties mp{};
                        if (vkGetPhysicalDeviceMemoryProperties) vkGetPhysicalDeviceMemoryProperties(dev, &mp);
                        VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
                        ici.imageType = VK_IMAGE_TYPE_2D;
                        ici.format = VK_FORMAT_R16G16B16A16_SFLOAT;
                        ici.extent = {2880, 1800, 1};
                        ici.mipLevels = 1; ici.arrayLayers = 1; ici.samples = VK_SAMPLE_COUNT_1_BIT;
                        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
                        ici.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
                        if (pCreateImg && pCreateImg(tdev, &ici, nullptr, &img) == VK_SUCCESS) {
                            VkMemoryRequirements mr{};
                            pGetReq(tdev, img, &mr);
                            uint32_t mti = 0;
                            for (uint32_t k = 0; k < mp.memoryTypeCount; ++k) {
                                if ((mr.memoryTypeBits & (1u << k)) &&
                                    (mp.memoryTypes[k].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
                                    mti = k; break;
                                }
                            }
                            VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, mti};
                            if (pAllocMem(tdev, &mai, nullptr, &mem) == VK_SUCCESS &&
                                pBindImg(tdev, img, mem, 0) == VK_SUCCESS) {
                                VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
                                vci.image = img; vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
                                vci.format = VK_FORMAT_R16G16B16A16_SFLOAT;
                                vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                                pCreateView(tdev, &vci, nullptr, &view);
                                VkAttachmentDescription att{};
                                att.format = VK_FORMAT_R16G16B16A16_SFLOAT;
                                att.samples = VK_SAMPLE_COUNT_1_BIT;
                                att.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
                                att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
                                att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
                                att.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                                VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
                                VkSubpassDescription sub{};
                                sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
                                sub.colorAttachmentCount = 1; sub.pColorAttachments = &ref;
                                VkRenderPassCreateInfo rci{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
                                rci.attachmentCount = 1; rci.pAttachments = &att;
                                rci.subpassCount = 1; rci.pSubpasses = &sub;
                                if (pCreateRP(tdev, &rci, nullptr, &rp) == VK_SUCCESS && view) {
                                    VkFramebufferCreateInfo fci{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
                                    fci.renderPass = rp; fci.attachmentCount = 1; fci.pAttachments = &view;
                                    fci.width = 2880; fci.height = 1800; fci.layers = 1;
                                    if (pCreateFB(tdev, &fci, nullptr, &fb) == VK_SUCCESS && pGetTile) {
                                        uint32_t tc = 0;
                                        if (pGetTile(tdev, fb, &tc, nullptr) == VK_SUCCESS && tc > 0) {
                                            std::vector<VkTilePropertiesQCOM> tps(tc, {VK_STRUCTURE_TYPE_TILE_PROPERTIES_QCOM});
                                            if (pGetTile(tdev, fb, &tc, tps.data()) == VK_SUCCESS) {
                                                Json arr = Json::array();
                                                for (const auto& t : tps) {
                                                    arr.push_back({
                                                        {"tile_size", {t.tileSize.width, t.tileSize.height, t.tileSize.depth}},
                                                        {"apron_size", {t.apronSize.width, t.apronSize.height}},
                                                        {"origin", {t.origin.x, t.origin.y}},
                                                    });
                                                }
                                                tp_info["tile_properties_2880x1800"] = arr;
                                            }
                                        }
                                    }
                                }
                            }
                        }
                        if (fb && pDestroyFB) pDestroyFB(tdev, fb, nullptr);
                        if (rp && pDestroyRP) pDestroyRP(tdev, rp, nullptr);
                        if (view && pDestroyView) pDestroyView(tdev, view, nullptr);
                        if (img && pDestroyImg) pDestroyImg(tdev, img, nullptr);
                        if (mem && pFreeMem) pFreeMem(tdev, mem, nullptr);
                        if (pDestroy) pDestroy(tdev, nullptr);
                    }
                }
                info["qcom_tile_properties"] = tp_info;
            }
#endif

            // Global priority per-family query + safe queue creation test (DEFAULT, LOW, MEDIUM, HIGH; NEVER REALTIME)
            Json gp_families = Json::array();
            uint32_t lpac_cand_fam = UINT32_MAX;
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
                    const VkQueueFlags qf = queues[i].queueFlags;
                    const VkQueueFlags ct_mask = VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT;
                    const bool exact_ct = !(qf & VK_QUEUE_GRAPHICS_BIT) && ((qf & ct_mask) == ct_mask) && ((qf & ~ct_mask) == 0);
                    const VkQueueFlags extra_f = (!(qf & VK_QUEUE_GRAPHICS_BIT) && (qf & VK_QUEUE_COMPUTE_BIT)) ? (qf & ~ct_mask) : 0;
                    Json entry = {
                        {"family", i},
                        {"flags", qf},
                        {"queue_count", queues[i].queueCount},
                        {"timestamp_bits", queues[i].timestampValidBits},
                        {"exact_compute_transfer_no_gfx", exact_ct},
                        {"extra_flags", extra_f},
                        {"supported_priorities", pnames},
                        {"supported_priorities_raw", praw},
                    };
                    if (resolved_icd_kind == "native_qualcomm" &&
                        (qf & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT))) {
                        Json test_res = Json::object();
                        const char* gp_ext = has("VK_KHR_global_priority") ? "VK_KHR_global_priority"
                                           : (has("VK_EXT_global_priority") ? "VK_EXT_global_priority" : nullptr);
                        const char* route = (properties.apiVersion >= VK_API_VERSION_1_4) ? "core_1_4"
                                          : (gp_ext ? gp_ext : "none");
                        // 1) Implicit default (pNext = nullptr, local_p = 0.5f)
                        {
                            float local_p = 0.5f;
                            VkDeviceQueueCreateInfo dq{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr};
                            dq.queueFamilyIndex = i; dq.queueCount = 1; dq.pQueuePriorities = &local_p;
                            VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
                            dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &dq;
                            VkDevice test_dev = VK_NULL_HANDLE;
                            VkResult vr = vkCreateDevice(dev, &dci, nullptr, &test_dev);
                            if (vr == VK_SUCCESS && test_dev) {
                                auto destroy_dev = reinterpret_cast<PFN_vkDestroyDevice>(vkGetDeviceProcAddr(test_dev, "vkDestroyDevice"));
                                if (destroy_dev) destroy_dev(test_dev, nullptr);
                            }
                            test_res["DEFAULT"] = {
                                {"requested_raw", nullptr}, {"explicit_global", false}, {"local_priority", local_p},
                                {"route", "implicit_default"}, {"vk_result", int(vr)}, {"vk_result_name", vk_result_name(vr)},
                                {"created", vr == VK_SUCCESS},
                            };
                        }
                        if (properties.apiVersion >= VK_API_VERSION_1_4 || gp_ext) {
                            for (VkQueueGlobalPriority req_p : {VK_QUEUE_GLOBAL_PRIORITY_LOW, VK_QUEUE_GLOBAL_PRIORITY_MEDIUM, VK_QUEUE_GLOBAL_PRIORITY_HIGH}) {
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
                                    {"explicit_global", true},
                                    {"local_priority", local_p},
                                    {"route", route},
                                    {"vk_result", int(vr)},
                                    {"vk_result_name", vk_result_name(vr)},
                                    {"created", vr == VK_SUCCESS},
                                };
                                if (exact_ct && req_p == VK_QUEUE_GLOBAL_PRIORITY_LOW && vr == VK_SUCCESS && lpac_cand_fam == UINT32_MAX) {
                                    lpac_cand_fam = i;
                                }
                            }
                        }
                        entry["queue_creation_tests"] = test_res;
                    }
                    gp_families.push_back(entry);
                    if (i < info["queues"].size()) info["queues"][i]["global_priorities"] = pnames;
                }
            }
            info["global_priority"] = {
                {"query_feature_supported", has_gp ? bool(gp_feat.globalPriorityQuery) : false},
                {"lpac_candidate_family", lpac_cand_fam == UINT32_MAX ? Json(nullptr) : Json(lpac_cand_fam)},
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
