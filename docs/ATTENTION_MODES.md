# Global attention options and Swin profiling

Choose an attention mode when investigating model behavior. To compare display paths, keep attention fixed and follow the [presentation tests](R13_DISPLAY_LAB.md).

## In games

Use one command from the HexEn root. The launcher respects an existing DSP path and otherwise prefers a matched QAIRT V81 SDK when available. Force `--system-htp` for the system runtime or `--sdk-htp` for the SDK. The Sync deadline and the opt-in temporal filter work independently of attention.

```powershell
.\HexEn.ps1 --sdk-htp --sync --threads 8 --attention narrow --preset 1x_384
.\HexEn.ps1 --sdk-htp --sync --threads 8 --attention clipped --preset 1x_384
.\HexEn.ps1 --sdk-htp --sync --threads 8 --attention stock --preset 1x_384
```

Add `--model unified_preseta` for Preset A. Add `--temporal-reprojection` to align previous edits during confident camera pans. The **Insert** panel lists available variants by family, such as **B Narrow** and **A Clip**. Switching families loads another context and may pause the overlay. Changing resolution within the selected context uses the usual graph switch.

The launcher's explicit `--attention` selection takes precedence over saved game model and preset choices for that run. Omitting it restores the usual launch behavior. Unsupported presets fail before starting a game overlay. The local comparison bundles cover `1x_320`, `1x_384`, `2x_320`, `2x_320_384` and `2x_384`. The original ladders remain available.

| Mode | What changes inside each of the eight global blocks |
| --- | --- |
| `stock` | Uses the original calibrated score range and Softmax. |
| `clipped` | Adds ReluMinMax at ±3 immediately before Softmax, retaining the original quantizer. |
| `narrow` | Changes the score MatMul output scale to 3 divided by the midpoint code. The negative endpoint is −3 and the positive endpoint is one step below +3. No extra graph nodes. |

Only global attention changes. Swin retains per-head batch 1, the learned prior and temperature, and the original quantizers. The options preserve the B U8 and A U16 global activation policies. Both options approximate a saturation effect from the reference implementation. Neither reproduces every rounding or normalization step. The stock algebraic parity checks apply to the original FP32 exporter. Optional QNN arithmetic changes happen after export.

## Building variants

Portable distributions contain no compiled models. If you already have a stock unified bundle with exported graphs and CPU weights, compile without re-extracting a DLL. These commands write sibling bundles under `models`. Keep the existing stock bundle.

```powershell
.\.venv\Scripts\python.exe -m scripts.attention_modes --sdk-htp --attention narrow --resolutions 320,384
.\.venv\Scripts\python.exe -m scripts.attention_modes --sdk-htp --attention clipped --model unified_preseta --resolutions 320,384
```

Omit `--resolutions` to compile the source ladder in full. Use `--bundle` for a custom source. If the destination already exists, choose a fresh `--output` directory and launch it via `--config` with the matching `--attention` setting. Tiled references require their full set of graphs. The converter and onboarding commands also accept `--attention` for new builds.

```powershell
.\HexEn.ps1 --onboard --preset both --attention narrow --no-launch
```

## Reference fidelity

The local Preset B study used 20 frame-derived inputs from four scenes, common reset features, and the SDK HTP runtime. For each input we compared all 31 blocks against the CPU numerical reference using the same local stage data. PSNR measures the RGB proxy after the shared reset epilogue, before upsampling or temporal blending. Higher is closer. The frame counts below compare each mode with stock. Repeated frames from the same scene limit generalization.

| Preset B | Stock PSNR | Clipped PSNR | Narrow PSNR | Frames closer to reference, clipped / narrow |
| --- | ---: | ---: | ---: | ---: |
| 320 | 43.32 dB | 45.34 dB | 45.22 dB | 17 / 18 of 20 |
| 384 | 45.61 dB | 46.69 dB | 46.70 dB | 19 / 18 of 20 |

For the first game trial, try **narrow at B 384**. It added no graph operators and limited the worst observed drop to 0.30 dB at 384 and 0.24 dB at 320. Clipped had the higher mean at 320, with worst drops of 0.43 dB at 320 and 0.67 dB at 384. Stock remains the default.

The Preset A follow-up ran the same 20 inputs through the local CPU reference with the A topology, including the 512-channel split FFNs and eight global attention blocks. Both variants beat stock on 15 of 20 frames at each resolution. These figures compare the two-resolution arithmetic trials to the installed stock model. They do not establish visual superiority in motion.

| Preset A | Stock PSNR | Clipped PSNR | Narrow PSNR | Largest narrow loss on one frame |
| --- | ---: | ---: | ---: | ---: |
| 320 | 38.67 dB | 39.43 dB | 39.43 dB | 0.68 dB |
| 384 | 38.79 dB | 39.29 dB | 39.29 dB | 1.82 dB |

Keep stock as the default. Narrow is worth trying on A, especially at 320. Inspect the worst cases before changing the default. Reproduce with the matching local stage data and BGRA list.

```powershell
.\.venv\Scripts\python.exe -m scripts.check_attention_fidelity --preset preset-a --resolution 320 --frames-list results/npu_main/unique.txt --sdk-htp
```

See the [attention arithmetic study](ATTENTION_AND_TEMPORAL.md) for the separate sampled weight errors and temporal tests.

## Full model execution

Median / p95 in milliseconds, measured by graph on the X2 Elite Extreme. Each cell is the median of six rounds with rotated, reversed order. All arms used a 1,000 µs fixed RPC poll, zero-copy ION and confirmed fixed power votes. Stock came from its installed ladder and each comparison bundle contained two graphs. Context loading and CPU rendering are excluded. Other offline CPU work was running. Small differences can be noise.

