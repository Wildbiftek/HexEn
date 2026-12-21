// Optional Windows Vulkan WSI capability check. No capture, no swapchain, no drawing.
#define WIN32_LEAN_AND_MEAN
#define VK_NO_PROTOTYPES
#define VK_USE_PLATFORM_WIN32_KHR
#include <windows.h>
#include <vulkan/vulkan.h>
#include <algorithm>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <vector>
#include "json.hpp"

using Json = nlohmann::json;

static void check(VkResult status) {
    if (status != VK_SUCCESS)
        throw std::runtime_error("VkResult " + std::to_string(int(status)));
}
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
    PROC(vkEnumerateInstanceExtensionProperties);
    PROC(vkCreateInstance);
    uint32_t n = 0;
    check(vkEnumerateInstanceExtensionProperties(nullptr, &n, nullptr));
    std::vector<VkExtensionProperties> extensions(n);
    check(vkEnumerateInstanceExtensionProperties(nullptr, &n, extensions.data()));
    auto has = [&](const char *key) {
        return std::any_of(extensions.begin(), extensions.end(),
                           [&](auto &e) { return !std::strcmp(e.extensionName, key); });
    };
    std::vector<const char *> enabled = {"VK_KHR_surface", "VK_KHR_win32_surface"};
    if (has("VK_EXT_swapchain_colorspace"))
        enabled.push_back("VK_EXT_swapchain_colorspace");
    VkInstanceCreateInfo ci{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    auto version=reinterpret_cast<PFN_vkEnumerateInstanceVersion>(get(nullptr,"vkEnumerateInstanceVersion"));
    uint32_t loader=VK_API_VERSION_1_0;
    if(version) check(version(&loader));
    app.apiVersion=std::min(loader,uint32_t(VK_API_VERSION_1_2));
    ci.pApplicationInfo=&app;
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
        Json info = {{"name", properties.deviceName}, {"present", supported}};
        info["vendor"]=properties.vendorID;
        info["device"]=properties.deviceID;
        info["loader"]=loader;
        info["driver"]=properties.driverVersion;
        info["api"]=properties.apiVersion;
        uint32_t count=0;
        vkGetPhysicalDeviceQueueFamilyProperties(dev,&count,nullptr);
        std::vector<VkQueueFamilyProperties> queues(count);
        vkGetPhysicalDeviceQueueFamilyProperties(dev,&count,queues.data());
        for(auto &q:queues)
            info["queues"].push_back({{"flags",q.queueFlags},{"count",q.queueCount},{"timestamp_bits",q.timestampValidBits}});
        check(vkEnumerateDeviceExtensionProperties(dev,nullptr,&n,nullptr));
        extensions.resize(n);
        check(vkEnumerateDeviceExtensionProperties(dev,nullptr,&n,extensions.data()));
        for(auto key:{"VK_NV_optical_flow","VK_QCOM_image_processing","VK_QCOM_image_processing2",
                      "VK_QCOM_image_processing3","VK_QCOM_tile_memory_heap","VK_KHR_external_memory_win32",
                      "VK_KHR_external_semaphore_win32"}) info["advertised"][key]=has(key);
        if(app.apiVersion>=VK_API_VERSION_1_1 && properties.apiVersion>=VK_API_VERSION_1_1) {
            PROC(vkGetPhysicalDeviceProperties2);
            PROC(vkGetPhysicalDeviceFeatures2);
            VkPhysicalDeviceIDProperties id{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
            VkPhysicalDeviceProperties2 p{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,&id};
            vkGetPhysicalDeviceProperties2(dev,&p);
            if(id.deviceLUIDValid) { uint64_t luid; memcpy(&luid,id.deviceLUID,8); info["luid"]=luid; }
            info["uuid"]=std::vector<uint8_t>(id.deviceUUID,id.deviceUUID+VK_UUID_SIZE);
            VkPhysicalDeviceFeatures2 f{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
#ifdef VK_NV_optical_flow
            if(has("VK_NV_optical_flow")){
                VkPhysicalDeviceOpticalFlowFeaturesNV flow{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_OPTICAL_FLOW_FEATURES_NV};
                f.pNext=&flow;
                vkGetPhysicalDeviceFeatures2(dev,&f);
                info["optical_flow"]=bool(flow.opticalFlow);
            }
#endif
#ifdef VK_QCOM_image_processing
            if(has("VK_QCOM_image_processing")){
                VkPhysicalDeviceImageProcessingFeaturesQCOM ip{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_PROCESSING_FEATURES_QCOM};
                f.pNext=&ip;
                vkGetPhysicalDeviceFeatures2(dev,&f);
                info["block_match"]=bool(ip.textureBlockMatch);
            }
#endif
#ifdef VK_QCOM_tile_memory_heap
            if(has("VK_QCOM_tile_memory_heap")){
                VkPhysicalDeviceTileMemoryHeapFeaturesQCOM tile{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TILE_MEMORY_HEAP_FEATURES_QCOM};
                f.pNext=&tile;
                vkGetPhysicalDeviceFeatures2(dev,&f);
                info["tile_memory"]=bool(tile.tileMemoryHeap);
            }
#endif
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
            info["usage"]=caps.supportedUsageFlags;
            PROC(vkGetPhysicalDeviceSurfacePresentModesKHR);
            check(vkGetPhysicalDeviceSurfacePresentModesKHR(dev,surface,&n,nullptr));
            std::vector<VkPresentModeKHR> modes(n);
            check(vkGetPhysicalDeviceSurfacePresentModesKHR(dev,surface,&n,modes.data()));
            for(auto mode:modes) info["present_modes"].push_back(int(mode));
            info["swapchain"] = has("VK_KHR_swapchain");
            info["external_memory_win32"] = has("VK_KHR_external_memory_win32");
        }
        result.push_back(info);
    }
    vkDestroySurfaceKHR(instance, surface, nullptr);
    DestroyWindow(w.hwnd);
    vkDestroyInstance(instance, nullptr);
    FreeLibrary(dll);
    std::cout << result.dump() << std::endl;
    return 0;
} catch (const std::exception &e) {
    std::cerr << e.what() << std::endl;
    return 1;
}
