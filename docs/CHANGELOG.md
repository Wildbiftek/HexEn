# HexEn change log

## December 17, 2026 · Portable r11 Highbeam

- Wired end-to-end **Snapdragon X (1st-Gen X1 Elite / X1 Plus / X1-26-100, `Hexagon V73`) Support, Graceful Warnings, & Succinct GitHub/Forum Telemetry**:
  - **Full V73 runtime & launcher wiring**: Added CPU-brand fallback detection (`X1E`/`X1P`/`X1-26-100` even when NPU drivers are missing), automatic QAIRT `hexagon-v73/unsigned` skeleton+catalog binding during live compilation/benchmarking (`scripts/convert_dlss5_weights.py`), pre-load `V73 ↔ V81` bundle architecture mismatch detection (native C++ + Python preflight), non-ION `QNN_TENSORMEMTYPE_RAW` fallback in `QnnPartition` (`native/qnn_partition.hpp`), core-count-aware worker thread scaling for 8–12 core Snapdragon X SKUs, dynamic `Hexagon V73 ready:` tray detection, and `_v73` bundle discovery.
  - **Graceful warnings & succinct copy-pasteable telemetry**: Classified startup, driver (`QNN=14001`, `1002`, `0xC0000005`), arch-mismatch, VTCM, and capture errors in both native C++ (`native/qnn_dep_check.hpp`) and Python (`scripts/check_dependencies.py`), automatically saving sanitized zero-personal-path 12-line fenced Markdown cards + JSON sidecars to `results/diagnostics/hexen_community_report.{md,json}`, offering 1-click clipboard copy in GUI/Tray dialogs, and adding **Tray → Copy diagnostic report (GitHub/forums)**, `Check-System.cmd --forum`, `HexEn.cmd --forum`, and `--diag-report`.
- Added **True 16-bit scRGB HDR (`DXGI_FORMAT_R16G16B16A16_FLOAT`, `DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709`)** across capture, Oryon ARM64 FP16 NEON composition, and DirectComposition presentation (`native/hdr_pipeline.hpp`):
  - **Windows-setting-sensitive (`HDR: Auto` default)**: Tracks Windows 11 **Use HDR** (`Win+Alt+B` / Settings) and **SDR content brightness** (`SDRWhiteLevel` nits) live per-monitor via `DisplayConfigGetDeviceInfo` (`type=15` distinguishing Windows 11 ACM SDR/WCG from HDR + `type=11` `SDRWhiteLevel`) and fresh `IDXGIOutput6::GetDesc1()` + `WM_DISPLAYCHANGE`/`WM_SETTINGCHANGE`.
  - **Overlay-togglable & persistent**: 3-state **`HDR: Auto / ON / OFF`** button in `Insert → Image`, global hotkey **`Ctrl+Alt+R`**, CLI flags `--hdr auto|on|off` & `--hdr-white-nits <80..480>`, persisted in `overlay_prefs.json` and per-game `Pin App` profiles.
  - **Zero-ULP identity & uncapped highlights**: Soft-knee perceptual proxy (`scrgb_to_perceptual_01_f16`) preserves `200..4,000+` nit highlight gradients for DLSS 5 ViT/Swin and JBU while linear relighting (`apply_edit_scrgb_f16`) maintains `0`-ULP identity when neural delta is zero, preserves negative Rec.2020 wide-gamut primaries and `1,000–10,000` nit specular highlights, and supports Fast Bilinear, Native 4-tap RGB-JBU, `Surface Lock`, Split Wipe, Neural Loupe, X-Ray, HUD Guard, and 4K Reference presets. Verified via native ARM64 `tests/test_hdr_pipeline.py` and live `--self-test --hdr auto` / `--hdr on`.