| Graph | Installed stock | Clipped | Narrow |
| --- | ---: | ---: | ---: |
| B 320 | 6.354 / 6.563 | 6.330 / 6.449 | 6.314 / 6.450 |
| B 384 | 8.723 / 8.869 | 8.746 / 8.931 | 8.679 / 8.875 |
| A 320 | 23.392 / 23.528 | 20.887 / 21.033 | 20.826 / 20.986 |
| A 384 | 32.352 / 32.637 | 28.745 / 28.978 | 28.995 / 29.207 |

B used 80 executions per graph per round and A used 45. The 90 headless renders exercised all five available 1× and 2× combinations across both families, each mode and three local frames. The A comparison includes the effect of recompiling an older source ladder. See the A 320 stock control below before attributing any change to the arithmetic.

The Windows NPU and SoC counters were unavailable, so there is no measured energy saving. The overlay feature test passed the other eight checks, including preservation of saved profiles. Live desktop capture was unavailable in this session.

## Swin QK and memory

The new profiler checks the first full-resolution encoder block on four synthetic probes and the same 20 frame-derived inputs. Each measured layout had to match all 24 reference outputs byte for byte. The score and value MatMuls retain a single batch per head. A direct transposed K layout, packing once before QKV projection and several strip sizes are available for experiments.

| Encoder block | Control median | Candidate median | Result |
| --- | ---: | ---: | --- |
| B 384 | 1.758 ms | 1.760 ms | Five window rows instead of four |
| B 384 | 1.758 ms | 1.800 ms | Strip-local Q/K normalization |
| A 512 | 5.889 ms | 5.834 ms | Strip-local Q/K normalization |
| A 512 | 5.889 ms | 5.870 ms | Strip-local projection and delayed V |

`stripe_late` slices the common input once per strip, runs the pointwise Q/K projections and normalization locally, then projects V after Softmax. This shortens the lifetime of projected tensors. The logical peak counts live activation bytes in graph order from projection through concatenation. The HTP allocator can reorder operators and alias views. Neither the logical peak nor the compiled spill buffer measures DRAM traffic.

| Whole graph | Logical attention peak, MiB | HTP spill buffer, MiB | Median / p95, ms |
| --- | ---: | ---: | ---: |
| B 384 freshly compiled stock | 11.625 | 5.00 | 8.785 / 9.401 |
| B 384 delayed V | 11.250 | 5.00 | 8.792 / 9.843 |
| B 384 strip-local projection and delayed V | 6.375 | 5.00 | 8.849 / 10.192 |
| A 320 installed stock | 18.750 | 4.06 | 23.522 / 23.777 |
| A 320 strip-local projection and delayed V | 11.250 | 10.94 | 20.936 / 21.134 |

The B test used six alternating rounds of 120 executions each. A used six rounds of 70. All three candidate graphs matched their respective controls on all 24 U16 output tensors. Cutting the B logical peak by 45% did not change the spill allocation or improve the whole model. For A, the older stock control makes this an incomplete attribution test.

In a separate six-round comparison at A 320 using 70 iterations per arm, the original model measured **23.612 ms**, an unchanged freshly compiled single-graph control **20.929 ms** and narrow **20.903 ms**. All 24 stock rebuild outputs were byte-identical to the original. The new stock build also had a 10.94 MiB spill allocation. The 11.4% difference is associated with the rebuilt context. These tests cannot isolate the compiler version, graph grouping or another build detail as the cause. The strip-local schedule adds no demonstrated benefit over that fresh control.

On the development machine, try the verified unchanged-arithmetic control with

```powershell
.\HexEn.ps1 --config .\results\attention\a320\rebuilt --sdk-htp --sync --threads 8 --attention stock --preset 1x_320
```

This separate bundle supports `1x_320` and `2x_320`. It leaves the original Preset A ladder intact.

To compile a fresh control independently of the installed bundle, choose a new output path and run

```powershell
.\.venv\Scripts\python.exe -m scripts.attention_modes --model unified_preseta --attention stock --resolutions 320 --sdk-htp --output results/attention/stock_comparison
```

The gaming configurations retain the original Swin schedule. The profiler only changes temporary graphs. To rerun the measurements, run the commands separately with no other active NPU workloads. Omitting `--runs` lengthens runs when hardware energy rails are available. Missing or undersampled rail estimates are reported as null.

```powershell
.\.venv\Scripts\python.exe -m scripts.profile_swin_qk --sdk-htp --target b384 --modes rows5 rows6 rows7 rows8 local_norm --rounds 6
.\.venv\Scripts\python.exe -m scripts.profile_swin_qk --sdk-htp --target a512 --modes stripe_late local_norm rows5 --rounds 6
.\.venv\Scripts\python.exe -m scripts.profile_swin_qk --sdk-htp --target b384 --whole-graph --modes stripe_late late_v --rounds 6
.\.venv\Scripts\python.exe -m scripts.profile_swin_qk --sdk-htp --target a320 --installed-control --modes stripe_late --rounds 6
```

Add `--frames-list results/npu_main/unique.txt` on the development machine for the 20 local inputs. The separate RGB reference test needs matching local extracted Preset B stages and all three compiled bundles.

```powershell
.\.venv\Scripts\python.exe -m scripts.check_attention_fidelity --sdk-htp --frames-list results/npu_main/unique.txt --resolution 384
```

The tools keep aggregate metrics under `results/attention` and remove temporary input and output tensors after execution.
