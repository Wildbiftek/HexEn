// Step 5 Offscreen Verification & Mirrored Timing Benchmark for Measured GPU Catch-Up (--flow-catchup).
//
// Tests real vkApexFlow (baseline) vs vkApexFlowCatchup (--flow-catchup) driven by real
// vk_flow_steps::Engine GPU short steps on Adreno X2-90 silicon across BOTH 640x360 and 384x224:
//   1. Moving object extra movement 0, 2, 5, 8, 12, 16, 20, 24 cells (1-step & 2-step catch-up):
//      Pass gate: >= 90% of object tiles right up to 24 cells on both grids.
//   2. Still background, bright static HUD, and hard scene cuts:
//      Pass gate: 100% unchanged vs baseline (0 diffs).
//   3. Mirrored 2-round GPU flow pass time:
//      Pass gate: <= 0.05 ms extra GPU time vs baseline.
//   4. Reports extra wait before drawing (stepDoneSem vs proxyDoneSem).

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#define VK_NO_PROTOTYPES

#include <windows.h>
#include <vulkan/vulkan.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

#include "vk_flow_steps.hpp"
#include "vkApexFlow.hpp"
#include "vkApexFlowCatchup.hpp"
#include "vkApexFlowCatchup8x8.hpp"
#include "flow_shader_cpu_ref.hpp"

namespace {

void vk_check(VkResult r, const char* what) {
    if (r != VK_SUCCESS) {
        throw std::runtime_error(std::string("[vk_catchup_bench] ") + what + " failed: " + std::to_string(int(r)));
    }
}

double percentile(std::vector<double> v, double p) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    return v[std::min(v.size() - 1, size_t(std::floor(p * double(v.size() - 1))))];
}

struct FramePC {
    int32_t width, height, outWidth, outHeight, action, hdr;
    float white;
    int32_t rounded;
    float dx, dy, gain, age;
    int32_t left, top, lock, regional;
    int32_t firstW, firstH, gridW, gridH, splitX, splitMode, pad[2];
};
static_assert(sizeof(FramePC) == 96);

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
    std::string device_name;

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
    PFN_vkCmdCopyImageToBuffer pCmdCopyImageToBuffer = nullptr;
    hexen::vk_flow_steps::FnTable fn{};

    void init() {
        dll = LoadLibraryExW(L"vulkan-1.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!dll) throw std::runtime_error("vulkan-1.dll unavailable");
        auto gi = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(dll, "vkGetInstanceProcAddr"));
        auto ci = reinterpret_cast<PFN_vkCreateInstance>(gi(nullptr, "vkCreateInstance"));
        VkApplicationInfo ai{VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, "HexEn-Catchup-Bench", 0, nullptr, 0, VK_API_VERSION_1_3};
        VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, nullptr, 0, &ai};
        vk_check(ci(&ici, nullptr, &inst), "vkCreateInstance");

        pDestroyInstance = reinterpret_cast<PFN_vkDestroyInstance>(gi(inst, "vkDestroyInstance"));
        auto ep = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(gi(inst, "vkEnumeratePhysicalDevices"));
        auto gp2 = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(gi(inst, "vkGetPhysicalDeviceProperties2"));
        auto gqp = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(gi(inst, "vkGetPhysicalDeviceQueueFamilyProperties"));
        auto gmp = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(gi(inst, "vkGetPhysicalDeviceMemoryProperties"));
        auto cd = reinterpret_cast<PFN_vkCreateDevice>(gi(inst, "vkCreateDevice"));
        auto gd = reinterpret_cast<PFN_vkGetDeviceProcAddr>(gi(inst, "vkGetDeviceProcAddr"));
        fn.getPhysicalDeviceFormatProperties2 =
            reinterpret_cast<PFN_vkGetPhysicalDeviceFormatProperties2>(gi(inst, "vkGetPhysicalDeviceFormatProperties2"));

        uint32_t n = 0;
        vk_check(ep(inst, &n, nullptr), "EnumPD");
        std::vector<VkPhysicalDevice> pds(n);
        vk_check(ep(inst, &n, pds.data()), "EnumPD");
        for (auto d : pds) {
            VkPhysicalDeviceDriverProperties dp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
            VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &dp};
            gp2(d, &p2);
            if (p2.properties.vendorID == 0x5143 && std::strcmp(dp.driverName, "Dozen") != 0) {
                phys = d;
                device_name = p2.properties.deviceName;
                tick_ms = double(p2.properties.limits.timestampPeriod) * 1e-6;
                break;
            }
        }
        if (!phys) throw std::runtime_error("Native Adreno ICD not found");
        if (!hexen::vk_flow_steps::supports_r8_block_match(phys, fn.getPhysicalDeviceFormatProperties2))
            throw std::runtime_error("R8 block match unsupported");

        uint32_t qc = 0; gqp(phys, &qc, nullptr);
        std::vector<VkQueueFamilyProperties> qfs(qc); gqp(phys, &qc, qfs.data());
        for (uint32_t i = 0; i < qc; ++i) {
            if (qfs[i].queueFlags & VK_QUEUE_COMPUTE_BIT) {
                qfam = i;
                ts_mask = (qfs[i].timestampValidBits >= 64) ? ~0ull : ((1ull << qfs[i].timestampValidBits) - 1ull);
                break;
            }
        }
        gmp(phys, &mp);

        VkPhysicalDeviceImageProcessingFeaturesQCOM ip1{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_PROCESSING_FEATURES_QCOM};
        ip1.textureBlockMatch = VK_TRUE;
        VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, &ip1};
        f13.synchronization2 = VK_TRUE;
        VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &f13};
        f12.timelineSemaphore = VK_TRUE;
        f12.shaderFloat16 = VK_TRUE;
        VkPhysicalDeviceVulkan11Features f11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, &f12};
        f11.storageBuffer16BitAccess = VK_TRUE;

        float prio = 0.5f;
        VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, qfam, 1, &prio};
        const char* dexts[] = {VK_QCOM_IMAGE_PROCESSING_EXTENSION_NAME, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME};
        VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f11, 0, 1, &qci, 0, nullptr, 2, dexts};
        vk_check(cd(phys, &dci, nullptr, &dev), "vkCreateDevice");

#define LOAD_D(field, sym) field = reinterpret_cast<decltype(field)>(gd(dev, sym)); \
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
        LOAD_D(pCmdCopyImageToBuffer, "vkCmdCopyImageToBuffer");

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
        vk_check(pCreateCommandPool(dev, &cpci, nullptr, &pool), "createPool");
    }

    uint32_t findMem(uint32_t bits, VkMemoryPropertyFlags want) const {
        for (uint32_t i = 0; i < mp.memoryTypeCount; ++i)
            if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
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

struct Buf { VkBuffer b = VK_NULL_HANDLE; VkDeviceMemory m = VK_NULL_HANDLE; void* p = nullptr; };
struct Img { VkImage im = VK_NULL_HANDLE; VkImageView iv = VK_NULL_HANDLE; VkDeviceMemory m = VK_NULL_HANDLE; };

Buf mk_buf(VkCtx& vk, VkDeviceSize sz, VkBufferUsageFlags u, bool host = true) {
    Buf o{};
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, sz, u, VK_SHARING_MODE_EXCLUSIVE};
    vk_check(vk.fn.createBuffer(vk.dev, &bi, nullptr, &o.b), "createBuf");
    VkMemoryRequirements mr{}; vk.fn.getBufferMemoryRequirements(vk.dev, o.b, &mr);
    uint32_t mt = vk.findMem(mr.memoryTypeBits, host
        ? (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)
        : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, mt};
    vk_check(vk.fn.allocateMemory(vk.dev, &ai, nullptr, &o.m), "allocBuf");
    vk_check(vk.fn.bindBufferMemory(vk.dev, o.b, o.m, 0), "bindBuf");
    if (host) vk_check(vk.fn.mapMemory(vk.dev, o.m, 0, VK_WHOLE_SIZE, 0, &o.p), "mapBuf");
    return o;
}
void rm_buf(VkCtx& vk, Buf& o) {
    if (o.p) { vk.fn.unmapMemory(vk.dev, o.m); o.p = nullptr; }
    if (o.b) { vk.fn.destroyBuffer(vk.dev, o.b, nullptr); o.b = VK_NULL_HANDLE; }
    if (o.m) { vk.fn.freeMemory(vk.dev, o.m, nullptr); o.m = VK_NULL_HANDLE; }
}

