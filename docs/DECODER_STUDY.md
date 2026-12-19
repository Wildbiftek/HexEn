# Preset A decoder scheduling on signed V81

The question here is how much a faster decoder saves after the rest of Preset A runs. Compare these graph measurements with the [grid study](PRESET_A_GRID_STUDY.md) before attributing slow frames to the head.

## Shared window layouts in the C64 and C128 attention blocks

The r12 research harness tests three changes in the complete A448 and
A512 networks. The control keeps the installed 71-block U16 graph.
The candidates keep every head at batch one, including the existing
32-channel normalization, epsilon, scales, zero points and value bounds.
There are no new installed presets.

- `win_in` packs a spatial grid into 8 × 8 windows once before the three
  pointwise projections. The per-head slices and normalizations run in
  window order. It requires a shared input, three unpadded 1 × 1
  convolutions, known consumers and intact per-head encodings. A bias
  could turn padded zeros into nonzero activations, so the rewrite skips
  padded inputs. Five A448 blocks and two A512 blocks qualified.
- `win_out` concatenates the individual value results in window order,
  then undoes the window permutation and any common crop once for the
  whole block. Twenty blocks per grid matched the structural tests.
  **Rejected** on device. The floating-point permutation check passed,
  but changing where quantized concatenation takes place changed output.
- `win_both` combines the two changes and also failed the exactness gate.

Each row summarizes four alternating rounds of 24 inferences. Timings
are medians of per-round measurements in milliseconds. Output comparisons
include the repeated pattern, four independent U16 inputs and six
2880 × 1800 synthetic frames each in single-pass and repeated-pass mode.
For A448 the repeated pass exists only in temporary test manifests. Its
single pass was checked again against the unmodified installed manifest.

| Grid | Layout | Removed ops | Median | p95 | Spill MiB | Exact |
|---|---|---:|---:|---:|---:|---|
| A448 | Stock | 0 | 35.363 | 35.561 | 7.938 | Reference |
| A448 | Input | 129 | 35.304 | 35.523 | 7.938 | Yes |
| A448 | Output | 165 | 35.145 | 35.321 | 7.938 | No |
| A448 | Both | 294 | 35.527 | 35.722 | 7.938 | No |
| A512 | Stock | 0 | 47.028 | 47.249 | 14.500 | Reference |
| A512 | Input | 30 | 46.961 | 47.163 | 14.000 | Yes |
| A512 | Output | 174 | 46.818 | 47.034 | 14.000 | No |
| A512 | Both | 204 | 47.228 | 47.506 | 14.500 | No |

The input-only difference was under 0.2% on both grids. The screening
threshold is at least 1%, at least three wins per four rounds, no p95 or
spill regression and exact output. Equal spill is acceptable. No layout
was promoted. The input change still needs about 5.3 ms at A448 and
17.0 ms at A512 to reach 30 ms.

### Isolated confirmation

The first screen compares a single candidate graph with the installed
multi-graph context. A second test compared like-sized single-graph
contexts in six alternating rounds of 32 inferences. The two isolated
controls matched the installed operations, tensor metadata, axis scales,
1,537 constants per grid and four probe outputs. Both used O3, DLBC
and eight HVX threads.

| Grid | Stock median / p95 ms | Input fusion median / p95 ms | Input wins |
|---|---:|---:|---:|
| A448 | 34.980 / 35.236 | 35.292 / 35.574 | 0/6 |
| A512 | 46.735 / 46.983 | 46.992 / 47.214 | 0/6 |

Detailed QNN profiling on a separate synthetic input attributed 0.59
million fewer cycles to transpose at A448 but 2.53 million more to
reshape. At A512 the corresponding changes were −0.21 and +2.08 million,
with another +4.55 million attributed to matrix multiplication. Total
attributed work rose 0.09% and 1.26% respectively. These counters group
work under source node names and can move with compiler fusion. They
are not elapsed times or proof that a specific reshape performed a copy.

The output-only and combined layouts changed 934,661 of 1,835,008 U16
values at A448 and 1,270,830 of 2,359,296 at A512 across the four probes.
The maximum absolute errors were 85 and 84 codes. Even the first
single-pass frame differed. The next useful diagnostic is a small graph
ending at the head concatenation to isolate its rounding from consumer
layout selection. Do not change per-head encodings to make that test pass.

