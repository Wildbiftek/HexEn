# r20 · What holds up the display?

**Keep DX12 Overlap and B `2x_320_384` as the X2 quality default.** A full compute resolve amplifies contention. Single-pass 448 is a useful latency choice at a measurable fidelity cost. The most promising scheduling intervention belongs in a renderer we control.

This follows [r19](R19_GPU_SCHEDULING_AND_VULKAN.md) and complements the [r20 QNN and energy work](R20_PROFILE_GUIDED_ENERGY.md). Measurements use a generated x64 DX11 window, WGC, the actual player and local V81 inference on X2 Elite Extreme, Adreno X2-90 driver 32.0.181.0, AC, 2880 × 1800 at 120 Hz. The [game trial](#clair-obscur) is separate. No game or DWM packet attribution. Display times come from Windows display events. Actual panel response was outside the test. No result here authorizes a shipping profile change.

## Generalized Hybrid

Two 12-second runs per path in alternating order on a repeating window. Each preset had its own paired CPU control. The checks require GPU refinement, opaque frames, Overlap and direct input without full-frame copies. Compatible CPU display events were incomplete, so the table omits CPU display FPS. Power is short-run whole-SoC power, including other work. One paired CPU run overlapped build activity.

| Preset B | Displayed FPS | Fresh corrections/s | p95 correction age, DX12 / CPU (ms) | SoC, DX12 / CPU (W) |
|---|---:|---:|---:|---:|
| 448 HDR | 119.45 | 63.49 | 34.75 / 47.50 | 23.81 / 36.40 |
| 384 SDR | 119.69 | 66.83 | 34.47 / 37.36 | 21.85 / 32.64 |
| 320 → 384 HDR | 119.25 | 54.04 | 46.85 / 54.97 | 24.40 / 38.37 |

448 delivered about 17% more fresh corrections than the pair across these separate HDR series. The generated 60 Hz replay used Async, Local Motion, reprojection, Boost 1.35, no foveation and the 2×512 reference. Its error score rose from 4.287 to 7.217 against a 4.537 acceptance limit. Replay p95 age fell from 36.22 to 19.52 ms. These are host replay scores, separate from the desktop timings and human preferences.

## Where the time went

The [r19 checklist](R19_GPU_SCHEDULING_AND_VULKAN.md) gives the three desktop control commands. The pressure fixture submits 32 draws per batch, two batches deep, in four separate submissions for five seconds per 15-second run. Each schedule ran twice in reverse order with the half-refresh source. The table gives medians of run-level pulse results on the confirmation build. Counts cover both runs. Retain drops and timeouts even when they make displayed-only latency look better.

| Schedule | Ready to display p95 (ms) | Shown/s in burst | Timeouts | Dropped |
|---|---:|---:|---:|---:|
| Overlap | 82.30 | 42.53 | 0 | 0 |
| Single direct list | 76.67 | 35.62 | 0 | 147 |
| Full compute then direct copy | 309.34 | 13.00 | 43 | 0 |

The full compute path already existed in [r16](R16_LATENCY.md). We fixed its missing split-wipe inputs and added timestamps around the direct copy. The two runs had p95 compute reconstruction spans of 127.0 and 118.2 ms, waits of 35.6 and 38.3 ms **after both compute completion and copy submission**, and copy spans of 0.310 and 0.306 ms. The display tail was 8.6 and 8.1 ms. The same path at 448 reached 322.27 ms ready-to-display p95 versus 78.74 ms with Overlap. GPU spans include interruptions. Percentiles cannot be added.

The [11On12 checkout contract](https://learn.microsoft.com/en-us/windows/win32/api/d3d11on12/nf-d3d11on12-id3d11on12device2-unwrapunderlyingresource) places pending waits on the consuming queue. Keep the compute completion fence before the direct copy and the previous copy fence before scratch reuse. One 2880 × 1800 FP16 scratch texture costs 39.55 MiB. Earlier backbuffer UAV and compute-queue flip-buffer copy attempts failed on this stack. A fast empty marker on a separate queue cannot predict a texture-dependent pass or the final join.

### What the scheduler trace establishes

A separate bounded GPU-only DxgKrnl capture matched 1,205 of 1,206 independent markers in four runs of single-list direct rendering and blit. Zero probes exceeded 20 ms. The new analysis also reports all intervals below that threshold and matches a render packet only if it uniquely encloses both calibrated GPU markers within the submission bracket.

- For enhancement, 299/302 and 296/301 packets qualified. Submission to enqueue p95 was 0.049 and 0.048 ms. Enqueue to dispatch was 16.70 and 16.72 ms. The first-to-last GPU span was 2.14 and 2.27 ms.
- Blit matched 603/603. Enqueue to dispatch still took 12.24 and 12.56 ms p95 despite a 0.22 ms GPU span.
- This trace was a milder regime at roughly 60 shown/s. It establishes queue delay even on blit. It cannot assign the severe runs above to a particular rival, prove preemption or exclude display-manager delays in games. The independent marker adds a submission and is restricted to direct trials.

## Experiments worth keeping

### Cooperative producer

The graphics sweep holds the player fixed and varies producer submission count. Each in-flight slot owns its command lists until fence retirement per [ExecuteCommandLists](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12commandqueue-executecommandlists). The seed, work count and output checksum stay fixed. The tuner checks actual rival draws/s as well as cadence, latency, freshness, power and timeouts.

On the repeating-window sweep, one / four / sixteen submissions produced 86.26 / 74.31 / 80.68 ms p95 ready-to-display and 34.41 / 48.95 / 40.22 shown/s under load. Four improved p95 in both orders but the control had two timeouts and four had one. Sixteen regressed in reverse order. These knobs affect a cooperating renderer. HexEn cannot subdivide an unrelated game's submitted buffers.

A second one-versus-four comparison confirmed the direction in both orders. Median p95 fell from 130.91 to 92.22 ms, displayed burst cadence rose from 29.02 to 35.82/s, competing work changed from 1,778 to 1,765 draws/s and gross SoC power from 31.50 to 31.78 W. Drops fell from 118 to zero. Timeouts fell from seven to one. Both policies fail the timeout gate. Add `--producer-duel gfx-four` to the sweep to repeat this pair.

### Shader specialization

The driver reported both SM 6.2 and native 16-bit operations. The optional [DXC](https://github.com/microsoft/DirectXShaderCompiler/releases) study uses strict SM 6.2 and checks for native half subtraction in the DXIL. Only color differences and range arithmetic were narrowed. The regular player needs no DXC installation. Four mirrored offscreen rounds, 12 warmups and 60 iterations, with dirty upload skipping throughout.

| Shader | Reconstruction median (ms) | Total GPU median (ms) | Max absolute error |
|---|---:|---:|---:|
| FXC control | 1.406 | 2.032 | 0 |
| DXC float | 1.286 | 2.058 | 0.000122 |
| DXC selective half | 1.226 | 1.923 | 0.006836 |
| FXC dedicated final draw | 0.930 | 1.492 | 0 |
| DXC dedicated final draw | 0.990 | 1.566 | 0.000122 |

The FXC specialization shares `reconstruct` and removes other pass branches from accepted final draws. The initial sweep missed the 5% improvement requirement in at least one order. A second four-round run with the shared shader entry point passed the offscreen reconstruction gate. Its median reconstruction time fell from 1.629 to 1.251 ms and total GPU time from 2.259 to 1.918 ms with zero output differences. In a separate milder WGC test, p95 went from 31.25 to 31.22 ms, with 59.76 versus 59.71 shown/s. Keep it a timed experiment. The DXC paths fail exact equality even with strict compilation.

A follow-up at full source rate on the 120 Hz panel with four-chunk pressure and queue tracing improved p95 in both orders, from 30.91 to 28.07 ms and from 27.95 to 23.77 ms. Median p95 fell 11.9% from 29.43 to 25.92 ms. Reconstruction span p95 fell from 1.96 to 0.84 ms and from 1.16 to 0.85 ms. Displayed burst cadence rose from 110.61 to 112.77/s with zero timeouts in either arm. Gross SoC power rose from 34.19 to 35.19 W and fresh corrections slipped from 50.37 to 49.47/s. This regime was smoother than the earlier producer sweep. Compare within a series only.

## Clair Obscur

Four 16-second runs in a focused 2880 × 1800 HDR scene used B 320 → 384 with Local Motion, capture timestamps and independent game and overlay presentation histories. One interrupted start before this series was excluded for focus loss. No game images were saved. Figures are medians of the two run-level measurements in reversed order, except timeout totals.

| Measurement | Overlap | Dedicated draw |
|---|---:|---:|
| Game submissions/s | 21.84 | 22.35 |
| Displayed overlay frames/s | 21.69 | 22.17 |
| Render span p95 (ms) | 1.33 | 0.95 |
| Capture ready to display p95 (ms) | 102.54 | 94.37 |
| Correction age p95 (ms) | 104.95 | 119.81 |
| Fresh corrections/s | 18.97 | 18.38 |
| SoC power (W) | 51.04 | 50.71 |
| Gross SoC mJ per fresh correction | 2699 | 2773 |
| Presentation timeouts | 1 | 4 |

The first pair improved from 106.73 to 89.84 ms. In reverse order the dedicated draw took 98.89 ms against 98.34 ms for the control. A faster shader alone fails the release test. Most time still passed between presentation submission and render completion. The game submission rate measures workload cadence while the overlay covers the source.

### Adaptive trial

Use `dx12-direct-clock-adaptive-final-overlap` in a timed renderer comparison. After two consecutive windows of at least 250 ms each at 90 or more admitted inputs/s, switch accepted draws to the specialized shader. Fall back below 75/s or immediately after a gap over 40 ms or a new presentation timeout. Reuse both pipeline states and the existing clock. Session reports include `hybrid.final_draw` counts for each path and transitions. These thresholds are provisional. Auto and saved profiles remain unchanged.

Offline playback of recorded checkout timestamps through the selector, without feeding timeout events, selected the dedicated path for 0 of 1,383 game intervals, 0 of 3,534 half-refresh intervals and 6,534 of 6,829 high-rate intervals. This is a routing check only. In a live synthetic run with the game still open, neither adaptive run reached the high-rate threshold. All 1,152 accepted draws stayed on the standard shader. The pixel test also forces consecutive switches against the reference.

### Neon Abyss 2 at 120 FPS

Two mirrored 13-second runs per path at 2880 × 1800 HDR, Window WGC,
Async Quality B 320 → 384, AC. Each adaptive run switched once and stayed
on, with 1,410/1,463 and 1,419/1,470 specialized draws. No admission
timeouts. Medians of the two runs per arm follow.

| Metric | Overlap | Adaptive final |
|---|---:|---:|
| Game submissions/s | 120.00 | 119.96 |
| Game submission interval p99 (ms) | 10.99 | 12.76 |
| GPU reconstruction p50 (ms) | 1.990 | 1.594 |
| GPU reconstruction p95 (ms) | 2.022 | 1.811 |
| Fresh corrections/s | 55.59 | 50.54 |
| Correction age p95 (ms) | 42.88 | 50.68 |
| SoC power (W) | 32.93 | 32.31 |
| Gross SoC mJ per fresh correction | 592.58 | 639.17 |

The game trace covered the source. PresentMon returned zero overlay rows,
even after starting overlay tracking before game tracking. Reverted that
collector change. No overlay display latency or drops can be inferred from
these game runs. The first incomplete series lost focus and is excluded.
The selector worked, but its corrections were older in both orders.
Cadence alone is a poor signal for choosing this shader.

In a separate generated 120 Hz HDR scene the overlay trace worked. Two
14-second runs per arm switched 3,159 of 3,260 draws. Capture-ready to
display p95 changed from 15.59 to 17.35 ms in the first pair and from
22.66 to 14.98 ms in reverse. Drops rose from 41 to 46 across both runs
with zero timeouts. Keep the specialized draw as a lab control.

### Cooperative fixed lists

The earlier sweep changed command-list recording as well as submission count. The new `--cooperative-lists` test uses the [host helper](R17_COOPERATIVE.md) to group the same 32 closed lists into one, four or sixteen submissions. Two reversed rounds preserved the checksum. With the game open in the background, the final control lacked enough displayed samples and all arms timed out. The tuner correctly withheld a ranking. Keep this separate from the earlier one-list-per-chunk measurements.

### Clean cooperative run

Closed the competing game. With the generated HDR window, two 15-second
runs per configuration in mirrored order used five-second pressure pulses
at depth two. All 32 independent lists had the same work and checksum.
The first column is the number of submissions per batch. Latency is capture
ready to display during the pulse. Drops and timeouts are totals across
both runs. Other summary columns use medians of run measurements.

| Groups | p95 forward / reverse (ms) | Rival draws/s | Fresh/s | SoC W | Drops | Timeouts |
|---:|---:|---:|---:|---:|---:|---:|
| 1 | 96.99 / 106.35 | 1748 | 38.99 | 31.52 | 74 | 2 |
| 4 | 78.85 / 70.59 | 1692 | 43.09 | 32.73 | 12 | 0 |
| 16 | 64.53 / 65.04 | 1704 | 44.39 | 32.91 | 60 | 1 |

Four groups of eight are the preferred **host experiment**. They retained
96.7% of rival throughput, improved median p95 by 26.5% and cost about
1.2 W extra across the SoC. Sixteen dropped 60 frames in the reverse run.
The control timed out twice, invalidating automatic selection for the
entire sweep. The report now identifies control and candidate timeouts
separately. A clean desktop removes unrelated GPU traffic, but does not
guarantee a stall-free control.

The separate four-run confirmation improved p95 from 99.27 to 72.18 ms
and 114.28 to 66.12 ms. Mean rival throughput across the pair was
1,746 versus 1,698 draws/s. The control timed out three times, four
groups never timed out, but four groups recorded 59 drops against zero.
The confirmation also failed the automatic gate.

Across both studies, **all 205 drops** were submitted before the pressure
pulses, at least 2.5 seconds before they started. Grouping cannot be
credited with avoiding those drops. The report now breaks down drops by
Present start time before, during and after the pulse while still applying
the original whole-window veto. Separate startup from sustained pacing in
the next longer host run.

## Next tests in order

1. Restore overlay event coverage in high-rate games. Verify the overlay process and swap chain against DXGI present IDs. Check for missed 8.33 ms update boundaries around inference completion before trying a freshness-aware selector.
2. Check four groups against one in a cooperating application under sustained load. Require at least 5% p95 improvement in each order, zero timeouts, ≥95% rival throughput and all existing `soc_scope` cadence, power and freshness checks. Keep the reference path available.
3. Only pursue the Vulkan/ION port if a small interop prototype improves displayed latency including synchronization. The r19 copy saving alone was about 0.15–0.31 ms. Keep the existing motion path.

## Reproduce

Use an unlocked HDR desktop and a local B bundle. The pressure tests run generated content. Use the run directory printed by each command. For the graphics sweep, run `scripts.tune_pipeline --screen-soc` on that directory. For the renderer trials, use `scripts.renderer_report` with `--overlay-only` and `scripts.dx12_residence` for runs with GPU timestamps. Supply the optional compiler only for the last shader study.

```powershell
$py = ".\.venv\Scripts\python.exe"
& $py -B -m scripts.run_universal_overlay --build-only
& $py -B -m scripts.graphics_lab --panel --wgc --auto-vulkan --cache
& $py -B -m scripts.pace_dx11 --producer-study --graphics-sweep --measure-energy --seconds 15 --rounds 2 --hdr on
& $py -B -m scripts.pace_dx11 --preset 2x_320_384 --hdr on --scene half-refresh --display-events --measure-energy --seconds 15 --rounds 2 --graphics-pulse 4 --dx12-queue-trace --compositors dx12-direct-clock-overlap dx12-direct-clock dx12-direct-clock-resolve-overlap --include-retired
& $py -B -m scripts.pace_dx11 --preset 2x_320_384 --hdr on --scene half-refresh --display-events --measure-energy --seconds 15 --rounds 2 --graphics-pulse 4 --compositors dx12-direct-clock-overlap dx12-direct-clock-final-overlap --include-retired
& $py -B -m scripts.pace_dx11 --preset 2x_320_384 --hdr on --scene repeats --display-events --measure-energy --seconds 15 --rounds 2 --graphics-pulse 4 --dx12-queue-trace --compositors dx12-direct-clock-overlap dx12-direct-clock-final-overlap --include-retired
& $py -B -m scripts.hybrid_study --dxc (Get-Command dxc.exe).Source --rounds 4 --iters 60
```

For the cooperative test append `--cooperative-lists` to the graphics sweep above. For the game, supply the foreground game's numeric PID and leave it focused.

```powershell
& $py -B -m scripts.pace_game --pid $gamePid --bundle models/dlss5_presetb_unified --display-events --measure-energy --thermal-samples --rounds 2 --seconds 16 --dx12-queue-trace --arms dx12-direct-clock-overlap dx12-direct-clock-final-overlap --include-retired
```

For a high-rate game replace the final arm with `dx12-direct-clock-adaptive-final-overlap`.
Use `scripts.renderer_report $runFolder` for the paired display check.
If only game timings were available, `scripts.renderer_report $runFolder --routing-only`
isolates the selector's decisions and GPU work. It omits displayed FPS
and latency, leaves drops unknown and cannot qualify a display result.
Repeat the cooperative control against four groups alone by adding
`--producer-duel gfx-four` to the fixed-list sweep.

The optional packet study requires one UAC approval for the bounded GPU-only helper. The ordinary display tests above do not need it.

```powershell
& $py -B -m scripts.pace_dx11 --preset 2x_320_384 --scene half-refresh --hdr on --seconds 15 --rounds 2 --display-events --measure-energy --graphics-pulse 4 --dx12-dispatch-probe --scheduler-gpu --compositors dx12-direct-clock dx12-direct-clock-blit
& $py -B -m scripts.dx12_packets $runFolder
```
