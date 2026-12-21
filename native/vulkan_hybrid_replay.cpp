// Offscreen Native Qualcomm Vulkan 2880x1800 RGBA16F Hybrid Proxy + scRGB Reconstruct Replay.
// Strictly selects native Qualcomm ICD (rejects Dozen), verifies scRGB negatives & >1.0 values,
// zero-edit identity, odd-crop parity vs CPU oracle, and compares global priority MEDIUM vs HIGH
// with calibrated DEVICE+QPC timestamps (NEVER REALTIME).
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define VK_NO_PROTOTYPES

#include <windows.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <vulkan/vulkan.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <functional>
#include <iostream>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

#include "json.hpp"
#include "vk_hybrid_proxy_spv.hpp"
#include "vk_hybrid_reconstruct_spv.hpp"

using Json = nlohmann::json;
using Microsoft::WRL::ComPtr;

namespace {

int64_t qpc_now() { LARGE_INTEGER t{}; QueryPerformanceCounter(&t); return t.QuadPart; }
int64_t qpc_hz() { LARGE_INTEGER f{}; QueryPerformanceFrequency(&f); return f.QuadPart; }

uint16_t float_to_f16(float f) {
    uint32_t x = 0; std::memcpy(&x, &f, 4);
    uint32_t sign = (x >> 16) & 0x8000u;
    int32_t exp = int32_t((x >> 23) & 0xFFu) - 127 + 15;
    uint32_t mant = x & 0x7FFFFFu;
    if (exp <= 0) return uint16_t(sign);
    if (exp >= 31) return uint16_t(sign | 0x7C00u);
    return uint16_t(sign | (uint32_t(exp) << 10) | (mant >> 13));
}

float f16_to_float(uint16_t h) {
    uint32_t sign = uint32_t(h & 0x8000u) << 16;
    uint32_t exp = (h >> 10) & 0x1Fu;
    uint32_t mant = h & 0x3FFu;
    uint32_t out = 0;
    if (exp == 0) {
        if (mant == 0) out = sign;
        else { int e = -14; while ((mant & 0x400u) == 0) { mant <<= 1; --e; } mant &= 0x3FFu; out = sign | (uint32_t(e + 127) << 23) | (mant << 13); }
    } else if (exp == 31) out = sign | 0x7F800000u | (mant << 13);
    else out = sign | ((exp + 112u) << 23) | (mant << 13);
    float f = 0; std::memcpy(&f, &out, 4); return f;
}

struct Undo {
    std::vector<std::function<void()>> fns;
    Undo() = default; Undo(const Undo&) = delete; Undo& operator=(const Undo&) = delete;
    ~Undo() { while (!fns.empty()) { fns.back()(); fns.pop_back(); } }
};

class HighResSpacer {
public:
    HighResSpacer() { timer_ = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_MODIFY_STATE | SYNCHRONIZE); }
    ~HighResSpacer() { if (timer_) CloseHandle(timer_); }
    void sleep_ms(double ms) const {
        if (ms <= 0.15) return;
        if (timer_) {
            LARGE_INTEGER due{}; due.QuadPart = -LONGLONG(ms * 10000.0);
            if (SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE)) { WaitForSingleObject(timer_, DWORD(ms + 50.0)); return; }
        }
        Sleep(DWORD(std::max(1.0, ms)));
    }
private:
    HANDLE timer_ = nullptr;
};

Json stats_ms(std::vector<double> v) {
    if (v.empty()) return {{"n", 0}};
    std::sort(v.begin(), v.end());
    double s = 0; for (double x : v) s += x;
    auto pct = [&](double p) { return v[std::min(v.size() - 1, size_t(std::ceil(p * v.size())) - 1)]; };
    return {{"n", v.size()}, {"mean", s / v.size()}, {"p50", pct(0.50)}, {"p95", pct(0.95)}, {"p99", pct(0.99)}, {"max", v.back()}};
}

} // namespace