Reproduce an installed comparison with the command below. Including a
rejected layout makes the command exit with an error after saving the
report. To collect independent operator counters, supply `--profile`
and `--single-control` pointing to a matching single-grid stock build.

```powershell
.\.venv\Scripts\python.exe -B -m scripts.benchmark_qk_views --width 448 --modes win_in win_out win_both --rounds 4 --runs 24 --check-player
```

## Earlier decoder study

This study follows the [Q/K trace investigation](V81_COMPILER_PROFILE.md) and the [packed transformer experiments](PACKED_INTERIOR.md). It tests whether the b70 scheduling problem on the 544-wide diagnostic also affects the two real-time grids. All treatments use the same calibrated tensors, U16 activations, original shortcut consumers, batch-one attention, DLBC and 71 blocks. The overlay, model importer and installed bundles are unchanged.

## Where the decoder spends time

In one matched Optrace per control, the following numbers come from compiled operations attributed to `b70_` and `m70_`. The A448 reference uses the previously selected two-row entry and four-row exit. A512 retains its 18-band decoder merge. A544 uses ten-row limits on eight half-resolution blocks. A448 and A512 use O3. A544 uses O2. Shapes are padded neural fields.

| Reference | Timeline Mcycles | Decoder path Mcycles | Q/K L2 | Format | Transpose | Q / K active HVX workers |
|---|---:|---:|---:|---:|---:|---:|
| A544 × 328 | 206.16 | 31.14 | 15.64 | 1.94 | 0.73 | 2.67 / 3.80 |
| A448 × 256 | 73.95 | 10.00 | 3.96 | 0.42 | 0.54 | 6.71 / 7.22 |
| A512 × 288 | 100.53 | 13.22 | 5.36 | 0.87 | 0.55 | 5.57 / 5.25 |

Q/K, format and transpose are subsets of decoder path cycles in millions. They select HTP implementations containing `L2Norm`, `ForceFormat` and `Transpose`. Worker counts exclude gaps between invocations. These are reader attributions from a synthetic diagnostic, not measured milliseconds saved by deleting an operation. A different schedule can also change the rest of the graph.

The real-time controls already keep the vector workers busier than the 544-wide diagnostic. Overall HVX utilization was 82.0% at A448 and 81.2% at A512. The decoder accounts for roughly 13% of each traced timeline. In the A512 C64 and C128 groups, normalization used about 2.4–2.6 workers on average during active intervals. This motivated the separate interior head experiment.

## Independent changes

| Trial | Change | What stays fixed |
|---|---|---|
| `scale` | Move the b70 shortcut multiply immediately after the first pool, including the existing slices for the A512 merge. | Both consumers of b00_end, scale values and rounding. The scaled result still spans the network. Only the original value's last use moves. |
| `qkv` | Slice real rows of the b70 FFN result, project Q/K/V for each attention strip, normalize Q/K, then pad each strip. | The four-pixel shift, zero padding and all 64 keys. Only the first and last strips get vertical padding. |
| `head` | Crop each strip and apply the original pointwise projection before joining four-channel results. | The four-channel residual stays separate. The 32-channel join is removed from the source graph. |
| `pack` | Normalize entry Q/K after gathering complete unpadded windows. | Each 32-channel vector, projection and V path. |
| `group` | Place independent per-head slices and norms together at b05–14 and b56–65. | The same nodes, dependencies and distinct quantizers. No heads are combined. |

The strip-local trials keep the existing FFN schedule. The earlier whole-block streaming study also changed the decoder merge and FFN layout. A graph edit by itself cannot prove that physical storage or traffic fell.

## Reproduce locally

Use the private [grid controls](PRESET_A_GRID_STUDY.md), the retained A544 `inner10` control and the same validated local input list as the fidelity lab. Run these commands from the project root. Leave other effects idle during replay. Use `--jobs 1` to limit memory use to one compiler per grid. In `realtime` mode each grid has a separate compiler pool with at most three workers. Both pools finish before inference begins.

```powershell
$py = ".\.venv\Scripts\python.exe"
$frames = "results/npu_main/unique.txt"
& $py -m scripts.decoder_study 328 qkv scale head --dry-run
& $py -m scripts.decoder_study 328 scale qkv head --frames-list $frames --rounds 4 --calls 24
& $py -m scripts.decoder_study realtime qkv scale head pack group --frames-list $frames --rounds 4 --calls 24 --jobs 3
# Use the printed 20-character timing folder names for these variables.
& $py -m scripts.decoder_report $id544 $id448 $id512 --history $frames
```

