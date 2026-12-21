# HexEn frame pacing roadmap

**Combined release candidate.** [r17 Team Orders](R17_COOPERATIVE.md)
joins the [r16 latency experiments](R16_LATENCY.md) and motion replay with
opt-in producer helpers, Vulkan scheduling and SoC-specific tuning. [r15 Overlap](R15_PIPELINE.md#clair-obscur-admission-and-source-starvation)
remains the default on eligible sessions.

## r13 design and results

**Shipped in Pit Crew** · CPU composition remains the default. Hybrid GPU
and opaque DXGI are optional. See the [player controls](../QUICKSTART.md#hybrid-gpu)
and [Clair Obscur checks](R13_DISPLAY_LAB.md#opaque-dxgi-candidate).
The separate presentation-manager player and the Vulkan probe are lab tools.

**What the display lab established.** Windows promoted opaque full images
on the tested X2-90. Transparent lighting stayed composed. The simpler
DXGI route performed similarly to the presentation manager. Capturing a
covered source can leave large gaps in PresentMon's account of the game.
Use frame markers on generated content and report missing evidence.

**Open questions.** Long display intervals, camera motion in Preset A,
HDR transitions and repeatability across games remain open. The numbered
investigation and original design notes below are retained to explain
the measurements. They include alternatives that never shipped.

1. Measure the source and the overlay separately. Join actual display events
   on QPC and retain unknowns. Compare passive WGC, GPU copy and minimal
   shader passthrough before attributing a stall to GPU arithmetic.
2. Test a correction-only surface over the original source. Probe signed
   FP16 with zero and small alpha, conventional premultiplied color, compact
   scaling and full-size geometry. Verify pixels, capture exclusion and
   actual plane use independently, including a return to DWM composition.
3. Compare the Oryon reference, CPU-prepared grid plus Adreno reconstruction,
   and GPU reconstruction with the same frozen correction. Reuse the pixel
   kernel for full-image hybrid output. Preserve both 320 and 384 inputs.
4. Validate motion, scene cuts, HUD, white point, exposure and spatial
   fidelity on matched frames. Update protection against the current base
   even when reusing inference. Clear unsafe edits on loss of alignment.
5. Test source, reconstruction and inference rates independently at 120,
   60 and 30 Hz where supported. Confirm on live games, then repeat for
   15–20 minutes under steady power and thermal conditions. Record energy
   per displayed source image, per reconstruction and per new neural result.
6. Only consider a pipeline Auto profile after paired game trials, valid
   display coverage, screen-level color checks and safe recovery. Bind a
   decision to the machine, driver, output, HDR, refresh, model, motion and
   power mode. Prefer CPU on uncertainty. No automatic game changes,
   injection, elevated GPU priorities or global display changes.

The estimates below describe logical surface sizes. One native FP16 image
at 2880 × 1800 is 41.472 MB (39.55 MiB). A read and write total 82.944 MB.
Actual DRAM traffic, compression and plane promotion require measurement.

## Background and earlier Phase 1 study

This document synthesizes findings from HexEn's `r12` (*Flywheel*) and post-`r12` ETW/GPU-timestamp/WDDM-clock investigations alongside official documentation and production architectures across **Windows 11 / WDDM / DXGI / DirectComposition / D3D12**, **Qualcomm Adreno X2-90 (Snapdragon X2 Elite Extreme)**, and peer GPU+NPU / real-time overlay projects (**Microsoft Auto SR / DirectSR**, **`AKMessi/npu-play`**, **`Blinue/Magpie`**, **`mausimus/ShaderGlass`**, **Lossless Scaling**, **Special K**, and **SteamVR / OBS Studio**).

It establishes a ranked, three-phase engineering roadmap for eliminating frame-pacing jank under heavy GPU and PRISM `x64` emulation contention, followed by Phase 1 experimental results under simulated contention.

---

## 1. Root-Cause Diagnosis: Why Post-`r12` Hit a Pacing Ceiling

In `r12` (*Flywheel*), HexEn's `service2` presentation policy (`--readback-stall --admission-overlap-2 --cooldown-wake --service-budget` with `auto` readback depth and a 2-slot waitable swap chain) established a strong baseline on Snapdragon X2 Elite Extreme (`X2E94100`, Hexagon V81 NPU, Adreno X2-90 GPU).

However, four post-`r12` hardware instrumentation studies (detailed in [GAME_PACING.md](GAME_PACING.md)) revealed why host-side queue-scheduling permutations (`split2`, `priority2`, `yield2`, `eco2`, `handoff2`, `safe_handoff2`, `split_handoff2`, `slot_handoff2`, `join2`, `flow2`) could not break the remaining severe-gap ceiling on heavy UE5 titles like *Clair Obscur* (`2880x1800` scRGB HDR, ~27 FPS):

1. **82.9 MB/frame Full-Resolution Readback + Upload for a 0.69 MB NPU Correction**:
   - At `2880x1800` scRGB HDR (`DXGI_FORMAT_R16G16B16A16_FLOAT`, 8 bytes/pixel), each full-frame texture is **41.47 MB**.
   - Every captured frame currently crosses the GPU->CPU->GPU boundary **twice**:
     1. `CopySubresourceRegion` from the WGC texture (UBWC-compressed VRAM) into a `D3D11_USAGE_STAGING` linear buffer (41.47 MB UBWC detile).
     2. CPU `Map()` + 4-thread Oryon NEON composition (`~5.4 ms` at `2880x1800` HDR) applying the `384x224` (`0.69 MB`) NPU correction field.
     3. `UpdateSubresource` uploading the composed 41.47 MB linear buffer back to the `FLIP_DISCARD` swap chain backbuffer (41.47 MB UBWC retile) + `Present1`.
   - Total host-visible memory traffic is **82.9 MB/frame** (`~2.5 GB/s` at 30 FPS, `~5.0 GB/s` at 60 FPS) across **two separate GPU queue transits** just to apply a `384x224` delta.
2. **GPU Queue Residence vs Actual DMA Time**:
   - Hardware GPU timestamp queries showed the raw Adreno DMA copy takes only **`0.54–0.99 ms`**, yet total request-to-map latency reached **`53.7–112.8 ms` p99** while Adreno stayed locked at its full **`1,850 MHz`** clock.
   - ETW GPU scheduling traces confirmed that HexEn's staging copy sits in the shared WDDM graphics queue behind **three queued game `Present`s**. Creating a second D3D11 device (`split2`) or hinting DXGI GPU thread priority (`priority2`, `yield2`) did not preempt an active UE5 graphics workload on Adreno's single shared graphics engine.
3. **Host-Side Scheduling, Swapchain Queueing, and Fixed-Deadline Friction**:
   - **Coordinator thread priority & EcoQoS**: `run_worker` (the sleeping WGC/D3D11/Present coordinator thread) was running at `THREAD_PRIORITY_BELOW_NORMAL` with default background process QoS (subject to Windows 11 `EcoQoS` efficiency-core placement and PRISM `x64` thread preemption), unlike the NPU producer thread which already used `HighQoS` and high-resolution wait timers.
   - **DWM `FLIP_DISCARD` `SyncInterval = 1` queue hold**: HexEn creates a DirectComposition swap chain (`CreateSwapChainForComposition`, `DXGI_SWAP_EFFECT_FLIP_DISCARD`, `Height = h + 2` MPO-disqualified), which is **100% DWM-composed on VBlank** (cannot tear). Calling `Present1(1, 0)` instructs DWM to hold a queued buffer for at least 1 VBlank rather than discarding it when a fresher frame arrives milliseconds later.
   - **Hardcoded 36 ms stall-redraw deadline**: `ReadbackPolicy::effective` hardcoded `delay = 36 ms`. At 60–120 FPS (`8.3–16.7 ms` game period), 36 ms is a genuine multi-frame stall. At **24–32 FPS** (`31.3–41.7 ms` natural frame period, e.g., *Clair Obscur* at 27 FPS = `37.0 ms`), `36 ms` fires a full 41.5 MB retained-image redraw *right before* ordinary frames complete—generating `601` redundant redraws in 61 s and competing directly with the arriving capture.

---

## 2. Architecture Synthesis Across Windows, Adreno, and Peer Projects

### 2.1 Windows 11, WDDM, DXGI, and DirectComposition
- **DirectComposition `FLIP_DISCARD` Mailbox Semantics (`SyncInterval = 0`)**:
  - Per Microsoft's DXGI Flip Model documentation, `CreateSwapChainForComposition` with `DXGI_SWAP_EFFECT_FLIP_DISCARD` is always composited by DWM on VBlank; `SyncInterval = 0` cannot cause tearing. Instead, it enables latest-frame mailbox overwrite semantics—if a fresh capture completes `2–6 ms` after a retained redraw was queued, DWM can discard the un-scanned redraw and latch the fresh capture on the upcoming VBlank.
  - *Caveat on Waitable Swap Chains*: When paired with `DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT` (`SetMaximumFrameLatency(2)`), `Present1(0, 0)` must be empirically verified on the target Adreno WDDM driver to ensure waitable semaphore release remains deterministic with zero `admission.timeouts` and without starving DWM or game presents.
- **DirectComposition VBlank Phase & Compositor Clock**:
  - `IDCompositionDevice::GetFrameStatistics` (`DCOMPOSITION_FRAME_STATISTICS::nextEstimatedFrameTime`, `timeFrequency`, `currentCompositionRate`) exposes the exact upcoming DWM composition VBlank timestamp in QPC units.
  - Knowing the remaining time until the next VBlank allows stall-redraw waits to snap within the **same** VBlank window (giving an in-flight GPU capture up to `~4 ms` extra time to arrive and win without delaying which VBlank displays the redraw).
- **Windows 11 Thread QoS (`EcoQoS` / `HighQoS`) & MMCSS (`avrt.dll`)**:
  - Click-through `WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW` overlay windows are classified by Windows 11 as background processes, making sleeping coordinator threads eligible for `EcoQoS` efficiency-core scheduling and timer coalescing.
  - Registering **only** the lightweight, mostly-sleeping WGC/D3D11/Present coordinator thread with `AvSetMmThreadCharacteristicsW(L"Games", ...)` + `THREAD_POWER_THROTTLING_EXECUTION_SPEED` (`HighQoS`) + `1 ms` timer resolution eliminates wake jitter against 12-thread PRISM `x64` emulation loads, while keeping the multi-threaded pixel composition worker pool (`ThreadPool`) at `THREAD_PRIORITY_BELOW_NORMAL` so HexEn never steals CPU throughput from the game.
- **WDDM HAGS, D3D12 Command Queue Priority & UMA `WRITE_BACK` Heaps**:
  - Under WDDM 3.x / HAGS, D3D11 `IDXGIDevice::SetGPUThreadPriority` is only a soft hint on a single immediate context. D3D12 exposes explicit `D3D12_COMMAND_QUEUE_PRIORITY_HIGH` queues and `D3D12_HEAP_TYPE_CUSTOM` (`D3D12_CPU_PAGE_PROPERTY_WRITE_BACK` + `D3D12_MEMORY_POOL_L0`) on UMA SoCs like Snapdragon X2, enabling direct CPU/ION reads of small GPU-downsampled proxies without a staging detile copy.
- **Windows 11 24H2 WGC `DirtyRegions`**:
  - `Direct3D11CaptureFrame.DirtyRegions` identifies unchanged regions on static frames or partial UI updates, enabling zero-work early skips before touching the GPU copy queue.

### 2.2 Qualcomm Adreno X2-90 GPU (Snapdragon X2 Elite Extreme)
- **Unified Memory Architecture (UMA) vs UBWC Detile/Retile**:
  - Adreno X2-90 and Oryon/Hexagon share LPDDR5x physical RAM, but GPU render targets and WGC swapchain surfaces are stored in **UBWC (Universal Bandwidth Compression)** tiled layout.
  - Every `CopySubresourceRegion` to a `D3D11_USAGE_STAGING` texture forces Adreno's BLT/DMA engine to decompress and linearize all 41.5 MB; `UpdateSubresource` forces a second 41.5 MB re-tiling pass. Keeping full-resolution color strictly on-GPU in UBWC format and only reading back a `384x224` (`0.69 MB`) proxy reduces UMA staging bandwidth by **62x** (and total read+write staging bandwidth from `82.9 MB` to `1.38 MB`, **-98.4%**).
- **FlexRender & Native FP16 (`min16float`) Single-Pass Composition**:
  - Adreno's **FlexRender** architecture achieves peak efficiency on single-pass pixel/compute shaders that stay inside texture cache and GMEM without intermediate full-resolution render-target spills, using native half-precision FP16 ALU (2x vector throughput and half the register pressure of FP32—matching Qualcomm's **Snapdragon Game Super Resolution (SGSR v1 & v2)** design).

### 2.3 Peer High-Quality Projects
| Project | Key Architectural Pattern | Transferable Lesson for HexEn |
|---|---|---|
| **Microsoft Auto SR / DirectSR** | Full-res color remains on-GPU in UBWC; compact low-res tensor goes to Hexagon NPU; final upscaling/composition runs on GPU. | Eliminating full-res GPU->CPU->GPU round-trips is the single largest lever on Snapdragon X/X2. |
| **`AKMessi/npu-play`** | WGC capture -> GPU downsample to NPU input -> Hexagon QNN HTP -> GPU shader composition directly to overlay swap chain. | Proves the WGC + QNN + D3D11 zero-full-frame-readback pattern directly on Windows-on-Snapdragon. |
| **`Blinue/Magpie` & `mausimus/ShaderGlass`** | Zero-CPU-readback WGC `SRV -> HLSL -> CreateSwapChainForComposition` (`FLIP_DISCARD`, waitable handle). | Confirms single-transit GPU composition cuts overlay latency and eliminates CPU composition threads. |
| **Lossless Scaling (24H2 WGC) & Special K** | Waitable `FLIP_DISCARD` pacing, MMCSS `"Games"` coordinator priority, VBlank-phase awareness, cadence-adaptive thresholds. | Direct inspiration for Phase 1 coordinator QoS, mailbox evaluation, and game-period-adaptive stall deadlines. |
| **SteamVR Async Reprojection / OBS Studio** | High-priority compositor queue, GPU-side pan/warp reprojection, and low-resolution-only readback for telemetry/analysis. | Guides Phase 2 GPU-side pan/LocalMotion shift and Phase 3 D3D12 `HIGH`-priority queue separation. |

---

## 3. Ranked High-Impact Improvements & Three-Phase Roadmap

| Rank | Improvement | Target Bottleneck | Expected Impact | Phase |
|---|---|---|---|---|
| **1** | **Zero-Full-Frame-Readback GPU FP16 UBWC Composition + `384x224` Proxy Readback Ring** | 82.9 MB/frame UBWC detile/retile, 2 GPU transits, 5.4 ms Oryon CPU composition | **-98.4% staging traffic**, single GPU transit, ~5 ms CPU/frame saved | **Phase 2** |
| **2** | **DirectComposition `FLIP_DISCARD` Mailbox Present (`Present1(0, 0)`)** | +1 VBlank hold when a fresh capture completes right after a retained redraw | Lower tail latency & fewer stale redraw holds *(must verify waitable swapchain stability)* | **Phase 1 (P1B)** |
| **3** | **Source-Period-Adaptive Stall Deadline + DComp VBlank Phase Alignment** | Fixed 36 ms timer firing premature 41.5 MB redraws on 24–35 FPS workloads | Cuts redundant redraws & >50 ms / >80 ms bimodal gaps without hurting 60–120 FPS | **Phase 1 (P1C)** |
| **4** | **Display Coordinator `HighQoS` + MMCSS `"Games"` + 1 ms Wait Timer** | `THREAD_PRIORITY_BELOW_NORMAL` + Windows 11 `EcoQoS` preemption under PRISM `x64` | Tighter WGC/Map/Present wake-ups with zero CPU theft from worker pool | **Phase 1 (P1A)** |
| **5** | **D3D12 `HIGH`-Priority Queue + UMA `WRITE_BACK` `L0` Proxy + WGC `DirtyRegions`** | Adreno queue residence behind 3 game `Present`s; static frame overhead | Priority separation under WDDM HAGS + zero-copy proxy reads | **Phase 3** |
| **6** | **GPU-Side Pan/LocalMotion Reprojection & Optional ReShade Add-on Direct Hook** | Async correction detachment on fast pans; WGC compositor hop in extreme titles | Zero-CPU motion warp; optional in-process bypass of WGC overhead | **Phase 2 / 3** |

### Phase Breakdown
- **Phase 1 (Surgical Host, DXGI, DirectComposition & MMCSS Pacing — Implemented Below)**:
  - Keep `r12` `service2` as the exact control.
  - Add three independently CLI-switchable mechanisms:
    - **P1A (`--display-qos` / `qos2`)**: Elevate only the sleeping `run_worker` coordinator thread with `set_current_thread_high_qos(true)`, `ScopedHiResTimerRes`, and dynamic `avrt.dll` MMCSS `L"Games"` *after* constructing `returnal_fast::ThreadPool` so pixel workers remain `THREAD_PRIORITY_BELOW_NORMAL`.
    - **P1B (`--present-mailbox` / `mailbox2`)**: Use `SyncInterval = 0` (`Present1(0, 0)`) on Async DWM-composed `CreateSwapChainForComposition` (`FLIP_DISCARD`) swap chains.
    - **P1C (`--adaptive-stall` / `adapt2`)**: Scale stall-redraw threshold with `elastic_ctrl.source_period_ms()` (`clamp(ceil(1.28 * T_game), base_delay, 56)`) and snap remaining wait within the same DWM VBlank via `IDCompositionDevice::GetFrameStatistics` (`<= 4 ms` slack, capped at `58 ms`).
  - Validate across four simulated PRISM `x64` + Adreno GPU-contention regimes (`scripts/pace_dx11.py`), promoting only strictly beneficial mechanisms to live player defaults.
- **Phase 2 (Zero-Full-Frame-Readback GPU FP16 UBWC Composition)**:
  - Render/dispatch a GPU area-downsample (`2880x1800 -> 384x224`) into a 3-slot staging/UMA proxy ring for Hexagon NPU input (`0.69 MB`), upload only the `384x224` NPU delta (`0.69 MB`), and execute a single-pass FP16 HLSL shader (JBU + perceptual scRGB HDR + pan/LocalMotion offset) reading the WGC `ID3D11ShaderResourceView` directly into the swap chain backbuffer.
  - Retain the CPU NEON path as an exact reference/fallback for diagnostics, `Sync` still-image mode, and unsupported hardware.
- **Phase 3 (D3D12 High-Priority Queue, UMA Zero-Copy & Ecosystem Hooks)**:
  - Port the lightweight Phase 2 GPU downsample/compose path onto a D3D12 `D3D12_COMMAND_QUEUE_PRIORITY_HIGH` queue with `D3D12_HEAP_TYPE_CUSTOM` (`WRITE_BACK`, `L0`) proxy buffers, add Win11 24H2 WGC `DirtyRegions` gating, and evaluate an optional ReShade Add-on in-process path for titles where WGC itself is the remaining bottleneck.

---

## 4. Phase 1 Implementation & Hardware Verification

### 4.1 Implemented Mechanisms & CLI Controls

All three Phase 1 mechanisms are implemented in `native/gpu_readback.hpp` and `native/universal_hexagon_overlay.cpp` as independently switchable opt-in controls (preserving `r12` `service2` defaults unchanged):

| Mechanism | CLI Flags | Named Benchmark Arms (`scripts/presentation_modes.py`) | Telemetry Fields |
|---|---|---|---|
| **P1A — Display Coordinator QoS & MMCSS** | `--display-qos` / `--no-display-qos` | `qos2`, `qos_adapt2`, `qos_mailbox2`, `phase1_2` | `display_qos`, `display_mmcss_active` |
| **P1B — Async DWM `FLIP_DISCARD` Mailbox** | `--present-mailbox` / `--no-present-mailbox` | `mailbox2`, `qos_mailbox2`, `adapt_mailbox2`, `phase1_2` | `present_mailbox`, `present_sync_interval` (`0` vs `1`) |
| **P1C — Adaptive Stall Deadline + VBlank Snap** | `--adaptive-stall` / `--no-adaptive-stall` | `adapt2`, `qos_adapt2`, `adapt_mailbox2`, `phase1_2` | `adaptive_stall`, `ring.adaptive_stall_evals`, `ring.adaptive_stall_extensions`, `ring.adaptive_vblank_snaps`, `ring.adaptive_stall_delay_med_ms` |

- **P1A (`ScopedMmcssThread`)** dynamically loads `avrt.dll` (`AvSetMmThreadCharacteristicsW(L"Games", ...)` / `AvRevertMmThreadCharacteristics`) and applies `set_current_thread_high_qos(true)` + `ScopedHiResTimerRes(true)` strictly **after** `returnal_fast::ThreadPool pool(threads)` is constructed, so pixel helper threads keep `THREAD_PRIORITY_BELOW_NORMAL`.
- **P1B** switches Async live `Present1` calls on `CreateSwapChainForComposition` (`DXGI_SWAP_EFFECT_FLIP_DISCARD`, waitable depth `2`) from `SyncInterval = 1` to `0` (`Sync` still-image mode remains `1`).
- **P1C** computes `RefreshBudget::adaptive_delay_ms(base_delay, source_period_ms) = clamp(max(base_delay, ceil(1.28 * T_game)), base_delay, 56)` (unchanged `36 ms` at 45–120 FPS; `42 ms` at 30.5 FPS; `48 ms` at 27 FPS; capped at `56 ms` at `<= 22 FPS`) and refines positive wait remainders within the exact same DWM VBlank via `IDCompositionDevice::GetFrameStatistics` (`RefreshBudget::snap_remaining_to_vblank`, `<= 4 ms` slack, `58 ms` ceiling).

### 4.2 Unlocked-Desktop Simulated PRISM `x64` + GPU Contention Suite (69 Trials)

With the Windows desktop unlocked (`compose_ms_p95 = 4.60–5.46 ms`, normal Oryon clocks), we ran all four contention regimes plus the 60 Hz guard (`--schedule async --preset 2x_320_384 --hdr auto`, `2880x1800` scRGB HDR) and a dedicated 3-round head-to-head tie-breaker on the copy-burst workload. All 69 unlocked sessions completed with **zero waitable admission timeouts and zero fallbacks**.

#### Regime 1: Sustained ~30.7 FPS Bandwidth + 12-Thread PRISM `x64` (`--scene bandwidth --seconds 10 --rounds 2`, `1797635651150735300`)

| Arm | Presents `ok` | `fresh/s` | `gap_p95` (ms) | `gap_p99` (ms) | `>50 ms` | `>80 ms` | `max` (ms) | `req_age_p95` (ms) | `adm_p95` (ms) | `refreshes` | `tgt_fps` / `p99` (ms) | CPU |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|---:|
| `service2` (ctrl) | `349.5` | `27.07` | `49.70` | `62.26` | `16.0` | `0.0` | `75.62` | `83.11` | `1.71` | `0.5` | `30.80` / `41.88` | `0.76` |
| `qos2` | `344.0` | `27.16` | `48.62` | `57.48` | `13.5` | `0.5` | `72.33` | `78.61` | `0.63` | `0.0` | `30.68` / `41.81` | `0.72` |
| `mailbox2` | `349.5` | `26.21` | `49.10` | `58.69` | `15.0` | `0.5` | `71.45` | `81.99` | **`0.00`** | `0.5` | `30.68` / `41.73` | `0.76` |
| `adapt2` | `344.5` | `26.92` | `49.77` | `63.19` | `18.0` | `0.0` | `73.63` | `80.22` | **`0.00`** | `0.0` | `30.59` / **`41.64`** | `0.72` |
| `qos_adapt2` | `346.0` | **`27.29`** | `49.51` | `61.98` | `17.0` | `0.0` | `73.04` | `79.35` | `0.03` | `0.0` | `30.63` / `41.71` | **`0.70`** |
| **`phase1_2`** | **`352.5`** | `27.21` | **`47.74`** | **`57.07`** | **`13.0`** | `0.0` | **`71.69`** | `79.47` | **`0.00`** | `0.0` | `30.75` / `41.81` | `0.72` |

#### Regime 2: Heavy External D3D11 Copy Burst (`--scene bandwidth --gpu-pulse 768 --seconds 14`)

Two runs were collected: the 6-arm 2-round sweep (`1797635831215353400`, pulse completed `68–76` batches) and a 3-round head-to-head tie-breaker (`1797636777166747500`, `service2` vs `qos_adapt2` vs `phase1_2`):

| Run / Arm | Presents `ok` | `fresh/s` | `gap_p95` (ms) | `gap_p99` (ms) | `>50 ms` | `>80 ms` | `max` (ms) | `req_age_p95` (ms) | `adm_p95` (ms) | `refreshes` | `tgt_fps` / `p99` (ms) | Batches |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|---|
| **6-arm (2r)** `service2` | `373.5` | `19.40` | `84.92` | **`211.45`** | `41.5` | `20.0` | **`296.66`** | `185.52` | `1.61` | `6.0` | **`21.31` / `292.33`** | `68, 72` |
| `qos2` | `365.5` | `19.32` | `91.89` | `271.27` | `36.0` | `21.0` | `348.34` | `182.17` | `1.66` | `1.0` | `20.90` / `337.66` | `73, 76` |
| `mailbox2` | `368.5` | `19.23` | `86.36` | `271.96` | `35.5` | `20.0` | `394.96` | `187.11` | `0.24` | `2.5` | `20.67` / `404.12` | `74, 72` |
| `adapt2` | `367.5` | **`19.49`** | `89.74` | `248.88` | **`35.0`** | `20.5` | `353.41` | **`180.18`** | `1.52` | `2.0` | `20.91` / `345.79` | `73, 72` |
| `qos_adapt2` | `362.5` | `19.38` | **`81.62`** | `319.90` | `40.0` | **`18.0`** | `372.75` | `182.85` | `1.73` | `1.0` | `20.85` / `370.84` | `75, 74` |
| `phase1_2` | `363.5` | `19.10` | `85.25` | `288.63` | `37.0` | `19.5` | `380.28` | `181.98` | **`0.00`** | `5.5` | `21.00` / `378.84` | `76, 70` |
| **3-round** `service2` | **`377.0`** | **`19.74`** | `90.42` | **`208.49`** | `41.0` | `21.0` | **`308.88`** | `185.69` | `1.70` | `5.3` | **`21.13` / `281.18`** | `68, 74, 72` |
| **3-round** `qos_adapt2` | `362.3` | `19.32` | `91.94` | `303.05` | `38.3` | `22.0` | `402.79` | **`183.23`** | `1.56` | `0.7` | `20.76` / `386.22` | `74, 74, 76` |
| **3-round** `phase1_2` | `364.3` | `19.17` | **`80.87`** | `279.48` | **`33.7`** | **`20.0`** | `370.54` | `184.03` | **`0.32`** | `1.3` | `20.69` / `391.34` | `75, 74, 73` |

*(Even in Round 1 of the tie-breaker where all three arms hit `batches = 74`, `service2` held `tgt_p99 = 322.36 ms` / `gap_p99 = 229.73 ms` vs `qos_adapt2` `366.69 / 309.66 ms` and `phase1_2` `432.76 / 324.67 ms`.)*

#### Regime 3: Heavy External Compute-Shader ALU Saturation (`--scene bandwidth --shader-pulse 4 --seconds 14 --rounds 2`, `1797636053624765700`)

| Arm | Presents `ok` | `fresh/s` | `gap_p95` (ms) | `gap_p99` (ms) | `>50 ms` | `>80 ms` | `max` (ms) | `req_age_p95` (ms) | `adm_p95` (ms) | `refreshes` | `tgt_fps` / `p99` (ms) | Batches |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|---|
| `service2` (ctrl) | `381.5` | `19.52` | `82.39` | **`202.57`** | `46.0` | `17.0` | `311.00` | `171.22` | `1.74` | `7.0` | `21.51` / `276.03` | `92, 93` |
| `qos2` | **`382.5`** | `19.42` | `79.69` | `207.30` | `45.0` | `17.5` | `329.16` | `174.20` | `1.74` | `4.0` | **`21.53` / `254.07`** | `90, 93` |
| `mailbox2` | `374.5` | **`19.95`** | `77.27` | `239.48` | `44.5` | **`13.0`** | **`291.80`** | **`163.52`** | `0.65` | `5.0` | `21.49` / `312.56` | `93, 90` |
| `adapt2` | `374.5` | **`19.95`** | **`73.72`** | `223.83` | `40.5` | `14.5` | `304.70` | `172.20` | `1.49` | `5.0` | `21.42` / `312.43` | `91, 96` |
| `qos_adapt2` | `372.0` | `19.92` | `76.67` | `225.04` | **`39.0`** | `14.0` | `321.70` | `171.44` | `1.22` | `5.5` | `21.41` / `329.33` | `93, 95` |
| `phase1_2` | `376.5` | `19.47` | `75.45` | `234.13` | `42.0` | `14.5` | `360.17` | `165.64` | **`0.00`** | `4.5` | `21.06` / `292.81` | `93, 94` |

#### Regime 4A & 4B: Dynamic Load Transitions (`--scene waves`, 16 s) & 60 Hz Guard (`--scene half-refresh`, 9 s)

| Scene / Arm | Presents `ok` | `fresh/s` | `gap_p95` (ms) | `gap_p99` (ms) | `>50 ms` | `>80 ms` | `max` (ms) | `req_age_p95` (ms) | `refreshes` | `tgt_fps` / `p99` (ms) |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| **`waves`** (`1797636283261051100`) `service2` | `935.5` | `35.69` | `47.25` | `61.26` | `35.5` | `0.0` | `76.51` | `79.99` | `1.5` | `59.87` / `99.95` |
| `qos2` | **`955.0`** | `35.98` | **`46.63`** | `60.70` | `27.5` | `0.0` | `76.39` | `76.81` | `0.0` | `60.03` / `95.96` |
| `mailbox2` | `953.0` | `35.85` | `46.93` | **`56.46`** | `26.5` | `0.0` | `76.14` | `78.81` | `2.0` | `59.99` / **`92.40`** |
| `adapt2` | `939.5` | **`36.27`** | `46.67` | `60.69` | `27.0` | `0.5` | `76.46` | `76.56` | `0.0` | **`60.20`** / `95.03` |
| `qos_adapt2` | `951.0` | `35.71` | `46.67` | `59.10` | **`23.0`** | `0.0` | **`70.69`** | **`76.24`** | `0.0` | `60.07` / `95.81` |
| `phase1_2` | `937.0` | `36.04` | `47.14` | `61.57` | `34.0` | `0.0` | `74.83` | `78.11` | `0.0` | `59.47` / `96.84` |
| **`half-refresh`** (`1797636527133933400`) `service2` | `536.0` | `56.93` | `22.76` | `25.21` | `0.0` | `0.0` | `26.37` | `49.64` | `0.0` | `60.00` / `17.80` |
| All 5 Phase 1 arms | `535.5–536.5` | `56.2–57.1` | `22.91–23.56` | `24.96–25.30` | `0.0` | `0.0` | `26.74–30.80` | `49.83–50.80` | `0.0` | `60.00` / `17.57–17.99` |

#### Cross-Regime Pooled Means & Win Counts vs `service2` (`R1, R2(6-arm), R3, R4a`)

| Arm | `gap_p95` Mean (W/T/L) | `gap_p99` Mean | `>50 ms` Mean (W/T/L) | `>80 ms` Mean (W/T/L) | `req_age_p95` Mean (W/T/L) | `adm_p95` Mean | `refreshes` / run | `tgt_fps` / `tgt_p99` |
|---|---|---|---|---|---|---:|---:|---|
| `service2` (ctrl) | `66.06` ms | **`134.39` ms** | `34.75` | `9.25` | `129.96` ms | `1.26` ms | `3.75` | **`33.37` / `177.55`** |
| `qos2` | `66.71` ms (3W/0T/1L) | `149.19` ms | `30.50` (**4W**/0T/0L) | `9.75` (0W/1T/3L) | `127.95` ms (3W/0T/1L) | `1.01` ms | `1.25` | `33.29` / `182.38` |
| `mailbox2` | `64.92` ms (3W/0T/1L) | `156.65` ms | `30.38` (**4W**/0T/0L) | `8.38` (1W/2T/1L) | `127.86` ms (3W/0T/1L) | `0.22` ms | `2.50` | `33.21` / `212.70` |
| `adapt2` | `64.98` ms (2W/0T/2L) | `149.15` ms | `30.12` (3W/0T/1L) | `8.88` (1W/1T/2L) | `127.29` ms (3W/0T/1L) | `0.75` ms | `1.75` | `33.28` / `198.72` |
| `qos_adapt2` | **`63.62` ms (4W/0T/0L)** | `166.51` ms | **`29.75` (3W/0T/1L)** | **`8.00` (2W/2T/0L)** | `127.47` ms (3W/0T/1L) | `0.74` ms | **`1.62`** | `33.24` / `209.42` |
| `phase1_2` | `63.90` ms (3W/0T/1L) | `160.35` ms | `31.50` (**4W**/0T/0L) | `8.50` (2W/2T/0L) | **`126.30` ms (4W/0T/0L)** | **`0.00` ms** | `2.50` | `33.07` / `202.57` |

### 4.3 Earlier Lock-Screen / Heavy `EcoQoS` Observation (22 Trials)

Prior to desktop unlock, 22 `bandwidth` trials (`1797608117761909300` `--hdr on` and `1797608452010382100` `--hdr auto`) ran on `Windows Default Lock Screen` (`1209 MHz` background throttling, `service2` `compose_ms_p95 = 141–818 ms`):
- `--display-qos` (`qos2`, `qos_adapt2`, `phase1_2`) recovered delivered presents **2.0x–4.7x** (`104–123` vs `23–62`), halved median gaps (`74.6–90.5 ms` vs `144.3–220.4 ms`), and held `present_p95` at **`0.27–0.38 ms`** vs `1.28–30.08 ms`, while revealing that `returnal_fast::ThreadPool` helper threads still inherit Windows 11 `EcoQoS` clamping even when the coordinator is promoted (`compose_p50` dropped `103.1 -> 53.0 ms`, leaving another ~2x CPU composition speedup available via `EcoQoS` opt-out at `BELOW_NORMAL` priority — or complete removal in Phase 2).
- `Present1(0, 0)` also completed all 22 lock-screen sessions with zero admission timeouts.

### 4.4 Phase 1 Retain / Reject & Default Promotion Decisions

Using our predeclared promotion bar (*must improve or match `service2` across all four contention regimes on `>80 ms`, `>50 ms`, `gap_p95/p99`, `request_age_p95`, and `refreshes` with zero admission timeouts and zero regression to `target_fps`/`target_p99`*):

| Candidate | Moderate Contention (`R1 bandwidth`, `R4a waves`, 60 Hz `R4b`) | Severe Saturation (`R2 gpu_pulse768`, `R3 shader_pulse4`) | Default Promotion Decision |
|---|---|---|---|
| **P1A (`--display-qos` / `qos2`)** | Strong win on `waves` (`>50` `-22.5%`, `age95` `-3.2 ms`), neutral/slight win on `bandwidth`, zero regression at 60 Hz, huge `EcoQoS` protection | Cuts `refreshes` and `>50 ms`, but did not beat `service2` on `gap99` or `R2` `target_p99` (`337.7` vs `292.3 ms`) | **RETAIN AS OPT-IN FLAG; DO NOT MAKE DEFAULT YET** (recommended for background-throttled / `waves` testing) |
| **P1B (`--present-mailbox` / `mailbox2`)** | Eliminated swapchain `admission_wait` (`1.71 -> 0.00 ms`), improved `waves` `gap99` (`-4.8 ms`), `0` timeouts in 91 trials | Lowest `>80` & `age95` in `shader_pulse4`, but higher `R2`/`R3` `gap99` & `target_p99` (`404.1 / 312.6 ms` vs `292.3 / 276.0 ms`) | **RETAIN AS OPT-IN FLAG; REJECT FROM DEFAULT** (`SyncInterval = 1` stays default) |
| **P1C (`--adaptive-stall` / `adapt2`)** | Eliminated 100% of premature redraws at ~31 FPS (`42 ms` threshold, `ref = 0.0`), zero regression at 60 Hz | Best `gap95` in `shader_pulse4` (`73.72 vs 82.39 ms`); combined `qos_adapt2` won `gap95` **4W/0L** (`-3.7%`) and `>80` (`-13.5%`), but higher `gap99` / `tgt_p99` on severe external pulses | **RETAIN AS OPT-IN FLAG; DO NOT MAKE DEFAULT YET** (`36 ms` `service2` default preserved) |
| **Combined (`qos_adapt2` / `phase1_2`)** | Best overall in `R1` (`phase1_2`: `-5.2 ms` `gap99`, `0.00 ms` admission) and `R4a` (`qos_adapt2`: `-35.2%` `>50 ms`, `-5.8 ms` max) | Beat `service2` on `gap95` (`80.87–81.62` vs `84.92–90.42`), `>50 ms`, `>80 ms`, `req_age_p95`, and `admission_p95`, but lost worst-1% tail (`gap99` / `tgt_p99`) during extreme GPU copy bursts | **KEEP `r12` `service2` AS DEFAULT; PROCEED TO PHASE 2** |

**Why Keep `service2` Default and Move to Phase 2:**
Under realistic moderate GPU + PRISM `x64` contention (`R1` and `R4a`), `qos_adapt2` and `phase1_2` clearly win. Under extreme GPU saturation (`R2` and `R3`), `service2`'s `BELOW_NORMAL` coordinator priority + `SyncInterval = 1` backpressure (`admission_p95 = 1.7 ms`) + `36 ms` redraws accidentally paces `41.5 MB` queue submissions in a way that preserves lower worst-case `1%` tail (`gap99` and `target_p99`), whereas Phase 1 can only trade `gap95`/`>50 ms` against `gap99` while every frame still copies `82.9 MB` through the shared GPU queue. That confirms our architectural thesis: **Phase 2 (Zero-Full-Frame-Readback GPU FP16 UBWC Composition + `384x224` Proxy Readback)** is required to break the heavy-GPU tail ceiling cleanly.

### 4.5 Evening Live-Game Confirmation Commands

Compare the retained `r12` `service2` default directly against the two strongest Phase 1 opt-in candidates (`qos_adapt2` and `phase1_2`) in live gameplay tonight (e.g., *Clair Obscur* or *Returnal*):

```powershell
# Head-to-head live game pacing check (use any local unified bundle directory)
.\.venv\Scripts\python.exe -B -m scripts.pace_game --pid <game-pid> --bundle models/dlss5_presetb_unified --seconds 20 --rounds 3 --arms service2 qos2 qos_adapt2 phase1_2

# Or launch interactively with Phase 1 opt-in flags via universal_hexagon_overlay.exe:
#   --display-qos --adaptive-stall                (qos_adapt2)
#   --display-qos --adaptive-stall --present-mailbox  (phase1_2)
```
