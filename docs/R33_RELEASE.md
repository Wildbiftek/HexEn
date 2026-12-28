# HexEn r33 · Zero Drift

[Download r33 for Windows ARM64](https://github.com/Wildbiftek/HexEn/releases/tag/portable-20261228-r33) · [Keep r32 handy](https://github.com/Wildbiftek/HexEn/releases/tag/portable-20261227-r32)

```text
  // HEXEN R33 · ZERO DRIFT              [CALIBRATED: 0.01 us | 162 LIVE ARMS]
  ────────────────────────────────────────────────────────────────────────────
   ASYNC 1x_640  [auto]  ███████████░  -43.3 ms AGE95  |  +3.11 FRESH/s | 0 FAULTS
   SYNC  1x_384  [auto]  ████████████  -52.8 ms AGE95  | -32.0 ms GAP95 | 0 FAULTS
   FOVEATE AREA  [ ON ]  ████████████  -92.4% SHIMMER  |  +0.08 ms GPU  | 0 SUBGRP*
   VULKAN WSI    [w=2 ]  ████████████   -13.8% DROPS   |   0.01 ms WAIT | 36/36 OK
  ────────────────────────────────────────────────────────────────────────────
   * Portable zero-subgroup SPIR-V fallback verified on --vk-base-tier
```

**Fast telemetry only matters if the clock isn't lying to you.**

In **r33 · Zero Drift**, we tore down every silent assumption behind r32's
Vulkan pipeline, rebuilt our measurement stack from calibrated GPU clocks and
6-block A/A noise floors, and ran **162 live 30-second AC arms** on *Clair
Obscur: Expedition 33* (`2880×1800` HDR) until every gain survived Student-t
95% confidence intervals AND real-world fault injection.

The payoff? Two headline Vulkan defaults now ship **ON out of the box** —
while **Pure Vulkan (`--vk-dx12-input off`)** stays one flag away and
platform-neutral headers keep the door wide open for future Android & Linux
ports:

1. **The Phantom-Load Bug Is Dead:** Previously, `lastDrawServiceMs` timed
   slot reuse (~3 frames late) instead of GPU completion, fooling
   `vk_contention_policy` into seeing heavy GPU load at 24/60/120 FPS idle.
   A new platform-neutral calibrated GPU clock (`native/vk_clock.hpp`, `0.01 µs`
   deviation on Adreno X2-90, with an observed timeline-semaphore fallback)
   dropped idle draw service from `45–94 ms` to **`0.33–0.70 ms`** — Tier 0
   at every refresh rate.
2. **`--vk-dx12-input auto` Promoted to Windows Vulkan Default:** Stays 100%
   Pure Vulkan at light load (`+0.014 ms` / `0` submits), shifts proxy compute
   to WDDM Node 1 under real 3D saturation, falls back inline to Pure Vulkan on
   any init/timeout/device-loss event in **both** Async and Sync (`0` crashes,
   `0` black frames, `0` Vulkan faults), and returns to Pure Vulkan in
   **`372 ms`** when load clears. In 6-block live *Clair Obscur* under shipped
   `fifo_wait2` (**`36/36 VALID, 0 faults, 0 timeouts`**):
   - **Async `1x_640`:** **`−43.3 ms`** `age95`, **`−43.0 ms`** display-confirmed
     `cAge95`, **`+3.11 fresh/s`**, **`−19.5 ms`** NPU pickup, **`−0.45 J/fresh`**,
     and `game_fps` within A/A noise *(trade-off: Async `gap_p95 +6.35 ms` as
     earlier presents meet depth-2 FIFO pacing)*.
   - **Sync `1x_384`:** **`−52.8 ms`** `age95` (`69.8 → 17.9 ms`), **`−21.6 ms`**
     confirmed `cAge95`, **`−32.0 ms`** `gap_p95` (`87.6 → 57.4 ms`),
     **`+1.57`** confirmed displayed FPS, **`−0.17 J/disp`**, zero regressions.
3. **`--foveate-area` Promoted to Default ON (with Portable Non-Subgroup SPIR-V):**
   Device setup now verifies `COMPUTE_BIT`, `VOTE | BALLOT | ARITHMETIC`, and
   `subgroupSize >= 64` (matching the 8×8 workgroup), falling back cleanly to a
   brand-new **zero-subgroup-capability** SPIR-V shader (`vkApexProxyBoxNoSubgroup`
   & `vkApexProxyFallback` emit `[]` subgroup capabilities, verified on
   `--vk-base-tier` at `rms = 0.000325`). Cuts foveated edge shimmer
   **`−92.4%`** (center **`−81.9%`**) for **`+0.078–0.090 ms`** GPU.

---

## 1. Two Promoted Vulkan Defaults (Every One Keeps Clean Opt-Outs)

- **`--vk-dx12-input auto` → Default ON on Windows Vulkan (`8614bd2`, `5bc7181`, `77b011f`):**
  - Opt out to Pure Vulkan anytime with **`--vk-dx12-input off`** (non-Windows
    builds default `off` behind `native/vk_input_producer.hpp`).
  - Hardened with `500 ms` policy dwell, `CopyReadback` lock in `auto`,
    dedicated `compactHostImg` (keeping `compactImg` UBWC/GMEM residency intact
    while inactive), pre-acquire bounded wait (`40 ms` Async / `120 ms` Sync),
    `150 ms` background observer wait, and seamless inline Pure Vulkan fallback
    on init failure, timeout, or DX12 device loss in both Async and Sync
    (`5/5` injected fault cases `worst_rms = 0.000000`, `0` Vulkan faults).
- **`--foveate-area` → Default ON Whenever Foveation Is Active (`b9dd07a`, `800bbb4`):**
  - Opt out with **`--no-foveate-area`**.
  - Backed by full subgroup capability verification + zero-subgroup-capability
    `vkApexProxyBoxNoSubgroup` / `vkApexProxyFallback` shaders.

---

## 2. Calibrated Clocks, Trustworthy Benchmarks & Present-Mode Evidence

- **Calibrated GPU Draw Timing (`f90afe2`, `native/vk_clock.hpp`):**
  - Abstract `HostDomain` (`QueryPerformanceCounter` on Windows,
    `ClockMonotonic` on Linux/Android), 500 ms periodic
    `vkGetCalibratedTimestampsKHR` refresh, and timeline-semaphore completion
    observer fallback — feeding identical numbers to `vk_contention_policy`,
    `frame_lifecycle`, and `VkSlipPacer`.
  - Hardware verified on Adreno X2-90 at 24/60/120 FPS idle: `0.33 / 0.38 / 0.70 ms`
    calibrated (`0.58 / 0.53 / 0.48 ms` fence fallback) — Tier 0 across all
    three rates.
- **Per-Frame PresentMon QPC Join & 6-Block A/A Stats (`3ec264c`, `scripts/bench_stats.py`):**
  - Eliminates silent `0` defaults on missing session keys (`MISSING_SESSION_KEYS`
    hard-fails arms), joins every frame 1:1 from capture to PresentMon display
    (never adding separate p95s), carries real GPU proxy + NPU stage stamps
    (fixing partial timestamp query reads when DX12 input skips Vulkan proxy),
    and grades every metric against paired Student-t 95% CIs and live 6-block
    A/A smallest detectable change (`SDC95`).
- **Independent Async/Sync Present Modes & Fence Fallback (`d07f9c4`):**
  - New `--vk-async-present-mode` and `--vk-sync-present-mode` flags plus a
    Vulkan-native `drawFence` pacing fallback (`fifo_fence2` / `fifo_fence1`,
    tested with `--vk-hide-present-wait`, `0` timeouts across 60/120 FPS).
  - **Live 6-block *Clair Obscur* WSI (`36/36 VALID`):** Confirmed r32's 2-run
    Sync dip was noise (`wait95 = 0.01 ms` even under 100% 3D load). Both Async
    and Sync stay on **`fifo_wait2`**, cutting drops **`14.1% → 0.2%`**
    (Async, `+3.09` displayed FPS, `−0.28 J/disp`) and **`4.6% → 0.07%`**
    (Sync), while preventing `26.7%` drops at 120 FPS light load.

---

## 3. Framewarp Pacing Isolation, Live SoC Governor & Polish

- **Real-Frame `presentId` Isolation & Strict-FIFO Framewarp (`9afcc9d`):**
  - Tracks `lastRealPresentId` / `prevRealPresentId` separately from monotonic
    `presentId` so interleaved Framewarp fills never halve depth-2 pacing or
    stall depth-1 on an optional fill (hardware-verified at depth 1 & depth 2).
  - Tightened `VkSlipPacer` strict-FIFO cutoff (`2.5 ms` next-real margin, zero
    slack past `mid_cutoff`) and updated stale `FIFO_LATEST_READY` comments.
    30 & 60 FPS synthetic PresentMon checks confirmed `0` real-frame latency
    regression (`−0.04 ms` to `+0.06 ms`).
  - `--vk-sync-overlap` confirmed `+17.6%` fresh/s at 60 FPS (`ov = 406`), and
    `WITHIN_NOISE` (no regression, `0%` drops, `+11 ms` directional `gap95`) in
    23 FPS *Clair Obscur* — kept opt-in (default OFF).
- **Unified SoC Governor Connected to Real Consumers (`3c96107`):**
  - Evaluates `soc_governor::arbitrate()` once per frame in `run_worker`,
    populating `thermal_pacing_active`.
  - Async `AutoPresetGovernor` obeys `hold_auto_preset_step_down` (won't
    double-penalize quality when Thermal Guard intentionally slows the NPU);
    Sync **keeps** Hot step-down; Vulkan Framewarp obeys `allow_vk_framewarp_fill`
    (removing the duplicated tier check); Dashboard reads the live decision.
- **Step 7 Fixes & Honest Foveation Retest (`800bbb4`):**
  - Transient-safe `VkSyncSelfCheckPolicy` persists `Pass` and `ParityFail`
    only (never saving exceptions/timeouts permanently; retries with cooldown
    plus idle startup pre-check).
  - Dashboard displays the live active Vulkan present mode (`FIFO_LATEST_READY`,
    `FIFO (wait=0/1/2)`, `FIFO (fence=1/2)`) instead of hardcoded `"Paced FIFO"`.
  - Withdrew r31's un-reproduced `−41.1 ms` Vulkan foveation claim and replaced
    it with the 6-block live `fifo_wait2` result on *Clair Obscur* `2x_512_640`:
    **`−11.4 ms`** `age95` (`149.3 → 136.5 ms`), **`−5.0 ms`** `gap95`,
    **`−5.8 ms`** NPU pickup, and **`−0.47 W`** NPU (`12/12 VALID`).

---

## Verified Build & Test Gate

- **Binaries:** Prebuilt MIT ARM64 `HexEn.exe`, `bin/universal_hexagon_overlay.exe`, and `bin/teacher_v35_unified_bench.exe`.
- **Defaults preserved:** `Auto → DX12 Overlap` (DX12 renderer untouched), default preset `1x_640`, Vulkan Async & Sync `fifo_wait2`, `--vk-sync-overlap` opt-in; Vulkan adds `--vk-dx12-input auto` (Windows) and `--foveate-area` ON by default.
- **Parity self-checks (all 4 PASS):** `--verify-sync-selfcheck`, `--verify-sync-sdr`, `--verify-vk-selfcheck`, `--verify-vk-sync`.
- **Unit suite & project health:** Full `test_display_confirm`, `test_vk_slipstream`, `test_pipeline` + `scripts.verify_project_health` ALL PASS (zero bundled NVIDIA weights, zero personal paths).
- **Compatibility:** Existing `models/` bundles from r14–r32 drop straight in with **no reconversion required**.
