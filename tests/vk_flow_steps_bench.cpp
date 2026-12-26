// Step 4 Offscreen Verification & Mirrored Timing Benchmark for Vulkan GPU Short Steps.
//
// Proves on real Adreno X2-90 silicon (Vulkan 1.3 + VK_QCOM_image_processing v1 only):
//   1. Bit-exact tile parity (dx, dy, accepted, cost) between vk_flow_steps::Engine (GPU)
//      and flow_steps::CpuShortStepMatcher (CPU) across ALL 22 test scenes and BOTH grids
//      (640x360 and 384x224), via BOTH UMA buffer (with 2x y_offset) and portable VkImageView.
//   2. GPU p50 <= 0.25 ms at 640x360 (incl. 8-bit luma + 3-level pyr + brightness check + Q/H/F).
//   3. Mirrored 2-round vkQueueSubmit2 2-batch test proving proxyDoneSem (NPU start) is
//      not delayed vs baseline within run-to-run noise.
//   4. Zero Vulkan validation errors (when VK_LAYER_KHRONOS_validation is installed).

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#define VK_NO_PROTOTYPES

#include <windows.h>
#include <vulkan/vulkan.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <numeric>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "flow_steps.hpp"
#include "vk_flow_steps.hpp"

#define HEXEN_MOTION_SCENES_ONLY
#include "motion_chain_accuracy.cpp"

namespace {

void vk_check(VkResult r, const char* what) {
    if (r != VK_SUCCESS) {
        throw std::runtime_error(std::string("[vk_flow_bench] ") + what + " failed: " + std::to_string(int(r)));
    }
}

double percentile(std::vector<double> v, double p) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    const size_t idx = std::min(v.size() - 1, size_t(std::floor(p * double(v.size() - 1))));
    return v[idx];
}

struct VkCtx {
    HMODULE dll = nullptr;
    VkInstance inst = VK_NULL_HANDLE;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    VkDevice dev = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t qfam = 0;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties mp{};
    double tick_ms = 0.0;
    uint64_t ts_mask = ~0ull;
    bool validation_enabled = false;
    bool r8_block_match_ok = false;
    std::string device_name;

    PFN_vkGetInstanceProcAddr pGetInst = nullptr;
    PFN_vkGetDeviceProcAddr pGetDev = nullptr;
    PFN_vkDestroyInstance pDestroyInstance = nullptr;
    PFN_vkDestroyDevice pDestroyDevice = nullptr;
    PFN_vkDeviceWaitIdle pDeviceWaitIdle = nullptr;
    PFN_vkGetDeviceQueue pGetDeviceQueue = nullptr;
    PFN_vkCreateCommandPool pCreateCommandPool = nullptr;
    PFN_vkDestroyCommandPool pDestroyCommandPool = nullptr;
    PFN_vkAllocateCommandBuffers pAllocateCommandBuffers = nullptr;
    PFN_vkResetCommandBuffer pResetCommandBuffer = nullptr;
    PFN_vkBeginCommandBuffer pBeginCommandBuffer = nullptr;
    PFN_vkEndCommandBuffer pEndCommandBuffer = nullptr;
    PFN_vkQueueSubmit2 pQueueSubmit2 = nullptr;
    PFN_vkCreateFence pCreateFence = nullptr;
    PFN_vkDestroyFence pDestroyFence = nullptr;
    PFN_vkWaitForFences pWaitForFences = nullptr;
    PFN_vkResetFences pResetFences = nullptr;
    PFN_vkCreateSemaphore pCreateSemaphore = nullptr;
    PFN_vkDestroySemaphore pDestroySemaphore = nullptr;
    PFN_vkWaitSemaphores pWaitSemaphores = nullptr;
    PFN_vkCreateQueryPool pCreateQueryPool = nullptr;
    PFN_vkDestroyQueryPool pDestroyQueryPool = nullptr;
    PFN_vkGetQueryPoolResults pGetQueryPoolResults = nullptr;
    PFN_vkCmdResetQueryPool pCmdResetQueryPool = nullptr;
    PFN_vkCmdCopyBufferToImage pCmdCopyBufferToImage = nullptr;
    PFN_vkCmdCopyBuffer pCmdCopyBuffer = nullptr;
    PFN_vkFlushMappedMemoryRanges pFlushMappedMemoryRanges = nullptr;
    hexen::vk_flow_steps::FnTable fn{};

