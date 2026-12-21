// Metadata-only WGC interop probe. Only capture the window this process creates.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <d3d11on12.h>
#include <dxgi1_6.h>
#include <roapi.h>
#include <winstring.h>
#define boolean bool
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#undef boolean
#include <wrl/client.h>
#include <atomic>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <vector>
#include "correction_cadence.hpp"
namespace Capture = ABI::Windows::Graphics::Capture;
namespace DirectX = ABI::Windows::Graphics::DirectX;
using Microsoft::WRL::ComPtr;

namespace {
double now_ms() { return double(GetTickCount64()); }
void hr_check(HRESULT hr, const char* op) {
    if (FAILED(hr)) {
        std::ostringstream s;
        s << op << " HRESULT 0x" << std::hex << unsigned(hr);
        throw std::runtime_error(s.str());
    }
}
#include "wgc_capture.hpp"

void probe(HWND window, bool on12) {
    ComPtr<ID3D12Device> d;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<ID3D11On12Device2> interop;
    hr_check(D3D12CreateDevice(nullptr,D3D_FEATURE_LEVEL_11_0,IID_PPV_ARGS(&d)), "device");
    D3D12_COMMAND_QUEUE_DESC q{};
    hr_check(d->CreateCommandQueue(&q,IID_PPV_ARGS(&queue)), "queue");
    if (on12) {
        IUnknown* queues[]={queue.Get()};
        hr_check(D3D11On12CreateDevice(d.Get(),D3D11_CREATE_DEVICE_BGRA_SUPPORT,nullptr,0,queues,1,0,&dev,&ctx,nullptr),"11on12");
        hr_check(dev.As(&interop),"ID3D11On12Device2");
    } else {
        hr_check(D3D11CreateDevice(nullptr,D3D_DRIVER_TYPE_HARDWARE,nullptr,D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                   nullptr,0,D3D11_SDK_VERSION,&dev,nullptr,&ctx),"11");
    }
    WgcCapture wgc;
    wgc.attach_device(dev.Get());
    wgc.start_target(window,nullptr,false,true);
    size_t dropped=0;
    for (int i=0; i<30; ++i) {
        MSG msg{};
        while (PeekMessageW(&msg,nullptr,0,0,PM_REMOVE)) DispatchMessageW(&msg);
        InvalidateRect(window,nullptr,TRUE);
        UpdateWindow(window);
        if (WaitForSingleObject(wgc.signal->handle,80)!=WAIT_OBJECT_0) continue;
        auto frame=wgc.drain_latest(dropped);
        if (!frame) continue;
        ComPtr<DirectX::Direct3D11::IDirect3DSurface> surf;
        hr_check(frame->get_Surface(&surf),"surface");
        ComPtr<Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess> access;
        hr_check(surf.As(&access),"interface");
        ComPtr<ID3D11Texture2D> src;
        hr_check(access->GetInterface(IID_PPV_ARGS(&src)),"texture");
        D3D11_TEXTURE2D_DESC desc{};
        src->GetDesc(&desc);
        std::cout << (on12?"11on12":"native") << " format=" << desc.Format << " size=" << desc.Width << "x" << desc.Height
                  << " bind=0x" << std::hex << desc.BindFlags << " misc=0x" << desc.MiscFlags;
        ComPtr<ID3D12Resource> resource;
        if (interop && !(desc.MiscFlags & (D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX | D3D11_RESOURCE_MISC_GDI_COMPATIBLE))) {
            HRESULT hr=interop->UnwrapUnderlyingResource(src.Get(),queue.Get(),IID_PPV_ARGS(&resource));
            std::cout << " unwrap=0x" << unsigned(hr);
            if (SUCCEEDED(hr)) {
                std::cout << " flags=0x" << unsigned(resource->GetDesc().Flags);
                hr_check(interop->ReturnUnderlyingResource(src.Get(),0,nullptr,nullptr),"return");
                ctx->Flush();
            }
        } else if (!interop && (desc.MiscFlags & D3D11_RESOURCE_MISC_SHARED_NTHANDLE)) {
            ComPtr<IDXGIResource1> r;
            hr_check(src.As(&r),"DXGI resource");
            HANDLE handle=nullptr;
            HRESULT hr=r->CreateSharedHandle(nullptr,DXGI_SHARED_RESOURCE_READ,nullptr,&handle);
            std::cout << " export=0x" << unsigned(hr);
            if (SUCCEEDED(hr)) {
                hr=d->OpenSharedHandle(handle,IID_PPV_ARGS(&resource));
                CloseHandle(handle);
                std::cout << " import=0x" << unsigned(hr);
            }
        }
        std::cout << std::dec << std::endl;
        return;
    }
    throw std::runtime_error("No WGC frame");
}
}
int main() {
    if (FAILED(RoInitialize(RO_INIT_MULTITHREADED))) return 1;
    HWND hwnd=CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,L"STATIC",L"HexEn WGC test",
                             WS_POPUP | SS_GRAYRECT,30,30,512,288,nullptr,nullptr,GetModuleHandleW(nullptr),nullptr);
    if (!hwnd) return 1;
    ShowWindow(hwnd,SW_SHOWNOACTIVATE);
    int rc=0;
    for (bool on12 : {false,true}) {
        try { probe(hwnd,on12); }
        catch(const std::exception& e) { std::cerr << (on12?"11on12 ":"native ") << e.what() << std::endl; rc=1; }
    }
    DestroyWindow(hwnd);
    RoUninitialize();
    return rc;
}
