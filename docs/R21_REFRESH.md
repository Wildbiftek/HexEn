# r21 · When does a new correction reach the display?

Development build. Completed-work thermal sampling is the Async default. Refresh alignment is opt-in. The [Async Vulkan player](R21_ASYNC_VULKAN.md) is an optional source build alongside the Vulkan replay lab. See [r20 display measurements](R20_DISPLAY.md) for the separate GPU dispatch problem. This experiment uses a generated x64 DX11 HDR window, Async B, DX12 Overlap, X2 Elite Extreme and a fixed 120 Hz desktop at 2880 × 1800. One refresh takes 8.33 ms. Display events describe Windows presentation history, not light measured at the panel.

## Three different clocks

1. The producer prepares a new input, calls Hexagon, decodes and publishes an edit. Last graph return to publication took about 0.24 ms at the median in two 26 s continuous-motion runs.
2. The player selects the newest edit under the producer lock, checks alignment and presents. In those runs the median wait from publication to pickup was 4.31–4.59 ms and pickup to Present took about 0.51 ms. A late edit cannot be substituted after alignment and draw submission.
3. Windows reports display events separately. The median delay from the first matching Present call to its display event was about 13.9 ms. The player can continue moving the original image between neural updates.

Four 14 s repeating-source runs in paired, single, single, paired order gave the following run-level observations. The first second and last three seconds are excluded from the clock join. Rates come from whole-session counters.

| B preset | Fresh edits/s | Producer median, ms | Matched display interval between edits p95, ms |
|---|---:|---:|---:|
| 320 → 384 | 50.8 / 50.1 | 16.94 / 16.97 | 25.08 / 25.07 |
| 448 | 62.6 / 61.5 | 11.78 / 11.79 | 16.78 / 17.15 |

Treat matched intervals as estimates. In a separate three-run 28 s audit, all 201 entries flagged dropped by PresentMon had refresh IDs in DXGI flip statistics. Some other IDs were unresolved. Keep the two sources separate. Never fabricate timestamps for unmatched IDs. On this swap chain the media statistics interface was unavailable, so the probe falls back to base flip statistics and reports the composition mode as unknown.

## Unexpected software pacing

In two 26 s continuous-motion runs, the 45 Hz governor cap coincided with 493 long selections in each run. Every one included a measured cap wait. The median wait across long selections was 4.87 ms. A long selection exceeds 2.5 refresh periods between consecutive accepted edits. A 22.22 ms cadence inherently straddles two and three refreshes on this panel.

In two additional 24 s runs on AC, four startup presentations carried no inference in the first 23 and 24 samples. Averaging them as zeros gave cold baselines of 12.68 and 12.75 ms. Excluding those zeros alone gives 15.35 and 15.31 ms. The software governor compares an exponential moving average to the minimum of its first twelve observations. The apparent increase exceeded its 18% threshold and it entered Hot at 23.32 and 23.99 W, well below its 48 W AC power trigger. These state names describe software decisions. Hardware throttling was not established.

The first `--thermal-fresh` experiment sampled each newly consumed correction once. Power checks, state thresholds, dwell times and caps are unchanged. Exclude power-source transitions and sequence resets from comparisons. This is outside the published build.

### Initial completed-work trial

Generated continuous motion, 24 s per run on AC. Two instrumented controls preceded the experimental build. Two candidates and a final control used the same new binary. An intervening two-run batch was excluded as power changed and the sequence reset. All three controls ended Hot and both candidates ended Cool.

| Sampling | Fresh edits/s | Selections over 20.83 ms | SoC W | Gross mJ/edit | Matched visible interval p95, ms |
|---|---:|---:|---:|---:|---:|
| Control | 47.92 | 462/981 | 22.91 | 478 | 25.47 |
| Control | 48.01 | 463/982 | 22.67 | 472 | 25.46 |
| Completed edits | 59.15 | 101/1204 | 23.53 | 398 | 25.00 |
| Completed edits | 59.08 | 155/1198 | 24.66 | 417 | 25.01 |
| Control | 47.98 | 456/981 | 23.91 | 498 | 25.11 |

Median rate rose 23% and gross energy per edit fell about 15%, with about 1.2 W higher median whole-SoC power. Long selection intervals fell from 46.9% to 10.7% pooled. The display tail remained near three refreshes. Of 243 candidate PresentMon drop flags, DXGI confirmed 242 IDs. The last flag remains unresolved.

The candidate producer median of 16.59 ms leaves less than 0.1 ms to spare over two refreshes. Individual minima can understate normal inference time even after removing startup zeros.

## Promotion and synchronization

