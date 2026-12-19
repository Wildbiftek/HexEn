# Preset A transformer layout and memory movement

The measurements below track movement of intermediate transformer values within a neural correction. For full-image capture and upload costs, see [the display lab](R13_DISPLAY_LAB.md).

This experiment follows the [real-time grid study](PRESET_A_GRID_STUDY.md). Its A448 control includes the verified two-row entry and four-row exit. A512 uses the installed packing from a fresh one-grid control. Both keep the stock field, all 71 blocks, U16, batch one, O3, DLBC and registered ION buffers. All builds are private. The Python tools leave the installed models alone.

## Result

Keep the existing A448 two-row entry and four-row exit and the stock A512 graph. In the six-way complete-graph screen, no candidate passed the existing exact gate. Each comparison used the same four player inputs, six paired rounds of 32 calls after ten warm-ups, fixed power settings and ION. The table shows medians of the round medians in ms. These controls are single-grid contexts, so compare them within this run. The normal overlay loads a complete ladder.

| Schedule | A448 | A512 | Raw U16 |
| --- | ---: | ---: | --- |
| Current control | 35.27 | 46.93 | Reference |
| Split C256 and C512 heads | 35.32 | 46.98 | Matched |
| Split C128 through C512 | 35.31 | 47.05 | Matched |
| Stream entry and exit | 36.01 | 49.24 | Matched |
| Stream exit and split deep heads | 35.85 | 47.61 | Matched |
| Stream both ends and split deep heads | 36.01 | 48.93 | Matched |
| Also stream the half grid and split all heads | 36.19 | 48.02 | Changed |

The fastest challenger at each grid also matched the player's history checks on the validation scenes. Neither improved latency. These trials stopped before full ladder confirmation. At 30 ms the remaining gap is about 5.27 ms for A448 and 16.93 ms for A512. Neither the timings nor the compiler diagnostics establish a hardware lower bound. No new live game or energy measurement was made.

## What the interior costs

The central cut takes the raw result of b08, includes the first pool into C128, and finishes at b61. The encoder and decoder retain the long shortcuts and use the original merge order. Within this cut, b09–14 and b56–61 use per-head C128 packing. The C256 and C512 stages pack a channel-wide tensor once before slicing the heads. The eight global blocks b31–38 use C1024 with a separate token layout.

| Separate signed device tests, median ms | A448 | A512 |
| --- | ---: | ---: |
| Complete b09–61 interior | 11.62 | 15.87 |
| Encoder C128 | 1.98 | 2.67 |
| Encoder C256 | 2.17 | 2.91 |
| Encoder C512 | 1.57 | 2.12 |
| Global C1024 | 1.39 | 1.62 |
| Decoder C512 | 1.56 | 2.11 |
| Decoder C256 | 2.15 | 2.93 |
| Decoder C128 | 1.99 | 2.65 |

These are independent compilations with pattern inputs, three rounds of 32 calls after ten warm-ups. Do not add the cut timings. Each cut changes scheduling, scratch allocation and handoffs. The global blocks hold a large share of the weights but take only about 1.4–1.6 ms in isolation. Removing that cost entirely would still leave a substantial gap to 30 ms. At A512 the whole isolated interior takes roughly as long as the savings required.

### Alternative layouts

- `split-deep` replaces complete, nonoverlapping 32-channel slices with one Split per packed Q, K or V tensor. This removes 1,056 nodes. `split-all` also splits the per-head C128 inputs, removing 1,164 nodes. Each split preserves dimensions, order, encoding and the original head consumers. The number of output elements stays the same.
- `scores-deep` flattens head and window indices along the independent window axis for the QK product. Each original prior, temperature, softmax denominator and value multiplication remains separate. Both controls matched, but the extra transposes and split cost time. The core rose to 13.21 and 17.19 ms.
- `shuffle-deep` substitutes DCR SpaceToDepth and DepthToSpace for a reshape, transpose and reshape sequence. It matched the original output but took 13.65 and 18.10 ms. Delaying the residual multiplications until their adds also failed to give a reliable gain.
- `pack-all` moves common window packing ahead of the pointwise projections. It slowed both grids and failed byte parity. The stricter `pack-tight` screen limits the padded area to 1.25 times the original and also failed. `join-mid` moves the C128 output concat ahead of identical spatial permutations. It failed the full interior check. Keep these in the diagnostic lane only.

### Why two algebraic candidates failed

The audit compares identical pattern inputs in separate instrumented and ordinary graphs. The output of each instrumented block matched its untapped counterpart. At b15 the common-pack layout changed Q and K after normalization on the padding. A448 differed in 832 query codes and 576 key codes. A512 differed in 128 and 896 respectively. No real position differed in those packed inputs. Values matched exactly. The altered padding still enters attention, and the final block output changed.

In the C128 join experiment all four attended heads matched at b09 and b10. The first observed difference was at the assembled channel tensor. The unpadded A448 b09 matched, but the shifted b10 differed at 47,592 codes. A512 differed at 62,016 and 81,028 codes respectively. These tests locate the mismatch to the changed reconstruction path. They cannot distinguish rounding, cropping and backend fusion inside that path.

## What is moving

The graph walk counts logical tensor lifetimes in exported order, including inputs and outputs, before any compiler aliasing or fusion. Static weights are excluded. The peak is the instant after writing an operator's outputs and before releasing its final input uses. Do not interpret it as measured physical traffic. The separate finalize profiler returned phase times but no DDR byte events for the four probed core builds. Compiler spill capacity also measures a different quantity from traffic.

