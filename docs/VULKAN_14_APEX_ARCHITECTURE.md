# HexEn Vulkan 1.4 Apex Console Backend (Adreno X2-90 / Snapdragon X2)

> **Status (r42 · Speed Trap):** Built directly into both shipping overlay binaries (`universal_hexagon_overlay.exe` and `HexEn.exe`, dynamically loading `vulkan-1.dll` via `LoadLibraryW` with zero static import dependency) and selectable live under **System → Graphics backend → Vulkan** (or `--presentation vulkan`). **DX12 Overlap remains the `Auto` default** on Windows (upgraded in r38–r40 with `--dx12-early-pickup`, `2.2×` faster Node-1 compute `--dx12-inline-gpu-step`, `--flow-step-guided`, and dense **`8×8` still-safe flow `--dx12-flow-8x8`**, confirmed `3/3` picture IMPROVED with `0` regressions in r42). Since r29's baseline below, r30–r42 upgraded Vulkan Apex to Paced FIFO (`fifo_wait2`), calibrated GPU draw timing (`native/vk_clock.hpp`), Windows `--vk-dx12-input auto` with an exact 2-pass separable box proxy + fixed `6 ms` Async draw wait (`--vk-dx12-input off` for Pure Vulkan / Android / Linux), **4-slot immutable GPU-fenced `CorrectionRing` (`native/correction_ring.hpp`) + capture-decoupled `--vk-late-apex deferred` (Default ON in r41+, `--no-vk-late-apex` opt-out; upgraded in r42 with Pure Vulkan `last_proxy_service_ms()` proxy-lead calibration lifting Pure Vulkan UE5 `1x_512` `13.1 → 20.97/s`, while sweeping `7/7 PRIMARY IMPROVED` over DX12 Overlap in UE5 `1x_512` and standing down `97.2%` cleanly on CryEngine *KCD II*)**, **inline `drawCmd` QCOM GPU short-step motion (`--vk-inline-gpu-step`)** with **4-step chaining + dense `8×8` still-safe `--flow-step-guided` (`--vk-flow-8x8`, `41,365/41,365` partial-tile SPIR-V parity)** and radius-4 background Oryon CPU fallback (`--vk-shed-cpu-steps`), per-frame stage split + `--vk-draw-complete-watch` + `vk_c2s_breakdown` forensics proving **Hypothesis B** (Qualcomm's Windows `vkQueuePresentKHR` WSI tax, addressed by [R43_WINDOWS_VULKAN_SWAPCHAIN_BYPASS_PLAN.md](R43_WINDOWS_VULKAN_SWAPCHAIN_BYPASS_PLAN.md)), single-pass `1×` Async foveation (`--async-1x-foveate`; Foveated NR stays OFF by default), adaptive O(1) `--vk-pace-before-capture auto`, and `--foveate-area`. See [R42_RELEASE.md](R42_RELEASE.md) and [R42_VALIDATION_AND_FINDINGS.md](R42_VALIDATION_AND_FINDINGS.md) for current live two-game benchmarks.

---

## 1. Live Adreno X2-90 Vulkan 1.4 Silicon Audit

Probed directly on Qualcomm Adreno X2-90 (`Driver Build f04e6a2672`, Date `11/24/2026`, Compiler `E17.52.16.00`, Vulkan `1.4.351`, `driverVersion 0.903.0`):

- **210 device extensions live**, including **17 `VK_QCOM_*`** extensions and full **Vulkan 1.4 Core**.
- **Wave-64 locked:** `minSubgroupSize = maxSubgroupSize = 64`, `shaderFloat16 = 1`, `shaderSubgroupRotate = 1`, `integerDotProduct4x8BitPacked* = 1`.
- **On-chip GMEM tile heap (`VK_QCOM_tile_memory_heap`):** Heap 2 = **`16,384,000 B` (`15.625 MiB`)**, `queueSubmitBoundary = 0`, `tileBufferTransfers = 1`.
- **Dynamic rendering tile geometry (`VK_QCOM_tile_properties`):** `vkGetDynamicRenderingTilePropertiesQCOM` returns **`896 × 960 × 1`** on both `2880×1800` HDR FP16 and SDR BGRA8 swapchains.
- **Zero-backlog VSync (`VK_KHR_present_mode_fifo_latest_ready`):** Supported and created cleanly (`rc = 0`) on **both** Win32 `2880×1800` HDR FP16 (`VK_FORMAT_R16G16B16A16_SFLOAT` + `EXTENDED_SRGB_LINEAR_EXT`) and SDR BGRA8 (`VK_FORMAT_B8G8R8A8_UNORM` + `SRGB_NONLINEAR_KHR`) swapchains.
- **Hardware image processing (`VK_QCOM_image_processing` 1 / 2 / 3):** `textureBoxFilter = 1` (`maxBox = 64×64`), `textureBlockMatch = 1` (`maxBlock = 64×64`), `textureBlockMatch2 = 1` (`maxWindow = 32×32`), `imageGatherLinear = 1` (IP3), `blockMatchExtendedClampToEdge = 0`.
- **Zero-copy host/ION memory (`VK_EXT_external_memory_host`):** `minImportedHostPointerAlignment = 4096 B` (enables direct Adreno GPU <-> Hexagon V81 FastRPC Heap 25 ION zero-copy buffers — unavailable in DX12 where `QnnHtp.dll` rejects `QNN_MEM_TYPE_DX12` (`memType = 4`) as `Unsupported Platform Mem Type 4 on arch 81`, mapped to `0x1f41`).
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

