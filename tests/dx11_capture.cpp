// Windowed D3D11 capture fixture. No game, desktop screenshot or shared device.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include "../native/hexen_cooperative.hpp"
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <cstdio>
#include <cmath>
#include <cwchar>
#include <vector>
#include <atomic>
#include <thread>

// Optional x64 workload for Windows on Arm. Workers touch only their own
// state and sleep between bursts. Always stop them on error or window close.
struct GameLoad {
    std::atomic<bool> stop{false};
    std::vector<std::thread> workers;
    void start() {
        for (unsigned i=0;i<12;++i) workers.emplace_back([this,i] {
            volatile unsigned checksum=i+1;
            LARGE_INTEGER freq{}, t0{}, t1{};
            QueryPerformanceFrequency(&freq);
            while (!stop.load(std::memory_order_relaxed)) {
                QueryPerformanceCounter(&t0);
                do {
                    unsigned n=checksum;
                    for (int j=0;j<4096;++j) n=(n^(n>>11))*1664525u+1013904223u;
                    checksum=n;
                    QueryPerformanceCounter(&t1);
                } while (t1.QuadPart-t0.QuadPart < freq.QuadPart/200 && !stop.load(std::memory_order_relaxed));
                Sleep(2+i%3);
            }
        });
    }
    ~GameLoad() {
        stop=true;
        for(auto& t:workers) t.join();
    }
};
using Microsoft::WRL::ComPtr;

