# Slip Angle · r14 development study

**Question.** Can the game supply every base frame while Hexagon supplies
only a fraction of the lighting updates? The overlay always needs a real
capture. A 30 FPS game still supplies at most 30 different base frames per
second. The counter for fresh corrections can be much lower.

[Follow-up in Clair Obscur, learned motion confidence and NEON verification](R14_CLAIR_AND_CONFIDENCE.md)

## Current recommendation

Choose **Output Auto** and **Neural rate Quality**. Auto selects the
presenter separately from the compositor. A compatible Async HDR game
window can use exact-size opaque DXGI with either CPU or Hybrid composition.
**Compatible** restores the padded CPU route. The controls and active
readout are described in the [manual](../QUICKSTART.md#neural-rate-and-prediction).

Quality offers every useful input to the latest-frame mailbox. Adaptive is
the power option. [Half+](R14_HALF_PLUS.md) favors alternating fresh
corrections and warps with short recovery periods. It exposes experimental Prediction. The original fixed
ratios and forced presentation routes are retained as diagnostic controls
for reproducing the measurements below, outside the normal panel cycle.

### One enhancement and one warp

For a 60 Hz source and a roughly 30 Hz inference budget, the half-rate
experiment offers every other capture to the enhancer. On intermediate
captures, keep the real current image and move the last valid lighting
correction using source motion. An offer can miss its deadline. Only
count completed updates, and retire stale corrections on a cut. A warp
cannot recover new lighting or detail in newly visible areas.

This is a time schedule. The existing 2× preset chains two enhancement
passes on one input. Standalone and Sync frame generation instead need
two real endpoints and synthesize an entire midpoint. Keep dense pixel
sampling on Oryon and budget Hexagon work against the primary enhancer.
See the [measured motion costs](R14_FLOW_PORTS.md).

### Did irregular sampling improve the picture?

We replayed the same generated 48-frame sequence with each offer schedule.
Each entry is mean absolute 8-bit RGB error against real inference for every
capture. Lower is better. This uses the CPU replay and the shipping choice
of alignment for each preset. Timing is simulated. Lighting prediction is
off. Phase starts at frame zero. The randomized arm skips one of each
three inputs using a fixed seed. The change rule offers a frame when
mean absolute change in an 80 × 50 thumbnail reaches eight code values
or the previous offer was three frames ago.

| Offers | A448 60 Hz | A pair 30 Hz | A pair 30 Hz, seed 11 | B pair 60 Hz |
|---|---:|---:|---:|---:|
| Quality | 2.404 | 4.388 | 4.253 | 1.745 |
| 3 of 4 | 2.678 | 4.388 | 4.253 | 2.042 |
| 2 of 3 | 2.404 | 5.009 | 4.652 | 2.151 |
| 1 of 2 | 2.567 | 4.388 | 4.253 | 2.258 |
| 1 of 3 | 2.404 | 5.223 | 5.285 | 2.522 |
| 1 of 4 | 2.567 | 5.521 | 5.144 | 2.971 |
| Randomized 2 of 3 | 2.493 | 4.968 | 4.430 | 1.925 |
| Thumbnail change | 2.484 | 4.131 | 4.330 | 1.859 |

Pair means 320 → 384. Completions were modeled at 37 ms for A448,
53 ms for the A pair and 16 ms for B. A busy worker can produce identical
timelines from different ratios. The change rule won once and lost on
the second texture offset. Randomized timing lost on all four RGB tests.
For B the random schedule improved temporal error from 2.630 to 2.547,
at the cost of higher RGB error. There is no consistent reason to skip a
frame for fidelity alone.

### Default route checks

On a 2880 × 1800, 120 Hz HDR desktop with a 60 Hz generated game window,
Preset A 320 → 384 selected Hybrid and submitted 350 of 350 frames through
opaque DXGI. Fast selected CPU and submitted 354 of 354 through opaque DXGI.
SDR and Compatible both submitted 354 through the padded route. No admission
timeouts were observed. The rebuilt A512 CPU route also submitted 292 of
292 frames with Quality and 294 of 294 with Adaptive through opaque DXGI,
with zero admission timeouts. Separate focus tests with two generated windows
passed three round trips each. B448 on CPU recovered in 70–107 ms and B
320 → 384 on Hybrid in 48–54 ms. These are visibility checks. A successful
submission does not guarantee a hardware plane or optical display timing.

### Is CPU diffusion worth trying?

[RDVFI](https://proceedings.iclr.cc/paper_files/paper/2026/hash/1a1f7aeb1f9bd9052cfd11181430b806-Abstract-Conference.html)
separates low-resolution motion generation from rendering.
[SpeedVFI](https://proceedings.mlr.press/v306/ding26t.html) distills
sequence interpolation into one denoising step. Interpolating a completed
sequence can use future information. Live HexEn only has older edits and
the current capture. A suitable model would need causal training,
confidence checks at reveals and stable output under repeated motion.

Consider an illustrative four-layer 3 × 3 network, with channel counts
12 → 16 → 16 → 16 → 3. At 384 × 224 one evaluation costs 582 million
multiply-accumulates. At the project's measured aggregate FP32 SME rate
of 1.46 TFLOP/s that is about 0.80 ms of arithmetic at ideal utilization,
before memory, activation, packing or scheduling costs. Four evaluations
would take at least 3.2 ms at that rate. This is a budget calculation,
not a trained network measurement. Precision, sparsity and smaller grids
can change it considerably. [The X2 tests](SNAPDRAGON_X2_EE_SILICON_REVIEW.md)
found two shared SME units and 128-bit non-streaming SVE2. The slow
pixel gathers in those tests do not measure dense convolution speed.

First test a deterministic confidence or residual head on a small grid.
Only consider a distilled denoiser if it beats the motion baseline on
held-out sequences, consumes less power than the work it saves and keeps
game frame-time tails stable under PRISM contention. No diffusion model,
training data or new weights were added.

## What other renderers can teach us

- [Microsoft Research's Deep Feature Flow](https://openaccess.thecvf.com/content_cvpr_2017/papers/Zhu_Deep_Feature_Flow_CVPR_2017_paper.pdf)
  runs expensive recognition work on selected frames and propagates features
  using motion. HexEn already publishes a small RGB correction and its guide.
  We transport those two together and leave the QNN graphs untouched.
- [NVIDIA's DLSS 4 architecture](https://www.nvidia.com/en-us/geforce/news/dlss4-multi-frame-generation-ai-innovations/)
  describes the transition from optical-flow hardware to learned flow and
  Blackwell hardware flip metering. [DLSS 4.5 dynamic generation](https://www.nvidia.com/en-eu/geforce/news/nvidia-app-dlss-4-5-dynamic-multi-frame-generation-available-now/)
  varies the generation multiplier with the target rate. We can adjust how
  often the worker sees a new input. Windows still owns display scheduling.
- [AMD's earlier FidelityFX interpolator](https://gpuopen.com/manuals/fidelityfx_sdk/techniques/frame-interpolation/)
  compares image and engine motion, detects disocclusions and fills gaps.
  [Its ML successor](https://gpuopen.com/learn/amd-fsr-redstone-developers-neural-rendering/)
  combines two rendered frames, optical flow, depth and engine motion.
  WGC supplies neither geometry nor guaranteed HUD-free captures. When a
  surface is lost, exposing the current game pixels is safer than filling
  the hole with guessed lighting.
- [Intel's GFFE](https://www.intel.com/content/www/us/en/developer/articles/technical/gffe-g-buffer-free-frame-extrapolation.html)
  separates motion, disocclusion and shading correction. This is especially
  relevant when latency rules out waiting for a future keyframe. Our
  predictor uses a small analytic fit. We did not import a vendor model.

At 60 FPS and quarter rate, key captures are nominally 66.7 ms apart.
With a 53 ms inference delay, frame 1 at 16.7 ms would wait until about
119.7 ms to interpolate between completed corrections 0 and 4. Live play
instead uses only completed work. True two-sided interpolation remains
an offline comparison idea.

## Three clocks

1. **Capture.** Track distinct mapped proxy pairs on Hybrid or changing
   fast-path frames on CPU. Duplicate redraws do not count as neural
   keyframes. A skipped camera stop gets a final offer if duplicates
   continue arriving. An offer can be superseded before inference begins.
2. **Inference.** Full keeps the normal producer schedule. Half and Quarter
   target every second or fourth changing input. Strong color discontinuities,
   failed alignment, gaps and a 120 ms refresh ceiling can trigger an early
   offer. Adaptive uses a sparse RGB change estimate. Changes above 0.12
   request full rate, moderate changes above 0.035 request half, and eight
   calm samples permit quarter. A subsequent revision compares average
   work time with the selected interval. If it takes at least 96% of the
   available time, Adaptive keeps the mailbox current at full rate. A lower
   86% exit threshold limits switching. Fixed rates are unaffected.
3. **Presentation.** Use the newest completed correction. Project it into
   the current base using global alignment and Local motion. On Hybrid a
   24 × 14 GPU pass checks the newest guide directly against the uploaded
   guide when CPU alignment is behind. Each 16 × 16 tile tests offsets up
   to four cells away and rejects weak or ambiguous improvements. Invalid
   samples never enter the color sum, normalization or confidence test.
   This pass has no additional GPU readback or swap-chain wait.

### Two-keyframe experiment

For each guide cell use two *real* published keys. Align the older one
to the newer one and the newer to the latest observation. Let a be the
guide RGB change between keys, and b the observed change since the newer
key. Project b onto a with a small regularizer. Attenuate the result for
unexplained color changes. Movement back toward the old color can reuse up
to 55% of the difference. Continuation is capped at 25% of one key interval.
Per-channel correction differences are clamped to 0.025. Ambiguous motion,
large color changes and old keys disable prediction. Only the display copy
changes. No prediction is written into the model's recurrent input, T4
history or subsequent real keyframe.

The capture owns the previous-key scratch. A new grid, target, large
discontinuity or predictor reset breaks the chain. A skipped input
never becomes a neural observation. Compare with T0 first. T4 has its own
[age limit and confidence checks](NEURAL_HISTORY.md), so it may have little
history left when keyframes are widely spaced.

## Motion validation

On the X2-90 GPU, the offscreen FP16 replay deliberately gave CPU alignment
the previous stationary guide and the shader the translated source.
Across 16 moving cases (including four foreground reveals), mean absolute
linear scRGB error fell from 0.005606 to 0.004929, about 12.1%. All 16
improved. The no-motion control was unchanged. The largest tested pan
still showed substantial residual error. This isolates one source of lag
with a frozen correction. It cannot prove that all gameplay trails are gone.

A separate test overwrote 15,336 rejected edit cells with extreme signed
RGB values. With a fractional offset at the foreground boundary, all FP16
output pixels stayed identical. This checks isolation of invalid samples.
It does not test whether the motion estimator detected every invalid cell.

## Preset A power and cadence

The first live series used two ten-second runs per setting, in opposite
orders. An emulated x64 DX11 card submitted at 60 Hz on a 2880 × 1800
120 Hz HDR desktop. HexEn used Preset A 320 → 384, Native Async, opaque
Hybrid, Local motion, T0 and AC power. Each cell averages both summaries.
Windows PDH measured gross rails. The age and gap columns use player
submissions, not optical scanout.

| Rate | Forecast | Fresh/s | Gap p99 ms | Age p95 ms | NPU W | SoC W | System W |
|---|---|---:|---:|---:|---:|---:|---:|
| Full | Off | 18.51 | 17.98 | 133.9 | 5.19 | 22.70 | 47.30 |
| Half | Off | 18.59 | 18.52 | 135.1 | 5.19 | 22.89 | 46.80 |
| Half | On | 18.65 | 18.67 | 135.3 | 5.19 | 22.53 | 45.72 |
| Quarter | Off | 14.63 | 18.41 | 134.6 | 4.23 | 21.95 | 45.57 |
| Quarter | On | 14.64 | 18.54 | 134.8 | 4.18 | 21.34 | 45.24 |
| Adaptive | On | 14.64 | 20.27 | 134.9 | 4.25 | 21.24 | 45.61 |

Half rate still supplies work faster than the NPU finishes it. Quarter
rate saved about a watt on the NPU at the cost of fewer real corrections.
NPU energy per fresh correction was roughly 280 mJ at Full and 286 mJ at
Quarter with prediction. The gain came from doing less work. The short
runs cannot establish a battery-life improvement. Adaptive had a worse
tail in this scene. The table predates the additional cut gate and CPU
compositor integration.

## Fidelity replay

Here the player ran real V81 inference over 48 generated 960 × 600 BGRA
frames, with a translating texture, changing illumination, a moving patch,
a fixed stripe and a cut. The reference executes the same preset on every
source frame. Model input and output history are disabled for isolation.
The batch simulator selects a new input only when the prior job has finished
and the minimum cadence interval has elapsed. Its presentation deadline
is 4 ms after each source tick. This differs from the live latest-input
mailbox. At 60 Hz and 53 ms, for example, that discrete clock rounds all
three requested intervals to four ticks. The individual inference calls
are real but their delivery times are simulated.

Mean absolute RGB error uses 8-bit code values, excluding six startup
frames. Temporal error is mean absolute change in the error image between
adjacent frames, so a constant offset has no temporal cost. The original
CPU alignment control is Guarded. The trial adds a second spatial check
and fractional refinement to accepted translations. It cannot override
a rejected cut. These are CPU compositor results, separate from the HDR
GPU replay.

| A preset | Source Hz | Delay ms | Original → refined RGB | Original → refined temporal |
|---|---:|---:|---:|---:|
| 320 → 384 | 30 | 53 | 4.571 → 4.388 | 3.994 → 3.981 |
| 320 → 384 | 60 | 53 | 6.779 → 6.448 | 4.404 → 4.206 |
| 448 | 60 | 37 | 2.576 → 2.404 | 2.267 → 2.226 |
| 512 | 60 | 49 | 3.127 → 3.095 | 2.262 → 2.341 |

Keep the ordinary A512 host alignment because temporal error rose. The
other two presets use the additional check on uniform grids. These are
provisional choices. A second texture offset (seed 11) confirmed the
A448 direction at 60 Hz (RGB 2.507 → 2.346, temporal 2.357 → 2.344).
For A 320 → 384 at 30 Hz the second replay improved RGB 4.451 → 4.253
while temporal error rose slightly from 4.141 to 4.143. The two-seed
mean still improved. These tests share scene structure. Results on real
faces, alpha effects, camera turns and rapidly changing shadows are still
needed.

### Does the second key help?

The replay forced the same delivered source indices for each pair below.
The columns compare warp alone with prediction added to that warp, using
the experimental alignment for all four rows, including A512. The last
two columns count frames that reached prediction out of 42 scored frames.
Low coverage means little evidence either way.

| A preset | Hz | Half RGB | Quarter RGB | Half predicted | Quarter predicted |
|---|---:|---:|---:|---:|---:|
| 320 → 384 | 30 | 4.388 → 4.424 | 5.521 → 5.519 | 28 | 3 |
| 320 → 384 | 60 | 6.448 → 6.446 | 6.448 → 6.446 | 2 | 2 |
| 448 | 60 | 2.404 → 2.407 | 2.567 → 2.571 | 12 | 7 |
| 512 | 60 | 3.095 → 3.086 | 3.204 → 3.207 | 5 | 2 |

A blind forward extrapolation increased error on both A and B. The
guide-conditioned version reduced that risk but still produced mixed
results. Half at A 320 → 384 and 30 Hz also increased temporal error from
3.981 to 4.089. Keep prediction optional. No claim of improved general
fidelity or game FPS follows from these trials.

## Single-pass host follow-up

On the padded CPU compositor with Local motion, the same generated 60 Hz card
ran for eight seconds per setting. These are single runs on AC, in the
order shown within each preset. They test the scheduling path and power
direction, with less confidence than the paired Hybrid measurements.
Prediction was requested at both reduced rates.

| Preset | Rate | Fresh/s | Gap p99 ms | Age p95 ms | NPU W | SoC W |
|---|---|---:|---:|---:|---:|---:|
| A512 | Full | 20.00 | 25.89 | 111.8 | 5.34 | 31.67 |
| A512 | Half | 19.85 | 25.83 | 129.3 | 5.07 | 29.40 |
| A512 | Quarter | 14.71 | 25.86 | 127.7 | 4.04 | 29.70 |
| A448 | Full | 26.31 | 25.86 | 94.4 | 5.43 | 31.72 |
| A448 | Half | 26.30 | 25.65 | 110.6 | 5.09 | 31.33 |
| A448 | Quarter | 14.70 | 25.95 | 111.9 | 3.28 | 29.26 |

Half did little to change completed work and made corrections roughly
one frame older. This motivated the saturation check. The initial A448
Adaptive run lacked stable power coverage and is excluded.

### Adaptive recheck

After adding the saturation check, one additional eight-second Full /
Adaptive pair per preset gave the following results. These comparisons
use the revised player and the same moving card.

| A preset | Full → Adaptive fresh/s | Full → Adaptive p95 age ms | Full → Adaptive NPU W | Adaptive skips |
|---|---:|---:|---:|---:|
| 512 | 19.87 → 20.01 | 118.3 → 118.0 | 5.34 → 5.11 | 6 / 474 |
| 448 | 26.32 → 14.95 | 93.9 → 112.5 | 5.38 → 3.19 | 353 / 474 |

A512 previously deferred 236 of 472 steps and increased p95 age by 16.9 ms.
The recheck kept the queue supplied. A448 saw quieter motion on its own
grid, so Adaptive still permitted quarter rate. Less power there came
with 18.6 ms more p95 correction age. Use Full for motion fidelity and
check for trailing light before choosing a reduced rate. The sparse
change estimate depends on grid sampling and is not a measure of game FPS.

### Neural history compatibility

The revised Hybrid player also ran Preset A 320 → 384 at T4 25% on the
60 Hz card. Six seconds each at Half, Quarter and Adaptive with prediction
gave 17.49, 14.40 and 14.37 fresh corrections/s. All three sessions reported
variant 4, active opaque output and zero admission timeouts. The p95
correction ages were 150.6, 134.9 and 134.9 ms respectively. This was a
compatibility check. The short runs do not establish a quality benefit
for T4. Keep T0 as the starting point.

## Reproduce locally

The older host measurements used padded CPU presentation. Current automatic
host runs can use opaque DXGI. Check the session output counts before
comparing across builds.

Run from a source checkout with local bundles. The display fixture opens
its own generated window. Do not compare timing runs with another player
or compiler active. The replay writes temporary generated BGRA frames and
retains timing and error reports under ignored results directories.

```powershell
$py = ".\.venv\Scripts\python.exe"
& $py -B -c "from scripts.run_universal_overlay import build_overlay; build_overlay()"
& $py -B -m scripts.display_lab --replay
& $py -B -m scripts.effect_replay --rates --family a --preset 1x_448 --hz 60 --latency 37
& $py -B -m scripts.effect_replay --rates --family a --hz 30 --latency 53 --seed 11
& $py -B -m scripts.effect_replay --rates --family b --hz 60 --latency 16
& $py -B -m scripts.pace_dx11 --family a --preset 2x_320_384 --scene half-refresh --hdr auto --seconds 6 --rounds 1 --compositors auto-output auto-fast auto-sdr cpu
& $py -B -m scripts.effect_replay --family a --hz 30 --latency 53
& $py -B -m scripts.effect_replay --family a --hz 60 --preset 1x_512 --latency 49
& $py -B -m scripts.pace_dx11 --family a --preset 2x_320_384 --scene half-refresh --hdr auto --seconds 10 --rounds 2 --measure-energy --compositors opaque half-warp half quarter-warp quarter adaptive
& $py -B -m scripts.pace_dx11 --family a --preset 1x_512 --scene half-refresh --hdr auto --seconds 8 --rounds 1 --measure-energy --compositors host-full host-half host-quarter host-adaptive
& $py -B -m scripts.pace_dx11 --family a --history --preset 2x_320_384 --scene half-refresh --hdr auto --seconds 6 --rounds 1 --compositors half quarter adaptive
```
