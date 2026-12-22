// Optional producer-side pacing. MIT. Call from the thread submitting the host's
// immediate context or direct queue, at safe boundaries in the host's own work.
// No HexEn runtime, hooks, or shared handles. One object per queue, per lifetime.
#pragma once
#include <cstdint>

namespace hexen::coop {
enum class Status { off, active, unsupported, failed, timeout };
struct Policy {
    unsigned group=0;       // zero leaves the host untouched
    unsigned depth=2;       // including the batch about to be submitted
    unsigned budget_ms=16;  // finite CPU wait at a boundary
    bool valid() const { return group && depth && depth<=8 && budget_ms && budget_ms<=1000; }
};
struct Window {
    Policy policy{};
    unsigned units=0;
    uint64_t submitted=0;
    Status status=Status::off;
    bool boundary(bool last=false) {
        if (status!=Status::active) return false;
        if (++units<policy.group && !last) return false;
        units=0;
        ++submitted;
        return true;
    }
    uint64_t retire() const {
        return submitted>=policy.depth ? submitted-policy.depth+1 : 0;
    }
};
}

#ifdef _WIN32
#include <windows.h>
#include <wrl/client.h>
#include <d3d11_4.h>
#include <dxgi1_3.h>
#include <d3d12.h>
namespace hexen::coop {
// Producer only. Create a waitable flip chain and attach once. Wait on the
// render thread before sampling input or recording even the first frame.
// The chain remains host-owned and must outlive this helper.
class FrameSlot {
    HANDLE ready=nullptr;
public:
    FrameSlot()=default;
    FrameSlot(const FrameSlot&)=delete;
    FrameSlot& operator=(const FrameSlot&)=delete;
    ~FrameSlot(){ if (ready) CloseHandle(ready); }
    bool attach(IDXGISwapChain* chain) {
        if (ready || !chain) return false;
        Microsoft::WRL::ComPtr<IDXGISwapChain2> sc;
        DXGI_SWAP_CHAIN_DESC desc{};
        if (FAILED(chain->GetDesc(&desc)) ||
            !(desc.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) ||
            FAILED(chain->QueryInterface(IID_PPV_ARGS(&sc)))) return false;
        HANDLE event=sc->GetFrameLatencyWaitableObject();
        if (!event) return false;
        if (FAILED(sc->SetMaximumFrameLatency(1))) {
            CloseHandle(event);
            return false;
        }
        ready=event;
        return true;
    }
    Status wait(unsigned budget_ms) const {
        if (!ready) return Status::off;
        if (!budget_ms || budget_ms>1000) return Status::failed;
        DWORD rc=WaitForSingleObject(ready,budget_ms);
        if (rc==WAIT_TIMEOUT) return Status::timeout;
        return rc==WAIT_OBJECT_0 ? Status::active : Status::failed;
    }
};

// Opt-in, balanced submissions of already closed, independently executable
// direct lists. The host owns resource transitions and lifetime fences. Never
// split an implicit state dependency across ExecuteCommandLists boundaries.
// Zero groups preserves a single submission. False means nothing was queued.
inline bool submit_groups(ID3D12CommandQueue* queue, ID3D12CommandList* const* lists,
                          UINT count, UINT groups=0) {
    if (!queue || !lists || !count || queue->GetDesc().Type!=D3D12_COMMAND_LIST_TYPE_DIRECT)
        return false;
    for (UINT i=0; i<count; ++i)
        if (!lists[i] || lists[i]->GetType()!=D3D12_COMMAND_LIST_TYPE_DIRECT) return false;
    if (!groups) groups=1;
    if (groups>count) groups=count;
    const UINT size=count/groups, extra=count%groups;
    for (UINT i=0, pos=0; i<groups; ++i) {
        const UINT n=size+(i<extra);
        queue->ExecuteCommandLists(n,lists+pos);
        pos+=n;
    }
    return true;
}

template<class Queue,class Fence> class Pacer {
    Microsoft::WRL::ComPtr<Queue> queue;
    Microsoft::WRL::ComPtr<Fence> fence;
    HANDLE event=nullptr;
    Window window;
    static void flush(ID3D11DeviceContext4* q) { q->Flush(); }
    static void flush(ID3D12CommandQueue*) {}
    bool setup(Policy policy) {
        if (window.status!=Status::off || !policy.valid()) return false;
        window.policy=policy;
        window.status=Status::unsupported;
        event=CreateEventW(nullptr,FALSE,FALSE,nullptr);
        return event!=nullptr;
    }
public:
    Pacer()=default;
    Pacer(const Pacer&)=delete;
    Pacer& operator=(const Pacer&)=delete;
    ~Pacer() { if (event) CloseHandle(event); }
    Status status() const { return window.status; }
    uint64_t batches() const { return window.submitted; }
    bool start(ID3D11DeviceContext* ctx,Policy policy) {
        if (!setup(policy) || !ctx || ctx->GetType()!=D3D11_DEVICE_CONTEXT_IMMEDIATE) return false;
        Microsoft::WRL::ComPtr<ID3D11Device> device;
        Microsoft::WRL::ComPtr<ID3D11Device5> modern;
        ctx->GetDevice(&device);
        if (!device || FAILED(device.As(&modern)) || FAILED(ctx->QueryInterface(IID_PPV_ARGS(&queue))) ||
            FAILED(modern->CreateFence(0,D3D11_FENCE_FLAG_NONE,IID_PPV_ARGS(&fence)))) return false;
        window.status=Status::active;
        return true;
    }
    bool start(ID3D12CommandQueue* q,Policy policy) {
        if (!setup(policy) || !q) return false;
        Microsoft::WRL::ComPtr<ID3D12Device> device;
        if (FAILED(q->GetDevice(IID_PPV_ARGS(&device))) ||
            FAILED(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&fence)))) return false;
        queue=q;
        window.status=Status::active;
        return true;
    }
    // After one complete unit. 'last' closes a partial group. A fault disables
    // pacing permanently for this instance. Never use this as a lifetime fence.
    Status step(bool last=false) {
        if (!window.boundary(last)) return status();
        if (FAILED(queue->Signal(fence.Get(),window.submitted)))
            return window.status=Status::failed;
        flush(queue.Get());
        auto target=window.retire();
        auto done=fence->GetCompletedValue();
        if (done==UINT64_MAX) return window.status=Status::failed;
        if (done>=target) return status();
        if (FAILED(fence->SetEventOnCompletion(target,event))) return window.status=Status::failed;
        DWORD result=WaitForSingleObject(event,window.policy.budget_ms);
        if (result==WAIT_TIMEOUT) return window.status=Status::timeout;
        done=fence->GetCompletedValue();
        if (result!=WAIT_OBJECT_0 || done<target || done==UINT64_MAX) return window.status=Status::failed;
        return status();
    }
};
using Dx11=Pacer<ID3D11DeviceContext4,ID3D11Fence>;
using Dx12=Pacer<ID3D12CommandQueue,ID3D12Fence>;

