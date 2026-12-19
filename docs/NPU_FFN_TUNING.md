# Hexagon FFN scheduling and activation lifetimes

Compare activation lifetimes inside a graph with the graph's total execution time. For end-to-end player behavior, use the [timing guide](GAME_PACING.md).

## Full Preset A ladder verification

The X2 Elite Extreme ran the original and rebuilt five-grid contexts in
forward and reverse order, 24 timed repetitions per preset per round.
All three attention modes completed all twelve presets. Rebuilt stock
matched the old stock U16 output on 24 probes at each of five grids and
matched all twelve 2880 by 1800 renders on a local frame. The clipped and
narrow variants deliberately change arithmetic and have separate renders.

| Stock A | Previous median ms | Rebuilt median ms | Latency change |
|---|---:|---:|---:|
| 1x 512 | 57.71 | 47.13 | -18.3% |
| 2x 512 | 115.79 | 94.66 | -18.2% |
| 1x 640 | 138.75 | 141.08 | +1.7% |

Only the 512 graph changed. It uses four-row final attention strips and a
merged 16-row FFN band. Its compiler spill allocation fell from 17.25 MiB
to 14.50 MiB. At 640 the graph files, O2 setting and DLBC setting matched,
yet both runs were slower. Compilation and multi-graph context effects
confound attribution. The isolated comparison below is the estimate for
the schedule alone. Keep the old stock context available for 640-only use.
No power trace qualified for this comparison.

## December A512 decoder study

Start with the original unscheduled A ladder. Hold the decoder's attention strips at four rows and compare eight, sixteen, twenty-four and thirty-two rows in the final merged FFN. Include both the stock and attention-only controls. Use the SDK in every arm and verify the raw U16 output before comparing latencies.

```powershell
.\.venv\Scripts\python.exe -m scripts.tune_npu_strips --decoder-bands --target a512 --bundle results/teacher_hexagon_v35_preseta/v35_preseta_unified_ladder --sdk-htp --frames-list results/npu_main/unique.txt --rounds 6 --runs 60
```

The working-set question came from three changes in llama.cpp and the Hexagon-MLIR compiler notes.

