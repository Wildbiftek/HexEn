# HexEn Grand Prix r29 · Vulcan Prism

[Download r29 for Windows ARM64](https://github.com/Wildbiftek/HexEn/releases/tag/portable-20261225-r29) · [Keep r28 handy](https://github.com/Wildbiftek/HexEn/releases/tag/portable-20261224-r28)

```text
  +----------------------------------------------------------+
  |  P1   VULCAN PRISM                         LAP   29/29   |
  |                                                          |
  |     VULKAN 1.4 APEX + ION     ->  -69% STUTTER @ 100%3D  |
  |     ADRENO -> HEXAGON LIFT    ->  0.095-0.403 ms (0 ERR) |
  |     1.5x Q6 CRYSTAL LOUPE     ->  0.95 ms + FIRE & SMOKE |
  |                                                          |
  |     BONUS AWARDED        FORGED IN GMEM & RUBY LIGHT     |
  +----------------------------------------------------------+
```

**“Wait — did Adreno just hand a quantized tensor straight into Hexagon’s ION ring without waking the CPU?”**

**“And did the Loupe just catch fire when it unfolded?”**

**“Welcome to Vulcan Prism.”**

**r29 Vulcan Prism** brings two landmark leaps together in one release: a
console-grade **Vulkan 1.4 Apex** backend with **zero-copy Adreno X2-90 →
Hexagon V81 ION lift** wired straight into the shipping overlay and HUD, and a
top-to-bottom **cursed-crystal HUD & precision optical Loupe** overhaul — with
a carved 3D ruby X emblem, a **1.5× larger** default Q6 crystal Loupe with
smooth emerald-cut prism bevels, procedural IQ-Simplex fire/spark unfold and
billowing smoke fold VFX, **Snapdragon X (V73)** Preview tuning, and full
**Exclusive Fullscreen auto-stand-down** with tray alerts.

## Console silicon unlocked · Vulkan 1.4 Apex + Zero-Copy ION Lift

Select **System → Graphics backend → Vulkan** (or `--presentation vulkan`) to
shift HexEn onto the rebuilt **Vulkan 1.4 Apex** engine (`vulkan-1.dll` loaded
dynamically — zero Vulkan SDK or static link dependency required).
*(DX12 Overlap remains the `Auto` default pending full live-game Mode-8 sign-off.)*

- **8-pillar Adreno X2-90 console architecture:** `VK_KHR_dynamic_rendering`,
  `VK_KHR_push_descriptor` (**~6× lower CPU submit**, `0.256 → 0.041 ms`),
  single-pass hardware `textureBoxFilterQCOM` area-averaged proxy
  (`0.172 ms` HDR / `0.094 ms` SDR at `1x_640`), **15.625 MiB on-chip GMEM**
  residency (`VK_QCOM_tile_memory_heap`), zero-staging `vkCopyMemoryToImage`,
  `VK_KHR_present_mode_fifo_latest_ready`, and `VK_EXT_full_screen_exclusive`
  disallow.
- **Zero-Copy Adreno → Hexagon V81 ION Lift (`vk_apex_ion_lift.comp`):**
  Imports Hexagon's 3-slot FastRPC Heap 25 ION ring via
  `VK_EXT_external_memory_host` and fuses white-point scaling, conditioning,
  the `16×32` FP16 lift GEMM, and `UFIXED_POINT_16` quantization straight into
  Hexagon's input buffer — **bit-exact** (`0 / 12,091,392` input diffs,
  `0 / 1,511,424` Hexagon V81 output diffs across `320`, `384`, and `640`),
  running in **`0.095 ms`** (`320`), **`0.142 ms`** (`384`), and **`0.403 ms`**
  (`640`), and slashing producer CPU time **−41–42%** (`2.73 → 1.59 ms`).
- **Under 100% rival 3D DX12 GPU load (`2880×1800` HDR 60 FPS):**
  - **+21–22% display FPS** (`33.5 → 40.7–40.9 FPS`)
  - **+23–27% fresh NPU corrections/s** (`23.0 → 28.3–29.2/s`)
  - **−69–70% p95 display stutter** (`144.9 → 43.6–45.6 ms`, **3.3× tighter**)
- **Preset A stability fix:** Fixed Preset A flicker on the Vulkan Apex path.

