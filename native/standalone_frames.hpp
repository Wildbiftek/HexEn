#pragma once

// Included by the native player after its capture and window helpers.
// This route never opens a configuration, starts QNN or reads model files.
namespace standalone_frames {
enum class Mode { Interpolate = 0, Warp = 1 };

// Start the other mode only after the current tray and graphics worker
// have shut down. Do not inherit any model, preference or benchmark flags.
inline int switch_player(bool frames, Mode mode = Mode::Interpolate) {
    std::wstring image(32768,L'\0');
    DWORD n=GetModuleFileNameW(nullptr,image.data(),DWORD(image.size()));
    if(!n || n>=image.size()) throw std::runtime_error("Cannot resolve the HexEn executable");
    image.resize(n);
    std::wstring args = frames
        ? (mode == Mode::Warp ? L"--frame-gen-only --frame-gen-mode warp --monitor 0"
                              : L"--frame-gen-only --monitor 0")
        : L"--tray";
    auto cmd=L"\""+image+L"\" "+args;
    STARTUPINFOW si{}; si.cb=sizeof(si);
    PROCESS_INFORMATION pi{};
    if(!CreateProcessW(image.c_str(),cmd.data(),nullptr,nullptr,FALSE,CREATE_NO_WINDOW,
                       nullptr,nullptr,&si,&pi))
        throw std::runtime_error("Cannot switch HexEn modes");
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return 0;
}

// Generated BGRA test pairs use exactly the player kernel, with no display
// dependencies and no enhancement context. Input and output paths come
// from the local benchmark spec, just like the enhancement batch renderer.
inline int replay(const fs::path& spec_path,const fs::path& motion_bundle) {
    const auto spec=read_json(spec_path);
    const int w=spec.at("width"),h=spec.at("height");
    if(w<24 || h<24 || w%4 || w>8192 || h>8192) throw std::runtime_error("Invalid replay shape");
    std::unique_ptr<MotionSession> motion;
    if(!motion_bundle.empty()) motion=std::make_unique<MotionSession>(motion_bundle,true);
    returnal_fast::ThreadPool pool(4);
    hexen::midpoint::History estimator;
    estimator.network=motion.get();
    double stamp=1, gap=0;
    Json rows=Json::array();
    for(auto& frame:spec.at("frames")) {
        auto pixels=read_bytes(frame.at("in_bgra").get<std::string>());
        if(pixels.size()!=size_t(w)*h*4) throw std::runtime_error("Incorrect replay frame length");
        const double t=now_ms();
        bool emitted=estimator.make(pixels,w,h,false,1.f,1,stamp,pool,gap);
        double ms=now_ms()-t;
        if(emitted) {
            std::ofstream out(frame.at("out_bgra").get<std::string>(),std::ios::binary);
            out.write(reinterpret_cast<const char*>(estimator.output.data()),std::streamsize(pixels.size()));
            if(!out) throw std::runtime_error("Midpoint write error");
        }
        rows.push_back({{"emitted",emitted},{"ms",ms}});
        stamp+=33;
    }
    std::ofstream report(spec.at("report_json").get<std::string>());
    report<<Json{{"frames",rows},{"roll_pairs",estimator.stats.rolls},{"roll_tiles",estimator.stats.tiles},{"htp_motion",motion?motion->report():Json(nullptr)}}.dump(2);
    return report?0:1;
}

struct Window {
    HWND hwnd=nullptr;
    bool quit=false;
    static LRESULT CALLBACK dispatch(HWND w,UINT msg,WPARAM wp,LPARAM lp) {
        if(msg==WM_NCHITTEST) return HTTRANSPARENT;
        if(msg==WM_CLOSE) { PostQuitMessage(0); return 0; }
        return DefWindowProcW(w,msg,wp,lp);
    }
    void create() {
        WNDCLASSW wc{};
        wc.lpfnWndProc=dispatch;
        wc.lpszClassName=L"HexEn.StandaloneFrames";
        wc.hInstance=GetModuleHandleW(nullptr);
        if(!RegisterClassW(&wc) && GetLastError()!=ERROR_CLASS_ALREADY_EXISTS)
            throw std::runtime_error("Register standalone window");
        hwnd=CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP|WS_EX_LAYERED|WS_EX_TRANSPARENT|
                 WS_EX_TOPMOST|WS_EX_NOACTIVATE|WS_EX_TOOLWINDOW,wc.lpszClassName,L"HexEn Frame Generation",
                 WS_POPUP,0,0,1,1,nullptr,nullptr,wc.hInstance,nullptr);
        DWORD affinity=0;
        if(!hwnd || !SetLayeredWindowAttributes(hwnd,0,255,LWA_ALPHA) ||
           !SetWindowDisplayAffinity(hwnd,WDA_EXCLUDEFROMCAPTURE) ||
           !GetWindowDisplayAffinity(hwnd,&affinity) || affinity!=WDA_EXCLUDEFROMCAPTURE)
            throw std::runtime_error("Frame generation needs Windows capture exclusion");
    }
    ~Window() {
        if(hwnd) {
            UnregisterHotKey(hwnd,1);
            UnregisterHotKey(hwnd,2);
            DestroyWindow(hwnd);
        }
    }
};