`stream-both-22` processes the FFN, attention and output projection together on two complete window rows at a time. It preserves the exact per-strip activation encodings, original projections and final add. The shifted exit crops only after attention and handles the top and bottom padding separately. For the decoder merge the source spans begin and end at even coordinates, preserving nearest-neighbor replication. All real rows appear once and the full-resolution adapter still sees the full raw b00 output. No intermediate projection is recomputed for adjacent strips. The optional `half-0` extension applies the same traversal to the eight half-resolution C32 blocks with their original window groups.

The estimated logical peak fell from 91 to 29.75 MiB at A448 and from 117 to 38.25 MiB at A512 for the two-row entry and exit. The size of the rewritten graph and its signed timing must be checked independently. At A512 the isolated exit improved from 6.56 to 6.25 ms. The isolated A448 entry actually increased from 4.57 to 4.66 ms.

Despite the lower logical peak, streaming both ends increased the compiler's spill allocation from 7.94 to 32.38 MiB at A448 and from 14.50 to 50.25 MiB at A512. Splitting the deep heads alone reduced the allocation slightly to 7.875 and 14.375 MiB. It removed graph nodes without reducing the total bytes of the head slices. The two schedules have different costs even with identical raw output.

### Handoff control

A three-stage chain separates the interior at b08 and b61. Each producer buffer is registered once for the shared path. A second run explicitly copies the same edges into separate buffers for each reader. Over six rounds the forced copies alone cost 0.49 ms for 10.94 MiB at A448 and 0.58 ms for 14.06 MiB at A512. Neither shared chain passed the exact timing and spill gates. Simultaneous CPU compiles affected some rounds. Do not treat the difference between contexts as a bandwidth counter.

### Pooling at a strip boundary

Streaming all eight half-resolution C32 blocks initially passed the patterned fragment tests but failed with real player inputs. The three-stage replay matched b00 and b04 and diverged by b08. A paired b04–05 probe then showed identical b04 output and the first mismatch at its 2 × 2 average pool. The pattern differed at 78,820 pooled codes for A448 and 122,080 for A512. Both tapped outputs matched the corresponding ordinary runs.

The correction applies the original 2 × 2 pool to each b04 strip before concatenating the pooled rows. Every strip begins at an even offset, has an even height, and retains its original encoding. Each pooling cell therefore has exactly the same four operands. A separate full-resolution join still feeds the residual branch. This restored exact output through b05 on both grids. The discrepancy depends on the graph layout. The tests cannot name a particular backend kernel as the cause.

In the final three-stage comparison the corrected combined chain took 35.31 versus 35.55 ms at 448 and 46.82 versus 46.82 ms at 512. Both matched all four raw player inputs on repeat. The 448 reduction was 0.67%, below the required 1%. The 512 p95 increased from 47.21 to 47.46 ms. The three-stage control at 512 won all six rounds at 46.43 ms but improved by only 0.83%. Keep the single-graph controls. The repair is available for further experiments as `half-0+pool`. The uncorrected `half-0` is a negative control.

## Reproduce privately

Use the [lab setup](FIDELITY_LAB.md), the two O3 controls and A448 `grid_whole_200004` from [the grid study](PRESET_A_GRID_STUDY.md). The CLI accepts `--widths 448` or `--widths 512` for a single target. The full study can take considerable compile time. Run from the project root.

```powershell
$py = ".\.venv\Scripts\python.exe"
$frames = "results/npu_main/unique.txt"
& $py -B -m scripts.packed_lab bands base split-all
& $py -B -m scripts.packed_lab core base split-deep split-mid split-all late-all scores-deep scores-wide scores-low shuffle-deep shuffle-mid pack-all pack-tight pack-all+split-deep join-mid
& $py -B -m scripts.packed_lab edges base stream-both-00 stream-both-22 stream-both-43
& $py -B -m scripts.packed_lab half base half-0 half-4
& $py -B -m scripts.packed_audit
& $py -B -m scripts.packed_estimate core base split-deep
$stream = "stream-both-22+split-deep"
$half = "half-0+stream-both-22+split-all"
$repair = "half-0+pool+stream-both-22+split-all"
& $py -B -m scripts.packed_lab chain base $stream $half $repair half-0+pool
& $py -B -m scripts.packed_compare chain base --frames-list $frames
& $py -B -m scripts.packed_compare chain base $stream $half --frames-list $frames
& $py -B -m scripts.packed_compare chain base $repair half-0+pool --frames-list $frames
& $py -B -m scripts.packed_audit --pool
& $py -B -m scripts.packed_audit --chain-frames $frames
$cases = @("split-deep","split-all","stream-both-22","stream-out-02+split-deep","stream-both-22+split-deep","half-0+stream-both-22+split-all")
& $py -B -m scripts.packed_lab full @cases
& $py -B -m scripts.packed_compare full @cases --frames-list $frames
& $py -B -m scripts.packed_report
```

Inspect `results/fidelity_v1/cliff/gap/packed/` locally. `regions.csv` records the isolated measurements, `memory.csv` describes complete graphs, and `replay.csv` records paired timings and rejection reasons. Filter by the same comparison key before comparing times. `summary.json` includes the boundary audit. Never distribute a generated context, tensor, frame or private diagnostic directory.