int wmain(int argc, wchar_t** argv) {
    const bool timed_args = argc == 9 || argc == 10;
    const bool interactive = timed_args && !std::wcscmp(argv[1], L"focus-probe");
    const bool timed = interactive || (timed_args && !std::wcscmp(argv[1], L"timed-probe"));
    const bool probe = timed || (argc == 9 && !std::wcscmp(argv[1], L"probe"));
    if (argc != 2 && !probe) return 2;
    const bool linear = probe && _wtoi(argv[7]) != 0;
    const int stress = probe ? _wtoi(argv[8]) : 0;
    const bool pacing = std::wcscmp(argv[1], L"pacing") == 0;
    const bool mixed = std::wcscmp(argv[1], L"repeats")==0;
    const bool half = std::wcscmp(argv[1], L"half-refresh")==0;
    const bool waves = std::wcscmp(argv[1], L"waves")==0;
    const bool capped = std::wcscmp(argv[1], L"bandwidth-30")==0;
    const bool shallow = (timed && (stress==3 || stress==4 || stress==6)) || std::wcscmp(argv[1], L"bandwidth-wait")==0;
    const bool fine = (timed && stress==7) || std::wcscmp(argv[1], L"bandwidth-fine")==0;
    const bool slices = (timed && (stress==5 || stress==6 || stress==8 || stress==9)) || fine || std::wcscmp(argv[1], L"bandwidth-slices")==0;
    const bool flush = slices || std::wcscmp(argv[1], L"bandwidth-flush")==0;
    const bool bandwidth = flush || capped || (shallow && !timed) || waves ||
                           (timed && stress==4) || stress==2 || std::wcscmp(argv[1], L"bandwidth")==0;
    const bool fractional = std::wcscmp(argv[1], L"fractional")==0;
    const bool focus = interactive || fractional || std::wcscmp(argv[1], L"focus")==0;
    const bool away = std::wcscmp(argv[1], L"away")==0;
    const bool busy = focus || mixed || half || bandwidth || std::wcscmp(argv[1], L"busy")==0;
    // Long recovery sessions need their source to outlive the player's final bucket.
    const int lifetime = timed && argc == 10 ? _wtoi(argv[9]) : (busy || probe || away ? 120 : 30);
    if (lifetime < 1 || lifetime > 360) return 2;
    const bool scroll = busy || probe || std::wcscmp(argv[1], L"scroll") == 0;
    const bool flip = scroll || pacing || std::wcscmp(argv[1], L"flip") == 0;
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    const int w=probe ? _wtoi(argv[2]) : scroll ? 2880 : 960;
    const int h=probe ? _wtoi(argv[3]) : scroll ? 1800 : 540;
    const int interval=probe ? _wtoi(argv[6]) : 1;
    if (w<320 || h<180 || w>8192 || h>8192 || interval<1 || interval>4) return 2;
    RECT rect{0, 0, w, h};
    const DWORD style = flip ? WS_POPUP : WS_OVERLAPPEDWINDOW;
    const DWORD ex = (focus || away) ? WS_EX_APPWINDOW : WS_EX_NOACTIVATE;
    AdjustWindowRectEx(&rect, style, FALSE, ex);
    HWND target = CreateWindowExW(ex, L"STATIC", away ? L"HexEn focus control" : L"HexEn DX11 capture test", style,
        probe ? _wtoi(argv[4]) : scroll ? 0 : 80, probe ? _wtoi(argv[5]) : scroll ? 0 : 70,
        rect.right-rect.left, rect.bottom-rect.top, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!target) return 3;
    DXGI_SWAP_CHAIN_DESC desc{};
    desc.BufferDesc.Width = w;
    desc.BufferDesc.Height = h;
    desc.BufferDesc.Format = linear ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.SampleDesc.Count = 1;
    desc.Windowed = TRUE;
    desc.OutputWindow = target;
    desc.SwapEffect = flip ? DXGI_SWAP_EFFECT_FLIP_DISCARD : DXGI_SWAP_EFFECT_DISCARD;
    if (shallow) desc.Flags=DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    ComPtr<IDXGISwapChain> chain;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> ctx;
    if (FAILED(D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, &desc, &chain, &device, nullptr, &ctx)))
        return 4;
    // Synthetic producer controls only. Neither affects the player or a game.
    HANDLE timer=nullptr;
    hexen::coop::FrameSlot slot;
    hexen::coop::Dx11 limiter;
    const unsigned group=fine ? 17u : (timed && stress==8 ? 68u : (timed && stress==9 ? 8u : 34u));
    if (slices && !limiter.start(ctx.Get(),{group,2,1000})) return 15;
    if (shallow && !slot.attach(chain.Get())) return 11;
    if (capped) {
        timer=CreateWaitableTimerExW(nullptr,nullptr,CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                     TIMER_MODIFY_STATE|SYNCHRONIZE);
        if (!timer) return 12;
    }
    ComPtr<ID3D11Texture2D> buffer;
    ComPtr<ID3D11DeviceContext1> rects;
    if (probe && FAILED(ctx.As(&rects))) return 9;
    if (linear) {
        ComPtr<IDXGISwapChain3> sc;
        if (FAILED(chain.As(&sc)) || FAILED(sc->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709))) return 10;
    }
    ComPtr<ID3D11RenderTargetView> view;
    if (FAILED(chain->GetBuffer(0, IID_PPV_ARGS(&buffer))) ||
        FAILED(device->CreateRenderTargetView(buffer.Get(), nullptr, &view))) return 5;
    // A dim, seamless scrolling test card. Upload it once, then copy a
    // moving crop on the GPU so CPU pixel generation cannot skew timing.
    ComPtr<ID3D11Texture2D> card;
    if (scroll) {
        D3D11_TEXTURE2D_DESC tex{};
        tex.Width=w+1024; tex.Height=h+(timed && (stress==24 || stress==25)?256:0); tex.Format=desc.BufferDesc.Format;
        tex.MipLevels=tex.ArraySize=tex.SampleDesc.Count=1;
        std::vector<unsigned> pixels(size_t(tex.Width)*tex.Height);
        for (int y=0;y<int(tex.Height);++y) for (int x=0;x<int(tex.Width);++x) {
            if(timed && stress==21) {
                // A 14 px pan is 3.5 samples at the middle level. Several
                // nonparallel waves wrap at 1024 px without a visible seam.
                const double t=(x&1023)*(6.283185307179586/1024);
                unsigned l=unsigned(113+41*std::sin(36*t+.078*y)+26*std::cos(7*t-.208*y)+
                                     18*std::sin(17*t-.068*y)+19*std::cos(15*t+.178*y));
                pixels[size_t(y)*tex.Width+x]=0xff000000u | (l<<16) | (l<<8) | l;
                continue;
            }
            if(timed && ((stress>=10 && stress<=20) || stress==22 || stress==23 || stress==24 || stress==25)) {
                // Seamless textured card shared by the motion tests.
                unsigned key=unsigned((x&1023)+1024*(stress>=24?(y&255):y));
                key=(key^(key>>16))*0x7feb352du;
                key=(key^(key>>15))*0x846ca68bu;
                unsigned l=45+((key^(key>>16))&63)+((x/16+y/16)%2)*85;
                pixels[size_t(y)*tex.Width+x]=0xff000000u | ((l+24)<<16) | (l<<8) | (l-14);
                continue;
            }
            if(fractional) {
                // Five pixels per source frame gives a 2.5 pixel midpoint.
                // Integer cycles per 1024 pixels keep the wrap seamless.
                const double phase=(x&1023)*(6.283185307179586/1024);
                unsigned l=unsigned(105+25*std::sin(phase*17+y*.07)+
                                      28*std::cos(phase*31-y*.14)+19*std::sin(phase*83+y*.11));
                pixels[size_t(y)*tex.Width+x]=0xff000000u | ((l+24)<<16) | (l<<8) | (l-14);
                continue;
            }
            const unsigned u=(x+y/4)&1023;
            const unsigned v=((u/71)*13+(y/57)*7)%32;
            const unsigned line=(u%71<3 || y%57<3) ? 28 : 0;
            pixels[size_t(y)*tex.Width+x]=0xff000000u | ((9+v+line)<<16) |
                ((22+v+line)<<8) | (40+v+line);
        }
        std::vector<unsigned short> fp;
        if (linear) {
            fp.reserve(pixels.size()*4);
            for (unsigned p:pixels) {
                for (int shift:{16,8,0}) fp.push_back(0x2100+((p>>shift)&255)*24);
                fp.push_back(0x3c00);
            }
        }
        D3D11_SUBRESOURCE_DATA data{linear ? (void*)fp.data() : (void*)pixels.data(),tex.Width*(linear?8u:4u),0};
        if (FAILED(device->CreateTexture2D(&tex,&data,&card))) return 7;
    }
    ComPtr<ID3D11Texture2D> scratch[2];
    if (bandwidth) {
        D3D11_TEXTURE2D_DESC d{};
        d.Width=w; d.Height=h; d.Format=desc.BufferDesc.Format;
        d.MipLevels=d.ArraySize=d.SampleDesc.Count=1;
        d.Usage=D3D11_USAGE_DEFAULT;
        for (auto& s:scratch) if (FAILED(device->CreateTexture2D(&d,nullptr,&s))) return 8;
    }
    ShowWindow(target, (focus || away) ? SW_SHOW : SW_SHOWNOACTIVATE);
    if (focus || away) SetForegroundWindow(target);
    std::printf("%llu\n", (unsigned long long)(uintptr_t)target);
    std::fflush(stdout);
    GameLoad load;
    if (probe ? stress!=0 : busy) load.start();
    LARGE_INTEGER freq{},stamp{};
    QueryPerformanceFrequency(&freq);
    std::vector<LONGLONG> starts,admit,sample;
    starts.reserve(20000);
    const auto start = GetTickCount64();
    LONGLONG next=0;
    unsigned frame = 0, travel = 0;
    MSG msg{};
    while (IsWindow(target) && GetTickCount64()-start < 1000ULL*lifetime) {
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
        if (!IsWindow(target)) break;
        if (timed) { QueryPerformanceCounter(&stamp); admit.push_back(stamp.QuadPart); }
        if (shallow && slot.wait(1000)!=hexen::coop::Status::active) return 13;
        if (timer) {
            QueryPerformanceCounter(&stamp);
            if (next>stamp.QuadPart) {
                LARGE_INTEGER due{};
                due.QuadPart=-1-(next-stamp.QuadPart)*10000000/freq.QuadPart;
                if (!SetWaitableTimer(timer,&due,0,nullptr,nullptr,FALSE) ||
                    WaitForSingleObject(timer,1000)!=WAIT_OBJECT_0) return 14;
                QueryPerformanceCounter(&stamp);
            }
            // No catch-up burst after a missed deadline.
            next=stamp.QuadPart+freq.QuadPart/30;
        }
        if (timed) { QueryPerformanceCounter(&stamp); sample.push_back(stamp.QuadPart); }
        // A slow triangle wave gives the idle detector real, low-contrast changes.
        int phase = int((GetTickCount64()-start)/32%100);
        if (phase>50) phase=100-phase;
        // Alternate full-rate and ~30 Hz animation. The first interval allows
        // for model startup before measuring the downshift and recovery.
        const auto elapsed = GetTickCount64()-start;
        const bool slow = pacing && elapsed>=5500 && elapsed<8500;
        if (pacing) {
            phase=int(frame++%100);
            if (phase>50) phase=100-phase;
            phase=(phase*4)%50;
        }
        const float color[4]{.12f, .16f + phase*.006f, .29f + phase*.005f, 1.f};
        // Each presented frame lasts this many refreshes. Move the next
        // frame by the same number of pixels to keep a constant velocity.
        constexpr UINT cadence[]={2,4,3,4};
        // Hold one extra refresh then catch up on the next frame. The
        // total distance and time stay constant across each 60-frame cycle.
        const UINT ticks=timed && stress==20 ? (frame%60==30?3u:frame%60==31?1u:2u) :
                         timed && stress==13?cadence[frame%4]:UINT(interval);
        if (scroll) {
            // Load 15 stops the patch for 60 frames, then moves it for 60.
            const UINT steps=(frame/120)*60+(frame%120>60?frame%120-60:0);
            const UINT x=timed && stress==21?(frame*14)%1024:timed && stress==18?(1024-(frame*64)%1024)%1024:timed && stress==17?(frame*40)%1024:
                timed && stress==16?(frame*12)%1024:timed && stress==11?0:timed && stress==12?(frame*5)%1024:
                timed && stress==15?(steps*4)%1024:timed && stress==20?(travel*2)%1024:timed && stress==13?travel:
                timed && (stress==10 || stress==14)?(frame*4)%1024:((mixed ? frame-frame/4 : frame)*(fractional?5:6))%1024;
            ++frame;
            travel=(travel+ticks)%1024;
            const D3D11_BOX box{x,0,0,x+UINT(w),UINT(h),1};
            if (bandwidth) {
                // Dependent full-frame GPU copies. Keep the cost bounded and
                // the final pixels identical to the scrolling card.
                ctx->CopySubresourceRegion(scratch[0].Get(),0,0,0,0,card.Get(),0,&box);
                // The waves fixture alternates low, sustained and transient
                // pressure. Use even counts to keep the final image identical.
                const auto phase_ms=elapsed%18000;
                const int copies=!waves ? 272 : phase_ms<5000 ? 0 : phase_ms<9000 ? 272 :
                                 phase_ms<14000 ? (phase_ms%1000<250 ? 848 : 464) : 0;
                for (int i=0;i<copies;++i) {
                    ctx->CopyResource(scratch[1-i%2].Get(),scratch[i%2].Get());
                    // Same 272 copies. Flush controls submission granularity,
                    // fences independently bound the producer's lead to two batches.
                    if (slices) {
                        if (limiter.step(i+1==copies)!=hexen::coop::Status::active) return 16;
                    } else if (flush && (i+1)%34==0) ctx->Flush();
                }
                ctx->CopyResource(buffer.Get(),scratch[0].Get());
            } else if(timed && (stress==24 || stress==25)) {
                // Sample a known yaw, roll and expansion field at the 15
                // tile centers. The top row stays fixed under the HUD.
                for(int row=0;row<3;++row) for(int col=0;col<5;++col) {
                    const int u=col-2,v=row-1;
                    // Two interior tiles have different apparent depths.
                    const int twice=stress==25 && !v ? (u==-1?4:u==1?3:2) : 2;
                    const UINT sx=row?((frame-1)*((2+u*u-2*v+u)*twice/2))&1023u:0;
                    const UINT sy=row?((frame-1)*((u*v+2*u+v)*twice/2))&255u:0;
                    const UINT l=col*w/5,t=row*h/3;
                    const D3D11_BOX box{sx+l,sy+t,0,sx+UINT((col+1)*w/5),sy+UINT((row+1)*h/3),1};
                    ctx->CopySubresourceRegion(buffer.Get(),0,l,t,0,card.Get(),0,&box);
                }
            } else if(timed && (stress==22 || stress==23)) {
                // Both depth edges bend at the middle column. Each visible
                // layer has a pair of tips without two straight neighbors.
                // Integral of periodic 2,4,6,8,6,4 and 8,12,16,20,16,12 ramps.
                constexpr UINT farOffset[]={0,2,6,12,20,26},nearOffset[]={0,8,20,36,56,72};
                const UINT index=frame-1;
                const UINT a=(stress==22?index*5:(index/6)*30+farOffset[index%6])%1024;
                const UINT b=(stress==22?index*12:(index/6)*84+nearOffset[index%6])%1024;
                const UINT left=UINT(w)*2/5,top=UINT(h)*2/3;
                const D3D11_BOX base{a,0,0,a+UINT(w),UINT(h),1};
                const D3D11_BOX upper{b,0,0,b+left,top,1};
                const D3D11_BOX lower{b+left,top,0,b+UINT(w),UINT(h),1};
                ctx->CopySubresourceRegion(buffer.Get(),0,0,0,0,card.Get(),0,&base);
                ctx->CopySubresourceRegion(buffer.Get(),0,0,0,0,card.Get(),0,&upper);
                ctx->CopySubresourceRegion(buffer.Get(),0,left,top,0,card.Get(),0,&lower);
            } else if(timed && stress==19) {
                // Two depth layers and a stationary HUD. The lower-right
                // foreground slides over detail moving at a different speed.
                const UINT farX=((frame-1)*5)%1024, nearX=((frame-1)*12)%1024;
                const UINT left=UINT(w)*2/5, top=UINT(h)*2/3;
                const D3D11_BOX background{farX,0,0,farX+UINT(w),UINT(h),1};
                const D3D11_BOX foreground{nearX+left,top,0,nearX+UINT(w),UINT(h),1};
                ctx->CopySubresourceRegion(buffer.Get(),0,0,0,0,card.Get(),0,&background);
                ctx->CopySubresourceRegion(buffer.Get(),0,left,top,0,card.Get(),0,&foreground);
            } else if(timed && (stress==14 || stress==15)) {
                const D3D11_BOX fixed{0,0,0,UINT(w),UINT(h),1};
                const D3D11_BOX patch{x,0,0,x+UINT(w/8),UINT(h/8),1};
                ctx->CopySubresourceRegion(buffer.Get(),0,0,0,0,card.Get(),0,&fixed);
                ctx->CopySubresourceRegion(buffer.Get(),0,w/2,h/2,0,card.Get(),0,&patch);
            } else ctx->CopySubresourceRegion(buffer.Get(),0,0,0,0,card.Get(),0,&box);
        } else ctx->ClearRenderTargetView(view.Get(), color);
        if (probe) {
            // Four known base levels under the blend chart and a 16-bit source ID.
            for (int j=0;j<4;++j) {
                const float v=j==0?.5f:j==1?.0625f:j==2?.875f:linear?1.5f:1.f;
                const float c[]={v,v,v,1.f};
                D3D11_RECT r{j*w/4,0,(j+1)*w/4,h/4};
                rects->ClearView(view.Get(),c,&r,1);
            }
            for (unsigned j=0;j<16;++j) {
                const float v=(frame>>j)&1 ? 1.f:0.f;
                const float c[]={v,v,v,1.f};
                D3D11_RECT r{LONG(j*4),h-4,LONG(j*4+4),h};
                rects->ClearView(view.Get(),c,&r,1);
            }
        }
        // A separate mode keeps the legacy return timestamps intact. The
        // rolling card ID starts at one and indexes this list of Present calls.
        if (timed) QueryPerformanceCounter(&stamp);
        if (FAILED(chain->Present(slow || away || fractional ? 4 : half ? 2 : ticks,0))) return 6;
        if (busy || probe) {
            if (!timed) QueryPerformanceCounter(&stamp);
            starts.push_back(stamp.QuadPart);
        }
    }
    if (timer) CloseHandle(timer);
    if (IsWindow(target)) DestroyWindow(target);
    if (busy || probe) {
        for (size_t i=0;i<starts.size();++i) {
            if (timed) std::printf("%.9f %.9f ",double(admit[i])/freq.QuadPart,double(sample[i])/freq.QuadPart);
            std::printf(timed ? "%.9f\n" : "%.6f\n",double(starts[i])/freq.QuadPart);
        }
    }
    return 0;
}
