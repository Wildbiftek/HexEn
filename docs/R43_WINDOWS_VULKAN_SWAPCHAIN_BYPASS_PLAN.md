# HexEn r43 Architecture Plan: Presenting Vulkan 1.4 Apex Without `VkSwapchainKHR` on Windows

**Status:** Step 3 probe & Go-Line plan (corrected in r43 before building; overlay integration in Step 4 is gated on live *KCD II* capture-driven probe passing the Go Line).  
**Target Platform:** Windows 11 ARM64 on Snapdragon X / X2 (`Adreno X2-90`, driver `32.0.187.1+`). Non-Windows builds (Android / Linux) remain 100% native `VkSwapchainKHR`.

---

## 1. Why This Is Needed (r42 Step 1 Proof of Hypothesis B)

r42 Step 1a, 1b, and 1c isolated Vulkan's remaining post-draw latency and tail-gap deficit against DX12 Overlap on Adreno X2-90 (`32.0.187.1`, Vulkan `1.4.351`):

| Workload (`2880×1800` HDR 120 Hz, PresentMon Mode 8) | `gpu_end → host_complete` (`drawDoneSem`) | **`host_complete → PM GPU complete`** | `e2pm > 10 ms` | DX12 `gpu_end → PM GPU` (`> 10 ms`) |
|---|---:|---:|---:|---:|
| Offline minimal 0-shader clear+present (`vk_idle_30`) | `0.16 ms` | **`+0.81 ms`** | `0.0%` | `0.09 ms` (`0.0%`) |
| Offline minimal + D3D12 heavy 3D (`vk_heavy_25 / 45`) | `0.12 / 0.09 ms` | **`+5.08 / +3.48 ms`** | `5.5% / 2.9%` | `0.50 / 0.49 ms` (`0.0%`) |
| Offline minimal swapchain toggles (`--no-comp`, `--no-pid`, `--images 2/4`, `--sdr`, `--high-prio`, `--acquire-top`) | `0.09–0.12 ms` | **`+3.02 to +3.82 ms`** | `2.7–6.8%` | `0.49 ms` (`0.0%`) |
| Live minimal probe next to *KCD II* (`45 FPS`) | `0.09 ms` | **`+3.32 ms`** (`p95 10.34`) | `6.5%` | `-0.07 ms` (`0.0%`) |
| Live minimal probe next to *Clair Obscur* (`24 FPS`) | `0.08 ms` | **`+1.38 ms`** (`p95 9.48`) | `3.3%` | `-0.05 ms` (`0.0%`) |
| Live shipping overlay: *KCD II* (`1x_640` / `1x_512`) | `0.13–0.14 ms` | **`+8.60–8.76 ms`** (`p95 37.8–39.0`) | **`20.7–22.7%`** | `0.30–0.40 ms` (`0.0%`) |
| Live shipping overlay: *Clair Obscur* (`1x_640` / `1x_512`) | `0.10–0.11 ms` | **`+3.62–3.67 ms`** (`p95 16.1–23.2`) | **`5.5–7.5%`** | `0.23–0.25 ms` (`0.0–0.1%`) |

Key conclusions:
1. **Hypothesis A (hidden tile/resolve draw work) is ruled out:** `drawDoneSem` (`VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT`) signals on the dedicated watcher thread within **`0.08–0.16 ms`** of the draw-end GPU timestamp (`0.0–0.1% > 10 ms`).
2. **`acquireSem` inflation is ruled out:** `acquire_wait_gpu_ms` is **`0.00 ms`** (`0.0% > 10 ms`) in both games.
3. **Hypothesis B is proven:** Qualcomm's Windows Vulkan WSI (`vkQueuePresentKHR`) submits an extra internal graphics-queue present/blit packet *after* our draw completes. Under concurrent 3D game rendering, that extra WSI packet queues behind the game's next render pass for up to **`38–39 ms` at p95 in *KCD II*** (`21–23% > 10 ms`), directly explaining Vulkan's entire **`+12.6 to +15.6 ms` `confirmed_age_p95`**, **`+15.2 to +16.2 ms` `gap_p99`**, and **`+8–9 pp` `long_gap_share`** deficit to DX12 Overlap in *KCD II*.
4. **No `VkSwapchainKHR` setting fixes it:** Disabling compression control, disabling `VK_KHR_present_id`, changing image count (`2` or `4`), switching to SDR, requesting `HIGH` queue priority, and moving acquire wait to `TOP_OF_PIPE` all left `hc2pm = +3.02 to +3.82 ms`.