### 5a. External-Host Coherency Hardening, Self-Check & Native DX12–HTP Audit (`unlocked, AC`)

Verified on Adreno X2-90 (`32.0.187.1`, Vulkan `1.4.351`) + Hexagon V81 (`30.0.230.10000`, QAIRT `2.53.0.261127`):

- **Spec-compliant Vulkan memory mapping & coherency (`native/vulkan_apex.cpp`, `native/vk_flow_steps.hpp`):**
  - Regular UMA storage/transfer buffers now prefer `DEV_LOCAL | HOST_VISIBLE | HOST_COHERENT | HOST_CACHED` (`mt = 6`) before non-coherent `mt = 3` (which is not offered for storage/transfer buffers on Adreno `32.0.187.1`), avoiding redundant host invalidations and guaranteeing visibility on `ionNoiseBuf`/`ionWeightsBuf`.
  - FastRPC Heap 25 ION imports (`VK_EXT_external_memory_host`, `4096 B` alignment) expose `memoryTypeBits = 0x12` (`mt = 1` non-host-visible `DEV_LOCAL` and `mt = 4` `DEV_LOCAL | HOST_VISIBLE | HOST_COHERENT`). Reconciling the earlier `r19` probe (`mt = 1`, non-coherent): production `makeExternalHostBuffer()` and `importExternalIonBuffer()` now strictly require `VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT` (selecting `mt = 4`, never `mt = 1`), call `vkMapMemory` explicitly (verified in-place `mapped == hostPtr` with zero aliasing), unmap cleanly on destruction, and guard all `vkFlushMappedMemoryRanges`/`vkInvalidateMappedMemoryRanges` calls with `vkMapped && hostVisible && !hostCoherent` (`VUID-VkMappedMemoryRange-memory-00684` compliant).
  - Windows `libcdsprpc.dll` (`qcadsprpc8480.inf_arm64`) does not export `rpcmem_sync_cache`; cross-device visibility relies on hardware cache coherence (`mt = 4`, `CacheCoherentUMA = 1`) plus Vulkan `VK_ACCESS_2_HOST_READ_BIT` release barriers before CPU pickup / Hexagon submission.
- **True ION coherency self-check (`native/vk_selfcheck.hpp`, `--verify-vk-selfcheck`):**
  - No longer infers `ion_coherent` from extension advertisement. Runs a live FastRPC Heap 25 allocation + `QnnMem_register(QNN_MEM_TYPE_ION)` + Vulkan external-host import + 2 alternating adversarial HDR frames (`GPU -> ION -> Hexagon V81` vs `CPU NEON -> Hexagon V81`, `0` mismatches) and reports the full `ion_coherency` capability/verification record (`selected_mem_type_index = 4`, `supported_mem_type_bits = 18`, `host_visible = true`, `host_cached = false`, `host_coherent = true`, `vk_mapped_same_ptr = true`, `qnn_registered = true`, `cross_device_verified = true`, `cache_maintenance_required = false`, `zero_copy_safe = true`).
- **7-direction cross-device coherency stress (`tests/vk_coherency_stress.cpp`):**
  - Verified **`0` tensor diffs and `0` canary corruptions** across all 7 transfer paths (`CPU->GPU`, `GPU->CPU`, `CPU->HTP`, `HTP->CPU`, `GPU->HTP`, `HTP->GPU`, `GPU->HTP->GPU`) over **42** wraparound iterations and 3 epochs (24× `640×360` with mid-stream `IonSlotRing` resets, 12× `960×540` resize + Vulkan restart, 6× `640×360` full QNN HTP context restart; `CPU<->GPU` coherent `mt = 6` 12× adversarial/random/partial-update `0` diffs; non-coherent buffer type explicitly reported `UNAVAILABLE` on Adreno `32.0.187.1`).
  - Re-verified `tests/vulkan_apex_ion_bench.cpp` bit-exact (`0 / 12,091,392` U16 input diffs, `0 / 1,511,424` Hexagon V81 output diffs; `g_320` `0.111 ms`, `g_384` `0.154 ms`, `g_640` `0.525 ms`).
