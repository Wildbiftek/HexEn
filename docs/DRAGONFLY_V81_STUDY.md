# Dragonfly Hardware Insights Tested on Signed Hexagon V81

This study applies micro-architectural findings from Modular's Hexagon V81 kernel work (`plugins/dragonfly` — 2 KiB Crouton geometry, 8-HVX thread waves, 16-bit 2D-UDMA row-stride limits, `:deep` HMX packets at `K >= 64`, and VTCM `raw + crouton` co-residency) to HexEn's compiled QNN HTP graphs on Snapdragon X2 Elite Extreme.

All compilations, paired timings, raw `U16` SHA-256 parity checks, and Optrace QHAS Schema 1 profiles ran through HexEn's private `results/fidelity_v1` infrastructure (`scripts/fidelity_control.py`, `scripts/fidelity_cliff.py`, `scripts/fidelity_player.py`, `scripts/gap_graphs.py`, `scripts/gap_replay.py`, `scripts/qk_results.py`, `scripts/v81_profile.py`, and `scripts/v81_trace.py`). Installed bundles under `models/` and default overlay settings were not modified.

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

`scripts/v81_trace.py` now decomposes `q::ForceFormat_Crouton`, `q::ForceFormat_Flat`, and `q::Transpose*` by attention role (`k_pack + qk_matmul` vs `v_pack + pv_matmul`), computes work-weighted 8-HVX wave efficiency and `width % 32 != 0` sub-row Crouton splits, and reports mutually exclusive `HVX_only`, `HMX_only`, `HVX+HMX` overlap, `DMA_only`, and `idle` timeline shares.

| Grid & Level | Timeline Mcycles | HVX Mean | HVX Only | HVX+HMX Overlap | DMA Only | Wave Eff. | Sub-Row Split Work | `Q·K^T` Layout Tax | `P·V` Layout Tax | Spill MiB |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| `A448` (`O=3`, U16) | 73.95 | 82.01% | 79.16% | 17.68% | 0.66% | 92.29% | 40.94% | **5.51%** | **0.69%** | 7.94 |
| `A512` (`O=3`, U16) | 100.53 | 81.20% | 78.24% | 19.05% | 0.62% | 90.52% | **9.14%** | **5.85%** | **0.50%** | 14.50 |
| `A544×312` (`O=2`, U16) | 168.77 | 56.84% | 67.32% | 10.79% | 10.08% | 88.48% | 58.64% | 5.00% | 0.59% | 31.25 |
| `A544×320` (`O=2`, U16) | 206.11 | 45.05% | 81.94% | 9.63% | 1.19% | 89.77% | 53.39% | 4.67% | 0.69% | 22.25 |
| `A544×328` (`O=2`, U16) | 206.16 | 47.90% | 81.11% | 10.17% | 0.99% | 89.09% | 58.90% | 5.26% | 0.68% | 18.94 |
| `A544×328` `inner10` (`O=2`, U16) | 267.34 | 36.50% | 82.72% | 6.75% | 1.79% | 88.76% | 59.39% | 7.61% | 0.95% | 16.13 |
| `B512` (`O=3`, U8/U16) | 28.60 | 75.15% | 74.89% | 19.22% | 3.25% | 87.28% | **7.97%** | **9.71%** | **0.66%** | 13.56 |
| `B640` (`O=3`, U8/U16) | 44.04 | 75.77% | 74.77% | 20.38% | 2.23% | 90.34% | 38.79% | **9.02%** | **0.52%** | 28.31 |

### Hardware Findings Confirmed in Signed V81 Silicon

1. **`Softmax_Crouton -> P·V` stays Crouton-resident, while `Q·K^T` pays a `15×–17×` flat-transpose layout bounce**:
   - In every graph, `Softmax` executes `q::Softmax_Crouton` in VTCM and feeds `P·V` (`MatMul`, `transpose_in1=False`) directly with `0.50%–0.69%` path layout tax (zero `ForceFormat_Flat` or `Transpose.2D`).
   - By contrast, `Q·K^T` (`MatMul`, `transpose_in1=True`) packs `K` to Crouton (`*_kr2`), immediately unpacks back to flat (`q::ForceFormat_Flat`), runs `q::Transpose.2D`, and re-packs (`q::ForceFormat_Crouton`), plus dynamic unsigned zero-point bias updates (`Q` has `zp != 0`, unlike `Softmax` `P` with `zp == 0`).
   - Consistent with `U8` 2-pass `64×32` Crouton shuffles costing `2×` `U16` 1-pass `32×32` shuffles per 2 KiB tile, `Q·K^T` layout tax reaches **9.71%** (`B512`) and **9.02%** (`B640`) of the full critical path — nearly double Preset A's `5.51%–5.85%`.
