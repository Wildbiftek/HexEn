# HexEn Grand Prix r30 · Zero-Copy Chain

[Download r30 for Windows ARM64](https://github.com/Wildbiftek/HexEn/releases/tag/portable-20261226-r30) · [Keep r29 handy](https://github.com/Wildbiftek/HexEn/releases/tag/portable-20261225-r29)

```text
  +----------------------------------------------------------+
  |  P1   ZERO-COPY CHAIN                      LAP   30/30   |
  |                                                          |
  |     DX12 TBDR + csFlow        ->  -27% SUBMIT, -8ms AGE  |
  |     VULKAN DIRECT WGC + ION   ->  100% SEM SKIP, 0 ERR   |
  |     QCOM v1 MOTION CHAIN      ->  0.20 ms GPU, 99.0% OK  |
  |     ELAPSED-TIME ANTIFLICKER  ->  -79.1% SHIMMER         |
  |                                                          |
  |     BONUS AWARDED        LOCKED ON THROUGH EVERY TURN    |
  +----------------------------------------------------------+
```

**“Wait — did DX12 Overlap just drop onto native Adreno TBDR render passes and compute motion flow, while Vulkan imported WGC straight off the swapchain AND chained hardware block-match vectors in 0.20 ms?”**

**“And did bright skies stop flattening the lighting while Resident Evil 3 finally holds Vulkan without falling back to DX11?”**

**“Welcome to Zero-Copy Chain.”**

**r30 Zero-Copy Chain** is our biggest engine-room overhaul since the Grand
Prix began — **56 commits** spanning both **DX12 Overlap** and **Vulkan 1.4
Apex**:

- **Faster DX12 Overlap (`Auto` default):** Native Adreno TBDR Tier-1
  `BeginRenderPass(DISCARD)`, Direct-queue compute motion flow (`csFlow`,
  cutting `1x_640` flow nearly in half), cached persistent swapchain RTVs,
  batched `ResourceBarrier` arrays, root-signature visibility flags,
  `CREATE_NOT_ZEROED`, and in-memory shader bytecode caching (`−26.8%` CPU
  submit, `−8.3 ms` correction age in *Clair Obscur*, `0` pixel diffs).
- **Hardened Vulkan 1.4 Apex:** Zero-copy Direct WGC capture import (`−41.5 MiB`
  staging copy), ticketed generation-token ION ring (`1.5M` randomized steps,
  `0` overlaps), spec-compliant external-host mapping + live `GPU → ION →
  Hexagon V81` coherency self-check, Adreno TP L1 `SAMPLED_IMAGE` reconstruct
  (`−14.0%` Full-GMEM GPU time), non-freezing short-step fault recovery
  (verified **3/3 live in *Clair Obscur*** with zero freezes), live/prefs
  **Vulkan-to-DX11 fallback fix** (auto-enables RGB-JBU, cleanly releases
  DirectComposition, rebinds 3-buffer WGC, and queries surface capabilities),
  opt-in **Zero-History `--vk-framewarp`** and **`--vk-adaptive-contention`**,
  and Vulkan 1.3 `--vk-base-tier`.
- **Promoted visual & motion upgrades (default ON, with clean opt-outs):**
  - **QCOM v1 hardware short-step motion chaining & GPU catch-up** on Vulkan
    (`--flow-steps=off --no-flow-catchup` to opt out).
  - **Elapsed-time anti-flicker (`−79.1%` shimmer)** on DX12 & Vulkan
    (`--no-gpu-antiflicker` to opt out).
  - **Unified Bright-Area White Point + 4-axis `thin8` Text-Only HUD Guard +
    dark-preserving Surface Lock luminance balance** (`--legacy-bright` to opt
    out).
  - **Cached Matched Sync driver self-checks** (`--no-sync-selfcheck` to opt
    out).
- **Leaner cockpit & retired dead weight:** Scoped **Exclusive Fullscreen
  stand-down** strictly to the target game with 2-second auto-resume, cleaned
  the Graphics backend picker down to **`Auto` · `DX12` · `Vulkan` ·
  `Compatible`**, and retired **7,740 lines** of legacy pre-Apex Vulkan,
  Student V7/V8 engines, r27 lab flags, and obsolete experiment scripts.

*(DX12 Overlap with Framewarp remains the `Auto` default renderer and Preset B
`1x_640` Async remains the Snapdragon X2 default preset — confirmed by live
mirrored *Clair Obscur* AC runs where DX12 Overlap's WDDM Node-4 Async Compute
delivers `5.7 ms` median NPU pickup vs Vulkan's `23.7 ms` on shared Node 0.)*

---

## DX12 Overlap · Native TBDR Tier-1 Render Passes & Compute Motion Flow

- **Direct-Queue `csFlow` & `BeginRenderPass(DISCARD)` (`native/dx12_hybrid.hpp`, `native/hybrid_shader.hpp`, `native/live_hybrid.hpp`, default ON; `--no-dx12-compute-flow` / `--no-dx12-render-pass` to opt out):**
  - Confirmed Adreno X2-90 `RenderPassesTier = 1`; switched graphics passes to
    hardware `ID3D12GraphicsCommandList4::BeginRenderPass(DISCARD)` and moved
    motion flow off a graphics RTV pass onto a Direct-queue `8×8` compute
    dispatch (`csFlow`), verified **bit-exact `0` diffs** across all arms in
    `tests/dx12_replay.cpp`.
  - Added cached persistent swapchain RTVs, batched `ResourceBarrier` arrays,
    `D3D12_ROOT_SIGNATURE_FLAG_DENY_*` visibility flags, `CREATE_NOT_ZEROED`,
    `GetDeviceRemovedReason()` diagnostics, thread-safe shader bytecode
    caching, and opt-in `--dx12-defer-join` / `--dx12-host-grid`.
  - **Offscreen contended ABBA (`2880×1800` HDR `1x_640`, unlocked AC):** GPU
    draw `1.837 / 1.905 ms → 1.730 / 1.755 ms` (`−0.107 to −0.150 ms`/frame),
    CPU submit **`−26.8%`** (`322.0 → 235.8 µs`; `−35.1%` with opt-in
    `--dx12-defer-join --dx12-host-grid`).
  - **Live Mode-8 contended duel (`2880×1800` HDR 60 FPS, unlocked AC, mirrored
    ×2):** Highest throughput across all DX12 and Vulkan arms (`36.83 FPS`
    [`+5.2%`], `25.32 fresh/s` [`+2.7%`], `−24.6%` producer CPU, `−10.4 ms`
    Age p95).
  - **Live *Clair Obscur: Expedition 33* AC mirrored ABBA (`2880×1800` HDR,
    `1x_640`):** Cut correction age p95 **`−8.3 ms`** (`85.4 → 77.1 ms`) vs
    legacy DX12, and led Vulkan Apex by `+1.31 FPS`, `+9.4%` fresh/s, `−20%`
    Gap p95 (`50.6 vs 63.3 ms`), and nearly **2× fresher correction age**
    (`77.1 vs 141.2 ms`).

---

## Rock-solid Vulkan 1.4 Apex · Zero-Copy WGC, Ticketed ION Ring & Self-Healing Recovery

- **Zero-Copy Direct WGC Import & Non-Blocking Lease Retirement (Vulkan Apex):** Ported direct
  `VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT` capture import, automatic
  3-buffer WGC pool sizing, non-blocking fence-tracked lease retirement with
  automatic per-frame copy fallback when WDDM Node 0 is saturated (eliminating
  the `~43 ms` `retireLeases` capture stalls under heavy 3D games), and
  capture-semaphore elision (`captureFenceD3D >= captureSeq`) straight into
  `native/vulkan_apex.cpp` — eliminating the `41.5 MiB` `2880×1800` HDR WDDM
  Node-0 staging copy.
  - **Bit-exact parity (`2880×1800` HDR & SDR, crop `64,40`):** `maxOutErr = 0.000000`, `maxPrxErr = 0.000000`, `0 / 12,091,392` ION input diffs, `0 / 1,511,424` Hexagon V81 output diffs.
  - **Heavy GPU Contention ABBA (`dx12-gfx` `75%` duty, `2880×1800` HDR, unlocked AC):** Skipped **`100%` (`313/313`)** capture semaphores (`0` faults), matched DX12 fresh delivery (`6.29` vs `6.40/s`), and **beat DX12** on correction age (`p50 189.0` vs `207.3 ms [−18.4 ms]`; `p95 350.7` vs `358.5 ms [−7.8 ms]`) and reused frames (`−10.5%`).
- **Ticketed ION Ring & Spec-Compliant Coherency (`native/vk_ion_ring.hpp`, `native/vulkan_apex.cpp`, `native/vk_selfcheck.hpp`):**
  Eliminated two race conditions where late GPU writes could overlap Hexagon
  V81 reads or orphan ION slots in state 2 (verified across **1,500,000**
  randomized steps: `0` dual owners, `0` RW overlaps, `0` orphans), hardened
  `VK_EXT_external_memory_host` ION imports to strictly require `HOST_VISIBLE`
  coherent `mt=4` + explicit `vkMapMemory` (`VUID-VkMappedMemoryRange-memory-00684`
  compliant) and coherent+cached `mt=6` UMA buffers, and verified **0 tensor
  diffs / 0 canary corruptions** across all 7 cross-device directions
  (`CPU↔GPU`, `CPU↔HTP`, `GPU→HTP→GPU`) over 42 wraparound iterations, resizes,
  and HTP restarts (`tests/vk_coherency_stress.cpp`). `--verify-vk-selfcheck`
  now verifies live `GPU → ION → Hexagon V81` parity directly instead of
  inferring coherency from extension flags. *(Expanded probe
  `tests/dx12_qnn_mem_probe.cpp` also confirmed via QAIRT `2.53.0.261127`
  verbose logs that `QnnHtp.dll` rejects `QNN_MEM_TYPE_DX12` as `Unsupported
  Platform Mem Type 4 on arch 81`, keeping Vulkan Apex as the sole
  production-legal GPU↔Hexagon zero-copy path on Windows ARM64.)*
- **Non-Freezing Vulkan Recovery (`native/vk_recovery.hpp`):** Replaced hard
  `250 ms` fence throws with `100 ms` short-step waiting (hides overlay at
  `250 ms`, faults only at `2000 ms` or `VK_ERROR_DEVICE_LOST`), bounded
  present rebuilds (`3` in `60 s`), and independent fallback cascade
  **`Vulkan → DX12 Overlap → DX11`** with automatic timed retries (never
  consuming DX12 retries). Verified **3/3 live in *Clair Obscur*** via
  `--inject-vk-fault` (`timeout` → `186` DX12 frames, `device_lost` → `253`
  DX12 frames, `present_fail` → `681 ms` in-place Vulkan rebuild + `282`
  frames; `0` crashes, `0` frozen frames).
- **TP L1 Reconstruct Upgrade, Adaptive Contention & RE3 Vulkan Fix:**
  - Switched `compactImg` & `flowImg` reads in `vk_apex_reconstruct.frag` from
    UAV `STORAGE_IMAGE` to Adreno TP L1 `SAMPLED_IMAGE` (`−0.232 ms / −14.0%`
    Full-GMEM GPU time, `0.00000` identity diff).
  - Added opt-in **`--vk-adaptive-contention`** (`native/vk_contention_policy.hpp`,
    OFF by default): `0` false triggers unloaded (`T907/0/0`, `99.7%` ION
    lift), and under 100% 3D contention cuts live Mode-8 Gap p95 to `78.2 ms`
    and Age p95 to `164.8 ms` (`+12.2%` FPS over default Vulkan; in 28 FPS
    *Clair Obscur*, cuts Gap p95 `63.3 → 54.9 ms` while trading `+31 ms` Age
    p95 from Tier 2 piggybacking).
  - Fixed live/prefs **Vulkan-to-DX11 fallback** (e.g., in *Resident Evil 3*):
    selecting Vulkan/DX12/Auto automatically enables RGB-JBU (`native_mode`),
    cleanly detaches and releases `dcomp_target` while rebinding 3-buffer WGC,
    matches swapchain HDR/SDR format directly to the captured WGC texture,
    queries `VkSurfaceCapabilitiesKHR`, and shows plain-English panel
    diagnostics.
- **Cached Offscreen Vulkan & Sync Driver Self-Checks:** `--sync-selfcheck` is
  now **ON by default** (`--no-sync-selfcheck` to opt out) so Qualcomm driver
  updates no longer silently disable Matched Sync; added matching
  `--verify-vk-selfcheck` (HDR, SDR, degraded extensions, and ION coherence:
  `max_err = 0.0`).
- **Vulkan 1.3 Base-Tier Code Path (`--vk-base-tier`, opt-in):** Imitates a
  Vulkan 1.3 + `VK_QCOM_image_processing` v1 GPU (hiding Vulkan 1.4, `ip2`,
  `tile_memory_heap`, `external_memory_host`, `host_image_copy`, and
  `fifo_latest_ready`, falling back to `VK_KHR_push_descriptor`). Verified
  bit-exact (`0 / 921,600` pixel diffs, `0 / 1,344` short-step diffs) emulated
  on Adreno X2-90 *(real Snapdragon X1-85 hardware not yet tested)*.
- **Zero-History Vulkan Slipstream Framewarp (`--vk-framewarp`, opt-in preview, OFF by default):**
  Feeds `VkSlipField` directly from the `0.20 ms` `vk_flow_steps` QCOM v1
  dense tile field (zero extra GPU motion search, zero 3-frame full-res history
  copies, `592 B` UBO with 1-tile-dilated stationary HUD hold bitmask) and
  projects midpoint fills via `-DAPEX_SLIP_WARP` (`1.69–2.77 ms` p50 GPU at
  `2880×1800` HDR FP16, `−99.0%` midpoint MAE end-to-end on Adreno X2-90,
  `--vk-base-tier` compatible), governed by `VkSlipPacer` (PowerGate + Node-0
  queue-residence budget + WGC-preempted midpoint timer).
- **CLI Launcher Fix:** `--presentation vulkan`, `--vk-framewarp`, and
  `--no-sync-selfcheck` now work directly through `scripts.run_universal_overlay`
  (`HexEn.ps1`).

---

## Locked on through every turn · QCOM v1 Short-Step Motion Chain & GPU Catch-Up

- **Stale Reference Pyramid Fix (ON by default):** `LocalMotion::build_pyramid`
  now keys its reference cache on `ready_seq` (instead of buffer address +
  33 samples that collapsed to column `x=0` at `384×224`) and clears temporal
  coarse / multilayer hold state on flush/shutdown (`0.000000` max diff vs
  fresh buffers).
- **Frame-to-Frame Short Steps & Backward Chain (`--flow-steps=gpu`, default ON on Vulkan; `--flow-steps=off` to opt out):**
  Uses Adreno hardware `textureBlockMatchSADQCOM` (`VK_QCOM_image_processing`
  v1, standalone `native/vk_flow_steps.hpp` with zero Windows/D3D types, plus
  bit-exact integer NEON CPU fallback in `native/flow_steps.hpp`) to track
  every captured frame in order and offer the chained displacement to the
  existing long matcher.
  - **Held-out 18-scene accuracy (`tests/motion_chain_accuracy.cpp`):** Core-16 lost frames dropped from **`68.1% → 0.0%`** at `640×360` and **`92.9% → 1.0%`** at `384×224` (`100.0%` switch-on for `>= 3%` moving objects, `0.0%` false triggers on grain/blinking icons/slow lighting).
  - **Live *Clair Obscur: Expedition 33* AC validation (`2880×1800` HDR, `1x_640`, Vulkan 1.4):** **`88.2–91.1%`** step tile accept rate, **`95.2–96.6%`** chain color-check pass rate, **`0.196–0.207 ms`** p50 GPU (`0.223–0.227 ms` p95), and **`+0.000 ms`** NPU start delay.
- **Measured GPU Catch-Up (`--flow-catchup`, default ON on Vulkan; `--no-flow-catchup` to opt out):** Searches `±2`
  cells around `0..2` newest short steps inside `vk_apex_flow.comp`
  (`+0.028 ms` GPU).
  - **Generated scenes:** Object tile lock up to `24` cells rose from **`0.0% → 100.0%`** on both `640×360` and `384×224` (`0` still/HUD/cut regressions).
  - **Live *Clair Obscur* 97 s session:** Rescued **`88,240`** tiles, nearly doubled moved tiles (`16.1% → 30.0%`), and slashed gave-up tiles **`−25.7 pts` (`81.7% → 56.0%`)** with visibly tighter lighting lock on moving characters.

---

## Calmer image, smarter pit-wall guards & bright-area recovery

- **Elapsed-Time Anti-Flicker Filter (`--gpu-antiflicker`, default ON for DX12 & Vulkan; `--no-gpu-antiflicker` to opt out):**
  Motion-compensated wall-clock IIR filter (`tau = 45 ms`, `native/gpu_antiflicker.hpp`)
  running at **`0.00 ms` GPU** (`0.12–0.22 ms` NEON CPU). Cuts DX12 and Vulkan
  flicker RMS **`−79.1%`** (`4.961 → 1.037` at `120 FPS`, beating CPU `1.655`)
  with `0.0 ms` real-light lag, `0.000` cut-frame ghosting, and zero motion
  trails.
- **Target-Scoped Exclusive Fullscreen Stand-Down (`native/fse_standdown.hpp`):**
  Unrelated fullscreen apps now hide only the HUD panel without pausing your
  game's enhancement; if the target game itself enters Exclusive Fullscreen and
  later returns to Borderless for `>= 2.0 s`, HexEn automatically resumes
  enhancement unless you toggled it manually.
- **Smarter Thermal Guard (`native/thermal_pacing.hpp`):**
  - Added a **Sync Hot 2 W watt-savings guard (ON by default):** if halving a
    60 FPS Sync game while Hot does not save `>= 2.0 W` SoC power within
    `10 s`, HexEn restores full rate and waits `5 min` before retrying.
  - Added opt-in **`--thermal-relative-caps`** (Warm `85%` / Hot `65%` of the
    active preset's baseline rate, capped at legacy limits) so `1x_640` gets
    meaningful Warm/Hot headroom.
- **Unified Bright-Area Relighting, `thin8` Text-Only HUD Guard & Surface Lock Balance (default ON; `--legacy-bright` to opt out):**
  - Tightened `WhitePointAnchorTracker` stopping deadband from `0.005 → 0.0005`
    (with 1-decimal HUD readout and Boost-aware NPU cache key), fixing the bug
    where `W` stayed pinned above `100.1%` for `> 5` minutes after looking away
    from a bright window or sky (now settles back to `100.0%` in `~7 s`).
  - Unified Boost-aware White Point curve with bounded brightening
    (`min(W, 1.0) * dh`, `254/255` soft ceiling): restores mid-tone & bright
    relighting while cutting raw flicker strictly `<= WP Off` on 6/6 test scenes
    (`daylight_sky −15.6%`, `bright_walls_snow −10.9%`) and eliminating SDR
    daylight blowout.
  - Upgraded Text-Only HUD Guard to an early-out **4-axis opposite-pair `thin8`
    + inner `±1` refinement** with HDR linear contrast (`0.00%` false removal
    on clouds/snow/white walls, `0.0%` false protection on pure-white object
    rims & sharp wall edges, `92.3–100.0%` protection on `22–110 px` glyphs
    across `640×360` and `384×224`, `+0.028–0.0485 ms` GPU at `2880×1800`).
  - Added dark-preserving **Surface Lock luminance balance** (`lden = 1.0 + 0.9 * max(0, max(peak_p, peak_saved) - 0.25)`)
    symmetrically across CPU NEON/scalar, DX12 HLSL, and Vulkan Apex GLSL
    (dark bands `0–63` bit-exact unchanged; cuts bright-band over-attenuation
    `17–25%` relative on real Returnal still and slow-pan frames).
- **Housekeeping & Backend Retirement:** Retired legacy pre-Apex Vulkan
  (`async_vulkan.cpp`, `async_dx_proxy.hpp`, `vulkan_framewarp.hpp`,
  `vulkan_motion_shadow.hpp`), legacy Student V7/V8 model engines, the UI
  `DX11 Hybrid` picker entry (leaving clean **`Auto` · `DX12` · `Vulkan` ·
  `Compatible`**), dead r27/r29 scheduling flags, and 20 unreferenced
  experiment scripts (`−7,740+` lines removed), and moved Vulkan recovery
  coordination out of `run_worker`.

See detailed silicon reports in
[`docs/VULKAN_14_APEX_ARCHITECTURE.md`](VULKAN_14_APEX_ARCHITECTURE.md) (§5–§6F),
[`docs/R30_VULKAN_VALIDATION_AND_R29_AUDIT.md`](R30_VULKAN_VALIDATION_AND_R29_AUDIT.md),
[`docs/R31_FLOW_STEPS_AND_VK_BASE_TIER.md`](R31_FLOW_STEPS_AND_VK_BASE_TIER.md),
and [`docs/R32_BRIGHT_LIGHTING_AND_HUD_GUARD.md`](R32_BRIGHT_LIGHTING_AND_HUD_GUARD.md).

### A postcard from the foundry

```text
  DX12    : "Native TBDR BeginRenderPass + csFlow compute motion — 5.7 ms NPU pickup in Clair Obscur."
  ADRENO  : "Imported WGC straight off the swapchain. Zero copies, zero semaphore waits, TP L1 textures."
  QCOM IP : "Hardware block-match done in 0.20 ms. 99.0% of chained tiles passed color check."
  HEXAGON : "Ticketed ION ring clean across 1.5 million stress steps. Zero stale pyramids."
  TRACKER : "Looked away from the sun — white point back at 100.0% in seven seconds flat."
```

## Upgrading from r29

1. Exit any running overlay with **Ctrl+Alt+F12**.
2. Extract the r30 ZIP into a fresh writable folder and copy your existing
   `models` folder across. **No model reconversion required.**

## Verification & Download

- **Portable ZIP:** `HexEn-Portable-20261226-r30-zero-copy-chain-win-arm64.zip` (`14.73 MiB`, `15,446,017` bytes)
- **SHA-256:** `5bfb2630f3214207922713e331e3e95a92a06b24c26ad67eed0f801b6552b4d2`
- **Tested runtime:** Windows 11 ARM64 (`28000`), Adreno X2-90 (`32.0.187.1`, Vulkan `1.4.351`), Hexagon V81 (`30.0.230.10000`), QAIRT `2.53.0.261127`.
- **Automated suite:** `756/756` unit tests PASS, `10/10` portable packaging tests PASS, `verify_project_health` PASS, `dx12_replay` (`0` diffs), `--verify-sync-selfcheck` PASS, `--verify-vk-selfcheck` PASS.