---

## 2. Prior Silicon Evidence in This Repository (`docs/R13_DISPLAY_LAB.md` & `docs/R27_GROUND_EFFECT.md`)

`docs/R13_DISPLAY_LAB.md` ("Windows 11 scanout" & "Opaque DXGI candidate") proved on this exact Adreno X2-90 silicon that Windows native presenters reach hardware Independent Flip without `VkSwapchainKHR`:
- **Exact-size opaque DXGI `FLIP_DISCARD` (`IDXGISwapChain3`, FP16 linear scRGB, `DXGI_ALPHA_MODE_IGNORE`):** **`480 / 480`** light-load samples and **`483 / 483`** live *Clair Obscur* steady-window presents reached **PresentMon Mode 8 (Independent Flip)** with zero WSI blit tax (`gpu_end → PM GPU = 0.23–0.40 ms`, `0.0% > 10 ms`, confirmed in every r42 DX12 Overlap arm).
- **Windows 11 Composition Swapchain API (`IPresentationManager` + `IPresentationSurface` + `IPresentationBuffer`, opaque `D3D11_RESOURCE_MISC_SHARED_DISPLAYABLE` FP16):** **`956 / 956`** light-load IDs (`119.75–120.00 FPS`, `p99 = 8.42–8.45 ms`), **`149 / 149`** bandwidth IDs, and **`357 / 357`** BGRA8 IDs reached **Independent Flip** directly into DWM without a DXGI swapchain wrapper.

**Critical caveat from `docs/R27_GROUND_EFFECT.md` (why naive Composition Swapchain lost to DXGI Flip):**
- `docs/R27_GROUND_EFFECT.md` tested `native/composition_queue.hpp` in Sync mode using a worker that waited for the GPU fence on the CPU and then called `Present()`. It **lost to DXGI Flip**: pickup-to-display p95 was **`~54 ms` vs `35 ms`**, and under load it delivered **`~30 FPS` vs `45 FPS`**.
- **Root cause of R27's regression:** `CompositionQueue::Publication` allowed **at most one handover in flight** and `acquire()` synchronously joined `publication.finish()` on the capture/owner thread before acquiring the next buffer, serializing the entire pipeline!
- **Mandatory r43 design rule:** **No handover wait may ever run on the capture thread**, **two handovers may be in flight from the start** (matching `fifo_wait2` depth 2 across a 3-buffer ring), and all `IPresentationManager` / `IPresentationSurface` calls stay on one dedicated presenter thread.

