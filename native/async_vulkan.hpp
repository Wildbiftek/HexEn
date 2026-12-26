#pragma once
#include <windows.h>
#include <d3d11.h>
#include <memory>
#include <array>
#include <functional>
#include <vector>
#include "vk_correction_pacing.hpp"
#include "vk_ion_ring.hpp"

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
        int warp=0; // 1 shadow, 2 selective fill
        bool historyTarget=false,variableWarp=false,warpStages=false,warpPatch=false;
        int warpPredict=0; // 1 observe, 2 gate, 3 gate + idle history, 4 observe consensus, 5 gate consensus, 6 coordinate history
        bool observesMotion() const { return warpPredict==1 || warpPredict==4; }
        bool consensusMotion() const { return warpPredict>=4 && warpPredict<=6; }
        bool warpPair=false;
        bool warpCapture=false,warpGuided=false,warpField=false,latestReady=false;
        bool fieldBox=false,fieldAdaptive=false,fieldCubic=false;
        bool fieldCompare=false,fieldSmart=false,fieldLazy=false;
        int warpTestDx=-4; // only used by the generated pan oracle
        bool warpHierarchy=false; // side-by-side motion audit only
        bool warpSupport=false; // aggregate motion diagnostics, source lab only
        int warpDraw=0; // 1/2 span observe/gate, 3/4 budget observe/gate
        int warpProbe=0; // 1 observe, 2 gate, 3 pressure only, 4 early gate, 5 early observer
        int warpQueue=0; // 1 timing, 2 queue-aware, 3 queue-aware with sparse motion check
        bool flowSteps=false;   // Step 4: QCOM v1 GPU short-step matcher (off by default)
        bool flowCatchup=false; // Step 5: Measured +-2 GPU catch-up search (off by default)
        bool vkBaseTier=false;  // Step 6: Imitate Vulkan 1.3 + QCOM ip1 base tier (off by default)
    } trial;
    float inputWhite=1;
    double sourceTime=0;
    std::function<bool(double&,double&)> warpClock;
    virtual bool warpIdle(HANDLE,const std::function<bool()>&) {return false;}
    virtual bool beforeCapture()=0;
    std::function<bool()> proxyNeeded;
    bool predictPresent=false;
    std::function<bool(double&,double&)> refreshClock;
    // Stall hide/show hook (true = hide overlay during transient GPU stall, false = recovered).
    std::function<void(bool)> stallCallback;
    std::function<bool()> stopRequested;
    // Optional lab/test fault hook (1=fence_timeout, 2=device_lost, 3=present_fail).
    std::function<bool(int)> injectFault;
    double stallHideMs = 250.0;
    double stallFaultMs = 2000.0;
    uint64_t stallStepNs = 100000000ull;
    struct DirectStats {
        uint64_t warpCopies=0,warpStarts=0,warpBusy=0,warpLate=0,warpStatic=0,warpSkipped=0,warpSource=0;
        // Real source ordinal, GPU ms, changed fraction, lead, fill API QPC begin/end.
        std::vector<std::array<double,6>> predictions;
        uint64_t warpSamples=0,warpHeldError=0,warpPredError=0;
        uint64_t historyDraws=0,historyChecks=0;
        struct WarpGates {
            uint64_t clock=0,cadence=0,jitter=0,arrival=0,delay=0,fence=0,warm=0,cooldown=0;
            uint64_t regional=0,drawWait=0,deadline=0,retirement=0,acquire=0,warping=0;
        } warpGates;
        std::vector<std::array<double,5>> warpPlan;
        // Source ordinal, queue estimate (-1 invalid), GPU, host observation upper bound,
        // calibration deviation, remaining budget, reserve (ms), outcome (0 ready, 1 expiry, 2 interrupted).
        std::vector<std::array<double,8>> warpTiming;
        // Real ordinal, reused guide, route, motion pass, then five GPU spans (ms).
        std::vector<std::array<double,9>> warpStageTiming;
        // Ordinal, tiles, matched, strong, exact, near, changed, peak,
        // left/right strong horizontal votes, search edge, CPU temporal votes.
        std::vector<std::array<double,12>> warpSupportRows,warpWideRows,warpRawRows,warpRawWideRows;
        std::vector<std::array<uint64_t,22>> warpReasons,warpRawReasons;
        std::vector<std::array<double,10>> warpCamera,warpRawCamera;
        uint64_t warpMotionCooldown=0;
        // Frame, spare budget ms, submit us, decision ms, marker ms, outcome. See warp_probe().
        std::vector<std::array<double,6>> warpQueueProbes;
        // Real frame, draw queue/span, time since end, remaining budget,
        // estimated cost, decision (-1 unavailable, 0 allow, 1 risk, 2 veto, 3 capture, 4 deadline).
        std::vector<std::array<double,7>> warpDraws;
        uint64_t warpProbeBusy=0,warpProbeBypass=0;
        uint64_t warpPressure=0,warpDeferred=0;
        uint64_t warpChecks=0,warpAvoided=0,warpAudits=0;
        // Whole-session counts only. Rows aggregate compact activity, never coordinates or pixels.
        // Strongest changes at three thresholds, predicted, actual (-1 skipped, -2 pending, -3 canceled), cost us.
        // Consensus trials append peak spatial and two-interval agreement (0..4).
        std::vector<std::array<double,8>> warpSuitability;
        uint64_t warpUnknown=0,warpIdleHistory=0,warpProbes=0;
        uint64_t compactPanError=0;
        uint64_t captureGuides=0,captureFields=0,fieldChances=0,fieldDeferred=0;
        double warpHistoryUs=0;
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
        uint64_t flowStillTiles=0, flowMovedTiles=0, flowGaveUpTiles=0, flowCatchupTiles=0;
        uint64_t flowCatchupWaits=0, flowCatchupAlreadyReady=0;
        std::vector<double> flowStepGpuMs;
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
    virtual const void* checked_box_grid()=0;

    // Optional Zero-Copy GPU -> Hexagon ION Lift bridge (implemented by Vulkan 1.4 Apex via VK_EXT_external_memory_host).
    struct IonLiftSpec {
        const void* lift_f16_1024b = nullptr; // 16x32 FP16 lift weights (1024 bytes)
        const void* noise_f16 = nullptr;      // field_h * field_w * 3 FP16 noise
        uint32_t grid_w = 0, grid_h = 0;
        uint32_t field_w = 0, field_h = 0;
        uint32_t y_offset = 0;                // 0 for 1x or Pass 1; grid1_h for Pass 2
        float in_scale = 1.0f;
        float in_zp = 0.0f;
        int slot_count = 0;                   // 1..3 persistent FastRPC Heap 25 ION input tensors
        void* ion_ptrs[3] = {nullptr, nullptr, nullptr};
        size_t ion_bytes = 0;
    };
    virtual bool configure_ion_lift(const IonLiftSpec&) { return false; }
    virtual void clear_ion_lift() {}
    virtual bool ion_lift_active() const { return false; }
    virtual void arm_ion_slot(int /*ion_slot*/, float /*inv_wp*/, float /*style*/, float /*tone*/, float /*structure*/, bool /*custom_cond*/) {}
    virtual void arm_ion_token(hexen::vk_ion::SlotToken tok, float inv_wp, float style, float tone, float structure, bool custom_cond) {
        arm_ion_slot(tok.valid() ? tok.slot : -1, inv_wp, style, tone, structure, custom_cond);
    }
    virtual int completed_ion_slot(int /*capture_slot*/) const { return -1; }
    virtual hexen::vk_ion::SlotToken completed_ion_token(int /*capture_slot*/) const { return {}; }
    virtual double last_ion_lift_gpu_ms() const { return 0.0; }
    virtual std::array<uint64_t, 4> flow_stats() const { return {0, 0, 0, 0}; }
    struct GpuFlowStepView {
        const uint32_t* tiles = nullptr;
        uint32_t tile_count = 0;
        uint32_t width = 0, height = 0;
        bool valid = false;
    };
    virtual bool flow_steps_gpu_active() const { return false; }
    virtual GpuFlowStepView completed_flow_step(int /*capture_slot*/) const { return {}; }
    virtual void reset_flow_steps() {}
};
static_assert(sizeof(AsyncVk::Frame)==96);
#ifdef HEXEN_ASYNC_VK
std::unique_ptr<AsyncVk> make_async_vk(HWND,ID3D11Device*,int,int,int,int,int,int,bool,bool,int,bool,AsyncVk::Shadow,AsyncVk::ShadowStats&,AsyncVk::Clocks*,bool,bool,AsyncVk::DirectStats*,AsyncVk::Trial);
#endif
