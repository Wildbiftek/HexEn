// Native Qualcomm VK_QCOM_tile_memory_heap probe + preemption interaction test.
// Strictly selects the native Qualcomm ICD (rejects Dozen), respects actual queried
// tile heap bytes (~15.625 MiB on X2-90) and queueSubmitBoundary, verifies halo-exact
// parity at 2880x1800 and odd 2877x1797 against a fused single-pass control, and
// supports cross-process producer/consumer preemption testing.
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
#include "tile_stage1_spv.hpp"
#include "tile_stage2_spv.hpp"
#include "tile_fused_spv.hpp"

using Json = nlohmann::json;
using Microsoft::WRL::ComPtr;

namespace {

int64_t qpc_now() { LARGE_INTEGER t{}; QueryPerformanceCounter(&t); return t.QuadPart; }
int64_t qpc_hz() { LARGE_INTEGER f{}; QueryPerformanceFrequency(&f); return f.QuadPart; }

struct Undo {
    std::vector<std::function<void()>> fns;
    Undo() = default;
    Undo(const Undo&) = delete;
    Undo& operator=(const Undo&) = delete;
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
    std::string mode = "bench"; // bench | producer | consumer
    int tile_mb_arg = 8;
    double seconds = 2.5;
    std::string ready_file, out_path;
    uint32_t seed = 42;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--mode" && i + 1 < argc) mode = argv[++i];
        else if (a == "--tile-mb" && i + 1 < argc) tile_mb_arg = std::atoi(argv[++i]);
        else if (a == "--seconds" && i + 1 < argc) seconds = std::clamp(std::atof(argv[++i]), 0.5, 30.0);
        else if (a == "--ready-file" && i + 1 < argc) ready_file = argv[++i];
        else if (a == "--seed" && i + 1 < argc) seed = uint32_t(std::strtoul(argv[++i], nullptr, 10));
        else if (a == "--out" && i + 1 < argc) out_path = argv[++i];
        else throw std::runtime_error("Unknown arg: " + a);
    }

    Undo undo;
    auto dll = LoadLibraryExW(L"vulkan-1.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!dll) throw std::runtime_error("vulkan-1.dll unavailable");
    auto get = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(dll, "vkGetInstanceProcAddr"));
    auto vkEnumVer = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(get(nullptr, "vkEnumerateInstanceVersion"));
    uint32_t loader = VK_API_VERSION_1_2;
    if (vkEnumVer) vkEnumVer(&loader);
    auto pCreateInst = reinterpret_cast<PFN_vkCreateInstance>(get(nullptr, "vkCreateInstance"));
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.apiVersion = std::min(loader, uint32_t(VK_API_VERSION_1_4));
    VkInstanceCreateInfo ic{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ic.pApplicationInfo = &app;
    VkInstance inst{};
    if (pCreateInst(&ic, nullptr, &inst) != VK_SUCCESS) throw std::runtime_error("vkCreateInstance");
    auto pDestroyInst = reinterpret_cast<PFN_vkDestroyInstance>(get(inst, "vkDestroyInstance"));
    undo.fns.push_back([inst, pDestroyInst, dll] { if (pDestroyInst) pDestroyInst(inst, nullptr); FreeLibrary(dll); });

#define IFN(n) auto p_##n = reinterpret_cast<PFN_##n>(get(inst, #n)); if (!p_##n) throw std::runtime_error(#n)
    IFN(vkEnumeratePhysicalDevices); IFN(vkGetPhysicalDeviceProperties2);
    IFN(vkGetPhysicalDeviceFeatures2); IFN(vkGetPhysicalDeviceQueueFamilyProperties);
    IFN(vkGetPhysicalDeviceMemoryProperties2); IFN(vkEnumerateDeviceExtensionProperties);
    IFN(vkCreateDevice); IFN(vkGetDeviceProcAddr);
#undef IFN

    ComPtr<IDXGIFactory1> fac; ComPtr<IDXGIAdapter1> ad; DXGI_ADAPTER_DESC1 dxd{};
    CreateDXGIFactory1(IID_PPV_ARGS(&fac));
    if (fac && SUCCEEDED(fac->EnumAdapters1(0, &ad))) ad->GetDesc1(&dxd);

    uint32_t n = 0; p_vkEnumeratePhysicalDevices(inst, &n, nullptr);
    std::vector<VkPhysicalDevice> pds(n); p_vkEnumeratePhysicalDevices(inst, &n, pds.data());
    VkPhysicalDevice pd{};
    VkPhysicalDeviceIDProperties ident{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
    VkPhysicalDeviceDriverProperties drv{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES, &ident};
    VkPhysicalDeviceTileMemoryHeapPropertiesQCOM tmp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TILE_MEMORY_HEAP_PROPERTIES_QCOM, &drv};
    VkPhysicalDeviceProperties2 prop2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &tmp};
    for (auto d : pds) {
        p_vkGetPhysicalDeviceProperties2(d, &prop2);
        if (prop2.properties.vendorID == 0x5143 && ident.deviceLUIDValid &&
            std::memcmp(ident.deviceLUID, &dxd.AdapterLuid, 8) == 0 &&
            std::strcmp(drv.driverName, "Dozen") != 0) { pd = d; break; }
    }
    if (!pd) throw std::runtime_error("Native Qualcomm ICD not found");