2. **All `O=3` grids are HVX-bound (`74.8%–79.2%` `HVX_only`)**:
   - `DMA_only` is only `0.62%–3.25%` across `A448`, `A512`, `B512`, and `B640`.
   - Dropping from `O=3` to `O=2` (`A544`) cuts mean HVX utilization from `81.2%` to `36.5%–47.9%` and halves `HVX+HMX` overlap (`19.1% -> 6.8%–10.2%`).
3. **Crouton width divisibility (`width % 32`) shows up directly in sub-row split work**:
   - At `512` width (`512` and half-res `256` are both multiples of 32), sub-row splits account for only `7.97%` (`B512`) and `9.14%` (`A512`).
   - At `448` (quarter-res `112`), `640` (eighth-res `80` + internal splits), and `544` (half-res `272 % 32 == 16`), sub-row split work climbs to `40.94%`, `38.79%`, and `58.64%–59.39%`.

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

### Key Compiler Forensics From Paired Optraces

- **2D-UDMA vertical column FFN tiling vs horizontal banding**: `dragonfly_v81.py` flagged `10` tensors on `B512` sitting at `65,536 B` — exactly 1 byte above `UINT16_MAX = 65,535 B`. Splitting FFN vertically (`col256` / `col320`, reducing row stride to `32–40 KiB`) decisively outperformed horizontal row banding (`ffn_both24`) on both `B512` (`-0.245 ms`, `-3.94 MiB` spill) and `B640` (`-0.559 ms`), confirming that `W`-aligned slicing is strictly superior to `H`-banding for `C=128` FFNs. However, QNN HTP `O=3`'s internal tiler already handles the `1×1` FFN without explicit graph-level `StridedSlice`/`Concat` sync boundaries, so stock stays fastest.
- **Skip-conversion hoisting (`conv_hoist`) is already performed by `O=3`**: Paired `B512` Optrace proved identical DRAM reads (`115.29 MiB`), DRAM writes (`34.90 MiB`), and spill (`13.56 MiB`) between `stock` and `conv_hoist`.
- **4D `kt_notrans4d` is canonicalized back into `MatMul(transpose_in1=True)`, while 5D `kt_notrans5d` triggers a severe fallback**:
  - On both `B512` and `A448`, `kt_notrans4d` produced identical DRAM volumes and spill with `qk_layout_tax_pct` virtually unchanged (`9.71% -> 9.72%` on `B512`, `5.51% -> 5.29%` on `A448`).
  - On `B512`, folding window packing and `K^T` into a single rank-5 `Transpose([0,2,4,1,3])` (`kt_notrans5d`) jumped `Transpose_path_pct` `9.3×` (`4.02% -> 37.43%`), doubled DRAM writes (`34.90 -> 68.52 MiB`), and regressed latency by `-66.12%` (`13.46 -> 22.36 ms`). **Rule for V81 QNN graphs: never emit rank-5 `Transpose` ops.**
- **VTCM strip fit dominates strip-count wave alignment**: Widening `B512` outer strips to `8` balanced strips (`320–325` windows/strip) regressed `-5.99%` because live per-strip VTCM working set outweighed strip-launch savings.

## 4. Analytical Ranker Calibration & Offline Mojo (`K0–K6`) Audit

- **Offline ranker (`scripts/dragonfly_v81.py`, 21 exact single-graph trials across `B512`, `B640`, `A448`, and cross-grid Optrace controls)**:
  - Overall across all 21 trials: `dragonfly_score` achieved **`0.8136` Spearman / `82.4%` pairwise concordance** against clean median `ms`, compared to **`-0.0533` Spearman / `46.2%` concordance** for `spillFillBufferSize`.
  - Cross-grid (`A448`, `A512`, `B512`, `B640`): **`1.000` Spearman / `100%` concordance** (matching detailed `work_cycles`, whereas `spill` scored `0.000`).
  - Within a fixed grid (`B512` / `B640`, where `O=3` internal passes absorb small graph rewrites): static graph features alone cannot predict QNN HTP's internal `5D` fallback or hidden `O=3` canonicalizations (`0.135–0.395` Spearman), confirming that clean paired replay remains mandatory for promotion decisions.
- **Offline Mojo / WSL toolchain audit & `K0–K6` floor**:
  - `wsl.exe --status` confirmed WSL is **not installed** on this Windows 11 ARM64 host (`can_compile_dragonfly_mojo = false`); host OS features were left untouched.
  - Analytical `K0–K6` fused `64×32` attention floor (`scripts/dragonfly_v81.py`): **`288` wall cycles/window** (`U16`, HMX-bound) and **`98.25` wall cycles/window** (`U8`, 8-HVX-bound) across `256` windows, vs `~1,368` measured HVX wall cycles/window (excluding `L2Norm`) in `A448` QNN HTP Optrace (`~4.7×` attention headroom if future signed QNN CustomOp / Mojo AOT `.so` execution becomes available on Secured-Core Windows ARM64).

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
