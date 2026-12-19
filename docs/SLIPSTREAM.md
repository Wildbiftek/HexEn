# Slipstream development log

This historical study used the r9 Glass timing tables. See [current results](PERFORMANCE.md) for later releases. This page covers the development build on a Snapdragon X2 Elite Extreme at 2880 × 1800. The engineering tools require a source checkout. The graph experiments use local model data and leave the installed ladders alone.

## What changed for players

- Drag the panel down until the controls disappear below the taskbar. **Raise** on the left brings them back. The title and grip remain clickable. The ticker pauses automatically. See [parking the controls](OVERLAY_PLAN.md#parking-the-controls).
- The four main switches share a row of equal targets. Full and Compact use the same grip for docking. **Tools** pairs the live readings in two fixed columns.
- Native four-tap composition now gathers eight output pixels per lookup. The global timing default remains Auto. The predictive policy below is experimental.

## Which timing works?

The producer can start inference with the last available image or wait briefly for a newer image. This tradeoff matters when processing spans several frames. `--predict-cadence` estimates the input period, input preparation time, worker time and variability. It waits only if the new input is expected to finish by the same source boundary. Time spent waiting consumes a budget replenished by useful work. The check backs off after a miss, a grid change or irregular arrivals. The display thread keeps rendering.

Use this with uncapped Async and Local Motion Compensation. Use the following command from the source checkout for a temporary session.

~~~powershell
.\HexEn.ps1 --async --local-motion --max-npu-hz 0 --predict-cadence
~~~

### Initial sweep

These pairs show correction age p95 in ms and fresh corrections per second. The first experiment ran two reversed five-second rounds per setting after one second of warm-up. Both grids used eight workers, native composition, 1.35× Boost and Local motion. The synthetic test used seed 46. B requested 384 → 640 with First pass Step and 45% center, giving 320 → 640. A used uniform 384. Compare within each row.

| Input | Grid | Auto | Cadence | Predictive prototype |
| --- | --- | ---: | ---: | ---: |
| 30 Hz | A384 | 35.8 / 29.8 | 35.7 / 29.7 | 35.7 / 29.8 |
| 30 Hz | B320 → 640 | 36.1 / 29.7 | 36.0 / 29.8 | 36.1 / 29.4 |
| 45 Hz | A384 | 68.9 / 32.8 | 68.9 / 32.3 | 68.9 / 32.5 |
| 45 Hz | B320 → 640 | 69.4 / 31.5 | 69.3 / 31.3 | 69.3 / 31.2 |
| 60 Hz | A384 | 68.9 / 32.3 | 52.3 / 28.7 | 68.6 / 29.6 |
| 60 Hz | B320 → 640 | 69.2 / 30.0 | 52.6 / 28.7 | 69.1 / 29.6 |
| 90 Hz | A384 | 68.7 / 33.0 | 57.7 / 30.1 | 63.2 / 31.5 |
| 90 Hz | B320 → 640 | 69.2 / 32.4 | 58.1 / 30.1 | 63.3 / 30.4 |
| 120 Hz | A384 | 60.7 / 32.8 | 60.4 / 29.8 | 60.5 / 31.2 |
| 120 Hz | B320 → 640 | 68.6 / 31.7 | 60.8 / 29.4 | 60.9 / 30.3 |

The prototype's partial waits at 45 and 60 Hz gave little benefit. The current experimental policy skips waits targeting fewer than three source intervals or more than 34 ms. A stable 30 Hz source already falls outside the timing window. For two-interval experiments, the previous `--fresh-cadence` policy is still available.

### Second scene and the oldest corrections

A separate 120 Hz run used seed 93, two seconds of warm-up and four seven-second rounds. Each row averages the four per-run metrics. These measurements preceded the final short-interval guard. The QNN compiler ran concurrently during the synthetic studies. Small differences may reflect other work. These are replay timings and cannot establish a change to game FPS, battery life or scanout latency.

| B320 → 640 | QNN median ms | Age p95 ms | Fresh/s | Suppressed | Weighted error |
| --- | ---: | ---: | ---: | ---: | ---: |
| Auto | 28.19 | 68.85 | 31.70 | 0% | 2.497 |
| Cadence | 28.38 | 60.79 | 29.65 | 0% | 2.485 |
| Predictive | 28.34 | 60.89 | 30.57 | 0% | 2.488 |

No policy met both 56 ms p95 and 30 fresh corrections per second here. Predictive reduced age by about one display interval while giving up about one fresh correction per second. Gross SoC energy was 930, 955 and 937 mJ per fresh correction respectively, including other programs. The measurements do not show a power win.

The new `live_stages_ms.oldest_5pct_mean` report selects the oldest 5% of accepted Async presentations within each run. It follows those same corrections across stages. Each row below gives mean milliseconds on this subset. Summing independent p95 values would mix unrelated frames.

| Policy | Preparation | Waiting for worker | Producer | Waiting for display | Display and reuse | Total |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Auto | 0.27 | 7.04 | 30.59 | 4.14 | 27.08 | 69.12 |
| Cadence | 0.27 | 0.47 | 30.77 | 2.80 | 27.10 | 61.41 |
| Predictive | 0.27 | 3.44 | 30.66 | 3.58 | 26.55 | 64.50 |

Preparation starts at host acquisition of the original image and includes staging on live input. Producer time spans pickup through publication. Display time starts when the consumer takes the publication and includes later reuse. The end is composition completion for replay and Present return for live capture. The difference between the two policies' p95 and oldest-frame means matters because a few late corrections can still persist.

~~~powershell
.\.venv\Scripts\python.exe -B -m scripts.tune_pipeline --compare-cadence --include-predictive --reference 2x_512_640 --presets 2x_384_640 --strategies first --centers 45 --native --boost 1.35 --rail SOC --rounds 4 --seconds 7 --warmup 2 --max-age 56 --seed 93 --hz 120
~~~

This writes private JSON and Markdown under `results/pipeline`. For a live comparison use the `pair_auto`, `pair_cadence` and `pair_predictive` arms in the [matched session tool](NPU_DEADLINES.md#matched-qnn-sessions). Timing comparisons cannot install an Auto profile.

## ARM64 composition

The old Native expander duplicated four FP32 lanes and then converted each neighbour to FP16. The new expander scales and rounds each source column once, then shuffles the FP16 bytes into eight lanes. A second load handles wider groups. Noncontiguous spans and partial tails retain the scalar fallback. Bilinear composition keeps its original FP32 interpolation order.

The CPU test uses synthetic pixels, a fixed seed, eight workers, 20 warm-ups and 160 timed compositions. Six paired rounds alternated the execution order. Values show the median of the round medians and the median of the round p95s, in milliseconds. These numbers exclude inference, capture and presentation.

| Output and grid | r9 median → packed | r9 p95 → packed | Median wins |
| --- | ---: | ---: | ---: |
| 2880 × 1800, 384 | 1.407 → 1.363 | 1.626 → 1.556 | 6/6 |
| 2880 × 1800, 512 | 1.496 → 1.427 | 1.739 → 1.648 | 6/6 |
| 2880 × 1800, 640 | 1.575 → 1.478 | 1.743 → 1.620 | 5/6 |
| 2880 × 1800, fixed 320 | 1.445 → 1.381 | 1.632 → 1.538 | 5/6 |
| 1280 × 720, 640 | 0.386 → 0.362 | 0.463 → 0.433 | 6/6 |

The native test compares every byte with the independent corner expansion, including padded pitches, shifts, splits, foveation, odd widths and large downscales. Run `tests/compose_native.cpp` with `--bench` for timing. A second screen of 512, 960 and 1280 pixel horizontal tiles showed mixed results across resolutions. No extra tiling is enabled.

A paired replay on all 24 uniform modes matched r9 output checksums across both orders. Median composition savings across modes were 4.3% for B and 2.2% for A. Small CPU gains can disappear in full processing time.

The subsequent synchronous history experiment copies the previous edit and proxy in disjoint bands after all motion reads finish. Four matched rounds of 32 measured frames on B512 reduced median processing outside QNN and composition from 0.984 to 0.927 ms. The same comparison on A384 went from 0.758 to 0.710 ms. The Async published history path stays zero-copy. Sync batch JSON now separates input plus bridge and decode plus history.

To compare the checkout with the extracted r9 Glass archive, supply a local list of 2880 × 1800 BGRA frames with [separate scenes](FIDELITY_LAB.md). The local tool verifies the archive's executable against its build record, reverses the ordering and refuses to compare mismatched working grids or output hashes. Add `--targets` for B512 single and double plus A384. Use `--focus` separately for foveated grids.

~~~powershell
.\.venv\Scripts\python.exe -B -m scripts.slipstream_compare --frames-list results/npu_main/unique.txt --rounds 2 --count 16
~~~

### Four-round processing check

After the history change, the three targets each ran four alternating rounds with eight warm-ups and 32 samples per round. Every output matched the r9 player. The table gives the median of the four within-round medians and the median of the within-round p95s, in ms. It excludes Windows capture and presentation. A separate graph compile was active on the CPU during the comparison.

| Target | Processing median, r9 → source | Processing p95, r9 → source | Composition median, r9 → source |
| --- | ---: | ---: | ---: |
| B512 | 16.978 → 16.853 | 17.453 → 17.531 | 1.694 → 1.649 |
| B512 twice | 31.283 → 31.177 | 32.252 → 32.169 | 1.760 → 1.647 |
| A384 | 31.597 → 31.466 | 32.175 → 32.195 | 1.710 → 1.639 |

Composition medians improved in all four rounds on each target. Full processing p95 was mixed and the 16.67 ms and 30 ms targets are still open. Keep game pacing separate from these CPU and NPU measurements.

## Combined Preset A candidate

The private validation tool combines the [D4 two-consumer graph at 384](FIDELITY_RESULTS.md), [two-row entry and four-row exit at 448 and five stages at 640](PRESET_A_GRID_STUDY.md). A320 and A512 keep the standard graphs. Use the existing verified D4 ladder and A448/A640 pair from those studies.

~~~powershell
.\.venv\Scripts\python.exe -B -m scripts.slipstream_ladder --d4 "path\to\verified-D4\bundle" --frames-list results/npu_main/unique.txt
~~~

### Decision on this machine

**Keep the installed ladder.** The private build compiled nine physical graphs in 2,176 seconds. All 120 history checks across the five logical grids matched, as did 96 SHA-256 image comparisons on validation and reserved scenes and the 1,536 repeated frame comparisons including warm-ups. A384 spill fell from 5.50 to 5.44 MiB. A448 stayed at 7.94 MiB. The A640 stages together used 9.69 MiB against 21.31 MiB in the control.

Each affected preset ran four paired rounds in reversed order with eight warm-ups and 24 measured frames. The player and front/back weights were identical. All eight improved QNN median time in all four rounds and lowered QNN p95. The two smallest mixed-grid gains fell below the required 1% per affected preset. The comparison did not measure game pacing or energy.

| Preset | QNN median ms, control → trial | QNN p95 ms, control → trial | Median reduction | Trial processing ms |
| --- | ---: | ---: | ---: | ---: |
| A384 | 29.55 → 29.06 | 29.96 → 29.59 | 1.66% | 31.79 |
| A448 | 38.10 → 36.69 | 38.51 → 37.08 | 3.70% | 40.23 |
| A640 | 124.26 → 89.17 | 125.45 → 90.38 | 28.24% | 93.28 |
| 320 → 384 | 51.31 → 50.85 | 51.84 → 51.27 | 0.89% | 54.93 |
| 384 twice | 59.32 → 58.30 | 60.07 → 59.08 | 1.72% | 62.30 |
| 384 → 512 | 77.65 → 77.19 | 78.43 → 77.76 | 0.59% | 81.93 |
| 384 → 640 | 154.04 → 118.92 | 155.33 → 120.35 | 22.80% | 124.00 |
| 512 → 640 | 172.57 → 137.12 | 174.01 → 138.47 | 20.54% | 142.68 |

The next deployment candidate is the [previously verified A448 and A640 pair](PRESET_A_GRID_STUDY.md#combined-player-result) with stock A384. Check sustained game timing and comparable power first. The three-grid build remains a local experiment.

Add `--verify-only` to require a matching build. Verification checks raw and rendered output on the validation and reserved scenes, CPU weight identity, spill allocation and four rounds of matched timings. Results stay under `results/fidelity_v1/slipstream`. Neither this command nor the timing experiment changes installed models.