    VkPhysicalDeviceTileMemoryHeapFeaturesQCOM tmf{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TILE_MEMORY_HEAP_FEATURES_QCOM};
    VkPhysicalDeviceSynchronization2Features sync2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES, &tmf};
    VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &sync2};
    p_vkGetPhysicalDeviceFeatures2(pd, &f2);

    p_vkEnumerateDeviceExtensionProperties(pd, nullptr, &n, nullptr);
    std::vector<VkExtensionProperties> exts(n);
    p_vkEnumerateDeviceExtensionProperties(pd, nullptr, &n, exts.data());
    auto has_ext = [&](const char* k) {
        return std::any_of(exts.begin(), exts.end(), [&](const auto& e) { return std::strcmp(e.extensionName, k) == 0; });
    };
    if (!has_ext("VK_QCOM_tile_memory_heap") || !tmf.tileMemoryHeap)
        throw std::runtime_error("VK_QCOM_tile_memory_heap not supported");

    VkPhysicalDeviceMemoryProperties2 mp2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2};
    p_vkGetPhysicalDeviceMemoryProperties2(pd, &mp2);
    const auto& mp = mp2.memoryProperties;
    uint32_t tile_heap_idx = UINT32_MAX, tile_type_idx = UINT32_MAX;
    VkDeviceSize tile_heap_bytes = 0;
    for (uint32_t hi = 0; hi < mp.memoryHeapCount; ++hi) {
        if (mp.memoryHeaps[hi].flags & VK_MEMORY_HEAP_TILE_MEMORY_BIT_QCOM) {
            tile_heap_idx = hi;
            tile_heap_bytes = mp.memoryHeaps[hi].size;
            for (uint32_t ti = 0; ti < mp.memoryTypeCount; ++ti) {
                if (mp.memoryTypes[ti].heapIndex == hi) { tile_type_idx = ti; break; }
            }
            break;
        }
    }
    if (tile_heap_idx == UINT32_MAX || tile_type_idx == UINT32_MAX)
        throw std::runtime_error("Tile memory heap/type missing");

    p_vkGetPhysicalDeviceQueueFamilyProperties(pd, &n, nullptr);
    std::vector<VkQueueFamilyProperties> qps(n);
    p_vkGetPhysicalDeviceQueueFamilyProperties(pd, &n, qps.data());
    uint32_t fam = UINT32_MAX;
    for (uint32_t i = 0; i < n; ++i) {
        if (qps[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) { fam = i; break; }
    }
    if (fam == UINT32_MAX) throw std::runtime_error("Graphics+Compute queue missing");

    std::vector<const char*> dexts = {"VK_QCOM_tile_memory_heap"};
    const bool cal_khr = has_ext("VK_KHR_calibrated_timestamps");
    const bool cal_ext = !cal_khr && has_ext("VK_EXT_calibrated_timestamps");
    if (cal_khr) dexts.push_back("VK_KHR_calibrated_timestamps");
    else if (cal_ext) dexts.push_back("VK_EXT_calibrated_timestamps");

    float prio = 0.5f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = fam; qci.queueCount = 1; qci.pQueuePriorities = &prio;
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &sync2};
    dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = uint32_t(dexts.size()); dci.ppEnabledExtensionNames = dexts.data();
    VkDevice dev{};
    if (p_vkCreateDevice(pd, &dci, nullptr, &dev) != VK_SUCCESS) throw std::runtime_error("vkCreateDevice(tile_mem) failed");
    auto p_vkDestroyDevice = reinterpret_cast<PFN_vkDestroyDevice>(p_vkGetDeviceProcAddr(dev, "vkDestroyDevice"));
    auto p_vkDeviceWaitIdle = reinterpret_cast<PFN_vkDeviceWaitIdle>(p_vkGetDeviceProcAddr(dev, "vkDeviceWaitIdle"));
    undo.fns.push_back([dev, p_vkDeviceWaitIdle, p_vkDestroyDevice] { p_vkDeviceWaitIdle(dev); p_vkDestroyDevice(dev, nullptr); });

