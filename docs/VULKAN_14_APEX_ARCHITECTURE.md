# HexEn Vulkan 1.4 Apex Console Backend (Adreno X2-90 / Snapdragon X2)

> **Status:** Optional source-built backend (`python -B -m scripts.async_vulkan --apex` -> `results/async-vulkan/apex/hexen_async.exe`). **DX12 Overlap remains the shipping Auto default** until live unlocked Mode-8 game benchmarks authorize any default change. Vulkan headers and `vulkan-1.dll` stay completely out of the shipping release binaries.

---

## 1. Live Adreno X2-90 Vulkan 1.4 Silicon Audit

Probed directly on Qualcomm Adreno X2-90 (`Driver Build f04e6a2672`, Date `11/24/2026`, Compiler `E17.52.16.00`, Vulkan `1.4.351`, `driverVersion 0.903.0`):

- **210 device extensions live**, including **17 `VK_QCOM_*`** extensions and full **Vulkan 1.4 Core**.
- **Wave-64 locked:** `minSubgroupSize = maxSubgroupSize = 64`, `shaderFloat16 = 1`, `shaderSubgroupRotate = 1`, `integerDotProduct4x8BitPacked* = 1`.
- **On-chip GMEM tile heap (`VK_QCOM_tile_memory_heap`):** Heap 2 = **`16,384,000 B` (`15.625 MiB`)**, `queueSubmitBoundary = 0`, `tileBufferTransfers = 1`.
- **Dynamic rendering tile geometry (`VK_QCOM_tile_properties`):** `vkGetDynamicRenderingTilePropertiesQCOM` returns **`896 × 960 × 1`** on both `2880×1800` HDR FP16 and SDR BGRA8 swapchains.
- **Zero-backlog VSync (`VK_KHR_present_mode_fifo_latest_ready`):** Supported and created cleanly (`rc = 0`) on **both** Win32 `2880×1800` HDR FP16 (`VK_FORMAT_R16G16B16A16_SFLOAT` + `EXTENDED_SRGB_LINEAR_EXT`) and SDR BGRA8 (`VK_FORMAT_B8G8R8A8_UNORM` + `SRGB_NONLINEAR_KHR`) swapchains.
- **Hardware image processing (`VK_QCOM_image_processing` 1 / 2 / 3):** `textureBoxFilter = 1` (`maxBox = 64×64`), `textureBlockMatch = 1` (`maxBlock = 64×64`), `textureBlockMatch2 = 1` (`maxWindow = 32×32`), `imageGatherLinear = 1` (IP3), `blockMatchExtendedClampToEdge = 0`.
- **Zero-copy host/ION memory (`VK_EXT_external_memory_host`):** `minImportedHostPointerAlignment = 4096 B` (enables direct Adreno GPU <-> Hexagon V81 FastRPC Heap 25 ION zero-copy buffers — unavailable in DX12 where `QNN_MEM_TYPE_DX12` returns `0x1f41`).
- **Native Adreno MMA (`VK_KHR_cooperative_matrix` + `VK_QCOM_cooperative_matrix_conversion`):** 18 native hardware matrix-multiply shapes (`64×64×16`, `64×32×16`, `64×16×16` FP16; `64×64×8` FP32; `64×64×32` INT8/UINT8).
- **Compression (`VK_EXT_image_compression_control` + `_swapchain`):** `VK_IMAGE_COMPRESSION_DEFAULT_EXT` (UBWC) supported on both `RGBA16F` and `BGRA8` (`FIXED_RATE_DEFAULT` unsupported, `rc = -11`).
- **Parked (`VK_QCOM_tile_shading` rev 2):** Reports 10/10 flags (`maxApron = 8`, `gran = 16×16`), kept parked and unexecuted because the prior `09/07/2026` driver crashed on live tile-shading dispatches.

---

## 2. Console-Grade 8-Pillar Re-Architecture

