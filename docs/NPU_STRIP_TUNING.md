# Hexagon Swin strip autotuner

This tuner changes schedules at conversion time. To pick an existing model for a game without rebuilding it, use [pipeline calibration](PIPELINE_TUNING.md).

Use [compiler profiling and Q/K scheduling](V81_COMPILER_PROFILE.md) for `--profile`, `--optrace` and the bounded `--norm-budget` search. These diagnostics run separately from the clean promotion checks.

The [fidelity lab](FIDELITY_LAB.md) adds fixed-input attention replay and independent A640 scaling tests. See the [signed V81 study](FIDELITY_RESULTS.md) for the tested sites, timing conditions and rejection reasons.

The [software distillation search](SOFTWARE_DISTILLATION.md) starts from the installed schedule. It explores shared QKV packing, attention strips and FFN bands together, with cached rejections and independent temporal quality checks. See the [hardware results](SOFTWARE_DISTILLATION.md#hardware-results) before selecting a trial.

Run from the HexEn root with locally converted Preset B and Preset A
unified models. The search writes isolated trials under
`results/npu_autotune`. It leaves the installed model, overlay defaults
and source weights untouched. Allow several minutes per graph for the
first compilation. Repeating a run reuses verified compiles and collects
fresh inference results and timing samples.

```powershell
.\.venv\Scripts\python.exe -m scripts.tune_npu_strips --list
.\.venv\Scripts\python.exe -m scripts.tune_npu_strips --sdk-htp
```

The default pair is B384 and A512. Use `--target a384`, `--target b448`, `--target b512`, `--target b640`
or `--target a640` for one of the larger grids. The SDK option
selects the SDK HTP runtime for the child processes. Omit it for the OS
runtime. Record results from the two runtimes separately.

## Near the 30 ms budget

The tuner accepts `--target a384` for the 71-block 384 grid. The additional `--ffn` schedules for A384 and B640 keep the installed attention strips, activate the merged final pointwise block and vary the band height. The 16- and 32-row trials do not alter weights or activation bitwidths. Each control belongs to its own comparison. The SDK measurements below use four synthetic parity probes followed by six rounds in rotating, reversed order, with 64 calls per B640 round and 48 per A384 round. Some isolated trials ran while other schedules compiled. Energy samples were incomplete.

~~~powershell
.\.venv\Scripts\python.exe -B -m scripts.tune_npu_strips --target b640 --sdk-htp --rows 3,2 2,3 3,3 --rounds 6 --runs 64
.\.venv\Scripts\python.exe -B -m scripts.tune_npu_strips --target b640 --sdk-htp --ffn --rounds 6 --runs 64
.\.venv\Scripts\python.exe -B -m scripts.tune_npu_strips --target a384 --sdk-htp --rounds 6 --runs 48
.\.venv\Scripts\python.exe -B -m scripts.tune_npu_strips --target a384 --sdk-htp --ffn --rounds 6 --runs 48
~~~

See [the pipeline budget](PIPELINE_TUNING.md#limit-qnn-execution-time) to measure the total of two QNN calls using the installed context. Independent graph medians cannot establish a pair's p95.

### Isolated results on X2 Elite Extreme

| Target | Trial | Median ms | p95 ms | Spill MiB |
| --- | --- | ---: | ---: | ---: |
| B640 | 2 / 2 control | 20.345 | 20.547 | 28.3125 |
| B640 | 3 / 2 | 20.459 | 20.654 | 28.4375 |
| B640 | 2 / 3 | 20.413 | 20.597 | 28.4375 |
| B640 | 3 / 3 | 20.412 | 20.600 | 28.250 |
| B640 | Band control | 20.528 | 20.759 | 28.3125 |
| B640 | Merge 16 | 20.603 | 20.812 | 34.6875 |
| B640 | Merge 32 | 20.594 | 20.798 | 34.375 |
| A384 | 7 / 6 control | 28.595 | 28.820 | 5.500 |
| A384 | 7 / 4 | 28.874 | 29.050 | 5.5625 |
| A384 | 4 / 6 | 28.409 | 28.601 | 5.375 |
| A384 | 4 / 4 | 28.780 | 29.008 | 16.250 |
| A384 | Band control | 28.429 | 28.660 | 5.500 |
| A384 | Merge 16 | 28.674 | 28.873 | 5.500 |
| A384 | Merge 32 | 28.586 | 28.816 | 5.625 |

All ten challengers matched the U16 probes. No schedule passed the 1% gain requirement. The best A384 variant used four encoder and six decoder rows. Its initial 0.49% gain became 0.65% on an independent six-round repeat with no concurrent builds. It won all six repeat rounds. The table uses that repeat for A384 attention. Keep the installed schedules.

### Context comparison

The same B640 source measured 20.642 ms alone and 21.658 ms in the installed five-graph context. Registering only the B640 input and output in the full context gave 21.707 ms. Reversing runtime registration gave 21.714 ms. The 384 → 640 pair took 30.641 ms in the usual order and 30.655 ms in reverse. Values are medians of four rotated rounds of 36 executions, with matching output hashes, ION and fixed power. These probes do not identify the cause of the difference.

To test compiler ordering separately, run `python -m scripts.verify_qnn_order` with the local Preset B ladder and SDK. It builds a separate private context under `results/qnn_ladders` with 640 finalized first, restores the normal runtime registration order and compares all twelve presets against the installation. It does not install a model. Keep the generated trial local because it contains model data.

### Finalization order results

Run `python -m scripts.verify_qnn_order --adjacent` to build the two orders starting with 384 and 640 in parallel, then measure them serially. Every order keeps the original runtime registration order and all five graphs in one context. No extra graph switch or second context is required when using a trial. The compiler and SDK are required. All trials use local model data and stay out of the portable distribution.

The numbers here compare **unchanged sampling and arithmetic** in the installed and reordered Preset B ladders. Each row used its own four alternating rounds of 24 executions per preset. Times are medians of the per-round statistics. Independent recompilation can contribute to these differences.

| Compilation order | 640 median ms | 384 → 640 median ms | 384 → 640 p95 ms | 512 → 640 median ms | Graph checks |
| --- | ---: | ---: | ---: | ---: | --- |
| 640, 320, 384, 448, 512 | 21.686 → 20.672 | 30.596 → 29.853 | 30.913 → 30.056 | 35.909 → 34.719 | 2×384 regression over 5% |
| 640, 384, 320, 448, 512 | 21.687 → 20.811 | 30.581 → 30.195 | 30.869 → 30.417 | 35.913 → 35.058 | Passed |
| 384, 640, 320, 448, 512 | 21.710 → 21.513 | 30.584 → 30.210 | 30.868 → 30.541 | 35.931 → 35.627 | 640 gain under 1% |

Each candidate matched 60 raw U16 outputs across five grids and 96 temporal render hashes across twelve presets on synthetic data. The three trials retained the control's spill allocation at 640. The second order reduced the 640 median by 4.0% but raised the 320 and 384 single-pass medians by 3.2% and 3.5%. It is a candidate for 640-heavy use. No uniform order cleared a 30 ms p95 on the 384 → 640 pair. For that budget, see [first-pass Step](PIPELINE_TUNING.md#limit-qnn-execution-time).

### Sustained replay of the 640, 384, 320, 448, 512 order

Four matched 10-second rounds per configuration used the same synthetic 60 Hz scene, Async, Fast, boost 1.75, Local motion and temporal reprojection. Each cell shows the median of the installed results followed by the trial results. SoC energy is gross rail energy per fresh correction. The four matched samples per configuration do not establish battery life.

| Preset | QNN median ms | QNN p95 ms | Fresh/s | Age p95 ms | SoC mJ/fresh |
| --- | ---: | ---: | ---: | ---: | ---: |
| 1×640 | 21.670 → 20.829 | 22.074 → 21.136 | 41.13 → 44.33 | 51.85 → 51.79 | 428.53 → 403.12 |
| 384 → 640 | 30.633 → 30.111 | 31.195 → 30.650 | 29.03 → 30.58 | 68.58 → 68.56 | 565.82 → 554.21 |

The 640 preset passed the graph and replay checks. It improved throughput while displayed correction age barely changed. The mixed pair still exceeded 30 ms. Keep the original general-purpose ladder for smaller grids. To try the alternative, use the printed folder for the **640, 384** order followed by `\trial` as the `--config` directory. Exit the running tray app first. Start the normal app again to return to the installed model.

## Validate a complete stock ladder

New stock unified imports use the [centered B512 layout](#centered-b512-production-validation) (three encoder rows and mixed two- and five-row decoder strips), A512 decoder merge (16 rows) and A640 encoder/decoder layout (4/2). The direct converter accepts `--no-tuned-strips` for a control export. The selection applies to W4 ViT with W8 C512. Alternate attention modes, fast, HQ and 4K profiles retain their existing layouts.

For an older installed W4 ViT / W8 C512 unified model, use a local text list of at least two 2880 by 1800 BGRA frames, one path per line. Relative entries resolve beside the list. Exit the tray before swapping models.

~~~powershell
.\HexEn.ps1 --finish-qnn --target b512 a640 --sdk-htp --frames-list results\npu_main\unique.txt --install
~~~

Omit a target you have not imported. Omit `--install` to keep candidates under `results/qnn_ladders`. Each family is independent. Compiling A can take about an hour. A rerun checks the staged inputs against a fresh graph rewrite before using the compiled result. Already installed schedules are skipped.

The gate compares all five grids at the U16 boundary on four generated probes and every supplied frame. It checks the CPU weight packs and every output byte of all twelve full-resolution presets with temporal strength 0.30, reprojection and continuous history. By default it alternates control and candidate order across four rounds of 24 calls. The target must keep spill allocation equal or lower, win at least 75% of rounds, reduce median time by at least 1% and avoid a p95 increase. Increased spill remains experimental. Any other preset with over 5% regression in either statistic rejects installation. This tolerance accounts for unrelated timing variation.

Before installation the same two full contexts run matched Async local-motion replays at the target resolution, in single pass and same-grid double pass where available. Four alternating ten-second pairs follow two seconds of warm-up per arm. A regression blocks promotion when its median paired loss exceeds 5% and at least three quarters of the pairs get worse. This covers source p95 interval, displayed correction p95 age, fresh corrections per second and gross NPU and SoC mJ per fresh correction. Energy needs at least three matched pairs with sufficient coverage, the same rail source and matching AC state. Missing power readings do not establish savings or regression. Each report records the replay directory and raw context fingerprints.

Passed replacements keep a backup under the printed `previous-*` directory. To undo a change, exit HexEn, move the new model folder to an unused path outside `models` and restore the previous folder under its original name. Each validation JSON contains timing rounds, hashes and gate results. Compare the two builds in the [paired replay](NPU_DEADLINES.md#compare-two-full-qnn-bundles).

### Complete ladder results on X2 Elite Extreme

Four alternating rounds of 24 calls per entry, with SDK HTP, ION, fixed power and 1,000 microseconds of RPC polling. Values are the median of round medians in ms. Single-pass entries measure graph execution. Two-pass entries include both graphs and the native benchmark bridge. The earlier A512 improvement was present in both A bundles.

| Preset | A before to after | B before to after |
| --- | ---: | ---: |
| 1x_320 | 20.79 to 20.80 | 6.21 to 6.20 |
| 1x_384 | 29.06 to 29.04 | 8.55 to 8.52 |
| 1x_448 | 37.03 to 37.13 | 10.44 to 10.33 |
| 1x_512 | 47.20 to 47.23 | 14.58 to 13.86 |
| 1x_640 | 140.39 to 122.42 | 21.42 to 21.44 |
| 2x_320 | 41.61 to 41.62 | 12.43 to 12.45 |
| 2x_320_384 | 50.02 to 50.08 | 14.88 to 14.89 |
| 2x_384 | 58.31 to 58.14 | 17.07 to 17.07 |
| 2x_384_512 | 76.41 to 76.38 | 23.19 to 22.54 |
| 2x_512 | 94.42 to 94.28 | 29.00 to 27.72 |
| 2x_384_640 | 169.60 to 151.62 | 30.06 to 30.06 |
| 2x_512_640 | 188.03 to 169.80 | 36.23 to 35.43 |

B512 won four rounds out of four with a 4.93% lower median and p95 falling from 14.79 to 13.98 ms. Its spill allocation decreased from 13.625 to 13.563 MiB. A640 also won every round, with a 12.80% lower median and p95 falling from 141.13 to 123.08 ms. Spill fell from 24.625 to 21.313 MiB.

On each family the new context matched 120 raw U16 results and 240 full-resolution rendered frames exactly, including mixed two-pass presets. The test checked 20 local frames per preset. It establishes equality for this input set and calibration. The direct export path also matched separately rescheduled controls in all 7,705 A and 3,005 B graph, parameter and per-grid CPU files when calibrated with matching settings. Keep the calibration inputs and BLAS thread count fixed for reproducibility.

## What is searched

Use [FFN mode](NPU_FFN_TUNING.md) for pointwise feed-forward blocks,
skip conversions and decoder merges. The default search below covers attention.

The search varies the number of 8×8 window rows processed together in
the first and last full-resolution, single-head Swin blocks. Encoder
and shifted decoder heights can be different. The final strip includes
the remaining rows. The graph rewrite changes slice boundaries, batch-1
attention shapes and concatenation inputs. It leaves weight files,
per-axis scales, softmax temperatures, normalization, padding and all
activation encodings in place.

| Target | Encoder / decoder | Default trials in addition to the original |
|---|---|---|
| Preset B 384×224 | b00 / b30 | 2/3, 4/2, 2/2 |
| Preset A 512×288 | b00 / b70 | 6/4, 4/5 |
| Preset B 512×288 | b00 / b30 | 3/4, 4/4, 4/2, 3/5 |
| Preset B 640×360 | b00 / b30 | 2/4, 4/4, 4/2 |
| Preset A 640×360 | b00 / b70 | 3/4, 4/4, 4/2 |

To explore a different set, use a space-separated list of row pairs.

```powershell
.\.venv\Scripts\python.exe -m scripts.tune_npu_strips --target b384 --sdk-htp --rows 2,3 4,2 2,2 --rounds 6 --runs 120
```

- Use `--bundle PATH` with one target to select a nondefault unified model.
- Use `--frames-list PATH` to supplement the four generated probes with
  local 2880×1800 BGRA frames. Put one path per line. Relative paths
  resolve from the list's folder. The probes use the local lift weights
  and reset lanes. They test NPU boundary parity. Testing the complete
  NEON and display path requires the overlay.
- Use `--compile-only` to build controls and candidates without timing.
  Keep compiles and other workloads out of the measurement window.
- Use `--output PATH` for a fresh cache after model, toolchain or driver
  changes. Compiled trials reference local weight files. Keep all trial
  folders private and outside release archives.

## Large-grid workflow

~~~powershell
.\.venv\Scripts\python.exe -m scripts.tune_npu_strips --target b512 --sdk-htp --jobs 2 --frames-list results/npu_main/unique.txt --rounds 6 --runs 100 --stage-winner --verify-render
~~~

Provide your own list of local 2880 by 1800 BGRA frames. Parallel jobs
apply only to compilation, with a default of one and a maximum of four.
The tuner waits for all its compilers before measuring. Run one search at a
time for measurements. After the U16 checks, `--verify-render` tests each
standalone preset using the native full-resolution RGB-JBU compositor
and temporal history. It compares SHA-256 hashes against the installed
ladder on the complete sequence. The 512 trial covers 1x and 2x. A 640 trial
covers 1x only because both mixed presets require another graph. Only a successful check qualifies the
staged graph for a trial in a game. The installed ladder stays untouched.

A640 uses O2 and a maximum of four window rows on each side. Its shifted
decoder spans 81 windows per row. Five rows would exceed the 384-window
working-set limit. FFN and fusion studies remain specific to B384 and A512.

## Reading the report

Each target writes `summary.md` for a quick comparison and `summary.json`
with the control, candidate rows,
memory allocations, all rounds, rejection reasons and `timing_pick`.
Check `progress.json` for an in-progress run. A failed compile produces
a nonzero exit. A rejected schedule is a valid experiment.

1. The tuner validates the source layout and compares a deterministic
   FP32 attention calculation over the original and new strip boundaries.
   All variants must then match the installed ladder's U16 outputs byte
   for byte on the chosen probes. A separate deterministic input hash
   must also match across all timed rounds.
2. Each trial compiles an isolated graph at O3 (O2 on A640) with 8 MiB VTCM,
   DLBC and eight HVX threads. Timing uses cached ION, BURST, 1,000 µs
   fixed polling and the 30 ms HMX timeout. The order reverses in paired
   rounds and rotates between pairs. Medians and p95 are medians of
   per-round statistics after ten warmup calls per run.
3. The screen requires at least 1% lower median latency, wins in at least
   three quarters of paired rounds, no increase in p95 or allocated
   spill, and no increase in measured energy. A rail available for only
   one side of a comparison disqualifies that comparison.
4. The tuner samples Windows Energy Meter when the NPU or SoC rail is
   accessible. It integrates samples inside the timed graph interval,
   excluding context load, warmup and file I/O. An estimate needs at
   least three readings spanning 80% of the interval. The reported mJ
   per graph call include background consumption. The NPU and SoC rails
   overlap and should never be added. Missing values are null.

The largest score tensor and QNN spill allocation are memory sizes.
Neither measures bytes transferred to DRAM. `timing_pick` identifies a
candidate for a full ladder rebuild. Check `energy_complete` before
making energy claims. Always verify the rebuilt multi-graph context in
the overlay on the target runtime before changing the production default.

## December 14 results on X2 Elite Extreme

Use these timings for the isolated graphs. Each target has a freshly compiled
control. The selected B512 schedule won six of six rounds and A640 won four
of four. No B640 alternative qualified. Every graph matched all 24 U16 probes
against its installed ladder. We used the QAIRT 2.53 SDK runtime.

| Target | Window rows, encoder / decoder | Control median to selected ms | Control p95 to selected ms | Control spill to selected MiB |
|---|---|---:|---:|---:|
| B512 | 3 / 2 to 3 / 5 | 14.002 to 13.361 | 14.191 to 13.527 | 13.625 to 13.563 |
| A640 | 3 / 2 to 4 / 2 | 139.337 to 120.515 | 139.842 to 120.866 | 24.625 to 21.313 |
| B640 | 2 / 2 retained | 20.363 | 20.582 | 28.313 |

On B512, 3/4 improved latency while increasing spill. Testing a five-row
decoder improved both metrics. On A640, 4/4 was slightly faster at 119.801 ms
but increased spill to 27.813 MiB. The selected 4/2 kept nearly all the speed
gain and reduced allocation. On B640 the other schedules took 0.3% to 3.7%
longer. Compiler allocation is a guard against memory regressions. We could
not measure watts on this machine during these runs.

The selected graphs also matched the installed ladder byte for byte on 20
local 2880 by 1800 frames per standalone preset. These were B512 1x, B512 2x
and A640 1x. The installed multi-graph contexts and defaults remain unchanged.
Timing a single graph cannot predict the complete ladder.

### B512 in the overlay

A separate replay compared the installed five-grid model with the staged
3/5 single-graph context using the same 20 distinct source frames. Both
ran in Sync with eight threads, Fast composition, boost 1.35 and a forced
BURST vote. Each arm had two seconds of warmup and seven timed seconds.
Round two reversed the order. The table averages per-run statistics and
sums late updates across both runs.

| Preset and context | Median NPU ms | p95 correction age ms | Fresh corrections/s | Over 16.67 ms |
|---|---:|---:|---:|---:|
| 1x installed | 14.82 | 17.55 | 59.54 | 416 / 834 |
| 1x trial | 13.64 | 16.23 | 60.00 | 5 / 842 |
| 2x installed | 29.53 | 33.45 | 30.80 | 432 / 432 |
| 2x trial | 27.08 | 31.16 | 33.33 | 468 / 468 |

The 1x result crosses the processing budget at p95. Live capture, upload
and presentation still need time. The 2x result remains suited to a lower
correction rate. The isolated control above is the better estimate of the
schedule change itself because the replay also changes the context layout.

To repeat the wider B512 search, add `--rows 3,4 4,4 4,2 3,3 3,5 2,4 5,4`
to the large-grid command. The B640 comparison used six rounds of 80 timed
calls and A640 used four rounds of 24. To try your own verified B512 winner
with the default results directory, exit any running tray instance and use

~~~powershell
.\HexEn.ps1 --config .\results\npu_autotune\b512\e3d5 --preset 1x_512 --sync --threads 8 --fast --no-prefs
~~~

Use the path printed by your tuner if it selected a different schedule.
The trial uses the original CPU weights. Keep the original bundle in place.
The regular tray opens the complete installed ladder on your next launch.

### A640 overlay replay

In two ten-second alternating Sync rounds, mean p95 correction age fell from 145.33 to 126.86 ms. Fresh corrections increased from 6.95 to 7.94 per second. This is a slow-scene option. B remains the practical real-time family.

### B448 negative result

Keep the 2/3 layout. Six other schedules and the control passed 24 raw probes each. Across six rounds of 120 calls, 2/5 had the best isolated median at 10.039 ms versus 10.084 ms. Spill increased from 16.875 to 17.000 MiB. The only challenger matching the allocation, 4/4, took 10.095 ms. No variant met the 1% speed gate. Reproduce with `--target b448 --runs 120 --rounds 6`.

### Complete B ladder in the overlay

Two alternating rounds per mode used the same 20 local frames at a nominal 60 Hz, eight host threads, two seconds of warm-up and twelve measured seconds. The SDK HTP runtime on the X2 Elite Extreme executed the complete five-grid bundles. A separate host compilation was in progress. Values are means of the two runs, including means of per-run p95s.

| B512 mode | p95 correction age, ms | Fresh corrections/s | Graph ms per fresh correction |
| --- | ---: | ---: | ---: |
| Sync, 60 Hz deadline | 16.86 to 16.27 | 60.01 to 60.00 | 14.75 to 14.09 |
| Sync, BURST | 16.88 to 16.24 | 60.00 to 60.00 | 14.75 to 14.07 |
| Async, uncapped | 18.34 to 18.29 | 58.18 to 59.84 | 15.24 to 14.13 |

Separate ten-second two-pass B512 replays moved from 31.52 to 32.90 fresh corrections/s. Mean per-run p95 age fell from 32.25 to 31.10 ms. Both versions missed the 60 Hz budget on every two-pass execution.

Sync missed the 16.67 ms processing budget 332 times in 1,442 eligible corrections on the old graph and 11 times in 1,442 on the new graph. The asynchronous display cadence absorbed much of the latency difference. This replay excludes game rendering, WGC and display scanout. No power sensor reported enough data for a battery or energy conclusion.

## Repeating the local comparison

On December 12, 2026, the QAIRT 2.53 SDK HTP runtime returned the
following results. All seven isolated graphs passed the installed-output
comparison. NPU and SoC energy readings were unavailable.

| Target | Encoder / decoder rows | Median ms | p95 ms | Spill MiB | Faster rounds |
|---|---|---:|---:|---:|---:|
| B 384 | 4 / 3 control | 8.702 | 8.848 | 5.00 | — |
| B 384 | 2 / 3 | 8.776 | 8.941 | 5.00 | 0 of 6 |
| B 384 | 4 / 2 | 8.704 | 8.921 | 5.00 | 2 of 6 |
| B 384 | 2 / 2 | 8.775 | 8.962 | 5.00 | 0 of 6 |
| A 512 | 6 / 5 control | 47.200 | 47.517 | 17.19 | — |
| A 512 | 6 / 4 | 46.834 | 47.098 | 14.50 | 6 of 6 |
| A 512 | 4 / 5 | 47.600 | 47.867 | 17.19 | 0 of 6 |

Keep the current settings. A 512 with four decoder rows is the best
candidate for follow-up. It reduced the allocation by 15.6% and won
every round, but the 0.78% median latency reduction missed the 1% gate.
Changing only the encoder increased latency on both targets.

The X2 Elite Extreme run used 20 distinct local BGRA frames plus four
generated inputs. To repeat it in the development workspace with that
frame list present, run these commands separately and keep other NPU
workloads idle.

```powershell
.\.venv\Scripts\python.exe -m scripts.tune_npu_strips --target b384 --sdk-htp --frames-list results/npu_main/unique.txt --rounds 6 --runs 140
.\.venv\Scripts\python.exe -m scripts.tune_npu_strips --target a512 --sdk-htp --frames-list results/npu_main/unique.txt --rounds 6 --runs 60
```

Omit `--frames-list` on a clean machine or supply a local list. For a
power study, omit `--runs` so the tuner lengthens the timing window
automatically when the rails are available.

## Shifted decoder follow-up

The first shared-quantized-projection study changed output near the shifted edge. The follow-up kept all three projections, the two L2 normalizations, zero padding, the first five rows of windows, the last two and the final crop unchanged. The new explicit strip lists affect only complete rows in the middle. Every attention call retains batch one and stays under 384 windows. A separate reconstruction experiment concatenates attended interior windows before one inverse permutation.

The B512 regional probe runs from QKV projection through the final spatial crop on hardware. Four rounds of 120 timed calls per arm used the benchmark's patterned input. All five output hashes matched across the region. Only a complete graph can qualify for a render test.

| Interior schedule | Nodes | Median ms | p95 ms | Spill MiB |
|---|---:|---:|---:|---:|
| Installed 5 rows | 162 | 2.372 | 2.443 | 0 |
| Shared reconstruction | 148 | 3.482 | 3.564 | 15.6875 |
| 2 rows | 333 | 2.309 | 2.385 | 0 |
| 3 rows | 238 | 2.382 | 2.458 | 0 |
| 4 rows | 200 | 2.414 | 2.472 | 0 |

The two-row interior won all four region rounds. Across six alternating 120-call rounds on complete isolated B512 graphs, median latency fell from 13.450 to 13.224 ms and p95 fell from 13.619 to 13.369 ms. The new graph matched all 24 U16 probes and won all six rounds. Its spill allocation grew from 13.5625 to 13.75 MiB. That violates the existing guard and prevents promotion.

The follow-up restored a pair of five-row strips among ten two-row interior strips. All arrangements matched 24 raw outputs. The control and each challenger used six alternating rounds of 120 calls on the same signed device.

| Position of restored pair | Median ms | p95 ms | Spill MiB | Outcome |
|---|---:|---:|---:|---|
| Control, original schedule | 13.455 | 13.620 | 13.5625 | Installed |
| Front | 13.355 | 13.501 | 13.50 | Below 1% |
| Back | 13.422 | 13.566 | 13.5625 | Below 1% |
| Center | 13.307 | 13.471 | 13.5625 | Isolated screen passed |

The centered mix reduced median latency by 1.10% and matched every byte of 20 full-resolution frames for each of 1×512 and 2×512. It keeps the original five-row first strip and two-row last strip. The interior is five two-row strips, two five-row strips and five more two-row strips. The raw graph and build record specify this layout. The isolated trial inherited the original ladder schedule label. The full ladder records `e3d5-centered`. The original full-ladder gate required a strictly smaller allocation, so a tie initially stopped promotion. The revised gate admits ties and requires a full comparison against the installed ladder. Use the explicit centered upgrade path to evaluate it even when the earlier 3/5 schedule is installed.

~~~powershell
.\HexEn.ps1 --finish-qnn --target b512 --centered --sdk-htp --frames-list results/npu_main/unique.txt --rounds 6 --runs 60
~~~

Add `--install` to swap only after the checks pass. The centered candidate and its report have their own `b512-centered` names under `results/qnn_ladders`. The earlier ladder records remain intact.

Run the developer probe, then generate mixed plans by restoring two wider strips near the front, back or center of the interior. The output JSON is a seed list for the common search. The full comparison keeps the installed bundle read-only.

~~~powershell
.\.venv\Scripts\python.exe -B -m scripts.profile_shifted --target b512
.\.venv\Scripts\python.exe -B -m scripts.profile_shifted --target b512 --mix 2
.\.venv\Scripts\python.exe -B -m scripts.distill qnn --target b512 --seed results/shifted/b512/mix.json --budget 3 --batch 3 --jobs 1 --rounds 6 --runs 120 --frames-list results/npu_main/unique.txt --output results/shifted/full --verify-render
~~~

With [automatic two-pass scheduling](ATTENTION_AND_TEMPORAL.md#two-pass-correction-age), the centered mix also ran in the overlay on the same local 20-frame cut sequence. Two alternating seven-second runs per arm used the installed ladder as control and the isolated context as trial. The trial reduced p95 QNN time by 0.65 ms at 1× and 1.32 ms at 2×. P95 correction age changed by only −0.08 and −0.07 ms respectively. The replay also changes context size, so use the isolated comparisons above for the strip effect. These limited tests do not establish a battery or live game benefit.

## Centered B512 production validation

Promoted `e3d5-centered` over `e3d5` on the X2 Elite Extreme. Both full Preset B contexts used SDK HTP. Six alternating rounds measured 60 calls per preset per arm. Times below are medians of the six round statistics.

| Preset | Median ms, previous to centered | p95 ms, previous to centered | Median wins |
|---|---:|---:|---:|
| 1x_320 | 6.254 to 6.262 | 6.381 to 6.347 | 2/6 |
| 1x_384 | 8.647 to 8.653 | 8.780 to 8.801 | 3/6 |
| 1x_448 | 10.512 to 10.455 | 10.668 to 10.623 | 6/6 |
| 1x_512 | 14.033 to 13.874 | 14.240 to 14.054 | 6/6 |
| 1x_640 | 21.425 to 21.407 | 21.744 to 21.750 | 5/6 |
| 2x_512 | 28.003 to 27.852 | 28.296 to 28.157 | 6/6 |

The single-pass median improved by 1.13% and p95 by 1.30%. No other preset increased by more than 0.25% in either statistic. B512 spill stayed at 14,221,312 bytes (13.5625 MiB). The compiled context grew by 84 KiB. All 120 raw U16 comparisons matched across five grids, as did all 240 temporal renders across twelve presets on a 20-frame 2880 by 1800 sequence.

Four paired 60 Hz headless replays per preset measured the following median changes relative to the previous ladder. Each percentage is the median of the changes within matched pairs.

| Preset | Source interval p95 | Correction age p95 | Fresh corrections/s | NPU mJ/fresh | SoC mJ/fresh |
|---|---:|---:|---:|---:|---:|
| 1x_512 | +0.03% | +0.27% | -0.39% | -0.92% | +4.15% |
| 2x_512 | -0.09% | -0.19% | -1.13% | +2.16% | +2.45% |

Single-pass SoC energy per fresh correction rose in all four pairs. Double-pass SoC readings varied from -20.45% to +35.75%. Neither crossed the paired regression threshold. These results establish a graph latency improvement. Live game performance and battery life remain unverified.

The promotion used the centered command above with `--install`. The local report at `results/qnn_ladders/b512-centered-validation.json` records the backup path, both fingerprints and every timing round. The default stock conversion reproduced the staged files from both the original and the 3/5 inputs. Running the upgrade again skips a ladder already labeled `e3d5-centered`.
