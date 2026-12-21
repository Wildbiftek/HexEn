# r15 Double Clutch · The frame pipeline

**Auto now selects DX12 Overlap on eligible X2 HDR windows.**
The measurements below describe the trials that led to the [release choice](#clair-obscur-admission-and-source-starvation).
The standard player needs no lab switches.
Changing the renderer never selects a motion network, starts input collection or enables frame generation.

## Walk a frame through the panel

Press **Insert** in the enhancement player. The top row selects mode, model, grid and comparison.
Click a processing stage to open its settings. **More stages** reveals inactive steps and the guide dependency.
Use the title bar to drag. The square changes between full and compact controls. The minus button
shrinks the panel to a status pill. **Diagnostics → All controls** opens the detailed r14 controls.
Use **Pipeline** there to return.

1. Select **Async**, **Preset B**, **320 → 384**, turn on **Local motion** and use uniform sampling. Click **Neural rate → Half+**.
   The newest picture travels down the left branch. Only the lighting correction runs at reduced cadence.
   Half+ can refresh early. The cadence strip is an illustration. The counters at the bottom are observations.
2. Click **Pass 2** to inspect the grid. Pass 1 produces an intermediate edit. The final edit follows motion before joining the real picture. The shader may reject old or mismatched lighting.
3. Select **Sync → Motion → Frame generation**. This adds a midpoint between two completed frames.
   It costs latency and may skip a midpoint. The reduced neural rate stays dormant until Async is eligible again.
4. Choose **Mode → Frame generation only** and confirm to switch players on the primary display. Press **Insert**
   there for the source pair, matcher, presentation, real and generated counters, pause and return action.
   This route works without an enhancement model. Changing players starts a separate process after shutdown.
5. **System** shows the requested and active renderer. **Diagnostics** gives current power and timing data.
   Missing sensors show as unavailable. Submissions per second do not establish displayed FPS.

| Async with Half+ | Sync with frame generation |
| --- | --- |
| [![Half+ and two passes](images/r15-pipeline.png)](images/r15-pipeline.png) | [![Sync and a completed pair](images/r15-midpoint.png)](images/r15-midpoint.png) |

These are offscreen renders of the Win32 controls using synthetic telemetry and the DX11 renderer. There are no game captures.
The native panel uses a source card instead of a live thumbnail. The classic detailed controls still host
the full focus geometry, white-point, timing and inspection editors. The mockup's complete gesture,
keyboard and tooltip set and all 13 reference states have not been validated.

## Choose a rendering path

| Setting | Eligible HDR window | Other configurations |
| --- | --- | --- |
| Auto | DX12 Overlap on an eligible Hybrid window | DX11 Hybrid or CPU as eligible |
| DX11 | Explicit Hybrid control with eligible opaque output | DX11 fallback |
| DX12 | Same Overlap schedule with direct DX12 inputs and opaque DXGI presentation | DX11 Hybrid or CPU as eligible |
| Compatible | Padded CPU reconstruction via DX11 | Same |

Overlap requires stall-aware refresh, an eligible X2 driver, FP16 Window WGC, HDR, Native Async, the unified 320 × 192
then 384 × 224 pair, working capture exclusion and the two-slot opaque presenter.
Use a supported borderless window. Turn off calibrated Auto, foveation, comparisons, extra image
adjustments and recording when testing. Other grids, Sync and monitor capture use the existing renderer.
Select **DX11** to roll back. A graphics failure disables the DX12 attempt until explicitly retried.
An explicit CLI selection overrides saved renderer preferences for the launch.

### Ownership and scheduling

- [Frame policy](../native/frame_pipeline.hpp) resolves rate blockers, stage order, original-image and guide dependencies, and DX12 eligibility. The live worker and panel use the same policy types. Some capture and descriptor checks still belong to the Windows adapters.
- WGC owns the source on DX11. The worker copies the integer crop into an owned, shared FP16 texture and signals a shared fence. The [DX12 direct queue](../native/dx12_hybrid.hpp) waits on the GPU. Three slots own their allocators, descriptors, uploads, proxy readbacks and retirement fences. A busy ring can skip work. It never authorizes reuse of an unfinished slot.
- The packed 384 × 416 proxy contains both grids. The CPU polls for the newest completed proxy, prepares the two inputs and sends them to the existing Hexagon worker. Both renderers use [the same shader math](../native/hybrid_shader.hpp) and [the same edit acceptance logic](../native/live_hybrid.hpp). QNN precision and imported weights are unchanged.
- The ordinary DX12 route submits once. The split trial submits the proxy before reconstruction, signals an earlier fence and arms a wake during the existing capture wait. A new WGC image takes priority. Both original variants copy **41,472,000 bytes** per 2880 × 1800 HDR crop, about 2.49 GB/s at 60 Hz before read/write amplification. The direct trial below removes this explicit application copy.
- **Motion → Camera rotation** adds an optional horizontal FOV seed in eligible Hybrid Local motion. Off is the default. CLI accepts 50–115 degrees. [The estimator](../native/camera_alignment.hpp) compares bounded yaw and pitch against identity and translation using held-out samples, edge support and all quadrants. A passing estimate adds a source-coordinate candidate to each tile search. Ordinary matches, independent movement and rejection remain available. It never rotates the real base. This is a session setting. Per-game calibration, zoom tracking and gameplay quality qualification remain open.

## Measurements on the X2 Elite Extreme

Adreno X2-90 driver 32.0.181.0, V81 NPU driver 30.0.230.10000, 2880 × 1800 scRGB, generated x64 DX11 window,
two reversed rounds per comparison. The target clock measures return from Present. Overlay gaps measure
successful submissions. Neither is scanout. Source-age coverage was too low to infer end-to-end latency.

**Preset B under contention.** Each 15-second arm included five seconds of offscreen GPU load at 32 copies
per batch. Entries are medians of two run summaries. Power is the gross Windows PDH SoC rail.

| Renderer | Target p99 ms | Overlay p99 ms | Correction age p95 ms | Fresh/s | SoC W |
| --- | ---: | ---: | ---: | ---: | ---: |
| DX11 | 17.33 | 19.17 | 67.74 | 48.44 | 23.21 |
| DX12 | 17.97 | 18.85 | 67.76 | 48.32 | 24.87 |
| DX12 split + wake | 18.35 | 19.05 | 51.31 | 50.10 | 22.09 |

Split scheduling shortened the age of edits by roughly one refresh. Target frame tails regressed.
The base DX12 route left correction age nearly unchanged. No run exhausted the DX12 slot ring.
Power varied substantially between rounds. Retain Auto and compare against **DX11 with wake** before
attributing an improvement to the API. These short runs cannot establish sustained power or game benefit.

**Scheduling controls.** Separate 10-second trials on the same generated scene without the extra burst.

| Preset | DX11 fresh/s | DX12 fresh/s | DX11 wake fresh/s | DX12 wake fresh/s |
| --- | ---: | ---: | ---: | ---: |
| A | 18.64 | 18.59 | 18.64 | 18.48 |
| B | 50.27 | 50.11 | 55.59 | 51.47 |

A separate three-arm comparison found 18.48 fresh/s on A and 53.15 on B with DX12 split.
The DX11 wake control reached 18.74 and 52.36 respectively in that comparison.
The full panel added roughly 0.05–0.07 process CPU cores versus hidden in short B tests before caching
the GDI backing surface, fonts and grid pattern. Panel state trials used separate blocks and were
sensitive to system load. Repeat with a real game and capture displayed events before promoting anything.

### Clair Obscur · Window WGC and presentation latency

On the same X2, Clair Obscur ran in a focused 2880 × 1800 HDR window, Preset B 320 → 384,
Native Async, full neural rate, Local motion, two presentation slots. Each row gives the median
of two opposite-order runs. Timeouts are totals. PresentMon's common interval omits the first
second and last three seconds. Game submissions and displayed overlay frames had over 99% event
coverage. FPS and display delay refer to the overlay. Delay runs from Present to the Windows
display event. Neither measures photon latency. The game was covered by the opaque overlay.
Correction age, fresh rate, admission failures and gross SoC power cover the whole session.

| 13 s per run | Displayed FPS | Display gap p99 ms | Display delay p95 ms | Correction age p95 ms | Fresh/s | Timeouts |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| DX11 | 21.48 | 137.62 | 93.46 | 146.12 | 15.60 | 0 |
| DX12 | 24.00 | 112.77 | 113.05 | 139.07 | 17.10 | 2 |
| DX12 split | 21.27 | 150.27 | 125.76 | 141.81 | 12.49 | 2 |

Both split runs delivered fewer fresh corrections than either ordinary DX12 run. All four
100 ms admission timeouts recovered, two during startup. An earlier exploratory DX12 trial
also timed out. The comparison now keeps these failures in the data. The tuning screen
rejects them. Auto still used DX11 during this earlier test.

**Direct capture trial.** A separate 14 s × two reversed rounds ran with a new build.
Compare only within each table. The gameplay load moved between the two experiments.

| DX12 input | Displayed FPS | Display gap p99 ms | Display delay p95 ms | Correction age p95 ms | Fresh/s | SoC W | Timeouts |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Shared crop | 21.67 | 137.79 | 98.13 | 146.36 | 16.45 | 48.43 | 2 |
| Direct | 21.63 | 133.48 | 91.77 | 143.78 | 16.35 | 49.60 | 0 |

Direct processed 614 frames with zero full-frame input copies. The control copied 24.63 GB
over 594 frames. This is a count of logical payload bytes. Windows capture, the graphics
driver and display composition can move additional data. The trial changes the capture
device and queue as well as the copy. Two short sessions cannot establish an energy saving
or rule out stutters. Keep this option in the lab.

The [interop probe](../native/wgc_interop_probe.cpp) captures only its own generated window.
Both native shared-handle import and 11On12 checkout worked on this driver. The trial
uses [UnwrapUnderlyingResource](https://learn.microsoft.com/en-us/windows/win32/api/d3d11on12/nf-d3d11on12-id3d11on12device2-unwrapunderlyingresource)
on the same direct queue. Only a retired slot can receive new descriptors. The shader
applies the client offset to both the proxy and full image. A scoped lease calls
[ReturnUnderlyingResource](https://learn.microsoft.com/en-us/windows/win32/api/d3d11on12/nf-d3d11on12-id3d11on12device2-returnunderlyingresource)
with the last submitted fence, even if a split stops after the proxy. It releases the
resource before [returning the WGC frame](https://learn.microsoft.com/en-us/windows/apps/develop/media-authoring-processing/screen-capture#process-capture-frames).
No three full-size interop textures are allocated on this route. The packed proxy readback
and QNN input preparation remain. In the final build, 25 direct replays matched the copied
FP16 output and proxy byte for byte, including nonzero crop offsets. Game trials preceded
the offset and one-slot extensions.

**Severe contention screen.** The final build ran ten 15-second generated-window trials,
two reversed rounds with a five-second, 32-copy GPU pulse per run. These runs were much
slower and more variable than the initial synthetic screen. The background workload was
uncontrolled. Treat these as a stress test and compare only within this block.

| Renderer | Overlay FPS | Overlay gap p99 ms | Delay p95 ms | Fresh/s | Timeouts |
| --- | ---: | ---: | ---: | ---: | ---: |
| DX11 | 21.36 | 271.32 | 167.76 | 15.69 | 5 |
| DX12 | 23.43 | 266.92 | 164.05 | 14.64 | 7 |
| Direct | 21.97 | 283.84 | 196.55 | 14.94 | 17 |
| Direct, one slot | 20.04 | 254.40 | 205.37 | 12.99 | 7 |
| Direct, earlier wake | 22.88 | 308.84 | 174.77 | 15.25 | 6 |

Every arm hit a presentation timeout. One slot reduced long display gaps at the cost of
freshness. Waking on proxy completion improved the direct path's delay and timeout count,
but its p99 gap grew. PresentMon lost continuous source histories in eight trials.
The overlay series remained available. The report keeps the generated target's own return
clock separate. No schedule qualifies for automatic use.

### Where the GPU time went

The [queue trace](../native/dx12_queue_trace.hpp) records checkout, DX12 submission,
four GPU timestamps and the call to Present. It reads back only retired slots, without a
per-frame CPU wait. The direct queue's 19.2 MHz timestamps are
[calibrated to QPC](https://learn.microsoft.com/en-us/windows/win32/direct3d12/timing).
The shared-crop path also observes the existing capture fence on a separate CPU thread.
The witness includes its wake latency, so it gives an upper bound on when the fence
signaled. Work before this observation can include producer readiness, GPU scheduling,
the copy and fence delivery. The DX11 duration query often reported only a few microseconds.
It cannot establish the cost of moving the full crop. Direct 11On12 checkout has no
independent capture fence. Its first marker includes both upstream waits and queueing.

The [analyzer](../scripts/dx12_residence.py) matches each Present once, excludes the first
second and last three seconds, and checks marker order and coverage. It counts a slow
presentation when the Windows display event trails Present by more than 80 ms. These are
individual delays, distinct from the interval between two displayed frames. Elapsed time
between GPU timestamps can include preemption. It does not measure shader occupancy.

**Clair Obscur, two reversed rounds of 13 seconds.** Same Preset B, HDR and Local motion
setup as above. One interrupted launch was discarded and repeated. All 885 steady
submissions matched. In the copied path, p95 checkout to capture-fence observation
was 80.67 and 80.74 ms. Among the 71 slow presentations, the interval before the fence
witness dominated 59, the remaining wait before the first GPU marker dominated two,
the GPU span dominated nine and the interval after it dominated one. On direct capture,
51 of 56 slow presentations were dominated by the wait before the first GPU marker.
Median proxy and reconstruction spans were about 0.4 and 1.2 ms, respectively.
Some outliers still stalled inside the command list.

**Queue priority experiment.** Eight 12-second sessions, reversed in round two.
Windows accepted [HIGH](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/ne-d3d12-d3d12_command_queue_priority)
on this adapter. The timed player verifies the queue descriptor. With a shared crop
only the DX12 renderer changes priority. Direct capture shares the trial queue with
11On12. No system settings, game process priorities or real-time queues are changed.

| Path | Queue | Game submit p99 ms | Overlay FPS | Submit to GPU p95 ms | Display delay p95 ms | Fresh/s | Timeouts |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Shared crop | Normal | 82.03 | 21.88 | 84.99 | 101.82 | 16.33 | 1 |
| Shared crop | High | 80.59 | 23.01 | 85.12 | 101.17 | 16.54 | 1 |
| Direct | Normal | 72.54 | 22.93 | 82.16 | 89.22 | 16.74 | 1 |
| Direct | High | 71.12 | 25.00 | 74.90 | 88.93 | 16.84 | 3 |

These are medians of two run statistics and total timeouts. All 1,500 steady submissions
matched. The direct FPS advantage reversed between rounds. Higher priority barely changed
display delay and increased direct timeouts. Keep normal priority. Across the two
game studies, the largest interval on 334 of 382 slow presentations preceded the first
GPU marker. The remaining 45 were dominated by the GPU span and three by the interval
after it. These tests did not identify a specific driver or scheduler fault.

**Capture pool follow-up.** The game lost focus after the priority comparison. The
following tests used the generated window with the same 32-copy pulse, two 15-second
rounds per arm, and variable background load. The first direct trial was especially
fast, so these numbers are a screening result. Each row used the two-slot presenter.
Pool depth here controls the number of WGC capture surfaces.

| Direct capture | Submit to GPU p95 ms | Overlay FPS | Display gap p99 ms | Fresh/s | Timeouts |
| --- | ---: | ---: | ---: | ---: | ---: |
| Two buffers | 116.15 | 27.99 | 287.75 | 17.84 | 10 |
| One buffer | 162.36 | 25.05 | 271.08 | 12.65 | 15 |
| One buffer, earlier wake | 158.53 | 23.19 | 325.04 | 14.93 | 8 |
| Two buffers, high priority, earlier wake | 173.09 | 21.00 | 379.43 | 12.26 | 7 |

Keep the two-buffer control. Repeat each candidate without tracing before selecting defaults.

**Source-independent queue marker.** The optional dispatch probe sends one additional
timestamp-only list to the same DX12 queue before checkout of the current surface.
It references no input texture. It can still wait for earlier frames or for GPU scheduling.
The analyzer measures the part of that delay still outstanding at normal render submission.
It attributes the rest of the wait to the interval from the later of submission and
marker execution to the first render marker. That interval can include both source
readiness and another scheduling gap. The added list and signal can change queueing.
Use this control separately from ordinary timing and avoid interpreting it as a direct
measurement of hardware dispatch or draw cost.

The separate generated-window study matched 1,247 submissions in four runs.
Among 176 display delays over 80 ms, the source-independent marker still had
over 40 ms to wait at render submission in 152 cases. In 164 cases it accounted
for more than half of the pre-render wait. This occurred with both capture paths.
Background load varied sharply, including outside the pulse. These counts support
investigating prior GPU work and scheduling before spending more effort on the
texture copy.

### Contention and submission timing

Four 13-second Clair Obscur runs at 2880 × 1800 HDR matched 850 submissions
to Windows display events. The [analyzer](../scripts/dx12_residence.py) orders
retired slots by Present time. It requires adjacent matched presentations to
separate waiting for the preceding list to start, overlap with its GPU span,
and waiting after it ends. The independent marker needs no current capture.
For a stricter cross-check, start the remaining interval at the **latest** of
current submission, the previous render's last GPU marker and its
[PresentMon render completion](https://github.com/GameTechDev/PresentMon/blob/main/IntelPresentMon/CommonUtilities/mc/FrameMetricsMemberMap.h).
Intersect that interval with the union of the game's outstanding Present-to-render-complete
intervals so overlapping game frames count once.

| Capture | Display delay >80 ms with adjacent records | Previous HexEn GPU span overlapped >40 ms | Independent marker still waited >40 ms after prior render completion | Of those, game render pending >40 ms |
|---|---:|---:|---:|---:|
| DX12 crop copy | 96 | 15 | 40 | 40 |
| Direct | 69 | 2 | 57 | 57 |

One additional slow direct presentation lacked an adjacent match. In both direct
runs the median render span was about 1.56 ms. All 57 long residual waits began
with the previous list already finished before the independent probe. This points
to contention outside the measured HexEn shader work. A pending game render does
not establish who owned the GPU. Driver scheduling, composition, other work on the
shared queue and preemption can contribute. No engine utilization is inferred.

In the direct runs, median probe delay was 7.55 and 1.34 ms when submitted
0.25–2.5 ms after the prior end marker. At 2.5–9 ms it rose to 36.34 and
38.55 ms. The [experimental scheduler](../native/submission_window.hpp) tests
whether acting on this correlation helps. It reads a single calibrated end stamp
only after the retirement fence passes. A pending frame at least 20 ms old or
a completed submission taking at least 24 ms arms the policy. Six cool observations
or a 100 ms discontinuity clear it. A pending fence always takes the ordinary path.

- **Rush** submits the proxy separately if the preceding render finished less than
  2.5 ms ago. Reconstruction follows in the same frame.
- **Paced** requests a delay of at most 6 ms in the 2.5–9 ms window, before draining
  WGC. It clips the request to a 50 ms submission gap. Windows can wake late.
  The delay comes before Present and is excluded from Present-to-display latency.

Direct capture, normal priority, two reversed rounds per series, separate dispatch
probe disabled. Values are medians of the per-run statistics. Timeouts are totals.

| Seconds per run | Schedule | Game submission p99 ms | Displayed FPS | Display gap p99 ms | Present to display p95 ms | Fresh/s | Timeouts |
|---|---|---:|---:|---:|---:|---:|---:|
| 14 | Ordinary | 65.09 | 23.18 | 121.51 | 88.88 | 17.53 | 1 |
| 14 | Paced | 67.06 | 23.50 | 121.15 | 86.01 | 17.02 | 0 |
| 14 | Rush | 70.63 | 25.09 | 121.31 | 85.41 | 17.37 | 0 |
| 26 | Ordinary | — | 24.43 | 125.28 | 89.61 | 17.47 | 2 |
| 26 | Rush | — | 24.26 | 125.13 | 87.67 | 17.23 | 0 |
| 13 | Ordinary | 50.31 | 25.06 | 121.10 | 81.47 | 17.78 | 1 |
| 13 | Rush | 67.86 | 22.94 | 125.26 | 88.64 | 16.18 | 1 |

The longer series covered only 48–56% of the game history. Its overlay coverage
exceeded 99%. Keep those observations separate. Paced delayed 192 of 656 checks,
averaging 4.14 ms per delay, including 53 timer misses. Rush split 99 of 697 checks
in the first series. Neither consistently improved delivery or fresh corrections.
**Keep both lab-only.**

### Preparing proxies before capture

**Where the work moved.** The original wake processes a completed GPU proxy
while waiting for WGC. The new Prime trial also races the proxy fence against
DXGI presentation admission **before** taking a surface. A free slot wins a tie.
One proxy can use the remaining wait budget. The capture thread rechecks the
generation, family, preset and fence before reading the two FP16 grids. It then
converts them to RGB and hands them to the inference worker. This can overlap
preparation of a previous image with waiting for a new one.

The Stage trial makes the same preparation but holds the pair in
[capture-thread scratch buffers](../native/submission_window.hpp). At the normal
handoff it swaps those buffers under the worker lock only if the most recent
proxy stamp still matches. A newer pair takes priority. The alignment grids stay
intact. No trial changes the neural graphs or the two-frame queue depth.

**Measurement.** The control and candidates all use the same CPU clocks without
adding GPU queries. The start is the last stable Window WGC arrival notification
before draining the pool. The end is the Windows display event for the matching
overlay Present. This includes time awaiting admission after a notification.
WGC notifications have no frame ID, so this is an availability estimate. The
[report](../scripts/renderer_report.py) excludes a repeated notification or one
that races the drain and reports the exact acquisition-to-display interval
separately. Neither measures input-to-photon latency. The first second and last
three seconds are excluded from the display comparison. Fresh corrections and
admission timeouts come from whole sessions.

**Clair Obscur, 2880 × 1800 HDR, B 320 → 384, direct DX12.** Each group reverses
order in alternate rounds. Compare within a group. Statistics are medians of
per-run values, with total timeouts. Ready p95 and p99 run from notification to
display. CPU p50 runs from acquisition through the call site just before Present.

| Runs per arm | Schedule | Ready p95 ms | Ready p99 ms | CPU p50 ms | Game submission p99 ms | Displayed FPS | Fresh/s | Timeouts |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| 2 × 13 s | Control | 85.82 | 115.23 | 1.052 | 59.37 | 26.49 | 17.52 | 0 |
| 2 × 13 s | WGC wake | 87.83 | 103.20 | 0.911 | 60.09 | 23.49 | 14.54 | 0 |
| 2 × 13 s | Prime | 86.24 | 102.19 | 0.873 | 64.21 | 24.68 | 13.70 | 1 |
| 2 × 12 s | Prime | 90.20 | 125.39 | 0.859 | 68.24 | 23.00 | 12.49 | 0 |
| 2 × 12 s | Control | 82.28 | 131.40 | 1.039 | 57.95 | 24.84 | 17.34 | 2 |
| 4 × 11 s | Stage | 90.44 | 135.93 | 0.990 | 72.06 | 25.05 | 16.93 | 2 |
| 4 × 11 s | Control | 86.19 | 119.68 | 0.993 | 64.41 | 24.02 | 16.98 | 2 |

Prime prepared 316 pairs during admission and submitted 301 of them early.
It saved about 0.18 ms on the median capture-thread path but consistently
lost fresh corrections. Stage reused 640 of 886 prepared pairs, restored fresh
delivery near control and increased median displayed FPS in its group. It also
raised p95 latency, game submission p99 and gross SoC power (46.12 vs 45.40 W).
**Keep the normal handoff.** The short tests do not establish a sustained power gain.

Across all 18 runs the report matched **3,521** displayed presentations.
Of the 494 taking over 80 ms, 474 spent at least 90% of the interval after
Present began. In 488 cases Windows reported more than 40 ms between Present
return and render completion. Only two spent over 40 ms after both completed.
These intervals can include queued work and preemption.

### DX12 passthrough and queue isolation

The public [Windows Graphics Capture frame pool](https://learn.microsoft.com/en-us/uwp/api/windows.graphics.capture?view=winrt-28000)
exposes D3D11 textures. The direct trial borrows the underlying resource through
11On12. Rendering and the [composition swap chain](https://learn.microsoft.com/en-us/windows/win32/api/dxgi1_2/nf-dxgi1_2-idxgifactory2-createswapchainforcomposition)
use a native D3D12 direct queue. The new isolated trial keeps 11On12 on its original
normal-priority queue and creates a second direct queue on the same device for
rendering and presentation. Checkout places dependencies on that consuming queue.
The lease returns its retirement fence before releasing the WGC frame. Separate
queues do not imply separate physical engines.

Three timed controls share the full player's Window WGC capture, cropped source,
opaque FP16 chain, two-slot admission, Present interval 1 and capture clocks.
The player initializes the same bundle. All controls require **zero measured NPU
calls**, no correction offers and no refinements. Only the final graphics work varies.

| Control | Work in the DX12 list |
|---|---|
| Blit | One direct crop copy from the borrowed texture to the back buffer. No shader or proxy. |
| Draw | One unenhanced fullscreen draw. No proxy. |
| Proxy | Generate the compact pair, copy it to readback and draw the unenhanced image. No CPU mapping. |

Generated HDR replay verified exact output bytes on both queue layouts for all
three controls, including odd sizes and nonzero crop offsets. The original 25-frame
enhancement replay also matched the copied path on both layouts.

**Clair Obscur, 2880 × 1800 HDR.** The preliminary four-way screen lost focus in its
second round. The table uses a separate, complete eight-run comparison, two 10-second
runs per configuration in reversed order. Latency starts at the last stable capture
notification. Times are medians of per-run values. Counts cover the matched display
window. All 987 blits in the full sessions ran with zero NPU calls.

| Work | Queues | Game submission p99 ms | Displayed FPS | Ready p95 ms | Ready p99 ms | Fresh/s | Over 80 ms |
|---|---|---:|---:|---:|---:|---:|---:|
| Blit | Shared | 71.22 | 25.26 | 81.68 | 90.47 | — | 29/309 |
| Blit | Separate | 65.67 | 26.05 | 77.11 | 87.96 | — | 25/319 |
| Full | Shared | 63.15 | 23.99 | 90.53 | 114.96 | 16.42 | 43/293 |
| Full | Separate | 68.39 | 24.87 | 86.07 | 109.69 | 17.31 | 38/303 |

**What the timestamps establish.** Among 1,224 matched frames, all 135 taking
over 80 ms spanned at least two reported game render completions between the
overlay's Present and its render completion. In 134 cases a later game Present
also finished rendering first. In 131, HexEn finished within 3 ms of the last
game render. This held even on the blit path, which spent only 0.28–0.29 ms
between acquisition and Present at the median. The slow tail survives removing
both neural inference and all shader draws.

As a cross-check, the earlier independent marker had **no dependency on the
current source image**. In 62 of 70 direct frames with Present-to-display delay
above 80 ms it ran within 3 ms after a later game Present finished rendering.
Median probe delays were 76.46 and 76.89 ms, followed by GPU spans around 1.56 ms.
The first render marker generally followed the independent marker within 0.02 ms
on those slow frames. This is a different latency start point and a different
run set. Present order cannot tell us when a game first queued its GPU commands.
Neither timing source distinguishes a driver dependency from a scheduling decision.

**Keep queue isolation experimental.** With full enhancement it lowered median
ready p95 and removed one admission timeout in this small comparison. Its FPS
advantage reversed in the second round and game submission p99 regressed overall.
There was no clear power win (45.72 W shared, 45.66 W separate, gross SoC).

**Generated DX11 contention check.** Two 15-second runs per arm, reversed
order, half-refresh fixture and a five-second pulse of 32 copies per batch.
With the independent dispatch probe, ready p95 was 127.47 ms shared,
98.76 ms separate and 111.24 ms with only the separate render queue at HIGH.
The fixture's source event order was unreliable, so these figures use the
overlay's display events only. The HIGH comparison was synthetic only.
Without the probe, separate queues improved displayed FPS from 30.65 to 32.62
and ready p95 from 100.84 to 98.86 ms, but timeouts rose from 5 to 10 and
ready p99 rose from 159.94 to 161.21 ms. Keep the two series separate.

### Synthetic GPU packet ordering

The generated x64 DX11 card runs at half refresh, 2880 × 1800 HDR, with
Async B 320 → 384. A separate process issues a five-second burst of dependent
2048² copies in batches of 512, with one batch outstanding at a time. Shorter
batches of 96 barely moved the p95 display latency above 15 ms in this session.
The fixture isolates a mechanism. It cannot identify the owner of the delay
in Clair Obscur or reconstruct that game's command stream.

Four 15-second runs alternated shared and isolated direct queues. A temporary
GPU-only collector joined DxgKrnl QueuePacket Start (178), DMA Start (175),
DMA Stop (176) and QueuePacket Stop (180) by process, context alias and sequence.
It followed resumed packets across preemptions. We bracketed a source-independent
marker on the CPU and used the calibrated GPU timestamp inside its DMA interval.
There were zero lost trace events. Of 773 markers submitted under pressure,
770 matched uniquely. Of 426 markers delayed at least 20 ms, 425 matched.

* An older pressure packet was outstanding at enqueue for **414/425**.
  Only two saw a later pressure packet dispatched ahead of them. No later
  test-card packet dispatched ahead among the matched DMA packets.
* Median enqueue to first DMA Start was **0.054 ms**, p95 **28.06 ms**.
  First DMA Start to the actual marker took **26.80 ms** median, **37.93 ms** p95.
  The latter interval was longer in 318/425. It includes preemption and
  device-side waiting. DMA Start does not mean that a shader has begun running.
* One presentation slot raised display p95 from 40.03 to 73.17 ms in a separate
  uninstrumented comparison. Present interval zero reduced displayed FPS from
  42.77 to 40.18. Raising just the timed player's WDDM process class by one step
  helped in the first order and lost that advantage on reversal, with one timeout.

### Compute proxy and window flip

The independent queue test submits a 64 KiB transfer to each queue with rotating
submission order. CPU fence observations include notification and wake time.
During the copy burst, p95 was **26.23 ms direct, 1.77 ms compute, 26.03 ms copy**
(261 triplets). During a DX11 shader burst the same figures were 26.61, 27.30
and 26.56 ms (280 triplets). The availability of compute depends on the workload.

The new trial checks out WGC onto a compute queue and runs the existing precision
matched 384 × 416 proxy function in 8 × 8 groups. A dedicated fence releases
readback to the CPU and Hexagon. The direct queue waits on that fence before
reading the proxy and original, and retires cancelled work before reusing a slot.
The CPU never waits on a second render fence to read the proxy. Generated HDR
replay matched every proxy byte and final FP16 pixel for all 25 enhanced frames,
including nonzero crop offsets. The window flip trial binds the same three-buffer
opaque FP16 chain directly to the overlay HWND instead of a composition visual.

Each group below used the same build and two runs per arm in reversed order,
without packet tracing. Figures are medians of run statistics. Displayed FPS
and display gaps use the steady window. Correction age and gross PDH SoC power
use the whole session. Pulse rate counts displayed frames by their Present time
within the load window, including those displayed after pressure ended.

| Group / route | Displayed FPS | Pulse rate | Display gap p99 ms | Correction age p95 ms | Ready to display p95 ms | SoC W |
|---|---:|---:|---:|---:|---:|---:|
| 1 / direct | 41.78 | 28.65 | 79.43 | 92.16 | 47.94 | 26.75 |
| 1 / split direct | 48.60 | 37.73 | 50.55 | 80.13 | 47.66 | 28.17 |
| 1 / compute | 47.25 | 36.61 | 50.54 | 57.75 | 47.40 | 29.98 |
| 2 / direct | 41.38 | 27.96 | 87.21 | 86.56 | 44.16 | 26.90 |
| 2 / HWND flip | 41.84 | 28.83 | 83.35 | 89.05 | 47.76 | 26.72 |
| 2 / compute | 47.90 | 37.89 | 50.51 | 55.13 | 44.27 | 27.14 |

All twelve runs had zero admission timeouts. The pressure source completed
20.78–20.99 batches/s across arm medians. The test card's own Present-return p99
stayed around 42 ms. Compute reduced missed displays and correction age in both
orders in both groups. Capture notification to display still took about as long.
The two power comparisons disagree on the size of the cost. Keep these routes
in the lab pending live game and sustained power validation.

Across the four direct runs and four compute runs above, medians were
41.37 → 47.63 displayed FPS, 83.59 → 50.53 ms p99 display gaps and
89.97 → 57.13 ms p95 correction age. The generated card's own rate was
52.33 → 51.90 FPS. Gross SoC power was 26.90 → 28.07 W. The control with
an occluded overlay and an earlier incomplete series with a DX11 fallback
are excluded. The renderer check rejects a missing or mixed DX12 path.

**Producer granularity.** Repeating the pair with a DX11 Flush every 16 copies,
still 512 dependent copies and one final wait, yielded 43.83 → 49.39 displayed
FPS, 91.69 → 58.89 ms correction age p95 and 44.41 → 47.78 ms capture-ready
p95. Both workloads sustained about 21 batches/s. More frequent Flush calls
did not remove the delay. They do not guarantee a specific driver packet size.

**Shader pressure cross-check.** With four compute dispatches per DX11 batch
and the same reversed design, direct, split direct and compute displayed
39.00, 47.62 and 45.31 FPS. Display gap p99 was 91.90, 61.27 and 66.95 ms.
The card's p99 stayed near 50 ms. Compute improved correction age p95 from
92.77 to 85.07 ms but recorded one admission timeout and a 101.89 ms pulse
ready-to-display p99 versus 82.07 ms direct. Split direct recorded no timeouts,
with 89.19 ms correction age p95 and 94.02 ms pulse ready-to-display p99.
An improvement in cadence does not guarantee an improvement in the oldest frames.

### Clair Obscur and adaptive proxy scheduling

The first two sessions used a moving 2880 × 1800 HDR window, opaque DX12, direct WGC
checkout and Async B 320 → 384. Each compares three schedules twice in
reverse order. The first used 13 seconds per run, the second 11 seconds.
The table shows medians of run statistics and total admission timeouts.
The game column measures intervals between the game's Present calls.
The overlay gap uses displayed frames. Age tracks the correction used by
the player. Ready measures stable WGC notification to display. All timings
are in milliseconds. The game and overlay are separate streams.

| Session / proxy | Game p99 | Displayed FPS | Gap p99 | Age p95 | Fresh/s | Ready p95 | SoC W | Timeouts |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| 1 / combined graphics | 72.26 | 25.02 | 116.95 | 133.26 | 17.73 | 86.36 | 47.08 | 1 |
| 1 / split graphics | 65.65 | 25.50 | 108.61 | 129.86 | 14.95 | 85.19 | 47.71 | 0 |
| 1 / async compute | 62.10 | 24.98 | 108.61 | 88.97 | 19.01 | 83.86 | 47.70 | 0 |
| 2 / split graphics | 54.66 | 25.19 | 108.51 | 125.95 | 14.29 | 86.18 | 47.36 | 2 |
| 2 / async compute | 80.98 | 23.02 | 137.78 | 73.70 | 19.30 | 89.67 | 46.82 | 1 |
| 2 / adaptive | 58.16 | 25.76 | 115.22 | 106.83 | 18.00 | 82.35 | 48.54 | 0 |

Compute consistently delivered fresher corrections. Its game p99 advantage
reversed between sessions. Adaptive used compute for 407 of 561 frames
and accepted one of two trials in each run. It had the highest gross
power in session 2. The two adaptive runs displayed 23.58 and 27.94 FPS.
The small median FPS differences are within that variation. Compare within
each session and keep Auto unchanged.

**Decision rule.** Start with split graphics. Measure time from checkout
to the first CPU observation of a usable proxy, including wake delay.
Over 12 observations, require at least four waits of 10 ms and an average
of 8 ms before trying compute. Keep compute only if it saves at least
3 ms and 20%, while the mean submission interval stays within 15% plus
1 ms of the graphics window. Rejecting a trial skips 36 observations
before building a new baseline. Two quiet or losing windows return to
graphics. A long pause resets the decision. The selector adds no sleep,
blocking fence wait, GPU marker, model reload or swap-chain rebuild.

The slot records its producer and fence before WGC checkout. Readback
compares only that timeline and drops superseded results. Final rendering
always uses the direct queue. Startup can use split graphics if compute
creation fails. Benchmarks reject that fallback. Alternating the queues
on every frame matched the fixed path in the generated FP16 replay.

The first trial was rejected in both live runs. Those counters could not
distinguish a cadence veto from a small improvement. A subsequent build
records both first-window means, rejection reasons and timeout exits in
`hybrid.balance`. It also returns to graphics on a new admission timeout
during compute. The live adaptive runs had no such timeouts.

**Final build, same game.** Two ten-second runs per schedule reversed the order
again. The first adaptive run reduced mean proxy wait from 28.87 to 16.24 ms
in its first trial. The submission interval grew from 33.54 to 42.23 ms,
exceeding the 39.57 ms guard, so graphics resumed until a second trial passed.
The second run accepted compute on its first trial. It reduced mean wait
from 36.12 to 13.77 ms while the interval stayed within the guard.
Overall, compute prepared 382 of 473 inputs across the two adaptive runs.

| Schedule | Game p99 | Displayed FPS | Gap p99 | Age p95 | Fresh/s | Ready p95 | Ready p99 | SoC W | Timeouts |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| Split graphics | 76.79 | 22.46 | 125.14 | 140.54 | 12.66 | 90.22 | 94.59 | 46.68 | 0 |
| Adaptive | 54.61 | 23.26 | 125.29 | 97.90 | 16.64 | 83.86 | 106.33 | 46.90 | 0 |

Both orders favored adaptive for correction freshness and game submission
interval p99. The overlay's p99 display gap barely changed and ready p99 rose.
This short comparison supports further trials, not a change to Auto.

**Additional stress with the game in the background.** The synthetic window
was the capture source. The game remained open, unlike the earlier isolated
queue study. Each row summarizes two reversed 15-second runs with a five-second
load burst. Compare only within the same workload. Background GPU demand was
not controlled. In particular, the two adaptive shader runs displayed 36.30
and 23.85 FPS.

| Burst / schedule | Displayed FPS | Display gap p99 ms | Age p95 ms | Ready p95 ms | SoC W | Timeouts |
|---|---:|---:|---:|---:|---:|---:|
| 512 copies / split graphics | 27.48 | 166.67 | 120.07 | 119.78 | 51.33 | 6 |
| 512 copies / adaptive | 31.05 | 175.00 | 93.36 | 106.35 | 51.85 | 2 |
| 4 dispatches / split graphics | 20.76 | 262.49 | 115.40 | 182.22 | 53.43 | 8 |
| 4 dispatches / adaptive | 30.07 | 198.69 | 96.98 | 135.15 | 54.75 | 10 |

The timeout guard switched back to graphics twice during the copy runs and
five times during the shader runs. It cannot cancel an outstanding presentation.
Keep the fixed modes for comparison. Check the cost of repeatedly re-entering
compute after a timeout before considering wider use.

Run a timed source-build trial from the repository root.

```powershell
& .\.venv\Scripts\python.exe -B -m scripts.run_universal_overlay --title "Clair Obscur" --async --native --local-motion --preset 2x_320_384 --no-auto-preset --no-prefs --presentation dx12 --dx12-adaptive --session-seconds 60 --session-log results/adaptive-session.json
```

The corresponding benchmark arms are `dx12-direct-clock`,
`dx12-direct-clock-split`, `dx12-direct-clock-compute` and
`dx12-direct-clock-adaptive`. Use `--display-events --measure-energy` on
the same scene and check `scripts.renderer_report`. Adaptive uses CPU
observations and cannot share the single-queue timestamp probe.

### Predictive admission and sustained power

Use `--dx12-backoff` or `--dx12-predict` in place of `--dx12-adaptive` in the timed
command above. Both use the same direct HDR window and leave Auto and saved
preferences unchanged. The synthetic arms end in `-backoff` and `-predict`.

* Backoff returns to split graphics on a timeout. A second timeout within
  three seconds raises the hold from 36 to 72 valid proxy observations.
  The third and later timeouts in the cluster reset it to 144. The hold
  expires after five seconds from the last timeout even on a slow source.
  Each change invalidates proxy observations from the old decision.
* Predict adds a forecast of the next slot wait. Each observation contributes
  one quarter of the estimate, capped at 48 ms before weighting. At 8 ms or
  above, a completed proxy may start inference during the existing wait.
  A free slot wins a tie. Old predictions expire after 250 ms.
* The [DXGI latency handle](https://learn.microsoft.com/en-us/windows/win32/api/dxgi1_3/nf-dxgi1_3-idxgiswapchain2-getframelatencywaitableobject)
  grants admission, including for the first frame. Predict checks once on
  chain creation and releases a captured frame if the slot is busy. During
  normal operation it waits before capture. At 100 ms it withholds submission,
  checks for cancellation and waits on the same event in bounded intervals.
  Repeated intervals can represent one long stall. The older modes resume
  with nonblocking polls, so raw timeout counts alone cannot rank policies.

Run the native player's `--check-admission` to test four missing permits and
one recovery with an auto-reset event. This exercises real Windows waits
without a game or a GPU. It does not measure driver performance.

**Synthetic comparison.** The X2 Extreme ran 2880 × 1800 HDR with Preset B
320 → 384 Async and Local Motion. Each arm ran twice in reverse order. With
a five-second burst of 512 dependent copies per batch the adaptive and
predictive runs displayed 59.61 and 59.37 FPS. With four independent shader
dispatches per batch they displayed 58.78 and 57.96 FPS. Neither series
timed out. Across the four predictive runs, only 30 of 181 forecasts of
a long slot wait met the 8 ms threshold. This workload rarely benefits
from preparing the proxy earlier.

The heavier test combined the moving `waves` scene and five seconds of
16-dispatch batches. One adaptive run timed out once. **94 of 94 submission
gaps of at least 100 ms** spent at least 90% of the gap before the next
recorded WGC notification. In 89 cases a single interval between source
Present calls covered at least 90% of that wait. The source timestamps
were sorted on a single process and chain. This correlation cannot
identify which GPU client owned the queue or distinguish every dropped
capture. A faster slot decision cannot supply a missing source image.

| Waves, 19 s runs | Displayed FPS | Display gap p99 (ms) | Ready to display p95 (ms) | Fresh/s | SoC W |
| --- | ---: | ---: | ---: | ---: | ---: |
| Adaptive | 47.46 | 270.85 | 29.68 | 29.88 | 35.23 |
| Backoff | 44.26 | 329.17 | 24.53 | 29.44 | 33.76 |
| Predict | 42.60 | 370.86 | 23.40 | 29.23 | 34.11 |

The table retains entire runs, including the uneven competing workload.
The first control completed only 14 batches versus 26–27 elsewhere.
Five burst windows displayed fewer than 20 frames and one had incomplete
matching. Use `--session-only` for that series. A percentile starting at
capture readiness misses time spent waiting for the next input.

**Changing the competitor.** Repeating `waves` with four dispatches per
batch gave Predict 12.4 and 14.0 HexEn submissions/s inside the five-second
burst, up from 3.1 and 3.4 with sixteen. The competing shader completed
40.2 and 36.3 dispatches/s, down from 84.3 and 82.5. Both trials kept one
batch in flight. Shorter batches gave other clients more opportunities at
the cost of competitor throughput. The two builds differed by the
standalone admission check. One short-batch display trace was discontinuous,
so this comparison counts only HexEn's timestamped Present calls inside
the burst. No displayed rate is inferred. HexEn cannot change another
process's dispatch size. Its slot policy can only avoid adding more work
or reuse a previously available input during those gaps.

**Sustained power.** Four 60-second `bandwidth` runs on AC in adaptive,
predict, predict, adaptive order used the same 272-copy moving scene.
Windows PDH supplied 59–60 readings per run with 58.69–59.68 seconds of
coverage. The measurements include the fixture and background system load.

| Policy | Displayed FPS | Fresh/s | Ready to display p95 (ms) | SoC W | NPU W | System W | SoC J/fresh | Timeouts | Dropped |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Adaptive | 31.37 | 31.60 | 33.61 | 40.19 | 2.56 | 70.72 | 1.272 | 2 | 114 |
| Predict | 31.79 | 32.08 | 32.00 | 40.39 | 2.60 | 71.41 | 1.259 | 0 | 97 |

Rates and power use medians of the two runs. Counts are totals. In order,
control correction age p95 was 35.50 and 61.11 ms versus 35.28 and 35.34
ms for Predict. Both control timeouts occurred in one run at 14.29 and
14.83 seconds. No Predict run invoked the extended hold or made a slot
offer in this series. **Do not attribute the small gain to backoff.**
All four sessions reported Hot. The TZ91 throttle reason stayed at 1
throughout and processor performance limit flags stayed at zero. These
counters cannot establish an Adreno clock limit. No power setting changed.
[Qualcomm's Windows performance guide](https://www.qualcomm.com/content/dam/qcomm-martech/dm-assets/documents/porting-games-to-windows-on-snapdragon.pdf#page=11)
discusses the distinction between CPU and GPU bottlenecks on Snapdragon.
The timing evidence here is specific to this driver and these scenes.

To repeat the power test, use the source build on a 2880 × 1800 HDR desktop.
Replace RUN with the reported directory name.

```powershell
& .\.venv\Scripts\python.exe -B -m scripts.pace_dx11 --family b --schedule async --preset 2x_320_384 --scene bandwidth --hdr auto --display-events --rounds 2 --seconds 60 --compositors dx12-direct-clock-adaptive dx12-direct-clock-predict --measure-energy --thermal-samples
& .\.venv\Scripts\python.exe -B -m scripts.renderer_report results/pace-dx11/RUN --overlay-only --source-gaps --session-only
```

`--source-gaps` reads only the timing CSV from the generated source.
`--session-only` excludes separate burst statistics. Without it the report
requires a valid match during each burst and withholds tail percentiles
below 20 displayed samples.

### Clair Obscur admission and source starvation

**Overlap is the r15 default for eligible windows.** On the X2 Extreme, all 14 foreground
runs used 2880 × 1800 HDR Window WGC, direct DX12, Async Local Motion and
Preset B 320 → 384. No game frames were saved. For timed comparisons the `--dx12-overlap` flag also enables capture clocks.
The lab uses `--dx12-reference` to preserve the earlier copied-input DX12 control. Saved preferences and Auto are unchanged.

Overlap retains Predict's strict slot admission and timeout backoff. It
lets a completed neural input start inference during **any** mandatory
slot wait, including waits the forecast considers short. A ready slot
wins, at most one proxy is offered, and the original wait deadline still
applies. Recovery waits do not start extra work. The release player falls back to DX11 after three consecutive 100 ms slot timeouts. The forecast continues
to run for measurement. This changes when the worker can start a correction.
It never generates a game frame.

Each group used two runs per schedule in reverse order. Rates, p95s and
power are medians of runs within each group. Timeout counts are totals.
Compare rows within a group because the scene load varied over time.

| Group and seconds per run | Schedule | Overlay FPS | Fresh/s | Correction age p95 (ms) | Ready to display p95 (ms) | SoC W | Timeouts |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 · 20 | Adaptive | 24.02 | 18.81 | 101.37 | 82.13 | 47.42 | 1 |
| 1 · 20 | Predict | 24.77 | 20.83 | 89.73 | 79.81 | 47.91 | 0 |
| 2 · 18 | Predict | 25.30 | 21.58 | 82.51 | 81.21 | 47.21 | 0 |
| 2 · 18 | Overlap | 25.20 | 24.43 | 52.68 | 81.10 | 47.18 | 0 |
| 3 · 17 | Adaptive | 22.96 | 18.70 | 105.63 | 86.31 | 48.09 | 2 |
| 3 · 17 | Predict | 24.27 | 19.55 | 108.40 | 89.93 | 48.48 | 2 |
| 3 · 17 | Overlap | 24.09 | 23.30 | 56.25 | 85.93 | 47.42 | 0 |

In group 2, Overlap offered 414 proxies during waits versus 296 for
Predict. In group 3 the counts were 368 and 267. Overlap improved fresh
correction throughput and age in both orders of both comparisons. The
third group's gross SoC energy per correction was 2.04 J with Overlap,
2.48 J with Predict and 2.64 J with Adaptive. This includes game and system
load. No clustered timeout extension fired. Four short Overlap runs
without a timeout cannot establish a long-term timeout rate.

Source event coverage fell below 80% in parts of groups 1 and 2. Use
`scripts.renderer_report --overlay-only` for those. Group 3 supported
`--render-order`. Game submission p99 was 56.0 ms with Overlap, 63.4 ms
with Adaptive and 70.8 ms with Predict. Overlay display interval p99
remained high at 112.8, 121.1 and 121.1 ms respectively. The largest
consistent improvement was correction freshness. Do not infer a matching
reduction in input latency.

**Why an extra frame rarely fits here.** Of 4,860 matched overlay calls
in the steady measurement windows, 484 had more than 80 ms from stable
capture callback to display. In 482, at least 90% of the delay followed
submission. In 483, the wait for reported render completion after Present
returned exceeded 40 ms. Only three submission gaps reached 100 ms and
none spent 90% of that time waiting for the next recorded callback.
This differs markedly from the synthetic shader bursts. In the final
group, 225 of 259 slow renders also had a later game submission finish
first. That ordering alone cannot establish GPU ownership.

The offline timing replay requires two adjacent real capture intervals
of 8–55 ms agreeing within 20% of the latest interval. It checks once at
1.25 times that interval, no later than 70 ms from the base and after the
base Present call. Of 2,898 qualifying histories, 262 reached that check
before the next callback and just **43** had at least 8 ms left. These
are possible openings before motion, GPU and slot checks. No virtual
frame was displayed during these tests.

**Try it visually.** From a source checkout with the native toolchain, run
the commands below. Select a continuous pan, a sudden stop or a reversal.
The fourth plane is held out of the estimator. The [r16 results](R16_LATENCY.md)
explain how often a real presentation leaves room to use it.

```powershell
& .\.venv\Scripts\python.exe -B -m scripts.warp_preview
Invoke-Item .\results\warp\index.html
```

**Motion replay.** [Bridge](../native/starvation_replay.hpp) fits two
displacements from three immutable real guides. It refines fractional
motion with a two-axis gradient fit and rejects unstable motion, repeat
aliases, cuts and expired histories. An 8 × 8 tile mask compares motion
against holding still. The replay-only DX12 shader requires the destination
and every bilinear source tap to pass the mask. It shifts a single finished
FP16 base by at most one measured step. No predicted image enters history.
The [DX12 replay](../tests/dx12_replay.cpp) checks the estimator and shader
against CPU sampling on copied, direct, padded and alternating queue paths.

In the [generated motion tests](../tests/starvation_replay.cpp) the estimator
and mask averaged 0.223 ms over 100 decisions, excluding GPU and retention
costs. Horizontal pans of +3, +2.5 and −4 cells reduced mean absolute error
by 84–87% against holding the last image, or 67–73% with a moving foreground.
The static HUD patch stayed unchanged. The test also checks diagonal motion.
An unseen stop produced 0.071–0.112 error where holding was exact. Reversals
increased error in all six cases. An earlier stop or direction change visible
in history suppresses the warp. Keep this replay-only. A live implementation
would also need a separately owned full-resolution base and a free slot
without delaying the next real capture.

Reproduce group 3 from a source build with the game in focus. Use the
game process ID and the directory printed by the runner.

```powershell
& .\.venv\Scripts\python.exe -B -m scripts.pace_game --pid GAME_PID --bundle models/dlss5_presetb_unified --display-events --measure-energy --thermal-samples --rounds 2 --seconds 17 --arms dx12-direct-clock-overlap dx12-direct-clock-adaptive dx12-direct-clock-predict
& .\.venv\Scripts\python.exe -B -m scripts.renderer_report results/pace-game/RUN --render-order
& .\.venv\Scripts\python.exe -B -m scripts.graphics_lab
```

### Optical flow and virtual views

The native Qualcomm Vulkan adapter exposed **VK_NV_optical_flow**, an 8 × 8 output grid, R8/RGBA8
inputs and RGBA16F vectors. The translated adapter had a different feature set despite matching LUID.
The [direct test](../native/vulkan_flow_probe.cpp) used one combined transfer and flow queue, R8 input,
a 640 × 384 fixture, disabled temporal hints and explicit synchronization. XY points from reference to input
in source pixels on this driver. Mean interior error stayed below 0.12 px on the tested translations,
including fractional shifts. Rotation measured 0.09 px, independent foreground 0.19 px, and an eight-pixel
repeating pattern **8.00 px**. The repeated texture fooled the entire scored interior. Keep native matching
and independent validation. No Vulkan workload runs inside DX12.

[QHWI](https://github.com/qualcomm/qhwi/tree/b12d782344643252ba38ee864f8bcb20cd8d6949) maps grids
through 4 × 4 in its [Vulkan operator](https://github.com/qualcomm/qhwi/blob/b12d782344643252ba38ee864f8bcb20cd8d6949/src/qhwi_ops.cpp).
A separate CMake/Ninja ARM64 build with the pinned QRE, Vulkan headers and VMA stopped at QRE Windows
portability errors including strlcpy and strlcat. There was no successful wrapper dispatch. QCOM block matching
and tile memory were advertised only. Neither has been benchmarked. The DX12 video probe reported no
motion-estimation block sizes on the tested formats.

The [late-view replay](../native/late_view.hpp) accepts synthetic time-stamped deltas and an explicit verified
gain and delay. It rejects stale frames, lost epochs, missing anchors and excessive turns. The DX12 test
compares inverse-projected FP16 output to the CPU mapping and checks passthrough, zero edits and changing
edits on all slots. No raw input is registered. Live B → C warp, delay calibration, HUD protection,
display-refresh scheduling, Vulkan reconstruction and tile-memory trials are outstanding. No live warp
toggle is exposed. See [Monado's projection math](https://monado.pages.freedesktop.org/monado/render__util_8c.html)
and the [Vulkan optical flow session API](https://docs.vulkan.org/refpages/latest/refpages/source/VkOpticalFlowSessionCreateInfoNV.html).

## Reproduce from the source checkout

Run in PowerShell. Omit the Vulkan option if the headers are unavailable. The graphics lab needs no weights.

```powershell
$py = ".\.venv\Scripts\python.exe"
& $py -B -m scripts.run_universal_overlay --build-only
& $py -B -m scripts.run_universal_overlay --build-tray
& $py -B -m scripts.graphics_lab --panel --wgc
$vk = (Get-Item tooling/native_toolchain/vulkan_matrix/Vulkan-Headers-*/include).FullName
& $py -B -m scripts.graphics_lab --panel --vulkan-include $vk
```

With locally installed bundles, replace the title with the active game window and repeat with
`--presentation dx11`, `dx12`, `auto` or `compatible`. Inspect actual output in System.

```powershell
& $py -B -m scripts.run_universal_overlay --title "Clair Obscur" --async --native --local-motion --preset 2x_320_384 --presentation dx12 --camera-fov 90
& $py -B -m scripts.pace_dx11 --family b --schedule async --preset 2x_320_384 --scene half-refresh --hdr auto --rounds 2 --seconds 15 --compositors dx11 dx12 dx12-split --gpu-pulse 32 --measure-energy
$run = Get-ChildItem results/pace-dx11 -Directory | Sort-Object LastWriteTime -Descending | Select-Object -First 1
& $py -B -m scripts.tune_pipeline --screen-renderers $run.FullName
```

Repeat without the pulse with `--compositors dx11 dx12 dx11-wake dx12-wake`. Select `--panel hidden`,
`summary` or `graph` for UI comparisons. The screen rejects mixed builds, incomplete pairing, renderer
fallback and incompatible hardware or configuration. It cannot install a graphics policy.
Raw runs are local under `results/pace-dx11/<run>/` and `results/graphics/<run>/`. The development
logs in `results/r15/` identify the run numbers. Keep all machine-specific reports out of public packages.

For a focused HDR game, set `$gamePid` to the window owner's process ID. The following trials
collect counters and timing histories only. No frame export or permanent settings change occurs.

```powershell
& $py -B -m scripts.pace_game --pid $gamePid --bundle models/dlss5_presetb_unified --seconds 14 --rounds 2 --display-events --measure-energy --arms dx11 dx12 dx12-split dx12-direct
$run = Get-ChildItem results/pace-game -Directory | Sort-Object LastWriteTime -Descending | Select-Object -First 1
& $py -B -m scripts.renderer_report $run.FullName
```

The same names work under `pace_dx11 --compositors`. Add `--display-events` for the report.
The direct arms pass `--direct-wgc` only in timed no-preferences Async DX12 sessions.
`dx12-direct-one` limits the presenter to one frame. `dx12-direct-wake` adds an early wake
and `dx12-direct-split` also splits the command submission. Changing the renderer from
the panel never enables these trials.

To trace the queue, use DX12 arms only. Add `--dx12-queue-trace` to `pace_game` or
`pace_dx11` with `--display-events`. Run `python -m scripts.dx12_residence <run-directory>`
alongside the renderer report. Use `dx12`, `dx12-direct`, `dx12-high` and
`dx12-direct-high` for the priority comparison. High priority requires an explicitly
timed session of at most 90 seconds. The diagnostics are disabled on ordinary launches.
For the capture pool experiments use `dx12-direct-pool1`, `dx12-direct-pool1-wake`
and `dx12-direct-high-wake`. The harness verifies the actual pool depth and queue priority.
Use `--dx12-dispatch-probe` in place of `--dx12-queue-trace` for the extra marker.
The raw `hybrid.dx12_queue_ms` records contain capture start, capture-fence witness,
DX11 query duration, first list submission, first GPU marker, proxy end, optional
second submission, reconstruction start and end, and CPU Present start. The control
appends its CPU submission and GPU timestamp. Times use QPC milliseconds. Missing
fence observations are negative. An absent second submission is zero.

For the scheduling comparison use `--arms dx12-direct dx12-direct-paced dx12-direct-rush`
without a dispatch probe. The copied equivalents are `dx12-paced` and `dx12-rush`.
These are timed no-preferences Async trials only. The report totals scheduler actions,
timer misses and waits. If game events are incomplete, `renderer_report --overlay-only`
suppresses all source performance figures across the series. Default reporting still
requires the paired game history.

For the proxy timing study use `--arms dx12-direct-clock dx12-direct-clock-wake dx12-direct-prime`
and then `--arms dx12-direct-stage dx12-direct-clock`. Use `--display-events`
and skip the optional GPU queue trace. The report requires one-to-one Present
matches within 1 ms, at least 95% joined coverage and stable notification
times for at least 90% of displayed frames. The four `hybrid.capture_clock_ms`
columns are notification (zero when ambiguous), drain start, acquisition and CPU
Present, all in QPC milliseconds. An early wake can observe no new proxy.
Check `slot_prepared`, `slot_offers` and `staged_used` to distinguish useful work.

For the direct queue comparison use
`--arms dx12-direct-clock-blit dx12-direct-clock dx12-direct-clock-isolated dx12-direct-clock-blit-isolated`.
Use `--display-events` and `--measure-energy`. Add `--render-order` to
`scripts.renderer_report` for the game timeline join. The optional suffixes
`-draw` and `-proxy` replace `-blit`. Use `-isolated-high` in place of
`-isolated` to raise only the render queue priority. Trials require timed
no-preferences Async DX12 sessions. In a separate `--dx12-dispatch-probe`
run, `scripts.dx12_residence` reports signed `probe_vs_later_game` offsets
for the later game Present that completed last before HexEn. A negative offset
indicates that the marker executed first.

For the synthetic queue study, only the second command below requests a Windows
administrator prompt. The collector records numeric GPU events for HexEn and
the two named fixtures. It never writes an ETL or enables CPU tracing.

```powershell
& $py -B -m scripts.queue_lanes
$common = @('--family','b','--schedule','async','--preset','2x_320_384','--scene','half-refresh','--display-events','--seconds','15','--rounds','2')
& $py -B -m scripts.pace_dx11 @common --gpu-pulse 512 --scheduler-gpu --dx12-dispatch-probe --compositors dx12-direct-clock dx12-direct-clock-isolated
$run = Get-ChildItem results/pace-dx11 -Directory | Sort-Object LastWriteTime -Descending | Select-Object -First 1
& $py -B -m scripts.dx12_packets $run.FullName
& $py -B -m scripts.pace_dx11 @common --gpu-pulse 512 --measure-energy --compositors dx12-direct-clock dx12-direct-clock-compute dx12-direct-clock-split
$run = Get-ChildItem results/pace-dx11 -Directory | Sort-Object LastWriteTime -Descending | Select-Object -First 1
& $py -B -m scripts.renderer_report $run.FullName --overlay-only
```

Substitute `--shader-pulse 4` for the copy workload or add `--pulse-flush16`
to break the synthetic producer's copy batches into shorter submissions.
Other direct-clock suffixes include `-hwnd`, `-above`, `-one`, `-zero` and
`-zero-one`. The direct timestamp probe cannot measure across the compute queue.
