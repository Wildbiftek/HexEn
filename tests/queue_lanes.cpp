// Independent 64 KiB upload/readback loops. No capture, swap chain or weights.
// The CPU observation includes event delivery. It is an upper bound on completion.
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>
#include <cstdio>
#include <cstring>
#include <vector>
#include <stdexcept>
using Microsoft::WRL::ComPtr;

static void check(HRESULT hr) {
    if (FAILED(hr)) throw std::runtime_error("Queue probe failed");
}
static long long tick() {
    LARGE_INTEGER t{};
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}
struct Lane {
    ComPtr<ID3D12CommandQueue> q;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    ComPtr<ID3D12Resource> src,dst;
    HANDLE event = nullptr;
    ~Lane() { if (event) CloseHandle(event); }
    void init(ID3D12Device* dev,D3D12_COMMAND_LIST_TYPE type) {
        D3D12_COMMAND_QUEUE_DESC desc{};
        desc.Type=type;
        check(dev->CreateCommandQueue(&desc,IID_PPV_ARGS(&q)));
        check(dev->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&fence)));
        check(dev->CreateCommandAllocator(type,IID_PPV_ARGS(&alloc)));
        check(dev->CreateCommandList(0,type,alloc.Get(),nullptr,IID_PPV_ARGS(&list)));
        D3D12_RESOURCE_DESC d{};
        d.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        d.Width=65536;
        d.Height=d.DepthOrArraySize=d.MipLevels=d.SampleDesc.Count=1;
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type=D3D12_HEAP_TYPE_UPLOAD;
        check(dev->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&d,D3D12_RESOURCE_STATE_GENERIC_READ,
                                           nullptr,IID_PPV_ARGS(&src)));
        hp.Type=D3D12_HEAP_TYPE_READBACK;
        check(dev->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&d,D3D12_RESOURCE_STATE_COPY_DEST,
                                           nullptr,IID_PPV_ARGS(&dst)));
        void* ptr=nullptr;
        check(src->Map(0,nullptr,&ptr));
        std::memset(ptr,0x6d,65536);
        src->Unmap(0,nullptr);
        list->CopyBufferRegion(dst.Get(),0,src.Get(),0,65536);
        check(list->Close());
        event=CreateEventW(nullptr,FALSE,FALSE,nullptr);
        if (!event) throw std::runtime_error("No event");
    }
    void submit(UINT64 n) {
        ID3D12CommandList* lists[]={list.Get()};
        q->ExecuteCommandLists(1,lists);
        check(q->Signal(fence.Get(),n));
        check(fence->SetEventOnCompletion(n,event));
    }
    void verify() {
        void* data=nullptr;
        check(dst->Map(0,nullptr,&data));
        for (int i=0;i<65536;i++)
            if (static_cast<unsigned char*>(data)[i]!=0x6d) throw std::runtime_error("Readback mismatch");
        dst->Unmap(0,nullptr);
    }
};

int main() try {
    ComPtr<ID3D12Device> dev;
    check(D3D12CreateDevice(nullptr,D3D_FEATURE_LEVEL_11_0,IID_PPV_ARGS(&dev)));
    Lane lanes[3];
    lanes[0].init(dev.Get(),D3D12_COMMAND_LIST_TYPE_DIRECT);
    lanes[1].init(dev.Get(),D3D12_COMMAND_LIST_TYPE_COMPUTE);
    lanes[2].init(dev.Get(),D3D12_COMMAND_LIST_TYPE_COPY);
    LARGE_INTEGER hz{};
    QueryPerformanceFrequency(&hz);
    struct Sample { long long begin[3]{},end[3]{}; };
    std::vector<Sample> rows;
    const auto start=tick();
    for (UINT64 n=1;tick()-start<8*hz.QuadPart;n++) {
        Sample s;
        HANDLE events[3]{};
        for (int j=0;j<3;j++) {
            int i=int((n+j)%3);
            events[i]=lanes[i].event;
            s.begin[i]=tick();
            lanes[i].submit(n);
        }
        for (int j=0;j<3;j++) {
            DWORD i=WaitForMultipleObjects(3,events,FALSE,1500)-WAIT_OBJECT_0;
            if (i>=3 || s.end[i]) throw std::runtime_error("Fence timeout");
            s.end[i]=tick();
        }
        rows.push_back(s);
        Sleep(4);
    }
    for (auto& lane:lanes) lane.verify();
    std::printf("hz,direct,compute,copy,direct_end,compute_end,copy_end\n");
    for (const auto& s:rows)
        std::printf("%lld,%lld,%lld,%lld,%lld,%lld,%lld\n",hz.QuadPart,s.begin[0],s.begin[1],s.begin[2],
                    s.end[0],s.end[1],s.end[2]);
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr,"%s\n",e.what());
    return 1;
}
