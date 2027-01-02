#pragma once
#include <windows.h>
#include <d3d11.h>
#include <memory>
#include <array>
#include <functional>
#include <vector>
#include "vk_correction_pacing.hpp"
#include "vk_ion_ring.hpp"
#include "vk_input_producer.hpp"
#include "foveated_nr.hpp"
#include "late_apex_telemetry.hpp"
#include "correction_ring.hpp"
#include "late_apex_policy.hpp"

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
        bool pre=false, mailbox=false, fuse=false, ring=false, tiled=false, high=false;
        bool host=false, window=false, dxCompute=false;
        bool piggybackProxy=false;
        bool fieldBox=false, fieldLazy=false;
        bool flowSteps=false;   // Step 4: QCOM v1 GPU short-step matcher
        bool flowCatchup=false; // Step 5: Measured +-2 GPU catch-up search
        bool vkBaseTier=false;  // Step 6: Imitate Vulkan 1.3 + QCOM ip1 base tier
        bool vkFramewarp=false; // Option B: Zero-history Vulkan Slipstream Framewarp (off by default)
        bool foveateArea=false; // Step 6: Per-cell QCOM box-area filter for foveated input (off by default)
        hexen::vk_input::Mode dx12InputMode = hexen::vk_input::Mode::Off; // Step 4: DX12 Compute -> Vulkan Draw (off by default)
        hexen::vk_input::ReadbackPath dx12Readback = hexen::vk_input::ReadbackPath::CopyReadback;
        bool dx12SkipCaptureWait = true;
        hexen::vk_input::FaultInject dx12FaultInject = hexen::vk_input::FaultInject::None;
        uint32_t dx12FaultAfterFrames = 8;
        uint64_t dx12AsyncDrawWaitMs = 6;
        uint64_t dx12PaceBeforeWaitBonusMs = 0; // r36 Track 2: extra Async DX12 draw wait when pace_before retired WSI wait
        int vkPresentMode = 2;  // 0=fifo_latest, 1=fifo (wait=0), 2=fifo_wait2 (depth 2, DEFAULT), 3=fifo_wait1 (depth 1)
        bool vkHidePresentWait = false; // Test switch: hide VK_KHR_present_wait & present_wait2 to exercise fence pacing fallback
        bool paceBeforeCapture = false; // r35 Step 5: Async-only pace wait before WGC drain (default OFF)
        bool vkTileMem = true;          // r36 Track 1: VK_QCOM_tile_memory_heap GMEM binding (default ON; --no-vk-tile-mem opt-out)
        bool evalFlowReadback = false;  // r37 Step 1: Opt-in GPU flowImg readback for --eval-motion-match (default OFF)
        bool catchupTimeScale = false;  // r38 Step 2: Time-scaled single CPU catch-up step in vk_apex_flow.comp (default OFF)
        int catchupRadius = 4;          // r38 Step 2/3A: CPU fallback catch-up search radius (2, 4, or 6; default 4)
        float catchupScaleMax = 2.5f;   // r38 Step 2: Upper clamp on time-scale ratio (default 2.5)
        double catchupMaxStepAgeMs = 100.0; // r38 Step 2: Reject CPU steps older than this at draw time
        bool inlineGpuFlowStep = true;  // r38 Step 3A: Record GPU short-step inside drawCmd (0 extra batches/semaphores; default ON, --no-vk-inline-gpu-step opt-out)
        bool flowStepGuided = true;     // r39 Track 2: Direct Step-Guided Flow (+-1 around verified GPU stepDelta; default ON, --no-flow-step-guided opt-out)
        bool vkFlow8x8 = true;          // r40 Step 3: 8x8 Vulkan flow field (default ON; --no-vk-flow-8x8 opt-out)
        int vkDrawPaceMode = 0;         // r40 Step 4b: 0=off, 1=fence, 2=late_depth1, 3=both (--vk-draw-pace)
        bool vkDrawCompleteWatch = false; // r42 Step 1a: Dedicated thread watches drawDoneSem per frame (default OFF)
        bool vkOverlapSelectDx12 = false; // r42 Step 4: Opt-in CPU select() before dx12_wait (default OFF; regressed KCD II fov age95 & Clair uni gap99)
        bool vkLateApexMarker = false;    // r43 Step 2c: Opt-in graphics-queue timeline marker at capture (default OFF)
        int vkWinPresenter = 0;           // r43 Step 4: Windows-only presenter (0=vkswapchain default, 1=dxgi)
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
        uint64_t flowCatchupWaits=0, flowCatchupAlreadyReady=0, flowStepInlineDraws=0;
        std::vector<double> flowStepGpuMs;
        double waited=0, slept=0, refreshMs=0;
    };
    DirectStats* direct=nullptr;
    virtual void hold(std::function<void()> release,unsigned poolSize)=0;
    virtual void hold_slot(int /*slot*/, std::function<void()> release, unsigned poolSize) { hold(std::move(release), poolSize); }
    virtual void release_slot_lease(int /*slot*/) {}
    virtual void drain()=0;
    using MakeGrid=std::function<void(ID3D11RenderTargetView*,ID3D11Texture2D*)>;
    virtual int capture(ID3D11Texture2D*,int,int,const ReferenceSlots* reference,const MakeGrid& makeGrid)=0;
    virtual int capture_masked(ID3D11Texture2D* tex, int cx, int cy, const ReferenceSlots* reference,
                               const MakeGrid& makeGrid, uint32_t in_use_mask) {
        (void)in_use_mask;
        return capture(tex, cx, cy, reference, makeGrid);
    }
    virtual uint64_t slot_proxy_ticket(int /*slot*/) const { return 0; }
    virtual void* completed(int slot)=0;
    virtual void* await_proxy(int /*slot*/, uint64_t /*timeout_ms*/ = 500) { return nullptr; }
    // Render thread only, after capture() verified the slot's retirement.
    struct Grids { void* guide; void* edit; };
    virtual Grids pack_target(uint64_t version,Grids scratch)=0;
    virtual void render(Frame,const void* guide,const void* edit,uint64_t version)=0;
    virtual void render_slot(int /*slot*/, Frame f, const void* guide, const void* edit, uint64_t version) {
        render(f, guide, edit, version);
    }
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
    virtual void set_foveation(const foveated::GpuWarp&) {}
    struct IonMemoryInfo {
        bool ext_external_memory_host = false;
        uint64_t required_alignment = 4096;
        bool import_ok = false;
        uint32_t supported_mem_type_bits = 0;
        uint32_t selected_mem_type_index = UINT32_MAX;
        bool host_visible = false;
        bool host_cached = false;
        bool host_coherent = false;
        bool vk_mapped_same_ptr = false;
        bool cache_maintenance_required = false;
        uint32_t uma_mem_type_index = UINT32_MAX;
        bool uma_host_coherent = false;
    };
    virtual IonMemoryInfo ion_memory_info() const { return {}; }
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
    virtual bool flow_steps_inline_active() const { return false; }
    virtual void set_inline_gpu_flow_step(bool /*enable*/) {}
    virtual void set_flow_step_guided(bool /*enable*/) {}
    virtual bool flow_catchup_available() const { return flow_steps_gpu_active(); }
    virtual void set_flow_steps_suspended(bool /*suspend*/) {}
    virtual bool flow_steps_suspended() const { return false; }
    virtual GpuFlowStepView completed_flow_step(int /*capture_slot*/, uint64_t /*wait_ns*/ = 5000000ull) const { return {}; }
    struct CpuFlowStepMeta {
        uint64_t from_frame = 0;
        uint64_t to_frame = 0;
        double from_ms = 0.0;
        double to_ms = 0.0;
    };
    struct FlowCatchupStats {
        uint64_t steps_guessed = 0;
        uint64_t steps_too_old = 0;
        uint64_t ring_wait_skips = 0;
        uint64_t step_age_samples = 0;
        double step_age_ms_p50 = 0.0;
        double step_age_ms_p95 = 0.0;
    };
    virtual void push_cpu_flow_step(const uint32_t* /*tiles*/, uint32_t /*tile_count*/, const CpuFlowStepMeta& /*meta*/) {}
    void push_cpu_flow_step(const uint32_t* tiles, uint32_t tile_count) {
        push_cpu_flow_step(tiles, tile_count, CpuFlowStepMeta{});
    }
    virtual void set_cpu_align_times(double /*aligned_ms*/, double /*draw_ms*/) {}
    virtual FlowCatchupStats flow_catchup_stats() const { return {}; }
    virtual void clear_cpu_flow_steps() {}
    virtual void reset_flow_steps() {}
    // r37 Step 1: Opt-in sampled GPU flowImg readback for final-field alignment scoring (--eval-motion-match).
    struct FlowReadbackView {
        const uint16_t* rgba16f = nullptr;     // non-null iff GPU flow ran on that draw (16x16 tiles)
        int flow_w = 0, flow_h = 0;
        const uint16_t* cur_rgba16f = nullptr; // exact drawn grid2 RGBA16F pixels of frame t (matches flowImg target!)
        int cur_w = 0, cur_h = 0, cur_pitch_u16 = 0;
        uint64_t seq = 0;
        bool valid = false; // true once drawFence signaled
    };
    virtual void arm_flow_readback_next_draw(uint64_t /*seq*/) {}
    virtual FlowReadbackView poll_flow_readback(uint64_t /*seq*/) { return {}; }
    // r37 Step 3: Per-delivery pure-Vulkan / DX12 pickup stage breakdown (all spans on single QPC clock).
    struct LastPickupTiming {
        double capture_to_proxy_submit_ms = -1.0;
        double proxy_wall_ms = -1.0;
        double proxy_gpu_ms = -1.0;
        double ion_lift_gpu_ms = 0.0;
        double gpu_queue_wait_ms = -1.0;
        bool piggybacked = false;
        bool via_dx12 = false;
        bool valid = false;
    };
    virtual LastPickupTiming last_pickup_timing() const { return {}; }

    // Optional Zero-History Vulkan Slipstream Framewarp (--vk-framewarp, off by default).
    struct alignas(16) WarpFill {
        uint32_t shifts[16] = {};
        uint32_t warp_mask = 0;
        uint32_t step_cols = 0;
        uint32_t step_rows = 0;
        uint32_t hold_enabled = 0;
        uint32_t hold_bits[128] = {};
    };
    virtual bool framewarp_active() const { return false; }
    virtual bool real_draw_done(int /*capture_slot*/ = -1) const { return true; }
    virtual bool fill_draw_done() const { return true; }
    virtual double last_real_draw_gpu_ms() const { return 0.0; }
    virtual double last_fill_gpu_ms() const { return 0.0; }
    virtual bool present_fill(const WarpFill& /*fill*/, double* /*out_fill_gpu_ms*/ = nullptr) { return false; }

    // Contention-aware dynamic routing & queue-priority telemetry (Vulkan 1.4 Apex).
    virtual void set_dynamic_single_submit(bool /*enable*/) {}
    virtual bool dynamic_single_submit_active() const { return false; }
    virtual bool high_priority_active() const { return false; }
    virtual double last_proxy_service_ms() const { return 0.0; }
    virtual double last_proxy_gpu_ms() const { return 0.0; }
    virtual double last_draw_service_ms() const { return 0.0; }
    struct DrawSlackSample {
        double queue_wait_ms = -1.0;
        double la_wait_ms = 0.0;
        double gpu_exec_ms = 0.0;
    };
    virtual double last_draw_queue_wait_ms() const { return -1.0; }
    virtual double last_draw_total_slack_ms() const { return -1.0; }
    virtual void set_next_draw_la_wait_ms(double /*wait_ms*/) {}
    virtual size_t drain_draw_slack_samples(DrawSlackSample* /*out*/, size_t /*cap*/) { return 0; }
    // r43 Step 2c: Opt-in capture-time graphics-queue timeline marker (no-op when disabled).
    virtual uint64_t submit_capture_marker() { return 0; }
    virtual HANDLE capture_marker_event() const { return nullptr; }
    virtual bool capture_marker_retired(uint64_t /*seq*/) const { return false; }
    virtual bool draw_timing_calibrated() const { return false; }
    virtual std::string queue_families_summary() const { return ""; }
    virtual std::string late_apex_caps_summary() const { return ""; }
    virtual void set_late_apex_shadow(hexen::late_apex::ShadowTracker* /*tracker*/) {}
    virtual void set_next_draw_meta(const hexen::late_apex::DrawMetaTag& /*meta*/) {}
    virtual hexen::late_apex::RingLedger corr_ring_ledger() const { return {}; }
    virtual void poll_completed_timestamps() {}
    virtual const char* active_present_mode_name() const { return "unknown"; }
    virtual const char* win_presenter_name() const { return "vkswapchain"; }
    static std::string present_mode_label(const std::string& m) {
        if (m == "fifo_latest") return "FIFO_LATEST_READY";
        if (m == "fifo")        return "FIFO (wait=0)";
        if (m == "fifo_wait1")  return "FIFO (wait=1)";
        if (m == "fifo_wait2")  return "FIFO (wait=2)";
        if (m == "fifo_fence1") return "FIFO (fence=1)";
        if (m == "fifo_fence2") return "FIFO (fence=2)";
        return m.empty() ? "FIFO" : m;
    }
    struct PresentPacingStats {
        uint64_t wait_calls = 0;
        uint64_t wait_timeouts = 0;
        uint64_t fence_fallback_waits = 0;
        uint64_t present_samples = 0;
        uint64_t last_present_id = 0;
        uint64_t last_real_present_id = 0;
        uint64_t last_wait_present_id = 0;
        double wait_ms_p50 = 0.0;
        double wait_ms_p95 = 0.0;
        double wait_ms_max = 0.0;
        uint64_t wait_over_5ms = 0;
        uint64_t wait_over_40ms = 0;
        double acquire_ms_p50 = 0.0;
        double acquire_ms_p95 = 0.0;
        double acquire_ms_max = 0.0;
        uint64_t acquire_over_5ms = 0;
        uint64_t acquire_over_40ms = 0;
        uint64_t dx12_wait_calls = 0;
        double dx12_wait_ms_p50 = 0.0;
        double dx12_wait_ms_p95 = 0.0;
        double dx12_wait_ms_max = 0.0;
        uint64_t dx12_wait_over_5ms = 0;
        uint64_t dx12_wait_over_40ms = 0;
        double present_call_ms_p50 = 0.0;
        double present_call_ms_p95 = 0.0;
        bool using_fence_fallback = false;
        bool pace_before_capture = false;
        uint64_t pace_before_capture_waits = 0;
        uint64_t pace_before_capture_skipped_in_present = 0;
        uint64_t draw_fence_waits = 0;
        uint64_t draw_fence_already_ready = 0;
        double draw_fence_wait_ms_p50 = 0.0;
        double draw_fence_wait_ms_p95 = 0.0;
        uint64_t draw_late_depth1_triggers = 0;
        uint64_t draw_late_depth1_waits = 0;
        uint64_t proxy_piggybacked = 0;
        uint64_t proxy_early = 0;
    };
    struct LastPresentWaitTimes {
        double dx12_wait_ms = 0.0;
        double present_wait_ms = 0.0;
        double acquire_ms = 0.0;
    };
    struct FrameStageSplitSample {
        int64_t present_qpc = 0;
        double cap_to_submit_ms = 0.0;
        double submit_to_gpu_start_ms = 0.0;
        double gpu_start_to_end_ms = 0.0;
        double submit_to_present_ms = 0.0;
        // r42 Step 1a + 1c optional fields (-1.0 when not measured):
        double submit_to_host_complete_ms = -1.0;
        double acquire_wait_gpu_ms = -1.0;
        double recon_after_acq_ms = -1.0;
        double draw_end_to_host_complete_ms = -1.0;
        // r43 Step 1a: signed (t_frame0 - captured_source_ms) in ms; has_source_to_pickup
        // marks validity so negative vblank-lead offsets are preserved and t_frame0 cancels
        // cleanly when computing source_to_on_screen_ms = source_to_pickup_ms + cap_to_on_screen_ms.
        bool has_source_to_pickup = false;
        double source_to_pickup_ms = 0.0;
    };
    struct C2SStageStat {
        double mean_ms = 0.0;
        double p50_ms = 0.0;
        double p95_ms = 0.0;
        double over10_pct = 0.0;
    };
    struct C2SBreakdownStats {
        uint64_t samples = 0;
        C2SStageStat cap_to_present_entry;
        C2SStageStat present_wait;
        C2SStageStat dx12_wait;
        C2SStageStat acquire;
        C2SStageStat select_wait;
        C2SStageStat upload_cpu;
        C2SStageStat record_cmd;
        C2SStageStat submit_cpu;
        C2SStageStat total_c2s;
    };
    virtual PresentPacingStats present_pacing_stats() const { return {}; }
    virtual C2SBreakdownStats c2s_breakdown_stats() const { return {}; }
    virtual uint64_t pace_before_capture_wait_count() const { return 0; }
    virtual void seed_pacing_samples_for_test(size_t /*count*/) {}
    virtual LastPresentWaitTimes last_present_wait_times() const { return {}; }
    virtual void set_frame_capture_wall_ms(double /*wall_ms*/, bool /*has_source_to_pickup*/ = false, double /*source_to_pickup_ms*/ = 0.0) {}
    virtual std::vector<FrameStageSplitSample> frame_stage_split_samples() { return {}; }
    virtual void set_pace_before_capture(bool /*enable*/) {}
    virtual bool pace_before_capture_active() const { return false; }
    virtual bool draw_pace_active() const { return false; }
    virtual int64_t last_present_start_qpc() const { return 0; }
    virtual double last_present_start_wall_ms() const { return 0.0; }
    virtual void set_dx12_input_active(bool /*enable*/) {}
    virtual void set_dx12_async_draw_wait_ms(uint64_t /*wait_ms*/) {}
    virtual uint64_t dx12_async_draw_wait_ms() const { return 0; }
    virtual bool dx12_input_active() const { return false; }
    virtual bool dx12_input_permanently_disabled() const { return false; }
    virtual hexen::vk_input::Stats dx12_input_fast_stats() const { return dx12_input_stats(); }
    virtual hexen::vk_input::Stats dx12_input_stats() const { return {}; }
};
static_assert(sizeof(AsyncVk::Frame)==96);
#ifdef HEXEN_ASYNC_VK
std::unique_ptr<AsyncVk> make_async_vk(HWND,ID3D11Device*,int,int,int,int,int,int,bool,bool,int,bool,AsyncVk::Shadow,AsyncVk::ShadowStats&,AsyncVk::Clocks*,bool,bool,AsyncVk::DirectStats*,AsyncVk::Trial);
#endif