- **Definitive native DX12 -> Hexagon V81 verdict (`tests/dx12_qnn_mem_probe.cpp`):**
  - `QnnGpu.dll` (`backend 3.17.0`, control) accepted `QnnMem_register(QNN_MEM_TYPE_DX12)` with **`0x0 (QNN_SUCCESS)` on 10/10** valid D3D12 resource/heap types (`default_nonshared`, `default_shared`, `default_shared_noflags`, `upload_nonshared`, `readback_nonshared`, `custom_uma_L0_wb`, `custom_uma_L0_wc`, `gpu_upload_nonshared`, `placed_shared_heap`, `placed_cross_adapter_heap`) passing `ID3D12Resource*` — proving the handle contract.
  - `QnnHtp.dll` (`backend 5.53.0`, Hexagon V81) rejected **12/12** cases (all 10 heap/resource types plus flat 1D `UINT_8` and `FLOAT_32` tensors) with **`0x1f41 (QNN_MEM_ERROR_INVALID_HANDLE)`**, logging internally: `[L1] <E> Unsupported Platform Mem Type 4 on arch 81`. Native DX12 zero-copy into Hexagon V81 is therefore definitively unsupported in QAIRT `2.53.0.261127`.
  - Reverse direction: `ID3D12Device3::OpenExistingHeapFromAddress` on FastRPC Heap 25 ION returned `S_OK (0x00000000)` at runtime, confirming shared physical UMA backing, but is intentionally **not** used in production DX12 because Microsoft explicitly restricts `OpenExistingHeapFromAddress` to diagnostic/PIX tools.
  - **Production consequence:** Vulkan 1.4 Apex (`VK_EXT_external_memory_host` + coherent `mt = 4` FastRPC ION) remains the only production-legal GPU<->Hexagon V81 zero-copy bridge on Windows ARM64, while DX12 Overlap remains `Auto` default due to WDDM Node-4 Async Compute contention isolation.

### 5b. Zero-History Vulkan Slipstream Framewarp (`--vk-framewarp`, Opt-In, `unlocked, AC`)

Implemented cleanly behind `--vk-framewarp` (default OFF; DX12 and default Vulkan paths untouched):

- **Platform-neutral motion bridge & Node-0 pacer (`native/vk_slipstream.hpp`, `tests/vk_slipstream.cpp`):**
  - `VkSlipField` aggregates consecutive `vk_flow_steps` dense `8×8` hardware QCOM v1 motion tiles (`80×45` at `640×360`, already in host-cached UMA, `~20 µs` CPU) directly into the `5×3` regional `slipstream::Flow` grid — requiring **zero extra GPU motion search**, **zero alpha-channel patch packing**, and **zero 3-frame full-res history copies** (`592 B` `WarpUBO` vs `124.5 MiB` legacy history ring).
  - Applies exact `slipstream::Camera` temporal consistency, spatial neighbor consensus, multi-layer strict separation (`0x20000`), uniform-pan collapse (`0x10000`), and a 1-tile-dilated `4096`-bit stationary HUD/foreground hold mask (`0x80000`) built directly from accepted zero-motion `vk_flow_steps` tiles.
  - `VkSlipPacer` protects WDDM Node-0 real-frame latency via `DwmGetCompositionTimingInfo` cadence lock (`ticks >= 2`, 4-frame warmup), `slipstream::PowerGate` (`45 W` ceiling / `40 W` rearm / `Hot` thermal hold / AC-only), `drawFence` retirement check, live Node-0 queue-residence EWMA budget, WGC-preempted `WaitForMultipleObjects` high-res midpoint timer, and exponential cooldown (`2/4/8/16` frames) on any fill overrun or overlap.
- **Zero-history single-draw shader (`native/vk_apex_reconstruct.frag` `-DAPEX_SLIP_WARP` -> `vkApexWarp.hpp`):**
  - Ports DX12 Slipstream's `projectCameraRaw`, explicit 4-tap linear HDR/SDR sampling, shifted lighting coordinates, and stationary-tile `tileHeld` directly into Vulkan dynamic rendering (leaving non-warp `vkApexReconstruct.hpp` byte-for-byte identical).
  - Reuses the real frame's already-bound `sourceTex`, `tiledGuide`, `tiledEdit`, `compactImg`, and `flowImg` (`compactImg`/`flowImg` kept in persistent `DEVICE_LOCAL` when `--vk-framewarp` is on) with safe `fillFence` synchronization in `capture()`, `retireLeases()`, and `drain()`.