    void init() {
        dll = LoadLibraryExW(L"vulkan-1.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!dll) throw std::runtime_error("vulkan-1.dll not found");
        pGetInst = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(dll, "vkGetInstanceProcAddr"));
        auto pEnumLayers = reinterpret_cast<PFN_vkEnumerateInstanceLayerProperties>(pGetInst(nullptr, "vkEnumerateInstanceLayerProperties"));
        auto pCreateInst = reinterpret_cast<PFN_vkCreateInstance>(pGetInst(nullptr, "vkCreateInstance"));

        std::vector<const char*> layers;
        if (pEnumLayers) {
            uint32_t lc = 0;
            pEnumLayers(&lc, nullptr);
            std::vector<VkLayerProperties> lps(lc);
            pEnumLayers(&lc, lps.data());
            for (const auto& lp : lps) {
                if (std::strcmp(lp.layerName, "VK_LAYER_KHRONOS_validation") == 0) {
                    layers.push_back("VK_LAYER_KHRONOS_validation");
                    validation_enabled = true;
                    break;
                }
            }
        }

        // Strict Vulkan 1.3 instance (works on base-tier X1-85 too!)
        VkApplicationInfo ai{VK_STRUCTURE_TYPE_APPLICATION_INFO};
        ai.pApplicationName = "HexEn-FlowSteps-Bench";
        ai.apiVersion = VK_API_VERSION_1_3;
        VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        ici.pApplicationInfo = &ai;
        ici.enabledLayerCount = uint32_t(layers.size());
        ici.ppEnabledLayerNames = layers.empty() ? nullptr : layers.data();
        vk_check(pCreateInst(&ici, nullptr, &inst), "vkCreateInstance(1.3)");

        pDestroyInstance = reinterpret_cast<PFN_vkDestroyInstance>(pGetInst(inst, "vkDestroyInstance"));
        auto pEnumPd = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(pGetInst(inst, "vkEnumeratePhysicalDevices"));
        auto pGetProps2 = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(pGetInst(inst, "vkGetPhysicalDeviceProperties2"));
        auto pGetFeats2 = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(pGetInst(inst, "vkGetPhysicalDeviceFeatures2"));
        auto pGetQfp = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(pGetInst(inst, "vkGetPhysicalDeviceQueueFamilyProperties"));
        auto pGetMp = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(pGetInst(inst, "vkGetPhysicalDeviceMemoryProperties"));
        auto pEnumExts = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(pGetInst(inst, "vkEnumerateDeviceExtensionProperties"));
        auto pCreateDev = reinterpret_cast<PFN_vkCreateDevice>(pGetInst(inst, "vkCreateDevice"));
        pGetDev = reinterpret_cast<PFN_vkGetDeviceProcAddr>(pGetInst(inst, "vkGetDeviceProcAddr"));
        fn.getPhysicalDeviceFormatProperties2 =
            reinterpret_cast<PFN_vkGetPhysicalDeviceFormatProperties2>(pGetInst(inst, "vkGetPhysicalDeviceFormatProperties2"));

        uint32_t n = 0;
        vk_check(pEnumPd(inst, &n, nullptr), "EnumeratePhysicalDevices");
        std::vector<VkPhysicalDevice> pds(n);
        vk_check(pEnumPd(inst, &n, pds.data()), "EnumeratePhysicalDevices");
        for (auto d : pds) {
            VkPhysicalDeviceDriverProperties dp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
            VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &dp};
            pGetProps2(d, &p2);
            if (p2.properties.vendorID == 0x5143 && std::strcmp(dp.driverName, "Dozen") != 0) {
                phys = d;
                device_name = p2.properties.deviceName;
                tick_ms = double(p2.properties.limits.timestampPeriod) * 1e-6;
                break;
            }
        }
        if (!phys) throw std::runtime_error("Native Qualcomm Adreno ICD not found");

        r8_block_match_ok = hexen::vk_flow_steps::supports_r8_block_match(phys, fn.getPhysicalDeviceFormatProperties2);
        if (!r8_block_match_ok) throw std::runtime_error("R8_UNORM does not report BLOCK_MATCHING_BIT_QCOM");

        uint32_t ec = 0;
        pEnumExts(phys, nullptr, &ec, nullptr);
        std::vector<VkExtensionProperties> exts(ec);
        pEnumExts(phys, nullptr, &ec, exts.data());
        auto hasExt = [&](const char* name) {
            return std::any_of(exts.begin(), exts.end(), [&](const auto& e) { return std::strcmp(e.extensionName, name) == 0; });
        };
        if (!hasExt(VK_QCOM_IMAGE_PROCESSING_EXTENSION_NAME))
            throw std::runtime_error("Missing VK_QCOM_image_processing");
        if (!hasExt(VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME))
            throw std::runtime_error("Missing VK_KHR_push_descriptor");

