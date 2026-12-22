# HexEn — Bring Your Own DLSS 5 Weights (Public User Guide)

**Already running r12 or r13?** Reuse the complete bundle in r14 on the same SoC. Hybrid needs the 320 → 384 pair. Changing the swap chain does not require new weights or recompilation.

## Before you import

HexEn is an independent overlay. Its [MIT license](../LICENSE) covers HexEn's code and documentation. NVIDIA software and weights, Qualcomm SDK components and game content remain subject to their own terms. See the [third-party notices](../NOTICE).

Use only files you are authorized to obtain, extract weights from, convert and run. If you're unsure, check the terms from the provider before importing. HexEn supplies no NVIDIA DLLs or weights. Local conversion gives you no additional redistribution rights.

Keep the original file, calibration images, exported tensors and compiled bundles private. This includes `context.bin`, `weights_*.bin` and `cpu_front_back_weights.bin`. **Never attach these files to issues, pull requests or releases.** Use a trusted local source and a trusted QAIRT installation.

The importer checks which resources the file contains. In the versions tested, `310.8.0` contained Preset A (`WEIGHTS_HT`, 71 blocks) and `310.9.16.0` contained both A and Preset B (`WEIGHTS_CC_SMALL_FP8`, 31 blocks). If both are present, choose either or both. After conversion you can switch installed models in the **Insert** panel.

## Prerequisites
- **Hardware**: Snapdragon X2 Elite / X2 Elite Extreme (**Hexagon V81**, 80 TOPS, primary verified target) or **Snapdragon X (1st-Gen X1 Elite / X1 Plus, Hexagon V73, 45 TOPS — Community Preview)** on Windows 11 ARM64.
- **Qualcomm QAIRT / QNN SDK** (`2.53.0.261127` recommended; `2.51.40+` supported) — set `QAIRT_SDK_ROOT` (or pass `--qnn-sdk`, or place under `tooling/sdk/qairt/<version>`)
- **Python 3.11 or newer** (3.12+ recommended) with `numpy`, `Pillow` and `scipy`
- **Your own `nvngx_dlssnr.dll`** (or a `.zip` containing it, or an already-extracted `preset-a` / `preset-b` directory)

> **Preflight Version Check & Community Report**: Both `convert_dlss5_weights` and `run_universal_overlay` automatically detect your Hexagon arch (`V81` on X2 vs `V73` on X1) and audit your Windows 11 ARM64 build, Hexagon NPU & Adreno drivers, FastRPC ION runtime, QAIRT SDK, ARM64 compiler, and Python packages at startup (warning with direct download links if anything is outdated). Run `python -m scripts.check_dependencies` anytime, or `python -m scripts.check_dependencies --community-report` to generate a sanitized, zero-personal-path JSON report for GitHub issues (especially helpful for Snapdragon X1 `V73` community testers).

> **How import works.** `nrprobe/dlss5_extractor.py` reads the DLL's PE32+ resource section as data without loading or executing the DLL. Its layout checks cannot authenticate a download. See [safe setup and private reporting](../SECURITY.md).

---

## Step 1: Convert & Compile Your DLSS 5 Weights for Hexagon V81

### Fastest Way — Interactive Windows File Picker (`HexEn.ps1` / `onboard_dlss5`)
```powershell
# Open the file picker, detect the available presets and launch after conversion.
.\HexEn.ps1 --onboard --launch

# Or pass your DLL path directly and convert BOTH Preset B and Preset A in one command:
python -m scripts.onboard_dlss5 --weights "C:\path\to\nvngx_dlssnr.dll" --preset both --launch
```

Every converted bundle receives the full Hexagon V81 V3.6 + `QAIRT 2.53.0` optimization pipeline:
- **100%-exact Split-Alpha SmoothQuant `D_k`**, **full-resolution `m30`/`m70` `sc_in` merge-scale folding**, and **zero-op per-head `Q_h/K_h` dynamic-range equilibration** (`>140 dB` FP32 mathematical equivalence).
- **Single-op `Gelu(0.61400 · x) · 2.91784`** on `U8` FFN blocks (`+4.05 dB` closer to native `cubic_silu` than 2-op `Sigmoid+Mul`) + **`W4-MSE` (`BW_AXIS_SCALE_OFFSET` `bitwidth=4`)** on the `100.7M`-param `C=1024` ViT.
- **Per-graph `ENABLE_DLBC`** on spill-bearing resolutions, **`HMX_TIMEOUT_INTERVAL_US = 30000`**, **`sleepLatency = 10`**, and **zero-copy FastRPC cached ION shared memory** (`libcdsprpc.dll` `QNN_MEM_TYPE_ION`).