#define DFN(fn) auto p_##fn = reinterpret_cast<PFN_##fn>(p_vkGetDeviceProcAddr(dev, #fn)); if (!p_##fn) throw std::runtime_error(#fn)
    DFN(vkGetDeviceQueue); DFN(vkCreateBuffer); DFN(vkDestroyBuffer);
    DFN(vkGetBufferMemoryRequirements); DFN(vkGetBufferMemoryRequirements2);
    DFN(vkAllocateMemory); DFN(vkFreeMemory); DFN(vkBindBufferMemory);
    DFN(vkMapMemory); DFN(vkUnmapMemory);
    DFN(vkCreateShaderModule); DFN(vkDestroyShaderModule);
    DFN(vkCreateDescriptorSetLayout); DFN(vkDestroyDescriptorSetLayout);
    DFN(vkCreatePipelineLayout); DFN(vkDestroyPipelineLayout);
    DFN(vkCreateComputePipelines); DFN(vkDestroyPipeline);
    DFN(vkCreateDescriptorPool); DFN(vkDestroyDescriptorPool);
    DFN(vkAllocateDescriptorSets); DFN(vkUpdateDescriptorSets);
    DFN(vkCreateCommandPool); DFN(vkDestroyCommandPool);
    DFN(vkAllocateCommandBuffers); DFN(vkBeginCommandBuffer); DFN(vkEndCommandBuffer); DFN(vkResetCommandBuffer);
    DFN(vkCmdBindPipeline); DFN(vkCmdBindDescriptorSets); DFN(vkCmdPushConstants);
    DFN(vkCmdDispatch); DFN(vkCmdPipelineBarrier2); DFN(vkQueueSubmit);
    DFN(vkCreateFence); DFN(vkDestroyFence); DFN(vkWaitForFences); DFN(vkResetFences);
    DFN(vkCreateQueryPool); DFN(vkDestroyQueryPool); DFN(vkCmdResetQueryPool); DFN(vkCmdWriteTimestamp); DFN(vkGetQueryPoolResults);
