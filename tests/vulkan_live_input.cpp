// Reuse the player's exact WGC and QNN implementation in an isolated lab TU.
// The lab does not start the player, read preferences or open the tray.
#define wmain unused_overlay_entry
#include "../native/universal_hexagon_overlay.cpp"
#undef wmain
#include "vulkan_live_input.hpp"
#include "../native/vulkan_trial_work.hpp"

namespace {
struct Runtime {
    Runtime(){ hr_check(RoInitialize(RO_INIT_MULTITHREADED),"WinRT"); }
    ~Runtime(){ RoUninitialize(); }
};
struct CaptureInput final : LiveInput {
    Runtime runtime;
    HWND hwnd;
    DWORD pid;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11Texture2D> stage;
    WgcCapture capture;
    std::unique_ptr<HexagonSession> hex;
    std::unique_ptr<AnyStudentEngine> engine;
    returnal_fast::ThreadPool pool{8};
    std::atomic<uint64_t> count{0};
    bool parallel, concurrent;
    int preset=-1;
    float nits=0;
    static constexpr int width=2880,height=1800,pitch=width*8;
    void verify_target() const {
        DWORD id=0;
        wchar_t name[96]{};
        GetWindowThreadProcessId(hwnd,&id);
        GetWindowTextW(hwnd,name,96);
        if (!pid || pid!=id || wcscmp(name,L"HexEn DX11 capture test")!=0)
            throw std::runtime_error("Expected the harness's generated DX11 window");
    }
    CaptureInput(HWND window,DWORD process,bool paired,bool parallel,bool concurrent,bool share,bool noPoll):
        hwnd(window),pid(process),parallel(parallel),concurrent(concurrent) {
        verify_target();
        auto panel=hexen_hdr::query_monitor_hdr_info(MonitorFromWindow(hwnd,MONITOR_DEFAULTTONULL));
        if (!panel.queried_ok || !panel.hdr_enabled || !(panel.sdr_white_nits>=80 && panel.sdr_white_nits<=480))
            throw std::runtime_error("Need a known HDR monitor and SDR white level");
        nits=panel.sdr_white_nits;
        hex=std::make_unique<HexagonSession>(fs::absolute("models/dlss5_presetb_unified"));
        if (!hex->is_unified || !hex->zero_copy_ion_active) throw std::runtime_error("Need unified B with ION");
        for(int i=0;i<int(hex->unified_presets.size());++i)
            if(hex->unified_presets[i].id==(paired?"2x_320_384":"1x_384")) preset=i;
        if(preset<0) throw std::runtime_error("Missing trial preset");
        pool.set_share_cpu(share);
        if(noPoll && !hex->set_rpc_polling_us_fast(0)) throw std::runtime_error("FastRPC polling change rejected");
        engine=std::make_unique<AnyStudentEngine>(*hex);
        engine->configure(width,height);
        hr_check(D3D11CreateDevice(nullptr,D3D_DRIVER_TYPE_HARDWARE,nullptr,D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            nullptr,0,D3D11_SDK_VERSION,&device,nullptr,&context),"D3D11 capture");
        D3D11_TEXTURE2D_DESC d{};
        d.Width=width; d.Height=height; d.MipLevels=d.ArraySize=d.SampleDesc.Count=1;
        d.Format=DXGI_FORMAT_R16G16B16A16_FLOAT; d.Usage=D3D11_USAGE_STAGING; d.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
        hr_check(device->CreateTexture2D(&d,nullptr,&stage),"staging");
        capture.attach_device(device.Get());
        capture.start_target(hwnd,nullptr,false,true);
    }
    uint64_t calls() const override { return count.load(); }
    float white() const override { return nits/80.f; }
    void pack(const std::vector<float>& input,void* output) {
        if (input.size()!=384*224*3) throw std::runtime_error("Unexpected active grid");
        auto dst=static_cast<__fp16*>(output);
        for (int i=0;i<384*224;i+=4) {
            auto rgb=vld3q_f32(input.data()+3*i);
            float16x4x4_t rgba;
            for(int c=0;c<3;c++) rgba.val[c]=vcvt_f16_f32(rgb.val[c]);
            rgba.val[3]=vdup_n_f16(1);
            vst4_f16(dst+4*i,rgba);
        }
    }
    Times next(void* pixels,void* guide,void* edit) override {
        verify_target();
        auto t0=now_ms();
        size_t dropped=0;
        Times t{};
        const auto hdr=hexen_hdr::HdrSurfaceParams::from_nits(nits);
        int index=-1;
        auto infer=[&](const void* data,int stride) {
            index=engine->run_unified_infer_sync(preset,static_cast<const BYTE*>(data),width,height,stride,
                0.f,pool,t.pack,t.inference,t.decode,count,nullptr,nullptr,nullptr,nullptr,false,false,nullptr,&hdr);
        };
        for (;;) {
            if (now_ms()-t0>1500 || WaitForSingleObject(capture.signal->handle,1500)!=WAIT_OBJECT_0)
                throw std::runtime_error("WGC capture stalled");
            auto frame=capture.drain_latest(dropped);
            if(!frame) continue;
            t.arrival=now_ms();
            ABI::Windows::Foundation::TimeSpan ts{};
            hr_check(frame->get_SystemRelativeTime(&ts),"capture timestamp");
            t.source=ts.Duration*.0001;
            ComPtr<DirectX::Direct3D11::IDirect3DSurface> surface;
            hr_check(frame->get_Surface(&surface),"WGC surface");
            ComPtr<Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess> access;
            hr_check(surface.As(&access),"WGC DXGI");
            ComPtr<ID3D11Texture2D> texture;
            hr_check(access->GetInterface(IID_PPV_ARGS(&texture)),"WGC image");
            D3D11_TEXTURE2D_DESC desc{}; texture->GetDesc(&desc);
            if(desc.Width!=width || desc.Height!=height || desc.Format!=DXGI_FORMAT_R16G16B16A16_FLOAT)
                throw std::runtime_error("Expected 2880x1800 FP16 capture");
            const auto before=now_ms();
            context->CopyResource(stage.Get(),texture.Get());
            D3D11_MAPPED_SUBRESOURCE mapped{};
            hr_check(context->Map(stage.Get(),0,D3D11_MAP_READ,0,&mapped),"WGC map");
            const auto start=now_ms();
            t.map=start-before;
            auto rows=[&](int band,int bands) {
                for(int y=height*band/bands;y<height*(band+1)/bands;y++)
                    memcpy(static_cast<BYTE*>(pixels)+y*pitch,static_cast<const BYTE*>(mapped.pData)+y*mapped.RowPitch,pitch);
            };
            struct Unmap {
                ID3D11DeviceContext* ctx;
                ID3D11Texture2D* stage;
                ~Unmap(){ ctx->Unmap(stage,0); }
            } guard{context.Get(),stage.Get()};
            // Map confirms the copy is complete. Give WGC both surfaces
            // back before the NPU starts, even during concurrent upload.
            texture.Reset();
            access.Reset();
            surface.Reset();
            close_winrt(frame);
            frame.Reset();
            if (concurrent) {
                // Both readers see one immutable mapping. D3D11 calls stay
                // on this thread and both consumers finish before Unmap.
                VulkanTrialWork copy([&]{ rows(0,1); t.copy=now_ms()-start; });
                t.capture=start-t0;
                infer(mapped.pData,mapped.RowPitch);
                copy.join();
            } else {
                if (parallel) pool.parallel_for(rows);
                else rows(0,1);
                t.copy=now_ms()-start;
                t.capture=now_ms()-t0;
            }
            break;
        }
        if (!concurrent) infer(pixels,pitch);
        // The generated HDR fixture encodes a 16-bit, one-based Present
        // number in 4x4 black/white blocks. Never infer a missing ID.
        const auto* stamp=static_cast<const __fp16*>(pixels)+(height-2)*width*4;
        for (int j=0;j<16;j++) {
            const float v=stamp[(4*j+2)*4];
            if (v>.75f) t.id|=1u<<j;
            else if (!(v>=-.01f && v<.05f)) throw std::runtime_error("Unreadable source ID");
        }
        if (!t.id) throw std::runtime_error("Empty source ID");
        auto& slot=engine->unified_engines.at(index)->slot(0);
        double start=now_ms();
        pack(slot.proxy,guide);
        pack(slot.edit_grid,edit);
        t.upload=now_ms()-start;
        return t;
    }
};
}
std::unique_ptr<LiveInput> make_live_input(uintptr_t hwnd,uint32_t pid,bool paired,bool parallel,bool concurrent,bool share,bool noPoll) {
    return std::make_unique<CaptureInput>(reinterpret_cast<HWND>(hwnd),pid,paired,parallel,concurrent,share,noPoll);
}
