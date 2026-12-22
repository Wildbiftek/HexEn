# r21 · Async Vulkan in the live player

Source build for X2 HDR window capture. The [Sync experiments](R21_RENDERER_DUEL.md) use a different loop. The measurements here use the normal Async player and a single QNN session. DX12 Overlap remains the default. No setting or tuning result is installed.

## How a frame travels

1. The player requires a Windows Graphics Capture window, working capture exclusion, native FP16 scRGB, a compatible Hybrid configuration and a matching native Adreno adapter LUID. A change to the output size or grid layout discards stale work and replaces the Vulkan resources. Losing the target retires the presenter. Vulkan initialization or rendering failure goes through the existing recovery loop and disables Vulkan for that worker.
2. D3D12 allocates three shareable HDR textures. D3D11 copies a cropped WGC frame to one retired slot and signals a shared fence. Vulkan waits on the imported timeline before reading the texture. The steady path has one GPU copy and no full-size CPU transfer. The source is still WGC. See the Vulkan [external memory](https://docs.vulkan.org/refpages/latest/refpages/source/VkExternalMemoryHandleTypeFlagBits.html) and [external semaphore](https://docs.vulkan.org/refpages/latest/refpages/source/VkExternalSemaphoreHandleTypeFlagBits.html) contracts.
3. A compute dispatch builds the packed one- or two-pass proxy. A GPU-to-host barrier and a timeline signal let the player offer the newest completed proxy to Hexagon during its WGC wait. A sleeping worker publishes the ID after a successful native timeline wait. The event only wakes the player. Reading the coherent buffer requires that ID or a successful zero-time timeline check. Arming a new request clears the preceding event under the same lock used to signal it. A separate final fence controls reuse of the command buffers, descriptors and source image.
4. Async inference, cadence, temporal history, alignment, region rejection, pan handling, prediction, tuning and strength use the existing player code. Vulkan refines residual motion on the current proxy, applies the shared reconstruction math and HUD guard and writes to a storage-capable FP16 swapchain. An unacceptable correction passes the source through. Presentation uses FIFO, present IDs, one acquire semaphore per slot and one render-finished semaphore per swapchain image.
5. The same HLSL source produces the Vulkan stages and the DX reference. The source-only check compares the two proxy grids to the independent CPU path, then periodically reads the actual swapchain image and compares sampled RGBA channels against DX11 using identical alignment and edits. No image is written. Diagnostic copies are excluded from performance runs.

## Reproduce

Use an unlocked 2880 × 1800 HDR desktop with the local B bundle and the [Sync lab prerequisites](R21_RENDERER_DUEL.md#reproduce-and-interpret). The normal player and portable build do not require Vulkan headers or the Vulkan loader.

```powershell
$py = ".\.venv\Scripts\python.exe"
& $py -B -m scripts.async_vulkan
& $py -B -m scripts.async_duel --modes vulkan --verify --once --seconds 6
& $py -B -m scripts.async_duel --modes vulkan --resize --once --seconds 14
& $py -B -m scripts.async_duel --seconds 65
& $py -B -m scripts.async_duel --seconds 16 --load 9
& $py -B -m scripts.async_duel_report <run-folder>
```

The report writes `summary.json` and an offline `comparison.html` with power traces and display coverage. The benchmark prints its numeric results directory under `results/async-vulkan`. Keep the desktop clear. Use `--modes dx12 vulkan` for the normal mirrored order. Use `staged` for the CPU-copy control, `shared-late` to suppress early proxy handoff and `staged-late` for both. The controls are source-only. Use `--pid <process-id>` for a foreground game without added load. Only the generated fixture can run pixel checks or resize. Loss of game focus invalidates the comparison.

Build the optional typed-buffer experiment with `& $py -B -m scripts.async_vulkan --typed` after building the main experiment. Compare it with `--modes vulkan typed typed-eco --seconds 14`. The typed build reads the same FP16 guide and correction through texel views and moves the constant grid-fit division to the CPU. The eco suffix tests fixed 250 µs FastRPC polling for this process only.

The optional executable is `results/async-vulkan/hexen_async.exe`. Use the normal native Async arguments with `--no-prefs --presentation vulkan` and a specific window. The status line and session counters identify the active route. Other configurations can take the ordinary fallback. There is no automatic promotion from a benchmark.

## Measurements

X2 Elite Extreme, 120 Hz, AC, synthetic x64 DX11 producer with twelve CPU workers, HDR, B 320 → 384, 1.35×, Local Motion and Share CPU. The light producer has a one-slot waitable swapchain. The heavy producer adds 272 dependent copies per frame, eight per group at depth two.

Each sustained arm ran 65 s. The summary omits the outer four seconds and uses the first and last available power readings inside that span. Gross SoC energy includes the producer. Count each accepted neural sequence once. Display age starts at the WGC drain timestamp of the source behind that correction and ends at the associated Windows display event. This does not include game simulation, pre-capture queueing or physical panel response. No missing display events are filled in. The software governor state alone cannot establish thermal equilibrium.

The first CPU bridge drew 30.04 / 30.81 W in short 15 s trials. Moving the frame to shared GPU memory removed the CPU copy, but notification at the final fence often missed the early offer. In the initial sustained pair the proxy waited 8.53 / 8.51 ms at the median versus 1.44 / 1.47 ms on DX12. Separated submission assigns a distinct timeline value to the proxy before refinement and the final draw.

| 65 s arms in both orders | Fresh/s | Median source to offer, ms | Windows age p50, ms | Windows age p95, ms | SoC W | mJ / fresh |
|---|---:|---:|---:|---:|---:|---:|
| DX12 Overlap | 59.98 / 59.90 | 1.44 / 1.47 | 39.77 / 39.94 | 48.38 / 49.97 | 24.61 / 24.57 | 410 / 410 |
| Vulkan, shared texture with late handoff | 59.83 / 59.87 | 8.53 / 8.51 | 48.09 / 48.01 | 48.95 / 48.94 | 28.91 / 29.01 | 483 / 485 |
| DX12 repeat | 59.95 / 59.96 | 1.44 / 1.44 | 39.99 / 39.86 | 48.47 / 48.70 | 24.62 / 24.34 | 411 / 406 |
| Vulkan, split with Windows notification | 59.99 / 59.84 | 8.23 / 8.43 | 40.48 / 48.13 | 48.90 / 48.90 | 29.41 / 28.85 | 490 / 482 |

All timed calls in the steady windows had a matching display event. These Async windows did not exhibit the Sync counter conflict. The software governor ended Cool. The GPU rail accounted for most of the power difference, at 1.34–1.35 W for DX12 vs 5.26–5.40 W for Vulkan. NPU power was 4.39–4.47 W across those arms. These rails overlap and must not be added.

Under the heavy copy load, 16 s per arm in both orders, the split Windows notification build produced 17.55 / 17.77 fresh corrections/s at 38.90 / 38.00 W. DX12 produced 17.97 / 17.87 at 37.36 / 36.95 W. Windows age p95 favored DX12 by about one refresh at 65.47 / 65.61 ms vs 73.83 / 73.79 ms. The governor ended Warm on both paths.

### Validation and follow-up

The split build's diagnostic pass matched all 291,520,512 proxy values. All 5,944,400 sampled final channels were within 0.002 scRGB of DX11, with 0.000977 maximum absolute difference. The generated window went from 2880 × 1800 to 1920 × 1200 and back. Three Vulkan resource sets handled 1,596 submissions with no capture retries or fallback. The full-screen CPU transfer is only used in explicit diagnostic and staged controls.

### Why long runs matter

A native Vulkan timeline worker brought the median offer delay to 1.35 ms in short tests. In a six-arm 14 s sweep, the raw shader delivered 60.02 / 59.84 fresh edits per second, the typed shader 59.85 / 59.91, and the typed shader with 250 µs polling 59.04 / 58.93. The lower polling budget did not reliably save energy per correction. Keep the preset polling policy and raw shader.

In subsequent 60 s runs the native worker woke 7,136 / 7,135 times yet only made 2,926 / 3,047 early offers. The first run had five consecutive five-second windows near 1.35 ms and then seven near 8.5 ms. A capture could win the wait while a previous proxy notification remained pending. The next capture interval allows only one notification, so a stale wake could squander the slot again. The revised handoff clears old notifications, suppresses superseded signals and shares the actual completed timeline ID. This keeps the original WGC deadline and adds no polling loop.

### Matched notifications · sustained retest

Each arm ran for 60 s, in Vulkan, DX12, DX12, Vulkan order. The early handoff reached **7,119 of 7,119** and **7,144 of 7,144** completed pairs on Vulkan. The 99th percentile display age improved from 57.05 / 56.89 ms before the fix to 48.91 / 48.93 ms. All 24,305 in-window presentation calls had display timings. There were no Windows drop flags in those windows.

| Renderer | Fresh/s | Median offer delay, ms | Windows age p50, ms | Windows age p95, ms | SoC W | GPU W | NPU W | mJ/fresh |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| DX12 Overlap | 59.94 / 59.93 | 1.44 / 1.46 | 39.93 / 39.77 | 48.42 / 48.37 | 24.35 / 24.20 | 1.32 / 1.31 | 4.44 / 4.41 | 406 / 404 |
| Vulkan compute | 59.86 / 59.96 | 1.34 / 1.34 | 40.15 / 40.29 | 48.73 / 48.82 | 28.92 / 28.29 | 5.27 / 5.24 | 4.45 / 4.42 | 483 / 472 |

First → last 15 s mean power within the scored window was 24.91 → 23.82 and 23.90 → 24.39 W for DX12. Vulkan drew 28.99 → 29.04 and 27.85 → 28.64 W. All four ended Cool. An extent gate also reproduced a clean fallback to DX11 when the hidden overlay was still 640 × 360. Before querying surface capabilities HexEn now sizes its own popup without showing or activating it.

### Graphics pass

Build with `& $py -B -m scripts.async_vulkan --fragment`. The separate executable is `results/async-vulkan/fragment/hexen_async.exe`. The proxy and motion stages remain compute dispatches. A fullscreen triangle now runs the shared reconstruction as a fragment shader and stores directly into a color attachment on the same scRGB FIFO chain. There is no separate full-screen blit. Select `--modes fragment vulkan` to isolate this change, or `--modes dx12 fragment` for the player comparison.

The first graphics build matched 287,096,832 proxy values exactly. No sampled channel out of 5,674,200 exceeded 0.002 scRGB error. The single-pass B384 compute check independently matched 142,184,448 proxy values and 4,863,600 sampled channels within tolerance. The maximum absolute final-image difference on both was 0.000977.

The first 16 s comparison in both orders cut SoC draw from 27.58 / 28.19 W for Vulkan compute to 25.51 / 24.71 W for graphics. The reverse order still showed a median age of 48.13 ms. The revised graphics path waits on image acquisition only at the final color pass, keeping that dependency out of proxy submission. A combined resize and parity run processed 1,572 frames with three resource builds and no fallback. All 688,766,976 proxy values agreed. All 12,129,056 sampled output channels were within tolerance with a maximum difference of 0.000977.

In 45 s arms, DX12, graphics, graphics, DX12, the graphics route saved much of compute's GPU cost. The price was one additional refresh at the median on the generated scene. Every in-window call had a Windows display timing. All four ended Cool.

| Renderer | Fresh/s | Median offer delay, ms | Windows age p50, ms | Windows age p95, ms | SoC W | GPU W | NPU W | mJ/fresh |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| DX12 Overlap | 59.92 / 59.94 | 1.42 / 1.45 | 39.97 / 39.78 | 48.58 / 48.34 | 24.58 / 24.29 | 1.36 / 1.33 | 4.36 / 4.44 | 410 / 405 |
| Vulkan graphics | 59.95 / 59.86 | 2.10 / 2.08 | 48.22 / 48.18 | 56.61 / 56.71 | 24.94 / 25.94 | 1.79 / 1.81 | 4.43 / 4.43 | 416 / 433 |

The 95th percentile from the start of the player's presentation call to the Windows display event rose to 22.90 / 23.04 ms on graphics compared with 14.73 / 14.53 ms on DX12. The Vulkan bracket includes submission and presentation. These are different API boundaries. The common source-to-display measurement above is the primary comparison.

### Final pressure screen and decision

Two 14 s arms each, forward and reverse order, `--modes dx12 vulkan fragment --load 9`. The very small wattage differences on this workload need longer trials before drawing power conclusions.

| Renderer | Fresh/s | Windows age p50, ms | Windows age p95, ms | Displayed correction interval p95, ms | SoC W |
|---|---:|---:|---:|---:|---:|
| DX12 Overlap | 17.86 / 17.88 | 64.39 / 64.35 | 65.42 / 65.59 | 58.37 / 58.49 | 37.87 / 36.97 |
| Vulkan compute | 17.79 / 17.81 | 72.71 / 72.60 | 73.81 / 73.77 | 66.65 / 66.66 | 38.76 / 37.35 |
| Vulkan graphics | 17.86 / 17.87 | 72.56 / 72.48 | 73.72 / 73.78 | 66.66 / 66.67 | 37.31 / 36.55 |

Keep **DX12 Overlap** as the shipping route. The compute variant is useful for isolating refresh timing and the graphics variant for investigating lower power. The latter still misses a refresh under this workload. All three keep a similar cadence at the input. NPU tuning alone is unlikely to close that gap. Check real foreground workloads before selecting a profile, then test focus recovery and HDR transitions before broadening availability. Phase Lock remains specific to DX12. Nothing in these trials establishes results for SDR, monitor capture, another driver, or the first-generation X.

### Clair Obscur · foreground HDR

Six 15 s arms on the same X2 and preset, DX12 → compute → graphics and reverse. The player ran the default governor. The first DX12 startup overlapped the tail of regression tests. Retain both orders, including stalls. All windows passed the focus, native path, power coverage and game-stream checks. The table counts the game's own Present calls in the same trimmed span. The game swapchain was largely marked dropped while covered by the opaque overlay. These rates describe submission only. Every scored HexEn call had a corresponding display event. Power here includes the game.

| Renderer | Game calls/s | Fresh/s | Median offer delay, ms | Windows age p50, ms | Windows age p95, ms | SoC W | mJ/fresh |
|---|---:|---:|---:|---:|---:|---:|---:|
| DX12 Overlap | 23.27 / 22.26 | 19.80 / 22.86 | 1.64 / 1.50 | 88.52 / 81.73 | 140.37 / 139.90 | 48.36 / 47.64 | 2442 / 2084 |
| Vulkan compute | 23.16 / 23.72 | 8.32 / 12.31 | 16.00 / 22.43 | 132.03 / 130.62 | 248.95 / 215.42 | 46.88 / 46.07 | 5638 / 3743 |
| Vulkan graphics | 25.59 / 25.82 | 11.01 / 12.41 | 16.72 / 27.72 | 139.46 / 143.85 | 231.84 / 240.30 | 47.81 / 46.72 | 4343 / 3763 |

The Vulkan runs consumed fewer whole-system watts but delivered fewer usable corrections per joule. The first compute arm recovered just 238 proxies across 315 overlay frames and marked 56 corrections stale. DX12 recovered 356 of 357 with three stale. This is why the fast synthetic result alone cannot select a renderer.

### Isolating the wait

Use `scripts.async_vulkan --ahead` for the two-presentation graphics experiment and `--prime` for early proxy submission with a single pending presentation. The corresponding duel modes are `ahead` and `prime`. Both are optional source builds. Stage counters are whole-session CPU wall times including startup. Use display events for delivered timing.

Four further 13 s game arms isolated the previous presentation wait. Its one-deep average was 23.81 / 24.24 ms, with 115 of 280 and 107 of 277 calls at or above 8 ms. Moving the wait back one ID reduced it to 8.81 / 12.46 ms. Acquisition, recording plus submission, and presentation each averaged under 1 ms. The original stage logger mislabeled accumulated milliseconds as a mean. These numbers use the logged totals divided by call counts. The logger now divides before printing. The two-deep route increased p95 age from 256 / 260 ms to 290 / 290 ms and delivered only 10.41 / 10.44 fresh edits/s against 10.42 / 10.05. Keep a single pending presentation.

The early route submits the input pass before waiting for the previous present ID. Only the final pass consumes the acquired image. Both passes use the same queue, with a distinct timeline for host reads and a final retirement fence for the slot. A diagnostic run matched all 43,794,432 checked proxy values. No sampled channel out of 1,351,000 exceeded tolerance.

### Final foreground check

Six 12 s sessions, DX12 → graphics → early graphics and reverse. After startup and shutdown trimming each scored interval was about seven seconds. All 950 overlay calls inside the measured windows had matching display events, with no dropped flags. The software governor ended Warm in all six. No game captures were saved.

| Renderer | Game calls/s | Fresh/s | Windows age p50, ms | Windows age p95, ms | SoC W | mJ/fresh |
|---|---:|---:|---:|---:|---:|---:|
| DX12 Overlap | 23.29 / 25.63 | 20.03 / 25.06 | 89.83 / 81.42 | 165.29 / 123.51 | 47.11 / 46.41 | 2352 / 1852 |
| Vulkan graphics | 22.99 / 23.24 | 9.51 / 8.36 | 140.13 / 139.65 | 249.05 / 257.14 | 46.25 / 46.82 | 4866 / 5601 |
| Vulkan early graphics | 24.43 / 22.41 | 11.16 / 8.93 | 129.39 / 145.16 | 223.15 / 245.50 | 46.21 / 45.72 | 4143 / 5117 |

Early submission reduced the previous-display wait from 22.47 / 24.01 ms to 18.84 / 19.60 ms across the full sessions. Its submit timer covers only the final submission. The early pass precedes the wait timer. Early submission improved p95 age and energy per correction over ordinary Vulkan graphics in both orders. Median age improved in only one. Neither Vulkan route displaced DX12. Retain these as research controls. The next experiment should time the GPU's actual completion of the compact input against the moment the CPU sends it to Hexagon. The player still picks up completions on its capture thread, so submitting before a blocking wait cannot guarantee early CPU pickup.

## Independent Vulkan input pickup

The early graphics build now accepts `--vk-pickup`. It keeps the existing one-presentation limit and uses the Vulkan timeline worker to deliver full-rate neural inputs. The worker is armed just after the compact dispatch, before waiting for the previous presentation. A coherent slot can only be read after a successful timeline wait. Acquisition checks both the final GPU fence and any CPU read lease. A skipped or expired request cannot authorize a read, and a flush invalidates outstanding deliveries before pause or shutdown.

The worker has its own NEON conversion scratch and a last-input cache. It hands off by swapping into the existing latest-input mailbox under the producer mutex. The capture thread still reads the alignment grid. It skips the first grid on worker-owned frames unless verifying and does not offer the same pair again. Preset polling, thermal limits, Local Motion and the single QNN session are unchanged. Reduced-rate modes retain the existing cadence owner and handoff. The production DX12 route stays unchanged.

### Reproduce from source

```powershell
$py = ".\.venv\Scripts\python.exe"
& $py -B -m scripts.async_vulkan
& $py -B -m scripts.async_vulkan --prime
& $py -B -m scripts.async_duel --modes pickup --resize --verify --seconds 14 --once
& $py -B -m scripts.async_duel --modes dx12 prime pickup --seconds 15 --pid <game-pid>
& $py -B -m scripts.async_duel --modes dx12 pickup second compute --load 9 --seconds 12
& $py -B -m scripts.async_duel_report <run-folder>
```

The `prime`, `pickup`, `second` and `compute` modes use the same graphics executable. The last two add `--vk-lane second` or `--vk-lane compute` to independent pickup. One uses another queue in the same family. The other transfers ownership of the input texture to a compute-only family and back, sharing the packed grid across families. Both require the graphics submission to wait for the matching input timeline ID. The display fence then covers the pair. Neither changes system priority.

The report joins each observer callback to its source using the capture-drain and API-call brackets. Source-to-observer time includes queueing and CPU scheduling, so it is an upper bound on GPU readiness. The queue timestamp records the mailbox offer. It does not establish the time Hexagon began execution. The display clock matches a fresh correction to the first accepted presentation of that sequence.

### Clair Obscur with independent pickup

Six 15 s runs on the same X2 EE at 2880 × 1800 HDR, B 320 → 384. DX12 → early graphics → independent pickup, then reverse. The figures use matched sensor windows. Windows had display events for all 1,358 overlay calls in those windows. The game rates describe its own submissions, with no claim about physical scanout.

| Renderer | Game calls/s | Fresh/s | Windows age p50, ms | Windows age p95, ms | SoC W | mJ/fresh |
|---|---:|---:|---:|---:|---:|---:|
| DX12 Overlap | 23.83 / 24.34 | 21.84 / 22.65 | 82.03 / 82.24 | 140.38 / 140.06 | 46.86 / 46.38 | 2146 / 2048 |
| Vulkan early graphics | 22.79 / 23.29 | 9.02 / 11.20 | 132.91 / 128.88 | 225.47 / 232.15 | 45.07 / 45.46 | 4998 / 4058 |
| Vulkan independent | 22.43 / 23.62 | 9.82 / 11.51 | 140.25 / 127.92 | 248.87 / 215.14 | 45.79 / 47.44 | 4661 / 4121 |

The worker made all 310 / 334 offers in the two sessions. One late input was rejected. In the scored windows 26 of 211 and 25 of 228 offers occurred before the presenting call returned. Median source-to-observer delays were 38.08 / 36.36 ms. Observer-to-mailbox medians were 0.104 / 0.089 ms. The input could now be delivered independently, but usually became available too late to take advantage. Throughput rose slightly over early graphics in both orders. Tail latency and energy per correction were mixed. Keep DX12 Overlap for this game.

The larger loss was between publishing a correction and the player consuming it. Over the two whole sessions DX12 consumed 634 of 682 published corrections (93%), early graphics 337 of 501 (67%) and independent pickup 330 of 575 (57%). The new worker got more inputs through inference, yet the player used fewer outputs in total. These counters include startup and shutdown. For fresh corrections in the scored windows, inference medians were 17.4–17.8 ms across renderers. The time from entering the render call to the Windows display event was 39.7 ms on DX12 and 48.5 / 73.4 ms with pickup. These are separate distributions and their medians do not add up to end-to-end age.

### Generated HDR controls

On a clean desktop, the resize run (2880 × 1800 → 1920 × 1200 → original), 1× 384 run and both extra queues together checked 1,434,894,336 proxy components exactly. All 29,962,256 sampled output channels passed the 0.002 tolerance, with a maximum error of 0.000977. These checks use the generated source only. They verify GPU readback against the reference separately from the timing runs.

* With heavy copy pressure (`--load 9`), all four modes delivered 17.5–17.9 fresh corrections/s. Median Windows age was 64.2–64.5 ms for DX12 and 72.5–72.9 ms across the Vulkan queues. The observer woke in 5.6–5.9 ms at the median.
* With independent DX12 drawing pressure (`--graphics 1`, 32 draws per batch, roughly 55–56 batches/s), the observer took 19.0–19.6 ms. In two opposing orders DX12 median age was 99.6 / 84.3 ms and pickup was 112.2 / 113.0 ms. The first pickup run accepted 220 updates but only 172 had a matching display event on that call, versus 172 of 172 on DX12. The repeat matched 188 of 200 versus 200 of 200. A later presentation may reuse an edit. Neither the second graphics queue nor compute won on median age. The source rates varied under contention, so these controls cannot establish a throughput win.

### Sustained generated source and decision

Four 40 s arms in DX12 → pickup → pickup → DX12 order. At 119–120 source calls/s the matched windows had complete display coverage and the governor ended Cool in each run.

| Renderer | Fresh/s | Windows age p50, ms | Windows age p95, ms | SoC W | GPU W | NPU W | mJ/fresh |
|---|---:|---:|---:|---:|---:|---:|---:|
| DX12 Overlap | 59.92 / 59.80 | 40.03 / 39.99 | 48.43 / 49.91 | 25.10 / 24.08 | 1.33 / 1.33 | 4.35 / 4.32 | 419 / 403 |
| Vulkan independent | 59.81 / 59.86 | 48.08 / 48.16 | 56.43 / 56.53 | 25.60 / 25.84 | 1.79 / 1.81 | 4.33 / 4.36 | 428 / 432 |

Keep the independent worker as a diagnostic option. A dedicated queue did not remove the delay. The next target is the point at which the player selects the correction. In the whole game sessions, 73 of 330 newly selected Vulkan corrections were published after the previous selection but before that render call returned, compared with 0 of 634 on DX12. Vulkan selection intervals reached 90–92 ms at p95 versus 56–57 ms on DX12. Compare the precise publication time against the last safe point before binding the correction for the final GPU draw. A return timestamp includes time after submission, so the 73 overlaps do not establish recoverable frames. Avoid adding an extra buffered frame or delaying capture.

To reproduce the two generated timing controls, use `--modes dx12 pickup --seconds 40` or `--modes pickup compute second dx12 --graphics 1 --seconds 12` with `scripts.async_duel`. The second command starts a separate DX12 draw process. Game runs reject added graphics pressure, diagnostic readback and resize flags.

## Late correction selection and Adreno HPM

The early graphics binary has three additional experiments for Full rate. All keep the existing depth-one presentation limit, FP16 grids, neural presets, motion matching, age weighting and region rejection.

* `--vk-pickup --vk-select` submits the proxy with capture geometry and HDR constants. Only after the previous present wait and acquisition does the player take the newest completed effect, align it and pack its data for the draw. No extra wait for Hexagon is allowed. If the correction is newer than the mapped guide, a nonblocking timeline check must expose an adequate guide before alignment. The CPU staging path stays disabled throughout. In pixel diagnostics only, the player retains the WGC frame until the D3D11 reference draw is recorded.
* Adding `--vk-hpm` allocates the transient motion grid in [Adreno HPM](https://www.qualcomm.com/developer/blog/2026/05/high-performance-memory-extension-optimize-memory) after checking the device extension, feature and compatible memory type. The GPU writes and reads the grid within one command buffer. The [tile memory lifetime](https://docs.vulkan.org/refpages/latest/refpages/source/VK_QCOM_tile_memory_heap.html) precludes keeping the proxy handoff or neural history there. B 320 → 384 has 24 × 14 motion cells, 2,688 logical bytes and an 8,192-byte tile allocation per slot on this driver's 16,384,000-byte heap. A 2880 × 1800 FP16 RGBA surface alone is 41,472,000 bytes.
* Adding `--vk-pack` writes the unchanged NEON FP16 conversion directly to the capture slot's coherent guide and edit buffers. Its previous draw fence has already retired. The early dispatch does not read either buffer. A repeated edit in a different slot uses the latest packed copy. The direct byte counter counts avoided CPU copies on freshly packed grids and is not a measurement of DRAM traffic.

The [QCOM image processing functions](https://docs.vulkan.org/refpages/latest/refpages/source/VK_QCOM_image_processing.html) offer weighted filtering, area filtering and block matching. The [earlier probe](R19_GPU_SCHEDULING_AND_VULKAN.md) passed the ramp check for area filtering but failed the planted-shift test for SAD. An area filter does not implement HexEn's four quarter-cell samples and intermediate half rounding. The player keeps those operations unchanged. The [r21 SAD retest](#qualcomm-motion-search) below supersedes the old motion result.

### HDR validation and pressure results

The first deferred prototype incorrectly let the legacy CPU path submit an empty grid. Hybrid now bypasses that path explicitly. A subsequent comparison exposed early release of the WGC frame used by the diagnostic reference. With that fixed, the four separate resize checks (selection, HPM, packing and packing with HPM) matched all 2,720,563,200 proxy components exactly. The reference comparison sampled 48,516,224 output channels across 204 frames. None exceeded 0.002 scRGB error and the maximum was 0.000977. This checks rendering for the selected correction. Different selection times can change which correction is shown.

The first trial used 12 s arms in forward and reverse order under independent DX12 graphics pressure, 2880 × 1800 HDR and B 320 → 384. Windows age starts at capture drain of the frame used for the neural work. Timed/s requires a Windows display match on the first accepted call for a fresh correction. SoC mJ/timed includes the producer and graphics load. One reused graph pair on DX12 was excluded from fresh work while retaining its energy. The late path timestamps the final draw after acquisition, so call-to-display times alone are not comparable.

| Mode | Source/s | Timed/s | Windows age p50, ms | Windows age p95, ms | SoC W | SoC mJ/timed |
|---|---:|---:|---:|---:|---:|---:|
| DX12 Overlap | 36.65 / 34.55 | 26.75 / 24.17 | 83.5 / 91.0 | 132.3 / 163.7 | 51.78 / 51.35 | 1936 / 2124 |
| Vulkan pickup | 37.11 / 37.06 | 27.30 / 26.13 | 114.1 / 114.9 | 185.6 / 181.8 | 51.88 / 50.95 | 1900 / 1950 |
| Late selection | 36.86 / 36.51 | 25.38 / 25.57 | 98.6 / 95.6 | 148.6 / 149.7 | 53.21 / 51.20 | 2097 / 2002 |
| Late with HPM | 32.67 / 35.69 | 21.16 / 21.39 | 98.9 / 97.0 | 176.2 / 153.7 | 50.05 / 52.85 | 2365 / 2471 |

The HPM scratch grid was much smaller than the multi-MiB intermediates in the older compute probe. It did not improve this workload. The test does not rule out larger, frequently read transient resources. Late selection improved age under contention but the display-confirmed rate and energy per confirmed correction both favored ordinary pickup.

In the second drawing test (13 s arms), the median time between the original and new selection points for fresh corrections was 19.4 / 18.9 ms. The display trace confirmed 169 / 141 corrections published in that interval on the same call. Direct packing avoided 478 / 459 MiB of explicit CPU copies over the two full sessions. Median age changed from 95.8 / 96.2 ms to 97.6 / 101.9 ms and energy per confirmed correction rose from 1969 / 2123 mJ to 2088 / 2178 mJ. Keep the plain late path for further experiments.

Run the tests from the repository root with the two builds above. Diagnostic runs are separate from timing. The report reads only the matching run directory.

```powershell
& $py -B -m scripts.async_duel --modes select hpm pack packed-hpm --resize --verify --seconds 14 --once
& $py -B -m scripts.async_duel --modes dx12 pickup select hpm --graphics 1 --seconds 12
& $py -B -m scripts.async_duel --modes select pack --graphics 1 --seconds 13
& $py -B -m scripts.async_duel --modes pickup select pack --seconds 16
& $py -B -m scripts.async_duel_report <timing-run-folder>
```

At light load (16 s arms with a 120 Hz generated source), pickup, selection and direct packing all delivered about 60 accepted corrections/s. Windows median age was 47.7–48.2 ms. Direct packing lowered whole-SoC power from 25.17 / 25.67 W with plain late selection to 24.74 / 24.93 W. However, the first packing run had 22 flagged calls and a lower confirmed correction rate. Neither direct packing nor HPM qualifies for a default change.

## Qualcomm motion search

The [Vulkan texture specification](https://docs.vulkan.org/spec/latest/chapters/textures.html#textures-blockmatch) requires unnormalized coordinates for block matching. The r19 probe accidentally inherited normalized coordinates from the box sampler. On a ramp, matching identical inputs produced an error consistent with sampling the far edge of the target. Setting `unnormalizedCoordinates=VK_TRUE` on the matching sampler restored the correct 8×8 result. The area-filter sampler remains unchanged.

The new probe compares the Qualcomm instruction with a scalar GLSL `texelFetch` loop. Both shaders perform a dense 9 × 9 offset search on each of 2,880 interior 8 × 8 blocks of a 640 × 384 R8 fixture. Each block must independently pick the exact shift, including on the identical image. A nested signed search loop intermittently picked candidate zero on this driver. A flat unsigned candidate index passed 40 Qualcomm and 20 control process runs with zero wrong winners. The driver cause of the loop sensitivity remains unconfirmed.

Run `python -m scripts.vulkan_ext_lab --sad-only` to check both fixtures, or append `--search-seconds 10` to collect energy in two opposing orders. The timed loop measures submit to fence, excluding the final result readback. Energy per search is an estimate from interior power samples and whole-loop throughput. Each sustained arm checks its final output. No live settings or tuner cache entries are installed.

| 10 s in both orders | Search median, ms | Searches/s | GPU W | SoC W | Estimated SoC mJ/search |
|---|---:|---:|---:|---:|---:|
| Qualcomm SAD | 0.1193 / 0.1196 | 7855 / 7800 | 10.65 / 10.84 | 21.17 / 22.35 | 2.69 / 2.87 |
| Explicit texel fetch | 0.6744 / 0.6753 | 1396 / 1411 | 15.95 / 16.07 | 23.06 / 21.57 | 16.51 / 15.29 |

The Qualcomm path averaged 5.6× the throughput and about 82% less whole-SoC energy per search in the saturated component test. Whole-SoC watts did not fall in both orders. This control does not represent HexEn's native matcher. R8 conversion, command scheduling alongside a game and fractional motion still need measurement. A separate 16 × 16 probe found the correct planted shift but exceeded the fixed 0.05 summed-score tolerance. Keep the result scoped to 8 × 8. Test candidates in shadow mode on repeats, disocclusion, HUD elements, fractional pans and hard cuts before considering live use. Keep current HDR scoring and rejection until parity is demonstrated.

## Motion in shadow mode and the Clair Obscur decision

The optional prime build runs the Qualcomm 8 × 8 SAD search alongside native matching. It reads the same two FP16 grids and existing residual flow. The only writes are to a private R8 luminance atlas, diagnostic masks and optional temporary storage. The display shader has no binding for a shadow result. Each slot is read after its existing draw fence, with remaining results collected at device idle. Session files contain sums, never images, block locations or vectors. This costs extra work even when the proposed vector is rejected.

* `shadow` places a block at each native 16-grid-pixel cell center. `shadow8` uses 8-pixel spacing. A dense result is compared with its enclosing native tile. Skip incomplete blocks and any search that could sample across the atlas seam.
* Search 81 integer offsets around the rounded pan. Require a distinct winner, absolute score below 6.4, and more than 23% improvement on the pan alone. Recheck nine FP16 RGB samples with native penalties, validity mask, stationary threshold and residual limits. The resulting **supported** count does not yet include a runner-up check in RGB.
* `shadow-audit` additionally checks all competing RGB offsets until one rules out the candidate. **Confirmed** requires a margin of at least 0.020 at the candidate's own center. It measures consistency with the existing confidence rule. A different center can straddle an object boundary and even a clear winner can be wrong.
* `shadow-check` uses seven generated luminance fixtures. Oracle counts refer to the same deterministic patterns repeated over many frames. This mode requires verification. The runner refuses verification, added load and resize on a game. All motion trials require a timed, no-preferences session with regional motion. No trial installs a profile.

### Clair Obscur, HDR 2880 × 1800

B 320 → 384, Full, X2 Elite Extreme, Adreno X2-90 driver 32.0.181.0. Four 14 s arms then reverse order. Commands use the same independent pickup binary across all Vulkan modes. The two numbers in each cell follow run order. Game calls/s are measured separately. SoC mJ includes the game. Timed/s requires a fresh correction with a matched Windows display event. The sensor windows contained 1,608 matched overlay calls, zero flagged. These clocks stop at Windows display reporting and exclude physical panel response.

| Mode | Game calls/s | Timed/s | Median age ms | p95 age ms | Time with accepted edit | SoC W | mJ/timed |
|---|---:|---:|---:|---:|---:|---:|---:|
| DX12 Overlap | 23.60 / 22.81 | 21.73 / 21.38 | 90.04 / 90.15 | 136.70 / 140.62 | 100 / 97.1% | 48.04 / 46.92 | 2211 / 2195 |
| Vulkan pickup | 23.97 / 22.94 | 10.60 / 9.70 | 136.20 / 137.49 | 230.94 / 248.87 | 88.1 / 84.3% | 46.82 / 46.87 | 4416 / 4830 |
| Late selection | 22.56 / 22.40 | 9.90 / 8.94 | 131.74 / 132.12 | 207.17 / 240.05 | 76.5 / 81.2% | 48.26 / 45.69 | 4873 / 5111 |
| Late + shadow | 26.59 / 22.74 | 13.24 / 9.16 | 132.27 / 131.91 | 215.54 / 207.10 | 88.3 / 85.2% | 46.58 / 47.17 | 3518 / 5148 |

For coverage, count elapsed time from each display event to the next consecutive event with the current edit accepted. Skip missing endpoints and never extrapolate after the last call. This includes repeats. Region masks can still suppress individual pixels. The HTML report also integrates correction age through each hold. Compare coverage alongside freshness to avoid rewarding a mode just for discarding older edits.

Late selection caught 10 / 13 newly published edits during acquisition in the scored windows. Median age fell about 5 ms in both orders, but accepted coverage and energy per timed update worsened. Whole-session Vulkan late selection consumed 153 of 267 and 139 of 257 publications. DX12 consumed 300 of 315 and 293 of 306. The p95 gap between selection opportunities reached 123 / 124 ms on Vulkan late selection versus 51 / 55 ms on DX12. Median inference on accepted corrections was about 17–18 ms throughout. Work can finish and be superseded before selection. The next scheduling target is to avoid those bursts without adding another wait or starving the next draw.

The two shadow runs sampled 513 refined frames with 171,997 in-bounds cells. Of 51,423 nonzero SAD proposals, 26,223 passed the RGB check against the pan. Of those, 14,741 agreed with the current vector, 4,743 proposed movement where native stayed still, and 6,739 disagreed on direction or magnitude. Another 45,475 native moves lacked a supported proposal. The first shadow arm also had a faster source. Do not attribute its throughput to the detector. Keep DX12 Overlap and native flow as defaults. The game comparison used the coarse diagnostic before adding the dense RGB audit and HPM buffer variant.

Sequence gaps help explain the loss. Across the two complete late runs the renderer skipped over 113 / 116 publication IDs between selections. A gap longer than 80 ms preceded 43 / 48 of those skips. The count of intervals over 80 ms was 58 / 75 on late selection and 2 / 3 on DX12. A skipped ID is not necessarily one full inference, since a publication can reuse work.

### Dense confidence, HPM and reduced-rate controls

The seven fixtures check a planted (3, −2) shift, identity, periodic stripes, unrelated content, a 3½-pixel horizontal shift, a static upper half over a moving lower half and a moving scene with newly exposed strips. All 784,576 in-bounds checks passed on the final fixture run. The half-cell case permits either adjacent winner and produced zero accepted proposals. Retain fractional alignment in the player. With the normal generated HDR scene and two resizes, 350,243 of 480,871 RGB-supported dense candidates passed the full margin test. Of these, 164,372 fell in stationary native tiles and 4,182 disagreed with an active parent vector. This is a useful subset to test on known object motion before giving any of the candidates authority over pixels.

The driver returned `VK_ERROR_FORMAT_NOT_SUPPORTED` for the R8 storage and sampling atlas with block-match and tile usage together. [Vulkan's image creation limits](https://docs.vulkan.org/spec/latest/chapters/resources.html#resources-images) do not guarantee this combination. The failed run selected the fallback and was rejected by the harness. The final `shadow-tile` keeps the atlas in regular device memory. During luminance conversion it also writes interleaved, unmodified FP16 grid pairs to a 1,376,256-byte HPM storage buffer per slot. The dense audit reads those pairs within the same submission. The diagnostic build checks every pair bit for bit, including border cells, before counting candidates.

The HPM resize test checked 1,534 motion frames with zero scratch mismatches. All 674,611,200 proxy components matched exactly. None of 12,008,960 output channels exceeded 0.002 scRGB error, with a maximum of 0.000977. These checks certify the diagnostic path on this fixture. They do not certify the quality of proposed motion if used for rendering.

| Generated 120 Hz HDR, 16 s each way | Timed/s | Median age ms | GPU W | SoC W | mJ/timed | Flagged calls |
|---|---:|---:|---:|---:|---:|---:|
| Dense RGB audit | 59.94 / 58.17 | 40.05 / 40.12 | 2.08 / 2.09 | 26.05 / 27.03 | 435 / 465 | 0 / 43 |
| Same audit with HPM scratch | 59.87 / 58.13 | 40.20 / 40.21 | 2.08 / 2.13 | 25.50 / 26.33 | 426 / 453 | 0 / 37 |

The two short HPM arms had about 2–3% lower whole-SoC energy per matched update. The GPU rail did not improve and neither did delivery rate. Keep this as an experiment. In a separate 12 s sweep, coarse, dense and audited shadow modes delivered 56.2–59.9 timed corrections/s compared with 59.7–59.9 with shadow off. One coarse arm had 48 flagged calls. Power and median age varied by order.

For Half and Half+, the capture thread remains the only owner of cadence, urgent recovery and duplicate handling. A completed pair can be offered before acquisition. Late selection moves only the result take and alignment. Reduced-rate modes reject independent worker pickup in the harness. At 120 Hz, fixed Half deferred 697–701 offers per 12 s run but still had enough inputs for about 60 corrections/s. Late selection shifted the median age from 40.10 / 40.13 to 48.26 / 48.17 ms. SoC energy changed from 429 / 462 to 453 / 425 mJ per timed correction. Neither order justifies changing the default. Each cadence is scored against its own control. The two-keyframe forecast stays off.

```powershell
& $py -B -m scripts.async_vulkan --prime
& $py -B -m scripts.async_duel --modes shadow-check --verify --once --seconds 6
& $py -B -m scripts.async_duel --modes shadow-audit shadow-tile --verify --resize --once --seconds 14
& $py -B -m scripts.async_duel --pid <game-pid> --modes dx12 pickup select shadow --seconds 14
& $py -B -m scripts.async_duel --modes select shadow shadow8 shadow-audit --seconds 12
& $py -B -m scripts.async_duel --modes shadow-audit shadow-tile --seconds 16
& $py -B -m scripts.async_duel --modes half-base half-select half-shadow --seconds 12
& $py -B -m scripts.async_duel --modes adaptive-base adaptive-select adaptive-shadow --seconds 12 --load 5
& $py -B -m scripts.async_duel_report <timing-run-folder>
```

With heavier generated copy pressure (`--load 5`, 17.6–17.8 source calls/s), adaptive Half+ maintained accepted edits throughout the measured display intervals. Late selection improved p95 age from 89.50 / 89.00 to 81.98 / 82.15 ms, but delivered 8.90 / 8.78 timed corrections/s against 8.92 / 8.91 and used 4040 / 4348 against 4115 / 4095 mJ per timed correction. Adding dense observation delivered 8.90 / 8.88 with p95 age back at 89.36 / 88.87 ms. All six arms had zero flagged calls. These are paced generated inputs, not a game result.

Next, use the skipped-ID and display coverage counters to test whether earlier admission of the next capture can smooth the interval between draws. Preserve the age guard, RGB mask and default cadence. Require comparable source rate, improved energy per timed edit and no loss of coverage across both orders before considering a change.

## Presentation pressure and inference admission

The prime source build adds four timing-only variants to the same full-rate `select` path. All retain the original age and motion checks, same input resolution and existing temporal history. None writes preferences. Use `scripts.async_duel` with the modes below. It checks the schedule flags, input ownership and counter relationships and rejects fallback paths.

* `smooth` normally allows one pending present. Once selection intervals or previous waits reach 15 ms, try waiting 1–15 ms for the previous present, with a shorter budget as the gap approaches 45 ms. On timeout the renderer can borrow one additional slot. The penultimate present must retire before it does so. This limits queue depth, not the worst-case duration of a driver call. Acquisition, slot fences and the proxy timeline are still required.
* `admit` leaves presentation alone. If a published edit is still unread under pressure, hold the pending pair for up to 12 ms. A late proxy gets a shorter 1–5 ms window to be replaced. New arrivals can overwrite the mailbox while the inference worker sleeps. The worker wakes on replacement, selection, pause or stop. No wait is added to the rendering thread.
* `paced` combines the two. `trim` restricts borrowing to completed GPU draws and restricts inference holds to old input with a newer capture already armed. The shortened wait ends on replacement, pause, stop or timeout. No stale input is discarded solely because the timer expires.

### Paired game trial

Clair Obscur, B 320 → 384 Full, 2880 × 1800 HDR, window WGC, X2 EE. Five 13 s arms in both orders. Selection p95 covers the full session. Other columns use the matched power window. Age starts when WGC drains the source that produced the correction and ends at a Windows display event. The last column counts the fraction of elapsed time between fresh displays beyond the first 80 ms of each gap. The trace must cover every fresh correction in order. No flagged calls occurred in these windows.

| Mode | Game calls/s | Selection p95 ms | Timed/s | Median age ms | p95 age ms | SoC mJ/timed | Time past 80 ms |
|---|---:|---:|---:|---:|---:|---:|---:|
| DX12 Overlap | 23.71 / 22.88 | 52 / 53 | 22.50 / 22.76 | 85 / 90 | 132 / 132 | 2147 / 2184 | 9.4 / 9.1% |
| Vulkan select | 24.95 / 25.20 | 109 / 108 | 12.91 / 12.65 | 115 / 123 | 204 / 212 | 3670 / 3748 | 24.0 / 24.9% |
| Smooth | 26.69 / 23.15 | 86 / 87 | 13.45 / 12.35 | 139 / 140 | 240 / 257 | 3663 / 3840 | 25.3 / 27.2% |
| Admit | 22.34 / 23.91 | 124 / 108 | 10.17 / 11.89 | 132 / 123 | 182 / 199 | 4605 / 3943 | 29.9 / 26.4% |
| Paced | 22.75 / 22.74 | 87 / 82 | 11.56 / 10.60 | 140 / 137 | 257 / 237 | 4273 / 4434 | 27.9 / 34.9% |

Across the two full runs, combining the controls reduced selection gaps above 80 ms from 88 to 35 and gaps below 10 ms from 137 to 28. Skipped publication IDs fell from 218 to 165. The worker replaced 18 pending inputs during 64 holds. The NPU rail fell from 1.97 / 1.93 W to 1.77 / 1.76 W, but delivery, age and whole-SoC energy per timed correction regressed. The game itself also slowed in these arms. With the inference control alone, none of 74 holds replaced a pending input. These observations motivated the stricter trim trial. Keep the original controls for reproduction.

### Guarding the extra slot

A separate four-arm test (15 s per arm, same game, select → trim → trim → select) found the previous draw fence still busy in 79 / 101 of 100 / 115 expired waits. This indicates GPU work for the preceding frame had not yet retired. It does not distinguish waiting for its dependencies from actual GPU execution. Only 21 / 14 waits qualified for borrowing. The stricter inference rule replaced 9 / 7 pending inputs in 10 / 8 holds.

| Mode | Game calls/s | Timed/s | Median age ms | p95 age ms | SoC mJ/timed | Accepted coverage |
|---|---:|---:|---:|---:|---:|---:|
| Select | 26.75 / 26.08 | 14.82 / 12.29 | 115 / 131 | 207 / 207 | 3284 / 3904 | 97.1 / 89.5% |
| Trim | 23.70 / 25.12 | 10.91 / 12.21 | 130 / 132 | 232 / 232 | 4446 / 3957 | 86.1 / 83.4% |

The source rate differed across arms. Neither short series establishes a game FPS improvement. A lower selection-gap p95 alone cannot justify promotion. Keep DX12 Overlap. The strongest remaining pressure signal here is the preceding draw fence. Time GPU start and finish of that draw alongside compact-input readiness before spending more effort on presentation timeouts.

```powershell
& $py -B -m scripts.async_vulkan --prime
& $py -B -m scripts.async_duel --pid <game-pid> --seconds 13 --modes dx12 select smooth paced admit
& $py -B -m scripts.async_duel --pid <game-pid> --seconds 15 --modes select trim
& $py -B -m scripts.async_duel_report <timing-run-folder>
```

### Generated HDR follow-up under concurrent DX12 drawing

These are generated windows with 32 independent DX12 draws per batch. Source rates vary. Some presentations lack a reliable Windows display event, so timed rates count only confirmed fresh calls. Energy divides the whole SoC integral by that same count. Keep these comparisons separate from the game series.

* `merge` keeps the one-present limit and uses only the stricter input rule from `trim`. It replaced 11 of 27 held inputs. `merge-eco` shortened FastRPC polling from 1,000 to 250 µs and replaced 17 of 28. In mirrored 14 s runs, select delivered 25.20 / 26.18 timed corrections per second, merge 23.96 / 22.72 and merge-eco 25.60 / 22.28. Energy was 2,049 / 2,028, 2,152 / 2,288 and 2,037 / 2,343 mJ per timed correction respectively. Flagged calls varied from 6 to 29 per window. Neither hold policy earns a default.
* `clocks` uses calibrated Vulkan device and QPC timestamps around the proxy and final draw. Read query results after retirement. Match present IDs and CPU call brackets before joining Windows events. The first diagnostic measured median submit-to-start delays of 18.58 / 17.48 ms for proxy / draw, with GPU marker spans of 0.48 / 1.02 ms. The median from draw end to the Windows event was 7.69 ms. Dependencies and preemption can contribute. These intervals overlap and their medians cannot be added.
* `batch-clocks` sends two command buffers in one queue submission after acquisition and selection. The proxy still signals the worker independently. Both host stamps must match inside the call bracket. The normal early proxy must precede that bracket. In a direct comparison the median draw delay after both CPU submission and proxy completion fell from 16.62 to 0.004 ms. But proxy submit-to-start rose from 19.01 to 32.67 ms. Draw end to display barely changed at 7.21 / 7.27 ms. The device calibration bounds were below 0.25 µs in this pair.

The mirrored timing runs below disable the extra GPU timestamp queries. The independent load delivered 55.2–56.0 batches/s. Batching postponed the neural input and lost in both orders.

| Mode | Source calls/s | Source to input observer p50 ms | Timed/s | Median age ms | SoC mJ/timed | Flagged calls |
|---|---:|---:|---:|---:|---:|---:|
| Select | 38.06 / 35.55 | 20.93 / 34.85 | 25.00 / 23.87 | 97 / 101 | 2022 / 2199 | 27 / 19 |
| Batch | 30.43 / 33.51 | 54.90 / 53.28 | 15.53 / 19.24 | 146 / 130 | 3334 / 2687 | 22 / 22 |

Keep early proxy submission and late correction selection as the Vulkan reference. Next isolate how much of proxy readiness depends on the prior draw by producing the compact input on the capture side. Compare the dependency cost, display age, source rate and joules per confirmed correction against this reference before considering a switch.

### Resize and reference integrity

A generated merge resize run failed with 297,646 mismatched proxy components out of 125,632,512 (maximum error 0.493408). Sampled output passed. The harness rejected the run. Two immediate repeats passed before any change, so the cause remains uncertain. Verification now records the independent WGC reference copy before the shared capture fence and resource release. A mismatch logs frame and slot information. This copy runs only for verification.

Four subsequent runs with two resizes each (merge, trim, batch, merge) matched all 509,165,568 proxy components. Of 11,288,448 sampled output channels, none exceeded 0.002 absolute error, with a maximum of 0.0009765625. Do not include verification runs in performance reports.

```powershell
& $py -B -m scripts.async_duel --graphics 1 --seconds 14 --modes select merge merge-eco
& $py -B -m scripts.async_duel --graphics 1 --seconds 13 --once --modes clocks batch-clocks
& $py -B -m scripts.async_duel --graphics 1 --seconds 13 --modes select batch
& $py -B -m scripts.async_duel --graphics 1 --verify --resize --once --modes batch merge
```

## Capture-side neural input

The source lab can generate the compact FP16 input with the D3D11 capture device before Vulkan acquires a presentation image. The normal Vulkan reference still runs the proxy on the graphics queue. DX12 Overlap remains the production path. No preference is installed.

### Resource ownership

1. Check the previous draw fence and the CPU observer lease before reusing any of three slots. The shared HDR source and compact grid are separate D3D12 allocations on the capture adapter. Open both on D3D11 and import both as sampled Vulkan images.
2. Draw the existing two-grid HLSL proxy directly into the slot's compact render target. Copy just that grid to a D3D11 staging texture for the CPU. Copy the WGC source to the full-size shared texture. Signal a shared timeline and flush before returning the WGC frame. The split experiment adds an earlier value after the compact copy. Only the observer can use this value. Vulkan always waits for the full-frame signal.
3. The independent observer waits on that timeline, leases the matching slot and maps its staging texture. It respects row pitch, publishes a contiguous CPU snapshot and offers it to the neural mailbox. The [D3D11 context uses multithread protection](https://learn.microsoft.com/en-us/windows/win32/api/d3d11_4/nn-d3d11_4-id3d11multithread) for the cross-thread map and unmap. Teardown joins the observer before restoring the previous protection setting.
4. Vulkan selects the latest correction after presentation admission. One queue submission acquires both images from the external owner, refines motion, reconstructs the HDR output and releases both images. No second compact calculation is needed. The slot fence controls recycling. Present completion uses the [per-image semaphore pattern](https://docs.vulkan.org/guide/latest/swapchain_semaphore_reuse.html).

| Runner mode | Change from the reference |
|---|---|
| `select` | Vulkan proxy before acquisition, then late selection and a separate draw |
| `capture` | D3D11 proxy, one pending presentation |
| `capture-ahead` | Same, up to two pending presentations |
| `capture-split` | Two pending, earlier compact timeline signal |
| `capture-eco`, `capture-ahead-eco`, `capture-split-eco` | Corresponding route with the RPC poll budget set to 250 µs |
| `capture-on12` | Two pending, single signal, D3D11On12 capture device. Still copies WGC |
| `capture-hint` | Two pending, single signal, process-local +1 scheduling hint on the D3D11 capture device |

### Clair Obscur, 2880 × 1800 HDR

X2 Elite Extreme, B 320 → 384 Async Full with Local Motion, ten 13 s runs. Order was DX12, capture-ahead, select, capture-split, capture-split-eco and reverse. These are short measurements of a moving scene. Only counters were collected. All measured presentation calls had Windows timings, with zero flagged calls. Timed/s counts fresh corrections with a display event. Gross energy includes the game. Source rates differ, and the display clock excludes physical panel response.

| Mode | Game calls/s | Timed/s | Median age ms | p95 age ms | SoC W | J/timed |
|---|---:|---:|---:|---:|---:|---:|
| DX12 Overlap | 24.25 / 23.46 | 23.25 / 21.72 | 82 / 89 | 133 / 132 | 49.25 / 46.59 | 2.12 / 2.14 |
| Select | 24.82 / 22.92 | 12.04 / 11.52 | 130 / 124 | 232 / 223 | 46.96 / 46.23 | 3.90 / 4.01 |
| Capture-ahead | 22.72 / 22.40 | 11.05 / 11.26 | 107 / 123 | 199 / 182 | 47.23 / 46.47 | 4.28 / 4.13 |
| Capture-split | 22.56 / 22.59 | 9.92 / 10.92 | 107 / 129 | 224 / 215 | 47.46 / 47.41 | 4.78 / 4.34 |
| Capture-split-eco | 22.13 / 25.32 | 10.20 / 13.41 | 132 / 115 | 190 / 256 | 46.54 / 46.25 | 4.56 / 3.45 |

Capture-ahead cut selection intervals longer than 80 ms from 52 / 46 to 14 / 15. Its p95 selection interval fell from 116 / 117 to 79 / 81 ms. Yet it consumed 147 / 254 and 146 / 251 published corrections. DX12 consumed 274 / 288 and 276 / 288. Most skipped publication IDs on capture-ahead occurred during selection intervals shorter than or equal to 80 ms. Reducing rare stalls alone cannot make up the delivery deficit. The split signal and shorter RPC polling did not consistently improve it.

The report now follows identical confirmed correction IDs through each stage and computes additive means. In the first pair the average capture-ahead age was 119.9 ms against 87.5 ms on DX12. Source drain through inference start took 22.8 versus 3.2 ms. Inference took 17.5 versus 17.6 ms. Publication through Windows display took 79.3 versus 66.3 ms. In the reverse pair the corresponding input delays were 28.4 versus 2.6 ms. Submission markers differ by route, so compare the sum of selection and display. Accounting for elapsed time cannot identify which WDDM context owned the GPU during each wait.

At the rates measured here an absolute limit follows from the one-correction-per-presentation policy. Even if every capture-ahead publication had been used, 505 publications in about 26 seconds could not supply the 550 corrections DX12 consumed in the same nominal duration. Closing the gap requires both earlier input delivery and more consistent selection. This is a bound for the recorded workload and policy, not a limit of Vulkan itself.

### Adreno references and remaining constraints

* The [Snapdragon Game Studios sample](https://github.com/SnapdragonGameStudios/adreno-gpu-vulkan-code-sample-framework/blob/main/samples/cooperative_matrix/code/main/application.cpp#L557-L588) chains its HUD and final blit with semaphores. It controls both passes. [MangoHud](https://github.com/flightlessmango/MangoHud/blob/master/src/vulkan.cpp#L1590-L1638) integrates at the application's present call. HexEn is an external WGC consumer with a separate presentation surface. Only a cooperating renderer can provide that same producer dependency without intercepting the game.
* On this native Adreno X2-90 driver (Vulkan 1.4.351, compiler E17.52.12.00), the local surface probe reports weighted sampling, box filtering and block matching [v1](https://docs.vulkan.org/refpages/latest/refpages/source/VK_QCOM_image_processing.html) and [v2](https://docs.vulkan.org/refpages/latest/refpages/source/VK_QCOM_image_processing2.html). The [v3](https://docs.vulkan.org/refpages/latest/refpages/source/VK_QCOM_image_processing3.html) linear gather feature is present. Extended gather modes and extended clamp-to-edge are absent. Feature checks matter even when the extension name appears. These operations could accelerate matching inside a batch but do not authorize access to a pending WGC texture.
* The 15.625 MiB tile heap reports `queueSubmitBoundary=false`. [Qualcomm's HPM guidance](https://www.qualcomm.com/developer/blog/2026/05/high-performance-memory-extension-optimize-memory) and [sample](https://github.com/qualcomm/qhwi/blob/main/examples/qcom_tile_memory_heap/README.md) describe transient resources. The approximately 1.22 MiB grid fits, but must cross the capture, observer and render boundaries. HPM cannot preserve it there. The full FP16 frame alone occupies 39.55 MiB.
* DX12 checked out 301 / 297 WGC surfaces directly through [11On12](https://learn.microsoft.com/en-us/windows/win32/api/d3d11on12/nf-d3d11on12-id3d11on12device2-unwrapunderlyingresource). Each Vulkan arm still copies the full source and waits for an external handoff. The local WGC probe supports NT handle export. [Creating that handle](https://learn.microsoft.com/en-us/windows/win32/api/dxgi1_2/nf-dxgi1_2-idxgiresource1-createsharedhandle) alone does not synchronize reuse. The [WGC frame lifetime](https://learn.microsoft.com/en-us/windows/uwp/audio-video-camera/screen-capture) ends on return to the pool. A zero-copy experiment must demonstrate safe ownership and timely retirement before returning the frame. The cost of the full copy alone was not isolated in this series.

### Verification and controls

The first capture prototype rendered to a private compact texture, then copied it to a shared texture and staging. Its two generated resize runs matched 259,227,648 proxy components. The first direct-render revision failed the independent CPU check on every component. The WRL address-of operator had cleared the target as an output argument. The corrected version takes the actual address and rejects a missing target. Compare both input and output on every new path. A final-output comparison alone failed to catch that broken input.

The direct capture-ahead and capture-split builds matched all 244,187,136 proxy components across two resize tests with concurrent graphics load. The capture-hint and capture-on12 controls matched an additional 237,551,616. Across these four direct checks, zero sampled channels exceeded 0.002 absolute error and the maximum was 0.0009765625. Generated checks include readbacks and two resizes each. No game images are collected. The first DX12 game arm ended Hot and the other nine ended Warm. The original game swapchain was largely marked dropped underneath the opaque overlay. Use game submission cadence and overlay display events separately.

```powershell
& $py -B -m scripts.async_vulkan --prime
& $py -B -m scripts.async_duel --modes capture-ahead capture-split --verify --resize --seconds 13 --once --graphics 1
& $py -B -m scripts.async_duel --modes capture-hint capture-on12 --verify --resize --seconds 13 --once --graphics 1
& $py -B -m scripts.async_duel --pid <game-pid> --modes dx12 capture-ahead select capture-split capture-split-eco --seconds 13
& $py -B -m scripts.async_duel --modes dx12 capture-on12 capture-ahead capture-hint --seconds 13 --graphics 1
& $py -B -m scripts.async_duel_report <timing-run-folder>
```

### Isolating the capture device

The same 2880 × 1800 HDR generated window ran beside an independent DX12 draw producer (55.8–56.4 batches/s). Two 13 s rounds in reverse orders. All arms ended Hot. The overlay traces had 0–16 flagged calls per window. Treat the following as timed subsets. These are separate from the game measurements.

| Mode | Source/s | Timed/s | p95 age ms | SoC W | J/timed |
|---|---:|---:|---:|---:|---:|
| DX12 Overlap | 34.0 / 31.1 | 26.54 / 22.02 | 159 / 167 | 55.16 / 50.10 | 2.08 / 2.28 |
| Capture-on12 | 34.0 / 34.1 | 24.10 / 25.23 | 164 / 169 | 51.22 / 51.72 | 2.13 / 2.05 |
| Capture-ahead | 34.0 / 34.3 | 23.58 / 24.64 | 177 / 184 | 51.23 / 51.78 | 2.17 / 2.10 |
| Capture-hint | 34.4 / 31.1 | 22.85 / 19.65 | 183 / 189 | 52.01 / 50.88 | 2.28 / 2.59 |

Holding the presentation schedule and shader fixed, D3D11On12 improved throughput, tail age and energy per timed correction against ordinary D3D11 capture in both orders. Only the second round beat DX12 on throughput and J/timed. The first DX12 arm drew 5 W more than the second. Do not promote on that comparison. The scheduling hint did worse than the ordinary capture path on all three metrics in both rounds.

### Sustained 120 Hz control

With the independent drawing process removed, use `--modes dx12 capture-on12 --seconds 41 --load 3`. The generated HDR source ran at 119.3–119.7 calls/s. All four arms ended Cool with zero flagged overlay calls.

| Mode | Timed/s | Median age ms | p95 age ms | SoC W | GPU W | Memory W | mJ/timed |
|---|---:|---:|---:|---:|---:|---:|---:|
| DX12 | 60.23 / 59.92 | 39.84 / 39.87 | 48.38 / 49.96 | 24.29 / 23.54 | 1.36 / 1.33 | 2.16 / 2.11 | 403 / 393 |
| Capture-on12 | 59.94 / 59.98 | 40.21 / 40.16 | 56.30 / 48.59 | 25.27 / 25.33 | 1.63 / 1.61 | 2.47 / 2.47 | 422 / 422 |

Vulkan consumed 4,868 of 4,874 publications. The capture side can feed the network at full throughput in this workload. Inference averaged 16.4 ms on both paths. Vulkan's extra energy coincided with higher readings on the GPU and memory rails in both orders. At 119.5 calls/s, one extra 2880 × 1800 FP16 copy represents about 4.96 GB/s of payload before counting both reads and writes. This is a traffic estimate, not a DRAM counter. The driver can compress or cache data.

### Final game confirmation and decision

The generated workload favored the D3D11On12 capture device among the Vulkan controls. A separate foreground Clair Obscur run used `--pid <game-pid> --seconds 13 --modes dx12 capture-on12` in both orders. All four arms ended Warm. There were no flagged overlay calls in the measured windows. Game calls are submissions. Windows overlay timings stop before panel response.

| Mode | Game calls/s | Game gap p95 ms | Timed/s | Median age ms | p95 age ms | SoC W | J/timed |
|---|---:|---:|---:|---:|---:|---:|---:|
| DX12 Overlap | 22.69 / 23.68 | 55.2 / 49.5 | 20.95 / 21.70 | 89.7 / 90.1 | 140.4 / 140.2 | 45.76 / 46.59 | 2.18 / 2.15 |
| Vulkan capture-on12 | 22.54 / 23.71 | 53.7 / 50.4 | 11.64 / 11.67 | 130.8 / 128.9 | 213.4 / 215.0 | 46.50 / 47.13 | 3.99 / 4.04 |

| Mean stage on confirmed fresh calls, ms | DX12 Overlap | Vulkan capture-on12 |
|---|---:|---:|
| Source drain to offer | 4.2 / 5.1 | 24.5 / 20.7 |
| Offer to inference | 0.6 / 0.2 | 7.0 / 7.2 |
| Inference | 17.7 / 17.8 | 17.3 / 17.4 |
| Completion to publication | 0.4 / 0.4 | 0.3 / 0.4 |
| Publication through display | 70.7 / 72.9 | 81.6 / 80.1 |
| Total | 93.5 / 96.3 | 130.6 / 125.8 |

Across both full sessions Vulkan consumed 325 of 536 published corrections and DX12 consumed 531 of 562. Only 14 of 209 skipped Vulkan IDs fell across selection intervals above 80 ms. The biggest measured delay is already present before inference. Even eliminating all 17.4 ms of Vulkan inference from the same correction journeys would leave their mean age above DX12. That arithmetic holds for a fixed trace. A different scheduler could change which corrections meet a deadline.

**Decision.** Keep DX12 Overlap. Keep capture-on12 as a source-only control. On this driver the WGC copy, queue dependencies, worker delivery and separate presentation surface remain in the Vulkan path. The timings isolate the interval containing the loss but do not assign that entire interval to the copy. Another shader microbenchmark cannot settle this. The decisive next experiment is a cooperating producer that supplies an immutable shared image and ready fence, with explicit consumer retirement before reuse. Compare both renderers against identical source IDs. Without such a handoff or an equivalent validated WGC lifetime scheme there is no evidence for a Vulkan promotion.

## Direct Vulkan import of Windows capture frames

Source lab only. This removes the full-frame GPU copy from Window WGC into the Vulkan renderer. Windows still produces a capture surface, HexEn still creates a small grid for Hexagon, and the finished image still goes to a separate scRGB swapchain. This path neither intercepts the game nor claims zero cost for Windows capture.

### What the two backends already share

| Contention control | DX12 Overlap | Vulkan lab |
|---|---|---|
| Window input | Direct 11On12 checkout and return | Direct WGC NT handle import or the copied reference |
| Compact neural input | Split graphics and asynchronous compute with workload-aware routing | Capture-side D3D11, primary graphics queue, second graphics queue or dedicated compute. Fixed per trial |
| Inference during presentation waits | Ready proxy admission under the original slot deadline | Early proxy submission, timeline observer and independent mailbox pickup, followed by late correction selection |
| Backpressure | Predictive slot admission, repeated-timeout backoff and fallback | FIFO with present IDs, one or two pending presents, experimental bounded waits and inference holds. No equivalent adaptive queue policy |
| Composition | Specialized final shader and DXGI waitable presentation | Compute or fullscreen fragment resolve, local motion, optional direct packing and transient tile-memory trials |
| Refresh and diagnostics | Refresh phase experiment, admission and GPU queue clocks | Calibrated GPU markers, Windows presentation joins and selection clocks. The DX12 Phase Lock controller is not active |
| Energy | Shared player power policy, thermal governor and rail telemetry | Same shared policies, plus fixed polling tests and Qualcomm HPM controls |

The older `second` and `compute` controls used a private full-size copy. Under the earlier generated draw workload neither improved median display age. Compute here refers to moving the **proxy** to the compute-only family. Final rendering and presentation stay on the graphics queue. The worker cannot infer until its input is available and the final pass must have a valid grid for motion. A second queue does not establish hardware concurrency.

### Ownership and failure handling

* The executable requires a shared, unkeyed, single-sample FP16 WGC window. It checks the native adapter, handle import support and actual surface dimensions. The sampled region can be smaller than the allocation during a resize. All source reads use the crop origin.
* [DXGI permits one NT handle export per resource](https://learn.microsoft.com/en-us/windows/win32/api/dxgi1_2/nf-dxgi1_2-idxgiresource1-createsharedhandle). A private COM token owns the handle without retaining the source texture. The renderer caches bounded [D3D11 texture imports](https://docs.vulkan.org/refpages/latest/refpages/source/VkExternalMemoryHandleTypeFlagBits.html) by token, binds the current image to a retired descriptor set and waits on the capture timeline. No numeric handle or pointer is used as a persistent identity.
* The renderer holds the checked-out [Windows capture frame](https://learn.microsoft.com/en-us/windows/uwp/audio-video-camera/screen-capture) through external acquisition, any graphics/compute ownership transfer, the final read and release to the external owner. Only the final draw fence authorizes returning it. A ready neural input or a successful present call alone cannot do so. Completed leases retire in order. At least one pool credit is reserved before waiting for the next frame. A bounded wait protects that credit. Capture stops and resizes drain outstanding leases, and device teardown waits for submitted work.
* `--verify` uses independent full-size references and sampled output readback on generated content. Timed runs exclude these reads. A fallback, wrong lane, incomplete return, unexpected pool depth or any full-frame copy disqualifies a direct timing run. The comparison page reports imports, frames returned, peak concurrent leases and pool wait time.

| Mode | Producer and schedule | WGC buffers |
|---|---|---:|
| `dx12`, `dx12-three` | Overlap, direct DX12 | 2, 3 |
| `capture-ahead`, `capture-three` | Private full-frame copy and D3D11 compact grid | 2, 3 |
| `zero-two`, `zero` | Direct WGC import and D3D11 compact grid | 2, 3 |
| `zero-on12` | Direct import with D3D11On12 capture and capture-side grid | 3 |
| `zero-gfx` | Direct import and Vulkan proxy on the rendering queue | 3 |
| `zero-second` | Same with a second queue in the graphics family | 3 |
| `zero-compute` | Same with a compute-only family and an explicit transfer back to graphics | 3 |

All direct modes use independent worker pickup, late selection, two pending presentations at most, and the existing FP16 reconstruction and Local Motion paths. They require a timed Full-rate session with no saved preferences. The shipping player keeps DX12 Overlap.

### Direct import measurements on X2 Elite Extreme

The generated 2880 × 1800 HDR window exercised two size changes on each of `zero`, `zero-gfx`, `zero-second` and `zero-compute` under competing graphics work. All 2,333 leases returned. The compact grids matched exactly across 676,380,672 components. No sampled channel exceeded 0.002 across 18,373,728 output checks. The largest absolute difference was 0.0009765625. Separate constant-size checks also passed with two buffers and with 11On12 capture.

The first mirrored sweep used 12 seconds per schedule. Each range covers two runs. Fresh/s counts distinct corrections with a Windows display timestamp, excluding repeated displays of the same correction. Energy divides measured SoC rail energy by that count. It includes the generator and concurrent workload. These rates are neither game FPS nor an estimate of overlay-only power.

| Schedule | Fresh/s | J per fresh | Median age (ms) | Flagged calls across both |
|---|---:|---:|---:|---:|
| DX12 Overlap | 35.22–37.25 | 1.42–1.46 | 61.3–62.7 | 0 |
| Copied D3D11 grid, three buffers | 44.58–45.16 | 1.22–1.22 | 63.8–64.7 | 5 |
| Direct D3D11 grid | 44.68–46.55 | 1.15–1.25 | 63.3–63.5 | 22 |
| Direct graphics | 45.62–46.69 | 1.18–1.20 | 66.1–66.7 | 1 |
| Direct second graphics | 45.56–46.55 | 1.18–1.18 | 65.2–65.2 | 0 |
| Direct compute | 45.84–47.20 | 1.13–1.18 | 64.4–65.7 | 0 |

The four direct schedules returned all 5,206 timed leases with zero local full-frame copies, importing three images per run. The copied control logged 1,291 copies for 1,291 frames. With the D3D11 grid held constant, direct import did not consistently improve both throughput and energy. The Vulkan queue schedules were close to one another. The stronger result against DX12 concerns the entire schedule, including when a finished correction is selected.

```powershell
.\.venv\Scripts\python.exe -m scripts.async_vulkan --prime
.\.venv\Scripts\python.exe -m scripts.async_duel --modes zero zero-gfx zero-second zero-compute --graphics 1 --resize --verify --once --seconds 13
.\.venv\Scripts\python.exe -m scripts.async_duel --modes dx12 dx12-three zero-compute --graphics 1 --seconds 13
# Pass the printed timing directory to scripts.async_duel_report
```

### Matched capture depth under graphics contention

A separate 13-second sweep in both orders compared two and three real WGC buffers on DX12 against direct Vulkan compute. All six sessions had display timestamps for every measured call, no flagged calls and a Hot governor reading at the end. Source rates were 55.1–56.0 Hz. The concurrent draw producer completed 51.9–52.1 batches/s with Vulkan and 52.6–53.0 with DX12, so competing work was slightly slower under Vulkan.

| Path | Fresh/s | SoC W | J per fresh | Median display gap (ms) | Median age (ms) | p95 age (ms) |
|---|---:|---:|---:|---:|---:|---:|
| DX12, two | 33.97 / 35.04 | 55.20 / 52.73 | 1.625 / 1.505 | 33.3 / 33.3 | 62.5 / 64.4 | 84.4 / 91.6 |
| DX12, three | 36.62 / 36.07 | 55.02 / 52.63 | 1.502 / 1.459 | 33.2 / 32.9 | 62.5 / 61.3 | 91.6 / 84.6 |
| Vulkan compute, three | 45.13 / 45.86 | 55.95 / 54.14 | 1.240 / 1.181 | 17.2 / 17.2 | 64.7 / 65.5 | 84.4 / 83.3 |

At equal pool depth, Vulkan delivered 25% more distinct corrections with 18% less SoC energy per correction across the two run means. Median gaps fell, while p95 gaps remained near 42 ms. All 1,422 direct frames retired without a copy or pool wait. The faster input stage (6.5 vs 13.6 ms) came with longer mailbox (7.0 vs 2.9 ms), selection (8.4 vs 6.0 ms) and call-to-display times (26.1 vs 22.2 ms). Median age increased about 3 ms and total SoC draw rose 1.2 W. The benefit is specific to throughput and energy per correction under this generated load.

### Direct compute in Clair Obscur

Six focused 12-second windows, 2880 × 1800 borderless HDR, Full B `2x_320_384`, Local Motion, both orders. No injected load or image collection. All measured overlay calls had unflagged display timestamps. The first stock DX12 run overlapped the end of regression testing and is excluded from this table. The two three-buffer controls and both Vulkan windows measured after the tests finished. The second sweep had the closest game present rates.

| Sweep and path | Game presents/s | Fresh/s | SoC W | J per fresh | Median age (ms) | p95 age (ms) |
|---|---:|---:|---:|---:|---:|---:|
| First Vulkan compute | 23.35 | 12.47 | 46.06 | 3.693 | 123.3 | 223.5 |
| First DX12, three | 25.27 | 26.13 | 46.76 | 1.790 | 81.6 | 123.5 |
| Reverse DX12, three | 22.84 | 21.63 | 45.45 | 2.101 | 89.9 | 138.6 |
| Reverse Vulkan compute | 22.65 | 10.38 | 43.59 | 4.201 | 123.7 | 189.8 |
| Reverse DX12, two | 22.92 | 21.44 | 44.89 | 2.094 | 90.3 | 140.1 |

Game presents span the entire session. Fresh/s and power use the shorter common rail and overlay window. The game and overlay counters do not measure the same events. The nearly equal game cadence in the reverse sweep makes it the stronger comparison.

* Both Vulkan runs together retired all 534 direct frames with six imports, no local source copies and no explicit WGC pool waits. The renderer selected 274 of 478 published corrections, compared with 536 of 552 for three-buffer DX12. Only 14 of the 200 intermediate Vulkan publications skipped between selections followed gaps longer than 80 ms.
* For the reverse three-buffer trials, the confirmed corrections spent an average of 24.9 ms on the way to inference with Vulkan and 3.8 ms with DX12. The networks took 17.3 and 17.7 ms. The presentation call through Windows display took 63.5 and 44.9 ms. The different API brackets include submission work. These timings do not isolate a Windows compositor delay.
* Across **all** Vulkan input deliveries in the trimmed reverse window, the median time to observe a ready grid was 38.6 ms. The next step from observation to queueing took 0.11 ms. Faster worker polling alone has little room to recover the loss.

Keep DX12 Overlap as the player default. Retain direct Vulkan as an opt-in source experiment. Next compare direct graphics, capture-side and compute on the same low-rate workload with calibrated proxy start and end timestamps. Determine whether the delay comes before GPU execution or during the dispatch before selecting a queue automatically. The generated result alone cannot justify an FPS threshold.

## Direct queue dispatch and predictive admission

These source-only tests use the prime build, three WGC buffers, direct FP16 import, two outstanding presents at most and Full B 320 → 384 with Local Motion. No settings are saved. The shipping player still selects DX12 Overlap.

### Calibrated dispatch in Clair Obscur

The `-time` schedules use Vulkan device and QPC calibration, masking each family's timestamp width separately. Four queries per slot surround the proxy and final draw. The existing final fence protects query reuse. The reader rejects incomplete or ambiguous joins, calibration uncertainty of 0.25 ms or more, clock order violations and displays earlier than GPU completion. It reports overlapping marker intervals, which do not establish simultaneous execution. The time before a marker includes capture dependencies, driver and scheduling delay. The markers do not separate those causes.

Two 13-second passes in opposite orders at 2880 × 1800 borderless HDR. Each entry gives the first and reverse passes. All six runs had complete display-event coverage over the common power window. The instrumented runs serve as diagnostics only.

| Proxy queue | Submit to first marker p50 (ms) | p95 (ms) | Proxy span p50 (ms) | Draw submit to start p50 (ms) | Fresh/s | J per fresh |
|---|---:|---:|---:|---:|---:|---:|
| Graphics | 39.16 / 33.90 | 112.67 / 102.35 | 0.66 / 0.67 | 36.71 / 28.17 | 10.53 / 13.37 | 4.45 / 3.49 |
| Second graphics | 34.58 / 34.32 | 83.62 / 83.24 | 0.65 / 0.67 | 35.47 / 35.84 | 12.06 / 11.02 | 3.87 / 4.19 |
| Compute | 33.96 / 34.99 | 78.28 / 81.27 | 0.64 / 0.67 | 34.43 / 36.34 | 11.29 / 10.91 | 4.02 / 4.27 |

All six medians for GPU end to worker observation were 0.05–0.08 ms. All p95 proxy overlaps with the previous draw were zero. The faster reverse graphics trial also had higher game cadence (26.75 vs 23.14–23.80 presents/s for compute and second graphics). No queue uniformly won. The highest cost occurred before the GPU reached the first marker, with a separate long tail after the final draw.

### Automatic queue and worker controls

* `zero-auto` opens only available queue families and starts on compute when available. The render thread measures time per fresh accepted selection with penalties for old corrections, rejected regions and long intervals. Each queue gets three settling frames and at least 24 measured selections over at least half a second. Switching the incumbent requires an 8% score improvement. Two windows of changed behavior reopen trials. The controller uses pre-display feedback and has no direct rail input.
* A queue change keeps the swapchain, capture pool and neural state. A timeline dependency orders the new proxy signal behind its predecessor across queues. Only the compute-only path transfers image ownership to the graphics family. A frame uses the same chosen route from submission to release.
* `zero-auto-admit` and `zero-compute-admit` estimate the next selection and input arrival after the existing power cap. Only a newer capture already in flight can trigger a wait. When the current selection is already out of reach, budget against the next one. Selection, replacement and pause wake the worker. The wait is bounded by available slack, a third of expected work and 6 ms. A miss backs off for 2 through 32 offers. The render thread never waits for this policy. An already finished newer ticket can supersede an older one before CPU unpacking.
* `zero-auto-pack` tests direct NEON writes into the retired slot's coherent guide and correction buffers. `zero-auto-on12` changes the capture device to D3D11On12 while keeping the Vulkan proxy. Both are isolated controls.

### Generated HDR controls

Two 12-second passes per mode ran under an independent graphics load at 55.0–55.9 batches/s. The input varied between 32.7 and 39.2 Hz. The packing and capture-device comparisons below use automatic queue selection with admission off. Direct packing saved approximately 507 / 470 MiB of explicit CPU copies over the full runs but did not improve energy per fresh correction. D3D11On12 capture improved the first median age, then lost throughput and efficiency in the reverse run. Neither is enabled automatically.

| Path | Timed fresh/s | J per fresh | Median age (ms) |
|---|---:|---:|---:|
| Fixed compute | 30.68 / 24.15 | 1.66 / 2.11 | 83.6 / 98.3 |
| Automatic | 28.12 / 27.55 | 1.77 / 1.87 | 94.6 / 90.4 |
| Automatic with direct packing | 26.29 / 25.81 | 1.95 / 1.98 | 97.5 / 98.5 |
| Automatic with 11On12 capture | 28.68 / 25.12 | 1.77 / 2.08 | 84.5 / 92.4 |

The initial admission experiment rarely acted. Most game samples had the thermal ceiling enabled. In the instrumented compute runs, when the next captured source already existed by the older grid's delivery, the median next delivery followed in about 0.65 ms. The next selection was only 4–5 ms away. This led to the revised policy above, which runs after any cap delay and considers the following selection if inference cannot meet the imminent one.

```powershell
$py = ".\.venv\Scripts\python.exe"
& $py -B -m scripts.async_vulkan --prime
& $py -B -m scripts.async_duel --modes zero-gfx-time zero-compute-time zero-second-time --graphics 1 --seconds 13
& $py -B -m scripts.async_duel --modes zero-auto-admit zero-compute-admit --graphics 1 --verify --resize --once --seconds 14
& $py -B -m scripts.async_duel --modes zero-compute zero-compute-admit zero-auto zero-auto-admit --graphics 1 --seconds 12
```

Run `scripts.async_duel_report` on each timed directory. For gameplay use `--pid` with the foreground game process ID in place of `--graphics 1`. The runner rejects game verification, resizing and injected load.

The final generated HDR verification changed size twice and returned all 393 captured frames across 12 live queue switches. The three queues handled 108, 154 and 131 frames respectively. The worker accepted a replacement during 18 of 28 holds. Three additional superseded inputs were skipped before unpack. All 118,112,256 checked proxy components matched exactly, and no sampled channel out of 3,062,288 differed by more than 0.002 (peak 0.00048828125). This checks the math for the selected correction. It cannot establish that different temporal selections look identical during gameplay.

### Where the stutter shows up

The installed PresentMon SDK identifies mode 8 as hardware-composed independent flip. All 1,137 measured overlay calls across the six instrumented game windows reported that mode, with no flagged drops. This is evidence of hardware presentation in these windows. [Windows controls plane allocation](https://learn.microsoft.com/en-us/windows/win32/direct3ddxgi/for-best-performance--use-dxgi-flip-model), and this measurement cannot identify the physical plane or panel response.

The 95th percentile of the game's submission interval was 44–52 ms. The 95th percentile between displayed overlay frames was 100–125 ms and between new displayed corrections it was 142–167 ms. Of 1,131 adjacent overlay intervals, 504 were shorter than 12 ms and 238 lasted at least 80 ms. Of the latter, 228 touched a short interval. Timing the distinct streams separately exposes the uneven output even when the reported drop count is zero. Only complete, strictly increasing display sequences qualify for these counts.

The final generated admission sweep saw 52 replacements during 78 holds plus five superseded tickets before unpacking. Three of the eight arms lacked sufficient Windows event coverage. Some others had flagged events. Exclude that sweep from claims about displayed cadence, energy per displayed correction or promotion.

### Final uninstrumented game comparison

Eight focused 12-second Clair Obscur sessions, 2880 × 1800 HDR in the same configuration, in forward and reverse order. GPU queries were off. Whole-session counts include 2,171 direct frames, zero local capture copies, zero explicit pool waits and 14 automatic route changes. The common sensor windows contained 1,307 matched mode-8 overlay presentations with no flagged calls. Each paired number below is first / reverse.

| Policy | Source/s | Fresh/s | SoC W | J per fresh | Age p50 ms | Fresh gap p95 ms | Enhanced time % |
|---|---:|---:|---:|---:|---:|---:|---:|
| Compute | 22.67 / 24.82 | 11.48 / 11.35 | 47.49 / 46.62 | 4.14 / 4.11 | 129.8 / 128.7 | 166 / 167 | 96.4 / 92.3 |
| Compute with admission | 22.12 / 24.79 | 10.49 / 12.04 | 46.33 / 46.13 | 4.42 / 3.83 | 115.2 / 122.9 | 175 / 159 | 93.0 / 94.4 |
| Automatic | 23.43 / 24.12 | 11.50 / 10.07 | 47.04 / 46.78 | 4.09 / 4.64 | 107.5 / 123.1 | 192 / 225 | 95.7 / 82.5 |
| Automatic with admission | 24.09 / 26.64 | 12.33 / 12.89 | 45.85 / 47.47 | 3.72 / 3.68 | 123.7 / 145.5 | 141 / 167 | 94.7 / 95.6 |

The worker replaced 127 inputs in 147 holds. Automatic admission used 291 of 445 published corrections against 271 of 471 without admission. No pre-unpack skips occurred in these game runs. The improvement in fresh throughput and energy per fresh correction repeated, but the source also ran faster and median age increased in both passes. SoC draw and coverage did not improve consistently. Keep these policies in the lab.

Across the two game comparisons, 482 of 507 intervals of at least 80 ms touched a sub-12 ms interval. The six instrumented runs and eight uninstrumented runs measure different workloads, so this pooled count describes the common burst pattern only. Protect against exposing a stale base frame while trying to regularize effect updates. Next isolate capture-fence readiness from queue dispatch and compare admission before the second outstanding present against unconditional depth two, with display age, coverage and long holds as gates.

## Capture fence and final pass scheduling

### Separating producer readiness from GPU start

The direct `-time` runs check the shared D3D11 fence just before proxy submission. Pending submissions also have an independent host observer for the imported timeline. The observer records the last known pending stamp and an upper bound on completion. It never delays the display thread to obtain a timestamp. Ordinary runs have no diagnostic observer, GPU queries or readiness polling. Capture ownership, the native GPU semaphore wait, and the final retirement fence remain mandatory.

For each presentation ID the report bounds the delay from the later of submission and readiness to the first proxy marker, allowing for calibration uncertainty. A delayed observer wake cannot prove a scheduling delay. The interval includes driver work, synchronization inside the submission, and other queued work. It cannot be assigned entirely to the Windows GPU scheduler. These checks measure the producer fence **after** Windows Graphics Capture has delivered the source. They cannot rule out upstream capture latency.

With the game closed, the generated 2880 × 1800 HDR producer and a competing DX12 drawing queue ran once per schedule for 11 seconds. All 622 scored inputs had already signaled by submission. The first two exploratory sweeps also had a background game and are excluded.

| Proxy queue | Ready at submit | Ready confirmed within p95 (ms) | After-ready p50 / p95 (ms) | Proxy span p50 (ms) |
|---|---:|---:|---:|---:|
| Compute | 223 / 223 | 0.098 | 16.73 / 50.44 | 0.47 |
| Second graphics | 212 / 212 | 0.107 | 16.78 / 66.01 | 0.48 |
| Graphics | 187 / 187 | 0.103 | 19.17 / 69.66 | 0.48 |

A second conservative bound starts only once submission, capture readiness **and** the previous HexEn draw have all completed. It excludes possible overlap even across separate GPU queues. The remaining compute delay was 0.57 ms at the median and 35.55 ms at p95. The corresponding second-graphics figures were 0.35 / 34.67 ms and graphics 16.68 / 67.08 ms. A prior draw can overlap much of the common wait. A long tail remains even when that entire interval is excluded.

Without the competing DX12 queue at interval 1, compute had 727 / 727 fences ready and 0.39 / 0.62 ms median / p95 start delay. The source ran at 119.85 FPS in this diagnostic, versus 38.09 FPS in the loaded compute diagnostic. Both workload and achieved input rate changed. Across all four instrumented windows, 1,349 / 1,349 scored inputs were ready at submit. The pending path is covered with constructed trace data.

### Predictive presentation and refresh synchronization

The test runner supports three variants of `zero-compute`. All keep the same Full-rate model, motion rejection, FP16 output, WGC pool and depth-two presentation limit. Inference admission stays off to isolate final-pass changes.

* `zero-compute-predict` forecasts the normal time between submissions. On an early arrival with the prior draw still pending, the renderer can spend part of that slack waiting for the prior fence after submitting the new proxy.
* `zero-compute-refresh` samples the primary display's [DWM refresh period and vertical blank in QPC ticks](https://learn.microsoft.com/en-us/windows/win32/api/dwmapi/ns-dwmapi-dwm_timing_info) at most every 125 ms, with a DirectComposition fallback. A high-resolution timer targets a submission opportunity ahead of a refresh boundary inside the available slack. Timing is advisory. The driver still controls execution and scanout.
* `zero-compute-sync` shares one deadline between the two controls. No requested hold exceeds 8 ms. The budget is zero during warmup, on normal or late arrivals, at very high cadence, or after a discontinuity. Clock failure disables phase waits. Timer overshoots are counted. Both controls run before swapchain acquisition and before choosing the newest correction.

### Synthetic comparison

Use a generated window on the primary HDR display. The commands below assume the prime Vulkan player is built and the local Preset B bundle is present. Pass each output directory to `python -m scripts.async_duel_report`. Keep diagnostic clocks and pixel readback out of the policy timing runs.

```powershell
python -m scripts.async_duel --modes zero-compute-time zero-second-time zero-gfx-time --graphics 1 --seconds 11 --once
python -m scripts.async_duel --modes zero-compute zero-compute-refresh zero-compute-predict zero-compute-sync --graphics 1 --source-interval 4 --seconds 12
```

The DX11 producer can now request one frame every 1–4 refreshes. On this 120 Hz panel, interval 4 targets 30 FPS. This only changes the generated source. Always check the measured source cadence. At interval 1 under DX12 pressure the combined schedule delivered 13.0 then 28.5 timed fresh corrections/s while the producer varied from 24.9 to 37.2 FPS. That sweep does not establish a winner.

The interval-4 experiment used the same DX12 load, two passes in reverse order. Values separated by a slash are the two passes. A missing display stream excludes that run from display metrics. Even one dropped event disqualifies a whole-run gap percentile. Correction age uses the first timed display of each new correction.

| Schedule | Producer FPS | Timed fresh/s | Display gap p95 (ms) | Correction age p95 (ms) | SoC W |
|---|---:|---:|---:|---:|---:|
| Plain compute | 29.89 / 29.95 | 21.01 / — | 66.64 / — | 98.30 / — | 50.13 / 49.99 |
| Refresh | 29.97 / 29.94 | 22.76 / 23.58 | 60.40 / 58.80 | 94.28 / 98.25 | 51.02 / 50.42 |
| Predict | 29.88 / 29.89 | 22.13 / 23.12 | 58.88 / — | 98.90 / 97.65 | 50.73 / 50.50 |
| Combined | 28.49 / 29.89 | 22.12 / 21.39 | 83.37 / — | 141.43 / 98.51 | 51.82 / 51.68 |

All measured consecutive display intervals carried enhancement. The first combined run had 12 holds of at least 80 ms and a slower source. The second had six flagged presentations. The refresh clock measured 8.3333 ms with no unavailable samples. An expired optional draw wait consumes the remaining allowance and lets rendering continue.

### Refresh-only confirmation and decision

The longer repeat used `--modes zero-compute-refresh zero-compute --source-interval 4 --graphics 1 --seconds 18` in both orders. All four display traces were complete. The source achieved 27.54–28.15 FPS, and the competing queue achieved 55.93–56.21 batches/s. The table pools counts, durations and energy across the two measured windows per schedule (about 26 s each). The wattage includes the generated workload and the rest of the SoC.

| Metric | Compute | Refresh only |
|---|---:|---:|
| Display intervals ≥80 ms | 58 / 727 | 40 / 726 |
| Gap between new displayed corrections, p95 by pass (ms) | 99.99 / 100.50 | 91.69 / 91.67 |
| Displayed correction age, p95 by pass (ms) | 158.14 / 165.06 | 133.54 / 161.29 |
| New displayed corrections/s | 21.80 | 21.75 |
| SoC W | 52.42 | 51.34 |
| SoC J per new displayed correction | 2.40 | 2.36 |
| Display time with enhancement | 99.78% | 99.39% |

The first pair tied at 25 long holds each. The second moved from 33 to 15, with enhancement coverage falling from 99.94% to 99.04%. Do not extrapolate the pooled reduction to every scene. Refresh timing lowered both passes' p95 fresh intervals by about one refresh. At interval 1 without extra pressure, compute and combined delivered 119.48 and 119.76 presentations/s. Combined recorded 83 clock samples and zero voluntary waits. Correction age p95 still varied by a refresh (48.51 and 56.57 ms).

Keep all three controls in the source lab. Prioritize refresh alone for further validation, including sustained runs with transitions and a coverage guard. Leave DX12 Overlap and unmetered Vulkan defaults unchanged. The prior-draw wait provided no reliable additional benefit. Moving the alignment earlier, before accepting the next source, is worth testing only with source-age and missed-input counters. Holding a captured frame longer risks a stale base.

### Validation

`--modes zero-compute-sync zero-compute-refresh zero-compute-predict --resize --verify --seconds 14 --once --graphics 1` processed 1,752 generated frames with three swapchain builds per route. Across 58 sampled HDR output checks, no channel exceeded the 0.002 tolerance (maximum 0.0009765625). All 512,704,512 proxy samples matched. The diagnostic run makes reference copies for the checks. Timed direct runs used zero local full-frame copies.

## Before capture acceptance

This is an opt-in, non-installable experiment. The runner uses no saved preferences. DX12 Overlap remains the shipping default. The synthetic runs use Preset B 320 → 384 at Full, FP16 HDR and Local Motion, with no reduction in inference quality or rate.

On the WGC wake, `zero-compute-pre` waits for a presentation credit **before** draining the newest frame. It retires completed capture leases and checks the target again after the wait. `zero-compute-phase` also moves the refresh timer there. The proxy worker remains independent. The renderer only skips the ordinary wait for a matching admitted present ID on the same swapchain. The image acquire, ownership transfers, timeline signal and final fence remain in place. A resize discards the old admission state.

The lab compares three different clocks. WGC source stamps can be ahead of host QPC, so the report counts invalid source ages explicitly. Callback-to-display includes any pre-capture wait but excludes ambiguous callback arrivals. Dequeue-to-display measures how long the selected base was held, and can improve simply because work moved before capture. Judge the schedules by actual display intervals, new correction age, overlay coverage and energy together. These measurements cannot establish physical panel latency.

The `lean` variant skips the unused D3D12 allocator, elides unchanged source bindings, scopes flow visibility to its buffer and omits the resolve-to-host barrier when no CPU reads are pending. It keeps the CPU proxy barrier and only removes the extra proxy dependency on the separate queue with an explicit timeline wait. [Vulkan ownership transfer synchronization](https://docs.vulkan.org/spec/latest/chapters/synchronization.html#synchronization-queue-transfers) requires the broad semaphore stages for the current transfer barriers. Submission order alone is insufficient on the single queue. The `scan` variant tries other retired slots without reusing any observer or WGC lease.

The mailbox trial requires a supported scRGB surface and requests four images within surface limits. [Presentation ID waits can complete for replaced images](https://docs.vulkan.org/refpages/latest/refpages/source/vkWaitForPresentKHR.html). Qualification therefore requires every scored event to be a timed Mode 8 display in order. The paired control uses a single graphics queue with two batches in one call and one retirement fence. No compute-family transfer is needed in that arm.

### Same-build comparison under contention

Two 15-second runs per route in opposite orders. A generated 2880 × 1800 HDR source requested a four-refresh interval on a 120 Hz display. A separate DX12 drawing process completed 56.2–56.7 batches/s. Totals below use matched display and power windows. SoC energy includes the entire machine's measured SoC workload. A long interval lasts at least 80 ms. A paired one has a neighbor below 12 ms. Corrections/s counts new effects confirmed by Windows.

| Schedule | Source FPS | Corrections/s | Long / paired | Correction age p95 by run (ms) | Enhanced time | SoC W | J/correction |
|---|---:|---:|---:|---:|---:|---:|---:|
| DX12 Overlap | 27.94 | 22.13 | 23 / 14 | 133 / 158 | 99.54% | 51.50 | 2.327 |
| Vulkan compute | 27.97 | 20.81 | 39 / 24 | 161 / 161 | 99.46% | 51.31 | 2.465 |
| Refresh after capture | 27.69 | 20.78 | incomplete | 159 / 154 | 99.62% | 51.06 | 2.457 |
| Wait before capture | 27.98 | 21.87 | 37 / 25 | 147 / 144 | 99.83% | 52.20 | 2.387 |
| Wait and align before capture | 27.48 | 21.57 | 41 / 27 | 161 / 162 | 99.71% | 50.79 | 2.355 |

The post-capture timer had five flagged events in its second run. The other arms had complete Mode 8 traces. Pre-capture admission alone improved fresh throughput in both orders. Its callback-to-display p95 was 90.5 / 86.4 ms versus 98.1 / 91.7 ms for compute. Adding phase waits used 276 / 290 ms of timer time across each full run and raised callback-to-display p95 to 106.7 / 109.2 ms. A lower average wattage came at the expense of longer holds. The pre-capture arms drained just one or two older frames per run. With two leases outstanding in a three-surface pool, waiting often provided no newer selectable input.

```powershell
python -m scripts.async_duel --modes dx12 zero-compute zero-compute-refresh zero-compute-pre zero-compute-phase --graphics 1 --source-interval 4 --seconds 15
```

### Data movement and queue trials

The CPU trial unpacks FP16 into the inference mailbox scratch while comparing and updating the previous packed input. It keeps an exact byte-equivalent comparison including padding, signed zero and the fourth channel. In verification it also unpacks the same data through the original routine and compares both grids and the cache. Simply using the existing `same` argument would compare against unrelated storage after the mailbox swaps its vectors. The alignment thread can see a different ready frame than the inference observer. It retains its own unpack to avoid blocking on an inference publication or attaching the wrong motion estimate.

The immutable ring packs directly into a free pair and holds that pair until all referencing capture slots retire. The early proxy has a separate descriptor set. The late draw can rebind an unchanged grid version without uploading again. The tiled trial uses device-local optimal FP16 images for both guide and edit with the same integer texel fetches. A transfer and layout transition are required for each changed pair. The CPU-visible proxy remains a buffer so the observer needs no additional image-to-buffer transfer. No precision, motion rejection or model changes were made.

The following are one-way screens with intentionally separate controls. They guide the choice of candidates for mirrored runs. Producer and GPU clocks varied across the session. In particular, the mailbox run fell to 28.46 source FPS from the FIFO control's 30.05. The mailbox test failed its independent display gate regardless of that variation.

* Queue screen, 13 seconds per route, interval 4 and `--graphics 1`. Depth-one FIFO showed 23.45 matched corrections/s vs 22.63 for depth two, but p95 correction age rose from 95.7 to 113.7 ms and four events were flagged. Mailbox had 39 flagged calls in 228 and only 189 Mode 8 events. Single graphics submissions delivered 19.45/s vs 19.87/s paired. Paired p95 correction age rose from 181 to 193 ms.
* Memory screen, 12 seconds under the same pressure. The ring reused 30 pairs and wrote 285, while tiled reused 23 and uploaded 294. Direct pack, ring and tiled used 2.49 / 2.57 / 2.61 J per confirmed correction. Three ring events were flagged. The fused observer reduced median delivery work from 111 to 106 µs. Scan rescued zero slots, with inadequate display coverage to score. Lean elided 79 descriptor writes in 325 frames but used 2.44 vs 2.41 J per correction.

### Bounded refresh experiment

`zero-compute-pulse` gives an unfinished prior draw at most one third of a refresh. The allowance includes mandatory admission time. The draw fence can end the optional wait early. The renderer never holds the new source to wait for this deadline. Unlike the phase timer, this policy spends no extra time if the prior draw is complete. The mandatory ownership and slot checks still apply. `pre-fuse` adds CPU fusion to pre-capture admission. `light` also writes packed grids directly into the retired slot.

| Mirrored interval-4 runs, 14 s per arm | Source/s | Timed fresh/s | Long / total | Paired | p95 gap between fresh displays by run (ms) | Enhanced time | SoC W | J/fresh |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| DX12 Overlap | 28.77 | 22.37 | 16 / 518 | 15 | 75 / 91 | 100% | 50.10 | 2.239 |
| Pre-capture | 27.29 | 20.79 | 39 / 518 | 22 | 105 / 100 | 99.56% | 50.68 | 2.437 |
| Pulse | 27.92 | 21.89 | 35 / 502 | 26 | 101 / 92 | 100% | 49.96 | 2.282 |
| Pre-fuse | 27.36 | 21.11 | 41 / 493 | 23 | 100 / 108 | 99.59% | 49.88 | 2.362 |
| Light | 27.11 | 20.58 | 39 / 486 | 25 | 108 / 117 | 98.18% | 49.97 | 2.428 |

All display traces were complete Mode 8 in this comparison. Pulse improved fresh/s and energy per update against pre-capture alone in both orders. Paired stalls increased. The first DX12 source ran at 29.99 FPS vs 27.64 for pulse. Avoid attributing the entire gap to the API. The second pair was closer at 27.53 and 28.20 FPS. DX12 still had 13 vs 16 long holds in that pair.

### Contention follow-up

The interval-1 screen used `--modes dx12 zero-compute zero-compute-pulse zero-compute-pulse-fuse zero-gfx-paired zero-gfx-high --graphics 1 --seconds 12`. With this heavier producer, the benefit of pulse disappeared. Plain compute delivered 26.79 timed updates/s at 51.83 W and 96.50% coverage. Pulse delivered 25.70/s at 54.21 W and 94.59%. Both had flagged calls. The combined CPU and pulse trial had just one qualified trace (31.10/s, 100% coverage), so it cannot be ranked across orders. The generated-only high priority request succeeded, but its two runs had six and three flagged presentations. The paired graphics control had insufficient events for one arm. No change in global priority is eligible for production.

A separate instrumented screen (`--modes zero-compute-time zero-compute-pre-time zero-compute-pulse-time zero-compute-tiled-time --graphics 1 --once --seconds 11`) found all 912 scored capture fences ready. Times below are the 95th percentile in ms, from different distributions. The GPU queues can overlap. Adding their delays would double-count time.

| Schedule | Proxy start | Resolve start | Resolve command span | After draw to display |
|---|---:|---:|---:|---:|
| Compute | 50.58 | 66.85 | 17.99 | 47.67 |
| Pre | 52.66 | 68.63 | 1.11 | 51.91 |
| Pulse | 51.20 | 68.98 | 1.56 | 43.40 |
| Tiled | 51.08 | 68.94 | 19.71 | insufficient coverage |

Even in runs with short resolve spans, the start delay dominates. These are calibrated markers inside HexEn, not kernel dispatch events.

### Separating the render pass from waiting

The [Qualcomm elapsed timer](https://docs.vulkan.org/refpages/latest/refpages/source/VK_QCOM_elapsed_timer_query.html) brackets the draw **inside** the render pass. Convert ticks with the [timestamp period](https://docs.vulkan.org/spec/latest/chapters/queries.html#queries-timers). Match each result by presentation ID to an enclosing pair of calibrated timestamps. Reject a missing, duplicated, nonpositive or out-of-bounds sample. Subtract per presentation before computing percentiles. The remainder can include commands, synchronization and scheduling gaps. Neither query identifies a WDDM preemption on its own.

This mirrored 13 s interval-4 comparison used a new player build and the same generated DX12 load. Source rate was 29.90–30.00/s with 55.37–55.62 load batches/s. All 971 measured fences were ready. Every measured presentation was observed in Mode 8. Each cell shows forward / reverse p95 in milliseconds.

| Route | Proxy start | Draw start | Draw span | Inside draw | Remainder | After draw |
|---|---:|---:|---:|---:|---:|---:|
| Compute | 33.56 / 33.69 | 35.25 / 35.85 | 1.054 / 1.056 | 0.762 / 0.758 | 0.302 / 0.305 | 23.87 / 23.71 |
| Pulse | 33.70 / 33.41 | 34.58 / 35.00 | 1.056 / 1.059 | 0.760 / 0.770 | 0.303 / 0.303 | 20.10 / 24.27 |

The draw is small next to the delay before the GPU marker. The longer command spans in the earlier interval-1 screen did not recur at this source rate. These samples cannot tell us which client held the GPU in those earlier spikes. Pulse timed 23.31 / 22.15 fresh updates per second against 22.36 / 21.72 for compute, but consumed 2.27 / 2.44 J per timed update against 2.24 / 2.32. Its optional fence wait fired only 7 / 1 times. In the earlier interval-4 comparison with pre-capture it fired 12 / 14 times, totaling 8.0 / 14.6 ms. This limits how much of the result can be ascribed to a particular wait.

### Reproducing the screens

Build the source-only base and prime players. For each timing command, check its Vulkan modes first with the verification switches below. Include the two resizes. The DX11 reference comparison deliberately reads back sampled frames. For direct capture the only allowed verification copies are those checks. Ordinary timed direct runs require zero local full-frame copies and every WGC lease returned. The read-only shadow controls use the original copied capture path. Compare them only to each other.

```powershell
python -m scripts.async_vulkan
python -m scripts.async_vulkan --prime
python -m scripts.async_duel --verify --resize --once --seconds 13 --modes zero-compute zero-compute-pre zero-compute-pulse zero-compute-pulse-fuse zero-compute-tiled zero-compute-host
python -m scripts.async_duel --modes zero-compute-pre zero-compute-one zero-compute-mailbox zero-gfx-pre zero-gfx-paired --graphics 1 --source-interval 4 --seconds 13 --once
python -m scripts.async_duel --modes zero-compute zero-compute-lean zero-compute-scan zero-compute-fuse zero-compute-pack zero-compute-ring zero-compute-tiled --graphics 1 --source-interval 4 --seconds 12 --once
python -m scripts.async_duel --modes dx12 zero-compute-pre zero-compute-pulse zero-compute-pre-fuse zero-compute-light --graphics 1 --source-interval 4 --seconds 14
python -m scripts.async_duel --modes zero-compute-elapsed zero-compute-pulse-elapsed --graphics 1 --source-interval 4 --seconds 13
python -m scripts.async_duel --modes dx12 zero-compute zero-compute-pulse-fuse zero-compute-tiled zero-compute-host --seconds 40
python -m scripts.async_duel --modes shadow-check shadow-window-check --verify --resize --once --seconds 13
python -m scripts.async_duel --modes shadow8 shadow-window --verify --resize --once --seconds 13
python -m scripts.async_duel --modes shadow8 shadow-window --seconds 12
python -m scripts.async_duel_report <timing-directory>
```

Use the directory printed by the timing run. The JSON and local HTML report pool the two orders only for complete, strictly increasing Mode 8 traces. Rates use total measured time, coverage uses observed display intervals and mJ/timed uses total SoC energy divided by the number of matched new corrections. Inspect source and competing workload rates as well. A complete pair by itself says nothing about whether the candidate improved.

### Host upload and grid reuse

`zero-compute-host` checks Vulkan 1.4 host image copy support and the destination layout, then packs into the existing CPU scratch and uses [vkCopyMemoryToImage](https://docs.vulkan.org/refpages/latest/refpages/source/vkCopyMemoryToImage.html) for each tiled image. This removes both staging buffers and GPU copy commands for the guide and edit. It still incurs a CPU-side upload. In the two clean sessions 4,747 / 4,754 new pairs cost 168 / 164 µs per pair on average including initial transitions. **Only one pair was reused per session.** The comparable first GPU-staged run wrote 4,743 pairs and reused one.

The neural field arrived at about 59/s while grid updates approached 120/s. In `LiveHybrid::finish`, current motion can change both packed textures. Regional validity can change guide alpha, and prediction or image tuning can change the edit. The effect ID alone is therefore an unsafe cache key. If reducing grid traffic further, first measure unchanged edit rows separately from the guide and mask. Keep the exact packed payload as an oracle.

### Sustained HDR at 120 Hz

Two 40 s passes per route, reversed order, no external load generator. The application used the same Preset B 320 → 384, local motion and full correction cadence. Pulse found zero optional wait opportunities in either clean run. All ten traces had 100% measured enhancement coverage, no flagged displays, no intervals ≥80 ms and p95 gaps between new corrections of about 25 ms.

| Route | Source/s | Timed/s | p95 age ms by order | GPU W | Memory W | SoC W | mJ/timed |
|---|---:|---:|---:|---:|---:|---:|---:|
| DX12 Overlap, forward only¹ | 119.36 | 59.97 | 49.95 | 1.60 | 2.31 | 25.74 | 429.16 |
| DX12 Overlap, reverse only | 118.91 | 60.03 | 48.27 | 1.28 | 2.12 | 23.52 | 391.82 |
| Compute | 119.54 | 59.96 | 56.58 / 56.44 | 1.616 | 2.328 | 25.16 | 419.59 |
| Pulse with fused input | 119.60 | 59.91 | 48.42 / 56.47 | 1.620 | 2.326 | 25.35 | 423.07 |
| Tiled, GPU staging | 119.41 | 59.93 | 56.49 / 56.46 | 1.505 | 2.312 | 25.28 | 421.84 |
| Tiled, host copy | 119.66 | 59.92 | 48.48 / 48.47 | 1.495 | 2.296 | 25.00 | 417.29 |

¹ One of the 3,743 forward DX12 events was Mode 3. All other events in this sweep were Mode 8. The strict paired report excludes that DX12 pair. Both individual observations are shown for context.

Moving from compute to tiled images reduced the GPU rail in both orders. Host copy cut the p95 age by about one refresh against **both** linear compute and GPU staging in both orders. It did not raise timed throughput. Compared with linear compute, energy went from 435.43 to 431.39 mJ forward and 403.28 to 403.69 mJ reverse. The pooled 0.55% difference is smaller than order effects. The GPU rail saving is substantially clearer than the SoC saving.

### Qualcomm motion search

`shadow-window-check` uses the [Qualcomm image processing 2](https://docs.vulkan.org/refpages/latest/refpages/source/VK_QCOM_image_processing2.html) window and gather instructions in the existing shadow shader. A 9 × 9 minimum search supplies the winning vector. The window instruction does not supply the runner-up. Keep the original uniqueness gate by gathering four adjacent costs at a time with 27 gathers, ignoring the extra lanes and excluding the winner. Reversing which input moves in the search requires reversing the displacement sign. No shadow vector changes the presented image.

Both versions passed every valid block in all seven generated cases across two resizes. The window path passed 243,984 / 243,984 translated blocks and proposed zero vectors on the static, repeating and unrelated pairs. The half-pixel fixture permits either adjacent integer and is not a subpixel accuracy claim. These are oracle checks on generated inputs. Timing the entire player below cannot establish a per-dispatch speedup over the isolated scalar search.

In the clean 12 s comparisons the first dense scalar and window runs each timed 60.03 fresh updates/s at 1.80 / 1.82 GPU W and 405.32 / 407.48 mJ per correction. The reverse window run had 48 flagged calls and 48 Mode 3 events. It cannot support a paired efficiency claim. Across both window runs 12,633 of 844,351 supported proposals conflicted with an active native vector. Keep the shadow isolated.

### Repeating the scheduling comparison

The following two screens use the final player, interval 4 and a competing DX12 draw stream. The two tables must be judged independently as pressure changes over time. Each includes both orders. The reporting window omits startup and teardown.

```powershell
python -m scripts.async_duel --modes dx12 zero-compute zero-compute-pre zero-compute-pulse zero-compute-pulse-fuse --graphics 1 --source-interval 4 --seconds 13
python -m scripts.async_duel --modes zero-compute-pulse-fuse-host --verify --resize --once --seconds 13
python -m scripts.async_duel --modes dx12 zero-compute zero-compute-host zero-compute-pulse-fuse zero-compute-pulse-fuse-host --graphics 1 --source-interval 4 --seconds 13
```

| First screen | Source/s | Timed/s | Long / intervals | Paired | p95 fresh gap ms by order | Enhanced time | SoC W | J/timed |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| DX12 Overlap | 27.74 | 20.65 | 22 / 443 | 10 | 83 / 108 | 98.28% | 51.18 | 2.479 |
| Pre | 28.15 | 21.00 | 32 / 451 | 25 | 92 / 101 | 100% | 51.06 | 2.431 |
| Pulse | 27.81 | 20.90 | 36 / 444 | 27 | 100 / 101 | 99.59% | 50.41 | 2.412 |
| Pulse with fused input | 28.13 | 21.61 | 25 / 453 | 20 | 92 / 100 | 99.23% | 50.31 | 2.328 |

The reverse compute control had one flagged call and one Mode 3 event. The combined schedule beat DX12 in timed throughput and joules per correction in each order, but had double the paired stalls. It also received 0.39 more source frames/s on average. Load throughput ranged from 56.00 to 56.84 batches/s. The earlier advantage for pulse alone over pre-capture did not repeat.

| Host comparison | Source/s | Timed/s | Long / intervals | Paired | p95 age ms by order | p95 fresh gap ms by order | Enhanced time | SoC W | J/timed |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| DX12 Overlap | 27.87 | 22.27 | 25 / 444 | 20 | 132 / 162 | 92 / 92 | 99.95% | 51.19 | 2.298 |
| Host copy | 27.77 | 21.25 | 27 / 445 | 18 | 141 / 148 | 92 / 107 | 100% | 50.38 | 2.371 |
| Pulse with fused input | 27.73 | 21.70 | 31 / 444 | 22 | 150 / 161 | 100 / 101 | 99.17% | 50.54 | 2.329 |
| Pulse with fused input and host copy | 28.09 | 21.65 | 36 / 478 | 29 | 139 / 147 | 92 / 100 | 99.95% | 50.18 | 2.318 |

Four flagged calls in the reverse compute control prevent pooling it. All four other pairs were fully timed Mode 8. Load rates ranged from 56.14 to 56.82 batches/s. The combined host path improved correction age p95 against pulse with fused input by 11.3 / 13.9 ms. It also lowered p95 callback-to-display from 86.1 / 98.1 to 76.6 / 79.0 ms. The long-interval share increased from 7.0% to 7.5%. DX12 had 5.6%. The combined path used about 1 W less SoC power than DX12 but needed 0.9% more joules per timed update. The previous throughput lead did not repeat. **Keep DX12 Overlap as the default.**

Across the 40 successful resize checks on 31 configurations used for these screens, 25,063,686,144 proxy components matched exactly. The 1,884 sampled frame comparisons covered 443,161,144 output channels. Maximum absolute scRGB error was 0.0009765625 and no sampled channel exceeded 0.002. The direct timing arms returned 61,444 of 61,444 WGC leases with zero local full-frame copies. Each timed Vulkan executable hash matched its corresponding verified configuration. All new options remain source-only, with `installable=false`. These are synthetic results on one system. They make no claim about live game frame pacing.

### Disposition

| Experiment | Decision | Reason |
|---|---|---|
| Direct compute and admission before WGC dequeue | Retain as controls | Distinguishes waiting for display credit from holding a source. No consistent lead across workloads. |
| Unconditional phase alignment | Reject | Higher callback latency and more long gaps. |
| Pulse alone | Retain for diagnosis | Small bounded cost. The gain changed sign on repeat. |
| Depth-one FIFO and mailbox | Reject | Flagged displays. Present completion cannot substitute for observation. |
| Paired graphics queue, including high priority | Reject | No consistent reduction in correction age. High priority remains restricted to synthetic tests. |
| Narrow barriers, descriptor reuse and slot scan | Reject for promotion | No measured energy win or slot rescues. Keep the ownership and CPU visibility barriers. |
| Fused input plus pulse | Pending live game | Promising throughput and energy in one sweep. Check the paired long holds against the game's own presentation gaps. |
| Direct pack and immutable buffer ring | Reject as stand-alone changes | Very little reuse in moving content. |
| Tiled images with GPU staging | Retain as control | Reduces GPU watts but adds copies with no clear overall energy win. |
| Host copy alone and combined | Pending live game | Lower clean GPU watts and correction age. Combined path still trails DX12 on long holds. |
| Calibrated timestamps and QCOM elapsed queries | Retain as diagnostics | Separate delays before drawing from work inside the pass. Keep queries out of ordinary runs. |
| QCOM window and gather | Retain in shadow only | Fixture parity, no clear throughput gain or evidence to replace native guidance. |

Do not enable a lower shading density or change the FP16 conversion rules to chase these delays. That would change the fidelity test. The clean draw is already short. The next useful trace is the time between **a ready GPU submission and its first scheduled packet** under the same competing workload. Correlate actual WDDM dispatch and completion with the draw markers before changing priorities or proposing mixed-API proxy queues. The current timestamps cannot establish exclusive hardware time, the identity of another GPU client or a hard Vulkan limit.

## Clair Obscur host-copy validation and GPU dispatch

**Keep DX12 Overlap.** Host-copy Vulkan did not close the gap in the live game. These runs compare two complete backends. They cannot measure the isolated effect of host copy against Vulkan staging in this game.

One 2880 × 1800 HDR Window WGC session, Preset B 320 → 384, Async full rate, local motion. Six 13 s passes with the same player builds as the resize checks. Order was instrumented host copy, DX12, ordinary host copy, then reverse. A single GPU-only scheduler session spanned the series. Only the two ordinary pairs count toward performance. They had complete Mode 8 events in the trimmed measurement windows, with no flagged calls. Rates pool counts and elapsed time. Energy includes game and other SoC activity.

| Ordinary path | Game calls/s | Displayed fresh/s | Enhanced time | SoC W | J/fresh | p95 fresh gap ms | p95 age ms |
|---|---:|---:|---:|---:|---:|---:|---:|
| DX12 Overlap | 23.34 | 20.92 | 98.28% | 45.78 | 2.189 | 117 / 117 | 140 / 148 |
| Vulkan host copy | 25.50 | 13.28 | 95.40% | 47.65 | 3.589 | 175 / 142 | 207 / 215 |

Vulkan delivered more game calls and had fewer long overlay display intervals (65 of 397 vs 73 of 372), but updates often reused an older correction. Game call rate also varied between orders, especially on Vulkan (24.12 / 26.88). This is one short comparison. It does not establish a universal game FPS advantage. Median source-to-offer time was 14.60 / 14.20 ms on Vulkan vs 1.47 / 1.52 ms on DX12. Median inference took 17.12 / 17.30 ms vs 17.80 / 17.73 ms, respectively. Host copy itself averaged about 0.22 / 0.21 ms per pair. Timed Vulkan used no local full-frame copies.

### Where the delay occurred

Only numeric GPU packet fields for the test executable and the requested game PID went into the bounded collector file. The ETW trailer reported no event loss or overflow. The packet join uses the player PID from its presentation CSV, QPC frequency, queue context alias and sequence, and the calibrated first and last GPU markers for each submission. Both markers must fall in recorded DMA slices, allowing the recorded calibration error. Reject ambiguous identities from point estimates. Preserve min/max bounds across all plausible packets separately. A minimum 95% match rate is required for a qualified estimate.

Both clock runs saw every capture fence ready at submit (592 of 592). Of 399 proxy submissions taking ≥20 ms to reach the first GPU marker, 396 had a unique matching packet. Means below use the same 396 samples.

| Part of slow proxy startup | Mean ms |
|---|---:|
| Vulkan submit stamp to Windows queue entry | 0.043 |
| Queue entry to first DMA dispatch | 48.920 |
| First dispatch to calibrated proxy marker | 0.441 |
| Total to proxy marker | 49.405 |

The slow proxy queue p95 was 80.58 / 81.88 ms. Game DMA intervals overlapped 48.72 ms of the 48.92 ms average queue wait after merging overlapping slices. In 372 of 396 cases a later game packet was dispatched before the proxy. Only one of the 396 matched packets showed a preemption. Even excluding the time through the previous HexEn draw marker, 30.66 ms of queue wait remained on average. The trace establishes ordering and overlap. It cannot identify exclusive GPU occupancy, establish unfairness, or separate every implicit driver dependency.

Resolve and presentation packets often overlapped on the same context. Only 378 of 592 draws matched uniquely. All 401 slow draws had candidates, 167 ambiguous. Across those candidates, mean queue time for slow draws was bounded at 47.78–48.05 / 51.89–52.26 ms. Only 6.33–6.61 / 5.28–5.66 ms remained after excluding time through the proxy end marker. Do not add the two queue waits. **Prioritize getting the neural input scheduled earlier.** A useful next control is a DX12 compute proxy feeding the same Vulkan presenter, with identical pixel and scheduling checks and both game and correction rates measured.

The scheduler runs lack complete full-session display coverage and the reverse clock run has an out-of-order game present near startup. Both remain excluded from gameplay scoring. The scheduler join uses the independent overlay QPC and ETW clocks. It does not infer missing display events. During preparation the host-clock path passed two generated resizes. Two attempts to repeat the linear Vulkan clock control under concurrent game load hit a 250 ms display wait and fell back. Neither is scored. The ordinary host path had already passed verification on this build.

### Reproduce the live trace

Use the numeric foreground game PID. Only the temporary GPU reader requests administrator approval. It runs for at most 150 seconds. The player stays unelevated, uses no saved settings and captures no images to disk. The Async reader excludes the production overlay, DWM and CPU trace. The runner checks game focus and limits the run length. Keep the game focused until the last player exits.

```powershell
python -m scripts.async_duel --pid <game-pid> --scheduler --modes zero-compute-host-time dx12 zero-compute-host --seconds 13
python -m scripts.async_duel_report <timing-directory>
python -m scripts.async_packets <timing-directory>
```

The first report compares the ordinary paths in `comparison.html` and `summary.json`. The second writes `dispatch.json` for the two calibrated probes. Both reports keep `installable=false`.

## r21 · DX12 neural input with Vulkan presentation

The [cooperative comparison](R17_COOPERATIVE.md#r21--limit-the-amount-of-work-in-flight) points to producer queue depth as the largest repeatable gain. Keep DX12 Overlap for regular playback. The new bridge is an opt-in research route.

### Windows engine mapping

Run `python -B -m scripts.engine_map` with the Vulkan lab toolchain. The five isolated probes sample Windows GPU Engine running time for each probe PID. The X2 driver charged DX12 direct, DX12 texture copies, Vulkan graphics and Vulkan's dedicated compute queue family to the 3D node (0). Only the DX12 compute queue charged the compute node (4). **These are driver-reported scheduling nodes.** The result cannot establish physically independent cores, memory bandwidth or guaranteed parallel execution.

### Bridge

The [DX12 proxy](../native/async_dx_proxy.hpp) opens the WGC texture on the capture adapter, waits on a shared fence, and runs the existing HDR compact shader. The compact texture goes to Vulkan. A second fence orders both Vulkan and the independent CPU input worker after the writes. The frame stays leased until final retirement. The baseline copies just the compact grid to mapped readback memory. The UMA path also writes packed FP16 values to a CPU-visible structured buffer in that dispatch, avoiding a separate readback copy. It still writes the compact grid twice. There is no full-frame copy during normal operation. Verification makes private reference copies.

* `zero-dx12` selects compute. `zero-dx12-direct` runs the same shader on the direct queue.
* `zero-dx12-uma` requests a custom write-back buffer on UMA. `zero-dx12-uma-pack` also packs corrections directly.
* `zero-dx12-wake` waits for the completion event from DX12 on the worker. `zero-dx12-pre` moves presentation admission before capture. `zero-dx12-forecast` uses recent missed credits to cap an early wait for a bunched callback, with refresh and frame-period bounds.
* Append `-time` to the base, direct or UMA mode to collect calibrated input markers. The report splits host setup, first marker, dispatch including barriers, and the remaining tail. All GPU spans can include stalls. Clock calibration and query resolution add overhead. Keep these runs separate from ordinary playback.

```powershell
$py = ".\.venv\Scripts\python.exe"
& $py -B -m scripts.async_vulkan --prime
& $py -B -m scripts.async_duel --modes zero-dx12-uma-pack zero-dx12-time zero-dx12-uma-time --verify --resize --seconds 13 --once
& $py -B -m scripts.async_duel --modes zero-dx12-time zero-dx12-uma-time --graphics 1 --source-interval 4 --seconds 12 --once
& $py -B -m scripts.async_duel_report results/async-vulkan/RUN
```

### What the markers isolated

With 32 independent pressure draws in one submission and a 30 Hz source, all 338 compute and 328 direct capture fences in the initial comparison were ready before submit. Direct reached its first marker after 16.52 ms median and finished in 0.31 ms. Compute reached the marker after 0.12 ms but took 17.52 ms between markers. A separate split probe placed 16.61 ms median in the dispatch and barriers. The mapped UMA output cut the post-dispatch p95 from 17.84 to 0.03 ms while dispatch p95 stayed near 33.3 ms. The bridge can remove a copy and its delay but still shares execution resources. The GPU timestamps alone cannot identify preemption or divide shared bandwidth costs.

The prediction screen yielded 20.75 timed corrections/s with ten flagged calls. The direct wakeup and packing screens yielded 21.90 and 22.19/s. These one-order screens cannot establish a winner. Keep all three experimental. The UMA packed path matched the reference proxy exactly over 635,682,816 components across two resizes. All 47 output checks passed with a maximum absolute difference of 0.0009765625.

### Alternative input engines

The imported WGC surfaces reported zero D3D11 CPU access flags and a DX12 DEFAULT heap. A host worker cannot directly map these [GPU-only allocations](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/ne-d3d12-d3d12_heap_type). A CPU downsampler still needs an upstream CPU-visible image or a full-frame transfer. The updated video probe queried [input and output support independently](https://learn.microsoft.com/en-us/windows/win32/api/d3d11/nf-d3d11-id3d11videoprocessorenumerator-checkvideoprocessorformat) at 2880 × 1800 → 320 × 192 and 384 × 224. The driver exposed RGBA16F output but rejected RGBA16F input at both sizes. No extra color conversion or reduced precision was introduced.

In the final resize verification the CPU built the two reference grids in **0.359 ms median, 0.537 ms p95** over 1,430 pairs on the UMA packed route. This measures only the downsampler on an already staged image. The verification map normally ran after the reference copy had completed, so its time cannot estimate end-to-end readback cost. A participating renderer that already owns suitable CPU input could avoid GPU input scheduling. The standard WGC path would need a 41.5 MB transfer per 2880 × 1800 FP16 frame to use that approach.
