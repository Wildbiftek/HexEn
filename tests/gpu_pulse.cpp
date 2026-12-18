// Offscreen, finite DX11 pressure pulse. No swapchain or game resources.
// A single batch may be outstanding. The parent also stops us on focus loss.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>
#include <cstdio>
#include <cstdlib>
using Microsoft::WRL::ComPtr;

static long long tick() {
    LARGE_INTEGER t{};
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

int main(int argc, char** argv) {
    if (argc!=2) return 2;
    const int copies=std::atoi(argv[1]);
    if (copies<1 || copies>96) return 2;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    if (FAILED(D3D11CreateDevice(nullptr,D3D_DRIVER_TYPE_HARDWARE,nullptr,0,
            nullptr,0,D3D11_SDK_VERSION,&device,nullptr,&context))) return 3;
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width=desc.Height=2048;
    desc.ArraySize=desc.MipLevels=desc.SampleDesc.Count=1;
    desc.Format=DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.Usage=D3D11_USAGE_DEFAULT;
    desc.BindFlags=D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> tex[2];
    for (auto& image:tex)
        if (FAILED(device->CreateTexture2D(&desc,nullptr,&image))) return 4;
    ComPtr<ID3D11RenderTargetView> view;
    if (FAILED(device->CreateRenderTargetView(tex[0].Get(),nullptr,&view))) return 5;
    D3D11_QUERY_DESC query{D3D11_QUERY_EVENT,0};
    ComPtr<ID3D11Query> done;
    if (FAILED(device->CreateQuery(&query,&done))) return 6;
    LARGE_INTEGER hz{};
    QueryPerformanceFrequency(&hz);
    const auto first=tick();
    unsigned batches=0;
    while (tick()-first < 5*hz.QuadPart) {
        const float color[]={.1f,.33f,float(batches%256)/255.f,1.f};
        context->ClearRenderTargetView(view.Get(),color);
        for (int i=0;i<copies;++i)
            context->CopyResource(tex[1-i%2].Get(),tex[i%2].Get());
        context->End(done.Get());
        context->Flush();
        const auto submitted=tick();
        for (;;) {
            const HRESULT result=context->GetData(done.Get(),nullptr,0,D3D11_ASYNC_GETDATA_DONOTFLUSH);
            if (result==S_OK) break;
            if (result!=S_FALSE || tick()-submitted>hz.QuadPart) return 7;
            Sleep(1);
        }
        ++batches;
    }
    std::printf("%lld %lld %lld %u\n",first,tick(),hz.QuadPart,batches);
    return 0;
}