- **Offscreen Adreno X2-90 hardware parity & GPU timing (`tests/vk_framewarp_replay.cpp`, `unlocked, AC`):**
  - **Pixel-exact parity vs CPU reference:** `HDR_801x511` (`vk14` & `--vk-base-tier` Vulkan 1.3 identical): `uniform_pan` `maxErr = 0.001923`, `multilayer_strict` `0.001831`, `regional_gradient` `0.000976`, `hud_hold_mask` `0.000916`, `0` NaN; `SDR_960x540`: all 4 modes `maxErr = 0.001961` (`0.5/255`, exact 8-bit rounding).
  - **End-to-end hardware `vk_flow_steps` QCOM v1 -> `VkSlipField` -> `present_fill()`:** Predicted half-step shift `(8.03, -4.06)` HDR / `(8.02, -3.98)` SDR vs ground-truth `(8.00, -4.00)` — cutting midpoint MAE **`-99.0%`** (`0.09380 -> 0.00093` HDR; `0.05863 -> 0.00056` SDR).
  - **Full `2880×1800` shipping GPU time (`vkCmdWriteTimestamp2`, active relighting + Surface Lock + `thin8` HUD guard, `n = 23`):**
    - `HDR FP16`: `uniform_pan` **`1.687 ms` p50** (`2.917 ms` p95), `uniform_plus_hold` **`1.956 ms` p50** (`1.973 ms` p95), `regional_bilinear` **`2.610 ms` p50** (`2.880 ms` p95), `multilayer_strict` **`2.774 ms` p50** (`4.246 ms` p95).
    - `SDR BGRA8`: `uniform_pan` **`1.865 ms` p50** (`2.008 ms` p95), `uniform_plus_hold` **`2.256 ms` p50** (`2.676 ms` p95), `regional_bilinear` **`3.211 ms` p50** (`4.633 ms` p95), `multilayer_strict` **`2.884 ms` p50** (`2.956 ms` p95).
  - *Live unlocked real-game pacing validation remains the gate before promoting `--vk-framewarp` on by default.*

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

### D. Contended-Throughput Exploration (`--vk-high`, `--vk-adaptive-contention`, & TP L1 `SAMPLED_IMAGE`, `locked, AC`)

Offscreen mirrored-ABBA exploration (`tests/vk_apex_contention_bench.cpp` + `scripts/bench_vk_contention.py`, `2880×1800` HDR `1x_640` with 3-buffer direct WGC `SHARED_NTHANDLE` ring + real `14.06 MiB` `vk_apex_ion_lift.comp`, alongside `preempt_producer --mode dx12-gfx --chunks 4 --depth 2 --duty 100`, **labeled `locked, AC`**):

1. **Opt-in `VK_QUEUE_GLOBAL_PRIORITY_HIGH (512)` (`--vk-high`, NEVER `REALTIME`, clean `MEDIUM` fallback):**
   - **Uncapped depth-2 ABBA (2 mirrored rounds):** `split_ion_med` `88.0 FPS` (`Wall50 10.17 ms`, `Wall95 23.59 ms`, rival `95.0%`) -> `split_ion_high` **`106.0 FPS` (`+20.5%`)**, `Wall50 6.71 ms` (`-34.0%`), `Wall95 20.56 ms` (`-12.8%`), rival **`95.6%`** (zero producer starvation).
   - **Depth-1 saturated Node-0 service latency ABBA (2 mirrored rounds):**

| Arm (`locked, AC`, 100% rival `dx12-gfx`) | FPS | Wall p50 | Wall p95 | PrxSvc p50 | GPU p50 | Rival % |
|---|---:|---:|---:|---:|---:|---:|
| `split_ion_med` (shipping default) | `48.7` | `19.36 ms` | `35.98 ms` | `9.07 ms` | `1.559 ms` | `97.0%` |
| `split_ion_high` (`--vk-high`) | `50.8` | `19.25 ms` | `31.91 ms` | `9.08 ms` | `1.559 ms` | `96.8%` |
| `split_cpu_med` (`--no-vk-ion-lift`) | `51.6` | `18.94 ms` | `29.46 ms` | `8.82 ms` | `1.556 ms` | `97.6%` |
| `single_gmem_ion_med` (`--vk-piggyback-proxy`) | `67.2` | `14.89 ms` | `23.24 ms` | `10.79 ms` | `1.871 ms` | `97.0%` |
| `single_gmem_ion_high` (`--vk-piggyback-proxy --vk-high`) | `67.1` | `14.96 ms` | `19.36 ms` | `12.01 ms` | `1.873 ms` | `97.0%` |
| **`single_gmem_cpu_high`** (Full-GMEM + CPU Lift + HIGH) | **`72.2` (+48.3%)** | **`12.69 ms`** | **`19.02 ms` (-47.1%)** | `11.58 ms` | **`1.519 ms`** | **`97.6%`** |
| **`dyn_single_cpu_high`** (Zero-rebuild dynamic Single + CPU Lift + HIGH) | **`67.8` (+39.2%)** | **`14.53 ms`** | **`22.11 ms` (-38.5%)** | `11.59 ms` | `1.534 ms` | **`97.5%`** |

   - **60 Hz-paced ABBA (`16.667 ms` arrival, 2 mirrored rounds, `0` late frames across all arms):** Offloading the `14.06 MiB` GPU ION lift to Oryon NEON (`split_cpu_high` / `dyn_single_cpu_high`) reclaimed **`+2.5 pp` rival `dx12-gfx` game throughput** (`92.1% -> 94.6%`) while tightening `PrxSvc50` from `6.90 ms -> 5.11 ms` (`split_cpu_high`).