Implemented in `native/vulkan_apex.hpp`, `native/vulkan_apex.cpp`, `native/vk_apex_proxy.comp`, `native/vk_apex_flow.comp`, `native/vk_apex_fs.vert`, and `native/vk_apex_reconstruct.frag` (compiled to SPIR-V 1.6 `--target-env vulkan1.4`):

1. **Zero-overhead Vulkan 1.4 Core submission:** `VK_KHR_dynamic_rendering` (zero `VkRenderPass` / `VkFramebuffer`), `VK_KHR_synchronization2`, `VK_KHR_push_descriptor` (zero `VkDescriptorPool` / `vkUpdateDescriptorSets` churn), `VK_KHR_unified_image_layouts` (all internal images stay `VK_IMAGE_LAYOUT_GENERAL`), and `VK_KHR_internally_synchronized_queues`.
2. **Single-pass hardware area-averaged proxy (`VK_QCOM_image_processing`):** `textureBoxFilterQCOM` runs full-cell anti-aliased area averaging directly on Adreno's fixed-function Texture Processor, replacing DX12's 2-pass `csAreaMid -> csProxy` and its intermediate DRAM texture. Writes both `compactImg` (for GPU flow/reconstruct) and `umaProxy` (for Hexagon NPU) in one Wave-64 pass.
3. **15.625 MiB on-chip Adreno GMEM residency (`VK_QCOM_tile_memory_heap`):** Strictly honors `queueSubmitBoundary = 0`. In Split Early-Proxy mode, `flowImg` lives in on-chip GMEM (`flow=1`) while `compactImg` lives in UBWC `DEVICE_LOCAL`; in Single-Submit mode (`--vk-piggyback-proxy`), **both** `compactImg` (`1.875 MiB`) and `flowImg` (`~20 KiB`) live in GMEM (`compact=1, flow=1`) with zero DDR round-trips.
4. **Zero-staging data movement:** Direct `vkCopyMemoryToImage` (`VK_EXT_host_image_copy` / Vulkan 1.4 Core) uploads tiled `guideImg` and `editImg` from the CPU straight into optimal GPU textures with zero staging buffer; `umaProxy` uses host-cached UMA (`DEVICE_LOCAL | HOST_VISIBLE | HOST_CACHED`) or `VK_EXT_external_memory_host` for direct external ION/host-pointer writes.
5. **Wave-64 native FP16 shaders with 100% r28 Apex Lock parity:** `8×8` compute workgroups (= 1 exact 64-lane Adreno wave) + fullscreen-triangle fragment reconstruction supporting HDR FP16 scRGB, SDR BGRA8, `1x_640` & `2x_320_384` grids, `±4` / `±8` residual motion refinement, two-band continuous Async, r28 color-guided disocclusion fill, Surface Lock, HUD Text Guard, and split/wipe comparison.
6. **Zero-backlog Win32 presentation:** `VK_PRESENT_MODE_FIFO_LATEST_READY_KHR` + `VK_KHR_present_id2` / `VK_KHR_present_wait2` + `VK_EXT_image_compression_control_swapchain`.
7. **Zero-copy WGC handoff:** `VK_EXT_external_memory_acquire_unmodified` + signaled-fence cross-API semaphore skip (`--vk-skip-ready-sem`, proven `-92%` WDDM proxy-start stall in R22).
8. **Hardware GPU timestamp telemetry:** 24-query `VkQueryPool` (`vkCmdWriteTimestamp2`, 8 timestamps × 3 ring slots) capturing per-pass `proxy`, `flow`, `reconstruct`, and `total` GPU ms + CPU upload/submit times.

---

## 3. Hardware Quirks Discovered & Solved on Adreno X2-90

