// Native Qualcomm Vulkan VK_QCOM_image_processing / 2 / 3 qualification probe.
// Strictly selects the native Qualcomm ICD (rejects Dozen translation layers),
// verifies format bits and samplers, and dispatches real textureBoxFilterQCOM +
// textureBlockMatchSADQCOM against exact CPU oracles.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define VK_NO_PROTOTYPES

#include <windows.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <vulkan/vulkan.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <functional>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include "json.hpp"
#ifdef HEXEN_FRAMEWARP
#include "warp_pyramid.hpp"
#include "warp_seeds.hpp"
#include "warp_single_seeds.hpp"
#include "warp_field.hpp"
#include "warp_adaptive.hpp"
#include "warp_regional.hpp"
#include "warp_bounded.hpp"
#include "warp_coarse.hpp"
#include "warp_recenter.hpp"
#include "warp_wide.hpp"
#include "warp_luma.hpp"
#include "warp_match.hpp"
#include "warp_gather.hpp"
#include "warp_patch.hpp"
#include "warp_reference.hpp"
#include "warp_resolve.hpp"
#else
#include "qcom_box_filter_spv.hpp"
#include "qcom_block_sad_spv.hpp"
#include "qcom_scalar_sad_spv.hpp"
#endif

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
        else {
            int e = -14;
            while ((mant & 0x400u) == 0) { mant <<= 1; --e; }
            mant &= 0x3FFu;
            out = sign | (uint32_t(e + 127) << 23) | (mant << 13);
        }
    } else if (exp == 31) {
        out = sign | 0x7F800000u | (mant << 13);
    } else {
        out = sign | ((exp + 112u) << 23) | (mant << 13);
    }
    float f = 0.0f; std::memcpy(&f, &out, 4);
    return f;
}

struct Undo {
    std::vector<std::function<void()>> fns;
    Undo() = default;
    Undo(const Undo&) = delete;
    Undo& operator=(const Undo&) = delete;
    ~Undo() { while (!fns.empty()) { fns.back()(); fns.pop_back(); } }
};

Json stats_ms(std::vector<double> v) {
    if (v.empty()) return {{"n", 0}};
    std::sort(v.begin(), v.end());
    double s = 0; for (double x : v) s += x;
    auto pct = [&](double p) { return v[std::min(v.size() - 1, size_t(std::ceil(p * v.size())) - 1)]; };
    return {{"n", v.size()}, {"mean", s / v.size()}, {"p50", pct(0.50)}, {"p95", pct(0.95)}, {"max", v.back()}};
}

} // namespace

int main(int argc, char** argv) try {
    std::string out_path;
    bool scalar=false, identity=false;
#ifdef HEXEN_FRAMEWARP
    std::string input,result;
    int width=0,height=0,scale=2,repeats=1,rate=0;
    bool gather=false,cache=false,stream=false,patch=false,hierarchy=false,field=false,singleSeeds=false,adaptive=false;
    int cubic=-1;
    bool bounded=false;
    float lead=.5f,priorRatio=1;
#endif
    int search_seconds=0;
#ifndef HEXEN_FRAMEWARP
    int boxHeight=0;
#endif
    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]) == "--out" && i + 1 < argc) out_path = argv[++i];
#ifdef HEXEN_FRAMEWARP
        else if (std::string(argv[i]) == "--input" && i+1<argc) input=argv[++i];
        else if (std::string(argv[i]) == "--result" && i+1<argc) result=argv[++i];
        else if (std::string(argv[i]) == "--width" && i+1<argc) width=std::stoi(argv[++i]);
        else if (std::string(argv[i]) == "--height" && i+1<argc) height=std::stoi(argv[++i]);
        else if (std::string(argv[i]) == "--scale" && i+1<argc) scale=std::stoi(argv[++i]);
        else if (std::string(argv[i]) == "--repeats" && i+1<argc) repeats=std::stoi(argv[++i]);
        else if (std::string(argv[i]) == "--prior-ratio" && i+1<argc) priorRatio=std::stof(argv[++i]);
        else if (std::string(argv[i]) == "--lead" && i+1<argc) lead=std::stof(argv[++i]);
        else if (std::string(argv[i]) == "--gather") gather=true;
        else if (std::string(argv[i]) == "--patch") patch=gather=true;
        else if (std::string(argv[i]) == "--bounded") bounded=true;
        else if (std::string(argv[i]) == "--cubic" && i+1<argc) cubic=std::stoi(argv[++i]);
        else if (std::string(argv[i]) == "--adaptive") adaptive=field=gather=true;
        else if (std::string(argv[i]) == "--field") field=gather=true;
        else if (std::string(argv[i]) == "--field-single") singleSeeds=field=gather=true;
        else if (std::string(argv[i]) == "--hierarchy") hierarchy=gather=true;
        else if (std::string(argv[i]) == "--cache") cache=true;
        else if (std::string(argv[i]) == "--stream") stream=true;
        else if (std::string(argv[i]) == "--rate" && i+1<argc) rate=std::stoi(argv[++i]);
#else
        else if (std::string(argv[i]) == "--box-height" && i+1<argc) {
            boxHeight=std::stoi(argv[++i]);
            if(boxHeight!=192 && boxHeight!=224 && boxHeight!=256 && boxHeight!=288 && boxHeight!=360)
                throw std::runtime_error("Use a supported neural grid height");
        }
#endif
        else if (std::string(argv[i]) == "--scalar-sad") scalar=true;
        else if (std::string(argv[i]) == "--identity") identity=true;
        else if (std::string(argv[i]) == "--search-seconds" && i+1<argc) {
            search_seconds=std::stoi(argv[++i]);
            if(search_seconds<1 || search_seconds>30) throw std::runtime_error("Use 1 to 30 seconds");
        }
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
    if (pCreateInst(&ic, nullptr, &inst) != VK_SUCCESS) throw std::runtime_error("vkCreateInstance failed");
    auto pDestroyInst = reinterpret_cast<PFN_vkDestroyInstance>(get(inst, "vkDestroyInstance"));
    undo.fns.push_back([inst, pDestroyInst, dll] { if (pDestroyInst) pDestroyInst(inst, nullptr); FreeLibrary(dll); });

#define IFN(n) auto p_##n = reinterpret_cast<PFN_##n>(get(inst, #n)); if (!p_##n) throw std::runtime_error(#n)
    IFN(vkEnumeratePhysicalDevices);
    IFN(vkGetPhysicalDeviceProperties2);
    IFN(vkGetPhysicalDeviceFeatures2);
    IFN(vkGetPhysicalDeviceFormatProperties2);
    IFN(vkGetPhysicalDeviceQueueFamilyProperties);
    IFN(vkGetPhysicalDeviceMemoryProperties);
    IFN(vkEnumerateDeviceExtensionProperties);
    IFN(vkCreateDevice);
    IFN(vkGetDeviceProcAddr);
