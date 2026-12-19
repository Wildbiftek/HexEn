# Dragonfly Hardware Insights Tested on Signed Hexagon V81

This notebook follows a scheduling idea from source inspection through signed-device checks. The [compiler profile guide](V81_COMPILER_PROFILE.md) explains how to collect equivalent evidence.

This study tests ideas from [Modular Dragonfly](https://github.com/modular/modular/tree/83f101993c9021071d216868cc06976faa6a1bdd/plugins/dragonfly) against HexEn on Snapdragon X2 Elite Extreme. Section 1 corrects the original trace labels. Sections 2–5 record the r10 campaigns. Sections 6–8 cover the December 17 follow-up, including the source audit, new signed-device trials and player memory measurements.

The device results are from signed Windows QNN HTP. The source review used Dragonfly's Mojo code as a guide to experiments. The tests kept the installed bundles and converter defaults unchanged. All contexts, traces, lifted inputs and frame outputs belong in the private local results tree.

## Reproducible Commands

```powershell
$py = ".\.venv\Scripts\python.exe"

# 1. Capture signed QHAS Schema 1 Optraces on isolated Preset B controls
& $py -m scripts.v81_profile b512-o3 b640-o3 --optrace --jobs 2

# 2. Score any exported graph and inspect local WSL/Mojo toolchain availability
& $py -m scripts.dragonfly_v81 --probe-mojo --graph models/dlss5_presetb_unified/graphs/g_512

# 3. Paired signed-V81 challenger campaigns (4 alternating rounds, 24 calls, real validation inputs)
& $py -m scripts.dragonfly_study --campaign b512 --calls 24 --rounds 4 --jobs 3 --optrace kt_notrans4d kt_notrans5d conv_hoist
& $py -m scripts.dragonfly_study --campaign b640 --modes ffn_both24 ffn_col conv_hoist wave_strips kt_notrans4d --calls 24 --rounds 4 --jobs 3
& $py -m scripts.dragonfly_study --campaign a448 --modes kt_notrans4d --calls 24 --rounds 4 --jobs 2 --optrace kt_notrans4d

# 4. Heterogeneous per-stage O=3 boundary + O=2 interior partitioned A640 tournament
& $py -m scripts.dragonfly_study --campaign a640_o3edges --calls 20 --rounds 4 --jobs 2

# 5. Calibrate analytical ranker vs spill and detailed work cycles
& $py -m scripts.dragonfly_study --campaign ranker
```

## 1. Eight-Graph Signed QHAS Schema 1 Optrace Audit

`scripts/v81_trace.py` now decomposes `q::ForceFormat_Crouton`, `q::ForceFormat_Flat`, and `q::Transpose*` by attention role (`k_pack + qk_matmul` vs `v_pack + pv_matmul`), computes work-weighted 8-HVX wave efficiency and a grouped width heuristic, and reports mutually exclusive `HVX_only`, `HMX_only`, `HVX+HMX` overlap, `DMA_only`, and `idle` timeline shares.

| Grid & Level | Timeline Mcycles | HVX Mean | HVX Only | HVX+HMX Overlap | DMA Only | Wave Eff. | Grouped width proxy | `Q·K^T` Layout Tax | `P·V` Layout Tax | Spill MiB |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| `A448` (`O=3`, U16) | 73.95 | 82.01% | 79.16% | 17.68% | 0.66% | 92.29% | 40.94% | **5.51%** | **0.69%** | 7.94 |
| `A512` (`O=3`, U16) | 100.53 | 81.20% | 78.24% | 19.05% | 0.62% | 90.52% | **9.14%** | **5.85%** | **0.50%** | 14.50 |
| `A544×312` (`O=2`, U16) | 168.77 | 56.84% | 67.32% | 10.79% | 10.08% | 88.48% | 58.64% | 5.00% | 0.59% | 31.25 |
| `A544×320` (`O=2`, U16) | 206.11 | 45.05% | 81.94% | 9.63% | 1.19% | 89.77% | 53.39% | 4.67% | 0.69% | 22.25 |
| `A544×328` `inner10` (`O=2`, U16) | 206.16 | 47.90% | 81.11% | 10.17% | 0.99% | 89.09% | 58.90% | 5.26% | 0.68% | 18.94 |
| `A544×328` stock (`O=2`, U16) | 267.34 | 36.50% | 82.72% | 6.75% | 1.79% | 88.76% | 59.39% | 7.61% | 0.95% | 16.13 |
| `B512` (`O=3`, U8/U16) | 28.60 | 75.15% | 74.89% | 19.22% | 3.25% | 87.28% | **7.97%** | **9.71%** | **0.66%** | 13.56 |
| `B640` (`O=3`, U8/U16) | 44.04 | 75.77% | 74.77% | 20.38% | 2.23% | 90.34% | 38.79% | **9.02%** | **0.52%** | 28.31 |

### Reading the measurements

**Correction, December 17.** The original eight-way report reversed the 328-high labels. Matching compiled context SHA-256 digests to the profile receipts identifies stock as 267.34 Mcycles and `inner10` as 206.16 Mcycles. The latter agrees with the [decoder study](DECODER_STUDY.md). The two profiles use the same field and O2. The faster schedule reserves more spill memory.

* Layout shares sum dominant-path cycles attributed to format conversion and 2D transpose for each operand group. The O3 controls attribute 5.51–9.71% to K packing and QK, and 0.50–0.69% to V packing and PV. The traces expose flat conversion, transpose and Crouton conversion under QK. Attribution alone cannot prove continuous VTCM residence, a specific shuffle count or the speedup from removing an operation.
* The four O3 runs spend 74.77–79.16% of time with HVX active and HMX inactive. Vector work and scheduling deserve attention. Overlap, stalls within instructions and concurrent DMA limit the inference one can draw. The A544 runs also change shape and schedule, so the table cannot isolate the effect of O2.
* The original width column counts an entire source/implementation group if any qualifying record has a third dimension above eight and indivisible by 32. The per-record version below counts only qualifying HVX work cycles. Neither statistic measures physical row splits.

| Trace | Mean HVX workers during HMX | Mean outside HMX | All 8 during HMX | Individual width proxy |
|---|---:|---:|---:|---:|
| A448 | 5.89 | 6.73 | 46.91% | 40.89% |
| A512 | 5.92 | 6.65 | 45.89% | 9.14% |
| A544 × 312 | 3.06 | 4.94 | 24.61% | 56.04% |
| A544 × 320 | 2.49 | 3.81 | 9.27% | 50.75% |
| A544 × 328 inner10 | 2.55 | 4.08 | 10.41% | 54.68% |
| A544 × 328 stock | 1.35 | 3.14 | 2.19% | 55.10% |
| B512 | 5.78 | 6.08 | 43.26% | 7.96% |
| B640 | 5.77 | 6.15 | 43.04% | 38.62% |

`scripts.dragonfly_overlap` checks the decoded trace hashes and record counts, merges overlapping intervals on each worker and sweeps half-open intervals. Means include zero-worker time in each category. The all-eight percentage uses HMX-active time as its denominator. QHAS reports eight overlapping HVX intervals for 43–47% of HMX time on O3. These are scheduled intervals. Actual issue rates remain unknown. At A544 × 328, worker occupancy changed substantially while the individual width measure moved by only 0.42 percentage points.

## 2. Headline Winner: Heterogeneous `O=3` Boundary + `O=2` Interior on Partitioned `A640`

Monolithic `A640` (`640×360`, 71 blocks, `U16`) remains strictly excluded from `O=3`. However, partitioning `A640` into high-resolution boundary stages (`243–537` nodes each, well below the `2,500`-node safety cap) and keeping only the large `53`- or `61`-block interior stage (`part3`, `5,363–6,341` nodes) at `O=2` unlocks `O=3` scheduling on every high-resolution `C32`/`C64` block without touching monolithic `O=3` limits.

Paired tournament via `gap_chain.exe` (`4` alternating rounds × `20` timed calls after `10` warmups, `4` real `2880×1800` validation frames, zero-copy ION handoffs):

| `A640` Schedule | Stage `opt_level` | Compile s / Peak GiB | Median ms | p95 ms | vs Stock | vs `tune_sides` | Spill Sum MiB | Exact U16 | Decision |
|---|---|---:|---:|---:|---:|---:|---:|:---:|---|
| `stock` (monolith) | `O2` | 694.2 / 2.46 | 121.311 | 122.094 | +0.00% | -39.33% | 21.31 | Yes | Control |
| `tune_light_4600` (7-stage) | `O2×7` | 116.7 / 1.19 | 88.272 | 88.813 | +27.24% | -1.38% | **0.00** | Yes | Baseline |
| `tune_sides_4600` (5-stage) | `O2×5` | 121.2 / 1.68 | 87.068 | 87.751 | +28.23% | +0.00% | 9.75 | Yes | Baseline |
| `tune_sides_4600_o3edges` | `O3,O3,O3,O2,O3` | 278.3 / 1.65 | 80.258 | 81.044 | +33.84% | +7.82% | 9.75 | Yes | Diagnostic pass |
| **`tune_light_4600_o3edges`** | **`O3,O3,O3,O2,O3,O3,O3`** | **253.8 / 1.14** | **79.061** | **79.779** | **+34.83%** | **+9.20%** | **0.00** | **Yes** | **Retain candidate (diagnostic pass)** |

### Per-Stage Breakdown (`tune_light_4600` `O=2` -> `tune_light_4600_o3edges`)

- `part0` (`b00`, 243 nodes, `O2 -> O3`): `10.842 -> 9.308 ms` (`-14.1%`)
- `part1` (`b01–04`, 533 nodes, `O2 -> O3`): `12.606 -> 11.224 ms` (`-11.0%`)
- `part2` (`b05–08`, 439 nodes, `O2 -> O3`): `6.091 -> 5.168 ms` (`-15.2%`)
- `part3` (`b09–61`, 5,363 nodes, `O2 -> O2`): `27.038 -> 27.251 ms` (unchanged)
- `part4` (`b62–65`, 441 nodes, `O2 -> O3`): `6.189 -> 5.187 ms` (`-16.2%`)
- `part5` (`b66–69`, 537 nodes, `O2 -> O3`): `12.529 -> 11.058 ms` (`-11.7%`)
- `part6` (`b70`, 459 nodes, `O2 -> O3`): `12.870 -> 9.706 ms` (`-24.6%`)

Enabling `O=3` on the decoder boundary stages (`part4`/`part5`) flips the 7-stage vs 5-stage ranking: `tune_light_4600_o3edges` breaks the `80 ms` barrier at **`79.061 ms`**, wins `4/4` matched rounds over both `stock` (`+34.83%`, `-42.25 ms`) and `tune_sides_4600` (`+9.20%`, `-8.01 ms`), compiles `2.7×` faster than stock monolith in `1.14 GiB` peak RAM, and keeps total spill at **`0.00 MiB`**.

## 3. Single-Graph Paired Campaigns (`B512`, `B640`, `A448`)

Four alternating paired rounds × `24` timed calls (`10` warmups) against both the cached `stock` control and a freshly compiled `base` control (`0.06%–0.11%` A/A noise across all three targets). Every compiled challenger preserved `100%` raw `U16` parity (`exact = True`).

### `B512` (`512×288`, `O=3`)

| Arm | Median ms | p95 ms | Gain vs `base` | Wins | Spill MiB | Exact | Decision |
|---|---:|---:|---:|---:|---:|:---:|---|
| `stock` (`b512-o3`) | 13.448 | 13.759 | +0.08% | 3/4 | 13.56 | Yes | Retained control |
| `base` (fresh compile) | 13.458 | 13.675 | +0.00% | — | 13.56 | Yes | Matched control |
| `kt_notrans4d` | 13.425 | 13.661 | +0.25% | 3/4 | 13.56 | Yes | Reject (`< 1%`) |
| `ffn_col` (`col256`, 32 KiB stride) | 13.514 | 13.783 | -0.41% | 2/4 | 13.69 | Yes | Reject |
| `conv_hoist` (`b03` CSE + skip hoist) | 13.515 | 13.870 | -0.42% | 1/4 | 13.56 | Yes | Reject (redundant in `O=3`) |
| `ffn_both24` (horizontal 24-row bands) | 13.759 | 14.061 | -2.23% | 0/4 | 17.63 | Yes | Reject (more spill) |
| `wave_strips` (`8` wide strips `b00`/`b30`) | 14.265 | 14.513 | -5.99% | 0/4 | 13.75 | Yes | Reject (VTCM pressure) |
| `kt_notrans5d` (rank-5 `Transpose`) | 22.357 | 22.695 | -66.12% | 0/4 | 13.75 | Yes | Reject (5D fallback) |

### `B640` (`640×360`, `O=3`)

| Arm | Median ms | p95 ms | Gain vs `base` | Wins | Spill MiB | Exact | Decision |
|---|---:|---:|---:|---:|---:|:---:|---|
| `stock` (`b640-o3`) | 20.873 | 21.158 | +0.06% | 3/4 | 28.31 | Yes | Retained control |
| `base` (fresh compile) | 20.887 | 21.081 | +0.00% | — | 28.31 | Yes | Matched control |
| `conv_hoist` (`b03` CSE + skip hoist) | 20.867 | 21.156 | +0.10% | 2/4 | 28.31 | Yes | Reject (`< 1%`) |
| `ffn_col` (`col320`, 40 KiB stride) | 21.201 | 21.421 | -1.51% | 0/4 | 34.63 | Yes | Reject |
| `wave_strips` (`15` strips `b00`/`b30`) | 21.237 | 21.436 | -1.68% | 0/4 | **27.69** | Yes | Reject (`-0.62 MiB` spill, slower) |
| `ffn_both24` (horizontal 24-row bands) | 21.760 | 21.985 | -4.18% | 0/4 | 34.69 | Yes | Reject |

### `A448` (`448×256`, `O=3`)

| Arm | Median ms | p95 ms | Gain vs `base` | Wins | Spill MiB | Exact | Decision |
|---|---:|---:|---:|---:|---:|:---:|---|
| `stock` (`grid_whole_200004`) | 35.321 | 35.589 | -0.11% | 1/4 | 7.94 | Yes | Retained control |
| `base` (fresh compile) | 35.282 | 35.568 | +0.00% | — | 7.94 | Yes | Matched control |
| `kt_notrans4d` | 35.226 | 35.488 | +0.16% | 4/4 | 7.94 | Yes | Reject (`< 1%`) |

### What the first trials established

- At B512 ten logical row strides were 65,536 bytes. Column FFN tiling beat horizontal bands by 0.245 ms at B512 and 0.559 ms at B640. Neither beat a fresh control consistently. A stride warning cannot identify which DMA descriptor QNN emitted.
- B512 skip hoisting produced unchanged reported reads (115.29 MiB), writes (34.90 MiB) and spill (13.56 MiB). That is consistent with compiler reuse. The exact internal transformation is unknown.
- The rank-four pre-transpose left QK layout shares close to baseline at B512 (9.71% to 9.72%) and A448 (5.51% to 5.29%). The tested rank-five permutation at B512 raised transpose path share from 4.02% to 37.43%, writes from 34.90 to 68.52 MiB and latency from 13.46 to 22.36 ms. Keep the conservative lint guard for this family.
- B512's eight balanced outer strips lost 5.99%. Favor measured latency over divisibility by eight.

## 4. Analytical Ranker Calibration & Offline Mojo (`K0–K6`) Audit

- **Original offline ranker before the December 17 QK attribution fix** (`scripts/dragonfly_v81.py`, 21 exact single-graph trials across `B512`, `B640`, `A448`, and cross-grid Optrace controls)
  - Overall across all 21 trials: `dragonfly_score` achieved **`0.8136` Spearman / `82.4%` pairwise concordance** against clean median `ms`, compared to **`-0.0533` Spearman / `46.2%` concordance** for `spillFillBufferSize`.
  - Cross-grid (`A448`, `A512`, `B512`, `B640`): **`1.000` Spearman / `100%` concordance** (matching detailed `work_cycles`, whereas `spill` scored `0.000`).
  - Within a fixed grid (`B512` / `B640`, where `O=3` internal passes absorb small graph rewrites): static graph features alone cannot predict QNN HTP's internal `5D` fallback or hidden `O=3` canonicalizations (`0.135–0.395` Spearman), confirming that clean paired replay remains mandatory for promotion decisions.
- **Offline Mojo / WSL toolchain audit & `K0–K6` floor**:
  - `wsl.exe --status` confirmed WSL is **not installed** on this Windows 11 ARM64 host (`can_compile_dragonfly_mojo = false`); host OS features were left untouched.
  - The original eight-worker estimate for 256 windows gives 288 U16 and 98.25 U8 cycles per window. Packet costs, shuffle counts, perfect overlap and data residency are assumptions. The host checker verifies index order. There is no measured fused kernel speedup. The current model also reports sensitivity to reserving one worker-cycle per HMX cycle. The ranker continues charging QK layout work after explicit pre-transposition.

## 5. Production Defaults & Tooling Waved In (`r10 Slipstream`)

- **Converter & onboarding defaults (`scripts/convert_dlss5_weights.py`, `scripts/attention_modes.py`)**:
  - Unified stock Preset A conversions enable `--partition-a640` by default (`partition-tune_light_4600_o3edges`: `cuts = (0, 4, 8, 61, 65, 69)`, `half=4` / `middle=6` interior strips, `O=3` on boundary stages `< 2,500` nodes and `O=2` on the interior stage; pass `--no-partition-a640` for monolithic `O=2`).
  - `STOCK_SCHEDULES["a448"] = "e2d4"` enables the verified 2-row encoder / 4-row decoder outer Swin strip schedule on unified stock Preset A `448×256`.
- **Full 5-grid Preset A unified ladder silicon check (`teacher_v35_unified_bench.exe --bench-multi 20`, `zero_copy_ion=YES`, `610.9 MB` `context.bin`)**:
  - `g_320`: `20.690 ms` med (`20.828 ms` p95, `10.94 MB` spill)
  - `g_384`: `28.904 ms` med (`28.986 ms` p95, `5.50 MB` spill)
  - `g_448` (`e2d4`): **`35.291 ms`** med (`35.491 ms` p95, `7.94 MB` spill — down from `37.088 ms`)
  - `g_512` (`d4merge16`): `46.909 ms` med (`47.074 ms` p95, `14.50 MB` spill)
  - `g_640` (7-stage `O=3+O=2` `QnnPartition`): **`78.696 ms`** med (`79.177 ms` p95, **`0.000 MB` spill** — `-35.75%` vs `122.484 ms` monolithic)
  - `2x` chains: `g_320->g_384` `49.662 ms`, `g_384->g_384` `57.676 ms`, `g_384->g_512` `75.963 ms`, `g_512->g_512` `93.605 ms`, **`g_384->g_640` `107.681 ms`**, **`g_512->g_640` `126.225 ms`**.
  - End-to-end `universal_hexagon_overlay.exe --render-batch` parity across `1x_448`, `1x_640`, and `2x_384_640` matched the monolithic `a-full` control byte-for-byte on `2880×1800` BGRA output.
- **Benchmarking, linting, and handoff tooling**:
  - `native/teacher_v35_unified_bench.cpp` now natively binds `partition_graphs` via `native/qnn_partition.hpp` on zero-copy ION memory across `--bench-multi`, `bench_chains`, `--infer-graph`, and `--infer-all`.
  - `scripts/dragonfly_v81.py --lint <graph_or_bundle>` catches rank-5 `Transpose`, monolithic `A640 O=3`, `O=3 >= 8,000` nodes, `> 65,535 B` 2D-UDMA strides, duplicate `Convert`s, and unhoisted long skips before `graphFinalize`.
  - `scripts/gap_replay.py --control <label>` extends player-backed zero-copy ION paired replay to Preset B controls (`b512-o3`, `b640-o3`) as well as Preset A.
  - `scripts/handoff_report.py` emits a zero-personal-path Markdown/JSON diagnostic snapshot of Git state, runtime dependencies, local bundles, and verification commands.

## 6. Dragonfly source review, December 17, 2026

I reviewed 69 source, test, example and supporting files at [Modular revision `83f101993c90`](https://github.com/modular/modular/tree/83f101993c9021071d216868cc06976faa6a1bdd/plugins/dragonfly) and the history of six relevant paths. [Dragonfly](https://github.com/modular/modular/blob/83f101993c9021071d216868cc06976faa6a1bdd/plugins/dragonfly/README.md) is a MAX plugin for Qualcomm Cloud AI accelerators. Its code is a useful source of testable design choices. HexEn uses the Snapdragon Windows driver, QNN's compiler, quantized operators and signed runtime. No Mojo binaries or external kernels ran in these experiments.

### Worker scheduling and temporary storage

* [Target definitions](https://github.com/modular/modular/blob/83f101993c9021071d216868cc06976faa6a1bdd/plugins/dragonfly/qaic_plugin/mojo/qaic_std/target.mojo#L331-L341) and [kernel budgets](https://github.com/modular/modular/blob/83f101993c9021071d216868cc06976faa6a1bdd/plugins/dragonfly/max/kernels/src/builtin_kernels/qaic/utils.mojo#L129-L149) give AIC200 eight HVX workers, a budget of seven alongside active HMX and 16 MiB VTCM per NSP. AIC100 has 8 MiB. The [convolution fit test](https://github.com/modular/modular/blob/83f101993c9021071d216868cc06976faa6a1bdd/plugins/dragonfly/max/kernels/src/builtin_kernels/qaic/conv/conv_vtcm.mojo#L19-L27) itself uses 8 MiB minus 256 KiB. HexEn retains the measured configuration of eight QNN threads and an 8 MiB request. Section 1 checks what the Windows trace actually records.
* [Attention tile selection](https://github.com/modular/modular/blob/83f101993c9021071d216868cc06976faa6a1bdd/plugins/dragonfly/max/kernels/src/builtin_kernels/qaic/attention/mha.mojo#L63-L144) budgets aligned Q, raw and converted K/V storage, scores, probabilities, PV, FP32 accumulator and correction state together with reserve space. K/V may stream through a ring or stay resident. [Matmul allocation](https://github.com/modular/modular/blob/83f101993c9021071d216868cc06976faa6a1bdd/plugins/dragonfly/max/kernels/src/builtin_kernels/qaic/matmul/matmul_smem_alloc.mojo#L208-L230) can reuse A across N tiles. The transferable question is which buffers coexist and when each consumer finishes. Summing tensor sizes alone misses shared ownership and transient copies.
* [Pipeline slots](https://github.com/modular/modular/blob/83f101993c9021071d216868cc06976faa6a1bdd/plugins/dragonfly/max/kernels/src/builtin_kernels/qaic/pipeline.mojo#L13-L31) wait for consumer acknowledgements. [Split-barrier attention](https://github.com/modular/modular/blob/83f101993c9021071d216868cc06976faa6a1bdd/plugins/dragonfly/max/kernels/src/builtin_kernels/qaic/attention/_mha_per_tile_split_barrier.mojo#L116-L158) assigns conversion and output to one four-worker group and softmax and correction to another, with a narrower two-worker softmax setting. Separate pipes synchronize the groups. HexEn tried explicit graph boundaries and removing redundant host buffers. QNN owns its internal barriers.

### Operand order and precision

* The [layout definition](https://github.com/modular/modular/blob/83f101993c9021071d216868cc06976faa6a1bdd/plugins/dragonfly/max/kernels/src/builtin_kernels/qaic/tile/crouton_layout.mojo#L83-L168) and [offset tests](https://github.com/modular/modular/blob/83f101993c9021071d216868cc06976faa6a1bdd/plugins/dragonfly/max/kernels/test/qaic/test_tile_crouton_layout.mojo#L40) establish the spatial-major D32 atom. For row group `g = 4 / element_bytes`, element offset is `((row // g) * 32 + channel) * g + row % g`. Physical storage uses `[16,32,2]` for U16 and `[16,32,4]` for U8. Both take 2,048 bytes. The updated NumPy oracle checks packed transposition across every subtile. It cannot predict instruction timing.
* [K/V conversion](https://github.com/modular/modular/blob/83f101993c9021071d216868cc06976faa6a1bdd/plugins/dragonfly/max/kernels/src/builtin_kernels/qaic/attention/_kv_crouton.mojo#L57-L150) packs K in channel-major order and V in spatial-major order. [Generic converters](https://github.com/modular/modular/blob/83f101993c9021071d216868cc06976faa6a1bdd/plugins/dragonfly/max/kernels/src/builtin_kernels/qaic/tile/crouton_convert.mojo#L13-L38) distinguish contiguous, two-byte transpose and fallback cases. Masking a vector after a full load still requires readable tail bytes. The three graph experiments in section 7 change logical index order. They cannot force physical packing inside QNN.
* The [vision path](https://github.com/modular/modular/blob/83f101993c9021071d216868cc06976faa6a1bdd/plugins/dragonfly/max/kernels/src/builtin_kernels/qaic/attention/mha_ragged_no_cache.mojo#L100-L143) uses per-image offsets and noncausal attention. [Online softmax](https://github.com/modular/modular/blob/83f101993c9021071d216868cc06976faa6a1bdd/plugins/dragonfly/max/kernels/src/builtin_kernels/qaic/attention/online_softmax.mojo#L150-L246) tracks reductions and correction state with explicit precision choices. [RMS normalization](https://github.com/modular/modular/blob/83f101993c9021071d216868cc06976faa6a1bdd/plugins/dragonfly/max/kernels/src/builtin_kernels/qaic/rms_norm.mojo#L179) also preserves intermediate rounding. HexEn needs calibrated Q/K L2 normalization, relative position bias, and the original U8/U16 boundaries in every 8 × 8 Swin window. None of these trials changes those operations.
* [HMX packet selection](https://github.com/modular/modular/blob/83f101993c9021071d216868cc06976faa6a1bdd/plugins/dragonfly/qaic_plugin/mojo/qaic_std/hmx.mojo#L557-L617) specializes an FP path at aligned depths of 64 or more. QK reduces over 32 channels and PV over 64. The model can distinguish these depths without assuming identical packet timings for quantized QNN.
* [DMA checks](https://github.com/modular/modular/blob/83f101993c9021071d216868cc06976faa6a1bdd/plugins/dragonfly/qaic_plugin/mojo/qaic_std/dma.mojo#L110-L122) include byte width, height and both pitches. [Fallback handling](https://github.com/modular/modular/blob/83f101993c9021071d216868cc06976faa6a1bdd/plugins/dragonfly/qaic_plugin/mojo/qaic_std/dma.mojo#L348-L390) can issue linear transfers. The [conversion benchmark](https://github.com/modular/modular/blob/83f101993c9021071d216868cc06976faa6a1bdd/plugins/dragonfly/max/kernels/benchmarks/qaic/tile/bench_crouton_convert.mojo#L15) starts with data in VTCM. The [prefill profiler](https://github.com/modular/modular/blob/83f101993c9021071d216868cc06976faa6a1bdd/plugins/dragonfly/max/kernels/benchmarks/qaic/fa/bench_fa_prefill_hmx_profile.mojo#L501) measures much larger heads. Use player-backed A/B measurements for HexEn.

## 7. Signed QNN follow-up

Each isolated comparison used four real player-lifted inputs, 10 warmups and 32 timed calls per arm over six rotating rounds. Tables give medians of round medians and of round p95s. All raw U16 hashes matched. Spill is compiler-reserved capacity, separate from registered cross-graph ION storage, working set and actual DRAM transfers.

### Direct K packing at B512

| Graph | Sites | Median ms | p95 ms | Spill MiB |
|---|---:|---:|---:|---:|
| Retained | — | 13.812 | 14.151 | 13.56 |
| Fresh control | — | 13.757 | 14.081 | 13.56 |
| Inner swap first | 163 | 19.596 | 19.982 | 13.44 |
| Rotate first | 163 | 20.471 | 20.979 | 13.69 |
| One outer window row | 73 | 15.964 | 16.381 | 13.38 |

`scripts.dragonfly_keys` factors the five-axis permutation into two rank-four permutations, or one for single-row outer strips. All three layouts lost 16–49% against the fresh compile. Leave direct K packing out of the converter. Reducing the number of graph transposes or the reserved spill alone is insufficient.

### Shortcut lifetime and boundaries

The B640 control attributed 6.19 of 44.04 million dominant-path cycles to spill and fill implementations. About 3.21 million belonged to b30, 1.77 million to b00 and 0.63 million to m30. This suggested isolating the large end blocks. All stages keep the existing O3, DLBC, normalizations, skip scales, depth and weights.

* **Exit** splits after b29. The producer exports both the long b00 U16 skip and the b29 U8 activation.
* **Wide** splits after b00 and b29. Pooling and the final skip conversion both consume one registered b00 buffer. At B640 the three stages contain 455, 3,926 and 461 nodes. Their logical consumer inputs total 29.88 MiB of internal edges, backed by 15.82 MiB of unique ION allocations.
* **Compact** moves the existing conversion next to the pool before the first boundary. The intermediate stage receives the pooled value. The final stage gets the narrower U8 skip and b29. This saves edge capacity but can hurt the compiled schedule.

| Grid | Schedule | Median ms | p95 ms | Spill MiB | Internal ION MiB |
|---|---|---:|---:|---:|---:|
| B512 | Retained | 13.686 | 13.967 | 13.56 | 0 |
| B512 | Fresh | 13.790 | 14.133 | 13.56 | 0 |
| B512 | Exit | 13.589 | 14.034 | 5.13 | 10.13 |
| B512 | Wide | 13.930 | 14.455 | 0 | 10.13 |
| B512 | Compact | 13.864 | 14.095 | 0 | 7.88 |
| B640 | Retained | 21.182 | 21.516 | 28.31 | 0 |
| B640 | Fresh | 21.182 | 21.502 | 28.31 | 0 |
| B640 | Exit | 20.606 | 20.962 | 25.38 | 15.82 |
| B640 | **Wide** | **20.523** | **20.925** | **4.56** | 15.82 |
| B640 | Compact | 21.976 | 22.551 | 45.25 | 12.30 |

B512 exit beat the fresh build by 1.46%, but only beat the retained control by 0.70% and raised its p95. Both zero-spill variants lost. Keep B512 unchanged. At B640, wide won all six rounds, cutting isolated time by 3.11% and spill capacity by 83.9%. The 23.75 MiB spill reduction comes with 15.82 MiB of registered storage. Actual device traffic and energy savings remain unmeasured.

### Full B640 ladder decision

**Keep stock as the default.** The private ladder compiled seven physical graphs in 644 s for five logical grids and twelve presets. It retained original graph options, external shapes, calibration, weights and preset mappings. Only `g_640` changes. The player and benchmark recognize the explicit `partition-b640-wide` schedule and require a registered ION chain. Its only U8 intermediate is `b29_end` at 1 × 180 × 320 × 32.

Six alternating 32-call rounds on the completed ladder cut median raw B640 time from 21.549 to 21.065 ms (2.25%, six wins). The median of round p95s rose from 21.892 to 21.982 ms. The existing acceptance rule requires at least 1% improvement, at least three quarters of paired wins, equal or lower p95, no increase in reserved spill, and exact outputs. Each affected preset must also clear its playback checks.

All 72 history comparisons matched byte for byte, covering reset, fixed and evolving history at all five widths plus held-out B640 scenes. The ordinary ARM64 player matched 48 validation and 12 held-out full-resolution BGRA SHA-256 comparisons. Timed playback matched all 1,536 output checksum pairs, including warmups, across all twelve presets. Each arm used four rounds with eight warmups and 24 timed frames per preset. Here are the three affected modes. Processing includes the player loop measured by the offline renderer.

| Mode | QNN median ms, stock → trial | Reduction | Wins | QNN p95 ms, stock → trial | Processing median ms, stock → trial | Decision |
|---|---:|---:|---:|---:|---:|---|
| 1× 640 | 21.527 → 21.245 | 1.31% | 4/4 | 22.052 → 22.146 | 24.622 → 24.134 | Higher QNN p95 |
| 2× 384 → 640 | 30.703 → 30.165 | 1.75% | 4/4 | 31.357 → 30.588 | 34.654 → 33.797 | Pass |
| 2× 512 → 640 | 35.583 → 35.393 | 0.53% | 4/4 | 36.459 → 36.416 | 39.918 → 39.420 | Below 1% |

The QNN timing gate is deliberately unchanged. All three modes improved median processing time. Neither this replay nor the isolated timings establish a live game FPS, capture latency or battery benefit.

A separate follow-up used ten paired rounds of 128 timed calls per arm, retaining all samples. The trial won 10/10 and matched every raw output. Median time fell from 21.551 to 21.021 ms (2.46%) and p95 fell from 21.964 to 21.636 ms. This reversal indicates sensitivity to run conditions or sample size. The separate diagnostic preserves the first result and leaves the full playback decision unchanged.

## 8. Player buffer lifetime

The unified inference worker uses slot zero for every grid. Async composition reads a published copy of the effect and temporal conditioning owns a separate history. The old player held a second full workspace per graph, an unused RGB neural vector in both slots and fallback arrays for buffers already registered with ION.

The updated engine owns one workspace for unified graphs and allocates the client input and output independently when registration is missing. Legacy inference retains two slots. The weight-free ARM64 test covers all four registration combinations and the two legacy slots.

Across either installed five-grid ladder, the 640,000 grid pixels account for 29.30 MiB of removed RGB scratch and the 640,000 field pixels for 87.89 MiB of removed input/output fallback storage with full registration. The total predicted reduction is **117.19 MiB**. The player keeps its registered ION buffers.

The storage test launches the previous and current native player in A/B/B/A order for each installed family. Per launch it renders all 12 modes on two distinct 2880 × 1800 frames, with neural history disabled and with T4 at 25%. The post-processing temporal value stays at 0.30. The script samples Windows private usage and working set about every 10 ms between the first and last output files. Results below use the median of per-launch medians. These are process samples during rendering, distinct from peak usage and compiler spill.

| Family | Private MiB, old → current | Private saving MiB | Working set MiB, old → current | Matched renders |
|---|---:|---:|---:|---:|
| A | 230.64 → 111.95 | 118.69 | 966.05 → 847.54 | 192/192 |
| B | 226.33 → 109.47 | 116.86 | 662.92 → 545.88 | 192/192 |

The final replay checked the working preset and history instrumentation in every job. SHA-256 matched the reference for 96 distinct family/mode/history/frame combinations repeated across 384 outputs. An earlier build with the storage change alone measured 116.46 MiB and 116.28 MiB private savings respectively. Small variations between launches are expected. The memory change applies to existing unified bundles on the next player rebuild and requires no conversion.

## Reproducing the follow-up

The synthetic tests need no model. Device commands need the local SDK, signed driver, locally imported r10 ladders, existing isolated O3 controls, and private 2880 × 1800 BGRA calibration, validation and held-out sequences. The overlap command reads the original eight-run report, compiled controls and decoded QHAS summaries. It writes `overlap.csv` and `overlap.json` alongside that report. Use its corrected labels for the 328-high pair. Run timing jobs serially.

```powershell
$py = ".\.venv\Scripts\python.exe"
& $py -B -m unittest discover -s tests -p "test_dragonfly*.py"
& $py -B -m scripts.dragonfly_overlap
& $py -B -m scripts.dragonfly_study --campaign b512 --modes key_inner key_rotate key_row --jobs 4 --calls 32 --rounds 6
& $py -B -m scripts.dragonfly_handoffs b512 --jobs 4
& $py -B -m scripts.dragonfly_handoffs b640 --jobs 4

# Fill in the key printed on the Ready b640 wide line.
$wide = "results/fidelity_v1/compiler-profile/dragonfly/handoffs/b640/wide/<key>"
& $py -B -m scripts.gap_ladder b640-wide --source-dir $wide
& $py -B -m scripts.dragonfly_verify --player results/dragonfly-player/candidate.exe
& $py -B -m scripts.dragonfly_verify --player results/dragonfly-player/candidate.exe --tail-check
& $py -B -m scripts.benchmark_slot_storage results/dragonfly-player/before.exe results/dragonfly-player/candidate.exe
```

To inspect cuts without compiling, add `--dry-run` to either handoff command. Verification can build the current player if `--player` is omitted. The storage comparison takes two separately built ARM64 players with identical flags, one from the previous revision and the other from the current tree. Paths above are local examples. The scripts never publish the reports or install a bundle.

## 9. Modular Dragonfly Abstraction Evaluation & HexEn Integration Matrix

Not every abstraction in Modular's Mojo/MAX Dragonfly plugin (`plugins/dragonfly`) transfers profitably to a signed Windows 11 ARM64 QNN HTP V81 runtime. Below is the engineering evaluation of each Dragonfly abstraction class and its status inside HexEn:

| Modular Dragonfly Abstraction | Origin in Dragonfly | Should HexEn Care? | Disposition & Evidence in HexEn |
|---|---|---|---|
| **Explicit Target Spec (`V81TargetSpec`)** (`8 MiB` VTCM - `256 KiB` reserve, `8` HVX / `7-beside-HMX`, `65,535 B` 2D-UDMA, `2 KiB` Crouton D32, `:deep` `K>=64`) | `target.mojo`, `conv_vtcm.mojo` | **Yes — High Value** | **Adopted** in `scripts/dragonfly_v81.py` (`V81TargetSpec`, `V81_TARGET`) and wired into pre-compile `lint_graph()` gating inside `scripts/convert_dlss5_weights.py`. |
| **Topological Co-Live VTCM Liveness Budgeter** (`[first_def, last_use]` simultaneous activation + Crouton + long-skip sweep) | `conv_vtcm.mojo`, `mha.mojo`, `matmul_smem_alloc.mojo` | **Yes — High Value** | **Adopted** in `scripts/dragonfly_v81.py` (`analyze_vtcm_liveness()`, `score_schedule()`). Fixes isolated-op blind spots where co-live FFN band spill (`ffn_both24`, +4.26 MiB) previously looked identical to stock. |
| **Consumer-Lifetime Pipeline Buffer Reuse** (recycle physical buffer slots once all downstream stage readers finish) | `pipeline.mojo` | **Yes — High Value** | **Adopted** in `native/qnn_partition.hpp` (`QnnPartition::bind()`). Recycles registered `(dims, dtype)` zero-copy ION handles across strictly non-overlapping stages (`busy_until_stage < producer_stage`), cutting physical ION allocations and CDSP SMMU/TLB footprint on symmetric multi-stage partitions like 7-stage `A640`. |
| **Heterogeneous Stage Partitioning (`O=3` boundary + `O=2` core)** | `mha.mojo` / VTCM stage isolation | **Yes — High Value** | **Adopted** in `scripts/dragonfly_v81.py` (`recommend_partition_plan()`) and enabled across all profiles (`unified`, `hq`, `ref4k`) in `scripts/convert_dlss5_weights.py` (`partition_preseta_a640`: `122.5 ms` / `21.3 MiB` spill -> `78.7 ms` / `0.00 MiB` spill). |
| **Graph-Level Logical K Pre-Transpose / Rank-5 `Transpose`** | `mha.mojo` (custom HVX Crouton transpose) | **No — Harm on QNN HTP** | **Rejected & Linted Out** (`ERR_RANK5_TRANSPOSE` + `+1200` ranker penalty). QNN HTP's internal `ForceFormat_Crouton` owns physical `[16,32,g]` subtile barriers; logical pre-transposes regressed `B512` by `-16%` to `-66%`. |
| **Forced Multiple-of-8 Outer Strip Counts (`wave_strips`)** | 8-HVX wave fill heuristic | **No — Secondary to VTCM** | **Rejected** when it inflates per-strip VTCM working set (`-5.99%` on `B512`). Wave efficiency is only a tie-breaker after VTCM residency and spill. |
| **WSL / Linux Mojo Custom Hexagon ELF Skels** | `plugins/dragonfly` Linux compiler flow | **No — Platform Blocked** | **Not Viable for Live Windows Games**. WSL2 lacks `/dev/cdsp` FastRPC passthrough on Windows 11 ARM64, and Windows signed CDSP rejects unsigned custom skels (`QNN=14001`). |

## 10. Studio 4K Partitioning, `A512` `C=128/64` HVX Occupancy, Stage Cut-Abort, & `V73` Target Extension

Four high-value follow-ups built directly on the Dragonfly abstractions (`V81TargetSpec` / `V73_TARGET`, `QnnPartition` consumer-lifetime ION reuse, and pre-compile linting) were implemented and evaluated on live Hexagon V81 silicon (4-round alternating paired runs, 24 calls/round, zero-copy ION, `QAIRT 2.53.0.261127`):

### 10.1 Studio 4K (`--profile ref4k`) Heterogeneous `O=3+O=2` `QnnPartition` (**PROMOTED**)

Generalizing `QnnPartition` (`O=3` `< 700`-node boundary stages around an `O=2` deep interior core, wired into `scripts/attention_modes.py::partition_presetb_highres` and `--partition-b960` / `--partition-a640`, both default ON in `scripts/convert_dlss5_weights.py`) delivered massive, 100% bit-exact speedups on both Studio 4K reference tile graphs:

| Studio 4K Graph | Control (Mono `O=2`) | Partitioned (`O=3+O=2` `QnnPartition`) | Gain / Speedup | Spill MiB | Wins | Raw `U16` SHA-256 | Decision |
|---|---:|---:|---:|---:|:---:|:---:|---|
| **Preset B 4K `g_960`** (`960×540` `W8-HQ`, 5-stage `cuts=(0,2,27,29)`) | `91.417 ms` (`92.288` p95) | **`49.734 ms`** (`50.555` p95) | **`-45.60%` (`1.838×`)** | `44.94 → 3.88` (`11.6×` less) | **4/4** | **Bit-exact** (`e3f307c8...`) | **RETAIN (Default ON)** |
| **Preset A 4K `g_640`** (`640×360` `ALL-71 U16 W8A16`, 7-stage `cuts=(0,4,8,61,65,69)`) | `123.548 ms` (`124.595` p95) | **`76.440 ms`** (`78.319` p95) | **`-38.13%` (`1.616×`)** | `24.88 → 0.00` (`2.2×` faster compile) | **4/4** | **Bit-exact** (`4a8b8bd5...`) | **RETAIN (Default ON)** |

Projected end-to-end `3840×2160` Studio 4K tiled synthesis drops from `2.31 s → ~1.27 s` (`1x_4k_ref` B) / `4.63 s → ~2.54 s` (`2x_4k_ref` B) and `~7.07–8.05 s → ~3.82 s` (`1x_4k_ref` A) / `16.12 s → ~7.64 s` (`2x_4k_ref` A) with zero pixel change. Pass `--no-partition-b960` or `--no-partition-a640` to fall back to monolithic `O=2`.

### 10.2 `A512` `C=128 / C=64` HVX Occupancy Tournament (**REJECTED — Keep `vec_mha_min_c = 256`**)

Prompted by the `v81_trace.py` observation that `C=64 / C=128` stages average `~2.47 / 8` active HVX threads, we tested lowering `vec_mha_min_c` from `256 → 128` (channel-wide `M4_bprep_win1` on `C=128`, eliminating `600` QNN nodes) and adding 8-window-row `C=64` wave strips on `A512` (`512×288`, `O=3`):

| `A512` Arm | QNN Nodes | Compile s | Spill MiB | Median ms | p95 ms | vs Stock | Wins | `U16` Diff / PSNR | Decision |
|---|---:|---:|---:|---:|---:|---:|:---:|---|---|
| **`stock_vec256`** (Control) | `6,908` | `728.71` | `11.06` | **`51.458`** | **`51.845`** | `0.00%` | — | `0` / `inf` | **RETAIN (Default)** |
| `vec128` (`vec_mha_min_c=128`) | `6,308` (`-600`) | `707.01` | `11.00` | `56.084` | `56.305` | **`-8.99%`** | `0/4` | `2202` / `48.99 dB` | **REJECT** |
| `vec128_c64w8` (`+ c64` 8-row strips) | `6,400` (`-508`) | `709.33` | `11.00` | `56.414` | `56.734` | **`-9.63%`** | `0/4` | `2202` / `48.99 dB` | **REJECT** |

**Takeaway**: Confirming the Hexagon V81 Crouton layout law, channel-wide `M4_bprep_win1` window packing breaks 2D `8×8×32` Crouton locality on `C=128` (`32×18` spatial grid) even though it removes `600` QNN nodes. Keep `vec_mha_min_c = 256` strictly locked.

### 10.3 Stage-Granular Async Cut-Abort, `--finalize-order`, ION Footprint Auditor, & `V73_TARGET`

- **Stage-Granular Async Cut-Abort (`native/qnn_partition.hpp::execute_abortable`)**: Multi-stage partitioned graphs (`A640`, `B960`) now poll an atomic `hard_cut_epoch` / `stop_flag` between stages in Async mode (`--partition-cut-abort` default ON, `--no-partition-cut-abort` to disable), cutting worst-case hard-cut / preset-switch abort latency from `~78 ms` down to one stage (`~5–18 ms`).
- **Partition ION Footprint Auditor & Finalization Order**: `scripts/dragonfly_v81.py --audit-partition <bundle_dir>` (`audit_partition_ion_footprint()`) reports logical cross-stage edge bytes vs consumer-lifetime-reused unique physical ION bytes, and `scripts/convert_dlss5_weights.py --finalize-order {ascending,highres-first}` lets developers test compiler finalization order cleanly while keeping UI preset order intact.
- **Snapdragon X (`Hexagon V73`, 45 TOPS) Target Modeling**: Added `V73_TARGET` (`supports_dlbc=False`, `vtcm_bytes=8 MiB` with `4 MiB` runtime fallback) in `scripts/dragonfly_v81.py`, `offline_htp_arch = 73` cross-compilation in `native/teacher_v35_unified_bench.cpp` & `scripts/convert_dlss5_weights.py`, live `QnnDevice_getPlatformInfo` + DriverStore V73 auto-detection in `native/qnn_dep_check.hpp` & `nrprobe/dependency_check.py`, and offline-verified real DLSS 5 Preset B (`W4-MSE` ViT, `g_320` + `g_384`) compilation for `arch=73` (`137.80 MB` `context.bin`, `0.00 MiB` spill on `g_320`, `5.06 MiB` spill on `g_384`).