1. **`vkGetDeviceQueue2` required for `VK_KHR_internally_synchronized_queues`:** Creating queues with `VK_DEVICE_QUEUE_CREATE_INTERNALLY_SYNCHRONIZED_BIT_KHR` causes legacy `vkGetDeviceQueue` to return `VK_NULL_HANDLE` per Vulkan 1.4 spec. `vulkan_apex.cpp` uses `vkGetDeviceQueue2` with matching flags.
2. **`VK_QCOM_tile_memory_heap` requires `vkGetImageMemoryRequirements2` + `VkTileMemoryRequirementsQCOM`:** Calling legacy `vkGetImageMemoryRequirements` hides heap 2 (`memoryTypeBits` masks out `bit 10 = 0x400`). Chaining `VkTileMemoryRequirementsQCOM` onto `VkMemoryRequirements2` alongside `VK_IMAGE_USAGE_TILE_MEMORY_BIT_QCOM` exposes `bit 10` and yields `tileSize = 1,966,080 B`, `tileAlign = 8192 B`, `bindTileRc = 0`.
3. **Adreno `B8G8R8A8_UNORM` external D3D12 shader-read quirk:** Importing a D3D12 `DXGI_FORMAT_B8G8R8A8_UNORM` shared texture as `VK_FORMAT_B8G8R8A8_UNORM` samples as `(0, 0, 0)` in Adreno shaders (`texelFetch` / `textureBoxFilterQCOM`). Importing the exact same shared handle as `VK_FORMAT_R8G8B8A8_UNORM` matches Adreno's internal tiled channel layout and reads **bit-exact `0.00000` max error** with zero conversion copy.
4. **Never transition external D3D12 textures from `VK_IMAGE_LAYOUT_UNDEFINED`:** Always acquire externally written WGC textures with `oldLayout = VK_IMAGE_LAYOUT_GENERAL` and `srcQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL` so the driver never UBWC-fast-clears imported pixels.

---

## 4. Measured Hardware Results (`tests/vulkan_apex_bench.cpp`, 2880×1800, Adreno X2-90)

Hardware-timestamped (`vkCmdWriteTimestamp2`) median GPU pass timings, p95 total GPU, CPU record+submit time, zero-edit identity max error, and active-edit RMS across 36 timed frames after 6 warmup frames per arm:

| Case (2880×1800) | Arm | Proxy GPU | Flow GPU | Recon GPU | Total GPU p50 | Total GPU p95 | CPU Submit | Identity Max Err | NaN | Features Active |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---|
| **HDR 1x_640** | `vk_legacy_style` | 0.177 ms | 0.134 ms | 1.121 ms | 1.468 ms | 1.481 ms | 0.256 ms | `0.00000` | 0 | 4-tap, DDR, FIFO, staging |
| **HDR 1x_640** | `vk14_apex_split` | 0.177 ms | 0.126 ms | 1.048 ms | 1.352 ms | 2.043 ms | **0.041 ms** | `0.00000` | 0 | `box=1 gmem(flow)=1 flr=1 hic=1` |
| **HDR 1x_640** | `vk14_apex_gmem` | **0.172 ms** | **0.123 ms** | **1.035 ms** | **1.331 ms** | 1.509 ms | 0.051 ms | `0.00000` | 0 | `box=1 gmem(all)=1 flr=1 hic=1 ion=1` |
| **SDR 1x_640** | `vk_legacy_style` | 0.101 ms | 0.122 ms | 1.177 ms | 1.441 ms | 1.470 ms | 0.261 ms | `0.00000` | 0 | 4-tap, DDR, FIFO, staging |
| **SDR 1x_640** | `vk14_apex_split` | 0.096 ms | 0.125 ms | 1.164 ms | 1.388 ms | **1.406 ms** | **0.043 ms** | `0.00000` | 0 | `box=1 gmem(flow)=1 flr=1 hic=1` |
| **SDR 1x_640** | `vk14_apex_gmem` | **0.094 ms** | 0.124 ms | **1.153 ms** | **1.373 ms** | 1.946 ms | 0.050 ms | `0.00000` | 0 | `box=1 gmem(all)=1 flr=1 hic=1 ion=1` |
| **HDR 2x_320_384** | `vk_legacy_style` | 0.298 ms | 0.110 ms | 1.031 ms | 1.458 ms | 1.467 ms | 0.166 ms | `0.00000` | 0 | 4-tap, DDR, FIFO, staging |
| **HDR 2x_320_384** | `vk14_apex_split` | 0.326 ms | 0.112 ms | **1.020 ms** | 1.459 ms | 1.487 ms | 0.051 ms | `0.00000` | 0 | `box=1 gmem(flow)=1 flr=1 hic=1` |
| **HDR 2x_320_384** | `vk14_apex_gmem` | 0.322 ms | 0.117 ms | 1.079 ms | 1.519 ms | 2.257 ms | **0.044 ms** | `0.00000` | 0 | `box=1 gmem(all)=1 flr=1 hic=1 ion=1` |
| **SDR 2x_320_384** | `vk_legacy_style` | 0.138 ms | 0.111 ms | 1.148 ms | 1.416 ms | 1.491 ms | 0.152 ms | `0.00000` | 0 | 4-tap, DDR, FIFO, staging |
| **SDR 2x_320_384** | `vk14_apex_split` | 0.145 ms | 0.112 ms | 1.139 ms | 1.396 ms | 1.913 ms | **0.044 ms** | `0.00000` | 0 | `box=1 gmem(flow)=1 flr=1 hic=1` |
| **SDR 2x_320_384** | `vk14_apex_gmem` | 0.144 ms | 0.111 ms | **1.129 ms** | **1.387 ms** | **1.466 ms** | 0.048 ms | `0.00000` | 0 | `box=1 gmem(all)=1 flr=1 hic=1 ion=1` |