Private outputs go under `results/fidelity_v1/compiler-profile/decoder`. The report checks the build receipts, timing counts, raw hashes and round statistics, then writes `comparison.csv` and `comparison.json`. The optional history pass checks the fastest exact alternative at each real-time grid and any qualifying challenger using reset, fixed and evolving history. It uses validation scenes only.

## Timing method

Four paired rounds alternate and rotate the order. Each arm warms up ten times and runs 24 timed device calls on four distinct player inputs. The native runner verifies repeatability and compares raw U16 outputs against the reference player. The tables use the median of round medians and the median of per-round p95 values. Matched controls are freshly compiled with each campaign. The earlier controls run alongside them. A candidate must improve by at least 1%, win at least three of four rounds and preserve output, p95 and reserved spill against both controls to pass the diagnostic screen. Further validation would be required before shipping. No energy, game FPS or full-ladder conclusion follows from these isolated calls.

## Results on X2 Elite Extreme, 16–17 December 2026

**Keep the A448 two-row entry and four-row exit for the private optimized ladder and retain A512 stock.** No new schedule passed. The 30 ms target applies to QNN alone. Each comparison used the signed V81 runtime and QAIRT 2.53.0.261127 with registered ION and a single graph. Across the initial 19 arms, the runner recorded 1,824 timed calls.

| A544 × 328 | Median ms | p95 ms | Spill MiB | Wins vs fresh | Raw U16 |
|---|---:|---:|---:|---:|---|
| Retained ten-row schedule | 96.358 | 96.846 | 18.9375 | — | Reference |
| Fresh ten-row control | 96.297 | 97.032 | 18.9375 | — | Exact |
| Early shortcut scale | 95.928 | 96.749 | 18.9375 | 3/4 | Exact |
| Strip-local Q/K/V | 95.024 | 95.848 | 19.0000 | 4/4 | Exact |
| Four-channel join | 95.977 | 96.669 | 18.9375 | 3/4 | Exact |

