# Building and publishing HexEn

Start with the [player manual](QUICKSTART.md) for an extracted ZIP.
The portable includes the ARM64 overlay and conversion tool. The source
checkout adds tests and experimental tools. The normal build supports
DX12 Overlap, DX11 Hybrid and `--opaque-dxgi` without the optional Windows presentation
headers. Keep the [scanout lab](docs/R13_DISPLAY_LAB.md#reproduction)
and locally installed models out of release assets.

### r20 release check

Before tagging, run the [display preflight](docs/R20_DISPLAY.md#reproduce)
and review the [release notes](docs/R20_RELEASE.md). Check both SDR and HDR,
keep Overlap as the automatic path, and confirm that no experimental shader,
local tuner profile or cooperative host setting is installed by the ZIP.
A working-tree build is for review only. Rebuild from the tagged source
and update the download links only when the release is published.


1. Verify the source commit, run the unit suite and the health checks,
   then build in a fresh location with `--rebuild-native --zip`. The
   builder refuses to replace an existing output directory or ZIP.
2. Extract the ZIP elsewhere. Check all three ARM64 executables (`HexEn.exe`,
   `bin/universal_hexagon_overlay.exe`, and `bin/teacher_v35_unified_bench.exe`) against
   `bin/BUILD_INFO.json`, the source hashes, runtime notices and the
   launcher's `--frame-gen-only` and `--effect-rate adaptive-half` options. Check that `HexEn-FrameGen.cmd` is included. The ZIP has no
   preconfigured models. Leave the three game comparisons on the web.
3. Publish the ZIP and its matching SHA-256 file against the verified
   commit. Download both assets and verify the ZIP again. Keep the
   preceding release available for rollback.

## GitHub landing page and release handoff

- Use the existing wide logo for the README and upload [the 1280 by 640 social preview](docs/images/hexen_social_preview.png) in repository settings.
- Lead with the tray import and [SoC-specific defaults](docs/SNAPDRAGON_COMPATIBILITY.md). Test the first launch from an extracted ZIP on a machine with no models. Cancel the picker, open Import weights from the X, and verify the app starts paused after conversion.
- Put the audited Windows ARM64 ZIP at the top of the release notes, alongside its SHA-256 and the tested QAIRT version. Keep the source-build instructions separate from the player instructions. Extract before running.
- If you add a visual comparison, capture an original test scene you can distribute. Match the camera, exposure and crop. Label the model, grid, pass count and whether the image is a live capture. Keep game footage and downloadable weights out of the repository.
- Keep the agents' short hardware anecdotes next to their measurements. Link out to long diagnostics. For future performance updates record the backend, device, warm-up count and whether the timer includes frame presentation.

### Before each public release

- Run the tests from a clean checkout and build the release ZIP there. Use a separate empty directory when extracting it. Check the archive for private captures, model files, developer paths and credentials. Inspect the history as well as the latest tree before changing visibility.
- In desktop PowerShell, run `.\HexEn.ps1 --check-tray` with no model, then again after importing. Confirm that the empty install requests weights and that the populated one loads the expected family and presets. Switch models, toggle the effect and exit while a borderless game runs.
- Label replay timings separately from game measurements. Record driver and SDK versions, a matching bypass route and power source before claiming a frame-rate or battery benefit. Do not infer watts from a smaller spill buffer.
- The default Python package excludes private archived experiments even on a development machine. Only developers with that local history should set `$env:HEXEN_ENABLE_RESEARCH_ARCHIVE = '1'` for an isolated legacy test process. Leave it unset for release tests. Use `--calib-dir` for custom calibration images.
- Direct conversions now stage the requested model alongside its destination. A successful replacement keeps the previous model in a sibling `.hexen-previous-*` directory. Allow free space for both models. Use a fresh destination for graph-only exports.

## 1. Repository Structure

```text
HexEn/
├── README.md                          # Project overview, live V81 benchmarks, quickstart, hotkeys
├── QUICKSTART.md                      # Player manual, setup, Foveated NR, hotkeys and troubleshooting
├── AGENTS.md                          # AI coding agent & automation runbook (CLI contracts, exit codes, invariants)
├── BUILD_AND_PUBLISHING.md            # This guide: build, portable dist, BYO onboarding, findings, & release runbook
├── HexEn.cmd / HexEn.ps1              # 1-click launchers + automatic first-run .venv bootstrap & BYO onboarding
├── Onboard-DLSS5.cmd / Check-System.cmd # Double-clickable DLSS 5 file-picker onboarding & driver readiness checkers
├── LICENSE / NOTICE                   # MIT License & third-party attributions (OpenDLSS-NR, nlohmann/json, etc.)
├── pyproject.toml / requirements.txt  # Minimal Python package metadata (numpy, Pillow, scipy)
├── .gitignore                         # Strict guard excluding all weights, DLLs, bins, dist/, captures, & local SDKs
│
├── models/                            # User-onboarded Hexagon V81 bundles (gitignored except models/README.md)
│   └── README.md                      # Explains automatic Model Family tab discovery in the Insert HUD
│
├── scripts/                           # Core HexEn CLI entrypoints & V3.6 algebraic Hexagon V81 shapers
│   ├── build_portable_dist.py         # Builds zero-installer dist/HexEn-Portable (+ .zip) with prebuilt bin/*.exe
│   ├── onboard_dlss5.py               # Interactive file-picker / CLI BYO weight onboarding wizard
│   ├── convert_dlss5_weights.py       # Public BYO converter & multi-graph QNN HTP V81 compiler (Preset B / A / both, --partition-a640)
│   ├── dragonfly_v81.py               # Analytical Hexagon V81 Crouton/HMX/VTCM graph linter (--lint) & partition planner
│   ├── v81_trace.py                   # Signed QHAS Schema 1 Optrace HVX/HMX/DMA bottleneck analyzer
│   ├── handoff_report.py              # Zero-personal-path diagnostic snapshot & transactional results/handoffs/ archiver
│   ├── run_universal_overlay.py       # Self-building click-through DirectComposition + Hexagon V81 overlay launcher (`--surface-lock`, `--white-point`, `--nr-tone`, `--nr-structure`)
│   ├── probe_nr_conditioning.py       # Live Hexagon V81 16-lane NR conditioning & White Point saturation probe
│   ├── bench_async_flicker.py         # Live Hexagon V81 Async sub-pixel pan, silhouette halo, White Point, & replay benchmark
│   ├── check_dependencies.py          # Windows 11 ARM64 / Hexagon V81 / Adreno / QAIRT / Clang++ preflight auditor
│   ├── verify_project_health.py       # Repo hygiene, PE32+ parser, >143 dB FP32 equivalence, & bundle verifier
│   ├── export_teacher_v35_exact.py    # Preset B (31-blk) V3.6 Split-Alpha SmoothQuant + Gelu + W4-MSE shaper
│   ├── export_teacher_v35_preseta.py  # Preset A (71-blk) V3.6 ALL-71 U16 + M4_bprep_win1 + V_h convex-hull shaper
│   ├── export_teacher_*.py            # Base QNN HTP V81 builders & pyramid/CLE fusion primitives
│
├── native/                            # Self-contained ARM64 NEON + QNN HTP V81 + DirectComposition C++17 engine
│   ├── universal_hexagon_overlay.cpp  # Self-healing WGC/DXGI capture + Hexagon V81 + w×(h+2) DComp overlay
│   ├── unified_overlay_panel.hpp      # Insert panel, preset ladder, Fovea controls and diagnostics
│   ├── panel_strips.hpp               # Dockable glass, shared preview surfaces and ticker
│   ├── foveated_nr.hpp                # Grid selection and invertible per-axis sampling maps
│   ├── universal_teacher_engine.hpp   # Oryon ARM64 FP16 NEON W_lift, vld4q_u16 decoder, sub-cell Surface Lock, Surface-Match & 4-Tap JBU
│   ├── qnn_partition.hpp              # Zero-copy FastRPC ION multi-stage QnnPartition executor (O=3+O=2 Preset A 640)
│   ├── local_motion.hpp               # Async 16×16 tile motion search, (0,0) bias fix, 3×3 consensus & NEON warp
│   ├── teacher_v35_unified_bench.cpp  # Multi-graph QNN HTP V81 compiler, latency bencher, & live PSNR verifier
│   ├── qnn_ion_shm.hpp                # Zero-copy FastRPC cached ION shared memory (libcdsprpc.dll heap 25)
│   ├── qnn_dep_check.hpp              # Native Win32 driver/SDK auditor & portable QAIRT SDK directory resolver
│   ├── third_party/json.hpp           # Vendored nlohmann/json single-header (MIT — zero external header setup)
│
├── nrprobe/                           # Python core library: data-only PE32+ parser, DLSS 5 layouts, dep auditor
├── docs/                              # Architecture & SOTA engineering docs + preserved research chronicle
│   ├── images/                        # Official banner (`hexen_logo.png`), wordmark (`hexen_logo_wordmark.png`), & `1280x640` Social Preview (`hexen_social_preview.png`)
│   ├── SNAPDRAGON_X2_EE_SILICON_REVIEW.md # Full Snapdragon X2 Elite Extreme hardware review & scorecard (Antigravity & NEON)
│   ├── HEXEN_PROJECT_BRIEF.md         # Official HexEn project brief, software requirements, & X2 EE review
│   ├── BYO_DLSS5_GUIDE.md             # User guide for converting nvngx_dlssnr.dll & custom calibration
│   ├── HEXAGON_V81_X2EE_DLSS5_SOTA.md # Living Hexagon V81 & Snapdragon X2 EE optimization playbook
│   ├── DRAGONFLY_V81_STUDY.md         # Signed QHAS Optrace V81 hardware study and earlier A640 partition
│   ├── GAME_PACING.md                 # PRISM emulation coexistence, Thermal SoC Guard, & -117 MiB player memory study
│   ├── OPTISCALER_NR_RESOLUTION.md    # OptiScaler dynamic Tensor Core scaling vs Hexagon multi-graph ladders
│   ├── VISUAL_QUALITY_AND_ASYNC_STABILITY.md # Async anti-detachment flicker fixes, Surface Lock, & White Point V81 study
│   └── research/                      # All 28 preserved historical silicon studies + provenance locks (see README)
├── tests/                             # Automated unit tests (passes on clean zero-weight clones & dev machines)
├── licenses/                          # Third-party open-source licenses (including nlohmann-json-MIT.txt)
├── shaders/                           # Historical Adreno WGSL/GLSL compute shader experiments
└── capture/                           # Standalone x64 capture reference documentation
```

Gitignored local-only folders created on a user/developer machine (never committed):
- `.venv/` — local Python virtual environment
- `tooling/` — optional local QAIRT SDK (`tooling/sdk/qairt/<ver>`) & `llvm-mingw` ARM64 toolchain (`tooling/native_toolchain/`)
- `models/*` *(except `models/README.md`)* — locally compiled Hexagon V81 multi-graph bundles (`context.bin`, `weights_g_*.bin`)
- `results/` — compiled host `.exe` build outputs (`results/universal_hexagon_overlay/`, `results/teacher_hexagon_v35/`), local benchmark logs, and transactional versioned multi-agent handoff archives (`results/handoffs/` with `index.json`, `LATEST.md`, and immutable `handoff_vNNNN_*.md` files; manage via `python -m scripts.handoff_report --backup-root | --archive | --verify-archive`)
- `dist/`, `bin/` — locally staged zero-installer portable distribution (`dist/HexEn-Portable`, `dist/HexEn-Portable-win-arm64.zip`)
- `assets/`, `exports/`, `upstream/`, `docs/source-snapshots/` — local-only development inputs and reference snapshots

---

## 2. Building HexEn From Source (Clean Windows 11 ARM64 Machine)

### 2.1 System & Toolchain Prerequisites
1. **Hardware**: Qualcomm Snapdragon X2 Elite or X2 Elite Extreme (Hexagon V81 NPU + Oryon ARM64 CPU + Adreno GPU).
2. **OS & Drivers**:
   - **Windows 11 ARM64** build `22621+` (`26100+` / `28000+` recommended).
   - **Qualcomm Hexagon V81 NPU Driver**: `30.0.230.10000+` (plus OS `QnnHtpV81StubDrv.dll` `2.44+` & `libcdsprpc.dll` FastRPC ION) via [Qualcomm Software Center](https://softwarecenter.qualcomm.com/).
   - **Qualcomm Adreno WDDM Graphics Driver**: `32.0.181.0+`.
3. **Qualcomm AI Runtime SDK (QAIRT)**:
   - Install **QAIRT `2.53.0.261127+`** (`2.51.40+` minimum) from the [Qualcomm QAIRT Portal](https://www.qualcomm.com/developer/software/qualcomm-ai-runtime-sdk-qairt).
   - Either set the `QAIRT_SDK_ROOT` environment variable (e.g. `C:\Qualcomm\AIStack\QAIRT\2.53.0.261127`) **or** extract it under `tooling\sdk\qairt\<version>\`.
4. **Native ARM64 C++17 Compiler (`llvm-mingw`)**:
   - Download `llvm-mingw-*-ucrt-aarch64.zip` (Clang 19+ recommended) from [mstorsjo/llvm-mingw Releases](https://github.com/mstorsjo/llvm-mingw/releases).
   - Either add its `bin\` directory (`aarch64-w64-mingw32-clang++.exe`) to `PATH`, set `HEXEN_CXX`, or extract it under `tooling\native_toolchain\`.
5. **Python 3.11 or newer** (3.12+ recommended)
   ```powershell
   python -m venv .venv
   .\.venv\Scripts\python.exe -m pip install -r requirements.txt
   ```
   *(Optional dev/ONNX test extras: `pip install -e ".[dev]"`.)*

### 2.2 Verify Your Environment
```powershell
.\.venv\Scripts\python.exe -m scripts.check_dependencies
```
Every outdated or missing driver, SDK, compiler, or Python package prints a direct remedy link.

### 2.3 Build Native ARM64 Binaries
`nlohmann/json` is vendored in `native/third_party/json.hpp` (MIT), so no third-party header download is required.

1. **Build the Universal Click-Through Overlay (`universal_hexagon_overlay.exe`)**:
   ```powershell
   .\.venv\Scripts\python.exe -m scripts.run_universal_overlay --rebuild --build-only
   ```
   Compiles `native/universal_hexagon_overlay.cpp` with `-std=c++17 -O3 -ffp-contract=off -static -municode -Wl,--stack,8388608 -march=armv8.6-a+fp16+dotprod+i8mm` into `results\universal_hexagon_overlay\universal_hexagon_overlay.exe` (`8 MB` PE thread stack reserve).

   For the double-clickable tray app, also run `.\HexEn.ps1 --build-tray` in the checkout. Exit any running copy with **Ctrl+Alt+F12** and launch the rebuilt `HexEn.exe`. The tray and console binaries are separate build targets. Importing new weights is unnecessary when the existing bundle has compatible 1× grids.

2. **Build the Multi-Graph Hexagon V81 Compiler/Bencher (`teacher_v35_unified_bench.exe`)**:
   Compiled automatically on first run of `scripts.convert_dlss5_weights`, or explicitly via:
   ```powershell
   .\.venv\Scripts\python.exe -c "from scripts.convert_dlss5_weights import discover_qnn_sdk, ensure_unified_compiler; print(ensure_unified_compiler(discover_qnn_sdk(), force=True))"
   ```

3. **Build the Zero-Installer Copy-and-Run Portable Package (`dist\HexEn-Portable`)**:
   ```powershell
   .\.venv\Scripts\python.exe -m scripts.build_portable_dist --zip
   ```
   Produces a clean, audited **`dist\HexEn-Portable\`** folder (and `dist\HexEn-Portable-win-arm64.zip`) containing the double-clickable `HexEn.exe` GUI/tray binary at root, prebuilt MIT native ARM64 binaries in `bin\`, double-clickable `.cmd`/`.ps1` launchers, `QUICKSTART.md`, `AGENTS.md`, `docs\`, and zero proprietary NVIDIA weights or personal paths. End users simply copy the folder into any working directory — no installer and no C++ compiler required.

---

## 3. User Onboarding: Bring Your Own DLSS 5 Weights (Zero Bundled NVIDIA Assets)

HexEn ships without NVIDIA DLLs, model weights, compiled contexts or game captures. Follow the [weight import terms](docs/BYO_DLSS5_GUIDE.md#before-you-import) and keep source files and converted bundles private. The [third-party notices](NOTICE) identify separate dependencies.

The importer reads the PE32+ resources as data without executing the supplied DLL. It detects which presets are present. Calibration uses procedural images by default. For `--calib-dir`, supply only local images you have permission to use. The resulting bundle stores relative graph paths and resolves the installed QAIRT runtime at launch.

### Option 1 — 1-Click Interactive Onboarding (`HexEn.ps1` / Windows File Picker)
```powershell
.\HexEn.ps1
```
On a fresh clone with no bundles in `models\`, `HexEn.ps1` automatically launches `scripts.onboard_dlss5`, opens a native Windows file picker to select `nvngx_dlssnr.dll`, detects whether Preset B, Preset A, or **both** are inside, compiles into `models\dlss5_presetb_unified` (and/or `models\dlss5_preseta_unified`), and launches the live overlay.

### Option 2 — Direct CLI Conversion (Single or Dual Preset)
```powershell
# Build both five-grid unified ladders from an authorized file containing both presets:
.\.venv\Scripts\python.exe -m scripts.convert_dlss5_weights `
  --weights "C:\path\to\nvngx_dlssnr.dll" `
  --preset both

# Or convert Preset B only (fastest ~9 min with --profile fast, or full 12-preset --profile unified):
.\.venv\Scripts\python.exe -m scripts.convert_dlss5_weights `
  --weights "C:\path\to\nvngx_dlssnr.dll" `
  --preset preset-b --profile unified
```
Once compiled into `models\`, launching is simply:
```powershell
.\HexEn.ps1
# or: .\.venv\Scripts\python.exe -m scripts.run_universal_overlay --sync --threads 8
```
All bundles under `models\*` automatically appear as clickable **Model Family** tabs in the floating **`Insert`** HUD (`Ctrl+Alt+F5` to live hot-swap).

---

## 4. Key Engineering Findings Preserved in This Repository

Everything discovered across hundreds of live Snapdragon X2 Elite Extreme silicon experiments is documented in full in [`docs/HEXAGON_V81_X2EE_DLSS5_SOTA.md`](docs/HEXAGON_V81_X2EE_DLSS5_SOTA.md), [`docs/HEXEN_PROJECT_BRIEF.md`](docs/HEXEN_PROJECT_BRIEF.md), [`docs/OPTISCALER_NR_RESOLUTION.md`](docs/OPTISCALER_NR_RESOLUTION.md), and the 28 chronological studies indexed in [`docs/research/README.md`](docs/research/README.md). Highlights:

1. **Keep neural inference off Adreno.**
   The overlay runs the model on Hexagon V81 and uses Oryon for composition. Shared memory, desktop capture and presentation can affect frame timing. Compare live game frame times against bypass before claiming a performance impact.
2. **Depth vs. Activation Bitwidth Law (Preset B vs. Preset A)**:
   - **31-block Preset B (`114.14M`)** thrives in mixed `U8 + U8-skip` (`b03..b30` + `b00` FFN/Attn in `U8`, only early `b01..b02` outlier FFNs + `b00` skip wire in `U16`) — **`6.11 ms` (`163.6 Hz`, `0.00 MB` spill)** at `320×192` and **`8.31 ms` (`120.3 Hz`)** at `384×224` (`40.4–43.6 dB` unseen-scene PSNR).
   - **71-block Preset A (`145.76M`, 142 residual stages + 10 high-beta `C=32` 1-head softmaxes)** suffers a quantization staircase in `U8` (`±1 LSB` dither `p99 = 8.53/255`). Promoting **all 71 blocks to `U16` (`W8A16` + `W4A16-MSE` ViT, `10%` margin)** eliminates flicker (`p99 = 0.31–0.52/255` — **`16.4×` cleaner**, `4.4×` cleaner than Preset B!) at `19.80 ms` (`50.5 Hz`) `320×192` and `27.25 ms` (`36.7 Hz`) `384×224`.
3. **Algebraic Graph Shaping (`>143 dB` FP32 Equivalence, Zero Extra Ops)**:
   - **Split-Alpha Per-Tensor SmoothQuant `D_k`** (`alpha_w8=0.65`, `alpha_vit=0.0`) absorbs `12–30×` channel outliers without runtime scale ops.
   - **Full-Resolution `m30`/`m70` `sc_in` Folding** deletes full-res `[1, fh, fw, 32]` multiply ops while preserving `b00`'s tight skip precision.
   - **Per-Head `Q_h/K_h` Dynamic-Range Equilibration** + **Per-Head `V_h` Convex-Hull Attention Bounds** prevent unseen-scene attention clipping with zero runtime cost.
   - **`M4_bprep_win1` Channel-Wide Window Packing** on `C>=256` slashes 71-block Preset A from `12,844 → 6,795` QNN nodes, staying safely below HTP `O=3`'s `>8,000`-node sequencer spill cliff.
4. **QNN HTP V81 Silicon Pitfalls & Wins**:
   - **Single-op `Gelu(0.61400·x)·2.91784`** on `U8` FFN blocks gains **`+4.05 dB`** over 2-op `Sigmoid+Mul` matching native `cubic_silu`; **never** use QNN HTP's `U16 Gelu` kernel (loses `-1.69 to -4.05 dB` with zero speedup — keep `Sigmoid+Mul` on all `U16` FFNs).
   - **`W4-MSE` (`BW_AXIS_SCALE_OFFSET`, `bitwidth=4`)** on the `100.7M`-param `C=1024` ViT accelerates the bottleneck **`1.86×`** and saves `~51 MB` per graph.
   - **`QAIRT 2.53.0` Tuning**: Per-graph `ENABLE_DLBC` on spill-bearing resolutions (`384..640`, off on `0 MB`-spill `320`), `HMX_TIMEOUT_INTERVAL_US = 30000`, `sleepLatency = 10`, and a 1000 µs FastRPC polling default (800 µs for the short-strip B `2x_320` preset). See [the Sync deadline guard](docs/NPU_DEADLINES.md#in-game-controls).
   - **Always batch-1 per head (`[1, n_win, 64, head_dim]`)** in Swin attention (batch `>1` triggers QNN HTP `optim_extfunc.cc` `bad concat`).
5. **Oryon ARM64 NEON vs. SME / SVE2**:
   HexEn uses 8-wide FP16 ARM64 NEON (`armv8.6-a+fp16+dotprod+i8mm`) across 4–8 `BELOW_NORMAL` threads (`0.42 ms` lift + `1.41 ms` compose at `2880×1800`). Shared SME units do not help here (streaming-mode transition tax on tiny `32×16` tiles, and Windows 11 ARM64 build `28000` does not expose `ID_AA64PFR1_EL1.SME` to user-mode), and SVE2's `128-bit` vector width matches NEON.
6. **Flicker-Free Windows 11 DirectComposition Overlay**:
   - Allocating the swapchain at **`w × (h + 2)`** permanently disqualifies full-screen DWM MPO/Independent-Flip promotion, eliminating `WDA_EXCLUDEFROMCAPTURE` feedback flicker while letting `UpdateSubresource` copy in `0.70 ms` without tearing (`88.6 FPS` full-panel `2880×1800` `--sync` lockstep!).
   - A `±1 LSB` hysteresis **Still-Frame Quiescence Gate** drives NPU calls to **0** on static desktops.
   - Why **OptiScaler** can resize DLSS 5 dynamically on NVIDIA Tensor Cores while Hexagon V81 uses static VTCM-scheduled multi-graph unified ladders (`0.0 ms` live preset switching) is detailed in [`docs/OPTISCALER_NR_RESOLUTION.md`](docs/OPTISCALER_NR_RESOLUTION.md).

---

## 5. Pre-Publish Audit & GitHub Publishing Runbook

Run these checks from the repository root (your local `HexEn` directory) **before** creating any public commit or pushing to GitHub.

### 5.1 Automated Verification & Zero-Proprietary-Asset Audit
```powershell
# 1. Verify environment & drivers
.\.venv\Scripts\python.exe -m scripts.check_dependencies

# 2. Verify repo hygiene, zero weight/DLL/EXE leaks, zero personal paths, PE32+ parser, & >143 dB equivalence
.\.venv\Scripts\python.exe -m scripts.verify_project_health

# 3. Run full unit test suite (including public zero-weight onboarding tests)
.\.venv\Scripts\python.exe -m unittest discover -s tests -v

# 4. Run live Hexagon V81 + DirectComposition self-test (if a local bundle is compiled)
.\.venv\Scripts\python.exe -m scripts.run_universal_overlay --sync --threads 8 --self-test
```

#### Check the dockable lens

Build the [synthetic panel test](tests/panel_layout.cpp) with the same ARM64 LLVM-MinGW installation as the player. Run from the repository root. The first run draws the real controls off screen. The second compares the two CPU drawing paths. The last briefly opens a non-activating panel and checks real movement, snapping, 1× and 3× geometry, Compact and capture exclusion. No models are needed.

```powershell
$compiler = .\.venv\Scripts\python.exe -c "from scripts.run_universal_overlay import COMPILER; print(COMPILER)"
New-Item -ItemType Directory -Force -Path results\panel | Out-Null
& $compiler -std=c++17 -O3 -static -Inative -Inative/third_party tests/panel_layout.cpp -o results/panel/check.exe -municode -luser32 -lgdi32 -lole32 -lwindowscodecs -luuid -lshlwapi -lshell32
if ($LASTEXITCODE) { throw "Panel test compilation failed" }
.\results\panel\check.exe results/panel
.\results\panel\check.exe --bench
.\results\panel\check.exe results/panel --live
```

For a full installed ladder, run the player self-test in Sync and again with `--async --local-motion`. Check `open_start_ok`, `lens_only_ok`, `lens_large_ok`, `lens_corner_idle_ok`, `lens_parked_ok`, `lens_reopen_ok`, `lens_settings_ok` and `auto_fold_ok`. Expect two passes, Boost 1.75 and zero lens and full-screen stacking repairs. Before publishing, try dragging the glass in a moving borderless game and check that **Effect** restores the chosen preset. Keep test output local.

#### Check the Fovea tab

With a standard unified bundle, run the Sync self-test above and inspect `foveation_roundtrip_ok`, `foveation_still_tested` and `multi_res_matrix.foveated_grids_tested` in the report. Expect four eligible 1× steps, 18 entries in `multi_res_matrix.foveated_pairs_tested` and nine in `multi_res_matrix.async_foveated_pairs_tested` on the full production ladder. The paired checks compare fresh, cached and repeated outputs and restore each original pair. A null round-trip result means no eligible pair was exercised. The live checks cover changing offsets on a held frame, repainting inspection views without new inference, switching to Async and 2×, and restoring uniform sampling. See the [player manual](QUICKSTART.md#foveated-nr-experimental) for the visual check.

### 5.2 Manual Dry-Run Inspection of What Git Would Publish
Run `.\.venv\Scripts\python.exe -B -m scripts.verify_project_health` before committing. In a Git checkout this checks tracked and non-ignored files plus staged versions, including partially staged edits. The portable builder checks the staged folder separately. Both checks reject unapproved media, binary data in text and personal profile paths in HTML and SVG.

When deliberately replacing the logo, wordmark, social preview or icon, inspect the artwork and its metadata first. Update the corresponding SHA-256 in `PUBLIC_ART_SHA256` in `scripts/build_portable_dist.py` after review. Keep captures private. Only the three existing, hash-pinned Kingdom Come comparisons in `README_ONLY_SHA256` are approved for the online README. The portable builder omits them and checks again before compression.

GitHub Actions runs repository hygiene and unit tests on Windows with Python 3.12 and the runtime dependencies for pushes and pull requests to `main`. The hosted job has read-only repository access and uses no local weights, driver or QAIRT SDK. Run the full health and hardware checks locally.

Make sure Git is installed (`winget install Git.Git` if not already on `PATH`), then inspect the exact file list **before** committing:

```powershell
# Confirm zero proprietary weights, DLLs, context.bin, or local results appear untracked:
git status --short --untracked-files=all

# Double-check every sensitive directory is strictly ignored:
git check-ignore -v assets models\dlss5_presetb_unified results tooling exports upstream docs\source-snapshots .venv

# Double-check zero binary/weight extensions (outside public docs/images/) would be staged:
git ls-files --others --exclude-standard | Where-Object { $_ -notmatch '^docs[\\/]images[\\/]' -and $_ -match '\.(dll|exe|bin|npz|npy|onnx|zip|pdb|dmp|png|jpg|jpeg)$' }
```
The final command **must return zero lines** (empty output).

### 5.3 Publishing checklist

1. Check [LICENSE](LICENSE), [NOTICE](NOTICE) and the [contribution guide](CONTRIBUTING.md). Review the staged diff and run the checks above. Check both author and committer emails before pushing. GitHub web edits use the account's web commit email independently of local Git settings. Verify no-reply addresses on both paths.
2. Before changing [repository visibility](https://docs.github.com/en/repositories/managing-your-repositorys-settings-and-features/managing-repository-settings/setting-repository-visibility), review every branch, tag, published asset, issue, workflow log and artifact for private data. Check older downloads separately from the source tree.
3. On the default branch, check the issue chooser, pull request template and [security policy](SECURITY.md). After publication, [enable private vulnerability reporting](https://docs.github.com/en/code-security/how-tos/report-and-fix-vulnerabilities/configure-vulnerability-reporting/configure-for-a-repository) and confirm that **Report a vulnerability** appears. Review branch protections and [set the social preview](https://docs.github.com/en/repositories/managing-your-repositorys-settings-and-features/customizing-your-repository/customizing-your-repositorys-social-media-preview).
4. For each release, **tag only after CI is green on that exact commit** (for example, check `gh run list --commit <sha>` before creating or pushing the tag — `r24` and `r25` were tagged prior to `0ed1435` fixing clean CI hosts), and **change a shipping player default only after at least one verified real-game pass** on target hardware (synthetic/generated runs alone cannot authorize a default flip). Use a new tag at the tested commit, build into a fresh folder, extract the ZIP separately and test first launch without models. Verify that `models/` contains only `README.md`. Attach only the audited ARM64 ZIP and matching SHA-256 file. Confirm the uploaded digest and tag before publishing.

### 5.4 Runtime notices for Windows binaries

Keep [NOTICE](NOTICE) and the entire `licenses/` directory with the portable executables. When changing LLVM-MinGW versions or targets, compare the toolchain's `LICENSE.TXT` and the target's `aarch64-w64-mingw32/share/mingw32/COPYING.MinGW-w64-runtime.txt` and `COPYING.winpthreads.txt` against the vendored copies. The first file ships as `licenses/LLVM-LICENSE.txt`. Review any additional linked libraries. Update the notices and `RUNTIME_NOTICE_SHA256` in `scripts/build_portable_dist.py` together if the texts change. The builder checks the source and staged copies before packaging.
