# Slip Angle · Clair Obscur and learned confidence

**Recommendation.** Keep Output Auto with Quality. Use A 320 → 384
for the most even overlay submission timing in this test. A448 delivered
more fresh corrections. Keep the existing motion and lighting algorithm.
The learned candidates reduced temporal error partly by weakening the
effect and did not preserve fidelity on new motion.

## Live comparison

*Clair Obscur: Expedition 33*, 2880 × 1800 borderless HDR, window WGC,
Preset A, Native Async, Local motion, T0, eight helpers. The first pass
lost focus during setup and was discarded. The eight accepted runs kept
the game in focus. Only counters and timestamps were collected. No game
images or model data are part of this report.

For each preset the order was Auto, Compatible, Compatible, Auto. Both
arms kept Quality, which the log calls `full`, and left Prediction off.
The Quality arm omitted any presentation and rate override. Compatible
forced the previous padded CPU route. Each row averages two per-run
summaries, 11 seconds each at A448 and 10 seconds at the pair. p99 gap
is between successful overlay submissions. p95 age measures how old the
correction was at submission. Both are in milliseconds.

| Preset | Output / compositor | p99 gap | p95 age | Fresh/s | System W | SoC W | NPU W |
|---|---|---:|---:|---:|---:|---:|---:|
| A448 | Compatible / CPU | 82.28 | 163.89 | 15.18 | 89.28 | 51.03 | 3.93 |
| A448 | Auto / CPU | 78.37 | 145.86 | 15.36 | 90.51 | 52.13 | 4.30 |
| A 320 → 384 | Compatible / CPU | 89.80 | 190.44 | 13.82 | 91.03 | 52.49 | 4.76 |
| A 320 → 384 | Auto / Hybrid | 59.66 | 156.06 | 13.15 | 87.96 | 50.74 | 5.14 |

Auto submitted 592/592 A448 images and 466/466 paired images via opaque
DXGI. No admission timeouts or opaque fallbacks occurred. A448 isolates
the presenter more directly. The paired test also moves composition to
Adreno, so that improvement cannot be credited to the swap chain alone.
NPU power rose in both comparisons. System power moved in opposite
directions. These short AC runs cannot predict battery life.

### What the display reported

PresentMon histories were checked inside the common steady window,
excluding the first second and last three seconds. The two Auto A448
traces reported 27.08 and 27.16 displayed overlay frames/s. The Auto
pair reported 24.30 and 23.23. All four had a continuous single overlay
chain with zero dropped flags inside those windows. Both Compatible
routes produced mixed chains and discontinuities. Their displayed rates
remain unavailable. Source submissions under opaque coverage cannot
establish game display FPS. No visual judgment about detachment is possible
from these counters.

There were still long **display** gaps. For adjacent shown frames, the
display gap equals the spacing of their submission times plus the change
in their submission-to-display delays. We count gaps above 100.25 ms to
avoid classifying timestamp noise at exactly twelve 120 Hz refreshes.

| Auto | Long gaps | Delay change exceeded submission spacing | Worst ms |
|---|---:|---:|---:|
| A448 | 7 | 2 | 142.0 |
| A 320 → 384 | 9 | 8 | 167.0 |

The paired path particularly warrants further tracing after submission.
This calculation cannot separate GPU queue residence, compositor scheduling,
driver behavior or scanout. The timing helper only reports the split
when the displayed history passes its continuity checks.

## Small learned correction study

