// Offscreen, finite DX11 pressure pulse. No swapchain or game resources.
// A single batch may be outstanding. The parent also stops us on focus loss.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "../native/hexen_cooperative.hpp"
#include <d3dcompiler.h>
#include <cstring>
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
    const int group=argc==3 && std::strcmp(argv[2],"shader-one")==0 ? 1 :
                    argc==3 && std::strcmp(argv[2],"shader-pair")==0 ? 2 : 0;
    const bool shader=group || (argc==3 && std::strcmp(argv[2],"shader")==0);
    const bool sliced=argc==3 && std::strcmp(argv[2],"flush16")==0;
    if (argc!=2 && !shader && !sliced) return 2;
    const int copies=std::atoi(argv[1]);
    // Only the synthetic harness opts into a longer batch. Preserve the
    // game limit and keep at most one batch in flight in both modes.
    if (copies<1 || copies>(shader ? 16 : 768)) return 2;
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
    if (shader) desc.BindFlags|=D3D11_BIND_UNORDERED_ACCESS;
    ComPtr<ID3D11Texture2D> tex[2];
    for (auto& image:tex)
        if (FAILED(device->CreateTexture2D(&desc,nullptr,&image))) return 4;
    ComPtr<ID3D11RenderTargetView> view;
    if (FAILED(device->CreateRenderTargetView(tex[0].Get(),nullptr,&view))) return 5;
    // A compute-bound alternative to the dependent copy chain. No inputs
    // from the desktop. Each dispatch writes only the local 2048-square UAV.
    ComPtr<ID3D11ComputeShader> kernel;
    ComPtr<ID3D11UnorderedAccessView> dest;
    if (shader) {
        constexpr char source[]=R"(
            RWTexture2D<unorm float4> outputImage : register(u0);
            [numthreads(8,8,1)]
            void main(uint3 id : SV_DispatchThreadID) {
                float4 v = float4(id.xy, id.yx) / 2048.0;
                [loop] for (uint i=0; i<256; ++i) {
                    v = frac(mad(v, 1.811, v.yzwx + 0.125));
                    v = frac(mad(v.wxyz, 1.373, v + 0.0625));
                }
                outputImage[id.xy] = v;
            }
        )";
        ComPtr<ID3DBlob> code;
        if (FAILED(D3DCompile(source,sizeof(source)-1,nullptr,nullptr,nullptr,"main","cs_5_0",
                              D3DCOMPILE_OPTIMIZATION_LEVEL3,0,&code,nullptr)) ||
            FAILED(device->CreateComputeShader(code->GetBufferPointer(),code->GetBufferSize(),nullptr,&kernel)) ||
            FAILED(device->CreateUnorderedAccessView(tex[1].Get(),nullptr,&dest))) return 8;
        context->CSSetShader(kernel.Get(),nullptr,0);
        context->CSSetUnorderedAccessViews(0,1,dest.GetAddressOf(),nullptr);
    }
    // Keep the same four kernels and final completion check per batch.
    // A smaller group bounds in-flight work on the competing producer.
    hexen::coop::Dx11 limiter;
    if (group && (copies!=4 || !limiter.start(context.Get(),{unsigned(group),1,1000}))) return 9;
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
        for (int i=0;i<copies;++i) {
            if (shader) context->Dispatch(256,256,1);
            else context->CopyResource(tex[1-i%2].Get(),tex[i%2].Get());
            // Same dependent copies, one final fence and one outstanding batch.
            // Flush only changes the producer's submission granularity.
            if (sliced && (i+1)%16==0 && i+1<copies) context->Flush();
            // The final group already has the shared end-of-batch query.
            if (group && i<copies-group && limiter.step()!=hexen::coop::Status::active) return 11;
        }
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
