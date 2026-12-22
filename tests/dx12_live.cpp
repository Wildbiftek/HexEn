// Source-only matched backend for renderer_duel. The input object is the
// same linked WGC/HTP implementation as the Vulkan lab, including frame IDs.
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <algorithm>
#include <cmath>
#include <fstream>
#include <iostream>
#include "json.hpp"
#include "hybrid_shader.hpp"
#include "vulkan_live_input.hpp"
#include "sync_hdr_check.hpp"
#include "vulkan_trial_work.hpp"
using Microsoft::WRL::ComPtr;
using Json=nlohmann::json;
namespace {
constexpr UINT W=2880,H=1800,grid=384*224*8,full=W*H*8;
constexpr auto format=DXGI_FORMAT_R16G16B16A16_FLOAT;
void check(HRESULT hr,const char* where) {
    if (FAILED(hr)) throw std::runtime_error(std::string(where)+" HRESULT "+std::to_string(hr));
}
int64_t tick(){ LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }
struct Handle {
    HANDLE h;
    ~Handle(){ if(h) CloseHandle(h); }
    void wait() {
        if (!h || WaitForSingleObject(h,1000)!=WAIT_OBJECT_0) throw std::runtime_error("DX12 timeout");
    }
};
Json stats(std::vector<double> v) {
    if(v.empty()) throw std::runtime_error("Missing samples");
    std::sort(v.begin(),v.end());
    auto p=[&](double q){return v[size_t(std::ceil(v.size()*q))-1];};
    return {{"n",v.size()},{"p50",p(.5)},{"p95",p(.95)},{"p99",p(.99)}};
}
ComPtr<ID3DBlob> compile(const char* entry,const char* profile) {
    auto shader=std::string(hexen::gpu::shaders)+R"(
float4 lab(float4 position:SV_Position):SV_Target { return reconstruct(int2(position.xy)); }
RWTexture2D<float4> linearOutput : register(u0);
[numthreads(8,8,1)]
void labCS(uint3 tid:SV_DispatchThreadID) {
    if(all(tid.xy<sourceSize)) linearOutput[tid.xy]=reconstruct(int2(tid.xy));
}
)";
    D3D_SHADER_MACRO defs[]={{"HEXEN_LAB_BUFFER","1"},{nullptr,nullptr}};
    ComPtr<ID3DBlob> blob,log;
    HRESULT hr=D3DCompile(shader.data(),shader.size(),nullptr,defs,nullptr,entry,profile,
                          D3DCOMPILE_IEEE_STRICTNESS|D3DCOMPILE_OPTIMIZATION_LEVEL3,0,&blob,&log);
    if (FAILED(hr) && log) std::cerr<<static_cast<char*>(log->GetBufferPointer());
    check(hr,"compile");
    return blob;
}
}
int main(int argc,char** argv) try {
    uintptr_t target=0;
    unsigned pid=0;
    bool share=false,noPoll=false;
    bool paired=false,compute=false,cached=false,pipelined=false;
    int seconds=0;
    std::string out;
    for(int i=1;i<argc;i++) {
        std::string arg=argv[i];
        if (arg=="--wgc" && i+2<argc) { target=std::stoull(argv[++i]); pid=std::stoul(argv[++i]); }
        else if (arg=="--seconds" && i+1<argc) seconds=std::stoi(argv[++i]);
        else if (arg=="--pipeline") pipelined=true;
        else if (arg=="--compute") compute=true;
        else if (arg=="--cached") cached=true;
        else if (arg=="--share-cpu") share=true;
        else if (arg=="--no-poll") noPoll=true;
        else if (arg=="--paired") paired=true;
        else if (arg=="--out" && i+1<argc) out=argv[++i];
        else throw std::runtime_error("Unknown option "+arg);
    }
    if(!target || !pid || seconds<2 || seconds>30 || out.empty()) return 2;
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    auto live=make_live_input(target,pid,paired,false,true,share,noPoll);
    ComPtr<IDXGIFactory4> factory;
    check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)),"DXGI");
    ComPtr<IDXGIAdapter1> adapter;
    check(factory->EnumAdapters1(0,&adapter),"adapter");
    DXGI_ADAPTER_DESC1 desc{};
    check(adapter->GetDesc1(&desc),"adapter info");
    if (!wcsstr(desc.Description,L"Adreno") || (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) throw std::runtime_error("Expected Qualcomm adapter 0");
    ComPtr<ID3D12Device> dev;
    check(D3D12CreateDevice(adapter.Get(),D3D_FEATURE_LEVEL_11_0,IID_PPV_ARGS(&dev)),"device");
    ComPtr<ID3D12CommandQueue> queue;
    D3D12_COMMAND_QUEUE_DESC q{};
    check(dev->CreateCommandQueue(&q,IID_PPV_ARGS(&queue)),"queue");
    HWND wnd=CreateWindowExW(WS_EX_NOACTIVATE|WS_EX_TOOLWINDOW|WS_EX_NOREDIRECTIONBITMAP,
        L"STATIC",L"HexEn generated scRGB DX12",WS_POPUP,0,0,W,H,nullptr,nullptr,GetModuleHandleW(nullptr),nullptr);
    if (!wnd) throw std::runtime_error("window");
    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Width=W; sd.Height=H; sd.Format=format; sd.SampleDesc.Count=1;
    sd.BufferCount=3; sd.BufferUsage=DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.SwapEffect=DXGI_SWAP_EFFECT_FLIP_DISCARD; sd.AlphaMode=DXGI_ALPHA_MODE_IGNORE;
    sd.Flags=DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    ComPtr<IDXGISwapChain1> initial;
    ComPtr<IDXGISwapChain3> chain;
    check(factory->CreateSwapChainForHwnd(queue.Get(),wnd,&sd,nullptr,nullptr,&initial),"swapchain");
    check(initial.As(&chain),"chain3");
    check(chain->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709),"scRGB");
    check(chain->SetMaximumFrameLatency(1),"latency");
    Handle ready{chain->GetFrameLatencyWaitableObject()}, event{CreateEventW(nullptr,FALSE,FALSE,nullptr)};
    ComPtr<ID3D12DescriptorHeap> heap;
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV,3};
    check(dev->CreateDescriptorHeap(&hd,IID_PPV_ARGS(&heap)),"rtv");
    ComPtr<ID3D12Resource> back[3];
    D3D12_CPU_DESCRIPTOR_HANDLE views[3];
    for(int i=0;i<3;i++) {
        check(chain->GetBuffer(i,IID_PPV_ARGS(&back[i])),"backbuffer");
        views[i]=heap->GetCPUDescriptorHandleForHeapStart();
        views[i].ptr+=i*dev->GetDescriptorHandleIncrementSize(hd.Type);
        dev->CreateRenderTargetView(back[i].Get(),nullptr,views[i]);
    }
    ComPtr<ID3D12DescriptorHeap> storage;
    // DXGI rejects a waitable UAV swapchain on this driver. Include the
    // resolve copy and both transitions in all compute measurements.
    ComPtr<ID3D12Resource> resolved;
    if(compute) {
        D3D12_DESCRIPTOR_HEAP_DESC shaderHeap{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,1,D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
        check(dev->CreateDescriptorHeap(&shaderHeap,IID_PPV_ARGS(&storage)),"shader heap");
        auto d=back[0]->GetDesc();
        d.Flags=D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type=D3D12_HEAP_TYPE_DEFAULT;
        check(dev->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&d,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
              nullptr,IID_PPV_ARGS(&resolved)),"compute output");
        dev->CreateUnorderedAccessView(resolved.Get(),nullptr,nullptr,storage->GetCPUDescriptorHandleForHeapStart());
    }
    D3D12_ROOT_PARAMETER params[5]{};
    params[0].ParameterType=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants={0,0,8};
    for(int i=1;i<=3;i++) {
        params[i].ParameterType=D3D12_ROOT_PARAMETER_TYPE_SRV;
        params[i].Descriptor.ShaderRegister=i+4;
    }
    D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_UAV,1,0,0,0};
    params[4].ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[4].DescriptorTable={1,&range};
    D3D12_ROOT_SIGNATURE_DESC rs{compute?5u:4u,params};
    ComPtr<ID3DBlob> sig;
    check(D3D12SerializeRootSignature(&rs,D3D_ROOT_SIGNATURE_VERSION_1,&sig,nullptr),"signature");
    ComPtr<ID3D12RootSignature> root;
    check(dev->CreateRootSignature(0,sig->GetBufferPointer(),sig->GetBufferSize(),IID_PPV_ARGS(&root)),"root");
    auto vs=compile("vs","vs_5_0"),ps=compile("lab","ps_5_0");
    D3D12_GRAPHICS_PIPELINE_STATE_DESC p{};
    p.pRootSignature=root.Get();
    p.VS={vs->GetBufferPointer(),vs->GetBufferSize()};
    p.PS={ps->GetBufferPointer(),ps->GetBufferSize()};
    p.SampleMask=UINT_MAX; p.SampleDesc.Count=1;
    p.RasterizerState.FillMode=D3D12_FILL_MODE_SOLID;
    p.RasterizerState.CullMode=D3D12_CULL_MODE_NONE;
    p.RasterizerState.DepthClipEnable=TRUE;
    auto& blend=p.BlendState.RenderTarget[0];
    blend.SrcBlend=blend.SrcBlendAlpha=D3D12_BLEND_ONE;
    blend.DestBlend=blend.DestBlendAlpha=D3D12_BLEND_ZERO;
    blend.BlendOp=blend.BlendOpAlpha=D3D12_BLEND_OP_ADD;
    blend.RenderTargetWriteMask=D3D12_COLOR_WRITE_ENABLE_ALL;
    p.PrimitiveTopologyType=D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    p.NumRenderTargets=1; p.RTVFormats[0]=format;
    ComPtr<ID3D12PipelineState> pipeline;
    if(compute) {
        auto cs=compile("labCS","cs_5_0");
        D3D12_COMPUTE_PIPELINE_STATE_DESC cp{};
        cp.pRootSignature=root.Get();
        cp.CS={cs->GetBufferPointer(),cs->GetBufferSize()};
        check(dev->CreateComputePipelineState(&cp,IID_PPV_ARGS(&pipeline)),"compute");
    } else check(dev->CreateGraphicsPipelineState(&p,IID_PPV_ARGS(&pipeline)),"pipeline");
    constexpr UINT stride=full+grid*2;
    UINT offset=0;
    auto buffer=[&](bool read) {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type=read?D3D12_HEAP_TYPE_READBACK:D3D12_HEAP_TYPE_UPLOAD;
        if (!read && cached) {
            D3D12_FEATURE_DATA_ARCHITECTURE arch{};
            check(dev->CheckFeatureSupport(D3D12_FEATURE_ARCHITECTURE,&arch,sizeof(arch)),"UMA");
            if(!arch.CacheCoherentUMA) throw std::runtime_error("Not cache coherent");
            hp.Type=D3D12_HEAP_TYPE_CUSTOM;
            hp.CPUPageProperty=D3D12_CPU_PAGE_PROPERTY_WRITE_BACK;
            hp.MemoryPoolPreference=D3D12_MEMORY_POOL_L0;
        }
        D3D12_RESOURCE_DESC d{};
        d.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER; d.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        d.SampleDesc.Count=d.Height=d.DepthOrArraySize=d.MipLevels=1;
        d.Width=read?full:stride*(pipelined?2:1);
        ComPtr<ID3D12Resource> res;
        check(dev->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&d,
              read?D3D12_RESOURCE_STATE_COPY_DEST:D3D12_RESOURCE_STATE_GENERIC_READ,
              nullptr,IID_PPV_ARGS(&res)),"buffer");
        return res;
    };
    auto upload=buffer(false),readback=buffer(true);
    void* mapped=nullptr;
    check(upload->Map(0,nullptr,&mapped),"map");
    BYTE* src=static_cast<BYTE*>(mapped);
    auto next=[&]{auto* frame=src+offset; return live->next(frame,frame+full,frame+full+grid);};
    ComPtr<ID3D12Fence> fence;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    check(dev->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&fence)),"fence");
    check(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&alloc)),"allocator");
    check(dev->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,alloc.Get(),nullptr,IID_PPV_ARGS(&list)),"list");
    check(list->Close(),"close");
    UINT64 value=0;
    std::vector<int64_t> submits,calls,returns,finished;
    std::vector<UINT> submitted,seen,refresh;
    std::unique_ptr<VulkanTrialWork> pending;
    auto draw=[&](bool preflight) {
        auto i=chain->GetCurrentBackBufferIndex();
        check(alloc->Reset(),"allocator reset");
        check(list->Reset(alloc.Get(),pipeline.Get()),"reset");
        auto transition=[&](D3D12_RESOURCE_STATES before,D3D12_RESOURCE_STATES after, ID3D12Resource* other=nullptr) {
            D3D12_RESOURCE_BARRIER b{};
            b.Transition={other?other:back[i].Get(),0,before,after};
            list->ResourceBarrier(1,&b);
        };
        auto state=compute?D3D12_RESOURCE_STATE_COPY_DEST:D3D12_RESOURCE_STATE_RENDER_TARGET;
        transition(D3D12_RESOURCE_STATE_PRESENT,state);
        struct { UINT w,h,ow,oh,action,hdr; float white; UINT reserved; } settings{W,H,W,H,7,1,live->white(),0};
        auto base=upload->GetGPUVirtualAddress()+offset;
        if(compute) {
            ID3D12DescriptorHeap* heaps[]={storage.Get()};
            list->SetDescriptorHeaps(1,heaps);
            list->SetComputeRootSignature(root.Get());
            list->SetComputeRoot32BitConstants(0,8,&settings,0);
            list->SetComputeRootShaderResourceView(1,base);
            list->SetComputeRootShaderResourceView(2,base+full);
            list->SetComputeRootShaderResourceView(3,base+full+grid);
            list->SetComputeRootDescriptorTable(4,storage->GetGPUDescriptorHandleForHeapStart());
            list->Dispatch(W/8,H/8,1);
            transition(D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COPY_SOURCE,resolved.Get());
            list->CopyResource(back[i].Get(),resolved.Get());
            transition(D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,resolved.Get());
        } else {
            D3D12_VIEWPORT vp{0,0,W,H,0,1};
            D3D12_RECT rect{0,0,W,H};
            list->RSSetViewports(1,&vp); list->RSSetScissorRects(1,&rect);
            list->OMSetRenderTargets(1,&views[i],FALSE,nullptr);
            list->SetGraphicsRootSignature(root.Get());
            list->SetGraphicsRoot32BitConstants(0,8,&settings,0);
            list->SetGraphicsRootShaderResourceView(1,base);
            list->SetGraphicsRootShaderResourceView(2,base+full);
            list->SetGraphicsRootShaderResourceView(3,base+full+grid);
            list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            list->DrawInstanced(3,1,0,0);
        }
        if (preflight) {
            transition(state,D3D12_RESOURCE_STATE_COPY_SOURCE);
            D3D12_TEXTURE_COPY_LOCATION from{},to{};
            from.pResource=back[i].Get(); from.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            to.pResource=readback.Get(); to.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            to.PlacedFootprint.Footprint={format,W,H,1,W*8};
            list->CopyTextureRegion(&to,0,0,0,&from,nullptr);
            transition(D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_PRESENT);
        } else transition(state,D3D12_RESOURCE_STATE_PRESENT);
        check(list->Close(),"close");
        ID3D12CommandList* work=list.Get();
        if (!preflight) submits.push_back(tick());
        queue->ExecuteCommandLists(1,&work);
        check(queue->Signal(fence.Get(),++value),"signal");
        if (!preflight) {
            calls.push_back(tick());
            if(chain->Present(1,0)!=S_OK) throw std::runtime_error("Present failed or occluded");
            returns.push_back(tick());
            // Independently check the Windows drop flags. A missing or
            // skipped DXGI ID is unknown and cannot establish a drop.
            UINT id=0;
            DXGI_FRAME_STATISTICS fs{};
            submitted.push_back(SUCCEEDED(chain->GetLastPresentCount(&id))?id:0);
            if(FAILED(chain->GetFrameStatistics(&fs))) fs={};
            seen.push_back(fs.PresentCount);
            refresh.push_back(fs.PresentRefreshCount);
        }
        check(fence->SetEventOnCompletion(value,event.h),"event");
        auto retire=[&,preflight]{
            event.wait();
            if(fence->GetCompletedValue()!=value) throw std::runtime_error("Invalid fence");
            if(!preflight) finished.push_back(tick());
        };
        if(pipelined && !preflight) {
            // Only the next source preparation can overlap. Do not record
            // commands, reuse a slot or submit a second frame before retirement.
            pending=std::make_unique<VulkanTrialWork>(retire);
            offset=stride-offset;
        } else retire();
    };
    next();
    ready.wait();
    draw(true);
    void* output=nullptr;
    check(readback->Map(0,nullptr,&output),"readback");
    auto dp=static_cast<uint16_t*>(output);
    unsigned changed=0;
    for(size_t i=0;i<full/2;i+=4) {
        if(dp[i+3]!=0x3c00) throw std::runtime_error("Invalid scRGB alpha");
        for(int j=0;j<3;j++) if((dp[i+j]&0x7c00)==0x7c00) throw std::runtime_error("Nonfinite");
        changed+=memcmp(dp+i,src+2*i,6)!=0;
    }
    if(!changed) throw std::runtime_error("Missing edit");
    float oracle=check_sync_hdr(src,src+full,src+full+grid,dp,live->white());
    readback->Unmap(0,nullptr);
    auto warmup=live->calls();
    ShowWindow(wnd,SW_SHOWNOACTIVATE);
    LARGE_INTEGER freq;
    QueryPerformanceFrequency(&freq);
    const double ms=1000./freq.QuadPart;
    std::vector<double> grabs,qnn,ages,arrivals,fences,copies;
    std::vector<unsigned> ids;
    auto begin=tick();
    while((tick()-begin)*ms<seconds*1000) {
        MSG msg{};
        while(PeekMessageW(&msg,nullptr,0,0,PM_REMOVE)){ TranslateMessage(&msg); DispatchMessageW(&msg); }
        if(!IsWindowVisible(wnd)) throw std::runtime_error("Interrupted");
        auto t=next();
        if(pending) {pending->join();pending.reset();}
        if(!ids.empty()) ready.wait();
        draw(false);
        ids.push_back(t.id); grabs.push_back(t.capture); qnn.push_back(t.inference);
        copies.push_back(t.copy); arrivals.push_back(t.arrival);
    }
    if(pending) {pending->join();pending.reset();}
    for(size_t i=16;i<ids.size();i++) {
        ages.push_back(finished[i]*ms-arrivals[i]);
        fences.push_back((finished[i]-submits[i])*ms);
    }
    // DXGI has no matching Vulkan present-ID wait here. Fence observations
    // stay explicitly labeled. Only independent Windows events compare display.
    auto end=finished.back();
    Json row={{"adapter_luid",{desc.AdapterLuid.HighPart,desc.AdapterLuid.LowPart}},{"api","dx12"},{"share",share},{"no_poll",noPoll},{"oracle_max_abs",oracle},{"pipelined",pipelined},{"compute",compute},{"cached",cached},{"source_ids",ids},{"start_qpc",begin},{"end_qpc",end},{"hz",freq.QuadPart},
        {"submitted_ids",submitted},{"seen_ids",seen},{"seen_refresh",refresh},
        {"presented_ids",ids.size()},{"present_qpc",calls},{"return_qpc",returns},{"submit_qpc",submits},
        {"observed_qpc",finished},{"fence_qpc",finished},{"drain_ms",arrivals},{"observer","render_fence"},
        {"input","WGC FP16"},{"preset",paired?"2x_320_384":"1x_384"},{"white",live->white()},
        {"npu_calls",live->calls()-warmup},{"warmup_calls",warmup},{"changed_pixels",changed},
        {"capture_ms",stats(grabs)},{"copy_ms",stats(copies)},{"qnn_ms",stats(qnn)},
        {"submit_to_fence_observed_ms",stats(fences)},{"arrival_to_observed_ms",stats(ages)},
        {"rate_hz",ids.size()*1000/((end-begin)*ms)},{"live_qualified",false}};
    std::ofstream(out)<<row.dump();
    DestroyWindow(wnd);
    return 0;
} catch(const std::exception& e) { std::cerr<<e.what()<<"\n";return 1; }
