// Native Qualcomm Vulkan 2880x1800 RGBA16F Hybrid Proxy + scRGB Reconstruct Replay.
// Strictly selects native Qualcomm ICD (rejects Dozen), verifies scRGB negatives & >1.0 values,
// zero-edit identity, odd-crop parity vs CPU oracle, and compares global priority MEDIUM vs HIGH
// with calibrated DEVICE+QPC timestamps (NEVER REALTIME).
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define VK_NO_PROTOTYPES
#define VK_USE_PLATFORM_WIN32_KHR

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
#include "vulkan_trial_work.hpp"
#include <iostream>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

#include "json.hpp"
#include "vk_priority_audit.hpp"
#include "vk_hybrid_proxy_spv.hpp"
#include "vk_hybrid_reconstruct_spv.hpp"
#ifdef HEXEN_VULKAN_LIVE
#include "vulkan_live_input.hpp"
#include "sync_hdr_check.hpp"
#include "vk_live_reconstruct_spv.hpp"
#include "vk_live_buffer_spv.hpp"
#endif

using Json = nlohmann::json;
using Microsoft::WRL::ComPtr;

namespace {

int64_t qpc_now() { LARGE_INTEGER t{}; QueryPerformanceCounter(&t); return t.QuadPart; }
int64_t qpc_hz() { LARGE_INTEGER f{}; QueryPerformanceFrequency(&f); return f.QuadPart; }

double signed_ts_delta(uint64_t a, uint64_t b, uint32_t valid_bits) {
    if (valid_bits == 0) return double(a) - double(b);
    const uint64_t mask = (valid_bits >= 64) ? ~0ULL : ((1ULL << valid_bits) - 1ULL);
    const uint64_t half = (valid_bits >= 64) ? (1ULL << 63) : (1ULL << (valid_bits - 1));
    const uint64_t diff = (a - b) & mask;
    if (diff >= half) return -double(((~diff) + 1ULL) & mask);
    return double(diff);
}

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

#include "vulkan_present_trial.hpp"
} // namespace

int main(int argc, char** argv) try {
    std::string priority = "medium"; // default | low | medium | high (NEVER REALTIME)
    std::string queue_mode = "gfx";  // gfx | async
    std::string stage = "both";      // proxy | reconstruct | both
    double seconds = 2.5;
    int depth=0;
    bool overlap=false;
#ifdef HEXEN_VULKAN_LIVE
    uintptr_t target=0;
    uint32_t pid=0;
    bool share=false,noPoll=false;
    bool paired=false,parallel=false,concurrent=false,buffer=false;
#endif
    bool direct=false;
    uint32_t seed = 42;
    std::string out_path;
    std::string csv_path;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--priority" && i + 1 < argc) priority = argv[++i];
        else if (a == "--queue" && i + 1 < argc) queue_mode = argv[++i];
        else if (a == "--stage" && i + 1 < argc) stage = argv[++i];
        else if (a == "--seconds" && i + 1 < argc) seconds = std::clamp(std::atof(argv[++i]), 0.5, 30.0);
        else if (a == "--seed" && i + 1 < argc) seed = uint32_t(std::strtoul(argv[++i], nullptr, 10));
        else if (a == "--wsi" && i+1<argc) {
            depth=std::atoi(argv[++i]);
            if (depth!=1 && depth!=2) throw std::runtime_error("Expected presentation depth 1 or 2");
        }
        else if (a=="--direct") direct=true;
#ifdef HEXEN_VULKAN_LIVE
        else if (a=="--wgc" && i+2<argc) {
            target=std::stoull(argv[++i]);
            pid=std::stoul(argv[++i]);
        }
        else if (a=="--share-cpu") share=true;
        else if (a=="--no-poll") noPoll=true;
        else if (a=="--paired") paired=true;
        else if (a=="--parallel") parallel=true;
        else if (a=="--concurrent") concurrent=true;
        else if (a=="--buffer") buffer=true;
        else if (a=="--overlap") overlap=true;
#endif
        else if (a == "--out" && i + 1 < argc) out_path = argv[++i];
        else if (a == "--csv" && i + 1 < argc) csv_path = argv[++i];
        else throw std::runtime_error("Unknown arg: " + a);
    }
    if (queue_mode != "gfx" && queue_mode != "async")
        throw std::runtime_error("Invalid --queue (allowed: gfx, async)");
    if (stage != "proxy" && stage != "reconstruct" && stage != "both")
        throw std::runtime_error("Invalid --stage (allowed: proxy, reconstruct, both)");
    const hexen::vk_audit::PriorityRequest preq = hexen::vk_audit::parse_global_priority(priority);

