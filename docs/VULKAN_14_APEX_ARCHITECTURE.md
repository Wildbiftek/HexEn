# HexEn Vulkan 1.4 Apex Console Backend (Adreno X2-90 / Snapdragon X2)

> **Status:** Built directly into both shipping overlay binaries (`universal_hexagon_overlay.exe` and `HexEn.exe`, dynamically loading `vulkan-1.dll` via `LoadLibraryW` with zero static import dependency) and selectable live under **System → Graphics backend → Vulkan** (or `--presentation vulkan`). **DX12 Overlap remains the `Auto` default** until real-game Mode-8 benchmarks authorize any default change.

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
- **Confirmed Driver Stub (`VK_NV_optical_flow`, re-verified on `11/24/2026` driver `0.903.0`):** `VkFormatProperties3` reports `0` formats with `OPTICAL_FLOW_IMAGE/VECTOR/COST` feature bits across all 221 Vulkan + YCbCr formats; `vkGetPhysicalDeviceImageFormatProperties2` with `VkOpticalFlowImageFormatInfoNV` returns `VK_ERROR_FORMAT_NOT_SUPPORTED (-11)` for every usage bit (0..27) and tiling; and all 9 isolated `vkCmdOpticalFlowExecuteNV` quirk variants (`R8`/`RGBA8`, `pNext`/`noPNext`, `FAST`/`MEDIUM`/`SLOW`/`UNKNOWN`, `OPTIMAL`/`LINEAR`, `GENERAL`/`SHADER_READ_ONLY_OPTIMAL`, `barrier1`/`barrier2`, queue index `0`/`1`, `256×256`/`640×384`) timed out at 800 ms while the no-execute control completed in `1.23 ms`. Permanently dropped in favor of HexEn's `0.123 ms` Wave-64 GMEM flow shader (`vk_apex_flow.comp`).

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

## 5. Zero-Copy Adreno X2-90 -> Hexagon V81 ION Lift (`vk_apex_ion_lift.comp`)

Via `VK_EXT_external_memory_host`, `ApexRenderer` imports Hexagon V81's 3-slot persistent FastRPC Heap 25 `ION_FLAG_CACHED` input tensor ring (`14.06 MiB × 3` at `1x_640`, `5.25 MiB × 3` at `384`, `3.75 MiB × 3` at `320`) directly into Vulkan device address space (`coherent=1`, zero manual cache flush/invalidate required between Adreno and CDSP).

Immediately after `vk_apex_proxy.comp` writes `compactImg` (while it is still hot in Adreno GMEM/L2), `vk_apex_ion_lift.comp` runs in the same command buffer (Wave-64 `8×8` workgroups, 64-byte `uvec4` coalesced writes) to fuse white-point scaling, conditioning channels, static FP16 noise, the `16×32` FP16 lift GEMM, and `UFIXED_POINT_16` quantization straight into Hexagon's ION buffer — eliminating up to **`14.06 MiB/frame`** of CPU-to-ION write traffic and skipping `run_front_from_proxy` on the producer thread.

**Adreno X2-90 FP16/FP32 FMA Hardware Discovery & Exact Parity Solution:**
Adreno X2-90 hardware `mad.f16` and `mad.f32` execute unfused (`round(a*b) + c`) even when SPIR-V emits `GLSL.std.450 Fma` + `OpExecutionMode RoundingModeRTE 16`. Because the 31-block ViT backbone amplifies even 1-LSB input differences, `vk_apex_ion_lift.comp` emulates exact IEEE-754 single-rounding FP16 FMA via FP32 exact product + Knuth `TwoSum` + Boldo-Melquiond Round-to-Odd (`fma16Exact`), and exact FP32 FMA quantization via Veltkamp 12+12 split (`quantizeExact`).

**Bit-Exact Live Hardware Verification (`tests/vulkan_apex_ion_bench.cpp`, real `models/dlss5_presetb_unified`, Adreno X2-90 + Hexagon V81):**

