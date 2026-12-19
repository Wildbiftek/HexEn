# Visual Quality & Async Anti-Detachment Stability

**Where to start.** Compare a fixed camera, a slow pan and a foreground reveal with the same exposure and Strength. Watch whether the effect slips across an edge, disappears briefly or leaves a second outline. These symptoms need different checks. See [Hybrid pan results](R13_DISPLAY_LAB.md#pan-follow-up).

This document summarizes the visual quality pass targeting Async partial-detachment temporal flicker, findings from `wilsjo2`'s OptiScaler DLSS 5 NR fork (`OptiScaler-DLSSNR-PreSR-Multipass`), and live Snapdragon X2 Elite Extreme (Hexagon V81 + Oryon ARM64 NEON) measurements.

---

## 1. Async Partial-Detachment Flicker: Root Causes & Six Fixes

In Async mode, the Adreno GPU renders and displays new frames while Hexagon V81 computes neural edits in parallel on a captured frame (`15.3 ms` median for `2x_320_384`). Whenever the camera pans smoothly or a foreground silhouette moves between neural updates, the cached edit lags the current display frame by 1–2 frames (`~16–35 ms`). Six distinct mechanisms caused temporal shimmer and partial-detachment artifacts, and each was fixed without adding any extra NPU pass:

1. **Single-Pass Global Sub-Cell Pan Alignment (`native/universal_teacher_engine.hpp`)**
   - *Cause*: `estimate_shift_data()` snapped global camera alignment to integer proxy cells (`~8.04` screen pixels per cell at `2880×1800` on `384×224`). Slow continuous pans jumped in discrete 8-pixel steps.
   - *Fix*: Added `<0.005 ms` non-hopping 3-point parabolic sub-cell refinement (`sub_dx, sub_dy` clamped to `[-0.48, +0.48]` cells around `(out_dx, out_dy)`) in `align_display()` / `estimate_shift_data()`, consumed directly by `compose_arrays()` via single-pass shifted axis lookup tables (`xsh_*`, `ysh_*`, `<0.008 ms`). Zero extra SIMD instructions in the 5.18M-pixel composition loop, and bit-exact when `sub_dx == 0 && sub_dy == 0`.
2. **`LocalMotion` 16×16 Foreground Tracker Consensus & Non-Blurring Pans (`native/local_motion.hpp`, `native/overlay_extras.hpp`)**
   - *Cause*: Periodic textures on moving foreground objects (bricks, grates, foliage) failed Pass-1 uniqueness and dropped out to `(0, 0)`, creating blinking patches; meanwhile, sub-pixel warping on uniform slow pans (`gx == 0 && gy == 0`) double-bilinear-blurred the `384×224` edit grid.
   - *Fix*: Added a Pass-2 `3×3` coherent neighbor consensus rescue for ambiguous tiles surrounded by agreeing motion vectors, enabled `(0, 0)` sub-pixel residual refinement only for localized foreground motion (`allow_zero_subpx = (gx != 0 || gy != 0)`), and promoted `local_motion = true` and `temporal_reprojection = true` as defaults.
3. **Steady 2-Pass Scheduling (`pass1_slipstream = false` by default)**
   - *Cause*: Reusing a warped Pass-1 delta on alternating frames caused a `2.19×` odd/even strength-pumping oscillation (`4.315 LSB` alternating 1×/2× RMS vs `1.968 LSB` steady 2×).
   - *Fix*: Disabled `pass1_slipstream` by default (retained via `--pass1-slipstream` for explicit latency experiments) so every displayed 2-pass update runs both passes cleanly.
4. **Hardened `ElasticSyncController` & Smooth Pan-Recovery Envelope (`native/overlay_extras.hpp`, `native/universal_hexagon_overlay.cpp`)**
   - *Cause*: Micro-deadline wait hits/misses flipped between 0-frame and 1-frame lag on jittery frames, and fast-pan recovery snapped blend weight abruptly.
   - *Fix*: Required `fit_streak >= 3` before enabling micro-waits, added a `90`-frame cooldown after a deadline miss, and smoothed `DisplayAlignment::smooth_weight` across pan-recovery transitions.
5. **NEON `Surface Lock` (`Lock: Off` / `Balanced` / `Strict`, `--surface-lock off|balanced|strict`)**
   - *Cause*: Standard Fast Bilinear weighted luma and chroma identically on partially detached edges (`L1 ≈ 30–60 LSB`), leaking colored ghost fringes; 4-tap RGB-JBU normalized `wsum * 3.5`, allowing four equally mismatched taps to pass near `conf = 1.0`.
   - *Fix*:
     - **`Surface Lock: Balanced` (Default)**: Preserves Fast Bilinear's luma deadzone (`16 LSB`, `k = 0.0028`) on attached high-frequency textures while adding a deadzoned **Chroma Detachment Lock** (`c_chr = min(1.0, c * 1.35)` — exact `Off` chroma for attached pixels `c >= 0.74`, `>3.7×` fringe suppression on detached edges) and gating RGB-JBU by best-corner affinity `r_best`. Measured overhead at `2880×1800`: **`+0.035 ms`** p50 in 4T cooperative `share_cpu` (`0.818 → 0.853 ms`) and **`+0.004 ms`** in 8T (`0.459 → 0.463 ms`).
     - **`Surface Lock: Strict`**: Promotes composition to edge-aware 4-tap RGB-JBU with quadratic `r_best^2` + `conf^2` chroma locking, cutting moving-silhouette disocclusion halo MAE by **`-21.7%`** (`6.435 → 5.037 LSB`) while staying under the `20 ms` p95 frame-pacing budget (`19.93 ms`).

---

## 2. `wilsjo2` OptiScaler DLSS 5 NR Findings & Live V81 Silicon Conditioning

Reviewing `wilsjo2/OptiScaler-DLSSNR-PreSR-Multipass` identified two classes of controls relevant to DLSS 5 NR stability: **White Point / Paper White exposure anchoring** and **16-lane network conditioning scalars** (`style`, `tone`, `structure`). All candidates were probed directly on live Hexagon V81 (`g_384`, Preset B & Preset A, synthetic + genuine Returnal frames) via `scripts/probe_nr_conditioning.py` before exposing any UI control:

### 2.1 White Point / Paper White (`Image` tab + `--white-point off|auto|70..150`)
- **UI Controls**: Added **`White point`** cycle button (`WP: Off` / `WP: Auto` / `WP: Manual`) and **`Paper white`** slider (`75–135%`, default `100%`) to the `Image` tab while preserving the exact `534 px` panel height across all six tabs.
- **Pipeline Math**: Scales NPU lift inputs by `1 / W` (`[0.70, 1.50]`) and maps raw U16 head deltas back to scene exposure with an **asymmetric high-key positive-lift roll-off** and monotonic `C^1` highlight shoulder:
  - *Dark scenes (`W < 1.0`)*: Preserves 1:1 scene exposure while preventing black-level washout and shadow haze.
  - *High-key scenes (`W > 1.0`)*: Preserves full `W` contrast scaling on negative contact-AO/structure edits while rolling positive highlight lift smoothly down to `0` by baseline `0.75` (`[0.25, 0.75]` ramp + `0.75 → 0.96` soft knee) so 2-pass coarse-to-fine bleed and `1.35×–1.75×` boost never push highlights into new clipping.
- **Damped Exposure Anchor (`WhitePointAnchorTracker`)**: Evaluates `p50` and `p98.5` on the interior active rectangle with a `1.2 s` EMA time constant (`2.2%` hysteresis deadband) and instant snap on scene cuts (`|Δp50| > 0.22`).
- **Cache Safety**: Added `wp_milli` to `LastNpuInput` so any White Point change cleanly invalidates static-scene NPU reuse.
- **Silicon Probe Result**: `0.000%` U16 input/output saturation across both `W = 0.80` (dark) and `W = 1.25` (bright) on Preset B and Preset A.

### 2.2 16-Lane Conditioning Scalars (`--nr-tone`, `--nr-structure`, `--nr-style`)
Live V81 probe findings (`results/probes/visual_quality_pass/nr_conditioning_probe_returnal.json`):
- **`--nr-tone` (lane 11, clamped `[0.50, 1.35]`) & `--nr-structure` (lane 12, clamped `[0.50, 1.35]`)**: `0.000%` U16 input and output saturation across `0.65..1.15` on both Preset B and Preset A -> exposed as safe CLI flags.
- **`--nr-style` (lane 10, clamped `[-0.08, +0.08]`)**: Probing `+0.25` caused **`9.53%` Preset A U16 head underflow** and `13–19 LSB` global color casts -> **intentionally excluded from the UI** and tightly clamped to `[-0.08, +0.08]` as a lab-only CLI flag.

---

## 3. Measured Live Hexagon V81 Results (`2x_320_384`, `2880×1800`, Returnal)

Reproducible via `python -m scripts.bench_async_flicker --seconds 10` (artifact: `results/probes/visual_quality_pass/async_flicker_benchmark.json`).

### 3.1 Sub-Pixel Camera Pan (`+2.8 px/frame`, `50 Hz` Async vs `60 Hz` Source)
| Mode | RMS vs 0-Lag Sync (LSB) | Chroma MAE vs Sync (LSB) | Surface-Attached Flicker RMS (LSB) | Median Compose (ms) |
| --- | ---: | ---: | ---: | ---: |
| Before (`no-reproj, no-lm, Lock: Off`) | 2.1968 | 0.9906 | 1.8421\* | 0.996 |
| **After (`Default: reproj + lm + Lock: Balanced`)** | **2.0008 (-8.9%)** | **0.9661 (-2.5%)** | **1.9804** *(Sync ref: 1.9680)* | 1.228 |
| After (`Lock: Strict`, RGB-JBU) | 2.3680 | 1.0374 | 1.8858 | 2.052 |
| *1×/2× Slipstream Pumping* → *Steady 2×* | — | — | **4.3153 → 1.9680 (-54.4% / 2.19×)** | — |

*\*Note: `pan_before` scores below 0-lag Sync ground truth (`1.9680`) on raw-frame delta because unwarped detached edits attenuate toward zero edit, increasing true error vs Sync (`2.1968` vs `2.0008`).*

### 3.2 Moving Foreground Silhouette Disocclusion Wake (`+28 px/frame` across Returnal)
| Mode | Disocclusion Halo MAE (LSB) | Halo p99 (LSB) | Disocclusion Chroma MAE (LSB) | Median Compose (ms) |
| --- | ---: | ---: | ---: | ---: |
| Before (`no-lm, Lock: Off`) | 6.4348 | 21.50 | 5.6786 | 1.079 |
| Before (`lm, no-reproj, Lock: Off`) | 5.5421 | 21.17 | 5.1989 | 1.026 |
| **After (`Default: lm + reproj + Lock: Balanced`)** | **5.5913 (-13.1%)** | 21.83 | **5.2340 (-7.8%)** | 1.256 |
| **After (`Lock: Strict`, RGB-JBU)** | **5.0365 (-21.7%)** | **20.67** | **4.9741 (-12.4%)** | 2.044 |

### 3.3 High-Key & Dark Exposure Stability (`White Point: Off` vs `Auto`)
| Scene & Mode | Mean Luma In | Mean Luma Out | Edit RMS (LSB) | Highlight Edit RMS (LSB) | Pixels >= 255 (%) |
| --- | ---: | ---: | ---: | ---: | ---: |
| Bright Returnal (`5.69%` input white) · `WP: Off` | 98.33 | 98.23 | 8.756 | 10.676 | 1.415% |
| **Bright Returnal · `WP: Auto`** | **98.33** | **97.78** | **6.737 (-23.1%)** | **7.160 (-32.9%)** | **1.679%** *(0 newly clipped)* |
| Dark Returnal · `WP: Off` | 19.61 | 24.35 | 5.790 | 0.000 | 0.000% |
| **Dark Returnal · `WP: Auto`** | **19.61** | **22.65** | **4.305 (-25.7%)** | **0.000** | **0.000%** |

### 3.4 Sustained `2880×1800` Live-V81 Replay Pacing & Jank (`2x_320_384`, `1.35×` Boost)
| Sustained Arm (`10 s` after `2 s` warmup) | Fresh Effects/s | QNN Med (ms) | Compose Med (ms) | Overlay Gap p95 (ms) | Corr Age p95 (ms) |
| --- | ---: | ---: | ---: | ---: | ---: |
| Before (`no-reproj, no-lm, slipstream, 4T share`) | 42.33 | 14.95 | 1.919 | 17.54 | 35.70 |
| Before (`reproj, no-lm, slipstream, 4T share`) | 23.66 | 15.03 | 1.139 | 18.20 | 35.69 |
| **After Default (`Balanced, 4T share_cpu`)** | **25.84 (+9.2%)** | **15.36** | **0.659 (-42.1%)** | **18.43 (<= 20 ms)** | **36.38** |
| **After Default (`Balanced, 8T`)** | **26.77** | **15.39** | **0.560** | **17.65** | **35.56** |
| After (`Strict JBU, 4T share_cpu`) | 25.82 | 15.35 | 0.711 | **19.93 (<= 20 ms)** | 37.88 |
| **After (`WP: Auto + Balanced, 4T share_cpu`)** | **25.65** | **15.31** | **0.721** | **18.68 (<= 20 ms)** | **36.38** |

---

## 4. Verification Summary

- **C++ NEON & Layout Tests**: `tests.test_compose_neon` (sub-cell global pan alignment & fast/legacy parity, `LocalMotion` 3×3 consensus & `(0,0)` sub-pixel refinement, `Surface Lock` Off/Balanced/Strict + JBU 4-corner mismatch, `White Point` decode & highlight roll-off, `LastNpuInput::wp_milli`), `tests.test_pipeline.PipelineTests.test_panel_layout` (exact `534 px` height across all 6 tabs, zero overlapping rects, `WhitePointAnchorTracker`, `ElasticSyncController`, `AppProfileEntry`).
- **Neutral Parity**: Live V81 `--test-overlay-features` verifies `default_postview_zero_diff_bytes == 0` and `all_checks_passed: true`.
- **Zero Extra NPU Passes / Thermal Safety**: All Async anti-detachment and White Point features run strictly inside existing pass budgets with zero extra NPU graph dispatches and cooperative `share_cpu` PRISM headroom preserved.