- Added **Snapdragon X (1st-Gen X1 Elite / X1 Plus, `Hexagon V73`) Community Preview** support: live `QnnDevice_getPlatformInfo` + Windows DriverStore `QnnHtpV73StubDrv.dll` auto-detection (`native/qnn_dep_check.hpp`, `nrprobe/dependency_check.py`), automatic `DLBC` disable + VTCM clamping with `4 MiB` fallback retry, offline cross-compilation (`--htp-arch v73 --vtcm-mb {auto,4,8}` — verified compiling real DLSS 5 Preset B `W4-MSE` ViT `g_320`/`g_384` for `arch=73` under `QAIRT 2.53.0`), 45-TOPS-friendly default presets on V73 (`1x_384` B / `1x_320` A), and sanitized zero-personal-path `python -m scripts.check_dependencies --community-report` feedback generation.
- Generalized heterogeneous `O=3` boundary + `O=2` interior `QnnPartition` execution to **Studio 4K (`--profile ref4k`)** (`--partition-b960` and `--partition-a640`, both default ON) and verified 4-round paired live Hexagon V81 speedups with **100% bit-exact raw `U16` SHA-256**: **Preset B 4K `g_960`** dropped from `91.42 → 49.73 ms` (**`-45.60%` / `1.838×`**, `44.94 → 3.88 MiB` spill, `4/4` wins) and **Preset A 4K `g_640`** dropped from `123.55 → 76.44 ms` (**`-38.13%` / `1.616×`**, `24.88 → 0.00 MiB` spill, `4/4` wins).
- Added stage-granular Async cut-abort checkpoints (`QnnPartition::execute_abortable`, `--partition-cut-abort` default ON), partition ION footprint auditing (`scripts/dragonfly_v81.py --audit-partition`), and `--finalize-order {ascending,highres-first}` in `convert_dlss5_weights.py`. Verified on live V81 silicon that lowering Preset A `vec_mha_min_c` from `256 → 128` regresses `A512` by `-8.99%` (`51.46 → 56.08 ms`, `0/4` wins) despite `-600` QNN nodes — retaining `vec_mha_min_c = 256` as default (see [Dragonfly V81 study §10](DRAGONFLY_V81_STUDY.md)).
- Completed the [Async visual quality & anti-detachment pass](VISUAL_QUALITY_AND_ASYNC_STABILITY.md): single-pass sub-cell global pan alignment (`-49.6%` sub-pixel pan temporal flicker, `<0.013 ms`), deadzoned NEON **Surface lock** (`Off / Balanced / Strict`; `-13.1%` / `-21.7%` silhouette halo MAE, `0.000` static attenuation), `LocalMotion` `(0,0)` + `3×3` neighbor consensus enabled by default in Async, steady 2-pass scheduling default (`2.19×` lower pan pumping), and `wilsjo2`-inspired **White point / Paper white** (`Off / Auto / 75%–135%`, `-25.7%` dark washout & `-32.9%` bright highlight distortion) alongside `scripts/probe_nr_conditioning.py`.
- Completed the [PRISM emulation & thermal jank-reduction pass](GAME_PACING.md): foreground launches now start ON in playable Async `2x 320 → 384` (`1.35×` Boost) while tray launches stay paused, added automatic `IsWow64Process2` PRISM `x64`/`x86` detection with lock-free work-stealing `Share CPU`, added `ThermalPacingGovernor` (`DUTY_CYCLE_MODE` + `60 Hz` / `45 Hz` SoC thermal guard), hardened `ElasticSyncController`, and reduced unified player private RAM by **`-117 MiB`** (`230.6 → 112.0 MiB`) via single-slot buffer allocation.
- Added Windows 11 above-lock (`LockApp.exe` / `LogonUI.exe`) occlusion detection in `--self-test` so automated live WGC self-tests stay deterministic whether the desktop is unlocked or locked.

## December 17, 2026 · Portable r10 Slipstream

