# HexEn r43 Architecture Plan: Presenting Vulkan 1.4 Apex Without `VkSwapchainKHR` on Windows

**Status:** Design plan only (not built in r42, per r42 Step 1 scope).  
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

## 2. Prior Silicon Proof in This Repository (`docs/R13_DISPLAY_LAB.md`)

`docs/R13_DISPLAY_LAB.md` ("Windows 11 scanout" & "Opaque DXGI candidate") already proved on this exact Adreno X2-90 silicon that Windows native presenters reach hardware Independent Flip (PresentMon Mode 8) without `VkSwapchainKHR`:
- **Exact-size opaque DXGI `FLIP_DISCARD` (`IDXGISwapChain3`, FP16 linear scRGB, `DXGI_ALPHA_MODE_IGNORE`):** **`480 / 480`** light-load samples and **`483 / 483`** live *Clair Obscur* steady-window presents reached **PresentMon Mode 8 (Independent Flip)** with zero WSI blit tax (`gpu_end → PM GPU = 0.23–0.40 ms`, `0.0% > 10 ms`, confirmed in every r42 DX12 Overlap arm).
- **Windows 11 Composition Swapchain API (`IPresentationManager` + `IPresentationSurface` + `IPresentationBuffer`, opaque `D3D11_RESOURCE_MISC_SHARED_DISPLAYABLE` FP16):** **`956 / 956`** light-load IDs (`119.75–120.00 FPS`, `p99 = 8.42–8.45 ms`), **`149 / 149`** bandwidth IDs, and **`357 / 357`** BGRA8 IDs reached **Independent Flip** directly into DWM without a DXGI swapchain wrapper.

Furthermore, `native/vulkan_apex.cpp` **already uses `VK_KHR_external_memory_win32` + `VK_KHR_external_semaphore_win32`** on every frame for zero-copy WGC input import (`captureSem` / `tryBindWgc`). Presenting Vulkan without `VkSwapchainKHR` is simply the mirror image on the output side.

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
3. **Per-frame synchronization (strictly spec-compliant, zero CPU stalls):**
   - **Pre-capture admission / acquire:** Wait on buffer `i`'s `IPresentationBuffer::GetAvailableEvent()` (non-blocking poll or sliced wait before capture, replacing `vkWaitForPresent2KHR` and `vkAcquireNextImageKHR`!).
   - **Vulkan draw submit:** Record `vk_apex_reconstruct.frag` into `sharedImg[i]` (layout `VK_IMAGE_LAYOUT_GENERAL` on acquire/release with external queue-family ownership or `VK_QUEUE_FAMILY_EXTERNAL`), signal `presentFenceSem` to `++presentSeq` at `VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT` (or `ALL_COMMANDS_BIT`).
   - **Windows present handoff (ZERO extra GPU draw/copy packet!):** Pass `(IPresentationBuffer[i], presentFence, presentSeq)` directly to `IPresentationSurface::SetBuffer` + `IPresentationManager::Present()` (which takes the GPU fence directly via `SetTargetFence` / `GetPresentRetiringFence` or lightweight `ID3D11DeviceContext4::Wait(presentFence, presentSeq)` on D3D11!).
   - **Result:** The Adreno graphics queue executes **ONLY** our `1.4 ms` reconstruct draw and retires immediately — **zero Qualcomm WSI present packet**, zero extra copy, direct DWM Independent Flip (PresentMon Mode 8)!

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

## 5. r43 Verification & Promotion Gate

1. **Gate 1 (Minimal Probe):** `vk_minimal_present_probe --comp-swapchain` vs `--dx12` vs `VkSwapchainKHR` under heavy 3D contention + live *KCD II*: must drop `host_complete → PM GPU` from `+3.3–5.1 ms` down to **`<= 0.5 ms`** (`0.0% > 10 ms`) while maintaining **100% PresentMon Mode 8 (Independent Flip)**.
2. **Gate 2 (Full Overlay Live Two-Game Paired Gate, `6×30 s` mirrored, AC):**
   - ***KCD II* (`1x_640` Uniform & `1x_512` Foveated):** Target eliminating **`>= 80%`** of the `+8.3–9.1 ms` `host_complete → PM GPU` gap, closing Vulkan's `+14–16 ms` `confirmed_age_p95` and `+13–15 ms` `gap_p99` deficit against DX12 Overlap, with **`PRIMARY GATE: PASS (7/7)`** vs both `VkSwapchainKHR` and DX12 Overlap.
   - ***Clair Obscur* (`1x_640` Uniform & `1x_512` Foveated):** Preserve r41's **7/7 IMPROVED** sweep over DX12 Overlap while eliminating the remaining `+3.4–3.9 ms` (`5.5–7.5% > 10 ms`) WSI post-draw tail.
   - **Auto-backend reassessment:** Only if Vulkan beats or ties DX12 Overlap on **every** primary metric in **both** *Clair Obscur* and *KCD II* (including `confirmed_age_p95` and `gap_p99`) should r43 consider promoting `Auto → Vulkan 1.4 Apex` on Snapdragon X2.
