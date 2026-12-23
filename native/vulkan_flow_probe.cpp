// Native Windows Vulkan optical flow experiment. No WSI, capture or game input.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define VK_NO_PROTOTYPES
#include <windows.h>
#include <vulkan/vulkan.h>
#include <cmath>
#include <cstring>
#include <array>
#include <algorithm>
#include <vector>
#include <functional>
#include <iostream>
#include <fstream>
#include <string>
#include <stdexcept>
#include "json.hpp"
#include "camera_alignment.hpp"

using Json = nlohmann::json;
struct Lifetime {
    std::vector<std::function<void()>> undo;
    ~Lifetime() {
        while (!undo.empty()) {
            undo.back()();
            undo.pop_back();
        }
    }
};
#define CHECK(call)                                                                                          \
    do {                                                                                                     \
        auto result = (call);                                                                                \
        if (result != VK_SUCCESS)                                                                            \
            throw std::runtime_error(std::string(#call) + " result " + std::to_string(int(result)));         \
    } while (0)
#define LOAD(fn)                                                                                             \
    auto fn = reinterpret_cast<PFN_##fn>(get(instance, #fn));                                                \
    if (!fn)                                                                                                 \
    throw std::runtime_error(#fn)
#define DEVICE(fn)                                                                                           \
    auto fn = reinterpret_cast<PFN_##fn>(vkGetDeviceProcAddr(device, #fn));                                  \
    if (!fn)                                                                                                 \
    throw std::runtime_error(#fn)
int main(int argc, char** argv) {
    bool extended = false, isolate = false, markers = false;
    bool survey = false, preflight = false, small = false, noMarker = false;
    uint32_t grid = 0, requestedFamily = ~0u;
    std::string level = "medium";
    double contend_seconds = 0.0;
    std::string ready_file;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--extended") extended = true;
        else if (a == "--survey") survey = true;
        else if (a == "--preflight") preflight = true;
        else if (a == "--small") small = true;
        else if (a == "--no-marker") noMarker = true;
        else if (a == "--grid" && i+1<argc) grid = std::strtoul(argv[++i], nullptr, 10);
        else if (a == "--family" && i+1<argc) requestedFamily = std::strtoul(argv[++i], nullptr, 10);
        else if (a == "--level" && i+1<argc) level = argv[++i];
        else if (a == "--isolate") isolate = true;
        else if (a == "--contend-seconds" && i + 1 < argc) contend_seconds = std::clamp(std::atof(argv[++i]), 0.2, 30.0);
        else if (a == "--ready-file" && i + 1 < argc) ready_file = argv[++i];
        else return 1;
    }
    Json log;
    try {
        if (isolate && contend_seconds>0.) throw std::runtime_error("Isolation cannot measure contention");
        Lifetime life;
        auto dll = LoadLibraryExW(L"vulkan-1.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!dll)
            throw std::runtime_error("loader unavailable");
        // The system loader stays resident until process exit.
        auto get = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(dll, "vkGetInstanceProcAddr"));
        if (!get)
            throw std::runtime_error("no vkGetInstanceProcAddr");
        VkInstance instance{};
        LOAD(vkCreateInstance);
        VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
        app.apiVersion = VK_API_VERSION_1_3;
        VkInstanceCreateInfo ic{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        ic.pApplicationInfo = &app;
        CHECK(vkCreateInstance(&ic, nullptr, &instance));
        LOAD(vkDestroyInstance);
        life.undo.push_back([=] { vkDestroyInstance(instance, nullptr); });
        LOAD(vkEnumeratePhysicalDevices);
        LOAD(vkGetPhysicalDeviceProperties2);
        LOAD(vkGetPhysicalDeviceFeatures2);
        LOAD(vkGetPhysicalDeviceQueueFamilyProperties);
        LOAD(vkEnumerateDeviceExtensionProperties);
        LOAD(vkGetDeviceProcAddr);
        LOAD(vkGetPhysicalDeviceOpticalFlowImageFormatsNV);
        uint32_t n = 0;
        CHECK(vkEnumeratePhysicalDevices(instance, &n, nullptr));
        std::vector<VkPhysicalDevice> devices(n);
        CHECK(vkEnumeratePhysicalDevices(instance, &n, devices.data()));
        VkPhysicalDevice pd{};
        bool cal_khr = false;
        for (auto d : devices) {
            VkPhysicalDeviceProperties2 prop{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
            vkGetPhysicalDeviceProperties2(d, &prop);
            if (prop.properties.vendorID != 0x5143 || prop.properties.apiVersion < VK_API_VERSION_1_3)
                continue;
            CHECK(vkEnumerateDeviceExtensionProperties(d, nullptr, &n, nullptr));
            std::vector<VkExtensionProperties> ext(n);
            CHECK(vkEnumerateDeviceExtensionProperties(d, nullptr, &n, ext.data()));
            bool has_of = false, has_cal = false;
            for (auto &e : ext) {
                if (std::string(e.extensionName) == "VK_NV_optical_flow") has_of = true;
                if (std::string(e.extensionName) == "VK_KHR_calibrated_timestamps") has_cal = true;
            }
            if (has_of) {
                pd = d;
                cal_khr = has_cal;
                for (auto &e : ext)
                    if (isolate && !noMarker && std::string(e.extensionName) == VK_AMD_BUFFER_MARKER_EXTENSION_NAME)
                        markers = true;
                break;
            }
        }
        if (!pd)
            throw std::runtime_error("No native Qualcomm Vulkan 1.3 optical flow device");
        VkPhysicalDeviceOpticalFlowPropertiesNV props{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_OPTICAL_FLOW_PROPERTIES_NV};
        VkPhysicalDeviceProperties2 prop{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &props};
        vkGetPhysicalDeviceProperties2(pd, &prop);
        log["adapter"] = prop.properties.deviceName;
        log["driver"] = prop.properties.driverVersion;
        log["limits"] = {props.minWidth, props.minHeight, props.maxWidth, props.maxHeight};
        log["grids"] = props.supportedOutputGridSizes;
        log["bidirectional"] = bool(props.bidirectionalFlowSupported);
        auto format = [&](VkOpticalFlowUsageFlagsNV usage, const char *name, VkFormat wanted) {
            VkOpticalFlowImageFormatInfoNV f{VK_STRUCTURE_TYPE_OPTICAL_FLOW_IMAGE_FORMAT_INFO_NV, nullptr,
                                             usage};
            CHECK(vkGetPhysicalDeviceOpticalFlowImageFormatsNV(pd, &f, &n, nullptr));
            std::vector<VkOpticalFlowImageFormatPropertiesNV> formats(
                n, {VK_STRUCTURE_TYPE_OPTICAL_FLOW_IMAGE_FORMAT_PROPERTIES_NV});
            CHECK(vkGetPhysicalDeviceOpticalFlowImageFormatsNV(pd, &f, &n, formats.data()));
            bool ok = false;
            for (auto &entry : formats) {
                log[name].push_back(int(entry.format));
                if (entry.format == wanted)
                    ok = true;
            }
            return ok;
        };
        bool in = format(VK_OPTICAL_FLOW_USAGE_INPUT_BIT_NV, "inputs", VK_FORMAT_R8_UNORM);
        bool out = format(VK_OPTICAL_FLOW_USAGE_OUTPUT_BIT_NV, "outputs", VK_FORMAT_R16G16B16A16_SFLOAT);
        if (!in || !out)
            throw std::runtime_error("need R8 and RGBA16F");
        log["live_qualified"] = false;
        uint32_t family = ~0u;
        vkGetPhysicalDeviceQueueFamilyProperties(pd, &n, nullptr);
        std::vector<VkQueueFamilyProperties> queues(n);
        vkGetPhysicalDeviceQueueFamilyProperties(pd, &n, queues.data());
        for (uint32_t i = 0; i < n; i++) {
            log["queues"].push_back({{"flags",queues[i].queueFlags},{"count",queues[i].queueCount},
                                     {"timestamp_bits",queues[i].timestampValidBits}});
            if (family == ~0u && (requestedFamily == ~0u || requestedFamily == i) &&
                (queues[i].queueFlags & VK_QUEUE_OPTICAL_FLOW_BIT_NV) &&
                (queues[i].queueFlags & VK_QUEUE_TRANSFER_BIT)) {
                family = i;
            }
        }
        if (family == ~0u)
            throw std::runtime_error("No combined transfer and flow queue");
        log["family"] = family;
        VkPhysicalDeviceOpticalFlowFeaturesNV flow{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_OPTICAL_FLOW_FEATURES_NV};
        VkPhysicalDeviceSynchronization2Features sync{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES, &flow};
        VkPhysicalDeviceFeatures2 ff{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &sync};
        vkGetPhysicalDeviceFeatures2(pd, &ff);
        if (!sync.synchronization2 || !flow.opticalFlow)
            throw std::runtime_error("feature disabled");
        std::vector<const char *> dev_exts{VK_NV_OPTICAL_FLOW_EXTENSION_NAME};
        if (markers) dev_exts.push_back(VK_AMD_BUFFER_MARKER_EXTENSION_NAME);
        if (cal_khr) dev_exts.push_back("VK_KHR_calibrated_timestamps");
        float priority = 0.5f;
        VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        qi.queueFamilyIndex = family;
        qi.queueCount = 1;
        qi.pQueuePriorities = &priority;
        VkDeviceCreateInfo di{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &sync};
        di.queueCreateInfoCount = 1;
        di.pQueueCreateInfos = &qi;
        di.enabledExtensionCount = uint32_t(dev_exts.size());
        di.ppEnabledExtensionNames = dev_exts.data();
        VkDevice device{};
        LOAD(vkCreateDevice);
        CHECK(vkCreateDevice(pd, &di, nullptr, &device));
        DEVICE(vkDestroyDevice);
        life.undo.push_back([=] { vkDestroyDevice(device, nullptr); });
        DEVICE(vkCreateOpticalFlowSessionNV);
        DEVICE(vkDestroyOpticalFlowSessionNV);
        DEVICE(vkBindOpticalFlowSessionImageNV);
        DEVICE(vkCmdOpticalFlowExecuteNV);
        VkOpticalFlowSessionCreateInfoNV desc{VK_STRUCTURE_TYPE_OPTICAL_FLOW_SESSION_CREATE_INFO_NV};
        const uint32_t W = small ? 256 : 640, H = small ? 256 : 384;
        if (W < props.minWidth || W > props.maxWidth || H < props.minHeight || H > props.maxHeight)
            throw std::runtime_error("fixture outside supported extent");
        desc.width = W;
        desc.height = H;
        desc.imageFormat = VK_FORMAT_R8_UNORM;
        desc.flowVectorFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
        for (uint32_t cell : {4, 8, 2, 1})
            if ((!grid || cell==grid) && (props.supportedOutputGridSizes & cell)) {
                desc.outputGridSize = cell;
                break;
            }
        if (!desc.outputGridSize)
            throw std::runtime_error("no supported grid");
        if (level == "slow") desc.performanceLevel = VK_OPTICAL_FLOW_PERFORMANCE_LEVEL_SLOW_NV;
        else if (level == "medium") desc.performanceLevel = VK_OPTICAL_FLOW_PERFORMANCE_LEVEL_MEDIUM_NV;
        else if (level == "fast") desc.performanceLevel = VK_OPTICAL_FLOW_PERFORMANCE_LEVEL_FAST_NV;
        else throw std::runtime_error("Invalid performance level");
        log["level"] = level;
        log["size"] = {W,H};
        log["grid"] = desc.outputGridSize;
        LOAD(vkGetPhysicalDeviceFormatProperties2);
        LOAD(vkGetPhysicalDeviceImageFormatProperties2);
        if (survey) {
            for (auto fmt : {VK_FORMAT_R8_UNORM, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R16G16B16A16_SFLOAT}) {
                const bool output = fmt == desc.flowVectorFormat;
                VkOpticalFlowImageFormatInfoNV purpose{VK_STRUCTURE_TYPE_OPTICAL_FLOW_IMAGE_FORMAT_INFO_NV};
                purpose.usage = output ? VK_OPTICAL_FLOW_USAGE_OUTPUT_BIT_NV : VK_OPTICAL_FLOW_USAGE_INPUT_BIT_NV;
                for (auto tiling : {VK_IMAGE_TILING_OPTIMAL,VK_IMAGE_TILING_LINEAR}) {
                    Json row = {{"format",fmt},{"tiling",tiling},{"supported",Json::array()}};
                    for (uint32_t mask=1; mask<32; ++mask) {
                        VkPhysicalDeviceImageFormatInfo2 info{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
                            &purpose,fmt,VK_IMAGE_TYPE_2D,tiling,mask,0};
                        VkImageFormatProperties2 formats{VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2};
                        if (vkGetPhysicalDeviceImageFormatProperties2(pd,&info,&formats) == VK_SUCCESS)
                            row["supported"].push_back(mask);
                    }
                    log["survey"].push_back(row);
                }
            }
            std::cout << log.dump() << std::endl;
            return 0;
        }
        VkOpticalFlowSessionNV session{};
        CHECK(vkCreateOpticalFlowSessionNV(device, &desc, nullptr, &session));
        Lifetime bindings;
        bindings.undo.push_back([=] { vkDestroyOpticalFlowSessionNV(device, session, nullptr); });
        log["session"] = true;
        DEVICE(vkCreateImage);
        DEVICE(vkDestroyImage);
        DEVICE(vkCreateImageView);
        DEVICE(vkDestroyImageView);
        DEVICE(vkGetImageMemoryRequirements);
        DEVICE(vkBindImageMemory);
        DEVICE(vkAllocateMemory);
        DEVICE(vkFreeMemory);
        DEVICE(vkMapMemory);
        DEVICE(vkUnmapMemory);
        DEVICE(vkCreateBuffer);
        DEVICE(vkDestroyBuffer);
        DEVICE(vkGetBufferMemoryRequirements);
        DEVICE(vkBindBufferMemory);
        DEVICE(vkGetDeviceQueue);
        DEVICE(vkCreateCommandPool);
        DEVICE(vkDestroyCommandPool);
        DEVICE(vkAllocateCommandBuffers);
        DEVICE(vkBeginCommandBuffer);
        DEVICE(vkEndCommandBuffer);
        DEVICE(vkCmdCopyBufferToImage);
        DEVICE(vkCmdCopyImageToBuffer);
        DEVICE(vkCmdPipelineBarrier2);
        DEVICE(vkQueueSubmit);
        DEVICE(vkCreateFence);
        DEVICE(vkWaitForFences);
        DEVICE(vkResetFences);
        DEVICE(vkDestroyFence);
        LOAD(vkGetPhysicalDeviceMemoryProperties);
        VkPhysicalDeviceMemoryProperties mp{};
        vkGetPhysicalDeviceMemoryProperties(pd, &mp);
        auto allocate = [&](VkMemoryRequirements r, VkMemoryPropertyFlags flags) {
            for (uint32_t i = 0; i < mp.memoryTypeCount; ++i)
                if ((r.memoryTypeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & flags) == flags) {
                    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, r.size, i};
                    VkDeviceMemory mem{};
                    CHECK(vkAllocateMemory(device, &ai, nullptr, &mem));
                    life.undo.push_back([=] { vkFreeMemory(device, mem, nullptr); });
                    return mem;
                }
            throw std::runtime_error("required memory type unavailable");
        };
        VkQueue q{};
        vkGetDeviceQueue(device, family, 0, &q);
        uint32_t cell = desc.outputGridSize, sw = W / cell, sh = H / cell;
        VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        const VkDeviceSize markerOffset=2 * W * H + sw * sh * 8;
        bi.size = markerOffset + (markers ? 4 : 0);
        auto writeMarker = markers ? reinterpret_cast<PFN_vkCmdWriteBufferMarkerAMD>(
            vkGetDeviceProcAddr(device,"vkCmdWriteBufferMarkerAMD")) : nullptr;
        if(markers && !writeMarker) throw std::runtime_error("Missing marker command");
        bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        VkBuffer b{};
        CHECK(vkCreateBuffer(device, &bi, nullptr, &b));
        VkMemoryRequirements req{};
        vkGetBufferMemoryRequirements(device, b, &req);
        auto mem = allocate(req, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        life.undo.push_back([=] { vkDestroyBuffer(device, b, nullptr); });
        CHECK(vkBindBufferMemory(device, b, mem, 0));
        void *ptr = nullptr;
        CHECK(vkMapMemory(device, mem, 0, VK_WHOLE_SIZE, 0, &ptr));
        life.undo.push_back([=] { vkUnmapMemory(device, mem); });
        auto bytes = static_cast<uint8_t *>(ptr);
        VkImage image[3]{};
        VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        constexpr auto general = VK_IMAGE_LAYOUT_GENERAL;
        for (int i = 0; i < 3; i++) {
            VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
            VkOpticalFlowImageFormatInfoNV purpose{VK_STRUCTURE_TYPE_OPTICAL_FLOW_IMAGE_FORMAT_INFO_NV};
            purpose.usage=i==2?VK_OPTICAL_FLOW_USAGE_OUTPUT_BIT_NV:VK_OPTICAL_FLOW_USAGE_INPUT_BIT_NV;
            ci.pNext=&purpose;
            ci.imageType = VK_IMAGE_TYPE_2D;
            ci.format = i == 2 ? desc.flowVectorFormat : desc.imageFormat;
            ci.extent = i == 2 ? VkExtent3D{sw, sh, 1} : VkExtent3D{W, H, 1};
            ci.mipLevels = 1;
            ci.arrayLayers = 1;
            ci.samples = VK_SAMPLE_COUNT_1_BIT;
            ci.usage = i == 2 ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_STORAGE_BIT
                              : VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
            VkFormatProperties3 fp{VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3};
            VkFormatProperties2 props2{VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2,&fp};
            vkGetPhysicalDeviceFormatProperties2(pd,ci.format,&props2);
            VkPhysicalDeviceImageFormatInfo2 info{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
                &purpose,ci.format,ci.imageType,ci.tiling,ci.usage,ci.flags};
            VkImageFormatProperties2 formats{VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2};
            const auto supported = vkGetPhysicalDeviceImageFormatProperties2(pd,&info,&formats);
            log["images"].push_back({{"features",fp.optimalTilingFeatures},{"supported",int(supported)}});
            if (supported != VK_SUCCESS || formats.imageFormatProperties.maxExtent.width < ci.extent.width ||
                formats.imageFormatProperties.maxExtent.height < ci.extent.height)
                throw std::runtime_error("Unsupported flow image");
            VkImage im{};
            CHECK(vkCreateImage(device, &ci, nullptr, &im));
            vkGetImageMemoryRequirements(device, im, &req);
            auto m = allocate(req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            life.undo.push_back([=] { vkDestroyImage(device, im, nullptr); });
            CHECK(vkBindImageMemory(device, im, m, 0));
            VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            vi.image = im;
            vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
            vi.format = ci.format;
            vi.subresourceRange = range;
            VkImageView view{};
            CHECK(vkCreateImageView(device, &vi, nullptr, &view));
            life.undo.push_back([=] { vkDestroyImageView(device, view, nullptr); });
            auto binding = i == 0   ? VK_OPTICAL_FLOW_SESSION_BINDING_POINT_INPUT_NV
                           : i == 1 ? VK_OPTICAL_FLOW_SESSION_BINDING_POINT_REFERENCE_NV
                                    : VK_OPTICAL_FLOW_SESSION_BINDING_POINT_FLOW_VECTOR_NV;
            CHECK(vkBindOpticalFlowSessionImageNV(device, session, binding, view, general));
            image[i] = im;
        }
        if (preflight) {
            log["preflight"] = true;
            std::cout << log.dump(2) << std::endl;
            return 0;
        }
        VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, 0, family};
        VkCommandPool pool{};
        CHECK(vkCreateCommandPool(device, &pci, nullptr, &pool));
        life.undo.push_back([=] { vkDestroyCommandPool(device, pool, nullptr); });
        VkCommandBufferAllocateInfo ca{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, pool,
                                       VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
        // Optional diagnostic: retire upload, optical dispatch and readback
        // independently so a stuck operation cannot implicate all three.
        log["isolated"]=isolate;
        log["queue_family"]=family;
        log["marker"]=markers;
        ca.commandBufferCount=isolate?3u:1u;
        VkCommandBuffer commands[3]{};
        CHECK(vkAllocateCommandBuffers(device, &ca, commands));
        VkCommandBuffer cmd=commands[0];
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        CHECK(vkBeginCommandBuffer(cmd, &begin));
        auto transition = [&](int i, VkPipelineStageFlags2 src, VkAccessFlags2 read,
                              VkPipelineStageFlags2 dst, VkAccessFlags2 write) {
            VkImageMemoryBarrier2 br{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            br.srcStageMask = src;
            br.srcAccessMask = read;
            br.dstStageMask = dst;
            br.dstAccessMask = write;
            br.srcQueueFamilyIndex = br.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            br.oldLayout = src ? general : VK_IMAGE_LAYOUT_UNDEFINED;
            br.newLayout = general;
            br.image = image[i];
            br.subresourceRange = range;
            VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            dep.imageMemoryBarrierCount = 1;
            dep.pImageMemoryBarriers = &br;
            vkCmdPipelineBarrier2(cmd, &dep);
        };
        constexpr auto transfer = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                       of = VK_PIPELINE_STAGE_2_OPTICAL_FLOW_BIT_NV;
        VkBufferImageCopy copy{};
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.imageExtent = {W, H, 1};
        for (int i = 0; i < 2; i++) {
            transition(i, 0, 0, transfer, VK_ACCESS_2_TRANSFER_WRITE_BIT);
            copy.bufferOffset = i * W * H;
            vkCmdCopyBufferToImage(cmd, b, image[i], general, 1, &copy);
            transition(i, transfer, VK_ACCESS_2_TRANSFER_WRITE_BIT, of, VK_ACCESS_2_OPTICAL_FLOW_READ_BIT_NV);
        }
        transition(2, 0, 0, of, VK_ACCESS_2_OPTICAL_FLOW_WRITE_BIT_NV);
        auto nextStage = [&](unsigned index) {
            if(!isolate) return;
            if(writeMarker)
                writeMarker(cmd,VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,b,markerOffset,index);
            CHECK(vkEndCommandBuffer(cmd));
            cmd=commands[index];
            CHECK(vkBeginCommandBuffer(cmd, &begin));
        };
        nextStage(1);
        VkOpticalFlowExecuteInfoNV run{VK_STRUCTURE_TYPE_OPTICAL_FLOW_EXECUTE_INFO_NV};
        run.flags = VK_OPTICAL_FLOW_EXECUTE_DISABLE_TEMPORAL_HINTS_BIT_NV;
        vkCmdOpticalFlowExecuteNV(cmd, session, &run);
        nextStage(2);
        transition(2, of, VK_ACCESS_2_OPTICAL_FLOW_WRITE_BIT_NV, transfer, VK_ACCESS_2_TRANSFER_READ_BIT);
        copy.bufferOffset = 2 * W * H;
        copy.imageExtent = {sw, sh, 1};
        vkCmdCopyImageToBuffer(cmd, image[2], general, b, 1, &copy);
        VkMemoryBarrier2 host{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                              nullptr,
                              transfer,
                              VK_ACCESS_2_TRANSFER_WRITE_BIT,
                              VK_PIPELINE_STAGE_2_HOST_BIT,
                              VK_ACCESS_2_HOST_READ_BIT};
        VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dep.memoryBarrierCount = 1;
        dep.pMemoryBarriers = &host;
        vkCmdPipelineBarrier2(cmd, &dep);
        CHECK(vkEndCommandBuffer(cmd));
        VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = commands;
        VkFenceCreateInfo fc{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        VkFence fence{};
        CHECK(vkCreateFence(device, &fc, nullptr, &fence));
        life.undo.push_back([=] { vkDestroyFence(device, fence, nullptr); });
        auto sample = [](int x, int y) {
            uint32_t v = uint32_t(x + 512) * 0x9772af31u + uint32_t(y + 512) * 0x7e31e2afu;
            v = (v ^ (v >> 16)) * 0x45789da1u;
            return int(v >> 24);
        };
        LARGE_INTEGER freq;
        QueryPerformanceFrequency(&freq);
        bool pass = true;
        using namespace hexen::camera;
        struct Fixture {
            float x, y;
            const char *tag = "translation";
        };
        std::vector<Fixture> fixtures = {{0, 0}, {4, 0}, {-4, 0}, {0, 6}, {0, -6}, {8, -4}, {-8, 4},
                                         {0, 0}, {3.5f, -1.25f}, {-2.75f, 1.5f}, {5, -2, "rotation"},
                                         {5, 0, "foreground"}, {6, 0, "repeat"}};
        if (extended) {
            fixtures.push_back({5, -3, "hud_static"});
            fixtures.push_back({0, 0, "scene_cut"});
            fixtures.push_back({4, 2, "weak_texture"});
            fixtures.push_back({0.375f, -0.625f, "subpixel"});
        }
        if (contend_seconds > 0.0) {
            fixtures.resize(1);
            fixtures[0] = {4, -2, "translation"};
        }
        log["direction"] = "reference to input, source pixels";
        unsigned stage=0;
        const char* stageNames[]={"upload","execute","download"};
        auto waitForFlow = [&](const Fixture& f) {
            LARGE_INTEGER start{}, end{};
            QueryPerformanceCounter(&start);
            auto status = vkWaitForFences(device, 1, &fence, VK_TRUE, 3000000000ull);
            if (status != VK_SUCCESS) {
                log["live_qualified"]=false;
                QueryPerformanceCounter(&end);
                log["wait_ms"] = (end.QuadPart-start.QuadPart)*1000./freq.QuadPart;
                log["failed_stage"]=isolate?stageNames[stage]:"combined";
                log["fixture"]=f.tag;
                log["fence_result"]=int(status);
                std::cout<<log.dump(2)<<std::endl;
                std::cerr << "Optical-flow fence " << (status == VK_TIMEOUT ? "timeout" : "failure")
                          << " stage=" << (isolate?stageNames[stage]:"combined")
                          << " VkResult=" << int(status) << " fixture=" << f.tag
                          << " shift=" << f.x << "," << f.y << std::endl;
                std::_Exit(3);
            }
        };
        for (auto fixture : fixtures) {
            float dx = fixture.x, dy = fixture.y;
            const char *name = fixture.tag;
            std::string scene = name;
            auto projection = View::fit(W, H, W, H, 92);
            Rotation camera(projection, -std::atan(dx / projection.f), std::atan(dy / projection.f));
            auto reference = [&](float x, float y) {
                if (scene == "rotation")
                    return camera.source(x, y);
                if (scene == "foreground" && x > 200 && x < 410 && y > 110 && y < 275)
                    return Point{x + 4, y - 2};
                return Point{x - dx, y - dy};
            };
            auto texture = [&](int u, int v, int pass) {
                int a = scene == "repeat" ? u % 8 : u;
                if (scene == "scene_cut" && pass == 1) return sample(a + 777, v + 333);
                if (scene == "weak_texture") return 120 + (sample(a, v) & 7);
                return (sample(a / 4, v / 4) * 3 + sample(a, v)) / 4;
            };
            for (int y = 0; y < int(H); y++)
                for (int x = 0; x < int(W); x++)
                    for (int i = 0; i < 2; i++) {
                        if (scene == "hud_static" && x >= 24 && x < 180 && y >= 20 && y < 76) {
                            bytes[i * W * H + y * W + x] = uint8_t(((x * 7 + y * 13) & 127) + 64);
                            continue;
                        }
                        auto q = i ? reference(x, y) : Point{float(x), float(y)};
                        int u = int(std::floor(q.x + 64)), v = int(std::floor(q.y + 64));
                        float r = q.x + 64 - u, t = q.y + 64 - v;
                        bytes[i * W * H + y * W + x] = uint8_t(
                            std::lround((1 - t) * ((1 - r) * texture(u, v, i) + r * texture(u + 1, v, i)) +
                                        t * ((1 - r) * texture(u, v + 1, i) + r * texture(u + 1, v + 1, i))));
                    }
            if (contend_seconds > 0.0) {
                for (int w = 0; w < 4; ++w) {
                    CHECK(vkResetFences(device, 1, &fence));
                    CHECK(vkQueueSubmit(q, 1, &submit, fence));
                    waitForFlow(fixture);
                }
                if (!ready_file.empty()) { LARGE_INTEGER rts_qpc{}; QueryPerformanceCounter(&rts_qpc); std::ofstream rf(ready_file); rf << rts_qpc.QuadPart << "\n"; }
                LARGE_INTEGER t0{}, tnow{};
                QueryPerformanceCounter(&t0);
                const LONGLONG dur = LONGLONG(contend_seconds * double(freq.QuadPart));
                std::vector<double> rts;
                while (true) {
                    QueryPerformanceCounter(&tnow);
                    if (tnow.QuadPart - t0.QuadPart >= dur) break;
                    LARGE_INTEGER s0{}, s1{};
                    QueryPerformanceCounter(&s0);
                    CHECK(vkResetFences(device, 1, &fence));
                    CHECK(vkQueueSubmit(q, 1, &submit, fence));
                    waitForFlow(fixture);
                    QueryPerformanceCounter(&s1);
                    rts.push_back(1000. * (s1.QuadPart - s0.QuadPart) / freq.QuadPart);
                }
                QueryPerformanceCounter(&tnow);
                std::sort(rts.begin(), rts.end());
                auto pct = [&](double p) { return rts.empty() ? 0.0 : rts[std::min(rts.size() - 1, size_t(std::ceil(p * rts.size())) - 1)]; };
                double wall_s = double(tnow.QuadPart - t0.QuadPart) / double(freq.QuadPart);
                log["contend"] = {
                    {"seconds", wall_s},
                    {"iters", rts.size()},
                    {"executions_per_s", wall_s > 0 ? double(rts.size()) / wall_s : 0.0},
                    {"roundtrip_p50_ms", pct(0.50)},
                    {"roundtrip_p95_ms", pct(0.95)},
                    {"roundtrip_p99_ms", pct(0.99)},
                    {"roundtrip_max_ms", rts.empty() ? 0.0 : rts.back()},
                };
                std::cout << log.dump(2) << std::endl;
                return 0;
            }
            LARGE_INTEGER a, z;
            QueryPerformanceCounter(&a);
            for(stage=0;stage<ca.commandBufferCount;stage++) {
                submit.pCommandBuffers=&commands[stage];
                CHECK(vkResetFences(device, 1, &fence));
                CHECK(vkQueueSubmit(q, 1, &submit, fence));
                waitForFlow(fixture);
                if(markers && stage<2) {
                    uint32_t value=0;
                    std::memcpy(&value,bytes+markerOffset,4);
                    if(value!=stage+1) throw std::runtime_error("Unexpected retired GPU marker");
                }
                if(isolate && log["cases"].empty())
                    std::cerr << "Completed " << stageNames[stage] << " marker="
                              << (markers && stage<2 ? stage+1 : 0) << std::endl;
            }
            QueryPerformanceCounter(&z);
            auto data = reinterpret_cast<__fp16 *>(bytes + 2 * W * H);
            double error = 0, sum[4]{};
            int count = 0, bad = 0;
            for (uint32_t y = 4; y < sh - 4; y++)
                for (uint32_t x = 4; x < sw - 4; x++) {
                    auto pair = data + 4 * (y * sw + x);
                    for (int j = 0; j < 4; j++)
                        sum[j] += float(pair[j]);
                    // Measured reference-to-input displacement in source pixels.
                    float px = (x + .5f) * cell - .5f, py = (y + .5f) * cell - .5f;
                    auto source = reference(px, py);
                    double e = std::hypot(float(pair[0]) + px - source.x, float(pair[1]) + py - source.y);
                    if (!std::isfinite(e))
                        throw std::runtime_error("non-finite optical flow");
                    error += e;
                    bad += e > 1;
                    count++;
                }
            for (auto &v : sum)
                v /= count;
            log["cases"].push_back({{"fixture", name},
                                    {"shift", {dx, dy}},
                                    {"mean", sum},
                                    {"epe", error / count},
                                    {"bad", double(bad) / count},
                                    {"roundtrip_ms", 1000. * (z.QuadPart - a.QuadPart) / freq.QuadPart}});
            if (scene == "translation")
                pass &= error / count < .5 && bad < count * .05;
        }
        log["translation_passed"] = pass;
        log["live_qualified"] = false;
        std::cout << log.dump(2) << std::endl;
        return pass ? 0 : 2;
    } catch (const std::exception &e) {
        log["error"] = e.what();
        std::cout << log.dump(2) << std::endl;
        return 1;
    }
}