**Key takeaways:**
- **CPU submission overhead drops ~6×** (`0.256 ms -> 0.041 ms`) via `VK_KHR_push_descriptor` + `VK_KHR_dynamic_rendering` + `vkCopyMemoryToImage`.
- **Hardware `textureBoxFilterQCOM` area averaging** is **faster** than 4-tap point sampling at `1x_640` (`0.172 ms` HDR / `0.094 ms` SDR) while sampling every source pixel in the cell.
- **Bit-exact `0.00000` zero-edit identity** across all 12 HDR & SDR configurations, including full GMEM (`compact=1, flow=1`) and `VK_EXT_external_memory_host` (`ion=1`).
- **Remaining WDDM scheduling caveat:** On Windows WDDM, Vulkan queues historically shared WDDM Node 0 (`3D`) with the game's graphics queue (whereas DX12 Compute uses WDDM Node 4 `Compute`). Live unlocked Mode-8 game comparisons against DX12 Overlap are required before recommending Vulkan Apex over DX12 Overlap under heavy 3D GPU load.

---

## 5. Unexplored High-Upside Silicon Avenues (Next Wave)

1. **Direct GPU -> Hexagon V81 ION ring (`VK_EXT_external_memory_host`):** Wire `HexagonV81Direct`'s FastRPC Heap 25 ION input tensors directly into `ApexRenderer`'s `umaProxy` slots so Adreno writes straight into Hexagon V81's NPU input RAM with zero CPU pack/copy (currently proven in `vulkan_apex_bench.cpp` via `use_external_host_proxy = true`).
2. **Adreno MMA neural/flow shaders (`VK_KHR_cooperative_matrix` + `VK_QCOM_cooperative_matrix_conversion`):** 18 native FP16/INT8 MMA shapes are live on X2-90 — suitable for a tiny GPU temporal-stability/confidence filter or learned motion estimator running in <0.2 ms right alongside reconstruction.
3. **One-instruction bilinear gather (`VK_QCOM_image_processing3` `imageGatherLinear`):** Could accelerate 4-tap JBU + 8-tap r28 color-guided disocclusion sampling inside `vk_apex_reconstruct.frag`.

---

## 6. Build & Run

```powershell
# Build the optional Vulkan 1.4 Apex player (HDR + SDR)
.\.venv\Scripts\python.exe -B -m scripts.async_vulkan --apex

# Launch directly against an open game window
.\results\async-vulkan\apex\hexen_async.exe --vulkan-async --vk-skip-ready-sem --preset b --res 640
```