struct Display {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<IDXGIFactory2> factory;
    ComPtr<IDCompositionDevice> composition;
    ComPtr<IDCompositionTarget> target;
    ComPtr<IDCompositionVisual> visual;
    ComPtr<IDXGISwapChain2> chain;
    ComPtr<ID3D11Texture2D> stage;
    PresentAdmission::Stats stats{};
    PresentAdmission admission{stats};
    hexen::midpoint::History history;
    std::vector<uint8_t> bytes;
    int width=0,height=0;
    void open(HWND window) {
        hr_check(D3D11CreateDevice(nullptr,D3D_DRIVER_TYPE_HARDWARE,nullptr,D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                     nullptr,0,D3D11_SDK_VERSION,&device,nullptr,&context),"Frame generation device");
        ComPtr<IDXGIDevice> dx;
        ComPtr<IDXGIAdapter> adapter;
        hr_check(device.As(&dx),"Frame generation DXGI");
        hr_check(dx->GetAdapter(&adapter),"Frame generation adapter");
        hr_check(adapter->GetParent(IID_PPV_ARGS(factory.GetAddressOf())),"Frame generation factory");
        hr_check(DCompositionCreateDevice(dx.Get(),IID_PPV_ARGS(composition.GetAddressOf())),"DComp");
        hr_check(composition->CreateTargetForHwnd(window,TRUE,&target),"Frame generation target");
        hr_check(composition->CreateVisual(&visual),"Frame generation visual");
        hr_check(target->SetRoot(visual.Get()),"Frame generation root");
    }
    void prepare(D3D11_TEXTURE2D_DESC desc,bool hdr) {
        if(width==int(desc.Width) && height==int(desc.Height)) return;
        if(desc.Format!=(hdr?DXGI_FORMAT_R16G16B16A16_FLOAT:DXGI_FORMAT_B8G8R8A8_UNORM))
            throw std::runtime_error("Unexpected WGC format");
        history.reset();
        admission.reset();
        stage.Reset();
        chain.Reset();
        width=int(desc.Width); height=int(desc.Height);
        desc.Usage=D3D11_USAGE_STAGING;
        desc.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
        desc.BindFlags=desc.MiscFlags=0;
        hr_check(device->CreateTexture2D(&desc,nullptr,&stage),"Frame generation staging");
        DXGI_SWAP_CHAIN_DESC1 d{};
        d.Width=desc.Width; d.Height=desc.Height;
        d.Format=desc.Format; d.SampleDesc.Count=1;
        d.BufferUsage=DXGI_USAGE_RENDER_TARGET_OUTPUT; d.BufferCount=3;
        d.Scaling=DXGI_SCALING_STRETCH;
        d.SwapEffect=DXGI_SWAP_EFFECT_FLIP_DISCARD;
        d.AlphaMode=DXGI_ALPHA_MODE_IGNORE;
        d.Flags=DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
        ComPtr<IDXGISwapChain1> swap;
        hr_check(factory->CreateSwapChainForComposition(device.Get(),&d,nullptr,&swap),"Frame generation chain");
        hr_check(swap.As(&chain),"Waitable frame generation");
        if(!admission.attach(swap.Get(),2)) throw std::runtime_error("Frame generation needs two presentation slots");
        if(hdr) {
            ComPtr<IDXGISwapChain3> color;
            hr_check(swap.As(&color),"HDR chain");
            hr_check(color->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709),"HDR color space");
        }
        hr_check(visual->SetContent(swap.Get()),"Frame generation content");
        hr_check(composition->Commit(),"Frame generation commit");
    }
    bool show(const void* pixels,int pitch) {
        ComPtr<ID3D11Texture2D> back;
        hr_check(chain->GetBuffer(0,IID_PPV_ARGS(back.GetAddressOf())),"Frame generation buffer");
        // Real frames already exist in the matching unmapped staging resource.
        // Only the generated pixels need a CPU upload.
        if(pixels) context->UpdateSubresource(back.Get(),0,nullptr,pixels,UINT(pitch),0);
        else context->CopyResource(back.Get(),stage.Get());
        DXGI_PRESENT_PARAMETERS params{};
        HRESULT status=chain->Present1(1,0,&params);
        admission.presented();
        hr_check(status,"Frame generation Present1");
        return status==S_OK;
    }
};