| Graph | Grid (ION Size) | CPU NEON (4t / 8t) | GPU ION Lift | Speedup | U16 Input Diffs | Hexagon V81 Output Diffs | QNN HTP p50 | Hardware Coherent |
|---|---|---:|---:|---:|---:|---:|---:|:---:|
| **`g_320`** | `320×192` (`3.75 MiB`) | `0.235 / 0.213 ms` | **`0.095 ms`** | **2.5×** | **`0 / 1,966,080`** | **`0 / 245,760`** | `6.27 ms` | `1` (0 copy diff) |
| **`g_384`** | `384×224` (`5.25 MiB`) | `0.284 / 0.287 ms` | **`0.142 ms`** | **2.0×** | **`0 / 2,752,512`** | **`0 / 344,064`** | `8.64 ms` | `1` (0 copy diff) |
| **`g_640`** | `640×360` (`14.06 MiB`) | `0.646 / 0.586 ms` | **`0.403 ms`** | **1.6×** | **`0 / 7,372,800`** | **`0 / 921,600`** | `21.12 ms` | `1` (0 copy diff) |

- **Total verified bit-exact:** `0 / 12,091,392` quantized input elements and `0 / 1,511,424` Hexagon V81 output elements across all three production graphs (`rms = 0.000000`, `max = 0`).

---

## 6. Live Unlocked Head-to-Head: Vulkan 1.4 Apex vs DX12 Overlap

Measured unlocked on Snapdragon X2 Elite Extreme (`Adreno X2-90` + `Hexagon V81`) targeting the `2880×1800` 60 FPS x64 DX11 borderless stand-in (`1x_640`, Preset B, mirrored order, 10 s/arm × 2 mirrored rounds for HDR; 8 s/arm for SDR). Heavy GPU load adds `preempt_producer --mode dx12-gfx --chunks 4 --depth 2 --duty 100` (100% rival 3D DX12 workload).

### A. HDR `2880×1800` 60 FPS — Heavy 100% 3D DX12 GPU Contention (2 mirrored rounds)

| Arm | DispFPS (r0 / r1) | Fresh/s (r0 / r1) | Prod CPU/eff | Gap p95 (r0 / r1) | Age p95 (r0 / r1) | ION Lifted | SoC W | Rival 3D b/s |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| **`dx12_overlap` (shipping)** | `33.52` (`34.73 / 32.31`) | `23.01` (`24.01 / 22.00`) | `2.34 ms` | `144.93 ms` (`138.3 / 151.6`) | `238.37 ms` (`240.1 / 236.7`) | `0 / 528` | `44.5 W` | `55.7` |
| **`vk14_apex_cpu` (Compute)** | **`40.71`** (`40.14 / 41.29`) | **`28.28`** (`27.38 / 29.17`) | `1.93 ms` | **`43.56 ms`** (`45.4 / 41.7`) | **`183.27 ms`** (`204.4 / 162.2`) | `0 / 623` | `45.4 W` | `55.1` |
| **`vk14_apex_ion` (Compute + ION)** | `37.23` (`34.00 / 40.47`) | `25.58` (`23.26 / 27.90`) | **`1.43 ms`** | `58.21 ms` (`66.4 / 50.0`) | `200.63 ms` (`213.3 / 188.0`) | `387 / 579` | `45.1 W` | `55.1` |
| **`vk14_apex_gmem_ion` (GMEM + ION)** | **`40.94`** (`40.84 / 41.04`) | **`29.20`** (`29.49 / 28.91`) | `1.73 ms` | **`45.60 ms`** (`43.6 / 47.6`) | `208.74 ms` (`220.5 / 197.0`) | `486 / 631` | `46.3 W` | `54.6` |

### B. HDR `2880×1800` 60 FPS — Unloaded (2 mirrored rounds)

| Arm | DispFPS | Fresh/s (r0 / r1) | Prod CPU/eff | QNN p50 | ION Lifted | Gap p95 | Age p95 | SoC W |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| **`dx12_overlap`** | `57.66` | `42.01` (`42.07 / 41.95`) | `2.73 ms` | `21.16 ms` | `0 / 848` | `17.63 ms` | **`51.71 ms`** | **`15.6 W`** |
| **`vk14_apex_cpu`** | `57.88` | `42.29` (`42.01 / 42.57`) | `2.70 ms` | `21.10 ms` | `0 / 857` | `17.61 ms` | `53.12 ms` | `17.1 W` |
| **`vk14_apex_ion`** | `57.68` | **`43.88`** (`43.61 / 44.15`) | **`1.59 ms`** | `20.94 ms` | **`890 / 892` (99.8%)** | **`17.57 ms`** | `53.08 ms` | `16.9 W` |
| **`vk14_apex_gmem_ion`** | **`58.00`** | **`44.19`** (`44.24 / 44.15`) | `1.71 ms` | **`20.90 ms`** | **`890 / 897` (99.2%)** | `17.71 ms` | `70.13 ms` | `18.3 W` |

