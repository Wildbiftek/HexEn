# Signed V81 profiling and Q/K scheduling

Start here if the Hexagon graph itself is slow. If completed edits are arriving late despite stable graph time, start with the [player timing guide](GAME_PACING.md).

The strip tuner can now use counters from compiled graphs to choose which normalization sites to test. The default player and importer do not profile, use these schedules or acquire new dependencies. Existing ladders stay in place. This work uses the Windows ARM64 QAIRT tools and the catalog-backed V81 runtime. All diagnostics stay local under `results`. The generated contexts, graph inputs, dumps, traces, QHAS pages and cache keys are private.

The [b70 decoder study](DECODER_STUDY.md) follows the slow exit block into A448 and A512 and tests independent shortcut, normalization and output layouts. The [Dragonfly V81 study](DRAGONFLY_V81_STUDY.md) extends `scripts/v81_trace.py` with Crouton role attribution, 8-HVX wave efficiency, and HVX/HMX stall breakdowns, evaluates Preset B and A448 layout/FFN/transpose rewrites, and tests heterogeneous `O=3` boundary + `O=2` interior compilation on partitioned A640.

## Run a bounded search

Use the repository root, a source checkout, your existing bundle and the QAIRT SDK. Close other active effects and fold the lens for clean timing. The following example lists the eligible pairs without accessing the accelerator. The next command actually profiles and compiles an isolated stock graph and up to three alternatives. The final command adds the scalar profiler to a conventional strip search.

```powershell
$py = ".\.venv\Scripts\python.exe"
& $py -m scripts.tune_npu_strips --target b512 --bundle models/dlss5_presetb_unified --norm-budget 3 --list
& $py -m scripts.tune_npu_strips --target b512 --bundle models/dlss5_presetb_unified --norm-budget 3 --sdk-htp --jobs 4 --rounds 4 --runs 48 --output results/fidelity_v1/compiler-profile/search
& $py -m scripts.tune_npu_strips --target a448 --profile --sdk-htp --rows 2,4 --output results/fidelity_v1/compiler-profile/strips
```

- `--profile` records a BASIC and a detailed submission per exact candidate. The runner starts a fresh process for each submission and checks the raw output digest. Every profile uses the same deterministic native input for a given shape. Clean timing, control parity and telemetry still use the normal tuner. Use `--frames-list` to include local image probes.
- `--norm-budget N` ranks eligible pairs using their combined Q and K work. It tries distinct layouts at the first two hot pairs, then single-site variants. The budget counts candidates and excludes stock. Unusable or zero-only counters cannot justify selection. A profile prioritizes experiments and cannot approve a winner. This mode has no staging option.
- `--seed-control` lets the tuner rank sites from the private isolated control for the same grid and optimization level. It checks the control receipt, graph and session before reuse. The tuner still rebuilds stock alongside the candidates in a new output directory. Without this option the tuner compiles stock first.
- `--optrace` adds a second, separately instrumented compilation for each profiled graph. With `--norm-budget` the tuner ranks Q/K pairs by dominant path cycles attributed to the compiled HVX L2 kernels. It writes a local HTML comparison of the exact arms. Use it sparingly. Each full-network schematic and decoded report set may consume several GiB. Keep one timing job at a time. `--jobs` parallelizes independent compilations only.
- A normal launch uses the installed bundle. No rollback action is needed. Do not copy these experimental files into the player or portable ZIP.

### What may change

All normalization candidates retain a single 32-channel head, batch one, the original L2Norm axis and epsilon, activation representation, scales, offsets, controls and weight bindings. The graph sees the same pixels and attention windows. A candidate can still fail quantized parity when the compiler changes its implementation.

| Trial | Controlled change |
|---|---|
| fold64, fold128, fold256 | Reshape only the spatial dimensions before the norm and restore them immediately afterwards. Keep each contiguous channel vector together. |
| early | Emit normalization immediately after the corresponding Q or K projection to shorten the lifetime of the unnormalized tensor. Dependencies still allow compiler reordering. |
| packed | On a verified unpadded entry, move normalization after channel-preserving slicing and window packing. Keep the pre-norm encoding through all views. Reject an incompatible stride, side consumer, padding, per-axis quantizer or partial window. |
| balanced | At A544 × 328 use 11+10 window rows for 34-column half-grid sites and 10+10+1 for 35-column sites. The largest group contains 374 windows. Eleven rows on a 35-column site would exceed the 384-window limit. |