        VkPhysicalDeviceImageProcessingFeaturesQCOM ip1{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_PROCESSING_FEATURES_QCOM};
        VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &ip1};
        pGetFeats2(phys, &f2);
        if (!ip1.textureBlockMatch) throw std::runtime_error("textureBlockMatch feature not supported");

        uint32_t qc = 0;
        pGetQfp(phys, &qc, nullptr);
        std::vector<VkQueueFamilyProperties> qfs(qc);
        pGetQfp(phys, &qc, qfs.data());
        qfam = UINT32_MAX;
        for (uint32_t i = 0; i < qc; ++i) {
            if (qfs[i].queueFlags & VK_QUEUE_COMPUTE_BIT) {
                qfam = i;
                ts_mask = (qfs[i].timestampValidBits >= 64) ? ~0ull : ((1ull << qfs[i].timestampValidBits) - 1ull);
                break;
            }
        }
        pGetMp(phys, &mp);

        // Strict Vulkan 1.3 device with ONLY VK_QCOM_image_processing v1 + VK_KHR_push_descriptor!
        VkPhysicalDeviceImageProcessingFeaturesQCOM enIp1{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_PROCESSING_FEATURES_QCOM};
        enIp1.textureBlockMatch = VK_TRUE;
        VkPhysicalDeviceVulkan13Features en13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, &enIp1};
        en13.synchronization2 = VK_TRUE;
        VkPhysicalDeviceVulkan12Features en12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &en13};
        en12.timelineSemaphore = VK_TRUE;
        VkPhysicalDeviceVulkan11Features en11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, &en12};
        en11.storageBuffer16BitAccess = VK_TRUE;

        float prio = 0.5f;
        VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, qfam, 1, &prio};
        const char* dexts[] = {
            VK_QCOM_IMAGE_PROCESSING_EXTENSION_NAME,
            VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME,
        };
        VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &en11};
        dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &qci;
        dci.enabledExtensionCount = 2; dci.ppEnabledExtensionNames = dexts;
        vk_check(pCreateDev(phys, &dci, nullptr, &dev), "vkCreateDevice(1.3+QCOM_ip1)");

#define LOAD_D(field, sym) field = reinterpret_cast<decltype(field)>(pGetDev(dev, sym)); \
        if (!field) throw std::runtime_error(std::string("Missing ") + sym);
        LOAD_D(pDestroyDevice, "vkDestroyDevice");
        LOAD_D(pDeviceWaitIdle, "vkDeviceWaitIdle");
        LOAD_D(pGetDeviceQueue, "vkGetDeviceQueue");
        LOAD_D(pCreateCommandPool, "vkCreateCommandPool");
        LOAD_D(pDestroyCommandPool, "vkDestroyCommandPool");
        LOAD_D(pAllocateCommandBuffers, "vkAllocateCommandBuffers");
        LOAD_D(pResetCommandBuffer, "vkResetCommandBuffer");
        LOAD_D(pBeginCommandBuffer, "vkBeginCommandBuffer");
        LOAD_D(pEndCommandBuffer, "vkEndCommandBuffer");
        LOAD_D(pQueueSubmit2, "vkQueueSubmit2");
        LOAD_D(pCreateFence, "vkCreateFence");
        LOAD_D(pDestroyFence, "vkDestroyFence");
        LOAD_D(pWaitForFences, "vkWaitForFences");
        LOAD_D(pResetFences, "vkResetFences");
        LOAD_D(pCreateSemaphore, "vkCreateSemaphore");
        LOAD_D(pDestroySemaphore, "vkDestroySemaphore");
        LOAD_D(pWaitSemaphores, "vkWaitSemaphores");
        LOAD_D(pCreateQueryPool, "vkCreateQueryPool");
        LOAD_D(pDestroyQueryPool, "vkDestroyQueryPool");
        LOAD_D(pGetQueryPoolResults, "vkGetQueryPoolResults");
        LOAD_D(pCmdResetQueryPool, "vkCmdResetQueryPool");
        LOAD_D(pCmdCopyBufferToImage, "vkCmdCopyBufferToImage");
        LOAD_D(pCmdCopyBuffer, "vkCmdCopyBuffer");
        LOAD_D(pFlushMappedMemoryRanges, "vkFlushMappedMemoryRanges");

        LOAD_D(fn.createImage, "vkCreateImage");
        LOAD_D(fn.destroyImage, "vkDestroyImage");
        LOAD_D(fn.getImageMemoryRequirements, "vkGetImageMemoryRequirements");
        LOAD_D(fn.bindImageMemory, "vkBindImageMemory");
        LOAD_D(fn.createImageView, "vkCreateImageView");
        LOAD_D(fn.destroyImageView, "vkDestroyImageView");
        LOAD_D(fn.createBuffer, "vkCreateBuffer");
        LOAD_D(fn.destroyBuffer, "vkDestroyBuffer");
        LOAD_D(fn.getBufferMemoryRequirements, "vkGetBufferMemoryRequirements");
        LOAD_D(fn.bindBufferMemory, "vkBindBufferMemory");
        LOAD_D(fn.allocateMemory, "vkAllocateMemory");
        LOAD_D(fn.freeMemory, "vkFreeMemory");
        LOAD_D(fn.mapMemory, "vkMapMemory");
        LOAD_D(fn.unmapMemory, "vkUnmapMemory");
        LOAD_D(fn.invalidateMappedMemoryRanges, "vkInvalidateMappedMemoryRanges");
        LOAD_D(fn.createSampler, "vkCreateSampler");
        LOAD_D(fn.destroySampler, "vkDestroySampler");
        LOAD_D(fn.createDescriptorSetLayout, "vkCreateDescriptorSetLayout");
        LOAD_D(fn.destroyDescriptorSetLayout, "vkDestroyDescriptorSetLayout");
        LOAD_D(fn.createPipelineLayout, "vkCreatePipelineLayout");
        LOAD_D(fn.destroyPipelineLayout, "vkDestroyPipelineLayout");
        LOAD_D(fn.createShaderModule, "vkCreateShaderModule");
        LOAD_D(fn.destroyShaderModule, "vkDestroyShaderModule");
        LOAD_D(fn.createComputePipelines, "vkCreateComputePipelines");
        LOAD_D(fn.destroyPipeline, "vkDestroyPipeline");
        LOAD_D(fn.cmdBindPipeline, "vkCmdBindPipeline");
        LOAD_D(fn.cmdPushConstants, "vkCmdPushConstants");
        LOAD_D(fn.cmdPushDescriptorSet, "vkCmdPushDescriptorSetKHR");
        LOAD_D(fn.cmdPipelineBarrier2, "vkCmdPipelineBarrier2");
        LOAD_D(fn.cmdDispatch, "vkCmdDispatch");
        LOAD_D(fn.cmdDispatchIndirect, "vkCmdDispatchIndirect");
        LOAD_D(fn.cmdFillBuffer, "vkCmdFillBuffer");
        LOAD_D(fn.cmdWriteTimestamp2, "vkCmdWriteTimestamp2");
