// Weight-free. Exercise real DX11 & DX12 producer fences independently of WGC.
#define NOMINMAX
#include "hexen_cooperative.hpp"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <stdexcept>
using namespace hexen::coop;
using Microsoft::WRL::ComPtr;
static void check(HRESULT hr) {
    if (FAILED(hr)) throw std::runtime_error("producer API failed");
}

int main() try {
    Window w;
    assert(!w.boundary(true) && w.retire()==0);
    assert((!Policy{0,2,8}.valid() && !Policy{1,0,8}.valid() && !Policy{1,9,8}.valid()));
    w.policy={3,2,8};
    w.status=Status::active;
    assert(!w.boundary() && !w.boundary() && w.boundary() && !w.retire());
    assert(w.boundary(true) && w.retire()==1);
    w.status=Status::timeout;
    assert(!w.boundary(true) && w.submitted==2);

    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    check(D3D11CreateDevice(nullptr,D3D_DRIVER_TYPE_HARDWARE,nullptr,0,nullptr,0,
                            D3D11_SDK_VERSION,&device,nullptr,&context));
    Dx11 host;
    assert(host.step()==Status::off && !host.start(context.Get(),{}));
    if (!host.start(context.Get(),{2,2,1000})) return 2;
    ComPtr<ID3D11Buffer> src,dst;
    D3D11_BUFFER_DESC desc{};
    desc.ByteWidth=65536;
    unsigned char pattern[65536];
    std::memset(pattern,0xa7,sizeof(pattern));
    D3D11_SUBRESOURCE_DATA data{pattern,0,0};
    check(device->CreateBuffer(&desc,&data,&src));
    desc.Usage=D3D11_USAGE_STAGING;
    desc.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
    check(device->CreateBuffer(&desc,nullptr,&dst));
    for (int i=0;i<11;++i) {
        context->CopyResource(dst.Get(),src.Get());
        if (host.step(i==10)!=Status::active) return 3;
    }
    D3D11_MAPPED_SUBRESOURCE mapped{};
    check(context->Map(dst.Get(),0,D3D11_MAP_READ,0,&mapped));
    bool ok=std::memcmp(pattern,mapped.pData,sizeof(pattern))==0;
    context->Unmap(dst.Get(),0);
    if (!ok || host.batches()!=6) return 4;
    ComPtr<ID3D12Device> dev;
    check(D3D12CreateDevice(nullptr,D3D_FEATURE_LEVEL_11_0,IID_PPV_ARGS(&dev)));
    D3D12_COMMAND_QUEUE_DESC q{};
    ComPtr<ID3D12CommandQueue> queue;
    check(dev->CreateCommandQueue(&q,IID_PPV_ARGS(&queue)));
    ComPtr<ID3D12Resource> from,to;
    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    buffer.Width=sizeof(pattern);
    buffer.Height=buffer.DepthOrArraySize=buffer.MipLevels=buffer.SampleDesc.Count=1;
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type=D3D12_HEAP_TYPE_UPLOAD;
    check(dev->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&buffer,
        D3D12_RESOURCE_STATE_GENERIC_READ,nullptr,IID_PPV_ARGS(&from)));
    heap.Type=D3D12_HEAP_TYPE_READBACK;
    check(dev->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&buffer,
        D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&to)));
    void* bytes=nullptr;
    check(from->Map(0,nullptr,&bytes));
    std::memcpy(bytes,pattern,sizeof(pattern));
    from->Unmap(0,nullptr);
    ComPtr<ID3D12CommandAllocator> alloc;
    check(dev->CreateCommandAllocator(q.Type,IID_PPV_ARGS(&alloc)));
    ComPtr<ID3D12GraphicsCommandList> lists[8];
    Dx12 direct;
    if (!direct.start(queue.Get(),{2,2,1000})) return 5;
    for (unsigned i=0;i<8;++i) {
        check(dev->CreateCommandList(0,q.Type,alloc.Get(),nullptr,IID_PPV_ARGS(&lists[i])));
        lists[i]->CopyBufferRegion(to.Get(),8192*i,from.Get(),8192*i,8192);
        check(lists[i]->Close());
        ID3D12CommandList* list=lists[i].Get();
        queue->ExecuteCommandLists(1,&list);
        if (direct.step()!=Status::active) return 6;
    }
    ID3D12CommandList* incomplete[2]={lists[0].Get(),nullptr};
    assert(!submit_groups(queue.Get(), incomplete, 2, 2));
    // Host completion is always independent of the optional limiter.
    ComPtr<ID3D12Fence> done;
    check(dev->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&done)));
    check(queue->Signal(done.Get(),1));
    HANDLE event=CreateEventW(nullptr,FALSE,FALSE,nullptr);
    if (!event) return 7;
    check(done->SetEventOnCompletion(1,event));
    auto status=WaitForSingleObject(event,2000);
    CloseHandle(event);
    if (status!=WAIT_OBJECT_0 || direct.batches()!=4) return 8;
    // Retire before reuse. Exercise the uneven 3/3/2 split with a fresh destination.
    ComPtr<ID3D12Resource> grouped;
    check(dev->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&buffer,
        D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&grouped)));
    ID3D12CommandList* raw[8];
    check(alloc->Reset());
    for (unsigned i=0;i<8;++i) {
        check(lists[i]->Reset(alloc.Get(),nullptr));
        lists[i]->CopyBufferRegion(grouped.Get(),8192*i,from.Get(),8192*i,8192);
        check(lists[i]->Close());
        raw[i]=lists[i].Get();
    }
    if (!submit_groups(queue.Get(),raw,8,3)) return 10;
    check(queue->Signal(done.Get(),2));
    event=CreateEventW(nullptr,FALSE,FALSE,nullptr);
    if (!event) return 12;
    check(done->SetEventOnCompletion(2,event));
    status=WaitForSingleObject(event,2000);
    CloseHandle(event);
    if (status!=WAIT_OBJECT_0) return 13;
    check(grouped->Map(0,nullptr,&bytes));
    if (std::memcmp(pattern,bytes,sizeof(pattern))) return 11;
    grouped->Unmap(0,nullptr);
    check(to->Map(0,nullptr,&bytes));
    ok=std::memcmp(pattern,bytes,sizeof(pattern))==0;
    to->Unmap(0,nullptr);
    puts("Cooperative producer check finished");
    return ok?0:9;
} catch (const std::exception& e) {
    std::fprintf(stderr,"%s\n",e.what());
    return 1;
}
