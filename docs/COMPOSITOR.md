# ARM64 composition and NPU idle behavior

## Choosing the compositor

Oryon handles the standard path, including Sync, monitor capture and
image tuning. In [Hybrid GPU](../QUICKSTART.md#hybrid-gpu), Adreno makes
the two input grids and reconstructs the output on the latest HDR window
image. Hexagon still runs both neural passes. A completed proxy can be
older than the image being shaded.

The standard swap chain adds two transparent rows. The opt-in
[opaque path](R13_DISPLAY_LAB.md#opaque-dxgi-candidate) presents the exact
window size and verifies capture exclusion. Windows may assign a hardware
plane. The CPU measurements below apply to the standard compositor.

## Foveated NR

The [peripheral compression design in Wilsjo2's OptiScaler fork](https://github.com/wilsjo2/OptiScaler-DLSSNR-PreSR-Multipass/blob/a8a7a950c9fc1fe553a28bc607149a1178fe1a95/docs/NR-SPATIAL-COMPRESSION.md) credits [Yuri Grib's spatial mapping](https://github.com/BeliyG3/optimizer-fps-dlss5/tree/64902dd6a02460e5f6b778504ec2a4005faf4d9c). HexEn uses the same idea with a fixed, manually positioned center. There is no eye tracking. The original game pixels stay at display resolution.

The reference is the selected 1× preset. In **Step**, the next smaller installed 1× grid must keep at least 80% of both dimensions. The engine fits the source aspect ratio to the reference and reuses available padding on the smaller grid. In each axis the center translates by a whole number of samples. For distance `d` outside it, the packed distance is `d / (1 + k·d)`, where `k` is the difference of the reciprocal packed and source margins. This preserves the slope at the boundary. The inverse changes the sign of `k`.

The worker builds forward and inverse coordinate tables on geometry changes. The four-tap NEON input sampler and existing Surface Match or RGB-JBU compositor use those tables. No additional neural pass is required. Preview and outline draw after snapshots. Changing the mapping clears temporal and exact-reuse state with the async producer paused. The static-pixel history gate remains available. Global temporal shift estimation is suspended on the warped grid because a constant pan changes scale near the edges.

### Fixed single-pass grids

In the source build, **1x Grid → 384** and **320** select an installed graph by width on Sync 448 and 512. The selected preset sets the reference sampling density. Missing targets, tiled presets, other 1× widths and Async 1× stay uniform. Two-pass policies are independent. Profiles store `single` as `"step"`, `"384"` or `"320"`. Missing or unknown values select Step.

A very wide protected region can leave almost no samples near an edge. For fitted reference length R and working capacity W, the protected length C must satisfy `W − C ≥ 3/8 × (R − C)`. The fixed modes cap each slider request at the largest whole percentage that meets this condition, after aspect fitting. This bound reserves samples across both margins combined. It does not guarantee a minimum local density at the outermost pixels. The footer and outline use the resulting map. Slider settings survive a change of preset. The ordinary Step and 2× policies keep their existing limits.

#### Preset A replay at 2880 × 1800

The Snapdragon X2 Elite Extreme ran the installed five-grid Preset A ladder through the normal player with Sync, eight threads, native composition, boost 1 and temporal weight 0.30. Four rounds alternated forward and reverse order with eight warm-ups and 20 timed frames per choice. Each timed frame made one inference. The numbers below pool 80 samples per row. Processing includes packing, inference, decoding and composition. Capture, presentation and the game are outside the timer.

| Reference → working grid | Protected width × height | Median QNN (ms) | Median processing (ms) | p95 processing (ms) |
| --- | --- | ---: | ---: | ---: |
| Uniform 320 | — | 21.31 | 23.52 | 24.16 |
| Uniform 384 | — | 29.22 | 31.75 | 33.25 |
| Uniform 448 | — | 38.07 | 40.64 | 41.88 |
| 448 → 384 | 60% × 60% | 29.23 | 31.60 | 32.91 |
| 448 → 320 | 60% × 60% | 21.39 | 23.49 | 24.24 |
| Uniform 512 | — | 48.16 | 51.08 | 52.49 |
| 512 → 448 (Step) | 60% × 60% | 37.72 | 40.15 | 41.41 |
| 512 → 384 | 60% × 60% | 29.24 | 31.66 | 32.72 |
| 512 → 320 | 51% × 46% | 21.36 | 23.44 | 24.09 |

All 80 frames for each fixed 320 choice finished processing under 30 ms in this run. Both fixed 384 options exceeded 30 ms at p95 for inference alone. Across runs, other system activity can increase tail latency.

For fidelity, two separate two-frame scenes compare each result to its **own full uniform reference**. The first two columns measure mean absolute RGB8 error inside the central 40% × 40% rectangle and everywhere outside. The last two measure the error in the signed frame-to-frame changes. Each scene has equal weight. Smaller is closer to that reference.

| Reference | Sampling | Center | Outside | Center change | Outside change |
| --- | --- | ---: | ---: | ---: | ---: |
| 448 | Uniform 320 | 2.443 | 2.407 | 0.992 | 0.925 |
| 448 | 448 → 320 | 2.830 | 2.671 | 0.818 | 0.798 |
| 512 | Uniform 320 | 1.811 | 2.171 | 0.746 | 0.802 |
| 512 | 512 → 320 | 1.812 | 2.164 | 0.648 | 0.663 |

For a 30 ms processing target, try 512 → 320 with the default sliders. Its average center error was essentially tied with uniform 320, with smaller errors in frame-to-frame changes. The better center result varied by scene. Reducing the center to 40% looked promising on a separate calibration sequence but increased center error to 1.917 on the two comparison scenes. Uniform 320 was closer in average spatial error for the 448 reference. Preserving sample spacing cannot guarantee identical neural corrections. Two frame pairs are too few to establish a visual or motion-quality win.

Reproduce with `python -m scripts.benchmark_single_foveation --frames-list <private-list>` from the source checkout. Use the [private scene splits](PRESET_A_GRID_STUDY.md) and add `--sweep` for the calibration-only center sweep. The script keeps numeric results in the ignored `results/fidelity_v1/single_foveation/` directory and removes temporary renders.

### Two-pass sampling

Portable r7 extends r6 with [separate 2× controls](../QUICKSTART.md#two-pass-foveation). The selected preset stays intact. The worker chooses two existing graphs and builds one coordinate map per compressed input. Each map has its own reference density. Both inputs sample the original scene. The bridge adds the first correction to the second input before the second feature lift.

For each active second-grid texel center, invert the second map if present, normalize to a scene fraction, then apply the first map. Extend the nearest active pixel into padding. Cache the resulting indices and bilinear weights until the mapping changes. Equal grids with identical maps share one engine and keep the direct second lift. Switching modes, moving the rectangle or returning to uniform sampling invalidates bridge tables, temporal history and exact-input reuse. First-pass-only modes keep the final uniform grid eligible for global reprojection and [Async Local motion](ATTENTION_AND_TEMPORAL.md#async-first-pass-foveation). Both-pass modes suspend it.

For a batch job, select `2x_512` and set `"foveation": {"enabled":true,"pair":"balanced"}`. The values are `off` (default for 2×), `first`, `balanced`, `dense`, `both`, `mixed` and `fast` in panel order. The report includes `working_preset` and `center_grids`. A derived pair can use installed graphs without having its own manifest entry. Per-frame `bridge_ms` is part of Sync `processing_ms`.

#### Two-pass replay on X2 Elite Extreme

Stock ladders, QAIRT 2.53, eight threads, 2880 × 1800, Surface Match, 100% strength, 1.0 boost, 60% centered rectangle. Each timing is the median across three alternating-order runs of 23 local frames after four warmups per run. It covers input preparation through composition, excluding disk, initial map construction, capture and presentation. All candidates ran two graphs per frame. The reference was uniform 512 → 512 within each model family.

| 2× setting | Working grids | B ms | A ms | B center / rim error | A center / rim error |
| --- | --- | ---: | ---: | ---: | ---: |
| Full reference | 512 → 512 | 30.45 | 97.56 | 0 / 0 | 0 / 0 |
| Ordinary mixed | 384 → 512 | 25.36 | 80.06 | 1.22 / 1.28 | 1.83 / 1.78 |
| First · Step | 448 → 512 | 27.20 | 88.08 | 1.55 / 1.48 | 2.04 / 2.08 |
| First · Balanced | 384 → 512 | 25.10 | 79.83 | 1.14 / 1.31 | 1.95 / 2.04 |
| First · Dense | 384 → 512 | 25.07 | 80.56 | 1.24 / 1.59 | 2.17 / 2.35 |
| Both · Step | 448 → 448 | 23.32 | 78.13 | 2.71 / 2.62 | 4.00 / 3.94 |
| Both · Mixed | 384 → 448 | 21.66 | 70.05 | 1.90 / 2.05 | 3.12 / 3.12 |
| Both · Fast | 384 → 384 | 19.40 | 61.33 | 2.03 / 2.25 | 3.51 / 3.50 |

Errors are mean absolute RGB differences in 8-bit levels on 23 stills with reset history. The rim is outside the central 80% of each axis. A separate 12-frame sequence with temporal strength 0.30 measured differences in frame-to-frame RGB changes. On B, Balanced reduced center change error from 1.40 to 1.31 versus ordinary 384 → 512, while rim error rose from 1.26 to 1.33. On A the corresponding errors rose from 1.46 / 1.32 to 1.72 / 1.78. These measure similarity to a model output. They cannot establish perceived quality or isolate flicker.

The median B bridge took 0.80 ms for ordinary 384 → 512, 0.74 ms for Balanced and 0.43 ms for Fast. Smaller graphs account for most of the time saved. For an exploratory energy check, two reversed-order runs per mode used three roughly one-second Windows PDH samples each. Excluding each first sample, gross NPU energy per fresh correction averaged about 137 / 111 / 85 mJ on B and 560 / 437 / 315 mJ on A for full / Balanced / Fast. Whole-SoC readings varied with background load. Treat these short replays as preliminary. Game FPS and battery life were not measured.

### Equal-grid fidelity study

A second X2 Elite Extreme replay compared each mode to **uniform sampling on the exact same two graphs**, including temporary uniform pairs missing from the preset menu. Both arms used the same full 512 → 512 reference and the settings above. The table shows the change in mean absolute RGB error in 8-bit levels, foveated minus uniform. Negative values are closer to the reference. Each cell lists center / rim. Motion compares frame-to-frame changes on 11 transitions with temporal strength 0.30.

| Mode | Graph widths | B still | B motion | A still | A motion |
| --- | --- | ---: | ---: | ---: | ---: |
| First · Step | 448 → 512 | +0.06 / +0.01 | +0.05 / +0.11 | <0.01 / +0.18 | −0.03 / +0.20 |
| First · Balanced | 384 → 512 | −0.08 / +0.03 | −0.09 / +0.07 | +0.12 / +0.25 | +0.26 / +0.46 |
| First · Dense | 384 → 512 | +0.02 / +0.31 | −0.10 / +0.23 | +0.34 / +0.57 | +0.43 / +0.85 |
| Both · Step | 448 → 448 | −0.11 / −0.02 | −0.19 / +0.10 | <0.01 / +0.36 | −0.22 / +0.39 |
| Both · Mixed | 384 → 448 | −0.19 / +0.15 | −0.10 / +0.21 | <0.01 / +0.27 | +0.03 / +0.56 |
| Both · Fast | 384 → 384 | −0.10 / +0.06 | −0.13 / +0.12 | +0.03 / +0.18 | +0.61 / +0.89 |

**Preset B.** First · Balanced improved center similarity on 13 of 23 stills and 8 of 11 transitions with a smaller rim penalty than Dense. Both · Step improved the center on 20 stills and 10 transitions, but the moving rim lost fidelity. At 384 → 384, Fast improved the center on 13 stills and 7 transitions. Only 2 transitions improved at the rim.

**Preset A.** Every mode increased average rim error on stills and transitions. Start with ordinary 384 → 512. Across two timing rounds in reverse order, four warmups and 23 measured frames per arm per round, every matched pair was within 1% in median processing time. For Balanced, uniform versus foveated was 25.44 vs 25.48 ms on B and 81.06 vs 80.78 ms on A. The small sample contains related frames and one motion sequence. These measurements cannot predict which picture a player will prefer.

### Prototype measurements

Snapdragon X2 Elite Extreme, 2880 × 1800, stock Preset B, Sync, eight threads, one pass, Surface Match, 60% center on each axis. Six alternating rounds of 23 local frames after warmup. Medians cover input preparation through composition, excluding capture and presentation.

| Selected → working grid | Selected uniform | Smaller uniform | Foveated |
| --- | ---: | ---: | ---: |
| 448 → 384 | 12.22 ms | 10.17 ms | 10.22 ms |
| 512 → 448 | 15.73 ms | 12.22 ms | 12.22 ms |
| 640 → 512 | 23.64 ms | 15.73 ms | 15.69 ms |

The smaller graph accounts for the speedup. For 448 → 384, mean absolute RGB error in the center relative to the uniform 448 result fell from 1.60 to 1.45 levels out of 255 compared with uniform 384. The outer region worsened on the three Kingdom Come frames and the 640 → 512 case showed the largest edge penalty overall. These still comparisons measure similarity to another model output. They do not measure game FPS, battery life or perceived quality.

For headless comparisons, a `--render-batch` job accepts `"foveation": {"enabled": true, "width": 60, "height": 60, "x": 0, "y": 0}`. Compare `preset` and `working_preset` in the report to check which graph ran. The live session records the selection as `preset`, the saved geometry in `foveation` and the active smaller grid as `foveated_preset`. An empty `foveated_preset` means uniform sampling. See the [self-test checks](../BUILD_AND_PUBLISHING.md#check-the-fovea-tab).

## Independent image controls

**Image** tunes the signed RGB edit on the display side after local alignment. For edit `E`, compute `Y = (R + 2G + B) / 4`. A separable [1, 2, 1] / 4 blur with replicated borders gives broad light `L`. With gains expressed as fractions, the output edit is `lighting × L + detail × (Y − L) + color × (E − Y)`. The highlight guard attenuates positive components in proportion to the strongest source proxy channel from 80% to white. Negative components stay unchanged. The original compositors still apply strength, boost, surface confidence and final rounding. HUD Guard, split and diagnostics follow composition.

The neutral path skips the filter. Each active band uses one RGB row and one vertical luma row. Scratch is overwritten as each row enters the Surface Match or RGB-JBU cache. There is no additional thread-pool launch, full-screen pass or neural dispatch. Image changes are excluded from inference keys. The Windows self-test verifies repainting and restoring the image on a held frame without new inference in Sync and Async.

Run `.\.venv\Scripts\python.exe -B -m tests.test_compose_neon --image` on Windows ARM64. This benchmark alternates 300 timed runs of each synthetic composition after warmup, using 2880×1800 and eight threads. The active settings are 115% lighting, 80% color, 135% detail and 65% highlight guard. These times cover composition alone.

| Grid | Compositor | Neutral median / p95 ms | Tuned median / p95 ms |
| --- | --- | ---: | ---: |
| 384×224 | Surface Match | 0.662 / 0.732 | 0.676 / 0.755 |
| 384×224 | RGB-JBU | 1.165 / 1.227 | 1.184 / 1.244 |
| 512×288 | Surface Match | 0.692 / 0.777 | 0.721 / 0.794 |
| 512×288 | RGB-JBU | 1.194 / 1.254 | 1.221 / 1.289 |

The optional `image` object in each `--render-batch` job accepts integer percentages for `lighting`, `color`, `detail` and `highlights`. Defaults are 100, 100, 100 and 0. The same values are stored in preferences and app profiles.

## What changed

The display thread prepares the horizontal indices for each group of four output pixels once per frame. In Surface Match and RGB-JBU, a contiguous NEON LD3 plus byte-table lookups gathers the neighboring RGB samples. Groups spanning more than four grid columns retain the general gather. Loads stay within the source row even with a motion shift. The cursor-following **Split → Loupe** comparison computes only aligned blocks that intersect the lens and keeps the existing opaque copy and outline. HUD Guard and X-Ray retain full-row processing.

The separate [panel lens](OVERLAY_PLAN.md#lens-rendering-and-verification) samples the completed enhanced surface at desktop coordinates. Its size changes the visible aperture. Both sizes keep the selected preview pair and the original pixel scale. A drag updates only the window pixels and can reuse a static result.

Both compositors now round the signed correction to the nearest integer, with ties to even, before saturating the sum with the original byte. Previously, adding a small correction to a bright source in FP16 could turn nearby values into artificial half-integer ties. The change intentionally affects pixel values. The grid, taps, network precision, history, and boost stay unchanged.

The overlay now counts WGC and DXGI timeouts and cached view-only updates toward the existing 500 ms idle threshold. Pending async work or an undisplayed result postpones relaxation. Sync view-only updates reuse the cached edit without requesting a burst. A new inference still takes the active path. The timer test covers timing and reset behavior independently of the driver.

## Paired measurements on Snapdragon X2 Elite Extreme

Each row compares the original and revised compositor on identical synthetic data using the same worker pool in one process. After 120 warmup calls, each implementation ran 1,100 frames in groups of 10 with the order reversed after each pair. The loupe was centered with half-width 180. All times include worker synchronization. The two display sizes use different grid sizes, so compare within rows. Cycle counts come from QueryProcessCycleTime across the process and serve as a CPU work estimate.

| Display and grid | Threads | Mode | Median ms, old → new | p95 ms, old → new | Million cycles/frame, old → new |
|---|---:|---|---:|---:|---:|
| 2880×1800, 384×224 | 8 | Surface Match | 0.766 → 0.670 | 0.943 → 0.824 | 12.38 → 10.81 |
| 2880×1800, 384×224 | 8 | JBU | 1.383 → 1.225 | 1.654 → 1.479 | 23.10 → 20.32 |
| 2880×1800, 384×224 | 8 | Surface Match loupe | 0.811 → 0.296 | 1.008 → 0.365 | 13.74 → 4.96 |
| 2880×1800, 384×224 | 8 | JBU loupe | 1.425 → 0.328 | 1.826 → 0.419 | 24.81 → 5.43 |
| 1920×1080, 640×360 | 8 | Surface Match | 0.595 → 0.372 | 0.711 → 0.455 | 9.98 → 6.10 |
| 1920×1080, 640×360 | 8 | JBU | 0.942 → 0.688 | 1.163 → 0.843 | 15.98 → 10.89 |
| 2880×1800, 384×224 | 4 | Surface Match | 1.355 → 1.157 | 1.490 → 1.270 | 11.63 → 9.99 |
| 2880×1800, 384×224 | 4 | JBU | 2.542 → 2.176 | 2.717 → 2.350 | 22.22 → 19.09 |
| 1920×1080, 640×360 | 4 | Surface Match | 1.088 → 0.655 | 1.202 → 0.749 | 9.55 → 5.63 |
| 1920×1080, 640×360 | 4 | JBU | 1.716 → 1.048 | 1.856 → 1.153 | 15.10 → 9.21 |

Eight threads still gave lower latency. Four used fewer aggregate CPU cycles. Leave thread selection unchanged until rail measurements are available.

## Reference checks

| Fixture | Samples per mode | Surface Match mismatches, old → new | JBU mismatches, old → new |
|---|---:|---:|---:|
| Grayscale ramp with small signed edits | 131,072 | 5,448 → 0 | 5,448 → 0 |
| Textured gradient with a hard edge and spatially varying edits | 691,200 | 42,940 → 5,601 | 40,446 → 6,773 |

The scene compares individual output channels with an independent double-precision implementation. The worst error was one 8-bit level in both versions. The fast and legacy gather paths agree byte for byte under the new rounding rule. The clipped loupe also matches a full-frame composition followed by the loupe pass. These checks measure numerical fidelity only. Game-specific perception, temporal stability, and similarity to the teacher require separate evaluation.

## Running the checks

From the source root on Windows ARM64 with the overlay compiler available, run the following to test the current kernels and time 450 frames per case with eight threads. The probe needs no model, captured frames, or QNN session.

~~~powershell
.\.venv\Scripts\python.exe -m tests.test_compose_neon 450 8
.\.venv\Scripts\python.exe -m scripts.verify_project_health
~~~

## Live Hexagon follow-up

The isolated timings above exclude capture, NPU execution, and presentation. The original portable and rebuilt executables failed on the default runtime path during context creation. A model-free test isolated the failure to device startup. FastRPC returned `0x80000406` and the process exited with `0xC0000005` after attempting the user-driver fallback. The same QAIRT 2.53 installation with the SDK V81 library and its Windows catalog passed the model-free test. This leaves the precise cause of the driver-path crash open.

With the SDK runtime selected only for the test processes, both existing bundles loaded without conversion. For the first graph, Preset B had 6.515 ms median execution before idle and 6.549 ms after restore. Preset A had 23.347 ms before idle and 23.438 ms after restore. Both accepted the power votes. Both passed the eight-frame synthetic `e5_e6_equiv` check for `2x_320_384`, including the six full and split composition cases. This tests equivalence of the fast and legacy paths with the revised quantization rule.

The table below compares the previous portable executable and rebuilt source using the same SDK runtime. Four headless replays ran in original, revised, revised, original order with two seconds of warmup and seven measured seconds each. Each replay used six synthetic panning 2880×1800 BGRA frames, 120 Hz input pacing, asynchronous Preset B `2x_320_384`, RGB-JBU, eight CPU threads and 1,000 µs polling. Values are averages of the two run summaries per build.

| Metric | Original | Revised |
|---|---:|---:|
| Median composition | 1.759 ms | 1.558 ms |
| Median two-pass QNN time | 15.374 ms | 15.382 ms |
| Fresh corrections per second | 60.14 | 60.05 |
| p95 correction age | 35.78 ms | 35.38 ms |

The two-pass NPU workload limited fresh correction cadence. Windows Energy Meter counters were unavailable. Desktop capture delivered zero frames and Desktop Duplication returned `0x80070005`, so live display pacing, capture-dependent bypass and resume, and joules per frame remain unverified. See the quickstart for the per-launch SDK option.
