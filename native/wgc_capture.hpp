#pragma once
// Shared by the player and model-free display lab. Include after WinRT ABI
// aliases, correction_cadence.hpp, now_ms() and hr_check() in the private namespace.
using FrameArrivedHandler = ABI::Windows::Foundation::ITypedEventHandler<Capture::Direct3D11CaptureFramePool*, IInspectable*>;

using CaptureClosedHandler = ABI::Windows::Foundation::ITypedEventHandler<Capture::GraphicsCaptureItem*, IInspectable*>;

class FrameSignal final : public FrameArrivedHandler, public CaptureClosedHandler {
public:
    FrameSignal() : handle(CreateEventW(nullptr, FALSE, FALSE, nullptr)) {
        if (!handle) throw std::runtime_error("CreateEventW failed");
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** result) override {
        if (!result) return E_POINTER;
        *result = nullptr;
        if (id == __uuidof(CaptureClosedHandler))
            *result = static_cast<CaptureClosedHandler*>(this);
        else if (id == __uuidof(IUnknown) || id == __uuidof(IAgileObject) || id == __uuidof(FrameArrivedHandler))
            *result = static_cast<FrameArrivedHandler*>(this);
        else return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG n = --refs_;
        if (!n) delete this;
        return n;
    }
    HRESULT STDMETHODCALLTYPE Invoke(Capture::IDirect3D11CaptureFramePool*, IInspectable*) override {
        if (trace) latest.store(now_ms(),std::memory_order_relaxed);
        SetEvent(handle);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Invoke(Capture::IGraphicsCaptureItem*, IInspectable*) override {
        closed.store(true);
        SetEvent(handle);
        return S_OK;
    }
    std::atomic<bool> closed{false};
    bool trace=false;
    std::atomic<double> latest{0};
    const HANDLE handle;

private:
    ~FrameSignal() { CloseHandle(handle); }
    std::atomic<ULONG> refs_{1};
};

template <class T>
void close_winrt(const ComPtr<T>& obj) {
    if (!obj) return;
    ComPtr<ABI::Windows::Foundation::IClosable> closable;
    if (SUCCEEDED(obj.As(&closable))) closable->Close();
}

template <class T>
ComPtr<T> activate_winrt(PCWSTR class_name) {
    HSTRING_HEADER header{};
    HSTRING hstr = nullptr;
    hr_check(WindowsCreateStringReference(class_name, UINT32(wcslen(class_name)), &header, &hstr), "WindowsCreateStringReference");
    ComPtr<T> factory;
    hr_check(RoGetActivationFactory(hstr, IID_PPV_ARGS(factory.GetAddressOf())), "RoGetActivationFactory");
    return factory;
}

// The bundled MinGW headers stop at IGraphicsCaptureSession3. Query the
// optional session-5 ABI at runtime. On older systems retain Windows timing.
// https://learn.microsoft.com/uwp/api/windows.graphics.capture.graphicscapturesession.minupdateinterval
struct CaptureInterval : IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_MinUpdateInterval(ABI::Windows::Foundation::TimeSpan*)=0;
    virtual HRESULT STDMETHODCALLTYPE put_MinUpdateInterval(ABI::Windows::Foundation::TimeSpan)=0;
};