The row experiments keep the original global attention, both shortcut consumers, field sizes and calibration. The 544-wide experiment uses O2, DLBC, eight HVX threads and U16 for all graphs. A640 O3 remains excluded. The stock strip tuner still requires exact output, no spill growth, no worse p95, at least a 1% median gain and wins in at least three quarters of the rounds, with the existing energy checks. A synthetic probe or a diagnostic shape alone cannot qualify a production ladder.

## Isolate a timing discontinuity

First prepare the one-graph controls using the [fidelity lab](FIDELITY_LAB.md) and [A544 shape study](A640_SCHEDULING.md). These commands take the original shape labels. The campaign takes padded height, so a 544 × 324 request uses 328. The `--compare` operands need the earlier matched [gap graphs](PRESET_A_GRID_STUDY.md).

```powershell
& $py -m scripts.v81_profile a544x306-o2 --optrace
& $py -m scripts.v81_profile a544x320-o2 a544x324-o2 --compile-only --jobs 2
& $py -m scripts.v81_profile a544x320-o2 a544x324-o2 --optrace
& $py -m scripts.qk_campaign 328 balanced fold64 balanced+fold64 early --dry-run
& $py -m scripts.qk_campaign 328 balanced fold64 balanced+fold64 early --jobs 4 --frames-list results/npu_main/unique.txt --compare inner10 shift10 --runs 24 --rounds 4
# Set $record to the desired campaign timing results.json
& $py -m scripts.qk_results $record --optrace inner10
```

Use a local split JSON or the existing frame listing. This comparison requires four distinct validation frames and leaves the final split untouched. The comparison uses the full compiled graph, registered ION buffers and the stock player's raw output hashes. Each arm warms up ten calls, rotates through the four inputs and checks all repeated results. See `results/fidelity_v1/compiler-profile/campaign/timing`. Run `scripts.qk_results` on the chosen `results.json` to verify the binary receipts and export the paired table. The observed range across rounds is descriptive. No energy, gameplay or full-ladder result should be inferred from this diagnostic.

### Reading a trace

Each run prints a private directory containing a versioned report, exact input, output and binary hashes, SDK identities, context metadata, tool logs and the original trace files. A separate trace receipt ties a schematic to the compiled context. To reprocess the three runs, replace the paths in this example with the printed directories, in increasing height order.

```powershell
$root = "results/fidelity_v1/compiler-profile"
& $py -m scripts.v81_trace $run312 $run320 $run328 --html "$root/comparison.html"
# Add the same-height alternative after the paired timing check
& $py -m scripts.v81_trace $run312 $run320 $run328 $inner10 --labels stock stock stock inner10 --html "$root/comparison.html"
```

The local HTML links to the official analysis pages. Open the normalization table to compare mean simultaneous vector workers, busy cycles and piece counts. Hover over a value to see the compiled shapes. Busy cycles count the union of execution intervals for a label. Mean workers is the sum of those intervals across distinct workers divided by that union. Gaps between invocations are excluded. Filter by a block prefix such as `b70_`, an implementation such as `L2Norm_opt`, or a lane such as `HVX`. Companion CSV and JSON files retain the numeric data. The `.norm.csv` file compares each graph to the first earlier graph with the same dimensions, or the preceding grid if none match. A missing label has blank deltas. The parser reads QHAS tables incrementally. It checks the model name, parent digest, positive timeline and lowered record count. It merges intervals on concurrent lanes before reporting DMA-only and overlapping time.

| Evidence | Appropriate interpretation |
|---|---|
| Context utility, V1/V2 | Reserved spill capacity, op data, I/O and constant sizes. A zero DDR tensor field cannot demonstrate zero traffic. |
| Detailed CSV | Attributed work. The parser checks units and nesting, reconciles the sub-event sum against the root, keeps unnamed events and requires complete source-label coverage. |
| Matched QHAS | Reader attribution to compiled implementations, resource intervals, dominant path and transfer volumes. Source names can refer to multiple compiled operations. Transfer counters are not independent power or memory-controller readings. |
| Clean paired replay | Latency evidence. Never add overlapping events or substitute instrumented time for these measurements. |