2. **Platform-Neutral Two-Tier Contention Policy (`native/vk_contention_policy.hpp`, opt-in `--vk-adaptive-contention`, OFF by default):**
   - Computes hardware-isolated `queue_wait_ms = max(0, proxy_service_ms - gpu_exec_ms)` using `obsThread` wake time minus `vkCmdWriteTimestamp2` GPU execution time — immune to Adreno unloaded 60 Hz DCVS downclocking (`6.29 - 5.52 = 0.77 ms` -> stays Tier 0).
   - **Tier 0 (`< 3.5 ms` wait):** Split Early-Proxy + GPU ION Lift (`0 B` CPU lift, lowest NPU latency).
   - **Tier 1 (`>= 3.5 ms` for 6 frames, exit `<= 1.8 ms` for 20 frames):** Offload `14.06 MiB` ION lift to Oryon NEON (zero rebuild, reclaims `+2.5 pp` game GPU throughput).
   - **Tier 2 (`>= 6.5 ms` for 6 frames, exit `<= 3.2 ms` for 20 frames):** Zero-rebuild Dynamic Single-Submit (`1` Node-0 submit/frame via `stepGfxCmd`) + Oryon NEON lift.
   - **Live Adreno X2-90 dynamic transition verify (`locked, AC`, with `flow_steps` + `flow_catchup` + `HIGH`):** Unloaded 60 Hz stayed `69/69` Tier 0 (`0` false triggers); a 2.0 s mid-run `100% dx12-gfx` burst cleanly ramped `Tier 0 -> Tier 1 -> Tier 2` (`proxy_early = 186`, `proxy_piggybacked = 84`, `transitions_up = 2`) and cleanly recovered back to `Tier 0` (`transitions_down = 2`, `tier_end = 0`, zero chatter).
3. **Reconstruct Shader Roofline & TP L1 `SAMPLED_IMAGE` Upgrade (`vk_apex_reconstruct.frag`):**
   - **Roofline decomposition (`2880×1800` HDR, `locked, AC`):** Raw passthrough (`41.5 MiB` read + `41.5 MiB` write) = **`0.243 ms`**; `thin8` HUD guard = only **`+0.026 ms`** on normal frames, **`+0.067–0.076 ms`** on 75%-bright sky and worst-case 12-tap bright scenes (ruling out a separate `compactImg.a` HUD pre-pass whose dispatch+barrier overhead would exceed its `<0.04 ms` ceiling); 8-tap disocclusion branch = `+0.443 ms` when fully mismatched.
   - **Zero-risk bit-exact TP L1 upgrade:** Switching `compactImg` and `flowImg` reads in `vk_apex_reconstruct.frag` from UAV `STORAGE_IMAGE` (`imageLoad`) to Adreno Texture Processor L1 `SAMPLED_IMAGE` (`texelFetch`) cut `RecGPU` across every preset with `0.00000` identity diff and `0 / 7,372,800` Hexagon V81 ION diff:
     - `HDR 1x_640` Split: `1.211 -> 1.164 ms` (`TotGPU95: 1.559 -> 1.506 ms`, `-4.9%` on normal ABBA)
     - `HDR 1x_640` Full-GMEM: **`1.657 -> 1.425 ms` (`-0.232 ms / -14.0%`!)**
     - `SDR 1x_640` Split: `1.321 -> 1.269 ms`; `HDR 2x_320_384` Split: `1.175 -> 1.122 ms`.

### E. Live Unlocked Mode-8 Validation: Optimized DX12 Overlap vs Vulkan 1.4 Apex (`unlocked, AC`)

Measured **unlocked, AC** on the real shipping `universal_hexagon_overlay.exe` (`2880×1800` 60 FPS HDR x64 DX11 borderless stand-in, real Hexagon V81 `1x_640` Preset B, real SoC/GPU/NPU power rails, mirrored ABBA ×2, `scripts/bench_live_vulkan_dx12.py`), comparing both our new **DX12 Overlap D3D12 best-practice optimizations** (native `ID3D12GraphicsCommandList4::BeginRenderPass(DISCARD)` on Adreno TBDR Tier 1, Direct-queue compute motion flow `csFlow` replacing the graphics RTV flow pass, persistent cached swapchain RTVs, batched `ResourceBarrier` arrays, `D3D12_ROOT_SIGNATURE_FLAG_DENY_*`, `CREATE_NOT_ZEROED`, and in-memory shader bytecode cache — verified bit-exact `0` diffs in `tests/dx12_replay.cpp`) and the **Vulkan 1.4 Apex contention flags** (`--vk-high`, `--vk-adaptive-contention`, `--vk-piggyback-proxy`):

