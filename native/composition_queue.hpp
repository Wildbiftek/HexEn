#pragma once
// Optional Windows 11 presentation manager for the generated-window lab.
// Keep the standard DXGI lab build usable with stock LLVM-MinGW.
#if __has_include(<Presentation.h>)
#ifndef _Out_retval_
#define _Out_retval_
#endif
#include <d3d12.h>
#include <Presentation.h>
#ifdef __MINGW32__
__CRT_UUID_DECL(IPresentationFactory, 0x8fb37b58, 0x1d74, 0x4f64, 0xa4, 0x9c, 0x1f, 0x97, 0xa8, 0x0a, 0x2e,
                0xc0)
__CRT_UUID_DECL(IPresentStatusPresentStatistics, 0xc9ed2a41, 0x79cb, 0x435e, 0x96, 0x4e, 0xc8, 0x55, 0x30,
                0x55, 0x42, 0x0c)
__CRT_UUID_DECL(ICompositionFramePresentStatistics, 0xab41d127, 0xc101, 0x4c0a, 0x91, 0x1d, 0xf9, 0xf2, 0xe9,
                0xd0, 0x8e, 0x64)
__CRT_UUID_DECL(IIndependentFlipFramePresentStatistics, 0x8c93be27, 0xad94, 0x4da0, 0x8f, 0xd4, 0x24, 0x13,
                0x13, 0x2d, 0x12, 0x4e)
#endif
#define HEXEN_PRESENTATION_SDK 1
#endif

namespace {
#if defined(__MINGW32__) && defined(__aarch64__) && defined(HEXEN_PRESENTATION_SDK)
// MSVC ARM64 returns a struct from a COM method via a hidden result
// pointer in x1. LLVM-MinGW would read SystemInterruptTime from x0.
// Preserve the SDK vtable order and spell out the output pointers.
struct ArmFlipStats : IPresentStatistics {
    virtual void STDMETHODCALLTYPE Adapter(LUID *) = 0;
    virtual UINT STDMETHODCALLTYPE GetOutputVidPnSourceId() = 0;
    virtual UINT_PTR STDMETHODCALLTYPE GetContentTag() = 0;
    virtual void STDMETHODCALLTYPE Displayed(SystemInterruptTime *) = 0;
    virtual void STDMETHODCALLTYPE Duration(SystemInterruptTime *) = 0;
};
#endif
struct CompositionQueue {
    using Tex = ComPtr<ID3D11Texture2D>;
    using Rtv = ComPtr<ID3D11RenderTargetView>;
    static void check(HRESULT hr, const char *operation) {
        if (FAILED(hr))
            throw std::runtime_error(std::string(operation) + " HRESULT " + std::to_string(int(hr)));
    }
    ComPtr<IUnknown> content;
#ifdef HEXEN_PRESENTATION_SDK
    // On12 owns capture. Use a separate native device on the same adapter for
    // composition and import each presentation allocation exactly once.
    ComPtr<ID3D11Device> owner;
    static constexpr unsigned count = 3;
    ComPtr<ID3D12Resource> imported[count];
    ComPtr<IPresentationManager> manager;
    ComPtr<IPresentationSurface> surface;
    struct Buffer {
        Tex texture;
        Rtv view;
        ComPtr<IPresentationBuffer> buffer;
    };
    Buffer ring[count];
    HANDLE waits[count + 1]{}, stats_event = nullptr, link = nullptr;
    unsigned current = 0;
    Json *log = nullptr;
    // One outstanding publication at most. Only the owner acquires buffers,
    // drains statistics or changes current, always after joining the prior job.
    struct Publication {
        CompositionQueue* owner=nullptr;
        PTP_WORK work=nullptr;
        HANDLE event=nullptr;
        ComPtr<ID3D12Fence> fence;
        UINT64 value=0;
        size_t source=0;
        HRESULT result=S_OK;
        bool pending=false;