The longer AC check sustained **59.67 fresh edits/s** for 85 seconds at 24.23 W and 406 mJ/edit. The 44 s historical control entered Hot and averaged 46.55 at 23.06 W and 495 mJ/edit. The 35 s 448 trial averaged 84.06 at 24.96 W. None timed out. Async now samples completed full work. Startup, repeated display, cached corrections and reused first passes cannot train the baseline. Changing family or preset restarts learning without clearing the existing power limit. Battery votes, recovery, dwell and changing presets have deterministic test coverage. Sustained unplugged play and a dedicated legacy-versus-current thermal comparison in a game are outstanding.

**Refresh alignment** is an optional experiment in the source build. Append `--refresh-lock` to an ordinary Async DX12 Overlap launch. The worker samples [DirectComposition frame statistics](https://learn.microsoft.com/en-us/windows/win32/api/dcomptypes/ns-dcomptypes-dcomposition_frame_statistics) about four times per second. It tracks the actual edit selection offset in that cycle and estimates full producer duration. Only near an integer multiple of the refresh period, with stable pickups and slack, can it request up to 1 ms before taking the newest pending proxy. Windows can wake it later. The display thread never waits for that timer. Caps, a stale clock, unstable source cadence, or a missed work budget suppress this additional wait. Deterministic clock cases cover 60, 90, 120 and 144 Hz. The physical display test used 120 Hz.

An aggressive 1.5 ms controller lowered median publication-to-pickup to 2.10–2.23 ms but lost about two corrections/s. The gentler controller below kept the rate within 1% on longer trials. Two reversed pairs, 42 s each, continuous motion. Only consecutive confirmed DXGI IDs contribute to counts. A missing ID breaks the chain. No display time was reconstructed.

| Schedule | Fresh edits/s | Median pickup delay (ms) | Exactly two refreshes | Gross SoC W |
|---|---:|---:|---:|---:|
| Aligned | 59.16 | 4.13 | 2022 / 2233 | 23.98 |
| Default | 59.49 | 6.78 | 1863 / 2227 | 23.89 |
| Default | 59.35 | 6.46 | 1902 / 2224 | 24.43 |
| Aligned | 59.16 | 4.04 | 2020 / 2220 | 24.26 |

The matched display interval p95 remained close to 25 ms in all four runs. A shorter series was mixed, with 91.6–96.8% aligned and 75.9–93.4% control. One short control had out-of-order PresentMon timestamps and contributes DXGI IDs only. Keep this feature opt-in for steady sources. See the game check below.

### Pressure and bypass checks

Final 17 s runs included a five-second competing DX12 burst, four graphics chunks per batch. In two aligned runs, no correction started inside the burst incurred a phase wait. There was one presentation timeout across the two aligned runs and none across two controls. Whole-run p99 display intervals were 66.67 and 58.36 ms with alignment and 50.00 and 58.81 ms without it. Neither the timing gain nor its cause can be inferred from those tails. The 448 control with the flag enabled also requested zero waits and delivered 83.44 edits/s. These results support an opt-in experiment for a stable source, not a general contention fix.

### Clair Obscur on AC

Four focused 18 s tests used the same 2880 × 1800 HDR scene, B 320 → 384 and DX12 Overlap. We reversed order in the second pair. The governor reported Warm or Hot, with 47–48 W on the SoC rail. Both Phase Lock trials recorded **zero phase targets and zero delays**. The irregular source gave the controller no opportunity to improve alignment. This validates bypass only. Leave the switch off for this workload.

| Median of two runs | Default | Phase Lock requested |
|---|---:|---:|
| Displayed overlay FPS | 23.87 | 24.37 |
| Fresh corrections/s | 22.60 | 22.46 |
| Ready to Windows display p95, ms | 90.03 | 86.15 |
| Pending render p95, ms | 80.87 | 78.66 |
| Display tail p95, ms | 13.23 | 13.45 |
| Admission timeouts | 0 | 0 |

The overlay had 99.5–99.8% coverage. The game had 76–87% submission coverage and no usable game display timestamps. The common-history check rejected that trace. Use `scripts.renderer_report RUN --overlay-only` for the table. The p95 values measure separate distributions and cannot be added together. All 191 matched samples over 80 ms spent over 40 ms awaiting render completion. None spent over 40 ms in the subsequent display tail. Treat small differences between the two columns as run variation. No image data was saved.

## Repeat locally

Use the local build and a fixed refresh rate. Append `--thermal-legacy` for the pre-r21 control or `--refresh-lock` to test alignment. Use `--dxgi-only` on the analysis command to audit confirmed refresh spacing independently of PresentMon. Replace RUN with the numeric directory printed by the harness. Check both rounds and retain the energy reports.

```powershell
$py = ".\.venv\Scripts\python.exe"
& $py -B -m scripts.run_universal_overlay --build-only
& $py -B -m scripts.pace_dx11 --preset 2x_320_384 --scene busy --hdr on --display-events --presentation-probe --thermal-samples --measure-energy --seconds 24 --rounds 2 --compositors dx12-direct-clock-overlap
& $py -B -m scripts.refresh_phase --hz 120 results/pace-dx11/RUN/0-dx12-direct-clock-overlap.json
```

## Native Vulkan presentation and cooperating hosts

The optional replay runs the proxy and reconstruction shaders with generated scRGB inputs and a synthetic edit on the native Qualcomm Vulkan device. It can write directly to FP16 swapchain images or use a final transfer. Both modes use FIFO, a bounded wait for present IDs and one render-finished semaphore per swapchain image, following the [Vulkan semaphore guide](https://docs.vulkan.org/guide/latest/swapchain_semaphore_reuse.html). The device must expose the requested color space and image usage. This benchmark measures when [vkWaitForPresentKHR](https://docs.vulkan.org/refpages/latest/refpages/source/vkWaitForPresentKHR.html) returns. Those times are not panel measurements. It does not run WGC, a neural model or the game's renderer.

With no competitor, the 2 s check ran near 120 IDs/s. Limiting the display queue to one outstanding ID gave 8.47–8.59 ms p95 from submit to observed completion. Two IDs gave 17.25–17.27 ms. The GPU work fence still retires every iteration. The following 4 s trials used one outstanding ID with a DX12 producer issuing 32 identical independent lists per batch. The same work ran in forward and reverse order.

| Output | DX12 groups | Observed IDs/s | Submit to observed completion p95 (ms) |
|---|---:|---:|---:|
| Transfer | 1 | 55.63 / 47.84 | 34.69 / 34.45 |
| Direct | 1 | 48.94 / 51.59 | 33.96 / 34.02 |
| Transfer | 4 | 74.18 / 74.42 | 17.85 / 22.49 |
| Direct | 4 | 70.72 / 78.40 | 21.23 / 17.63 |

Grouping helped in both orders. Direct storage alone did not reliably improve cadence. The live capture experiment below uses one outstanding presentation. Only a participating host can change its own submissions. HexEn cannot impose these groups on another game.

Run from the project root with the local Vulkan headers and shader compiler installed.

```powershell
& $py -B -m scripts.vulkan_present --seconds 3
& $py -B -m scripts.vulkan_present --skip-build --cooperative --seconds 4
```

The comparison checks matching work and checksums, overlap of the QPC windows, driver identity, source throughput and power-source stability. The report in `results/vulkan_ext` is keyed to the platform and binaries and cannot install a live profile.

## Real capture and Hexagon on Vulkan

The separate [live lab](../scripts/vulkan_live.py) takes **real WGC FP16** frames from a generated 2880 × 1800 DX11 test window. It checks the window, PID, format and HDR white level. The player supplies the capture implementation, ION session, Sync engine and decoded edits. B 384 runs once. B 320 → 384 performs both passes on every selected source. No frames are saved. The Vulkan shader performs four-tap surface matching and HDR relighting at 1.35× on the original source. The lab uses a FIFO opaque scRGB swapchain on the native Qualcomm adapter. No game injection, portable dependency or change to Auto is involved.

The serial control maps a DX11 staging texture, copies the entire image, runs Hexagon, then uploads three Vulkan images. The buffer candidate overlaps the previous presentation wait with preparation, reads the immutable mapping for inference while a worker copies it, then reads three coherent buffers directly in the compute shader. This removes **one 41,472,000-byte buffer-to-image transfer and both grid uploads** per submission. There is still a full CPU copy and a DX11 readback. No staging memory is reused until its GPU fence completes. The WGC frame is released as soon as the staging texture is mapped.

Each trial checks the old synthetic zero-edit replay separately. It then reconstructs a live neural frame offscreen through both paths and rejects any FP16 channel mismatch, nonfinite value, nonopaque alpha or unchanged image. This is a parity check between two Vulkan paths. The later backend comparison adds a sampled scalar reference and power measurements. Full production parity, moving-camera Async alignment, game feedback exclusion, resize and focus recovery remain open. The driver reports D3D11 texture import for FP16 storage and transfer source but no Vulkan Win32 keyed mutex. No shared texture synchronization is assumed.

### What the timestamps mean

A 16-bit code on each generated frame indexes its producer timestamps. The harness rejects missing, reversed and impossible IDs, counts repeats and drops the first 16 observations from latency distributions. In the timed fixture the clocks start before the host wait, at scene sampling after that wait, and at source Present entry. The endpoint is the host observing completion of the matching Vulkan ID. These are software timings. WGC system-relative time could lead the CPU drain by about 7 ms, so the report keeps that signed offset separate. Time from drain alone misses queueing in the producer.

The following two-pass checks used five seconds per arm, then reversed the order. All 8 trials had zero repeated source IDs. All preflight comparisons were bit-exact. The source issued 118–120 Presents/s.

| Source queue | Vulkan path | Unique output/s | Drain to observed p50, ms | Source Present to observed p50, ms | Source Present to observed p95, ms |
|---|---|---:|---:|---:|---:|
| Default | Serial | 46.29 / 46.57 | 21.26 / 21.15 | 64.12 / 64.97 | 73.42 / 75.77 |
| Default | Buffer | 52.11 / 52.64 | 19.27 / 19.21 | 63.88 / 64.40 | 71.44 / 71.36 |
| One slot | Serial | 46.37 / 46.46 | 21.29 / 21.21 | 40.71 / 39.79 | 49.54 / 48.12 |
| One slot | Buffer | 52.34 / 52.66 | 19.16 / 18.97 | 38.34 / 38.27 | 45.79 / 45.41 |

The faster consumer delivered about 13% more distinct two-pass corrections. Most of the latency gain required a cooperating producer. The [FrameSlot helper](R17_COOPERATIVE.md#optional-r21-host-frame-slot) applies only when the application owns its DXGI swapchain. The [DXGI waitable-object contract](https://learn.microsoft.com/en-us/windows/win32/api/dxgi1_3/nf-dxgi1_3-idxgiswapchain2-getframelatencywaitableobject) includes the first frame. No game setting was changed.

With the final helper and an additional clock before waiting, four seconds per arm in each order confirmed that the one-slot policy passed the light-load screen at both presets. Median scene sample to observed completion fell from 46.26 / 46.36 to 21.39 / 21.53 ms on B 384 and from 63.31 / 64.22 to 39.01 / 37.31 ms on B 320 → 384. Counting the slot wait too gave 29.57 / 29.71 ms and 47.31 / 45.82 ms respectively. Sampling closer to rendering accounts for about one refresh of the improvement.

### Under GPU contention

The generated host now performs 272 dependent FP16 copies per frame. The consumer stays on the two-pass buffer path. The grouped policy submits eight groups of 34 copies, retiring a DX11 fence at depth two. This is a deliberately extreme bandwidth test. The frame-number join starts at the host's scene sampling point, **before** any of these copies. Timing from Present alone would hide roughly 55 ms of producer work on the grouped path.

| Host | Source Presents/s | Sample to observed p50, ms | Sample to observed p95, ms | Before host wait to observed p50, ms |
|---|---:|---:|---:|---:|
| Default | 17.77 / 17.67 | 275.20 / 277.10 | 301.11 / 294.54 | 275.20 / 277.10 |
| One slot | 16.76 / 16.90 | 110.11 / 110.75 | 115.27 / 118.65 | 168.22 / 168.78 |
| Grouped | 17.77 / 17.79 | 107.71 / 111.58 | 125.25 / 127.56 | 107.71 / 111.58 |
| Both | 17.03 / 16.93 | 102.19 / 101.86 | 114.64 / 111.34 | 110.66 / 109.67 |

Six seconds per arm, mirrored. The local screen requires at least 5% lower p95 age, at least 97% of both source and unique output rates, and no more than 10% growth in p95 output interval in both orders. **Grouping alone passed.** The one-slot policies both lost too much throughput. There were no repeated source IDs. This is evidence for workload-dependent producer tuning. This test does not qualify a game profile or measure energy efficiency. Its settings are specific to the synthetic work units. No general Vulkan advantage over DX12 has been established.

### Reproduce the capture tests

Run on an unlocked HDR desktop with the local unified B bundle, QAIRT runtime, ARM64 toolchain, Vulkan headers and glslang. The harness opens temporary generated windows and records timings and IDs under `results/vulkan_ext`. Both orders run by default. The report key covers platform, power source, refresh rate, driver, white level and executable hashes. Reports always have `installable=false`.

```powershell
& $py -B -m scripts.vulkan_live --build-only
& $py -B -m scripts.vulkan_live --skip-build --mode duel --preset paired --host-duel --seconds 5
& $py -B -m scripts.vulkan_live --skip-build --mode buffer --host-duel --seconds 4
& $py -B -m scripts.vulkan_live --skip-build --mode buffer --preset paired --scene bandwidth --host-sweep --seconds 6
```

Use `--mode bridge` to isolate buffer reads from the already overlapped image path, or `--mode sweep` to include the parallel copy and presentation-wait controls. `--preset single` selects B 384. The [DX12 and Vulkan comparison](R21_RENDERER_DUEL.md) now matches those IDs across backends, cross-checks Windows display events and measures energy. DX12 remains the player default.
