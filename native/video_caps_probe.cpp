// Read-only video, adapter preemption, queue priority, and presentation capability check. No capture or display.
#define NOMINMAX
#include <windows.h>
#include <wrl/client.h>
#include <d3d11.h>
#include <d3d12.h>
#include <d3d12video.h>
#include <dxgi1_6.h>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <iostream>
#include <string>
#include <vector>
#include "json.hpp"
#include "d3d12_dyn_priority.hpp"

using Json = nlohmann::json;
using Microsoft::WRL::ComPtr;

namespace {

std::string wide_to_utf8(const wchar_t* ws) {
    if (!ws || !ws[0]) return {};
    int need = WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
    if (need <= 1) return {};
    std::string out(size_t(need - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws, -1, out.data(), need, nullptr, nullptr);
    return out;
}

const char* gfx_preemption_name(int v) {
    switch (v) {
        case DXGI_GRAPHICS_PREEMPTION_DMA_BUFFER_BOUNDARY:  return "DMA_BUFFER_BOUNDARY";
        case DXGI_GRAPHICS_PREEMPTION_PRIMITIVE_BOUNDARY:   return "PRIMITIVE_BOUNDARY";
        case DXGI_GRAPHICS_PREEMPTION_TRIANGLE_BOUNDARY:    return "TRIANGLE_BOUNDARY";
        case DXGI_GRAPHICS_PREEMPTION_PIXEL_BOUNDARY:       return "PIXEL_BOUNDARY";
        case DXGI_GRAPHICS_PREEMPTION_INSTRUCTION_BOUNDARY: return "INSTRUCTION_BOUNDARY";
        default: return "UNKNOWN";
    }
}

const char* compute_preemption_name(int v) {
    switch (v) {
        case DXGI_COMPUTE_PREEMPTION_DMA_BUFFER_BOUNDARY:   return "DMA_BUFFER_BOUNDARY";
        case DXGI_COMPUTE_PREEMPTION_DISPATCH_BOUNDARY:     return "DISPATCH_BOUNDARY";
        case DXGI_COMPUTE_PREEMPTION_THREAD_GROUP_BOUNDARY: return "THREAD_GROUP_BOUNDARY";
        case DXGI_COMPUTE_PREEMPTION_THREAD_BOUNDARY:       return "THREAD_BOUNDARY";
        case DXGI_COMPUTE_PREEMPTION_INSTRUCTION_BOUNDARY:  return "INSTRUCTION_BOUNDARY";
        default: return "UNKNOWN";
    }
}

const char* queue_type_name(D3D12_COMMAND_LIST_TYPE t) {
    switch (t) {
        case D3D12_COMMAND_LIST_TYPE_DIRECT:  return "DIRECT";
        case D3D12_COMMAND_LIST_TYPE_COMPUTE: return "COMPUTE";
        case D3D12_COMMAND_LIST_TYPE_COPY:    return "COPY";
        default: return "OTHER";
    }
}

const char* d3d12_priority_name(INT p) {
    switch (p) {
        case D3D12_COMMAND_QUEUE_PRIORITY_NORMAL: return "NORMAL";
        case D3D12_COMMAND_QUEUE_PRIORITY_HIGH:   return "HIGH";
        default: return "OTHER";
    }
}

std::string hex_hr(HRESULT hr) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "0x%08lx", static_cast<unsigned long>(hr));
    return buf;
}

} // namespace