struct WarpDisplay {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D12CommandQueue> direct_queue;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIFactory2> factory;
    ComPtr<IDCompositionDevice> composition;
    ComPtr<IDCompositionTarget> target;
    ComPtr<IDCompositionVisual> visual;
    ComPtr<IDXGISwapChain1> swap;
    ComPtr<IDXGISwapChain2> chain;
    std::unique_ptr<Dx12Hybrid> dx12;
    PresentAdmission::Stats stats{};
    PresentAdmission admission{stats};
    HANDLE wait_timer = nullptr;
    int width = 0, height = 0;
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    double prev_stamp = 0.0, ema_gap = 0.0;

    ~WarpDisplay() {
        teardown();
        if (wait_timer) CloseHandle(wait_timer);
    }

    void open(HWND window) {
        if (device) return;
        Dx12Hybrid::create_capture(device, context, direct_queue, false);
        ComPtr<IDXGIDevice> dx;
        hr_check(device.As(&dx), "Framewarp FG DXGI");
        hr_check(dx->GetAdapter(&adapter), "Framewarp FG adapter");
        hr_check(adapter->GetParent(IID_PPV_ARGS(factory.GetAddressOf())), "Framewarp FG factory");
        hr_check(DCompositionCreateDevice(dx.Get(), IID_PPV_ARGS(composition.GetAddressOf())), "Framewarp FG DComp");
        hr_check(composition->CreateTargetForHwnd(window, TRUE, &target), "Framewarp FG target");
        hr_check(composition->CreateVisual(&visual), "Framewarp FG visual");
        hr_check(target->SetRoot(visual.Get()), "Framewarp FG root");
        if (!wait_timer) {
            wait_timer = CreateWaitableTimerExW(nullptr, nullptr,
                CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_MODIFY_STATE | SYNCHRONIZE);
        }
    }

    void reset_motion() {
        prev_stamp = 0.0;
        ema_gap = 0.0;
        if (dx12 && dx12->slip) {
            dx12->slip->motion.reset();
            dx12->slip->slot = -1;
            dx12->slip->last_real_slot = -1;
            dx12->slip->prev_real_slot = -1;
        }
    }

    void teardown() {
        dx12.reset();
        admission.reset();
        chain.Reset();
        swap.Reset();
        if (visual) visual->SetContent(nullptr);
        if (composition) composition->Commit();
        visual.Reset();
        target.Reset();
        composition.Reset();
        factory.Reset();
        adapter.Reset();
        direct_queue.Reset();
        context.Reset();
        device.Reset();
        width = 0;
        height = 0;
        fmt = DXGI_FORMAT_UNKNOWN;
        prev_stamp = 0.0;
        ema_gap = 0.0;
    }

