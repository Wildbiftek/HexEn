# HexEn lap charts

## Pit Crew · player timing

Compare the [four one-minute HDR trials](R13_DISPLAY_LAB.md#clair-obscur-and-power)
before using the model table to choose a preset. On this X2 Elite Extreme,
the B 320 → 384 pair delivered about 18 fresh corrections per second in
Clair Obscur, even though the model itself took about 15 ms on the neural
bench. Capture, game load, scheduling and display all affect delivery.
r13 reuses the compiled ladders measured below.

## r12 Flywheel · V81 unified timings

Median NPU time for one pass or a chain of two passes on Snapdragon X2 Elite Extreme. The two-pass rows time both graphs back to back. These measurements exclude capture, composition and presentation. See the [test method](DISTILLED_EXPERIMENTS.md#unified-conversion-and-promotion) and [live game timing](GAME_PACING.md#pending-copies-and-redraw-cooldowns).

| Preset ID | Preset B | Preset A |
|---|---:|---:|
| `1x_320` | 6.32 ms | 20.79 ms |
| `1x_384` | 8.73 ms | 28.78 ms |
| `1x_448` | 10.55 ms | 35.62 ms |
| `1x_512` | 13.81 ms | 47.19 ms |
| `1x_640` | 20.68 ms | 76.06 ms |
| `2x_320` | 12.66 ms | 41.60 ms |
| `2x_320_384` | 15.20 ms | 49.70 ms |
| `2x_384` | 17.48 ms | 57.68 ms |
| `2x_384_512` | 22.69 ms | 76.12 ms |
| `2x_512` | 27.56 ms | 94.28 ms |
| `2x_384_640` | 29.60 ms | 104.92 ms |
| `2x_512_640` | 34.60 ms | 123.41 ms |

## Historical player comparisons

**[Download the interactive dashboard](PERFORMANCE.html)** and open the saved HTML file in a browser. It works offline. On GitHub, open the file and choose **Download raw file**. Select Preset A or B and click a row in **Sync history**. The line shows that mode in each player version. The two smaller bar charts show what changed when the NPU schedule itself was tuned.

![Sync processing time for twelve modes on Preset B and Preset A](images/hexen_performance.svg)

For r10 builds, see [Slipstream timing and CPU trials](SLIPSTREAM.md) and the [Dragonfly V81 study](DRAGONFLY_V81_STUDY.md): stock r10 Preset A conversions promote the 7-stage heterogeneous `O=3+O=2` zero-spill `A640` partition (**`78.70 ms` NPU**, `-35.8%` vs the archived `123.19 ms` monolithic `O=2` row below) and `e2d4` `A448` (**`35.29 ms` NPU** vs `37.87 ms` below). The archived charts and table below preserve the original r9 Glass baseline.

## Where the 30 ms target lands

On this Snapdragon X2 Elite Extreme, the source player used eight CPU threads, native composition, boost 1 and temporal weight 0.30 at 2880 × 1800. Processing includes input packing, QNN execution, the bridge between passes, decoding and composition. It excludes Windows capture, the panel, presentation and the game. The bars above use independent horizontal scales for the two families.

| Uniform preset | B NPU / processing ms | A NPU / processing ms |
| --- | ---: | ---: |
| 1× 320 | 6.53 / 8.64 | 21.15 / 23.29 |
| 1× 384 | 9.27 / 11.42 | 29.15 / 31.56 |
| 1× 448 | 10.97 / 13.30 | 37.87 / 40.44 |
| 1× 512 | 14.18 / 16.70 | 47.97 / 50.69 |
| 1× 640 | 21.85 / 24.75 | 123.19 / 126.39 |
| 2× 320 | 13.17 / 15.66 | 42.14 / 44.69 |
| 320 → 384 | 15.64 / 18.52 | 50.44 / 53.34 |
| 2× 384 | 18.02 / 20.83 | 58.23 / 61.37 |
| 384 → 512 | 23.01 / 26.29 | 76.88 / 80.44 |
| 2× 512 | 27.87 / 31.12 | 94.85 / 98.67 |
| 384 → 640 | 30.79 / 34.60 | 152.63 / 156.36 |
| 512 → 640 | 36.46 / 40.35 | 171.48 / 175.55 |

- **Single pass.** B640 and A320 fit under 30 ms even at the measured processing p95. A384 fits the NPU budget but averages over 30 ms with the rest of the pipeline.
- **Two passes.** B384 → 512 fits at 27.01 ms p95. Two full passes of B512 reached 31.68 ms p95. If the latter is too slow, try First pass → Balanced, then check moving edges.
- **Foveated.** A512 with a fixed 320 working grid took about 23.1 ms median. The [image study](COMPOSITOR.md#fixed-single-pass-grids) found that preserving the center's sample spacing did not consistently lower spatial error versus ordinary 320. Inspect the scene before choosing a mode.
- **Async.** Watch fresh corrections per second and the age of the displayed result. With Local Motion Compensation, B512 delivered about 60 fresh corrections per second, B640 about 39 and A512 about 21 on a synthetic 60 Hz pan. The dashboard pairs each with global reprojection and includes suppression rates.
- **Studio.** The reference bundles have different compiled grids and a different workload. The 4K tab uses synthetic stills at 3840 × 2160. Tiled modes process a global image and multiple overlapping regions.

## What the history means

The **release history** reruns the archived players with today's installed graphs and a common four-frame sequence. Each chart point pools 24 measurements from two runs in opposite order, after four warm-ups per run. r4 and r6 report only NPU time. r5 shared r4's inference code. All released players in this comparison and the source player produced matching uniform frame checksums. A small drift between points is weak evidence of a speed change. The replay excludes improvements that affect window capture or presentation.

The **schedule changes** use separate paired experiments. Each bar pair has its own control. Read [the 3/5 B512 and 4/2 A640 trials](NPU_STRIP_TUNING.md#complete-ladder-results-on-x2-elite-extreme), [centered B512](NPU_STRIP_TUNING.md#centered-b512-production-validation) and [private A448 plus five-stage A640](PRESET_A_GRID_STUDY.md#combined-player-result) for the exact comparisons. Two-pass native ladder measurements include the native bridge. The private player records only the two QNN calls. The installed player timings above exclude the private optimization.

**Foveated** covers every distinct supported Sync grid and policy at the default requested center size on the standard ladders. A448 Step and fixed 384 share the same map at this size. **Async** uses the headless player with a moving foreground, a reversing pan and no artificial NPU cap. The test discards one second of warm-up and measures three seconds per setting. **Studio** discards one warm-up then measures four renders with reset history. Small samples can miss rare stalls. Use a [matched game test](NPU_DEADLINES.md#matched-qnn-sessions) before inferring game performance or energy savings.

## Refresh a local report

The historical study requires a source checkout with the local r4, r6, r7 and r8 portable archives unpacked in `dist`, the two standard bundles, both local reference bundles, and the local schedule verification records. The published dashboard is self-contained and needs none of these. Run the following on the benchmark device with the same [private scene splits](PRESET_A_GRID_STUDY.md). The player consumes local data only. Never publish a private dataset or the contents of `results`.

~~~powershell
$py = ".\.venv\Scripts\python.exe"
$frames = "results\npu_main\unique.txt"
foreach ($set in "history","source","focus") {
    & $py -B -m scripts.benchmark_mode_history --set $set --frames-list $frames
}
& $py -B -m scripts.benchmark_mode_extras
& $py -B -m scripts.render_mode_history
~~~

The renderer checks grid coverage, player identity, timing counts and matching frame checksums. It writes the browser report, the chart above and a numeric CSV in `results/mode_history`. Preserve the original measurement date for archived results. Update the context and date in the template when repeating the study with new hardware or data.
