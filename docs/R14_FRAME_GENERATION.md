# Slip Angle · Full frames and lighting corrections

[Standalone mode](../QUICKSTART.md#standalone-frame-generation) runs the
same midpoint kernel on raw Windows captures. By default it needs no
model or QNN initialization. The regular player can instead generate whole frames
after Sync inference or move only the lighting correction in Async.

**Start with Async Quality for enhancement.** Two independent experiments ship in the
source tree, both off by default. The [Capture controls](../QUICKSTART.md#sync-frame-generation)
follow the selected schedule. No diffusion runtime, checkpoints or changes
to imported models are required. The [Clair Obscur timing study](R14_CLAIR_AND_CONFIDENCE.md#where-did-the-100-ms-gaps-go)
used the ordinary Async Quality path. The first tests below use generated content. The [follow-up](#motion-preparation-and-clair-obscur) includes live game timings.

The latest [repeating-texture matcher and accelerator study](R14_MOTION_AND_ACCELERATORS.md)
covers both ordinary and learned paths, including the updated game timings.
Earlier results below describe the builds in each experiment.

## Standalone display check

`HexEn-FrameGen.cmd` starts the native player with `--frame-gen-only`.
The normal and setup trays also offer a switch to this mode on the
primary display. Switching shuts down the current session before opening
the other mode. Return starts the regular tray paused. Windows Graphics
Capture supplies the originals. The CPU estimates the midpoint and
uploads it once. The GPU copies the unmapped original staging texture to
the swap chain. This avoids uploading the same original from the CPU.

Generated DX11 test card, 2880 × 1800, 120 Hz, 12 seconds per run.
No game was running during these final monitor tests. Original and
generated counts cover the entire session. PresentMon excludes the
first two and last three seconds. The display values describe the overlay.
They cannot establish game FPS, latency from input to photons, or which
type of frame was dropped.

| Monitor | Original / generated submissions | Shown FPS | p99 gap ms | p95 submit to display ms | Drop flags / steady submissions |
|---|---:|---:|---:|---:|---:|
| HDR | 704 / 701 | 103.46 | 17.27 | 16.95 | 102 / 835 |
| SDR | 695 / 692 | 104.18 | 18.36 | 16.59 | 88 / 826 |
| HDR repeat | 701 / 696 | 104.05 | 17.23 | 16.72 | 95 / 833 |

Zero admission timeouts and zero superseded captures in all three
sessions. Drops remain material. Earlier tests used up to two refresh
intervals per midpoint and included a competing game. The load change
prevents a causal comparison. Both window formats ran successfully
before the interval change. A later window replay failed to acquire
foreground, so its final display timing is unavailable.

```powershell
& .\.venv\Scripts\python.exe -B -m scripts.pace_standalone --modes monitor-sdr monitor
& .\.venv\Scripts\python.exe -B -m scripts.pace_standalone --modes window sdr
```

## Follow the original between edits

With **Async → Neural rate → Adaptive → Prediction**, HexEn still uses
the latest captured image as its base. The two real neural results predict
a lighting change. On eligible updates the display worker now estimates
backward block motion between consecutive observed source guides. These
guides are sampled from original captures, independent of the NPU output.
Some captures may already have been skipped. The game supplies no engine
vectors, depth or disocclusion mask.

A ring keeps six motion fields and one preceding guide. A direct match
wins. An ambiguous moving tile may walk back to the key through two to six
fields if every step has a match or is nearly stationary. Check the result
against the key, require a large improvement over zero residual, and
sample the original correction once. A rescued tile cannot vote for a
neighbor. Missing keys, rejected alignment, changed grids and long gaps
invalidate the path. The final GPU check against the latest original still
runs on Hybrid. Quality incurs no motion-history search.

### Offline test of the idea

`python -m scripts.source_motion` renders 35 complete Sync frames at
960 × 600 on each of two generated sequences. Subtract each input to
obtain the final RGB correction. Transport one past correction onto a new
original using either endpoint matching or the intervening original frames.
Compare with that frame's own Sync correction. Report mean absolute error
in 8-bit levels. Each comparison excludes windows crossing the known cut.

| Seed | Gap | Direct | Through originals | Retained pixels, direct / through |
|---|---:|---:|---:|---:|
| 11 | 2 | 3.041 | 3.002 | 97.61% / 97.73% |
| 29 | 2 | 3.286 | 3.248 | 97.61% / 97.71% |
| 11 | 4 | 4.230 | 3.861 | 95.02% / 95.43% |
| 29 | 4 | 4.630 | 4.281 | 95.10% / 95.41% |

Two short Native Hybrid tests with a competing game exercised 122
rescued tiles at quarter rate and eight in Adaptive. Each session had
one admission timeout and failed the pacing gate. These are route checks
only. Default Quality leaves the history disabled.

Averaging across seeds gives about 1.2% lower error at two frames and
8.1% at four. This evaluates the concept on full RGB differences. The
native implementation uses smaller model guides, confidence checks and
selective rescue. These percentages do not measure its in-game quality.

## Interpolate the finished Sync pair

**Sync frame gen** estimates a midpoint from two complete rendered frames.
It uses a symmetric 24 × 24 block search, a local agreement check for
stationary text, and a widespread mismatch test for cuts. It blends
the original floating-point colors in HDR. Compact matching guides never
replace the scRGB pixels. Midpoints stay out of inference, history,
snapshots and fresh-frame counters. The session report counts their
submissions separately under `sync_frame_gen`.

The previous key has already appeared when the next one finishes.
Queue the optional midpoint only on an available slot, request one or
two refresh intervals, then submit the new real frame. Start the next
capture without reserving a slot. Wait for the mandatory slot at upload.
After an admission timeout, protect real frames for at least 500 ms.
Camera cuts, pauses, target and settings changes, long gaps and a missing
second slot can prevent interpolation. A midpoint cannot improve the
simulation rate or reveal input that arrived after its second key.
Even with uniform keys and perfect scheduling, evenly spaced buffered
playback needs about half a key interval plus midpoint processing time
in additional delay. At 20 real FPS, the half interval alone is 25 ms.

### Held-out frames

`python -m scripts.sync_midpoint` runs the ARM64 probe on Preset A
320 → 384, 1.35×, Native, T0, using the actual Sync render for every
index. Give the estimator frames on either side of each odd index, then
score against its withheld render. The two runs emitted 28 of 28 non-cut
midpoints and held the earlier frame on both cut pairs. The scene includes
translation, lighting changes, a moving foreground and a stationary HUD.

| Seed | Hold earlier | Average pair | Motion midpoint | Wins over average |
|---|---:|---:|---:|---:|
| 11 | 6.013 | 2.434 | 2.000 | 12 / 14 |
| 29 | 5.976 | 2.228 | 1.872 | 12 / 14 |

The initial four-thread BGRA8 kernel took about 0.32 ms median per
960 × 600 midpoint. Enlarging the same inputs by pixel replication to
2880 × 1800 took 2.65–3.14 ms. The latter checks throughput only.
Neither kernel measurement includes upload, presentation or a game.

### Live presentation under contention

The timing fixture used a generated DX11 window, A 320 → 384, 2880 × 1800
HDR, and a 120 Hz display. Clair Obscur remained open separately. The
fixture also produces load. Each sample lasted ten seconds. The second
round reversed the order. Real Sync used the padded path, and the
generation arm used exact-size opaque DXGI. The comparison measures
the complete modes. The controls did not have continuous display traces.

| Round | Real updates/s, normal → generation | Midpoints submitted | Generation shown FPS | Display drops | Source to real submission p95 ms, normal → generation |
|---|---:|---:|---:|---:|---:|
| 1 | 12.63 → 9.08 | 62 | 16.84 | 0 | 166.63 → 273.15 |
| 2 | 11.04 → 9.11 | 65 | 13.91 | 7 | 282.55 → 295.26 |

The initial two-refresh hold with pre-capture admission had one and two
timeouts. Deferring the slot request to upload had zero in both rounds.
The number of fresh updates still fell. Shown FPS includes generated
images and counts only the common steady window. PresentMon cannot tell
which dropped frames were midpoints. Keep this experimental switch off
for responsive play.

```powershell
& .\.venv\Scripts\python.exe -B -m scripts.pace_dx11 --family a --preset 2x_320_384 --schedule sync --sync-midpoints --hdr auto --scene half-refresh --seconds 10 --rounds 2 --display-events
```

## Pretrained midpoint experiments

The separate local lab loaded the authors' [SPEED](https://github.com/bbldCVer/SPEED/tree/5add4bee2afb3bfb9f8ca04424fa6d0ec8f18a28)
and [EDEN](https://github.com/bbldCVer/EDEN/tree/abec9dba4de0c8876f938253ec9db784d2433ced)
checkpoints with strict parameter matching. Native Windows ARM64,
eight CPU threads, FP32. SPEED uses one step. EDEN used Euler steps
0 → 0.75 → 1 and its decoder. PyTorch 2.9.1 used CPU attention.
SPEED also ran in ONNX Runtime 1.32 CPU with frozen position tables and
real-valued rotary math, exceeding 104 dB against eager output on one
fixed random input at each tested size. Neither SME dispatch nor NPU
execution was verified. A CPU provider listing alone cannot establish
which matrix kernel ran.

On basic 384 × 216 generated charts, median latency over 12 warm calls
was 667 ms for SPEED and 2,161 ms for EDEN in PyTorch. SPEED in ONNX
Runtime took 100 ms. Even at 128 × 72, SPEED took 22 ms in ONNX Runtime.

The finished Sync experiment below uses the common 13 non-cut midpoints
from seed 11 (odd indices 5 through 33 excluding 23 and 25). Regions
include the edge of the fixed HUD. Smaller inputs use bilinear resampling
back to 960 × 600. The model timings include resampling. The cut is
scored separately. Results are specific to these generated images.

| Method | Input | Median ms | RGB MAE | Moving region | HUD region |
|---|---|---:|---:|---:|---:|
| Average | 960 × 600 | — | 2.425 | 6.623 | 2.403 |
| Native motion | 960 × 600 | ~0.32 | 2.005 | 4.937 | 2.336 |
| SPEED, ORT | 384 × 240 | 115 | 2.526 | 6.107 | 24.057 |
| SPEED, ORT | 960 × 600 | 1,080 | 1.938 | 3.993 | 10.279 |
| EDEN, PyTorch | 384 × 240 | 2,052 | 2.272 | 5.805 | 22.206 |

Full-size SPEED won on foreground error and lost on HUD error. At the cut
its MAE was 31.47 compared with 2.94 for holding the previous frame.
None of these networks is in the player. Both require the next endpoint.

### Smaller motion networks

An offline test used the same generated 960 × 600 sequences with four
native ARM64 CPU threads. The [Nano checkpoints](https://github.com/Deadly-pro/Open-Frame-gen/tree/05f0706fd92d627ba5b7a09934dafae053ea53b4)
include a complete v16 ONNX file and a v17 PyTorch state dictionary.
The supplied v16 graph took about 11 ms at 384-wide and 55 ms at
960-wide on one repeated Sync pair. For v17 we extracted just its
89,921-parameter network and used flow and blend weights on the full
resolution images. For [RIFE 4.22 Lite](https://github.com/hzwer/Practical-RIFE)
we exposed the last two sampling-grid offsets and sigmoid blend mask in
the [FP32 ONNX conversion](https://huggingface.co/square-zero-labs/rife-onnx/tree/3e37ca8a1cece12c13111d66533f11d569d231a7).
The three early exits use symmetric weighting because they omit the final
mask. The first stage alone lost much of the detail in the motion.

Here the common set includes index 25, so there are 14 non-cut pairs
from seed 11. Timing is the median ORT graph call on original inputs.
It excludes resizing and final full-resolution sampling. The RIFE
full graph also computes its own small RGB midpoint, which we discard.
The two right columns score the motion-guided full-size reconstruction
against the withheld original or independently enhanced Sync frame.

| Estimator | Guide width | ms | Original MAE | Sync MAE |
|---|---:|---:|---:|---:|
| Average endpoints | — | — | 2.002 | 2.434 |
| Nano v17 | 192 | 1.1 | 2.444 | 2.627 |
| Nano v17 | 384 | 2.8 | 2.278 | 2.567 |
| RIFE first stage | 192 | 3.7 | 1.910 | 2.246 |
| RIFE first two stages | 192 | 9.2 | 1.344 | 2.090 |
| RIFE first three stages | 192 | 15.1 | 1.132 | 2.027 |
| RIFE Lite | 192 | 21.4 | 0.988 | 1.894 |
| RIFE Lite | 384 | 76.2 | 0.751 | 1.825 |
| RIFE Lite | 960 | 373.6 | 0.732 | 1.738 |

For **effect only**, subtract each Sync key's original to get its RGB
correction. Use only the original images for flow estimation. Approximate
the current-to-key displacement by sampling the difference of the two
midpoint flows at the inverse current offset. Warp the key correction once.
Drop invalid coordinates and endpoint mismatches above 32 levels.

| Source motion on seed 11 | Two-frame gap MAE | Four-frame gap MAE |
|---|---:|---:|
| Offline block search through originals | 3.002 | 3.861 |
| Nano 384 direct | 4.546 | 6.500 |
| RIFE 192 direct | 3.148 | 3.869 |
| RIFE 384 direct | 3.023 | 3.753 |
| RIFE 384 through originals | 3.336 | 4.798 |
| RIFE 960 direct | 2.926 | 3.659 |

The learned motion did best when registered directly to the real key.
Integrating the approximate intermediate RIFE fields compounded drift.
The small gains over the block study do not justify running a second
network on every captured frame. The two experiments use different
estimators and confidence rules. Neither predicts HDR game fidelity.
Keep these larger networks offline. The [V81 trial](#learned-motion-on-v81)
uses a different model with direct endpoint validation.

### Is there time on Hexagon?

Each of two paired Quality runs in Clair Obscur made 600 QNN calls in
about 16.07 seconds. A pair took 50.8 ms median. At that cadence the
difference between mean pair spacing and median execution was roughly
3 ms. This is a scheduling estimate, not a measurement of idle hardware.
Sync can have longer gaps, but capture and GPU delays make those irregular.

For the published SPEED graph, pad to a multiple of 64, use patch sizes
64, 32 and 16 with depths 2, 6 and 4, and 768 hidden channels. For N
query tokens, K and V have 3N tokens. The two attention products alone
cost 12 × N² × 768 operations per block when a multiply-add counts as two.
At 2880 × 1800 the fine grid has 20,880 queries. Attention and dense
projections total about 20.06 trillion operations per midpoint. Even
hypothetical sustained 80 TOPS gives 251 ms before softmax, data movement
or synchronization. At 384 × 240 the corresponding estimate is 51.1
billion operations, or 0.64 ms at that hypothetical peak. These are
arithmetic estimates, **not** QNN benchmarks.

## Learned motion on V81

The optional `--htp-motion` experiment uses a separate 6,532-parameter
network. It learns a correction to the existing block match. All pixel
samples still come from the captured or enhanced endpoints. The model
doesn't generate RGB, need game motion vectors or modify imported weights.

* **Standalone and Sync** use a symmetric 24 × 24 tile search. The
  network can move each endpoint by another half pixel on either axis.
  A second set of samples must show improved agreement. The final
  per-pixel fallback and the signed HDR blend still run on Oryon.
* **Async** uses 16 × 16 tiles on the original proxy guides. A candidate
  must beat the existing motion estimate by at least 10% on a different
  sample grid. Verified multi-hop tracks take precedence. The warp moves
  the correction onto the latest original, with no extra game frames.
* **Scheduling** uses an independent ION context and one outstanding
  request. Skip busy enhancement periods and empty batches. Stop waiting
  after a 900 µs result budget. This excludes feature packing and can
  overshoot on a delayed CPU wake. Already submitted work can finish
  later. The player discards late fields and uses the native estimate.
  Current source builds rank residuals and send at most 512 tiles even
  when the original field is larger. Earlier full-grid results below
  describe the previous implementation. A missing or incompatible
  requested bundle on a supported device is a startup error.
  See [Half+ and sparse scheduling](R14_HALF_PLUS.md).

### Reproduce from a source checkout

On a V81 system with the project QAIRT toolchain, run these commands in
PowerShell. The first prints a numeric run ID. Substitute it in the path.
The motion training, standalone player and standalone comparison work
without DLSS weights. Omit `--standalone-only` for the Preset A replay
with a local unified bundle.

```powershell
$env:OPENBLAS_NUM_THREADS = '1'
.\.venv\Scripts\python.exe -m scripts.motion_htp --width 64
$motion = 'results/motion-htp/<run-id>'
.\.venv\Scripts\python.exe -m scripts.bench_motion_htp $motion --standalone-only
.\.venv\Scripts\python.exe -m scripts.run_universal_overlay --frame-gen-only --monitor 0 --htp-motion $motion
```

To test enhancement separately, close standalone first. Select an imported
preset and a fixed ladder in the player. Auto ladder pauses rate control. Replace `half` with `quarter` for fewer keyframes.

```powershell
.\.venv\Scripts\python.exe -m scripts.run_universal_overlay --async --native --no-auto-preset --local-motion --effect-rate half --effect-prediction --htp-motion $motion
```

For live A/B tests use the generated DX11 fixture with no other player
running. The monitor check covers the primary screen temporarily and
expects 2880 × 1800. Logs contain timing data, with no saved game images.

```powershell
.\.venv\Scripts\python.exe -m scripts.pace_standalone --modes monitor --scene fractional --htp-motion $motion
.\.venv\Scripts\python.exe -m scripts.pace_dx11 --schedule async --family a --preset 2x_320_384 --hdr auto --scene half-refresh --seconds 10 --rounds 2 --measure-energy --display-events --htp-motion $motion --compositors quarter quarter-htp half-htp half
```

The trainer uses 49,152 generated patches with shifts, noise, lighting
changes and occlusion. A 5 × 5 cost surface, three cost statistics and
a symmetry flag occupy 32 channels with padding. Three W8A16 pointwise
convolutions with two ReLUs predict XY displacement, patch confidence
and support for a nonzero correction. Both grids are linted before
compilation. Only a successful HTP comparison writes the motion manifest.
Keep compiled files in the ignored results directory.

### Isolated graph measurements

The two graphs together occupy a 112 KiB context with zero reported spill.
Each ran for 150 timed iterations on V81 with the benchmark performance
vote and zero-copy ION. The table compares held-out displacement error in pixels
on synthetic patches with ground-truth support above 0.7. The two grids
use the same evaluation seed and overlap. The quantization column is mean
absolute deviation from the float network across all four outputs.

| Tile capacity | Median | p95 | Trusted patches | Native anchor → refined | Quantization |
|---|---:|---:|---:|---:|---:|
| 512 | 0.037 ms | 0.122 ms | 333 | 0.512 → 0.327 | 0.0064 |
| 9,216 | 0.050 ms | 0.104 ms | 6,026 | 0.520 → 0.329 | 0.0063 |

The anchor here is a generated residual target with zero correction.
Image replay and live measurements below include the real native search.

### Image replay on the X2 Elite Extreme

Two held-out seeds per scene (11 and 29) at 960 × 600. Lower is better
for mean absolute RGB error in 8-bit levels. Whole-frame targets are the
withheld odd frames. Lighting targets are the same source frame processed
in Sync on Preset A 320 → 384. Those error scales answer different questions.
Each comparison keeps the same keyframe indices, including across a cut.
The effect replay simulates 53 ms key latency at 30 source frames/s,
executes the models on hardware, and makes no attempt to simulate contention.

| Path | Scene | Frames | Native → learned error | Native → learned step (ms) |
|---|---|---:|---:|---:|
| Standalone | Whole-pixel pan | 34 | 0.8665 → 0.8665 | 0.43 → 1.22 |
| Standalone | Fractional pan | 34 | 2.3872 → 1.9934 | 0.43 → 1.00 |
| Half-rate effect | Whole-pixel pan | 68 | 4.4734 → 4.4700 | 0.56 → 1.33 |
| Half-rate effect | Fractional pan | 68 | 7.1266 → 7.1178 | 0.69 → 1.28 |
| Quarter-rate effect | Whole-pixel pan | 68 | 5.5130 → 5.5164 | 0.38 → 0.96 |
| Quarter-rate effect | Fractional pan | 68 | 7.9818 → 7.9756 | 0.42 → 0.78 |

These measurements predate the camera-pan shortcut. Step times are the average of the two run medians for midpoint generation
or local motion only. Rejected and expired refinements count in image
scores. The held-out test, signed brightness drift check and stationary
pixel runs protect text. On the fractional pan the small rectangle around
the fixed bar measured 2.1123 → 2.1198, even as overall error fell 16.5%.
The moving region improved from 2.5602 to 2.4334. Quarter-rate lighting
slightly regressed in the whole-pixel scene. No interpolation path is
promoted on this evidence.

### Live effect scheduling

Generated 2880 × 1800 DX11 card at 60 Hz in HDR, Async opaque presentation,
320 → 384, 10 seconds per run. The card runs as an emulated x64 process.
A used two rounds in reverse order. B had one screening round. PDH SoC
power is for the entire chip. The requested cadence can be interrupted
by invalidation and recovery. Fresh corrections/s counts distinct updates.

| Preset and schedule | Native → learned fresh/s | Native → learned p99 overlay gap (ms) | Native → learned SoC W | Learned fields delivered | Tiles accepted |
|---|---:|---:|---:|---:|---:|
| A half | 16.67 → 16.54 | 26.30 → 25.73 | 14.56 → 12.27 | 64 | 480 |
| A quarter | 15.46 → 15.29 | 25.49 → 26.17 | 11.30 → 11.65 | 48 | 367 |
| B half | 28.50 → 28.83 | 27.34 → 26.24 | 9.39 → 9.38 | 85 | 505 |
| B quarter | 18.38 → 18.55 | 25.45 → 25.81 | 9.58 → 8.25 | 190 | 1,075 |

Before checking enhancement occupancy, 343 of 392 calls expired in one
A half-rate run. With checks before and after packing, 20 requests expired
and 1,043 were deferred across two runs. This reduced wasted work, while
leaving few opportunities for learned corrections. B includes a further
check as the motion worker wakes. The application never preempts a running
graph. A race with a new submission can still cost a deadline. Session
reports separate deferred work, device calls, expirations, results delivered
on time and locally accepted tiles. An expiration can happen before dispatch.

The A trials varied from 43.4 to 60 displayed overlay FPS across the
eight runs. All B runs showed 59.9–60.0. These short samples don't
establish energy savings or a gameplay frame-rate improvement.

### Standalone HDR scheduling

The fractional card scrolls a seamless textured pattern five pixels
every four refreshes on the 120 Hz display. The target midpoint is 2.5
pixels from each endpoint. The original card scrolls an integer six
pixels every refresh. Both use the same emulated x64 background workload.
Each pair ran native, learned, learned, native for 12 seconds each.
Timing starts at the midpoint history update after readback and excludes
presentation. Displayed FPS and drop flags use the steady PresentMon
interval. These are overlay events, with no game running.

| Source | Matcher | Motion step (ms) | Displayed FPS | Drop flags across two runs |
|---|---|---:|---:|---:|
| 30 FPS fractional | Native | 11.92 | 60.00 | 1 |
| 30 FPS fractional | Learned | 14.31 | 60.00 | 1 |
| 120 Hz integer scroll | Native | 8.33 | 77.79 | 374 |
| 120 Hz integer scroll | Learned | 9.91 | 72.39 | 363 |

The high-rate card is a stress test. The learned path delivered fewer
frames and generated fewer submissions, so the smaller drop count is
not a win. Only four fields arrived in time from 1,139 requests.
Most tiles already matched at integer offsets or contained stationary
areas. To repeat this test replace `--scene fractional` with `--scene focus`.
Keep native motion for these sources.

On the fractional card the final player delivered 622 fields in time
from 715 requests, including 927,742 accepted tiles. It discarded 90
late fields. The remaining requests had no eligible tiles. Before
separating the integer sampling loop and skipping the mask for zero
offsets, the same four-run comparison averaged 13.25 and 15.99 ms.
The comparison spans different time windows and clock conditions.

The isolated 0.05 ms graph excludes the CPU cost surface, cache traffic,
RPC and scheduling. Even including just the graph call, the live learned
runs averaged about 0.48 ms per completed dispatch on this scene. Session `pack_ms` includes matching in the original build. See the
follow-up for separate counters and the revised processing path.

## Motion preparation and Clair Obscur

**For ordinary frame generation on the enhanced picture**, switch to Sync
and enable **Capture → Sync frame gen**. Leave `--htp-motion` out. Each
midpoint uses two completed enhanced frames. The option adds a frame
between them when the presentation queue allows it. It adds input delay.
The Async rate control instead moves lighting onto current originals.

### What the optional matcher now skips

* A sparse vote proposes an integer camera translation up to 32 pixels
  per axis. For each tile all rows of the two 8-bit motion guides must
  match at that displacement. Odd shifts also require matching the extra
  half-pixel tap borders. Occlusions, text and independently moving regions
  can therefore fall back locally. The first build enabled this for learned motion only.
  Both paths now share the improved check. HDR output still samples the original scRGB endpoints.
* A tile with too little disagreement or an excessive brightness change
  cannot pass the final acceptance rule. Check those conditions before
  evaluating the other 24 costs. Search and encode consecutive strips
  while their pixels are in cache. Validate the model output in parallel
  for large batches. The lower-rate effect path separately skips proven
  exact integer proxy matches.
* For at most 512 remaining candidates, the standalone and Sync paths
  can pack selected rows of the large grid into the smaller one. This
  requires an independent pointwise model. The V81 parity test shuffled
  512 rows and verified all 2,048 output codes bit for bit. The trainer
  now checks this before writing a new manifest.
* `pan_tiles` counts exact matches and `small_batches` counts batches
  moved to the small grid. `feature_worker_ms` and `search_worker_ms`
  sum elapsed strip times across CPU workers on the ordinary path.
  These sums can overlap. `pan_search_ms` and `pan_feature_ms` refer to
  the separate pan path. `pack_ms` measures elapsed time before requests
  that reach the inference step and includes other work.

### Repeating-texture and translation checks

Set `$motion` to the motion bundle and `$before` to the earlier console
player. The local replay alternates two generated 2880 × 1800 SDR endpoints in
both directions. Each median uses 32 measured steps after warm-up.
The error column compares the last midpoint with the known translation
in 8-bit RGB levels. This fixture deliberately stresses the coarse
matcher's ability to distinguish repeating patterns. It does not
represent general image quality.

| Shift | Prior → updated median (ms) | Prior → updated error | Prior → updated HTP calls incl. warm-up |
|---|---:|---:|---:|
| 6 pixels | 3.81 → 2.09 | 34.59 → 0.91 | 36 → 0 |
| 5 pixels | 3.76 → 2.19 | 33.27 → 1.16 | 36 → 0 |
| 4.5 pixels | 3.88 → 3.95 | 29.19 → 29.19 | 36 → 36 |
| Static | 1.69 → 1.83 | 0 → 0 | 0 → 0 |
| Moving patch | 2.04 → 2.13 | 0.59 → 0.59 | 36 → 36 |

Both exact pans bypassed the network for all 36 pairs and verified
318,600 tiles apiece. The patch used the small graph on every pair,
averaging 99 packed rows. That saved graph capacity without reducing
total step time here. The [later fractional-motion study](R14_MOTION_AND_ACCELERATORS.md#accuracy-checks)
addresses the large error on the 4.5-pixel chart.

The separate 960 × 600 withheld-frame replay still measured 2.3872 →
1.9934 on fractional pans against ordinary motion. The whole-pixel scene
with lighting changes measured 0.8665 → 0.8666. Across both lighting
cadences, all changes in mean image error were below 0.2%.

```powershell
.\.venv\Scripts\python.exe -m scripts.profile_midpoint $motion --player $before
.\.venv\Scripts\python.exe -m scripts.profile_midpoint $motion
.\.venv\Scripts\python.exe -m scripts.bench_motion_htp $motion
```

### Live checks in Clair Obscur

Window WGC, 2880 × 1800 HDR on the Snapdragon X2 Elite Extreme.
PresentMon tracked the game and player independently. The tests saved
timings only. The camera and GPU load were not locked. Source FPS means
game submissions. Shown FPS means overlay display events after discarding
two startup seconds and the last three seconds. The midpoint count covers
the full run and counts accepted submissions, which can differ from
display events.

| Sync, B 320 → 384, 11 s each | Source FPS | Fresh/s | Midpoints | Shown FPS | Mean midpoint step |
|---|---:|---:|---:|---:|---:|
| Enhancement alone | 22.91 | 17.75 | 0 | unavailable | — |
| Ordinary frame gen | 22.13 | 16.45 | 170 | 32.41 | 6.44 ms |
| Updated learned motion | 21.81 | 16.13 | 174 | 32.20 | 8.51 ms |
| Prior learned motion | 26.57 | 17.85 | 194 | 36.72 | 8.68 ms |

The first overlay trace was discontinuous, so its displayed FPS is
unknown. The two middle rows are the closest match for source cadence.
Ordinary frame gen maintained similar displayed cadence for less work.
The enhanced frames must still finish before interpolation. These data
do not establish input latency or game image quality.

For standalone, two 12-second runs per learned build in reversed order
gave the following means. The p95 column averages each run's p95
display interval. No exact pan tiles were detected in the two updated
runs. Lighting changes, moving geometry and resampling can invalidate
exact translation even when the camera appears to pan steadily.

| Standalone | Source FPS | Shown FPS | p95 gap | Mean midpoint step |
|---|---:|---:|---:|---:|
| Prior learned | 24.00 | 37.76 | 91.95 ms | 6.35 ms |
| Updated learned | 22.98 | 35.88 | 83.65 ms | 6.53 ms |

The lower p95 came with lower throughput, so there is no general game
speedup to claim. For the updated runs, measuring strip work showed about
0.60–0.69 summed worker ms of feature preparation per requested field.
Full search, the HDR guide and final pixel processing remain significant.

A separate ten-second screen of half-rate Async with B 320 → 384 gave
10.12, 9.95 and 10.43 fresh corrections/s for prior learned, updated
learned and ordinary motion, respectively. Corresponding game submissions
were 22.21, 23.36 and 26.74 FPS. These short, unmatched samples support
keeping the learned path opt-in.

To repeat the game checks, keep the borderless game focused, choose the
game PID and provide an earlier console player built with motion support.
Use the learned motion bundle from the reproduction section above.

```powershell
$gamePid = (Get-Process SandFall-Win64-Shipping).Id
$before = 'path/to/previous-player.exe'
.\.venv\Scripts\python.exe -m scripts.pace_motion_game --pid $gamePid --motion $motion --baseline $before --arms before after after before
.\.venv\Scripts\python.exe -m scripts.pace_motion_game --pid $gamePid --motion $motion --baseline $before --sync --seconds 11 --arms real native after before
.\.venv\Scripts\python.exe -m scripts.pace_motion_game --pid $gamePid --motion $motion --baseline $before --effect half --seconds 10 --arms before after native
```