#undef IFN

    ComPtr<IDXGIFactory1> fac; ComPtr<IDXGIAdapter1> ad; DXGI_ADAPTER_DESC1 dxd{};
    CreateDXGIFactory1(IID_PPV_ARGS(&fac));
    if (fac && SUCCEEDED(fac->EnumAdapters1(0, &ad))) ad->GetDesc1(&dxd);

    uint32_t n = 0;
    p_vkEnumeratePhysicalDevices(inst, &n, nullptr);
    std::vector<VkPhysicalDevice> pds(n);
    p_vkEnumeratePhysicalDevices(inst, &n, pds.data());

    VkPhysicalDevice pd{};
    VkPhysicalDeviceIDProperties ident{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
    VkPhysicalDeviceDriverProperties drv{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES, &ident};
    VkPhysicalDeviceImageProcessing2PropertiesQCOM ip2p{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_PROCESSING_2_PROPERTIES_QCOM, &drv};
    VkPhysicalDeviceImageProcessingPropertiesQCOM ip1p{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_PROCESSING_PROPERTIES_QCOM, &ip2p};
    VkPhysicalDeviceProperties2 prop2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &ip1p};
    for (auto d : pds) {
        p_vkGetPhysicalDeviceProperties2(d, &prop2);
        if (prop2.properties.vendorID == 0x5143 && ident.deviceLUIDValid &&
            std::memcmp(ident.deviceLUID, &dxd.AdapterLuid, 8) == 0 &&
            std::strcmp(drv.driverName, "Dozen") != 0) {
            pd = d; break;
        }
    }
    if (!pd) throw std::runtime_error("Native Qualcomm ICD not found");

    VkPhysicalDeviceImageProcessing3FeaturesQCOM ip3f{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_PROCESSING_3_FEATURES_QCOM};
    VkPhysicalDeviceImageProcessing2FeaturesQCOM ip2f{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_PROCESSING_2_FEATURES_QCOM, &ip3f};
    VkPhysicalDeviceImageProcessingFeaturesQCOM ip1f{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_PROCESSING_FEATURES_QCOM, &ip2f};
    VkPhysicalDeviceSynchronization2Features sync2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES, &ip1f};
    VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &sync2};
    p_vkGetPhysicalDeviceFeatures2(pd, &f2);

    p_vkEnumerateDeviceExtensionProperties(pd, nullptr, &n, nullptr);
    std::vector<VkExtensionProperties> exts(n);
    p_vkEnumerateDeviceExtensionProperties(pd, nullptr, &n, exts.data());
    auto has_ext = [&](const char* k) {
        return std::any_of(exts.begin(), exts.end(), [&](const auto& e) { return std::strcmp(e.extensionName, k) == 0; });
    };

    auto fmt_bits = [&](VkFormat fmt) {
        VkFormatProperties3 fp3{VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3};
        VkFormatProperties2 fp2{VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, &fp3};
        p_vkGetPhysicalDeviceFormatProperties2(pd, fmt, &fp2);
        return Json{
            {"sampled", bool(fp3.optimalTilingFeatures & VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_BIT)},
            {"storage", bool(fp3.optimalTilingFeatures & VK_FORMAT_FEATURE_2_STORAGE_IMAGE_BIT)},
            {"block_match", bool(fp3.optimalTilingFeatures & VK_FORMAT_FEATURE_2_BLOCK_MATCHING_BIT_QCOM)},
            {"box_filter", bool(fp3.optimalTilingFeatures & VK_FORMAT_FEATURE_2_BOX_FILTER_SAMPLED_BIT_QCOM)},
            {"weight_image", bool(fp3.optimalTilingFeatures & VK_FORMAT_FEATURE_2_WEIGHT_IMAGE_BIT_QCOM)},
            {"weighted_sampled", bool(fp3.optimalTilingFeatures & VK_FORMAT_FEATURE_2_WEIGHT_SAMPLED_IMAGE_BIT_QCOM)},
        };
    };

    p_vkGetPhysicalDeviceQueueFamilyProperties(pd, &n, nullptr);
    std::vector<VkQueueFamilyProperties> qps(n);
    p_vkGetPhysicalDeviceQueueFamilyProperties(pd, &n, qps.data());
    uint32_t fam = UINT32_MAX;
    for (uint32_t i = 0; i < n; ++i) {
        if ((qps[i].queueFlags & VK_QUEUE_COMPUTE_BIT) && (qps[i].queueFlags & VK_QUEUE_TRANSFER_BIT)) { fam = i; break; }
    }
    if (fam == UINT32_MAX) throw std::runtime_error("Compute+Transfer queue family missing");

    std::vector<const char*> dexts;
    if (has_ext("VK_QCOM_image_processing")) dexts.push_back("VK_QCOM_image_processing");
    if (has_ext("VK_QCOM_image_processing2")) dexts.push_back("VK_QCOM_image_processing2");
    if (has_ext("VK_QCOM_image_processing3")) dexts.push_back("VK_QCOM_image_processing3");

    float qprio = 0.5f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = fam; qci.queueCount = 1; qci.pQueuePriorities = &qprio;
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &sync2};
#ifdef HEXEN_FRAMEWARP
    if(width<96 || height<96 || width>4096 || height>4096 || (scale!=2 && scale!=4) || ((field || hierarchy) && (scale!=2 || patch || (field && hierarchy))) ||
       !(priorRatio>=.5 && priorRatio<=2) || (priorRatio!=1 && (scale!=2 || stream)) ||
       !(lead>=0 && lead<=1) || repeats<1 || repeats>10000 || (scalar && gather) ||
       (rate && (!search_seconds || rate<1 || rate>240)) ||
       (stream && (repeats!=1 || search_seconds)) || input.empty() || result.empty() || result==input)
        throw std::runtime_error("Invalid framewarp parameters");
    if(!has_ext("VK_QCOM_image_processing") || !ip1f.textureBlockMatch ||
       !sync2.synchronization2 || !f2.features.shaderStorageImageExtendedFormats ||
       ip1p.maxBlockMatchRegion.width<8 || ip1p.maxBlockMatchRegion.height<8 ||
       (gather && (!has_ext("VK_QCOM_image_processing2") || !ip2f.textureBlockMatch2)))
        throw std::runtime_error("Framewarp unavailable on this driver");
    VkPhysicalDeviceCubicWeightsFeaturesQCOM weights{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUBIC_WEIGHTS_FEATURES_QCOM};
    if(bounded && cubic!=0) throw std::runtime_error("Use bounded projection with Catmull-Rom");
    if(cubic>=0) {
        if(cubic>3 || !field || !has_ext(VK_EXT_FILTER_CUBIC_EXTENSION_NAME) ||
           !has_ext(VK_QCOM_FILTER_CUBIC_WEIGHTS_EXTENSION_NAME))
            throw std::runtime_error("Selectable cubic filter requires regional motion and QCOM support");
        VkPhysicalDeviceFeatures2 caps{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,&weights};
        p_vkGetPhysicalDeviceFeatures2(pd,&caps);
        auto queryImage=reinterpret_cast<PFN_vkGetPhysicalDeviceImageFormatProperties2>(
            get(inst,"vkGetPhysicalDeviceImageFormatProperties2"));
        VkPhysicalDeviceImageViewImageFormatInfoEXT viewInfo{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_VIEW_IMAGE_FORMAT_INFO_EXT,nullptr,VK_IMAGE_VIEW_TYPE_2D};
        VkPhysicalDeviceImageFormatInfo2 source{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,&viewInfo,
            VK_FORMAT_R16G16B16A16_SFLOAT,VK_IMAGE_TYPE_2D,VK_IMAGE_TILING_OPTIMAL,
            VK_IMAGE_USAGE_TRANSFER_DST_BIT|VK_IMAGE_USAGE_SAMPLED_BIT};
        VkFilterCubicImageViewImageFormatPropertiesEXT filter{
            VK_STRUCTURE_TYPE_FILTER_CUBIC_IMAGE_VIEW_IMAGE_FORMAT_PROPERTIES_EXT};
        VkImageFormatProperties2 properties{VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2,&filter};
        if(!weights.selectableCubicWeights ||
           !queryImage || queryImage(pd,&source,&properties)!=VK_SUCCESS || !filter.filterCubic)
            throw std::runtime_error("FP16 cubic weights unavailable");
        dexts.push_back(VK_EXT_FILTER_CUBIC_EXTENSION_NAME);
        dexts.push_back(VK_QCOM_FILTER_CUBIC_WEIGHTS_EXTENSION_NAME);
        weights.pNext=sync2.pNext;
        sync2.pNext=&weights;
    }
    VkPhysicalDeviceFeatures enabled{};
    enabled.shaderStorageImageExtendedFormats=VK_TRUE;
    dci.pEnabledFeatures=&enabled;