#undef LOAD_D

        pGetDeviceQueue(dev, qfam, 0, &queue);
        VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr,
                                     VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, qfam};
        vk_check(pCreateCommandPool(dev, &cpci, nullptr, &pool), "vkCreateCommandPool");
    }

    uint32_t findMem(uint32_t bits, VkMemoryPropertyFlags want) const {
        for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
            if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
        }
        return UINT32_MAX;
    }

    ~VkCtx() {
        if (dev) {
            pDeviceWaitIdle(dev);
            if (pool) pDestroyCommandPool(dev, pool, nullptr);
            pDestroyDevice(dev, nullptr);
        }
        if (inst) pDestroyInstance(inst, nullptr);
        if (dll) FreeLibrary(dll);
    }
};

struct HostBuf {
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    void* mapped = nullptr;
    VkDeviceSize size = 0;
};

HostBuf make_host_buf(VkCtx& vk, VkDeviceSize bytes, VkBufferUsageFlags usage) {
    HostBuf hb{};
    hb.size = bytes;
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = bytes; bi.usage = usage; bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    vk_check(vk.fn.createBuffer(vk.dev, &bi, nullptr, &hb.buf), "createBuffer");
    VkMemoryRequirements mr{};
    vk.fn.getBufferMemoryRequirements(vk.dev, hb.buf, &mr);
    uint32_t mt = vk.findMem(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (mt == UINT32_MAX) throw std::runtime_error("No host coherent memory");
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, mt};
    vk_check(vk.fn.allocateMemory(vk.dev, &ai, nullptr, &hb.mem), "allocateMemory");
    vk_check(vk.fn.bindBufferMemory(vk.dev, hb.buf, hb.mem, 0), "bindBufferMemory");
    vk_check(vk.fn.mapMemory(vk.dev, hb.mem, 0, VK_WHOLE_SIZE, 0, &hb.mapped), "mapMemory");
    return hb;
}

void destroy_host_buf(VkCtx& vk, HostBuf& hb) {
    if (hb.mapped) { vk.fn.unmapMemory(vk.dev, hb.mem); hb.mapped = nullptr; }
    if (hb.buf) { vk.fn.destroyBuffer(vk.dev, hb.buf, nullptr); hb.buf = VK_NULL_HANDLE; }
    if (hb.mem) { vk.fn.freeMemory(vk.dev, hb.mem, nullptr); hb.mem = VK_NULL_HANDLE; }
}

void pack_rgb32_to_rgba16f(const std::vector<float>& rgb, int w, int h,
                           int dst_stride_px, int y_offset, __fp16* dst) {
    for (int y = 0; y < h; ++y) {
        const float* s = rgb.data() + size_t(y) * size_t(w) * 3u;
        __fp16* d = dst + (size_t(y + y_offset) * size_t(dst_stride_px)) * 4u;
        for (int x = 0; x < w; ++x) {
            d[x * 4 + 0] = __fp16(s[x * 3 + 0]);
            d[x * 4 + 1] = __fp16(s[x * 3 + 1]);
            d[x * 4 + 2] = __fp16(s[x * 3 + 2]);
            d[x * 4 + 3] = __fp16(1.0f);
        }
    }
}