1. **DX12 Overlap Offscreen Hardware-Timestamped ABBA (`tests/dx12_overlap_bench.cpp`, `unlocked, AC`, 100% rival `dx12-gfx`):**
   - Adreno X2-90 reports `RenderPassesTier = 1` (`list4_active = true`).
   - `csFlow` + `BeginRenderPass` + cached RTVs + batched barriers cuts `1x_640` DX12 GPU draw time (`Drw50`) from `1.837 / 1.905 ms` -> **`1.730 / 1.755 ms` (`-0.107 to -0.150 ms`/frame, nearly halving flow cost from `0.266–0.320 ms` to `0.159–0.170 ms`)** and cuts CPU record+submit time **`-26.8%`** (`322.0 -> 235.8 µs`).
   - Adding opt-in `--dx12-host-grid --dx12-defer-join` reaches `Drw50 = 1.702 / 1.723 ms` (`-7.3%` to `-9.6%`) and `SubUs = 209.1 µs` (`-35.1%`).

2. **Live Mode-8 Unloaded (`2880×1800` 60 FPS HDR `1x_640`, mirrored ×2, `unlocked, AC`):**

| Arm | DispFPS | Fresh/s | Gap p95 | Age p95 | ProdCPU | ION Lift | SoC W | GPU W | Policy Tiers / Piggy |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---|
| `dx12_legacy` (`--no-dx12-compute-flow --no-dx12-render-pass`) | `56.97` | `40.55` | `19.31 ms` | `53.69 ms` | `2.58 ms` | `0.0%` | `22.99 W` | `0.75 W` | — |
| `dx12_opt` (shipping default: `BeginRenderPass` + `csFlow`) | `56.75` | `40.34` | `19.41 ms` | `54.08 ms` | `2.65 ms` | `0.0%` | **`22.89 W`** | **`0.73 W`** | — |
| `vk_default` (shipping Vulkan + TP L1 reconstruct) | `56.20` | `41.87` | `18.84 ms` | `56.43 ms` | **`1.77 ms`** | **`99.7%`** | `25.42 W` | `0.95 W` | — |
| `vk_high_adapt` (`--vk-high --vk-adaptive-contention`) | `56.07` | `41.89` | **`18.81 ms`** | `56.54 ms` | `1.97 ms` | **`99.7%`** | `25.27 W` | `0.93 W` | **`T907/0/0` (`0` false triggers)** |
| `vk_gmem_high` (`--vk-piggyback-proxy --vk-high`) | `56.28` | **`41.97`** | `19.04 ms` | `71.81 ms` | `1.84 ms` | **`99.7%`** | `24.97 W` | `0.86 W` | `Piggy=912` |

3. **Live Mode-8 Heavy 100% 3D DX12 Contention — Warmed-Up Mirrored Duel (`2880×1800` 60 FPS HDR `1x_640`, 5 s warmup + mirrored ×2, `unlocked, AC`):**

| Arm | DispFPS (r0 / r1) | Fresh/s | Gap p95 | Age p95 | ProdCPU | ION % | Rival 3D b/s | SoC W | GPU W | Policy Tiers / Piggy |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| `dx12_legacy` (`--no-dx12-compute-flow --no-dx12-render-pass`) | `35.00` (`32.43 / 37.56`) | `24.65` | **`76.44 ms`** | `196.43 ms` | `2.24 ms` | `0.0%` | `56.82` | `52.81 W` | `32.20 W` | — |
| **`dx12_opt` (shipping default: `BeginRenderPass` + `csFlow`)** | **`36.83`** (`38.01 / 35.66`) | **`25.32`** | `84.94 ms` | `185.99 ms` | **`1.69 ms`** | `0.0%` | `56.74` | `53.11 W` | `32.26 W` | — |
| `dx12_opt_dj` (`+ --dx12-defer-join --dx12-host-grid`) | `35.29` (`35.52 / 35.06`) | `24.54` | `87.22 ms` | `188.12 ms` | `2.12 ms` | `0.0%` | `56.83` | **`52.76 W`** | `31.72 W` | — |
| **`vk_adapt` (`--vk-adaptive-contention`, MEDIUM prio)** | `35.38` (`34.69 / 36.07`) | `24.42` | `78.18 ms` | **`164.79 ms`** | `1.92 ms` | `2.0%` | `56.64` | `53.60 W` | `31.89 W` | **`T10/0/560 P560`** |
| `vk_high_adapt` (`--vk-high --vk-adaptive-contention`) | `32.86` (`33.65 / 32.07`) | `22.79` | `83.50 ms` | `192.55 ms` | `2.48 ms` | `3.5%` | `56.71` | `53.02 W` | **`31.61 W`** | `T17/0/513 P513` |

*(In the broader 7-arm un-warmed Mode-8 sweep, `vk_default` averaged `31.52 FPS / 22.53 fresh/s / 80.18 ms Gap95 / 185.26 ms Age95`, `vk_high` alone regressed to `29.88 FPS / 96.93 ms Gap95 / 199.56 ms Age95`, and `vk_gmem_high` averaged `31.95 FPS / 22.10 fresh/s / 212.90 ms Age95`.)*

