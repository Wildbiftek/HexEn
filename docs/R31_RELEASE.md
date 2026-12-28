# HexEn Grand Prix r31 · Full-Grid Parity

[Download r31 for Windows ARM64](https://github.com/Wildbiftek/HexEn/releases/tag/portable-20261227-r31) · [Keep r30 handy](https://github.com/Wildbiftek/HexEn/releases/tag/portable-20261226-r30)

```text
  +----------------------------------------------------------+
  |  P1   FULL-GRID PARITY                     LAP   31/31   |
  |                                                          |
  |     GPU FOVEATION + X-RAY     ->  -22 ms DX12 AGE (ABBA) |
  |     VULKAN 1.4 MATCHED SYNC   ->  57.0 FRESH/s (HDR/SDR) |
  |     TIER-1 CONTENTION GATE    ->  -24.5 ms AGE IN GAME   |
  |     SYNC OVERLAP DEFAULT ON   ->  +22.1% FRESH, -17 ms   |
  |     UNIFIED MODERN DASHBOARD  ->  ZERO LEGACY SUBMENUS   |
  |                                                          |
  |     BONUS AWARDED          EVERY FEATURE ON EVERY GEAR   |
  +----------------------------------------------------------+
```

**“Wait — did GPU Foveation, Neural X-Ray, Automatic Quality, Neural History,
Split View, Look Presets, AND SDR just unlock across DX12 Overlap, DX12 Matched
Sync, and Vulkan 1.4 Apex simultaneously — without a single fallback to CPU?”**

**“And did Vulkan's new 40 FPS harmonic contention gate just slash 24.5 ms of
correction age in *Clair Obscur* while gaining +17.4% FPS under 100% 3D load,
ALL controlled from one sleek unified Modern Dashboard?”**

**“Lights out. Welcome to Full-Grid Parity.”**

**r31 Full-Grid Parity** closes the gap between every renderer and every
control in the cockpit — **17 commits** of pure GPU feature parity, Vulkan 1.4
Matched Sync, real-time Look Presets, a unified Modern Dashboard, and three
AC-proven default-ON promotions:

---

## 1. Full GPU Feature Parity — DX12 Overlap, DX12 Matched Sync & Vulkan 1.4 Apex

- **Vulkan 1.4 Apex Matched Sync (`cd21bf4`, `ef20cc1`, `228e11a`):**
  - Full zero-lag Sync directly on Vulkan 1.4 Apex across **HDR FP16**, **SDR
    BGRA8**, and **GPU Foveation** (`--verify-vk-sync` verified within 1 FP16
    ULP / 1/255 LSB and `0` ION U16 diffs).
  - **60 FPS AC (`2880×1800`):** **`57.0 fresh/s`** (`Age95 16.6 ms`, `Gap95
    19.2 ms`) on `1x_384` HDR (`+15.5%` vs pre-overlap DX12), **`56.9 fresh/s`**
    on Foveated `1x_512→448`, and **`56.9 fresh/s`** on SDR `1x_384`.
  - Added opt-in **`--auto-vk-sync`** (default OFF) with verified whitelist /
    cached `--verify-vk-sync` gating and seamless **`Vulkan Sync → DX12 Sync →
    CPU Sync`** fault cascade (verified live with `--inject-vk-fault
    device_lost:1:30`: `vk=30 → dx12=499, dx11=0`, zero freezes).
  - Live *Clair Obscur: Expedition 33* ABBA (`19 W` GPU) showed DX12 Matched
    Sync's Node-1 async compute proxy keeps `Age95 14.5 ms` vs Vulkan's
    `67.6 ms` on shared Node 0, so **DX12 Matched Sync stays the `Auto + Sync`
    default** while Vulkan Matched Sync is one click away for lighter 60 FPS
    titles.
  - Wired bit-exact GPU→Hexagon ION Lift into Vulkan Sync behind opt-in
    **`--vk-sync-ion-lift`** (default OFF after AC ABBA revealed `+3.0 ms`
    idle-clock Adreno DCVS serial `map` overhead vs `-0.3 ms` CPU pack; Async
    ION Lift remains default ON).
- **GPU Foveation on All 3 GPU Paths (`9de930d`):**
  - Hardware GPU foveated warp on **DX12 Overlap**, **DX12 Matched Sync**, and
    **Vulkan 1.4 Apex** (`--foveate off|balanced|step`).
  - **Live *Clair Obscur* Async (`2x_512_640 → 2x_384_640`):** Subsequent 30 s
    mirrored ABBA validation in r32 (`docs/GPU_PARITY_AND_VK_SYNC_AC.md`)
    confirmed **`−21.7 / −14.4 ms`** Age50/95 on DX12 Overlap (`−1.0 W` SoC);
    the earlier 12 s single-order r31 `−41.1 ms` Vulkan Async figure did **not**
    reproduce under repeated 30 s ABBA (`94.0/131.8 → 94.5/137.1 ms`) and is
    withdrawn pending a 6-block `fifo_wait2` retest (`r33_foveate_retest`).
- **DX12 Matched Sync Parity & Borderless Auto-Lock (`9b9add0`, `32cfd0a`):**
  - **Borderless Auto-Lock** automatically locks eligible borderless game
    windows into GPU output without manual window picking.
  - **DX12 Matched Sync** now runs **Neural History**, **Image Tuning**,
    **Split View (modes 1–4)**, and **SDR (BGRA8, default ON)** directly on the
    GPU without dropping to CPU Sync.
- **GPU Neural X-Ray (`a3e491e`) & Automatic Quality (`87f6183`):**
  - Real-time **Neural X-Ray** (`Delta` 4× relighting and `AO-Bounce Heatmap`,
    `Ctrl+Alt+D` / `--xray delta|heatmap`) runs natively inside both DX12 and
    Vulkan shaders.
  - **Automatic Quality** (`--auto-preset`) now operates natively on DX12 and
    Vulkan with GPU preset hysteresis.
- **Live Look Presets & Tone / Structure Conditioning (`d1f20b6`, `a3100d0`):**
  - One-click **Look Presets** (`Standard` · `Natural` · `Cinematic`, inspired
    by the `wilsjo2` OptiScaler fork) plus live **Tone** and **Structure**
    conditioning sliders and new CLI flags (`--look-preset`, `--foveate`,
    `--neural-history`).

---

## 2. Three AC-Proven Default-ON Promotions (Every One Keeps `--no-*` Opt-Out)

1. **`--sync-overlap` → Default ON (`f98dd47`, opt-out `--no-sync-overlap`):**
   - Pipelined WGC capture + Hexagon V81 execution in Matched Sync (`2x_320_384`
     mirrored `sync_duel` on AC): **`+22.1%` fresh/s** (`54.23/s`), **`−16.6 ms`**
     p95 age, **`−17.2%`** gap RMS, bit-exact 1:1 frames.
2. **`--thermal-relative-caps` → Default ON (`97fdb5a`, opt-out `--no-thermal-relative-caps`):**
   - Scales Async Warm (`85%`) and Hot (`65%`) NPU caps relative to the active
     preset's real baseline NPU latency (clamped `<= 60 / 45 Hz`), making
     Thermal Guard genuinely effective on the default `1x_640` preset (`39.5 /
     30.2 Hz`) with `0.00 ms` overhead while Cool.
3. **`--vk-adaptive-contention` → Default ON for Vulkan (`09e3a66`, opt-out `--no-vk-adaptive-contention`):**
   - Upgraded with a **`>= 40 FPS` harmonic frame-interval (`dt_ms` EWMA) Tier-2
     gate** (eliminating Jensen's-inequality FPS overestimation on bursty WGC
     arrivals). Sub-40 FPS titles stay strictly at Tier-1 (Oryon CPU NEON
     ION-lift offload + Split Early-Proxy); `>= 40 FPS` titles unlock Tier-2
     dynamic single-submit under saturation.
   - **Mode-8 unloaded (`unlocked, AC`):** `0` false triggers (`T574/0/0 P0`),
     `99.8%` ION lift.
   - **Mode-8 heavy 100% 3D contention ABBA (`unlocked, AC`):** DispFPS `30.73
     → 36.09` (**`+17.4%`**), Fresh/s `20.66 → 24.54` (**`+18.8%`**), Gap95
     `93.66 → 74.22 ms` (**`−19.4 ms`**), Age95 `184.12 → 173.96 ms`
     (**`−10.2 ms`**), Rival `100.0%` retained.
   - **Live *Clair Obscur: Expedition 33* ABBA (`2880×1800` HDR, ~27 FPS,
     `unlocked, AC`):** Blocked all `853` Tier-2 escalations (`T2 = 0`),
     boosting DispFPS `26.41 → 26.88` (`+1.8%`) and Fresh/s `22.35 → 23.05/s`
     (`+3.1%`), while slashing **Age95 `136.4 → 111.9 ms` (`−24.5 ms`)** and
     **Gap95 `61.6 → 51.2 ms` (`−10.4 ms`)**!

---

## 3. Unified Modern Dashboard & Vulkan Framewarp Fix

- **Modern Dashboard UI Overhaul (`181ae23`):**
  - Folded every remaining Classic submenu natively into the Modern Dashboard
    (`Image: Tuning | HDR & Guards`, `Quality: Grids & History | Foveation`,
    `System: Backend | Capture & Timing`, `Diagnostics: Overview | Inspection`)
    and fixed the White Point Auto `10.0% → 100.0%` readout bug.
- **Vulkan Framewarp Polish (`467e5df`, opt-in `--vk-framewarp`, default OFF):**
  - Now strictly obeys the user's `Framewarp: Auto` panel/prefs toggle (`0`
    fills with `--no-framewarp`) and surfaces live PowerGate status in the
    dashboard.
  - Fixed a wall-time overrun bug (`now_ms() - fill_submit_ms` previously
    counted waiting for the next real frame, locking fills into cooldown): on a
    `< 40 W` (`20.7 W` SoC) 30 FPS HDR panning card, fills jumped `21 → 259`
    (`0` failures, `0` faults), raising effective display cadence **`28.7 → 50.1
    FPS` (`+74.6%`)**. Above `45 W` SoC (*Clair Obscur* at `55.1 W`), PowerGate
    cleanly holds at `0` fills with zero overhead.

---

## Verified Build & Test Gate

- **Binaries:** Prebuilt MIT ARM64 `HexEn.exe`, `bin/universal_hexagon_overlay.exe`, and `bin/teacher_v35_unified_bench.exe`.
- **Parity self-checks (all 4 PASS):** `--verify-sync-selfcheck` (`worst_rms=0.000406`), `--verify-sync-sdr` (`worst_max=0.003922`), `--verify-vk-selfcheck` (`0` HDR/SDR/degraded/ION errors), `--verify-vk-sync` (`0` ION U16 diffs across HDR/SDR/Foveated `512→448`).
- **Unit suite & project health:** `760` unit tests PASS + `scripts.verify_project_health` ALL PASS (zero bundled NVIDIA weights, zero personal paths).
- **Compatibility:** Existing `models/` bundles from r14–r30 drop straight in with **no reconversion required**. See [docs/R31_PROMOTIONS_AND_GATES.md](R31_PROMOTIONS_AND_GATES.md) and [docs/GPU_PARITY_AND_VK_SYNC_AC.md](GPU_PARITY_AND_VK_SYNC_AC.md) for full tables.