### C. SDR BGRA8 `2880×1800` 60 FPS — Unloaded (1 round)

| Arm | DispFPS | Fresh/s | Prod CPU/eff | QNN p50 | ION Lifted | Gap p95 | Age p95 | SoC W |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| **`dx12_overlap`** | `57.34` | `41.70` | `2.91 ms` | `21.11 ms` | `0 / 338` | **`17.34 ms`** | **`51.80 ms`** | **`15.7 W`** |
| **`vk14_apex_ion`** | `57.09` | **`43.50`** | `2.08 ms` | `21.00 ms` | **`352 / 353` (99.7%)** | `17.37 ms` | `52.26 ms` | `16.5 W` |
| **`vk14_apex_gmem_ion`** | **`57.89`** | **`44.04`** | **`1.88 ms`** | **`20.88 ms`** | **`353 / 358` (98.6%)** | `17.48 ms` | `70.40 ms` | `17.6 W` |

**Verdict:**
- Under **100% 3D GPU contention**, Vulkan 1.4 Apex outperforms shipping DX12 Overlap cleanly in both mirrored rounds: **+21–22% display FPS** (`33.5 -> 40.7–40.9 FPS`), **+23–27% fresh NPU corrections/s** (`23.0 -> 28.3–29.2/s`), and **-69–70% p95 display stutter** (`144.9 ms -> 43.6–45.6 ms`, **3.3× tighter**) with rival 3D throughput within ~1–2% (`55.7` vs `54.6–55.1 b/s`).
- **Zero-Copy ION Lift (`vk14_apex_ion`)** hits **99.8% HDR / 99.7% SDR** unloaded lift rate, cuts producer CPU time per effect by **-41–42%** (`2.73 -> 1.59 ms`), and boosts fresh NPU throughput by **+4.5% (`+1.9 fresh/s`)** while keeping correction age matched (`53.1 ms` vs `51.7 ms`).
- **Tradeoffs to watch in real games:** Unloaded SoC power is `+1.3 W` higher than DX12 Overlap (`16.9 W` vs `15.6 W`), and `--vk-piggyback-proxy` (Full-GMEM single-submit) trades `+17 ms` unloaded correction age (`70.1 ms` vs `53.1 ms`) for maximum consistency under 100% 3D load (`40.84 / 41.04 FPS`, `0.20 FPS` spread). Live real-game Mode-8 validation (e.g. KCD 2 / Clair Obscur) remains the gate before considering any default change.

---

## 7. Unexplored High-Upside Silicon Avenues (Future Wave)

1. **Adreno MMA neural/flow shaders (`VK_KHR_cooperative_matrix` + `VK_QCOM_cooperative_matrix_conversion`):** 18 native FP16/INT8 MMA shapes are live on X2-90 — suitable for a tiny GPU temporal-stability/confidence filter or learned motion estimator running in <0.2 ms right alongside reconstruction.
2. **One-instruction bilinear gather (`VK_QCOM_image_processing3` `imageGatherLinear`):** Could accelerate 4-tap JBU + 8-tap r28 color-guided disocclusion sampling inside `vk_apex_reconstruct.frag`.

---

## 8. Build & Run

Vulkan 1.4 Apex + Zero-Copy ION Lift is compiled directly into `universal_hexagon_overlay.exe` and `HexEn.exe` whenever Vulkan headers and `glslangValidator` are present (with zero static `vulkan-1.dll` link dependency):

```powershell
# Rebuild main overlay + tray executable with Vulkan 1.4 Apex built in
.\.venv\Scripts\python.exe -B -m scripts.run_universal_overlay --build-only

# Or pick "Vulkan" directly inside HexEn.exe -> System -> Graphics backend!
# CLI launch (zero extra flags required; Async Compute + Zero-Copy ION Lift active by default):
.\results\universal_hexagon_overlay\universal_hexagon_overlay.exe --presentation vulkan --preset 1x_640

# Optional Full-GMEM Single-Submit mode (maximum 100% GPU-load stability, +1 frame unloaded age):
.\results\universal_hexagon_overlay\universal_hexagon_overlay.exe --presentation vulkan --vk-piggyback-proxy --preset 1x_640
```
