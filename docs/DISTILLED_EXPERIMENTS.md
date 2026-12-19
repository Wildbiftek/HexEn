# HexEn — Distilled Hexagon V81 Hardware Experiments & Benchmarks

The unified ladder in this report remains the conversion baseline for r13. The [Pit Crew measurements](R13_DISPLAY_LAB.md#hexagon-player-comparison) add capture and presentation to the comparison.

## r12 production follow-up

The tables below the follow-up describe the earlier isolated V81 experiments.
Use the clean unified builds here to estimate the gain for a player.
Existing contexts do not change when the player executable is replaced.

### Q/K normalization on A448 and A512

The trial changed the row width of existing reshape views around U16
normalization. It preserved each 32-channel vector, the quantization
parameters, the operator count and the batch-one attention layout.
All candidates matched four U16 probes and the benchmark hash in every
round. The matched A512 comparison used a retained single-graph stock
build. The initial screen used the installed unified control. Each result
below is a median across six paired rounds.

| Grid and control | Variant | Control ms | Candidate ms | Candidate p95 ms | Wins | Spill MiB |
|---|---|---:|---:|---:|---:|---:|
| A448 unified | 64 vectors per row | 35.118 | 35.853 | 36.052 | 0/6 | 7.94 |
| A448 unified | Preserve spatial height | 35.118 | 36.400 | 36.574 | 0/6 | 7.94 |
| A512 unified | 64 vectors per row | 47.355 | 46.807 | 47.115 | 6/6 | 14.56 |
| A512 unified | Preserve spatial height | 47.355 | 51.150 | 51.512 | 0/6 | 45.38 |
| A512 single | 64 vectors per row | 46.450 | 47.098 | 47.393 | 0/6 | 14.56 |
| A512 single | Only C256 at 64 | 46.128 | 46.389 | 46.598 | 0/6 | 14.50 |
| A512 single | Only C512 at 64 | 46.128 | 46.687 | 46.934 | 0/6 | 14.13 |

**Keep both stock layouts.** The apparent A512 gain disappeared with
matched contexts. C512 alone reduced spill by 0.375 MiB but slowed the
graph. The size of the control context is an important experimental
variable. No result supports a sub-30 ms full A448 or A512 claim.
The [native feasibility check](NATIVE_V81_BACKEND_DESIGN.md#r12-feasibility-check)
includes the isolated signed-QNN tests and the quantized reference error.

Use `scripts.benchmark_qk_views --width 512 --rounds 6 --runs 32` for
the initial screen. For confirmation use `--single-control <stock-folder>`
and `--runs 48`. The isolated control must contain the same operations and
encodings as the installed graph. Checks include the installed U16 outputs.
Use `--modes qk_256_rows64 qk_512_rows64` to isolate the channel groups.

### Unified conversion and promotion

Each arm runs ten U16 probes on each of five grid sizes. Each of twelve
presets renders a reset image and a continuous six-frame sequence with
temporal strength 0.30 and motion reprojection. The generated 2880 × 1800
card includes a pan and wraparound. Four alternating rounds measure 24
calls per graph and chain. The same deterministic pattern must match every
round. Chain timings measure back-to-back graph execution. They exclude
capture, CPU composition and presentation.

Run the following commands separately for each family. Supply the path to
a newly converted bundle as the candidate. The installed bundle is read
only. The second run requires accessible Windows power counters to report
energy. Each power sample window excludes context load and warmup.

```powershell
.\.venv\Scripts\python.exe -B -m scripts.validate_release_ladder --family a --candidate results/r12/a --report results/r12/ladder-a.json
.\.venv\Scripts\python.exe -B -m scripts.validate_release_ladder --family a --candidate results/r12/a --report results/r12/watts-a.json --power-640
```

Preset A passed on all grids and all 84 rendered outputs. The 640 split
retained zero spill. Cross-stage ION capacity rose from 25.63 to 27.45 MiB.
All eight stages compiled at O=3. Four more paired rounds of 160 calls per
arm reduced median gross NPU energy per call from 401.0 to 391.7 mJ.
Concurrent CPU compilation limits comparisons of whole-system power.

| Preset | r11 median / p95 ms | r12 median / p95 ms | Wins |
|---|---:|---:|---:|
| A640 | 78.762 / 79.142 | 76.060 / 76.877 | 4/4 |
| A384 → 640 | 107.902 / 108.318 | 104.919 / 106.054 | 4/4 |
| A512 → 640 | 126.253 / 127.058 | 123.406 / 123.926 | 4/4 |
| B640 | 21.625 / 21.879 | 20.676 / 20.841 | 4/4 |
| B384 → 640 | 30.582 / 30.816 | 29.601 / 30.422 | 4/4 |
| B512 → 640 | 35.932 / 36.202 | 34.597 / 35.713 | 4/4 |

Preset B also passed all 50 raw probes and 84 rendered comparisons.
Peak stage spill dropped from 28.31 to 4.56 MiB. The new B640 stages
require an additional 15.82 MiB for inter-stage ION buffers. B384 → 640
cleared 30 ms at the median only. All 24 presets passed their respective
ladder gates. The table above uses the converter benchmark's 1,000 µs
polling interval for both arms.

### Single-pass power policy

The 1,000 µs test showed a B640 cost outside the NPU. Median gross energy
per call fell from 104.7 to 102.8 mJ on the NPU rail but increased from
244.3 to 267.1 mJ on the SoC rail. Each graph dispatch can independently
poll. The follow-up compared the installed r11 schedule at 1,000 µs to
the new schedule at a fixed 250 µs. Four order-balanced pairs used 160 calls
per arm for A and 560 for B. Windows PDH provided rail measurements.
These are gross energy estimates, with no idle subtraction. Compare
arms within each run. The workload outside HexEn changed between runs.

| Single pass | Median / p95 ms | NPU mJ | SoC mJ | System mJ |
|---|---:|---:|---:|---:|
| A640 r11 | 79.10 / 80.79 | 402.8 | 902.6 | 2010.7 |
| A640 r12 | 76.79 / 78.28 | 395.0 | 779.5 | 1834.3 |
| B640 r11 | 21.70 / 22.08 | 103.4 | 252.5 | 568.3 |
| B640 r12 | 20.77 / 21.42 | 101.4 | 231.4 | 522.2 |

Use `--power-640 --candidate-poll-us 250` to reproduce this comparison.
The player selects 250 µs for these two single-pass schedules when
automatic polling is active. Hot thermal protection still takes precedence.
Mixed-grid chains, older contexts and V73 keep their previous settings.
An explicit `--rpc-polling-us 1000` restores the longer polling interval.

> **Scope**: Paired, serial, hardware-verified benchmarks on Snapdragon X2 Elite Extreme (`Hexagon V81`, `8 MiB` VTCM, 8 HVX threads, Windows 11 ARM64 build `28000`, `QAIRT 2.53.0.261127`, OS driver skel) executing Experiments 1–6 and §6 (analytical cost model) derived from our source-level study of `llama.cpp`'s distilled Hexagon plugins ([`LLAMA_DISTILLED_STUDY.md`](LLAMA_DISTILLED_STUDY.md)) and transferability matrix ([`DISTILLED_TRANSFER_MATRIX.md`](DISTILLED_TRANSFER_MATRIX.md)).
>
> All exact-path promotions require **0 differing raw `U16` bytes** AND **6/6 byte-identical full-resolution `2880×1800` BGRA temporal-reprojection frames** (`temporal = 0.30`, `temporal_reprojection = true`).

---

## 1. Hardware Platform & Fresh V81 Baselines

Every measurement in this campaign ran serially under exclusive device locking (`scripts.fidelity_control.device()`), with `RPC_POLLING_TIME = 1000 µs`, `DCVS_V3` burst (`sleepLatency = 10`, `sleepDisable = 1`, `bus = MAX`, `core = MAX`), `HMX_TIMEOUT_INTERVAL_US = 30000`, `fixed_power_applied = true`, and zero-copy FastRPC cached ION (`zero_copy_ion = true`).

### Fresh Installed Production Baselines (32 timed runs each, 2026-12-17)

| Model & Graph | Opt | DLBC | Spill (MiB) | Median (ms) | p95 (ms) | Throughput (Hz) | Notes |
|---|---:|---:|---:|---:|---:|---:|---|
| Preset B `g_320` (`320×192`) | `O=3` | `0` | `0.00` | **`6.380`** | `6.543` | `156.7` | Monolithic |
| Preset B `g_384` (`384×224`) | `O=3` | `1` | `5.00` | **`8.774`** | `8.994` | `114.0` | Monolithic |
| Preset B `g_448` (`448×256`) | `O=3` | `1` | `16.88` | **`10.446`** | `10.657` | `95.7` | Monolithic |
| Preset B `g_512` (`512×288`) | `O=3` | `1` | `13.56` | **`13.607`** | `13.796` | `73.5` | Monolithic |
| Preset B `g_640` (`640×360`) | `O=3` | `1` | `28.31` | **`21.247`** | `21.480` | `47.1` | Monolithic |
| Preset B `2x 384→640` | `O=3` | `1` | `5.0 / 28.3` | **`30.328`** | `30.621` | `33.0` | 5-graph context chain |
| Preset B `2x 512→512` | `O=3` | `1` | `13.56` | **`27.265`** | `27.539` | `36.7` | 5-graph context chain |
| Preset B `2x 512→640` | `O=3` | `1` | `13.6 / 28.3` | **`34.990`** | `35.660` | `28.6` | 5-graph context chain |
| Preset A `g_320` (`320×192`) | `O=3` | `0` | `10.94` | **`20.800`** | `20.966` | `48.1` | `ALL-71 U16` |
| Preset A `g_384` (`384×224`) | `O=3` | `1` | `5.50` | **`29.022`** | `29.192` | `34.5` | `ALL-71 U16` |
| Preset A `g_448` (`448×256`) | `O=3` | `1` | `7.94` | **`35.509`** | `35.736` | `28.2` | `e2d4` schedule |
| Preset A `g_512` (`512×288`) | `O=3` | `1` | `14.50` | **`47.289`** | `47.617` | `21.1` | `d4merge16` + `coarse384` |
| Preset A `g_640` (7-stage ctrl) | `O=3+O=2` | `1` | `0.00` | **`78.727`** *(sum)* / **`80.006`** *(paired e2e)* | `81.389` | `12.5` | `part3` (`5,363` nodes) stuck at `O=2` (`27.25–27.44 ms`) |

---

## 2. Experiment 1 & §6 — Tensor Lifetime IR, Arena Coloring & Resource-DAG Cost Model

Extended [`scripts/dragonfly_v81.py`](../scripts/dragonfly_v81.py) with three compiler-analysis passes (CLI: `--lifetime-ir` and `--cost-model`):

1. **`build_tensor_lifetime_ir(nodes, tensors, target)`**: Records exact producer, consumer list, first/last op index, logical and 128B/Crouton padded footprint, quantization bitwidth, aliasable zero-copy ops (`Reshape`, `StridedSlice`), in-place elementwise candidates, U-Net skip-connection lifetimes (`span >= 80` ops), and VTCM eligibility.
2. **`plan_scratch_arena_aliasing(ir)`**: Runs first-fit descending interval-graph coloring across all non-static intermediate tensors to compute peak simultaneously live bytes, colored arena size, fragmentation %, and storage reuse ratio.
3. **`predict_resource_dag_cost(nodes, tensors, opt_level, target, stages=...)`**: Computes per-op HVX vector work, HMX tile work (penalizing `K < 64` non-`:deep` tiles and `transpose_in1=True`), DDR weight/activation/layout/spill traffic, `O=2` scheduling penalty, and inter-stage zero-copy ION dispatch + transfer costs. Outputs both an idealized resource-overlap lower bound and a contention-calibrated prediction.

### Calibration Across All 10 Production V81 Graphs

- **Spearman rank correlation**: **`0.9879`**
- **Pairwise ranking concordance**: **`0.9778`** (`44 / 45` pairs ordered correctly)
- **Mean absolute percentage error (MAPE)**: **`21.70%`** (conservative upper estimator; tracks relative candidate ordering accurately)

| Graph | Actual V81 (ms) | Ideal Lower Bound (ms) | Predicted (ms) | HVX (ms) | HMX (ms) | Layout (ms) | Spill (ms) | Peak Live / Arena (MiB) | Reuse Ratio | Skip Live (MiB) | Bottleneck |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| `B320` | `6.380` | `4.120` | `7.786` | `3.670` | `2.008` | `1.746` | `0.305` | `18.75` (`0.0%` frag) | `22.70×` | `30.22` | **HVX** (`47.2%`) |
| `B384` | `8.774` | `5.046` | `9.504` | `4.603` | `2.535` | `2.254` | `0.616` | `26.25` (`0.0%` frag) | `22.47×` | `42.06` | **HVX** (`48.2%`) |
| `B448` | `10.446` | `6.200` | `12.537` | `5.738` | `3.133` | `2.876` | `1.907` | `35.00` (`0.0%` frag) | `22.08×` | `64.02` | **HVX** (`45.7%`) |
| `B512` | `13.607` | `7.610` | `15.824` | `7.137` | `4.543` | `3.627` | `2.608` | `45.00` (`0.0%` frag) | `22.19×` | `87.66` | **HVX** (`44.4%`) |
| `B640` | `21.247` | `11.056` | `23.227` | `10.540` | `6.961` | `5.460` | `4.379` | `70.31` (`0.0%` frag) | `22.30×` | `145.42` | **HVX** (`44.5%`) |
| `A320` | `20.800` | `13.395` | `26.971` | `12.746` | `7.788` | `8.199` | `1.035` | `48.75` (`0.0%` frag) | `28.15×` | `62.16` | **HVX** (`52.3%`) |
| `A384` | `29.022` | `17.317` | `36.290` | `16.662` | `10.103` | `10.942` | `4.231` | `68.25` (`0.0%` frag) | `27.27×` | `100.26` | **HVX** (`49.3%`) |
| `A448` | `35.509` | `21.995` | `45.500` | `21.302` | `12.644` | `14.109` | `5.828` | `91.00` (`0.0%` frag) | `27.07×` | `145.89` | **HVX** (`50.0%`) |
| `A512` | `47.289` | `27.869` | `57.759` | `27.167` | `17.890` | `18.152` | `7.648` | `117.00` (`0.0%` frag) | `27.62×` | `196.64` | **HVX** (`48.9%`) |
| `A640` 7-stage | `78.727` | `48.862` | `107.060` | `41.015` | `27.075` | `27.615` | `31.257` | `25.625 MiB` ION | — | — | **HVX** (`part3 O=2`) |

**Pre-Compilation Prediction Validation**: Before compiling Exp 4 candidates, `predict_resource_dag_cost()` predicted that:
1. Splitting `A640`'s `O=2` `part3` into two `O=3` stages (8-stage All-`O=3`) would yield a major net win -> **Confirmed (`-5.12 ms / -6.40%`, `4/4` wins)**.
2. Splitting monolithic `O=3` `A512` into 8 stages would regress latency despite cutting spill -> **Confirmed (`+1.77 ms / +3.78%`, `0/4` wins)**.

---

## 3. Experiment 2 — Producer-Consumer Layout Optimization (`kt_crd`, `vit_kt_fused`, `s2d_qv_d2s`)

Earlier work ([`DRAGONFLY_V81_STUDY.md`](DRAGONFLY_V81_STUDY.md)) showed that explicit rank-4 `Transpose([0,1,3,2])` before `MatMul` was re-canonicalized away by QNN HTP, while rank-5 transpose triggered a severe `+66%` regression. In [`scripts/distilled_transforms.py`](../scripts/distilled_transforms.py), we implemented structurally distinct **rank-4 native QNN op rewrites** (first micro-verified 8/8 PASS, `max_diff = 0`, on both `U8` and `U16` on V81 silicon):

- **`kt_crd`**: Replaces all 163 Swin `K` window-pack chains (`Reshape -> Transpose([0,2,1,3]) -> Reshape` + `MatMul(transpose_in1=True)`) with `SpaceToDepth(mode=CRD, block_size=[8,8]) -> Reshape([1, W, 32, 64])` + `MatMul(transpose_in1=False)` (`-163` nodes on `B512`).
- **`vit_kt_fused`**: On all 8 `C=1024` global ViT blocks, hoists `L2Norm(axis=3)` before a single rank-4 `Transpose([0,2,3,1])` feeding `MatMul(transpose_in1=False)` (`0` added nodes).
- **`s2d_qv_d2s`**: Replaces Swin `Q`/`V` window-pack and attention unpack with native `SpaceToDepth(DCR, 8×8)` / `DepthToSpace(DCR, 8×8)` (`-652` nodes combined).

### Paired V81 Hardware Results on `B512` (4 alternating rounds × 24 runs)

| Variant | Nodes Δ | Spill (MiB) | Median (ms) | p95 (ms) | Delta vs Base | Round Wins | Raw U16 Exact | Decision |
|---|---:|---:|---:|---:|---:|---:|---|---|
| `base` (`B512` control) | `0` | `13.56` | **`13.626`** | `13.835` | `0.000 ms` (`0.00%`) | — | `True` | Control |
| `kt_crd` | `-163` | `13.69` | `15.156` | `15.529` | `+1.530 ms` (`+11.23%`) | `0/4` | `True` | **REJECT** |
| `vit_kt_fused` | `0` | `13.56` | `13.659` | `13.840` | `+0.033 ms` (`+0.24%`) | `1/4` | `True` | **REJECT (neutral)** |
| `kt_crd + vit_kt_fused` | `-163` | `13.69` | `15.201` | `15.509` | `+1.575 ms` (`+11.56%`) | `0/4` | `True` | **REJECT** |
| `kt_crd + vit_kt_fused + s2d_qv_d2s` | `-652` | `14.25` | `16.659` | `16.891` | `+3.034 ms` (`+22.26%`) | `0/4` | `True` | **REJECT** |

### Signed V81 Operator-Cycle Attribution (`kt_crd` vs `base`)

To distinguish work genuinely eliminated from work merely relocated, we profiled `kt_crd` vs `base` using HexEn's signed V81 compiler profiler (`scripts.v81_profile`):

| Operator Class | `base` Cycles | `kt_crd` Cycles | Cycle Delta | Insight |
|---|---:|---:|---:|---|
| **`MatMul`** | `49,040,570` | `34,895,829` | **`-14,144,741` (`-28.8%`)** | **`transpose_in1=True` tax IS real and survived `O=3`!** |
| **`Transpose`** | `10,821,054` | `8,569,314` | **`-2,251,740` (`-20.8%`)** | Eliminated 163 window-pack transposes |
| **`Reshape`** | `8,309,452` | `6,347,241` | **`-1,962,211` (`-23.6%`)** | Eliminated 163 reshapes |
| **`SpaceToDepth` (`CRD 8×8`)** | `0` | `40,411,409` | **`+40,411,409`** | **QNN HTP's generic `8×8` CRD kernel costs `2.20×` the savings!** |
| **Total Work Cycles** | `183,358,852` | `210,119,967` | **`+26,761,115` (`+14.59%`)** | Work was relocated to a slow HVX `SpaceToDepth` kernel |

**Key Takeaway**: `kt_crd` decisively proved two facts on live V81 silicon: (1) QNN's `MatMul(transpose_in1=True)` really does burn **`14.14M` wasted cycles** (`18.36M` combined with `Transpose+Reshape`, ~`10%` of the entire `B512` network!), and (2) QNN's signed `SpaceToDepth(CRD, 8×8)` / `DepthToSpace(DCR, 8×8)` kernels cannot profitably replace it — capturing those `18.36M` cycles requires a custom in-Crouton HVX butterfly transpose kernel (Category E, [`NATIVE_V81_BACKEND_DESIGN.md`](NATIVE_V81_BACKEND_DESIGN.md)).

---

## 4. Experiments 3 & 4 — Generalized Multi-Stage All-`O=3` Partitioning & Stage-Isolated Spatial Tiling

### Campaign 4A — Preset A `g_640` (`640×360`, `ALL-71 U16`): All-`O=3` Interior Sub-Partitioning + Exp 3 `b70` Tiling

In the existing 7-stage `A640` partition (`cuts = (0, 4, 8, 61, 65, 69)`), `part3` (`b09..b61`, `5,363` nodes) exceeded QNN's `O=3` stability cliff and was forced to `O=2` (`27.437 ms`). Splitting `part3` at the tiny `120 KiB` `b34` global ViT bottleneck (`cuts = (0, 4, 8, 34, 61, 65, 69)`) produces **8 stages that all fit under `3,000` nodes and compile 100% at `O=3`**, and isolating `part7` (`b70`) allows Exp 3 stage-local **24-row FFN spatial tiling** without triggering global spill hoisting.

Paired V81 results (4 alternating rounds × 16 runs):

| `A640` Candidate | Cuts / Opt Levels | Spill (MiB) | Stage Sum (ms) | Dispatch Ovh (ms) | End-to-End Med (ms) | p95 (ms) | Delta vs 7-Stage | Wins | Raw U16 Exact | Decision |
|---|---|---:|---:|---:|---:|---:|---:|---:|---|---|
| `a640_7stage_ctrl` | `(0,4,8,61,65,69)`, `part3=O=2` (`27.44 ms`) | `0.00` | `79.328` | `+0.678` | `80.006` | `81.389` | `0.000 ms` | — | `True` | Control |
| `a640_8stage_vit_o3` | `(0,4,8,34,61,65,69)`, **ALL 8 `O=3`** (`p3+p4=22.80 ms`) | `0.00` | `74.265` | `+0.675` | `74.940` | `76.326` | `-5.066 ms` (`-6.33%`) | `4/4` | `True` | Superseded by `+tile24` |
| `a640_9stage_all_o3` | `(0,4,8,22,47,61,65,69)`, **ALL 9 `O=3`** | `0.00` | `74.380` | `+0.722` | `75.102` | `75.691` | `-4.905 ms` (`-6.13%`) | `4/4` | `True` | **REJECT** (extra stage overhead) |
| **`a640_8stage_vit_o3_tile24`** | `(0,4,8,34,61,65,69)`, **ALL 8 `O=3` + `b70` 24-row FFN** | **`0.00`** | **`74.235`** | **`+0.649`** | **`74.884`** | **`75.777`** | **`-5.122 ms` (`-6.40%`)** | **`4/4`** | **`True`** | **RETAIN & PROMOTED** |

Per-stage breakdown of promoted **`a640_8stage_vit_o3_tile24`**: `part0=9.179`, `part1=11.182`, `part2=5.038`, `part3=11.426`, `part4=11.481`, `part5=5.043`, `part6=11.163`, `part7=9.662 ms` (compare `part3+part4 = 22.91 ms` at `O=3` vs `27.44 ms` at `O=2`!).

### Campaign 4B — Preset B `g_640` (`640×360`): 3-Stage All-`O=3` + Exp 3 `b30` 24-Row Tiling

Isolating `b00` and `b30` (`cuts = (0, 29)`) cuts monolithic `B640`'s `28.31 MiB` spill by **`-23.75 MiB` (`-83.9%`)** and lets Exp 3 24-row FFN spatial tiling execute strictly inside `part2` (`b30`).

Paired V81 results (4 alternating rounds × 24 runs):

| `B640` Candidate | Cuts / Opt Levels | Spill (MiB) | Stage Sum (ms) | Dispatch Ovh (ms) | End-to-End Med (ms) | p95 (ms) | Delta vs Mono | Wins | Raw U16 Exact | Decision |
|---|---|---:|---:|---:|---:|---:|---:|---:|---|---|
| `b640_base` (monolith) | `O=3` monolith | `28.31` | `20.973` | `0.000` | `20.973` | `21.161` | `0.000 ms` | — | `True` | Control |
| **`b640_3stage_tile24`** | `(0,29)`, **ALL 3 `O=3` + `b30` 24-row FFN** | **`4.56`** | **`20.301`** | **`+0.195`** | **`20.496`** | **`20.801`** | **`-0.476 ms` (`-2.27%`)** | **`4/4`** | **`True`** | **RETAIN & PROMOTED** |
| `b640_5stage_u16iso` | `(0,2,27,29)`, ALL 5 `O=3` | `0.00` | `20.600` | `+0.329` | `20.929` | `21.875` | `-0.044 ms` (`-0.21%`) | `3/4` | `True` | **REJECT** (higher p95, extra handoffs) |

### Campaign 4C — Preset A `g_512` (`512×288`) Negative Control

Paired V81 results (4 alternating rounds × 20 runs):

| `A512` Candidate | Nodes | Spill (MiB) | Median (ms) | p95 (ms) | Delta vs Mono | Wins | Raw U16 Exact | Decision |
|---|---:|---:|---:|---:|---:|---:|---|---|
| `a512_base` (monolith `O=3`) | `6,908` | `14.50` | **`46.674`** | `47.034` | `0.000 ms` | — | `True` | Control (Best) |
| `a512_split_heads` (Exp 5 exact) | `5,720` | `14.38` | `46.854` | `47.153` | `+0.180 ms` (`+0.39%`) | `0/4` | `True` | **REJECT** |
| `a512_8stage_vit_o3` | 8 stages | `3.62` | `48.439` | `49.734` | `+1.765 ms` (`+3.78%`) | `0/4` | `True` | **REJECT** |

**Rule Confirmed**: Lower spill (`14.50 -> 3.62 MiB`) does **not** guarantee lower latency. When monolithic `O=3` already compiles cleanly with moderate spill (`A512`), 7 zero-copy ION stage handoffs (`+0.486 ms` FastRPC overhead + `16.3 MiB` inter-stage DDR traffic) outweigh the spill savings. Partitioning wins decisively when it **unlocks `O=3` over an `O=2` core (`A640`, `B960`)** OR **eliminates massive `>25 MiB` spill (`B640`) with only 2 handoffs (`+0.195 ms`)**.

---

## 5. Experiment 5 — HVX Work Elimination (Exact & Isolated Approximate Tracks)

| Candidate | Track | Graph Effect | V81 Latency (Paired) | Quality / Exactness | Decision & Root Cause |
|---|---|---|---|---|---|
| `split_heads` (`B512` / `A512`) | Exact | `-312` ops (`B512`), `-1,188` ops (`A512`: `6,908 -> 5,720`) | `B512: +0.033 ms (+0.24%)`; `A512: +0.180 ms (+0.39%)` | `0` differing U16 bytes | **REJECT** — QNN HTP already aliases contiguous `StridedSlice` views; `Split` adds no runtime speedup |
| `b_direct_u16_epilogue` | Approx | Remove 4 full/half-res `U8->U16` `Convert` ops | **Compile failed** | N/A | **UNSUPPORTED** — QNN HTP `2.53.0` rejects mixed `U8 -> BatchedQUint16Crouton_TCM` in `q::ConvLayer.opt.apply_residual_scaling` |
| `b_m4_bprep_win1` (`B512`) | Approx | `4,365 -> 2,901` nodes (`-1,464` ops across `b07..10,b20..23`); `L2Norm` cycles `-3.16M` (`44.49M -> 41.33M`), total `-1.71M` | `13.799 vs 13.639 ms` (`+0.160 ms / +1.17%`, `0/4` wins, spill `13.56 -> 13.75 MiB`) | 6-frame real gameplay: **`38.45 dB`** mean PSNR (`min 38.07 dB`, `max_abs_diff = 1.198`, `temporal_delta_mae = 0.0613`) | **REJECT** — slower wall time AND significant quality loss from unifying per-head U8 encodings |
| `a_residual_scale_fold` | Approx | Eliminate 156 `bXX_fskip`/`bXX_askip` `ElementWiseMultiply` ops | Not compiled | Mathematically invalid | **REJECT** — weight inspection showed all 156 tensors are signed per-channel vectors (`[-0.38, +2.23]`) with near-zero `-0.001` entries that blow up `1/alpha` |

---

## 6. Experiment 6 — Persistent Execution, Zero-Copy ION Audit & Extended uDMA

### 6A. Zero-Copy ION & Host Overhead Audit
- Audited `native/universal_hexagon_overlay.cpp` and `native/qnn_partition.hpp`: verified **`0` host `memcpy` bytes** on `1×`, `2×`, and partitioned execution paths (`unified_in_ptr` / `unified_out_ptr` alias `ion_in_u16` / `ion_out_u16` directly, and `QnnPartition` recycles ION intermediate buffers by consumer lifetime).
- Measured exact inter-stage FastRPC + ION handoff cost across partitioned graphs: **`~96 µs / handoff`** (`+0.195 ms` for 2 handoffs on `B640`, `+0.486 ms` for 7 handoffs on `A512`, `+0.649–0.675 ms` for 7 handoffs on `A640`).

### 6B. HTP Persistent Flags (`vtcm_retention` vs `use_extended_udma`) Isolation on `B512` (4 rounds × 24 runs)

| `B512` Context/Graph Flags | Spill (MiB) | Median (ms) | p95 (ms) | Delta vs Base | Wins | Raw U16 Exact | Insight |
|---|---:|---:|---:|---:|---:|---|---|
| `base` (`vtcm_retention=0, use_extended_udma=0`) | `13.56` | `13.540` | `13.780` | `0.000 ms` | — | `True` | Control |
| **`b512_extudma_only`** (`use_extended_udma=1`) | `13.56` | **`13.333`** | **`13.456`** | **`-0.208 ms` (`-1.53%`)** | **`4/4`** | **`True`** | **100% of the win comes from `USE_EXTENDED_UDMA`!** |
| `b512_vtcm_only` (`vtcm_retention=1`) | `13.56` | `13.523` | `13.687` | `-0.017 ms` (`-0.13%`) | `3/4` | `True` | Within noise on single graph; hurts 2-graph chains |
| `b512_vtcm_extudma` (both enabled) | `13.56` | `13.332` | `13.602` | `-0.208 ms` (`-1.54%`) | `4/4` | `True` | Identical median to `extudma_only`, worse p95 |

### 6C. Multi-Graph `B384 → B640` Chain (`< 30 ms` Stretch Goal) & Extended uDMA Sweep

- Initial 2-graph `B384 → B640` chain test (4 alternating rounds × 20 runs):
  - `b384_640_stock` (`vtcm_retention=0, use_extended_udma=0`): **`29.944 ms`** (`p95 = 30.172 ms`, `g384 = 8.832`, `g640 = 21.009`, chain switch overhead `+0.103 ms`) — **clears the `< 30 ms` stretch goal** even with monolithic `B640`.
  - `b384_640_highres_vtcm` (`vtcm_retention=1 + extudma + highres-first`): **`30.492 ms`** (`+0.548 ms / +1.83%`, `0/4` wins, switch overhead `+0.255 ms`) — **REJECT `vtcm_retention`**, because VTCM retention forces eviction/re-acquire stalls when alternating between two graphs.
- Clean steady-clock `use_extended_udma=True` (`vtcm_retention=False`) cross-grid confirmation sweep (4 alternating rounds, 100% raw `U16` byte-exact on every graph):

| Target / Arm | `g_384` (ms) | `g_640` / Single (ms) | Chain / Total Med (ms) | Delta vs Stock | Wins | Exact | Decision |
|---|---:|---:|---:|---:|---:|---|---|
| `A512` `base` | — | `46.826` (`p95=47.036`) | `46.826` | `0.000 ms` | — | `True` | Control |
| `A512` `extudma` | — | `46.832` (`p95=47.053`) | `46.832` | `+0.007 ms` (`+0.01%`) | `2/4` | `True` | Neutral |
| `B384→B640` `stock` (mono `B640`) | `8.729` | `20.845` | `29.697` | `0.000 ms` | — | `True` | Control (`< 30 ms`) |
| `B384→B640` `extudma` (mono `B640`) | **`8.531`** (`-0.20 ms`) | `21.055` (`+0.21 ms`) | `29.864` | `+0.167 ms` (`+0.56%`) | `1/4` | `True` | Mixed (helps `B384`/`B512`, hurts mono `B640`) |
| **`B384→B640` `3stage_extudma`** (`B640` 3-stage `tile24` + `extudma`) | **`8.557`** | **`20.632`** | **`29.392`** | **`-0.304 ms` (`-1.02%`)** | **`3/4`** | **`True`** | **Fastest `2x_384_640` (`< 29.4 ms`)** |

**Extended uDMA Promotion Decision**: `USE_EXTENDED_UDMA` gives a genuine `-0.20 ms` (`-1.5%` to `-2.3%`, 100% byte-exact) speedup on moderate-spill `B384` and `B512` graphs (`13.540 → 13.333 ms`, `4/4` wins), is neutral on `A512` (`+0.007 ms`), and slightly regresses high-spill (`28.3 MiB`) monolithic `B640` (`+0.21 ms`). Because it is not universally positive across monolithic high-spill graphs, **keep `use_extended_udma = false` by default** in `convert_dlss5_weights.py` (opt-in via `session.json` `context_options.use_extended_udma` for `B384`/`B512` or partitioned `B384→B640` bundles).

---

## 7. Full-Resolution `2880×1800` BGRA Temporal & Motion-Reprojection Parity Gate

Both promoted exact optimizations were verified end-to-end through `universal_hexagon_overlay.exe --render-batch` across 6 distinct `2880×1800` real gameplay frames with `temporal = 0.30`, `temporal_reprojection = true`, and continuous inter-frame history (`reset_temporal_per_frame = false`):

| Promoted Candidate vs Control | Resolution & Settings | Byte-Identical Frames | Frame-0 BGRA SHA-256 | Verdict |
|---|---|---:|---|---|
| **`A640` 8-stage All-`O=3` + `b70` 24-row tiling** vs `A640` 7-stage ctrl | `2880×1800`, `temporal=0.30`, reprojection ON | **`6 / 6`** (`0` differing bytes) | `2598c91dfff3903fd5044871a4b355f696b87dad437dc60e6b92f41e898da793` | **PASS** |
| **`B640` 3-stage All-`O=3` + `b30` 24-row tiling** vs `B640` mono ctrl | `2880×1800`, `temporal=0.30`, reprojection ON | **`6 / 6`** (`0` differing bytes) | `33b034ec588f69aa8a011f6d02cf98d4bd2934d420aaa01d2e09c54ab2abfdc5` | **PASS** |

---

## 8. Master Decision Table, Stretch Goals & Remaining V81 Bottlenecks

### Retain / Reject Ledger

| Exp | Candidate | Target | Delta (ms / %) | Spill Δ | Exactness | Decision |
|---|---|---|---:|---:|---|---|
| **1 & §6** | Lifetime IR, Arena Coloring & Resource-DAG Cost Model | All 10 grids | `Spearman=0.9879` | — | Analytic | **RETAINED** (`scripts/dragonfly_v81.py`) |
| **2** | `kt_crd` (`SpaceToDepth(CRD)` $K^T$) | `B512` | `+1.530 ms` (`+11.23%`) | `+0.13 MiB` | Raw U16 Exact | **REJECT** (S2D `+40.4M` > MatMul `-14.1M` cycles) |
| **2** | `vit_kt_fused` (ViT `L2Norm` before transpose) | `B512` | `+0.033 ms` (`+0.24%`) | `0.00 MiB` | Raw U16 Exact | **REJECT** (neutral) |
| **2** | `s2d_qv_d2s` (full Swin S2D/D2S pack/unpack) | `B512` | `+3.034 ms` (`+22.26%`) | `+0.69 MiB` | Raw U16 Exact | **REJECT** |
| **3+4** | **`A640` 8-stage All-`O=3` + `b70` 24-row FFN tiling** | **`A640`** | **`-5.122 ms` (`-6.40%`)** | **`0.00 MiB`** | **Raw U16 + 6/6 BGRA Exact** | **RETAIN & PROMOTED** (`--partition-a640`) |
| **3+4** | **`B640` 3-stage All-`O=3` + `b30` 24-row FFN tiling** | **`B640`** | **`-0.476 ms` (`-2.27%`)** | **`-23.75 MiB`** | **Raw U16 + 6/6 BGRA Exact** | **RETAIN & PROMOTED** (`--partition-b640`) |
| **4** | `A640` 9-stage All-`O=3` | `A640` | `-4.905 ms` (`-6.13%`) | `0.00 MiB` | Raw U16 Exact | **REJECT** (beaten by 8-stage + `tile24`) |
| **4** | `B640` 5-stage U16-isolated | `B640` | `-0.044 ms` (`-0.21%`) | `-28.31 MiB` | Raw U16 Exact | **REJECT** (beaten by 3-stage + `tile24`) |
| **4** | `A512` 8-stage All-`O=3` | `A512` | `+1.765 ms` (`+3.78%`) | `-10.88 MiB` | Raw U16 Exact | **REJECT** (monolith `O=3` wins) |
| **5** | `split_heads` (`StridedSlice -> Split`) | `B512`, `A512` | `+0.24%` / `+0.39%` | `-0.12 MiB` | Raw U16 Exact | **REJECT** |
| **5** | `b_direct_u16_epilogue` (Approx) | `B512` | Compile fail | — | Approx | **UNSUPPORTED** (QNN HTP `2.53.0`) |
| **5** | `b_m4_bprep_win1` (Approx) | `B512` | `+0.160 ms` (`+1.17%`) | `+0.19 MiB` | `38.45 dB` PSNR | **REJECT** |
| **5** | `a_residual_scale_fold` (Approx) | `A512` | N/A | — | Invalid | **REJECT** (signed per-channel vectors) |
| **6** | `vtcm_retention=True` | `B512` / `B384→B640` | `-0.13%` / `+1.83%` | `0.00 MiB` | Raw U16 Exact | **REJECT** (hurts 2-graph switching) |
| **6** | `use_extended_udma=True` (`vtcm_retention=False`) | `B384`/`B512` vs `A512`/mono `B640` | **`-0.20 ms`** (`B384`/`B512`), `+0.01%` (`A512`), `+0.21 ms` (mono `B640`) | `0.00 MiB` | Raw U16 Exact | **OPT-IN ONLY** (not global default; `B384→B640` `3stage_extudma` = **`29.392 ms`**) |

### Stretch-Goal Assessment & Remaining V81 Bottlenecks

| Stretch Goal | Baseline | Best Measured V81 (Exact) | Ideal Resource Floor | Remaining Gap & Root Cause |
|---|---:|---:|---:|---|
| **`B384 → B640 < 30 ms`** | `30.33 ms` | **`29.39 ms`** (`3stage+extudma`) / **`29.70 ms`** (`stock`) | `~16.1 ms` | **ACHIEVED** under signed QNN HTP! |
| **`B512 < 12 ms`** | `13.61 ms` | **`13.33 ms`** | `7.61 ms` | `~44.4%` HVX-bound (`L2Norm=44.5M`, `Softmax=22.9M`, `MatMul t1=14.1M` cycles) |
| **`B640 < 18 ms`** | `21.25 ms` | **`20.50 ms`** | `11.06 ms` | `~44.5%` HVX-bound; requires fused Crouton attention & `Gelu` |
| **`A512 < 40 ms`** | `47.29 ms` | **`46.67 ms`** | `27.87 ms` | `~48.9%` HVX-bound on 71-block `ALL-71 U16` layout + `L2Norm` + `Sigmoid+Mul` |
| **`A640 < 65 ms`** | `80.01 ms` | **`74.88 ms`** | `48.86 ms` | `O=2` cliff eliminated (`-5.12 ms`); remaining gap is pure QNN HVX/layout overhead |

**Conclusion**: Across signed QNN HTP `2.53.0`, every major graph-level win (`A640` 8-stage All-`O=3` + `b70` 24-row tiling `-6.40%`, `B640` 3-stage + `b30` 24-row tiling `-2.27%` / `-23.75 MiB` spill, and `B384→B640 < 30 ms`) has now been extracted and promoted with 100% raw `U16` and `2880×1800` BGRA temporal parity. Reaching the deeper stretch goals (`B512 < 12 ms`, `A512 < 40 ms`, `A640 < 65 ms`) hits the hard wall of QNN HTP's unfused HVX `L2Norm`, `MatMul(transpose_in1=True)` Flat/Crouton bounces (`18.36M` cycles proven in Exp 2), and `Sigmoid+Mul` materializations — which require the Category E signed native V81 backend architected in [`NATIVE_V81_BACKEND_DESIGN.md`](NATIVE_V81_BACKEND_DESIGN.md).

---

## 9. Reproducible Commands

```powershell
# 1. Inspect Tensor Lifetime IR, Static Arena Coloring & Resource-DAG Cost Model
.\.venv\Scripts\python.exe -B -m scripts.dragonfly_v81 models\dlss5_presetb_unified\graphs\g_512 --lifetime-ir --cost-model
.\.venv\Scripts\python.exe -B -m scripts.dragonfly_v81 models\dlss5_preseta_unified\graphs\g_640 --lifetime-ir --cost-model

# 2. Rebuild a user bundle with promoted A640 8-stage All-O=3 + B640 3-stage All-O=3 defaults
.\.venv\Scripts\python.exe -B -m scripts.convert_dlss5_weights --weights "<path_to_nvngx_dlssnr.dll>" --preset both --profile unified

# 3. Run unit tests & full project health / privacy verification
.\.venv\Scripts\python.exe -B -m unittest discover -s tests -v
.\.venv\Scripts\python.exe -B -m scripts.verify_project_health
```
