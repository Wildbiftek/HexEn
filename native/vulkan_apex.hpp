#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include "async_vulkan.hpp"
#include "vk_input_producer.hpp"

namespace hexen::vk_apex {

// Live-queried console capability bitmask for the native Qualcomm Adreno Vulkan 1.4 ICD.
struct Caps {
    uint32_t api_version = 0;
    uint32_t driver_version = 0;
    std::string device_name;
    std::string driver_info;

    // Vulkan 1.4 Core & zero-overhead submission stack
    bool dynamic_rendering = false;
    bool dynamic_rendering_local_read = false;
    bool synchronization2 = false;
    bool push_descriptor = false;
    bool push_descriptor_khr = false;
    bool base_tier_active = false;
    bool unified_image_layouts = false;
    bool host_image_copy = false;
    bool internally_synchronized_queues = false;
    bool shader_float16 = false;
    bool shader_subgroup_rotate = false;
    uint32_t subgroup_size = 0;
    uint32_t subgroup_stages = 0;
    uint32_t subgroup_ops = 0;
    bool subgroup_size_control = false;
    uint32_t min_subgroup_size = 0;
    uint32_t max_subgroup_size = 0;
    uint32_t required_subgroup_size_stages = 0;
    uint32_t proxy_required_subgroup_size = 0;
    bool proxy_subgroup_ok = false;

    // Low-latency presentation & cross-API zero-copy
    bool global_priority_supported = false;
    bool high_priority_active = false;
    bool fifo_latest_ready = false;
    bool present_id2 = false;
    bool present_wait2 = false;
    bool present_id = false;
    bool present_wait = false;
    bool acquire_unmodified = false;
    bool external_memory_host = false;
    uint64_t host_ptr_alignment = 4096;
    bool image_compression_control = false;
    bool swapchain_compression_control = false;
    bool calibrated_timestamps = false;
    double calibrated_max_dev_us = -1.0;
    uint32_t queue_family_count = 0;
    bool has_dedicated_compute_queue = false;
    struct QueueFamilyInfo {
        uint32_t index = 0;
        uint32_t flags = 0;
        uint32_t queue_count = 0;
        bool presentable = false;
        std::vector<uint32_t> global_priorities;
    };
    std::vector<QueueFamilyInfo> queue_families;