**Key live Mode-8 findings:**
- **Shipping `dx12_opt` (`BeginRenderPass` + `csFlow` + cached RTVs + batched barriers)** delivered the highest contended Display FPS (**`36.83 FPS`, `+5.2%`**) and Fresh/s (**`25.32/s`, `+2.7%`**), cut producer CPU **`-24.6%`** (`2.24 -> 1.69 ms`), trimmed correction age **`-10.4 ms`**, and kept unloaded SoC power **`-2.5 W` lower than Vulkan** (`22.89 W` vs `25.42 W`).
- **`--vk-adaptive-contention` (WITHOUT `--vk-high`) is the standout Vulkan optimization:** zero false triggers unloaded (`T907/0/0`, `99.7%` Zero-Copy ION Lift, `56.5 ms` Age95), while under 100% 3D contention it engages Tier 2 in 5 frames to boost Vulkan from `31.52 -> 35.38 FPS (+12.2%)`, `22.53 -> 24.42 fresh/s (+8.4%)`, and achieve the **lowest correction age of any backend (`164.79 ms`, `-21.2 ms` fresher than `dx12_opt`)** with tighter display gaps (`78.18 ms` vs `84.94 ms`).
- **Live-DWM Discovery on `--vk-high`:** Although `VK_QUEUE_GLOBAL_PRIORITY_HIGH (512)` boosted offscreen Vulkan throughput `+13–20%`, in live Mode-8 it **regressed** both `vk_default` (`31.52 -> 29.88 FPS`, `Gap95 80.2 -> 96.9 ms`) and `vk_adapt` (`35.38 -> 32.86 FPS`, `Age95 164.8 -> 192.6 ms`) because a high-priority overlay queue contends with `dwm.exe`'s own Node-0 desktop composition queue. Keep `--vk-high` strictly opt-in diagnostic and **do not promote** it.

### F. Real-Game AC Validation: *Clair Obscur: Expedition 33* (`2880×1800` HDR, `unlocked, AC`, mirrored ×2)

Measured live on *Clair Obscur: Expedition 33* (`2880×1800` HDR, UE5 DX12, ~28 FPS, `unlocked, AC`, `scripts/bench_clair_obscur_ac.py`, 16 s/arm × 2 mirrored rounds; native no-overlay baseline = `46.27 W` SoC / `18.85 W` GPU / `81.38 W` System):

| Arm (*Clair Obscur*, `unlocked, AC`, mirrored ×2) | DispFPS (r0 / r1) | GameFPS | Fresh/s (r0 / r1) | Gap p95 | Age p95 | Pickup p50 / p95 | ION % | SoC W | GPU W | NPU W |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| **`dx12_opt_320_384` (`2x_320_384`, R30 Test 1)** | **`29.01`** (`29.24 / 28.78`) | **`29.32`** | **`26.86`** (`26.87 / 26.85`) | **`47.4 ms`** | **`65.1 ms`** | — | `0%` | **`48.45 W`** | `19.57 W` | **`2.13 W`** |
| `dx12_legacy_640` (pre-opt DX12, `--no-framewarp`) | `27.42` (`25.72 / 29.11`) | `27.86` | `21.82` (`21.06 / 22.58`) | `51.1 ms` | `85.4 ms` | — | `0%` | `49.51 W` | `19.04 W` | `2.90 W` |
| **`dx12_opt_640` (NEW shipping DX12: `BeginRenderPass` + `csFlow`)** | `27.47` (`26.59 / 28.34`) | `27.72` | `22.00` (`21.75 / 22.25`) | `50.6 ms` | **`77.1 ms`** | **`5.7 / 21.4 ms`** | `0%` | `50.11 W` | `19.11 W` | `2.97 W` |
| `vk_default_640` (Vulkan 1.4 Apex default) | `26.16` (`24.69 / 27.62`) | `26.16` | `20.11` (`17.84 / 22.37`) | `63.3 ms` | `141.2 ms` | `23.7 / 66.5 ms` | **`99.0%`** | `49.58 W` | `19.13 W` | `2.66 W` |
| `vk_adapt_640` (`--vk-adaptive-contention`, Tier 2 `T13/0/841`) | `26.58` (`26.14 / 27.02`) | `26.58` | `20.58` (`19.95 / 21.20`) | `54.9 ms` | `172.2 ms` | `55.5 / 106.2 ms` | `1.4%` | `49.14 W` | **`18.90 W`** | `2.50 W` |

- **Opt-in single-round checks (14 s):** `dx12_opt_dj_640` (`--dx12-defer-join --dx12-host-grid`) hit `27.16 FPS / 22.91 fresh/s / 49.6 ms Gap95 / 100.0 ms Age95 / 51.07 W`; `vk_gmem_640` (`--vk-piggyback-proxy`) hit `26.42 FPS / 19.07 fresh/s / 64.3 ms Gap95 / 217.4 ms Age95 / 50.15 W`.
- **R31 Test 2 (`--flow-steps=record` & `--flow-steps=gpu --flow-catchup`, `gpu_qcom_v1`):**
  - `vk_flow_record`: **`98.94%`** step acceptance (`1,403,342 / 1,418,400` tiles) and **`99.04%`** chain color-check pass rate (`1,132,149 / 1,143,092` proposals) across `394` real-game frames (`vkGpu total = 1.675 ms`).
  - `vk_flow_gpu_catchup`: **`95.50%`** step acceptance, **`95.79%`** chain color-check pass rate (`203` multilayer triggers), `27.51 FPS / 21.25 fresh/s / 58.3 ms Gap95`, `flow = 0.164 ms` (vs `0.163 ms` without catchup).
