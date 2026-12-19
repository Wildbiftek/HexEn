# Preset B attention scheduling on Hexagon V81

Preset B serves as the starting model for the [r13 player](../QUICKSTART.md). This notebook follows its numerical work from feature preparation into the attention graph.

## Input quantization on Oryon

The fast NEON lift for both model families still evaluates the scaled FP32 value with a fused multiply-add. It now converts to unsigned 32-bit with nearest-even rounding (`FCVTNU`) and narrows with unsigned saturation (`UQXTN`). This removes explicit rounding and two clamps per four lanes. Use `--no-fast-npu-lift` for the reference path.

On ARM64, `tests/lift_quant.cpp` checks all 65,536 FP16 encodings at seven scale and zero-point combinations, including half-integer ties. All 458,752 codes matched. A synthetic 2880 × 1800 render comparison also matched all 204 candidate frame hashes on A and B, including repeat runs, first-pass foveation, Dense and mixed sampling.

| Preset B working grids | CPU bridge before (ms) | After (ms) |
| --- | ---: | ---: |
| 320 → 384 | 0.566 | 0.502 |
| 384 → 512 | 0.814 | 0.735 |
| 384 → 640 | 1.116 | 1.024 |
| 320 → 640, first pass foveated | 1.116 | 0.998 |

Each row is the median of two run medians per executable, reversing order in the second round. Each run used 14 frames with the first timing discarded, Native, eight threads and boost 1.35. Other graphs were compiling during this test. These times cover CPU work between QNN calls. An independent trial of cached byte permutations did not consistently improve the 640 path and was dropped.

To check the complete input tensor for each graph in a private bundle, run the native overlay with `--config <bundle> --threads 8 --verify-energy-candidates lift_equiv results/lift.json`. The built-in eight synthetic frames matched the independent reference lift on all five grids in each family, totaling 327,680,000 U16 codes with zero differences. The report contains per-grid counts only.

## Main build

The default [sync deadline policy](NPU_DEADLINES.md) uses a
separate driver vote and leaves these FastRPC polling settings unchanged.

Preset B W4 now uses two-row strips at 320. The overlay requests a fixed
800 µs FastRPC timeout for `2x_320` when the graph advertises that schedule.
Other presets and older bundles keep 1,000 µs. Either explicit polling flag
disables automatic preset selection. The session log records the initial
setting in `config.rpc_polling_us` and the driver's last accepted setting in
`power_audit.current_rpc_polling_us` (zero when idle).

The unified sync and async paths can reuse the last U16 result on a complete
byte match of the RGB input grids. To reuse a complete mixed pair both grids
must match. If only the first grid matches, its independent raw U16 output
is still valid. Rebuild the bridge from that output and the new high grid,
then run pass two. A second-grid-only match never skips pass one. A
different preset, intervening graph execution, or invalidated history forces
inference. Temporal decoding and composition still run on each submitted
frame. The 4K tiled and hybrid paths stay outside this optimization.
Use `--no-fast-npu-lift` to compare against the original lift and bridge
without this reuse. Look at `counters.npu_calls` and
`counters.reused_graph_calls` separately. Reused calls are excluded from
the QNN timing percentiles. The subset `counters.reused_first_only`
tracks partial hits. These cannot qualify the full pair for a lower power vote.

### Returning to a repeated scene

Real-time Sync and Async on A and B retain one additional raw correction when
leaving a repeated scene. This handles short interruptions such as a blinking
HUD. The extra entry expires after four more misses or a reset. Its complete
input must match byte for byte, including both grids for mixed passes. A hit
reuses the raw U16 output and, for a pair, its matching bridge. The overlay
recomputes temporal blending and composition on the current source. A stream
of unique frames never populates this entry. The Async worker keeps the
resident input alive while a returned scene advances the temporal history.
Pause, flush, a preset switch or a new engine invalidates those references.

The native `return_equiv` test uses `A A B A B A | A B C C D C`, with a
history reset at the divider. A and B both passed at `1x_320`, `2x_320` and
`2x_320_384`. Against recomputing every input, both modes went from 12 to 6 graph
calls for one pass and from 24 to 12 for two passes. Three of the six reused
corrections came from the additional entry. BGRA bytes, edit and proxy hashes
and source order matched in all twelve mode and preset combinations. `counters.returned_corrections`
counts these hits once per correction, including two-pass hits.

An eight-second B384 replay repeating `A A B A C D E F` delivered 480
updates with 360 executions, 60 adjacent hits and 60 returns. The separate
unique-frame replay had zero hits. These savings depend on the input sequence.

### Partial mixed-pair reuse

