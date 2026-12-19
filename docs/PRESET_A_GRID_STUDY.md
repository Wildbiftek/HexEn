# Preset A at 448, 512 and 640

Compare a grid's cost with the [full ladder](PERFORMANCE.md). A two-pass correction needs both graphs. Even a fast individual stage can leave a visible gap during a camera turn.

This follow-up to [the A640 scheduling study](A640_SCHEDULING.md) tests whether its graph boundaries or row limits help smaller fields. It uses the original 71 blocks, batch-one attention, U16 activations, both full-resolution shortcut consumers and the existing sampling grids. A448 and A512 retain O3 and per-graph DLBC. A640 retains O2 and DLBC. Neither real-time grid met the 30 ms target in this study.

See the [packed transformer and memory study](PACKED_INTERIOR.md) for the follow-up on reducing A448 and A512 execution time.

For a lower processing budget, see [fixed single-pass grids](COMPOSITOR.md#fixed-single-pass-grids). These reuse smaller installed graphs with a denser center and compressed edges. The exact-grid trials below preserve uniform sampling.

## Combined player result

The recommended private build keeps one O3 graph at A448, uses the original A512 graph and runs five O2 graphs for A640. A320 and A384 retain the original graphs. The table uses the normal player's QNN timers with the full ladder loaded. Four paired rounds each used eight warm-ups and 24 timed frames per preset. The last column includes packing, inference, decode and composition.

| Preset | Stock → trial median, ms | Stock → trial p95, ms | Trial processing, ms |
| --- | ---: | ---: | ---: |
| A384 | 29.21 → 29.23 | 29.69 → 29.69 | 31.85 |
| A448 | 37.92 → 35.76 | 38.27 → 36.28 | 38.68 |
| A512 | 48.16 → 47.89 | 48.50 → 48.10 | 51.42 |
| A640 | 124.06 → 87.92 | 125.40 → 88.70 | 91.55 |
| 384 → 640 | 153.34 → 117.84 | 154.98 → 119.09 | 122.66 |
| 512 → 640 | 172.27 → 135.55 | 173.76 → 137.02 | 140.63 |

A448 saved 5.70% and A640 saved 29.13%. Both won every round. The 0.56% A512 shift is below the selection threshold and the graph stayed unchanged. The combined build kept A448 spill at 7.9375 MiB and allocated 9.75 MiB across A640's five stages. Full-ladder results can differ from isolated timings because the compiler and runtime see the other grids.

All five resolutions passed reset, fixed and evolving history checks. Both modified grids also passed the reserved scenes. The player matched 96 SHA-256 comparisons across all twelve presets and 1,536 repeated output checksums including warm-ups. No settings or installed models were replaced.

To print the verified local launch command, run the following from the source checkout.

```powershell
.\.venv\Scripts\python.exe -B -m scripts.gap_combined launch-command
```

The printed command starts at A448 with saved preferences disabled. Choose A640 in that session to try the five-stage version. Close the session and start HexEn normally for the installed ladder. If the QNN call must stay under 30 ms, A384 was the highest tested stock grid that met that budget on this device. Its complete processing time exceeded 30 ms.

## Direct transfer

The seven-stage layout has cuts after b00, b04, b08, b61, b65 and b69. The five-stage layout keeps the first three cuts and the one after b69. The transferred settings process four rows of complete windows in the half-resolution C32 blocks and six per head in the C64 blocks. The two ends initially retain their original schedules.

| Isolated graph or chain, ms | Stock | Seven, original rows | Seven, transferred rows | Five, transferred rows |
| --- | ---: | ---: | ---: | ---: |
| A448 | 36.56 | 37.50 | 38.88 | 37.90 |
| A512 | 46.23 | 48.36 | 49.58 | 49.87 |

All three alternatives lost every paired round on both grids. At 512 the half-resolution encoder alone moved from 6.15 to 6.84 ms when switching from stock strips to the shorter strips within the same seven-stage layout. The corresponding decoder moved from 6.24 to 6.78 ms. The two C64 stages took about 3.5 ms each even before retuning. This leaves little of the large C64 saving seen at A640. The split adds six extra dispatches and registered outputs for every shortcut. A smaller spill allocation alone failed to predict performance.

## Choosing rows independently

The stage screen measured 40 cases per resolution, including controls. It used identical pattern inputs for each corresponding stage, ten warm-ups and three rounds of 32 calls. All 80 stage outputs matched the corresponding control hashes. Within each group the search keeps stock on a near tie and excludes a slower p95 or changed output. The next experiment reruns the complete network.

At 448 the entry improved from 5.19 to 4.59 ms at two rows. The exit went from 5.30 to 4.82 ms at two rows or 4.90 ms at four. The other stages changed little. At 512 the entry went from 5.83 to 5.73 ms and the exit from 6.49 to 6.35 ms at two rows. Small isolated gains did not consistently survive full execution.

The six digits in a `grid` schedule give the row limits for b00, b01–04, b05–08, b62–65, b66–69 and b70 respectively. A zero keeps the original packing. The selected A448 setting `200004` changes only b00 and b70. The last incomplete strip is kept. A window always retains all 64 keys.

| Single graph | Stock median → trial, ms | Stock p95 → trial, ms | Wins | Stock → trial spill, MiB | Result |
| --- | ---: | ---: | ---: | ---: | --- |
| A448 `200082` | 36.75 → 35.17 | 37.05 → 35.48 | 6/6 | 7.9375 → 9.5625 | More spill |
| A448 `200002` | 36.75 → 35.31 | 37.05 → 35.56 | 6/6 | 7.9375 → 7.875 | Passed |
| A448 `200004` | 36.75 → 35.22 | 37.05 → 35.55 | 6/6 | 7.9375 → 7.9375 | Selected |
| A512 `200502` | 46.47 → 46.51 | 46.83 → 46.93 | 2/6 | 14.5 → 14.25 | Slower |
| A512 `200002` | 46.47 → 46.54 | 46.83 → 47.04 | 2/6 | 14.5 → 14.125 | Slower |
| A512 `200003` | 46.47 → 46.35 | 46.83 → 46.72 | 5/6 | 14.5 → 14.5625 | Below 1% and more spill |

Each row uses six matched rounds of 32 device calls, rotating four private player inputs. For A448, separate measurements of the retuned partitions reached 35.55 ms with three graphs and 35.91 ms with five, versus a paired 36.70 ms. The single graph won without intermediate ION buffers. All five retuned A512 partition arrangements were slower than their control.

### Centered strips

A final screen tested wider groups at the center and at both edges, with two-row groups elsewhere. Only complete windows changed position in the dispatch schedule. The order of the assembled output stayed the same. The best mixed A448 trial used a two-row entry and centered exit. It took 35.61 versus 36.72 ms and was slower than the selected 2/4 schedule. At 512 the best mixed plan took 46.09 versus 46.19 ms with no extra spill. That 0.22% change did not qualify. Forcing a two-row A512 entry with a centered exit cost 48.88 ms. Across 30 distinct full-network alternatives on the two grids, all 42 paired results, including repeats, matched raw U16 output.

## Five stages versus seven at A640

The direct comparison ran both complete ladders on the same four rotating player inputs. All three modes won six of six paired rounds. The player output checksums matched for all 576 pairs, including warm-ups. The comparison retains 24 timed frames per preset and eight warm-ups in each round.

| Mode | Seven → five median, ms | Seven → five p95, ms | Reduction |
| --- | ---: | ---: | ---: |
| A640 | 89.29 → 87.45 | 90.56 → 88.41 | 2.06% |
| 384 → 640 | 119.38 → 117.50 | 121.06 → 118.31 | 1.57% |
| 512 → 640 | 136.85 → 135.27 | 138.87 → 136.85 | 1.15% |

In a separate four-round test against stock with all twelve presets loaded, five stages reduced A640 from 123.34 to 87.61 ms. The two chains fell from 152.77 to 117.49 and 171.44 to 135.23 ms. All 1,536 playback pairs matched, along with 48 SHA-256 comparisons across the validation sequence, 12 on the two reserved scenes and the diagnostic history tests. Smaller grids had modest shifts, including doubled 320 p95 from 42.85 to 44.48 ms. Use the stock build when testing unrelated grids.

The five-stage build kept 22.89 MiB of registered intermediate storage versus 25.625 MiB for seven. Compiled A640 spill in this full build was 9.6875 MiB versus zero for seven and 21.3125 MiB for stock. Five stages are the faster local option. Seven remains the zero-spill option. This comparison does not authorize a default change over seven under the existing spill rule.

## Reproduction

Use the [private fidelity lab setup](FIDELITY_LAB.md) and a source checkout. The commands below run locally from the repository root. Allow time and disk space for several complete O3 compilations. Keep the device available for the timing lane.

```powershell
$python = ".\.venv\Scripts\python.exe"
$frames = "results/npu_main/unique.txt"
& $python -B -m scripts.gap_study realtime --frames-list $frames
& $python -B -m scripts.gap_study confirm --layout light --frames-list $frames
& $python -B -m scripts.gap_study confirm --layout sides --frames-list $frames
& $python -B -m scripts.gap_duel --frames-list $frames
& $python -B -m scripts.gap_combined confirm --frames-list $frames
& $python -B -m scripts.gap_study report
```

`realtime` builds the O3 controls and profiles the stage groups, then tests the boundaries, single graphs and mixed strips. `gap_duel` compares the validated seven- and five-stage builds with all grids loaded. The combined experiment requires the selected A448 schedule to pass paired timing, spill and temporal checks before compiling. A mismatch blocks its launch command. The scripts never install a model.

Under `results/fidelity_v1/cliff/gap/`, see `comparisons.csv` for paired timing, `realtime/fragments.csv` for the screen, and `realtime/single-graph.csv` for the selection. `ladders/tune_sides_4600/versus-seven.csv` uses seven as control and five as trial. `realtime/combined/tune_sides_4600/playback.csv` compares the combined build with stock. Keep all generated contexts, tensors and scene data private.

Numbers are local to one Snapdragon X2 Elite Extreme and QAIRT 2.53.0.261127. The reported medians and p95s are medians across rounds. Compilation ran concurrently with some checks. Game frame times, energy per frame and sustained thermal behavior remain unverified.