- **Phase 4 Real-Game Framewarp PowerGate Check (16 s each, `unlocked, AC`):**
  - `dx12_framewarp` (`--framewarp-auto`): `27.19 DispFPS / 27.81 GameFPS / 22.52 fresh/s / 49.5 ms Gap95 / 50.26 W SoC` (`0` fills — correctly held by `45 W` PowerGate).
  - `vk_framewarp` (`--vk-adaptive-contention --vk-framewarp`): `26.89 DispFPS / 26.95 GameFPS / 20.53 fresh/s / 55.7 ms Gap95 / 49.31 W SoC` (`opportunities = 435`, `veto_power = 435`, `fills_failed = 0` — identical `45 W` PowerGate protection with zero crashes or overhead).
- **Phase 5 R30 Test 4 — Live Injected Vulkan Fault Recovery (`unlocked, AC`, 3/3 PASS):**
  - `timeout:1:35`: Rendered 35 Vulkan frames -> hid overlay (`overlay_hides = 1`) during short-step wait -> escalated at `2018 ms > 2000 ms` (`last_kind = timeout`, `total_faults = 1`, `vk_suspended = true`) -> fell back seamlessly to DX12 Overlap and rendered **`186` enhanced DX12 frames** (`20.01 FPS`, `0` crashes/freezes).
  - `device_lost:1:35`: Rendered 35 Vulkan frames -> `VK_ERROR_DEVICE_LOST` -> hid overlay (`overlay_hides = 1`) -> fell back to DX12 Overlap in **`797 ms`** and rendered **`253` enhanced DX12 frames** (`26.06 FPS`, `0` crashes/freezes).
  - `present_fail:1:35`: Rendered 35 Vulkan frames -> hid overlay (`overlay_hides = 1`) -> gracefully rebuilt Vulkan swapchain in **`681 ms`** (`present_rebuilds_total = 1`, `total_faults = 0`, `vk_suspended = false`) and continued on Vulkan for **`282` frames** (`25.03 FPS`, `0` crashes/freezes).
- **Definitive Real-Game Verdict:**
  1. **Keep `Auto` -> DX12 Overlap (`dx12_opt`):** On a real heavy UE5 DX12 game (~28 FPS / 35 ms frame), DX12 Overlap's **WDDM Node 4 Async Compute** proxy delivers `5.7 ms` median NPU pickup vs Vulkan's `23.7 ms` on shared Node 0 — yielding **`+1.31 FPS`, `+9.4% fresh/s`, `-20%` tighter Gap p95 (`50.6 vs 63.3 ms`), and nearly 2× fresher correction age (`77.1 vs 141.2 ms`)**. Meanwhile our new `BeginRenderPass` + `csFlow` cut DX12 Age p95 by `-8.3 ms` (`85.4 -> 77.1 ms`) in *Clair Obscur*.
  2. **`--vk-adaptive-contention` improves Vulkan's FPS (`+1.6%`), Fresh/s (`+2.3%`), Gap p95 (`-8.4 ms`, `63.3 -> 54.9 ms`), and power (`-0.44 W` SoC / `-0.23 W` GPU)**, but Tier 2 piggybacking costs `+31 ms` Age p95 at 28 FPS (`141.2 -> 172.2 ms`) because 1 frame = 36 ms. Keep opt-in (or investigate capping low-FPS games at Tier 1 NEON offload without Tier 2 piggyback!).
  3. **R30 Test 1 (`1x_640` vs `2x_320_384`):** `1x_640` achieved **`81.9%`** of `2x_320_384`'s corrections/s (`22.00` vs `26.86/s`; rule `>=85%`), **`+12.0 ms`** Age p95 (`77.1` vs `65.1 ms`; passes `<=20 ms`), and **`+1.66 W`** SoC (`50.11` vs `48.45 W`; rule `<=1.5 W`), trading `-1.60` game FPS for higher `640×360` spatial detail. Reported for user decision — default unchanged.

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

# Optional Contended-Throughput flags (opt-in, OFF by default):
#   --vk-adaptive-contention : Two-tier Oryon NEON ION-lift offload + zero-rebuild Dynamic Single-Submit (recommended for heavy 3D games)
#   --vk-high                : VK_QUEUE_GLOBAL_PRIORITY_HIGH (512, diagnostic only; hurts live DWM pacing on Node 0)
.\results\universal_hexagon_overlay\universal_hexagon_overlay.exe --presentation vulkan --vk-adaptive-contention --preset 1x_640
```