In the mixed 320 to 384 fixture, one changed pixel hit only the fine
grid. Sync and Async each needed nine graph executions across eight
frames, down from ten with whole-pair reuse and sixteen with reuse off.
Output bytes, edit hashes and proxy hashes matched. The separate reset
between identical inputs forced fresh inference. This demonstrates exact
savings on that fixture. On the four distinct gameplay frames in the
same repeat test there were no partial hits.

The same-grid bridge clamps the first correction and forms the second input
in one NEON loop, preserving FP32 subtraction and addition order. This
removes one worker dispatch and a delta buffer write/read. At 320 this saves
1,474,560 bytes of logical buffer access per pair. The sync path also
exchanges the two RGB buffers instead of copying both. These counts describe
buffer operations. Actual DRAM traffic depends on the caches.

### Verification

The five-graph build matched the preceding bundle on all 34,242,560 raw
output bytes from 48 inputs across 320, 384, 448, 512 and 640.
The following check exercises the sync and async paths, including a history
reset between identical inputs. It compares edit and proxy hashes, complete
BGRA frames, and execution counts. It generates its own frames unless a
list of at least four distinct frames is supplied with `--bench-frames-list`.

```powershell
.\.venv\Scripts\python.exe -m scripts.run_universal_overlay --sdk-htp --preset 2x_320 --sync --threads 8
```

For a headless check, use the native executable from the portable folder
or the development build with the same runtime environment as the overlay.

```powershell
& bin\universal_hexagon_overlay.exe --config models\dlss5_presetb_unified --preset 2x_320_384 --threads 8 --verify-energy-candidates repeat_equiv results\repeat_equiv.json
```

## Main build replay

The comparison used the previous and rebuilt five-graph bundles with their
respective overlay binaries. Each sequence ran in old/new/new/old order on
the X2 Elite Extreme using the QAIRT 2.53 SDK HTP runtime. Each run used
async `2x_320`, eight threads, native 2880×1800 composition, a 120 Hz
replay target, no synthetic pan, two seconds of warmup and seven measured
seconds. Values are means of two runs per build.

| Input sequence | Fresh effects/s, old → new | NPU calls per run | QNN thread CPU ms per run | Process CPU ms per fresh effect |
|---|---:|---:|---:|---:|
| 20 distinct frames, no reuse | 69.35 → 74.12 | 973.5 → 1039 | 1125 → 984 | 17.76 → 16.86 |
| 20 distinct frames followed by 12 repeats | 69.27 → 86.01 | 971.5 → 735 | 1063 → 695 | 15.90 → 11.52 |
| Four frames held for 3, 5, 2 and 2 ticks | 69.14 → 79.94 | 971.5 → 562 | 1180 → 547 | 17.64 → 12.71 |

With no reuse, median QNN pair time fell from 13.529 to 12.665 ms and
p95 fell from 13.847 to 12.998 ms. QNN thread CPU time fell from 2.315
to 1.898 ms per effect. The process used 1.36% more total CPU time over
the same interval while delivering 6.88% more fresh effects. These are
combined build results. The isolated strip timings below show the smaller
contribution of the schedule alone.

Fresh effects measure overlay updates, including temporal updates on
repeated inputs. Game frame rate and energy per frame were not measured.
The power counters were unavailable. The final logging revision records
executed pairs separately under `async_handoff.executed_qnn_samples` so
repeated presentations do not bias async QNN timing.

### Sync replay at a fixed rate and at saturation

The headless replay previously forced async execution even with `--sync`.
It now runs the live lockstep inference and composition path when requested.
The `sync` arm in `scripts.benchmark_sustained_session` checks
`config.sync_mode` and rejects mislabeled runs. The native replay still
defaults to async when neither flag is supplied.

These runs used the same rebuilt overlay with each bundle and its default
polling setting, the 20 distinct frames above and zero reuse. The 120 Hz
target saturated both configurations. The 60 Hz runs reversed the order
to new/old/old/new. Both delivered 420 effects and 840 graph calls per
seven-second measurement at 60 Hz.

| Sync target | Fresh effects/s, old → new | Median QNN pair ms | p95 correction age ms | Process CPU ms per effect |
|---|---:|---:|---:|---:|
| 60 Hz | 60.00 → 60.00 | 13.68 → 12.78 | 16.81 → 15.82 | 14.62 → 13.36 |
| 120 Hz | 61.69 → 65.09 | 13.64 → 12.77 | 16.82 → 15.94 | 12.24 → 14.74 |

The two new 60 Hz runs used 12.05 and 14.66 CPU ms per effect. The
average fell 8.65% at equal throughput but rose 20.37% under saturation.
These short runs are sensitive to scheduling. Use rail measurements
before drawing conclusions about power. A separate three-second sync
replay of the held frames completed 360 effects with 240 actual graph
calls and 480 reused calls.