    void prepare(D3D11_TEXTURE2D_DESC desc, bool hdr) {
        const DXGI_FORMAT want_fmt = hdr ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;
        if (desc.Format != want_fmt)
            throw std::runtime_error("Unexpected WGC format for Framewarp");
        if (desc.Width < 320 || desc.Height < 256)
            throw std::runtime_error("Framewarp requires capture size at least 320x256");
        if (width == int(desc.Width) && height == int(desc.Height) && fmt == desc.Format && dx12) return;
        dx12.reset();
        admission.reset();
        chain.Reset();
        swap.Reset();
        prev_stamp = 0.0;
        ema_gap = 0.0;
        width = int(desc.Width);
        height = int(desc.Height);
        fmt = desc.Format;

        DXGI_SWAP_CHAIN_DESC1 d{};
        d.Width = desc.Width;
        d.Height = desc.Height;
        d.Format = desc.Format;
        d.SampleDesc.Count = 1;
        d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        d.BufferCount = 3;
        d.Scaling = DXGI_SCALING_STRETCH;
        d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        d.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        d.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
        hr_check(factory->CreateSwapChainForComposition(direct_queue.Get(), &d, nullptr, &swap),
                 "Framewarp FG chain");
        hr_check(swap.As(&chain), "Waitable Framewarp FG chain");
        if (!admission.attach(swap.Get(), 2))
            throw std::runtime_error("Framewarp FG needs two presentation slots");
        if (hdr) {
            ComPtr<IDXGISwapChain3> color;
            hr_check(swap.As(&color), "Framewarp FG HDR chain");
            hr_check(color->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709), "Framewarp FG HDR color space");
        }
        hr_check(visual->SetContent(swap.Get()), "Framewarp FG content");
        hr_check(composition->Commit(), "Framewarp FG commit");

        ComPtr<ID3DBlob> cs, area_mid, camera_ps, hold_cs;
        auto [vs, ps] = LiveHybrid::bytecode(
            &cs, nullptr, nullptr,
            false, false, true, false,
            &area_mid, true, &camera_ps, false, &hold_cs,
            false, false, false, false);
        dx12 = std::make_unique<Dx12Hybrid>(
            adapter.Get(), device.Get(), context.Get(),
            desc.Width, desc.Height, vs.Get(), ps.Get(), direct_queue.Get(),
            false, false, nullptr, nullptr, nullptr,
            320u, 192u, 384u, 224u, desc.Format,
            nullptr, false, false, false, false,
            area_mid.Get(), cs.Get(), camera_ps.Get(), hold_cs.Get(),
            false, false, false);
        dx12->slip = std::make_unique<Dx12Hybrid::Slip>();
        dx12->patches_only_readback = true;
        dx12->slip->field.tracking = true;
        dx12->slip->field.acceleration = true;
        dx12->slip->field.depth = true;
        dx12->slip->field.parallax = true;
    }

    bool wait_interruptible(HANDLE wgc_ready, double target_ms) const {
        const double left = target_ms - now_ms();
        if (left <= 0.25) return true;
        if (!wait_timer) {
            const DWORD st = WaitForSingleObject(wgc_ready, DWORD(std::max(1.0, left)));
            if (st == WAIT_OBJECT_0) { SetEvent(wgc_ready); return false; }
            return true;
        }
        LARGE_INTEGER due{};
        due.QuadPart = -std::max<LONGLONG>(1, LONGLONG(left * 10000.0));
        if (!SetWaitableTimer(wait_timer, &due, 0, nullptr, nullptr, FALSE)) return false;
        HANDLE hs[2] = {wgc_ready, wait_timer};
        const DWORD st = WaitForMultipleObjects(2, hs, FALSE, DWORD(left) + 4);
        if (st != WAIT_OBJECT_0 + 1) {
            CancelWaitableTimer(wait_timer);
            if (st == WAIT_OBJECT_0) SetEvent(wgc_ready);
            return false;
        }
        return true;
    }

    bool wait_fence_interruptible(uint64_t target_serial, HANDLE wgc_ready, DWORD timeout_ms) const {
        if (!dx12 || dx12->retired() >= target_serial) return true;
        HANDLE ev = dx12->notify_draw(target_serial);
        if (!ev) return false;
        if (wgc_ready) {
            HANDLE hs[2] = {wgc_ready, ev};
            const DWORD st = WaitForMultipleObjects(2, hs, FALSE, timeout_ms);
            if (st == WAIT_OBJECT_0) { SetEvent(wgc_ready); return false; }
            return st == WAIT_OBJECT_0 + 1 && dx12->retired() >= target_serial;
        }
        return WaitForSingleObject(ev, timeout_ms) == WAIT_OBJECT_0 && dx12->retired() >= target_serial;
    }
};

