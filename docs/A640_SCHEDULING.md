# Preset A scheduling at 544 and 640

For conversions, use the [current A640 schedule](DISTILLED_EXPERIMENTS.md#unified-conversion-and-promotion). The width sweep below explains why a small shape change can cause a large change in latency.

This follow-up to the [V81 fidelity study](FIDELITY_RESULTS.md) measures the cost of **where the compiler sees graph boundaries**. The 544-wide fields are diagnostic only. A640 is the existing 640 × 360 Preset A slot. The installed profiles and default launch are unchanged.

The [follow-up study](PRESET_A_GRID_STUDY.md) includes the subsequent full five-stage verification, a direct comparison with seven stages and the independent tests at A448 and A512.

## Full player result

**The seven-stage trial is the zero-spill A640 option.** Keep the usual installed profiles for other sizes. The optimized A640 call still exceeds 30 ms. The full build used the normal 320, 384, 448 and 512 order followed by the seven A640 graphs. It exposes the same five logical grids and all twelve presets to the overlay.

| Preset | Stock QNN ms | Trial QNN ms | Stock → trial p95 ms | Time saved | Stock → trial processing ms |
| --- | ---: | ---: | ---: | ---: | ---: |
| 640 | 123.83 | 89.42 | 125.23 → 90.08 | 27.8% | 127.36 → 92.36 |
| 384 → 640 | 153.36 | 119.33 | 154.59 → 120.40 | 22.2% | 158.22 → 123.42 |
| 512 → 640 | 172.08 | 137.20 | 172.84 → 139.14 | 20.3% | 177.26 → 141.53 |

These are medians of four paired rounds on a Snapdragon X2 Elite Extreme with QAIRT 2.53.0.261127. Each round used eight warm-ups and 24 timed frames per preset in each build. The order alternated. Each 640 mode won all four rounds. The other nine modes ranged from 0.22% faster to 0.57% slower. Doubled 320 rose from 42.59 to 42.83 ms. Processing includes the CPU front end, bridge where applicable, decode and composition. Capture, presentation and game performance were outside this replay.

A separate check of the A640 device calls in the completed contexts measured **123.80 → 89.50 ms** with p95 of 124.76 → 90.22 ms. Both checks kept all four input frames. The raw U16 results matched. All five grids passed reset, fixed-history and evolving-history comparisons. The normal player returned identical SHA-256 hashes for 48 validation renders and 12 more from two reserved scenes. The repeated timing test also matched the player's output checksum for all 1,536 frame pairs, including warm-ups. These repeated frames test determinism and switching, with limited scene coverage.

## What happens at 544

The follow-up [V81 trace study](V81_COMPILER_PROFILE.md#the-544-wide-discontinuity) measures how worker overlap and format conversion change at each step. It includes a four-round repeat of the half-resolution strip experiment.

With width fixed, adding just 16 padded rows raised the stock median by 49.52 ms. Moving the first and last block into separate graphs reduced that increase to 4.75 ms. The network still consumed every window, retained both ends of the full-resolution shortcut and returned the same U16 bytes on the validation inputs.

| Requested size | Padded height | Stock ms | Separate b00 and b70, ms | Stock spill allocation, MiB |
| --- | ---: | ---: | ---: | ---: |
| 544 × 306 | 312 | 74.02 | 69.59 | 31.25 |
| 544 × 320 | 320 | 96.89 | 74.04 | 22.25 |
| 544 × 324 | 328 | 123.54 | 74.34 | 16.125 |

Each line compares two builds of the same calibrated graph in four paired rounds of 24 calls with ten warm-ups per arm. The shapes have separate calibrations. All three keep O2, DLBC, batch one and U16. The runner rotates four inputs from the player, checks raw hashes and times the entire chain including dispatch and handoff. Spill figures are compiler allocations. They fall as the stock calls get slower, so they cannot explain the extra time on their own.

### Which change matters

- **The height transition has two steps.** At 312, the eight half-resolution C32 sites pack two groups of ten window rows. At 320 the four vertically shifted sites b02, b04, b67 and b69 switch to three groups of seven. At 328 all eight do so. The full-resolution entry and exit strip layouts also change. Restoring the shorter field's row limits with a remainder yielded 83.89 ms at 320 and 110.54 ms at 328 in six paired rounds. The initial two-round 320 result varied substantially, so use the longer repeat for this comparison.
- **The decoder is particularly sensitive.** At 328, just restoring the ten-row C32 limit on the decoder took 102.53 ms, versus 117.01 on the encoder, 101.92 on vertically shifted sites, 102.38 on sites with no vertical shift and 95.79 across all eight. The paired stock call took 123.28 ms. Restoring the entry and exit limits too was slower. Individual gains do not add.
- **Moving a boundary is more effective.** A middle cut after b38 still cost 117.92 ms at 328. Isolating only b00 cost 76.69 ms and isolating only b70 cost 76.91 ms. Both change how the compiler can keep the shortcut alive. A split may increase spill or add ION storage. These diagnostic variants are excluded from automatic selection.
- **A same-size output control tests tensor lifetime.** Keep one graph and expose an extra U16 output without removing either consumer. Publishing the long-lived b00_end reduced 122.51 to 106.15 ms. Publishing the equally large, short-lived b00_fadd took 121.98 ms. These are pattern-input results from four rounds of 20 calls. Separately, all four player outputs matched. At A640 the same test gave 120.53, 120.90 and 123.26 ms respectively.

The evidence supports an interaction between strip layout, long-lived tensors and whole-graph scheduling at 544. It does not identify a specific firmware kernel or measure a memory stall. A640 needs its own experiment.

## A640 optimization

Separating only b00 or only b70 at 640 took 121.69 and 117.07 ms. Separating both took 98.01 ms but increased combined spill allocation from 21.31 to 31.88 MiB. The seven-stage layout separates the high-resolution encoder and decoder from the middle. Each stage shares its registered ION outputs with every downstream reader, including distant skip connections.

| Stage | Blocks | Window schedule | Median ms in the isolated finalist |
| --- | --- | --- | ---: |
| 0 | 00 | Original entry | 10.9 |
| 1 | 01–04 | C32, four rows | 12.6 |
| 2 | 05–08 | C64, six rows per head | 6.1 |
| 3 | 09–61 | Original interior | 27.2 |
| 4 | 62–65 | C64, six rows per head | 6.2 |
| 5 | 66–69 | C32, four rows | 12.6 |
| 6 | 70 | Original head and shortcut | 12.7 |

A row here is a row of complete 8 × 8 windows. Concatenation restores the original order before cropping. The schedule preserves weights, quantization, padding, Q/K/V, key domains, softmax, residuals and all 71 blocks. It saves scheduling time without removing arithmetic. Stage medians need not sum to the measured median of the chain.

Splitting in half took 122.38 ms. The untuned seven-stage layout took about 109 ms. Tuning only C32 took 101.22 ms and only C64 took 95.39 ms. In a four-round comparison the combined schedule took **88.36 ms versus 121.12 ms** for stock, with p95 of 89.36 versus 121.68 ms. It won all four rounds. Two other near ties used three C32 rows (88.73 ms) or changed the exit too (88.74 ms). Treat small differences between these candidates as provisional.

The seven stages add **25.625 MiB of registered intermediate buffers**. The sum of their reported spill allocations fell to zero. These are different memory categories. A separate forced-copy control moved 45 MiB across all readers per call and took 91.52 ms versus 88.82 ms with shared handles. That difference includes registration layout and cache effects. Neither it nor the spill figure measures total DRAM traffic.

### Screening fewer graph calls

The fastest additional isolated option uses five stages. Across six paired rounds of 24 calls it took 87.42 ms versus 88.65 ms for seven stages and 121.28 ms for stock. It did bring back some spill allocation. A second five-stage layout kept zero reported spill and saved 2.73 MiB of registered buffers. Both matched the diagnostic player's validation history. These are screening results only.

| Layout | Cuts after block | Median ms | p95 ms | Spill sum, MiB | Extra ION, MiB |
| --- | --- | ---: | ---: | ---: | ---: |
| light | 00, 04, 08, 61, 65, 69 | 88.65 | 90.14 | 0 | 25.63 |
| shallow | 00, 04, 65, 69 | 88.40 | 89.33 | 0 | 22.89 |
| sides | 00, 04, 08, 69 | 87.42 | 88.66 | 9.75 | 22.89 |
| late | 00, 61, 65, 69 | 88.17 | 88.94 | 16.94 | 25.63 |

In a separate four-round screen the best four-stage configuration (00, 65, 69) took 87.98 ms versus 88.26 ms for seven and used 16.81 MiB of spill. The fastest two- and three-stage options took 97.82 and 92.34 ms respectively. The three-stage version required 31.06 MiB of spill and exceeded stock. The best five-stage options warrant comparisons of sustained power and frame pacing before choosing between them.

## Reproduce privately

Use the [lab setup and scene split](FIDELITY_LAB.md) with both installed ladders, the signed V81 runtime and a local QAIRT build environment. The following commands run from the source root. Compiles can take over an hour. Leave the machine on the same power plan throughout.

```powershell
$python = ".\.venv\Scripts\python.exe"
$frames = "results/npu_main/unique.txt"
& $python -B -m scripts.gap_study diagnose --frames-list $frames
& $python -B -m scripts.gap_retention --frames-list $frames
& $python -B -m scripts.gap_study confirm --frames-list $frames
& $python -B -m scripts.gap_study report
```

`diagnose` creates the three 544-wide controls and checks the boundary and strip hypotheses. `gap_retention` runs the two extra-output controls. `confirm` checks the selected A640 schedule, then rebuilds a private five-grid ladder in production order, checks all histories and renders, and runs the normal player. It can reuse completed, keyed builds. The default layout is `light`. To run a separate confirmation for a shorter layout, add `--layout shallow` or `--layout sides` to the confirmation and subsequent playback or launch commands. To repeat only the final player timings after successful verification, use `scripts.gap_study playback --frames-list $frames`.

For a smaller screening experiment, use the following after compiling the stock A640 control. The four digits in the layout name select C32, C64, entry and exit row limits. Zero retains the original schedule. `gap_plan` also supports `360-select` to propose partitions from measured stage costs. Always measure the proposal as a chain.

```powershell
& $python -B -m scripts.gap_plan 360-halves 360-light 360-tune_light_0600 360-tune_light_4600
& $python -B -m scripts.gap_replay --heights 360 --modes halves light tune_light_0600 tune_light_4600 tune_light_4600-copy --frames-list $frames
& $python -B -m scripts.gap_study report
```

Reports stay under `results/fidelity_v1/cliff/gap/`. See `boundaries.csv` for the stock crop origins and strip counts, `comparisons.csv` for the paired runs, `summary.json` for aggregate results, and `comparison.png` when both panels have data. Under `ladders/tune_light_4600/`, `verification.json` records the raw, history and rendered checks and `playback.csv` contains repeated timings with every preset loaded. Keep all private model and scene artifacts local.

### Opt in and roll back

Run `& $python -B -m scripts.gap_study launch-command` to print a local command after the checks pass. It verifies the bundle, binaries and playback record before printing the path. Use the source build for this experiment. The printed command pins the requested family and preset, keeps the original attention math and disables reading and writing normal overlay preferences. The optional A640 manifest lists seven physical graphs in one context. The other four logical grids retain their normal graph bindings. The player rejects a missing graph, incompatible tensor or unavailable ION binding. The ordinary single-graph asynchronous API probe skips this slot.

Close the trial and launch HexEn normally to use the installed profiles. No model replacement, settings change or release update is required. Live game pacing, sustained temperature and energy per frame remain unverified.