The original scalar profiler exposed labels with zero cycles. In the installed SDK, graph error 6006 means failure to set profiling. The ordinary CSV reader can decode a finalize-only log even when the Optrace reader has no execution payload. Here the [Qualcomm HTP tools](https://docs.qualcomm.com/bundle/publicresource/topics/80-63442-10/htp_backend.html) use a fresh process and profiling from the start. Detailed and Optrace modes are distinct. If attributed cycles are incomplete, inspect the saved logs and retain clean timing evidence independently. A missing counter stays unknown.

## Measured on Snapdragon X2 Elite Extreme, 16 December 2026

### The 544-wide discontinuity

These are diagnostic Preset A graphs. The three heights have independent calibration. Each uses batch one, U16 activations, O2 and DLBC. One matched Optrace per height covered 568,001, 489,179 and 509,626 compiled records respectively. The diagnostic and ordinary contexts had matching graph metadata and the same raw output digest on the synthetic input for each shape.

| Padded height | Timeline Mcycles | HVX mean | HMX active | L2Norm path | MatMul path | Attributed DDR read + write, MiB | Spill MiB |
|---:|---:|---:|---:|---:|---:|---:|---:|
| 312 | 168.77 | 56.84% | 20.78% | 30.13% | 30.37% | 1440.55 | 31.250 |
| 320 | 206.11 | 45.05% | 15.37% | 44.36% | 17.01% | 248.13 | 22.250 |
| 328 | 267.34 | 36.50% | 12.12% | 41.29% | 21.65% | 163.96 | 16.125 |

The first step coincides with a drop in concurrency at the four vertically shifted half-resolution sites. At the second step the unshifted sites and decoder endpoint also lose overlap. The table shows simultaneous HVX workers while the named query normalization runs. The numbers in parentheses are compiled piece counts.

| Source | 312 | 320 | 328 |
|---|---:|---:|---:|
| b00 entry | 5.95 (117) | 7.50 (320) | 7.46 (328) |
| b01 unshifted | 7.11 (77) | 6.91 (80) | 3.26 (42) |
| b02 vertically shifted | 7.04 (77) | 2.16 (40) | 2.27 (42) |
| b69 vertically shifted | 6.95 (77) | 2.34 (40) | 2.19 (42) |
| b70 exit | 6.88 (312) | 4.30 (160) | 2.53 (123) |

For b02 query, the 312 graph has 76 full pieces of shape `[1,8,272,32]` and a half-height tail. At 320 the compiler uses 20 each of widths 140 and 132. Busy time grows from 0.84 to 2.81 million cycles. Across Q and K at b01–04 and b66–69 the compiled L2 kernels account for 96.33, 97.48 and 99.65 million summed cycles, yet their dominant path contribution grows from 12.04 to 28.24 to 37.23 million. The change in overlap explains a substantial part of the cliff. Other operations and reordering also change. Falling reserved spill and attributed transfer volumes alone would predict the wrong direction.

The second step also exposes more layout work. The reader reports 7.8, 12.0 and 22.1 million path cycles respectively for `q::ForceFormat_Crouton`. Within that implementation, the portion labelled MatMul grows from 4.33 to 12.83 million cycles between 320 and 328. Both `Transpose.2D` and `Transpose_impl` survive at all heights. The source labels and implementation totals describe overlapping views of the same records and must never be added together.

### Same-shape check at 544 × 328

Four order-balanced rounds per arm, ten warm-ups and 24 timed calls per round on four validation frames. Median and p95 are medians of the round statistics. Exact means all observed raw outputs matched the stock player. The study did not measure power.

| Layout | Median ms | p95 ms | Spill MiB | Exact | Decision |
|---|---:|---:|---:|:---:|---|
| Stock | 124.626 | 125.720 | 16.125 | Yes | Retain |
| Ten-row limit at all eight half-resolution sites | 96.645 | 97.161 | 18.938 | Yes | Spill increases |
| Ten-row limit at four vertically shifted sites | 102.803 | 103.148 | 18.875 | Yes | Spill increases |
| Balanced 11 or 10 by column count | 96.776 | 97.419 | 19.375 | Yes | Spill increases |
| Fold entry and exit Q/K to width 64 | 166.403 | 167.773 | 22.250 | No | Reject |
| Balanced plus fold | 135.763 | 137.312 | 22.250 | No | Reject |
| Move Q and K norms next to their producers | 124.621 | 125.561 | 16.125 | Yes | No consistent gain |

The existing ten-row trial won all four pairs, reducing the median by 22.45% (paired range 22.18–22.56%). Its reserved spill increased by 2.8125 MiB. The new balanced layout also won four pairs at a higher spill cost. Both stay experimental. The [prior multi-stage study](A640_SCHEDULING.md) already measured faster staged A544 schedules. This comparison isolates one-graph scheduling effects.

### What the faster schedule recovered

At 544 × 328, stock and `inner10` used the same synthetic input, matched raw digests and retained their respective clean context metadata under tracing. The trace covers 510,991 compiled records for `inner10`. This is one observation per layout. The paired replay above establishes the timing result.

| Trace metric | Stock | Ten-row limit |
|---|---:|---:|
| Timeline, Mcycles | 267.34 | 206.16 |
| Mean HVX utilization | 36.50% | 47.90% |
| b02 query pieces | 42 | 81 |
| b02 query simultaneous workers | 2.27 | 4.73 |
| b02 query busy Mcycles | 2.73 | 1.32 |
| Eight half-resolution Q/K pairs, summed L2 kernel Mcycles | 99.65 | 100.40 |
| Same eight pairs, L2 kernel path Mcycles | 37.23 | 16.97 |
| b70 Q/K pair, L2 kernel path Mcycles | 16.35 | 15.64 |
| ForceFormat_Crouton path Mcycles | 22.10 | 12.06 |
| Of those, path Mcycles attributed to MatMul | 12.83 | 4.85 |

The half-resolution pairs kept roughly the same amount of work while their contribution to the dominant path fell by 54%. Changing strip boundaries influences the scheduling of preceding normalization and conversion kernels. Even the aggregate detailed counter for the entire graph increased by 1.84% while clean latency fell. Ranking by total work alone would have missed this improvement.

The b70 pair still occupies almost as much path time as the eight half-resolution pairs combined. Next isolate how the last decoder block consumes Q/K and the long shortcut. Hold the calibrated input and row limits fixed and compare both the compiled layout and simultaneous workers. The existing staged results are a useful control. Keep the per-graph spill gate and compare handoff costs for any multi-stage candidate.

### B512 profiler-guided search

The detailed seed ranked b30 and b00 first, at 9.90 and 9.59 million combined Q and K cycles. The next pair had 2.41 million. The seed and independently built stock arm matched on the synthetic input. All candidates passed 24 installed-output probes (four synthetic and 20 local), the diagnostic input check and the clean timing pattern. Each arm ran four rounds of 48 timed calls. This is an isolated graph screen. No NPU or SoC power rail was available in this run.

| B512 schedule | Median ms | p95 ms | Spill MiB | L2Norm attributed Mcycles |
|---|---:|---:|---:|---:|
| Stock | 13.555 | 13.725 | 13.5625 | 44.37 |
| Fold b30 and b00 to width 64 | 27.754 | 28.468 | 18.5625 | 105.17 |
| Normalize b30 and b00 immediately after projection | 13.518 | 13.735 | 13.5625 | 44.40 |
| Normalize b00 after gathering windows | 13.566 | 13.822 | 13.8125 | 44.59 |

Retain stock. The small median change for earlier normalization was below 1% and p95 rose. Moving L2 to the packed windows added spill. The fold passed B512 parity but more than doubled latency. Neither the measured timings nor the counters justify trying the same broad fold across the production ladder.

### Additional signed controls

Single detailed submissions on isolated, unmodified controls. Percentages divide L2Norm source attribution by the total detailed work counter. These percentages cannot predict wall-time savings.

| Grid | Level | L2Norm Mcycles | Work share | MatMul Mcycles | Reserved spill MiB |
|---|---:|---:|---:|---:|---:|
| A448 | O3 | 229.40 | 45.65% | 84.26 | 7.9375 |
| A512 | O3 | 304.04 | 44.73% | 115.68 | 14.5000 |
| A512 | O2 | 304.54 | 43.29% | 138.72 | 28.8125 |
| A640 monolith | O2 | 467.32 | 45.71% | 198.93 | 21.3125 |
| B512 | O3 | 44.37 | 24.47% | 48.65 | 13.5625 |
| B640 | O3 | 68.37 | 23.78% | 80.47 | 28.3125 |

The A512 controls matched synthetic output and showed similar L2 work at both compiler levels. The detailed MatMul counter and reserved spill differed substantially. A matched timeline is needed to diagnose the A512 latency gap. A640 here is a single graph, so this measurement does not rank the five- and seven-stage alternatives. No A640 O3 compile was attempted. The B640 reading is a control only.