// Bound actual outstanding groups, not just the number of Execute calls.
// submitted is the number of LISTS issued, even on timeout. Never replay that
// prefix. As with submit_groups, the host must fence its resources separately.
class DirectWindow {
    Dx12 pacer;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
public:
    bool start(ID3D12CommandQueue* q,unsigned depth,unsigned budget_ms) {
        if (!q || q->GetDesc().Type!=D3D12_COMMAND_LIST_TYPE_DIRECT ||
            !pacer.start(q,{1,depth,budget_ms})) return false;
        queue=q;
        return true;
    }
    Status submit(ID3D12CommandList* const* lists,UINT count,UINT groups,UINT& submitted) {
        submitted=0;
        if (!queue || !lists || !groups || groups>count) return Status::failed;
        if (pacer.status()!=Status::active) return pacer.status();
        for (UINT i=0;i<count;++i)
            if (!lists[i] || lists[i]->GetType()!=D3D12_COMMAND_LIST_TYPE_DIRECT) return Status::failed;
        for (UINT i=0;i<groups;++i) {
            const UINT n=count/groups+(i<count%groups);
            queue->ExecuteCommandLists(n,lists+submitted);
            submitted+=n;
            if (pacer.step()!=Status::active) return pacer.status();
        }
        return Status::active;
    }
};
}
#endif
