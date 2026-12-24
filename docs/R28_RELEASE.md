# HexEn Grand Prix r28 · Apex Lock

[Download r28 for Windows ARM64](https://github.com/Wildbiftek/HexEn/releases/tag/portable-20261224-r28) · [Keep r27 handy](https://github.com/Wildbiftek/HexEn/releases/tag/portable-20261224-r27)

```text
  +----------------------------------------------------------+
  |  P1   APEX LOCK                            LAP   28/28   |
  |                                                          |
  |     4-LEVEL DIS-CENSUS FLOW   ->  1.52 ms @ 640x360      |
  |     DISPLAY TEMPORAL LOCK     ->  -72.1% ASYNC FLICKER   |
  |     PRESET B 1x 640 + ASYNC   ->  FRAMEWARP HDR + SDR    |
  |                                                          |
  |     BONUS AWARDED        ZERO SLEEVE DETACHMENT          |
  +----------------------------------------------------------+
```

**“Race engineer, the sunlight just walked off his green sleeve.”**

**“Not anymore. We bolted the light to the fabric.”**

**r28 Apex Lock** is the biggest visual-stability and motion-tracking leap
since HexEn first put Hexagon V81 on the grid. On **Snapdragon X2**, fresh
installs now roll straight off the line in **Preset B · 1× 640** (native DLSS 5
grid), **Async**, and **Framewarp Auto** — with a completely rebuilt optical
flow engine, a 72% drop in Async flicker, SDR + HDR Framewarp, automatic NPU
and DX12 self-recovery, and a direct double-clickable **`HexEn.exe`** sitting
right in the portable root.

## Bolted to the apex · 4-level DIS-Census optical flow

Async neural lighting used to treat fast strafing and foreground parallax like
an icy kerb: whip past a doorway or walk across a courtyard and the relighting
could slip off moving characters until you stopped.

In **r28**, `LocalMotion` jumps to a unified **4-level DIS-Census optical-flow**
engine paired with **Framewarp Lens** geometry, **Forward-Backward occlusion**
verification, **temporal velocity seeding**, and **DX12 Overlap color-guided
disocclusion parity**:

- **Fast enough to stay invisible:** **0.81 ms** at `384×224` and **1.52 ms**
  at `640×360` across 8 Oryon threads.
- **No floating halos on moving edges:** forward-backward consistency flags
  true geometric disocclusions while soft Hermite silhouette ramps stop
  1-pixel boundary shimmer and foliage popping.
- **Zero full-frame detours:** everything stays tight on L2/L3-resident grid
  buffers and fuses cleanly into the DX12 Overlap shader.

## Kill the strobe · −72.1% Async flicker

Even when motion tracking is nailed, an async NPU publishing a fresh edit at
12.5 Hz can visibly pulse between keyframes. **r28** attacks flicker at every
stage of the pipeline without adding a single extra full-resolution pass:

- **Display-side Async temporal stabilizer:** motion-compensated 1-frame grid
  alignment + whole-frame DC jump damping + NEON per-cell `md`-gated EMA
  (zero ghosting on moving objects, **0-frame reset on hard scene cuts**).
- **Measured on `2880×1800` / `640×360` (12.5 Hz strobe + warp jitter):**
  Async flicker RMS dropped from **3.78 LSB to 1.05 LSB (−72.1%)**, with total
  8-thread compose at **1.87 ms** (`+0.54 ms`).
- **Guarded pan recovery inside the NPU decoder** keeps temporal smoothing
  locked through fast turns, **Auto White Point** anchors exposure across
  HDR and SDR, and **6-frame multilayer hysteresis** stops frame-to-frame
  mode thrashing.

## New X2 starting grid · Preset B · 1× 640 · Async · Framewarp Auto

Fresh **Snapdragon X2 (Hexagon V81)** installs now start right where live
testing landed:

- **Preset B · `1× 640` (`640×360` native DLSS 5)** — sharper detail and cleaner
  feature lock than two-pass `320 → 384`, while keeping single-pass simplicity.
  (Snapdragon X V73 Preview and custom bundles without `640` still start safely
  on `1× 384`.)
- **Async + Local motion + Auto White Point + Surface Lock (Balanced) + HUD Guard.**
- **Framewarp Auto (ON)** — now unlocked for **both HDR (`R16G16B16A16_FLOAT`)
  and 8-bit SDR (`B8G8R8A8_UNORM`)** windows, plus a new **Standalone DX12
  Framewarp** mode (`--frame-gen-warp` or toggle **`Framewarp · GPU`** inside
  `HexEn-FrameGen.cmd`) for zero-added-base-latency frame generation without
  neural lighting.

## Double-click and go · `HexEn.exe` in the root

The portable ARM64 ZIP now ships **`HexEn.exe`** directly in the top-level
folder alongside `bin\universal_hexagon_overlay.exe` and
`bin\teacher_v35_unified_bench.exe`. Extract, double-click **`HexEn.exe`**,
and you are in the tray — no console window, no compiler required.

## Pit-wall armor · Recovery, thermals & Matched Sync upgrades

Since r27, the pit crew also bolted down the entire reliability stack:

- **Automatic NPU & DX12 recovery on by default in Async:** transient capture,
  display, driver, or Hexagon HTP faults hide stale frames cleanly, rebuild
  the model or presenter with bounded retries, and never freeze the screen or
  crash the overlay.
- **Sync Thermal Guard:** monitors SoC power in Sync too and steps smoothly
  through interrupt polling, Auto preset step-down, and integer `1/2` stride
  when hot.
- **Expanded Matched Sync toolkit (opt-in):** `--sync-cadence` (integer
  refresh-cadence lock), `--sync-overlap` (multi-slot GPU proxy pipelining),
  `--sync-selfcheck` (cached 6-frame offscreen HDR verification for newer
  Adreno X2-90 drivers beyond `32.0.187.1`), `--sync-sdr` (8-bit SDR Matched
  Sync), and exact blocker messages in the System panel.
- **Leaner host memory traffic:** fused Pass-2 bridge and NEON white-point
  kernels trim unnecessary CPU/DRAM movement in both Sync and Async.

### A postcard from the hairpin

```text
  ORYON   : "Sleeves locked. 1.52 ms. Nobody blink."
  HEXAGON : "Native 640 edit ready. Keeping it steady."
  ADRENO  : "HDR and SDR lanes open. Framewarp armed."
  DWM     : "Wait... you guys didn't even strobe once."
```

## Upgrading from r27

1. Exit any running overlay with **Ctrl+Alt+F12**.
2. Extract the r28 ZIP into a fresh writable folder and copy your existing
   `models` folder across. **No model reconversion required.**
3. Double-click **`HexEn.exe`** (or run **`HexEn.cmd`**). Existing
   `overlay_prefs.json` settings stay respected; delete `overlay_prefs.json`
   if you want to roll straight onto the new **Preset B · 1× 640 · Async ·
   Framewarp Auto** fresh starting grid.

Neural enhancement uses your own locally imported weights. Always verify the
published `.sha256` before extracting.