#endif
    dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = uint32_t(dexts.size()); dci.ppEnabledExtensionNames = dexts.data();

    VkDevice dev{};
    VkResult dev_res = p_vkCreateDevice(pd, &dci, nullptr, &dev);
    if (dev_res != VK_SUCCESS) throw std::runtime_error("vkCreateDevice(QCOM_image_processing) failed: " + std::to_string(int(dev_res)));
    auto p_vkDestroyDevice = reinterpret_cast<PFN_vkDestroyDevice>(p_vkGetDeviceProcAddr(dev, "vkDestroyDevice"));
    auto p_vkDeviceWaitIdle = reinterpret_cast<PFN_vkDeviceWaitIdle>(p_vkGetDeviceProcAddr(dev, "vkDeviceWaitIdle"));
    undo.fns.push_back([dev, p_vkDeviceWaitIdle, p_vkDestroyDevice] { p_vkDeviceWaitIdle(dev); p_vkDestroyDevice(dev, nullptr); });

#define DFN(fn) auto p_##fn = reinterpret_cast<PFN_##fn>(p_vkGetDeviceProcAddr(dev, #fn)); if (!p_##fn) throw std::runtime_error(#fn)
    DFN(vkGetDeviceQueue); DFN(vkCreateSampler); DFN(vkDestroySampler);
    DFN(vkCreateImage); DFN(vkDestroyImage); DFN(vkGetImageMemoryRequirements); DFN(vkBindImageMemory);
    DFN(vkCreateImageView); DFN(vkDestroyImageView);
    DFN(vkCreateBuffer); DFN(vkDestroyBuffer); DFN(vkGetBufferMemoryRequirements); DFN(vkBindBufferMemory);
    DFN(vkAllocateMemory); DFN(vkFreeMemory); DFN(vkMapMemory); DFN(vkUnmapMemory);
    DFN(vkCreateShaderModule); DFN(vkDestroyShaderModule);
    DFN(vkCreateDescriptorSetLayout); DFN(vkDestroyDescriptorSetLayout);
    DFN(vkCreatePipelineLayout); DFN(vkDestroyPipelineLayout);
    DFN(vkCreateComputePipelines); DFN(vkDestroyPipeline);
    DFN(vkCreateDescriptorPool); DFN(vkDestroyDescriptorPool);
    DFN(vkAllocateDescriptorSets); DFN(vkUpdateDescriptorSets);
    DFN(vkCreateCommandPool); DFN(vkDestroyCommandPool);
    DFN(vkAllocateCommandBuffers); DFN(vkBeginCommandBuffer); DFN(vkEndCommandBuffer); DFN(vkResetCommandBuffer);
    DFN(vkCmdBindPipeline); DFN(vkCmdBindDescriptorSets); DFN(vkCmdPushConstants);
    DFN(vkCmdDispatch); DFN(vkCmdCopyBufferToImage); DFN(vkCmdCopyImageToBuffer);
    DFN(vkCmdPipelineBarrier2); DFN(vkQueueSubmit);
    DFN(vkCreateFence); DFN(vkDestroyFence); DFN(vkWaitForFences); DFN(vkResetFences);
