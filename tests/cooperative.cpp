// Weight-free. Exercise real DX11 & DX12 producer fences independently of WGC.
#define NOMINMAX
#include "hexen_cooperative.hpp"
#include "coop_alignment.hpp"
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <stdexcept>
using namespace hexen::coop;
using Microsoft::WRL::ComPtr;
static void check(HRESULT hr) {
    if (FAILED(hr)) throw std::runtime_error("producer API failed");
}

int main() try {
    FrameSlot slot;
    assert(!slot.attach(nullptr) && slot.wait(16)==Status::off);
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
    DirectWindow limited;
    UINT issued=9;
    if (!limited.start(queue.Get(),2,1000) ||
        limited.submit(incomplete,2,2,issued)!=Status::failed || issued ||
        limited.submit(raw,8,9,issued)!=Status::failed || issued) return 14;
    // No partial submissions on invalid input. Reuse the retired lists with
    // an empty destination to check every segment of an uneven submission.
    check(grouped->Map(0,nullptr,&bytes));
    std::memset(bytes,0,sizeof(pattern));
    grouped->Unmap(0,nullptr);
    if (limited.submit(raw,8,3,issued)!=Status::active || issued!=8) return 15;
    check(queue->Signal(done.Get(),3));
    event=CreateEventW(nullptr,FALSE,FALSE,nullptr);
    if (!event) return 16;
    check(done->SetEventOnCompletion(3,event));
    status=WaitForSingleObject(event,2000);
    CloseHandle(event);
    if (status!=WAIT_OBJECT_0) return 17;
    check(grouped->Map(0,nullptr,&bytes));
    ok=ok && std::memcmp(pattern,bytes,sizeof(pattern))==0;
    grouped->Unmap(0,nullptr);
    {
        hexen::coop::Alignment align;
        for (int i = 0; i < 4; ++i) {
            const double t = 100.0 + i * 42.0;
            align.begin(t, 0);
            align.published(t + 16.0, true);
        }
        align.begin(300.0, 0);
        ok = ok && align.local(276.0, 3.8) == 0.0;
        const double due24 = align.local(315.0, 3.8);
        ok = ok && std::fabs(due24 - 1.75) < 1e-6;
        ok = ok && align.local(420.0, 3.8) == 0.0;
        align.begin(500.0, 0);
        ok = ok && align.local(472.0, 3.8) == 0.0;
        ok = ok && std::fabs(align.local(512.5, 3.8) - 3.8) < 1e-6;
        align.begin(600.0, 0);
        ok = ok && align.local(572.0, 5.0) == 0.0;
        ok = ok && std::fabs(align.local(611.0, 5.0) - 5.0) < 1e-6;
        align.begin(756.0, 0);
        ok = ok && align.local(680.0, 3.8) == 0.0;
        ok = ok && std::fabs(align.local(771.0, 3.8) - 1.75) < 1e-6;

        for (int i = 0; i < 4; ++i) {
            const double t = 800.0 + i * 40.0;
            align.begin(t, 1);
            align.pass2_started(t + 10.0);
            align.published(t + 16.0, true);
        }
        align.begin(1000.0, 1);
        align.pass2_started(1006.0);
        align.local(972.0, 3.8);
        const double due_p2 = align.local(1010.0, 3.8);
        ok = ok && align.stage2_history == 4 && std::fabs(align.stage2_duration - 6.0) < 1e-6 && std::fabs(due_p2 - 2.75) < 1e-6;

        align.reset();
        ok = ok && align.history == 0 && align.stage2_history == 0 && align.duration == 0.0 && align.stage2_duration == 0.0;
    }
    puts("Cooperative producer check finished");
    return ok?0:9;
} catch (const std::exception& e) {
    std::fprintf(stderr,"%s\n",e.what());
    return 1;
}