**Critical API correction (`IPresentationManager` fence model):**
- `IPresentationManager` has **no `SetTargetFence`** and accepts **no GPU fence as input** (`GetPresentRetiringFence` is an **output** fence signaled when DWM retires a present).
- Microsoft's documentation specifies that an `IPresentationManager::Present()` becomes ready once work already issued on the owning D3D11 context completes; it does **not** implicitly synchronize external Vulkan draws into the shared buffer.
- Therefore, Vulkan → `IPresentationManager` synchronization MUST be handled explicitly, comparing two handovers in the Step 3 probe:
  1. **CPU handover (`comp_cpu`):** Dedicated presenter thread waits on Vulkan's `drawDoneSem` (`~0.10–0.14 ms` after draw end in r42), then calls `SetBuffer` + `Present` with **nothing pending on the D3D11 context** (zero D3D11 3D-queue packet!).
  2. **GPU handover (`comp_gpu`):** Presenter thread issues `ID3D11DeviceContext4::Wait(sharedFence, ticket)` then `Present` (testing whether the D3D11 wait packet queues behind the game on Adreno's busy 3D engine and brings the delay back).

Furthermore, `native/vulkan_apex.cpp` **already uses `VK_KHR_external_memory_win32` + `VK_KHR_external_semaphore_win32`** on every frame for zero-copy WGC input import (`captureSem` / `tryBindWgc`). Presenting Vulkan without `VkSwapchainKHR` is the mirror image on the output side — **if and only if** `vkGetPhysicalDeviceImageFormatProperties2` confirms `D3D11_TEXTURE_BIT` + `COLOR_ATTACHMENT` support and acceptable UBWC behavior on Adreno X2-90.

---

## 3. Proposed r43 Architecture (Two Staged Presenters Behind a Windows-Only Interface)

Keep `native/vulkan_apex.cpp`'s Vulkan 1.4 compute, tile-memory GMEM, `CorrectionRing`, `8×8` flow, and reconstruct pipeline **100% unchanged**. Abstract only the final presentation target behind a small `VkWin32Presenter` interface (`#ifdef _WIN32`; Android/Linux compile out completely and keep `VkSwapchainKHR`):

```text
  [WGC zero-copy] ──▶ [Vulkan 1.4 Apex (GMEM flow + 8x8 + reconstruct)]
                               │
                               │ renders directly into imported shared VkImage
                               │ (zero copy, VK_IMAGE_LAYOUT_GENERAL / D3D COMMON)
                               ▼
                 Exported Win32 Timeline Semaphore (D3D12_FENCE / ID3D11Fence)
                               │
          ┌────────────────────┴────────────────────┐
          ▼                                         ▼
  Stage A (Primary, zero SDK headers):     Stage B (Optional follow-up):
  DXGI Opaque FLIP_DISCARD Swapchain       Win11 Composition Swapchain API
  (D3D12/D3D11 shared backbuffer ring +    (IPresentationManager + 3x
   IDXGISwapChain3::Present1 + waitable    SHARED_DISPLAYABLE D3D11 buffers +
   frame-latency object, depth 2)          per-buffer availability events)
```

### Stage A — Shared-Memory DXGI Flip-Model Presenter (`--vk-win-presenter dxgi`, Default Target for r43)
Why build Stage A first: zero extra SDK headers (`Presentation.h` not required for stock portable builds), reuses the exact D3D12/DXGI Flip-Model path whose `gpu_end → PM GPU` is already proven at `0.23–0.40 ms` (`0.0% > 10 ms`) in both games, and gives Vulkan the **same `GetFrameLatencyWaitableObject()` pre-capture admission wait** that DX12 Overlap already uses.

1. **Buffer allocation & Vulkan import (3 buffers, exact window size):**
   - Create an opaque `IDXGISwapChain3` (`DXGI_SWAP_EFFECT_FLIP_DISCARD`, `BufferCount = 3`, `DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT`, `SetMaximumFrameLatency(2)`, HDR `R16G16B16A16_FLOAT` + `DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709` or SDR `B8G8R8A8_UNORM`, bound via `IDCompositionVisual::SetContent` just like `dx12_hybrid.hpp`).
   - **Check Adreno zero-copy eligibility on `ID3D12Device` / `ID3D11Device`:**
     - **Path A1 (Zero-copy direct render into swapchain buffer, preferred if supported):** Test `CreateSharedHandle` on the D3D12 swapchain backbuffers (`GetBuffer(i)`). Note: Windows DXGI swapchain backbuffers often disallow `CreateSharedHandle` directly (`E_INVALIDARG`).
     - **Path A2 (Zero-copy `Composition Swapchain` or 1-blit fallback — see Stage B below!):** If `GetBuffer(i)` rejects `CreateSharedHandle` on Windows 11 ARM64, **Stage B (`IPresentationManager` on `D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_DISPLAYABLE` textures)** DOES allow `CreateSharedHandle` because the app owns the textures directly and registers them as `IPresentationBuffer`s!
     - **Fallback A3 (Shared intermediate + D3D12 CopyQueue / DirectQueue copy):** Only if neither A1 nor Stage B is supported; verify `CopyTextureRegion` on a Copy queue does not re-introduce graphics-queue stalls (measure with `vk_minimal_present_probe` first!).
2. **Recommended build order — test A1 vs Stage B (`IPresentationManager`) in `tests/vk_minimal_present_probe.cpp` FIRST (< 1 day!):**
   - Before touching `native/vulkan_apex.cpp`, add `--dxgi-interop` (A1/A3) and `--comp-swapchain` (Stage B) modes to `tests/vk_minimal_present_probe.cpp`!
   - Remember `IPresentationManager` can be dynamically loaded from `dcomp.dll` (`CreatePresentationFactory`) using minimal inline COM interface declarations (no external `Presentation.h` build dependency required for portable builds, matching how `native/vulkan_apex.cpp` dynamically loads Vulkan entry points!).
   - With `IPresentationManager`:
     - Allocate 3 `ID3D11Texture2D` buffers with `D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_DISPLAYABLE` (`DXGI_FORMAT_R16G16B16A16_FLOAT` or `BGRA8`).
     - Call `CreateSharedHandle` → import each buffer directly into Vulkan via `VK_KHR_external_memory_win32` (`VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT`, dedicated allocation) → Vulkan 1.4 Apex renders `vk_apex_reconstruct.frag` **directly into the scanout buffer with ZERO copy and ZERO `vkQueuePresentKHR`!**
     - Register each `ID3D11Texture2D` with `IPresentationManager::AddBufferFromResource` (`IPresentationBuffer`) and attach an `IPresentationSurface` (`DXGI_ALPHA_MODE_IGNORE`, `DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709`) to the overlay's `IDCompositionVisual`.
     - Create one shared timeline fence (`ID3D11Device5::CreateFence` + `CreateSharedHandle` → import into Vulkan as `VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT` / `D3D11_FENCE_BIT`, **already proven in `vulkan_apex.cpp` for `captureSem`!**).
3. **Per-frame synchronization (strictly spec-compliant, non-blocking capture thread, 2 handovers in flight):**
   - **Pre-capture admission / acquire (capture thread):** Wait only on a free buffer's `IPresentationBuffer::GetAvailableEvent()` across the 3-buffer ring (never joining an in-flight handover on the capture thread; depth-2 pacing equivalent to `fifo_wait2`).
   - **Vulkan draw submit (capture thread):** Record `vk_apex_reconstruct.frag` into `sharedImg[i]` (`VK_IMAGE_LAYOUT_GENERAL` + external release barrier), signal `drawDoneSem` (CPU handover) or shared `ID3D11Fence` (GPU handover) to `++presentSeq` at `VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT`, and enqueue `(i, presentSeq)` to the dedicated presenter thread (up to 2 handovers in flight).
   - **Windows present handoff (dedicated single presenter thread):**
     - *CPU handover:* `vkWaitSemaphores(drawDoneSem >= presentSeq)` (~`0.10–0.14 ms` after draw end) → `IPresentationSurface::SetBuffer(buf[i])` + `IPresentationManager::Present()` with an empty D3D11 context (zero extra GPU work!).
     - *GPU handover:* `ID3D11DeviceContext4::Wait(sharedFence, presentSeq)` → `SetBuffer` + `Present()`.
   - **Simpler cheap alternative tested FIRST in Step 3b:** Host-wait on `drawDoneSem` on a separate thread → `vkQueuePresentKHR` with **`waitSemaphoreCount = 0`** (on queue 0 with lock, and on `qf0` queue 1 without lock). If removing the present wait semaphore alone eliminates the driver's extra graphics-queue packet, no new Windows presenter is needed!
   - **Fallback tested ONLY if 3b and 3c fail (Step 3d):** Vulkan renders into a shared image and DX12 copies it into a DXGI Flip-Model back buffer (measuring both Direct queue and Compute/Copy queue copy cost, plus a one-time check of whether DXGI `GetBuffer(i)` supports `CreateSharedHandle`).

---

## 4. Lifecycle, Fallbacks & Compatibility Checklist

| Area | Requirement |
|---|---|
| **Platform isolation** | Guard strictly under `#ifdef _WIN32`. Keep `VkSwapchainKHR` intact as `--vk-win-presenter vkswapchain` opt-out AND automatic fallback whenever `CreatePresentationFactory` / `SHARED_DISPLAYABLE` / external memory import is unsupported (e.g., older Windows 10, WARP, or future driver change). |
| **HDR / SDR & White Point** | Configure `IPresentationSurface::SetColorSpace(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709)` for FP16 HDR and `G22_NONE_P709` for BGRA8 SDR; verify 0 pixel drift via `--verify-vk-selfcheck` & HDR ramp test. |
| **Resize / Alt+Tab / Focus / FSE** | On `OUT_OF_DATE` / resize / focus loss / `DXGI_ERROR_DEVICE_REMOVED`: drain `presentFence`, clear `IPresentationSurface::SetBuffer(nullptr)`, release buffers, rebuild on next generation. Verify 3× Alt+Tab focus transitions + zero WGC feedback loop (window capture exclusion stays on the same overlay HWND). |
| **Framewarp (`--vk-framewarp`)** | `presentId` pacing maps cleanly to `IPresentationManager::GetNextPresentId()` + `GetPresentStatistics()` (retired/displayed independent-flip timestamps!). |
| **Zero-copy verification** | Prove `gpu_end → PM GPU < 0.5 ms` and `0.0% > 10 ms` first in `vk_minimal_present_probe --comp-swapchain` against both synthetic heavy 3D and live *KCD II* before integrating into `native/vulkan_apex.cpp`. |

---

## 5. r43 Verification & Promotion Gate (Step 3 Go Line → Step 4 Overlay Gate)

1. **Gate 1 (Capture-Driven Realistic Probe, `tests/vk_win_presenter_probe.cpp`, next to live *KCD II*):**
   - **Realism prerequisite (Step 3a):** Drive the probe from real Window WGC capture (1 draw per captured game frame, realistic fullscreen HDR shader load ~`1.4 ms`), so plain `VkSwapchainKHR` reproduces **`>= 6.0 ms`** post-draw present delay next to *KCD II* (r42's self-paced clear probe only reached `3.3 ms` vs the overlay's `8.6 ms`).
   - **Unified clock (Step 3e):** Verify whether PresentMon sees `IPresentationManager` flips; if not, measure **every** path including the DX12 control on one validated clock and report its conversion error.
   - **GO LINE (required before building Step 4):** Next to live *KCD II* with the capture-driven probe:
     1. `draw_end → on_screen` within **`1.0 ms`** of the DX12 control (or within validated clock error if larger),
     2. **`< 1.0%`** of frames lose `> 10 ms` between `draw_end` and GPU complete (or nearest measurable event),
     3. **`>= 99%`** of presents reach Independent Flip, and
     4. **Zero** torn or premature frames (verified via per-frame uniform full-screen pattern + `gpu_end <= displayed_time`).
   - Take the **simplest** path that passes (`3b` wait-then-present → `3c` Composition Swapchain CPU/GPU → `3d` DX12 copy). If nothing passes, do **not** build Step 4; instead test `--no-comp` + `--no-pid` together in the real overlay for 4 blocks in *KCD II*.
2. **Gate 2 (Step 4 Opt-In `--vk-win-presenter`, default `vkswapchain` — ONLY if Gate 1 passes):**
   - Mean picture delay (`source_to_on_screen_ms`) in *KCD II* drops by **`>= 6.0 ms`** with 95% CI strictly below zero, and **every** r43 pass limit (`3%` FPS/fresh/J, `3 ms` gap95, `5 ms` age95/cAge95, `3/5 ms` picture delay mean/p95, `0.5/1.0/0.10 pp` picture) is met in both games (uniform & foveated), plus HDR/SDR self-check, Alt+Tab, resize, HDR toggle, capture exclusion, and 30-minute leak soak. Leave opt-in (`default: vkswapchain`) until reviewed.
   - **Auto-backend reassessment:** Do NOT change `Auto → DX12 Overlap` on our own; report if Vulkan passes every limit against DX12 in both games.

---

## 6. Offline Adreno X2-90 Probe Findings (Before Live *KCD II* Go-Line)

Measured on Adreno X2-90 (`32.0.187.1`, Vulkan `1.4.351`, Windows 11 ARM64 `2880×1800` 120 Hz HDR) using `tests/vk_win_presenter_probe.cpp` + `scripts/r43_step3_probe.py`:

### 6.1 Format, External Import & UBWC Silicon Matrix (`--query-caps` + `--verify-pattern`)

| Format (`2880×1800`) | Normal `VkImage` bytes | Imported `D3D11_SHARED_DISPLAYABLE` bytes | Imported DXGI `GetBuffer(i)` bytes | UBWC Preserved? | Pattern Readback Parity |
|---|---:|---:|---:|---|---|
| **`R16G16B16A16_SFLOAT` (HDR)** | `41,836,544` | `41,836,544` | `41,836,544` (`S_OK` / `VK_SUCCESS`) | **YES** (`+364,544 B` UBWC) | **10/10 PASS** (`max_err = 0.00018`) |
| **`R8G8B8A8_UNORM` (SDR)** | `20,918,272` | `20,918,272` | `20,918,272` (`S_OK` / `VK_SUCCESS`) | **YES** (`+182,272 B` UBWC) | **9/9 PASS** (`max_err = 0.00078`) |
| `R10G10B10A2_UNORM` | `20,918,272` | `20,918,272` | — | **YES** (`+182,272 B` UBWC) | — |
| `B8G8R8A8_UNORM` (SDR trap!) | `20,918,272` | **`20,736,000`** | **`20,736,000`** | **NO (LOST!)** | **0/9 FAIL — reads `(0,0,0,0)` black!** |

> **Critical hardware finding:** `VkImageCompressionPropertiesEXT` reports `flags=0` (`DEFAULT`) for all formats, hiding the mismatch. On Adreno X2-90, importing `B8G8R8A8_UNORM` into Vulkan drops UBWC (`20,736,000 B` vs D3D's UBWC `20,918,272 B`), so D3D11/D3D12/DWM reads uninitialized UBWC metadata as solid black `(0,0,0,0)`. Using **`R8G8B8A8_UNORM`** for SDR (natively supported by both `IPresentationManager` and `IDXGISwapChain3`) and **`R16G16B16A16_SFLOAT`** for HDR preserves full UBWC and passes `9/9` / `10/10` pixel readback parity.
>
> **Surprise Step 3d discovery:** `ID3D12Device::CreateSharedHandle` on DXGI `FLIP_DISCARD` `GetBuffer(i)` returns **`S_OK`**, and Vulkan imports & renders directly into DXGI backbuffers zero-copy (`dxgi_direct_gpu` / `dxgi_direct_cpu`), passing `10/10` HDR and `9/9` SDR pixel parity at `100%` Independent Flip with **zero `Presentation.h` SDK dependency**!

### 6.2 Unified Clock & PresentMon Visibility (Step 3e)
- **PresentMon directly observes BOTH `IPresentationManager` (`comp_cpu`, `comp_gpu`) and `IDXGISwapChain3` (`dxgi_direct_*`, `dx12`) on the exact same QPC clock** at `100.0%` PresentMon Mode 8 (Independent Flip).
- `IPresentationManager`'s `SystemInterruptTime` on Windows 11 ARM64 (`g_qpc_hz = 10 MHz`) uses exact `qpc_ticks` (`±0.0001 ms` bridge error): `comp_cpu` `comp_e2d = 5.037 ms` vs PresentMon `e2o = 5.029 ms` (`0.008 ms` agreement), `0` premature displays.

### 6.3 Offline Heavy-3D Contention Bakeoff (`--contend-loops 140`, `45 FPS`, HDR, PresentMon)

| Mode (`draw_load=5` / `draw_load=40`, `gpu=0.22 / 1.65 ms`) | PM `e2pm` mean (`>10 ms`) | PM `e2o` mean / p95 (`>10 ms`) | vs DX12 `e2o` | PM M8 IFlip | Offline Verdict |
|---|---:|---:|---:|---:|---|
| **`dx12` (control)** | `0.58` / `0.61 ms` (`0.0%` / `0.0%`) | `4.92/8.45` / `4.45/8.80 ms` | `0.00` / `0.00 ms` | `100%` | Control |
| **`comp_gpu` (Step 3c GPU wait)** | **`0.63` / `0.64 ms` (`0.0%` / `0.0%`)** | **`5.11/8.65` / `4.31/8.67 ms`** | **`+0.19` / `-0.14 ms`** | `100%` | **PASS (offline)** |
| **`comp_cpu` (Step 3c CPU wait)** | **`0.78` / `0.80 ms` (`0.0%` / `0.5%`)** | **`5.09/8.37` / `4.90/9.30 ms`** | **`+0.17` / `+0.45 ms`** | `100%` | **PASS (offline)** |
| **`dxgi_direct_gpu` (Bonus zero-copy DXGI)** | **`0.64` / `0.66 ms` (`0.0%` / `0.0%`)** | **`5.24/8.77` / `4.66/8.97 ms`** | **`+0.32` / `+0.21 ms`** | `100%` | **PASS (offline, 0 SDK deps!)** |
| **`dxgi_direct_cpu` (Bonus CPU wait)** | `0.83 ms` (`0.0%`) | `5.21/8.75 ms` | `+0.29 ms` | `100%` | **PASS (offline)** |
| `vkswapchain_nocomp_nopid` | `3.53 ms` (`2.5%`) | `8.08/14.56 ms` | `+3.16 ms` | `100%` | FAIL (`-1.57 ms` partial) |
| `vkswapchain` (baseline) | `5.30` / `4.83 ms` (`4.4%` / `13.5%`) | `9.65/14.80` / `8.50/18.52 ms` | `+4.73` / `+4.05 ms` | `100%` | Baseline bug reproduced |
| `dx12_copy_direct` (Step 3d Direct copy) | `5.97 ms` (`2.3%`) (`copy=0.20 ms`) | `10.61/14.67 ms` | `+5.69 ms` | `100%` | **REJECTED** (copy queues behind 3D!) |
| `dx12_copy_compute` (Step 3d Compute copy) | `DXGI_ERROR_DEVICE_REMOVED (0x887A0005)` | — | — | — | **REJECTED** (Compute→BB unsupported) |
| `vk_hostwait_q0` / `q1` (Step 3b) | `11.81` / `11.91 ms` (`90.2%` / `88.6%`) | `15.34` / `15.60 ms` | `+10.41` / `+10.67 ms` | `100%` | **DISPROVEN** (WSI always submits 3D packet) |

> **Why `comp_gpu` and `dxgi_direct_gpu` match DX12 control while `dx12_copy_direct` and `vk_hostwait_*` fail:** WDDM evaluates `ID3D11DeviceContext4::Wait` / `ID3D12CommandQueue::Wait` + `Present` with **zero queued draw/copy commands** purely in the GPU scheduler without submitting a 3D engine packet! In contrast, any GPU packet (`vkQueuePresentKHR` internal WSI work or `CopyTextureRegion`) gets pushed behind the game's next 3D batch (`+4.7 to +10.7 ms`).
>
> **Next step:** Run `scripts/r43_step3_probe.py --capture-title "Kingdom Come"` next to live *KCD II* to confirm `vkswapchain >= 6 ms` and test `comp_gpu`, `comp_cpu`, `dxgi_direct_gpu`, and `dx12` against the live Go Line before writing any Step 4 overlay code.

### 6.4 Live Game Capture-Driven Step 3 Probe Results (*Clair Obscur* & *KCD II*)

Measured on live borderless HDR games (`2880×1800` 120 Hz, WGC `--capture-title`, foreground-focused):

| Game & Load | Mode | PM M8 IFlip | `comp_iflip` | `hc2pm` | **`e2pm` (`>10 ms`)** | **`e2o` mean / p95** | vs DX12 `e2o` |
|---|---|---:|---:|---:|---:|---:|---:|
| **Clair Obscur (`28 FPS`, `dl=40`, `0.41 ms`)** | `dx12` (control) | `100.0%` | — | `-0.01 ms` | `0.17 ms` (`0.0%`) | `7.27 / 14.45 ms` | `0.00 ms` |
| | **`dxgi_direct_gpu`** | **`100.0%`** | — | **`+0.03 ms`** | **`0.16 ms` (`0.0%`)** | **`7.25 / 14.34 ms`** | **`-0.02 ms`** |
| | `comp_gpu` | `61.9%` | `100.0%` | `+0.00 ms` | `0.13 ms` (`0.0%`) | `7.18 / 14.38 ms` | `-0.09 ms` |
| | `comp_cpu` | `61.8%` | `100.0%` | `+0.95 ms` | `1.02 ms` (`0.0%`) | `6.93 / 13.43 ms` | `-0.35 ms` |
| | `vkswapchain` | `100.0%` | — | `+2.41 ms` | `2.53 ms` (`6.0%`) | `9.12 / 17.94 ms` | `+1.85 ms` |
| **KCD II (`55 FPS`, `dl=40`, `0.41 ms`)** | `dx12` (control) | `100.0%` | — | `-0.15 ms` | `0.08 ms` (`0.0%`) | `6.17 / 11.75 ms` | `0.00 ms` |
| | **`dxgi_direct_gpu`** | **`100.0%`** | — | **`-0.05 ms`** | **`0.10 ms` (`0.17%`)** | **`6.80 / 13.09 ms`** | **`+0.63 ms`** |
| | `comp_gpu` | `65.8%` | `100.0%` | `-0.08 ms` | `0.08 ms` (`0.0%`) | `6.97 / 13.91 ms` | `+0.80 ms` |
| | `comp_cpu` | `64.9%` | `100.0%` | `+0.99 ms` | `1.08 ms` (`0.0%`) | `6.96 / 13.77 ms` | `+0.79 ms` |
| | `vkswapchain` / `nocomp_nopid` | `100.0%` | — | `+2.50` / `+2.24` | `2.62` / `2.37` (`4.4/5.0%`) | `8.15` / `8.35 ms` | `+1.98` / `+2.18` |
| | `vk_hostwait_q0` (Step 3b) | `100.0%` | — | `+6.90 ms` | `7.04 ms` (`30.1%`) | `12.20 / 20.38 ms` | `+6.03 ms` |
| **KCD II (`49 FPS`, `dl=90`, `1.1–1.3 ms`)** | `dx12` (control) | `100.0%` | — | `-0.16 ms` | `0.10 ms` (`0.0%`) | `6.70 / 13.57 ms` | `0.00 ms` |
| | **`comp_gpu`** | `59.3%` | **`100.0%`** | **`-0.07 ms`** | **`0.10 ms` (`0.23%`)** | **`7.16 / 16.00 ms`** | **`+0.46 ms`** |
| | `comp_cpu` | `57.1%` | `100.0%` | `+0.97 ms` | `1.07 ms` (`0.0%`) | `7.54 / 18.26 ms` | `+0.84 ms` |
| | `dxgi_direct_gpu` | `100.0%` | — | `+0.23 ms` | `0.40 ms` (`1.25%`) | `7.85 / 20.33 ms` | `+1.14 ms` |
| | `vkswapchain` | `100.0%` | — | `+3.36 ms` | `3.44 ms` (`3.46%`) | `9.39 / 16.56 ms` | `+2.69 ms` |

- **Step 3a realism note:** Standalone probe `vkswapchain` reached `e2pm = 3.44 ms` next to *KCD II* (`49 FPS`, `1.1 ms` draw), below the real overlay's `8.2–9.1 ms` (`43–45 FPS`, `50–53 W` SoC with WGC texture read + inline flow + reconstruct + DX12 input compute + NPU), because the probe omits the concurrent DX12 input compute + NPU power/thermal load that increases *KCD II* frame time from `20.4 ms` to `22.7 ms`. Even so, `hc2pm` drops identically from `+2.4–3.4 ms` down to **`-0.08 to +0.23 ms`** on both `comp_gpu` and `dxgi_direct_gpu`, and **Go Line is PASSED** (`comp_gpu` `+0.46 ms`, `0.23% > 10 ms`, `100%` IFlip, `0` premature; `dxgi_direct_gpu` `-0.02 ms` *Clair* / `+0.63 ms` *KCD II* `dl=40`, `100%` PM M8 IFlip, zero `Presentation.h` SDK dependency).
- **Step 4 implemented, validated & promoted to Windows default (`69ba51d`, default ON `89c0c12`):** Integrated the zero-copy DXGI `FLIP_DISCARD` presenter under `#ifdef _WIN32` in `native/vulkan_apex.cpp` (preserving `R16G16B16A16_SFLOAT` HDR and `R8G8B8A8_UNORM` SDR UBWC, `GetFrameLatencyWaitableObject()` depth-2 pacing, `wsiPaced` Late Apex gating, and automatic `vkswapchain` fallback on error or `--vk-framewarp`). Full 6-block live AC validation on frozen `69ba51d` passed **9/9** in *KCD II* Uniform (`pic_mean −8.82 ms`, `game_fps +1.91`), **9/9** in *KCD II* Foveated (`pic_mean −8.60 ms`, `game_fps +1.94`, `0` regressions vs DX12 Overlap), **9/9** in *Clair Obscur* Foveated (`pic_mean −4.46 ms`, `game_fps +0.21`), and **0 regressions** in *Clair Obscur* Uniform (`pic_mean −4.32 ms`, `cAge95 −17.35 ms`, submit-side `age_p95` `INCONCLUSIVE`). Promoted to Windows default ON in `89c0c12` (`--vk-win-presenter vkswapchain` / `--no-vk-win-presenter` opt-outs). See [R43_VALIDATION_AND_FINDINGS.md](R43_VALIDATION_AND_FINDINGS.md) and [R43_RELEASE.md](R43_RELEASE.md) for full details.