    // Adreno-exclusive VK_QCOM_* silicon extensions
    bool qcom_box_filter = false;
    uint32_t qcom_max_box_w = 0;
    uint32_t qcom_max_box_h = 0;
    bool qcom_block_match = false;
    bool qcom_r8_block_match = false;
    bool qcom_block_match2 = false;
    bool qcom_gather_linear = false;
    bool qcom_tile_memory_heap = false;
    bool qcom_tile_submit_boundary = false;
    uint64_t qcom_tile_heap_bytes = 0;
    uint32_t qcom_tile_mem_type = UINT32_MAX;
    bool qcom_tile_properties = false;
    uint32_t tile_width = 0;
    uint32_t tile_height = 0;
    bool qcom_elapsed_timer = false;
    bool cooperative_matrix = false;
};

enum class WinPresenter : int {
    VkSwapchain = 0, // Default everywhere (Android, Linux, and Windows default)
    Dxgi = 1,        // Windows-only (#ifdef _WIN32): zero-copy DXGI Flip-Model swapchain + DComp
};

inline const char* win_presenter_name(WinPresenter p) {
    return (p == WinPresenter::Dxgi) ? "dxgi" : "vkswapchain";
}

struct Config {
    bool hdr = true;                // true = R16G16B16A16_SFLOAT scRGB, false = B8G8R8A8_UNORM SDR
    bool use_qcom_box = true;       // Single-pass hardware TP textureBoxFilterQCOM area proxy
    bool foveate_area = false;      // Step 6: Per-cell QCOM box-area filter for foveated grids (off by default)
    uint32_t override_max_box_size = 0; // Test-only cap on maxBoxFilterBlockSize to verify sub-box splitting
    bool use_tile_memory = true;    // Bind transient compact/flow images into Adreno GMEM heap 2
    bool compact_in_tile_memory = true; // Place compactImg in GMEM when single_submit (false keeps UBWC DEVICE_LOCAL)
    bool single_submit = false;     // true = fuse proxy+flow+reconstruct in 1 submit (full GMEM for compact+flow)
    bool high_priority = false;     // Opt-in VK_QUEUE_GLOBAL_PRIORITY_HIGH (512, never REALTIME; --vk-high)
    bool use_fifo_latest = false;   // Opt-in VK_PRESENT_MODE_FIFO_LATEST_READY_KHR (default FIFO + present_wait2 depth 2)
    int present_wait_depth = 2;     // When FIFO: 0=no wait, 1=wait(presentId), 2=wait(presentId-1) (DX12 pq=2 parity)
    bool pace_before_capture = false; // r35 Step 5: Async-only FIFO pace wait before draining WGC pool (default OFF)
    bool use_host_image_copy = true;// vkCopyMemoryToImage direct tiled guide/edit upload
    bool skip_ready_sem = true;     // Skip redundant WDDM external semaphore wait when fence is signaled
    bool wide_refine = false;       // +/-8 residual motion search instead of +/-4
    bool use_external_host_proxy = false; // VK_EXT_external_memory_host zero-copy ION/host-pointer proxy output
    bool enable_flow_steps = false;   // Step 4: Vulkan QCOM v1 R8 short-step motion engine (off by default)
    bool enable_flow_catchup = false; // Step 5: Measured +-2 catch-up search using 0..2 short steps (off by default)
    bool base_tier = false;           // Step 6: Imitate Snapdragon X1-85 Vulkan 1.3 + QCOM ip1 base tier (off by default)
    bool disable_calibrated_timestamps = false; // Test switch: force observed-fence draw timing fallback
    bool disable_present_wait = false;          // Test switch: hide present_wait/present_wait2 to exercise fence pacing fallback
    bool enable_framewarp = false;    // Option B: Zero-history Vulkan Slipstream Framewarp (off by default)
    hexen::vk_input::Mode dx12_input_mode = hexen::vk_input::Mode::Off; // Step 4: DX12 compute proxy -> Vulkan draw (off by default)
    hexen::vk_input::ReadbackPath dx12_readback = hexen::vk_input::ReadbackPath::CopyReadback;
    bool dx12_skip_capture_wait = true;
    uint64_t dx12_wait_timeout_ms = 40;    // Sync base bound (scaled to >=120 ms in Sync await_proxy)
    uint64_t dx12_async_draw_wait_ms = 6;  // r39: Async bounded wait (6 ms sits above KCD II 5.2-5.5 ms svc95: 0.1% late draws, 0 backoffs)
    uint64_t dx12_pace_before_wait_bonus_ms = 0; // r36 Track 2: optional extra Async DX12 draw wait on frames where beforeCapture() retired WSI wait
    uint64_t dx12_stuck_timeout_ms = 250;  // Step 3: Job unfinished after ~250 ms trips 5 s cooldown
    double dx12_cooldown_ms = 5000.0;      // Cooldown on real failure / stuck job before retrying DX12 producer
    hexen::vk_input::FaultInject dx12_fault_inject = hexen::vk_input::FaultInject::None;
    uint32_t dx12_fault_after_frames = 8;
    uint64_t dx12_test_delay_ms = 0;       // Test-only GPU completion delay on DX12 compute queue (0 in production)
    uint64_t present_wait_test_delay_ms = 0; // Test-only extra delay during FIFO present wait (0 in production)
    bool eval_flow_readback = false;       // r37 Step 1: Opt-in flowImg host readback (--eval-motion-match, default OFF)
    bool catchup_time_scale = false;       // r38 Step 2: Time-scaled single CPU catch-up step (default OFF)
    int catchup_radius = 4;                // r38 Step 2/3A: CPU fallback catch-up search radius (2, 4, or 6; default 4)
    float catchup_scale_max = 2.5f;        // r38 Step 2: Upper clamp on catch-up time-scale ratio (default 2.5)
    double catchup_max_step_age_ms = 100.0;// r38 Step 2: Skip CPU catch-up steps older than this at draw time
    bool inline_gpu_flow_step = true;      // r38 Step 3A: Record GPU short-step inline inside drawCmd (no 2nd batch/stepDoneSem; default ON)
    bool flow_step_guided = true;          // r39 Track 2: Direct Step-Guided Flow (+-1 around verified GPU stepDelta; default ON, --no-flow-step-guided opt-out)
    bool vk_flow_8x8 = true;               // r40 Step 3: 8x8 flow field (3 px patch spacing, 1:1 with 8x8 short steps; default ON, --no-vk-flow-8x8 opt-out)
    int draw_pace_mode = 0;                // r40 Step 4b: 0=off, 1=fence, 2=late_depth1, 3=both (--vk-draw-pace)
    bool draw_complete_watch = false;      // r42 Step 1a: Dedicated thread watches drawDoneSem per frame (default OFF)
    bool overlap_select_dx12_wait = false; // r42 Step 4: Opt-in CPU select() before dx12_wait (default OFF; --vk-overlap-select-dx12 opt-in)
    bool late_apex_marker = false;         // r43 Step 2c: Opt-in capture-time graphics-queue timeline marker (default OFF)
    WinPresenter win_presenter = WinPresenter::VkSwapchain; // r43 Step 4: Windows-only presenter (default vkswapchain)
};

// Pure-Vulkan 1.4 console-grade AsyncVk factory (HDR FP16 + SDR BGRA8, 1x & 2x grids).
std::unique_ptr<AsyncVk> make_vulkan_apex(
    HWND hwnd, ID3D11Device* d3d11_device,
    int width, int height,
    int grid1_w, int grid1_h, int grid2_w, int grid2_h,
    const Config& cfg,
    bool verify,
    int lane,
    AsyncVk::Clocks* clocks,
    AsyncVk::DirectStats* direct,
    AsyncVk::Trial trial,
    Caps* out_caps = nullptr);

} // namespace hexen::vk_apex