Img mk_img(VkCtx& vk, uint32_t w, uint32_t h, VkImageUsageFlags u) {
    Img o{};
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D; ci.format = VK_FORMAT_R16G16B16A16_SFLOAT;
    ci.extent = {w, h, 1}; ci.mipLevels = 1; ci.arrayLayers = 1; ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL; ci.usage = u;
    vk_check(vk.fn.createImage(vk.dev, &ci, nullptr, &o.im), "createImg");
    VkMemoryRequirements mr{}; vk.fn.getImageMemoryRequirements(vk.dev, o.im, &mr);
    uint32_t mt = vk.findMem(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, mt};
    vk_check(vk.fn.allocateMemory(vk.dev, &ai, nullptr, &o.m), "allocImg");
    vk_check(vk.fn.bindImageMemory(vk.dev, o.im, o.m, 0), "bindImg");
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = o.im; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = VK_FORMAT_R16G16B16A16_SFLOAT;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vk_check(vk.fn.createImageView(vk.dev, &vi, nullptr, &o.iv), "viewImg");
    return o;
}
void rm_img(VkCtx& vk, Img& o) {
    if (o.iv) { vk.fn.destroyImageView(vk.dev, o.iv, nullptr); o.iv = VK_NULL_HANDLE; }
    if (o.im) { vk.fn.destroyImage(vk.dev, o.im, nullptr); o.im = VK_NULL_HANDLE; }
    if (o.m) { vk.fn.freeMemory(vk.dev, o.m, nullptr); o.m = VK_NULL_HANDLE; }
}

// Generate rich textured scene with stationary background, static HUD box, and moving object (or hard cut).
void fill_scene(__fp16* rgba, int w, int h, int obj_x0, int obj_y0, int obj_w, int obj_h, bool hard_cut) {
    const int hud_w = (w >= 600) ? 160 : 96;
    const int hud_h = (w >= 600) ? 48 : 32;
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            float r, g, b;
            if (hard_cut) {
                // Completely different scene on a hard cut (inverted palette + distinct spatial frequency)
                const float fx = float(x), fy = float(y);
                r = 0.72f + 0.18f * std::cos(fx * 0.41f + fy * 0.19f);
                g = 0.22f + 0.16f * std::sin(fx * 0.23f - fy * 0.37f);
                b = 0.68f + 0.20f * std::sin((fx - fy) * 0.29f);
            } else {
                const float fx = float(x), fy = float(y);
                r = 0.38f + 0.18f * std::sin(fx * 0.17f) * std::cos(fy * 0.13f) + 0.12f * std::sin((fx + fy) * 0.29f);
                g = 0.42f + 0.17f * std::cos(fx * 0.11f - fy * 0.19f) + 0.11f * std::sin(fx * 0.37f);
                b = 0.35f + 0.16f * std::sin(fy * 0.23f) * std::cos(fx * 0.09f) + 0.10f * std::cos((fx - fy) * 0.31f);

                if (x >= obj_x0 && x < obj_x0 + obj_w && y >= obj_y0 && y < obj_y0 + obj_h) {
                    const float ox = float(x - obj_x0), oy = float(y - obj_y0);
                    r = 0.62f + 0.22f * std::sin(ox * 0.33f + oy * 0.17f) + 0.10f * std::cos(ox * 0.61f - oy * 0.43f);
                    g = 0.28f + 0.20f * std::cos(ox * 0.27f - oy * 0.39f) + 0.10f * std::sin((ox + oy) * 0.53f);
                    b = 0.24f + 0.22f * std::sin(ox * 0.47f) * std::cos(oy * 0.29f) + 0.10f * std::cos(oy * 0.59f);
                }

                // Bright static HUD bar in top-left (x in [16..16+hud_w), y in [16..16+hud_h))
                if (x >= 16 && x < 16 + hud_w && y >= 16 && y < 16 + hud_h) {
                    r = 0.94f; g = 0.95f; b = 0.96f;
                }
            }
            const size_t i = (size_t(y) * size_t(w) + size_t(x)) * 4u;
            rgba[i + 0] = __fp16(std::clamp(r, 0.02f, 0.98f));
            rgba[i + 1] = __fp16(std::clamp(g, 0.02f, 0.98f));
            rgba[i + 2] = __fp16(std::clamp(b, 0.02f, 0.98f));
            rgba[i + 3] = __fp16(1.0f);
        }
    }
}