#ifdef HEXEN_VULKAN_LIVE
    if (parallel && concurrent) throw std::runtime_error("Choose one source copy policy");
    if (overlap && depth!=1) throw std::runtime_error("Overlapped ID retirement requires depth one");
    if (!target || !pid || !depth) throw std::runtime_error("Live replay requires a fixture HWND, PID and presentation depth");
#endif
    if (direct && !depth) throw std::runtime_error("--direct requires --wsi");
    if (depth && queue_mode != "gfx") throw std::runtime_error("WSI requires --queue gfx");
    if (depth && preq.label != "medium") throw std::runtime_error("WSI uses normal priority only");
    Undo undo;
    auto dll = LoadLibraryExW(L"vulkan-1.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!dll) throw std::runtime_error("vulkan-1.dll unavailable");
    auto get = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(dll, "vkGetInstanceProcAddr"));
    if (!get) throw std::runtime_error("Missing Vulkan instance loader");
    auto vkEnumVer = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(get(nullptr, "vkEnumerateInstanceVersion"));
    uint32_t loader = VK_API_VERSION_1_2; if (vkEnumVer) vkEnumVer(&loader);
    auto pCreateInst = reinterpret_cast<PFN_vkCreateInstance>(get(nullptr, "vkCreateInstance"));
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO}; app.apiVersion = std::min(loader, uint32_t(VK_API_VERSION_1_4));
    VkInstanceCreateInfo ic{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO}; ic.pApplicationInfo = &app;
    const char* wsi_extensions[]={"VK_KHR_surface","VK_KHR_win32_surface","VK_EXT_swapchain_colorspace"};
    if (depth) {
        SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        ic.enabledExtensionCount=3;
        ic.ppEnabledExtensionNames=wsi_extensions;
    }
    VkInstance inst{}; if (pCreateInst(&ic, nullptr, &inst) != VK_SUCCESS) throw std::runtime_error("vkCreateInstance");
    auto pDestroyInst = reinterpret_cast<PFN_vkDestroyInstance>(get(inst, "vkDestroyInstance"));
    undo.fns.push_back([inst, pDestroyInst, dll] { if (pDestroyInst) pDestroyInst(inst, nullptr); FreeLibrary(dll); });

#define IFN(n) auto p_##n = reinterpret_cast<PFN_##n>(get(inst, #n)); if (!p_##n) throw std::runtime_error(#n)
    IFN(vkEnumeratePhysicalDevices); IFN(vkGetPhysicalDeviceProperties2);
    IFN(vkGetPhysicalDeviceQueueFamilyProperties); IFN(vkGetPhysicalDeviceMemoryProperties);
    IFN(vkEnumerateDeviceExtensionProperties); IFN(vkCreateDevice); IFN(vkGetDeviceProcAddr);