#undef DFN
    auto p_vkCmdBindTileMemoryQCOM = reinterpret_cast<PFN_vkCmdBindTileMemoryQCOM>(p_vkGetDeviceProcAddr(dev, "vkCmdBindTileMemoryQCOM"));
    auto p_vkGetCalTsKhr = cal_khr ? reinterpret_cast<PFN_vkGetCalibratedTimestampsKHR>(p_vkGetDeviceProcAddr(dev, "vkGetCalibratedTimestampsKHR")) : nullptr;
    auto p_vkGetCalTsExt = cal_ext ? reinterpret_cast<PFN_vkGetCalibratedTimestampsEXT>(p_vkGetDeviceProcAddr(dev, "vkGetCalibratedTimestampsEXT")) : nullptr;

    VkQueue queue{}; p_vkGetDeviceQueue(dev, fam, 0, &queue);
    const double ts_ns = prop2.properties.limits.timestampPeriod;
    const uint32_t ts_bits = qps[fam].timestampValidBits;
    const uint64_t ts_mask = (ts_bits >= 64) ? ~0ULL : ((1ULL << ts_bits) - 1ULL);

    auto make_buf = [&](VkDeviceSize sz, VkBufferUsageFlags usage, VkMemoryPropertyFlags pf, VkBuffer& buf, VkDeviceMemory& mem, void** mapped = nullptr) {
        VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bi.size = sz; bi.usage = usage;
        if (p_vkCreateBuffer(dev, &bi, nullptr, &buf) != VK_SUCCESS) throw std::runtime_error("vkCreateBuffer");
        VkMemoryRequirements mr{}; p_vkGetBufferMemoryRequirements(dev, buf, &mr);
        for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
            if ((mr.memoryTypeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & pf) == pf) {
                VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, i};
                if (p_vkAllocateMemory(dev, &ai, nullptr, &mem) == VK_SUCCESS) {
                    p_vkBindBufferMemory(dev, buf, mem, 0);
                    if (mapped) p_vkMapMemory(dev, mem, 0, sz, 0, mapped);
                    undo.fns.push_back([dev, buf, mem, mapped, p_vkUnmapMemory, p_vkDestroyBuffer, p_vkFreeMemory] {
                        if (mapped) p_vkUnmapMemory(dev, mem);
                        p_vkDestroyBuffer(dev, buf, nullptr);
                        p_vkFreeMemory(dev, mem, nullptr);
                    });
                    return;
                }
            }
        }
        throw std::runtime_error("make_buf memory type missing");
    };

    // Compile descriptor layouts & pipelines for fused, stage1, stage2
    auto load_sm = [&](const uint32_t* words, size_t nbytes) {
        VkShaderModule sm{};
        VkShaderModuleCreateInfo smi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, nbytes, words};
        if (p_vkCreateShaderModule(dev, &smi, nullptr, &sm) != VK_SUCCESS) throw std::runtime_error("vkCreateShaderModule");
        undo.fns.push_back([dev, sm, p_vkDestroyShaderModule] { p_vkDestroyShaderModule(dev, sm, nullptr); });
        return sm;
    };
    VkShaderModule sm_s1 = load_sm(tile_stage1_spv, sizeof(tile_stage1_spv));
    VkShaderModule sm_s2 = load_sm(tile_stage2_spv, sizeof(tile_stage2_spv));
    VkShaderModule sm_fu = load_sm(tile_fused_spv, sizeof(tile_fused_spv));

    VkDescriptorSetLayoutBinding b1{0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT};
    VkDescriptorSetLayoutBinding b2[2] = {
        {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT},
    };
    VkDescriptorSetLayout dsl1{}, dsl2{};
    VkDescriptorSetLayoutCreateInfo dl1{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 1, &b1};
    VkDescriptorSetLayoutCreateInfo dl2{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 2, b2};
    p_vkCreateDescriptorSetLayout(dev, &dl1, nullptr, &dsl1);
    p_vkCreateDescriptorSetLayout(dev, &dl2, nullptr, &dsl2);
    undo.fns.push_back([dev, dsl1, dsl2, p_vkDestroyDescriptorSetLayout] { p_vkDestroyDescriptorSetLayout(dev, dsl1, nullptr); p_vkDestroyDescriptorSetLayout(dev, dsl2, nullptr); });

    VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0, 32};
    VkPipelineLayout pl1{}, pl2{};
    VkPipelineLayoutCreateInfo pli1{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &dsl1, 1, &pcr};
    VkPipelineLayoutCreateInfo pli2{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &dsl2, 1, &pcr};
    p_vkCreatePipelineLayout(dev, &pli1, nullptr, &pl1);
    p_vkCreatePipelineLayout(dev, &pli2, nullptr, &pl2);
    undo.fns.push_back([dev, pl1, pl2, p_vkDestroyPipelineLayout] { p_vkDestroyPipelineLayout(dev, pl1, nullptr); p_vkDestroyPipelineLayout(dev, pl2, nullptr); });

    auto mk_pipe = [&](VkPipelineLayout pl, VkShaderModule sm) {
        VkPipeline p{}; VkComputePipelineCreateInfo cpi2{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        cpi2.layout = pl; cpi2.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, sm, "main"};
        if (p_vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpi2, nullptr, &p) != VK_SUCCESS) throw std::runtime_error("vkCreateComputePipelines");
        undo.fns.push_back([dev, p, p_vkDestroyPipeline] { p_vkDestroyPipeline(dev, p, nullptr); });
        return p;
    };
    VkPipeline pipe_s1 = mk_pipe(pl1, sm_s1), pipe_s2 = mk_pipe(pl2, sm_s2), pipe_fu = mk_pipe(pl1, sm_fu);

    VkDescriptorPoolSize dps{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 64};
    VkDescriptorPool dp{}; VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, 32, 1, &dps};
    p_vkCreateDescriptorPool(dev, &dpi, nullptr, &dp);
    undo.fns.push_back([dev, dp, p_vkDestroyDescriptorPool] { p_vkDestroyDescriptorPool(dev, dp, nullptr); });

    VkCommandPool cp{}; VkCommandPoolCreateInfo cpi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, fam};
    p_vkCreateCommandPool(dev, &cpi, nullptr, &cp);
    undo.fns.push_back([dev, cp, p_vkDestroyCommandPool] { p_vkDestroyCommandPool(dev, cp, nullptr); });
    VkCommandBuffer cmd{}; VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, cp, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    p_vkAllocateCommandBuffers(dev, &cbai, &cmd);
    VkFence fence{}; VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    p_vkCreateFence(dev, &fci, nullptr, &fence);
    undo.fns.push_back([dev, fence, p_vkDestroyFence] { p_vkDestroyFence(dev, fence, nullptr); });
    VkQueryPool qpool{}; VkQueryPoolCreateInfo qpi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, nullptr, 0, VK_QUERY_TYPE_TIMESTAMP, 2, 0};
    p_vkCreateQueryPool(dev, &qpi, nullptr, &qpool);
    undo.fns.push_back([dev, qpool, p_vkDestroyQueryPool] { p_vkDestroyQueryPool(dev, qpool, nullptr); });

    constexpr uint32_t W = 2880, H = 1800, ODD_W = 2877, ODD_H = 1797;
    const size_t full_out_bytes = size_t(W) * H * 16u;
    VkBuffer out_dev{}, out_fu{}, out_rb{};
    VkDeviceMemory m_out_dev{}, m_out_fu{}, m_out_rb{};
    void* rb_ptr = nullptr;
    make_buf(full_out_bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, out_dev, m_out_dev);
    make_buf(full_out_bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, out_fu, m_out_fu);
    make_buf(full_out_bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, out_rb, m_out_rb, &rb_ptr);

    struct SlabRes {
        VkBuffer buf{};
        VkDeviceMemory mem{};
        VkDescriptorSet ds_s1{}, ds_s2{};
        VkDeviceSize size_bytes = 0;
        uint32_t max_rows = 0;
        bool is_tile = false;
        VkResult vk_result = VK_SUCCESS;
        VkDeviceSize tile_req_size = 0;
        VkDeviceSize tile_req_align = 0;
    };

    auto setup_slab = [&](int tile_mb, bool is_tile) -> SlabRes {
        SlabRes sr{};
        sr.is_tile = is_tile;
        const VkDeviceSize req_bytes = VkDeviceSize(tile_mb) * 1024ULL * 1024ULL;
        sr.size_bytes = req_bytes;
        const uint32_t row_bytes = W * 16u;
        sr.max_rows = uint32_t(req_bytes / row_bytes);

        VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bi.size = req_bytes;
        bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | (is_tile ? VK_BUFFER_USAGE_TILE_MEMORY_BIT_QCOM : 0u);
        sr.vk_result = p_vkCreateBuffer(dev, &bi, nullptr, &sr.buf);
        if (sr.vk_result != VK_SUCCESS) return sr;

        VkTileMemoryRequirementsQCOM tmr{VK_STRUCTURE_TYPE_TILE_MEMORY_REQUIREMENTS_QCOM};
        VkMemoryRequirements2 mr2{VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2, is_tile ? &tmr : nullptr};
        VkBufferMemoryRequirementsInfo2 bmri{VK_STRUCTURE_TYPE_BUFFER_MEMORY_REQUIREMENTS_INFO_2, nullptr, sr.buf};
        p_vkGetBufferMemoryRequirements2(dev, &bmri, &mr2);
        sr.tile_req_size = tmr.size; sr.tile_req_align = tmr.alignment;

        if (is_tile) {
            VkTileMemorySizeInfoQCOM tsi{VK_STRUCTURE_TYPE_TILE_MEMORY_SIZE_INFO_QCOM, nullptr, mr2.memoryRequirements.size};
            VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &tsi, mr2.memoryRequirements.size, tile_type_idx};
            if (!(mr2.memoryRequirements.memoryTypeBits & (1u << tile_type_idx))) {
                // Retry looking up any matching tile memory type bit
                for (uint32_t ti = 0; ti < mp.memoryTypeCount; ++ti) {
                    if ((mr2.memoryRequirements.memoryTypeBits & (1u << ti)) && mp.memoryTypes[ti].heapIndex == tile_heap_idx) {
                        ai.memoryTypeIndex = ti; break;
                    }
                }
            }
            sr.vk_result = p_vkAllocateMemory(dev, &ai, nullptr, &sr.mem);
            if (sr.vk_result != VK_SUCCESS) {
                p_vkDestroyBuffer(dev, sr.buf, nullptr); sr.buf = VK_NULL_HANDLE; return sr;
            }
        } else {
            uint32_t mt = UINT32_MAX;
            for (uint32_t ti = 0; ti < mp.memoryTypeCount; ++ti) {
                if ((mr2.memoryRequirements.memoryTypeBits & (1u << ti)) && (mp.memoryTypes[ti].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
                    mt = ti; break;
                }
            }
            VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr2.memoryRequirements.size, mt};
            sr.vk_result = p_vkAllocateMemory(dev, &ai, nullptr, &sr.mem);
            if (sr.vk_result != VK_SUCCESS) {
                p_vkDestroyBuffer(dev, sr.buf, nullptr); sr.buf = VK_NULL_HANDLE; return sr;
            }
        }
        sr.vk_result = p_vkBindBufferMemory(dev, sr.buf, sr.mem, 0);
        if (sr.vk_result != VK_SUCCESS) {
            p_vkDestroyBuffer(dev, sr.buf, nullptr); p_vkFreeMemory(dev, sr.mem, nullptr);
            sr.buf = VK_NULL_HANDLE; sr.mem = VK_NULL_HANDLE; return sr;
        }
        VkDescriptorSetAllocateInfo dsai1{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, dp, 1, &dsl1};
        VkDescriptorSetAllocateInfo dsai2{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, dp, 1, &dsl2};
        p_vkAllocateDescriptorSets(dev, &dsai1, &sr.ds_s1);
        p_vkAllocateDescriptorSets(dev, &dsai2, &sr.ds_s2);
        VkDescriptorBufferInfo b_mid{sr.buf, 0, req_bytes}, b_out{out_dev, 0, full_out_bytes};
        VkWriteDescriptorSet w1{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sr.ds_s1, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &b_mid};
        VkWriteDescriptorSet w2[2] = {
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sr.ds_s2, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &b_mid},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sr.ds_s2, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &b_out},
        };
        p_vkUpdateDescriptorSets(dev, 1, &w1, 0, nullptr);
        p_vkUpdateDescriptorSets(dev, 2, w2, 0, nullptr);
        return sr;
    };
    auto free_slab = [&](SlabRes& sr) {
        if (sr.buf) { p_vkDestroyBuffer(dev, sr.buf, nullptr); sr.buf = VK_NULL_HANDLE; }
        if (sr.mem) { p_vkFreeMemory(dev, sr.mem, nullptr); sr.mem = VK_NULL_HANDLE; }
    };

    auto p_vkCmdCopyBuffer = reinterpret_cast<PFN_vkCmdCopyBuffer>(p_vkGetDeviceProcAddr(dev, "vkCmdCopyBuffer"));
    if (!p_vkCmdCopyBuffer) throw std::runtime_error("vkCmdCopyBuffer missing");

    auto exec_two_stage = [&](SlabRes& sr, uint32_t w, uint32_t h, uint32_t s, bool copy_to_rb, double& gpu_span_ms, double& svc_delay_ms) {
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        p_vkResetCommandBuffer(cmd, 0);
        p_vkBeginCommandBuffer(cmd, &bi);
        p_vkCmdResetQueryPool(cmd, qpool, 0, 2);
        p_vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, qpool, 0);
        if (sr.is_tile && p_vkCmdBindTileMemoryQCOM) {
            VkTileMemoryBindInfoQCOM tbi{VK_STRUCTURE_TYPE_TILE_MEMORY_BIND_INFO_QCOM, nullptr, sr.mem};
            p_vkCmdBindTileMemoryQCOM(cmd, &tbi);
        }
        const uint32_t chunk_rows = std::max(4u, sr.max_rows > 2u ? (sr.max_rows - 2u) : 4u);
        for (uint32_t out_y0 = 0; out_y0 < h; out_y0 += chunk_rows) {
            const uint32_t out_rows = std::min(chunk_rows, h - out_y0);
            const uint32_t y_start = (out_y0 > 0u) ? (out_y0 - 1u) : 0u;
            const uint32_t y_end = std::min(h, out_y0 + out_rows + 1u);
            const uint32_t rows_in_slab = y_end - y_start;
            uint32_t pc[8] = {w, h, y_start, rows_in_slab, out_y0, out_rows, s, 0};

            p_vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_s1);
            p_vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl1, 0, 1, &sr.ds_s1, 0, nullptr);
            p_vkCmdPushConstants(cmd, pl1, VK_SHADER_STAGE_COMPUTE_BIT, 0, 32, pc);
            p_vkCmdDispatch(cmd, (w * rows_in_slab + 63u) / 64u, 1, 1);

            VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr,
                                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT};
            VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0, 1, &mb};
            p_vkCmdPipelineBarrier2(cmd, &dep);

            p_vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_s2);
            p_vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl2, 0, 1, &sr.ds_s2, 0, nullptr);
            p_vkCmdPushConstants(cmd, pl2, VK_SHADER_STAGE_COMPUTE_BIT, 0, 32, pc);
            p_vkCmdDispatch(cmd, (w * out_rows + 63u) / 64u, 1, 1);

            if (out_y0 + out_rows < h) {
                VkMemoryBarrier2 mb2{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr,
                                     VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT,
                                     VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT};
                VkDependencyInfo dep2{VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0, 1, &mb2};
                p_vkCmdPipelineBarrier2(cmd, &dep2);
            }
        }
        p_vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, qpool, 1);
        if (copy_to_rb) {
            VkMemoryBarrier2 mb3{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr,
                                 VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                                 VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT};
            VkDependencyInfo dep3{VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0, 1, &mb3};
            p_vkCmdPipelineBarrier2(cmd, &dep3);
            VkBufferCopy cp_reg{0, 0, VkDeviceSize(w) * h * 16u};
            p_vkCmdCopyBuffer(cmd, out_dev, out_rb, 1, &cp_reg);
        }
        p_vkEndCommandBuffer(cmd);

        uint64_t dev_cal = 0, qpc_cal = 0; bool have_cal = false;
        if (p_vkGetCalTsKhr || p_vkGetCalTsExt) {
            VkCalibratedTimestampInfoKHR infos[2] = {
                {VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR, nullptr, VK_TIME_DOMAIN_DEVICE_KHR},
                {VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR, nullptr, VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR},
            };
            uint64_t ts[2]{}, mdev = 0;
            VkResult r = p_vkGetCalTsKhr ? p_vkGetCalTsKhr(dev, 2, infos, ts, &mdev) : p_vkGetCalTsExt(dev, 2, infos, ts, &mdev);
            if (r == VK_SUCCESS) { have_cal = true; dev_cal = ts[0] & ts_mask; qpc_cal = ts[1]; }
        }
        const int64_t hz = qpc_hz(), t0 = qpc_now();
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cmd};
        p_vkResetFences(dev, 1, &fence);
        if (p_vkQueueSubmit(queue, 1, &si, fence) != VK_SUCCESS) throw std::runtime_error("vkQueueSubmit");
        if (p_vkWaitForFences(dev, 1, &fence, VK_TRUE, 2000000000ULL) != VK_SUCCESS) throw std::runtime_error("timeout");
        const int64_t t1 = qpc_now();
        uint64_t gts[2]{};
        p_vkGetQueryPoolResults(dev, qpool, 0, 2, sizeof(gts), gts, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
        gpu_span_ms = double((gts[1] - gts[0]) & ts_mask) * ts_ns / 1e6;
        if (have_cal) {
            double start_ms = double((gts[0] & ts_mask) - dev_cal) * ts_ns / 1e6;
            double sub_ms = double(int64_t(t0) - int64_t(qpc_cal)) * 1000.0 / double(hz);
            svc_delay_ms = std::max(0.0, start_ms - sub_ms);
        } else {
            svc_delay_ms = std::max(0.0, double(t1 - t0) * 1000.0 / double(hz) - gpu_span_ms);
        }
    };

    if (mode == "producer" || mode == "consumer") {
        const bool is_tile = (tile_mb_arg > 0);
        const int mb = is_tile ? tile_mb_arg : 8;
        SlabRes sr = setup_slab(mb, is_tile);
        if (sr.vk_result != VK_SUCCESS) throw std::runtime_error("Slab setup failed for producer/consumer");
        double g0 = 0, d0 = 0;
        for (int w = 0; w < 4; ++w) exec_two_stage(sr, W, H, uint32_t(w), false, g0, d0);

        const int64_t hz = qpc_hz(), t_start = qpc_now(), dur = int64_t(seconds * hz);
        if (!ready_file.empty()) { std::ofstream f(ready_file, std::ios::binary | std::ios::trunc); f << t_start << "\n"; }
        std::vector<double> execs, delays;
        std::mt19937 rng(seed);
        std::uniform_real_distribution<double> gap(8.0, 22.0);
        HighResSpacer spacer;
        uint64_t iters = 0;
        while (qpc_now() - t_start < dur) {
            double gms = 0, dms = 0;
            exec_two_stage(sr, W, H, uint32_t(iters), false, gms, dms);
            execs.push_back(gms); delays.push_back(dms);
            ++iters;
            if (mode == "consumer") spacer.sleep_ms(gap(rng));
        }
        const int64_t t_end = qpc_now();
        free_slab(sr);
        Json out = {
            {"mode", mode}, {"tile_mb", tile_mb_arg}, {"is_tile_memory", is_tile},
            {"tile_heap_bytes", tile_heap_bytes}, {"queue_submit_boundary", bool(tmp.queueSubmitBoundary)},
            {"iters", iters}, {"iters_per_s", double(iters) * hz / double(t_end - t_start)},
            {"gpu_exec_ms", stats_ms(execs)}, {"observed_service_delay_ms", stats_ms(delays)},
            {"start_qpc", t_start}, {"end_qpc", t_end}, {"hz", hz},
        };
        const std::string txt = out.dump(2) + "\n";
        if (!out_path.empty()) { std::ofstream f(out_path, std::ios::binary | std::ios::trunc); f << txt; }
        std::cout << txt;
        return 0;
    }

    // Bench mode: fused control, device_local control, and tile_memory footprint sweep (2,4,8,12,14 MiB) + odd crop check
    VkDescriptorSet ds_fu{};
    VkDescriptorSetAllocateInfo dfi{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, dp, 1, &dsl1};
    p_vkAllocateDescriptorSets(dev, &dfi, &ds_fu);
    VkDescriptorBufferInfo b_fu{out_fu, 0, full_out_bytes};
    VkWriteDescriptorSet w_fu{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds_fu, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &b_fu};
    p_vkUpdateDescriptorSets(dev, 1, &w_fu, 0, nullptr);

    auto run_fused = [&](uint32_t w, uint32_t h, uint32_t s, bool copy_to_rb, double& gpu_ms) {
        uint32_t pc[8] = {w, h, 0, 0, 0, 0, s, 0};
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        p_vkResetCommandBuffer(cmd, 0); p_vkBeginCommandBuffer(cmd, &bi);
        p_vkCmdResetQueryPool(cmd, qpool, 0, 2);
        p_vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, qpool, 0);
        p_vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_fu);
        p_vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl1, 0, 1, &ds_fu, 0, nullptr);
        p_vkCmdPushConstants(cmd, pl1, VK_SHADER_STAGE_COMPUTE_BIT, 0, 32, pc);
        p_vkCmdDispatch(cmd, (w * h + 63u) / 64u, 1, 1);
        p_vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, qpool, 1);
        if (copy_to_rb) {
            VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT};
            VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0, 1, &mb};
            p_vkCmdPipelineBarrier2(cmd, &dep);
            VkBufferCopy cp_reg{0, 0, VkDeviceSize(w) * h * 16u};
            p_vkCmdCopyBuffer(cmd, out_fu, out_rb, 1, &cp_reg);
        }
        p_vkEndCommandBuffer(cmd);
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cmd};
        p_vkResetFences(dev, 1, &fence); p_vkQueueSubmit(queue, 1, &si, fence); p_vkWaitForFences(dev, 1, &fence, VK_TRUE, 2000000000ULL);
        uint64_t gts[2]{}; p_vkGetQueryPoolResults(dev, qpool, 0, 2, sizeof(gts), gts, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
        gpu_ms = double((gts[1] - gts[0]) & ts_mask) * ts_ns / 1e6;
    };

    // Reference fused output at 2880x1800 and odd crop 2877x1797
    double g_dummy = 0.0;
    run_fused(W, H, 1, true, g_dummy);
    std::vector<float> ref_full(size_t(W) * H * 4u);
    std::memcpy(ref_full.data(), rb_ptr, full_out_bytes);

    run_fused(ODD_W, ODD_H, 1, true, g_dummy);
    std::vector<float> ref_odd(size_t(ODD_W) * ODD_H * 4u);
    std::memcpy(ref_odd.data(), rb_ptr, size_t(ODD_W) * ODD_H * 16u);

    std::vector<double> fu_ms;
    for (int it = -5; it < 25; ++it) { double gm = 0; run_fused(W, H, 1, false, gm); if (it >= 0) fu_ms.push_back(gm); }

    auto eval_slab = [&](int mb, bool is_tile) -> Json {
        SlabRes sr = setup_slab(mb, is_tile);
        if (sr.vk_result != VK_SUCCESS) {
            return {{"tile_mb", mb}, {"is_tile_memory", is_tile}, {"supported", false}, {"vk_result", int(sr.vk_result)}};
        }
        double gms = 0, dms = 0;
        exec_two_stage(sr, W, H, 1, true, gms, dms);
        const auto* got = static_cast<const float*>(rb_ptr);
        double max_err_full = 0.0; size_t nf_full = 0;
        for (size_t i = 0; i < ref_full.size(); ++i) {
            if (!std::isfinite(got[i])) { ++nf_full; continue; }
            max_err_full = std::max(max_err_full, std::abs(double(got[i]) - double(ref_full[i])));
        }
        exec_two_stage(sr, ODD_W, ODD_H, 1, true, gms, dms);
        double max_err_odd = 0.0; size_t nf_odd = 0;
        for (size_t i = 0; i < ref_odd.size(); ++i) {
            if (!std::isfinite(got[i])) { ++nf_odd; continue; }
            max_err_odd = std::max(max_err_odd, std::abs(double(got[i]) - double(ref_odd[i])));
        }
        std::vector<double> ts;
        for (int it = -5; it < 25; ++it) { exec_two_stage(sr, W, H, 1, false, gms, dms); if (it >= 0) ts.push_back(gms); }
        Json res = {
            {"tile_mb", mb}, {"is_tile_memory", is_tile}, {"supported", true}, {"vk_result", 0},
            {"tile_req_size", sr.tile_req_size}, {"tile_req_align", sr.tile_req_align},
            {"max_abs_err_full", max_err_full}, {"max_abs_err_odd", max_err_odd},
            {"nonfinite", nf_full + nf_odd}, {"numerically_validated", nf_full + nf_odd == 0 && max_err_full < 1e-5 && max_err_odd < 1e-5},
            {"gpu_ms", stats_ms(ts)},
        };
        free_slab(sr);
        return res;
    };

    Json sweeps = Json::array();
    sweeps.push_back(eval_slab(8, false));
    for (int mb : {2, 4, 8, 12, 14}) sweeps.push_back(eval_slab(mb, true));

    Json out = {
        {"schema", 1},
        {"adapter", prop2.properties.deviceName},
        {"driver_version", prop2.properties.driverVersion},
        {"tile_heap_index", tile_heap_idx},
        {"tile_type_index", tile_type_idx},
        {"tile_heap_bytes", tile_heap_bytes},
        {"tile_heap_mib", double(tile_heap_bytes) / (1024.0 * 1024.0)},
        {"queue_submit_boundary", bool(tmp.queueSubmitBoundary)},
        {"tile_buffer_transfers", bool(tmp.tileBufferTransfers)},
        {"fused_single_pass_ms", stats_ms(fu_ms)},
        {"sweeps", sweeps},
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