## Schedule selection study

The default converter setting `--pb-short-320` limits the encoder and decoder Swin
blocks b00 and b30 to two rows of 8×8 windows per strip. At 320×192 this
means 80 windows per encoder strip and 82 per shifted decoder strip,
with a final 41-window tail. The half-resolution blocks, W4 ViT, precision
mix, calibration, per-head batch size, priors and model weights are unchanged.
Other grids and Preset A retain their schedules. Only new exports are affected.

The four rounds below use separate one-graph contexts with 145 timed calls
per graph and 145 back-to-back pairs per round. The table reports the median
of the four medians and the median of the four p95 values in milliseconds.

| Encoder / decoder rows | Single median | Single p95 | Pair median | Pair p95 |
|---|---:|---:|---:|---:|
| 4 / 4 stock | 6.122 | 6.291 | 12.252 | 12.577 |
| 4 / 2 | 6.101 | 6.241 | 12.203 | 12.558 |
| 2 / 2 default | 6.089 | 6.322 | 12.165 | 12.494 |

The shorter schedule adds 228 graph nodes, with unchanged arithmetic and zero
reported spill/fill allocation for both 320 schedules. The gain is small and
single-pass p95 increased by 0.032 ms in this test.
A fresh converter build matched the stock benchmark hash and all 15,728,640
raw output bytes on 32 frame-derived inputs.

### Sustained replay

In four alternating seven-second runs at 120 Hz with two seconds of warmup,
eight threads and native 2880×1800 composition, the 2×320 replay averaged
12.27 → 12.18 ms across run medians. Fresh updates were 76.51 → 76.67/s.
The process used 14.56 → 15.52 CPU ms per effect in these short runs, so
the kernel result alone does not establish an energy saving.

A separate 1,000 / 800 / 800 / 1,000 µs replay sweep on the new schedule
measured 2.23 → 1.84 QNN-thread CPU ms per effect, with average run medians
of 12.31 → 12.28 ms. The two 800 µs runs differed by 1.81 fresh updates/s.
Use `--rpc-polling-us 1000` to restore the previous timeout. No power rail
readings were available.

To reproduce the build, use the usual conversion command with
`--preset preset-b --resolutions 320 --pb-short-320` and a fresh output
directory. To reproduce the stock control, use `--no-pb-short-320` and
use another fresh directory. Keep weights, calibration, SDK runtime, and
host power policy identical. Re-run on the OS runtime before deployment.

## Measurement controls

These measurements use the X2 Elite Extreme, QAIRT 2.53.0.261127 SDK HTP runtime,
8 MiB VTCM, O=3, eight HVX threads, cached ION, BURST and fixed 1,000 µs polling.
DLBC stays off at 320 and on at 384. Compare only within a matched run. The
signed OS runtime has a different latency baseline.

**Compile each finalist into its own single-graph context.** Three copies of
the same 320 graph in one context had median latencies of 6.12, 6.29 and
6.28 ms in compilation order. This persisted across four execution orders
with 180 measured calls per graph per order. All copies produced identical
bytes. A small apparent kernel win can come entirely from placement. This
control does not identify the underlying hardware or compiler mechanism.

For each candidate, compare the deterministic bench output hash and the
raw U16 outputs of `--infer-all` on identical inputs before using its timing.
The local corpus used eight frame-derived feature tensors per resolution.
These tests cover the NPU boundary. They do not establish visual equivalence
on every scene, or measure power. The reported spill/fill buffer is an
allocation size, not a count of bytes transferred to DDR.

## Rejected changes

* Raising the full-resolution C32 window limit from 192 to 336 preserved
  every tested output. It removed 95 nodes at 320 and 152 at 384. In a
  shared context the median 320→384 chain went from 14.84 to 15.13 ms over
  four alternating rounds. There was no demonstrated speedup.
* Sharing Q/K/V window packing at C=256 and C=512 changed output bytes
  on both grids despite unchanged weights and per-head encodings. Isolating
  the operations at 320 showed that moving the head concat ahead of
  unpacking changed output, as did moving Q/K normalization after packing.
  Sharing V packing alone was byte-exact but showed no timing win in the
  shared context. Keep the original per-head path.
* With concurrent compilation, a 120 Hz native replay of the 320→384 chain
  at 500 µs polling reduced measured QNN thread CPU time from about 2.23
  to 1.17 ms per effect, but the fresh update rate fell from 59.6 to
  58.2/s. The p95 correction age increased from 35.5 to 43.2 ms. Retain
  the 1,000 µs default. CPU time is not a measurement of joules.