        static void CALLBACK publish(PTP_CALLBACK_INSTANCE,void* arg,PTP_WORK) noexcept {
            auto& job=*static_cast<Publication*>(arg);
            job.result=E_FAIL;
            const HRESULT init=CoInitializeEx(nullptr,COINIT_MULTITHREADED);
            if(FAILED(init)) return;
            try {
                auto done=job.fence->GetCompletedValue();
                if(done<job.value && SUCCEEDED(job.fence->SetEventOnCompletion(job.value,job.event)) &&
                   WaitForSingleObject(job.event,500)==WAIT_OBJECT_0)
                    done=job.fence->GetCompletedValue();
                if(done!=UINT64_MAX && done>=job.value)
                    job.result=job.owner->present(job.source);
            } catch(...) { job.result=E_FAIL; }
            CoUninitialize();
        }
        void finish() {
            if(!pending) return;
            WaitForThreadpoolWorkCallbacks(work,FALSE);
            pending=false;
            fence.Reset();
            if(result!=S_OK) throw std::runtime_error("Surface publication failed");
        }
        void start(CompositionQueue* target,ID3D12Fence* retirement,UINT64 serial,size_t ordinal) {
            if(pending) throw std::runtime_error("Surface publication overflow");
            if(!event) event=CreateEventW(nullptr,FALSE,FALSE,nullptr);
            if(!work) work=CreateThreadpoolWork(publish,this,nullptr);
            if(!work || !event) throw std::runtime_error("Cannot schedule surface publication");
            owner=target;
            fence=retirement;
            value=serial;
            source=ordinal;
            pending=true;
            SubmitThreadpoolWork(work);
        }
        void close() noexcept {
            if(work) {
                WaitForThreadpoolWorkCallbacks(work,FALSE);
                CloseThreadpoolWork(work);
            }
            if(event) CloseHandle(event);
        }
    } publication;
    ~CompositionQueue() {
        publication.close();
        for (auto handle : waits)
            if (handle)
                CloseHandle(handle);
        if (stats_event)
            CloseHandle(stats_event);
        if (link)
            CloseHandle(link);
    }

    void create(ID3D11Device *device, IDCompositionDevice *comp, int w, int h, DXGI_FORMAT fmt,
                bool displayable, bool opaque, Json &report, bool writable=false) {
        auto make = reinterpret_cast<decltype(&CreatePresentationFactory)>(
            GetProcAddress(GetModuleHandleW(L"dcomp.dll"), "CreatePresentationFactory"));
        if (!make)
            throw std::runtime_error("Windows presentation API unavailable");
        ComPtr<IPresentationFactory> factory;
        check(make(device, IID_PPV_ARGS(&factory)), "presentation factory");
        bool supported = factory->IsPresentationSupported();
        bool direct = factory->IsPresentationSupportedWithIndependentFlip();
        auto &data = report["composition"];
        data = {{"supported", supported},     {"eligible", direct},    {"displayable", displayable},
                {"opaque", opaque},           {"ids", Json::array()},  {"status", Json::array()},
                {"instances", Json::array()}, {"flips", Json::array()}};
        log = &data;
        if (!supported || (displayable && !direct))
            throw std::runtime_error("Requested presentation mode unsupported");
        check(factory->CreatePresentationManager(&manager), "presentation manager");
        check(DCompositionCreateSurfaceHandle(COMPOSITIONOBJECT_ALL_ACCESS, nullptr, &link), "DComp handle");
        check(manager->GetLostEvent(&waits[0]), "lost event");
        check(manager->GetPresentStatisticsAvailableEvent(&stats_event), "statistics event");
        for (auto k : {PresentStatisticsKind_PresentStatus, PresentStatisticsKind_CompositionFrame,
                       PresentStatisticsKind_IndependentFlipFrame})
            check(manager->EnablePresentStatisticsKind(k, true), "enable presentation statistics");
        check(manager->CreatePresentationSurface(link, &surface), "presentation surface");
        surface->SetTag(0x484558);
        RECT source{0, 0, w, h};
        check(surface->SetSourceRect(&source), "presentation crop");
        auto color = fmt == DXGI_FORMAT_R16G16B16A16_FLOAT ? DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709
                                                           : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
        check(surface->SetColorSpace(color), "presentation color");
        check(surface->SetAlphaMode(opaque ? DXGI_ALPHA_MODE_IGNORE : DXGI_ALPHA_MODE_PREMULTIPLIED),
              "presentation alpha");
        check(comp->CreateSurfaceFromHandle(link, &content), "DComp surface");
        D3D11_TEXTURE2D_DESC t{};
        t.Width = w;
        t.Height = h;
        t.Format = fmt;
        t.MipLevels = t.ArraySize = t.SampleDesc.Count = 1;
        t.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        if(writable) t.BindFlags |= D3D11_BIND_UNORDERED_ACCESS;
        t.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
        if (displayable)
            t.MiscFlags |= D3D11_RESOURCE_MISC_SHARED_DISPLAYABLE;
        for (unsigned i = 0; i < count; ++i) {
            auto &slot = ring[i];
            check(device->CreateTexture2D(&t, nullptr, &slot.texture), "presentation texture");
            check(device->CreateRenderTargetView(slot.texture.Get(), nullptr, &slot.view), "buffer view");
            check(manager->AddBufferFromResource(slot.texture.Get(), &slot.buffer), "register buffer");
            check(slot.buffer->GetAvailableEvent(&waits[1 + i]), "buffer available event");
        }
    }

