// Offscreen capability, parity, and latency probe for Vulkan 1.4 / VK_EXT_host_image_copy
// readback (vkCopyImageToMemory) on WGC-identical D3D11 R16G16B16A16_FLOAT surfaces
// and local OPTIMAL images, plus ARM64 NEON perceptual box downsampling (320x192 & 384x224).
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define VK_NO_PROTOTYPES
#define VK_USE_PLATFORM_WIN32_KHR

#include <windows.h>
#include <d3d11_4.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <vulkan/vulkan.h>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include "hdr_pipeline.hpp"
#include "json.hpp"
#include "vk_priority_audit.hpp"

using Json = nlohmann::json;
using Microsoft::WRL::ComPtr;

namespace {

constexpr uint32_t kWidth = 2880;
constexpr uint32_t kHeight = 1800;

int64_t qpc_now() {
    LARGE_INTEGER t{};
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

int64_t qpc_hz() {
    LARGE_INTEGER f{};
    QueryPerformanceFrequency(&f);
    return f.QuadPart;
}

void hr_check(HRESULT hr, const char* what) {
    if (FAILED(hr)) {
        char buf[96];
        std::snprintf(buf, sizeof(buf), "%s failed (0x%08lx)", what, static_cast<unsigned long>(hr));
        throw std::runtime_error(buf);
    }
}

Json stats_ms(std::vector<double> vals) {
    if (vals.empty()) return {{"n", 0}};
    std::sort(vals.begin(), vals.end());
    double sum = 0.0;
    for (double v : vals) sum += v;
    auto pct = [&](double p) {
        size_t idx = std::min(vals.size() - 1, size_t(std::ceil(p * double(vals.size()))) - 1);
        return vals[idx];
    };
    return {
        {"n", vals.size()},
        {"mean", sum / double(vals.size())},
        {"p50", pct(0.50)},
        {"p95", pct(0.95)},
        {"p99", pct(0.99)},
        {"max", vals.back()},
    };
}

const char* image_layout_name(VkImageLayout l) {
    switch (int(l)) {
        case VK_IMAGE_LAYOUT_UNDEFINED: return "UNDEFINED";
        case VK_IMAGE_LAYOUT_GENERAL: return "GENERAL";
        case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL: return "COLOR_ATTACHMENT_OPTIMAL";
        case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL: return "TRANSFER_SRC_OPTIMAL";
        case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL: return "TRANSFER_DST_OPTIMAL";
        case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL: return "SHADER_READ_ONLY_OPTIMAL";
        case VK_IMAGE_LAYOUT_PRESENT_SRC_KHR: return "PRESENT_SRC_KHR";
        default: return "OTHER";
    }
}

struct AlignedBuf {
    void* ptr = nullptr;
    size_t size = 0;
    explicit AlignedBuf(size_t bytes, size_t align = 64) {
        size = (bytes + align - 1) & ~(align - 1);
        ptr = _aligned_malloc(size, align);
        if (!ptr) throw std::bad_alloc();
        std::memset(ptr, 0, size);
    }
    ~AlignedBuf() {
        if (ptr) _aligned_free(ptr);
    }
    AlignedBuf(const AlignedBuf&) = delete;
    AlignedBuf& operator=(const AlignedBuf&) = delete;
    uint16_t* u16() { return static_cast<uint16_t*>(ptr); }
    const uint16_t* u16() const { return static_cast<const uint16_t*>(ptr); }
    uint8_t* u8() { return static_cast<uint8_t*>(ptr); }
    const uint8_t* u8() const { return static_cast<const uint8_t*>(ptr); }
};

struct BoxGridMap {
    int src_w = 0, src_h = 0;
    int gw = 0, gh = 0;
    std::vector<int> gx_off0, gx_off1, gy_y0, gy_y1;

    static BoxGridMap make(int sw, int sh, int grid_w, int grid_h) {
        BoxGridMap m;
        m.src_w = sw; m.src_h = sh; m.gw = grid_w; m.gh = grid_h;
        m.gx_off0.resize(grid_w);
        m.gx_off1.resize(grid_w);
        for (int gx = 0; gx < grid_w; ++gx) {
            const double fx0 = (double(gx) + 0.25) * double(sw) / double(grid_w) - 0.5;
            const double fx1 = (double(gx) + 0.75) * double(sw) / double(grid_w) - 0.5;
            const int x0 = std::clamp(int(std::llround(fx0)), 0, sw - 1);
            const int x1 = std::clamp(int(std::llround(fx1)), 0, sw - 1);
            m.gx_off0[gx] = x0 * 4;
            m.gx_off1[gx] = x1 * 4;
        }
        m.gy_y0.resize(grid_h);
        m.gy_y1.resize(grid_h);
        for (int gy = 0; gy < grid_h; ++gy) {
            const double fy0 = (double(gy) + 0.25) * double(sh) / double(grid_h) - 0.5;
            const double fy1 = (double(gy) + 0.75) * double(sh) / double(grid_h) - 0.5;
            m.gy_y0[gy] = std::clamp(int(std::llround(fy0)), 0, sh - 1);
            m.gy_y1[gy] = std::clamp(int(std::llround(fy1)), 0, sh - 1);
        }
        return m;
    }

    void run_rgba16f(const uint8_t* src_f16, size_t src_pitch, float inv_white, std::vector<float>& dst) const {
        dst.resize(size_t(gw) * size_t(gh) * 3);
        const float iw = std::max(1e-4f, inv_white);
#if defined(__aarch64__)
        const float16x4_t v_q25 = vdup_n_f16((__fp16)0.25f);
        const float16x8_t v_iw = vdupq_n_f16((__fp16)iw);
#endif
        for (int y = 0; y < gh; ++y) {
            const __fp16* r0 = reinterpret_cast<const __fp16*>(src_f16 + size_t(gy_y0[y]) * src_pitch);
            const __fp16* r1 = reinterpret_cast<const __fp16*>(src_f16 + size_t(gy_y1[y]) * src_pitch);
            float* out = dst.data() + size_t(y) * size_t(gw) * 3;
            int x = 0;
#if defined(__aarch64__)
            for (; x + 8 <= gw; x += 8) {
                alignas(16) __fp16 avg8[32];
                for (int k = 0; k < 8; ++k) {
                    const int o0 = gx_off0[x + k];
                    const int o1 = gx_off1[x + k];
                    const float16x4_t s = vmul_f16(
                        vadd_f16(vadd_f16(vld1_f16(r0 + o0), vld1_f16(r0 + o1)),
                                 vadd_f16(vld1_f16(r1 + o0), vld1_f16(r1 + o1))),
                        v_q25);
                    vst1_f16(avg8 + k * 4, s);
                }
                const float16x8x4_t q = vld4q_f16(avg8);
                const float16x8_t pr = hexen_hdr::scrgb_to_perceptual_01_f16(q.val[0], v_iw);
                const float16x8_t pg = hexen_hdr::scrgb_to_perceptual_01_f16(q.val[1], v_iw);
                const float16x8_t pb = hexen_hdr::scrgb_to_perceptual_01_f16(q.val[2], v_iw);
                const float32x4x3_t lo = {{
                    vcvt_f32_f16(vget_low_f16(pr)),
                    vcvt_f32_f16(vget_low_f16(pg)),
                    vcvt_f32_f16(vget_low_f16(pb)),
                }};
                const float32x4x3_t hi = {{
                    vcvt_f32_f16(vget_high_f16(pr)),
                    vcvt_f32_f16(vget_high_f16(pg)),
                    vcvt_f32_f16(vget_high_f16(pb)),
                }};
                vst3q_f32(out + (x + 0) * 3, lo);
                vst3q_f32(out + (x + 4) * 3, hi);
            }
#endif
            for (; x < gw; ++x) {
                const int o0 = gx_off0[x], o1 = gx_off1[x];
                const float lr = 0.25f * (float(r0[o0 + 0]) + float(r0[o1 + 0]) + float(r1[o0 + 0]) + float(r1[o1 + 0]));
                const float lg = 0.25f * (float(r0[o0 + 1]) + float(r0[o1 + 1]) + float(r1[o0 + 1]) + float(r1[o1 + 1]));
                const float lb = 0.25f * (float(r0[o0 + 2]) + float(r0[o1 + 2]) + float(r1[o0 + 2]) + float(r1[o1 + 2]));
                out[x * 3 + 0] = hexen_hdr::scrgb_to_perceptual_01(lr, iw);
                out[x * 3 + 1] = hexen_hdr::scrgb_to_perceptual_01(lg, iw);
                out[x * 3 + 2] = hexen_hdr::scrgb_to_perceptual_01(lb, iw);
            }
        }
    }
};

struct Undo {
    std::vector<std::function<void()>> fns;
    Undo() = default;
    Undo(const Undo&) = delete;
    Undo& operator=(const Undo&) = delete;
    ~Undo() { while (!fns.empty()) { fns.back()(); fns.pop_back(); } }
};

} // namespace

int main(int argc, char** argv) try {
    int iters = 60;
    int warmup = 8;
    std::string out_path;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--iters" && i + 1 < argc) iters = std::clamp(std::atoi(argv[++i]), 5, 500);
        else if (a == "--warmup" && i + 1 < argc) warmup = std::clamp(std::atoi(argv[++i]), 1, 50);
        else if (a == "--out" && i + 1 < argc) out_path = argv[++i];
        else throw std::runtime_error("Unknown arg: " + a);
    }