Strip-local Q/K/V saved 1.32% on the diagnostic control (paired range 0.64–1.57%). Reserved spill increased by 64 KiB. The original ten-row layout also had higher spill than the unmodified A544 graph, as shown in the earlier [same-shape comparison](V81_COMPILER_PROFILE.md#same-shape-check-at-544--328). The two other changes missed the 1% threshold.

| A448 × 256 | Median ms | p95 ms | Spill MiB | Wins vs fresh | Raw U16 |
|---|---:|---:|---:|---:|---|
| Retained 2/4 schedule | 35.060 | 35.427 | 7.9375 | — | Reference |
| Fresh 2/4 control | 35.040 | 35.534 | 7.9375 | — | Exact |
| Strip-local Q/K/V | 36.169 | 36.567 | 33.3125 | 0/4 | Exact |
| Early shortcut scale | 35.161 | 35.476 | 7.9375 | 1/4 | Exact |
| Four-channel join | 35.047 | 35.479 | 7.9375 | 2/4 | Exact |
| Entry norm after packing | 36.876 | 37.167 | 7.9375 | 0/4 | Different |
| Grouped interior heads | 35.084 | 35.414 | 7.9375 | 1/4 | Exact |

| A512 × 288 | Median ms | p95 ms | Spill MiB | Wins vs fresh | Raw U16 |
|---|---:|---:|---:|---:|---|
| Retained stock | 46.746 | 47.083 | 14.5000 | — | Reference |
| Fresh stock control | 46.562 | 46.929 | 14.5000 | — | Exact |
| Strip-local Q/K/V | 49.973 | 50.533 | 48.0000 | 0/4 | Exact |
| Early shortcut scale | 46.656 | 47.067 | 14.5000 | 0/4 | Exact |
| Four-channel join | 46.548 | 46.815 | 14.4375 | 2/4 | Exact |
| Entry norm after packing | 48.728 | 49.123 | 14.5625 | 0/4 | Different |
| Grouped interior heads | 46.923 | 47.295 | 14.5000 | 0/4 | Exact |

Moving entry normalization after packing changed all four raw outputs on both real-time grids. The four-channel join was the fastest exact challenger at each grid. It matched the installed player in all 12 reset, fixed-history and evolving-history comparisons per grid, with zero raw or RGB mismatches. It saved 64 KiB of A512 spill, but its 0.03% median gain and two wins in four rounds fail the timing gate. No new schedule was staged or installed.

The fresh controls need another 5.04 ms at A448 and 16.56 ms at A512 to reach 30 ms. That corresponds to 14.4% and 35.6% of the current call. Even attributing the entire observed decoder path to potential savings would leave a gap at both grids if all other work stayed fixed. Across the full network, compiled L2 kernels accounted for 28.78 and 39.01 million path cycles. This makes normalization across several blocks worth investigating. The follow-up below checks whether the isolated improvement survives in the full network.

## Follow-up on interior Q/K normalization

The follow-up screens the original L2Norm kernel with its original input and output encodings at b00 query, b05 query, b09 query, b70 query and b70 key. For each grid it compiles 20 one-operation graphs. All views retain a contiguous 32-channel vector, batch one, the same channel axis and epsilon. They vary the height and width at the **external boundary** of the probe. This excludes any in-network repacking cost.

```powershell
& $py -m scripts.decoder_micro --runs 64 --rounds 4
& $py -m scripts.decoder_study realtime interior --frames-list $frames --jobs 3 --calls 24 --rounds 4
```

Every layout matched its corresponding native-shape output for random U16 data, edge probes including zero and near-zero vectors, and the repeated benchmark pattern. These four-round medians are in ms. The isolated benchmark uses fixed graph order, ten warm-ups per graph and 64 timed calls per round. Only a matched full graph can qualify an edit.

| Site | Native width | Native | Half width | Quarter width | Double width |
|---|---:|---:|---:|---:|---:|
| A448 b05 query | 112 | 0.2156 | 0.1741 | 0.1301 | 0.2199 |
| A448 b09 query | 56 | 0.0811 | 0.0605 | 0.0639 | 0.1290 |
| A448 b70 query | 448 | 1.5715 | 3.0685 | 2.7238 | 1.6037 |
| A512 b05 query | 128 | 0.3450 | 0.2462 | 0.1969 | 0.1917 |
| A512 b09 query | 64 | 0.0878 | 0.0905 | 0.0800 | 0.1672 |
| A512 b70 query | 512 | 2.0380 | 2.0362 | 4.4315 | 2.0720 |

The second full-graph screen keeps both endpoints unchanged. It wraps individual per-head norms in inverse spatial reshapes, preserving the calibrated encoding of each head. It uses `mid` for quarter width on the 32 Q/K operands at b05–08 and b62–65. The `wide` A512 alternative doubles width on those same operands. For the 96 Q/K operands at b09–14 and b56–61, `deep` halves width on A448 or quarters it on A512. The `middeep` alternative combines the narrower shapes. A448 tests mid, deep and middeep. A512 tests mid, wide and middeep.

### Full network check

The same timing protocol added 960 calls across two groups of five arms, bringing the total to 2,784 timed full-network calls. Each grid reused the verified binary from its fresh control. The table reports the follow-up session's timings.

| Grid | Layout | Median ms | p95 ms | Spill MiB | Raw U16 |
|---|---|---:|---:|---:|---|
| A448 | Retained | 35.032 | 35.425 | 7.9375 | Reference |
| A448 | Matched control | 35.108 | 35.465 | 7.9375 | Exact |
| A448 | Mid | 36.456 | 36.749 | 7.9375 | Different |
| A448 | Deep | 35.935 | 36.306 | 7.9375 | Different |
| A448 | Mid + deep | 37.553 | 37.820 | 7.9375 | Different |
| A512 | Retained | 46.560 | 46.917 | 14.5000 | Reference |
| A512 | Matched control | 46.639 | 46.999 | 14.5000 | Exact |
| A512 | Mid | 48.169 | 48.597 | 14.2500 | Different |
| A512 | Wide | 48.829 | 49.242 | 14.3125 | Different |
| A512 | Mid + deep | 49.232 | 49.711 | 14.4375 | Different |

All six challengers were slower and differed on all four validation inputs in every round. The synthetic probes compared one operation with flat input and output storage. The full graph also contains the neighboring slice, reshape, pad and packing operations. The evidence does not isolate the first differing kernel. No candidate passed to history testing in this round.

The next experiment should include the actual projection, per-head slices, normalization and window packing in one cut. Capture and compare the intermediate raw codes on matched inputs before spending another full-graph compile on any alternate shape. Check that a tapped control agrees with its untapped counterpart. Keep stock output encodings and the original order of padding.
