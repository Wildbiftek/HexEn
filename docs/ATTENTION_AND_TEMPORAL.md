# Camera pans and Hexagon attention

Follow a moving highlight through three distinct steps. Neural history conditions the input, output filtering smooths the correction, and display alignment places it on the latest image. A change at one step can affect the next two.

[Neural history](NEURAL_HISTORY.md) covers input lanes 7–9 and the independent per-pass history used before inference. The display alignment experiments below address a separate stage.

The [global attention options and Swin results](ATTENTION_MODES.md) extend
the isolated experiments below to full-model execution and proxy RGB comparisons.

## Local motion for Async

[**Foveated NR**](../QUICKSTART.md#foveated-nr-experimental) supports [first-pass compression](#async-first-pass-foveation) in Async. The second grid stays uniform for global temporal reprojection and Local motion. Changing the sampling map resets history. When the final grid is compressed, the static-pixel history gate still works, but global temporal reprojection pauses because a pan moves different distances in the center and at the edges.

In r10, **Async mode starts with both `Local motion compensation` and `Temporal reprojection` ON by default**, paired with single-pass sub-cell global pan alignment and **Surface lock: Balanced** ([`VISUAL_QUALITY_AND_ASYNC_STABILITY.md`](VISUAL_QUALITY_AND_ASYNC_STABILITY.md)). To toggle them live, open the full panel (**Insert**, **+** from the pill, then **Expand** from Compact), clear **Sync**, and open **Tools**. HexEn saves your choice in overlay preferences and pinned game profiles. Sync and tiled still presets suspend local motion without clearing your choice. To launch Async from the CLI with an explicit preset:

~~~powershell
.\HexEn.ps1 --tray --async --preset 1x_512 --threads 8 --temporal-reprojection --local-motion
~~~

Use `--no-local-motion` or `--no-temporal-reprojection` to override the Async defaults or saved choices. Local motion enables the stricter `(0,0)`-corrected tile search, `3×3` neighbor consensus, and cut guard on the Async display, leaving neural inputs and Sync output unchanged. On two-pass Async, repeated scene mismatches also inform the input scheduler. `--temporal-reprojection` aligns the producer's history and enables the near-ready check described below.

### Async first-pass foveation

The [Fovea tab](../QUICKSTART.md#async-with-local-motion-compensation) supports First pass · Step, Balanced and Dense in Async. Both the capture thread and the NPU worker use the same graph pair. The bridge maps the first correction into the second input. The worker publishes the resulting correction together with the original, uniformly sampled second input. Local motion compares that baseline with the latest uniform input. The compressed first grid never supplies motion coordinates.

Before changing a mapping, the display worker waits for pending inference to pause, discards old corrections and resets temporal and scene-rejection history. Preview uses a display-owned copy of the first input. On a held frame it can sample the preview again without submitting another inference. Inspection views are applied after snapshots. Async suspends single-pass and both-pass foveation, preserving the choices for Sync.

**120 Hz synthetic replay on X2 Elite Extreme.** A textured background moved six pixels per tick opposite a 712 × 612 foreground patch. Both reversed direction every 31 ticks. We used 2880 × 1800, eight threads, temporal strength 0.30, reprojection enabled, default 60% center and two opposite run orders. Each run warmed up for two seconds and measured four seconds. Source cadence averaged 118.5–119.6 Hz. Age is the time from input submission to simulated display for accepted corrections. Suppressed ticks display the source without a correction. Values are means of the two run summaries.

| Model and mode | Fresh corrections/s | Age p50 | Age p95 | Suppressed ticks |
| --- | ---: | ---: | ---: | ---: |
| B full 512 → 512 | 31.6 | 51.5 ms | 68.1 ms | 0% |
| B uniform 384 → 512 | 39.6 | 43.2 ms | 51.9 ms | 0% |
| B Balanced | 39.4 | 43.2 ms | 51.8 ms | 0% |
| B Balanced, Local motion off | 39.8 | 43.0 ms | 51.6 ms | 0% |
| A full 512 → 512 | 10.4 | 159.4 ms | 193.3 ms | 22.2% |
| A uniform 384 → 512 | 12.3 | 130.7 ms | 159.9 ms | 28.5% |
| A Balanced | 12.4 | 134.6 ms | 159.9 ms | 28.6% |
| A Balanced, Local motion off | 12.3 | 126.7 ms | 159.7 ms | 28.6% |

Local motion applied on 941 of 960 B Balanced ticks and 250 of 961 A Balanced ticks. Median matching time on accepted ticks averaged 0.19 ms for B and 0.12 ms for A. A's high rejection rate makes its age figures conditional on a substantially smaller set of frames. The smaller first graph accounts for the timing change. See the [matched-grid study](COMPOSITOR.md#equal-grid-fidelity-study) for the image trade-off. This headless test excludes game rendering, desktop capture and presentation.

For a local 2880 × 1800 BGRA frame list, run the native overlay from the project root with these arguments. Use `--replay-foveation off --preset 2x_384_512` for the uniform comparison. The replay flag accepts `first`, `balanced` and `dense` in Async, plus `both`, `mixed` and `fast` in Sync. An unavailable requested pair stops the replay so a silent fallback cannot contaminate results.

~~~powershell
& .\results\universal_hexagon_overlay\universal_hexagon_overlay.exe `
  --config models\dlss5_presetb_unified --preset 2x_512 --threads 8 `
  --async --local-motion --temporal-reprojection --replay-foveation balanced `
  --bench-sustained-replay frames.txt --no-synth-pan --replay-hz 120 `
  --warmup-seconds 2 --session-seconds 4 --session-log results\balanced.json
~~~

### Two-pass correction age

In uncapped Async with local motion or temporal reprojection, the inference worker can finish two passes just before the next capture. Immediately running the queued input can put the next correction one display interval behind. The automatic policy watches for repeated scene mismatches. When frame times are stable and processing takes 1.68–1.98 source intervals, the worker waits up to 5.5 ms for the imminent input before claiming the pending buffer. The display thread continues presenting. If the input does not arrive in time, inference uses the existing input and backs off. A pause, preset change or cadence discontinuity resets the timing estimate.

The scene-cut test remains in force. A rejected correction always leaves the current source visible. The policy changes which inputs reach the two-pass worker. It preserves the second pass, the temporal filter and the raw model. Explicit NPU caps, Sync, single-pass and legacy-copy paths skip this wait.

Use `--no-fresh-pair` to restore immediate pickup. Use `--fresh-pair` to prefer newer frames even on continuous motion when the timing conditions are met. That can reduce the number of corrections computed each second. Omit both for automatic selection.

#### Longer inference times

The experimental `--fresh-cadence` policy also covers single-pass graphs and work spanning two to eight capture intervals. Use it with uncapped Async and Local motion or temporal reprojection. It replaces the automatic timing policy for the session and skips calibrated Auto profiles. Leave the flag out for the existing behavior.

When a newer input is imminent, only the NPU worker waits. The prediction requires three stable observations, a matching preset and a recent measured execution. It limits predicted slack to 12.5% of the interval budget, 48% of one source interval or 4.5 ms, whichever is smaller. The wait including wake-up allowance never requests more than 5.5 ms. A missed wake triggers a cooldown. Reused results cannot trigger the next wait.

Use [paired replay](PIPELINE_TUNING.md#async-input-timing) to check the tradeoff between age and fresh corrections per second. The timing option leaves the motion acceptance test unchanged.

#### B512 scheduling measurements

A 60 Hz headless replay used the installed B512 ladder, eight threads, strength 100, boost 1.75, temporal 0.30, local motion and reprojection. The cuts sequence cycled through 20 local frames from several scenes. The pan shifted one image by six pixels per frame for 20 positions and then reversed, without duplicating the endpoints. Each arm warmed for two seconds. The table averages per-run statistics across four alternating seven-second rounds for cuts and two six-second rounds for the pan.

| 2×512 sequence and policy | Source p95 ms | Pickup p95 ms | Fresh age p95 ms | Displayed correction p95 ms | Fresh/s | Suppressed per run |
|---|---:|---:|---:|---:|---:|---:|
| Cuts, immediate | 16.96 | 15.97 | 51.83 | 68.10 | 9.22 | 329.25 |
| Cuts, automatic | 16.95 | 0.24 | 35.13 | 51.61 | 8.96 | 295.25 |
| Pan, immediate | 16.93 | 15.97 | 51.65 | 68.15 | 30.20 | 0 |
| Pan, automatic | 16.95 | 15.98 | 51.59 | 68.14 | 30.34 | 0 |
| Pan, prefer fresh | 16.93 | 6.58 | 43.30 | 51.81 | 28.68 | 0 |

Pickup starts at frame processing and ends when inference claims that input. Displayed correction age includes reuse. Fresh age covers newly displayed, computed corrections only. These timings exclude live capture, GPU rendering and scanout. A suppressed edit is a safe source-only frame. A reused edit can be accepted on multiple frames.

On cuts, 832 of 833 automatic waits got a newer input. Displayed corrections were roughly one frame younger and 10.3% fewer source frames needed suppression. The cost was 2.8% fewer fresh corrections per second. The repeating sequence can favor one of two alternating frame phases, so the change in fresh rate may differ in games. Automatic mode recorded no waits on the pan or a separate 1×512 replay. Keeping freshness forced on the pan gave up 1.5 fresh corrections per second. The automatic policy leaves that case alone.

To compare on a local frame list, choose a fresh output directory and run

~~~powershell
.\.venv\Scripts\python.exe -B -m scripts.benchmark_sustained_session --qnn-session --frames-list results/npu_main/unique.txt --preset 2x_512 --rounds 4 --seconds 7 --arms pair_control pair_auto --out-dir results/cadence-check
~~~

### How local motion works

The display compares the current RGB proxy with the proxy belonging to the published edit. It starts with the global camera translation and searches for independent motion on 16 by 16 proxy tiles, up to eight more proxy pixels in each direction. The CPU tests a stationary foreground hypothesis and refines the best offset from four pixels to two to one. If that search fails on high-contrast detail, two small RGB samples screen all integer offsets for candidates to check against the full set of samples. This catches odd displacements that fall between the coarse search points.

Tiles with weak improvements, flat minima or competing matches retain the global shift, as do the image borders. For a clear match, the CPU fits a fractional offset to the local cost minimum. Whole-pixel shifts use direct NEON loads and skip interpolation.

The NEON warp moves both the correction and its source colors together. Each pixel gets local weight only if the resulting color match is close and better than the camera-only match. The compositor still applies its normal surface check. Only strips with accepted tiles need writable scratch. The unified zero-copy path submits the next proxy to Hexagon before local matching. The worker reads the same immutable input while the display aligns the older result. This uses no additional graph calls, game motion vectors or GPU compute.

Try moving past a fence, turning around a stationary character or watching a moving object against a still wall. Compare the switch on and off. Watch for seams at tile boundaries, flicker at disocclusions, similar-looking repeated patterns and rapid motion outside the search range. This is an experimental display correction, not dense optical flow.

### Measured display alignment

Two local scenes supplied the background and foreground in both orders. Three motion patterns and two display ticks per pattern gave 12 samples per grid. The metric is mean absolute error in the RGB edit, in 8-bit channel units, against the first edit translated by the known displacement. Lower is better. The test excludes newly exposed edges.

| Preset B and compositor | Foreground, global → local | Background, global → local |
| --- | ---: | ---: |
| 1× 384 bilinear | 0.563 → 0.363 | 0.627 → 0.302 |
| 1× 512 bilinear | 0.813 → 0.587 | 0.754 → 0.503 |
| 2× 320 → 384 RGB-JBU | 0.856 → 0.554 | 0.907 → 0.414 |

Each sequence used one graph call for a single pass or two for a double pass in both modes. All 18 cuts returned the new source bytes unchanged. In two eight-second B512 replays at 60 Hz on the X2 Elite Extreme, local matching and warping took 0.150–0.157 ms at the median and 0.200–0.230 ms at p95. These timings exclude global alignment, composition and presentation. The replay used local frames without a running game.

### Reproduce the motion checks

~~~powershell
.\.venv\Scripts\python.exe -B -m tests.test_compose_neon --local-motion
.\.venv\Scripts\python.exe -B -m scripts.verify_local_motion --preset 1x_512 --frames-list results\npu_main\unique.txt
.\.venv\Scripts\python.exe -B -m scripts.verify_local_motion --preset 2x_320_384 --native --report results\local_motion\jbu.json
.\HexEn.ps1 --qnn-session --title "Returnal" --preset 1x_512 --arms async_reproject async_local --seconds 30 --rounds 2
~~~

The first command runs an eight-thread weight-free ARM64 kernel benchmark. The next two use the first and last local 2880×1800 BGRA scenes to construct known motion for bilinear and RGB-JBU composition. Both check that the local output stays identical with temporal reprojection on or off at zero history strength. The final command runs a paired live comparison from the game desktop. Replace the window title as needed. Both comparison arms enable history reprojection. Only `async_local` enables the new display warp. The session table shows local matching and warp time, excluding the global search and composition.

## Async scene changes and correction age

Try the optional display alignment from the project root after exiting any running tray instance.

~~~powershell
.\HexEn.ps1 --tray --async --threads 8 --preset 1x_512 --temporal-reprojection
~~~

On a cut, a fully processed edit can belong to the wrong scene. The display now checks the original proxy associated with that edit against the current image. It refines shifts to sub-cell precision (single-pass fractional bilinear lookup in r10), rejects weak matches and shows the current source without the old edit on a large mismatch. The guard also applies to view-only updates and snapshots. The unmodified frame counts as a present but contributes neither a fresh correction nor a correction-age sample. A rapid pan, fade or flash can briefly suppress enhancement. In r10 this path is ON by default in Async (`--no-temporal-reprojection` to disable; still opt-in for Sync via `--sync --temporal-reprojection`). See [`VISUAL_QUALITY_AND_ASYNC_STABILITY.md`](VISUAL_QUALITY_AND_ASYNC_STABILITY.md) for the sub-pixel pan, silhouette halo, and White Point measurements.

The deterministic test uses two local scenes, three pan vectors in each direction, eight moving frames and two cut frames. It runs the actual QNN graph and simulates 30 Hz correction delivery to a 60 Hz source with 14 ms latency. The first display tick has no completed edit. The simulator now passes through that frame and never chooses a future result.

| Grid | Mean change in edit, original | With reprojection | Decrease |
| --- | ---: | ---: | ---: |
| B384 | 0.6137 | 0.3868 | 37.0% |
| B512 | 0.8554 | 0.6380 | 25.4% |

The metric is the mean absolute frame-to-frame change of the RGB edit in moving coordinates, in 8-bit channel units. It excludes exposed edges and startup. All 12 pans improved and none suppressed a moving frame. Every cut showed the source bytes exactly, followed by an enhanced frame when the next edit became available. The original mode retained some old-scene edits on every cut. Both modes made five graph calls per case. These are constructed translations, not estimates of visual quality in a live game.

~~~powershell
.\.venv\Scripts\python.exe -B -m scripts.verify_qnn_motion --async-display --preset 1x_512 --frames-list results\npu_main\unique.txt --report results\motion512.json
~~~

The first and last entries must point to different local 2880 by 1800 BGRA frames. Repeat with `1x_384` and a new report name. See [the game measurement guide](NPU_DEADLINES.md#measuring-correction-age) for desktop tests.

### Catching late asynchronous edits

With reprojection enabled on the uncapped zero-copy display path, a previously published edit sometimes repeats because its successor arrives just after the frame is checked. When the preceding graph time suggests a pending publication is nearly due, the consumer requests a wait of up to 800 microseconds on the publication event. Scheduling can extend the actual wait. The consumer skips the check when a fresh edit is ready, while paused, on first use or with a rate cap. After three misses it skips 60 opportunities. Sync is unchanged.

Four alternating B512 replay pairs used 12 measured seconds each, two seconds of warm-up, eight host threads, a 60 Hz 2880 by 1800 source, two scenes, 16 by 8 pixel steps and a cut each second. Both sides used the scene guard. A 350 microsecond pilot caught only 42 of 73 late publications. The 800 microsecond check caught 170 of 180 and spent 58.87 ms waiting across 48 measured seconds. Each arm executed 2,887 QNN calls and withheld 49 edits. The table averages the four runs per setting.

| Metric | No wait | Near-ready wait |
| --- | ---: | ---: |
| Fresh corrections/s | 56.39 | 58.72 |
| Mean of per-run p95 correction ages, ms | 30.73 | 18.59 |
| Source interval p95, ms | 16.90 | 16.98 |
| QNN time p95, ms | 14.48 | 14.48 |

The age distribution straddled the 95th percentile. Three control runs crossed into a second frame interval at p95, and none of the four new runs did. Occasional two-interval delays remained. This is a host replay without live capture or scanout. Test a game before drawing conclusions about input latency, frame pacing or energy.

## Trying temporal reprojection

```powershell
.\HexEn.ps1 --sdk-htp --sync --threads 8 --temporal-reprojection
```

Omit `--temporal-reprojection` for the original filter. Use `--sdk-htp` when using
the local QAIRT runtime. The flag also works with `--async`. The Sync deadline
continues to follow the overlay setting. A temporal strength of zero disables
history blending. The new mode is opt-in on each launch.

The pure U16 output decoder aligns the previous **edit** and corresponding
source RGB with the current base proxy. This works for a single pass or the
combined edit after pass two. The original NPU inputs and model graphs stay unchanged.
In Async, the display also aligns the published edit to the current frame.
Zero temporal strength disables history blending but leaves that display check active
when reprojection is requested. No additional NPU execution is requested.

The decoder checks a sparse grid of normalized RGB samples. It skips the
motion search on nearly stationary frames. Otherwise it refines the existing
camera shift by up to one proxy pixel on each axis. If the stride-two
search misses a small pan, eight spread-out samples nominate one offset
within eight columns and six rows. The usual sparse RGB check must still
approve it. A match must halve the unshifted mean sum of absolute RGB
differences and score below 0.06. If that fails, grids of at least 192 by 128
get one more search out to 24 columns and 16 rows. The candidate must score
below 0.03 and below one quarter of the unshifted error. Both fallback searches
run only with temporal reprojection enabled. A best
score of 0.20 or higher discards history for that frame. Other uncertain
matches keep the original unshifted filter. The local RGB gate still rejects
mismatched pixels. When a four-pixel NEON group crosses an exposed border,
each lane with valid history keeps its normal gate. Newly exposed pixels
use only the current prediction. The implementation reads only the overlap
on the same row. The ARM64 regression checks both signs of one- and
two-pixel shifts. This adds no neural executions.

This estimates one integer translation per frame. Rotation, parallax, moving
characters, static HUD elements, fades and similar-looking cuts can defeat
it. Check text and moving silhouettes for trails in the target game.

## December 14 motion checks

The ARM64 kernel packs stride-two luma profiles with NEON. It preserves
the row summation order and stops evaluating a candidate once its accumulated
error cannot beat the current best. A weight-free benchmark used four known
translations and one scene cut per size. The new history search recovered
(13, -7) and (23, -12) on fine synthetic detail at all four sizes. The old
search classified both as cuts. Both versions rejected the unrelated scene.

| Grid | Async display shift before / after, microseconds | History search before / after, microseconds |
|---|---:|---:|
| 320 | 9.2 / 7.6 | 11.7 / 10.6 |
| 384 | 13.0 / 10.7 | 17.1 / 15.3 |
| 512 | 20.7 / 17.0 | 31.2 / 27.6 |
| 640 | 31.0 / 25.6 | 48.5 / 42.7 |

The table averages five case medians across 12 alternating runs, with
20 warmups and 200 timed calls per case. Compiler jobs were running on
the machine. These are CPU kernel timings. The savings are microseconds
within a frame. Run the compiled compositor test with `--motion` for CSV.

For a local end-to-end check, use a list whose first and last entries are
different 2880 by 1800 BGRA scenes. Only hashes and measurements are retained.
Append `--before PATH` to compare a trusted previous overlay binary.

~~~powershell
.\.venv\Scripts\python.exe -m scripts.verify_qnn_motion --frames-list results/npu_main/unique.txt
~~~

On B384 the six eight-frame pans produced the same motion scores as the
preceding filter. Default outputs matched byte for byte across all 48
frames. Each aligned frame immediately after a scene change matched a
fresh render. These clips showed no additional image-quality gain from
the wider search. Keep reprojection opt-in pending more live-game testing.

## Motion validation on Snapdragon X2 Elite Extreme

Four controlled 12-frame pans at 2880 × 1800 used two separate local scenes,
the same frames in each arm, strength 0.30 and eight threads. Each step
translated the source by two output-proxy pixels. After undoing the known
translation, we measured the mean absolute change of (enhanced RGB minus
source RGB) over an interior crop. Lower values indicate steadier edits.
They do not establish sharpness or eliminate the possibility of lag.

| Preset | Step | Original, 8-bit levels | Aligned | Reduction |
| --- | ---: | ---: | ---: | ---: |
| B 1x_320 | +18 px | 0.650 | 0.503 | 22.6% |
| B 1x_320 | −18 px | 0.765 | 0.537 | 29.8% |
| B 2x_320_384 | +15 px | 0.917 | 0.762 | 16.9% |
| B 2x_320_384 | −15 px | 1.006 | 0.769 | 23.6% |

Each pan ended with a cut to a different scene. All four aligned outputs
on that frame matched a fresh render byte for byte. With the flag off,
120 frames matched the preceding portable build across B 1x_320, B 2x_320_384
and A 1x_512, including simulated async cadence.

A follow-up on B narrow used eight frames per pan, an interior crop,
two local scenes and the same 0.30 strength. For 1x 320, the odd three-pixel
proxy translations (+27 and -27 display pixels) reduced variation from
0.823 to 0.696 and 0.697 to 0.531. Mixed 320 to 384 at +15 and -15 pixels
went from 1.007 to 0.847 and 0.966 to 0.744. All four cuts matched fresh
renders. These comparisons measure the whole opt-in filter against the
default. The ARM64 test separately checks odd shifts of three and seven
columns combined with five rows in either direction.

For repeated tests, use the native `--render-batch` job fields
`"temporal": 0.30`, `"reset_temporal_per_frame": false` and
`"temporal_reprojection": true` or `false`. The weight-free tests in
`tests/compose_neon.cpp` cover signed motion, borders, scalar tails,
occlusion, stationary frames, reset and cuts.

Four paired Sync replays of the positive B 1x_320 pan alternated test
order at 120 Hz, with one second of warmup and four seconds of sampling
per run. The deadline was disabled to hold power policy constant. Median
enhanced throughput was 120.0 FPS both ways. Median per-run p95 correction
age was 8.214 ms originally and 8.241 ms aligned. These short headless
runs overlapped an offline graph compile. They cannot establish an
in-game speedup, battery savings or a zero-cost guarantee.

Separate 2x_320_384 headless replays confirmed the 60 Hz Sync deadline
and the suspended Async deadline with reprojection enabled. The live
self-test passed the resolution matrix and sync/async parity. Windows
denied desktop duplication (0x80070005), so live presentation, panel
ordering and static-screen behavior still need an interactive check.

## Profiling attention

```powershell
.\.venv\Scripts\python.exe -m scripts.profile_npu_attention --sdk-htp --target both --runs 1000
```

Requires locally compiled unified graphs and the SDK. Use `--target b384`
or `--target a512` for a single family. The default uses four synthetic
probes. To include local frame data, add `--frames-list` followed by a text
file listing one 2880 × 1800 BGRA path per line. Relative paths resolve
against that file's directory. Temporary graph contexts and tensors are
discarded after the run. Logs and aggregate reports remain under
`results/attention/<target>/`. Preset A compilation can take several minutes.

The profiler isolates the first b00 Swin head and strip and the first
global block (B b11, A b31). It compiles the dependencies up to the
scores and replays those values through separate NPU graphs. The clipped
variant adds ReluMinMax in pre-temperature units at approximately ±6 for
Swin or ±3 for global attention. The narrow global variant changes the QK
output encoding so saturation occurs at the existing MatMul boundary.
Its logits are recomputed from the preceding layers. No production
exporter or installed bundle is modified.

The comparison uses 512 sampled rows per input and the CPU reference
arithmetic on dequantized stock scores. Window attention uses the physical
summation order. Global attention publishes exponentials and normalizes
after multiplication by V, so the metric compares effective weights
before V and omits product rounding. It does not measure final image quality.
The narrow variant also changes score rounding relative to the stock scores.

Mean sum of absolute weight errors per row on 20 frame-derived inputs
(10,240 rows per case, excluding the four synthetic inputs)

| Probe | Stock | Clipped | Narrow |
| --- | ---: | ---: | ---: |
| B 384 window | 0.03915 | 0.03900 | — |
| B 384 global | 0.11995 | 0.03655 | 0.04052 |
| A 512 window | 0.04348 | 0.04810 | — |
| A 512 global | 0.10447 | 0.02283 | 0.02263 |

Median isolated execution time in microseconds on Hexagon V81, 1,000
iterations with fixed power votes and zero-copy ION

| Probe | QK | Bias | Softmax | PV | Full core | Clipped core | Narrow core |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| B 384 window | 202.5 | 95.7 | 63.1 | 106.6 | 203.3 | 204.7 | — |
| B 384 global | 57.9 | — | 36.6 | 46.9 | 66.8 | 76.9 | 71.7 |
| A 512 window | 322.4 | 192.5 | 138.3 | 190.6 | 435.2 | 448.3 | — |
| A 512 global | 64.9 | — | 51.4 | 47.1 | 73.3 | 82.8 | 76.7 |

Each isolated graph incurs dispatch and boundary traffic. Individual
times cannot be added to predict fused latency. The full core includes
QK, optional bias, normalization and PV in one graph. The global variants
improved reference agreement but both took longer in this isolated test.
Use the whole-model measurements above when choosing an overlay bundle.