    const int64_t hz = qpc_hz();
    Undo undo;

    // 1. Create WGC-identical D3D11 R16G16B16A16_FLOAT SHARED_NTHANDLE texture & staging oracle.
    ComPtr<IDXGIFactory1> fac;
    ComPtr<IDXGIAdapter1> ad;
    DXGI_ADAPTER_DESC1 dxd{};
    hr_check(CreateDXGIFactory1(IID_PPV_ARGS(&fac)), "CreateDXGIFactory1");
    hr_check(fac->EnumAdapters1(0, &ad), "EnumAdapters1");
    hr_check(ad->GetDesc1(&dxd), "GetDesc1");

    ComPtr<ID3D11Device> d3d_base;
    ComPtr<ID3D11DeviceContext> d3d_ctx_base;
    const D3D_FEATURE_LEVEL fl_req = D3D_FEATURE_LEVEL_11_1;
    hr_check(D3D11CreateDevice(ad.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, &fl_req, 1,
                               D3D11_SDK_VERSION, &d3d_base, nullptr, &d3d_ctx_base),
             "D3D11CreateDevice");
    ComPtr<ID3D11Device5> d3d5;
    ComPtr<ID3D11DeviceContext4> d3d_ctx4;
    hr_check(d3d_base.As(&d3d5), "Query ID3D11Device5");
    hr_check(d3d_ctx_base.As(&d3d_ctx4), "Query ID3D11DeviceContext4");