[Intel's GFFE](https://www.intel.com/content/www/us/en/developer/articles/technical/gffe-g-buffer-free-frame-extrapolation.html)
motivated testing a separate shading correction after motion estimation.
[NVIDIA's neural adaptive sampling study](https://research.nvidia.com/sites/default/files/pubs/2020-05_Neural-Temporal-Adaptive/NTASAD_preprint.pdf)
illustrates predicting blend weights. HexEn's experiment has only
captured colors, old and current source timestamps and the player's
aligned result. It has no engine depth, ground-truth visibility or future
images.

The [offline study](../scripts/confidence_study.py) uses real local V81
inference and synthetic SDR BGRA inputs. It compares simulated Async
delivery with synchronous, per-frame output from the same preset. Neither
is ground truth for an artist's intended lighting. No game data is used.
The generated inputs and outputs live in a temporary directory. Model
parameters stay in memory. Only the aggregate report is retained.

- Twelve 36-frame clips at 960 × 600. Six training clips, six held out.
  Three training clips use different texture offsets. Three add moving
  foregrounds and independent lighting changes. Held-out motion includes
  radial patterns, a flash, parallax, reversals, occlusions and a cut.
- The first five frames of each clip are warmup. Inference runs at
  simulated delays of 37 ms for A448, 49 ms for A512 and 53 ms for A
  320 → 384. A rejected correction stays untouched. The two new parallax
  clips had only 10 and 12 accepted frames out of 31, limiting coverage.
- Training sampled 105,216 tiles of 12 × 12 pixels. Nine locations per
  tile provide 18 statistics of source color, mismatch, motion, age and
  edit strength. A 12-unit ReLU layer predicts a confidence multiplier
  and optionally a signed brightness residual. The joint network has
  254 trainable scalars. Its residual is capped at three code values.
  The bounded variant retains at least 70% gain and caps the offset at one.
  Unedited pixels stay unchanged.
- Targets are the reference correction relative to the current source.
  The objective is robust RGB error. The fixed-gain control searched
  0.40 to 1.00 on training tiles and selected 1.00. The initial narrower
  study informed model design. Only the two parallax clips were completely
  new to the second study.

The following table averages all six held-out clips equally. RGB is mean
absolute 8-bit channel error. Temporal measures absolute change in that
error signal between frames. Transition is RGB error on fixed event
indices. Strength measures mean absolute change from the original input.
Lower strength can make temporal metrics look better by dimming lighting.

| Method | RGB | Temporal | Transition | Strength |
|---|---:|---:|---:|---:|
| Current player / fixed gain | 3.944 | 3.668 | 4.550 | 2.883 |
| Linear features with output gates | 4.038 | 3.583 | 4.637 | 2.658 |
| Learned confidence | 3.969 | 3.600 | 4.578 | 2.728 |
| Joint confidence and light | 4.117 | 3.588 | 4.723 | 2.543 |
| Bounded joint | 3.988 | 3.560 | 4.604 | 2.644 |

The bounded model lowered temporal error by 2.9%, raised RGB error by
1.1% and weakened lighting by 8.3%. The independent parallax pair moved
from 7.900 to 8.066 RGB error. No learned path qualifies for the live
player. A useful next experiment would supervise attachment with known
synthetic visibility and match strength before training. NumPy network
timings exclude extraction and rendering and are not deployment timings.

## Visibility optimization

Reusing an immutable GPU edit separately from its mask was exact in the
controlled test. Live synthetic motion and repeat fixtures showed **zero**
extra avoided uploads because the aligned grids kept changing. That
candidate was removed. The retained change accelerates the regional mask
itself. Each complete interior row uses two four-lane NEON RGB comparisons.
Borders retain the scalar logic, including invalid cells and threshold ties.

200 timed pairs per pattern after 12 warmups, alternating order on the X2.
Every byte of every mask, cleared count and acceptance decision matched.

| 384 × 224 guide | Scalar median / p95 µs | NEON median / p95 µs |
|---|---:|---:|
| Translation | 47.8 / 50.7 | 22.2 / 24.1 |
| Translation and patches | 65.2 / 76.6 | 23.6 / 25.5 |

The FP16 GPU replay matched all previous measurements, including invalid
sample isolation and motion errors. A new held-key check verifies exact
restoration after uncovering the background. The game results above
predate this final mask optimization. This microbenchmark is not a claim
of faster gameplay.

## Where did the 100 ms gaps go?

A follow-up kept the paired preset, HDR, Auto and the two-slot chain
constant. Six focused 16-second runs used the order default, flush,
immediate, immediate, flush, default. Each steady PresentMon window
excludes one second at the start and three at the end. No images were
saved. Each entry below lists the two runs. Delays are milliseconds.

| Submission | Shown FPS | Drops | Gaps over 100.25 ms | p95 to display | p95 to GPU completion | Mean system W |
|---|---:|---:|---:|---:|---:|---:|
| Default | 24.15 / 23.68 | 0 / 0 | 8 / 3 | 53.67 / 51.68 | 47.14 / 43.86 | 89.02 / 92.64 |
| Flush before Present | 26.78 / 24.13 | 0 / 0 | 6 / 13 | 72.43 / 72.54 | 66.30 / 69.49 | 89.45 / 93.13 |
| Interval zero | 22.47 / 22.77 | 42 / 42 | 5 / 3 | 45.86 / 44.83 | 42.64 / 39.57 | 90.57 / 91.93 |

**Keep the default.** Interval zero can [replace queued frames](https://learn.microsoft.com/windows/win32/api/dxgi1_2/nf-dxgi1_2-idxgiswapchain1-present1).
Its latency distribution excludes those 84 drops. Flush made p95
worse twice. Game submission rate varied between 23.61 and 26.99 FPS.
These short runs do not show a power saving.

For each adjacent pair of displayed images, split the gap into submission
spacing, change in time to GPU completion, and change in remaining time to
reported display. [PresentMon metric definitions](https://github.com/GameTechDev/PresentMon/blob/main/README-ConsoleApplication.md)
describe the time to completion. Present API duration overlaps it.
For all 11 long gaps on the default, the largest component was the
increase in time to GPU completion (54.12–75.87 ms). Submission spacing
was 42.92–51.92 ms. The remaining delay changed by −7.92 to +0.62 ms.
The API call itself measured 0.13 and 0.16 ms at p95. This isolates the
phase, but cannot separate GPU queueing from execution, nor measure photons.
Incomplete or inconsistent events suppress the breakdown.

The two trials require a timed Auto Async session without preferences.
Run the comparison with the same foreground PID and local bundle as below.

```powershell
& .\.venv\Scripts\python.exe -B -m scripts.pace_game --pid (Get-Process SandFall-Win64-Shipping).Id --bundle models/dlss5_preseta_unified --preset 2x_320_384 --display-events --measure-energy --seconds 16 --rounds 2 --arms quality quality-flush quality-immediate
```

## Reproduce

Use a clean timing window with no competing player. The two game commands
require the foreground renderer PID. The lab can run without a game.

```powershell
$py = ".\.venv\Scripts\python.exe"
& $py -B -c "from scripts.run_universal_overlay import build_overlay; build_overlay()"
$game = Get-Process -Name SandFall-Win64-Shipping
$common = @("-B","-m","scripts.pace_game","--pid",$game.Id,"--bundle","models/dlss5_preseta_unified","--display-events","--measure-energy","--rounds","2","--arms","quality","compatible")
& $py @common --preset 1x_448 --seconds 11 --wait-focus 30
& $py @common --preset 2x_320_384 --seconds 10 --wait-focus 30
& $py -B -m scripts.confidence_study
& $py -B -m scripts.display_lab --replay
$cc = & $py -B -c "from scripts.run_universal_overlay import COMPILER; print(COMPILER)"
& $cc -std=c++17 -O3 -ffp-contract=off -static -Inative tests/gpu_readback.cpp -o results/maskbench.exe -ld3d11 -ldxgi
& .\results\maskbench.exe --mask-bench
```