struct WgcCapture {
    int buffers=2;
    bool trace=false;
    bool fast_interval=false;
    int64_t initial_interval=-1, actual_interval=-1;
    hexen::WindowPacing pacing;
    bool can_adjust=false;
    ComPtr<CaptureInterval> interval_control() const {
        static const IID iid={0x67c0ea62,0x1f85,0x5061,{0x92,0x5a,0x23,0x9b,0xe0,0xac,0x09,0xcb}};
        ComPtr<CaptureInterval> interval;
        if (session) session->QueryInterface(iid,reinterpret_cast<void**>(interval.GetAddressOf()));
        return interval;
    }
    bool set_interval(int64_t ticks) {
        auto interval=interval_control();
        if (!interval) return false;
        ABI::Windows::Foundation::TimeSpan ts{ticks};
        if (FAILED(interval->put_MinUpdateInterval(ts))) return false;
        actual_interval=SUCCEEDED(interval->get_MinUpdateInterval(&ts)) ? ts.Duration : -1;
        return actual_interval==ticks;
    }
    void configure_interval(bool request_fast) {
        pacing={};
        can_adjust=false;
        initial_interval=actual_interval=-1;
        auto interval=interval_control();
        if (!interval) return;
        ABI::Windows::Foundation::TimeSpan ts{};
        if (FAILED(interval->get_MinUpdateInterval(&ts))) return;
        initial_interval=actual_interval=ts.Duration;
        if (request_fast) can_adjust=set_interval(10000); // WinRT ticks are 100 ns.
    }
    ComPtr<DirectX::Direct3D11::IDirect3DDevice> winrt_device;
    ComPtr<Capture::IGraphicsCaptureItem> item;
    ComPtr<Capture::IDirect3D11CaptureFramePool> pool;
    ComPtr<Capture::IGraphicsCaptureSession> session;
    ComPtr<FrameSignal> signal;
    EventRegistrationToken token{}, closed_token{};
    bool subscribed = false, watching_close = false;
    bool border_disabled = false;
    bool is_hdr_f16 = false;
    ABI::Windows::Graphics::SizeInt32 pool_size{};