    D3D11_TEXTURE2D_DESC wgc_desc{};
    wgc_desc.Width = kWidth;
    wgc_desc.Height = kHeight;
    wgc_desc.MipLevels = 1;
    wgc_desc.ArraySize = 1;
    wgc_desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    wgc_desc.SampleDesc = {1, 0};
    wgc_desc.Usage = D3D11_USAGE_DEFAULT;
    wgc_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    wgc_desc.CPUAccessFlags = 0;
    wgc_desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;

    ComPtr<ID3D11Texture2D> wgc_tex;
    hr_check(d3d5->CreateTexture2D(&wgc_desc, nullptr, &wgc_tex), "Create WGC-style texture");

    D3D11_TEXTURE2D_DESC stg_desc = wgc_desc;
    stg_desc.Usage = D3D11_USAGE_STAGING;
    stg_desc.BindFlags = 0;
    stg_desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE | D3D11_CPU_ACCESS_READ;
    stg_desc.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> stg_tex;
    hr_check(d3d5->CreateTexture2D(&stg_desc, nullptr, &stg_tex), "Create staging oracle");

    const size_t row_bytes = size_t(kWidth) * 8;
    const size_t frame_bytes = row_bytes * size_t(kHeight);
    AlignedBuf oracle_buf(frame_bytes, 64);
    {
        __fp16* dst = reinterpret_cast<__fp16*>(oracle_buf.ptr);
        for (uint32_t y = 0; y < kHeight; ++y) {
            for (uint32_t x = 0; x < kWidth; ++x) {
                const size_t idx = (size_t(y) * kWidth + x) * 4;
                const float u = float(x) / float(kWidth - 1);
                const float v = float(y) / float(kHeight - 1);
                dst[idx + 0] = __fp16(0.05f + 2.5f * u + 0.25f * v);
                dst[idx + 1] = __fp16(0.10f + 1.8f * v + ((x ^ y) & 31) * 0.01f);
                dst[idx + 2] = __fp16(0.02f + 3.0f * (1.0f - u) * v);
                dst[idx + 3] = __fp16(1.0f);
            }
        }
    }
    {
        D3D11_MAPPED_SUBRESOURCE map{};
        hr_check(d3d_ctx4->Map(stg_tex.Get(), 0, D3D11_MAP_WRITE, 0, &map), "Map staging write");
        for (uint32_t y = 0; y < kHeight; ++y) {
            std::memcpy(static_cast<uint8_t*>(map.pData) + size_t(y) * map.RowPitch,
                        oracle_buf.u8() + size_t(y) * row_bytes, row_bytes);
        }
        d3d_ctx4->Unmap(stg_tex.Get(), 0);
        d3d_ctx4->CopyResource(wgc_tex.Get(), stg_tex.Get());
    }

    ComPtr<ID3D11Fence> shared_fence;
    hr_check(d3d5->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&shared_fence)), "CreateFence");
    hr_check(d3d_ctx4->Signal(shared_fence.Get(), 1), "Signal shared fence");
    d3d_ctx4->Flush();
    HANDLE fence_ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!fence_ev) throw std::runtime_error("CreateEventW failed");
    undo.fns.push_back([fence_ev] { CloseHandle(fence_ev); });
    if (shared_fence->GetCompletedValue() < 1) {
        hr_check(shared_fence->SetEventOnCompletion(1, fence_ev), "SetEventOnCompletion");
        if (WaitForSingleObject(fence_ev, 5000) != WAIT_OBJECT_0) {
            throw std::runtime_error("Timed out waiting on D3D11 fence");
        }
    }

    ComPtr<IDXGIResource1> dxgi_res;
    hr_check(wgc_tex.As(&dxgi_res), "IDXGIResource1");
    HANDLE nt_handle = nullptr;
    hr_check(dxgi_res->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ, nullptr, &nt_handle),
             "CreateSharedHandle");
    undo.fns.push_back([nt_handle] { if (nt_handle) CloseHandle(nt_handle); });

    // 2. Vulkan instance + native Qualcomm ICD
    HMODULE dll = LoadLibraryExW(L"vulkan-1.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!dll) throw std::runtime_error("vulkan-1.dll unavailable");
    auto get = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(dll, "vkGetInstanceProcAddr"));
    if (!get) throw std::runtime_error("Missing vkGetInstanceProcAddr");

    auto vkEnumVer = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(get(nullptr, "vkEnumerateInstanceVersion"));
    uint32_t loader_ver = VK_API_VERSION_1_2;
    if (vkEnumVer) vkEnumVer(&loader_ver);
    auto vkCreateInstance = reinterpret_cast<PFN_vkCreateInstance>(get(nullptr, "vkCreateInstance"));

    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "HexEnVkHostReadProbe";
    app.apiVersion = std::min(loader_ver, uint32_t(VK_API_VERSION_1_4));
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    VkInstance inst{};
    if (vkCreateInstance(&ici, nullptr, &inst) != VK_SUCCESS) {
        throw std::runtime_error("vkCreateInstance failed");
    }
    auto vkDestroyInstance = reinterpret_cast<PFN_vkDestroyInstance>(get(inst, "vkDestroyInstance"));
    undo.fns.push_back([=] { if (vkDestroyInstance) vkDestroyInstance(inst, nullptr); FreeLibrary(dll); });

    const hexen::vk_audit::SelectedDevice sel = hexen::vk_audit::select_native_qualcomm_device(
        inst, get, reinterpret_cast<const uint8_t*>(&dxd.AdapterLuid));
    const VkPhysicalDevice pd = sel.pd;

