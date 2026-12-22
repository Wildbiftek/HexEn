#pragma once
#include <windows.h>
#include <d3d11.h>
#include <memory>
#include <array>
#include <functional>
#include <vector>
#include "vk_correction_pacing.hpp"

// Worker-thread only. VK headers and loader stay out of the release build.
struct AsyncVk {
    enum Shadow { Off, Coarse, Dense, Tile, Fixtures, Audit };
    // Per test case: frames, dispatched blocks, then the diagnostic mask bits
    // from vk_motion_shadow.comp. No game pixels or vectors in the log.
    using ShadowStats=std::array<std::array<uint64_t,18>,8>;
    struct Frame {
        int width,height,outWidth,outHeight,action,hdr;
        float white;
        int rounded;
        float dx,dy,gain,age;
        int left,top,lock,regional;
        int firstW,firstH,gridW,gridH,splitX,splitMode,pad[2];
    };
    virtual ~AsyncVk()=default;
    using ReferenceSlots=std::array<ID3D11Texture2D*,3>;
    // Source lab only. The ordinary renderer produces the proxy in Vulkan.
    bool coalesceReady=false;
    bool captureProxy=false, captureAhead=false, captureSplit=false;
    hexen::VkQueuePolicy routing;
    struct Trial {
        bool pre=false, one=false, mailbox=false, lean=false, scan=false, fuse=false, ring=false, tiled=false, high=false, pulse=false;
        bool elapsed=false, host=false, window=false, dxCompute=false, forecast=false, directQueue=false, dxWake=false, dxTime=false, dxUma=false;
        bool skipReadySem=false, highCompute=false, lowCompute=false, dxCompact=false;
        bool piggybackProxy=false, demandProxy=false;
    } trial;
    float inputWhite=1;
    virtual bool beforeCapture()=0;
    std::function<bool()> proxyNeeded;
    bool predictPresent=false;
    std::function<bool(double&,double&)> refreshClock;
    struct DirectStats {
        // Present ID, host signal request, last pending, first ready, pre-submit ready.
        std::vector<std::array<double,5>> fence;
        std::array<uint64_t,3> lanes{};
        uint64_t switches=0, superseded=0;
        uint64_t imports=0,frames=0,released=0,waits=0,peak=0;
        double waitMs=0;
        uint64_t gridReuse=0, gridWrites=0, gridUpload=0, gates=0, rebound=0, scanned=0, drained=0, skipped=0, clocksInvalid=0;
        double gateMs=0;
        std::vector<double> inputAge;
        std::vector<std::array<double,2>> elapsedDraw;
        std::vector<std::array<double,6>> dxTiming;
        double hostCopyMs=0;
        uint64_t opportunities=0, busy=0, timedOut=0, synced=0, clocks=0, clockMiss=0, late=0, semSkipped=0;
        uint64_t proxyPiggybacked=0, proxyEarly=0;
        double waited=0, slept=0, refreshMs=0;
    };
    DirectStats* direct=nullptr;
    virtual void hold(std::function<void()> release,unsigned poolSize)=0;
    virtual void drain()=0;
    using MakeGrid=std::function<void(ID3D11RenderTargetView*,ID3D11Texture2D*)>;
    virtual int capture(ID3D11Texture2D*,int,int,const ReferenceSlots* reference,const MakeGrid& makeGrid)=0;
    virtual void* completed(int slot)=0;
    // Render thread only, after capture() verified the slot's retirement.
    struct Grids { void* guide; void* edit; };
    virtual Grids pack_target(uint64_t version,Grids scratch)=0;
    virtual void render(Frame,const void* guide,const void* edit,uint64_t version)=0;
    // The completion worker owns the read lease only for this call.
    // All other methods remain confined to the rendering thread.
    using Pickup=std::function<void(const void*)>;
    // Synchronous render-thread callback after WSI admission, before the
    // final command buffer is recorded. Never retained by the observer.
    using Select=std::function<bool()>;
    using Clocks=std::vector<std::array<double,8>>;
    struct Pacing {
        bool trim=false;
        uint64_t bounded=0, borrowed=0, forced=0, gpu_busy=0;
    };
    virtual bool present(HANDLE wake,Pickup pickup={},Select select={},Pacing* budget=nullptr,bool batch=false)=0;
    virtual const void* checked_output()=0;
};
static_assert(sizeof(AsyncVk::Frame)==96);
#ifdef HEXEN_ASYNC_VK
std::unique_ptr<AsyncVk> make_async_vk(HWND,ID3D11Device*,int,int,int,int,int,int,bool,bool,int,bool,AsyncVk::Shadow,AsyncVk::ShadowStats&,AsyncVk::Clocks*,bool,bool,AsyncVk::DirectStats*,AsyncVk::Trial);
#endif