### Option A — DLSS 5 `preset-b` (Fastest Real-Time, 31 Blocks / `114.14M` Params)
```powershell
# Full 5-resolution unified 1x + 2x ladder (320/384/448/512/640 -> 12 live presets, ~18 min compile):
python -m scripts.convert_dlss5_weights `
  --weights "C:\path\to\nvngx_dlssnr.dll" `
  --preset preset-b `
  --profile unified `
  --output models\dlss5_presetb_unified

# Faster 3-resolution ladder (320/384/512 -> 8 live presets, ~9 min compile):
python -m scripts.convert_dlss5_weights `
  --weights "C:\path\to\nvngx_dlssnr.dll" `
  --preset preset-b `
  --profile fast `
  --output models\dlss5_presetb_fast

# Maximum-fidelity W8 ViT ladder (384/512/640, +2-3 dB PSNR on dark shadows):
python -m scripts.convert_dlss5_weights `
  --weights "C:\path\to\nvngx_dlssnr.dll" `
  --preset preset-b `
  --profile hq `
  --output models\dlss5_presetb_hq
```

### Option B — DLSS 5 `preset-a` (Deeper 71-Block / `145.76M`-Param `WEIGHTS_HT` — Full 5-Res Parity)
Preset A keeps all 71 blocks in U16, with W8A16 on C32–512 and W4A16-MSE on the ViT. It uses Sigmoid + Multiply, a 10% calibration margin, per-head Q/K equilibration and per-head V bounds. Stock unified V81 exports keep `e2d4` on A448 and `d4merge16` on A512. The eight-stage A640 schedule measured 76.06 ms with zero spill in the [r12 ladder check](DISTILLED_EXPERIMENTS.md#unified-conversion-and-promotion).

```powershell
# Default: Full 5-resolution Preset-A parity ladder (320/384/448/512/640 -> all 12 live 1x + 2x presets):
python -m scripts.convert_dlss5_weights `
  --weights "C:\path\to\nvngx_dlssnr.dll" `
  --preset preset-a `
  --profile unified `
  --output models\dlss5_preseta_unified

# Faster compile: 3-resolution Preset-A ladder (320/384/512 -> 8 live presets):
python -m scripts.convert_dlss5_weights `
  --weights "C:\path\to\nvngx_dlssnr.dll" `
  --preset preset-a `
  --profile fast `
  --output models\dlss5_preseta_fast

# Studio-grade ALL-71 U16 + W8A16 ViT Preset-A HQ mode (upgrades ViT from W4A16 -> W8A16, 45+ dB fidelity):
python -m scripts.convert_dlss5_weights `
  --weights "C:\path\to\nvngx_dlssnr.dll" `
  --preset preset-a `
  --profile hq `
  --resolutions 320,384 `
  --output models\dlss5_preseta_hq
```

### Option C — Studio `4K` (`3840×2160`) Still-Image Reference (`--profile ref4k`)
Builds dedicated studio-grade `4K` UHD reference bundles (**Preset B 4K**: `W8-HQ` `512/640/960` with default 5-stage `O=3+O=2` `QnnPartition` on `g_960` cutting tile time **`91.42 → 49.73 ms` (`1.84×`, `3.88 MiB` spill, 100% bit-exact)** → `1x_4k_ref` `~1.27 s` / `2x_4k_ref` `~2.54 s`; **Preset A 4K**: `ALL-71 U16 + W8A16` `384/512/640` with 7-stage `O=3+O=2` `QnnPartition` on `g_640` cutting tile time **`123.55 → 76.44 ms` (`1.62×`, `0.00 MiB` spill, 100% bit-exact)** → `1x_4k_ref` `~3.82 s` / `2x_4k_ref` `~7.64 s`; note standard V81 `unified` W4 builds **8** `All-O=3` `A640_ALL_O3_CUTS` stages instead) using Global-Anchored Overlapped-Tile synthesis (`Smooth_R(E_global) + (E_tile - Smooth_R(E_tile))` + 2D Hann feathering) for seamless 1:1 `4K` pixel-pitch relighting on still images and paused games:

```powershell
# Build BOTH Preset B 4K and Preset A 4K Reference bundles into models\dlss5_preset{b,a}_4k_ref:
python -m scripts.convert_dlss5_weights `
  --weights "C:\path\to\nvngx_dlssnr.dll" `
  --preset both `
  --profile ref4k

# Or via the interactive onboarding wizard (choose option [4] Full Suite):
.\HexEn.ps1 --onboard
```
*(In the live `Insert` overlay panel, check the **`[✓] Sync`** checkbox, select **`Preset B 4K`** or **`Preset A 4K`** in the `2×2` Model Family bar, and click **`1x 4K`** or **`2x 4K`** on any still image — Hexagon V81 renders once, returns to `0%` NPU static hold, and recomposes Split / Cursor Wipe / Loupe / X-Ray / `[Snap PNG]` at 120 Hz with `0` extra NPU calls!)*

> **Tip**: Any bundles placed inside `models\<name>\` are **automatically discovered** as clickable **Model Family** tabs inside the live `Insert` overlay control panel!

### Optional Calibration & Conversion Flags
- `--preset auto|preset-a|preset-b|both`: Auto-detects the preset in a DLL or extracted folder (`both` converts Preset B → `models\dlss5_presetb_unified` and Preset A → `models\dlss5_preseta_unified`, or `*_4k_ref` with `--profile ref4k`, sequentially from a single `310.9.16+` DLL!).
- `--profile unified|fast|hq|ref4k`: Selects the resolution ladder and quantization tier (`unified` = 5-res 12-preset parity for both Preset B & Preset A; `ref4k` = Studio `4K` `3840×2160` still-image reference).
- `--output <dir>`: Defaults to `models\dlss5_preset{b,a}_unified` (or `models\dlss5_preset{b,a}_4k_ref` for `--profile ref4k`) when omitted.
- `--calib-dir "C:\path\to\screenshots"`: Mixes up to 8 of your own PNG/JPG game screenshots with the built-in zero-copyright procedural HDR/3D calibration suite for game-specific quantization tuning.
- `--resolutions 320,384,512`: Pick any custom subset of `{288, 320, 384, 448, 512, 640, 960, 1280}`.
- `--htp-arch auto|v81|v73`: Target Hexagon NPU architecture (`auto` detects `v81` on Snapdragon X2 or `v73` on Snapdragon X1). On `v73`, `ENABLE_DLBC` is automatically disabled while retaining `W4-MSE` ViT (`BW_AXIS_SCALE_OFFSET`, verified via offline QAIRT `2.53.0` `arch=73` compilation) and the live overlay defaults to 45-TOPS-friendly `1x_384` (Preset B) / `1x_320` (Preset A). You can also cross-compile an offline V73 bundle on an X2 host (`--htp-arch v73 --profile fast`).
- `--vtcm-mb auto|4|8`: Override requested VTCM size in MiB (`auto` uses `8` MiB with live runtime clamping & `4` MiB fallback retry if a driver/SKU exposes less VTCM).
- Stock `--partition-a640` selects eight O=3 stages on the V81 unified W4 ViT / W8 C512 profile with 8 MiB VTCM. Use `--legacy-a640` to retain r11's seven stages, or `--no-partition-a640` for monolithic O=2. V73 and other profiles retain the seven-stage fallback when partitioning is enabled.
- Stock `--partition-b640` selects three O=3 stages under the same unified V81 conditions. Use `--no-partition-b640` for the monolithic O=3 graph. V73 and other profiles keep the monolithic B640 graph.
- `--partition-b960` keeps the five-stage 4K reference schedule. Use `--no-partition-b960` for the original monolithic graph. Previously converted bundles retain their schedules until rebuilt.
- `--finalize-order ascending|highres-first`: Controls graph finalization order inside `context.bin` (`ascending` default; `highres-first` finalizes widest grids first while preserving UI preset order).
- `--wbits-512 4`: Optional `preset-a` flag to quantize `C=512` dense convs to `W4-MSE` (`-12.4 MB` per graph; default `8` for peak PSNR and speed).
- `--qnn-sdk "C:\Qualcomm\AIStack\QAIRT\2.53.0.261127"`: Explicitly specify the QAIRT SDK path if not in `QAIRT_SDK_ROOT` / `tooling/sdk/qairt`.
- `--extract-stages`: Also save extracted `manifest.json` + `model/stage-*.bin` files inside `<output>\extracted_<preset>`.

---

## Step 2: Launch the Real-Time Unified `1× + 2×` Overlay

```powershell
# Easiest: 1-click launcher (starts playable whole-screen Async 2x_320_384 @ 1.35x Boost with Surface Lock Balanced & auto PRISM/Thermal guards; use --tray to start paused):
.\HexEn.ps1

# Or directly via Python (explicit 0-lag Sync lockstep on auto-discovered models\dlss5_presetb_unified):
python -m scripts.run_universal_overlay --sync --threads 8

# Or launch a specific bundle explicitly:
python -m scripts.run_universal_overlay --model-dir models\dlss5_preseta_unified --sync --threads 8

# Lock directly onto a specific game window (use Borderless Windowed mode in-game):
python -m scripts.run_universal_overlay --model-dir models\dlss5_presetb_unified --title "Cyberpunk" --sync --threads 8

# Start with a 50/50 Split-Screen A/B comparison wipe on a specific preset:
python -m scripts.run_universal_overlay --model-dir models\dlss5_presetb_unified --preset 1x_384 --split 50 --sync --threads 8
```

### Choosing a bundle for Foveated NR

The [Fovea controls](../QUICKSTART.md#foveated-nr-experimental) in portable r8 reuse existing 1× graphs from the same model family. They require no new weights, special calibration or extra export flag. For the widest choice, use the default unified ladder.

| Bundle | Eligible selected → working grids in Sync |
| --- | --- |
| Unified (A or B) | 384 → 320, 448 → 384, 512 → 448, 640 → 512 |
| Fast (320, 384, 512) | 384 → 320. The gap from 512 to 384 is too large. |
| HQ (384, 512, 640) | 640 → 512 |
| Custom | The next smaller installed 1× grid must have at least 80% of the selected width and height. |

Portable r6 keeps Async, 2× and tiled still-image presets on their usual grids. Portable r7 adds [optional 2× modes](../QUICKSTART.md#two-pass-foveation) using the same installed graphs. Async supports first-pass compression and Sync also supports compressing both passes. The 1× label in the panel remains your selection even when the working grid changes.

### Real-Time Overlay Controls & Hotkeys
- **`Insert`** or **`Ctrl+Alt+M`**: Show / Hide the floating **`1× + 2×` Ladder & Model Family Control Panel** (shows active Preset A/B + zero-copy `ION` telemetry, excluded from capture via `WDA_EXCLUDEFROMCAPTURE`, clickable without stealing game focus, draggable by title bar with persistent position).
- **`Ctrl+Alt+F5`** (or click top **Model Family** tabs): Hot-swap live between **Preset B ↔ Preset A ↔ User `models\*` Bundles** without losing game window capture.
- **`Ctrl+Alt+PgUp` / `Ctrl+Alt+PgDn`**: Step UP / DOWN through all `1×` and `2×` presets live (`0.0 ms` switch).
- **`Ctrl+Alt+2`**: Quick toggle between **`1×` ↔ `2×`** pass look.
- **Ctrl+Alt+C** cycles through Off, 50%, 25%, 75%, cursor wipe and loupe. Choose **Preview → Output** before comparing the original with the enhancement.
- **Ctrl+Alt+S** switches between Sync and Async. Choose Async for Local motion. To combine it with foveation, use a 2× First pass mode in portable r8. Tiled 4K stills always run synchronously.
- **`Ctrl+Alt+F8`**: Toggle Enhancement ON / Bypass (`0%` NPU when bypassed).
- **`Ctrl+Alt+F7`**: Toggle Fast Surface-Match FP16 Bilinear ↔ Native 4-Tap 3-Channel FP16 RGB-JBU.
- **`Ctrl+Alt+F9` / `F10`**: Strength `-10%` / `+10%` (persisted automatically in `overlay_prefs.json`; pass `--no-prefs` to disable).
- **`Ctrl+Alt+F11`**: Cycle Boost (`1.00× / 1.35× / 1.75× / 0.75×`).
- **`Ctrl+Alt+F6`**: Toggle locking onto the currently focused foreground window ↔ whole-screen Monitor mode.
- **`Ctrl+Alt+F12`**: Exit cleanly.