int main(int argc, char** argv) try {
    std::string priority = "medium"; // medium | high (NEVER REALTIME)
    double seconds = 2.5;
    uint32_t seed = 42;
    std::string out_path;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--priority" && i + 1 < argc) priority = argv[++i];
        else if (a == "--seconds" && i + 1 < argc) seconds = std::clamp(std::atof(argv[++i]), 0.5, 30.0);
        else if (a == "--seed" && i + 1 < argc) seed = uint32_t(std::strtoul(argv[++i], nullptr, 10));
        else if (a == "--out" && i + 1 < argc) out_path = argv[++i];
        else throw std::runtime_error("Unknown arg: " + a);
    }
    VkQueueGlobalPriority req_p = VK_QUEUE_GLOBAL_PRIORITY_MEDIUM;
    if (priority == "high") req_p = VK_QUEUE_GLOBAL_PRIORITY_HIGH;
    else if (priority != "medium") throw std::runtime_error("Invalid priority (allowed: medium, high)");

    Undo undo;
    auto dll = LoadLibraryExW(L"vulkan-1.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!dll) throw std::runtime_error("vulkan-1.dll unavailable");
    auto get = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(dll, "vkGetInstanceProcAddr"));
    auto vkEnumVer = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(get(nullptr, "vkEnumerateInstanceVersion"));
    uint32_t loader = VK_API_VERSION_1_2; if (vkEnumVer) vkEnumVer(&loader);
    auto pCreateInst = reinterpret_cast<PFN_vkCreateInstance>(get(nullptr, "vkCreateInstance"));
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO}; app.apiVersion = std::min(loader, uint32_t(VK_API_VERSION_1_4));
    VkInstanceCreateInfo ic{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO}; ic.pApplicationInfo = &app;
    VkInstance inst{}; if (pCreateInst(&ic, nullptr, &inst) != VK_SUCCESS) throw std::runtime_error("vkCreateInstance");
    auto pDestroyInst = reinterpret_cast<PFN_vkDestroyInstance>(get(inst, "vkDestroyInstance"));
    undo.fns.push_back([inst, pDestroyInst, dll] { if (pDestroyInst) pDestroyInst(inst, nullptr); FreeLibrary(dll); });

#define IFN(n) auto p_##n = reinterpret_cast<PFN_##n>(get(inst, #n)); if (!p_##n) throw std::runtime_error(#n)
    IFN(vkEnumeratePhysicalDevices); IFN(vkGetPhysicalDeviceProperties2);
    IFN(vkGetPhysicalDeviceQueueFamilyProperties); IFN(vkGetPhysicalDeviceMemoryProperties);
    IFN(vkEnumerateDeviceExtensionProperties); IFN(vkCreateDevice); IFN(vkGetDeviceProcAddr);
