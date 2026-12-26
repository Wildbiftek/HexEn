# HexEn Grand Prix r30 · Zero-Copy Chain

*(Release Candidate Notes — update the download tag link and SHA-256 below once tagged and published on GitHub.)*

[Keep r29 handy](https://github.com/Wildbiftek/HexEn/releases/tag/portable-20261225-r29)

```text
  +----------------------------------------------------------+
  |  P1   ZERO-COPY CHAIN                      LAP   30/30   |
  |                                                          |
  |     VULKAN DIRECT WGC + ION   ->  100% SEM SKIP, 0 ERR   |
  |     QCOM v1 MOTION CHAIN      ->  0.20 ms GPU, 96.6% OK  |
  |     ELAPSED-TIME ANTIFLICKER  ->  -79.1% SHIMMER         |
  |                                                          |
  |     BONUS AWARDED        LOCKED ON THROUGH EVERY TURN    |
  +----------------------------------------------------------+
```

**“Wait — did Vulkan just import WGC directly without copying 41 MiB, AND chain hardware block-match vectors straight into the flow shader in 0.20 ms?”**

**“And did the overlay stop getting confused when another app goes fullscreen?”**

**“Welcome to Zero-Copy Chain.”**

**r30 Zero-Copy Chain** hardens the entire **Vulkan 1.4 Apex** stack for daily
play, adds **hardware-accelerated frame-to-frame motion chaining and GPU
catch-up** on Adreno (`VK_QCOM_image_processing` v1), introduces an opt-in
**elapsed-time anti-flicker filter (`-79.1%` shimmer)** for DX12 and Vulkan,
enables automatic **Matched Sync driver self-checks** by default, scopes
**Exclusive Fullscreen stand-down** strictly to the target game with 2-second
auto-resume, and fixes two subtle r29 bugs (**stale `384×224` motion-pyramid
cache reuse** and **White Point Auto sticking above `100.1%`** after looking at
a bright sky).

*(DX12 Overlap remains the `Auto` default renderer and Preset B `1x_640` Async
remains the default preset; all new motion, anti-flicker, base-tier, and
bright-lighting features ship cleanly behind opt-in flags.)*

---

## Rock-solid Vulkan 1.4 Apex · Zero-Copy WGC, Ticketed ION Ring & Self-Healing Recovery

- **Zero-Copy Direct WGC Import (Vulkan Apex):** Ported direct
  `VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT` capture import, automatic
  3-buffer WGC pool sizing, bounded fence-tracked lease retirement, and
  capture-semaphore elision (`captureFenceD3D >= captureSeq`) straight into
  `native/vulkan_apex.cpp` — eliminating the `41.5 MiB` `2880×1800` HDR WDDM
  Node-0 staging copy.
  - **Bit-exact parity (`2880×1800` HDR & SDR, crop `64,40`):** `maxOutErr = 0.000000`, `maxPrxErr = 0.000000`, `0 / 12,091,392` ION input diffs, `0 / 1,511,424` Hexagon V81 output diffs.
  - **Heavy GPU Contention ABBA (`dx12-gfx` `75%` duty, `2880×1800` HDR, unlocked AC):** Skipped **`100%` (`313/313`)** capture semaphores (`0` faults), matched DX12 fresh delivery (`6.29` vs `6.40/s`), and **beat DX12** on correction age (`p50 189.0` vs `207.3 ms [−18.4 ms]`; `p95 350.7` vs `358.5 ms [−7.8 ms]`) and reused frames (`−10.5%`).
- **Ticketed ION Ring Ownership (`native/vk_ion_ring.hpp`):** Eliminated two
  race conditions where late GPU writes could overlap Hexagon V81 reads or
  orphan ION slots in state 2. Verified across **1,500,000** randomized stress
  steps (`0` dual owners, `0` RW overlaps, `0` orphans, `all_free = 1`).
- **Non-Freezing Vulkan Recovery (`native/vk_recovery.hpp`):** Replaced hard
  `250 ms` fence throws with `100 ms` short-step waiting (hides overlay at
  `250 ms`, faults only at `2000 ms` or `VK_ERROR_DEVICE_LOST`), bounded
  present rebuilds (`3` in `60 s`), and independent fallback cascade
  **`Vulkan → DX12 Overlap → DX11`** with automatic timed retries (never
  consuming DX12 retries). Verified via `--inject-vk-fault` (`timeout`,
  `device_lost`, `present_fail`) and `--verify-vk-recovery`.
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
- **CLI Launcher Fix:** `--presentation vulkan` and `--no-sync-selfcheck` now
  work directly through `scripts.run_universal_overlay` (`HexEn.ps1`).

---

## Locked on through every turn · QCOM v1 Short-Step Motion Chain & GPU Catch-Up

- **Stale Reference Pyramid Fix (ON by default):** `LocalMotion::build_pyramid`
  now keys its reference cache on `ready_seq` (instead of buffer address +
  33 samples that collapsed to column `x=0` at `384×224`) and clears temporal
  coarse / multilayer hold state on flush/shutdown (`0.000000` max diff vs
  fresh buffers).
- **Frame-to-Frame Short Steps & Backward Chain (`--flow-steps=record|cpu|gpu`, opt-in on Vulkan):**
  Uses Adreno hardware `textureBlockMatchSADQCOM` (`VK_QCOM_image_processing`
  v1, standalone `native/vk_flow_steps.hpp` with zero Windows/D3D types, plus
  bit-exact integer NEON CPU fallback in `native/flow_steps.hpp`) to track
  every captured frame in order and offer the chained displacement to the
  existing long matcher.
  - **Held-out 18-scene accuracy (`tests/motion_chain_accuracy.cpp`):** Core-16 lost frames dropped from **`68.1% → 0.0%`** at `640×360` and **`92.9% → 1.0%`** at `384×224` (`100.0%` switch-on for `>= 3%` moving objects, `0.0%` false triggers on grain/blinking icons/slow lighting).
  - **Live *Clair Obscur: Expedition 33* AC validation (`2880×1800` HDR, `1x_640`, Vulkan 1.4):** **`88.2–91.1%`** step tile accept rate, **`95.2–96.6%`** chain color-check pass rate, **`0.196–0.207 ms`** p50 GPU (`0.223–0.227 ms` p95), and **`+0.000 ms`** NPU start delay.
- **Measured GPU Catch-Up (`--flow-catchup`, opt-in on Vulkan):** Searches `±2`
  cells around `0..2` newest short steps inside `vk_apex_flow.comp`
  (`+0.028 ms` GPU).
  - **Generated scenes:** Object tile lock up to `24` cells rose from **`0.0% → 100.0%`** on both `640×360` and `384×224` (`0` still/HUD/cut regressions).
  - **Live *Clair Obscur* 97 s session:** Rescued **`88,240`** tiles, nearly doubled moved tiles (`16.1% → 30.0%`), and slashed gave-up tiles **`−25.7 pts` (`81.7% → 56.0%`)** with visibly tighter lighting lock on moving characters.

---

## Calmer image, smarter pit-wall guards & bright-area recovery

- **Elapsed-Time Anti-Flicker Filter (`--gpu-antiflicker`, opt-in for DX12 & Vulkan):**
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
- **White Point Tracker Recovery Fix (ON by default) & Opt-In Bright-Lighting Preview (`--no-legacy-bright`):**
  - Tightened `WhitePointAnchorTracker` stopping deadband from `0.005 → 0.0005`
    (with 1-decimal HUD readout and Boost-aware NPU cache key), fixing the bug
    where `W` stayed pinned above `100.1%` for `> 5` minutes after looking away
    from a bright window or sky (now settles back to `100.0%` in `~7 s`).
  - Added opt-in **`--no-legacy-bright`** previewing the continuous Boost-aware
    White Point curve and the updated thin-stroke + HDR linear-contrast
    text-only HUD Guard (`0.00%` false removal on clouds/snow/white walls,
    `<= 1%` false protection on sunlit skin edges, `96.3–100.0%` HDR `1.0×`
    text protection over `0.60×` clouds, `+0.020–0.038 ms` GPU). Kept opt-in
    while SDR highlight clipping/flicker under bright skies is refined.

See detailed silicon reports in
[`docs/R30_VULKAN_VALIDATION_AND_R29_AUDIT.md`](R30_VULKAN_VALIDATION_AND_R29_AUDIT.md),
[`docs/R31_FLOW_STEPS_AND_VK_BASE_TIER.md`](R31_FLOW_STEPS_AND_VK_BASE_TIER.md),
and [`docs/R32_BRIGHT_LIGHTING_AND_HUD_GUARD.md`](R32_BRIGHT_LIGHTING_AND_HUD_GUARD.md).

### A postcard from the foundry

```text
  ADRENO  : "Imported WGC straight off the swapchain. Zero copies, zero semaphore waits."
  QCOM IP : "Hardware block-match done in 0.20 ms. 96.6% of chained tiles passed color check."
  HEXAGON : "Ticketed ION ring clean across 1.5 million stress steps. Zero stale pyramids."
  TRACKER : "Looked away from the sun — white point back at 100.0% in seven seconds flat."
```

## Upgrading from r29

1. Exit any running overlay with **Ctrl+Alt+F12**.
2. Extract the r30 ZIP into a fresh writable folder and copy your existing
   `models` folder across. **No model reconversion required.**