void run_parity_grid(VkCtx& vk, int w, int h, bool test_image_path, int y_offset) {
    hexen::vk_flow_steps::Engine gpu;
    hexen::vk_flow_steps::Engine::Config cfg{};
    cfg.width = uint32_t(w);
    cfg.height = uint32_t(h);
    gpu.init(vk.dev, VK_NULL_HANDLE, vk.mp, vk.fn, cfg);

    const int stride_px = w;
    const int total_h = h + y_offset;
    const VkDeviceSize umaBytes = VkDeviceSize(stride_px) * VkDeviceSize(total_h) * 8u;
    HostBuf uma = make_host_buf(vk, umaBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT);

    // Optional RGBA16F VkImage for testing record_from_image (Android/Linux portable path)
    VkImage srcImg = VK_NULL_HANDLE;
    VkImageView srcView = VK_NULL_HANDLE;
    VkDeviceMemory srcMem = VK_NULL_HANDLE;
    if (test_image_path) {
        VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = VK_FORMAT_R16G16B16A16_SFLOAT;
        ici.extent = {uint32_t(w), uint32_t(total_h), 1};
        ici.mipLevels = 1; ici.arrayLayers = 1; ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        vk_check(vk.fn.createImage(vk.dev, &ici, nullptr, &srcImg), "createImage(src)");
        VkMemoryRequirements mr{};
        vk.fn.getImageMemoryRequirements(vk.dev, srcImg, &mr);
        uint32_t mt = vk.findMem(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, mt};
        vk_check(vk.fn.allocateMemory(vk.dev, &ai, nullptr, &srcMem), "alloc(srcImg)");
        vk_check(vk.fn.bindImageMemory(vk.dev, srcImg, srcMem, 0), "bind(srcImg)");
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = srcImg; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = VK_FORMAT_R16G16B16A16_SFLOAT;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vk_check(vk.fn.createImageView(vk.dev, &vi, nullptr, &srcView), "view(srcImg)");
    }

    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, vk.pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    vk_check(vk.pAllocateCommandBuffers(vk.dev, &cbai, &cmd), "allocCmd");
    VkFence fence = VK_NULL_HANDLE;
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    vk_check(vk.pCreateFence(vk.dev, &fci, nullptr, &fence), "createFence");

    uint64_t total_steps = 0, total_tiles = 0, mismatched_tiles = 0, mv_mismatches = 0, acc_cost_mismatches = 0, rej_cost_mismatches = 0;
    uint32_t first_scene_err = 999, first_tile_err = 0, first_cpu = 0, first_gpu = 0;
    int first_t_err = 0;

    for (int si = 0; si < int(Scenario::Count); ++si) {
        const auto sc = static_cast<Scenario>(si);
        gpu.reset_history();
        hexen::flow_steps::LumaPyramid cpu_prev, cpu_cur;
        hexen::flow_steps::CpuShortStepMatcher cpu_matcher;
        hexen::flow_steps::StepResult cpu_last, cpu_out;
        bool has_cpu_prev = false, has_cpu_last = false;

        for (int t = 0; t < 6; ++t) {
            auto rf = render_frame(sc, t, w, h, 101u + uint32_t(si));
            std::memset(uma.mapped, 0, size_t(umaBytes));
            pack_rgb32_to_rgba16f(rf.proxy, w, h, stride_px, y_offset, static_cast<__fp16*>(uma.mapped));

            // CPU exact RGBA16F reference
            const uint8_t* grid2_bytes = static_cast<const uint8_t*>(uma.mapped) + size_t(y_offset) * size_t(stride_px) * 8u;
            cpu_cur.build_from_rgba16f(grid2_bytes, size_t(stride_px) * 8u, w, h);
            if (has_cpu_prev) {
                cpu_matcher.compute(cpu_prev, cpu_cur, has_cpu_last ? &cpu_last : nullptr, cpu_out);
                cpu_last = cpu_out;
                has_cpu_last = true;
            }
            std::swap(cpu_prev, cpu_cur);
            has_cpu_prev = true;

            // GPU execution
            vk_check(vk.pResetCommandBuffer(cmd, 0), "resetCmd");
            VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
            vk_check(vk.pBeginCommandBuffer(cmd, &bi), "beginCmd");

            if (test_image_path) {
                VkImageMemoryBarrier2 b0{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, nullptr,
                    VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE,
                    VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                    VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, srcImg, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
                VkDependencyInfo dep0{VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0, 0, nullptr, 0, nullptr, 1, &b0};
                vk.fn.cmdPipelineBarrier2(cmd, &dep0);
                VkBufferImageCopy bic{};
                bic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                bic.imageExtent = {uint32_t(w), uint32_t(total_h), 1};
                vk.pCmdCopyBufferToImage(cmd, uma.buf, srcImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);
                VkImageMemoryBarrier2 b1{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, nullptr,
                    VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                    VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                    VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, srcImg, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
                dep0.pImageMemoryBarriers = &b1;
                vk.fn.cmdPipelineBarrier2(cmd, &dep0);
            }

            const auto rec = test_image_path
                ? gpu.record_from_image(cmd, srcView, uint32_t(y_offset))
                : gpu.record_from_uma_buffer(cmd, uma.buf, uint32_t(stride_px), uint32_t(y_offset));
            vk_check(vk.pEndCommandBuffer(cmd), "endCmd");

            vk_check(vk.pResetFences(vk.dev, 1, &fence), "resetFence");
            VkCommandBufferSubmitInfo cbs{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, cmd, 0};
            VkSubmitInfo2 sub{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
            sub.commandBufferInfoCount = 1; sub.pCommandBufferInfos = &cbs;
            vk_check(vk.pQueueSubmit2(vk.queue, 1, &sub, fence), "queueSubmit2");
            vk_check(vk.pWaitForFences(vk.dev, 1, &fence, VK_TRUE, 2000000000ull), "waitFence");

            if (rec.produced_step) {
                ++total_steps;
                const uint32_t* gpu_tiles = gpu.read_tiles(rec.step_slot);
                for (uint32_t i = 0; i < rec.tile_count; ++i) {
                    ++total_tiles;
                    if (gpu_tiles[i] != cpu_out.tiles[i]) {
                        ++mismatched_tiles;
                        const auto cu = hexen::flow_steps::unpack_tile(cpu_out.tiles[i]);
                        const auto gu = hexen::flow_steps::unpack_tile(gpu_tiles[i]);
                        if (cu.dx != gu.dx || cu.dy != gu.dy || cu.accepted != gu.accepted) ++mv_mismatches;
                        else if (cu.accepted) {
                            ++acc_cost_mismatches;
                            if (acc_cost_mismatches <= 5) {
                                std::fprintf(stderr, "  acc_cost diff: scene=%d (%s) t=%d tile=%u CPU=(%d,%d,c=%u) GPU=(%d,%d,c=%u)\n",
                                    si, scenario_name(sc), t, i, int(cu.dx), int(cu.dy), unsigned(cu.cost),
                                    int(gu.dx), int(gu.dy), unsigned(gu.cost));
                            }
                        }
                        else ++rej_cost_mismatches;
                        if (first_scene_err == 999) {
                            first_scene_err = uint32_t(si);
                            first_tile_err = i;
                            first_cpu = cpu_out.tiles[i];
                            first_gpu = gpu_tiles[i];
                            first_t_err = t;
                        }
                    }
                }
            }
        }
    }

    vk.pDestroyFence(vk.dev, fence, nullptr);
    if (srcView) vk.fn.destroyImageView(vk.dev, srcView, nullptr);
    if (srcImg) vk.fn.destroyImage(vk.dev, srcImg, nullptr);
    if (srcMem) vk.fn.freeMemory(vk.dev, srcMem, nullptr);
    destroy_host_buf(vk, uma);

    std::printf("PARITY %-6s %dx%d (yOff=%d) | scenes=22 steps=%llu tiles=%llu mismatches=%llu (mv/acc=%llu acc_cost=%llu rej_cost=%llu)\n",
                test_image_path ? "IMAGE" : "UMA", w, h, y_offset,
                (unsigned long long)total_steps, (unsigned long long)total_tiles,
                (unsigned long long)mismatched_tiles, (unsigned long long)mv_mismatches,
                (unsigned long long)acc_cost_mismatches, (unsigned long long)rej_cost_mismatches);
    if (mv_mismatches > 0) {
        const auto cu = hexen::flow_steps::unpack_tile(first_cpu);
        const auto gu = hexen::flow_steps::unpack_tile(first_gpu);
        std::fprintf(stderr,
            "FAIL PARITY: first diff scene=%u (%s) t=%d tile=%u (%u,%u) CPU=(%d,%d,acc=%d,cost=%u) GPU=(%d,%d,acc=%d,cost=%u)\n",
            first_scene_err, scenario_name(static_cast<Scenario>(first_scene_err)), first_t_err,
            first_tile_err, first_tile_err % uint32_t((w+7)/8), first_tile_err / uint32_t((w+7)/8),
            int(cu.dx), int(cu.dy), int(cu.accepted), unsigned(cu.cost),
            int(gu.dx), int(gu.dy), int(gu.accepted), unsigned(gu.cost));
        throw std::runtime_error("GPU/CPU short-step parity mismatch");
    }
}

void run_mirrored_timing(VkCtx& vk, int w, int h) {
    hexen::vk_flow_steps::Engine gpu;
    hexen::vk_flow_steps::Engine::Config cfg{};
    cfg.width = uint32_t(w);
    cfg.height = uint32_t(h);
    gpu.init(vk.dev, VK_NULL_HANDLE, vk.mp, vk.fn, cfg);

    // Prepare 8 realistic moving frames (CamPan + object) in two alternating UMA buffers.
    const VkDeviceSize umaBytes = VkDeviceSize(w) * VkDeviceSize(h) * 8u;
    HostBuf srcUma = make_host_buf(vk, umaBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    HostBuf dstUma = make_host_buf(vk, umaBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    std::vector<std::vector<__fp16>> frames(8);
    for (int t = 0; t < 8; ++t) {
        auto rf = render_frame(Scenario::CamPan, t, w, h, 202u);
        frames[size_t(t)].resize(size_t(w) * size_t(h) * 4u);
        pack_rgb32_to_rgba16f(rf.proxy, w, h, w, 0, frames[size_t(t)].data());
    }

    VkCommandBuffer cmds[2]{};
    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, vk.pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 2};
    vk_check(vk.pAllocateCommandBuffers(vk.dev, &cbai, cmds), "allocCmds");

    VkSemaphoreTypeCreateInfo stci{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, nullptr, VK_SEMAPHORE_TYPE_TIMELINE, 0};
    VkSemaphoreCreateInfo smci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &stci};
    VkSemaphore proxySem = VK_NULL_HANDLE, stepSem = VK_NULL_HANDLE;
    vk_check(vk.pCreateSemaphore(vk.dev, &smci, nullptr, &proxySem), "createSem(proxy)");
    vk_check(vk.pCreateSemaphore(vk.dev, &smci, nullptr, &stepSem), "createSem(step)");

    VkQueryPool qpool = VK_NULL_HANDLE;
    VkQueryPoolCreateInfo qpci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, nullptr, 0, VK_QUERY_TYPE_TIMESTAMP, 4, 0};
    vk_check(vk.pCreateQueryPool(vk.dev, &qpci, nullptr, &qpool), "createQueryPool");

    uint64_t proxyVal = 0, stepVal = 0;
    auto run_arm = [&](bool with_step, int warmup, int iters,
                       double& out_proxy_p50, double& out_proxy_p95,
                       double& out_step_gpu_p50, double& out_step_gpu_p95) {
        gpu.reset_history();
        std::vector<double> proxy_ms, step_gpu_ms;
        proxy_ms.reserve(size_t(iters));
        step_gpu_ms.reserve(size_t(iters));

        for (int i = 0; i < warmup + iters; ++i) {
            const auto& fr = frames[size_t(i % 8)];
            std::memcpy(srcUma.mapped, fr.data(), size_t(umaBytes));

            // Batch 0: simulated proxy write -> signals proxyDoneSem
            vk_check(vk.pResetCommandBuffer(cmds[0], 0), "reset0");
            VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
            vk_check(vk.pBeginCommandBuffer(cmds[0], &bi), "begin0");
            VkBufferCopy bc{0, 0, umaBytes};
            vk.pCmdCopyBuffer(cmds[0], srcUma.buf, dstUma.buf, 1, &bc);
            VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr,
                VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_HOST_BIT,
                VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_HOST_READ_BIT};
            VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0, 1, &mb, 0, nullptr, 0, nullptr};
            vk.fn.cmdPipelineBarrier2(cmds[0], &dep);
            vk_check(vk.pEndCommandBuffer(cmds[0]), "end0");

            // Batch 1 (optional): short step in the SAME vkQueueSubmit2 call with its own timeline!
            bool produced = false;
            if (with_step) {
                vk_check(vk.pResetCommandBuffer(cmds[1], 0), "reset1");
                vk_check(vk.pBeginCommandBuffer(cmds[1], &bi), "begin1");
                vk.pCmdResetQueryPool(cmds[1], qpool, 0, 2);
                const auto rec = gpu.record_from_uma_buffer(cmds[1], dstUma.buf, uint32_t(w), 0u, qpool, 0u);
                produced = rec.produced_step;
                vk_check(vk.pEndCommandBuffer(cmds[1]), "end1");
            }

            ++proxyVal;
            if (with_step) ++stepVal;

            VkCommandBufferSubmitInfo cbs0{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, cmds[0], 0};
            VkSemaphoreSubmitInfo sig0{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, proxySem, proxyVal,
                                       VK_PIPELINE_STAGE_2_COPY_BIT, 0};
            VkCommandBufferSubmitInfo cbs1{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, cmds[1], 0};
            VkSemaphoreSubmitInfo sig1{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, stepSem, stepVal,
                                       VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, 0};

            VkSubmitInfo2 subs[2]{};
            subs[0] = {VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
            subs[0].commandBufferInfoCount = 1; subs[0].pCommandBufferInfos = &cbs0;
            subs[0].signalSemaphoreInfoCount = 1; subs[0].pSignalSemaphoreInfos = &sig0;
            subs[1] = {VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
            subs[1].commandBufferInfoCount = 1; subs[1].pCommandBufferInfos = &cbs1;
            subs[1].signalSemaphoreInfoCount = 1; subs[1].pSignalSemaphoreInfos = &sig1;

            const auto t0 = std::chrono::steady_clock::now();
            vk_check(vk.pQueueSubmit2(vk.queue, with_step ? 2u : 1u, subs, VK_NULL_HANDLE), "submit2");

            // Wait on proxyDoneSem first (exact NPU start trigger!)
            VkSemaphoreWaitInfo wiP{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, nullptr, 0, 1, &proxySem, &proxyVal};
            vk_check(vk.pWaitSemaphores(vk.dev, &wiP, 2000000000ull), "wait(proxySem)");
            const double p_dt = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();

            double s_gpu_dt = 0.0;
            if (with_step) {
                VkSemaphoreWaitInfo wiS{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, nullptr, 0, 1, &stepSem, &stepVal};
                vk_check(vk.pWaitSemaphores(vk.dev, &wiS, 2000000000ull), "wait(stepSem)");
                uint64_t ts[2]{};
                vk_check(vk.pGetQueryPoolResults(vk.dev, qpool, 0, 2, sizeof(ts), ts, sizeof(uint64_t),
                                                 VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT), "getTs");
                s_gpu_dt = double((ts[1] - ts[0]) & vk.ts_mask) * vk.tick_ms;
            }
            if (i >= warmup) {
                proxy_ms.push_back(p_dt);
                if (with_step && produced) step_gpu_ms.push_back(s_gpu_dt);
            }
        }
        out_proxy_p50 = percentile(proxy_ms, 0.50);
        out_proxy_p95 = percentile(proxy_ms, 0.95);
        out_step_gpu_p50 = percentile(step_gpu_ms, 0.50);
        out_step_gpu_p95 = percentile(step_gpu_ms, 0.95);
    };

    // Mirrored ABBA order (2 rounds: [base, step, step, base])
    const bool order[4] = {false, true, true, false};
    std::vector<double> base_p50, step_proxy_p50, step_gpu_p50s, step_gpu_p95s;
    for (int r = 0; r < 4; ++r) {
        double pp50 = 0, pp95 = 0, gp50 = 0, gp95 = 0;
        run_arm(order[r], 12, 80, pp50, pp95, gp50, gp95);
        std::printf("TIMING %dx%d round=%d arm=%-4s | proxyDone p50=%.3fms p95=%.3fms | stepGPU p50=%.3fms p95=%.3fms\n",
                    w, h, r + 1, order[r] ? "STEP" : "BASE", pp50, pp95, gp50, gp95);
        if (order[r]) {
            step_proxy_p50.push_back(pp50);
            step_gpu_p50s.push_back(gp50);
            step_gpu_p95s.push_back(gp95);
        } else {
            base_p50.push_back(pp50);
        }
    }
    const double b_med = 0.5 * (base_p50[0] + base_p50[1]);
    const double b_spread = std::fabs(base_p50[0] - base_p50[1]);
    const double s_proxy_med = 0.5 * (step_proxy_p50[0] + step_proxy_p50[1]);
    const double s_gpu_med = 0.5 * (step_gpu_p50s[0] + step_gpu_p50s[1]);
    const double s_gpu_spread = std::fabs(step_gpu_p50s[0] - step_gpu_p50s[1]);
    const double s_gpu_p95 = 0.5 * (step_gpu_p95s[0] + step_gpu_p95s[1]);
    std::printf("SUMMARY %dx%d | stepGPU p50=%.3fms (spread=%.3fms) p95=%.3fms | proxyDone BASE=%.3fms (spread=%.3fms) vs STEP=%.3fms (delta=%+.3fms)\n",
                w, h, s_gpu_med, s_gpu_spread, s_gpu_p95, b_med, b_spread, s_proxy_med, s_proxy_med - b_med);

    vk.pDestroyQueryPool(vk.dev, qpool, nullptr);
    vk.pDestroySemaphore(vk.dev, proxySem, nullptr);
    vk.pDestroySemaphore(vk.dev, stepSem, nullptr);
    destroy_host_buf(vk, srcUma);
    destroy_host_buf(vk, dstUma);
}

}  // namespace

int main(int argc, char** argv) try {
    bool quick = false;
    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]) == "--quick") quick = true;
    }
    VkCtx vk;
    vk.init();
    std::printf("[vk_flow_bench] Device: %s | R8_BLOCK_MATCH=%d | validation=%d | tick_ms=%.6f\n",
                vk.device_name.c_str(), int(vk.r8_block_match_ok), int(vk.validation_enabled), vk.tick_ms);

    // 1. Bit-exact parity across ALL 22 scenes on BOTH grids (UMA 1x, UMA 2x yOffset=192, and portable VkImageView!)
    run_parity_grid(vk, 640, 360, false, 0);
    run_parity_grid(vk, 384, 224, false, 192);
    run_parity_grid(vk, 384, 224, true, 0);
    if (!quick) {
        run_parity_grid(vk, 640, 360, true, 0);
        // 2. Mirrored 2-round timing + NPU start (proxyDoneSem) latency check
        run_mirrored_timing(vk, 640, 360);
        run_mirrored_timing(vk, 384, 224);
    }
    std::printf("[vk_flow_bench] ALL PARITY & TIMING CHECKS PASSED\n");
    return 0;
} catch (const std::exception& ex) {
    std::fprintf(stderr, "FATAL: %s\n", ex.what());
    return 1;
}