See full hardware benchmarks and silicon notes in
[`docs/VULKAN_14_APEX_ARCHITECTURE.md`](VULKAN_14_APEX_ARCHITECTURE.md).

## Forged in ruby light · Cursed Crystal X & Precision 1.5× Q6 Loupe

The HUD emblem and interactive pixel Loupe were rebuilt from the ground up:

- **Carved 3D Ruby Crystal X Emblem:** Protrudes cleanly from the top-left of
  the HUD using true 3D multi-bounce faceted gem raytracing (polyhedral SDF
  silhouette + shader glow, original raster outline removed), refracting live
  screen & desktop surroundings with 1:1 drag and optical-flow caustic sweeps.
- **One Unified Loupe — 1.5× bigger by default:** Unfolds directly from behind
  to in front of the top-left ruby X along a scaled curved jeweler's arc.
  Default scale jumps to **`1.5×`** (`952×488`), cycling smoothly
  **`1.5x → 2.5x (1522×816) → Off`**.
- **Mirror-flat emerald-cut crystal bevel:** Replaced segmented edge triangles
  with **18 continuous flat step-cut prism facets** across all 6 hex sides and
  6 razor miter corners, bending live underlying pixels with RGB dispersion.
- **Zero-stutter Q6 (`1/64 px`) optical engine:** Upgraded the lens dome to
  signed Q6 subpixel offsets with exact rounded 12-bit 2D bilinear sampling,
  a cleaner aspheric dome curve (`1.27×` center magnification, zero rim
  aliasing), 4-way Windows OS threadpool acceleration (**`0.95 ms`** median at
  `1.5×`, **`2.45 ms`** at `2.5×`), a 1 ms `TimerResGuard` during motion, and
  Elastic Sync stall removal in `lens_only` mode for smooth 60–120 FPS preview
  and dragging.
- **Unfold Fire & Sparks · Fold Smoke VFX:** Unfolding erupts into a live
  IQ 2D Simplex 4-octave FBM fire shader plus **60 incandescent streaking
  sparks** that herald and crossfade into the Loupe's permanent flames.
  Folding snuffs the flames out into **curling, buoyant wispy smoke plumes**
  (with brief dying-ember under-glow and click-through dissipation).
- **Dormant Effect-ON Mode:** Turning the full-screen effect ON automatically
  disables all emblem and Loupe shaders/timers and dims them to unlit
  obsidian/charcoal so zero GPU/CPU cycles are wasted during gameplay.

## Pit-wall protection · Exclusive Fullscreen & Snapdragon X Preview

- **Exclusive Fullscreen auto-stand-down & tray alert:** External overlays
  cannot composite over true Direct3D Exclusive Fullscreen (`SetFullscreenState(TRUE)`)
  without evicting games like *Resident Evil 3* (RE Engine) into a stalled
  windowed state. HexEn now detects `QUNS_RUNNING_D3D_FULL_SCREEN` even when
  paused, immediately disables the effect, hides all topmost UI windows, blocks
  GDI screen reads, releases WGC/DXGI capture and all swapchains (`gpu`, `vk`,
  DComp), and notifies from the Windows system tray to switch the game to
  **Borderless Windowed** mode.
- **Zero background DWM flicker & cohesive ticker:** Eliminated background
  topmost restacking flicker and styled the live marquee ticker to match the
  HUD chrome.
- **Snapdragon X (Hexagon V73, 45 TOPS) Community Preview tuning:** Tuned
  V73 thermal bands, polling intervals, thread counts, DLBC/VTCM clamping, and
  playable Async `1x_384` onboarding defaults.

### A postcard from the foundry

```text
  ADRENO  : "GMEM hot, box-filter done. Dropped 14 MiB straight in Hexagon's ION ring."
  HEXAGON : "Zero diffs out of 12 million elements. Didn't even wake Oryon."
  ORYON   : "0.95 ms on the 1.5x Q6 Loupe. Sparks lit, smoke cleared."
  RE3     : "Exclusive Fullscreen? HexEn stepped aside and left a note in the tray."
```

## Upgrading from r28

1. Exit any running overlay with **Ctrl+Alt+F12**.
2. Extract the r29 ZIP into a fresh writable folder and copy your existing
   `models` folder across. **No model reconversion required.**
