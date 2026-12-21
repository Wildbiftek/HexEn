# Game pacing and Preset A experiments

The [Clair Obscur admission trials](R15_PIPELINE.md#clair-obscur-admission-and-source-starvation)
led to the r15 default of offering a completed proxy during any busy slot wait on eligible DX12 windows. Most slow frames waited after submission. The motion-guided
fallback remains a generated replay experiment.

The [predictive admission study](R15_PIPELINE.md#predictive-admission-and-sustained-power)
separates stalls before a capture notification from DXGI slot delays.
Use the timed DX12 modes to compare recovery and sustained power.

The [live adaptive scheduling study](R15_PIPELINE.md#clair-obscur-and-adaptive-proxy-scheduling)
compares combined graphics, split graphics and asynchronous compute in Clair
Obscur. Fixed compute delivered the freshest corrections. The timed adaptive
trial monitors how quickly neural inputs become usable and how often frames
are submitted. Auto remains unchanged.

The [synthetic GPU packet study](R15_PIPELINE.md#synthetic-gpu-packet-ordering)
joins Windows scheduler events with actual DX12 timestamps. Under copy pressure
the compute proxy improved displayed cadence and reduced correction age.
These are generated-window results. Auto remains unchanged.

**r15 graphics experiments.** [Clair Obscur and the direct capture trial](R15_PIPELINE.md#clair-obscur--window-wgc-and-presentation-latency) show why Auto remains unchanged. Ordinary DX12 delivered more frames with longer display delay. Splitting submission reduced fresh corrections in gameplay. Direct capture removed the full-frame crop copy, but still stalled under severe synthetic pressure.

The [DX12 queue study](R15_PIPELINE.md#where-the-gpu-time-went) matched 2,385 submissions
to Windows display histories in Clair Obscur. Most long delays accumulated before the
first DX12 GPU marker. The timed high-priority queue did not reliably improve delivery.

The [independent queue probe and scheduling trials](R15_PIPELINE.md#contention-and-submission-timing)
found 57 of 69 paired slow direct frames still waiting over 40 ms after the preceding
HexEn render had finished. The game also had outstanding renders during those waits.
Selective early proxy submission and brief pre-capture delays remain experiments.
The shorter confirmation reversed the initial throughput gain.

The [capture-ready timing study](R15_PIPELINE.md#preparing-proxies-before-capture)
covered 3,521 displayed frames. Preparing proxy grids early saved about 0.18 ms
on the capture thread. Waiting to select the newest prepared pair recovered
freshness, but the game and overlay still had longer tail delays. In 488 of 494
slow frames, over 40 ms elapsed between Present return and reported render
completion. Keep the normal handoff while investigating that interval.

The [DX12 passthrough controls](R15_PIPELINE.md#dx12-passthrough-and-queue-isolation)
reproduced long waits with a single crop copy and zero measured NPU calls. Across
the paired game runs all 135 frames over 80 ms spanned two or more reported game
render completions. Isolating the 11On12 capture queue from rendering helped
some runs but did not reliably protect game frame times. Use the render-order
report for timing correlations only. Game Present order cannot establish GPU
packet scheduling order.

## Which clock matters in r13?

The game submits an image, HexEn receives a capture, Hexagon finishes
a correction, and Windows presents the overlay. Each stage has its own
clock. A high overlay rate can include reused corrections. An opaque
image can hide the game's presentation events from a trace.

Use the [Pit Crew comparison](R13_DISPLAY_LAB.md#opaque-dxgi-candidate)
for the current player and [presentation ID audit](R13_DISPLAY_LAB.md#why-the-drop-flags-disagree)
for the limits of drop counts. The older runs below compare CPU schedules.
The r12 term *hybrid backoff* refers to a timing policy, separate from
r13's Hybrid GPU compositor.

## Clair Obscur · Expedition 33

**Early r12 baseline.** The initial build still stuttered. See the [shipped cooldown change](#pending-copies-and-redraw-cooldowns) for the final r12 measurements. This baseline used a
2880 × 1800 HDR window on the X2 Elite Extreme, PRISM x64, Window WGC,
Preset B 320 → 384, 1.35× boost, Async, Local motion and automatic CPU
sharing. The thermal governor reported Hot in all four active runs.
The existing tray session was paused with the loupe closed. Off means
no additional overlay was started. Each active arm used its corresponding
build and unified bundle. This measures the combined change.

PresentMon recorded the game's own swap chain. The overlay recorded
its own submissions and timings separately. The two clocks were matched
by the QPC window. Six focused runs of about 12 seconds each ran in the
order below. No images were saved.

| Run | Game FPS | Game p95 / p99 ms | Overlay gap p99 ms | Overlay gaps >50 ms | Fresh corrections/s | Readback Map p50 / p95 ms |
|---|---:|---:|---:|---:|---:|---:|
| Off | 31.53 | 35.26 / 37.19 | — | — | — | — |
| r11 | 29.42 | 38.00 / 39.17 | 91.48 | 96 | 20.65 | 25.5 / 60.2 |
| r12 | 27.73 | 47.12 / 61.88 | 101.64 | 84 | 19.63 | 26.0 / 63.2 |
| r12 | 28.18 | 40.19 / 42.57 | 101.49 | 96 | 19.52 | 26.9 / 62.9 |
| r11 | 28.51 | 38.50 / 40.20 | 100.09 | 97 | 19.53 | 26.6 / 61.9 |
| Off | 30.67 | 35.30 / 36.87 | — | — | — | — |

The game recorded 13 intervals over 50 ms in the first r12 window and one
in the second. The equivalent r11 counts were one and zero. PresentMon
reported no dropped presents in the matched windows. Variation between
the two r12 runs makes a specific regression difficult to attribute.
The game and overlay cadence both warrant further investigation.

The largest measured blocking stage was the D3D11 staging texture
`Map(READ)` immediately after `CopySubresourceRegion`. On r12 median
composition took 5.4 ms and NPU execution 16.5–16.6 ms. These stages
overlap. Map can include queued GPU work and synchronization. The timing
does not isolate the copy engine or establish PRISM as the cause.
A separate DXGI trial gave a 27.3 / 63.2 ms Map median / p95, but
PresentMon lacked coverage during the active window. A retry lost focus.
Neither contributes to the comparison.

### Bounded GPU readback

**Immediate readback won the original queue-depth comparison.** See
[the later capture-buffer trials](#windows-capture-buffers-under-contention)
for the current recommendation. A second focused session
compared three settings of the same r12 executable and B bundle. It used
the HDR setup above, Window WGC and the same PRISM and thermal settings.
Run order was immediate, one slot, two slots, then the reverse. Each
12-second run had one game interval over 50 ms and zero dropped game
presents. No game images were saved. Values below are arithmetic means
of the two runs per setting, including the per-run percentiles.

| Pending copies | Game FPS | Game p99 ms | Overlay p99 gap ms | Overlay gaps >50 ms/run | Fresh edits/s | Correction age p95 ms |
|---|---:|---:|---:|---:|---:|---:|
| Immediate | 29.42 | 39.34 | 73.45 | 94 | 21.10 | 116.02 |
| One | 29.12 | 39.87 | 78.74 | 88.5 | 21.33 | 116.96 |
| Two | 28.97 | 39.63 | 72.46 | 85.5 | 19.94 | 147.52 |

| Pending copies | Map p95 ms | Capture arrival through Map p95 ms | Present p95 ms |
|---|---:|---:|---:|
| Immediate | 59.27 | 59.34 | 0.41 |
| One | 0.09 | 60.33 | 0.44 |
| Two | 0.08 | 61.24 | 36.53 |

Two slots cut long overlay gaps by 9% but cost about 31.5 ms of correction
age. Present p95 reached 25.64 and 47.42 ms. The GPU still had work
queued when the CPU became available. Only 33–45% of frames had usable
source timestamps, so the comparison uses host arrival for correction
age. The small differences in game FPS need longer trials.

In live Async, `--readback-depth 1` or `2` submits that many staging copies
at most. A separate completed texture supports redraws. At 2880 × 1800
FP16, each pending texture adds about 39.6 MiB before alignment. Completion
events wake the worker even on a final static frame. The newest completed
copy wins. The input timestamp travels with the texture through presentation.
Resize, capture reattachment and bypass invalidate pending work. Sync and
recording keep the immediate path. Check `live_stages_ms.ring` for fallback,
peak occupancy and superseded copies.

The experimental `--readback-depth auto` limits the queue to one pending
copy after two readbacks of at least 33 ms in four frames or a Present of at least 8 ms.
It allows two again after 12 consecutive frames below 20 ms readback and
4 ms Present. After 60 consecutive limited observations it can release
the idle second texture. Both textures must have been allocated and the
spare must have no pending copy. The completed image stays available.
The next two-slot submission recreates the spare if needed. At 2880 ×
1800 FP16 each released texture represents 39.6 MiB of pixel data before
alignment. The driver decides when physical memory is reclaimed. See
`live_stages_ms.ring.spare_releases` for the release count.

On a synthetic 2880 × 1800 HDR x64 DX11 card, 272 dependent GPU copies
per frame brought the target to 30.5–30.8 FPS. Two reversed eight-second
runs per policy produced the following means. Present p95 stayed below
0.5 ms on average, so this workload only reproduced part of the game load.

| Readback | Overlay gaps >50 ms/run | Correction age p95 ms | Fresh edits/s |
|---|---:|---:|---:|
| Immediate | 17 | 82.01 | 26.41 |
| Two | 20 | 82.24 | 25.33 |
| Auto | 16.5 | 81.55 | 25.77 |

Auto limited concurrency on 149 frames across these two runs. There is no
clear advantage over immediate readback here. On the 60 FPS SDR card all
three policies had zero overlay gaps above 50 ms over six seconds each.
The HDR Sync control submitted zero ring copies with auto requested.
The next section covers the subsequent game trial.

### Presentation backpressure

**Earlier comparison.** The most promising combination in Clair
Obscur was adaptive readback with a two-frame presentation limit. It
kept corrections fresh but produced more overlay gaps over 50 ms. A
single frame limit before capture hurt pacing in both runs.

Eight focused 12-second trials used one local r12 build, the same B
bundle, 2880 × 1800 HDR, Window WGC, Async 320 → 384, Local motion and
automatic CPU sharing. The game was running under PRISM. All runs were
Hot. The order below was followed by its reverse. PresentMon reported
zero dropped game presents in the matched windows. Values are means
of two per-run statistics. The counts are per run.

| Readback / presentation | Game FPS | Game p99 ms | Overlay gap p99 ms | Gaps >50 ms | Fresh edits/s | Age p95 ms | Queue wait p95 ms | Present p95 ms |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| Immediate / default | 28.34 | 48.12 | 88.24 | 86 | 20.66 | 120.57 | — | 0.35 |
| Auto / default | 28.55 | 41.78 | 80.46 | 94 | 20.24 | 120.17 | — | 0.41 |
| Auto / 1 before capture | 27.70 | 58.22 | 117.38 | 119.5 | 15.71 | 154.52 | 65.62 | 0.32 |
| Auto / 2 before capture | 29.29 | 40.37 | 84.36 | 93.5 | 20.93 | 117.09 | 0.002 | 0.37 |

The control went from 29.32 to 27.35 FPS and its game p99 from 39.48
to 56.77 ms. Both two-frame trials ran together in the middle, at
29.39 and 29.19 FPS. This order and the late slowdown rule out a strong
claim about game FPS. The one-frame limit produced 122 and 117 long
overlay gaps even though Present itself returned quickly. Waiting before
capture serialized work. Adaptive readback reached two pending copies,
then spent most of each run limited to one. No gate timed out or fell
back. The age column includes readback residence and tracks host capture
arrival to overlay submission. It cannot measure photon latency.

`--present-queue 0` keeps the existing device limit. `1` and `2` create a
[waitable DXGI swap chain](https://learn.microsoft.com/en-us/windows/win32/api/dxgi1_3/nf-dxgi1_3-idxgiswapchain2-getframelatencywaitableobject)
with a [per-chain limit](https://learn.microsoft.com/en-us/windows/win32/api/dxgi1_3/nf-dxgi1_3-idxgiswapchain2-setmaximumframelatency).
An admission lasts until an actual presentation, including across skipped
frames. The renderer keeps the existing full upload and synchronized
Present. A failed setup retries with the original chain before changing
color format. A wait failure or 100 ms timeout disables further explicit
waits on that chain. The comparison rejects fallbacks and tracks
`live_stages_ms.admission_wait` separately from `present`.

**Follow-up with synthetic frames only.** `--present-queue late` sets the
limit to one and waits just before upload, after releasing the input.
With the HDR bandwidth scene, two reversed six-second trials per option
gave 0.20 ms p95 admission wait versus 26.60 ms for early admission at
one frame. Target FPS fell from 30.88 to 30.00 and long gaps rose from
7 to 13. The synthetic scene favored early admission, the opposite of the
game result. All three SDR repeat tests (control, late and two frames)
had zero gaps above 50 ms. These are functional and load checks.

Reproduce the live comparison and the separate follow-up with these commands.

```powershell
.\.venv\Scripts\python.exe -B -m scripts.pace_game --pid <game-pid> --bundle results/r12/b --arms immediate guarded guarded1 guarded2 --seconds 12 --rounds 2
.\.venv\Scripts\python.exe -B -m scripts.pace_dx11 --scene bandwidth --preset 2x_320_384 --arms immediate guarded1 late guarded2 --seconds 6 --rounds 2
```

For a longer trial use `--rounds 4` with the four game modes. After each
forward/reverse pair the harness rotates the order by two positions.
This places each mode in every position once. Check display intervals
alongside admission delay. A smaller Map or Present number alone is
insufficient.

### Corrections during readback

The next experiment uses the synthetic HDR bandwidth scene. It keeps the
stock B 320 → 384 models, Async, Local motion, automatic readback depth
and a two-frame presentation limit. The variants share the same capture
and output formats. No game image is used.

- `--readback-whole` tries a whole-resource copy when a single-sample
  texture has one mip, one slice and no crop. Cropped inputs keep the
  region copy. The hardware test checks both routes with nontrivial row
  pitch for BGRA8, FP16 and RGB10A2.
- `--readback-refresh` allows the WGC worker to present a completed
  correction for the exact retained image while the GPU copies the next
  one. A newer completion takes priority. It uses the existing completed
  texture and checks the capture stamp. It does not create another NPU job.
- `--readback-refresh-ms N` delays that optional redraw until N milliseconds
  since the previous presentation (0–40). WGC arrivals with queue space
  and GPU completions can end the wait early.
- `--readback-profile` in a logged session uses per-slot D3D11 timestamp
  pairs and [disjoint checks](https://learn.microsoft.com/en-us/windows/win32/api/d3d11/ne-d3d11-d3d11_query).
  Query collection never requests a flush. The Adreno driver reported
  only 0.003–0.004 ms at p95 between markers around a full HDR copy.
  That interval cannot account for a 39.6 MiB transfer and the 24–25 ms
  host readback. Do not infer effective memory bandwidth or pure GPU
  queue delay from these markers. Use the full arrival-to-map interval,
  target cadence and correction age.

Two reversed eight-second rounds with timestamps enabled showed the
tradeoff. Immediate refresh dropped overlay gap p99 from 64.01 to
39.42 ms, while the target fell from 31.29 to 29.59 FPS and HexEn CPU
use rose from 0.66 to 1.02 cores. Refresh reduced the time that a
completed edit waited for display. It did not accelerate readback.

The follow-up disabled GPU timestamps. Each row averages two eight-second
runs in opposite order. All readback variants here used the two-frame
presentation limit. No readback path fell back. The target is the x64
DX11 bandwidth fixture, **not a measurement of Clair Obscur**.

| Policy | Target FPS | Readback p95 ms | Overlay gap p99 ms | Gaps >50 ms/run | Age p95 ms | Fresh edits/s | CPU cores |
|---|---:|---:|---:|---:|---:|---:|---:|
| Immediate control | 31.22 | 25.08 | 60.06 | 17.5 | 82.51 | 26.53 | 0.64 |
| Adaptive, two frames | 31.00 | 22.58 | 61.05 | 14.5 | 80.15 | 26.02 | 0.70 |
| Refresh after 24 ms | 29.77 | 23.14 | 38.70 | 0.5 | 74.47 | 26.50 | 0.82 |
| Refresh after 32 ms | 29.73 | 24.34 | 40.44 | 0.5 | 75.12 | 26.54 | 0.85 |
| Whole resource | 30.97 | 24.76 | 62.05 | 16.5 | 81.53 | 26.12 | 0.69 |

On this synthetic load the 24 ms option kept the enhancement moving during a slow copy at
the cost of about 1.45 target FPS. A redraw can use newer lighting on
the last completed image. It cannot advance game motion. Whole-resource
copy did not consistently help.

In a separate six-second SDR check at 60 FPS with each policy, the
24 ms setting produced zero extra readback refreshes. The default,
adaptive, 24 ms and whole-copy runs all had zero gaps above 50 ms.

```powershell
.\.venv\Scripts\python.exe -B -m scripts.pace_dx11 --scene bandwidth --preset 2x_320_384 --arms immediate guarded2 gap24 gap32 whole --seconds 8 --rounds 2
.\.venv\Scripts\python.exe -B -m scripts.pace_game --pid <game-pid> --bundle results/r12/b --arms immediate guarded2 gap24 --seconds 12 --rounds 2
```

### Budgeted refresh in Clair Obscur

The first two reversed rounds used 12 seconds per run, Window WGC at
2880 × 1800 HDR, Preset B Async `2x_320_384`, Local motion and Share CPU.
PresentMon measured the game separately from HexEn. All runs reported Hot.
Game FPS averaged 26.70 with immediate readback, 29.24 with adaptive
readback and a two-frame presentation queue, and 26.16 with the 24 ms
refresh added. The refresh cut overlay gaps over 50 ms from 87 to 36.5
per run relative to adaptive alone, but game frame time p99 increased
from 39.49 to 56.06 ms.

`--readback-budget` enables optional refresh and spaces redraws according
to their cost. The original benchmark waits eight times the elapsed
redraw cost, bounded to 48–240 ms. The current player [separates queue
waits from rendering work](#pending-copies-and-redraw-cooldowns).
If the next presentation slot wait reaches 8 ms, the cooldown extends
by up to 240 ms based on four times the wait (80 ms minimum). This
only affects the optional event during a pending GPU copy. It never
sleeps to enforce the budget. A new image or the last correction to a
still frame can still proceed normally.

For a matching capture, output grid, configuration and HDR white scale,
the budgeted path can reuse the original grid published with the edit.
It skips resampling the retained frame and searching for local motion
against itself. Global alignment and confidence updates still run.
Foveated and legacy-copy paths keep their existing sampling. Adding
`--readback-profile` compares each reused grid with a fresh sample
in memory and disables reuse on a mismatch. All 56 grids matched in
a separate seven-second HDR check. This check covers input grids,
not the final composed pixels.

The session log separates `refresh_compose` and `refresh_upload` from
new capture costs in `live_stages_ms`. The totals cover the first
90,000 successful matching refreshes. The ring counters include queue
backoffs, proxy reuses, comparisons and mismatches.

The final build ran the same scene twice per setting in reverse order,
with profiling off. Each row averages the two 12-second runs. All six
kept the requested capture and presentation paths active. PresentMon
recorded zero dropped game frames and zero game intervals above 50 ms.
The gap counts below measure the overlay alone.

| Adaptive readback, queue 2 | Game FPS | Game p99 ms | Overlay gaps >50 ms/run | Fresh edits/s | Age p95 ms | CPU cores |
|---|---:|---:|---:|---:|---:|---:|
| No extra refresh | 28.46 | 41.02 | 89.5 | 20.93 | 118.95 | 0.59 |
| 24 ms | 27.82 | 41.66 | 34 | 18.38 | 125.32 | 0.80 |
| 24 ms with budget | 28.09 | 41.49 | 49.5 | 19.38 | 120.32 | 0.71 |

The budget cut redraws from 156 to 95 per run, composition time for
those redraws from 911 to 551 ms and upload time from 303 to 175 ms.
Queue wait p95 fell from 45.98 to 31.74 ms. All 190 budgeted refreshes
reused their source grids. Median composition per redraw barely changed
(5.76 vs 5.72 ms). Most savings came from doing fewer redraws.

Try adaptive readback with queue 2 alone first for game pacing. Add
the budget if lighting updates stall. The lowest count of long overlay
gaps came with the original 24 ms refresh, which also used the most CPU.
The game timings varied between test sets. These short runs do not
establish a general FPS gain or justify changing the player defaults.

```powershell
.\.venv\Scripts\python.exe -B -m scripts.pace_game --pid <game-pid> --bundle results/r12/b --arms guarded2 gap24 budget24 --seconds 12 --rounds 2
```

### Windows capture buffers under contention

For lower CPU use in this scene, try one Windows Graphics Capture buffer
with adaptive readback and a two-frame presentation limit. This manual
configuration turns off stall-aware refresh. Exit the existing player first.

```powershell
.\HexEn.ps1 --async --wgc-buffers 1 --readback-depth auto --present-queue 2
```

The three controls act at different points. `--wgc-buffers` sets the
Windows capture pool to 1, 2 (default) or 3 surfaces, including after
resize. The readback limit controls pending GPU copies. The presentation
limit controls how many frames the overlay can queue for display.
Changing the capture pool does not resize the game or change its graphics
settings. It has no effect on DXGI Desktop Duplication. If Windows rejects
a pool size at creation or resize, HexEn retries with two buffers. The
benchmark verifies the active count in `live_stages_ms.capture_buffers`.

Five comparisons each included the two settings below in both orders.
Each row averages ten 9–10 second trials in Clair Obscur at 2880 × 1800
HDR, Window WGC, B 320 → 384 Async, Local motion and Share CPU. Both
settings used adaptive readback and queue 2. PresentMon recorded no
dropped game presents. The overlay and game timings are separate.

| WGC buffers | Game FPS | Game p99 ms | Readback p50 / p95 ms | Correction age p95 ms | Fresh edits/s | Overlay gap p99 ms | CPU cores |
|---|---:|---:|---:|---:|---:|---:|---:|
| 2 | 28.71 | 41.33 | 26.52 / 61.49 | 118.55 | 20.41 | 78.71 | 0.60 |
| 1 | 28.82 | 41.25 | 26.94 / 61.71 | 109.01 | 20.65 | 82.62 | 0.55 |

The main benefit was **9.5 ms fresher corrections at p95**. Nine of ten
one-buffer trials came in at 105.7–108.2 ms. A slowdown in the last set
raised one trial to 125.3 ms. The two-buffer range was 117.0–123.7 ms.
In the oldest 5% of corrections, time waiting after inference fell from
48.7 to 38.4 ms and the display/reuse phase fell from 26.1 to 14.7 ms.
Preparation increased from 30.8 to 43.2 ms. Long overlay gaps above
50 ms fell from 7.81 to 7.48 per second, while p99 gap length increased.
This tradeoff and the short test windows favor keeping the switch optional.

The readback tail remains near 61 ms. Only 35–39% of source
timestamps were usable for source age. Some WGC timestamps were ahead
of host arrival. Session reports now split readback by timestamp sign
(`readback_future` and `readback_elapsed`). The table uses host arrival
through Map and host correction age, without subtracting future timestamps.

**Final build check.** Four more 12-second trials ran in the order
one, two, two, one. All used the requested pool size without readback
or presentation fallback. The game had no dropped presents or intervals
above 50 ms. With one buffer, p95 correction age averaged 113.79 ms
versus 121.94 ms with two. Readback p95 averaged 62.35 versus 62.82 ms.
The first run was faster than the other three, so the small differences
in game FPS should be treated cautiously.

Across **all 24 matched runs** (12 per setting), p95 correction age fell
from 119.12 to 109.80 ms. Readback p95 was essentially unchanged at
61.71 versus 61.82 ms. The [queue trace](#gpu-queue-and-surface-readiness)
below investigates where that time went.

Additional experiments used the same scene and reversed run order.

- A separate D3D11 capture device on the same adapter moved readback p95
  from 61.10 to 60.68 ms. Raising its relative [GPU priority](https://learn.microsoft.com/en-us/windows/win32/api/dxgi/nf-dxgi-idxgidevice-setgputhreadpriority)
  by one reached 60.35 ms. Game FPS stayed within 0.02.
- Submitting a queued WGC frame ahead of CPU composition raised CPU use
  from 0.59 to 0.71 cores and left readback p95 at 60.91 ms versus 60.76.
  A one-buffer prefetch trial had no eligible frames and was excluded.
- Waiting for presentation space just before upload with one WGC buffer
  gave 61.25 ms versus 60.70 ms for queue 2. Forcing two staging slots
  gave 60.90 ms versus 60.59 ms with adaptive depth in a separate pair.
- Limiting capture requests to 30 or 24 FPS gave 62.28 and 61.35 ms
  against 61.77 ms with the ordinary fast capture interval. Both limits
  reduced the rate of fresh corrections, so neither was retained.
- A [copy-context completion event](https://learn.microsoft.com/en-us/windows/win32/api/d3d11_3/nf-d3d11_3-id3d11devicecontext3-flush1)
  gave 60.94 ms versus 60.72 ms on one buffer. The player keeps the
  existing [DXGI completion event](https://learn.microsoft.com/en-us/windows/win32/api/dxgi1_2/nf-dxgi1_2-idxgidevice2-enqueuesetevent).

The alternate device, priority, prefetch and copy-event prototypes were
removed. To repeat the capture-pool and presentation comparisons, use
the following commands with the game in focus.

```powershell
.\.venv\Scripts\python.exe -B -m scripts.pace_game --pid <game-pid> --bundle results/r12/b --arms pool1 guarded2 --seconds 12 --rounds 2
.\.venv\Scripts\python.exe -B -m scripts.pace_game --pid <game-pid> --bundle results/r12/b --arms guarded2 pool1 pool3 system --seconds 10 --rounds 2
.\.venv\Scripts\python.exe -B -m scripts.pace_game --pid <game-pid> --bundle results/r12/b --arms guarded2 late late1 pool1 system1 --seconds 9 --rounds 2
```

### GPU queue and surface readiness

In Clair Obscur, the wait showed up **before the first explicit read
of game pixels**. Four nine-second Window WGC runs alternated one and
two capture buffers, then reversed the order. All used one staging slot,
two presentation slots, 2880 × 1800 HDR, Preset B 320 → 384 Async,
Local motion and CPU sharing. No game images were saved.

`--readback-trace` inserts a one-pixel copy from a local texture before
draining WGC, a second local copy after acquisition, then either a
one-pixel read of the captured texture or a local control. The order
within each group of four is control, surface, surface, control. Both
paths then issue the ordinary full readback. The worker releases the
capture before waiting on [DXGI completion events](https://learn.microsoft.com/en-us/windows/win32/api/dxgi1_2/nf-dxgi1_2-idxgidevice2-enqueuesetevent).
The diagnostic never maps the small probe textures.

Of 752 usable samples, 274 took at least 45 ms. Those same 274 frames
averaged 59.61 ms through Map. Their mean time broke down as follows.

| Host-observed interval | Mean ms |
|---|---:|
| Start of post-acquisition markers to completion of the earlier local probe | 58.662 |
| Next local completion | 0.015 |
| Surface or control completion | 0.023 |
| Remaining time to full-copy completion | 0.883 |
| Completion to mapped input | 0.028 |

For all traced frames the incremental one-pixel p95 was 0.091 ms on the
surface and 0.083 ms on the control. The driver may synchronize access
before acquisition, and the frame pool itself can already have GPU work
in flight. Each marker includes preceding commands and host wakeup
latency. Closely spaced completions can be observed together. This
locates the host-visible delay but cannot isolate GPU execution time or
attribute the backlog to one process. The callback timestamp is the
latest notification observed while draining, not a per-frame identifier.

Only enable tracing for diagnosis. Every extra event flushes work.
The player caps the trace at 20,000 rows and disables the probes on
failure. The comparison rejects failed traces. `fixed1` and `fixed2`
are the uninstrumented controls for `trace1` and `trace2`. The suffix
counts WGC buffers. The analyzer drops the initial format setup frame
and computes differences on each frame before summarizing.

```powershell
.\.venv\Scripts\python.exe -B -m scripts.pace_game --pid <game-pid> --bundle results/r12/b --arms fixed1 trace1 trace2 fixed2 --seconds 9 --rounds 2
.\.venv\Scripts\python.exe -B -m scripts.readback_trace results/pace-game/<run>/0-trace1.json results/pace-game/<run>/1-trace1.json
```

**Scheduling experiments.** A repeat with a relative device priority
of +3 gave 60.24 ms readback p95 against 60.52 ms normally. Above-normal
graphics scheduling for the player gave 60.35 ms. Neither reproduced
the large gain seen in an earlier comparison with a slow control.
Letting a second copy enter after 24, 36 or 48 ms of pressure raised
correction age p95 to 150, 140 or 132 ms respectively, against 117 ms
with adaptive readback. No newer copy overtook the stalled one. The
player keeps normal GPU scheduling and the existing limit under load.

### Refresh during a stalled GPU copy

**Insert → Capture → Stall-aware refresh** starts on for Async WGC.
The preference is global. Switching it changes the graphics resources
on the display worker while keeping the neural model loaded. Sync and
DXGI suspend the setting. A regular launch uses adaptive depth and
a two-frame presentation queue when the option is active, or immediate
readback and the original presentation path when it is off.

`--readback-stall` and `--no-readback-stall` override the preference for
one run. Explicit queue, readback and early-refresh experiments keep
their own settings unless they also request `--readback-stall`. The
stall policy enables the refresh budget with a 36 ms threshold.
A matching correction can be drawn only after both the last
presentation and the pending capture have aged past that threshold.
If a new capture is ready first, the normal path wins. After an extra
redraw the player can drain the pending copy and compose the next image
before waiting for permission to upload it. The queue limit still
applies. `live_stages_ms.ring.deferred_admissions` counts these deferred
waits. The timing switch only affects optional redraws. A redraw updates
lighting on the retained frame and cannot advance game motion.

The initial scheduling comparison used the same one-buffer capture
and 36 ms threshold for the earlier budget and the new policy. Timing
the redraw from the pending capture and deferring the following wait
reduced p95 presentation admission from 17.64 to 5.49 ms and p95
readback from 65.70 to 60.07 ms. Overlay gaps above 50 ms were similar
(24.5 and 26 per nine seconds). The test order placed the new policy
in the middle, so these short runs alone cannot establish a speedup.

The final build ran six settings for nine seconds each in both orders
in the same 2880 × 1800 HDR game. All used adaptive readback and a
two-frame presentation queue. These are averages of two runs, including
the per-run percentiles. Gap counts refer to overlay submissions only.

| WGC buffers / stall delay | Game FPS | Game p99 ms | Readback p95 ms | Edit age p95 ms | Fresh edits/s | Overlay gap p99 ms | Gaps >50 ms/run | CPU cores |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| 2 / off | 29.81 | 38.47 | 57.71 | 111.27 | 21.94 | 75.20 | 64 | 0.64 |
| 2 / 32 ms | 29.40 | 38.99 | 58.95 | 108.81 | 20.80 | 56.48 | 12.5 | 0.76 |
| 2 / 36 ms | 29.47 | 38.95 | 58.51 | 107.44 | 21.33 | 55.34 | 13 | 0.77 |
| 2 / 40 ms | 29.44 | 39.66 | 58.60 | 109.41 | 20.70 | 60.09 | 16.5 | 0.74 |
| 1 / off | 29.84 | 38.87 | 58.41 | 104.33 | 21.80 | 72.66 | 65.5 | 0.62 |
| 1 / 36 ms | 27.49 | 53.56 | 65.09 | 118.13 | 19.83 | 64.56 | 26.5 | 0.67 |

For steadier lighting, try **two buffers and 36 ms**. That combination
delivered the lowest overlay gap p99 and the most fresh edits among
the three two-buffer refresh thresholds. Gaps above 50 ms fell by 80%
compared with the matching control. The cost was 0.13 additional CPU
cores, 0.34 game FPS and 0.80 ms higher readback p95. Both runs together
deferred 123 uploads after 123 matching redraws. The game had zero
intervals above 50 ms in those runs. No setting dropped a game present.
One one-buffer refresh run slowed to 24.87 FPS with 16 intervals above
50 ms. Its cause is uncertain and the table includes that run.

For lower CPU use, turn the switch off. None of
these trials demonstrates a general reduction in GPU queue latency.
The 36 ms setting is a starting point for this scene around 30 FPS.
Use `--readback-refresh-ms 32` or `40` alongside `--readback-stall` to
test a different threshold. Reproduce both sets with the following commands.

```powershell
.\.venv\Scripts\python.exe -B -m scripts.pace_game --pid <game-pid> --bundle results/r12/b --arms pool1 budget1 budget36 stall1 stall2 --seconds 9 --rounds 2
.\.venv\Scripts\python.exe -B -m scripts.pace_game --pid <game-pid> --bundle results/r12/b --arms stall2 guarded2 stall40 stall32 pool1 stall1 --seconds 9 --rounds 2
```

### Live default and previous presentation

Two nine-second runs per setting, in reverse order, checked the new
default with ordinary Async launch arguments in Clair Obscur. Both
used two Windows capture buffers, B 320 → 384, 2880 × 1800 HDR,
Local motion and automatic Share CPU. Neither the default nor the
adaptive control dropped a game present or had a game interval over
50 ms. These settings ran without diagnostic GPU markers.

| Async WGC | Game FPS | Game p99 ms | Readback p95 ms | Edit age p95 ms | Fresh edits/s | Overlay gap p99 ms | Gaps >50 ms/run | CPU cores |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| Adaptive, queue 2, no refresh | 27.72 | 41.83 | 63.98 | 121.86 | 19.86 | 76.09 | 71.5 | 0.56 |
| Default stall-aware refresh | 27.45 | 41.82 | 63.57 | 117.27 | 19.92 | 58.37 | 29 | 0.69 |

The default removed 59% of long overlay gaps in this comparison. The
short trials provide little evidence of a change in raw GPU latency.
Both default runs used one pending slot for almost the entire run
(186 and 202 limited observations). This motivated releasing the spare
after sustained pressure. The memory change was tested separately on
synthetic textures after the game closed.

The trace runs added a local GPU marker just after the player's previous
Present. It was still pending when the next sample began in 338 of 361
measured frames. For the 118 frames taking at least 45 ms, that marker
accounted for 56.83 ms of the 65.43 ms average wait. This includes
all earlier queued work. It does not isolate presentation cost.
The markers themselves flush work. Trace runs had 71.53 ms readback
p95 versus 64.04 ms for their one-slot control.

The final diagnostic also marks the queue before upload. In
`scripts.readback_trace`, `prior_upload` and `prior_present` measure how
long those earlier markers remained outstanding after the new sample
started. Zero indicates an already signalled event. `upload_to_present`
and `after_prior` report the additional observed waits. Older logs omit
unavailable measurements. On the separate x64 DX11 bandwidth fixture,
only 115 of 477 post-Present markers were pending. Forcing a flush between
upload and Present on that fixture moved readback p95 from 24.57 to
24.62 ms and increased long gaps from 7 to 15 per eight seconds. The
forced flush was removed. This synthetic result does not establish the
cost of a flush in the game.

```powershell
.\.venv\Scripts\python.exe -B -m scripts.pace_game --pid <game-pid> --bundle results/r12/b --arms current guarded2 trace2 fixed2 --seconds 9 --rounds 2
```

### Queue delay before upload in Clair Obscur

Two mirrored rounds used the 2880 × 1800 HDR window via WGC, Preset B
`2x_320_384`, Async, Local Motion and Share CPU. The trace uses one
staging slot and a presentation limit of two. It records timing only.

In two 11-second traces, 174 of 462 samples took at least 45 ms through
Map. These slow samples averaged 59.97 ms. The event submitted **before
the previous upload** still needed 50.59 ms on average when the next
capture started. Another 3.38 ms elapsed through the marker after
Present and 4.46 ms through the marker before acquisition. The remaining
steps, including the full copy and Map, took 1.54 ms combined.

The follow-up adds a local event just after mapping the previous frame,
before CPU processing. Two nine-second traces produced 413 usable
samples. On 71 of the 72 slow samples this earlier event was already
complete. The average interval between issuing the two probes
(`cpu_to_upload`) was 6.73 ms. The average **additional wait** for the
second event on the next capture (`during_cpu`) was 37.55 ms out of
63.09 ms total. `prior_cpu` is the remaining wait for the first event.
The issue interval belongs to the previous frame and must never be
added to these waits. Older logs omit the new fields.

This narrows the search to queue progress between submissions. It cannot
identify the competing workload or measure shader execution time. The
probes flush work and can change scheduling. In the first comparison
readback p95 was 65.17 ms with probes and 59.86 ms without. Compare
performance with probes off.

Increasing display workers from four to six and eight shortened median
composition from 5.40 to 3.95 and 3.38 ms. Readback p95 remained high
at 70.18, 68.55 and 69.20 ms. The shared worker limit stays unchanged.

### Experimental composition strips

`--balance-compose` lets the existing Share CPU workers claim twice as
many, smaller strips for SDR and HDR composition. Each worker keeps
its scratch buffer. No extra workers wake up. This is off by default
and has no effect when Share CPU is inactive.

On the synthetic x64 DX11
half-refresh scene, smaller strips reduced composition p95 in all five
pairs. The three nine-second repeat pairs averaged the following results.

| Schedule | Compose p95 | Readback p95 | Overlay gap p99 | Gaps over 50 ms per run | CPU cores |
|---|---:|---:|---:|---:|---:|
| Standard | 6.09 ms | 58.70 ms | 53.56 ms | 6.67 | 0.674 |
| Smaller strips | 5.62 ms | 59.36 ms | 50.51 ms | 3.67 | 0.703 |

After Clair Obscur regained focus, three matched 12-second pairs used
the same HDR setup as the queue study, with probes off. A fourth pair
was excluded because a health check overlapped its control. Values
below are means of run statistics.

| Schedule | Game FPS | Game frame p99 | Compose p95 | Readback p95 | Correction age p95 | Overlay gaps over 50 ms per run |
|---|---:|---:|---:|---:|---:|---:|
| Standard | 29.28 | 39.23 ms | 6.55 ms | 59.40 ms | 108.17 ms | 23.33 |
| Smaller strips | 28.51 | 43.72 ms | 6.03 ms | 61.12 ms | 115.59 ms | 24.67 |

Composition improved in every pair. Correction age was higher in every
pair too. Game load varied, especially during the last pair. Keep the
standard schedule for play.
To repeat, use `stall2` as the control with Share CPU active in both runs.

```powershell
.\.venv\Scripts\python.exe -B -m scripts.pace_dx11 --scene half-refresh --preset 2x_320_384 --seconds 9 --rounds 2 --arms stall2 strips2
.\.venv\Scripts\python.exe -B -m scripts.pace_game --pid <game-pid> --bundle results/r12/b --seconds 12 --rounds 2 --arms stall2 strips2
```

### Windows scheduler timing in Clair Obscur

The player records the start of each diagnostic copy on the Windows
performance counter clock, plus the process and display thread IDs.
`scripts.scheduler_report` joins these to [context switches](https://learn.microsoft.com/en-us/windows/win32/etw/cswitch)
and [thread readiness](https://learn.microsoft.com/en-us/windows/win32/etw/readythread).
It separates time asleep on graphics events from time waiting for a CPU
after waking. It accounts for preemption and leaves ambiguous gaps
unclassified.

In two 14-second runs, 135 of 710 measurements took at least 45 ms.
These averaged **56.74 ms** through Map. Of that, 56.46 ms went to
sleeping inside the graphics event waits. Ready-to-running delay
totaled 0.070 ms per slow sample on average, with 0.174 ms at p95.
The first collector missed GPU packet version 1. Only the CPU results
from those two runs are used.

With the corrected collector, one 12-second run produced 309 usable
measurements, including 68 slow samples. A second run lost focus and
was excluded. The final packet submitted on the display thread during
the probe and copy interval matched all four queue and DMA events in
302 samples, including 64 slow samples. The join uses process, context
and submission sequence. Duplicate, incomplete, preempted or out-of-order
packets are excluded. Means for those 64 slow samples follow.

| Interval | Time |
|---|---:|
| Packet submission to DMA start | 53.731 ms |
| DMA start to stop | 0.541 ms |
| DMA stop to queue retirement | 0.004 ms |
| Retirement to observed completion | 0.021 ms |
| Entire sample through Map | 54.399 ms |

The queue interval includes earlier work and dependencies. It cannot
identify a competing process or isolate physical copy bandwidth. CPU
waits and GPU intervals overlap. Never add them together. The timing
probes perturb queue submission, so performance comparisons run
separately with tracing off.

#### Reproduce the scheduler trace

Use a local development checkout with the ARM64 compiler and a rebuilt
player. In a normal terminal run the collector. Only the native reader
requests administrator approval. In a second normal terminal launch
the foreground benchmark with the game focused.

```powershell
.\.venv\Scripts\python.exe -B -m scripts.collect_scheduler --elevate
.\.venv\Scripts\python.exe -B -m scripts.pace_game --pid <game-pid> --bundle results/r12/b --arms trace2 --seconds 12 --rounds 2
```

The temporary Windows sessions receive system events in memory. The
collector keeps timing records for `universal_hexagon_overlay.exe`
only, replaces GPU context handles with numbers and saves no ETL,
images or stacks. Close unrelated player instances first. The reader
stops nine seconds after the last player exits or after 150 seconds.
Use the printed CSV name and completed runs from the same recording.
Check that the report includes matched GPU packets before interpreting
the queue. Both commands below use one recording.

```powershell
$logs = @(Get-ChildItem results/pace-game/<run> -Filter '*-trace2.json' | Select-Object -ExpandProperty FullName)
.\.venv\Scripts\python.exe -B -m scripts.scheduler_report results/scheduler/<recording>.csv @logs
```

#### Testing presentation timing after tracing

Clair Obscur ran at 2880 × 1800 HDR with Window WGC, Async Preset B
`2x_320_384`, Local Motion and Share CPU. PresentMon measured the game.
The following comparisons used nine-second runs with the order reversed
in each pair of rounds. The game load varied. Compare settings only
within each experiment.

* With two capture buffers and 36 ms stall refresh, reducing presentation
  slots from two to one increased mean readback p95 from 62.33 to 69.22 ms
  and long overlay gaps from 18.5 to 89 per run. Waiting just before
  upload with one slot gave 64.55 ms and 62.5 gaps. Each ran twice.
* A prototype that waited just before upload with **two** slots also
  regressed in the follow-up. Two capture buffers gave 73.28 ms and
  one gave 71.74 ms, against 67.20 ms for normal scheduling. The
  prototype was removed.
* The `window` experiment arms a possible redraw if the cooldown ends by
  the normal deadline. It checks the cooldown again before drawing. A
  completed copy still wins. The benchmark counts these extra
  opportunities in `live_stages_ms.ring.window_refreshes`.

Six matched pairs gave these averages of per-run statistics.

| Schedule | Game FPS | Game frame p99 | Readback p95 | Edit age p95 | Overlay gaps >50 ms/run | CPU cores |
|---|---:|---:|---:|---:|---:|---:|
| Standard | 27.74 | 49.46 ms | 65.09 ms | 120.44 ms | 22.0 | 0.738 |
| Cooldown ending by deadline | 27.69 | 56.24 ms | 65.43 ms | 119.51 ms | 19.5 | 0.695 |

There was no reliable queue improvement. The cooldown experiment stays
benchmark-only because game frame times were worse overall. Focus loss
and a presentation timeout invalidated separate attempts. All six
completed pairs used the requested path without a fallback.

```powershell
.\.venv\Scripts\python.exe -B -m scripts.pace_game --pid <game-pid> --bundle results/r12/b --seconds 9 --rounds 2 --arms stall2 stall_queue1 stall_late
.\.venv\Scripts\python.exe -B -m scripts.pace_game --pid <game-pid> --bundle results/r12/b --seconds 9 --rounds 4 --arms window stall2
```

**Timeout recovery.** A 100 ms wait for presentation space previously
disabled admission waits until the swap chain was recreated. The player
now checks the existing handle without blocking at subsequent admission
points until it signals. Normal waits then resume. A failed handle
still disables waiting. `live_stages_ms.admission.recovered` counts
successful recoveries. The benchmark continues to reject any timeout,
including one that recovered.

### Overlapping capture with presentation waits

The default two-slot Async WGC Stall-aware Refresh path now waits up to
2 ms for a presentation slot before allowing capture work to start.
Windows scheduling can make an individual wait last longer. If the slot
is still busy, HexEn can capture, run inference and compose the next image
while the previous frame drains. Repeated capture wakes do not spend the
early budget again. The player checks the same DXGI event before touching
the back buffer. The existing 100 ms recovery safeguard remains for a
genuinely blocked upload. Sync and DXGI keep their previous behavior.

**Diagnosis.** In two initial 20-second Clair Obscur runs, all four
presentation timeouts happened before acquisition. None followed a
retained-image redraw. The matched serial control then had seven more
timeouts, all before capture and during five-second GPU pulses. The game
itself stayed near 27 FPS. These tests isolate presentation backpressure
on the overlay.

**Comparison.** Window WGC, 2880 × 1800 HDR, Preset B Async
`2x_320_384`, Local Motion, Share CPU. Three rounds of 20 seconds per
schedule used the same 32-copy workload and rotated the order. One
control failed its final focus check and was repeated. Original logs
are preserved separately. The diagnostic report includes recovered
timeouts because they are the outcome being measured. Ordinary strict
reports still reject them.

| Early budget | Queue timeouts | Longest wait before capture / upload | Game p99 | Overlay p99 | Worst overlay gap | Gaps >80 / >100 ms |
|---|---:|---:|---:|---:|---:|---:|
| Serial control | 7 | 100.84 / 2.48 ms | 43.07 ms | 94.84 ms | 145.39 ms | 28 / 12 |
| 8 ms | 0 | 8.88 / 51.52 ms | 42.60 ms | 87.47 ms | 165.52 ms | 20 / 7 |
| 2 ms | 0 | 2.89 / 56.76 ms | 42.75 ms | 92.66 ms | 109.37 ms | 34 / 7 |

Percentiles are means of per-run values, counts are totals and maxima
are the largest observations. No game presents were dropped. The 8 ms
option had the best overlay p99 but the worst individual gap. The 2 ms
budget produced the lowest worst gap. In 245 of 253 deferred checks,
the wait before upload took less than 1 ms. Upload p99 was 3.26 ms and
`Present1` p99 was 0.62 ms, versus 3.26 and 0.58 ms for the control.
This did not eliminate all hitches. The 2 ms schedule had six more gaps
over 80 ms, p95 correction request age increased from 166.00 to 169.08 ms
and CPU use rose from 0.63 to 0.70 of one core. Fresh corrections/s
were essentially unchanged at 18.15 and 18.19.

The benchmark explicitly selects queue and ring settings. Its `stall2`
arm preserves serial admission. Use `overlap2` to isolate the 2 ms change
and `overlap8` for the alternative. A diagnostic study accepts only
recoveries with matching timeout and fallback counts. Its output is
marked exploratory and cannot substitute for the adaptive promotion test.

```powershell
.\.venv\Scripts\python.exe -B -m scripts.pace_game --pid <game-pid> --bundle results/r12/b --seconds 20 --gpu-pulse 32 --rounds 3 --arms stall2 overlap8 overlap2
.\.venv\Scripts\python.exe -B -m scripts.pacing_report results/pace-game/<run> --seconds 20 --rounds 3 --arms stall2 overlap8 overlap2 --admission-study
```

### Avoiding a second 40 ms wait

HexEn can present a newly calculated lighting correction on the previous
capture while the next GPU copy is pending. A cooldown limits how often
that redraw can use the presentation queue. When the cooldown was still
active at a 40 ms check, the player could sleep another 40 ms even if
the cooldown ended just a few milliseconds later.

In the first set of three 20-second control runs, 27 of 32 overlay gaps
over 80 and up to 110 ms ended in a redraw whose correction was ready
within 20 ms of the preceding presentation. All 32 intervals encountered
the cooldown. In the first run, all nine of those gaps had a correction
ready in less than 13 ms.

The first experiment (`catchup2`) scheduled a redraw opportunity between
44 and 58 ms while respecting the cooldown. It reduced the target gaps
from 32 to 12 but introduced five gaps above 110 ms, increased the worst
gap from 108.17 to 136.87 ms and had one dropped game present. It remains
experimental.

The new default (`wake2`) changes only the remaining wait. If the copy
has missed the 36 ms deadline and a correction matches the retained
capture, the player wakes when the cooldown expires. It still checks the
copy and redraw eligibility before presenting. A capture or completion
signal can wake the player earlier. There is no polling loop or additional
GPU marker.

#### Matched results for the cooldown change

Clair Obscur ran at 2880 × 1800 HDR, Window WGC, Async Preset B
`2x_320_384`, Share CPU and Local Motion. Each schedule ran twice for
20 seconds in mirrored order with a five-second offscreen GPU burst.
The table uses the second series' own controls. Counts are totals,
maxima are the worst values and rates and percentiles are run means.

| Measure | Previous 2 ms policy | Wake at cooldown |
|---|---:|---:|
| Gaps over 80 through 110 ms | 18 | 7 |
| Gaps over 110 ms | 2 | 2 |
| Gaps over 100 ms | 8 | 6 |
| All gaps over 50 ms | 132 | 157 |
| Overlay p99 | 95.18 ms | 74.83 ms |
| Worst overlay gap | 112.57 ms | 113.23 ms |
| Game p99 | 43.42 ms | 42.93 ms |
| Game FPS | 26.64 | 26.75 |
| Request age p95 | 169.96 ms | 167.13 ms |
| Fresh corrections/s | 17.91 | 17.59 |
| CPU cores | 0.642 | 0.658 |

The new timer fired nine times in each candidate run. Target gaps fell
from 12 to four and from six to three in the two pairs. Neither schedule
had a presentation timeout or dropped game present. The trade-off was
more moderate gaps and slightly fewer fresh corrections. The worst
individual gap barely changed. These are overlay submission intervals,
not game frame intervals or scanout times.

Logged Async sessions expose `live_stages_ms.long_gaps` for successful
presentation intervals over 50 ms. Request, map and publication offsets
are relative to the preceding successful presentation. Work already in
progress can have a negative offset. Redraws have no new request or map,
and unavailable timestamps use −1. The report reconciles the event counts
with the session totals before classifying them.

```powershell
.\.venv\Scripts\python.exe -B -m scripts.pace_game --pid <game-pid> --bundle results/r12/b --seconds 20 --rounds 2 --gpu-pulse 32 --arms overlap2 wake2
.\.venv\Scripts\python.exe -B -m scripts.pacing_report results/pace-game/<run> --seconds 20 --rounds 2 --arms overlap2 wake2
```

### Pending copies and redraw cooldowns

The previous policy multiplied the entire redraw duration by eight,
including any time spent waiting for presentation space before the upload.
For example, 8 ms of work and 20 ms of waiting produced a 224 ms cooldown.
The new default takes the larger of eight times the work and one queue
wait, bounded to 48–240 ms. The example now gives 64 ms. The separate
backoff for a blocked *following* presentation remains active. The player
does not delay the next completed copy to enforce a cooldown.

#### What happens after a redraw

Across the five control runs below, 665 of 703 copies had yet to signal
completion when the player checked after a redraw. The median time from
redraw to mapping those copies for CPU access was 14.47 ms. Of all 703
redraws, 21 had at least 60 ms left before mapping. These times include
host scheduling and do not measure GPU execution alone.

In all 15 control redraws that waited at least 8 ms for presentation
space, the copy had already signalled when the redraw finished. The
median cooldown after such waits fell from 240 to 65.23 ms with separate
accounting. The following slot check did not trigger extra backoff in
either group. The longer wait before upload was the main source of
excess cooldown in this sample.

#### Clair Obscur results

Two series used 2880 × 1800 HDR, Window WGC, Preset B Async
`2x_320_384`, Share CPU and Local Motion. Every 20-second pass included
a five-second offscreen GPU burst. There were three rounds in the first
series and two in the second. All 15 passes had complete timing coverage
and passed the strict checks without retries, admission timeouts or
dropped game presents. The table compares the two schedules present in
both series, each with 100 seconds of observation. Counts are totals,
rates and percentiles are means of the five runs, and the worst gap is
the maximum.

| Measure | Previous cooldown | Separate wait accounting |
|---|---:|---:|
| Initial cooldowns of at least 100 ms | 16 | 1 |
| Overlay gaps over 50 ms | 432 | 450 |
| Overlay gaps over 80 ms | 32 | 20 |
| Overlay gaps over 100 ms | 11 | 5 |
| Worst overlay gap | 173.48 ms | 123.83 ms |
| Overlay p99 | 83.35 ms | 77.17 ms |
| Game p99 | 48.66 ms | 46.91 ms |
| Game FPS | 26.92 | 26.41 |
| Request age p95 | 165.83 ms | 169.31 ms |
| Fresh corrections/s | 17.67 | 17.57 |
| CPU cores | 0.653 | 0.672 |

Gaps over 80 ms declined in both series (24 to 16, then eight to four).
The reduction above 100 ms came from the first series (seven to one,
then four to four). Game load varied between and within runs. The data
support reducing severe overlay stalls, with more moderate gaps, slightly
older corrections and no established game FPS improvement.

The other schedules remain diagnostic. In the first series, `tail2`
delayed up to three subsequent optional redraws to 50 ms after a copy
took at least 60 ms to map following a redraw. It had seven gaps above
100 ms versus one with `service2`. In the second series, `copy2` waited
for either a presentation slot or the pending copy before composing a
retained frame. The copy won only three of 44 checks and mean request
age p95 rose from 164.55 to 177.80 ms.

The new default is part of normal Async Stall-aware Refresh. Explicit
benchmark modes preserve the old control as `wake2` and select the new
policy with `service2`. The log's `live_stages_ms.redraw_copies` rows
track the pending request through to its own map. A superseded or
unfinished copy keeps a missing value of −1. The report validates the
cooldown formula and reports missing matches separately from zero waits.

```powershell
.\.venv\Scripts\python.exe -B -m scripts.pace_game --pid <game-pid> --bundle results/r12/b --seconds 20 --gpu-pulse 32 --rounds 3 --arms wake2 service2 tail2
.\.venv\Scripts\python.exe -B -m scripts.pacing_report results/pace-game/<first-run> --seconds 20 --rounds 3 --arms wake2 service2 tail2
.\.venv\Scripts\python.exe -B -m scripts.pace_game --pid <game-pid> --bundle results/r12/b --seconds 20 --gpu-pulse 32 --rounds 2 --arms wake2 service2 copy2
.\.venv\Scripts\python.exe -B -m scripts.pacing_report results/pace-game/<second-run> --seconds 20 --rounds 2 --arms wake2 service2 copy2
```

### Completion events and thermal limits after r12

**Keep the r12 schedule.** Nine foreground Clair Obscur runs at 2880 × 1800
HDR used Window WGC, Preset B Async `2x_320_384`, Local Motion and Share CPU.
Each 20-second run included five seconds of offscreen GPU contention with
32 copies per batch. Three rounds used forward, reverse and rotated order.
A separate attempt lost focus before the series and was discarded. All
nine measured runs passed the strict checks with zero game present drops
and zero admission timeouts.

The diagnostic `--completion-probe` watches each staging slot's existing
manual-reset event from an independent sleeping thread. The consumer
continues without waiting for the observer. Recycled slots use a sequence
number to reject late observations. A missing observation is recorded as
−1. These are upper bounds on completion in the host clock domain.
They include observer wake latency. They cannot separate driver queue
time, source readiness and GPU execution.

| Schedule | Maps >100 ms / total | Overlay gaps >50 / >100 ms | Fresh/s | Request age p95 ms | Game FPS | SoC W | Gross J/fresh |
|---|---:|---:|---:|---:|---:|---:|---:|
| r12 with probe (`meter2`) | 16 / 1,218 | 265 / 7 | 17.75 | 166.16 | 27.34 | 50.02 | 2.82 |
| Separate presentation device (`split2`) | 21 / 1,208 | 295 / 7 | 17.37 | 173.60 | 27.45 | 49.60 | 2.86 |
| Power-aware redraw (`eco2`) | 25 / 1,213 | 426 / 7 | 17.31 | 176.68 | 27.19 | 49.79 | 2.88 |

Counts are totals. Other values are means of per-run results. Gross
energy per fresh correction divides sampled **whole SoC** watts by fresh
corrections per second for each run. Power readings are deduplicated by
sample time. The game and other activity contribute to these readings.
The small differences do not establish battery savings.

- **Where the time goes.** 49 of 668 copies started during the burst
  exceeded 100 ms from arrival through map (7.34%), versus 13 of 2,971
  outside (0.44%). Median submission and map calls across the 62 outliers
  took 0.068 and 0.030 ms. The observer recorded 55 of them, with a
  median wake at 103.43 ms and 0.041 ms left to map. Eight had over 2 ms
  left after wake. All eight overlapped a retained redraw. A slow copy can
  itself trigger a redraw, so overlap alone cannot establish causality.
- **Thermals.** The Windows processor performance limit dipped to 95%.
  The preceding sample showed a full limit on 59 of the 62 slow copies.
  Of all 3,639 maps, 95 lacked a recent preceding processor sample. The
  reported thermal zones showed no passive limit below 100%, and TZ91
  reported the same reason bit throughout, including the pre-game check.
  Zone names do not identify Adreno die temperature. The median rolling
  QNN times were 17.01 ms on outliers and 16.82 ms otherwise. The player
  ended every run in Hot, which can be triggered by SoC power alone.
  The burst had a much stronger association with stalls than the CPU
  limit. GPU-specific throttling remains unmeasured.
- **Why neither change shipped.** A second D3D11 device on the same
  adapter separated presentation from capture but still shared GPU
  resources. It did not reduce long copies. The power experiment allowed
  an extra 6 ms for a pending copy to win when the adaptive ring was
  full and limited, the governor was Hot and a recent sample was at least
  43 W on AC or 24 W on battery. This reduced redraws from 416 to 398 but
  increased moderate gaps. Only AC was measured.

The next useful trace would match long copy events to GPU queue dispatch
and device clock samples in the same window. Keep the no-probe control
for any promotion run. These diagnostic flags are local development work
and are absent from the r12 download.

```powershell
.\.venv\Scripts\python.exe -B -m scripts.pace_game --pid <game-pid> --bundle results/r12/b --seconds 20 --gpu-pulse 32 --rounds 3 --thermal-samples --arms meter2 split2 eco2
.\.venv\Scripts\python.exe -B -m scripts.completion_report results/pace-game/<run>
```

### Adreno clock and dispatch study

**Local experiments after r12.** Keep the r12 defaults for players.
For each consumed slot the probe now saves the absolute QPC times of
copy submission and map, the device LUID, PID and display thread ID.
With `--readback-profile` it also records the two D3D11 timestamps on the
same slot, with the disjoint query's frequency. A missing pair stays
unknown. An independent observer can miss a short completion if the
display thread maps it first.

The 19.2 MHz **timestamp counter** is distinct from the **engine clock**.
`--gpu-clock` samples Windows [node performance data](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dkmthk/ns-d3dkmthk-_d3dkmt_node_perfdata)
on a separate thread at roughly 50 ms intervals. Only node zero on the
matching adapter is used. The report rejects future samples and readings
more than two intervals old. It uses the latest preceding sample at
submission, dispatch when available, and observer wake (or map if the
observer missed the wake). Short frequency changes can escape observation.

#### Interpreting the two timing sources

The optional `--events` input to `scripts.gpu_clock_report` matches one
unambiguous queue packet from the submitting PID and thread in the
submission window. It joins the DMA events by context and sequence,
rejects missing or preempted packets and requires retirement by observed
completion. A mismatched recording or zero matches fails the join.
**Only these matches measure Windows DMA dispatch.** Reprocessing the
earlier Clair Obscur trace yielded 64 slow matched samples with mean
53.73 ms before DMA start and 0.54 ms from DMA start to stop. That
recording had no simultaneous engine clock samples.

Without kernel tracing, bound the time to the marker immediately before
the copy. Convert GPU ticks to milliseconds and intersect the possible
offsets for the session. Each offset must put the first marker after
host submission begins and the second before observed completion. Reject
a changing timestamp frequency, empty intersection, or uncertainty above
5 ms. These estimates assume a stable clock domain across samples. They
can include earlier queued work and dependencies. They do not establish
DMA start or effective transfer bandwidth.

#### Synthetic findings

26 instrumented 2880 × 1800 HDR Window WGC passes used the x64 scrolling
DX11 target, Async B 320 → 384 and Local Motion. They include six sustained
bandwidth runs, six transitions, six runs with a separate 96-copy pressure
source, four at 768 copies and four with a compute shader. The largest
batches and shader pressure are synthetic-only. Independent pulses last
five seconds with a single outstanding batch. The gameplay runner retains
its 96-copy ceiling.

- All 12,799 copy samples had clock readings and valid marker bounds. The
  observed Adreno range was 310–1,850 MHz. All 40 copies taking at least
  45 ms sampled 1,850 MHz at both ends. Median arrival to map was
  50.59 ms. Median lower and upper bounds from submission to the first
  marker were 47.41 and 50.16 ms. For the 32 with independent observation,
  the median wake-to-map interval was 0.071 ms.
- The longest copy was 59.5 ms. This is consistent with queue pressure
  at full sampled clocks. It cannot explain every 100 ms outlier in
  Clair Obscur. A new combined kernel and clock recording is still
  needed. Windows denied kernel events under the normal account.
- A separate comparison disabled timestamp queries, completion observers
  and clock sampling. Each schedule used three 14-second runs. Series 1
  and 2 used a five-second, 768-copy pulse. Series 3 used a five-second
  shader pulse with four compute dispatches per batch. Each row averages
  the per-run values.
  The target measures its own Present-return intervals. Compare candidates
  with the control from the same series.

| Series and schedule | Target FPS | Target p99 ms | Overlay p99 ms | Readback p95 ms | Request age p95 ms | Fresh/s |
|---|---:|---:|---:|---:|---:|---:|
| 1 · r12 | 24.98 | 78.02 | 75.03 | 31.34 | 99.76 | 22.84 |
| 1 · Split devices | 24.89 | 83.34 | 65.74 | 29.71 | 96.09 | 22.63 |
| 1 · Split, capture +1 | 25.08 | 83.44 | 64.94 | 27.47 | 94.05 | 22.64 |
| 2 · r12 | 25.04 | 81.10 | 75.84 | 29.26 | 99.67 | 22.82 |
| 2 · Split, presentation −1 | 24.99 | 78.24 | 69.83 | 29.43 | 96.88 | 22.72 |
| 3 · r12 | 25.16 | 77.89 | 73.67 | 29.92 | 99.55 | 22.68 |
| 3 · Split, presentation −1 | 24.92 | 77.97 | 74.87 | 32.37 | 98.76 | 22.38 |

All hints are scoped to HexEn's temporary DXGI devices on the same
adapter. Capture keeps the source textures. Presentation owns the
swapchain and uploads a CPU buffer. No cross-device texture copy is
required. `isolated2` changes device ownership alone. `priority2` raises
only the capture device by one step. `yield2` lowers only presentation
by one step. Each hint is read back and checked at startup. No game
settings or Windows power plan changes are involved.

Increasing capture priority lowered p95 readback by 12.3% in series 1
but worsened target p99 by 6.9%. In series 2 the lower presentation
priority reduced gaps above 80 ms from six to one while increasing gaps
above 50 ms from 153 to 174. Game and overlay frame times remain separate
promotion criteria.

The improvement did not generalize to shader pressure in series 3.
Neither arm had an overlay gap above 80 ms. Lowering presentation
priority raised the count above 50 ms from 149 to 176, increased p95
readback and delivered fewer fresh corrections. Keep both priority
hints restricted to timed diagnostics. A real game should be measured
with the stock schedule first, using the same clock and completion
probes. All 47 synthetic runs passed the timing and configuration
checks with zero presentation admission timeouts.

#### Reproduction

Use the development player after rebuilding. The first command needs no
game. Substitute `--scene bandwidth --gpu-pulse 768` or
`--scene bandwidth --shader-pulse 4` for `--scene waves` to isolate the
two independent pressure sources. For performance comparisons use
`--arms service2 yield2` and omit `--gpu-clock --readback-profile`.

```powershell
.\.venv\Scripts\python.exe -B -m scripts.pace_dx11 --scene waves --schedule async --preset 2x_320_384 --hdr auto --seconds 16 --rounds 2 --arms meter2 split2 priority_probe2 --gpu-clock --readback-profile
$logs = @(Get-ChildItem results/pace-dx11/<run> -Filter '*-meter2.json' | Select-Object -ExpandProperty FullName)
.\.venv\Scripts\python.exe -B -m scripts.gpu_clock_report @logs
```

For the combined trace, start the [temporary Windows collector](#reproduce-the-scheduler-trace)
only with administrator approval. Start the game test from a normal
terminal once the collector reports both sessions are active. Leave the
game focused. Run the report after the collector writes a clean trailer.
Without permission, skip the collector and omit the `--events` argument.
Zero matched packets means dispatch timing is unavailable.

```powershell
.\.venv\Scripts\python.exe -B -m scripts.pace_game --pid <game-pid> --bundle results/r12/b --arms meter2 --wait-focus 12 --seconds 20 --rounds 2 --gpu-pulse 32 --gpu-clock --thermal-samples --readback-profile
$logs = @(Get-ChildItem results/pace-game/<run> -Filter '*-meter2.json' | Select-Object -ExpandProperty FullName)
.\.venv\Scripts\python.exe -B -m scripts.gpu_clock_report --events results/scheduler/<recording>.csv @logs
```

### Clair Obscur dispatch and completion study

Four 20-second passes used the r12 schedule with instrumentation
(`meter2`) and isolated capture with a +1 priority hint
(`priority_probe2`). The second pair reversed the order. All runs used
2880 × 1800 HDR, Window WGC, Async B 320 → 384, Local Motion and the
same five-second burst of 32 offscreen copies per batch. The priorities
affect HexEn's devices only. No game images were saved.

The kernel collector reported no lost events. We matched 1,393 of 1,426
consumed copies to a unique packet on the display thread. Of 65 copies
over 100 ms, 59 had a valid dispatch match. The other six remain in the
wall-time totals. All 59 matched outliers crossed **three game Present
starts** while queued. The game was running near 23.5 FPS. Counts describe
overlap with the game's CPU-side Present calls. They cannot establish
which application, driver operation or dependency held the GPU.

| Arrival through map | Copies | Matched | Median wait to DMA | Median DMA span | Game presents while queued |
|---|---:|---:|---:|---:|---|
| Under 45 ms | 966 | 953 | 31.39 ms | 1.04 ms | 287 crossed zero, 666 crossed one |
| 45–100 ms | 395 | 381 | 71.67 ms | 1.00 ms | 19 crossed one, 362 crossed two |
| Over 100 ms | 65 | 59 | 112.81 ms | 0.99 ms | All 59 crossed three |

Median packet retirement to observed completion was 0.032 ms for the
matched outliers. Across all 65 long copies the display thread spent a
median 0.086 ms ready but waiting for CPU time after wake-up, and
0.43 ms preempted between submission and map. These CPU intervals
overlap the GPU wait. The clock sampler reported 1,850 MHz for every
matched dispatch. There was no sampled frequency drop to explain the
stall. Sampling every 50 ms can miss short changes, and node frequency
does not measure GPU temperature or memory pressure.

Of 287 copies that started during the injected GPU bursts, 40 (13.94%)
exceeded 100 ms. Outside the bursts it was 25 out of 1,139 (2.19%).
The preceding Windows processor limit was full on 63 of 65 outliers,
reduced on one and missing on one. This sample supports GPU queue
contention as a cause of long waits, without ruling out other causes.

The control had 32 long copies and the priority experiment had 33.
Median queue time on their matched long copies was 112.35 and 113.04 ms,
respectively. The priority experiment also had one recovered presentation
timeout. Keep stock priority. To reproduce the Present counts, supply
`--game-pid <pid>` to `scripts.gpu_clock_report` alongside `--events`
and the logs from the same recording. The report validates the matching
PresentMon CSV and counts game Present starts after packet submission
through dispatch, excluding uncovered edges. Use `--admission-study`
on the completion report to include recovered waits in a diagnostic
series. Strict comparisons continue to reject timeouts.

#### Earlier copy submission

The new diagnostic path lets a ready WGC frame use the other staging
slot **only once the preceding copy has signalled**. The player submits
the new copy before mapping the completed input and composing its
output. The newest completed input wins as usual. There is no additional
wait for WGC. The pressure limit remains one unfinished GPU copy.
A completed texture may still be awaiting consumption in the second
slot. Reuse now restarts the spare's 60-frame idle counter.

The following tests disabled the independent observer, timestamp
queries, kernel tracing and frequency sampling. All used the same game
settings and burst as above. Compare each candidate only with the
control in its own series. Performance drifted between series. Counts
are totals, rates and percentiles are averaged across runs. All reported
timeouts recovered, but any timeout disqualifies a change from promotion.

| Schedule | Game FPS | Game p99 ms | Overlay p99 ms | Gaps >100 ms | Request age p95 ms | Fresh/s | Timeouts |
|---|---:|---:|---:|---:|---:|---:|---:|
| 1 · r12 | 24.05 | 53.55 | 82.31 | 8 | 170.29 | 16.10 | 0 |
| 1 · Early copy | 23.87 | 49.49 | 100.16 | 28 | 162.92 | 16.86 | 2 |
| 2 · r12 | 27.16 | 43.55 | 79.45 | 6 | 170.49 | 18.00 | 0 |
| 2 · Guarded | 26.85 | 53.84 | 75.45 | 2 | 155.63 | 17.36 | 0 |
| 2 · Split devices | 28.51 | 42.79 | 87.47 | 8 | 151.52 | 18.34 | 1 |
| 3 · r12 | 28.86 | 41.62 | 85.90 | 10 | 167.25 | 18.48 | 0 |
| 3 · Slot-aware split | 28.44 | 42.50 | 101.89 | 19 | 142.46 | 18.49 | 1 |

Series 1 used three pairs. The original `handoff2` experiment exposed
297 spare texture releases across 556 early submissions. Releasing a
recently used spare caused unnecessary allocation churn. The fixed
policy, tested in series 2 and 3, retains the spare until 60 consecutive
limited observations without another handoff.

Series 2 used two rounds of three schedules. `safe_handoff2` required a
secured presentation slot and held off for six observations after a
65 ms readback or an 8 ms Present. It triggered just eight handoffs,
all in one run. Its results give little evidence of an effect.
`split_handoff2` used independent capture and presentation devices.
It made 503 handoffs without releasing the spare. Request age improved,
but overlay gaps over 80 ms increased from 11 to 32.

Series 3 repeated three pairs with `slot_handoff2`. The player checks
for a presentation slot without blocking before composing a retained
redraw. If the slot is busy the correction stays available, and the
display thread waits on the pending copy. Fresh frames still need
normal presentation admission. No priority hint is used.

The last candidate deferred 84 optional redraws, made 778 early
submissions and released no spare textures during the runs. Request age
fell 14.8% at p95. This came with 55 gaps over 80 ms versus 20, one
dropped game present versus zero and 0.79 CPU cores versus 0.71.
**Keep the r12 schedule.** These options require a timed Async WGC
session. They do not change normal playback or per-game preferences.

A separate synthetic control could not collect enough target timestamps
while the game was in front. It is excluded. For the next comparison
measure the time from the last successful Present to the first available
slot separately for fresh frames and redraws. This can distinguish a
late slot from an idle slot that HexEn missed while awaiting a copy.
Do not improve correction age at the expense of longer display gaps.

### Presentation slots and fresh corrections

**Keep the r12 default.** In four traced control passes, all 601
optional redraws delivered a new correction on a retained image. The next
presentation used a newer capture but repeated the correction in all
601 cases. None of those following presentations spent 8 ms or more
waiting for a presentation slot after composition. The data do not show
the redraw routinely blocking a fresh correction. They show that the
next image often arrives before its own correction is available.

The optional `--slot-probe` makes one worker the sole waiter on the
DXGI frame-latency handle. It timestamps a permit and transfers it
once to the display thread. It rearms after a presentation that consumed
a permit. Its timestamp includes wake latency and bounds slot availability
from above. The report measures all offsets from the previous Present
return. It distinguishes a slot arriving after composition from an
available slot waiting for work. The observer itself adds a thread wake,
so only compare schedules with matching instrumentation.

Across two reversed pairs per experiment, the controls recorded 17
redraws where the slot arrived at least 8 ms after it was needed.
Twelve of those redraws had a presentation gap over 80 ms. The two
experimental schedules recorded zero such waits. Long gaps still
occurred while waiting for a capture. The second experiment delivered
a fresh correction on 217 of 267 presentations following a redraw,
compared with zero of 304 in its paired control.

- `fresh2` checks for a finished copy before and after claiming a
  presentation slot on the full ring. If the newer image wins, the
  correction and any claimed slot stay available for the normal path.
  A busy slot defers the optional redraw without blocking on DXGI.
  Fresh image uploads still use ordinary admission.
- `join2` adds a bounded wait for the new image's own correction after
  a redraw. It uses the existing Elastic Sync path only when enabled,
  under readback pressure, with an idle producer and no unseen edit.
  Predicted work must fit within 21 ms and the time remaining before
  42 ms since Present. This reserves 8 ms of a nominal 50 ms interval
  for composition and upload. A miss falls back to Async alignment.

#### Confirmation with the observer off

Clair Obscur, 2880 × 1800 HDR, Async B 320 → 384, Window WGC, Local
Motion and Share CPU. Each series used three 20-second pairs with one
five-second 32-copy GPU pulse per pass. Counts are totals. Rates and
percentiles are means of the three per-run values. Compare within each
series. All 20 measured passes, including eight diagnostics, had zero
presentation timeouts and zero dropped game presents. One launch lost
focus before any measurement and was restarted.

| Series and policy | Game FPS | Game p99 ms | Overlay p99 ms | Gaps >80 / >100 ms | Correction age p50 ms | Fresh/s | CPU cores |
|---|---:|---:|---:|---:|---:|---:|---:|
| 1 · r12 | 29.23 | 41.06 | 87.62 | 26 / 6 | 98.46 | 18.66 | 0.68 |
| 1 · Busy-slot check | 29.32 | 40.23 | 81.52 | 18 / 14 | 98.55 | 18.60 | 0.69 |
| 2 · r12 | 28.91 | 41.77 | 76.39 | 17 / 4 | 97.68 | 18.83 | 0.69 |
| 2 · Post-redraw wait | 28.72 | 48.01 | 94.73 | 31 / 14 | 83.72 | 18.85 | 0.63 |

The first candidate deferred 14 redraws. The second matched 348 of
352 attempted same-image corrections. It lowered median correction age
and CPU use, but worsened both game and overlay tail latency. Both
schedules remain restricted to logged development runs. The next
useful experiment is to overlap inference with already unavoidable
waiting, without extending the frame deadline to wait for the NPU.

```powershell
.\.venv\Scripts\python.exe -B -m scripts.pace_game --pid <game-pid> --bundle results/r12/b --seconds 20 --gpu-pulse 32 --rounds 2 --arms watch2 fresh_watch2
.\.venv\Scripts\python.exe -B -m scripts.slot_report results/pace-game/<run>
.\.venv\Scripts\python.exe -B -m scripts.pace_game --pid <game-pid> --bundle results/r12/b --seconds 20 --gpu-pulse 32 --rounds 2 --arms watch2 join_watch2
.\.venv\Scripts\python.exe -B -m scripts.slot_report results/pace-game/<run> --candidate join_watch2
.\.venv\Scripts\python.exe -B -m scripts.pace_game --pid <game-pid> --bundle results/r12/b --seconds 20 --gpu-pulse 32 --rounds 3 --arms service2 join2
.\.venv\Scripts\python.exe -B -m scripts.pacing_report results/pace-game/<run> --seconds 20 --rounds 3 --arms service2 join2
```

### Can inference finish while a presentation slot is busy?

**Keep r12's `service2` schedule.** The timing-only `flow2` experiment
replaces the early 2 ms allowance with a single zero-time check. A
free slot is retained. Otherwise capture, Async inference and CPU
composition can proceed, with the existing admission check before
upload. No extra correction wait, queue entry, copy or deadline
extension is added. The post-redraw join is disabled. This option
is restricted to benchmark sessions.

[Microsoft's DXGI guide](https://learn.microsoft.com/en-us/windows/uwp/gaming/reduce-latency-with-dxgi-1-3-swap-chains)
describes the latency tradeoff at depth two. We kept that depth and
left swap-chain access on the display thread. [Qualcomm's Windows on
Snapdragon guide, p. 12](https://www.qualcomm.com/content/dam/qcomm-martech/dm-assets/documents/porting-games-to-windows-on-snapdragon.pdf#page=12)
describes Adreno's unified memory architecture. We tested copy and
shader pressure separately and reused the existing staging buffers.

#### Synthetic DX11 results

The emulated x64 test card ran at 2880 × 1800 HDR, Window WGC,
Async B 320 → 384, Local Motion and Share CPU. These are synthetic
results only. Each row shows **r12 → experiment** with the slot
observer off. Trial order alternated. Rates and percentiles are means
of per-run statistics. Gap counts are totals.

| Load | Pairs × seconds per run | Target FPS | Target p99 ms | Overlay p99 ms | Gaps >100 ms | Request age p95 ms | Fresh/s |
|---|---:|---:|---:|---:|---:|---:|---:|
| Copy burst | 3 × 14 | 21.10 → 21.02 | 286.03 → 291.57 | 213.61 → 227.12 | 51 → 56 | 194.31 → 194.46 | 19.03 → 19.02 |
| Shader burst | 2 × 14 | 21.28 → 21.03 | 250.09 → 316.67 | 217.00 → 231.55 | 28 → 31 | 171.99 → 195.26 | 19.31 → 18.92 |
| Alternating load | 2 × 16 | 60.07 → 60.07 | 95.60 → 92.11 | 60.84 → 60.48 | 0 → 0 | 75.62 → 77.67 | 35.91 → 36.00 |

The two burst tests add a five-second offscreen competitor per run.
Both deliberately drive the target into long stalls. CPU usage fell
slightly in these trials, but neither burst showed better tail latency.
Alternating load produced similar rates with slightly older corrections.
No presentation admission timed out.

#### How much work actually overlapped?

`watch2` and `flow_watch2` log each QNN host call separately for
corrections taken by the display thread. The report matches a job to
its original input across presents. It excludes time between passes
and reports unknown slots separately. Host call durations include
driver time. The slot observer records a wake, so these measurements
can overestimate the time a slot was busy.

| Traced load | Schedule | Matched jobs | QNN host ms | During own slot unavailability, ms | During late slot wait, ms | During CPU composition, ms |
|---|---|---:|---:|---:|---:|---:|
| Copy, 2 × 14 s | r12 | 504 | 8516 | 6.83 | 1.18 | 1704 |
| Copy, 2 × 14 s | Experiment | 509 | 8595 | 10.14 | 1.72 | 1712 |
| Light, 2 × 10 s | r12 | 1148 | 18072 | 0.33 | 0 | 7139 |
| Light, 2 × 10 s | Experiment | 1146 | 18037 | 0 | 1.66 | 7059 |

The overlap columns describe different windows and can intersect.
A late wait starts when composition finishes and ends when a slot opens.
None of the 3,307 observed jobs published by its own input's slot
signal. In 73 of 75 copy-stress gaps over 100 ms the slot was already
available when composition began. Across those 75 intervals, 73.3%
of the elapsed time preceded HexEn acquiring the input it displayed,
22.6% ran from acquisition to mapping and 4.1% followed mapping.
These shares include time lost by the synthetic target itself.

In a separate repeat of the two traced copy pairs, the harness kept
the test card's Present return timestamps on the same QPC clock. This
repeat produced **no gaps over 100 ms**. The competing GPU workload
completed fewer batches, so the earlier long stalls remain unattributed.
None of the additional 1,277 observed jobs beat its own slot signal.

For a closer look at the repeat, `--synthetic --gap-ms 50` applies the
same shorter threshold to both streams. Of 219 overlay gaps above
50 ms, 206 included a mapped input. In those intervals, 3.72 of 5.81
seconds before input acquisition coincided with gaps over 50 ms
between the target's Present returns. This is correlation, separate
from a measurement of when the game image reached the display. The
next test should pair WGC arrival and acquisition timestamps with the
target under matched levels of GPU pressure.

To reproduce, run the following from the repository root. For the
traced copy series use `watch2 flow_watch2` and two rounds in the first
command. Run the report on each completed directory.

```powershell
$common = @('--schedule','async','--preset','2x_320_384','--hdr','auto')
.\.venv\Scripts\python.exe -B -m scripts.pace_dx11 @common --scene bandwidth --gpu-pulse 768 --arms service2 flow2 --rounds 3 --seconds 14
.\.venv\Scripts\python.exe -B -m scripts.pace_dx11 @common --scene bandwidth --shader-pulse 4 --arms service2 flow2 --rounds 2 --seconds 14
.\.venv\Scripts\python.exe -B -m scripts.pace_dx11 @common --scene waves --arms service2 flow2 --rounds 2 --seconds 16
.\.venv\Scripts\python.exe -B -m scripts.pace_dx11 @common --scene busy --arms watch2 flow_watch2 --rounds 2 --seconds 10
.\.venv\Scripts\python.exe -B -m scripts.slot_report results/pace-dx11/<run> --synthetic
```

### Waiting before submitting the next capture

The scheduler trace showed long stretches where the display thread
had submitted the next copy while the previous upload was still
queued. A diagnostic experiment now inserts one DXGI completion event
after the upload or after Present. If a capture arrives while the event
is pending, HexEn can wait briefly **before** draining the WGC pool.
It then takes the latest frame. It holds no capture surface during this
wait and never resets a pending event. The signal tracks earlier work
on HexEn's device. It cannot reserve a GPU slot or guarantee an empty
queue.

**This remains a benchmark option.** The normal player issues no extra
events. The experiment requires a logged Async session with stall refresh.
Sync, DXGI, a pending staging copy and the live loupe path skip the wait.
The original stall deadline and queue-pressure feedback include the
pre-capture wait.

| Benchmark arm | Behavior |
|---|---|
| `stall2` | Standard two-buffer capture and two presentation slots |
| `marker` | Insert an upload event without waiting for it |
| `upload8`, `upload16`, `upload32` | Wait up to 8, 16 or 32 ms for the upload event |
| `present32` | Place the event after Present and wait up to 32 ms |
| `pressure32` | Use the 32 ms upload wait only while adaptive readback limits outstanding copies to one |
| `backoff32` | As above, but skip the next 120 fresh presentations if at least eight of 24 waits time out |

The player records the wait on the corresponding staging slot.
`live_stages_ms.request_to_map` includes the wait and the usual readback
time for that frame. `request_age` charges the wait on the source of
each displayed correction, including reused edits. These metrics use
the host clock. They exclude time before HexEn asks for the frame and
do not measure input-to-photon latency. The existing `readback` and
correction-age clocks start after capture acquisition. WGC timestamps
also had different coverage across modes, so source-age percentiles
alone can be misleading.

#### Clair Obscur results

The first five series comprised 36 ten-second runs at 2880 × 1800 HDR,
Window WGC, Preset B Async `2x_320_384`, Local Motion and Share CPU.
PresentMon measured the game separately. The order reversed between
rounds. The table shows the eight matched pairs that included both
standard capture and the 32 ms upload wait. Each entry averages
per-run statistics.

| Schedule | Game FPS | Game frame p99 | Readback p95 | Including wait p95 | Overlay gaps >50 ms/run |
|---|---:|---:|---:|---:|---:|
| Standard | 26.19 | 62.37 ms | 71.41 ms | 71.41 ms | 35.75 |
| Upload event, 32 ms | 25.97 | 64.49 ms | 52.00 ms | 69.65 ms | 35.13 |

The upload wait improved total p95 in the first four pairs and regressed
in the last four. With the more detailed timing in those last four,
request age p95 rose from 128.94 to 143.38 ms. The 32 ms cap expired
on 418 of 1,201 waits across all eight runs. The shorter waits and
pressure restriction did not produce a consistent improvement. A fixed
seven-millisecond delay from the WGC callback was removed after four
repeat pairs gave 64.43 versus 64.32 ms including the wait, and 43
versus 22 long gaps per run.

The signal-only control gave 71.62 ms including wait versus 69.73 ms
for the standard path, while moving the event after Present gave
77.63 ms. Those two rounds had varying game load. Keep the standard
path for play and compare each experimental schedule against a control
in the same scene.

#### Backoff under heavier load

Eight additional ten-second runs compared `backoff32` with the standard
schedule in four matched pairs. Each experiment placed the control
first in one pair and last in the other. A separate attempt with a
presentation timeout was excluded even though normal pacing recovered.
The load changed considerably between pairs, so compare these rows
only to each other.

| Schedule | Game FPS | Game frame p99 | Including wait p95 | Request age p95 | Fresh edits/s | Overlay gap p99 | Gaps >50 ms/run |
|---|---:|---:|---:|---:|---:|---:|---:|
| Standard | 21.87 | 65.56 ms | 82.36 ms | 164.52 ms | 15.80 | 92.67 ms | 60 |
| Backoff | 22.07 | 60.14 ms | 79.50 ms | 154.50 ms | 16.55 | 95.17 ms | 54 |

Request age p95 fell in all four pairs. Each backoff run suspended the
extra GPU signals once. Standard capture continued for a total of
448 fresh presentations during these pauses. Most of
the reduction in total wait came from the first pair. Overlay gap p99
rose by 2.50 ms on average. Keep this as a benchmark candidate until
longer comparisons can reproduce the age improvement and bound the
longest gaps. Use `gate_waits`, `gate_expired`, `gate_backoffs` and
`gate_skipped` in `live_stages_ms.ring` to check activity.

```powershell
.\.venv\Scripts\python.exe -B -m scripts.pace_game --pid <game-pid> --bundle results/r12/b --seconds 10 --rounds 2 --arms marker stall2 present32 upload32
.\.venv\Scripts\python.exe -B -m scripts.pace_game --pid <game-pid> --bundle results/r12/b --seconds 10 --rounds 4 --arms backoff32 stall2
```

### Longer frame pacing comparisons

Use a fixed camera with ongoing motion and keep the same scene in focus.
Measure standard capture and the earlier backoff in each series. Do not
compare a new policy with a control measured in a different series.
The game can change load even when the camera stays still.

Two experimental policies build on `backoff32`. Both can suspend upload
events for 120 fresh presentations after an overlay gap of at least
80 ms on a capture that waited at least 1 ms for the GPU. Both require
the existing pressure signal and use the same staging and queue limits.

- `guard32` cuts the upload wait to fit the remaining time before the
  usual 36 ms redraw threshold, reserving 8 ms for submission and
  composition. Two consecutive expired waits also trigger backoff.
- `rescue32` keeps the full upload allowance. When a matching correction
  is ready but the previous redraw is still cooling down, it can redraw
  after both deadlines pass, provided they fall within 52 ms of the last
  presentation. A completed readback or a new eligible capture wins.
  This only refreshes the lighting on retained pixels.

**Reproduction.** The commands below use two reversed rounds of three
45-second trials with the default B ladder, Async and Local Motion.
Replace the game PID and results directory for each comparison. The
timing reports contain no images. The optional retry preserves the
invalid log and records its reason in `rejected.json`. Only interrupted
focus or an invalid presentation path can trigger it. Slow valid
measurements are always included.

```powershell
.\.venv\Scripts\python.exe -B -m scripts.pace_game --pid <game-pid> --bundle results/r12/b --seconds 45 --rounds 2 --arms stall2 guard32 backoff32 --wait-focus 40 --retries 1
.\.venv\Scripts\python.exe -B -m scripts.pacing_report results/pace-game/<first-run>
.\.venv\Scripts\python.exe -B -m scripts.pace_game --pid <game-pid> --bundle results/r12/b --seconds 45 --rounds 2 --arms rescue32 backoff32 stall2 --wait-focus 40 --retries 1
.\.venv\Scripts\python.exe -B -m scripts.pacing_report results/pace-game/<second-run> --arms rescue32 backoff32 stall2
```

The report rechecks PresentMon samples against the session clock, requires
at least 90% coverage, checks capture settings and order, and rejects
incomplete timing data. Game intervals are measured between game presents.
Overlay gaps measure time between successful HexEn submissions. Neither
measures input-to-photon latency. Percentiles are averaged across trials.
Counts are totals, and maxima are the worst observations.

#### First series in Clair Obscur

The 2880 × 1800 HDR window used Preset B `2x_320_384`, Local Motion and
Share CPU on the X2 Elite Extreme. All runs used the same view.

| Schedule | Game p99 | Overlay p99 | Worst overlay gap | Gaps >80 ms | Gaps >100 ms | Request age p95 |
|---|---:|---:|---:|---:|---:|---:|
| Standard | 49.03 ms | 66.75 ms | 84.88 ms | 3 | 0 | 122.29 ms |
| Earlier backoff | 51.31 ms | 67.13 ms | 96.34 ms | 6 | 0 | 119.33 ms |
| Short deadlines | 64.80 ms | 79.88 ms | 124.68 ms | 26 | 7 | 127.78 ms |

The shorter waits expired 42 times in 64 attempts. Sixteen bursts
triggered backoff, suppressing extra signals for 1,784 presentations.
This rule spent too much time in recovery and did not contain the spikes.

#### Second series in Clair Obscur

The same settings were used with the late redraw policy replacing the
short deadline experiment. The standard schedule's game frame p99 rose
from 49.03 to 72.88 ms between series, so the second series has its own
controls.

| Schedule | Game p99 | Overlay p99 | Worst overlay gap | Gaps >80 ms | Gaps >100 ms | Request age p95 |
|---|---:|---:|---:|---:|---:|---:|
| Standard | 72.88 ms | 81.50 ms | 151.12 ms | 29 | 5 | 136.57 ms |
| Earlier backoff | 59.90 ms | 73.56 ms | 104.79 ms | 20 | 3 | 124.42 ms |
| Late redraw | 67.28 ms | 77.19 ms | 96.72 ms | 20 | 0 | 129.85 ms |

Late redraw found 113 opportunities during cooldown and triggered the
80 ms backoff once. Its two runs stayed below 100 ms between overlay
submissions. Earlier backoff had the same number of gaps above 80 ms,
better p99 game and overlay intervals, and more fresh corrections per
second (20.10 versus 19.22). Its three gaps over 100 ms all occurred
in one run. The evidence for a reduction in rare spikes is limited.

All twelve sessions passed the focus and timing checks without retries.
PresentMon reported no dropped game presents or game intervals over
100 ms. The schedules remain benchmark-only. Standard capture is
unchanged. Before considering a default change, repeat the late redraw
test with a longer moving camera sequence and check for stale edits.

### Continuous camera movement in Clair Obscur

The experimental `hybrid32` keeps the earlier pressure check and 32 ms
upload allowance. Eight timeouts in 24 waits suspend gating for 120 fresh
presentations. An 80 ms gap after at least 1 ms of waiting can also
trigger that suspension. The main change is when to try a late redraw.

A gap of at least 68 ms arms protection for the next 12 fresh presentations.
Another long gap restarts that count. During cooldown, a matching correction
can redraw under GPU pressure if a copy is still pending. The target is
52–60 ms after the previous presentation, respecting both the cooldown
and the 36 ms copy delay. A ready copy takes priority. Repeating a retained
image does not count toward clearing protection.

The X2 Elite Extreme ran six eight-second passes in forward and reverse
order at 2880 × 1800 HDR, Window WGC, Preset B Async `2x_320_384`, Local
Motion and Share CPU. The optional pan check compares existing sparse
samples in four horizontal bands. At least three bands must agree on
direction, with strong improvement over zero shift. Each full second
needs at least two matches covering at least 20% of comparisons.
All 48 seconds passed, with 765 matches in 1,001 comparisons. This checks
for movement, not equal pan speeds. Only counts and timings were saved.

| Schedule | Overlay p99 | Worst gap | Gaps >80 / >100 ms | Late redraws | Request age p95 | Fresh corrections/s |
|---|---:|---:|---:|---:|---:|---:|
| Earlier backoff | 75.02 ms | 84.16 ms | 4 / 0 | 0 | 133.22 ms | 18.52 |
| Hybrid | 68.14 ms | 95.48 ms | 3 / 0 | 2 | 130.03 ms | 18.97 |
| Late redraw | 78.72 ms | 106.90 ms | 4 / 1 | 30 | 128.62 ms | 18.58 |

The table uses both full overlay runs per schedule. Percentiles and rates
are means of the two run values. Counts are totals and worst gaps are maxima.
Hybrid entered protection six times. Both extra redraws occurred in the
first pass. No schedule triggered the 80 ms wait-related suspension.

**Game timing is exploratory.** PresentMon covered only 6.97 seconds of
the second hybrid run. The normal 90% coverage check rejected the series.
Comparing the first seven seconds of every game stream gave mean game p99
intervals of 62.58 ms for earlier backoff, 67.32 ms for hybrid and 65.81 ms
for late redraw. The only game gap above 80 ms was 82.03 ms with hybrid.
The recorder now waits for a game timestamp past shutdown, bounded at
four seconds. This change cannot recover the missing samples.

Keep the default unchanged. Hybrid had the lowest overlay p99, but earlier
backoff had the shortest worst gap. Two late redraws are too few to tell
whether they help during repeated stalls. A longer matched trial should
include standard capture and measure how often redraws precede a delayed
fresh correction.

```powershell
.\.venv\Scripts\python.exe -B -m scripts.pace_game --pid <game-pid> --bundle results/r12/b --seconds 8 --rounds 2 --arms backoff32 hybrid32 rescue32 --audit-pan
.\.venv\Scripts\python.exe -B -m scripts.pacing_report results/pace-game/<run> --seconds 8 --rounds 2 --arms backoff32 hybrid32 rescue32 --require-pan
```

For a separate exploratory report, append `--game-seconds 7` to the
second command. This validates the original streams and applies the same
shorter interval to game timings only. Full-run coverage remains in each
trial record.

### Does an emergency redraw delay the next correction?

The `probe32` benchmark tests this at the instant a late redraw becomes
eligible during cooldown. It assigns one draw and one skip in random
order within each consecutive pair. Both decisions use the same clock
origin, after the normal wait for a newer capture or completed copy.
The next readback, next presentation of a newer capture and first accepted
neural correction based on a newer capture are separate events. Reusing
the retained capture cannot satisfy the last check. An observation ends at
the next intervention or session end. Missing measurements stay separate
from zero delays. Pairing restarts for each session.

Two 30-second Clair Obscur sessions used Window WGC, 2880 × 1800 HDR,
Preset B Async `2x_320_384`, Share CPU and Local Motion. Both game traces
covered 30 seconds. All 32 decisions had a successor. There were 15 complete
pairs and two unpaired skips. The redraw took 8.22 ms at the median.

| Time from decision | Draw, 15 events | Skip, 17 events | Median paired difference, draw minus skip |
|---|---:|---:|---:|
| Next capture mapped | 25.66 ms | 27.95 ms | −1.21 ms |
| Next fresh correction | 77.93 ms | 76.60 ms | +0.40 ms |

The first two columns are group medians. The last column compares events
within pairs. Eight pairs had a later correction after drawing and seven
had an earlier one. Differences ranged from −73.5 to +54.0 ms. These short
trials show no consistent delay and cannot rule out occasional stalls.

#### Testing the wait after a redraw

`release32` tries one nonblocking upload check within 100 ms of the
decision, only after a successful emergency redraw and before a newer
correction arrives. Queue admission and the copy completion fence stay
in effect. Six 17-second sessions ran in the order below. All passed the
full game timing and focus checks.

| Run | Game FPS | Game p99 | Overlay p99 | Worst overlay gap | Fresh corrections/s | Late redraws | Waits bypassed |
|---|---:|---:|---:|---:|---:|---:|---:|
| Late redraw | 24.26 | 68.00 ms | 72.92 ms | 100.14 ms | 16.91 | 23 | 0 |
| Release | 23.73 | 81.28 ms | 86.38 ms | 116.07 ms | 16.72 | 29 | 1 |
| Standard | 27.02 | 42.16 ms | 58.44 ms | 77.99 ms | 19.57 | 0 | 0 |
| Standard | 26.96 | 41.73 ms | 60.93 ms | 75.88 ms | 19.92 | 0 | 0 |
| Release | 26.96 | 41.97 ms | 59.08 ms | 70.68 ms | 22.61 | 4 | 4 |
| Late redraw | 27.02 | 41.74 ms | 59.16 ms | 85.48 ms | 22.53 | 2 | 0 |

Only five waits changed across 33 release redraws. In the busiest run,
only one wait changed. Time to the next correction was observable before
the next intervention or shutdown for 30 of 33 release events and 24 of 25
late redraws. Game load differed across runs. Both controls occurred
during the faster stretch, so the table alone cannot attribute differences
to the policy. Keep standard capture as the default.

```powershell
.\.venv\Scripts\python.exe -B -m scripts.pace_game --pid <game-pid> --bundle results/r12/b --seconds 30 --rounds 2 --arms probe32
.\.venv\Scripts\python.exe -B -m scripts.redraw_report results/pace-game/<run>/0-probe32.json results/pace-game/<run>/1-probe32.json
.\.venv\Scripts\python.exe -B -m scripts.pace_game --pid <game-pid> --bundle results/r12/b --seconds 17 --rounds 2 --arms rescue32 release32 stall2
.\.venv\Scripts\python.exe -B -m scripts.pacing_report results/pace-game/<run> --seconds 17 --rounds 2 --arms rescue32 release32 stall2
```

#### Separating redraws from upload waits

`redraw_only` adds the same cooldown opportunity to standard stall-aware
capture without issuing upload markers. This isolates the extra redraw
from changes to the GPU queue. The first bandwidth stress test timed out
on queue admission in the control. It was excluded. The lighter scrolling
DX11 workload completed four valid seven-second passes at 2880 × 1800 HDR.
Neither schedule issued any upload markers.

| Synthetic run | Target p99 | Overlay p99 | Gaps over 80 ms | Extra redraws |
|---|---:|---:|---:|---:|
| Standard | 191.78 ms | 116.04 ms | 8 | 0 |
| Redraw only | 191.55 ms | 120.63 ms | 6 | 13 |
| Redraw only | 292.89 ms | 250.48 ms | 13 | 10 |
| Standard | 208.43 ms | 169.52 ms | 8 | 0 |

The second redraw trial also had much worse target pacing. These synthetic
results give no reason to enable independent redraws in the player. This
variant has not been tested in Clair Obscur. A future comparison should
interleave controls throughout each load range and count both corrected
and suppressed frames.

```powershell
.\.venv\Scripts\python.exe -B -m scripts.pace_dx11 --arms stall2 redraw_only --scene busy --seconds 7 --rounds 2 --preset 2x_320_384 --hdr on
```

### Scheduling capture under sustained load

The adaptive readback ring limits the number of outstanding copies after
two slow reads in four frames. It spent over 96% of the most recent
Clair Obscur comparisons at that limit, including stretches with stable
game pacing. That signal alone gives little guidance about when to wait
for an upload before asking Windows for the next capture.

The experimental `load32` schedule measures **request to CPU access**,
including any wait before acquisition. It uses successful presentations
of new captures. Repeating a retained frame never advances recovery.
This measures the delay seen by HexEn, including CPU scheduling and GPU
queueing. It does not measure GPU utilization directly.

- **Normal** uses standard stall-aware capture while the 24-sample window
  fills or most requests complete quickly.
- **Moderate** allows a 32 ms upload wait if the ring is also under pressure.
  It takes 12 requests of at least 20 ms in the window to enter and fewer
  than eight to leave for normal capture. The previous timeout backoff
  still applies.
- **Heavy** stops marking uploads and discards the outstanding marker as
  a reason to wait. Two requests of at least 68 ms within the window, a
  single request of at least 96 ms, or an 8 ms blocked present triggers
  this state. It takes 24 clean samples to leave it. The capture completion
  fence and presentation queue limit remain active throughout.

These are trial thresholds for the X2 Elite Extreme at 2880 × 1800 HDR.
No player settings or defaults change. Logged trials also observe the same
signal on the controls. The report checks the state before counting each
new measurement so a slow capture cannot retroactively justify its wait.

#### Clair Obscur comparison

An initial ten-second series stopped when the earlier backoff timed out
on presentation admission and recovered. The complete comparison below
used three rounds of nine seconds per schedule in rotating, mirrored order.
All nine sessions passed focus, queue and game timing checks without
retries. They used Window WGC, Async Preset B `2x_320_384`, Share CPU and
Local Motion. Values are means of the individual run statistics.

| Schedule | Game p99 | Overlay p99 | Fresh corrections/s | Request age p95 |
|---|---:|---:|---:|---:|
| Standard | 46.85 ms | 66.40 ms | 18.94 | 126.61 ms |
| Earlier backoff | 42.12 ms | 61.65 ms | 19.89 | 114.99 ms |
| Sustained load | 41.88 ms | 58.36 ms | 21.66 | 114.35 ms |

Only the first standard run experienced heavy load (114 captures).
All three adaptive trials stayed below the heavy threshold. The game
reported one dropped present during adaptive capture and none during
the controls. As a sensitivity check, the last two rounds ran near
26.7 game FPS for all schedules. Adaptive capture delivered 21.63 fresh
corrections/s versus 19.64 for standard, with overlay p99 of 59.80
versus 62.59 ms. These short runs support further testing under moderate
load. They do not establish an improvement during severe congestion.

```powershell
.\.venv\Scripts\python.exe -B -m scripts.pace_game --pid <game-pid> --bundle results/r12/b --wait-focus 8 --retries 1 --seconds 9 --rounds 3 --arms stall2 load32 backoff32
.\.venv\Scripts\python.exe -B -m scripts.pacing_report results/pace-game/<run> --seconds 9 --rounds 3 --arms stall2 load32 backoff32
```

#### Heavy-load cutoff and longer recovery

The busy DX11 test card produced repeated stalls that the game comparison
missed. In the first four eight-second passes, `load32` made 77 upload
waits and none outside moderate load. It spent 210 of 366 observations
under heavy load. Its overlay p99 was worse than standard in both pairs
(237.50 versus 178.60 ms and 180.38 versus 124.63 ms). The cutoff does
not anticipate the first sudden stall.

The follow-up `load_hold32` requires 120 fresh captures after a request
of at least 96 ms before pacing can resume. Each severe request restarts
that count. An attempted three-schedule comparison had a presentation
timeout on the last `load32` pass and is excluded. A separate mirrored
comparison completed with both adaptive schedules.

| Busy DX11 run | Target p99 | Overlay p99 | Heavy samples | Upload waits | Fresh corrections/s |
|---|---:|---:|---:|---:|---:|
| Longer recovery | 200.0 ms | 212.24 ms | 152/191 | 15 | 20.69 |
| Original recovery | 232.2 ms | 178.13 ms | 120/189 | 24 | 20.95 |
| Original recovery | 200.0 ms | 215.55 ms | 136/197 | 31 | 20.89 |
| Longer recovery | 200.0 ms | 84.95 ms | 162/212 | 0 | 23.34 |

Longer recovery cut waits from 55 to 15. One pair had worse overlay p99
and one improved. The second long-recovery pass stayed on the standard
path throughout. Both policies remain benchmark-only. Before considering
promotion, compare them with standard capture in a game that repeatedly
crosses the heavy threshold. Use longer passes with controls interleaved.

```powershell
.\.venv\Scripts\python.exe -B -m scripts.pace_dx11 --arms stall2 load32 --scene busy --seconds 8 --rounds 2 --preset 2x_320_384 --hdr on
.\.venv\Scripts\python.exe -B -m scripts.pace_dx11 --arms load_hold32 load32 --scene busy --seconds 8 --rounds 2 --preset 2x_320_384 --hdr on
```

### Controlled transitions in Clair Obscur

Use `--gpu-pulse` to add **five seconds of external GPU work** during a
live session. A separate D3D11 process copies two private 2048 × 2048
textures in batches. Only one batch can be outstanding. The number is
copies per batch, not GPU utilization. This leaves the game, camera and
graphics settings alone. The fixture opens no window and reads no game
surfaces. Focus loss stops the test. The player still uses Window WGC.

The benchmark preserves the actual start and finish on the same clock as
PresentMon. It measures up to five seconds before the pulse, its middle
portion excluding 250 ms at each edge, then up to five seconds starting
two seconds after it ends. Each phase requires a continuous half-second
of the expected capture state and at least six observations. A confirmed
cycle needs sustained non-heavy capture before and after, heavy capture
during the pulse, game FPS at least 10% lower during the pulse than both
surrounding windows, and recovery to at least 90% of the initial FPS.
Heavy capture alone does not prove the game slowed down.

Promotion requires two cycles per schedule, at least 5% more fresh
corrections/s, and no regression above 3% in game or overlay p99, worst
gaps or request age p95. Additional dropped presents, more gaps above
80 or 100 ms, queue timeouts or incomplete data disqualify a candidate.
The report retains failures so that a slow trial cannot disappear through
a retry. A passing report does not modify player settings.

```powershell
.\.venv\Scripts\python.exe -B -m scripts.pace_game --pid <game-pid> --bundle results/r12/b --seconds 21 --rounds 2 --arms stall2 load32 --gpu-pulse 32
.\.venv\Scripts\python.exe -B -m scripts.transition_report results/pace-game/<run> --seconds 21 --candidate load32
```

The first scene was often congested even before a pulse. A natural
18-second comparison stopped after a presentation timeout. A controlled
comparison used two passes per schedule in mirrored order. Only one
adaptive pass and neither standard pass met the cycle definition.
Both schedules had a presentation timeout.

A follow-up experiment (`load48`) keeps the same 32 ms upload allowance.
Under heavy load it allows a pending copy up to 48 ms instead of 36 ms
before a retained-image redraw. Completed copies and new captures still
wake the wait immediately. In a separate matched series with 48 copies
per batch and 23-second runs, a GPU completion woke 297 of 505 extended
waits. That count includes copies that would also have beaten 36 ms.
Neither schedule completed a qualifying cycle. The candidate timed out
twice and standard timed out once.

#### Lighter scene and promotion decision

In the lighter view, both schedules used 32 copies per batch, with
two 23-second passes each in forward and reverse order. Both adaptive
passes showed sustained non-heavy, heavy and non-heavy capture in the
expected windows. Game FPS moved from 27.56 to 26.62 to 27.56 in one
and 27.49 to 26.81 to 27.41 in the other. Neither met the 10% slowdown
check. Capture congestion and game frame times can diverge.

The following figures include the failed runs for diagnosis. They are
means of the two run statistics, except for the total timeout counts.
Compare within each series only.

| Series | Schedule | Game p99 | Overlay p99 | Fresh corrections/s | Request age p95 | Timeouts |
|---|---|---:|---:|---:|---:|---:|
| First scene, 32 copies | Standard | 66.29 ms | 91.22 ms | 15.96 | 161.45 ms | 1 |
| First scene, 32 copies | Adaptive | 77.22 ms | 90.89 ms | 15.78 | 172.17 ms | 1 |
| First scene, 48 copies | Standard | 72.75 ms | 120.86 ms | 14.74 | 198.14 ms | 1 |
| First scene, 48 copies | Extended deadline | 69.80 ms | 91.92 ms | 15.75 | 187.34 ms | 2 |
| Lighter scene, 32 copies | Standard | 43.65 ms | 79.84 ms | 18.16 | 163.68 ms | 0 |
| Lighter scene, 32 copies | Adaptive | 42.40 ms | 90.39 ms | 19.63 | 163.22 ms | 2 |

**Decision.** Keep the standard schedule. The adaptive candidate's
8.1% increase in fresh corrections in the lighter scene came with
13.2% longer overlay p99 and two presentation timeouts. Neither candidate
qualified for promotion. A future validation should include a repeatable
in-game route that changes rendering complexity, since offscreen copies
alone did not reliably slow the game.

The new `live_stages_ms.admission_slow` log records waits of at least
8 ms, timeouts and recovery signals, capped at 4,096 events per session.
Each entry gives its start time, duration, whether admission was checked
at upload or before capture, and whether it followed a redraw. Phase
reports count these events by wait start time when available. The three
series above predate the timing detail and have aggregate counts only.

### Earlier comparison commands

```powershell
.\.venv\Scripts\python.exe -B -m scripts.pace_game --pid <game-pid> --baseline <r11-player> --bundle results/r12/b --seconds 12 --rounds 2
.\.venv\Scripts\python.exe -B -m scripts.pace_game --pid <game-pid> --bundle results/r12/b --arms immediate single ring guarded --seconds 12 --rounds 2
.\.venv\Scripts\python.exe -B -m scripts.pace_dx11 --scene bandwidth --preset 2x_320_384 --readback-sweep --seconds 8 --rounds 2
```

The game script needs a focused game, a running PresentMon service with SDK
and the current local player. Only the baseline arm needs the r11 player
and B bundle in its installed location.
The optional `--arms` choices include `adaptive` and `dxgi`. It rejects a
changed foreground window and incomplete game traces.

## r12 candidate · December 17, 2026

The display worker requests a power sample through the window message queue.
The UI shares that sample with the meter and the thermal guard. At most one
request is outstanding. A sample older than three seconds cannot drive a
thermal decision. Hot and warm Async frames now select the thermal polling
interval directly, avoiding the repeated preset vote followed by a second
thermal vote. Explicit polling settings retain priority. The producer and
the display's optional waits now use the same lower of the two active rate
limits.

The optional `--adaptive-share-cpu` policy keeps the same bands and scratch
buffers. On an eight-thread configuration it tries two helpers plus the
caller when at least 22 of the last 24 compositions used less than 30% of
the frame period (bounded to 8–16.67 ms). One frame above 50% or two above
38% restore the third helper, with a 96-frame hold. The session log counts
reduced helper decisions. Automatic PRISM sharing stays at its previous
maximum of three helpers plus the caller.

### DirectX 11 test window

The emulated x64 test window reported its own present-return intervals on a
120 Hz desktop. These are the means of two per-run summaries, with B
320 → 384, Async, Local motion, eight threads, explicit Share CPU and a
2880 × 1800 moving synthetic card. Full-rate runs lasted seven seconds.
Half-rate runs lasted nine seconds. The last column totals both runs.

| Source | Player | Target p99 ms | Overlay gap p99 ms | Source to overlay p95 ms | CPU cores | Gaps >50 ms |
|---|---|---:|---:|---:|---:|---:|
| 120 Hz | r11 | 9.53 | 18.03 | 56.75 | 1.58 | 2 |
| 120 Hz | r12 | 9.56 | 17.86 | 57.24 | 1.71 | 0 |
| 120 Hz | r12 adaptive | 9.52 | 18.44 | 56.19 | 1.73 | 0 |
| 60 Hz | r11 | 18.05 | 26.28 | 86.31 | 1.36 | 2 |
| 60 Hz | r12 | 17.81 | 26.31 | 63.29 | 1.30 | 0 |
| 60 Hz | r12 adaptive | 17.83 | 26.64 | 64.16 | 1.36 | 0 |

The long overlay stalls disappeared in these short trials. At 120 Hz r12
used more CPU. The test application's p99 changed little. A real game and
an extended run are still needed to assess hitch frequency. The fixture
does not measure scanout. Run `scripts.pace_dx11` with `--scene busy` or
`--scene half-refresh`, `--baseline <r11-player>`, `--adaptive`,
`--preset 2x_320_384` and `--rounds 2`. Half refresh follows the display.

### Energy and emulation

The separate headless replay used the same preset at 60 Hz with a competing
x64 workload, four balanced rounds of 13 seconds per policy. Values are
medians of per-run summaries. Windows PDH measured gross rail watts.
Background graph compilation was active across the study. Treat small
differences in SoC power as inconclusive.

| Policy | x64 task p99 ms | Overlay gap p99 ms | Corrections/s | CPU cores | NPU W | SoC W |
|---|---:|---:|---:|---:|---:|---:|
| Share CPU | 6.93 | 18.63 | 52.48 | 0.87 | 4.41 | 39.22 |
| Adaptive | 6.88 | 18.38 | 59.14 | 0.84 | 4.40 | 39.22 |
| Share CPU + 250 µs | 7.00 | 18.24 | 59.89 | 0.81 | 4.41 | 38.35 |
| Share CPU + interrupt | 6.89 | 18.65 | 57.31 | 0.75 | 4.35 | 38.32 |

The stock correction rate varied from 43.65 to 59.76/s. Interrupt-only
polling raised QNN median time from 15.04 to 15.42 ms. Keep the default
polling policy and use the thermal governor's 250 µs and interrupt options
under pressure. The standalone health check limits math-library threads
by default. Its earlier parallel run interfered with a trial, which was
discarded and repeated.

```powershell
.\.venv\Scripts\python.exe -B -m scripts.pace_contention --family b --preset 2x_320_384 --seconds 13 --rounds 4 --hz 60 --arms share adaptive poll250 interrupt --near-budget --power
```

December 17, 2026. Snapdragon X2 Elite Extreme, Windows ARM64, local r10 follow-up. The aim is to reduce visible stops when frames arrive unevenly and to measure how much CPU time remains for an emulated application. A separate graph campaign targets 30 ms for full A448 and A512.

## Where a pause can enter

In Sync the image waits for inference. A 35 ms graph can supply fewer than 29 new results a second even before capture, composition and presentation. In Async the display can compose against a completed correction while the producer works on another input.

Previously a single repeated capture after movement could enter a 35 ms wait for a settling correction. This can happen between two distinct game frames. Only the adaptive window routes already avoided this wait. The unified Async path now checks outstanding work on that first repeat across capture routes. A ready correction can display immediately. If the producer is busy the display loop can accept a new capture. With no work pending the display can keep its last image. Capture timeouts still check for a late final result. Startup, recording, legacy-copy diagnostics and configuration changes have separate handling.

**Share CPU** on Tools is an independent, optional policy. The worker pool keeps the same logical bands and scratch buffers. The display thread processes band zero. Up to three helpers can claim remaining bands and the caller can finish them too. A worker delayed before taking a band cannot hold up the rest of the frame. A worker already executing must finish before the buffers can be reused. The producer's unified Async thread runs below normal priority under this policy, and the display skips the opportunistic 0.8 ms publication wait. The existing assignment returns when the switch is off. This keeps the game process, affinity, OS power plan, model, frame rate cap and display synchronization untouched.

Session logs now include `overlay_gap_p50_ms`, `overlay_gap_p95_ms`, `overlay_gap_p99_ms`, gap counts above 25 and 50 ms, and composition p95 and p99. Gaps measure successive successful overlay submissions within the measurement window. Intentional static scenes can produce long gaps. Compare the same moving scene, and measure the game's own frame times separately.

## Repeated captures on the display worker

The same source image remained current for 20 ms, with an 8 ms sleep before each synthetic capture. These are real worker loops on signed V81 with Preset A384, Async, native composition and Local Motion Compensation. A twelve-image ring moved six source pixels per update at 2880 × 1800. One pattern pans smoothly back and forth. A second uses fine high-contrast edges and a sudden wrap. Reversed runs lasted seven seconds. A test-only observer measured successive **distinct input images** reaching the worker's presentation branch after the first 500 ms. It counted an image as corrected if at least one completed output for that image had an accepted correction. The table gives medians across runs, plus aggregate counts over the measured windows. This excludes DWM, monitor presentation and the game's own rendering.

| Pattern | Timing policy | Runs | Distinct updates/s | Gap p95 / p99 ms | Images with accepted edits |
|---|---|---:|---:|---:|---:|
| Smooth | Previous | 2 | 27.54 | 58.32 / 64.50 | 358 / 358 |
| Smooth | New | 2 | 50.00 | 27.99 / 29.11 | 650 / 650 |
| Smooth | New + Share CPU | 2 | 50.00 | 22.74 / 28.04 | 650 / 650 |
| High contrast | Previous | 4 | 27.23 | 55.67 / 56.92 | 500 / 706 |
| High contrast | New | 4 | 50.00 | 27.57 / 29.51 | 415 / 1,300 |
| High contrast | New + Share CPU | 4 | 50.00 | 27.24 / 30.87 | 397 / 1,301 |

**Tradeoff.** The new path displayed nearly every incoming change on both patterns. It retained every accepted enhancement opportunity on the smooth pattern. On the high-contrast pattern, the guard often rejected an older correction to avoid applying a mismatched edit to new pixels. Even the absolute number of corrected images fell in that case. The capture loop previously held up new frames while waiting for an edit. The session-only `--settle-repeats` switch restores the earlier policy, including the prior exceptions for adaptive timing. Keep the scene-change thresholds intact. The paired measurements used separately compiled copies with only the first-repeat condition changed. The checked-in test now selects these same two policies in one binary.

A separate 24-second test changed between A384 and A448, toggled T4 at 25%, switched to Sync and back to Async, toggled CPU sharing, opened and expanded the loupe feed, then restored full-screen processing. Both lens requests received pixels. The synthetic path exercises model selection and delivery to the loupe. It cannot verify glass appearance, drag alignment, desktop capture or actual scanout. Windows was locked for this run.

## Same-shape trace review

The [corrected Dragonfly trace set](DRAGONFLY_V81_STUDY.md) identifies the stock and ten-row A544 × 328 runs by binary hash. For each Q/K normalization label, count active HVX workers over the union of that label's execution intervals. Each row pools these per-label histograms by busy duration. The path column sums the corresponding attributed dominant-path cycles. This measures work scheduled under a label, with no assumption that other workers are idle.

| Grid | Q/K sites | Path Mcycles | Mean active workers | Busy time at 1–3 workers |
|---|---|---:|---:|---:|
| A544 stock | b01–04 and b66–69 | 37.227 | 2.62 | 68.03% |
| A544 ten-row | Same | 16.968 | 5.60 | 15.44% |
| A544 stock | b05–14 and b56–65 | 31.259 | 2.85 | 69.29% |
| A544 ten-row | Same | 31.368 | 2.84 | 74.01% |
| A544 stock | b70 | 16.350 | 2.99 | 82.08% |
| A544 ten-row | b70 | 15.645 | 3.13 | 79.76% |
| A448 | b01–04 and b66–69 | 8.128 | 6.73 | 7.97% |
| A512 | Same | 10.241 | 7.16 | 9.67% |
| A448 | b05–14 and b56–65 | 6.881 | 4.01 | 19.92% |
| A512 | Same | 10.051 | 2.47 | 78.95% |

The 544-wide recovery is concentrated in the half-resolution blocks. These already average over six active workers on the two O3 grids. A512 still has relatively low occupancy in the interior. The new experiments keep the original projection, all 71 U16 blocks, 32-channel normalization axis, per-head scales, row pitch, order of padding, batch-one attention and O3 with DLBC. The half and inner experiments each split normalization into two full-width bands before rejoining the result. The exit trial instead cuts at b69 so that the full-resolution decoder runs in a separate graph. The two-stage handoff keeps its original skip.

## Working-grid alternatives

The existing fixed-grid option keeps center sampling density and reduces peripheral sampling. It changes the neural inputs, so reduced-grid timings are separate from exact graph trials. Here are the installed Preset A results from four reversed and rotated rounds on the ARM64 player. Each job ran eight warmups and 24 timed frames, with a requested 60% center in both directions and native composition at 2880 × 1800. Output hashes matched repeats of the **same** configuration. Processing includes CPU preparation and composition. Capture and monitor presentation are excluded.

| Selected | Executed grid | Protected center | QNN median / p95 ms | Processing median / p95 ms |
|---|---|---|---:|---:|
| A448 | 448 | Uniform | 36.217 / 36.617 | 39.648 / 40.299 |
| A448 | 384 | 60% × 60% | 29.239 / 29.790 | 32.260 / 33.199 |
| A448 | 320 | 60% × 60% | 21.095 / 21.626 | 23.535 / 24.887 |
| A512 | 512 | Uniform | 48.030 / 48.283 | 51.531 / 52.109 |
| A512 | 384 | 60% × 60% | 29.266 / 29.729 | 32.326 / 33.084 |
| A512 | 320 | 51% × 46% | 21.108 / 21.570 | 23.457 / 24.480 |

For a 30 ms **processing** target in Sync, select 320 in the Fovea page. For a 30 ms **inference** target, 384 preserves more peripheral detail. Neither route accelerates a full 448- or 512-wide graph. Single-pass foveation pauses in Async. See [the player guide](../QUICKSTART.md#foveated-nr-experimental).

## Preset B exit versus wide split

Following the [Dragonfly study](DRAGONFLY_V81_STUDY.md), the two-stage exit was compiled in a complete private B ladder in 911 s. It and the three-stage candidate use 15.82 MiB of cross-stage ION memory. In the completed ladders, the original, exit and wide 640 schedules reserve 28.31, 25.38 and 4.56 MiB of spill respectively. Six order-balanced rounds compared 512 → 640 in the same player, each with eight warmups and 32 timed frames. All repeated output checksums matched.

| Grid | QNN median / p95 ms | Processing median ms | Wins vs installed |
|---|---:|---:|---:|
| Installed | 35.623 / 36.444 | 40.028 | — |
| Two-stage exit | 35.840 / 36.629 | 40.034 | 1/6 |
| Three-stage wide | 35.330 / 36.138 | 39.386 | 5/6 |

Removing the third dispatch increased median time. Wide improved on stock by 0.82%, below the 1% minimum. Stop at this screen and keep stock. No new complete verification was warranted for the exit schedule.

## Full Preset A graph results

The isolated O3 screen used six order-balanced rounds per graph. Each round ran ten warmups and 32 timed calls rotating through four real player inputs. Every measured output matched the retained U16 hashes. The table uses the median of round medians and the median of round p95s. A split needs lower or equal p95, no extra reserved spill, at least 1% time saved and at least three quarters of the paired wins to advance. Isolated results alone cannot replace an installed graph.

| Grid | Schedule | Median ms | p95 ms | Spill MiB |
|---|---|---:|---:|---:|
| A448 | Retained | 35.710 | 36.154 | 7.94 |
| A448 | Fresh | 35.702 | 36.172 | 7.94 |
| A448 | Half | 35.698 | 35.997 | 7.94 |
| A448 | Inner | 35.679 | 36.012 | 9.69 |
| A448 | Exit | 35.436 | 36.012 | 6.56 |
| A512 | Retained | 47.080 | 47.443 | 14.50 |
| A512 | Fresh | 47.137 | 47.488 | 14.50 |
| A512 | Half | 47.138 | 47.435 | 14.50 |
| A512 | Inner | 47.071 | 47.561 | 14.50 |
| A512 | Exit | 46.588 | 46.964 | 7.81 |

The normalization splits gained less than 0.2%. A448 exit won six rounds against fresh but saved only 0.74%. A512 exit won six and saved 1.17% against fresh, 1.05% against retained. Direct ION edges require 8.75 MiB at 448 and 11.25 MiB at 512. Those allocations exceed the reductions in reserved spill. The first stage alone took about 30.4 ms at A448 and 39.9 ms at A512. Even eliminating the entire final stage would fall short of 30 ms at these timings.

## Concurrent x64 workload

`tests/pace_work.cpp` was compiled for AMD64 and ran on the ARM64 host. Twelve normal-priority threads execute a fixed integer workload at 120 ticks per second. A barrier ends each batch when its slowest task finishes. The simulator records each batch duration and counts misses above 8.33 ms. It has no GPU work, game code, shader compilation, streaming or input handling. These numbers cannot attribute a hitch in Returnal or Clair Obscur to emulation.

The native player concurrently ran a moving 2880 × 1800 pattern through signed QNN, Async, native composition and Local Motion Compensation. A used T4 at 25%. B ran without T4. The player used its normal below-normal display priority in both arms. Every arm ran one warm-up second followed by six measured seconds for A448 and seven for the other grids. Results are medians of two reversed rounds for A448 and four order-balanced rounds for the other grids. The x64 samples use the final seconds of each run, excluding startup. One core means one CPU second per wall second, summed across HexEn threads. This is process CPU time, independent of the NPU's utilization. A512 used 3.9 million iterations per x64 task. The other grids used 1.8 million.

| Player and target | Policy | CPU cores | Compose p95 ms | Output gap p99 ms | x64 batch p95 / p99 ms | x64 misses | Fresh/s |
|---|---|---:|---:|---:|---:|---:|---:|
| A448, 90 Hz | Standard | 0.598 | 1.79 | 13.11 | 3.26 / 4.58 | 0.083% | 25.63 |
| A448, 90 Hz | Four fixed | 0.471 | 2.70 | 14.24 | 3.79 / 4.75 | 0% | 25.97 |
| A448, 90 Hz | Share CPU | 0.536 | 2.46 | 13.75 | 3.99 / 4.42 | 0% | 25.61 |
| B384, 120 Hz | Standard | 1.187 | 1.64 | 9.02 | 3.19 / 3.53 | 0% | 107.48 |
| B384, 120 Hz | Share CPU | 0.975 | 2.57 | 9.53 | 3.26 / 4.33 | 0% | 106.84 |
| B384, 120 Hz | Polling and priority boost off | 1.047 | 1.50 | 9.08 | 3.20 / 3.66 | 0% | 104.24 |
| A512, 90 Hz | Standard | 0.694 | 2.13 | 14.12 | 6.61 / 6.91 | 0.069% | 20.26 |
| A512, 90 Hz | Share CPU | 0.584 | 2.67 | 14.21 | 6.62 / 6.88 | 0.069% | 20.25 |
| A512, 90 Hz | Share CPU with polling and priority boost off | 0.590 | 3.07 | 14.33 | 6.62 / 6.91 | 0% | 20.20 |

Share CPU reduced CPU time by roughly 10–18% in these tests. The p95 composition penalty was 0.54–0.94 ms. The x64 task timings were mixed, with no clear miss-rate improvement. Leave sharing off by default. The fixed four-worker and zero-polling alternatives remain comparison settings. All tests here are headless. A replay gap measures completion in the player loop. It excludes DWM and scanout. This fast pattern also triggered the motion guard often on A, with median suppressed counts of 204/203 for standard/shared A448 and 256.5/255.5 for A512. A fresh correction count includes only accepted corrections. Never infer smooth motion or unchanged game FPS from the number of NPU calls.

### A512 confirmation

The separate eight-round run compared 128 timed calls per arm per round against the retained A512 control. The exit trial won all eight rounds with exact outputs. Median QNN time fell from 47.160 to 46.617 ms (1.15%), while p95 **rose** from 47.779 to 47.931 ms. The existing p95 criterion stops the candidate. The production player still uses the original A512 graph. Neither grid reached 30 ms at full density. The B640 and A512 split measurements also show why a smaller reserved spill figure needs a separate accounting of registered handoff buffers.

## Replaying locally

Use the source checkout, local signed runtime, LLVM-MinGW toolchain and your own unified bundles. Run the sessions separately. The x64 and worker tests generate their own inputs. QNN studies require the private isolated controls and frame split described in the [fidelity lab](FIDELITY_LAB.md). The split tests use the retained O3 A448 and A512 schedules. Build receipts and private frame data stay under `results/`.

```powershell
$py = ".\.venv\Scripts\python.exe"
& $py -m scripts.run_universal_overlay --build-only
$player = "results/universal_hexagon_overlay/universal_hexagon_overlay.exe"

# Compare the previous and current worker and exercise the loupe and history switches.
& $py -m scripts.pace_worker --build-only
& $py -m scripts.pace_worker --rounds 4 --seconds 7
& $py -m scripts.pace_worker --pattern smooth --rounds 2 --seconds 7
& $py -m scripts.pace_worker --sequence --rounds 1 --seconds 24

# Compare CPU schedulers under an x64 workload.
& $py -m scripts.pace_contention --player $player --family a --preset 1x_448 --history --arms stock four share --rounds 2 --seconds 6
& $py -m scripts.pace_contention --player $player --family b --preset 1x_384 --hz 120 --arms stock share quiet
& $py -m scripts.pace_contention --player $player --family a --preset 1x_512 --history --near-budget --arms stock share combined
& $py -m scripts.benchmark_slot_storage $player $player --compare-sharing

# Exact and reduced-working-grid studies.
& $py -m scripts.pace_qk --jobs 3
& $py -m scripts.pace_exit "<A512-exit-build-key>"
& $py -m scripts.pace_focus --player $player

# Use a verified isolated exit folder produced by scripts.dragonfly_handoffs.
& $py -m scripts.gap_ladder b640-exit --source-dir $exitFolder
& $py -m scripts.pace_b640 --player $player
```

For the confirmation command, substitute the 20-character key printed after `Ready 288 exit`. It returns a failing status when a timing requirement fails. The B640 screen needs the [wide ladder](DRAGONFLY_V81_STUDY.md#reproducing-the-follow-up) too. The two-stage build uses the sibling `handoffs/b640/exit` directory. The direct synthetic worker benchmark now uses the same binary for both timing policies. The control uses the same setting as the session-only `--settle-repeats` switch.

On an unlocked 2880 × 1800 desktop, `scripts.pace_dx11 --scene busy --player <player>` compares the two CPU policies with a visible x64 DX11 scrolling window. Its `repeats` scene adds a run with the previous first-repeat policy. The target reports present-return intervals. Neither test hooks a game or saves screen images.

## Lock-free cooperative pool, PRISM auto-detection, and thermal SoC guard

Building directly on the cooperative `Share CPU` policy above:

1. **Lock-free cooperative band claiming (`native/returnal_fast_pool.hpp`)**: `dispatch_shared()` now claims bands with `std::atomic<int>` (`atomic_next_band_`, `atomic_unfinished_`, `atomic_active_helpers_`) instead of locking `mutex_` twice per band. On `scripts.pace_worker --family b --pattern smooth` (5 s, signed V81), lock-free `shared` lowered `overlay_gap_p95_ms` from **18.81 ms** (`current`) to **12.43 ms** (`-33.9%`) with `0` gaps > 50 ms. On `scripts.pace_contention --family b --preset 2x_320_384 --seconds 5 --rounds 2` (concurrent x64 workload under PRISM), `share` cut HexEn CPU core usage by up to **28%** (`1.073 -> 0.769` cores) and reduced x64 `task_p95` from `4.36 ms` to `3.36 ms` while sustaining **60.0–60.2 fresh corrections/s** and `overlay_gap_p99` of `12.69–13.16 ms`.
2. **Automatic Windows ARM64 PRISM detection (`native/overlay_extras.hpp`)**: `detect_pid_arch()` queries `GetProcessInformation(..., ProcessMachineTypeInfo)` (with `IsWow64Process2` fallback) cached per foreground/target PID. Verified live on Windows 11 ARM64: native ARM64 processes report `ARM64` (`TargetArch::Arm64Native`) and emulated x64 processes (`pace_work.exe`) report `PRISM x64` (`TargetArch::PrismX64`). Whenever a PRISM `x64`/`x86` game is active (unless `--no-share-cpu` is explicitly passed), HexEn automatically enables lock-free 4-participant cooperative composition, drops the Async NPU producer to `THREAD_PRIORITY_BELOW_NORMAL` with normal QoS, and skips the 0.8 ms display wait.
3. **Thermally aware Hexagon V81 & SoC pacing (`ThermalPacingGovernor`)**:
   - Enables Hexagon V81 `DUTY_CYCLE_MODE` (`dcvsEnable=1, sleepDisable=0, min=SVS2, target/max=MAX`) between Async dispatches instead of holding `PERFORMANCE_MODE` voltage floors continuously.
   - Polls live Windows PDH / HWiNFO SoC watts and rolling QNN latency creep every 2 s during active enhancement (0 polls during parked Bypass), stepping cleanly across `Cool -> Warm (60 Hz NPU ceiling, 250 us FastRPC poll, Share CPU) -> Hot (45 Hz NPU ceiling, 0 us interrupt-driven FastRPC, Share CPU)` with 3 s dwell and hysteresis. Pass `--no-thermal-guard` to disable.
4. **Guarded pan recovery & out-of-the-box Async launch defaults**: Live Async playback now defaults to `pan::Mode::Guarded` with confidence-weighted strength (`strength * aligned.weight`), and launching `HexEn.exe`, `HexEn.cmd`, or `HexEn.ps1` opens the cleaned control panel with full-screen enhancement immediately enabled in Async **Preset B `2x 320 → 384`**, **1.35× Boost**, **Local motion ON**, and **HUD Guard ON**.

## Next-Generation Frame Pacing Roadmap (Phases 1–3)

See [FRAME_PACING_ROADMAP.md](FRAME_PACING_ROADMAP.md) for the full Windows 11 / WDDM / DXGI / DirectComposition, Qualcomm Adreno X2-90 (UBWC / FlexRender / SGSR), and peer-project synthesis plus the three-phase engineering roadmap:

- **Phase 1 (Implemented, opt-in)**: Adds independently switchable `--display-qos` (MMCSS `"Games"` + `HighQoS` on `run_worker` only, `qos2`), `--present-mailbox` (`Present1(0, 0)` on DWM-composed `FLIP_DISCARD`, `mailbox2`), and `--adaptive-stall` (source-period-scaled stall threshold + `IDCompositionDevice::GetFrameStatistics` VBlank phase snap, `adapt2`, `qos_adapt2`, `phase1_2`). Across 91 total sessions (`22` lock-screen `EcoQoS` + `69` unlocked across `bandwidth`, `gpu-pulse 768`, `shader-pulse 4`, `waves`, and `half-refresh`), all three flags completed with `0` waitable admission timeouts; `qos_adapt2` and `phase1_2` improved moderate/wave contention (`gap_p95` `-3.7%`, `>50 ms` `-14%` to `-35%`, `admission_p95` `0.00 ms`), whereas `service2` retained lower worst-1% tail (`gap_p99` and `target_p99`) during heavy GPU copy/compute saturation. All three Phase 1 flags are retained as opt-in CLI controls with `r12` `service2` preserved as default, advancing Phase 2 GPU composition as the primary tail-latency fix.
- **r13** investigates correction-only display first, together with GPU passthrough, independent 320 and 384 proxy inputs and a shared HDR reconstruction shader. See the [display lab](R13_DISPLAY_LAB.md) for reproduction commands, limitations and measurements.