void run_grid_bench(VkCtx& vk, int w, int h, bool quick) {
    const uint32_t fw = uint32_t((w + 15) / 16), fh = uint32_t((h + 15) / 16);
    const int obj_w = (w >= 600) ? 144 : 96;
    const int obj_h = (w >= 600) ? 144 : 96;
    const int base_x = (w >= 600) ? 180 : 104;
    const int base_y = (w >= 600) ? 112 : 64;

    hexen::vk_flow_steps::Engine fs;
    hexen::vk_flow_steps::Engine::Config fcfg{};
    fcfg.width = uint32_t(w); fcfg.height = uint32_t(h);
    fs.init(vk.dev, VK_NULL_HANDLE, vk.mp, vk.fn, fcfg);

    // Build baseline vkApexFlow and catchup vkApexFlowCatchup pipelines
    auto mk_flow_pipe = [&](uint32_t nbind, const uint32_t* spv, size_t spv_sz,
                            VkDescriptorSetLayout& dsl, VkPipelineLayout& pl, VkPipeline& pipe) {
        VkDescriptorSetLayoutBinding b[8]{
            {0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {4, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {5, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {6, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {7, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        };
        VkDescriptorSetLayoutCreateInfo dci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr,
                                            VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR, nbind, b};
        vk_check(vk.fn.createDescriptorSetLayout(vk.dev, &dci, nullptr, &dsl), "dsl");
        VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(FramePC)};
        VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &dsl, 1, &pcr};
        vk_check(vk.fn.createPipelineLayout(vk.dev, &plci, nullptr, &pl), "pl");
        VkShaderModuleCreateInfo smi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, spv_sz, spv};
        VkShaderModule mod = VK_NULL_HANDLE;
        vk_check(vk.fn.createShaderModule(vk.dev, &smi, nullptr, &mod), "sm");
        VkComputePipelineCreateInfo cp{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        cp.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, mod, "main", nullptr};
        cp.layout = pl;
        vk_check(vk.fn.createComputePipelines(vk.dev, VK_NULL_HANDLE, 1, &cp, nullptr, &pipe), "pipe");
        vk.fn.destroyShaderModule(vk.dev, mod, nullptr);
    };

    VkDescriptorSetLayout baseDsl{}, cuDsl{}, cu8Dsl{};
    VkPipelineLayout basePl{}, cuPl{}, cu8Pl{};
    VkPipeline basePipe{}, cuPipe{}, cu8Pipe{};
    mk_flow_pipe(4, vkApexFlow_spv, sizeof(vkApexFlow_spv), baseDsl, basePl, basePipe);
    mk_flow_pipe(8, vkApexFlowCatchup_spv, sizeof(vkApexFlowCatchup_spv), cuDsl, cuPl, cuPipe);
    mk_flow_pipe(8, vkApexFlowCatchup8x8_spv, sizeof(vkApexFlowCatchup8x8_spv), cu8Dsl, cu8Pl, cu8Pipe);

    const uint32_t fw8 = uint32_t((w + 7) / 8), fh8 = uint32_t((h + 7) / 8);
    const VkDeviceSize gridBytes = VkDeviceSize(w) * VkDeviceSize(h) * 8u;
    const VkDeviceSize flowBytes = VkDeviceSize(fw) * VkDeviceSize(fh) * 8u;
    const VkDeviceSize flow8Bytes = VkDeviceSize(fw8) * VkDeviceSize(fh8) * 8u;
    Buf stg0 = mk_buf(vk, gridBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    Buf stg1 = mk_buf(vk, gridBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    Buf stg2 = mk_buf(vk, gridBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    Buf flowRb = mk_buf(vk, flowBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    Buf flow8Rb = mk_buf(vk, flow8Bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    Buf statsBuf = mk_buf(vk, 16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    Img guideImg = mk_img(vk, uint32_t(w), uint32_t(h), VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    Img compactImg = mk_img(vk, uint32_t(w), uint32_t(h), VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    Img flowImg = mk_img(vk, fw, fh, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    Img flow8Img = mk_img(vk, fw8, fh8, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);

    VkCommandBuffer cmd = VK_NULL_HANDLE, cmd2 = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, vk.pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 2};
    VkCommandBuffer cmds[2]{};
    vk_check(vk.pAllocateCommandBuffers(vk.dev, &cbai, cmds), "allocCmds");
    cmd = cmds[0]; cmd2 = cmds[1];

    VkFence fence = VK_NULL_HANDLE;
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    vk_check(vk.pCreateFence(vk.dev, &fci, nullptr, &fence), "fence");

    VkQueryPool qpool = VK_NULL_HANDLE;
    VkQueryPoolCreateInfo qpci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, nullptr, 0, VK_QUERY_TYPE_TIMESTAMP, 4, 0};
    vk_check(vk.pCreateQueryPool(vk.dev, &qpci, nullptr, &qpool), "qpool");

    auto upload_img = [&](VkCommandBuffer c, VkBuffer src, VkImage dst, VkImageLayout finalL) {
        VkImageMemoryBarrier2 b0{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, nullptr,
            VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
            VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, dst, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        VkDependencyInfo d0{VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0, 0, nullptr, 0, nullptr, 1, &b0};
        vk.fn.cmdPipelineBarrier2(c, &d0);
        VkBufferImageCopy bic{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {uint32_t(w), uint32_t(h), 1}};
        vk.pCmdCopyBufferToImage(c, src, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);
        VkImageMemoryBarrier2 b1{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, nullptr,
            VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, finalL,
            VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, dst, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        d0.pImageMemoryBarriers = &b1;
        vk.fn.cmdPipelineBarrier2(c, &d0);
    };

    uint32_t last_step_slot = 0;
    auto eval_case = [&](int extra_dx, int steps_n, bool hard_cut, bool catchup,
                         std::vector<std::array<float, 2>>& out_vec, uint32_t out_stats[4], double& out_flow_gpu_ms,
                         int step_dx_override = -1, int32_t pad0_override = 0) {
        fs.reset_history();
        fill_scene(static_cast<__fp16*>(stg0.p), w, h, base_x, base_y, obj_w, obj_h, false);
        const int sdx = (step_dx_override >= 0) ? step_dx_override : extra_dx;
        if (steps_n == 2) {
            fill_scene(static_cast<__fp16*>(stg1.p), w, h, base_x + sdx / 2, base_y, obj_w, obj_h, false);
            fill_scene(static_cast<__fp16*>(stg2.p), w, h, base_x + extra_dx, base_y, obj_w, obj_h, hard_cut);
        } else {
            fill_scene(static_cast<__fp16*>(stg1.p), w, h, base_x + sdx, base_y, obj_w, obj_h, hard_cut);
            if (step_dx_override >= 0) {
                fill_scene(static_cast<__fp16*>(stg2.p), w, h, base_x + extra_dx, base_y, obj_w, obj_h, hard_cut);
            }
        }
        std::memset(statsBuf.p, 0, 16);

        vk_check(vk.pResetCommandBuffer(cmd, 0), "rst");
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        vk_check(vk.pBeginCommandBuffer(cmd, &bi), "beg");
        vk.pCmdResetQueryPool(cmd, qpool, 0, 4);

        // Build real GPU short steps on stg0 -> stg1 (-> stg2)
        uint32_t slot0 = 0, slot1 = 0;
        fs.record_from_uma_buffer(cmd, stg0.b, uint32_t(w), 0);
        auto r1 = fs.record_from_uma_buffer(cmd, stg1.b, uint32_t(w), 0);
        slot0 = r1.step_slot;
        if (steps_n == 2) {
            auto r2 = fs.record_from_uma_buffer(cmd, stg2.b, uint32_t(w), 0);
            slot1 = slot0;
            slot0 = r2.step_slot;
        } else {
            slot1 = slot0;
        }
        last_step_slot = slot0;

        // Upload guide (frame 0) and compactImg (current frame)
        upload_img(cmd, stg0.b, guideImg.im, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        upload_img(cmd, (steps_n == 2 || step_dx_override >= 0) ? stg2.b : stg1.b, compactImg.im, VK_IMAGE_LAYOUT_GENERAL);

        VkImageMemoryBarrier2 fb{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, nullptr,
            VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
            VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
            VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, flowImg.im, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        VkDependencyInfo fdep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0, 0, nullptr, 0, nullptr, 1, &fb};
        vk.fn.cmdPipelineBarrier2(cmd, &fdep);

        FramePC pc{};
        pc.width = w; pc.height = h; pc.outWidth = w; pc.outHeight = h;
        pc.action = 7; pc.hdr = 0; pc.white = 1.0f; pc.rounded = 0;
        pc.gridW = w; pc.gridH = h; pc.regional = 5;
        pc.pad[0] = catchup ? pad0_override : 0;
        pc.pad[1] = catchup ? steps_n : 0;

        VkDescriptorImageInfo cmpI{VK_NULL_HANDLE, compactImg.iv, VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo guiI{VK_NULL_HANDLE, guideImg.iv, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkDescriptorImageInfo flwI{VK_NULL_HANDLE, flowImg.iv, VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorBufferInfo stI{statsBuf.b, 0, 16};
        VkDescriptorBufferInfo sb0{fs.tile_buffer(slot0), 0, VK_WHOLE_SIZE};
        VkDescriptorBufferInfo sb1{fs.tile_buffer(slot1), 0, VK_WHOLE_SIZE};

        vk.fn.cmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, qpool, 0);
        if (catchup) {
            VkWriteDescriptorSet ws[8]{
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &cmpI},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 1, 0, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &guiI},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &flwI},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &stI},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 4, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &sb0},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 5, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &sb1},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 6, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &sb1},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 7, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &sb1},
            };
            vk.fn.cmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, cuPipe);
            vk.fn.cmdPushDescriptorSet(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, cuPl, 0, 8, ws);
            vk.fn.cmdPushConstants(cmd, cuPl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
        } else {
            VkWriteDescriptorSet ws[4]{
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &cmpI},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 1, 0, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &guiI},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &flwI},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &stI},
            };
            vk.fn.cmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, basePipe);
            vk.fn.cmdPushDescriptorSet(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, basePl, 0, 4, ws);
            vk.fn.cmdPushConstants(cmd, basePl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
        }
        vk.fn.cmdDispatch(cmd, (fw + 7u) / 8u, (fh + 7u) / 8u, 1u);
        vk.fn.cmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, qpool, 1);

        VkImageMemoryBarrier2 rb{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, nullptr,
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
            VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
            VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, flowImg.im, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        fdep.pImageMemoryBarriers = &rb;
        vk.fn.cmdPipelineBarrier2(cmd, &fdep);
        VkBufferImageCopy bic{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {fw, fh, 1}};
        vk.pCmdCopyImageToBuffer(cmd, flowImg.im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, flowRb.b, 1, &bic);
        vk_check(vk.pEndCommandBuffer(cmd), "end");

        vk_check(vk.pResetFences(vk.dev, 1, &fence), "rstF");
        VkCommandBufferSubmitInfo cbs{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, cmd, 0};
        VkSubmitInfo2 sub{VK_STRUCTURE_TYPE_SUBMIT_INFO_2, nullptr, 0, 0, nullptr, 1, &cbs, 0, nullptr};
        vk_check(vk.pQueueSubmit2(vk.queue, 1, &sub, fence), "sub");
        vk_check(vk.pWaitForFences(vk.dev, 1, &fence, VK_TRUE, 2000000000ull), "wait");

        uint64_t ts[2]{};
        vk_check(vk.pGetQueryPoolResults(vk.dev, qpool, 0, 2, sizeof(ts), ts, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT), "ts");
        out_flow_gpu_ms = double((ts[1] - ts[0]) & vk.ts_mask) * vk.tick_ms;
        std::memcpy(out_stats, statsBuf.p, 16);
        out_vec.resize(size_t(fw) * fh);
        const auto* fp = static_cast<const __fp16*>(flowRb.p);
        for (size_t i = 0; i < out_vec.size(); ++i) {
            out_vec[i] = {float(fp[i * 4 + 0]), float(fp[i * 4 + 1])};
        }
    };

    std::printf("\n=== STEP 5 CATCH-UP ACCURACY (%dx%d, flow=%ux%u) ===\n", w, h, fw, fh);
    const std::vector<std::pair<int, int>> cases = {
        {0, 1}, {2, 1}, {5, 1}, {8, 1}, {12, 1}, {16, 1}, {20, 1}, {24, 1}, {16, 2}, {24, 2}
    };
    bool all_passed = true;
    int total_still_diffs = 0, total_hud_diffs = 0;
    const int hud_w = (w >= 600) ? 160 : 96;
    const int hud_h = (w >= 600) ? 48 : 32;

    for (auto [dx, nsteps] : cases) {
        std::vector<std::array<float, 2>> vb, vc;
        uint32_t sb[4]{}, sc[4]{};
        double tb = 0, tc = 0;
        eval_case(dx, nsteps, false, false, vb, sb, tb);
        eval_case(dx, nsteps, false, true, vc, sc, tc);

        int obj_tot = 0, obj_ok_b = 0, obj_ok_c = 0;
        int still_diffs = 0, hud_diffs = 0;
        const int ox0 = base_x + dx, ox1 = ox0 + obj_w;
        const int oy0 = base_y, oy1 = oy0 + obj_h;

        for (uint32_t ty = 0; ty < fh; ++ty) {
            for (uint32_t tx = 0; tx < fw; ++tx) {
                const int cx = std::min(int(tx * 16 + 8), w - 7);
                const int cy = std::min(int(ty * 16 + 8), h - 7);
                const size_t i = size_t(ty) * fw + tx;
                const bool in_obj = (cx >= ox0 + 8 && cx <= ox1 - 8 && cy >= oy0 + 8 && cy <= oy1 - 8);
                const bool in_hud = (cx >= 16 + 8 && cx <= 16 + hud_w - 8 && cy >= 16 + 8 && cy <= 16 + hud_h - 8);
                const bool in_still_bg = !in_hud &&
                    (cx < base_x - 16 || cx > ox1 + 16 || cy < oy0 - 16 || cy > oy1 + 16);

                if (in_obj) {
                    ++obj_tot;
                    if (std::fabs(vb[i][0] - float(dx)) <= 1.0f && std::fabs(vb[i][1]) <= 1.0f) ++obj_ok_b;
                    if (std::fabs(vc[i][0] - float(dx)) <= 1.0f && std::fabs(vc[i][1]) <= 1.0f) ++obj_ok_c;
                } else if (in_hud) {
                    if (vb[i][0] != vc[i][0] || vb[i][1] != vc[i][1]) ++hud_diffs;
                } else if (in_still_bg) {
                    if (vb[i][0] != vc[i][0] || vb[i][1] != vc[i][1]) ++still_diffs;
                }
            }
        }
        total_still_diffs += still_diffs;
        total_hud_diffs += hud_diffs;
        const double pct_b = 100.0 * double(obj_ok_b) / std::max(1, obj_tot);
        const double pct_c = 100.0 * double(obj_ok_c) / std::max(1, obj_tot);
        std::printf("  dx=%2d (%d-step) | obj right: BASE=%2d/%-2d (%5.1f%%) vs CATCHUP=%2d/%-2d (%5.1f%%) | still_diff=%d hud_diff=%d cuTiles=%u\n",
                    dx, nsteps, obj_ok_b, obj_tot, pct_b, obj_ok_c, obj_tot, pct_c, still_diffs, hud_diffs, sc[3]);
        if (pct_c < 90.0) all_passed = false;
    }

    // Hard scene cut test: must stay 100% unchanged!
    int cut_diffs = 0;
    uint32_t cut_cu_tiles = 0;
    {
        std::vector<std::array<float, 2>> vb, vc;
        uint32_t sb[4]{}, sc[4]{};
        double tb = 0, tc = 0;
        eval_case(16, 1, true, false, vb, sb, tb);
        eval_case(16, 1, true, true, vc, sc, tc);
        cut_cu_tiles = sc[3];
        for (size_t i = 0; i < vb.size(); ++i)
            if (vb[i][0] != vc[i][0] || vb[i][1] != vc[i][1]) ++cut_diffs;
        std::printf("  HARD CUT       | tile_diffs=%d/%zu catchup_tiles=%u\n", cut_diffs, vb.size(), cut_cu_tiles);
    }

    // r38 Step 2: Time-scaled catch-up GPU verification (step=10 px, true draw shift=20 px, scale=2.0 -> Q12=8192)
    // and wider radius=4 check (step=10 px, true draw shift=14 px -> +4 px acceleration beyond rad=2!).
    {
        auto score_obj = [&](const std::vector<std::array<float, 2>>& v, int true_dx, int step_dx) -> std::pair<int, int> {
            int tot = 0, ok = 0;
            const int ox0 = base_x + true_dx;
            const int ox1 = base_x + std::min(true_dx, step_dx) + obj_w;
            const int oy0 = base_y, oy1 = oy0 + obj_h;
            for (uint32_t ty = 0; ty < fh; ++ty) {
                for (uint32_t tx = 0; tx < fw; ++tx) {
                    const int cx = std::min(int(tx * 16 + 8), w - 7);
                    const int cy = std::min(int(ty * 16 + 8), h - 7);
                    if (cx >= ox0 + 16 && cx <= ox1 - 16 && cy >= oy0 + 16 && cy <= oy1 - 16) {
                        ++tot;
                        const size_t i = size_t(ty) * fw + tx;
                        if (std::fabs(v[i][0] - float(true_dx)) <= 1.0f && std::fabs(v[i][1]) <= 1.0f) ++ok;
                    }
                }
            }
            return {ok, tot};
        };
        std::vector<std::array<float, 2>> v_unscaled, v_scaled, v_r2, v_r4;
        uint32_t s_u[4]{}, s_s[4]{}, s_r2[4]{}, s_r4[4]{};
        double t0 = 0, t1 = 0, t2 = 0, t3 = 0;
        // Step measured dx=8, drawn frame shifted dx=16 (e.g. 2x frame interval): unscaled misses, scale=2.0 catches!
        eval_case(16, 1, false, true, v_unscaled, s_u, t0, 8, 0);
        eval_case(16, 1, false, true, v_scaled, s_s, t1, 8, 0x100000 | (2 << 16) | 8192);
        auto [u_ok, u_tot] = score_obj(v_unscaled, 16, 8);
        auto [s_ok, s_tot] = score_obj(v_scaled, 16, 8);
        std::printf("  TIME-SCALE 2.0 | step= 8->draw=16: unscaled=%d/%d vs scaled=%d/%d\n", u_ok, u_tot, s_ok, s_tot);
        if (s_ok * 10 < s_tot * 9 || u_ok * 2 > u_tot) all_passed = false;

        // Acceleration test: step measured dx=8, drawn frame shifted dx=12 (+4 px accel): rad=2 misses, rad=4 catches!
        eval_case(12, 1, false, true, v_r2, s_r2, t2, 8, 0x100000 | (2 << 16) | 4096);
        eval_case(12, 1, false, true, v_r4, s_r4, t3, 8, 0x100000 | (4 << 16) | 4096);
        auto [r2_ok, r2_tot] = score_obj(v_r2, 12, 8);
        auto [r4_ok, r4_tot] = score_obj(v_r4, 12, 8);
        std::printf("  RADIUS 2 vs 4  | step= 8->draw=12: rad2=%d/%d vs rad4=%d/%d\n", r2_ok, r2_tot, r4_ok, r4_tot);
        if (r4_ok * 10 < r4_tot * 9 || r2_ok * 2 > r2_tot) all_passed = false;
    }

    // r40 Step 1: Exact CPU mirror (tests/flow_shader_cpu_ref.hpp) vs Adreno SPIR-V vkApexFlowCatchup parity
    // across 1-, 2-, 3-, and 4-step chains in BOTH r38 unguided and r39 guided modes!
    {
        Buf stg3 = mk_buf(vk, gridBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
        Buf stg4 = mk_buf(vk, gridBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
        Buf* chain_stgs[5] = {&stg0, &stg1, &stg2, &stg3, &stg4};

        auto run_parity = [&](const char* label, int nsteps, int step_dx, bool guided, bool hard_cut) {
            fs.reset_history();
            for (int f = 0; f <= nsteps; ++f) {
                fill_scene(static_cast<__fp16*>(chain_stgs[f]->p), w, h,
                           base_x + f * step_dx, base_y, obj_w, obj_h, hard_cut && (f == nsteps));
            }
            std::memset(statsBuf.p, 0, 16);
            vk_check(vk.pResetCommandBuffer(cmd, 0), "pRst");
            VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
            vk_check(vk.pBeginCommandBuffer(cmd, &bi), "pBeg");

            uint32_t slots[4]{0, 0, 0, 0};
            fs.record_from_uma_buffer(cmd, chain_stgs[0]->b, uint32_t(w), 0);
            for (int f = 1; f <= nsteps; ++f) {
                auto rf = fs.record_from_uma_buffer(cmd, chain_stgs[f]->b, uint32_t(w), 0);
                for (int k = 3; k > 0; --k) slots[k] = slots[k - 1];
                slots[0] = rf.step_slot;
            }
            upload_img(cmd, chain_stgs[0]->b, guideImg.im, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            upload_img(cmd, chain_stgs[nsteps]->b, compactImg.im, VK_IMAGE_LAYOUT_GENERAL);

            VkImageMemoryBarrier2 fb{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, nullptr,
                VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, flowImg.im, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
            VkDependencyInfo fdep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0, 0, nullptr, 0, nullptr, 1, &fb};
            vk.fn.cmdPipelineBarrier2(cmd, &fdep);

            FramePC pc{};
            pc.width = w; pc.height = h; pc.outWidth = w; pc.outHeight = h;
            pc.action = 7; pc.hdr = 0; pc.white = 1.0f; pc.gridW = w; pc.gridH = h; pc.regional = 5;
            pc.pad[0] = guided ? 0x200000 : 0;
            pc.pad[1] = nsteps;

            VkDescriptorImageInfo cmpI{VK_NULL_HANDLE, compactImg.iv, VK_IMAGE_LAYOUT_GENERAL};
            VkDescriptorImageInfo guiI{VK_NULL_HANDLE, guideImg.iv, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            VkDescriptorImageInfo flwI{VK_NULL_HANDLE, flowImg.iv, VK_IMAGE_LAYOUT_GENERAL};
            VkDescriptorBufferInfo stI{statsBuf.b, 0, 16};
            VkDescriptorBufferInfo sbs[4];
            for (int k = 0; k < 4; ++k) {
                sbs[k] = {fs.tile_buffer(slots[std::min(k, nsteps - 1)]), 0, VK_WHOLE_SIZE};
            }
            VkWriteDescriptorSet ws[8]{
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &cmpI},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 1, 0, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &guiI},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &flwI},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &stI},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 4, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &sbs[0]},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 5, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &sbs[1]},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 6, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &sbs[2]},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 7, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &sbs[3]},
            };
            vk.fn.cmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, cuPipe);
            vk.fn.cmdPushDescriptorSet(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, cuPl, 0, 8, ws);
            vk.fn.cmdPushConstants(cmd, cuPl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
            vk.fn.cmdDispatch(cmd, (fw + 7u) / 8u, (fh + 7u) / 8u, 1u);

            VkImageMemoryBarrier2 rb{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, nullptr,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
                VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, flowImg.im, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
            fdep.pImageMemoryBarriers = &rb;
            vk.fn.cmdPipelineBarrier2(cmd, &fdep);
            VkBufferImageCopy bic{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {fw, fh, 1}};
            vk.pCmdCopyImageToBuffer(cmd, flowImg.im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, flowRb.b, 1, &bic);
            vk_check(vk.pEndCommandBuffer(cmd), "pEnd");
            vk_check(vk.pResetFences(vk.dev, 1, &fence), "pRstF");
            VkCommandBufferSubmitInfo cbs{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, cmd, 0};
            VkSubmitInfo2 sub{VK_STRUCTURE_TYPE_SUBMIT_INFO_2, nullptr, 0, 0, nullptr, 1, &cbs, 0, nullptr};
            vk_check(vk.pQueueSubmit2(vk.queue, 1, &sub, fence), "pSub");
            vk_check(vk.pWaitForFences(vk.dev, 1, &fence, VK_TRUE, 2000000000ull), "pWait");

            std::vector<float> g_rgb(size_t(w) * h * 3u), g_a(size_t(w) * h), c_rgb(size_t(w) * h * 3u);
            const auto* gp = static_cast<const __fp16*>(chain_stgs[0]->p);
            const auto* cp = static_cast<const __fp16*>(chain_stgs[nsteps]->p);
            for (size_t i = 0; i < size_t(w) * h; ++i) {
                g_rgb[i * 3 + 0] = float(gp[i * 4 + 0]);
                g_rgb[i * 3 + 1] = float(gp[i * 4 + 1]);
                g_rgb[i * 3 + 2] = float(gp[i * 4 + 2]);
                g_a[i]           = float(gp[i * 4 + 3]);
                c_rgb[i * 3 + 0] = float(cp[i * 4 + 0]);
                c_rgb[i * 3 + 1] = float(cp[i * 4 + 1]);
                c_rgb[i * 3 + 2] = float(cp[i * 4 + 2]);
            }
            const uint32_t* host_tiles[4]{nullptr, nullptr, nullptr, nullptr};
            for (int k = 0; k < nsteps; ++k) host_tiles[k] = fs.read_tiles(slots[k]);

            hexen::flow_cpu_ref::FlowCpuConfig fcfg{};
            fcfg.step_guided = guided;
            std::vector<uint16_t> cpu_flow;
            int cfw = 0, cfh = 0;
            hexen::flow_cpu_ref::run_vk_flow_shader_cpu(
                c_rgb.data(), g_rgb.data(), g_a.data(), w, h, 0.0f, 0.0f,
                nsteps, host_tiles, fcfg, cpu_flow, cfw, cfh);

            const auto* gpu_fp = static_cast<const __fp16*>(flowRb.p);
            int exact = 0, total = int(fw * fh), mism = 0;
            for (int i = 0; i < total; ++i) {
                const float gx = float(gpu_fp[i * 4 + 0]);
                const float gy = float(gpu_fp[i * 4 + 1]);
                __fp16 cx_h{}, cy_h{};
                std::memcpy(&cx_h, &cpu_flow[size_t(i) * 4 + 0], 2);
                std::memcpy(&cy_h, &cpu_flow[size_t(i) * 4 + 1], 2);
                const float cx = float(cx_h), cy = float(cy_h);
                if (gx == cx && gy == cy) ++exact;
                else ++mism;
            }
            const double pct = 100.0 * double(exact) / double(total);
            std::printf("  SHADER PARITY %-18s | exact=%d/%d (%.2f%%) mism=%d\n", label, exact, total, pct, mism);
            if (pct < 99.0) all_passed = false;
        };

        run_parity("r38_1step_dx8",  1, 8, false, false);
        run_parity("r39_1step_dx8",  1, 8, true,  false);
        run_parity("r39_2step_dx16", 2, 8, true,  false);
        run_parity("r39_3step_dx24", 3, 8, true,  false);
        run_parity("r39_4step_dx32", 4, 8, true,  false);
        run_parity("r39_still_dx0",  1, 0, true,  false);
        run_parity("r39_hard_cut",   1, 8, true,  true);

        // r40 Step 3: 8x8 flow field Adreno SPIR-V bit-exact parity + GPU execution time check
        auto run_parity_8x8 = [&](const char* label, int nsteps, int step_dx, bool hard_cut) {
            fs.reset_history();
            for (int k = 0; k <= nsteps; ++k) {
                fill_scene(static_cast<__fp16*>(chain_stgs[k]->p), w, h,
                           base_x + k * step_dx, base_y, obj_w, obj_h, hard_cut && (k == nsteps));
            }
            vk_check(vk.pResetCommandBuffer(cmd, 0), "p8Rst");
            VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
            vk_check(vk.pBeginCommandBuffer(cmd, &bi), "p8Beg");
            uint32_t slots[4]{0, 0, 0, 0};
            for (int k = 0; k <= nsteps; ++k) {
                auto rec = fs.record_from_uma_buffer(cmd, chain_stgs[k]->b, uint32_t(w), 0);
                if (k > 0) slots[nsteps - k] = rec.step_slot;
            }
            upload_img(cmd, chain_stgs[0]->b, guideImg.im, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            upload_img(cmd, chain_stgs[nsteps]->b, compactImg.im, VK_IMAGE_LAYOUT_GENERAL);
            VkImageMemoryBarrier2 fb{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, nullptr,
                VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, flow8Img.im, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
            VkDependencyInfo fdep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0, 0, nullptr, 0, nullptr, 1, &fb};
            vk.fn.cmdPipelineBarrier2(cmd, &fdep);

            FramePC pc{};
            pc.width = w; pc.height = h; pc.outWidth = w; pc.outHeight = h;
            pc.action = 7; pc.hdr = 0; pc.white = 1.0f; pc.gridW = w; pc.gridH = h; pc.regional = 5;
            pc.pad[0] = 0x200000;
            pc.pad[1] = nsteps;
            VkDescriptorImageInfo cmpI{VK_NULL_HANDLE, compactImg.iv, VK_IMAGE_LAYOUT_GENERAL};
            VkDescriptorImageInfo guiI{VK_NULL_HANDLE, guideImg.iv, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            VkDescriptorImageInfo flw8I{VK_NULL_HANDLE, flow8Img.iv, VK_IMAGE_LAYOUT_GENERAL};
            VkDescriptorBufferInfo stI{statsBuf.b, 0, 16};
            VkDescriptorBufferInfo sbs[4];
            for (int k = 0; k < 4; ++k) sbs[k] = {fs.tile_buffer(slots[std::min(k, nsteps - 1)]), 0, VK_WHOLE_SIZE};
            VkWriteDescriptorSet ws[8]{
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &cmpI},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 1, 0, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &guiI},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &flw8I},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &stI},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 4, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &sbs[0]},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 5, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &sbs[1]},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 6, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &sbs[2]},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 7, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &sbs[3]},
            };
            vk.fn.cmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, cu8Pipe);
            vk.fn.cmdPushDescriptorSet(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, cu8Pl, 0, 8, ws);
            vk.fn.cmdPushConstants(cmd, cu8Pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
            vk.fn.cmdDispatch(cmd, (fw8 + 7u) / 8u, (fh8 + 7u) / 8u, 1u);

            VkImageMemoryBarrier2 rb{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, nullptr,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
                VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, flow8Img.im, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
            fdep.pImageMemoryBarriers = &rb;
            vk.fn.cmdPipelineBarrier2(cmd, &fdep);
            VkBufferImageCopy bic{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {fw8, fh8, 1}};
            vk.pCmdCopyImageToBuffer(cmd, flow8Img.im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, flow8Rb.b, 1, &bic);
            vk_check(vk.pEndCommandBuffer(cmd), "p8End");
            vk_check(vk.pResetFences(vk.dev, 1, &fence), "p8RstF");
            VkCommandBufferSubmitInfo cbs{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, cmd, 0};
            VkSubmitInfo2 sub{VK_STRUCTURE_TYPE_SUBMIT_INFO_2, nullptr, 0, 0, nullptr, 1, &cbs, 0, nullptr};
            vk_check(vk.pQueueSubmit2(vk.queue, 1, &sub, fence), "p8Sub");
            vk_check(vk.pWaitForFences(vk.dev, 1, &fence, VK_TRUE, 2000000000ull), "p8Wait");

            std::vector<float> g_rgb(size_t(w) * h * 3u), g_a(size_t(w) * h), c_rgb(size_t(w) * h * 3u);
            const auto* gp = static_cast<const __fp16*>(chain_stgs[0]->p);
            const auto* cp = static_cast<const __fp16*>(chain_stgs[nsteps]->p);
            for (size_t i = 0; i < size_t(w) * h; ++i) {
                g_rgb[i * 3 + 0] = float(gp[i * 4 + 0]); g_rgb[i * 3 + 1] = float(gp[i * 4 + 1]);
                g_rgb[i * 3 + 2] = float(gp[i * 4 + 2]); g_a[i] = float(gp[i * 4 + 3]);
                c_rgb[i * 3 + 0] = float(cp[i * 4 + 0]); c_rgb[i * 3 + 1] = float(cp[i * 4 + 1]);
                c_rgb[i * 3 + 2] = float(cp[i * 4 + 2]);
            }
            const uint32_t* host_tiles[4]{nullptr, nullptr, nullptr, nullptr};
            for (int k = 0; k < nsteps; ++k) host_tiles[k] = fs.read_tiles(slots[k]);
            hexen::flow_cpu_ref::FlowCpuConfig fcfg8{};
            fcfg8.step_guided = true; fcfg8.tile_size = 8; fcfg8.sample_spacing = 3;
            std::vector<uint16_t> cpu_flow; int cfw = 0, cfh = 0;
            hexen::flow_cpu_ref::run_vk_flow_shader_cpu(
                c_rgb.data(), g_rgb.data(), g_a.data(), w, h, 0.0f, 0.0f,
                nsteps, host_tiles, fcfg8, cpu_flow, cfw, cfh);
            const auto* gpu_fp = static_cast<const __fp16*>(flow8Rb.p);
            int exact = 0, total = int(fw8 * fh8), mism = 0;
            for (int i = 0; i < total; ++i) {
                const float gx = float(gpu_fp[i * 4 + 0]), gy = float(gpu_fp[i * 4 + 1]);
                __fp16 cx_h{}, cy_h{};
                std::memcpy(&cx_h, &cpu_flow[size_t(i) * 4 + 0], 2);
                std::memcpy(&cy_h, &cpu_flow[size_t(i) * 4 + 1], 2);
                if (gx == float(cx_h) && gy == float(cy_h)) ++exact; else ++mism;
            }
            const double pct = 100.0 * double(exact) / double(total);
            std::printf("  SHADER PARITY %-18s | exact=%d/%d (%.2f%%) mism=%d\n", label, exact, total, pct, mism);
            if (pct < 99.0) all_passed = false;
        };

        run_parity_8x8("r40_8x8_1step_dx8",  1, 8, false);
        run_parity_8x8("r40_8x8_2step_dx16", 2, 8, false);
        run_parity_8x8("r40_8x8_4step_dx32", 4, 8, false);
        run_parity_8x8("r40_8x8_still_dx0",  1, 0, false);
        run_parity_8x8("r40_8x8_hard_cut",   1, 8, true);

        // Quick 8x8 vs 16x16 guided GPU timing on realistic full-screen moving scene (always runs!)
        {
            fs.reset_history();
            fill_scene(static_cast<__fp16*>(stg0.p), w, h, base_x, base_y, obj_w, obj_h, false);
            fill_scene(static_cast<__fp16*>(stg1.p), w, h, base_x + 8, base_y, obj_w, obj_h, false);
            vk_check(vk.pResetCommandBuffer(cmd, 0), "t8PrepRst");
            VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
            vk_check(vk.pBeginCommandBuffer(cmd, &bi), "t8PrepBeg");
            fs.record_from_uma_buffer(cmd, stg0.b, uint32_t(w), 0);
            auto r1 = fs.record_from_uma_buffer(cmd, stg1.b, uint32_t(w), 0);
            upload_img(cmd, stg0.b, guideImg.im, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            upload_img(cmd, stg1.b, compactImg.im, VK_IMAGE_LAYOUT_GENERAL);
            VkImageMemoryBarrier2 fbs[2]{
                {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, nullptr, VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE,
                 VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                 VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
                 flowImg.im, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}},
                {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, nullptr, VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE,
                 VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                 VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
                 flow8Img.im, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}},
            };
            VkDependencyInfo fdep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0, 0, nullptr, 0, nullptr, 2, fbs};
            vk.fn.cmdPipelineBarrier2(cmd, &fdep);
            vk_check(vk.pEndCommandBuffer(cmd), "t8PrepEnd");
            vk_check(vk.pResetFences(vk.dev, 1, &fence), "t8PrepRstF");
            VkCommandBufferSubmitInfo cbs{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, cmd, 0};
            VkSubmitInfo2 sub{VK_STRUCTURE_TYPE_SUBMIT_INFO_2, nullptr, 0, 0, nullptr, 1, &cbs, 0, nullptr};
            vk_check(vk.pQueueSubmit2(vk.queue, 1, &sub, fence), "t8PrepSub");
            vk_check(vk.pWaitForFences(vk.dev, 1, &fence, VK_TRUE, 2000000000ull), "t8PrepWait");

            auto bench_guided = [&](bool use8x8) -> std::pair<double, double> {
                std::vector<double> ms;
                FramePC pc{};
                pc.width = w; pc.height = h; pc.outWidth = w; pc.outHeight = h;
                pc.action = 7; pc.hdr = 0; pc.white = 1.0f; pc.gridW = w; pc.gridH = h; pc.regional = 5;
                pc.pad[0] = 0x200000; pc.pad[1] = 1;
                VkDescriptorImageInfo cmpI{VK_NULL_HANDLE, compactImg.iv, VK_IMAGE_LAYOUT_GENERAL};
                VkDescriptorImageInfo guiI{VK_NULL_HANDLE, guideImg.iv, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                VkDescriptorImageInfo flwI{VK_NULL_HANDLE, use8x8 ? flow8Img.iv : flowImg.iv, VK_IMAGE_LAYOUT_GENERAL};
                VkDescriptorBufferInfo stI{statsBuf.b, 0, 16};
                VkDescriptorBufferInfo sb0{fs.tile_buffer(r1.step_slot), 0, VK_WHOLE_SIZE};
                VkWriteDescriptorSet ws[8]{
                    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &cmpI},
                    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 1, 0, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &guiI},
                    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &flwI},
                    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &stI},
                    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 4, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &sb0},
                    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 5, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &sb0},
                    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 6, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &sb0},
                    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 7, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &sb0},
                };
                const uint32_t gx = ((use8x8 ? fw8 : fw) + 7u) / 8u;
                const uint32_t gy = ((use8x8 ? fh8 : fh) + 7u) / 8u;
                const int n_iters = quick ? 60 : 120;
                for (int it = 0; it < n_iters; ++it) {
                    vk_check(vk.pResetCommandBuffer(cmd, 0), "t8r");
                    vk_check(vk.pBeginCommandBuffer(cmd, &bi), "t8b");
                    vk.pCmdResetQueryPool(cmd, qpool, 0, 2);
                    vk.fn.cmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, qpool, 0);
                    vk.fn.cmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, use8x8 ? cu8Pipe : cuPipe);
                    vk.fn.cmdPushDescriptorSet(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, use8x8 ? cu8Pl : cuPl, 0, 8, ws);
                    vk.fn.cmdPushConstants(cmd, use8x8 ? cu8Pl : cuPl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
                    vk.fn.cmdDispatch(cmd, gx, gy, 1u);
                    vk.fn.cmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, qpool, 1);
                    vk_check(vk.pEndCommandBuffer(cmd), "t8e");
                    vk_check(vk.pResetFences(vk.dev, 1, &fence), "t8rf");
                    vk_check(vk.pQueueSubmit2(vk.queue, 1, &sub, fence), "t8s");
                    vk_check(vk.pWaitForFences(vk.dev, 1, &fence, VK_TRUE, 2000000000ull), "t8w");
                    if (it >= 15) {
                        uint64_t ts[2]{};
                        vk_check(vk.pGetQueryPoolResults(vk.dev, qpool, 0, 2, sizeof(ts), ts, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT), "t8ts");
                        ms.push_back(double((ts[1] - ts[0]) & vk.ts_mask) * vk.tick_ms);
                    }
                }
                return {percentile(ms, 0.50), percentile(ms, 0.95)};
            };
            auto [g16_50, g16_95] = bench_guided(false);
            auto [g8_50,  g8_95]  = bench_guided(true);
            std::printf("  GUIDED FLOW GPU %dx%d (obj pan)  | 16x16 p50=%.4fms p95=%.4fms | 8x8 p50=%.4fms p95=%.4fms (budget <= 0.1580ms)\n",
                        w, h, g16_50, g16_95, g8_50, g8_95);

            // Also benchmark 100% full-screen textured pan (worst-case active guided tiles, zero isStill shortcuts!)
            auto fill_full_pan = [&](__fp16* dst, int shift_x) {
                for (int y = 0; y < h; ++y) {
                    for (int x = 0; x < w; ++x) {
                        const float u = float(x - shift_x), v = float(y);
                        const float r = std::clamp(0.45f + 0.30f * std::sin(u * 0.17f + v * 0.05f) + 0.15f * std::cos(u * 0.31f), 0.05f, 0.95f);
                        const float g = std::clamp(0.45f + 0.28f * std::cos(v * 0.19f - u * 0.07f) + 0.15f * std::sin((u + v) * 0.23f), 0.05f, 0.95f);
                        const float b = std::clamp(0.45f + 0.26f * std::sin((u - v) * 0.13f) + 0.14f * std::cos(v * 0.29f), 0.05f, 0.95f);
                        const size_t i = (size_t(y) * size_t(w) + size_t(x)) * 4u;
                        dst[i + 0] = __fp16(r); dst[i + 1] = __fp16(g); dst[i + 2] = __fp16(b); dst[i + 3] = __fp16(1.0f);
                    }
                }
            };
            fs.reset_history();
            fill_full_pan(static_cast<__fp16*>(stg0.p), 0);
            fill_full_pan(static_cast<__fp16*>(stg1.p), 8);
            vk_check(vk.pResetCommandBuffer(cmd, 0), "t8FpRst");
            vk_check(vk.pBeginCommandBuffer(cmd, &bi), "t8FpBeg");
            fs.record_from_uma_buffer(cmd, stg0.b, uint32_t(w), 0);
            r1 = fs.record_from_uma_buffer(cmd, stg1.b, uint32_t(w), 0);
            upload_img(cmd, stg0.b, guideImg.im, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            upload_img(cmd, stg1.b, compactImg.im, VK_IMAGE_LAYOUT_GENERAL);
            vk_check(vk.pEndCommandBuffer(cmd), "t8FpEnd");
            vk_check(vk.pResetFences(vk.dev, 1, &fence), "t8FpRstF");
            vk_check(vk.pQueueSubmit2(vk.queue, 1, &sub, fence), "t8FpSub");
            vk_check(vk.pWaitForFences(vk.dev, 1, &fence, VK_TRUE, 2000000000ull), "t8FpWait");
            auto [fp16_50, fp16_95] = bench_guided(false);
            auto [fp8_50,  fp8_95]  = bench_guided(true);
            std::printf("  GUIDED FLOW GPU %dx%d (full pan) | 16x16 p50=%.4fms p95=%.4fms | 8x8 p50=%.4fms p95=%.4fms (budget <= 0.1580ms)\n",
                        w, h, fp16_50, fp16_95, fp8_50, fp8_95);
        }

        rm_buf(vk, stg4); rm_buf(vk, stg3);
    }

    // Mirrored ABBA 2-round GPU timing of flow pass alone (dx=16, 1-step moving scene)
    if (!quick) {
        fs.reset_history();
        fill_scene(static_cast<__fp16*>(stg0.p), w, h, base_x, base_y, obj_w, obj_h, false);
        fill_scene(static_cast<__fp16*>(stg1.p), w, h, base_x + 16, base_y, obj_w, obj_h, false);
        vk_check(vk.pResetCommandBuffer(cmd, 0), "tRst");
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        vk_check(vk.pBeginCommandBuffer(cmd, &bi), "tBeg");
        fs.record_from_uma_buffer(cmd, stg0.b, uint32_t(w), 0);
        auto r1 = fs.record_from_uma_buffer(cmd, stg1.b, uint32_t(w), 0);
        upload_img(cmd, stg0.b, guideImg.im, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        upload_img(cmd, stg1.b, compactImg.im, VK_IMAGE_LAYOUT_GENERAL);
        VkImageMemoryBarrier2 fb{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, nullptr,
            VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
            VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
            VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, flowImg.im, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        VkDependencyInfo fdep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0, 0, nullptr, 0, nullptr, 1, &fb};
        vk.fn.cmdPipelineBarrier2(cmd, &fdep);
        vk_check(vk.pEndCommandBuffer(cmd), "tEnd");
        vk_check(vk.pResetFences(vk.dev, 1, &fence), "tRstF");
        VkCommandBufferSubmitInfo cbs0{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, cmd, 0};
        VkSubmitInfo2 sub0{VK_STRUCTURE_TYPE_SUBMIT_INFO_2, nullptr, 0, 0, nullptr, 1, &cbs0, 0, nullptr};
        vk_check(vk.pQueueSubmit2(vk.queue, 1, &sub0, fence), "tSub0");
        vk_check(vk.pWaitForFences(vk.dev, 1, &fence, VK_TRUE, 2000000000ull), "tWait0");

        FramePC pc{};
        pc.width = w; pc.height = h; pc.outWidth = w; pc.outHeight = h;
        pc.action = 7; pc.hdr = 0; pc.white = 1.0f; pc.gridW = w; pc.gridH = h; pc.regional = 5;
        VkDescriptorImageInfo cmpI{VK_NULL_HANDLE, compactImg.iv, VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo guiI{VK_NULL_HANDLE, guideImg.iv, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkDescriptorImageInfo flwI{VK_NULL_HANDLE, flowImg.iv, VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorBufferInfo stI{statsBuf.b, 0, 16};
        VkDescriptorBufferInfo sb0{fs.tile_buffer(r1.step_slot), 0, VK_WHOLE_SIZE};

        auto time_arm = [&](bool catchup) -> std::pair<double, double> {
            std::vector<double> ms;
            pc.pad[1] = catchup ? 1 : 0;
            for (int it = 0; it < 120; ++it) {
                vk_check(vk.pResetCommandBuffer(cmd, 0), "tr");
                vk_check(vk.pBeginCommandBuffer(cmd, &bi), "tb");
                vk.pCmdResetQueryPool(cmd, qpool, 0, 2);
                vk.fn.cmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, qpool, 0);
                if (catchup) {
                    VkWriteDescriptorSet ws[8]{
                        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &cmpI},
                        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 1, 0, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &guiI},
                        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &flwI},
                        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &stI},
                        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 4, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &sb0},
                        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 5, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &sb0},
                        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 6, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &sb0},
                        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 7, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &sb0},
                    };
                    vk.fn.cmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, cuPipe);
                    vk.fn.cmdPushDescriptorSet(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, cuPl, 0, 8, ws);
                    vk.fn.cmdPushConstants(cmd, cuPl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
                } else {
                    VkWriteDescriptorSet ws[4]{
                        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &cmpI},
                        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 1, 0, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &guiI},
                        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &flwI},
                        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &stI},
                    };
                    vk.fn.cmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, basePipe);
                    vk.fn.cmdPushDescriptorSet(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, basePl, 0, 4, ws);
                    vk.fn.cmdPushConstants(cmd, basePl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
                }
                vk.fn.cmdDispatch(cmd, (fw + 7u) / 8u, (fh + 7u) / 8u, 1u);
                vk.fn.cmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, qpool, 1);
                vk_check(vk.pEndCommandBuffer(cmd), "te");
                vk_check(vk.pResetFences(vk.dev, 1, &fence), "trf");
                vk_check(vk.pQueueSubmit2(vk.queue, 1, &sub0, fence), "tsub");
                vk_check(vk.pWaitForFences(vk.dev, 1, &fence, VK_TRUE, 2000000000ull), "twait");
                if (it >= 20) {
                    uint64_t ts[2]{};
                    vk_check(vk.pGetQueryPoolResults(vk.dev, qpool, 0, 2, sizeof(ts), ts, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT), "gts");
                    ms.push_back(double((ts[1] - ts[0]) & vk.ts_mask) * vk.tick_ms);
                }
            }
            return {percentile(ms, 0.50), percentile(ms, 0.95)};
        };

        const bool order[4] = {false, true, true, false};
        double b50[2]{}, c50[2]{}, c95[2]{};
        int bi_i = 0, ci_i = 0;
        for (int r = 0; r < 4; ++r) {
            auto [p50, p95] = time_arm(order[r]);
            std::printf("  FLOW GPU %dx%d round=%d arm=%-7s | p50=%.4fms p95=%.4fms\n",
                        w, h, r + 1, order[r] ? "CATCHUP" : "BASE", p50, p95);
            if (order[r]) { c50[ci_i] = p50; c95[ci_i] = p95; ++ci_i; }
            else { b50[bi_i++] = p50; }
        }
        const double bm = 0.5 * (b50[0] + b50[1]), bs = std::fabs(b50[0] - b50[1]);
        const double cm = 0.5 * (c50[0] + c50[1]), cs = std::fabs(c50[0] - c50[1]);
        const double extra = cm - bm;
        std::printf("  TIMING SUMMARY %dx%d | BASE=%.4fms (spread=%.4fms) CATCHUP=%.4fms (spread=%.4fms) extra=%+.4fms (gate <= 0.0500ms)\n",
                    w, h, bm, bs, cm, cs, extra);
        if (extra > 0.05) all_passed = false;

        // r38 Step 2: Measure GPU cost of wider catch-up search radii (radius = 2, 4, 6) + time scaling on Adreno!
        for (int rad : {2, 4, 6}) {
            pc.pad[0] = 0x100000 | ((rad & 0xF) << 16) | 4096; // scale=1.0, radius=rad
            auto [rp50, rp95] = time_arm(true);
            std::printf("  RADIUS BENCH %dx%d rad=%d (time-scaled) | p50=%.4fms p95=%.4fms extra_vs_base=%+.4fms\n",
                        w, h, rad, rp50, rp95, rp50 - bm);
        }
        pc.pad[0] = 0;

        // Measure extra wait before drawing when draw waits on stepDoneSem (worst-case back-to-back vs 0.4ms WSI lead)
        VkSemaphoreTypeCreateInfo stci{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, nullptr, VK_SEMAPHORE_TYPE_TIMELINE, 0};
        VkSemaphoreCreateInfo smci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &stci};
        VkSemaphore stepSem = VK_NULL_HANDLE;
        vk_check(vk.pCreateSemaphore(vk.dev, &smci, nullptr, &stepSem), "stepSem");
        uint64_t sVal = 0;
        std::vector<double> wait_b2b_ms, wait_lead_ms;
        for (int it = 0; it < 50; ++it) {
            vk_check(vk.pResetCommandBuffer(cmd2, 0), "wRst");
            vk_check(vk.pBeginCommandBuffer(cmd2, &bi), "wBeg");
            fs.record_from_uma_buffer(cmd2, (it & 1) ? stg1.b : stg0.b, uint32_t(w), 0);
            vk_check(vk.pEndCommandBuffer(cmd2), "wEnd");
            ++sVal;
            VkCommandBufferSubmitInfo cbs{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, cmd2, 0};
            VkSemaphoreSubmitInfo sig{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, stepSem, sVal, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, 0};
            VkSubmitInfo2 sub{VK_STRUCTURE_TYPE_SUBMIT_INFO_2, nullptr, 0, 0, nullptr, 1, &cbs, 1, &sig};
            const auto t0 = std::chrono::steady_clock::now();
            vk_check(vk.pQueueSubmit2(vk.queue, 1, &sub, VK_NULL_HANDLE), "wSub");
            if (it >= 25) {
                // Simulate 0.40 ms WSI acquire + select + upload lead before draw submits
                while (std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() < 0.40) {}
                const auto t1 = std::chrono::steady_clock::now();
                VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, nullptr, 0, 1, &stepSem, &sVal};
                vk_check(vk.pWaitSemaphores(vk.dev, &wi, 2000000000ull), "wWaitL");
                wait_lead_ms.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t1).count());
            } else {
                VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, nullptr, 0, 1, &stepSem, &sVal};
                vk_check(vk.pWaitSemaphores(vk.dev, &wi, 2000000000ull), "wWait0");
                if (it >= 5) wait_b2b_ms.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
            }
        }
        std::printf("  DRAW WAIT %dx%d | back-to-back p50=%.3fms p95=%.3fms | after 0.4ms WSI lead p50=%.3fms p95=%.3fms\n",
                    w, h, percentile(wait_b2b_ms, 0.50), percentile(wait_b2b_ms, 0.95),
                    percentile(wait_lead_ms, 0.50), percentile(wait_lead_ms, 0.95));
        vk.pDestroySemaphore(vk.dev, stepSem, nullptr);
    }

    vk.pDestroyQueryPool(vk.dev, qpool, nullptr);
    vk.pDestroyFence(vk.dev, fence, nullptr);
    rm_img(vk, flow8Img); rm_img(vk, flowImg); rm_img(vk, compactImg); rm_img(vk, guideImg);
    rm_buf(vk, statsBuf); rm_buf(vk, flow8Rb); rm_buf(vk, flowRb); rm_buf(vk, stg2); rm_buf(vk, stg1); rm_buf(vk, stg0);
    vk.fn.destroyPipeline(vk.dev, basePipe, nullptr);
    vk.fn.destroyPipeline(vk.dev, cuPipe, nullptr);
    vk.fn.destroyPipeline(vk.dev, cu8Pipe, nullptr);
    vk.fn.destroyPipelineLayout(vk.dev, basePl, nullptr);
    vk.fn.destroyPipelineLayout(vk.dev, cuPl, nullptr);
    vk.fn.destroyPipelineLayout(vk.dev, cu8Pl, nullptr);
    vk.fn.destroyDescriptorSetLayout(vk.dev, baseDsl, nullptr);
    vk.fn.destroyDescriptorSetLayout(vk.dev, cuDsl, nullptr);
    vk.fn.destroyDescriptorSetLayout(vk.dev, cu8Dsl, nullptr);

    if (!all_passed || total_still_diffs > 0 || total_hud_diffs > 0 || cut_diffs > 0) {
        throw std::runtime_error("Step 5 catch-up verification failed pass gate");
    }
}

}  // namespace

int main(int argc, char** argv) try {
    bool quick = false;
    for (int i = 1; i < argc; ++i)
        if (std::string(argv[i]) == "--quick") quick = true;
    VkCtx vk;
    vk.init();
    std::printf("[vk_catchup_bench] Device: %s | tick_ms=%.6f\n", vk.device_name.c_str(), vk.tick_ms);
    run_grid_bench(vk, 640, 360, quick);
    run_grid_bench(vk, 384, 224, quick);
    // r41 Step 0b: non-multiple-of-8 partial-tile boundary parity on real Adreno SPIR-V
    run_grid_bench(vk, 324, 196, /*quick=*/true);
    run_grid_bench(vk, 508, 284, /*quick=*/true);
    std::printf("[vk_catchup_bench] ALL STEP 5 CATCH-UP GATES PASSED\n");
    return 0;
} catch (const std::exception& ex) {
    std::fprintf(stderr, "FATAL: %s\n", ex.what());
    return 1;
}
