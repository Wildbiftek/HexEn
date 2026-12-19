# r13 display lab

For the player, start with the [opaque DXGI results](#opaque-dxgi-candidate).
For a breakdown of the stages, follow the [Windows 11 scanout tests](#windows-11-scanout)
and [live Hexagon integration](#live-hexagon-integration).

The basic probe uses a moving DX11 card with a frame number, known
background colors and a scrolling pattern. It needs no model. Other
sections explicitly use local Hexagon bundles or a foreground game.
The feedback check samples only the marked patch. The tools save
measurements without exporting screenshots or changing game settings.

## Run locally on Windows on Arm

Use a source checkout with LLVM-MinGW ARM64 and x64 compilers and the
same capture headers as the player. The optional PresentMon service and
SDK provide display diagnostics. No QNN SDK, bundle or Python ML packages
are needed for the probe. Keep the desktop unlocked and let the test
window occupy the chosen output. Use Ctrl+C in the terminal to stop.
Each command creates a numbered directory under `results/display_lab`
except for enumeration and offline verification.

```powershell
$py = ".\.venv\Scripts\python.exe"
& $py -B -m scripts.display_lab --list
& $py -B -m scripts.display_lab --output 0 --replay
& $py -B -m scripts.display_lab --output 0 --trace --seconds 4 --arms game capture clear signed rgba epsilon approx marker copy shader full proxy lighting prepared hybrid
& $py -B -m scripts.display_lab --pad --trace --seconds 4 --arms marker shader cpu cpu-light lighting hybrid
& $py -B -m scripts.display_lab --load bandwidth --seconds 5 --rounds 2 --arms game capture copy shader full proxy cpu cpu-light lighting hybrid
& $py -B -m scripts.display_lab --format bgra8 --hd --interval 2 --trace --arms clear rgba marker
& $py -B -m scripts.display_lab --format fp16 --grid 384 --trace --arms signed
& $py -B -m scripts.display_lab --gpu-time --arms copy shader full proxy rounded lighting prepared hybrid
& $py -B -m scripts.display_lab --rebuild-rate 60 --trace --arms marker lighting hybrid
& $py -B -m scripts.display_lab --rebuild-rate 60 --trace --arms lighting-marker hybrid-marker
& $py -B -m scripts.tune_pipeline --screen-display results/display_lab/RUN
```

Replace RUN with the printed directory name. `--hd` sizes the window.
`--interval 2` requests every second refresh from the synthetic source.
Neither sets a physical display mode. `--format` sets both fixture and
capture format. BGRA8 on an HDR desktop is a compatibility test only.
Run on an SDR desktop separately to qualify SDR. `--pad` adds the two
transparent bottom rows. `--grid` scales the blend chart. Test compact
planes independently of padding. `--rate` controls the chart, while
`--rebuild-rate` controls other display work. Neither controls game FPS.

## Data flow

```text
x64 fixture → game swap chain ──────────────────────────────────┐
        │                                                      │
        └→ Window WGC → original GPU texture                   │
                              │                                │
        CPU reference    staging → NEON JBU → FP16 upload      │
        prepared grid    Oryon gain → Adreno JBU + relight     │
        raw grid         Adreno gain + JBU + relight           │
                              │                                │
                 ┌────────────┴────────────┐                   │
           direct full image        signed residual            │
                 │                         │                   │
                 └─────────────→ DirectComposition → DWM / display
```

The protected surface holds a residual until replaced. The full image
covers the moving base. The game and reconstruction can run at different
rates. Frozen edits produce **zero new neural results**. The harness
uses a four-thread Oryon compositor canvas for the reference. The moving
test uses the same synthetic field and constant guide for the three
producers. The offscreen replay instead uses source-matched guides, a
1280 × 800 FP16 source with negative channels, hard edges and highlights,
Balanced Surface Lock, RGB-JBU, 160-nit paper white and 1.35× boost.
`prepared` moves only the fixed gain onto the CPU. Motion, temporal
conditioning and live neural updates are outside this benchmark.

| Arm | What it measures |
|---|---|
| game / capture | Source alone / source with latest-frame WGC draining |
| clear / rgba | Transparent control / bounded source-dependent premultiplication |
| signed / epsilon / approx | Signed test, base-compensated and proxy-compensated alpha sweeps |
| marker | Shader passthrough with a separate 64 × 1 frame-ID readback |
| copy / shader | Same-format GPU copy / explicit pixel load to presentation buffer |
| full / proxy / rounded | Shader passthrough with an independent full readback, dual proxy or dual proxy with extra FP16 rounding |
| cpu / cpu-light | NEON reconstruction and full output / signed residual upload |
| lighting / prepared | Raw correction grid / CPU-prepared gain with signed GPU output |
| hybrid | GPU reconstruction directly into the full-image swap chain |

The 320 × 192 and 384 × 224 proxies each take four samples of the
original image at quarter-cell positions with aspect fitting and edge
extension. The packed 384 × 416 FP16 staging texture is 1.278 MB versus
41.472 MB for a native FP16 image. These logical sizes exclude GPU
traffic for sampling, display, presentation and any copies. The ring
checks readiness and skips work when full. Proxy trials test availability
and readback cost without consuming the result in QNN.

WGC owns two capture surfaces. Three staging slots retain asynchronous
copies. Three swap-chain buffers use a frame latency limit of two.
The display lab uses [FLIP_SEQUENTIAL](https://learn.microsoft.com/en-us/windows/win32/api/dxgi1_2/nf-dxgi1_2-idxgifactory2-createswapchainforcomposition)
at interval one, so the CPU control isolates the compositor and is not a
replacement for an r12 player comparison.

## Reading the evidence

- `summary.json` records binaries, driver, active output, source, timing
  and settings. Each raw trial contains capture IDs, WGC timestamps,
  QPC ticks before and after Present, asynchronous readbacks and media
  statistics. Successful API calls alone cannot establish visibility.
- `--trace` starts PID-filtered PresentMon clients. Each history must
  have a single identifiable swap chain and valid timing. Display FPS
  requires at least 80% time coverage and a display time for every
  non-dropped record. Missing values stay unknown. Marker joins require
  exactly one PresentMon start inside a measured call. Its source age
  starts at the source Present return. It is not input latency.
- `--gpu-time` records a separate diagnostic series. Nonblocking timestamp
  queries span the command group, including any optional staging work.
  Disjoint intervals are rejected. CPU and GPU intervals can overlap.
- In `blend.json`, each epsilon is rounded to FP16. For a stored RGB
  value P and alpha a, source-over gives P + (1 − a)I. The chart uses
  adjacent test and opaque reference strips over 0.5, 0.0625, 0.875 and
  1.5 scRGB backgrounds. The first six rows test alpha from zero through
  1/255. Remaining rows test positive, negative, black, white, opaque
  and transparent controls. Conventional bounded RGBA math applies
  only in [0,1]. Two conventional nonnegative source-over planes cannot
  encode independent signed subtraction. A stale base introduces a
  separate motion error even when the stored arithmetic is exact.
- The [DXGI alpha definition](https://learn.microsoft.com/en-us/windows/win32/api/dxgi1_2/ne-dxgi1_2-dxgi_alpha_mode)
  permits additive behavior. Preservation of negative values and
  post-blend pixels must be verified independently. The replay verifies
  shader output before blending. Window capture exclusion is requested
  and read back. A visible hardware plane, monitor feedback immunity,
  correct transfer functions across demotion, and optical output are
  separate questions. No synthetic profile is eligible for Auto.

## X2 Elite Extreme measurements

Windows 11 ARM64, Adreno X2-90 driver 32.0.181.0, 2880 × 1800
at 120 Hz, 10-bit HDR panel, 160-nit SDR white. These are synthetic
screens on one output. First-generation Snapdragon X, other displays,
VRR transitions, sustained energy and live gameplay remain unverified.

### Display versus submission

On the exact-size swap chain the source ran at 119.5 displayed FPS
in the marker trial. The shader submitted 401 frames over four seconds.
PresentMon reported 186 drops and 215 displayed IDs. These gave 53.61
unique images/s with a 66.70 ms p99 gap. Source Present return to
overlay display was 41.45 ms median and 49.78 ms p95. The padded run
gave 58.62 unique images/s, 58.33 ms p99, and 41.44 ms median age.
Neither geometry made the overlay follow every new source image.

Of 213 exact-size frames that could be matched to a concurrently
displayed base, none showed the same source ID. The median separation
was two source frames. The 234 padded matches also had zero identical
IDs. This is a timing observation on the marker path. It does not
measure the visible error of a moving correction.

The adapter reported hardware composition flags 3, overlay format
flags 0 and overlay color space flags 1 for both BGRA8 and FP16.
The test card's hardware-composed independent flip (PresentMon mode 8)
did not extend to the lighting swap chain. Valid lighting media samples
reported composition (mode 0), with composed flip (PresentMon mode 4)
in matched traces. No independent lighting plane was confirmed. Do not
infer a frame rate from a static chart when DWM drops identical content.

### GPU timestamp diagnostics

Two reversed four-second trials per arm, no PresentMon. The first
column averages the two per-trial medians. The last column divides
the sum of valid GPU intervals by the observation window. It is neither
physical engine utilization nor an estimate of FPS loss. The arms run
at different achieved rates. Compare similar workloads and retain both
trial values in the raw report.

| Work | GPU interval ms | Valid samples | Interval share |
|---|---:|---:|---:|
| GPU copy | 0.405 | 803 | 4.9% |
| Pixel load | 0.432 | 805 | 5.2% |
| Pixel load + native staging | 1.425 | 756 | 13.9% |
| Pixel load + dual proxy | 0.926 | 792 | 10.2% |
| Pixel load + rounded dual proxy | 0.928 | 774 | 9.6% |
| Signed residual | 0.758 | 887 | 9.5% |
| CPU-prepared gain + residual | 0.761 | 900 | 9.9% |
| Hybrid direct output | 0.761 | 893 | 9.7% |

The rounded proxy matched all 442,368 channel values on the offscreen
fixture. The simpler proxy differed on 169,053 values with a maximum
error of 0.000977. The full-image passthrough and neutral edit were
exact. With nonzero raw edits, direct JBU differed from NEON by
0.000163 mean absolute scRGB units and 0.007813 maximum. Adding the
stored signed residual back to the correct base in software yielded
0.000129 mean and 0.004944 maximum. These checks cover one fixture,
one white point and one motion-free configuration.

### Contention control

Two reversed five-second runs per arm used twelve x64 workers and a
dependent full-frame GPU copy workload. The card alone averaged 18.69
Present returns/s. The following figures use host clocks. Display and
GPU timestamp tracing were off. The CPU control consumes an earlier
completed staging copy at a capture wake, which adds a scheduling
interval. The GPU paths can return while presentation is still queued.
The acquisition column must not be interpreted as end-to-end latency.

| Arm | Source returns/s | Source interval p99 ms | Acquisition to overlay return p95 ms |
|---|---:|---:|---:|
| Passive WGC | 18.38 | 59.34 | — |
| GPU copy | 18.11 | 62.63 | 0.38 |
| Pixel load | 18.23 | 60.03 | 0.50 |
| Native staging | 17.97 | 63.21 | 0.55 |
| Dual proxy | 18.01 | 59.80 | 0.54 |
| Oryon direct | 17.77 | 63.44 | 74.24 |
| Oryon lighting | 17.62 | 63.30 | 76.20 |
| Adreno lighting | 18.16 | 60.17 | 0.51 |
| Adreno direct | 18.31 | 60.18 | 0.50 |

Native and compact readback readiness were first observed at 43.06
and 43.46 ms p95 respectively. Polling at capture wakes limits the
precision. Reducing the copied bytes saved GPU work in the lighter
timestamp runs but did not establish earlier CPU access here.

### Cadence and stale corrections

Two additional marker arms copy the source ID alongside the GPU
reconstruction. With an uncapped source, the lighting run gave 174
usable comparisons and the direct hybrid run gave 236. Every match
used an older source with a median difference of two IDs. Limiting
lighting reconstruction to 60 Hz yielded the same median separation
across 161 comparisons. The 60 Hz hybrid trace and 30 Hz lighting
trace lacked usable display histories. The 30 Hz hybrid marker join
was partial. These short tests cannot select a reconstruction rate.
At 1080p BGRA8 with a half-refresh fixture on the same HDR desktop,
all 147 overlapping marker comparisons matched the same base ID.
Mode, window size and source rate changed together.

The 320, 384, 448, 512 and 640 scaled charts did not establish an
independent lighting plane. The 320 trace was inconclusive. The other
four yielded composed samples. The driver can change routes dynamically.
Treat eligibility and on-screen fidelity as separate decisions.

An offscreen motion test translates the source by 12 pixels and
introduces a rectangle with no valid history. The CPU reference moves
the guide and edit together, recomputes the result on the new base and
clears the newly revealed region. Errors below are absolute linear
scRGB units across 3,072,000 channels.

| Reuse policy | Mean error | Maximum |
|---|---:|---:|
| Hold old plane | 0.008288 | 0.298584 |
| Shift by known displacement | 0.001486 | 0.119629 |
| Shift and clear known invalid pixels | 0.000000025 | 0.000977 |
| Clear whole plane | 0.017469 | 0.222656 |

The displacement and mask in the table are supplied by the test.
The same replay separately runs the player's guarded alignment and
local tile matcher without supplying the expected displacement or mask.
All four pure translations were accepted. For 3, 6, 12 and 24 pixels
respectively, measured mean errors were 0.002140, 0.001090, 0.004122
and 0.001516. Each improved on holding the old correction. Introducing
the new rectangle caused rejection in all four cases. This removed
stale lighting from the rectangle but also cleared the entire remaining
image. The matcher only sees the available capture. It cannot observe a
future scanout image.

Keep independent lighting experimental. Test region-level invalidation
against actual cuts before changing rejection. The rounded proxy is
the leading candidate for neural input validation on actual bundles.

## Live Hexagon integration

The source player has a session-only **Capture → Hybrid GPU** option.
The model-free lab above and the live player share the HLSL implementation
in `native/hybrid_shader.hpp`. The player compiles it on first use with the
Windows shader compiler. The default remains CPU. Hybrid requires a
unified 320 → 384 pair, Native, Async, a compatible FP16 HDR window
capture and a shared D3D11 device. See [player controls](../QUICKSTART.md#hybrid-gpu-experimental-r13-source-builds).

1. Draw the rounded proxy from the current WGC texture, using an owned
   GPU crop only if a shader view is unavailable. Copy the packed grids
   into a bounded three-slot staging ring. When all slots are busy, skip
   the request. Use event queries without flushing and nonblocking Map.
2. Load the newest completed pair with its original source timestamp.
   Unpack FP16 to RGB floats on Oryon. Exact input repeats do not need a
   new offer. The existing Async producer still owns the neural frontend,
   inter-pass bridge, signed QNN calls, history and publication.
3. Align the immutable result to the latest available guide with the
   existing pan and Local Motion code. On a failed match, test whether
   a textured, coherent background still dominates the frame. Require
   support in every quadrant and reject widespread disagreement.
   Even a successful regional recovery preserves the producer's cut
   boundary. Do not advance neural history for a display-only update.
4. Mark invalid cells and unreliable 8 × 8 grid regions. Upload aligned
   edit and guide data, including validity in the guide alpha. In the
   final pixel pass, check the **current** GPU proxy against the four
   nearby guide samples. Either side of a fine edge can match. Apply
   RGB-JBU, Surface Lock, strength, boost, HDR relighting and HUD Guard
   to the current native WGC pixels. The last two rows remain transparent.
   Release the capture frame after the last GPU read, before Present.
5. Reject stale guides independently of inference speed. With regional
   checks and Local Motion, the display may reuse an aligned correction
   for two measured work periods plus two source intervals and 18 ms,
   up to 160 ms on changing input. Fade the last 16 ms of an extension.
   This policy never waits for another result. Unavailable or rejected
   corrections draw the clean current image.

The live path uses direct full-image output. No independent transparent lighting plane
is assumed. The WGC source still drives rendering and proxy polling.
A completely static window may hold the last presentation until another
capture arrives. The CPU stall-redraw path is inactive during hybrid
rendering. CPU-only features, including snapshots and foveation, return
to CPU operation. Shader initialization failure is recorded in the
session report. Use the ordinary CPU route for calibrated Auto profiles.

### Reproduce the live tests

These commands use installed local weights with an animated x64
synthetic source. The verification arm also stages the native source for
an in-memory NEON comparison. It reports errors and stores no images.
Keep verification separate from performance tests. The `global` control
turns regional checks off and retains ordinary local matching.

```powershell
$py = ".\.venv\Scripts\python.exe"
& $py -B -c "from scripts.run_universal_overlay import build_overlay; build_overlay()"
$args13 = @("-B","-m","scripts.pace_dx11","--schedule","async","--preset","2x_320_384","--hdr","auto")
& $py @args13 --family b --scene busy --seconds 6 --rounds 1 --compositors verify fallback
& $py @args13 --family a --scene busy --seconds 6 --rounds 1 --compositors verify fallback
& $py @args13 --scene bandwidth --seconds 10 --rounds 2 --compositors cpu hybrid
& $py @args13 --scene bandwidth --seconds 10 --rounds 2 --compositors cpu hybrid --display-events
& $py @args13 --scene half-refresh --seconds 10 --rounds 2 --compositors cpu hybrid --display-events
```

Results are written under `results/pace-dx11`. `hybrid` in each session
records offered, mapped, skipped, suppressed and CPU fallback counts,
including the reason for fallback. `--display-events` excludes one second
of startup and the final three seconds from **both** PresentMon histories.
If a history is discontinuous, displayed rates stay unavailable. The
source and player are distinct PIDs. A successful presentation does
not prove that the compositor displayed that image.

### First live results on X2

Two reversed ten-second pairs using Preset B and the x64 bandwidth
fixture, 2880 × 1800 HDR, with tracing off. Percentiles are averages
of per-run values. Counts are totals. The initial and revised age rules
use the same short reuse window at this workload's measured B timings.

| Measurement | CPU | Hybrid |
|---|---:|---:|
| Target Present returns/s | 30.40 | 31.67 |
| Target interval p99 (ms) | 42.06 | 36.83 |
| Player Present gap p99 (ms) | 61.59 | 42.50 |
| Player gaps above 50 ms | 36 | 1 |
| Fresh corrections/s | 26.64 | 29.58 |
| Player CPU core equivalents | 0.87 | 0.17 |

With tracing on, the bandwidth target displayed 30.44 → 31.63 FPS
with similar p99 intervals (41.68 → 41.66 ms). At half refresh the
target stayed at 60 FPS. Hybrid's **overlay** had dropped presentations
in both scenes. Its measured display rates averaged only 13.68 and
37.42 FPS respectively. CPU overlay histories were incomplete. These
results cannot establish a visible pacing improvement.

The offscreen replay also runs the live shader and actual motion
matcher. Across four foreground reveals, mean absolute linear scRGB
error fell from 0.017463 with whole-frame rejection to 0.001373 with
regional recovery. The largest error in newly revealed areas was
0.000977. All four pure pans retained lighting, but average error
rose from 0.002217 to 0.002788 compared with the CPU matcher. The
full-scene cut control was rejected. These fixtures justify further
testing only. No game, physical panel color, or sustained power result
is implied.

### Preset checks and age limit

The high-refresh synthetic card exposed a Preset A issue. With a fixed
short limit, 459 of 535 presentations rejected a result on age alone.
A pair of neural passes typically took about 50 ms. A result often hit
the previous age limit shortly after first use. The protected reuse
rule above kept the input freshness check and shortened the effect near
expiry. The next six-second verification had two age rejections and
ten total clean presentations out of 654. This comparison uses different
sample lengths and is diagnostic.

| Live verification on the 120 Hz card | Preset A | Preset B |
|---|---:|---:|
| Paired proxy frames checked | 648 | 643 |
| Channel values compared | 286,654,464 | 284,442,624 |
| Values differing from NEON | 0 | 0 |
| Corrections first used/s | 18.63 | 57.51 |
| Unedited presentations | 10 / 654 | 4 / 649 |

Two reversed seven-second Preset A pairs without the extra comparison
readback delivered 18.75 → 18.77 fresh corrections/s, 1.96 → 0.21 CPU
core equivalents and a player submission p99 of 17.20 → 17.06 ms.
The input parity checks cover this test card and display mode. They
do not imply bitwise agreement after JBU or after Windows composition.

A final presentation-interval comparison used the revised player with
Preset B. Two bandwidth pairs averaged 31.45 displayed source FPS at
interval one and 31.39 at interval zero (`--compositors hybrid mailbox`).
Both interval-zero overlay traces were discontinuous. The interval-one
player averaged only 12.05 displayed FPS in that series. Keep interval
one and investigate the drops before any promotion.

## Clair Obscur

The live comparison used an in-focus 2880 × 1800 HDR window, a 120 Hz
display, Preset B 320 → 384, Native Async, Local Motion and eight helper
threads. Only timings and counters were saved. Two 14-second CPU/Hybrid
pairs ran in reverse order, before the pan refinements. The table averages
each pair of run summaries. Game display timing excludes the first second
and last three seconds for event delivery. Player statistics use the full
session. The second game-only control lost focus and was excluded.

| Metric | CPU | Hybrid |
|---|---:|---:|
| Displayed game FPS | 21.18 | 21.48 |
| Player CPU, equivalent cores | 0.615 | 0.103 |
| Player submission gap p99, ms | 86.73 | 70.51 |
| Fresh corrections/s | 15.87 | 15.20 |
| Correction age p95, ms | 159.62 | 147.24 |

This supports a CPU saving. Game FPS varied between rounds and fresh
correction throughput fell slightly. Keep Hybrid optional.

### Why the drop flags disagree

Two more reversed rounds of CPU, Hybrid and interval-zero Hybrid used
11-second sessions with an independent media-statistics observer. For each
successful Async submission, capture the QPC bounds of Present1 and its
GetLastPresentCount ID. Join a PresentMon row only inside that call.
Match the ID to the PresentCount and PresentRefreshCount returned by
GetFrameStatisticsMedia. Reset the ID namespace on chain replacement or
resize. See Microsoft's [flip model](https://learn.microsoft.com/en-us/windows/win32/direct3ddxgi/dxgi-flip-model)
and [media counters](https://learn.microsoft.com/en-us/windows/win32/api/dxgi1_3/ns-dxgi1_3-dxgi_frame_statistics_media).

| Steady windows combined | Submitted | DXGI IDs seen | PM drop flags | Flagged but seen by DXGI |
|---|---:|---:|---:|---:|
| CPU | 357 | 309 | 277 | 230 |
| Hybrid interval 1 | 295 | 267 | 211 | 194 |
| Hybrid interval 0 | 306 | 247 | 278 | 222 |

Missing IDs are unresolved. Sampling can skip an image and a successful
Present1 alone cannot establish delivery. The earlier PresentMon-only
overlay FPS figures above must be treated as inconclusive. These counters
also cannot establish which physical panel pixels changed.

There is still real unevenness in the Windows display history. For
interval-one Hybrid, 66 observed consecutive ID pairs were separated by
at least ten refreshes. All 66 submissions were less than 67 ms apart.
In 41 cases the following ID arrived within two refreshes. The worst
gap was 20 refreshes (about 167 ms) after a 65.8 ms submission gap.
Next, correlate these long-then-short sequences with GPU completion and
DWM latch timing. Interval zero had fewer observed long gaps but more
unresolved IDs. A one-slot attempt hit an admission timeout. Keep two
slots and interval one.

### Reproduce the audit

Use a source build and the local PresentMon service and SDK. Leave the
game in focus. Substitute its renderer PID for the example.

```powershell
$py = ".\.venv\Scripts\python.exe"
& $py -B -m scripts.pace_game --pid 1234 --bundle models/dlss5_presetb_unified --seconds 11 --rounds 2 --display-events --presentation-probe --arms current hybrid hybrid-mailbox
& $py -B -m scripts.presentation_audit "results/pace-game/<run-id>"
```

Use the second command on a completed run. Keep the audit separate
from performance tests. The diagnostic thread samples at a requested
3 ms interval and records changes only. The session stores bounded
arrays of per-call and independent observations. Disjoint statistics
remain explicit. The display JSON includes the audit, exact joins and
refresh-count gaps for adjacent observed IDs only.

The `hybrid-early` arm enables a separate timing experiment. A completion
event can wake the existing WGC wait once and offer a ready proxy to
Hexagon before the next capture. A waiting game frame has priority.
The event cannot authorize a blocking map or extend the capture deadline.
One 13-second pair reduced unedited submissions from 46/252 to 14/260
and median correction age from 108.7 to 94.1 ms. Fresh corrections/s fell
from 14.02 to 11.95. The reversed control timed out at admission. Leave
early dispatch restricted to explicit timed sessions.

### Pan follow-up

Hybrid with Local Motion checks accepted offsets on a staggered sample
grid. An alternative must pass the existing scene and texture checks,
reduce clipped error by over 20% and win in at least three quadrants.
Neighboring scores estimate a fractional residual within half a grid cell.
Only display alignment changes. The producer still sees scene cuts.

| Offscreen linear scRGB mean absolute error | CPU | Earlier Hybrid | Revised Hybrid |
|---|---:|---:|---:|
| Four horizontal pans | 0.002217 | 0.002788 | 0.000694 |
| Same pans with a new foreground patch | 0.017463 | 0.001373 | 0.000827 |
| Eight additional reverse, vertical and diagonal pans | 0.006946 | — | 0.001187 |

The maximum error on exposed pixels was 0.000977. The stationary
control measured 0.000163. CPU still won the 7-pixel vertical case
(0.000166 versus 0.000621). The last sampling changes were checked
offscreen. A controlled in-game pan and a sustained power comparison
remain open.

The final local build also ran the Preset B half-refresh DX11 card.
All 130,056,192 proxy values across 294 pairs matched the NEON path.
The early-offer and CPU fallback checks both ran, with no admission
timeouts in the three half-refresh checks. A separate busy-card parity
run matched 52,641,792 values but incurred a 100 ms admission timeout.
Exclude it from pacing comparisons and retain it as a stress failure.

## Windows 11 scanout

On this X2-90, **opaque full-image output can reach independent flip**.
This is a replacement image containing the captured scene and the edit.
It still needs the full-resolution Adreno shader. An independent,
transparent lighting plane over the original game remains unconfirmed.

The lab exercises Microsoft's [Composition Swapchain API](https://learn.microsoft.com/en-us/windows/win32/comp_swapchain/comp-swapchain).
It checks both support queries, binds a presentation surface into the
DirectComposition visual and registers three D3D11 textures. Each
texture has an availability event and a persistent render-target view.
The manager can report queued, skipped or canceled presents, display
instances of composition frames, and independent flip times. A status
of queued does not count as displayed. The display lab matches tagged
instances to presentation IDs inside the measurement window. It reports
full flip cadence only with complete timestamps from one output. The
player also reports gaps between adjacent independently flipped IDs.
Interrupt time is in 100 ns units and is kept separate from QPC.

### What reached hardware

The following runs used the generated DX11 card and a frozen correction.
The desktop remained at 2880 × 1800, 120 Hz HDR. Window capture, capture
exclusion and the Hybrid shader were retained for the full-image tests.

| Presenter | Observations |
|---|---|
| Exact-size DXGI, premultiplied | Composed flip in both four-second light runs. 108.2 and 112.2 submissions/s. |
| Presentation manager, shared buffers | Composed, including 333/333 Hybrid IDs. |
| Displayable buffers, premultiplied | 299/302 Hybrid and 285/291 lighting IDs observed composed. No direct observations. |
| Displayable, 384 × 224 scaled to desktop | All 270 RGBA, signed and small-alpha chart IDs observed composed. |
| Displayable, opaque FP16 | All 956 measured light-load IDs independently flipped across two runs. 119.75 and 120.00 FPS with display p99 of 8.42 and 8.45 ms. All 149 bandwidth IDs also flipped, with p99 near 83 ms. |
| Exact-size DXGI, opaque | All 480 light-load samples reported DXGI overlay mode and PresentMon mode 8. A separate bandwidth run reported 75 overlay samples. |
| Displayable, opaque BGRA8 | All 357 measured shader IDs independently flipped on the HDR desktop. |

The `output-marker` arm reads back 64 pixels from the **rendered target**
before presentation. The opaque manager produced 596 distinct, ordered
frame numbers in 596 light-load submissions, 73/73 under bandwidth
pressure and 360/360 at 1080p. This checks source progress while covered.
It does not measure post-blend pixels, optical display latency, or immunity
to feedback in monitor capture. The covered source can have an incomplete
PresentMon stream. Never turn a missing source history into zero FPS.

### Hexagon player comparison

The generated DX11 window and the actual Preset B model ran at
2880 × 1800 HDR with Native Async, 320 → 384 and Local Motion.
Each comparison used two nine-second rounds in reversed order. The
first pair compares the normal padded, premultiplied Hybrid presenter
with the opaque presentation manager. The second uses exact-size opaque
DXGI as the control and reuses the manager's cached render-target views.
Numbers are means of per-run statistics. The target rate comes from
the test window's Present returns.

| Workload and player | Target FPS | Player submission p99 (ms) | Fresh edits/s | Correction age p95 (ms) |
|---|---:|---:|---:|---:|
| Busy · normal Hybrid | 119.56 | 16.88 | 58.59 | 50.94 |
| Busy · manager | 119.18 | 11.75 | 58.39 | 47.31 |
| Bandwidth · normal Hybrid | 31.53 | 42.03 | 29.98 | 76.02 |
| Bandwidth · manager | 32.32 | 35.20 | 31.07 | 68.83 |
| Busy · opaque DXGI | 119.57 | 12.59 | 58.34 | 45.77 |
| Busy · manager with cached views | 119.38 | 12.41 | 58.32 | 48.77 |
| Bandwidth · opaque DXGI | 32.33 | 35.10 | 31.29 | 68.71 |
| Bandwidth · manager with cached views | 32.21 | 35.81 | 30.81 | 68.78 |

The first manager comparison reported independent flip on 2,092/2,114
submissions in Busy and 563/578 in Bandwidth, including startup and drain.
P99 gaps between **adjacent confirmed display IDs** were 8.37–8.39 ms
and 58.30–58.34 ms respectively. The slower display tail under pressure
remains important even with regular CPU submissions. The target's Busy
p99 also rose from 9.18 to 9.73 ms. These short tests do not establish a
gameplay or energy win.

The results favor testing **exact-size opaque DXGI** first for supported
Window WGC Hybrid sessions. It reached similar cadence without the
additional presentation-manager dependency. Retain the manager as an
independent diagnostic. Test real game progress while covered, Alt+Tab,
HDR changes, capture exclusion and demotion with other windows on top.
The shipping path retains its padded geometry and CPU default.

### Reproduction

Use Windows 11 ARM64 and the source toolchain. For the optional benchmark
copy Microsoft's [Presentation.h](https://github.com/microsoft/win32metadata/blob/main/generation/WinSDK/RecompiledIdlHeaders/um/Presentation.h)
and [PresentationTypes.h](https://github.com/microsoft/win32metadata/blob/main/generation/WinSDK/RecompiledIdlHeaders/um/PresentationTypes.h)
to `results/comp_sdk/`. These headers stay local. Stock DXGI builds
work without them. Only the separate timed player build accepts
`--scanout`. It needs a local unified bundle and an active HDR Window
WGC route. An incompatible route ends the test. The standard source
player now supports the optional `--opaque-dxgi` path.

```powershell
$py = ".\.venv\Scripts\python.exe"
& $py -B -m scripts.display_lab --presenter displayable --arms rgba signed epsilon --grid 384 --seconds 3
& $py -B -m scripts.display_lab --presenter opaque --arms hybrid output-marker --seconds 4 --trace
& $py -B -m scripts.display_lab --presenter dxgi-opaque --arms hybrid --seconds 4 --trace
& $py -B -m scripts.composition_lab --build-player
& $py -B -m scripts.pace_dx11 --player results/display_lab/scanout_player.exe --schedule async --preset 2x_320_384 --hdr auto --scene bandwidth --seconds 9 --rounds 2 --display-events --compositors hybrid scanout opaque
```

Use `--scene busy` for the lighter case. The two workload generators
in the display lab and in the live model harness have different costs.
Compare only within a harness. The optional game harness accepts
`--arms hybrid hybrid-opaque hybrid-scanout` with `--display-events`.
It records missing game histories explicitly. Keep focus, display mode
and scene constant. No game screenshots are needed.

### Vulkan

The native ARM64 Vulkan driver on this machine exposed FP16 linear scRGB
on a Win32 surface, with a [composite alpha mask](https://docs.vulkan.org/refpages/latest/refpages/source/VkCompositeAlphaFlagBitsKHR.html)
of 1 (opaque only). The Microsoft D3D12 translation device advertised
premultiplied alpha but lacked the FP16 scRGB surface pair. Neither
reported the combination needed for the transparent HDR experiment.
This is a surface capability check. Vulkan rendering speed and external
texture interop were not tested. To repeat, point the following command
to a local Khronos Vulkan-Headers include directory.

```powershell
& $py -B -m scripts.composition_lab --vulkan-include "<Vulkan-Headers>/include"
```

## Opaque DXGI candidate

The normal ARM64 source player accepts `--opaque-dxgi`. This implies
Hybrid, uses an exact-size flip-discard buffer with alpha ignored, and
retains the two-slot waitable queue. It requires FP16 HDR Window WGC,
capture exclusion confirmed by Windows, the ordinary interval, and
the existing [Hybrid settings](../QUICKSTART.md#hybrid-gpu-experimental-r13-source-builds).
Monitor capture, duplication, incompatible views, and CPU composition
use the padded path. A failed opaque chain creation retries with padded
buffers. The Capture tab reports the chosen presenter, without assuming
that Windows promoted it. The default stays unchanged.

### Clair Obscur and power

On AC at 2880 × 1800, 120 Hz HDR, the game ran with Preset B, Native
Async 320 → 384, Local Motion and eight helper threads. Both live
comparisons used the original timed opaque build. The later allocation
and focus changes were checked on the generated card.

Two reversed pairs of 13-second diagnostic runs yielded 483/483
confirmed opaque IDs in the steady windows. PresentMon reported mode 8
throughout those windows. Padded Hybrid ran in mode 4 with 421/434
IDs confirmed by DXGI. Adjacent observed IDs were separated by at
least ten refreshes in 35/481 opaque intervals and 53/406 padded
intervals. The first pair favored padded and the second favored opaque.
The worst confirmed opaque gap still reached 15 refreshes (125 ms).

Four separate one-minute runs used opaque, padded, padded, opaque order.
One external Windows PDH sampler ran throughout, with readings integrated
only inside each arm. No scheduler or display observer thread ran.
Two earlier focus interruptions produced no accepted power comparisons.

| Mean of two runs per setting | Padded Hybrid | Opaque DXGI |
|---|---:|---:|
| System power, W | 84.25 | 82.20 |
| SoC power, W | 47.00 | 46.91 |
| NPU power, W | 1.69 | 1.71 |
| Player CPU, core equivalents | 0.104 | 0.085 |
| Player submission gap p99, ms | 60.24 | 59.07 |
| Correction age p95, ms | 130.30 | 126.52 |
| Fresh edits/s | 18.12 | 18.21 |
| Admission timeouts | 0 | 0 |

System power fell in each pair, but the SoC and NPU differences were
small and inconsistent. These are gross whole-machine readings during
short gameplay runs. Longer runs with controlled motion are needed to
establish energy savings. With opaque coverage, PresentMon missed about
45 seconds of source events per minute. The game harness now withholds
that FPS estimate when the interior source history is incomplete. Opaque
**overlay** display traces remained continuous at 24.73 and 24.66 FPS.
The padded overlay traces were discontinuous. No game FPS gain is claimed.

### Focus and capture safety

On focus loss the opaque option invalidates the capture generation.
The window stays hidden until the next generation presents. Only compiled
shaders are cached across Hybrid teardown on the same D3D device. The
opaque path also skips the staging texture and CPU upload canvas until
fallback. At this resolution their combined nominal size is 79.1 MiB,
excluding driver padding. This is allocation arithmetic, not a measured
working-set change. The rebuilt source player completed 1,063 opaque
presentations on the Preset B busy fixture and 416 on the Preset A
half-refresh fixture. The incompatible Fast fixture used CPU composition
for all 846 frames. None of these checks timed out at admission.

The generated focus test uses two separate processes and checks the
foreground owner before sending each Alt+Tab. Three transitions in each
direction passed on both builds. After shader caching, the overlay
returned 49–104 ms after the target regained focus. These are visibility
checks, not an optical latency measurement. Different background loads
prevent attributing the entire difference to the cache.

The feedback fixture renders a magenta patch over a known gray area and
classifies one pixel per stream every fifth frame. A blocking diagnostic
initially hit admission timeouts. The final nonblocking check saw
192/192 correct output and window samples plus 96/96 clean monitor
samples at 120 Hz. The separate 60 Hz check also passed. This only
covers the tested driver, WGC routes and patch. No images were saved.

```powershell
& $py -B -m scripts.pace_game --pid 1234 --bundle models/dlss5_presetb_unified --display-events --measure-energy --seconds 60 --rounds 2 --arms hybrid-opaque hybrid
& $py -B -m scripts.display_lab --presenter dxgi-opaque --arms feedback feedback-monitor --seconds 4 --trace
& $py -B -m scripts.opaque_focus --switch-test-windows
```

Replace the PID with the foreground game renderer. Use a separate
`--presentation-probe` run for display IDs. The focus test intentionally
switches windows, so leave the keyboard alone until it exits.