int main(int argc, char** argv) {
    bool json_mode = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--json") == 0) json_mode = true;
    }

    Json doc = Json::object();
    const int f_neon = IsProcessorFeaturePresent(PF_ARM_NEON_INSTRUCTIONS_AVAILABLE);
    const int f_fp16 = IsProcessorFeaturePresent(PF_ARM_V82_FP16_INSTRUCTIONS_AVAILABLE);
    const int f_dp   = IsProcessorFeaturePresent(PF_ARM_V82_DP_INSTRUCTIONS_AVAILABLE);
    const int f_i8mm = IsProcessorFeaturePresent(PF_ARM_V82_I8MM_INSTRUCTIONS_AVAILABLE);
    const int f_sve  = IsProcessorFeaturePresent(PF_ARM_SVE_INSTRUCTIONS_AVAILABLE);
    const int f_sve2 = IsProcessorFeaturePresent(PF_ARM_SVE2_INSTRUCTIONS_AVAILABLE);
    const int f_sme  = IsProcessorFeaturePresent(PF_ARM_SME_INSTRUCTIONS_AVAILABLE);
    const int f_sme2 = IsProcessorFeaturePresent(PF_ARM_SME2_INSTRUCTIONS_AVAILABLE);
    doc["cpu_features"] = {
        {"NEON", bool(f_neon)}, {"FP16", bool(f_fp16)}, {"DotProd", bool(f_dp)},
        {"I8MM", bool(f_i8mm)}, {"SVE", bool(f_sve)}, {"SVE2", bool(f_sve2)},
        {"SME", bool(f_sme)}, {"SME2", bool(f_sme2)},
    };
    if (!json_mode) {
        std::printf("ARM64 NEON=%d FP16=%d DotProd=%d I8MM=%d SVE=%d SVE2=%d SME=%d SME2=%d\n",
                    f_neon, f_fp16, f_dp, f_i8mm, f_sve, f_sve2, f_sme, f_sme2);
    }

    ComPtr<ID3D11Device> d;
    auto hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                D3D11_CREATE_DEVICE_VIDEO_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, &d, nullptr, nullptr);
    if (FAILED(hr)) {
        if (json_mode) std::cout << Json{{"error", "D3D11 video device failed"}, {"hr", hex_hr(hr)}}.dump(2) << "\n";
        else std::printf("D3D11 video device %08lx\n", hr);
        return 2;
    }
    ComPtr<IDXGIDevice> dx;
    ComPtr<IDXGIAdapter> adapter;
    if (FAILED(d.As(&dx)) || FAILED(dx->GetAdapter(&adapter))) return 3;

    DXGI_ADAPTER_DESC desc{};
    adapter->GetDesc(&desc);
    const std::string adapter_name = wide_to_utf8(desc.Description);
    const uint64_t desc_luid = (uint64_t(uint32_t(desc.AdapterLuid.HighPart)) << 32) | uint32_t(desc.AdapterLuid.LowPart);

    // Query IDXGIAdapter4::GetDesc3 (with fallback to IDXGIAdapter2::GetDesc2) for DXGI preemption granularity
    Json pre_json = {
        {"api", "unavailable"},
        {"hr", "none"},
        {"graphics_raw", -1},
        {"graphics_name", "UNKNOWN"},
        {"compute_raw", -1},
        {"compute_name", "UNKNOWN"},
    };
    ComPtr<IDXGIAdapter4> adapter4;
    ComPtr<IDXGIAdapter2> adapter2;
    if (SUCCEEDED(adapter.As(&adapter4))) {
        DXGI_ADAPTER_DESC3 d3{};
        HRESULT hr3 = adapter4->GetDesc3(&d3);
        pre_json["api"] = "IDXGIAdapter4::GetDesc3";
        pre_json["hr"] = hex_hr(hr3);
        if (SUCCEEDED(hr3)) {
            pre_json["graphics_raw"] = int(d3.GraphicsPreemptionGranularity);
            pre_json["graphics_name"] = gfx_preemption_name(int(d3.GraphicsPreemptionGranularity));
            pre_json["compute_raw"] = int(d3.ComputePreemptionGranularity);
            pre_json["compute_name"] = compute_preemption_name(int(d3.ComputePreemptionGranularity));
            pre_json["flags"] = uint32_t(d3.Flags);
            pre_json["dedicated_video_memory"] = uint64_t(d3.DedicatedVideoMemory);
            pre_json["dedicated_system_memory"] = uint64_t(d3.DedicatedSystemMemory);
            pre_json["shared_system_memory"] = uint64_t(d3.SharedSystemMemory);
        }
    } else if (SUCCEEDED(adapter.As(&adapter2))) {
        DXGI_ADAPTER_DESC2 d2{};
        HRESULT hr2 = adapter2->GetDesc2(&d2);
        pre_json["api"] = "IDXGIAdapter2::GetDesc2";
        pre_json["hr"] = hex_hr(hr2);
        if (SUCCEEDED(hr2)) {
            pre_json["graphics_raw"] = int(d2.GraphicsPreemptionGranularity);
            pre_json["graphics_name"] = gfx_preemption_name(int(d2.GraphicsPreemptionGranularity));
            pre_json["compute_raw"] = int(d2.ComputePreemptionGranularity);
            pre_json["compute_name"] = compute_preemption_name(int(d2.ComputePreemptionGranularity));
            pre_json["flags"] = uint32_t(d2.Flags);
        }
    }

    doc["adapter"] = {
        {"name", adapter_name},
        {"vendor_id", desc.VendorId},
        {"device_id", desc.DeviceId},
        {"subsys_id", desc.SubSysId},
        {"revision", desc.Revision},
        {"luid", desc_luid},
        {"d3d11_feature_level", unsigned(d->GetFeatureLevel())},
    };
    doc["dxgi_preemption"] = pre_json;

    if (!json_mode) {
        std::printf("adapter %ls driver vendor %x\n", desc.Description, desc.VendorId);
        std::printf("D3D11 feature level %x\n", unsigned(d->GetFeatureLevel()));
        std::printf("DXGI preemption (%s hr=%s): graphics=%s (%d) compute=%s (%d)\n",
                    pre_json["api"].get<std::string>().c_str(),
                    pre_json["hr"].get<std::string>().c_str(),
                    pre_json["graphics_name"].get<std::string>().c_str(),
                    pre_json["graphics_raw"].get<int>(),
                    pre_json["compute_name"].get<std::string>().c_str(),
                    pre_json["compute_raw"].get<int>());
    }

    Json formats_json = Json::object();
    for (auto fmt : {DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_R16G16B16A16_FLOAT}) {
        UINT caps = 0;
        if (SUCCEEDED(d->CheckFormatSupport(fmt, &caps))) {
            formats_json[std::to_string(unsigned(fmt))] = {
                {"texture", bool(caps & D3D11_FORMAT_SUPPORT_TEXTURE2D)},
                {"sample", bool(caps & D3D11_FORMAT_SUPPORT_SHADER_SAMPLE)},
                {"target", bool(caps & D3D11_FORMAT_SUPPORT_RENDER_TARGET)},
                {"typed_uav", bool(caps & D3D11_FORMAT_SUPPORT_TYPED_UNORDERED_ACCESS_VIEW)},
            };
            if (!json_mode) {
                std::printf("  format %u texture=%d sample=%d target=%d typed_uav=%d\n", fmt,
                            !!(caps & D3D11_FORMAT_SUPPORT_TEXTURE2D), !!(caps & D3D11_FORMAT_SUPPORT_SHADER_SAMPLE),
                            !!(caps & D3D11_FORMAT_SUPPORT_RENDER_TARGET),
                            !!(caps & D3D11_FORMAT_SUPPORT_TYPED_UNORDERED_ACCESS_VIEW));
            }
        }
    }
    doc["d3d11_formats"] = formats_json;

    ComPtr<IDXGIOutput> output;
    ComPtr<IDXGIOutput6> screen;
    UINT flags = 0;
    if (SUCCEEDED(adapter->EnumOutputs(0, &output)) && SUCCEEDED(output.As(&screen)) &&
        SUCCEEDED(screen->CheckHardwareCompositionSupport(&flags))) {
        doc["hardware_composition"] = {
            {"raw_flags", flags},
            {"fullscreen", bool(flags & 1)},
            {"windowed", bool((flags >> 1) & 1)},
            {"cursor_stretched", bool((flags >> 2) & 1)},
        };
        if (!json_mode) {
            std::printf("composition fullscreen=%u windowed=%u cursor_stretched=%u\n",
                        flags & 1, (flags >> 1) & 1, (flags >> 2) & 1);
        }
    }

    ComPtr<ID3D11VideoDevice> video;
    Json vp_json = Json::array();
    if (SUCCEEDED(d.As(&video))) {
        doc["d3d11_decode_profiles"] = video->GetVideoDecoderProfileCount();
        if (!json_mode) std::printf("decode profiles %u\n", video->GetVideoDecoderProfileCount());
        Json compact = Json::array();
        for (UINT target : {320u,384u}) {
            D3D11_VIDEO_PROCESSOR_CONTENT_DESC desc{};
            desc.InputFrameFormat=D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
            desc.InputWidth=2880; desc.InputHeight=1800;
            desc.OutputWidth=target; desc.OutputHeight=target==320?192:224;
            desc.InputFrameRate=desc.OutputFrameRate={120,1};
            desc.Usage=D3D11_VIDEO_USAGE_OPTIMAL_QUALITY;
            ComPtr<ID3D11VideoProcessorEnumerator> proc;
            auto status=video->CreateVideoProcessorEnumerator(&desc,&proc);
            UINT flags=0;
            if(SUCCEEDED(status))
                status=proc->CheckVideoProcessorFormat(DXGI_FORMAT_R16G16B16A16_FLOAT,&flags);
            compact.push_back({{"width",target},{"height",desc.OutputHeight},{"hr",hex_hr(status)},
                               {"rgba16f_input",bool(flags & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT)},
                               {"rgba16f_output",bool(flags & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT)}});
        }
        doc["compact_video"]=compact;
        for (UINT width : {1920u, 2880u}) for (UINT rate : {30u, 60u}) {
            D3D11_VIDEO_PROCESSOR_CONTENT_DESC c{};
            c.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
            c.InputWidth = c.OutputWidth = width;
            c.InputHeight = c.OutputHeight = width == 2880 ? 1800 : 1080;
            c.InputFrameRate = {rate, 1};
            c.OutputFrameRate = {2 * rate, 1};
            c.Usage = D3D11_VIDEO_USAGE_OPTIMAL_QUALITY;
            ComPtr<ID3D11VideoProcessorEnumerator> proc;
            hr = video->CreateVideoProcessorEnumerator(&c, &proc);
            if (!json_mode) std::printf("video processor %u %u->%u hr=%08lx\n", width, rate, 2 * rate, hr);
            Json entry = {{"width", width}, {"rate", rate}, {"hr", hex_hr(hr)}};
            if (FAILED(hr)) {
                vp_json.push_back(entry);
                continue;
            }
            for (auto fmt : {DXGI_FORMAT_NV12, DXGI_FORMAT_P010, DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_R16G16B16A16_FLOAT}) {
                UINT support = 0;
                if (SUCCEEDED(proc->CheckVideoProcessorFormat(fmt, &support))) {
                    entry["formats"][std::to_string(unsigned(fmt))] = {{"in", bool(support & 1)}, {"out", bool((support >> 1) & 1)}};
                    if (!json_mode) std::printf("  format %u in=%d out=%d\n", fmt, support & 1, (support >> 1) & 1);
                }
            }
            D3D11_VIDEO_PROCESSOR_CAPS caps{};
            if (SUCCEEDED(proc->GetVideoProcessorCaps(&caps))) {
                for (UINT i = 0; i < caps.RateConversionCapsCount; ++i) {
                    D3D11_VIDEO_PROCESSOR_RATE_CONVERSION_CAPS rc{};
                    if (SUCCEEDED(proc->GetVideoProcessorRateConversionCaps(i, &rc))) {
                        entry["modes"].push_back({
                            {"mode", i}, {"caps", rc.ProcessorCaps},
                            {"interpolation", bool(rc.ProcessorCaps & D3D11_VIDEO_PROCESSOR_PROCESSOR_CAPS_FRAME_RATE_CONVERSION)},
                            {"past", rc.PastFrames}, {"future", rc.FutureFrames}, {"custom", rc.CustomRateCount}
                        });
                        if (!json_mode) {
                            std::printf("  mode %u caps=%x interpolation=%d past=%u future=%u custom=%u\n",
                                        i, rc.ProcessorCaps, !!(rc.ProcessorCaps & D3D11_VIDEO_PROCESSOR_PROCESSOR_CAPS_FRAME_RATE_CONVERSION),
                                        rc.PastFrames, rc.FutureFrames, rc.CustomRateCount);
                        }
                    }
                }
            }
            vp_json.push_back(entry);
        }
    }
    doc["video_processor"] = vp_json;

    ComPtr<ID3D12Device> dev;
    ComPtr<ID3D12VideoDevice> v;
    hr = D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev));
    if (SUCCEEDED(hr)) {
        auto id = dev->GetAdapterLuid();
        const uint64_t luid12 = (uint64_t(uint32_t(id.HighPart)) << 32) | uint32_t(id.LowPart);
        D3D12_FEATURE_DATA_ARCHITECTURE1 arch{};
        HRESULT hr_arch = dev->CheckFeatureSupport(D3D12_FEATURE_ARCHITECTURE1, &arch, sizeof(arch));
        D3D12_FEATURE_DATA_D3D12_OPTIONS opts0{};
        HRESULT hr_opts0 = dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &opts0, sizeof(opts0));
        // SM 6.2 support and native 16-bit math are independent driver gates.
        D3D12_FEATURE_DATA_SHADER_MODEL sm{D3D_SHADER_MODEL_6_2};
        HRESULT hr_sm=dev->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL,&sm,sizeof(sm));
        D3D12_FEATURE_DATA_D3D12_OPTIONS4 opts4{};
        HRESULT hr_opts4=dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS4,&opts4,sizeof(opts4));
        D3D12_FEATURE_DATA_D3D12_OPTIONS18 valid{};
        D3D12_FEATURE_DATA_D3D12_OPTIONS5 tier{};
        HRESULT query = dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS18, &valid, sizeof(valid));
        HRESULT support = dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &tier, sizeof(tier));

        doc["d3d12"] = {
            {"luid", luid12},
            {"uma", SUCCEEDED(hr_arch) ? bool(arch.UMA) : false},
            {"cache_coherent_uma", SUCCEEDED(hr_arch) ? bool(arch.CacheCoherentUMA) : false},
            {"tile_based_renderer", SUCCEEDED(hr_arch) ? bool(arch.TileBasedRenderer) : false},
            {"sm62_query_hr", hex_hr(hr_sm)},
            {"sm62_supported", SUCCEEDED(hr_sm) && sm.HighestShaderModel>=D3D_SHADER_MODEL_6_2},
            {"native_16bit_query_hr", hex_hr(hr_opts4)},
            {"native_16bit_shader_ops", SUCCEEDED(hr_opts4) && opts4.Native16BitShaderOpsSupported},
            {"min_precision_support", SUCCEEDED(hr_opts0) ? int(opts0.MinPrecisionSupport) : -1},
            {"render_passes_valid", SUCCEEDED(query) && valid.RenderPassesValid},
            {"render_passes_tier", SUCCEEDED(support) ? int(tier.RenderPassesTier) : -1},
        };

        doc["d3d12"]["hags"] = hexen::d3d12_dyn::probe_windows_hags();
        doc["d3d12"]["hardware_scheduling_queue_groupings"] =
            hexen::d3d12_dyn::probe_queue_groupings(dev.Get());
        doc["d3d12"]["dynamic_global_priority"] =
            hexen::d3d12_dyn::probe_dynamic_priority(dev.Get());

        if (!json_mode) {
            std::printf("LUID %llu\n", luid12);
            if (SUCCEEDED(hr_arch))
                std::printf("UMA %d coherent %d tile_based %d\n", arch.UMA, arch.CacheCoherentUMA, arch.TileBasedRenderer);
            std::printf("RenderPasses query=%08lx valid=%d tier=%d\n", query, SUCCEEDED(query) && valid.RenderPassesValid,
                        SUCCEEDED(support) ? int(tier.RenderPassesTier) : -1);
            const auto& hags = doc["d3d12"]["hags"];
            const auto& grp = doc["d3d12"]["hardware_scheduling_queue_groupings"];
            const auto& dyn = doc["d3d12"]["dynamic_global_priority"];
            std::printf("HAGS status=%s (present=%d) | QueueGroupings hr=%s supported=%d compute_per_3d=%u\n",
                        hags["status"].get<std::string>().c_str(),
                        hags["present"].get<bool>() ? 1 : 0,
                        grp["hr"].get<std::string>().c_str(),
                        grp["supported"].get<bool>() ? 1 : 0,
                        grp["compute_queues_per_3d_queue"].get<unsigned>());
            std::printf("DynamicGlobalPriority headers_present=%d dev9=%s elevated_applied=%d\n",
                        dyn["headers_present"].get<bool>() ? 1 : 0,
                        dyn["device9_hr"].get<std::string>().c_str(),
                        dyn["any_elevated_non_realtime_applied"].get<bool>() ? 1 : 0);
        }

        Json queues_json = Json::array();
        for (auto type : {D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_LIST_TYPE_COPY, D3D12_COMMAND_LIST_TYPE_COMPUTE}) {
            D3D12_COMMAND_QUEUE_DESC q{};
            q.Type = type;
            ComPtr<ID3D12CommandQueue> queue;
            HRESULT status = dev->CreateCommandQueue(&q, IID_PPV_ARGS(&queue));
            UINT64 hz = 0;
            if (SUCCEEDED(status)) queue->GetTimestampFrequency(&hz);

            Json prio_list = Json::array();
            for (INT req_p : {INT(D3D12_COMMAND_QUEUE_PRIORITY_NORMAL), INT(D3D12_COMMAND_QUEUE_PRIORITY_HIGH)}) {
                D3D12_FEATURE_DATA_COMMAND_QUEUE_PRIORITY priority{type, static_cast<UINT>(req_p), FALSE};
                HRESULT psup = dev->CheckFeatureSupport(D3D12_FEATURE_COMMAND_QUEUE_PRIORITY, &priority, sizeof(priority));
                D3D12_COMMAND_QUEUE_DESC pq{};
                pq.Type = type;
                pq.Priority = req_p;
                ComPtr<ID3D12CommandQueue> trial;
                HRESULT created = (SUCCEEDED(psup) && priority.PriorityForTypeIsSupported)
                    ? dev->CreateCommandQueue(&pq, IID_PPV_ARGS(&trial))
                    : E_NOTIMPL;
                INT actual = trial ? trial->GetDesc().Priority : -1;
                prio_list.push_back({
                    {"requested_raw", req_p},
                    {"requested_name", d3d12_priority_name(req_p)},
                    {"query_hr", hex_hr(psup)},
                    {"supported", bool(SUCCEEDED(psup) && priority.PriorityForTypeIsSupported)},
                    {"create_hr", hex_hr(created)},
                    {"actual_raw", actual},
                    {"actual_name", actual >= 0 ? d3d12_priority_name(actual) : "UNAVAILABLE"},
                });
                if (!json_mode && (type == D3D12_COMMAND_LIST_TYPE_DIRECT || req_p == D3D12_COMMAND_QUEUE_PRIORITY_HIGH)) {
                    std::printf("%s priority %s query=%08lx supported=%d create=%08lx actual=%d\n",
                                queue_type_name(type), d3d12_priority_name(req_p), psup,
                                priority.PriorityForTypeIsSupported, created, actual);
                }
            }
            queues_json.push_back({
                {"type_id", unsigned(type)},
                {"type_name", queue_type_name(type)},
                {"create_hr", hex_hr(status)},
                {"timestamp_hz", hz},
                {"priorities", prio_list},
            });
            if (!json_mode) {
                std::printf("Queue %u create=%08lx timestamp_hz=%llu\n", unsigned(type), status, hz);
            }
        }
        doc["d3d12"]["queues"] = queues_json;
    }

    if (SUCCEEDED(hr)) hr = dev.As(&v);
    doc["d3d12"]["video_device_hr"] = hex_hr(hr);
    if (!json_mode) std::printf("D3D12 video device hr=%08lx\n", hr);
    if (SUCCEEDED(hr)) {
        Json me = Json::array();
        for (auto fmt : {DXGI_FORMAT_NV12, DXGI_FORMAT_P010, DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_R16G16B16A16_FLOAT}) {
            D3D12_FEATURE_DATA_VIDEO_MOTION_ESTIMATOR cap{};
            cap.InputFormat = fmt;
            hr = v->CheckFeatureSupport(D3D12_FEATURE_VIDEO_MOTION_ESTIMATOR, &cap, sizeof(cap));
            me.push_back({
                {"format", unsigned(fmt)}, {"hr", hex_hr(hr)},
                {"blocks", cap.BlockSizeFlags}, {"precision", cap.PrecisionFlags},
                {"max_w", cap.SizeRange.MaxWidth}, {"max_h", cap.SizeRange.MaxHeight},
            });
            if (!json_mode) {
                std::printf("ME format %u hr=%08lx blocks=%x precision=%x max=%ux%u\n", fmt, hr,
                            cap.BlockSizeFlags, cap.PrecisionFlags, cap.SizeRange.MaxWidth, cap.SizeRange.MaxHeight);
            }
        }
        doc["d3d12"]["video_motion_estimator"] = me;
    }
    if (json_mode) std::cout << doc.dump(2) << "\n";
    return 0;
}