#define IFN(fn) auto p_##fn = reinterpret_cast<PFN_##fn>(get(inst, #fn)); if (!p_##fn) throw std::runtime_error(#fn)
    IFN(vkGetPhysicalDeviceProperties2);
    IFN(vkGetPhysicalDeviceFeatures2);
    IFN(vkEnumerateDeviceExtensionProperties);
    IFN(vkGetPhysicalDeviceImageFormatProperties2);
    IFN(vkGetPhysicalDeviceMemoryProperties);
    IFN(vkGetPhysicalDeviceQueueFamilyProperties);
    IFN(vkCreateDevice);
    IFN(vkGetDeviceProcAddr);
#undef IFN

    uint32_t ext_n = 0;
    p_vkEnumerateDeviceExtensionProperties(pd, nullptr, &ext_n, nullptr);
    std::vector<VkExtensionProperties> exts(ext_n);
    p_vkEnumerateDeviceExtensionProperties(pd, nullptr, &ext_n, exts.data());
    auto has_ext = [&](const char* k) {
        return std::any_of(exts.begin(), exts.end(), [&](const auto& e) { return std::strcmp(e.extensionName, k) == 0; });
    };

    VkPhysicalDeviceHostImageCopyFeatures hic_feat{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_IMAGE_COPY_FEATURES};
    VkPhysicalDeviceFeatures2 feat2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &hic_feat};
    p_vkGetPhysicalDeviceFeatures2(pd, &feat2);

    VkPhysicalDeviceHostImageCopyProperties hic_props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_IMAGE_COPY_PROPERTIES};
    VkPhysicalDeviceProperties2 prop2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &hic_props};
    p_vkGetPhysicalDeviceProperties2(pd, &prop2);
    std::vector<VkImageLayout> src_layouts(hic_props.copySrcLayoutCount);
    std::vector<VkImageLayout> dst_layouts(hic_props.copyDstLayoutCount);
    hic_props.pCopySrcLayouts = src_layouts.data();
    hic_props.pCopyDstLayouts = dst_layouts.data();
    p_vkGetPhysicalDeviceProperties2(pd, &prop2);

    Json src_layout_names = Json::array();
    bool has_general_src = false;
    for (auto l : src_layouts) {
        src_layout_names.push_back(image_layout_name(l));
        if (l == VK_IMAGE_LAYOUT_GENERAL) has_general_src = true;
    }
    Json dst_layout_names = Json::array();
    for (auto l : dst_layouts) dst_layout_names.push_back(image_layout_name(l));

    auto query_fmt = [&](bool use_ext, VkExternalMemoryHandleTypeFlagBits htype, VkImageUsageFlags usage) -> Json {
        VkPhysicalDeviceExternalImageFormatInfo ext_info{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO, nullptr, htype};
        VkPhysicalDeviceImageFormatInfo2 ifi{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2, use_ext ? &ext_info : nullptr};
        ifi.format = VK_FORMAT_R16G16B16A16_SFLOAT;
        ifi.type = VK_IMAGE_TYPE_2D;
        ifi.tiling = VK_IMAGE_TILING_OPTIMAL;
        ifi.usage = usage;

        VkExternalImageFormatProperties eprops{VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES};
        VkImageFormatProperties2 ifp{VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2, use_ext ? &eprops : nullptr};
        VkResult r = p_vkGetPhysicalDeviceImageFormatProperties2(pd, &ifi, &ifp);
        uint32_t ext_feats = use_ext ? eprops.externalMemoryProperties.externalMemoryFeatures : 0u;
        bool extent_ok = (r == VK_SUCCESS) &&
                         ifp.imageFormatProperties.maxExtent.width >= kWidth &&
                         ifp.imageFormatProperties.maxExtent.height >= kHeight;
        bool importable = !use_ext || ((ext_feats & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT) != 0);
        return {
            {"vk_result", int(r)},
            {"vk_result_name", hexen::vk_audit::vk_result_name(r)},
            {"usage", usage},
            {"supported", (r == VK_SUCCESS) && extent_ok && importable},
            {"max_extent", {ifp.imageFormatProperties.maxExtent.width, ifp.imageFormatProperties.maxExtent.height}},
            {"external_memory_features", ext_feats},
            {"importable", bool(ext_feats & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT)},
            {"dedicated_only", bool(ext_feats & VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT)},
            {"exportable", bool(ext_feats & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT)},
        };
    };

    const Json q_d3d11_sampled = query_fmt(true, VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT,
                                           VK_IMAGE_USAGE_HOST_TRANSFER_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
    const Json q_d3d11_host_only = query_fmt(true, VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT,
                                             VK_IMAGE_USAGE_HOST_TRANSFER_BIT);
    const Json q_d3d12_sampled = query_fmt(true, VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT,
                                           VK_IMAGE_USAGE_HOST_TRANSFER_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
    const Json q_local = query_fmt(false, VkExternalMemoryHandleTypeFlagBits(0),
                                   VK_IMAGE_USAGE_HOST_TRANSFER_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);

    // 3. Create Vulkan device with core 1.4 hostImageCopy (+ external_memory_win32)
    uint32_t qn = 0;
    p_vkGetPhysicalDeviceQueueFamilyProperties(pd, &qn, nullptr);
    std::vector<VkQueueFamilyProperties> qps(qn);
    p_vkGetPhysicalDeviceQueueFamilyProperties(pd, &qn, qps.data());
    uint32_t fam = 0;
    for (uint32_t i = 0; i < qn; ++i) {
        if ((qps[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) ==
            (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) {
            fam = i;
            break;
        }
    }
    float qp = 0.5f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, fam, 1, &qp};
    std::vector<const char*> req_exts;
    if (has_ext("VK_KHR_external_memory_win32")) req_exts.push_back("VK_KHR_external_memory_win32");
    if (sel.api_version < VK_API_VERSION_1_4 && has_ext("VK_EXT_host_image_copy")) {
        req_exts.push_back("VK_EXT_host_image_copy");
    }

    VkPhysicalDeviceHostImageCopyFeatures dev_hic{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_IMAGE_COPY_FEATURES};
    dev_hic.hostImageCopy = hic_feat.hostImageCopy;
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, hic_feat.hostImageCopy ? &dev_hic : nullptr};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = uint32_t(req_exts.size());
    dci.ppEnabledExtensionNames = req_exts.data();
    VkDevice dev{};
    VkResult dev_r = p_vkCreateDevice(pd, &dci, nullptr, &dev);
    if (dev_r != VK_SUCCESS) {
        throw std::runtime_error("vkCreateDevice failed: " + std::string(hexen::vk_audit::vk_result_name(dev_r)));
    }
    auto vkDestroyDevice = reinterpret_cast<PFN_vkDestroyDevice>(p_vkGetDeviceProcAddr(dev, "vkDestroyDevice"));
    undo.fns.push_back([=] { if (vkDestroyDevice) vkDestroyDevice(dev, nullptr); });

#define DFN(fn) auto d_##fn = reinterpret_cast<PFN_##fn>(p_vkGetDeviceProcAddr(dev, #fn))
    DFN(vkCreateImage);
    DFN(vkDestroyImage);
    DFN(vkGetImageMemoryRequirements);
    DFN(vkAllocateMemory);
    DFN(vkFreeMemory);
    DFN(vkBindImageMemory);
    DFN(vkGetMemoryWin32HandlePropertiesKHR);
    DFN(vkCopyMemoryToImage);
    DFN(vkCopyImageToMemory);
    DFN(vkTransitionImageLayout);
    if (!d_vkCopyImageToMemory) d_vkCopyImageToMemory = reinterpret_cast<PFN_vkCopyImageToMemory>(p_vkGetDeviceProcAddr(dev, "vkCopyImageToMemoryEXT"));
    if (!d_vkCopyMemoryToImage) d_vkCopyMemoryToImage = reinterpret_cast<PFN_vkCopyMemoryToImage>(p_vkGetDeviceProcAddr(dev, "vkCopyMemoryToImageEXT"));
    if (!d_vkTransitionImageLayout) d_vkTransitionImageLayout = reinterpret_cast<PFN_vkTransitionImageLayout>(p_vkGetDeviceProcAddr(dev, "vkTransitionImageLayoutEXT"));
#undef DFN

    VkPhysicalDeviceMemoryProperties mem_props{};
    p_vkGetPhysicalDeviceMemoryProperties(pd, &mem_props);

    const BoxGridMap map1 = BoxGridMap::make(kWidth, kHeight, 320, 192);
    const BoxGridMap map2 = BoxGridMap::make(kWidth, kHeight, 384, 224);
    std::vector<float> ds1, ds2;

    auto bench_image_readback = [&](VkImage img, VkImageLayout src_layout, const char* tag) -> Json {
        AlignedBuf read_buf(frame_bytes, 64);
        VkImageToMemoryCopy full_reg{VK_STRUCTURE_TYPE_IMAGE_TO_MEMORY_COPY};
        full_reg.pHostPointer = read_buf.ptr;
        full_reg.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        full_reg.imageExtent = {kWidth, kHeight, 1};
        VkCopyImageToMemoryInfo full_info{VK_STRUCTURE_TYPE_COPY_IMAGE_TO_MEMORY_INFO, nullptr, 0,
                                          img, src_layout, 1, &full_reg};

        // Preflight single read & exact parity check against D3D11/oracle FP16 pixels
        VkResult first_r = d_vkCopyImageToMemory(dev, &full_info);
        if (first_r != VK_SUCCESS) {
            return {
                {"label", tag},
                {"attempted", true},
                {"supported", false},
                {"vk_result", int(first_r)},
                {"vk_result_name", hexen::vk_audit::vk_result_name(first_r)},
            };
        }

        uint64_t exact_diffs = 0;
        double max_abs_diff = 0.0;
        const uint16_t* got16 = read_buf.u16();
        const uint16_t* exp16 = oracle_buf.u16();
        const __fp16* gotf = reinterpret_cast<const __fp16*>(read_buf.ptr);
        const __fp16* expf = reinterpret_cast<const __fp16*>(oracle_buf.ptr);
        const size_t total_elems = size_t(kWidth) * size_t(kHeight) * 4;
        for (size_t i = 0; i < total_elems; ++i) {
            if (got16[i] != exp16[i]) {
                ++exact_diffs;
                const double d = std::abs(double(gotf[i]) - double(expf[i]));
                if (d > max_abs_diff) max_abs_diff = d;
            }
        }

        std::vector<double> copy_ms, ds_ms, total_ms;
        copy_ms.reserve(iters); ds_ms.reserve(iters); total_ms.reserve(iters);
        for (int it = 0; it < warmup + iters; ++it) {
            const int64_t t0 = qpc_now();
            VkResult cr = d_vkCopyImageToMemory(dev, &full_info);
            if (cr != VK_SUCCESS) throw std::runtime_error("vkCopyImageToMemory loop failed");
            const int64_t t1 = qpc_now();
            map1.run_rgba16f(read_buf.u8(), row_bytes, 1.0f / 3.0f, ds1);
            map2.run_rgba16f(read_buf.u8(), row_bytes, 1.0f / 3.0f, ds2);
            const int64_t t2 = qpc_now();
            if (it >= warmup) {
                copy_ms.push_back(double(t1 - t0) * 1000.0 / double(hz));
                ds_ms.push_back(double(t2 - t1) * 1000.0 / double(hz));
                total_ms.push_back(double(t2 - t0) * 1000.0 / double(hz));
            }
        }

        // Sparse 224-row multi-region subregion probe (5.16 MiB instead of 41.5 MiB)
        constexpr uint32_t kSparseRows = 224;
        AlignedBuf sparse_buf(row_bytes * kSparseRows, 64);
        std::vector<VkImageToMemoryCopy> s_regs(kSparseRows);
        std::vector<uint32_t> row_ids(kSparseRows);
        for (uint32_t r = 0; r < kSparseRows; ++r) {
            const uint32_t src_y = (r * kHeight) / kSparseRows;
            row_ids[r] = src_y;
            s_regs[r] = {VK_STRUCTURE_TYPE_IMAGE_TO_MEMORY_COPY};
            s_regs[r].pHostPointer = sparse_buf.u8() + size_t(r) * row_bytes;
            s_regs[r].imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            s_regs[r].imageOffset = {0, int32_t(src_y), 0};
            s_regs[r].imageExtent = {kWidth, 1, 1};
        }
        VkCopyImageToMemoryInfo sparse_info{VK_STRUCTURE_TYPE_COPY_IMAGE_TO_MEMORY_INFO, nullptr, 0,
                                            img, src_layout, kSparseRows, s_regs.data()};
        uint64_t sparse_diffs = 0;
        VkResult sp_r = d_vkCopyImageToMemory(dev, &sparse_info);
        std::vector<double> sparse_ms;
        if (sp_r == VK_SUCCESS) {
            for (uint32_t r = 0; r < kSparseRows; ++r) {
                const uint16_t* gp = sparse_buf.u16() + size_t(r) * kWidth * 4;
                const uint16_t* ep = oracle_buf.u16() + size_t(row_ids[r]) * kWidth * 4;
                for (uint32_t k = 0; k < kWidth * 4; ++k) {
                    if (gp[k] != ep[k]) ++sparse_diffs;
                }
            }
            sparse_ms.reserve(iters);
            for (int it = 0; it < warmup + iters; ++it) {
                const int64_t t0 = qpc_now();
                VkResult cr = d_vkCopyImageToMemory(dev, &sparse_info);
                if (cr != VK_SUCCESS) throw std::runtime_error("sparse vkCopyImageToMemory failed");
                const int64_t t1 = qpc_now();
                if (it >= warmup) sparse_ms.push_back(double(t1 - t0) * 1000.0 / double(hz));
            }
        }

        return {
            {"label", tag},
            {"attempted", true},
            {"supported", true},
            {"vk_result", 0},
            {"vk_result_name", "VK_SUCCESS"},
            {"layout_used", image_layout_name(src_layout)},
            {"frame_bytes", frame_bytes},
            {"exact_parity_diffs", exact_diffs},
            {"max_abs_diff", max_abs_diff},
            {"copy_ms", stats_ms(copy_ms)},
            {"downsample_ms", stats_ms(ds_ms)},
            {"total_ms", stats_ms(total_ms)},
            {"approximate_subregion_probe", true},
            {"sparse_224row_bytes", row_bytes * kSparseRows},
            {"sparse_vk_result_name", hexen::vk_audit::vk_result_name(sp_r)},
            {"sparse_parity_diffs", sparse_diffs},
            {"sparse_copy_ms", stats_ms(sparse_ms)},
        };
    };

    // 4. Local (non-external) OPTIMAL control benchmark
    Json local_bench = {{"attempted", false}, {"supported", false}};
    if (hic_feat.hostImageCopy && d_vkCopyImageToMemory && d_vkCopyMemoryToImage &&
        d_vkTransitionImageLayout && d_vkGetImageMemoryRequirements) {
        VkImage limg{};
        VkDeviceMemory lmem{};
        Undo lguard;
        lguard.fns.push_back([&] {
            if (limg) d_vkDestroyImage(dev, limg, nullptr);
            if (lmem) d_vkFreeMemory(dev, lmem, nullptr);
        });
        VkImageCreateInfo li{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        li.imageType = VK_IMAGE_TYPE_2D;
        li.format = VK_FORMAT_R16G16B16A16_SFLOAT;
        li.extent = {kWidth, kHeight, 1};
        li.mipLevels = 1; li.arrayLayers = 1;
        li.samples = VK_SAMPLE_COUNT_1_BIT;
        li.tiling = VK_IMAGE_TILING_OPTIMAL;
        li.usage = VK_IMAGE_USAGE_HOST_TRANSFER_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        VkResult r = d_vkCreateImage(dev, &li, nullptr, &limg);
        if (r == VK_SUCCESS) {
            VkMemoryRequirements mr{};
            d_vkGetImageMemoryRequirements(dev, limg, &mr);
            uint32_t mti = UINT32_MAX;
            for (uint32_t i = 0; i < mem_props.memoryTypeCount; ++i) {
                if ((mr.memoryTypeBits & (1u << i)) &&
                    (mem_props.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
                    mti = i; break;
                }
            }
            if (mti == UINT32_MAX && mr.memoryTypeBits) mti = uint32_t(__builtin_ctz(mr.memoryTypeBits));
            VkMemoryDedicatedAllocateInfo dai{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, nullptr, limg};
            VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &dai, mr.size, mti};
            r = d_vkAllocateMemory(dev, &mai, nullptr, &lmem);
            if (r == VK_SUCCESS) r = d_vkBindImageMemory(dev, limg, lmem, 0);
            if (r == VK_SUCCESS) {
                VkHostImageLayoutTransitionInfo ti{VK_STRUCTURE_TYPE_HOST_IMAGE_LAYOUT_TRANSITION_INFO};
                ti.image = limg;
                ti.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
                ti.newLayout = VK_IMAGE_LAYOUT_GENERAL;
                ti.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                r = d_vkTransitionImageLayout(dev, 1, &ti);
                if (r == VK_SUCCESS) {
                    VkMemoryToImageCopy m2i{VK_STRUCTURE_TYPE_MEMORY_TO_IMAGE_COPY};
                    m2i.pHostPointer = oracle_buf.ptr;
                    m2i.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                    m2i.imageExtent = {kWidth, kHeight, 1};
                    VkCopyMemoryToImageInfo cmi{VK_STRUCTURE_TYPE_COPY_MEMORY_TO_IMAGE_INFO, nullptr, 0,
                                                  limg, VK_IMAGE_LAYOUT_GENERAL, 1, &m2i};
                    r = d_vkCopyMemoryToImage(dev, &cmi);
                }
                if (r == VK_SUCCESS) {
                    local_bench = bench_image_readback(limg, VK_IMAGE_LAYOUT_GENERAL, "local_optimal");
                } else {
                    local_bench = {{"attempted", true}, {"supported", false}, {"failure_stage", "host_upload_init"},
                                   {"vk_result", int(r)}, {"vk_result_name", hexen::vk_audit::vk_result_name(r)}};
                }
            }
        } else {
            local_bench = {{"attempted", true}, {"supported", false}, {"failure_stage", "vkCreateImage"},
                           {"vk_result", int(r)}, {"vk_result_name", hexen::vk_audit::vk_result_name(r)}};
        }
    }

    // 5. External D3D11 WGC-style NT-handle HOST_TRANSFER_BIT import attempt
    Json d3d11_bench = {
        {"attempted", false},
        {"supported", false},
        {"failure_stage", "format_query_rejected"},
        {"exact_parity_diffs", nullptr},
    };
    const bool query_any_ok = q_d3d11_sampled["supported"].get<bool>() || q_d3d11_host_only["supported"].get<bool>();
    const VkImageUsageFlags ext_usage = q_d3d11_sampled["supported"].get<bool>()
        ? (VK_IMAGE_USAGE_HOST_TRANSFER_BIT | VK_IMAGE_USAGE_SAMPLED_BIT)
        : (q_d3d11_host_only["supported"].get<bool>() ? VK_IMAGE_USAGE_HOST_TRANSFER_BIT
                                                       : (VK_IMAGE_USAGE_HOST_TRANSFER_BIT | VK_IMAGE_USAGE_SAMPLED_BIT));
    if (hic_feat.hostImageCopy && d_vkCopyImageToMemory && d_vkGetImageMemoryRequirements &&
        d_vkGetMemoryWin32HandlePropertiesKHR) {
        VkImage ximg{};
        VkDeviceMemory xmem{};
        Undo xguard;
        xguard.fns.push_back([&] {
            if (ximg) d_vkDestroyImage(dev, ximg, nullptr);
            if (xmem) d_vkFreeMemory(dev, xmem, nullptr);
        });
        VkExternalMemoryImageCreateInfo emi{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO, nullptr,
                                            VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT};
        VkImageCreateInfo xi{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, &emi};
        xi.imageType = VK_IMAGE_TYPE_2D;
        xi.format = VK_FORMAT_R16G16B16A16_SFLOAT;
        xi.extent = {kWidth, kHeight, 1};
        xi.mipLevels = 1; xi.arrayLayers = 1;
        xi.samples = VK_SAMPLE_COUNT_1_BIT;
        xi.tiling = VK_IMAGE_TILING_OPTIMAL;
        xi.usage = ext_usage;
        VkResult r = d_vkCreateImage(dev, &xi, nullptr, &ximg);
        std::string fail_stage = "vkCreateImage";
        if (r == VK_SUCCESS) {
            VkMemoryRequirements req{};
            d_vkGetImageMemoryRequirements(dev, ximg, &req);
            VkMemoryWin32HandlePropertiesKHR hprop{VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR};
            fail_stage = "vkGetMemoryWin32HandlePropertiesKHR";
            r = d_vkGetMemoryWin32HandlePropertiesKHR(dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT,
                                                      nt_handle, &hprop);
            if (r == VK_SUCCESS) {
                const uint32_t mask = req.memoryTypeBits & hprop.memoryTypeBits;
                if (!mask) {
                    r = VK_ERROR_FEATURE_NOT_PRESENT;
                    fail_stage = "no_compatible_external_memory_type";
                } else {
                    VkMemoryDedicatedAllocateInfo dai{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, nullptr, ximg};
                    VkImportMemoryWin32HandleInfoKHR imp{VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR, &dai,
                                                         VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT, nt_handle};
                    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &imp, req.size,
                                             uint32_t(__builtin_ctz(mask))};
                    fail_stage = "vkAllocateMemory";
                    r = d_vkAllocateMemory(dev, &mai, nullptr, &xmem);
                    if (r == VK_SUCCESS) {
                        fail_stage = "vkBindImageMemory";
                        r = d_vkBindImageMemory(dev, ximg, xmem, 0);
                    }
                }
            }
        }
        if (r == VK_SUCCESS) {
            d3d11_bench = bench_image_readback(ximg, VK_IMAGE_LAYOUT_GENERAL, "d3d11_wgc_external");
            d3d11_bench["format_query_accepted"] = query_any_ok;
            d3d11_bench["usage_tested"] = ext_usage;
        } else {
            d3d11_bench = {
                {"attempted", true},
                {"supported", false},
                {"format_query_accepted", query_any_ok},
                {"usage_tested", ext_usage},
                {"failure_stage", fail_stage},
                {"vk_result", int(r)},
                {"vk_result_name", hexen::vk_audit::vk_result_name(r)},
                {"exact_parity_diffs", nullptr},
            };
        }
    }

    const bool d3d11_ok = d3d11_bench["supported"].get<bool>() &&
                          d3d11_bench["exact_parity_diffs"].is_number() &&
                          d3d11_bench["exact_parity_diffs"].get<uint64_t>() == 0;

    Json out = {
        {"probe", "vulkan_host_read_probe"},
        {"width", kWidth},
        {"height", kHeight},
        {"iters", iters},
        {"warmup", warmup},
        {"installable", false},
        {"vk_icd", sel.icd_json},
        {"host_image_copy", {
            {"feature_supported", bool(hic_feat.hostImageCopy)},
            {"identical_memory_type_requirements", bool(hic_props.identicalMemoryTypeRequirements)},
            {"has_general_copy_src_layout", has_general_src},
            {"copy_src_layouts", src_layout_names},
            {"copy_dst_layouts", dst_layout_names},
        }},
        {"image_format_queries", {
            {"d3d11_sampled_host_transfer", q_d3d11_sampled},
            {"d3d11_host_transfer_only", q_d3d11_host_only},
            {"d3d12_sampled_host_transfer", q_d3d12_sampled},
            {"local_sampled_host_transfer", q_local},
        }},
        {"local_optimal_benchmark", local_bench},
        {"d3d11_external_benchmark", d3d11_bench},
        {"d3d11_external_host_transfer", d3d11_ok},
    };

    const std::string dump = out.dump(2) + "\n";
    if (!out_path.empty()) {
        std::ofstream f(out_path, std::ios::binary | std::ios::trunc);
        f << dump;
    }
    std::cout << dump;
    return 0;
} catch (const std::exception& e) {
    Json err = {{"probe", "vulkan_host_read_probe"}, {"error", e.what()}, {"installable", false}};
    std::cerr << err.dump(2) << "\n";
    return 1;
}
