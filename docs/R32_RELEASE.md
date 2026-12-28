# HexEn r32 · Photo Finish

[Download r32 for Windows ARM64](https://github.com/Wildbiftek/HexEn/releases/tag/portable-20261227-r32) · [Keep r31 handy](https://github.com/Wildbiftek/HexEn/releases/tag/portable-20261227-r31)

```text
  ┌──────────────────────────────────────────────────────────────────┐
  │  HEXEN // R32 · PHOTO FINISH          120 Hz LASER TIMING GATE   │
  ├──────────────────────────────────────────────────────────────────┤
  │  VULKAN PACED FIFO (wait=2)  ║ 11.6% ->  0.0% DROPS  (+14.3% FPS)│
  │  REFRESH-PHASE FRAMEWARP     ║  8.31 ->  4.17 ms MIDPOINT ERR    │
  │  QCOM BOX-AREA FOVEATION     ║ -92.4% EDGE SHIMMER  (+0.08 ms)   │
  │  VULKAN SYNC OVERLAP (3x)    ║ +34.4% FRESH/s (57.7/s @ 60 Hz)   │
  │  DX12-INPUT BRIDGE (OPT-IN)  ║  77.7 -> 19.6 ms SYNC AGE95       │
  ├──────────────────────────────────────────────────────────────────┤
  │  VERDICT: DISPLAY-CONFIRMED  ║ ZERO GHOST FRAMES · ALL 3 ENGINES │
  └──────────────────────────────────────────────────────────────────┘
```

**Calling a race by the pit-lane radio is easy. Calling it at the finish-line
laser is where myths die.**

For **r32 · Photo Finish**, we stopped trusting `vkQueuePresentKHR == VK_SUCCESS`
at face value. We wired **PresentMon ETW display confirmation**, **calibrated
CPU/GPU stage timestamps (`--trace-lifecycle`)**, and a **unified SoC governor**
straight into the live *Clair Obscur: Expedition 33* pipeline — and caught two
invisible bottlenecks red-handed:

1. **The Ghost-Drop Leak:** Under heavy 3D load on Adreno X2-90 (`32.0.187.1`),
   two Vulkan draws frequently drain back-to-back inside the same 120 Hz
   vblank, and `FIFO_LATEST_READY` was silently dropping **11.6–37.0%** of
   completed frames before they ever touched the panel. Switching Vulkan's
   default to **Paced FIFO (`present_wait2` depth 2)** — matching DX12's exact
   `SetMaximumFrameLatency(2)` + `Present1(1)` contract — wiped steady-state
   drops to **0.0%**, lifted Pure Vulkan confirmed FPS **+14.3%** (matching
   DX12 Overlap), raised *Clair Obscur* game FPS to the fastest mark on the
   grid, and cut energy per confirmed frame **−13.3%**.
2. **The Node-0 Proxy Serial Spike:** Calibrated stage tracing pinned **66.4 ms**
   p95 of Vulkan Sync's 77.7 ms tail squarely onto WDDM Node-0 compute
   serialization (`fam1` queuing behind the game). Our new opt-in
   **`--vk-dx12-input`** bridge routes only the proxy pass to DX12 Node 1 while
   keeping **Pure Vulkan 100% untouched by default** (and cleanly isolated for
   future Android & Linux builds).

---

## 1. Vulkan Paced FIFO (`fifo_wait2`) — Zero-Drop Display Confirmation (`fbbc04a`)

- **New Vulkan Default:** **`VK_PRESENT_MODE_FIFO_KHR` + `vkWaitForPresent2KHR`
  depth 2** (`--vk-present-mode fifo_wait2`, with `fifo_latest | fifo |
  fifo_wait2 | fifo_wait1` selectable via CLI).
- **Live *Clair Obscur* AC (`2880×1800` HDR, 120 Hz, mirrored 25 s/arm, `22/22`
  arms `[VALID]` with PresentMon):**
  - **Pure Vulkan Async `1x_640`:** steady drops **`11.6% → 0.0%`** (`65 → 1`
    total), confirmed displayed FPS **`20.54 → 23.47 FPS` (`+14.3%`**, beating
    DX12 Overlap's `23.37 FPS`), Game FPS **`22.55 → 22.90`** (fastest of all
    arms), confirmed display gap p95 **`100.0 → 96.0 ms`**, energy per
    confirmed display **`2.491 → 2.159 J/disp` (`−13.3%`)**.
  - **Pure Vulkan Sync `1x_384`:** drops cut from `14/37` to **`0/0` (`0.0%`)**.
- **Contended 60 FPS HDR (`2880×1800`, background 3D load):**
  - Async `1x_640`: drops **`97/262 (37.0%) → 0/211 (0.0%)`**, confirmed FPS
    **`+22.5%`**, `age50/95` **`97.9/177.1 → 85.4/161.9 ms` (`−12.5 / −15.2 ms`)**.
  - Sync `1x_384`: drops **`22/222 (9.9%) → 0/183 (0.0%)`**, `age95` `50.9 → 50.4 ms`.

---

## 2. Refresh-Phase Framewarp & Vulkan Visual / Throughput Upgrades

- **Refresh-Phase-Aware Vulkan Framewarp (`5873218`, opt-in `--vk-framewarp`):**
  - `VkSlipPacer` now snaps midpoint fills to DWM vblank phase `v_mid`
    (strictly `>= v_real + 0.5 ms`) with pre-acquire abort (`Veto::Phase`) so
    late fills never acquire a swapchain image or displace a real frame.
  - **PresentMon-verified on 30 FPS HDR panning (`2048×1280`):** `1x_640`
    confirmed FPS **`49.85 → 52.03`**, even frame pairs **`200/14 → 226/8`**,
    midpoint p95 error **`8.31 → 4.17 ms` (`−50%`)**, **`0`** displaced real
    frames, **`0.402 J/disp` (`−41.7%` vs OFF)**.
- **Framewarp + 2× Async Foveation (`8d7daa2`, opt-in `--vk-framewarp-foveate`):**
  - Unlocks Vulkan Framewarp alongside 2× Async foveation (pass-2 output grid
    stays uniform; bit-identical to uniform replay, `−99.0%` E2E MAE) and fixes
    `VkSlipPacer` `Veto::Budget` latch recovery (`2x_512_640` balanced confirmed
    **`30.02 → 40.18 FPS`** on 30 FPS HDR panning).
- **Hardware QCOM Box-Area Foveated Input (`85b0e6a`, opt-in `--foveate-area`):**
  - `VUID-06990`-compliant subgroup-uniform `textureBoxFilterQCOM` per-cell
    area filter with dynamic `maxBoxFilterBlockSize` sub-box splitting.
  - **Synthetic slow-pan:** cuts foveated peripheral edge shimmer **`−92.4%`**
    with protected center unchanged and **`+0.079–0.093 ms`** GPU time.
- **3-Slot Overlapped Vulkan Sync (`f77a2a3`, opt-in `--vk-sync-overlap`):**
  - Ticketed ION ring overlap inside Vulkan Matched Sync: **`+34.4%` fresh/s**
    (`57.70/s`, `age95 −3.06 ms`) on unloaded 60 FPS HDR `2x_320_384`, and
    **`+3.4%` fresh/s / `−3.7 ms` age95** (`0` regressions) in live *Clair Obscur*.
- **Opt-In DX12 Compute Proxy → Vulkan Draw (`a0bc246`, `--vk-dx12-input off|auto|on`, default `off`):**
  - Behind a platform-neutral `vk_input_producer.hpp` interface so Pure Vulkan
    stays default and cross-platform clean.
  - **Live *Clair Obscur* AC with `FIFO`:** Async `1x_640` hits **`20.64 fresh/s`**
    (`age95 86.0 ms`, **`2.140 J/disp`**, `49.5 W`, `0.0%` drops, `22.59` game
    FPS — matching/beating DX12 Overlap's `20.05/s`, `89.6 ms`, `2.156 J/disp`,
    `50.4 W`); Sync `1x_384` cuts confirmed on-screen age p95 **`−70.5 ms`**
    (`162.3 → 91.8 ms`, internal `age95 21.2 ms`).

---

## 3. Smarter Governors, Honest Defaults & Console Telemetry

- **FPS-Aware Automatic Quality (`4949231`):** Scales Async step-down / step-up
  thresholds by median captured game frame interval (`1x_640` now holds at
  27–30 FPS instead of dropping, `0` oscillation across 30/40/45 FPS, 60 FPS
  unchanged).
- **Vulkan Sync Driver Self-Check Cache & Cascade (`b27f7f9`):** Persists
  one-time `--verify-vk-sync` pass/fail per driver + build + NPU for
  `--auto-vk-sync`, and fixes explicit Vulkan Sync fault fallback to cascade
  **`Vulkan Sync → DX12 Sync → CPU Sync`** instead of dropping straight to CPU.
- **Honest Thermal Guard Audit (`b839637`, `d59755a`):**
  - Added rolling-median 2 W watt-savings guard (`MedianWattSavingsGuard`) to
    both Sync and Async Hot caps (rejecting single-sample sensor noise).
  - Mirrored 30 s *Clair Obscur* Hot AC runs (`~52 W`) showed relative Async
    caps saved only **`+0.29 W` (DX12) / `+0.25 W` (Vulkan)** (`< 2.0 W`) while
    adding `+16.6 ms` DX12 `age95`, so **`--thermal-relative-caps` reverts to
    default OFF** (flag + median guard retained).
  - Replaced earlier 12 s single-order foveation numbers with repeated 30 s
    mirrored ABBA results (`2x_512_640` DX12 `balanced`: `−21.7 / −14.4 ms`
    age50/95, `−1.0 W`; explicitly noted Async foveation applies to 2× presets).
- **Unified SoC Governor, Pipeline Readout & Telemetry (`1ce095b`, `75702b6`, `8721766`):**
  - Cross-governor priority arbiter (`native/soc_governor.hpp`), compact live
    `CAPTURE -> HEXAGON -> ADRENO -> DISPLAY` pipeline telemetry in the Modern
    Dashboard, `--trace-lifecycle` stage tracer, PresentMon `VALID/INCONCLUSIVE/FAILED`
    gates (`scripts/display_confirm.py`), and the per-path
    [r32 Memory-Traffic Ledger](MEMORY_TRAFFIC_LEDGER_R32.md).

---

## Verified Build & Test Gate

- **Binaries:** Prebuilt MIT ARM64 `HexEn.exe`, `bin/universal_hexagon_overlay.exe`, and `bin/teacher_v35_unified_bench.exe`.
- **Defaults preserved:** `Auto → DX12 Overlap`, default preset `1x_640`, Pure Vulkan (`--vk-dx12-input=off`) whenever Vulkan is selected.
- **Parity self-checks (all 4 PASS):** `--verify-sync-selfcheck`, `--verify-sync-sdr`, `--verify-vk-selfcheck`, `--verify-vk-sync` (`present=FIFO(wait=2)`, `0` ION diffs, `0` slot collisions across HDR, SDR, Foveated, Foveated Area, Split4, and Multi-Slot Overlap).
- **Unit suite & project health:** `770` unit tests PASS + `scripts.verify_project_health` ALL PASS (zero bundled NVIDIA weights, zero personal paths).
- **Compatibility:** Existing `models/` bundles from r14–r31 drop straight in with **no reconversion required**. See [docs/R32_LIVE_AC_VALIDATION.md](R32_LIVE_AC_VALIDATION.md) and [docs/GPU_PARITY_AND_VK_SYNC_AC.md](GPU_PARITY_AND_VK_SYNC_AC.md) for complete tables.
