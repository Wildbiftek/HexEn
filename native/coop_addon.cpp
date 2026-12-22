// Optional x64 ReShade add-on. Only observe EXISTING native submission boundaries.
// Do not hold a reference to the host queue or alter command lists.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>
#include <algorithm>
#include <atomic>
#include <reshade.hpp>
#include "coop_link.hpp"

namespace {
using namespace hexen::coop;
using namespace reshade;
using Microsoft::WRL::ComPtr;
struct Guard {
    static inline SRWLOCK lock=SRWLOCK_INIT;
    Guard(){AcquireSRWLockExclusive(&lock);}
    ~Guard(){ReleaseSRWLockExclusive(&lock);}
};
struct Session {
    Mapping m;
    api::command_queue *key=nullptr;
    api::swapchain *chain=nullptr;
    ID3D12CommandQueue *queue=nullptr;
    ComPtr<ID3D12Fence> fence;
    HANDLE event=nullptr,timer=nullptr;
    UINT64 sent=0,pending=0;
    DWORD count=0, previous=0, cooldown=0, slow=0;
    UINT64 lastDone=0;
    bool fault=false,signal=false;
    LONGLONG used=0, perMs=0, frameTicks=0, lastFrame=0;
    Mode mode=Off;
    static LONGLONG ticks() { LARGE_INTEGER n; QueryPerformanceCounter(&n); return n.QuadPart; }
    void clear() {
        key=nullptr; chain=nullptr; queue=nullptr;
        fence.Reset();
        if(event) CloseHandle(event);
        if(timer) CloseHandle(timer);
        event=timer=nullptr; m.close(); sent=pending=count=previous=cooldown=0;
        lastDone=slow=lastFrame=0;
        fault=signal=false; mode=Off;
    }
    void disable() {
        if(!fault) InterlockedIncrement64(&m.link->faults);
        fault=true;
    }
    void attach(api::command_queue *q,api::swapchain *swap) {
        key=q; chain=swap;
        queue=reinterpret_cast<ID3D12CommandQueue*>(q->get_native());
        if(!queue || queue->GetDesc().Type!=D3D12_COMMAND_LIST_TYPE_DIRECT) return disable();
        LARGE_INTEGER freq; QueryPerformanceFrequency(&freq); perMs=freq.QuadPart/1000;
        if(m.mode()==Observe) return;
        timer=CreateWaitableTimerExW(nullptr,nullptr,CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,TIMER_MODIFY_STATE|SYNCHRONIZE);
        if(!timer) return disable();
        ComPtr<ID3D12Device> d;
        if(FAILED(queue->GetDevice(IID_PPV_ARGS(&d))) ||
           FAILED(d->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&fence))) ||
           !(event=CreateEventW(nullptr,FALSE,FALSE,nullptr))) disable();
    }
    void frame(Mode policy) {
        const auto now=ticks();
        const auto elapsed=lastFrame?now-lastFrame:16*perMs;
        frameTicks=std::clamp<LONGLONG>(elapsed,6*perMs,65*perMs);
        lastFrame=now;
        previous=count; count=0; signal=false; used=0; mode=policy;
        if(cooldown) --cooldown;
        InterlockedIncrement64(&m.link->frames);
    }
    void begin() {
        if(m.mode()!=mode || mode==Off) return;
        ++count;
        InterlockedIncrement64(&m.link->groups);
        if(mode==Observe || fault || !fence || cooldown ||
           (mode==Adaptive && (previous<3 || (previous>12 && (count&1))))) return;
        signal=true;
        // A game can submit a needed Signal later on this thread. Never wait
        // indefinitely and never insert a GPU queue wait.
        const auto cap=mode==Adaptive?frameTicks+4*perMs:32*perMs;
        if(sent<2 || used>=cap) return;
        const auto done=fence->GetCompletedValue();
        if(done==UINT64_MAX) return disable();
        if(done!=lastDone) { slow=0; lastDone=done; }
        if(done>=sent-1) { InterlockedIncrement64(&m.link->idle); return; }
        if(pending && done>=pending) {
            if(WaitForSingleObject(event,0)!=WAIT_OBJECT_0) return;
            pending=0;
        }
        if(!pending) {
            pending=sent-1;
            if(FAILED(fence->SetEventOnCompletion(pending,event))) return disable();
        }
        const auto before=ticks();
        const auto slice=mode==Adaptive ? std::clamp<LONGLONG>(2*frameTicks/previous,perMs,5*perMs) : 4*perMs;
        const auto budget=std::min<LONGLONG>(slice,cap-used);
        if(budget<perMs/10) return;
        LARGE_INTEGER due; due.QuadPart=-(budget*10000/perMs);
        if(!SetWaitableTimer(timer,&due,0,nullptr,nullptr,FALSE)) return disable();
        HANDLE handles[]={event,timer};
        const auto status=WaitForMultipleObjects(2,handles,FALSE,6);
        const auto elapsed=ticks()-before;
        used+=elapsed;
        InterlockedIncrement64(&m.link->waits);
        InterlockedExchangeAdd64(&m.link->elapsed_us,elapsed*1000/perMs);
        if(status==WAIT_OBJECT_0) pending=0;
        else if(status==WAIT_OBJECT_0+1 || status==WAIT_TIMEOUT) {
            InterlockedIncrement64(&m.link->timeouts);
            // A dependency may be waiting on the submission thread itself.
            // Drop back to pass-through on a non-advancing queue.
            if(++slow>=3 && lastDone) { cooldown=8;slow=0; }
        } else disable();
    }
    void finish() {
        if(!signal || fault || m.mode()!=mode) return;
        signal=false;
        if(FAILED(queue->Signal(fence.Get(),++sent))) return disable();
        InterlockedIncrement64(&m.link->signals);
    }
} session;