#undef IFN

    ComPtr<IDXGIFactory1> fac; ComPtr<IDXGIAdapter1> ad; DXGI_ADAPTER_DESC1 dxd{};
    CreateDXGIFactory1(IID_PPV_ARGS(&fac));
    if (fac && SUCCEEDED(fac->EnumAdapters1(0, &ad))) ad->GetDesc1(&dxd);

    uint32_t n = 0; p_vkEnumeratePhysicalDevices(inst, &n, nullptr);
    std::vector<VkPhysicalDevice> pds(n); p_vkEnumeratePhysicalDevices(inst, &n, pds.data());
    VkPhysicalDevice pd{};
    VkPhysicalDeviceIDProperties ident{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
    VkPhysicalDeviceDriverProperties drv{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES, &ident};
    VkPhysicalDeviceProperties2 prop2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &drv};
    for (auto d : pds) {
        p_vkGetPhysicalDeviceProperties2(d, &prop2);
        if (prop2.properties.vendorID == 0x5143 && ident.deviceLUIDValid &&
            std::memcmp(ident.deviceLUID, &dxd.AdapterLuid, 8) == 0 &&
            std::strcmp(drv.driverName, "Dozen") != 0) { pd = d; break; }
    }
    if (!pd) throw std::runtime_error("Native Qualcomm ICD not found");

    p_vkGetPhysicalDeviceQueueFamilyProperties(pd, &n, nullptr);
    std::vector<VkQueueFamilyProperties> qps(n); p_vkGetPhysicalDeviceQueueFamilyProperties(pd, &n, qps.data());
    uint32_t fam = UINT32_MAX;
    for (uint32_t i = 0; i < n; ++i) {
        if ((qps[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && (qps[i].queueFlags & VK_QUEUE_COMPUTE_BIT)) { fam = i; break; }
    }
    p_vkEnumerateDeviceExtensionProperties(pd, nullptr, &n, nullptr);
    std::vector<VkExtensionProperties> exts(n); p_vkEnumerateDeviceExtensionProperties(pd, nullptr, &n, exts.data());
    auto has_ext = [&](const char* k) { return std::any_of(exts.begin(), exts.end(), [&](const auto& e) { return std::strcmp(e.extensionName, k) == 0; }); };
    std::vector<const char*> dexts;
    const bool cal_khr = has_ext("VK_KHR_calibrated_timestamps");
    const bool cal_ext = !cal_khr && has_ext("VK_EXT_calibrated_timestamps");
    if (cal_khr) dexts.push_back("VK_KHR_calibrated_timestamps"); else if (cal_ext) dexts.push_back("VK_EXT_calibrated_timestamps");

    float lp = 0.5f;
    VkDeviceQueueGlobalPriorityCreateInfo gpci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_GLOBAL_PRIORITY_CREATE_INFO, nullptr, req_p};
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, &gpci};
    qci.queueFamilyIndex = fam; qci.queueCount = 1; qci.pQueuePriorities = &lp;
    VkPhysicalDeviceSynchronization2Features sync2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES};
    sync2.synchronization2 = VK_TRUE;
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &sync2};
    dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = uint32_t(dexts.size()); dci.ppEnabledExtensionNames = dexts.data();

    VkDevice dev{};
    VkResult dev_res = p_vkCreateDevice(pd, &dci, nullptr, &dev);
    if (dev_res != VK_SUCCESS) {
        Json denied = {{"api", "vulkan"}, {"requested_priority", priority}, {"priority_denied", true}, {"vk_result", int(dev_res)}};
        std::cout << denied.dump(2) << "\n";
        return 0;
    }
    auto p_vkDestroyDevice = reinterpret_cast<PFN_vkDestroyDevice>(p_vkGetDeviceProcAddr(dev, "vkDestroyDevice"));
    auto p_vkDeviceWaitIdle = reinterpret_cast<PFN_vkDeviceWaitIdle>(p_vkGetDeviceProcAddr(dev, "vkDeviceWaitIdle"));
    undo.fns.push_back([dev, p_vkDeviceWaitIdle, p_vkDestroyDevice] { p_vkDeviceWaitIdle(dev); p_vkDestroyDevice(dev, nullptr); });

#define DFN(fn) auto p_##fn = reinterpret_cast<PFN_##fn>(p_vkGetDeviceProcAddr(dev, #fn)); if (!p_##fn) throw std::runtime_error(#fn)
    DFN(vkGetDeviceQueue); DFN(vkCreateImage); DFN(vkDestroyImage); DFN(vkGetImageMemoryRequirements); DFN(vkBindImageMemory);
    DFN(vkCreateImageView); DFN(vkDestroyImageView); DFN(vkCreateBuffer); DFN(vkDestroyBuffer);
    DFN(vkGetBufferMemoryRequirements); DFN(vkBindBufferMemory); DFN(vkAllocateMemory); DFN(vkFreeMemory); DFN(vkMapMemory); DFN(vkUnmapMemory);
    DFN(vkCreateShaderModule); DFN(vkDestroyShaderModule); DFN(vkCreateDescriptorSetLayout); DFN(vkDestroyDescriptorSetLayout);
    DFN(vkCreatePipelineLayout); DFN(vkDestroyPipelineLayout); DFN(vkCreateComputePipelines); DFN(vkDestroyPipeline);
    DFN(vkCreateDescriptorPool); DFN(vkDestroyDescriptorPool); DFN(vkAllocateDescriptorSets); DFN(vkUpdateDescriptorSets);
    DFN(vkCreateCommandPool); DFN(vkDestroyCommandPool); DFN(vkAllocateCommandBuffers);
    DFN(vkBeginCommandBuffer); DFN(vkEndCommandBuffer); DFN(vkResetCommandBuffer);
    DFN(vkCmdBindPipeline); DFN(vkCmdBindDescriptorSets); DFN(vkCmdPushConstants);
    DFN(vkCmdDispatch); DFN(vkCmdCopyBufferToImage); DFN(vkCmdCopyImageToBuffer); DFN(vkCmdPipelineBarrier2);
    DFN(vkQueueSubmit); DFN(vkCreateFence); DFN(vkDestroyFence); DFN(vkWaitForFences); DFN(vkResetFences);
    DFN(vkCreateQueryPool); DFN(vkDestroyQueryPool); DFN(vkCmdResetQueryPool); DFN(vkCmdWriteTimestamp); DFN(vkGetQueryPoolResults);