- [Input-channel chunking and tile selection](https://github.com/ggml-org/llama.cpp/pull/32989) treats the input staging size and output tile dimensions as a joint choice. In HexEn, keep the reduction order fixed. Spatial bands can reduce the size of the intermediate without splitting a quantized sum.
- [The December 5 Hexagon release](https://github.com/ggml-org/llama.cpp/releases/tag/b13023) overlaps matrix and vector work and revises operation fusion. The [staged epilogue change](https://github.com/ggml-org/llama.cpp/commit/8612d6819788aa8a8e454b16a1f648e3e8b917fe) keeps more consumers near the preceding computation. Test the A512 merge and final FFN together. Keep the U16 activation implementation and scales unchanged.
- [Qualcomm's compiler FAQ](https://github.com/qualcomm/hexagon-mlir/blob/main/docs/faq.md) describes tiling, fusion, VTCM and overlapping transfers. The [user guide](https://github.com/qualcomm/hexagon-mlir/blob/main/docs/user-guide.md) explains offline inspection. The [November 24 async-thread pass proposal](https://github.com/qualcomm/hexagon-mlir/pull/113) is a test, with no published V81 speed result.

One U16 expansion with 128 channels and 512 columns occupies 128 KiB per row. Two simultaneous expansions would use 2, 4, 6 or 8 MiB for the four tested heights. This thought experiment motivates the sweep. QAIRT controls the actual schedule, buffer sharing and transfer overlap. Neither a graph split nor a smaller compiler allocation demonstrates reduced DRAM traffic. These are QNN graph experiments. No custom DSP code is loaded.

### Isolated QNN results on the X2 Elite Extreme

All six schedules matched all 24 raw U16 probes. Six alternating rounds of 60 calls per candidate produced the following results. The 16-row band reduced the median by 0.582 ms (1.24%) and p95 by 0.535 ms versus stock. The smallest reported spill did not produce the best time. Windows provided no complete rail trace, so the energy effect remains unknown.

| A512 schedule | Median ms | p95 ms | Compiler spill MiB |
| --- | ---: | ---: | ---: |
| Original | 47.083 | 47.320 | 17.188 |
| Attention strips only | 46.658 | 46.882 | 14.500 |
| 8 rows | 46.752 | 47.053 | 14.500 |
| 16 rows | 46.501 | 46.785 | 14.500 |
| 24 rows | 46.685 | 46.969 | 14.125 |
| 32 rows | 46.617 | 46.875 | 14.625 |

The [GGML probe](GENIEX_GGML.md) can show when the upstream V81 planner fuses a residual add or changes tile selection. Use the QNN figures above for the isolated production graph. A complete multi-graph context can have different timings.

## Running the original sweep

Use the FFN search with the converted Preset B 384 and Preset A 512
graphs. It reuses the verified single-graph controls from the
[attention search](NPU_STRIP_TUNING.md). It leaves the installed ladders
and the game launcher unchanged.

```powershell
.\.venv\Scripts\python.exe -m scripts.tune_npu_strips --ffn --list
.\.venv\Scripts\python.exe -m scripts.tune_npu_strips --ffn --sdk-htp
```

Use `--target b384` or `--target a512` to run only one target. Omit
`--sdk-htp` to use the system runtime. Allow time for one O=3 compile per
new schedule. Use `--compile-only` to separate compilation from timing.
With a new bundle or SDK, choose a fresh `--output` directory.
The local reports are `results/npu_autotune/<target>/ffn/summary.md`
and `summary.json`. Keep the local trial cache private.

## Testing fusion across the decoder boundary

```powershell
.\.venv\Scripts\python.exe -m scripts.tune_npu_strips --fusion --list
.\.venv\Scripts\python.exe -m scripts.tune_npu_strips --fusion --sdk-htp
```

This follow-up keeps the final decoder bands intact through the skip
head, Q/K/V projections and per-pixel Q/K normalization. It replaces
the full-width residual join with separate joins for the head, V,
normalized Q and normalized K. The windows, shifted padding, per-head
encodings and batch-one attention remain unchanged. It exposes
producer-consumer locality to QNN. Only the backend can determine
whether these graph operations share a physical kernel.

Compare B 384 `project32` against `merge32` and A 512 `d4project16`
against `d4merge16` to isolate the change. The B 384 `share` trial
also checks whether a single U16 to U8 conversion can feed both the
skip and expansion branches in block 3. The rewrite requires identical
sources, parameters, shapes and quantizers. Reports go to
`results/npu_autotune/<target>/fusion/` so the original timing runs
remain available.

All seven schedules matched 24 full output probes per graph in the
December 12 follow-up. The same six-round protocol as below produced
these results. The compiler finished before timings started.

| Target | Trial | Median ms | p95 ms | Spill MiB |
|---|---|---:|---:|---:|
| B 384 | stock | 8.678 | 8.835 | 5.00 |
| B 384 | merge32 | 8.766 | 8.913 | 5.00 |
| B 384 | share | 8.690 | 8.819 | 5.00 |
| B 384 | project32 | 8.753 | 8.887 | 5.00 |
| A 512 | stock | 47.122 | 47.377 | 17.19 |
| A 512 | d4merge16 | 46.567 | 46.880 | 14.50 |
| A 512 | d4project16 | 46.778 | 47.118 | 14.50 |

Keep stock B and the existing opt-in d4merge16 A trial. The projected
bands had to reassemble 100 channels across four joins in place of
32 channels at one join. They lost to d4merge16 in all six paired
rounds. Timing alone cannot identify physical copies or prove where
the extra 0.21 ms was spent. Neither power rail was available.

### Layout checks from other implementations

The [Open-DLSS network description](https://github.com/aloshdenny/open-dlss/blob/main/docs/network.md)
and [MLX-DLSS recovery notes](https://github.com/iamwavecut/MLX-DLSS/blob/main/docs/recovery-notes.md)
describe eight independent 64 → 256 → 64 branches at width 512.
Both local exports already encode the two projections as group-8
convolutions. Preserving each intermediate quantizer matters because
moving a residual addition or normalization across a rounding boundary
can change the result.

The MLX notes distinguish packed bias order by head count. A local
diagnostic compared HexEn's exported window biases with undoing
`nrprobe.weights.prior` on each 64×64 table. For each pair of 8×8
positions, group the entries by signed (dy, dx) offset and predict
each entry by its group's mean. Compare the fraction of variance
explained, 1 − residual variance / total variance, between layouts.
Of the 2-, 4- and 8-head tables, 55/56 at B 384 and 188/192 at A 512
had stronger spatial structure in the current layout. This diagnostic
cannot establish native parity. Keep the current mapping unless
matched per-layer references demonstrate an improvement.

For a fidelity experiment, compare windowed and global attention
separately against independent reference outputs. The
[reconstruction notes](https://huggingface.co/inarikami/dlss5-nr-reverse-engineering/blob/main/docs/nr-reverse-engineering.md)
and Open-DLSS describe approximate attention arithmetic. The QNN
export uses Softmax with a per-head temperature. Changing it would
require its own accuracy, latency and temporal validation.

Add `--stage-winner` to a timing run to enable an experimental winner
through the launcher's `--config` option. This writes a manifest beside
the isolated context, referencing the original CPU weight file. Keep
the source bundle and the trial at their original locations. Only the
single-resolution 1× and 2× presets are available. A stock result skips
staging. The normal launcher still selects the installed ladder.

## What changes

The first and last full-resolution feed-forward networks (FFNs) expand
32 channels to 128 at each pixel. A band evaluates a contiguous set of
rows through the projections, activation, skip and residual addition.
The graph concatenates the 32-channel results in their original order.
No halo is required because these operations do not read adjacent pixels.
Merged bands include the final decoder's exact 2× nearest-neighbor
expansion. Each input row then feeds two output rows within one band.
The final band can be shorter than the others.

| Target | Trial | Change from stock |
|---|---|---|
| B 384 | early | Move the existing U16 to U8 conversions of skips 28 and 30 just after the last wide read. |
| B 384 | enc32 | Process the first FFN in 32-row bands. |
| B 384 | merge32 | Process the final merge and FFN in 32-row bands. |
| B 384 | both32 | Combine the three changes above. |
| A 512 | e6d4 | Use four decoder attention window rows. This is the attention-only control. |
| A 512 | dec16 | Process the final FFN in 16-row bands. |
| A 512 | merge16 | Include the final merge in the 16-row bands. |
| A 512 | d4merge16 | Combine e6d4 and merge16. |
| A 512 | d4both16 | Add 16-row bands at the first FFN to d4merge16. |

Weights, scales and activation types stay fixed. Preset A retains U16
Sigmoid and Multiply throughout. Preset B keeps Gelu on U8 only. The
verifier checks the slice ranges, residual connections, encodings,
static bindings and concatenation order. It compares full and banded
FP32 computations with deterministic synthetic values across every row
and eight columns. The NPU test then compares full U16 outputs against
the installed context on identical inputs. A single mismatch excludes
the trial from timing.

## Reading the results

Logical peak memory counts the bytes of all live nonconstant tensors
after a node writes its outputs and before it releases inputs at their
last read. This treats views as separate tensors and assumes export
order. QNN can fuse operations, alias buffers and reschedule work.
The compiler reports spill/fill buffer capacity separately. Neither
quantity measures DRAM traffic or energy.

### How HMX layout affects the experiment

The [Qualcomm V81 HMX manual, sections 2.1.2 and 2.2.1](https://docs.qualcomm.com/doc/80-N2040-62/80-N2040-62_REV_AA_Qualcomm_Hexagon_V81_HMX_Programmers_Reference_Manual.pdf)
describes a 2 KiB FP16 activation tile with 32 spatial positions and 32
channels. The manual covers FP16. HexEn feeds quantized graphs to QNN,
so this geometry cannot establish the physical layout of these bands.

[Modular's Cloud AI 100 report](https://www.modular.com/blog/modular-and-qualcomm-same-code-new-silicon)
weighs the matrix engine's packing cost against the work done per
conversion. Its vector kernel handles a single matrix row during token
generation. For an image, the effective matrix row count M of a 1×1
projection is the number of pixels processed together in the graph.
One 512×16 band has M = 8,192 and one 384×32 band has M = 12,288.
Both projections use the same static weights across bands. Actual
kernel selection, packing and internal tiling remain with QNN.

The JSON records distinct logical projection shapes as [M, K, N] and
counts the slice and join outputs per tiled block under `logical.bands`.
The A 512 combined trial adds 54 slices and two joins with 38.25 MiB of
logical results. B 384 adds 21 slices and two joins with 16.41 MiB.
These numbers measure the size of the new boundaries. A backend may
avoid copies by using views. The sums span the entire inference and
cannot be subtracted from a peak memory estimate.

The tuner uses the median of the round medians and the median of the
round p95s. It requires at least a 1% reduction in median latency,
faster medians in at least 75% of paired rounds, matching benchmark
output hashes, and no increase in p95, spill or measured energy per
inference. Compare the two combined A 512 variants with e6d4 as well
as stock to isolate the effect of tiling.

For power measurements, leave `--runs` unset. If Windows exposes the
NPU and SoC power counters, the tuner lengthens the sampling window.
Check `energy_complete` in the JSON before drawing energy conclusions.
Verify a winning candidate in the full multi-graph context and game
overlay before changing defaults.

## Snapdragon X2 Elite Extreme results, December 12, 2026

QAIRT 2.53 SDK HTP, O=3, DLBC, 8 MiB VTCM, eight HVX threads and
fixed 1,000 µs polling. All 11 isolated graphs matched the installed
outputs on 20 local frame-derived inputs and four synthetic inputs.
Each graph ran six rounds of 140 calls at B 384 or 60 at A 512.
The NPU and SoC power counters were unavailable.

| Target | Trial | Median ms | p95 ms | Spill MiB | Faster rounds vs stock |
|---|---|---:|---:|---:|---:|
| B 384 | stock | 8.662 | 8.795 | 5.00 | — |
| B 384 | early | 8.666 | 8.804 | 5.00 | 2/6 |
| B 384 | enc32 | 8.792 | 8.951 | 5.00 | 0/6 |
| B 384 | merge32 | 8.777 | 8.926 | 5.00 | 0/6 |
| B 384 | both32 | 8.840 | 9.027 | 5.00 | 0/6 |
| A 512 | stock | 47.150 | 47.461 | 17.19 | — |
| A 512 | e6d4 | 46.787 | 47.000 | 14.50 | 6/6 |
| A 512 | dec16 | 47.360 | 47.660 | 17.19 | 0/6 |
| A 512 | merge16 | 47.234 | 47.545 | 17.19 | 0/6 |
| A 512 | d4merge16 | 46.587 | 46.879 | 14.50 | 6/6 |
| A 512 | d4both16 | 46.995 | 47.315 | 14.50 | 6/6 |

Keep stock B 384. At A 512, d4merge16 reduced median latency by
1.19% versus stock. It also beat e6d4 by 0.20 ms across the round
medians and won all six paired rounds against that control. The entire
15.6% reduction in spill allocation was present with e6d4 alone.
Tiling both ends reduced the estimated peak from 117 to 49.5 MiB at
A 512 and from 26.25 to 19.69 MiB at B 384. Neither was the fastest.

Native batch rendering compared d4merge16 with the installed A ladder
on 20 frames at 2880×1800 per preset, keeping temporal history within
each sequence at 0.30. All 40 output frames matched byte for byte.

Four paired headless sync replays compared the two isolated contexts
at 1× with eight threads, a 60 Hz input target, no synthetic pan, two
seconds of warmup and six seconds of sampling per run. Median correction
age fell from 49.47 to 48.76 ms. The median of the p95s fell from
50.28 to 49.66 ms. Distinct enhanced updates rose from 20.19 to 20.47
per second. CPU time varied from 7.75 to 11.81 ms per update on the
candidate. This test excludes game load, live capture and presentation.
Keep the candidate opt-in pending power and full-ladder validation.

To repeat the timed experiment with the same local frame list and
stage the winner if it qualifies, use the following commands.

```powershell
.\.venv\Scripts\python.exe -m scripts.tune_npu_strips --ffn --target b384 --sdk-htp --frames-list results/npu_main/unique.txt --rounds 6 --runs 140
.\.venv\Scripts\python.exe -m scripts.tune_npu_strips --ffn --target a512 --sdk-htp --frames-list results/npu_main/unique.txt --rounds 6 --runs 60 --stage-winner
```

If d4merge16 wins, try it with the following command. Use `2x_512`
for the two-pass variant. Omit `--frames-list` above if no local corpus
is available.

```powershell
.\HexEn.ps1 --sdk-htp --config .\results\npu_autotune\a512\d4merge16 --preset 1x_512 --sync --threads 8
```