- Promoted the 7-stage heterogeneous `O=3` boundary + `O=2` interior partition (`--partition-a640`, default on) for unified stock Preset A 640×360 conversions and the `e2d4` outer Swin strip schedule for Preset A 448×256. In the full 5-grid Preset A unified ladder on X2 Elite Extreme, `g_640` dropped from 122.48 to **78.70 ms** median (`79.18 ms` p95, **0.00 MiB** spill, `-35.8%`), `g_448` fell from 37.09 to **35.29 ms**, `2x_384_640` measured **107.68 ms**, and all `2880×1800` overlay renders matched the monolithic control byte-for-byte. Pass `--no-partition-a640` to keep monolithic `O=2`.
- Added native zero-copy FastRPC ION `QnnPartition` execution and `2x` chain benchmarking (`g_384->g_640`, `g_512->g_640`, `g_640->g_640`) to `teacher_v35_unified_bench.exe` (`--bench-multi`, `--infer-graph`, `--infer-all`).
- Added the [Dragonfly V81 hardware study](DRAGONFLY_V81_STUDY.md): 8-way signed Preset A + Preset B QHAS Schema 1 Optrace breakdown in `v81_trace.py` (`Q·Kᵀ` vs `P·V` Crouton layout tax, HVX/HMX/DMA stalls, 8-HVX wave efficiency), analytical Crouton/HMX/UDMA ranker and pre-compile graph linter (`scripts/dragonfly_v81.py --lint`), Preset A/B `--control` paired replay in `scripts/gap_replay.py`, and the zero-personal-path `scripts/handoff_report.py` diagnostic tool.
- Added [compiled V81 profiling and Q/K experiments](V81_COMPILER_PROFILE.md) to the developer tuner. The optional diagnostics use isolated contexts and preserve the existing release gates. See the [decoder scheduling results](DECODER_STUDY.md) for the A544, A448 and A512 trials.

- Added [Neural history](NEURAL_HISTORY.md) to Tools, with a Compact toggle and direct mix choices. The option uses T4 and starts off with 25% selected. Preferences and pinned profiles remember each model family separately. Other variants remain available through `--neural-lab`.

- Park the full or Compact panel at the taskbar with the grip and lens accessible. Click **Raise** to recover the controls. The ticker pauses while hidden.
- Enlarged the grip, aligned the main switches, grouped live telemetry into fixed columns and removed Compact's duplicate docking button.
- Added an [opt-in Async timing experiment](SLIPSTREAM.md), a breakdown of the oldest accepted corrections, and paired local player and Preset A validation tools.
- Reduced repeated work in the ARM64 four-tap compositor by gathering eight output pixels from a table of rounded half-precision samples.

## December 16, 2026 · Portable r9 Glass