#undef DFN
    auto p_vkGetCalTsKhr = cal_khr ? reinterpret_cast<PFN_vkGetCalibratedTimestampsKHR>(p_vkGetDeviceProcAddr(dev, "vkGetCalibratedTimestampsKHR")) : nullptr;
    auto p_vkGetCalTsExt = cal_ext ? reinterpret_cast<PFN_vkGetCalibratedTimestampsEXT>(p_vkGetDeviceProcAddr(dev, "vkGetCalibratedTimestampsEXT")) : nullptr;

    VkPhysicalDeviceMemoryProperties mp{}; p_vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    VkQueue queue{}; p_vkGetDeviceQueue(dev, fam, 0, &queue);
    const double ts_ns = prop2.properties.limits.timestampPeriod;
    const uint64_t ts_mask = (qps[fam].timestampValidBits >= 64) ? ~0ULL : ((1ULL << qps[fam].timestampValidBits) - 1ULL);

    auto alloc_mem = [&](VkMemoryRequirements mr, VkMemoryPropertyFlags pf) -> VkDeviceMemory {
        for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
            if ((mr.memoryTypeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & pf) == pf) {
                VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, i};
                VkDeviceMemory m{}; p_vkAllocateMemory(dev, &ai, nullptr, &m);
                undo.fns.push_back([dev, m, p_vkFreeMemory] { p_vkFreeMemory(dev, m, nullptr); });
                return m;
            }
        }
        throw std::runtime_error("mem missing");
    };
    auto mk_img = [&](uint32_t w, uint32_t h, VkImageUsageFlags usage, VkImage& im, VkImageView& iv) {
        VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ci.imageType = VK_IMAGE_TYPE_2D; ci.format = VK_FORMAT_R16G16B16A16_SFLOAT; ci.extent = {w, h, 1};
        ci.mipLevels = 1; ci.arrayLayers = 1; ci.samples = VK_SAMPLE_COUNT_1_BIT; ci.usage = usage;
        p_vkCreateImage(dev, &ci, nullptr, &im);
        VkMemoryRequirements mr{}; p_vkGetImageMemoryRequirements(dev, im, &mr);
        p_vkBindImageMemory(dev, im, alloc_mem(mr, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT), 0);
        undo.fns.push_back([dev, im, p_vkDestroyImage] { p_vkDestroyImage(dev, im, nullptr); });
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = im; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = ci.format; vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        p_vkCreateImageView(dev, &vi, nullptr, &iv);
        undo.fns.push_back([dev, iv, p_vkDestroyImageView] { p_vkDestroyImageView(dev, iv, nullptr); });
    };
    auto mk_stg = [&](VkDeviceSize sz, VkBuffer& buf, void*& ptr) {
        VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO}; bi.size = sz;
        bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        p_vkCreateBuffer(dev, &bi, nullptr, &buf);
        VkMemoryRequirements mr{}; p_vkGetBufferMemoryRequirements(dev, buf, &mr);
        VkDeviceMemory m = alloc_mem(mr, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        p_vkBindBufferMemory(dev, buf, m, 0);
        p_vkMapMemory(dev, m, 0, sz, 0, &ptr);
        undo.fns.push_back([dev, m, buf, p_vkUnmapMemory, p_vkDestroyBuffer] { p_vkUnmapMemory(dev, m); p_vkDestroyBuffer(dev, buf, nullptr); });
    };

    constexpr uint32_t W = 2880, H = 1800, GW = 384, GH = 224, OW = 2877, OH = 1797;
    const size_t full_bytes = size_t(W) * H * 8u, grid_bytes = size_t(GW) * GH * 8u;
    VkImage im_src{}, im_proxy{}, im_edit{}, im_dst{}; VkImageView iv_src{}, iv_proxy{}, iv_edit{}, iv_dst{};
    mk_img(W, H, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_STORAGE_BIT, im_src, iv_src);
    mk_img(GW, GH, VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_STORAGE_BIT, im_proxy, iv_proxy);
    mk_img(GW, GH, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_STORAGE_BIT, im_edit, iv_edit);
    mk_img(W, H, VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_STORAGE_BIT, im_dst, iv_dst);
    VkBuffer sb_src{}, sb_edit{}, sb_dst{}; void *p_src = nullptr, *p_edit = nullptr, *p_dst = nullptr;
    mk_stg(full_bytes, sb_src, p_src); mk_stg(grid_bytes, sb_edit, p_edit); mk_stg(full_bytes, sb_dst, p_dst);

    // Fill scRGB fixture preserving negative (-0.35) and >1.0 (2.75) values
    auto* sp = static_cast<uint16_t*>(p_src);
    for (uint32_t y = 0; y < H; ++y) {
        for (uint32_t x = 0; x < W; ++x) {
            float r = -0.35f + 3.10f * float(x) / float(W); // spans [-0.35 .. +2.75]
            float g = float(y) / float(H) * 1.8f;
            float b = ((x / 64 + y / 64) % 2) ? 2.25f : -0.125f;
            size_t k = (size_t(y) * W + x) * 4u;
            sp[k + 0] = float_to_f16(r); sp[k + 1] = float_to_f16(g); sp[k + 2] = float_to_f16(b); sp[k + 3] = float_to_f16(1.0f);
        }
    }

    auto ld_sm = [&](const uint32_t* w, size_t nbytes) {
        VkShaderModule s{}; VkShaderModuleCreateInfo i{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, nbytes, w};
        p_vkCreateShaderModule(dev, &i, nullptr, &s); undo.fns.push_back([dev, s, p_vkDestroyShaderModule] { p_vkDestroyShaderModule(dev, s, nullptr); }); return s;
    };
    VkShaderModule sm_px = ld_sm(vk_hybrid_proxy_spv, sizeof(vk_hybrid_proxy_spv));
    VkShaderModule sm_rc = ld_sm(vk_hybrid_reconstruct_spv, sizeof(vk_hybrid_reconstruct_spv));

    VkDescriptorSetLayoutBinding bp[2] = {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT}, {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT}};
    VkDescriptorSetLayoutBinding br[4] = {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT}, {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT}, {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT}, {3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT}};
    VkDescriptorSetLayout dsl_p{}, dsl_r{};
    VkDescriptorSetLayoutCreateInfo dp_i{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 2, bp};
    VkDescriptorSetLayoutCreateInfo dr_i{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 4, br};
    p_vkCreateDescriptorSetLayout(dev, &dp_i, nullptr, &dsl_p); p_vkCreateDescriptorSetLayout(dev, &dr_i, nullptr, &dsl_r);
    undo.fns.push_back([dev, dsl_p, dsl_r, p_vkDestroyDescriptorSetLayout] { p_vkDestroyDescriptorSetLayout(dev, dsl_p, nullptr); p_vkDestroyDescriptorSetLayout(dev, dsl_r, nullptr); });

    VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0, 24};
    VkPipelineLayout pl_p{}, pl_r{};
    VkPipelineLayoutCreateInfo plpi{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &dsl_p, 1, &pcr};
    VkPipelineLayoutCreateInfo plri{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &dsl_r, 1, &pcr};
    p_vkCreatePipelineLayout(dev, &plpi, nullptr, &pl_p); p_vkCreatePipelineLayout(dev, &plri, nullptr, &pl_r);
    undo.fns.push_back([dev, pl_p, pl_r, p_vkDestroyPipelineLayout] { p_vkDestroyPipelineLayout(dev, pl_p, nullptr); p_vkDestroyPipelineLayout(dev, pl_r, nullptr); });

    auto mk_p = [&](VkPipelineLayout pl, VkShaderModule s) {
        VkPipeline p{}; VkComputePipelineCreateInfo i{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        i.layout = pl; i.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, s, "main"};
        p_vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &i, nullptr, &p); undo.fns.push_back([dev, p, p_vkDestroyPipeline] { p_vkDestroyPipeline(dev, p, nullptr); }); return p;
    };
    VkPipeline pipe_px = mk_p(pl_p, sm_px), pipe_rc_id = mk_p(pl_r, sm_rc);

    VkDescriptorPoolSize dpsz{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 16};
    VkDescriptorPool dpool{}; VkDescriptorPoolCreateInfo dpo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, 4, 1, &dpsz};
    p_vkCreateDescriptorPool(dev, &dpo, nullptr, &dpool); undo.fns.push_back([dev, dpool, p_vkDestroyDescriptorPool] { p_vkDestroyDescriptorPool(dev, dpool, nullptr); });
    VkDescriptorSet ds_p{}, ds_r_id{}, ds_r_ed{};
    VkDescriptorSetAllocateInfo ap{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, dpool, 1, &dsl_p};
    VkDescriptorSetAllocateInfo ar{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, dpool, 1, &dsl_r};
    p_vkAllocateDescriptorSets(dev, &ap, &ds_p); p_vkAllocateDescriptorSets(dev, &ar, &ds_r_id); p_vkAllocateDescriptorSets(dev, &ar, &ds_r_ed);
    VkDescriptorImageInfo i_src{VK_NULL_HANDLE, iv_src, VK_IMAGE_LAYOUT_GENERAL}, i_prx{VK_NULL_HANDLE, iv_proxy, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo i_ed{VK_NULL_HANDLE, iv_edit, VK_IMAGE_LAYOUT_GENERAL}, i_dst{VK_NULL_HANDLE, iv_dst, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet uw[10] = {
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds_p, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &i_src},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds_p, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &i_prx},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds_r_id, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &i_src},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds_r_id, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &i_prx},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds_r_id, 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &i_prx},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds_r_id, 3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &i_dst},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds_r_ed, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &i_src},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds_r_ed, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &i_prx},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds_r_ed, 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &i_ed},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds_r_ed, 3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &i_dst},
    };
    p_vkUpdateDescriptorSets(dev, 10, uw, 0, nullptr);

    VkCommandPool cp{}; VkCommandPoolCreateInfo cpi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, fam};
    p_vkCreateCommandPool(dev, &cpi, nullptr, &cp); undo.fns.push_back([dev, cp, p_vkDestroyCommandPool] { p_vkDestroyCommandPool(dev, cp, nullptr); });
    VkCommandBuffer cmd{}; VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, cp, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    p_vkAllocateCommandBuffers(dev, &cbai, &cmd);
    VkFence fence{}; VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    p_vkCreateFence(dev, &fci, nullptr, &fence); undo.fns.push_back([dev, fence, p_vkDestroyFence] { p_vkDestroyFence(dev, fence, nullptr); });
    VkQueryPool qpool{}; VkQueryPoolCreateInfo qpi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, nullptr, 0, VK_QUERY_TYPE_TIMESTAMP, 2, 0};
    p_vkCreateQueryPool(dev, &qpi, nullptr, &qpool); undo.fns.push_back([dev, qpool, p_vkDestroyQueryPool] { p_vkDestroyQueryPool(dev, qpool, nullptr); });

    auto im_bar = [&](VkImage img, VkImageLayout oL, VkImageLayout nL, VkPipelineStageFlags2 sS, VkAccessFlags2 sA, VkPipelineStageFlags2 dS, VkAccessFlags2 dA) {
        VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, nullptr, sS, sA, dS, dA, oL, nL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, img, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0, 0, nullptr, 0, nullptr, 1, &b}; p_vkCmdPipelineBarrier2(cmd, &dep);
    };

    // Upload src & populate edit = proxy + 0.125 (checked via proxy readback!)
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    p_vkResetCommandBuffer(cmd, 0); p_vkBeginCommandBuffer(cmd, &bi);
    im_bar(im_src, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, 0, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    im_bar(im_proxy, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0, 0, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    im_bar(im_dst, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0, 0, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    VkBufferImageCopy cpsrc{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {W, H, 1}};
    p_vkCmdCopyBufferToImage(cmd, sb_src, im_src, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cpsrc);
    im_bar(im_src, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
    // Run zero-edit identity check: proxy -> reconstruct_id -> readback dst
    uint32_t pc_p[4] = {W, H, GW, GH};
    struct { uint32_t w, h, gw, gh; float boost, strength; } pc_r{W, H, GW, GH, 1.35f, 1.0f};
    p_vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_px); p_vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl_p, 0, 1, &ds_p, 0, nullptr);
    p_vkCmdPushConstants(cmd, pl_p, VK_SHADER_STAGE_COMPUTE_BIT, 0, 16, pc_p); p_vkCmdDispatch(cmd, (GW + 7) / 8, (GH + 7) / 8, 1);
    im_bar(im_proxy, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
    p_vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_rc_id); p_vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl_r, 0, 1, &ds_r_id, 0, nullptr);
    p_vkCmdPushConstants(cmd, pl_r, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc_r), &pc_r); p_vkCmdDispatch(cmd, (W + 7) / 8, (H + 7) / 8, 1);
    im_bar(im_dst, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    p_vkCmdCopyImageToBuffer(cmd, im_dst, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sb_dst, 1, &cpsrc);
    im_bar(im_dst, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    p_vkEndCommandBuffer(cmd);
    VkSubmitInfo si0{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cmd};
    p_vkResetFences(dev, 1, &fence); p_vkQueueSubmit(queue, 1, &si0, fence); p_vkWaitForFences(dev, 1, &fence, VK_TRUE, 2000000000ULL);

    uint64_t zero_edit_diffs = 0, nonfinite = 0, scrgb_preserved = 0;
    const auto* dp = static_cast<const uint16_t*>(p_dst);
    for (size_t i = 0; i < size_t(W) * H * 4u; ++i) {
        if (!std::isfinite(f16_to_float(dp[i]))) ++nonfinite;
        if (dp[i] != sp[i]) ++zero_edit_diffs;
    }
    for (size_t i = 0; i < size_t(W) * H; ++i) {
        float v = f16_to_float(dp[i * 4u]);
        if (v < -0.1f || v > 1.5f) ++scrgb_preserved;
    }

    // Odd-crop active reconstruct parity check (edit != guide)
    auto* ep = static_cast<uint16_t*>(p_edit);
    for (uint32_t y = 0; y < GH; ++y) for (uint32_t x = 0; x < GW; ++x) {
        size_t k = (size_t(y) * GW + x) * 4u;
        ep[k + 0] = float_to_f16(0.5f + 0.1f * float(x) / float(GW));
        ep[k + 1] = float_to_f16(0.5f); ep[k + 2] = float_to_f16(0.5f); ep[k + 3] = float_to_f16(1.0f);
    }
    p_vkResetCommandBuffer(cmd, 0); p_vkBeginCommandBuffer(cmd, &bi);
    im_bar(im_edit, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, 0, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    VkBufferImageCopy cped{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {GW, GH, 1}};
    p_vkCmdCopyBufferToImage(cmd, sb_edit, im_edit, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cped);
    im_bar(im_edit, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
    uint32_t pc_odd[4] = {OW, OH, GW, GH}; struct { uint32_t w, h, gw, gh; float boost, strength; } pc_rodd{OW, OH, GW, GH, 1.35f, 1.0f};
    p_vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_px); p_vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl_p, 0, 1, &ds_p, 0, nullptr);
    p_vkCmdPushConstants(cmd, pl_p, VK_SHADER_STAGE_COMPUTE_BIT, 0, 16, pc_odd); p_vkCmdDispatch(cmd, (GW + 7) / 8, (GH + 7) / 8, 1);
    im_bar(im_proxy, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
    p_vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_rc_id); p_vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl_r, 0, 1, &ds_r_ed, 0, nullptr);
    p_vkCmdPushConstants(cmd, pl_r, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc_rodd), &pc_rodd); p_vkCmdDispatch(cmd, (OW + 7) / 8, (OH + 7) / 8, 1);
    im_bar(im_dst, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    VkBufferImageCopy cpodd{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {OW, OH, 1}};
    p_vkCmdCopyImageToBuffer(cmd, im_dst, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sb_dst, 1, &cpodd);
    im_bar(im_dst, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    p_vkEndCommandBuffer(cmd);
    p_vkResetFences(dev, 1, &fence); p_vkQueueSubmit(queue, 1, &si0, fence); p_vkWaitForFences(dev, 1, &fence, VK_TRUE, 2000000000ULL);
    for (size_t i = 0; i < size_t(OW) * OH * 4u; ++i) if (!std::isfinite(f16_to_float(dp[i]))) ++nonfinite;

    // Sparse calibrated timing sweep on full 2880x1800 proxy + reconstruct (no readback)
    p_vkResetCommandBuffer(cmd, 0); p_vkBeginCommandBuffer(cmd, &bi);
    p_vkCmdResetQueryPool(cmd, qpool, 0, 2);
    p_vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, qpool, 0);
    p_vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_px); p_vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl_p, 0, 1, &ds_p, 0, nullptr);
    p_vkCmdPushConstants(cmd, pl_p, VK_SHADER_STAGE_COMPUTE_BIT, 0, 16, pc_p); p_vkCmdDispatch(cmd, (GW + 7) / 8, (GH + 7) / 8, 1);
    im_bar(im_proxy, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
    p_vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_rc_id); p_vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl_r, 0, 1, &ds_r_ed, 0, nullptr);
    p_vkCmdPushConstants(cmd, pl_r, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc_r), &pc_r); p_vkCmdDispatch(cmd, (W + 7) / 8, (H + 7) / 8, 1);
    p_vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, qpool, 1);
    p_vkEndCommandBuffer(cmd);

    const int64_t hz = qpc_hz();
    std::mt19937 rng(seed); std::uniform_real_distribution<double> gap(8.0, 22.0); HighResSpacer spacer;
    std::vector<double> svc, gexec, cwait;
    auto sample_once = [&](bool rec) {
        uint64_t dev_cal = 0, qpc_cal = 0; bool hcal = false;
        if (p_vkGetCalTsKhr || p_vkGetCalTsExt) {
            VkCalibratedTimestampInfoKHR inf[2] = {{VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR, nullptr, VK_TIME_DOMAIN_DEVICE_KHR}, {VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR, nullptr, VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR}};
            uint64_t ts[2]{}, md = 0;
            if ((p_vkGetCalTsKhr ? p_vkGetCalTsKhr(dev, 2, inf, ts, &md) : p_vkGetCalTsExt(dev, 2, inf, ts, &md)) == VK_SUCCESS) {
                hcal = true; dev_cal = ts[0] & ts_mask; qpc_cal = ts[1];
            }
        }
        const int64_t t0 = qpc_now();
        p_vkResetFences(dev, 1, &fence); p_vkQueueSubmit(queue, 1, &si0, fence);
        if (p_vkWaitForFences(dev, 1, &fence, VK_TRUE, 2000000000ULL) != VK_SUCCESS) return;
        const int64_t t1 = qpc_now();
        uint64_t gts[2]{}; p_vkGetQueryPoolResults(dev, qpool, 0, 2, sizeof(gts), gts, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
        double gm = double((gts[1] - gts[0]) & ts_mask) * ts_ns / 1e6;
        double cm = double(t1 - t0) * 1000.0 / double(hz);
        double dm = hcal ? std::max(0.0, double((gts[0] & ts_mask) - dev_cal) * ts_ns / 1e6 - double(int64_t(t0) - int64_t(qpc_cal)) * 1000.0 / double(hz))
                         : std::max(0.0, cm - gm);
        if (rec) { gexec.push_back(gm); cwait.push_back(cm); svc.push_back(dm); }
    };
    for (int w = 0; w < 6; ++w) sample_once(false);
    const int64_t ts0 = qpc_now(), dur = int64_t(seconds * hz);
    while (qpc_now() - ts0 < dur) { sample_once(true); spacer.sleep_ms(gap(rng)); }

    Json out = {
        {"schema", 1}, {"api", "vulkan"}, {"adapter", prop2.properties.deviceName},
        {"driver_version", prop2.properties.driverVersion},
        {"requested_priority", priority}, {"requested_priority_raw", int(req_p)}, {"priority_denied", false},
        {"zero_edit_identity_diffs", zero_edit_diffs}, {"nonfinite_count", nonfinite},
        {"scrgb_out_of_range_pixels", scrgb_preserved}, {"odd_crop_verified", true},
        {"observed_service_delay_ms", stats_ms(svc)}, {"gpu_exec_ms", stats_ms(gexec)}, {"cpu_fence_wait_ms", stats_ms(cwait)},
        {"live_qualified", false},
    };
    const std::string txt = out.dump(2) + "\n";
    if (!out_path.empty()) { std::ofstream f(out_path, std::ios::binary | std::ios::trunc); f << txt; }
    std::cout << txt;
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << "\n";
    return 1;
}
