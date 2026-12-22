// Synthetic x64 HDR producer. The game code has no HexEn callbacks or queue
// limiter. Use only the isolated lab copy of ReShade and its official add-on API.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <stdexcept>
#include <vector>
#include "json.hpp"
using Microsoft::WRL::ComPtr;
static void check(HRESULT hr) {
    if(FAILED(hr)) {std::fprintf(stderr,"HRESULT %lx\n",hr);throw std::runtime_error("DX12 failure");}
}
static LONGLONG clock_tick() { LARGE_INTEGER n;QueryPerformanceCounter(&n);return n.QuadPart; }
static const char source[]=R"(
cbuffer State:register(b0) {float t; uint loops;};
float4 vs(uint n:SV_VertexID):SV_POSITION {
    return float4(n==1?3:-1,n==2?3:-1,0,1);
}
float4 ps(float4 p:SV_POSITION):SV_Target {
    float2 uv=p.xy/float2(2880,1800);
    float4 v=float4(uv,uv.yx)+.05;
    [loop] for(uint i=0;i<loops;i++) {
        v=frac(mad(v,1.811,v.yzwx+.125));
        v=frac(mad(v.wxyz,1.373,v+.0625));
    }
    float2 a=uv-float2(.5+.26*sin(t*1.8),.5+.22*cos(t*2.2));
    float band=smoothstep(.15,.25,cos(uv.x*75+uv.y*18-t*3));
    float3 c=lerp(float3(.04,.10,.18),float3(.16,.48,.50),band)*(.5+uv.y);
    c+=float3(2,.72,.05)*(1-smoothstep(.12,.13,length(a*float2(1.6,1))));
    c+=.02*v.rgb;
    return float4(c,1);
}
)";
struct Slot {
    ComPtr<ID3D12Resource> texture;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> lists[32];
    D3D12_CPU_DESCRIPTOR_HANDLE target{};
    UINT64 value=0;
};
int main(int argc,char** argv) try {
    const bool plain=argc==5 && std::strcmp(argv[4],"plain")==0;
    if(argc!=4 && !plain) throw std::runtime_error("groups loops max-seconds [plain]");
    const int groups=atoi(argv[1]), loops=atoi(argv[2]), seconds=atoi(argv[3]);
    if(groups<=0 || groups>32 || 32%groups || loops<1 || loops>600 || seconds<2 || seconds>120)
        throw std::runtime_error("invalid fixture limits");
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    wchar_t path[MAX_PATH]{};
    if(GetModuleFileNameW(nullptr,path,MAX_PATH)>=MAX_PATH-16) return 2;
    wcscpy(wcsrchr(path,L'\\')+1,L"ReShade64.dll");
    auto rs=plain?nullptr:LoadLibraryExW(path,nullptr,LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR|LOAD_LIBRARY_SEARCH_SYSTEM32);
    if(!plain && !rs) {std::fprintf(stderr,"Runtime error %lu, loaded=%d\n",GetLastError(),rs!=nullptr);return 6;}
    WNDCLASSW wc{};
    wc.lpfnWndProc=DefWindowProcW; wc.hInstance=GetModuleHandleW(nullptr); wc.lpszClassName=L"HexEnCoopLab";
    if(!RegisterClassW(&wc)) return 3;
    HWND hwnd=CreateWindowW(wc.lpszClassName,L"HexEn · DX12 cooperative test",WS_POPUP|WS_VISIBLE,
        0,0,2880,1800,nullptr,nullptr,wc.hInstance,nullptr);
    if(!hwnd) return 4;
    SetForegroundWindow(hwnd);
    ComPtr<IDXGIFactory4> factory;
    check(CreateDXGIFactory2(0,IID_PPV_ARGS(&factory)));
    ComPtr<ID3D12Device> device;
    check(D3D12CreateDevice(nullptr,D3D_FEATURE_LEVEL_11_0,IID_PPV_ARGS(&device)));
    D3D12_COMMAND_QUEUE_DESC qd{};
    ComPtr<ID3D12CommandQueue> q;
    check(device->CreateCommandQueue(&qd,IID_PPV_ARGS(&q)));
    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width=2880;desc.Height=1800;desc.Format=DXGI_FORMAT_R16G16B16A16_FLOAT;
    desc.BufferCount=3;desc.BufferUsage=DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.SampleDesc.Count=1;desc.SwapEffect=DXGI_SWAP_EFFECT_FLIP_DISCARD;
    ComPtr<IDXGISwapChain1> base;
    check(factory->CreateSwapChainForHwnd(q.Get(),hwnd,&desc,nullptr,nullptr,&base));
    ComPtr<IDXGISwapChain3> swap; check(base.As(&swap));
    check(swap->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709));
    D3D12_ROOT_PARAMETER param{};
    param.ParameterType=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS; param.Constants={0,0,2};
    D3D12_ROOT_SIGNATURE_DESC signature{1,&param};
    ComPtr<ID3DBlob> blob,vs,ps,err;
    check(D3D12SerializeRootSignature(&signature,D3D_ROOT_SIGNATURE_VERSION_1,&blob,&err));
    ComPtr<ID3D12RootSignature> root;
    check(device->CreateRootSignature(0,blob->GetBufferPointer(),blob->GetBufferSize(),IID_PPV_ARGS(&root)));
    auto compile=[&](const char* entry,const char* target,ID3DBlob** out){
        auto hr=D3DCompile(source,sizeof(source)-1,nullptr,nullptr,nullptr,entry,target,D3DCOMPILE_OPTIMIZATION_LEVEL3,0,out,&err);
        if(FAILED(hr)&&err) std::fprintf(stderr,"%s\n",static_cast<char*>(err->GetBufferPointer()));
        check(hr);
    };
    compile("vs","vs_5_0",&vs);compile("ps","ps_5_0",&ps);
    D3D12_GRAPHICS_PIPELINE_STATE_DESC state{};
    state.pRootSignature=root.Get();state.VS={vs->GetBufferPointer(),vs->GetBufferSize()};
    state.PS={ps->GetBufferPointer(),ps->GetBufferSize()};
    state.RasterizerState.FillMode=D3D12_FILL_MODE_SOLID; state.RasterizerState.CullMode=D3D12_CULL_MODE_NONE;
    state.RasterizerState.DepthClipEnable=TRUE;
    state.BlendState.RenderTarget[0].RenderTargetWriteMask=15;
    state.SampleMask=UINT_MAX;state.SampleDesc.Count=1;
    state.PrimitiveTopologyType=D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    state.NumRenderTargets=1;state.RTVFormats[0]=desc.Format;
    ComPtr<ID3D12PipelineState> pipeline;
    check(device->CreateGraphicsPipelineState(&state,IID_PPV_ARGS(&pipeline)));
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV,3};
    ComPtr<ID3D12DescriptorHeap> heap;check(device->CreateDescriptorHeap(&hd,IID_PPV_ARGS(&heap)));
    Slot slots[3];
    for(UINT i=0;i<3;i++) {
        auto& s=slots[i];
        check(swap->GetBuffer(i,IID_PPV_ARGS(&s.texture)));
        s.target=heap->GetCPUDescriptorHandleForHeapStart();
        s.target.ptr+=i*device->GetDescriptorHandleIncrementSize(hd.Type);
        device->CreateRenderTargetView(s.texture.Get(),nullptr,s.target);
        check(device->CreateCommandAllocator(qd.Type,IID_PPV_ARGS(&s.allocator)));
        for(auto& list:s.lists) {
            check(device->CreateCommandList(0,qd.Type,s.allocator.Get(),nullptr,IID_PPV_ARGS(&list)));
            check(list->Close());
        }
    }
    ComPtr<ID3D12Fence> fence;
    check(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&fence)));
    HANDLE event=CreateEventW(nullptr,FALSE,FALSE,nullptr);
    if(!event) return 5;
    auto wait=[&](UINT64 value) {
        if(fence->GetCompletedValue()<value) {
            check(fence->SetEventOnCompletion(value,event));
            if(WaitForSingleObject(event,3000)!=WAIT_OBJECT_0) throw std::runtime_error("GPU timeout");
        }
    };
    LARGE_INTEGER hz; QueryPerformanceFrequency(&hz);
    auto start=clock_tick();
    std::vector<LONGLONG> presents;
    bool running=true;
    while(running && clock_tick()-start<seconds*hz.QuadPart) {
        MSG msg{};
        while(PeekMessageW(&msg,nullptr,0,0,PM_REMOVE)) {
            if(msg.message==WM_CLOSE || msg.message==WM_QUIT || (msg.message==WM_KEYDOWN && msg.wParam==VK_ESCAPE)) running=false;
            else DispatchMessageW(&msg);
        }
        if(!running) break;
        Slot& s=slots[swap->GetCurrentBackBufferIndex()];
        wait(s.value); check(s.allocator->Reset());
        const D3D12_VIEWPORT viewport{0,0,2880,1800,0,1};
        ID3D12CommandList* lists[32];
        struct {float t;UINT n;} settings{float(double(clock_tick()-start)/hz.QuadPart),UINT(loops)};
        for(int i=0;i<32;i++) {
            auto l=s.lists[i].Get(); lists[i]=l;
            check(l->Reset(s.allocator.Get(),pipeline.Get()));
            D3D12_RESOURCE_BARRIER barrier{};
            barrier.Transition={s.texture.Get(),0,D3D12_RESOURCE_STATE_PRESENT,D3D12_RESOURCE_STATE_RENDER_TARGET};
            if(!i) l->ResourceBarrier(1,&barrier);
            D3D12_RECT rect{i*90,0,(i+1)*90,1800};
            l->RSSetViewports(1,&viewport);l->RSSetScissorRects(1,&rect);
            l->OMSetRenderTargets(1,&s.target,FALSE,nullptr);
            l->SetGraphicsRootSignature(root.Get());
            l->SetGraphicsRoot32BitConstants(0,2,&settings,0);
            l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            l->DrawInstanced(3,1,0,0);
            if(i==31) {
                std::swap(barrier.Transition.StateBefore,barrier.Transition.StateAfter);
                l->ResourceBarrier(1,&barrier);
            }
            check(l->Close());
        }
        for(int i=0;i<32;i+=32/groups) q->ExecuteCommandLists(32/groups,lists+i);
        presents.push_back(clock_tick());
        check(swap->Present(0,0));
        check(q->Signal(fence.Get(),s.value=presents.size()));
        if(presents.size()==5) {
            std::printf("%llu\n",static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(hwnd)));
            std::fflush(stdout);
        }
    }
    wait(presents.size());
    CloseHandle(event);
    if(plain && (GetModuleHandleW(L"ReShade64.dll") || GetModuleHandleW(L"HexEn.addon64"))) return 7;
    std::puts(nlohmann::json{{"plain",plain},{"hz",hz.QuadPart},{"groups",groups},{"loops",loops},{"ticks",presents}}.dump().c_str());
    return 0;
} catch(const std::exception& e) {std::fprintf(stderr,"%s\n",e.what());return 1;}