#undef DFN

    VkPhysicalDeviceMemoryProperties mp{};
    p_vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    VkQueue queue{}; p_vkGetDeviceQueue(dev, fam, 0, &queue);

    // 1. Sampler creation tests
    VkSampler box_sampler{}, bm_sampler{}, win_sampler{};
    VkSamplerCreateInfo bsi{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    bsi.flags = VK_SAMPLER_CREATE_IMAGE_PROCESSING_BIT_QCOM;
    bsi.magFilter = VK_FILTER_NEAREST; bsi.minFilter = VK_FILTER_NEAREST; bsi.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    bsi.addressModeU = bsi.addressModeV = bsi.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    VkResult box_samp_res = p_vkCreateSampler(dev, &bsi, nullptr, &box_sampler);
    if (box_samp_res == VK_SUCCESS) undo.fns.push_back([dev, box_sampler, p_vkDestroySampler] { p_vkDestroySampler(dev, box_sampler, nullptr); });

    // Block match takes integer texel coordinates. A normalized target
    // sampler clamps most of the fixture to the bottom-right texel.
    bsi.unnormalizedCoordinates = VK_TRUE;
    if(scalar) bsi.flags=0;
    VkResult bm_samp_res = p_vkCreateSampler(dev, &bsi, nullptr, &bm_sampler);
    if (bm_samp_res == VK_SUCCESS) undo.fns.push_back([dev, bm_sampler, p_vkDestroySampler] { p_vkDestroySampler(dev, bm_sampler, nullptr); });

    VkSamplerBlockMatchWindowCreateInfoQCOM wci{VK_STRUCTURE_TYPE_SAMPLER_BLOCK_MATCH_WINDOW_CREATE_INFO_QCOM};
    wci.windowExtent = {8, 8};
    wci.windowCompareMode = VK_BLOCK_MATCH_WINDOW_COMPARE_MODE_MIN_QCOM;
    VkSamplerCreateInfo wsi = bsi; wsi.flags=VK_SAMPLER_CREATE_IMAGE_PROCESSING_BIT_QCOM; wsi.pNext = &wci;
    VkResult win_samp_res = ip2f.textureBlockMatch2 ? p_vkCreateSampler(dev, &wsi, nullptr, &win_sampler) : VK_ERROR_FEATURE_NOT_PRESENT;
    if (win_samp_res == VK_SUCCESS) undo.fns.push_back([dev, win_sampler, p_vkDestroySampler] { p_vkDestroySampler(dev, win_sampler, nullptr); });

    auto alloc_mem = [&](VkMemoryRequirements mr, VkMemoryPropertyFlags pf) -> VkDeviceMemory {
        for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
            if ((mr.memoryTypeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & pf) == pf) {
                VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, i};
                VkDeviceMemory m{};
                if (p_vkAllocateMemory(dev, &ai, nullptr, &m) == VK_SUCCESS) {
                    undo.fns.push_back([dev, m, p_vkFreeMemory] { p_vkFreeMemory(dev, m, nullptr); });
                    return m;
                }
            }
        }
        throw std::runtime_error("Memory allocation failed");
    };
    auto make_img = [&](uint32_t w, uint32_t h, VkFormat fmt, VkImageUsageFlags usage, VkImage& im, VkImageView& iv) {
        VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ci.imageType = VK_IMAGE_TYPE_2D; ci.format = fmt; ci.extent = {w, h, 1};
        ci.mipLevels = 1; ci.arrayLayers = 1; ci.samples = VK_SAMPLE_COUNT_1_BIT; ci.usage = usage;
        if (p_vkCreateImage(dev, &ci, nullptr, &im) != VK_SUCCESS) throw std::runtime_error("vkCreateImage");
        VkMemoryRequirements mr{}; p_vkGetImageMemoryRequirements(dev, im, &mr);
        VkDeviceMemory m = alloc_mem(mr, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        undo.fns.push_back([dev, im, p_vkDestroyImage] { p_vkDestroyImage(dev, im, nullptr); });
        if(p_vkBindImageMemory(dev,im,m,0)!=VK_SUCCESS) throw std::runtime_error("vkBindImageMemory");
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = im; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = fmt;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (p_vkCreateImageView(dev, &vi, nullptr, &iv) != VK_SUCCESS) throw std::runtime_error("vkCreateImageView");
        undo.fns.push_back([dev, iv, p_vkDestroyImageView] { p_vkDestroyImageView(dev, iv, nullptr); });
    };
    auto make_staging = [&](VkDeviceSize sz, VkBuffer& buf, void*& ptr) {
        VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bi.size = sz; bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        if(p_vkCreateBuffer(dev,&bi,nullptr,&buf)!=VK_SUCCESS) throw std::runtime_error("vkCreateBuffer");
        VkMemoryRequirements mr{}; p_vkGetBufferMemoryRequirements(dev, buf, &mr);
        VkDeviceMemory m = alloc_mem(mr, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        undo.fns.push_back([dev,buf,p_vkDestroyBuffer]{p_vkDestroyBuffer(dev,buf,nullptr);});
        if(p_vkBindBufferMemory(dev,buf,m,0)!=VK_SUCCESS || p_vkMapMemory(dev,m,0,sz,0,&ptr)!=VK_SUCCESS)
            throw std::runtime_error("Cannot bind or map staging memory");
        undo.fns.push_back([dev,m,p_vkUnmapMemory]{p_vkUnmapMemory(dev,m);});
    };

    VkCommandPool cp{};
    VkCommandPoolCreateInfo cpi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, fam};
    if(p_vkCreateCommandPool(dev,&cpi,nullptr,&cp)!=VK_SUCCESS) throw std::runtime_error("vkCreateCommandPool");
    undo.fns.push_back([dev, cp, p_vkDestroyCommandPool] { p_vkDestroyCommandPool(dev, cp, nullptr); });
    VkCommandBuffer cmd{};
    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, cp, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    if(p_vkAllocateCommandBuffers(dev,&cbai,&cmd)!=VK_SUCCESS) throw std::runtime_error("vkAllocateCommandBuffers");
    VkFence fence{};
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if(p_vkCreateFence(dev,&fci,nullptr,&fence)!=VK_SUCCESS) throw std::runtime_error("vkCreateFence");
    undo.fns.push_back([dev, fence, p_vkDestroyFence] { p_vkDestroyFence(dev, fence, nullptr); });

    const int64_t hz = qpc_hz();
    auto img_bar = [&](VkImage img, VkImageLayout oldL, VkImageLayout newL, VkPipelineStageFlags2 sS, VkAccessFlags2 sA, VkPipelineStageFlags2 dS, VkAccessFlags2 dA) {
        VkImageMemoryBarrier2 br{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, nullptr, sS, sA, dS, dA, oldL, newL,
                                 VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, img, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0, 0, nullptr, 0, nullptr, 1, &br};
        p_vkCmdPipelineBarrier2(cmd, &dep);
    };

#ifdef HEXEN_FRAMEWARP
#include "qcom_framewarp.hpp"
#else
    // 2. Dispatch real GPU textureBoxFilterQCOM (2880x1800 -> 384x224 RGBA16F) vs CPU oracle
    Json box_res = {{"dispatched", false}};
    if (ip1f.textureBoxFilter && box_samp_res == VK_SUCCESS &&
        fmt_bits(VK_FORMAT_R16G16B16A16_SFLOAT).at("box_filter").get<bool>()) {
        constexpr uint32_t SW = 2880, SH = 1800;
        // Match the active image rectangle before edge padding in proxy().
        const uint32_t DH=boxHeight?boxHeight:224, DW=boxHeight?(SW*DH+SH/2)/SH:384;
        const float bw=float(SW)/DW, bh=boxHeight?float(SH)/DH:8.f;
        if(bw>ip1p.maxBoxFilterBlockSize.width || bh>ip1p.maxBoxFilterBlockSize.height)
            throw std::runtime_error("Requested box exceeds the device limit");
        const size_t src_bytes = size_t(SW) * SH * 8, dst_bytes = size_t(DW) * DH * 8;
        VkImage im_s{}, im_d{}; VkImageView iv_s{}, iv_d{};
        make_img(SW, SH, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, im_s, iv_s);
        make_img(DW, DH, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_STORAGE_BIT, im_d, iv_d);
        VkBuffer stg_s{}, stg_d{}; void *ptr_s = nullptr, *ptr_d = nullptr;
        make_staging(src_bytes, stg_s, ptr_s); make_staging(dst_bytes, stg_d, ptr_d);

        // Smooth analytical pattern + sharp step edge so box filter mean is unambiguous even across sub-texel filter rounding
        auto* sp = static_cast<uint16_t*>(ptr_s);
        for (uint32_t y = 0; y < SH; ++y) {
            for (uint32_t x = 0; x < SW; ++x) {
                float u = float(x) / float(SW), v = float(y) / float(SH);
                size_t k = (size_t(y) * SW + x) * 4;
                sp[k + 0] = float_to_f16(u * 0.8f + 0.1f);
                sp[k + 1] = float_to_f16(v * 0.6f + 0.2f);
                sp[k + 2] = float_to_f16((x < SW / 2) ? 0.25f : 0.75f);
                sp[k + 3] = float_to_f16(1.0f);
                if(boxHeight){
                    // Subpixel phases, diagonal edges and sparse scRGB highlights.
                    sp[k]=float_to_f16((x^y)&1?1.f:0.f);
                    sp[k+1]=float_to_f16((x+2*y)%19<7?.875f:.125f);
                    sp[k+2]=float_to_f16((x+3*y)%47==0?6.f:-.0625f);
                }
            }
        }

        VkShaderModule sm{};
        VkShaderModuleCreateInfo smi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, sizeof(qcom_box_filter_spv), qcom_box_filter_spv};
        p_vkCreateShaderModule(dev, &smi, nullptr, &sm);
        undo.fns.push_back([dev, sm, p_vkDestroyShaderModule] { p_vkDestroyShaderModule(dev, sm, nullptr); });
        VkDescriptorSetLayoutBinding b[2] = {
            {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, &box_sampler},
            {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        };
        VkDescriptorSetLayout dsl{};
        VkDescriptorSetLayoutCreateInfo dli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 2, b};
        p_vkCreateDescriptorSetLayout(dev, &dli, nullptr, &dsl);
        undo.fns.push_back([dev, dsl, p_vkDestroyDescriptorSetLayout] { p_vkDestroyDescriptorSetLayout(dev, dsl, nullptr); });
        VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0, 24};
        VkPipelineLayout pl{};
        VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &dsl, 1, &pcr};
        p_vkCreatePipelineLayout(dev, &pli, nullptr, &pl);
        undo.fns.push_back([dev, pl, p_vkDestroyPipelineLayout] { p_vkDestroyPipelineLayout(dev, pl, nullptr); });
        VkPipeline pipe{};
        VkComputePipelineCreateInfo cpi2{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        cpi2.layout = pl; cpi2.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, sm, "main"};
        VkResult pr = p_vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpi2, nullptr, &pipe);
        if (pr == VK_SUCCESS) {
            undo.fns.push_back([dev, pipe, p_vkDestroyPipeline] { p_vkDestroyPipeline(dev, pipe, nullptr); });
            VkDescriptorPoolSize dps[2] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1}};
            VkDescriptorPool dp{}; VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, 1, 2, dps};
            p_vkCreateDescriptorPool(dev, &dpi, nullptr, &dp);
            undo.fns.push_back([dev, dp, p_vkDestroyDescriptorPool] { p_vkDestroyDescriptorPool(dev, dp, nullptr); });
            VkDescriptorSet ds{}; VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, dp, 1, &dsl};
            p_vkAllocateDescriptorSets(dev, &dai, &ds);
            VkDescriptorImageInfo dii[2] = {{box_sampler, iv_s, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}, {VK_NULL_HANDLE, iv_d, VK_IMAGE_LAYOUT_GENERAL}};
            VkWriteDescriptorSet wds[2] = {
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &dii[0]},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &dii[1]},
            };
            p_vkUpdateDescriptorSets(dev, 2, wds, 0, nullptr);

            // Upload src once
            VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            p_vkResetCommandBuffer(cmd, 0); p_vkBeginCommandBuffer(cmd, &bi);
            img_bar(im_s, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, 0, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
            VkBufferImageCopy bic{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {SW, SH, 1}};
            p_vkCmdCopyBufferToImage(cmd, stg_s, im_s, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);
            img_bar(im_s, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            img_bar(im_d, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0, 0, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
            p_vkEndCommandBuffer(cmd);
            VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cmd};
            auto submitBox=[&]{
                if(p_vkResetFences(dev,1,&fence)!=VK_SUCCESS || p_vkQueueSubmit(queue,1,&si,fence)!=VK_SUCCESS)
                    throw std::runtime_error("Box submission failed");
                if(p_vkWaitForFences(dev,1,&fence,VK_TRUE,2000000000ULL)!=VK_SUCCESS){
                    // Do not unwind device objects while an ICD still owns pending work.
                    std::cerr<<"Box fence failed"<<std::endl;
                    std::_Exit(3);
                }
            };
            submitBox();

            // Benchmark box filter kernel + readback check
            std::vector<double> gpu_ms;
            struct { uint32_t dw, dh; float bw, bh, idw, idh; } pc{DW, DH, bw, bh, 1.0f / DW, 1.0f / DH};
            for (int it = -5; it < 25; ++it) {
                p_vkResetCommandBuffer(cmd, 0); p_vkBeginCommandBuffer(cmd, &bi);
                p_vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
                p_vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &ds, 0, nullptr);
                p_vkCmdPushConstants(cmd, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
                p_vkCmdDispatch(cmd, (DW + 7) / 8, (DH + 7) / 8, 1);
                if (it == 24) {
                    img_bar(im_d, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
                    VkBufferImageCopy out_cp{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {DW, DH, 1}};
                    p_vkCmdCopyImageToBuffer(cmd, im_d, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, stg_d, 1, &out_cp);
                }
                p_vkEndCommandBuffer(cmd);
                const int64_t t0 = qpc_now();
                submitBox();
                double dt = double(qpc_now() - t0) * 1000.0 / double(hz);
                if (it >= 0 && it < 24) gpu_ms.push_back(dt);
            }
            const auto* dp_out = static_cast<const uint16_t*>(ptr_d);
            if(boxHeight) {
                // Exact area of overlap in integer units of 1/DW by 1/DH.
                double box[3]{},tap[3]{},peak[3]{},mid[3]{};
                for(uint32_t y=0;y<DH;y++) for(uint32_t x=0;x<DW;x++) {
                    uint32_t l=x*SW,t=y*SH,r=l+SW,b=t+SH;
                    double exact[3]{},four[3]{},area[3]{};
                    // Geometric model of the DX12 area path. Replace each 4x4
                    // block by its mean, then integrate the fractional edges.
                    for(uint32_t j=4*(t/(4*DH));j*DH<b;j+=4) for(uint32_t i=4*(l/(4*DW));i*DW<r;i+=4){
                        double weight=double(std::min(r,(i+4)*DW)-std::max(l,i*DW))*
                            (std::min(b,(j+4)*DH)-std::max(t,j*DH))/(SW*SH*16);
                        for(uint32_t v=0;v<4;v++) for(uint32_t u=0;u<4;u++)
                            for(int c=0;c<3;c++) area[c]+=weight*f16_to_float(sp[4*((j+v)*SW+i+u)+c]);
                    }
                    for(uint32_t j=t/DH;j*DH<b;j++) for(uint32_t i=l/DW;i*DW<r;i++){
                        double weight=double(std::min(r,(i+1)*DW)-std::max(l,i*DW))*
                            (std::min(b,(j+1)*DH)-std::max(t,j*DH))/(SW*SH);
                        for(int c=0;c<3;c++) exact[c]+=weight*f16_to_float(sp[4*(j*SW+i)+c]);
                    }
                    for(uint32_t v:{1u,3u}) for(uint32_t u:{1u,3u}){
                        uint32_t i=(4*l+u*SW)/(4*DW),j=(4*t+v*SH)/(4*DH);
                        for(int c=0;c<3;c++) four[c]+=.25*f16_to_float(sp[4*(j*SW+i)+c]);
                    }
                    for(int c=0;c<3;c++){
                        double d=std::abs(f16_to_float(dp_out[4*(y*DW+x)+c])-exact[c]);
                        if(!std::isfinite(d)) throw std::runtime_error("Nonfinite box result");
                        box[c]+=d/(DW*DH);
                        tap[c]+=std::abs(four[c]-exact[c])/(DW*DH);
                        mid[c]+=std::abs(area[c]-exact[c])/(DW*DH);
                        peak[c]=std::max(peak[c],d);
                    }
                }
                box_res={{"dispatched",true},{"dst_size",{DW,DH}},{"box_size",{bw,bh}},
                         {"box_mae",box},{"area_model_mae",mid},{"four_tap_mae",tap},{"box_max",peak},{"timing_ms",stats_ms(gpu_ms)}};
            } else {
            double max_err = 0.0, sum_err = 0.0;
            size_t cnt = 0, nonfinite = 0;
            for (uint32_t y = 4; y < DH - 4; ++y) {
                for (uint32_t x = 4; x < DW - 4; ++x) {
                    size_t k = (size_t(y) * DW + x) * 4;
                    float r = f16_to_float(dp_out[k + 0]), g = f16_to_float(dp_out[k + 1]), b = f16_to_float(dp_out[k + 2]);
                    if (!std::isfinite(r) || !std::isfinite(g) || !std::isfinite(b)) { ++nonfinite; continue; }
                    float er = (float(x) + 0.5f) / float(DW) * 0.8f + 0.1f;
                    float eg = (float(y) + 0.5f) / float(DH) * 0.6f + 0.2f;
                    double d = std::max(std::abs(double(r) - er), std::abs(double(g) - eg));
                    max_err = std::max(max_err, d);
                    sum_err += d;
                    ++cnt;
                }
            }
            box_res = {
                {"dispatched", true},
                {"pipeline_vk_result", 0},
                {"src_size", {SW, SH}},
                {"dst_size", {DW, DH}},
                {"nonfinite", nonfinite},
                {"max_abs_err_ramp", max_err},
                {"mean_abs_err_ramp", cnt ? (sum_err / cnt) : 0.0},
                {"numerically_validated", nonfinite == 0 && max_err < 0.015},
                {"timing_ms", stats_ms(gpu_ms)},
            };
            }
        } else {
            box_res = {{"dispatched", false}, {"pipeline_vk_result", int(pr)}};
        }
    }

    // 3. Dispatch real GPU textureBlockMatchSADQCOM (640x384 R8 shifted patch search vs CPU exact SAD oracle)
    Json sad_res = {{"dispatched", false}};
    if (ip1f.textureBlockMatch && bm_samp_res == VK_SUCCESS) {
        constexpr uint32_t W = 640, H = 384, BLK = 8, GW = (W - 64) / BLK, GH = (H - 64) / BLK;
        const size_t img_bytes = size_t(W) * H, out_bytes = size_t(GW) * GH * 4;
        VkImage im_t{}, im_r{}, im_sad{}; VkImageView iv_t{}, iv_r{}, iv_sad{};
        VkImageUsageFlags bm_usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_SAMPLE_BLOCK_MATCH_BIT_QCOM;
        make_img(W, H, VK_FORMAT_R8_UNORM, bm_usage, im_t, iv_t);
        make_img(W, H, VK_FORMAT_R8_UNORM, bm_usage, im_r, iv_r);
        make_img(GW, GH, VK_FORMAT_R32_SFLOAT, VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_STORAGE_BIT, im_sad, iv_sad);
        VkBuffer stg_t{}, stg_r{}, stg_o{}; void *pt = nullptr, *pr_p = nullptr, *po = nullptr;
        make_staging(img_bytes, stg_t, pt); make_staging(img_bytes, stg_r, pr_p); make_staging(out_bytes, stg_o, po);

        auto tex_val = [](int x, int y) -> uint8_t {
            uint32_t h = uint32_t(x + 256) * 0x9772af31u + uint32_t(y + 256) * 0x7e31e2afu;
            h = (h ^ (h >> 16)) * 0x45789da1u;
            return uint8_t((h >> 24) & 0xFFu);
        };
        auto* bt = static_cast<uint8_t*>(pt);
        auto* br = static_cast<uint8_t*>(pr_p);
        const int TRUE_DX = identity?0:4, TRUE_DY = identity?0:-2;
        for (int y = 0; y < int(H); ++y) {
            for (int x = 0; x < int(W); ++x) {
                bt[size_t(y) * W + x] = tex_val(x, y);
                br[size_t(y) * W + x] = tex_val(x - TRUE_DX, y - TRUE_DY);
            }
        }

        VkShaderModule sm{};
        VkShaderModuleCreateInfo smi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, sizeof(qcom_block_sad_spv), qcom_block_sad_spv};
        if(scalar) { smi.codeSize=sizeof(qcom_scalar_sad_spv); smi.pCode=qcom_scalar_sad_spv; }
        p_vkCreateShaderModule(dev, &smi, nullptr, &sm);
        undo.fns.push_back([dev, sm, p_vkDestroyShaderModule] { p_vkDestroyShaderModule(dev, sm, nullptr); });
        VkDescriptorSetLayoutBinding b[3] = {
            {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, &bm_sampler},
            {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, &bm_sampler},
            {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        };
        VkDescriptorSetLayout dsl{}; VkDescriptorSetLayoutCreateInfo dli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 3, b};
        p_vkCreateDescriptorSetLayout(dev, &dli, nullptr, &dsl);
        undo.fns.push_back([dev, dsl, p_vkDestroyDescriptorSetLayout] { p_vkDestroyDescriptorSetLayout(dev, dsl, nullptr); });
        VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0, 28};
        VkPipelineLayout pl{}; VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &dsl, 1, &pcr};
        p_vkCreatePipelineLayout(dev, &pli, nullptr, &pl);
        undo.fns.push_back([dev, pl, p_vkDestroyPipelineLayout] { p_vkDestroyPipelineLayout(dev, pl, nullptr); });
        VkPipeline pipe{}; VkComputePipelineCreateInfo cpi2{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        cpi2.layout = pl; cpi2.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, sm, "main"};
        VkResult pr = p_vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpi2, nullptr, &pipe);
        if (pr == VK_SUCCESS) {
            undo.fns.push_back([dev, pipe, p_vkDestroyPipeline] { p_vkDestroyPipeline(dev, pipe, nullptr); });
            VkDescriptorPoolSize dps[2] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1}};
            VkDescriptorPool dp{}; VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, 1, 2, dps};
            p_vkCreateDescriptorPool(dev, &dpi, nullptr, &dp);
            undo.fns.push_back([dev, dp, p_vkDestroyDescriptorPool] { p_vkDestroyDescriptorPool(dev, dp, nullptr); });
            VkDescriptorSet ds{}; VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, dp, 1, &dsl};
            p_vkAllocateDescriptorSets(dev, &dai, &ds);
            VkDescriptorImageInfo dii[3] = {
                {bm_sampler, iv_t, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                {bm_sampler, iv_r, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                {VK_NULL_HANDLE, iv_sad, VK_IMAGE_LAYOUT_GENERAL},
            };
            VkWriteDescriptorSet wds[3] = {
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &dii[0]},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 1, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &dii[1]},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &dii[2]},
            };
            p_vkUpdateDescriptorSets(dev, 3, wds, 0, nullptr);

            VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            p_vkResetCommandBuffer(cmd, 0); p_vkBeginCommandBuffer(cmd, &bi);
            img_bar(im_t, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, 0, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
            img_bar(im_r, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, 0, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
            VkBufferImageCopy bic{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {W, H, 1}};
            p_vkCmdCopyBufferToImage(cmd, stg_t, im_t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);
            p_vkCmdCopyBufferToImage(cmd, stg_r, im_r, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);
            img_bar(im_t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            img_bar(im_r, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            img_bar(im_sad, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0, 0, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
            p_vkEndCommandBuffer(cmd);
            VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cmd};
            p_vkResetFences(dev, 1, &fence); p_vkQueueSubmit(queue, 1, &si, fence); p_vkWaitForFences(dev, 1, &fence, VK_TRUE, 2000000000ULL);

            int64_t search_begin=0, search_end=0;
            auto eval_offset = [&](int ox, int oy, std::vector<float>& out_vals, std::vector<double>* timings, bool search=false) {
                struct { uint32_t gw, gh, bw, bh; int32_t ox, oy; uint32_t search; } pc{GW, GH, BLK, BLK, ox, oy, uint32_t(search)};
                int n_it = timings ? 25 : 1;
                for (int it = (timings ? -5 : 0); it < n_it; ++it) {
                    if(search && it==0) search_begin=qpc_now();
                    p_vkResetCommandBuffer(cmd, 0); p_vkBeginCommandBuffer(cmd, &bi);
                    p_vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
                    p_vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &ds, 0, nullptr);
                    p_vkCmdPushConstants(cmd, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
                    p_vkCmdDispatch(cmd, (GW + 7) / 8, (GH + 7) / 8, 1);
                    if (it == n_it - 1) {
                        img_bar(im_sad, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
                        VkBufferImageCopy out_cp{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {GW, GH, 1}};
                        p_vkCmdCopyImageToBuffer(cmd, im_sad, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, stg_o, 1, &out_cp);
                        VkMemoryBarrier2 host{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,nullptr,
                            VK_PIPELINE_STAGE_2_TRANSFER_BIT,VK_ACCESS_2_TRANSFER_WRITE_BIT,
                            VK_PIPELINE_STAGE_2_HOST_BIT,VK_ACCESS_2_HOST_READ_BIT};
                        VkDependencyInfo read{VK_STRUCTURE_TYPE_DEPENDENCY_INFO,nullptr,0,1,&host};
                        p_vkCmdPipelineBarrier2(cmd,&read);
                        img_bar(im_sad, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
                    }
                    p_vkEndCommandBuffer(cmd);
                    const int64_t t0 = qpc_now();
                    if (p_vkResetFences(dev,1,&fence)!=VK_SUCCESS ||
                        p_vkQueueSubmit(queue,1,&si,fence)!=VK_SUCCESS ||
                        p_vkWaitForFences(dev,1,&fence,VK_TRUE,2000000000ULL)!=VK_SUCCESS)
                        throw std::runtime_error("SAD dispatch failed");
                    if (timings && it >= 0 && it < n_it - 1) {
                        const auto end=qpc_now();
                        timings->push_back(double(end-t0)*1000.0/double(hz));
                        if(search) {
                            search_end=end;
                            if(it==n_it-2 && search_end-search_begin<search_seconds*hz) ++n_it;
                        }
                    }
                }
                out_vals.assign(static_cast<const float*>(po), static_cast<const float*>(po) + size_t(GW) * GH);
                for(float v:out_vals) if(!std::isfinite(v)) throw std::runtime_error("Non-finite SAD result");
            };

            std::vector<float> zero_sad, match_sad, cand_sad;
            std::vector<double> sad_ms;
            eval_offset(0, 0, zero_sad, nullptr);
            eval_offset(TRUE_DX, TRUE_DY, match_sad, &sad_ms);

            std::vector<double> search_ms;
            eval_offset(0,0,cand_sad,&search_ms,true);
            const int code=(TRUE_DY+4)*9+TRUE_DX+4;
            const auto misses=std::count_if(cand_sad.begin(),cand_sad.end(),[&](float v){return v!=code;});
            Json histogram=Json::object();
            for(float v:cand_sad) {
                auto key=std::to_string(int(v));
                histogram[key]=histogram.value(key,0)+1;
            }
            Json candidate_means = Json::object();
            double best_mean = 1e30;
            std::string best_key;
            for (auto [cx, cy] : std::vector<std::pair<int, int>>{
                     {0, 0}, {TRUE_DX, TRUE_DY}, {-TRUE_DX, -TRUE_DY}, {TRUE_DX - 1, TRUE_DY},
                     {TRUE_DX + 1, TRUE_DY}, {TRUE_DX, TRUE_DY - 1}, {TRUE_DX, TRUE_DY + 1}, {1, 0}, {0, 1}}) {
                eval_offset(cx, cy, cand_sad, nullptr);
                double sum = 0.0;
                for (float v : cand_sad) sum += double(v);
                double m = sum / double(GW * GH);
                std::string k = std::to_string(cx) + "," + std::to_string(cy);
                candidate_means[k] = m;
                if (m < best_mean) { best_mean = m; best_key = k; }
            }

            double max_match_sad = 0.0, max_zero_diff = 0.0, mean_zero_gpu = 0.0;
            for (uint32_t gy = 0; gy < GH; ++gy) {
                for (uint32_t gx = 0; gx < GW; ++gx) {
                    size_t idx = size_t(gy) * GW + gx;
                    max_match_sad = std::max(max_match_sad, double(std::abs(match_sad[idx])));
                    double cpu_sad_norm = 0.0;
                    for (uint32_t by = 0; by < BLK; ++by) {
                        for (uint32_t bx = 0; bx < BLK; ++bx) {
                            uint32_t y = gy * BLK + 16 + by, x = gx * BLK + 16 + bx;
                            cpu_sad_norm += std::abs(double(bt[size_t(y) * W + x]) - double(br[size_t(y) * W + x])) / 255.0;
                        }
                    }
                    // QCOM SAD can return normalized [0, 64] or [0, 1] depending on normalization; detect scale from ratio
                    mean_zero_gpu += zero_sad[idx];
                    (void)cpu_sad_norm;
                }
            }
            mean_zero_gpu /= double(GW * GH);
            double cpu_zero_mean = 0.0;
            for (uint32_t gy = 0; gy < GH; ++gy) {
                for (uint32_t gx = 0; gx < GW; ++gx) {
                    double s = 0.0;
                    for (uint32_t by = 0; by < BLK; ++by) {
                        for (uint32_t bx = 0; bx < BLK; ++bx) {
                            uint32_t y = gy * BLK + 16 + by, x = gx * BLK + 16 + bx;
                            s += std::abs(double(bt[size_t(y) * W + x]) - double(br[size_t(y) * W + x])) / 255.0;
                        }
                    }
                    cpu_zero_mean += s;
                }
            }
            cpu_zero_mean /= double(GW * GH);
            double scale_ratio = cpu_zero_mean > 0 ? (mean_zero_gpu / cpu_zero_mean) : 1.0;
            for (uint32_t gy = 0; gy < GH; ++gy) {
                for (uint32_t gx = 0; gx < GW; ++gx) {
                    size_t idx = size_t(gy) * GW + gx;
                    double s = 0.0;
                    for (uint32_t by = 0; by < BLK; ++by) {
                        for (uint32_t bx = 0; bx < BLK; ++bx) {
                            uint32_t y = gy * BLK + 16 + by, x = gx * BLK + 16 + bx;
                            s += std::abs(double(bt[size_t(y) * W + x]) - double(br[size_t(y) * W + x])) / 255.0;
                        }
                    }
                    double cpu_scaled = (std::abs(scale_ratio - (1.0 / 64.0)) < 0.01) ? (s / 64.0) : s;
                    max_zero_diff = std::max(max_zero_diff, std::abs(double(zero_sad[idx]) - cpu_scaled));
                }
            }
            sad_res = {
                {"dispatched", true},
                {"pipeline_vk_result", 0},
                {"image_size", {W, H}},
                {"grid_size", {GW, GH}},
                {"block_size", {BLK, BLK}},
                {"method",scalar?"texelFetch":"textureBlockMatchSADQCOM"},
                {"search_seconds",double(search_end-search_begin)/hz},
                {"search_candidates",81},{"wrong_blocks",misses},{"winner_counts",histogram},{"search_ms",stats_ms(search_ms)},
                {"true_shift", {TRUE_DX, TRUE_DY}},
                {"argmin_shift", best_key},
                {"argmin_mean_sad", best_mean},
                {"candidate_means", candidate_means},
                {"sample0_zero_gpu_vs_cpu", {zero_sad[0], cpu_zero_mean}},
                {"matched_shift_max_sad", max_match_sad},
                {"zero_shift_mean_gpu_sad", mean_zero_gpu},
                {"zero_shift_mean_cpu_sad_sum", cpu_zero_mean},
                {"observed_scale_ratio_gpu_over_cpu", scale_ratio},
                {"oracle_max_abs_err_after_scale", max_zero_diff},
                {"numerically_validated", misses==0 && max_match_sad < 1e-4 && max_zero_diff < 0.05},
                {"timing_ms", stats_ms(sad_ms)},
            };
        } else {
            sad_res = {{"dispatched", false}, {"pipeline_vk_result", int(pr)}};
        }
    }

    Json out = {
        {"schema", 1},
        {"adapter", prop2.properties.deviceName},
        {"driver_version", prop2.properties.driverVersion},
        {"features", {
            {"texture_sample_weighted", bool(ip1f.textureSampleWeighted)},
            {"texture_box_filter", bool(ip1f.textureBoxFilter)},
            {"texture_block_match", bool(ip1f.textureBlockMatch)},
            {"texture_block_match2", bool(ip2f.textureBlockMatch2)},
            {"image_gather_linear", bool(ip3f.imageGatherLinear)},
            {"image_gather_extended_modes", bool(ip3f.imageGatherExtendedModes)},
            {"block_match_extended_clamp_to_edge", bool(ip3f.blockMatchExtendedClampToEdge)},
        }},
        {"properties", {
            {"max_weight_filter_phases", ip1p.maxWeightFilterPhases},
            {"max_weight_filter_dimension", {ip1p.maxWeightFilterDimension.width, ip1p.maxWeightFilterDimension.height}},
            {"max_block_match_region", {ip1p.maxBlockMatchRegion.width, ip1p.maxBlockMatchRegion.height}},
            {"max_box_filter_block_size", {ip1p.maxBoxFilterBlockSize.width, ip1p.maxBoxFilterBlockSize.height}},
            {"max_block_match_window", {ip2p.maxBlockMatchWindow.width, ip2p.maxBlockMatchWindow.height}},
        }},
        {"formats", {
            {"R8_UNORM", fmt_bits(VK_FORMAT_R8_UNORM)},
            {"R16G16B16A16_SFLOAT", fmt_bits(VK_FORMAT_R16G16B16A16_SFLOAT)},
        }},
        {"samplers", {
            {"box_filter_vk_result", int(box_samp_res)},
            {"block_match_vk_result", int(bm_samp_res)},
            {"block_match_window_vk_result", int(win_samp_res)},
        }},
        {"box_filter", box_res},
        {"block_match_sad", sad_res},
        {"live_qualified", false},
    };
    const std::string txt = out.dump(2) + "\n";
    if (!out_path.empty()) { std::ofstream f(out_path, std::ios::binary | std::ios::trunc); f << txt; }
    std::cout << txt;
#endif
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << "\n";
    return 1;
}