std::atomic<api::command_queue*> active{};
thread_local api::command_queue *batch=nullptr;
void reset() { active.store(nullptr); session.clear(); }
void present(api::command_queue *q,api::swapchain *swap,const api::rect*,const api::rect*,uint32_t,const api::rect*) {
    if(!swap || !q || q->get_device()->get_api()!=api::device_api::d3d12) return;
    auto hwnd=static_cast<HWND>(swap->get_hwnd());
    if(!hwnd) return;
    Guard guard;
    if(session.key && session.chain!=swap) {
        if(session.m.mode()!=Off) return;
        reset();
    }
    if(session.key && (session.key!=q || session.m.window!=hwnd)) reset();
    if(!session.key) {
        static ULONGLONG next=0;
        auto now=GetTickCount64();
        if(now<next || GetForegroundWindow()!=hwnd) return;
        next=now+250;
        if(!session.m.open(hwnd,GetCurrentProcessId(),false)) return;
        if(session.m.mode()==Off) {session.m.close(); return;}
        session.attach(q,swap);
    }
    const Mode mode=session.m.mode();
    if(!mode || GetForegroundWindow()!=hwnd) return reset();
    session.frame(mode);
    active.store(q);
}
void destroyed(api::command_queue *q) {
    Guard guard;
    if(session.key==q) reset();
}
void swap_gone(api::swapchain *swap,bool) {
    Guard guard;
    if(session.chain==swap) reset();
}
// ReShade 6.9.1 emits a sequence of execute callbacks, one native
// ExecuteCommandLists, then a sequence of finish callbacks on that thread.
void before(api::command_queue *q,api::command_list*) {
    if(q!=active.load() || batch==q) return;
    batch=q;
    Guard guard;
    if(q==session.key) session.begin();
}
void after(api::command_queue *q,api::command_list*) {
    if(q!=batch) return;
    batch=nullptr;
    Guard guard;
    if(q==session.key) session.finish();
}
}
extern "C" {
__declspec(dllexport) const char *NAME="HexEn Cooperative Rendering";
__declspec(dllexport) const char *DESCRIPTION="Optional DX12 queue pacing for the active HexEn window.";
__declspec(dllexport) BOOL AddonInit(HMODULE self,HMODULE host) {
    if(!reshade::register_addon(self,host)) return FALSE;
    using namespace reshade;
    register_event<addon_event::present>(present);
    register_event<addon_event::destroy_command_queue>(destroyed);
    register_event<addon_event::destroy_swapchain>(swap_gone);
    register_event<addon_event::execute_command_list>(before);
    register_event<addon_event::finish_execute_command_list>(after);
    return TRUE;
}
__declspec(dllexport) void AddonUninit(HMODULE self,HMODULE host) {
    reshade::unregister_addon(self,host);
    Guard guard;
    reset();
}
}