#undef IFN

    ComPtr<IDXGIFactory1> fac; ComPtr<IDXGIAdapter1> ad; DXGI_ADAPTER_DESC1 dxd{};
    const uint8_t* dxd_luid = nullptr;
    CreateDXGIFactory1(IID_PPV_ARGS(&fac));
    if (fac && SUCCEEDED(fac->EnumAdapters1(0, &ad)) && SUCCEEDED(ad->GetDesc1(&dxd))) {
        dxd_luid = reinterpret_cast<const uint8_t*>(&dxd.AdapterLuid);
    }

    const bool async_q = (depth == 0 && queue_mode == "async");
    const hexen::vk_audit::SelectedDevice sel_dev = hexen::vk_audit::select_native_qualcomm_device(inst, get, dxd_luid);
    const VkPhysicalDevice pd = sel_dev.pd;
    const hexen::vk_audit::FamilySelection fam_sel = hexen::vk_audit::enumerate_and_select_family(
        inst, get, pd, sel_dev.api_version, async_q);
    const uint32_t fam = fam_sel.selected_family;

    uint32_t n = 0;
    p_vkEnumerateDeviceExtensionProperties(pd, nullptr, &n, nullptr);
    std::vector<VkExtensionProperties> exts(n); p_vkEnumerateDeviceExtensionProperties(pd, nullptr, &n, exts.data());
    auto has_ext = [&](const char* k) { return std::any_of(exts.begin(), exts.end(), [&](const auto& e) { return std::strcmp(e.extensionName, k) == 0; }); };
    std::vector<const char*> dexts;
    hexen::vk_audit::PriorityChainState pcs{preq};
    pcs.append_device_extensions(sel_dev.api_version, fam_sel, dexts);
    const bool cal_khr = has_ext("VK_KHR_calibrated_timestamps");
    const bool cal_ext = !cal_khr && has_ext("VK_EXT_calibrated_timestamps");
    if (cal_khr) dexts.push_back("VK_KHR_calibrated_timestamps"); else if (cal_ext) dexts.push_back("VK_EXT_calibrated_timestamps");
    pcs.prepare_queue(fam_sel, 1);

    if (depth) {
        for (auto e : {"VK_KHR_swapchain","VK_KHR_present_id","VK_KHR_present_wait"}) {
            if (!has_ext(e)) throw std::runtime_error(e);
            dexts.push_back(e);
        }
    }
    VkPhysicalDeviceSynchronization2Features sync2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES};
    sync2.synchronization2 = VK_TRUE;
    VkPhysicalDevicePresentIdFeaturesKHR ids{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR,nullptr,VK_TRUE};
    VkPhysicalDevicePresentWaitFeaturesKHR waits{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR,&ids,VK_TRUE};
    if (depth) {
        sync2.pNext=&waits;
        pcs.qci.pNext=nullptr;
    }
    if (!depth && preq.explicit_global && pcs.priority_route == "unavailable") {
        Json denied = {
            {"api", "vulkan"}, {"pid", static_cast<uint64_t>(GetCurrentProcessId())},
            {"queue", queue_mode}, {"stage", stage}, {"requested_priority", preq.label},
            {"priority_denied", true}, {"vk_result", int(VK_ERROR_EXTENSION_NOT_PRESENT)},
            {"vk_audit", pcs.build_audit_json(sel_dev, fam_sel, async_q, 0, VK_ERROR_EXTENSION_NOT_PRESENT)},
        };
        const std::string txt = denied.dump(2) + "\n";
        if (!out_path.empty()) { std::ofstream f(out_path, std::ios::binary | std::ios::trunc); f << txt; }
        std::cout << txt;
        return 0;
    }
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &sync2};
    dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &pcs.qci;
    dci.enabledExtensionCount = uint32_t(dexts.size()); dci.ppEnabledExtensionNames = dexts.data();

    VkDevice dev{};
    VkResult dev_res = p_vkCreateDevice(pd, &dci, nullptr, &dev);
    Json audit = pcs.build_audit_json(sel_dev, fam_sel, async_q, 0, dev_res);
    if (dev_res != VK_SUCCESS) {
        if (depth) throw std::runtime_error("WSI vkCreateDevice failed "+std::to_string(dev_res));
        Json denied = {
            {"api", "vulkan"}, {"pid", static_cast<uint64_t>(GetCurrentProcessId())},
            {"queue", queue_mode}, {"stage", stage}, {"requested_priority", preq.label},
            {"priority_denied", true}, {"vk_result", int(dev_res)}, {"vk_audit", audit},
        };
        const std::string txt = denied.dump(2) + "\n";
        if (!out_path.empty()) { std::ofstream f(out_path, std::ios::binary | std::ios::trunc); f << txt; }
        std::cout << txt;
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
    const double ts_ns = sel_dev.timestamp_period_ns;
    const uint32_t ts_bits = fam_sel.timestamp_valid_bits;
    const uint64_t ts_mask = (ts_bits >= 64) ? ~0ULL : ((1ULL << ts_bits) - 1ULL);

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
#ifdef HEXEN_VULKAN_LIVE
        bi.usage |= VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
#endif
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
    VkDescriptorSetLayoutBinding br[7] = {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT}, {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT}, {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT}, {3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT}};
    VkDescriptorSetLayout dsl_p{}, dsl_r{};
    VkDescriptorSetLayoutCreateInfo dp_i{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 2, bp};
    VkDescriptorSetLayoutCreateInfo dr_i{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 4, br};
#ifdef HEXEN_VULKAN_LIVE
    for (uint32_t j=4;j<7;j++) br[j]={j,VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,1,VK_SHADER_STAGE_COMPUTE_BIT};
    dr_i.bindingCount=7;