    void attach_device(ID3D11Device* device) {
        ComPtr<IDXGIDevice> dxgi;
        hr_check(device->QueryInterface(IID_PPV_ARGS(dxgi.GetAddressOf())), "Query IDXGIDevice");
        ComPtr<IInspectable> insp;
        hr_check(CreateDirect3D11DeviceFromDXGIDevice(dxgi.Get(), insp.GetAddressOf()), "CreateDirect3D11DeviceFromDXGIDevice");
        hr_check(insp.As(&winrt_device), "Query WinRT IDirect3DDevice");

        // Pin GraphicsCapture.dll so WinRT teardown never races process shutdown.
        HMODULE mod = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN, L"GraphicsCapture.dll", &mod);
    }

    void stop() {
        if (watching_close && item) {
            item->remove_Closed(closed_token);
            watching_close = false;
        }
        if (subscribed && pool) {
            pool->remove_FrameArrived(token);
            subscribed = false;
        }
        close_winrt(session);
        close_winrt(pool);
        session.Reset();
        pool.Reset();
        item.Reset();
        signal.Reset();
        pool_size = {};
    }

    void start_target(HWND target_hwnd, HMONITOR target_monitor, bool system_only=false, bool want_hdr=false) {
        stop();
        auto interop = activate_winrt<IGraphicsCaptureItemInterop>(L"Windows.Graphics.Capture.GraphicsCaptureItem");
        if (target_monitor) {
            hr_check(interop->CreateForMonitor(target_monitor, IID_PPV_ARGS(item.GetAddressOf())), "CreateForMonitor");
        } else {
            hr_check(interop->CreateForWindow(target_hwnd, IID_PPV_ARGS(item.GetAddressOf())), "CreateForWindow");
        }
        hr_check(item->get_Size(&pool_size), "item->get_Size");
        if (pool_size.Width < 16 || pool_size.Height < 16) {
            throw std::runtime_error("Capture target too small (" +
                                     std::to_string(pool_size.Width) + "x" +
                                     std::to_string(pool_size.Height) + ")");
        }
        auto factory = activate_winrt<Capture::IDirect3D11CaptureFramePoolStatics2>(
            L"Windows.Graphics.Capture.Direct3D11CaptureFramePool");
        // Retry the ordinary depth on the same format before giving up HDR.
        auto create_pool=[&](auto format) -> HRESULT {
            for (;;) {
                const HRESULT hr=factory->CreateFreeThreaded(winrt_device.Get(),format,buffers,
                                                              pool_size,pool.ReleaseAndGetAddressOf());
                if (SUCCEEDED(hr) && pool) return S_OK;
                pool.Reset();
                if (buffers==2) return FAILED(hr) ? hr : E_FAIL;
                buffers=2;
            }
        };
        is_hdr_f16=want_hdr && SUCCEEDED(create_pool(DirectX::DirectXPixelFormat_R16G16B16A16Float));
        if (!pool) {
            hr_check(create_pool(DirectX::DirectXPixelFormat_B8G8R8A8UIntNormalized),"CreateFreeThreaded");
        }
        signal.Attach(new FrameSignal);
        signal->trace=trace;
        watching_close = SUCCEEDED(item->add_Closed(signal.Get(), &closed_token));
        hr_check(pool->add_FrameArrived(signal.Get(), &token), "add_FrameArrived");
        subscribed = true;
        hr_check(pool->CreateCaptureSession(item.Get(), session.GetAddressOf()), "CreateCaptureSession");

        // Exclude hardware cursor from captured texture (the real OS cursor renders above our click-through overlay!)
        ComPtr<Capture::IGraphicsCaptureSession2> s2;
        if (SUCCEEDED(session.As(&s2))) {
            s2->put_IsCursorCaptureEnabled(false);
        }
        // Suppress the Windows 11 yellow capture border if supported
        ComPtr<Capture::IGraphicsCaptureSession3> s3;
        if (SUCCEEDED(session.As(&s3))) {
            if (SUCCEEDED(s3->put_IsBorderRequired(false))) {
                border_disabled = true;
            }
        }
        configure_interval(fast_interval && !target_monitor && !system_only);
        hr_check(session->StartCapture(), "StartCapture");
    }

    void recreate_if_resized(ABI::Windows::Graphics::SizeInt32 content_size) {
        if (content_size.Width < 16 || content_size.Height < 16) return;
        if (content_size.Width == pool_size.Width && content_size.Height == pool_size.Height) return;
        const auto fmt = is_hdr_f16
            ? DirectX::DirectXPixelFormat_R16G16B16A16Float
            : DirectX::DirectXPixelFormat_B8G8R8A8UIntNormalized;
        HRESULT hr=pool->Recreate(winrt_device.Get(),fmt,buffers,content_size);
        if (FAILED(hr) && buffers!=2) {
            buffers=2;
            hr=pool->Recreate(winrt_device.Get(),fmt,buffers,content_size);
        }
        hr_check(hr,"pool->Recreate");
        pool_size = content_size;
    }

    ComPtr<Capture::IDirect3D11CaptureFrame> drain_latest(size_t& dropped,
                                                         std::vector<double>* out_sys_rel_ms = nullptr,
                                                         double* latest_ms = nullptr) {
        ComPtr<Capture::IDirect3D11CaptureFrame> cur;
        for (;;) {
            ComPtr<Capture::IDirect3D11CaptureFrame> next;
            if (!pool) break;
            hr_check(pool->TryGetNextFrame(next.GetAddressOf()), "WGC TryGetNextFrame");
            if (!next) break;
            if (latest_ms) *latest_ms = 0.0; // Never reuse a dropped frame's timestamp.
            if (out_sys_rel_ms || latest_ms) {
                ABI::Windows::Foundation::TimeSpan ts{};
                if (SUCCEEDED(next->get_SystemRelativeTime(&ts))) {
                    const double stamp = double(ts.Duration) * 1e-4;
                    if (latest_ms) *latest_ms = stamp;
                    if (out_sys_rel_ms && stamp > 0) out_sys_rel_ms->push_back(stamp);
                }
            }
            if (cur) {
                close_winrt(cur);
                ++dropped;
            }
            cur = std::move(next);
        }
        return cur;
    }

    ~WgcCapture() { stop(); }
};