- Added a [dockable lens](../QUICKSTART.md#dockable-lens-and-ticker) and a scrolling telemetry and tips display. **Lens** cycles through 1×, 3× and off. Drag the glass away or click **Float**. Double-click to dock it again. Both sizes show the scene at its original scale.
- Centered the docked glass over the panel at both sizes. The translucent V-cut now curves around the corners with continuous highlights, soft reflections and a clear center.
- The panel opens in lens-only mode when the full-screen effect is off. The preview uses a two-pass preset at 100% strength and 1.75× Boost. Switching on **Effect** folds the lens and uses the player's settings.
- Smoothed the glass and flame boundary. Cached the filtered flame artwork across size changes and combined pixel copying and blending into a single pass. The ARM64 renderer blends only the tinted spans and skips redraws when the pixels under the glass stay unchanged.
- Added per-round delivery checks and comparable energy readings to the [Async cadence comparison](PIPELINE_TUNING.md#async-input-timing).
- Improved [drag rendering](OVERLAY_PLAN.md#lens-rendering-and-verification) by reusing the bitmap and reading the completed frame directly. The preview wakes on new frames or movement and pauses neural work when the glass misses the capture target.
- Fixed repeated window reordering when the lens or ticker was visible. The panel and ticker stay opaque while the glass keeps its transparency and reflections.
- Added the [performance dashboard](PERFORMANCE.md) for player history, schedule comparisons, foveated grids, Async correction delivery and 4K stills.
- Added [fixed 1× grids](../QUICKSTART.md#which-grid-runs) for Sync 448 and 512. Choose 384 or 320 in Fovea, check the effective center in the footer and save the choice per game. Existing profiles use Step.
- Corrected Sync work estimates for cached redraws and mixed pairs that reuse the first pass. Tools shows a dash for unavailable TOPS/W and no longer substitutes display FPS for missing inference rates.
- Accelerated [NEON input packing](PRESET_B_NPU_KERNELS.md#input-quantization-on-oryon) for A and B. The new `lift_equiv` check compares every installed grid to the reference lift.
- Added [optional Async timing](PIPELINE_TUNING.md#async-input-timing) for longer inference times. `--compare-cadence` measures the delay before inference, age on first use, age across presentations and fresh correction rate.
- Added a [per-round QNN p95 budget](PIPELINE_TUNING.md#limit-qnn-execution-time), calibration rejection reasons and [additional A384 and B640 schedule searches](NPU_STRIP_TUNING.md#near-the-30-ms-budget).
- Added [Preset B compiler-order trials](NPU_STRIP_TUNING.md#finalization-order-results). Finalizing 640 and 384 first improved 640 throughput in sustained replay but slowed smaller grids. The standard conversion order remains unchanged.
- Unified the full panel around [five tabs](../QUICKSTART.md#panel-guide), a model picker, persistent controls, grouped presets, hover guidance and single-slider reset. Compact and the mini pill keep their dimensions.
- Added live fresh-correction and suppression counters to Tools. The panel now polls power only when showing it. Timing averages reset periodically even when console logging is disabled.
- Added [replay comparisons](PIPELINE_TUNING.md#matching-and-confidence) for resolution-aware matching and confidence weighting. Timed runs exercise the real NPU. A separate fixed-cadence comparison reuses the same correction for each policy. Neither experiment changes live motion or installs an Auto profile.
- Documented [Preset A graph scheduling](PRESET_A_GRID_STUDY.md), [memory movement](PACKED_INTERIOR.md) and the [fidelity checks](FIDELITY_RESULTS.md). The combined A448 and A640 trial stays local. Standard conversions and bundled defaults are unchanged.

## December 15, 2026 · Portable r8

- Added [window capture timing](../QUICKSTART.md#window-capture-timing). **Async only** requests a 1 ms minimum where supported. Sync defaults to Windows timing. Choose **System** to restore r7 timing.
- Added experimental **Adaptive** and **Eco** modes. Both can limit sustained high refresh and skip a blocking wait on repeated frames. Battery savings remain unverified.
- Added a [pass inspector](../QUICKSTART.md#pass-inspector) with separate input previews, protected-region outlines and paired Async inspection.
- Added optional [pipeline calibration](PIPELINE_TUNING.md) for Sync and Async. **Tools → Auto: CAL** can step between measured choices and return to ordinary Auto under sustained overload.
- Session reports distinguish game submissions, displayed frames, overlay updates and fresh corrections. They show stage timings, suppression causes and per-grid counts. Sparse source timestamps no longer produce latency estimates.
- Added a [source-only DX11 benchmark](PIPELINE_TUNING.md#adaptive-capture) and a [pan recovery experiment](PIPELINE_TUNING.md#pan-recovery-experiment) for replay. Experimental matches cannot be installed into Auto. [Early refresh](PIPELINE_TUNING.md#low-frame-rates-and-early-refresh) remains off by default.

## December 15, 2026 · Portable r7

- Added [two-pass Foveated NR](../QUICKSTART.md#two-pass-foveation) in the Fovea tab. Choose a compressed first pass or compress both, preview the grid choices and save a mode per game. Existing profiles default to **1x only**.
- First-pass foveation now works in Async with [Local Motion Compensation](../QUICKSTART.md#async-with-local-motion-compensation). The Fovea tab shares the Tools motion switch. The second input stays uniform. See [matched-grid comparisons](COMPOSITOR.md#equal-grid-fidelity-study).
- [Photo finish](https://wildbiftek.github.io/HexEn/) now has three interactive comparisons. The README links to the sliders and the portable ZIP still excludes game imagery.
- Aligned the first correction to the second input through cached coordinate tables. Both model families reuse existing graphs. [Replay results](COMPOSITOR.md#two-pass-sampling) cover timing, fidelity and preliminary energy measurements.

## December 15, 2026 · Portable r6

- Added optional [Foveated NR](../QUICKSTART.md#foveated-nr-experimental) for single-pass Sync. The Fovea tab controls the protected center, packed-input preview and outline. Eligible presets use one smaller installed graph. Ordinary sampling remains the default.
- Pin App stores the center size, offset and enable switch. Outline and preview stay out of profiles and snapshots. Async, 2×, tiled 4K and incompatible grid pairs resume uniform sampling.
- The panel and batch results distinguish the selected preset from the working grid. The [self-test](../BUILD_AND_PUBLISHING.md#check-the-fovea-tab) checks geometry changes, still-frame updates and the return to uniform output.

## December 15, 2026 · Portable r5

- Added a download button, compatibility checklist and three matched Kingdom Come: Deliverance II comparisons to the [online README](https://github.com/Wildbiftek/HexEn#photo-finish). The portable ZIP excludes game images. The comparison check accepts only the three reviewed files in the repository.
- Added automated Windows tests without weights on pushes and pull requests. The host compiler probe and path checks now handle the hosted Windows environment.
- The r5 tag identifies the source used to build the unsigned ARM64 package. The inference and overlay code is unchanged from the refreshed r4 build. Existing r4 users can keep their compiled models.

- File Explorer and the Windows tray now show the red X inside a hexagonal loupe with a transparent background at 14 sizes from 16 to 256 pixels.
- The portable builder and project health checks now verify the MinGW-w64 runtime, winpthreads and LLVM notices against the toolchain copies. A missing or modified notice blocks packaging.

- Clarified the scope of the MIT license, authorized weight import and local model handling. Corrected the Python and QAIRT setup guidance and distinguished GPU shader use from end-to-end frame time.
- Added a [security policy](../SECURITY.md), [contributor guide](../CONTRIBUTING.md) and GitHub forms for bugs, performance reports, features and private vulnerability reports. Future portable builds include both guides.

## December 14, 2026

### Portable release · Player 3 has entered the race

- Added a [Grand Prix ASCII intro](images/hexen_grand_prix.svg) to the README with a scrolling message, a sunset circuit and a hidden text-mode BBS scene. The intro stays still when reduced motion is requested.
- Updated the [HexEn banner](images/hexen_logo.png), [wordmark](images/hexen_logo_wordmark.png) and [1280 × 640 social preview](images/hexen_social_preview.png). The red X and green rings ship in [14 icon sizes](../native/hexen.ico) from 16 to 256 pixels. The [landing page](../README.md) doubles as an arcade racing manual.
- Rebuilt the Windows ARM64 overlay and model compiler with QAIRT 2.53.0.261127. Verified the extracted package, prebuilt binary selection and first-run import prompt. The local test suite passed 222 tests and skipped 13. A clean copy without local models passed 206 tests and skipped 26. Project health and model fidelity checks passed.
- Tightened the [publication checks](../BUILD_AND_PUBLISHING.md#52-manual-dry-run-inspection-of-what-git-would-publish) for staged and untracked files, extra media, disguised binary data and personal paths in HTML and SVG. The portable builder checks the approved logo files and icon by SHA-256.

### Hexagon performance and energy

- Promoted the [centered B512 decoder layout](NPU_STRIP_TUNING.md#centered-b512-production-validation) for fresh stock unified Preset B imports. It mixes two-row and five-row strips. Existing compiled models keep their layout until [upgraded](NPU_STRIP_TUNING.md#validate-a-complete-stock-ladder).
- In six alternating rounds on X2 Elite Extreme, the centered layout won all six at both 1× and 2×. Single-pass median fell from 14.033 to 13.874 ms (1.13%) and p95 from 14.240 to 14.054 ms. Two-pass median fell from 28.003 to 27.852 ms. All 120 raw outputs and 240 temporal renders matched exactly across five grids and twelve presets.
- Allowed equal or lower spill allocation in the full-ladder promotion check. B512 held at 13.5625 MiB. The target must still improve its median by at least 1%, win at least 75% of rounds and hold or improve p95. Added paired replay checks for pacing, correction age, fresh updates and energy when reliable readings are available.
- In four paired 1× B512 replays, median NPU energy per fresh correction fell 0.92% and SoC energy per fresh correction rose 4.15%. The 2× changes were +2.16% and +2.45% respectively. These are headless measurements. Battery life and live game FPS remain unverified.
- The [earlier full-ladder comparison](NPU_STRIP_TUNING.md#complete-ladder-results-on-x2-elite-extreme) introduced tuned A512, A640 and B512 schedules. A640 improved from 140.39 to 122.42 ms and B512 from 14.58 to 13.86 ms in that run. B448 stayed unchanged after six challengers fell short.
- Verified the [five-grid Preset A ladders](NPU_FFN_TUNING.md#full-preset-a-ladder-verification), including the 512 improvement and the small 640 slowdown.
- Added [exact reuse on scene returns](PRESET_B_NPU_KERNELS.md#returning-to-a-repeated-scene) in real-time Sync on A and B. Preserved valid history at partially exposed borders in opt-in reprojection.
- Extended exact scene returns to Async. Moved NPU wakeup after cache lookup. Added battery discharge and per-round comparisons with bypass.
- Added [matched QNN sessions](NPU_DEADLINES.md#matched-qnn-sessions) with separate game and source intervals, duty-frame counts, gross energy per correction and per-run checkpoints.
- Added [full-ladder validation](NPU_STRIP_TUNING.md) and per-fresh-correction graph and CPU timing to the QNN session report.

### Motion, image controls and capture

- Added **Compact** controls, **Image** sliders, tuning comparisons and **Capture** recovery in the native overlay. The tray can retry capture and select a route while the effect is hidden. See [the quickstart](../QUICKSTART.md#tuning-the-picture).
- Fixed attachment retry after a failed monitor fallback, discarded stale frames when changing targets and repaired the Skyrim fullscreen warning. Added a [windowed DX11 test](GAME_COMPATIBILITY_DLSS45_AND_HOOK_PATTERNS.md#dx11-regression-test) for legacy and flip swapchains.
- Added optional [Local motion for Async](ATTENTION_AND_TEMPORAL.md#local-motion-for-async) in the overlay Tools menu, saved preferences and app profiles. Added a NEON kernel benchmark, independent foreground/background checks and the `async_local` comparison arm.
- Added [automatic two-pass scheduling](ATTENTION_AND_TEMPORAL.md#two-pass-correction-age) for uncapped Async with local motion or reprojection. After repeated scene mismatches, the worker can wait up to 5.5 ms for fresher input while presentation continues. In a 60 Hz B512 cut sequence, displayed correction p95 age fell from 68.10 to 51.61 ms. Fresh corrections fell from 9.22 to 8.96 per second. Use `--no-fresh-pair` to restore immediate pickup.
- Extended [optional Async alignment](ATTENTION_AND_TEMPORAL.md#async-scene-changes-and-correction-age) to suppress stale corrections after cuts and catch near-ready results. Preserved Sync and the default Async policy.
- Accelerated [motion alignment](ATTENTION_AND_TEMPORAL.md#december-14-motion-checks) and added a stricter fallback for larger diagonal pans in the opt-in filter.
- Added capture timestamps, source age, p99 correction age, suppression and late publication counts to the [QNN session report](NPU_DEADLINES.md#measuring-correction-age). Fixed the simulated display using an edit before it was available.

### Tray and installation

- Added [tray mode](../QUICKSTART.md#tray-mode) with a paused start, single-instance controls and an optional native desktop executable. The compact panel puts model selection and extra tools in expandable sections.
- Added first-run setup without a model and a right-click weight importer that stages new real-time bundles before installation.
- Fixed the native double-click startup failure with QNN error 14001. Added `--check-tray` and a fresh-install check for release builds. A running tray can stay open during a rebuild. Reopen it to load the update.
- Staged command-line model replacements, preserved rollback copies and isolated optional research imports.
- Added `--finish-preseta` for the full five-grid build with verification, a single-build lock, and reversible installation.

### Developer tools and experiments

- Added [fixed-shape optimization experiments](SOFTWARE_DISTILLATION.md) and a [shifted decoder probe](NPU_STRIP_TUNING.md#shifted-decoder-follow-up) to screen new layouts before full-ladder validation.
- Extended the [QNN strip tuner](NPU_STRIP_TUNING.md#december-14-results-on-x2-elite-extreme) with parallel compilation, serialized timing and optional full-resolution render checks. Selected single graphs reduced median latency by 4.6% at B512 and 13.5% at A640. Retained stock at B640.
- Added [unattended GGML attention tuning](GGUF_FULL.md) through `HexEn-Tune.cmd` or `--gguf-tune`, with a resumable local report, accuracy checks and separate device profiling.
- Extended the separate GGML path to the [complete stock A and B 1x networks](GGUF_FULL.md) at all five grids. Added matched QNN fixtures, independent operator replay and a checked comparison runner.
- Added a [separate GGUF backend prototype](GGUF_BLOCK.md) for Preset A block 0 and the four-block first encoder stage. Added checked kernel sweeps, shifted-window gathers, graph buffer reuse and batched flash attention. Hexagon is required unless a diagnostic is requested explicitly. Plain and FlashAttention paths share a common input/output layout and a saved reference can check both.
- Added the `--ggml-bench` kernel suite with four FFN schedules, three attention variants and optional QNN shape controls. GGUF files are excluded from source control and portable packages.
- Evaluated the signed [GGML sweep](GGUF_FULL.md#should-ggml-replace-qnn) and added an explicit bias plus unmasked softmax trial. Kept QNN as the game backend.

## December 13, 2026

- The flag-free launcher prefers a matched QAIRT V81 runtime when the parent has no DSP path. Explicit runtime choices remain available.
- The panel groups models and pass counts, shows mixed resolutions with arrows and labels capture denials. Capture retries are rate-limited.
- [Windows power](NPU_DEADLINES.md#windows-power-and-capture) now includes a read-only HWiNFO fallback and a standalone diagnostic. Timed runs can opt into native sampling.
- [GGML kernel experiments](GENIEX_GGML.md) compare a pinned GenieX build with the latest upstream scheduling changes in an isolated process. The overlay stays on QNN.
- Six older test modules were combined into three around HTP boundaries, block layouts and image comparisons. Added checks for power data validity, source continuity, GGML settings and runtime selection.

## December 12, 2026, follow-up

- **DLL loading.** The overlay, native benchmark, Python launcher and conversion path ignore legacy SDK paths in session metadata. Use `QAIRT_SDK_ROOT` or `QNN_SDK_ROOT` with an absolute trusted path, a project or portable SDK installation, or the standard Qualcomm installation. Conversion also accepts `--qnn-sdk`. QNN uses one SDK per process, with restricted Windows dependency searches. FastRPC binds only the driver already loaded from the Windows DriverStore. Missing FastRPC falls back to copied buffers. Trust the installation and model source. This change does not validate arbitrary model binaries.
- **Mixed passes.** A byte-identical first grid can reuse the corresponding raw U16 result when the second grid changes. The bridge and pass two still run. See [the mixed-grid test](PRESET_B_NPU_KERNELS.md).
- **Energy.** Added [opt-in per-correction telemetry and alternating trials](NPU_DEADLINES.md#measuring-energy-in-a-game). Power sampling stays off on the normal launcher path.
- **Visual stability.** The optional [camera-pan filter](ATTENTION_AND_TEMPORAL.md) checks a fallback candidate for odd shifts. The [CPU comparison](ATTENTION_MODES.md#reference-fidelity) now includes Preset A.
- **Compiler scheduling.** Added the [A512 decoder band sweep](NPU_FFN_TUNING.md) and an opt-in `--a512-d4merge16` option for `scripts.attention_modes`. The ladder verifier checks all five resolutions, twelve preset bindings, stock U16 parity, full-resolution renders with a supplied frame list, and separate graph and chain timing.

## December 12, 2026

The original five-resolution models remain available. The default launcher keeps stock attention and the existing temporal filter. The new attention variants are separate local builds. Portable packages contain the tools to build them and no model weights.

### Gameplay and rendering

| Area | Change | How to use it |
| --- | --- | --- |
| [NPU deadline](NPU_DEADLINES.md) | Real-time Sync starts in BURST and can request duty cycling after qualifying at the source frame rate. The 60 Hz guard is on by default. Async and tiled modes suspend it. | Press **Insert** to set the rate. Use `--no-npu-deadline` for a BURST control. |
| [Preset B kernels](PRESET_B_NPU_KERNELS.md) | New W4 320 builds use two-row Swin strips. Eligible `2x_320` uses 800 µs fixed RPC polling. The same-grid bridge fuses correction and input preparation. | Older bundles retain their existing schedule. Both explicit polling flags override automatic selection. |
| [Exact reuse](PRESET_B_NPU_KERNELS.md) | Unified Sync and Async reuse the last U16 result only when all required grids match and the graph history is valid. Temporal decoding and composition still run. | Compare executed and reused calls in session telemetry. |
| [Oryon compositor](COMPOSITOR.md) | Reuse horizontal indices, gather adjacent RGB samples with NEON table lookups, restrict plain loupe work to intersecting blocks and round signed edits before addition. Capture timeouts now count toward the 500 ms idle policy. | Automatic. Corrected rounding can change pixels by one 8-bit level. |
| [Global attention](ATTENTION_MODES.md) | Added stock, narrow and clipped selection to conversion, onboarding, the launcher and model-family tabs. Explicit launch choices preserve the saved game family and preset. | Use `--attention narrow` or `--attention clipped`. Both families have local 320 and 384 builds covering five pass combinations. |
| [Temporal reprojection](ATTENTION_AND_TEMPORAL.md) | Align the previous edit and proxy on confident pans. Reject exposed borders and reset history on hard cuts. The network input stays in reset mode. | Opt in with `--temporal-reprojection`. Check for trails on independently moving objects. |

### Reliability and installation

- **Model switching.** The worker owns the session and engine together. It checks metadata before teardown, restores the previous model on failure and preserves a newer pending selection. If both loads fail, it records both errors and stops before display recovery. The live test verified rollback output, retry and clean termination.
- **First launch.** Windows ARM64 detection now uses the standard library. PowerShell handles a missing or incomplete environment and keeps setup output separate from JSON. NumPy, Pillow and SciPy remain the runtime dependencies. ONNX, ONNX Runtime and psutil load only for research operations that use them.
- **Portable builds.** Smoke tests hide the optional research stack, run the five CLI help or diagnostic paths and check prebuilt resolution. When ZIP extraction makes source files look newer, the launcher and converter compare the original source and executable hashes recorded in `bin/BUILD_INFO.json`. A local source edit can still trigger a rebuild.

### Profiling and decisions

- [Swin strips](NPU_STRIP_TUNING.md), [FFN scheduling](NPU_FFN_TUNING.md) and [QK layout](ATTENTION_MODES.md#swin-qk-and-memory) now have isolated comparisons with output checks. The alternative QK packing, strip-local projection and FFN experiments remain outside the default graphs.
- **A 320 control.** Fresh stock reached 20.929 ms versus 23.612 ms for the earlier ladder. All 24 output tensors matched. The rebuild changed context grouping, so its 11.4% latency reduction cannot be credited to the new kernel. The [comparison instructions](ATTENTION_MODES.md) include the separate control bundle.
- **B 384 fidelity.** Narrow averaged 46.70 dB versus 45.61 dB for stock on the CPU reference comparison. It was closer on 18 of 20 inputs. This is reset-frame proxy RGB. Preset A still needs a comparable image-quality study.

### Verification and limits

The final local run passed 143 tests, including the live model-switch regression, and all project health and algebraic parity checks. The unpacked ZIP bootstrapped with locally supplied wheels, resolved both prebuilt binaries without a compiler and exported a 4,111-node B 320 graph with the local QAIRT SDK. The test did not exercise a public package download.

Windows denied live desktop duplication in the overlay self-test. The power counters were unavailable. The timing and image results do not establish in-game FPS or energy savings. See the [engineering playbook](HEXAGON_V81_X2EE_DLSS5_SOTA.md) and [silicon review](SNAPDRAGON_X2_EE_SILICON_REVIEW.md) for the measurement context.