#endif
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

    VkDescriptorPoolSize dpsz[]={{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,16},{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,6}};
    VkDescriptorPool dpool{}; VkDescriptorPoolCreateInfo dpo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, 4, 2, dpsz};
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

    // Upload generated scRGB source and check the zero-edit path.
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
    if (p_vkResetFences(dev,1,&fence)!=VK_SUCCESS || p_vkQueueSubmit(queue,1,&si0,fence)!=VK_SUCCESS ||
        p_vkWaitForFences(dev,1,&fence,VK_TRUE,2000000000ULL)!=VK_SUCCESS) {
        p_vkDeviceWaitIdle(dev);
        throw std::runtime_error("Replay preflight failed");
    }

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

    // Check that the active odd-crop reconstruction stays finite (edit != guide).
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
    if (p_vkResetFences(dev,1,&fence)!=VK_SUCCESS || p_vkQueueSubmit(queue,1,&si0,fence)!=VK_SUCCESS ||
        p_vkWaitForFences(dev,1,&fence,VK_TRUE,2000000000ULL)!=VK_SUCCESS) {
        p_vkDeviceWaitIdle(dev);
        throw std::runtime_error("Replay preflight failed");
    }
    for (size_t i = 0; i < size_t(OW) * OH * 4u; ++i) if (!std::isfinite(f16_to_float(dp[i]))) ++nonfinite;

    auto copy_image=reinterpret_cast<PFN_vkCmdCopyImage>(p_vkGetDeviceProcAddr(dev,"vkCmdCopyImage"));
    if (depth && !direct && !copy_image) throw std::runtime_error("vkCmdCopyImage");
    auto proxy_pass = [&] {
        p_vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_px);
        p_vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl_p, 0, 1, &ds_p, 0, nullptr);
        p_vkCmdPushConstants(cmd, pl_p, VK_SHADER_STAGE_COMPUTE_BIT, 0, 16, pc_p);
        p_vkCmdDispatch(cmd, (GW + 7) / 8, (GH + 7) / 8, 1);
    };
    auto reconstruct_only = [&] {
        p_vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_rc_id);
        p_vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl_r, 0, 1, &ds_r_ed, 0, nullptr);
        p_vkCmdPushConstants(cmd, pl_r, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc_r), &pc_r);
        p_vkCmdDispatch(cmd, (W + 7) / 8, (H + 7) / 8, 1);
    };
    auto reconstruct = [&] {
        proxy_pass();
        im_bar(im_proxy, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
               VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
        reconstruct_only();
    };
    if (depth) {
        if (zero_edit_diffs || nonfinite || !scrgb_preserved)
            throw std::runtime_error("Failed scRGB replay");
#ifdef HEXEN_VULKAN_LIVE
        auto live=make_live_input(target,pid,paired,parallel,concurrent,share,noPoll);
        auto live_pipe=mk_p(pl_r,ld_sm(vk_live_reconstruct_spv,sizeof(vk_live_reconstruct_spv)));
        auto buffer_pipe=mk_p(pl_r,ld_sm(vk_live_buffer_spv,sizeof(vk_live_buffer_spv)));
        if (!live_pipe || !buffer_pipe) throw std::runtime_error("Cannot create scRGB pipeline");
        VkDescriptorBufferInfo buffers[]={{sb_src,0,full_bytes},{sb_dst,0,grid_bytes},{sb_edit,0,grid_bytes}};
        for (uint32_t j=0;j<3;j++) {
            VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,nullptr,ds_r_ed,4+j,0,1,
                                       VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,nullptr,&buffers[j]};
            p_vkUpdateDescriptorSets(dev,1,&write,0,nullptr);
        }
        auto live_draw=[&](bool linear) {
            constexpr auto shader=VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
            constexpr auto copy=VK_PIPELINE_STAGE_2_TRANSFER_BIT;
            // sb_dst held validation output. Its fence has retired and the
            // host now uses its first compact-sized region for the guide.
            auto upload=[&](VkBuffer buf,VkImage img,VkBufferImageCopy region) {
                im_bar(img,VK_IMAGE_LAYOUT_GENERAL,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,shader,
                       VK_ACCESS_2_SHADER_STORAGE_READ_BIT,copy,VK_ACCESS_2_TRANSFER_WRITE_BIT);
                p_vkCmdCopyBufferToImage(cmd,buf,img,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,1,&region);
                im_bar(img,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,VK_IMAGE_LAYOUT_GENERAL,copy,
                       VK_ACCESS_2_TRANSFER_WRITE_BIT,shader,VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
            };
            if (!linear) {
                upload(sb_src,im_src,cpsrc);
                upload(sb_dst,im_proxy,cped);
                upload(sb_edit,im_edit,cped);
            }
            pc_r.strength=live->white();
            p_vkCmdBindPipeline(cmd,VK_PIPELINE_BIND_POINT_COMPUTE,linear?buffer_pipe:live_pipe);
            p_vkCmdBindDescriptorSets(cmd,VK_PIPELINE_BIND_POINT_COMPUTE,pl_r,0,1,&ds_r_ed,0,nullptr);
            p_vkCmdPushConstants(cmd,pl_r,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(pc_r),&pc_r);
            p_vkCmdDispatch(cmd,(W+7)/8,(H+7)/8,1);
        };
        // Exercise the actual decoded correction offscreen before timing. Reuse
        // the guide buffer for readback only after the transfer and draw finish.
        live->next(p_src,p_dst,p_edit);
        const auto warmup=live->calls();
        auto preflight=[&](bool linear) {
            if (p_vkResetCommandBuffer(cmd,0)!=VK_SUCCESS || p_vkBeginCommandBuffer(cmd,&bi)!=VK_SUCCESS)
                throw std::runtime_error("Live preflight begin");
            live_draw(linear);
            im_bar(im_dst,VK_IMAGE_LAYOUT_GENERAL,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                   VK_PIPELINE_STAGE_2_TRANSFER_BIT,VK_ACCESS_2_TRANSFER_READ_BIT);
            p_vkCmdCopyImageToBuffer(cmd,im_dst,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,sb_dst,1,&cpsrc);
            im_bar(im_dst,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,VK_IMAGE_LAYOUT_GENERAL,
                   VK_PIPELINE_STAGE_2_TRANSFER_BIT,VK_ACCESS_2_TRANSFER_READ_BIT,
                   VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
            if (p_vkEndCommandBuffer(cmd)!=VK_SUCCESS || p_vkResetFences(dev,1,&fence)!=VK_SUCCESS ||
                p_vkQueueSubmit(queue,1,&si0,fence)!=VK_SUCCESS ||
                p_vkWaitForFences(dev,1,&fence,VK_TRUE,2000000000ULL)!=VK_SUCCESS) {
                p_vkDeviceWaitIdle(dev);
                throw std::runtime_error("Live preflight submission");
            }
        };
        uint64_t diffs=0;
        float oracle_error=0;
        {
            std::vector<uint16_t> guide(dp,dp+grid_bytes/2);
            preflight(false);
            std::vector<uint16_t> reference(dp,dp+full_bytes/2);
            memcpy(p_dst,guide.data(),grid_bytes);
            preflight(true);
            oracle_error=check_sync_hdr(p_src,guide.data(),p_edit,dp,live->white());
            for(size_t i=0;i<reference.size();++i) diffs+=reference[i]!=dp[i];
            if (diffs) throw std::runtime_error("FP16 buffer mismatches: "+std::to_string(diffs));
        }
        uint64_t changed=0;
        for (size_t i=0;i<size_t(W)*H*4;i+=4) {
            if (dp[i+3]!=0x3c00) throw std::runtime_error("Expected opaque output");
            changed+=memcmp(dp+i,sp+i,6)!=0;
            for(int c=0;c<3;++c) nonfinite+=(dp[i+c]&0x7c00)==0x7c00;
        }
        if (nonfinite || !changed) throw std::runtime_error("Invalid neural preflight");
        std::vector<uint32_t> ids;
        std::vector<double> grabs,packs,inferences,decodes,uploads,copies,maps,offsets;
        auto prepare=[&] {
            auto t=live->next(p_src,p_dst,p_edit);
            ids.push_back(t.id);
            grabs.push_back(t.capture); packs.push_back(t.pack); inferences.push_back(t.inference);
            decodes.push_back(t.decode); uploads.push_back(t.upload);
            copies.push_back(t.copy); maps.push_back(t.map); offsets.push_back(t.arrival-t.source);
            return t.arrival;
        };
#else
        auto prepare=[] {return 0.;};
#endif
        auto record = [&](VkImage image,VkImageView view,float strength) {
            constexpr auto shader=VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
            constexpr auto copy=VK_PIPELINE_STAGE_2_TRANSFER_BIT;
            if (direct) {
                i_dst.imageView=view;
                p_vkUpdateDescriptorSets(dev,1,&uw[9],0,nullptr);
            }
            im_bar(image,VK_IMAGE_LAYOUT_UNDEFINED,direct?VK_IMAGE_LAYOUT_GENERAL:VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   0,0,direct?shader:copy,direct?VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT:VK_ACCESS_2_TRANSFER_WRITE_BIT);
#ifdef HEXEN_VULKAN_LIVE
            live_draw(buffer);
#else
            pc_r.strength=strength;
            reconstruct();
#endif
            if (!direct) {
                im_bar(im_dst,VK_IMAGE_LAYOUT_GENERAL,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,shader,
                       VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,copy,VK_ACCESS_2_TRANSFER_READ_BIT);
                VkImageCopy region{cpsrc.imageSubresource,{},cpsrc.imageSubresource,{},{W,H,1}};
                copy_image(cmd,im_dst,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,image,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,1,&region);
                im_bar(im_dst,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,VK_IMAGE_LAYOUT_GENERAL,copy,
                       VK_ACCESS_2_TRANSFER_READ_BIT,shader,VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
            }
            im_bar(image,direct?VK_IMAGE_LAYOUT_GENERAL:VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                   direct?shader:copy,direct?VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT:VK_ACCESS_2_TRANSFER_WRITE_BIT,0,0);
        };
        auto result=present_trial(get,inst,pd,dev,queue,fam,cmd,fence,record,prepare,W,H,depth,direct,seconds,overlap);
#ifdef HEXEN_VULKAN_LIVE
        result["adapter_luid"]={dxd.AdapterLuid.HighPart,dxd.AdapterLuid.LowPart};
        result["input"]="WGC FP16"; result["preset"]=paired?"2x_320_384":"1x_384";
        result["source_ids"]=ids;
        result["share"]=share; result["no_poll"]=noPoll;
        result["oracle_max_abs"]=oracle_error;
        result["parallel"]=parallel;
        result["concurrent"]=concurrent;
        result["buffer"]=buffer; result["buffer_diffs"]=diffs;
        // Extension presence alone does not establish FP16 image import.
        auto image_caps=reinterpret_cast<PFN_vkGetPhysicalDeviceImageFormatProperties2>(
            get(inst,"vkGetPhysicalDeviceImageFormatProperties2"));
        auto can_import=[&](VkImageUsageFlags usage) {
            if (!image_caps || !has_ext("VK_KHR_external_memory_win32")) return false;
            VkPhysicalDeviceExternalImageFormatInfo external{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO};
            external.handleType=VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT;
            VkPhysicalDeviceImageFormatInfo2 info{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,&external};
            info.format=VK_FORMAT_R16G16B16A16_SFLOAT;
            info.type=VK_IMAGE_TYPE_2D;
            info.tiling=VK_IMAGE_TILING_OPTIMAL;
            info.usage=usage;
            VkExternalImageFormatProperties props{VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES};
            VkImageFormatProperties2 formats{VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2,&props};
            return image_caps(pd,&info,&formats)==VK_SUCCESS &&
                formats.imageFormatProperties.maxExtent.width>=W && formats.imageFormatProperties.maxExtent.height>=H &&
                (props.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT)!=0;
        };
        result["d3d11_storage_import"]=can_import(VK_IMAGE_USAGE_STORAGE_BIT);
        result["d3d11_transfer_import"]=can_import(VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
        result["keyed_mutex"]=has_ext("VK_KHR_win32_keyed_mutex");
        result["map_ms"]=stats_ms(maps); result["copy_ms"]=stats_ms(copies);
        result["drain_minus_wgc_ms"]=stats_ms(offsets);
        result["npu_calls"]=live->calls()-warmup;
        result["warmup_calls"]=warmup;
        result["changed_pixels"]=changed;
        result["capture_ms"]=stats_ms(grabs); result["pack_ms"]=stats_ms(packs);
        result["qnn_ms"]=stats_ms(inferences); result["decode_ms"]=stats_ms(decodes);
        result["grid_pack_ms"]=stats_ms(uploads); result["white"]=live->white();
        if (live->calls()-warmup!=grabs.size()*(paired?2:1)) throw std::runtime_error("Incomplete inference");
#endif
        result["adapter"]=sel_dev.icd_json["device_name"];
        result["driver_version"]=sel_dev.icd_json["driver_version"];
        result["vk_audit"]=audit;
        result["zero_edit_identity_diffs"]=zero_edit_diffs;
        result["nonfinite_count"]=nonfinite;
        result["live_qualified"]=false;
        std::cout << result.dump(2) << "\n";
        if (!out_path.empty()) std::ofstream(out_path) << result.dump(2);
        return 0;
    }
    // Sparse calibrated timing sweep on 2880x1800 proxy / reconstruct / both (no readback during timing)
    p_vkResetCommandBuffer(cmd, 0); p_vkBeginCommandBuffer(cmd, &bi);
    p_vkCmdResetQueryPool(cmd, qpool, 0, 2);
    p_vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, qpool, 0);
    if (stage == "proxy") proxy_pass();
    else if (stage == "reconstruct") reconstruct_only();
    else reconstruct();
    p_vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, qpool, 1);
    p_vkEndCommandBuffer(cmd);

    struct ReplayRow {
        uint64_t seq = 0;
        int64_t submit_qpc = 0, submit_after_qpc = 0, fence_wake_qpc = 0;
        double gpu_start_qpc = 0.0, gpu_end_qpc = 0.0;
        uint64_t gpu_ts0 = 0, gpu_ts1 = 0, cal_dev = 0, cal_qpc = 0;
        double cal_max_dev_ns = 0.0;
        double submit_overhead_ms = 0.0, observed_service_delay_ms = 0.0, gpu_exec_ms = 0.0, cpu_fence_wait_ms = 0.0;
        bool timed_out = false;
    };
    const int64_t hz = qpc_hz();
    std::mt19937 rng(seed); std::uniform_real_distribution<double> gap(8.0, 22.0); HighResSpacer spacer;
    std::vector<double> svc, gexec, cwait, max_devs_ms;
    std::vector<ReplayRow> csv_rows;
    bool have_first_cal = false;
    uint64_t first_dev_cal = 0, first_qpc_cal = 0, last_dev_cal = 0, last_qpc_cal = 0;
    int timeouts = 0;
    uint64_t seq = 1;
    auto sample_once = [&](bool rec) {
        uint64_t dev_cal = 0, qpc_cal = 0, mdev = 0; bool hcal = false;
        if (p_vkGetCalTsKhr || p_vkGetCalTsExt) {
            VkCalibratedTimestampInfoKHR inf[2] = {{VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR, nullptr, VK_TIME_DOMAIN_DEVICE_KHR}, {VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR, nullptr, VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR}};
            uint64_t ts[2]{};
            if ((p_vkGetCalTsKhr ? p_vkGetCalTsKhr(dev, 2, inf, ts, &mdev) : p_vkGetCalTsExt(dev, 2, inf, ts, &mdev)) == VK_SUCCESS) {
                hcal = true; dev_cal = ts[0] & ts_mask; qpc_cal = ts[1];
                if (rec) {
                    max_devs_ms.push_back(double(mdev) / 1e6);
                    if (!have_first_cal) { first_dev_cal = dev_cal; first_qpc_cal = qpc_cal; have_first_cal = true; }
                    last_dev_cal = dev_cal; last_qpc_cal = qpc_cal;
                }
            }
        }
        const int64_t t0 = qpc_now();
        p_vkResetFences(dev, 1, &fence); p_vkQueueSubmit(queue, 1, &si0, fence);
        const int64_t t_after = qpc_now();
        VkResult wr = p_vkWaitForFences(dev, 1, &fence, VK_TRUE, 2000000000ULL);
        const int64_t t1 = qpc_now();
        if (wr != VK_SUCCESS) {
            if (rec) {
                ++timeouts;
                csv_rows.push_back({seq++, t0, t_after, t1, 0.0, 0.0, 0, 0, dev_cal, qpc_cal, double(mdev),
                                    double(t_after - t0) * 1000.0 / double(hz), 0.0, 0.0, double(t1 - t0) * 1000.0 / double(hz), true});
            }
            return;
        }
        uint64_t gts[2]{}; p_vkGetQueryPoolResults(dev, qpool, 0, 2, sizeof(gts), gts, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
        const uint64_t gt0 = gts[0] & ts_mask, gt1 = gts[1] & ts_mask;
        double gm = (ts_bits > 0) ? std::max(0.0, signed_ts_delta(gt1, gt0, ts_bits) * ts_ns / 1e6) : 0.0;
        double cm = double(t1 - t0) * 1000.0 / double(hz);
        double sub_ms = double(t_after - t0) * 1000.0 / double(hz);
        double dm = std::max(0.0, cm - gm), gstart = 0.0, gend = 0.0;
        if (hcal && ts_bits > 0) {
            double start_ms = signed_ts_delta(gt0, dev_cal, ts_bits) * ts_ns / 1e6;
            double t0_ms = double(int64_t(t0) - int64_t(qpc_cal)) * 1000.0 / double(hz);
            dm = std::max(0.0, start_ms - t0_ms);
            gstart = double(qpc_cal) + start_ms * double(hz) / 1000.0;
            gend = gstart + gm * double(hz) / 1000.0;
        }
        if (rec) {
            gexec.push_back(gm); cwait.push_back(cm); svc.push_back(dm);
            csv_rows.push_back({seq++, t0, t_after, t1, gstart, gend, gt0, gt1, dev_cal, qpc_cal, double(mdev),
                                sub_ms, dm, gm, cm, false});
        }
    };
    for (int w = 0; w < 6; ++w) sample_once(false);
    const int64_t ts0 = qpc_now(), dur = int64_t(seconds * hz);
    while (qpc_now() - ts0 < dur && timeouts < 3) { sample_once(true); spacer.sleep_ms(gap(rng)); }
    const int64_t ts1 = qpc_now();
    const double wall_ms = std::max(1e-6, double(ts1 - ts0) * 1000.0 / double(hz));
    double clock_drift_ms = 0.0;
    if (have_first_cal && last_qpc_cal > first_qpc_cal && ts_bits > 0) {
        clock_drift_ms = signed_ts_delta(last_dev_cal, first_dev_cal, ts_bits) * ts_ns / 1e6 -
                         double(last_qpc_cal - first_qpc_cal) * 1000.0 / double(hz);
    }
    if (!csv_path.empty()) {
        std::ofstream cf(csv_path, std::ios::binary | std::ios::trunc);
        cf << "seq,submit_qpc,submit_after_qpc,gpu_start_qpc,gpu_end_qpc,fence_wake_qpc,gpu_ts0,gpu_ts1,cal_dev,cal_qpc,cal_max_dev_ns,submit_overhead_ms,observed_service_delay_ms,gpu_exec_ms,cpu_fence_wait_ms,timed_out\n";
        for (const auto& r : csv_rows) {
            cf << r.seq << "," << r.submit_qpc << "," << r.submit_after_qpc << ","
               << r.gpu_start_qpc << "," << r.gpu_end_qpc << "," << r.fence_wake_qpc << ","
               << r.gpu_ts0 << "," << r.gpu_ts1 << "," << r.cal_dev << "," << r.cal_qpc << ","
               << r.cal_max_dev_ns << "," << r.submit_overhead_ms << "," << r.observed_service_delay_ms << ","
               << r.gpu_exec_ms << "," << r.cpu_fence_wait_ms << "," << (r.timed_out ? 1 : 0) << "\n";
        }
    }

    Json out = {
        {"schema", 2}, {"api", "vulkan"}, {"pid", static_cast<uint64_t>(GetCurrentProcessId())},
        {"adapter", sel_dev.icd_json["device_name"]},
        {"driver_version", sel_dev.icd_json["driver_version"]},
        {"queue", queue_mode}, {"family", fam}, {"stage", stage},
        {"requested_priority", preq.label}, {"requested_priority_raw", preq.explicit_global ? int(preq.raw) : -1},
        {"priority_denied", false}, {"vk_audit", audit},
        {"timestamp_valid_bits", ts_bits}, {"clock_drift_ms", clock_drift_ms},
        {"calibration_max_deviation_ms", stats_ms(max_devs_ms)},
        {"zero_edit_identity_diffs", zero_edit_diffs}, {"nonfinite_count", nonfinite},
        {"scrgb_out_of_range_pixels", scrgb_preserved}, {"odd_crop_verified", true},
        {"valid_samples", gexec.size()}, {"timeouts", timeouts},
        {"wall_ms", wall_ms}, {"completed_probes_per_s", double(gexec.size()) * 1000.0 / wall_ms},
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