    void create_shared(IDXGIAdapter *adapter, ID3D12Device *gpu, IDCompositionDevice *comp,
                       int w, int h, Json &report, bool writable) {
        check(D3D11CreateDevice(adapter,D3D_DRIVER_TYPE_UNKNOWN,nullptr,D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                nullptr,0,D3D11_SDK_VERSION,&owner,nullptr,nullptr),"presentation device");
        create(owner.Get(),comp,w,h,DXGI_FORMAT_R16G16B16A16_FLOAT,true,true,report,writable);
        for(unsigned i=0;i<count;++i) {
            ComPtr<IDXGIResource1> resource;
            check(ring[i].texture.As(&resource),"presentation allocation");
            HANDLE shared=nullptr;
            check(resource->CreateSharedHandle(nullptr,DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
                                                nullptr,&shared),"share presentation surface");
            const HRESULT hr=gpu->OpenSharedHandle(shared,IID_PPV_ARGS(&imported[i]));
            CloseHandle(shared);
            check(hr,"import presentation surface");
            const auto desc=imported[i]->GetDesc();
            const auto need=writable ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
            if(!(desc.Flags & need) || desc.Format!=DXGI_FORMAT_R16G16B16A16_FLOAT ||
               desc.Width!=UINT(w) || desc.Height!=UINT(h))
                throw std::runtime_error("Incompatible presentation allocation");
        }
    }

    void drain() {
        if (!manager)
            return;
        while (WaitForSingleObject(stats_event, 0) == WAIT_OBJECT_0) {
            ComPtr<IPresentStatistics> item;
            check(manager->GetNextPresentStatistics(&item), "read presentation statistics");
            if (!item)
                break;
            auto id = item->GetPresentId();
            switch (item->GetKind()) {
            case PresentStatisticsKind_PresentStatus: {
                ComPtr<IPresentStatusPresentStatistics> s;
                check(item.As(&s), "status");
                (*log)["status"].push_back({id, int(s->GetPresentStatus()), s->GetCompositionFrameId()});
                break;
            }
            case PresentStatisticsKind_CompositionFrame: {
                ComPtr<ICompositionFramePresentStatistics> s;
                check(item.As(&s), "composition frame");
                UINT n = 0;
                const CompositionFrameDisplayInstance *instances = nullptr;
                s->GetDisplayInstanceArray(&n, &instances);
                (*log)["frames"].push_back({id, s->GetContentTag(), n, s->GetCompositionFrameId()});
                for (UINT i = 0; i < n; ++i) {
                    auto &a = instances[i];
                    (*log)["instances"].push_back({id, int(a.instanceKind), s->GetCompositionFrameId(),
                                                   a.displayVidPnSourceId, bool(a.requiredCrossAdapterCopy),
                                                   int(a.colorSpace)});
                }
                break;
            }
            case PresentStatisticsKind_IndependentFlipFrame: {
                SystemInterruptTime shown{}, duration{};
#if defined(__MINGW32__) && defined(__aarch64__)
                ComPtr<ArmFlipStats> s;
                check(item->QueryInterface(__uuidof(IIndependentFlipFramePresentStatistics),
                                           reinterpret_cast<void **>(s.GetAddressOf())),
                      "ARM64 flip statistics");
                s->Displayed(&shown);
                s->Duration(&duration);
#else
                ComPtr<IIndependentFlipFramePresentStatistics> s;
                check(item.As(&s), "independent flip");
                shown = s->GetDisplayedTime();
                duration = s->GetPresentDuration();
#endif
                (*log)["flips"].push_back(
                    {id, s->GetContentTag(), s->GetOutputVidPnSourceId(), shown.value, duration.value});
                break;
            }
            default:
                (*log)["other"].push_back(int(item->GetKind()));
                break;
            }
        }
    }

    DWORD acquire(DWORD timeout, Tex &back, Rtv &target) {
        publication.finish();
        drain();
        DWORD wait = WaitForMultipleObjects(count + 1, waits, FALSE, timeout);
        if (wait == WAIT_TIMEOUT)
            return wait;
        if (wait == WAIT_OBJECT_0)
            throw std::runtime_error("Presentation manager lost");
        if (wait > WAIT_OBJECT_0 + count)
            throw std::runtime_error("Buffer wait failed");
        current = wait - WAIT_OBJECT_0 - 1;
        auto &b = ring[current];
        back = b.texture;
        target = b.view;
        return WAIT_OBJECT_0;
    }
    HRESULT present(size_t source) {
        check(surface->SetBuffer(ring[current].buffer.Get()), "set presentation buffer");
        auto id = manager->GetNextPresentId();
        auto hr = manager->Present();
        if (hr == S_OK)
            (*log)["ids"].push_back({source, id});
        return hr;
    }
#endif
};
} // namespace