inline int run(HWND input,HMONITOR monitor,int hdr_mode,int seconds,const fs::path& log,bool start_on,
               const fs::path& motion_bundle, Mode initial_mode = Mode::Interpolate) {
    if(!seconds && !log.empty()) throw std::runtime_error("Use --session-seconds with a timing log");
    if(!monitor && (!input || !IsWindow(input))) throw std::runtime_error("Open the target window before starting frame generation");
    hr_check(RoInitialize(RO_INIT_MULTITHREADED),"Frame generation WinRT");
    struct WinRT { ~WinRT(){RoUninitialize();} } runtime;
    bool back_to_player=false;
    Window w;
    std::atomic<bool> enabled{start_on};
    std::atomic<bool> warp_requested{initial_mode == Mode::Warp && motion_bundle.empty()};
    bool warp_available = motion_bundle.empty();
    bool warp_active = false;
    unified_panel::OverlayControlPanel panel;
    HexEnTray tray;
    if(!seconds && !tray.claim()) return 0;
    w.create();
    if(!seconds) {
        tray.frame_gen_only=true;
        tray.start(enabled,[&](HexEnTray::Action action) {
            if(action==HexEnTray::Exit) w.quit=true;
            if(action==HexEnTray::SwitchPlayer) { back_to_player=true; w.quit=true; }
            if(action==HexEnTray::Panel) panel.toggle();
            if(action==HexEnTray::Toggle) {
                enabled=!enabled.load();
                tray.refresh();
            }
            if(action==HexEnTray::Reveal) panel.show(true);
        });
        RegisterHotKey(w.hwnd,3,MOD_NOREPEAT,VK_INSERT);
        RegisterHotKey(w.hwnd,1,MOD_CONTROL|MOD_ALT|MOD_NOREPEAT,VK_F8);
        RegisterHotKey(w.hwnd,2,MOD_CONTROL|MOD_ALT|MOD_NOREPEAT,VK_F12);
    }
    std::unique_ptr<MotionSession> motion;
    if(!motion_bundle.empty()) motion=std::make_unique<MotionSession>(motion_bundle,true);
    Display d;
    d.history.network=motion.get();
    WarpDisplay wd;
    WgcCapture capture;
    auto activate_display = [&](bool want_warp) {
        capture.stop();
        if (want_warp && warp_available) {
            try {
                if (d.visual) { d.visual->SetContent(nullptr); if (d.composition) d.composition->Commit(); }
                d.chain.Reset(); d.stage.Reset(); d.width = 0; d.height = 0;
                wd.open(w.hwnd);
                capture.attach_device(wd.device.Get());
                warp_active = true;
                return;
            } catch (const std::exception& ex) {
                std::fprintf(stderr, "[frame-gen] Framewarp DX12 unavailable (%s); falling back to Interpolate.\n", ex.what());
                wd.teardown();
                warp_available = false;
                warp_requested = false;
            }
        }
        wd.teardown();
        if (!d.device) d.open(w.hwnd);
        capture.attach_device(d.device.Get());
        warp_active = false;
    };
    activate_display(warp_requested.load());
    HMONITOR screen=monitor?monitor:MonitorFromWindow(input,MONITOR_DEFAULTTONEAREST);
    auto info=hexen_hdr::query_monitor_hdr_info(screen);
    bool hdr=hdr_mode==int(hexen_hdr::HdrMode::On) ||
             (hdr_mode==int(hexen_hdr::HdrMode::Auto) && info.hdr_enabled);
    float inv_white=80.f/std::clamp(float(info.sdr_white_nits),80.f,480.f);
    returnal_fast::ThreadPool pool(4);
    const auto begin=now_ms();
    size_t dropped=0, originals=0, generated=0;
    double last=0, cost=0, check_mode=0;
    int measured=0;
    if(!seconds) {
        unified_panel::PanelHooks controls;
        controls.standalone=true;
        controls.folded_strips=3;
        controls.get_enabled=[&]{return enabled.load();};
        controls.set_enabled=[&](bool on){enabled=on;tray.refresh();};
        controls.can_framewarp=[&]{return warp_available && !motion;};
        controls.framewarp=[&]{return warp_requested.load();};
        controls.toggle_framewarp=[&]{
            if(!warp_available || motion) return;
            warp_requested = !warp_requested.load();
        };
        controls.switch_player=[&]{back_to_player=true;w.quit=true;};
        controls.get_telemetry=[&]{
            unified_panel::PanelTelemetry t;
            t.width=warp_active?wd.width:d.width;
            t.height=warp_active?wd.height:d.height;
            t.hdr_active=hdr;
            t.capture_status=monitor?"Whole display":"Window capture";
            t.capture_detail=std::to_string(originals)+" real    "+std::to_string(generated)+
                             (warp_active?" warped":" generated");
            t.total_ms=cost/std::max(1,measured);
            t.header_title=warp_active?"DX12 CameraField":(motion?"V81 tile refinement":"Native matcher");
            return t;
        };
        panel.create(GetModuleHandleW(nullptr),{},{},std::move(controls),false);
    }
    RECT shown{};
    auto hide=[&] {
        if(IsWindowVisible(w.hwnd)) ShowWindow(w.hwnd,SW_HIDE);
        d.history.reset();
        wd.reset_motion();
    };
    auto foreground=[&] {
        return monitor || (IsWindowVisible(input) && !IsIconic(input) &&
                           GetAncestor(GetForegroundWindow(),GA_ROOT)==GetAncestor(input,GA_ROOT));
    };
    while(!w.quit && (!seconds || now_ms()-begin<seconds*1000.)) {
        MSG msg{};
        while(PeekMessageW(&msg,nullptr,0,0,PM_REMOVE)) {
            if(msg.message==WM_QUIT) w.quit=true;
            else if(msg.message==WM_HOTKEY && msg.wParam==3) panel.toggle();
            else if(msg.message==WM_HOTKEY && msg.wParam==2) w.quit=true;
            else if(msg.message==WM_HOTKEY && msg.wParam==1) {enabled=!enabled.load(); tray.refresh();}
            else {TranslateMessage(&msg); DispatchMessageW(&msg);}
        }
        if(w.quit || (input && !IsWindow(input))) break;
        if(warp_requested.load() != warp_active) {
            hide();
            activate_display(warp_requested.load());
        }
        if(!enabled || !foreground()) {
            hide();
            if(capture.session) capture.stop();
            MsgWaitForMultipleObjects(0,nullptr,FALSE,100,QS_ALLINPUT);
            continue;
        }
        RECT rect{};
        if(monitor) {
            MONITORINFO mi{sizeof(mi)};
            if(!GetMonitorInfoW(monitor,&mi)) break;
            rect=mi.rcMonitor;
        } else if(FAILED(DwmGetWindowAttribute(input,DWMWA_EXTENDED_FRAME_BOUNDS,&rect,sizeof(rect)))) {
            if(!GetWindowRect(input,&rect)) break;
        }
        if(now_ms()-check_mode>1000) {
            check_mode=now_ms();
            const auto current=monitor?monitor:MonitorFromWindow(input,MONITOR_DEFAULTTONEAREST);
            auto color=hexen_hdr::query_monitor_hdr_info(current);
            if(current!=screen || (hdr_mode==int(hexen_hdr::HdrMode::Auto) && color.queried_ok && hdr!=color.hdr_enabled)) {
                hide();
                capture.stop();
                screen=current;
                if(hdr_mode==int(hexen_hdr::HdrMode::Auto)) hdr=color.hdr_enabled;
                d.width=0;
                wd.width=0;
            }
            if(color.queried_ok) inv_white=80.f/std::clamp(float(color.sdr_white_nits),80.f,480.f);
        }
        if(!capture.session) capture.start_target(input,monitor,false,hdr);
        if(hdr && !capture.is_hdr_f16) throw std::runtime_error("HDR capture unavailable");
        if(capture.signal->closed) break;
        HANDLE ready=capture.signal->handle;
        if(MsgWaitForMultipleObjects(1,&ready,FALSE,40,QS_ALLINPUT)!=WAIT_OBJECT_0) {
            if(now_ms()-last>250) hide();
            continue;
        }
        double stamp=0;
        auto frame=capture.drain_latest(dropped,nullptr,&stamp);
        if(!frame) continue;
        ABI::Windows::Graphics::SizeInt32 size{};
        hr_check(frame->get_ContentSize(&size),"Frame generation size");
        if(size.Width<24 || size.Height<24) {close_winrt(frame); hide(); continue;}
        if(size.Width!=capture.pool_size.Width || size.Height!=capture.pool_size.Height) {
            hide();
            close_winrt(frame);
            capture.recreate_if_resized(size);
            continue;
        }
        ComPtr<DirectX::Direct3D11::IDirect3DSurface> surface;
        ComPtr<Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess> access;
        ComPtr<ID3D11Texture2D> image;
        hr_check(frame->get_Surface(&surface),"Frame generation surface");
        hr_check(surface.As(&access),"Frame generation access");
        hr_check(access->GetInterface(IID_PPV_ARGS(image.GetAddressOf())),"Frame generation texture");
        D3D11_TEXTURE2D_DESC desc{};
        image->GetDesc(&desc);

        if (warp_active) {
            if (desc.Width < 320 || desc.Height < 256) {
                close_winrt(frame);
                hide();
                continue;
            }
            try {
                wd.prepare(desc, hdr);
            } catch (const std::exception& ex) {
                close_winrt(frame);
                std::fprintf(stderr, "[frame-gen] Framewarp prepare failed (%s); switching to Interpolate.\n", ex.what());
                hide();
                warp_available = false;
                warp_requested = false;
                activate_display(false);
                continue;
            }
            if (!EqualRect(&rect, &shown) || !IsWindowVisible(w.hwnd)) {
                wd.reset_motion();
                SetWindowPos(w.hwnd, HWND_TOPMOST, rect.left, rect.top, wd.width, wd.height, SWP_NOACTIVATE);
                shown = rect;
            }
            Dx12Hybrid::Lease lease;
            uint64_t pending_done = 0;
            struct FrameLeaseGuard {
                WarpDisplay& wd;
                Dx12Hybrid::Lease& lease;
                decltype(frame)& f;
                uint64_t& done_serial;
                ~FrameLeaseGuard() {
                    if (done_serial && wd.dx12) wd.wait_fence_interruptible(done_serial, nullptr, 100);
                    if (lease.owner) lease.release();
                    if (f) close_winrt(f);
                }
            } guard{wd, lease, frame, pending_done};
            if (!wd.dx12->begin(image.Get(), 0, 0, &lease)) continue;
            const int slot_idx = wd.dx12->pending;
            auto& slot = wd.dx12->ring[slot_idx];
            const float white_scale = 1.0f / std::max(0.01f, inv_white);
            LiveHybrid::Settings params{wd.width, wd.height, wd.width, wd.height, 0, hdr ? 1 : 0,
                                        hdr ? white_scale : 1.0f, 1};
            wd.dx12->render(wd.swap.Get(), params, LiveHybrid::Alignment{}, false, false,
                            nullptr, nullptr, false);
            pending_done = slot.done;
            wd.admission.acquire(false, 0, true);
            if (!foreground()) { hide(); continue; }
            DXGI_PRESENT_PARAMETERS pp{};
            HRESULT st_real = wd.swap->Present1(1, 0, &pp);
            wd.admission.presented();
            hr_check(st_real, "Framewarp FG real Present1");
            const double presented_at = now_ms();
            if (st_real == S_OK) {
                if (!IsWindowVisible(w.hwnd)) ShowWindow(w.hwnd, SW_SHOWNOACTIVATE);
                ++originals;
                last = presented_at;
            } else {
                hide();
                continue;
            }
            const double frame_ts = stamp > 0.0 ? stamp : presented_at;
            const double dt = (wd.prev_stamp > 0.0 && frame_ts > wd.prev_stamp) ? (frame_ts - wd.prev_stamp) : 0.0;
            wd.prev_stamp = frame_ts;
            if (dt >= 6.0 && dt <= 120.0)
                wd.ema_gap = (wd.ema_gap > 0.0) ? (0.7 * wd.ema_gap + 0.3 * dt) : dt;
            else if (dt > 120.0)
                wd.ema_gap = 0.0;

            // Wait interruptibly for this frame's proxy/draw retirement (~0.8-1.5 ms) so a new WGC frame always wins.
            if (!wd.wait_fence_interruptible(slot.done, ready, 12)) {
                wd.wait_fence_interruptible(slot.done, nullptr, 50);
                continue;
            }
            const double tm0 = now_ms();
            const auto pred = wd.dx12->read_motion(slot, frame_ts);
            cost += now_ms() - tm0;
            ++measured;

            DCOMPOSITION_FRAME_STATISTICS fs{};
            double period = 0.0;
            if (SUCCEEDED(wd.composition->GetFrameStatistics(&fs)) && fs.currentCompositionRate.Numerator) {
                period = 1000.0 * fs.currentCompositionRate.Denominator / fs.currentCompositionRate.Numerator;
            }
            if (pred.packed() != 0 && period >= 4.0 && period <= 21.0 &&
                wd.ema_gap >= period * 1.8 && wd.ema_gap <= 120.0 && foreground()) {
                const double due = presented_at + std::min(wd.ema_gap * 0.5, period * 1.35);
                if (wd.wait_interruptible(ready, due) && foreground() && wd.admission.try_redraw()) {
                    wd.dx12->fill(wd.swap.Get(), slot, pred.packed(), true);
                    pending_done = slot.done;
                    HRESULT st_fill = wd.swap->Present1(1, 0, &pp);
                    wd.admission.presented();
                    hr_check(st_fill, "Framewarp FG fill Present1");
                    if (st_fill == S_OK) ++generated;
                }
            }
            continue;
        }

        d.prepare(desc,hdr);
        d.context->CopyResource(d.stage.Get(),image.Get());
        close_winrt(frame);
        const int stride=(d.width+3)&~3, bpp=hdr?8:4, pitch=stride*bpp;
        d.bytes.resize(size_t(pitch)*d.height);
        D3D11_MAPPED_SUBRESOURCE map{};
        hr_check(d.context->Map(d.stage.Get(),0,D3D11_MAP_READ,0,&map),"Frame generation readback");
        for(int y=0;y<d.height;++y) {
            auto out=d.bytes.data()+size_t(y)*pitch;
            std::memcpy(out,static_cast<const uint8_t*>(map.pData)+size_t(y)*map.RowPitch,d.width*bpp);
            for(int x=d.width;x<stride;++x) std::memcpy(out+x*bpp,out+(d.width-1)*bpp,bpp);
        }
        d.context->Unmap(d.stage.Get(),0);
        if(!EqualRect(&rect,&shown) || !IsWindowVisible(w.hwnd)) {
            d.history.reset();
            SetWindowPos(w.hwnd,HWND_TOPMOST,rect.left,rect.top,d.width,d.height,SWP_NOACTIVATE);
            shown=rect;
        }
        const auto start=now_ms();
        double gap=0;
        bool pair=d.history.make(d.bytes,stride,d.height,hdr,inv_white,1,stamp>0?stamp:start,pool,gap,true);
        cost+=now_ms()-start;
        ++measured;
        if(!foreground()) {hide();continue;}
        DCOMPOSITION_FRAME_STATISTICS fs{};
        if(pair && SUCCEEDED(d.composition->GetFrameStatistics(&fs)) && fs.currentCompositionRate.Numerator) {
            const double period=1000.*fs.currentCompositionRate.Denominator/fs.currentCompositionRate.Numerator;
            if(period>=4 && period<=21 && gap>=period*1.8 && d.admission.try_redraw()) {
                if(d.show(d.history.output.data(),pitch)) ++generated;
            }
        }
        d.admission.acquire(false,0,true);
        if(!foreground()) {hide();continue;}
        if(d.show(nullptr,pitch)) {
            if(!IsWindowVisible(w.hwnd)) ShowWindow(w.hwnd,SW_SHOWNOACTIVATE);
            ++originals;
            last=now_ms();
        } else hide();
    }
    hide();
    if(!log.empty()) {
        if(log.has_parent_path()) fs::create_directories(log.parent_path());
        std::ofstream report(log);
        const int rep_w = warp_active ? wd.width : d.width;
        const int rep_h = warp_active ? wd.height : d.height;
        const auto rep_timeouts = warp_active ? wd.stats.timeouts : d.stats.timeouts;
        report<<Json{{"frame_gen_only",true},{"frame_gen_mode",warp_active?"warp":"interpolate"},
                     {"npu_calls",motion?motion->report().at("executed"):Json(0)},
                     {"htp_motion",motion?motion->report():Json(nullptr)},{"originals",originals},{"generated",generated},
                     {"elapsed_ms",now_ms()-begin},{"width",rep_w},{"height",rep_h},{"hdr",hdr},
                     {"superseded",dropped},{"admission_timeouts",rep_timeouts},
                     {"roll_checks",d.history.stats.checked},{"roll_pairs",d.history.stats.rolls},{"roll_tiles",d.history.stats.tiles},
                     {"mean_motion_ms",cost/std::max(1,measured)}}.dump(2);
        if(!report) throw std::runtime_error("Write standalone timing report");
    }
    panel.destroy();
    wd.teardown();
    if(back_to_player) {
        capture.stop();
        tray.close();
        return switch_player(false);
    }
    return seconds && !originals ? 2 : 0;
}
} // namespace standalone_frames
