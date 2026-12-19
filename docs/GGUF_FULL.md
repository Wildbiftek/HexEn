# Full GGML presets and QNN comparison

The r13 player uses QNN. This report explains the backend decision through full-preset measurements. Build a player bundle with the [standard importer](BYO_DLSS5_GUIDE.md).

See [fixed-shape experiments on the signed device](SOFTWARE_DISTILLATION.md#signed-ggml-details) for strided attention, grouped windows, regular packing, selective precision and matched QNN comparisons.

HexEn has an experimental standalone 1× GGML path for the stock A and B ladders. The native graph takes the lifted 32-channel input and returns the four channels consumed by the existing host compositor. The test covers every neural operation between these boundaries. The 71 and 31 model positions include one transition each, m39 and m19 respectively. The exported graphs contain 70 and 30 FFN/attention pairs, six pooling stages and six skip merges. The conversion retains the grouped C512 FFNs, global ViT, shifted spatial windows, per-head temperatures, model-specific activations and terminal projections.

The game overlay continues to use QNN. The GGML experiment does not implement game capture, temporal feedback, host composition, chained passes, clipped or narrow variants.

## Unattended desktop tuning

In a prepared source checkout double-click **HexEn-Tune.cmd** and minimize the window. Leave it open. To return immediately to a PowerShell prompt instead, run the first command below. Use the second to check progress without starting another sweep.

```powershell
.\HexEn.ps1 --gguf-tune
.\HexEn.ps1 --gguf-tune --status
```

Open `results/geniex/tuning/hexagon/latest.html` for a local dashboard that refreshes every ten seconds during a run. The adjacent `latest.json` has machine-readable results. Each run also keeps its own report and device profiles in a timestamped subfolder. The job runs once under your account and never changes the game backend, installs a service or applies a winner. Avoid running a game or another NPU workload at the same time.

The default tests A and B at 512 first, then 320, 384, 448 and 640. Each candidate receives a warm-up and five measured calls. The variants are HMX batch (original), HVX batch, HMX heads (independent C32 windows placed on the head axis), explicit masked C32 attention and a separate bias plus unmasked softmax. All three C32 layouts preserve the original layout for multichannel attention heads. Kernel preferences are requests. The device profile shows what was selected.

- Keep the default FP32 intermediate policy. Reject nonfinite, unsupported or constant outputs. Reject changed configurations at or above 0.01 peak feature error versus the matching original HTP output. This local regression check does not guarantee visual parity with QNN.
- Retest the fastest eligible alternative and baseline in reverse order with at least ten measurements each. Require lower median and no p95 regression in confirmation. Profile the baseline and any confirmed winner separately. Reports retain the original and repeated timings.
- Another launch while active reports status. A repeat after interruption resumes compatible completed grids, rerunning the interrupted grid to regenerate its baseline. Use `--fresh` to start over. After a completed run the next launch starts a new sweep. If the terminal or its host terminates background workers, use the double-click launcher and keep it minimized.
- Use `--width 512` for a shorter run or `--plan` for a separate hardware-free compatibility check. Model and fixture files must already exist. Only explicit `--gguf --full --prepare` uses QNN for preparation.

### Should GGML replace QNN?

**Keep QNN for gameplay.** The signed GenieX 0.13.0 desktop sweep tried four layouts. HMX heads won nine reverse-order confirmations with zero peak change on the matching HTP output. A512 retained the original. HVX failed the feature threshold. Masked explicit attention failed operator support. The figures below use ten-call confirmation medians and p95s in milliseconds. QNN numbers come from the older fixture exports, before the new strip schedules.

| Grid | Selected | GGML | p95 | Saved QNN | GGML / QNN | Other than flash | Matrix subset |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| A320 | HMX heads | 181.11 | 182.63 | 20.48 | 8.84x | 91.11 | 31.35 |
| A384 | HMX heads | 241.88 | 243.31 | 28.34 | 8.54x | 121.95 | 41.33 |
| A448 | HMX heads | 311.33 | 312.69 | 34.58 | 9.00x | 158.47 | 53.00 |
| A512 | HMX batch | 430.62 | 432.64 | 52.40 | 8.22x | 212.15 | 68.77 |
| A640 | HMX heads | 620.76 | 631.42 | 122.80 | 5.06x | 317.95 | 99.87 |
| B320 | HMX heads | 110.65 | 111.82 | 6.29 | 17.59x | 59.73 | 20.04 |
| B384 | HMX heads | 149.46 | 150.63 | 8.69 | 17.20x | 80.68 | 26.51 |
| B448 | HMX heads | 192.01 | 193.45 | 10.41 | 18.45x | 103.88 | 33.16 |
| B512 | HMX heads | 257.87 | 260.27 | 14.53 | 17.75x | 142.04 | 43.76 |
| B640 | HMX heads | 398.05 | 403.91 | 21.44 | 18.56x | 215.14 | 64.78 |

The last two columns sum separate HTP profile counters averaged over two submissions. Batch totals are excluded. The matrix subset includes fused matrix-add operations and is already included in the previous column. These numbers help size the work and cannot predict a rewritten backend's latency. At B512, removing every flash operation would still leave about 142 ms of profiled work against a 14.53 ms budget. Matrix kernels alone took about 44 ms. A useful next milestone would require signed integer matrix kernels and fewer layout, normalization and activation passes together. Keep this path for small kernel studies. Revisit integration only after a full device graph is competitive at matched output quality.

The fifth layout, **Bias + softmax**, explicitly adds the same half-precision positional prior after converting it to FP32, then normalizes flat 64-key rows. This sidesteps the rejected masked operator. The upstream planner accepted all ten grids. A three-call CPU diagnostic was slower on every grid than HMX heads layout on the same CPU, and B384 peaked at 0.01000047 difference, just outside the experimental gate. Signed device discovery was denied in the test environment. This layout has no new device timing. Use the unattended desktop sweep above to measure it. The status view now uses confirmation timings and shows the gap to QNN.

### Signed device profile at 512x288

The desktop profile changed the priority from memory traffic alone to attention. Each counter here is the mean over two separately profiled submissions. The median column came from ten unprofiled runs.

| Preset | Internal FP16 lowering | Median ms | FlashAttention ms | Share of summed op time | Output check |
| --- | --- | ---: | ---: | ---: | --- |
| A | Off | 418.30 | 209.13 | 50.6% | Baseline |
| A | On | unavailable | unavailable | unavailable | Nonfinite output |
| B | Off | 264.24 | 125.54 | 47.8% | Baseline |
| B | On | 224.06 | 122.60 | 55.3% | Peak change 0.04078 |

The signed device selected `hmx-f16-seq` for every flash operation in all three successful profiles. Lowering reduced B's GELU time from 29.19 to 5.01 ms but left attention largely unchanged. It failed the candidate gate on both presets, so the unattended suite leaves it disabled.

## Run on the Snapdragon desktop

The ten local exported models and matched references are ready. Run from the project directory in desktop PowerShell.

```powershell
.\HexEn.ps1 --gguf --full --runs 25
```

The default selects only the signed GenieX HTP backend. It checks DLL hashes, device identity, graph extent, node support and output shape. It stops on denied driver access. A JSON report under `results/geniex/compare_hexagon_*.json` records per-grid resident latency, saved QNN timing, their ratio and feature differences. A ratio above 1 means GGML took less time. Compare feature quality before considering any performance advantage. Use `--preset b --width 384` to isolate one grid.

For a new machine, install the [GenieX dependencies](GENIEX_GGML.md) and the stock QNN bundles first. The following explicit offline preparation runs QNN once per grid to capture matching outputs and reads the existing bench.json for historical timings. Without `--frame` it uses a seeded reset-lane stress image. Use a local 2880×1800 BGRA frame to check a specific scene. Preparing again refreshes fixtures. A changed model requires preserving the previous export first.

```powershell
.\HexEn.ps1 --gguf --full --prepare
.\HexEn.ps1 --gguf --full --diagnostic plan
.\HexEn.ps1 --gguf --full --diagnostic cpu --runs 12
.\.venv\Scripts\python.exe -B -m scripts.check_gguf_full --width 320 --rounded
```

The reference script uses the last local CPU diagnostic outputs for the selected width. Rerun that diagnostic after changing a fixture. Generated GGUF models, input features and outputs stay private. The signed inference process has no QNN runtime dependency. The newer upstream scheduler is an explicit simulation.

## Results on Snapdragon X2 Elite Extreme

The desktop sweep completed 25 timed resident graph calls per grid on signed GenieX 0.13.0 HTP0. Every graph passed operator checks with no CPU fallback. Model and input hashes match the CPU diagnostics. These results supersede the initial driver-access failure. Hardware profiles require desktop driver access. The signed 512x288 profile above was captured from desktop PowerShell.

| Grid | Preset | GGML HTP median / p95 ms | GGML / QNN median | Planned outputs MiB, baseline / lowered |
| --- | --- | ---: | ---: | ---: |
| 320x192 | A | 184.506 / 185.205 | 9.01x | 1397.9 / 748.1 |
| 320x192 | B | 113.994 / 114.646 | 18.13x | 827.3 / 440.8 |
| 384x224 | A | 246.609 / 247.691 | 8.70x | 1913.2 / 1022.3 |
| 384x224 | B | 153.807 / 154.379 | 17.70x | 1140.7 / 607.1 |
| 448x256 | A | 318.426 / 319.314 | 9.21x | 2520.4 / 1344.5 |
| 448x256 | B | 200.104 / 200.877 | 19.23x | 1511.7 / 803.6 |
| 512x288 | A | 416.039 / 418.997 | 7.94x | 3310.0 / 1764.5 |
| 512x288 | B | 264.219 / 265.887 | 18.18x | 1976.3 / 1050.2 |
| 640x360 | A | 630.528 / 631.501 | 5.13x | 5128.1 / 2730.0 |
| 640x360 | B | 404.879 / 406.671 | 18.88x | 3083.7 / 1637.3 |

GGUF loading, graph setup, parameter upload, input upload and readback are outside the timer. The current benchmark requests FP16 HMX matmul and attention but disables automatic lowering of intermediate FP32 tensors. The converter expands calibrated W4/W8 matrices to FP16. By comparison, the QNN graphs use integer weights and U16 activations on A or mixed U8/U16 on B.

The final column sums logical tensor output sizes across operations on the separate upstream planner. This counts reused buffers repeatedly and includes aliases. It measures neither external traffic nor peak allocation. Across ten runs the ratio of measured time to planned output size is 123 to 138 microseconds per MiB. This suggests testing intermediate precision and the extra layout passes first. Arithmetic work also scales with image area. Device profiling is needed to attribute time to individual kernels.

To compare the default against automatic internal FP16 lowering, run the command below from desktop PowerShell. It runs ordinary timing with logs disabled, compares the two outputs, and performs a separate profiling run per configuration. A profile sums per-operation device counters across two submissions, excluding overlapping OPBATCH totals. An empty profile means the signed build did not emit usable counters. Check the RGB feature and temporal differences before using any lower precision mode. No setting is promoted automatically.

```powershell
.\HexEn.ps1 --gguf --full --width 512 --runs 10 --compare-lowering --profile
```

The hardware sweep also showed a temporal sigmoid mean absolute difference of 0.5692 versus QNN on B384 and an RGB feature RMSE of 0.05409 on A448. The earlier CPU replay alone cannot validate HTP fidelity.

### Earlier CPU diagnostic

Existing QNN times are from the installed stock bundles' bench.json, collected over 12 runs for A and 50 for B. GGML times measure the signed GenieX 0.13.0 **CPU** backend on four Oryon threads over 12 timed calls after one warm-up. The CPU runs overlapped a separate Preset A compilation. The numbers exclude initialization, host transfers, capture and composition. With only 12 samples the GGML p95 is the slowest observed call. The QNN and GGML latency columns measure different processors and runs.

| Grid | Preset | QNN NPU median / p95 ms | GGML CPU median / p95 ms | Planned ops | GGML intermediate MiB |
| --- | --- | ---: | ---: | ---: | ---: |
| 320×192 | A | 20.484 / 20.581 | 308.391 / 309.623 | 1414 | 52.50 |
| 320×192 | B | 6.289 / 6.360 | 175.377 / 179.798 | 618 | 52.50 |
| 384×224 | A | 28.340 / 28.466 | 406.780 / 420.171 | 1421 | 73.50 |
| 384×224 | B | 8.691 / 8.805 | 229.032 / 233.956 | 622 | 73.50 |
| 448×256 | A | 34.577 / 34.653 | 533.004 / 557.270 | 1426 | 98.00 |
| 448×256 | B | 10.408 / 10.574 | 310.883 / 327.246 | 625 | 98.00 |
| 512×288 | A | 52.399 / 52.545 | 742.271 / 765.867 | 1441 | 126.00 |
| 512×288 | B | 14.530 / 14.699 | 420.062 / 435.855 | 631 | 126.00 |
| 640×360 | A | 122.798 / 123.745 | 1139.784 / 1148.389 | 1450 | 196.88 |
| 640×360 | B | 21.442 / 21.748 | 650.927 / 655.356 | 635 | 196.88 |

## Feature checks

For each grid, the conversion used that grid's own calibrated parameters. Both numerical backends received the same local reset-frame features, dequantized at the GGML boundary. The separate NumPy reference executes the original graph.json operator list with FP16-rounded weights, float activations and explicit attention. It does not use the GGML window maps. QNN uses quantized activations and its compiled kernels. The table reports differences from the independent float calculation and from a fresh QNN output. RGB denotes the three residual channels before host scaling and clipping. The temporal metric applies sigmoid to the fourth channel before comparing it, without motion gates or temporal feedback.

| Grid | Preset | GGML vs float RMSE | GGML vs float peak | GGML vs QNN RGB RMSE | GGML vs QNN temporal MAE |
| --- | --- | ---: | ---: | ---: | ---: |
| 320×192 | A | 0.000403 | 0.004421 | 0.026066 | 0.159539 |
| 320×192 | B | 0.000447 | 0.004251 | 0.022429 | 0.004337 |
| 384×224 | A | 0.000669 | 0.004507 | 0.055375 | 0.055220 |
| 384×224 | B | 0.002892 | 0.012669 | 0.016140 | 0.574967 |
| 448×256 | A | 0.000261 | 0.002398 | 0.007071 | 0.000857 |
| 448×256 | B | 0.001112 | 0.007602 | 0.020498 | 0.004271 |
| 512×288 | A | 0.000661 | 0.005273 | 0.025884 | 0.158506 |
| 512×288 | B | 0.001022 | 0.009976 | 0.015174 | 0.011361 |
| 640×360 | A | 0.000601 | 0.005003 | 0.024083 | 0.140418 |
| 640×360 | B | 0.000603 | 0.007441 | 0.014787 | 0.010970 |

GGML CPU outputs were bit-identical across two runs of all ten grids. B384 exceeded the earlier block-level 0.01 peak-error smoke limit against the float replay. The QNN comparison exposed larger differences, especially B384 temporal control and A384 RGB residuals. Neither matching a float replay nor a single reset frame establishes visual or temporal equivalence. Keep this path experimental while investigating the device differences and comparing multi-frame outputs. Next isolate the earliest diverging stage on the two 384 grids.

## Implementation notes

- The exporter folds zero-bias pointwise projections into output-major FP16 matrices and preserves grouped projections as eight smaller matrix products. The model stores packed positional masks and per-grid integer maps. It does not recover information lost when the source weights were quantized.
- All spatial transforms, normalization, pooling, nearest-neighbor upsampling, FFNs and attention remain in one graph with a lifetime-aware buffer allocator. FlashAttention processes all heads and batches on the window dimension. Weights are loaded from the local GGUF once per process. Timed calls reuse resident buffers.
- Ten GGUF files total about 2.70 GB. Direct loading avoids writing another copy during a sweep. The buffer column reports the CPU graph allocator's scratch buffer, excluding persistent weights, host data and device-private storage.
