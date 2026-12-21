// Read-only video and presentation capability check. No capture or display.
#define NOMINMAX
#include <windows.h>
#include <wrl/client.h>
#include <d3d11.h>
#include <d3d12.h>
#include <d3d12video.h>
#include <dxgi1_6.h>
#include <cstdio>
#include <cstdint>
#include <initializer_list>

using Microsoft::WRL::ComPtr;

int main() {
    // Kernel-exposed flags, independent of the SoC name. Older Windows
    // builds may report unavailable for a flag they do not understand.
    std::printf("ARM64 NEON=%d FP16=%d DotProd=%d I8MM=%d SVE=%d SVE2=%d SME=%d SME2=%d\n",
        IsProcessorFeaturePresent(PF_ARM_NEON_INSTRUCTIONS_AVAILABLE),
        IsProcessorFeaturePresent(PF_ARM_V82_FP16_INSTRUCTIONS_AVAILABLE),
        IsProcessorFeaturePresent(PF_ARM_V82_DP_INSTRUCTIONS_AVAILABLE),
        IsProcessorFeaturePresent(PF_ARM_V82_I8MM_INSTRUCTIONS_AVAILABLE),
        IsProcessorFeaturePresent(PF_ARM_SVE_INSTRUCTIONS_AVAILABLE),
        IsProcessorFeaturePresent(PF_ARM_SVE2_INSTRUCTIONS_AVAILABLE),
        IsProcessorFeaturePresent(PF_ARM_SME_INSTRUCTIONS_AVAILABLE),
        IsProcessorFeaturePresent(PF_ARM_SME2_INSTRUCTIONS_AVAILABLE));
    ComPtr<ID3D11Device> d;
    auto hr=D3D11CreateDevice(nullptr,D3D_DRIVER_TYPE_HARDWARE,nullptr,
        D3D11_CREATE_DEVICE_VIDEO_SUPPORT,nullptr,0,D3D11_SDK_VERSION,&d,nullptr,nullptr);
    if(FAILED(hr)) { std::printf("D3D11 video device %08lx\n",hr); return 2; }
    ComPtr<IDXGIDevice> dx;
    ComPtr<IDXGIAdapter> adapter;
    if(FAILED(d.As(&dx)) || FAILED(dx->GetAdapter(&adapter))) return 3;
    DXGI_ADAPTER_DESC desc{};
    adapter->GetDesc(&desc);
    std::printf("adapter %ls driver vendor %x\n",desc.Description,desc.VendorId);
    std::printf("D3D11 feature level %x\n",unsigned(d->GetFeatureLevel()));
    for(auto fmt:{DXGI_FORMAT_B8G8R8A8_UNORM,DXGI_FORMAT_R16G16B16A16_FLOAT}) {
        UINT caps=0;
        if(SUCCEEDED(d->CheckFormatSupport(fmt,&caps)))
            std::printf("  format %u texture=%d sample=%d target=%d typed_uav=%d\n",fmt,
                !!(caps&D3D11_FORMAT_SUPPORT_TEXTURE2D),!!(caps&D3D11_FORMAT_SUPPORT_SHADER_SAMPLE),
                !!(caps&D3D11_FORMAT_SUPPORT_RENDER_TARGET),!!(caps&D3D11_FORMAT_SUPPORT_TYPED_UNORDERED_ACCESS_VIEW));
    }
    ComPtr<IDXGIOutput> output;
    ComPtr<IDXGIOutput6> screen;
    UINT flags=0;
    if(SUCCEEDED(adapter->EnumOutputs(0,&output)) && SUCCEEDED(output.As(&screen)) &&
       SUCCEEDED(screen->CheckHardwareCompositionSupport(&flags)))
        std::printf("composition fullscreen=%u windowed=%u cursor_stretched=%u\n",
                    flags&1,(flags>>1)&1,(flags>>2)&1);
    ComPtr<ID3D11VideoDevice> video;
    if(SUCCEEDED(d.As(&video))) {
        std::printf("decode profiles %u\n",video->GetVideoDecoderProfileCount());
        for(UINT width:{1920u,2880u}) for(UINT rate:{30u,60u}) {
            D3D11_VIDEO_PROCESSOR_CONTENT_DESC c{};
            c.InputFrameFormat=D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
            c.InputWidth=c.OutputWidth=width;
            c.InputHeight=c.OutputHeight=width==2880?1800:1080;
            c.InputFrameRate={rate,1}; c.OutputFrameRate={2*rate,1};
            c.Usage=D3D11_VIDEO_USAGE_OPTIMAL_QUALITY;
            ComPtr<ID3D11VideoProcessorEnumerator> proc;
            hr=video->CreateVideoProcessorEnumerator(&c,&proc);
            std::printf("video processor %u %u->%u hr=%08lx\n",width,rate,2*rate,hr);
            if(FAILED(hr)) continue;
            for(auto fmt:{DXGI_FORMAT_NV12,DXGI_FORMAT_P010,DXGI_FORMAT_B8G8R8A8_UNORM,DXGI_FORMAT_R16G16B16A16_FLOAT}) {
                UINT support=0;
                if(SUCCEEDED(proc->CheckVideoProcessorFormat(fmt,&support)))
                    std::printf("  format %u in=%d out=%d\n",fmt,support&1,(support>>1)&1);
            }
            D3D11_VIDEO_PROCESSOR_CAPS caps{};
            if(FAILED(proc->GetVideoProcessorCaps(&caps))) continue;
            for(UINT i=0;i<caps.RateConversionCapsCount;++i) {
                D3D11_VIDEO_PROCESSOR_RATE_CONVERSION_CAPS rc{};
                if(SUCCEEDED(proc->GetVideoProcessorRateConversionCaps(i,&rc))) {
                    std::printf("  mode %u caps=%x interpolation=%d past=%u future=%u custom=%u\n",
                        i,rc.ProcessorCaps,!!(rc.ProcessorCaps&D3D11_VIDEO_PROCESSOR_PROCESSOR_CAPS_FRAME_RATE_CONVERSION),
                        rc.PastFrames,rc.FutureFrames,rc.CustomRateCount);
                }
            }
        }
    }
    ComPtr<ID3D12Device> dev;
    ComPtr<ID3D12VideoDevice> v;
    hr=D3D12CreateDevice(adapter.Get(),D3D_FEATURE_LEVEL_11_0,IID_PPV_ARGS(&dev));
    if(SUCCEEDED(hr)) {
        auto id=dev->GetAdapterLuid();
        std::printf("LUID %llu\n",(uint64_t(uint32_t(id.HighPart))<<32)|id.LowPart);
        D3D12_FEATURE_DATA_ARCHITECTURE1 arch{};
        if(SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_ARCHITECTURE1,&arch,sizeof arch)))
            std::printf("UMA %d coherent %d tile_based %d\n",arch.UMA,arch.CacheCoherentUMA,arch.TileBasedRenderer);
        D3D12_FEATURE_DATA_D3D12_OPTIONS18 valid{};
        D3D12_FEATURE_DATA_D3D12_OPTIONS5 tier{};
        HRESULT query=dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS18,&valid,sizeof valid);
        HRESULT support=dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5,&tier,sizeof tier);
        std::printf("RenderPasses query=%08lx valid=%d tier=%d\n",query,SUCCEEDED(query)&&valid.RenderPassesValid,
                    SUCCEEDED(support)?int(tier.RenderPassesTier):-1);
        for(auto type:{D3D12_COMMAND_LIST_TYPE_DIRECT,D3D12_COMMAND_LIST_TYPE_COPY,D3D12_COMMAND_LIST_TYPE_COMPUTE}) {
            D3D12_COMMAND_QUEUE_DESC q{};q.Type=type;
            ComPtr<ID3D12CommandQueue> queue;
            HRESULT status=dev->CreateCommandQueue(&q,IID_PPV_ARGS(&queue));
            UINT64 hz=0;
            if(SUCCEEDED(status)) queue->GetTimestampFrequency(&hz);
            std::printf("Queue %u create=%08lx timestamp_hz=%llu\n",unsigned(type),status,hz);
            if (type==D3D12_COMMAND_LIST_TYPE_DIRECT) {
                D3D12_FEATURE_DATA_COMMAND_QUEUE_PRIORITY priority{type,D3D12_COMMAND_QUEUE_PRIORITY_HIGH,FALSE};
                HRESULT support=dev->CheckFeatureSupport(D3D12_FEATURE_COMMAND_QUEUE_PRIORITY,&priority,sizeof priority);
                q.Priority=D3D12_COMMAND_QUEUE_PRIORITY_HIGH;
                ComPtr<ID3D12CommandQueue> trial;
                HRESULT created=SUCCEEDED(support) && priority.PriorityForTypeIsSupported
                    ? dev->CreateCommandQueue(&q,IID_PPV_ARGS(&trial)) : E_NOTIMPL;
                std::printf("Direct high priority query=%08lx supported=%d create=%08lx actual=%d\n",
                            support,priority.PriorityForTypeIsSupported,created,trial?trial->GetDesc().Priority:-1);
            }
        }
    }
    if(SUCCEEDED(hr)) hr=dev.As(&v);
    std::printf("D3D12 video device hr=%08lx\n",hr);
    if(FAILED(hr)) return 0;
    for(auto fmt:{DXGI_FORMAT_NV12,DXGI_FORMAT_P010,DXGI_FORMAT_B8G8R8A8_UNORM,DXGI_FORMAT_R16G16B16A16_FLOAT}) {
        D3D12_FEATURE_DATA_VIDEO_MOTION_ESTIMATOR cap{};
        cap.InputFormat=fmt;
        hr=v->CheckFeatureSupport(D3D12_FEATURE_VIDEO_MOTION_ESTIMATOR,&cap,sizeof(cap));
        std::printf("ME format %u hr=%08lx blocks=%x precision=%x max=%ux%u\n",fmt,hr,
            cap.BlockSizeFlags,cap.PrecisionFlags,cap.SizeRange.MaxWidth,cap.SizeRange.MaxHeight);
    }
}
