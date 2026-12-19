# HexEn State of the Art: Optimizing DLSS 5 (`preset-a` & `preset-b`) on Hexagon V81 & Snapdragon X2 Elite Extreme

**Release scope.** Pit Crew keeps the [r12 unified schedules](DISTILLED_EXPERIMENTS.md#unified-conversion-and-promotion). Read the V81 timings as model costs. The [display lab](R13_DISPLAY_LAB.md) measures the additional path to the screen.

> **Living SOTA Document** — Keep only proven, silicon-verified state-of-the-art practices here. When a strictly superior technique or newer QAIRT driver supersedes an entry below, replace the old guidance in place rather than appending obsolete approaches.
>
> **Verified Environment**: Windows 11 ARM64 · Snapdragon X2 Elite Extreme (18 Oryon 3rd-gen CPU cores + 2 shared SME units + Hexagon V81 NPU, `8.0 MB` physical VTCM, 8 HVX threads) · Qualcomm QAIRT `2.53.0.261127` (Windows OS NPU Driver V81 skel + FastRPC `libcdsprpc.dll` ION shared memory) · Real DLSS 5 `preset-b` (`114.14M` params, 31 blocks) & `preset-a` (`145.76M` params, 71 blocks, `WEIGHTS_HT`).

Start with the [project change log](CHANGELOG.md) for shipped defaults, opt-in experiments and validation limits. The December 12 measurements below used the QAIRT 2.53 SDK HTP runtime on the X2 Elite Extreme. Keep those results separate from older system-runtime and game measurements.

---

## 1. Hexagon V81 NPU — Standalone SOTA Playbook

### 1.1 Memory Hierarchy, VTCM (`8.0 MB`), & Bandwidth Discipline
- Use `vtcm_mb = 8` (8,388,608 bytes). Use `opt_level = 3` through 640 on Preset B and 512 on Preset A. The higher-resolution graphs described in §1.3 use per-graph `opt_level = 2`.
- **Keep all 8 HVX hardware threads active (default)**: Do not reduce `NUM_HVX_THREADS`. Silicon scaling on identical `320×192` (`0.00 MB` spill): `hvx=8` = `6.21 ms` (1.00×), `hvx=6` = `7.10 ms` (+14.3%), `hvx=4` = `9.30 ms` (+49.7%).
- **Tight spatial fields beat padded fields**: Avoid arbitrary bottom/right padding when a tighter multiple-of-32 field reaches the same bottleneck pyramid.
  - The earlier `320×192` B and A builds measured 6.11 and 19.80 ms, with 0 and 4.06 MiB of spill allocation respectively. A subsequent A 320 rebuild allocated 10.94 MiB. Record the compiled context with the result because the field dimensions alone do not predict the allocation.
  - `384×224` tight field shares the exact same `(16,24) → (8,12) → (4,8)` bottleneck as `384×256` while cutting `-12.5%` high-res pixels and slashing spill **2×** (`10.4 → 5.06 MB`, `8.31 ms` on Preset B; `6.19 MB` spill, `27.25 ms` on flicker-free `ALL-71 U16` Preset A).
  - `512×288` (`-10%` px vs `512×320`) and `640×360` (`-6.2%` px vs `640×384`, `22.22 ms`) eliminate wasted padding rows on heavy `C=32` stages.
- **HMX `32×32` crouton alignment**: Keep channel widths multiples of 32/64 (`32/64/128/256/512/1024`) and attention `head_dim` in `{32, 64}`. At `C=1024` (`b11..b18` / `b31..b38`), HMX saturates deeply: `100.7M` params execute in only **`0.76 ms`** (`W4`) at `384×224` and **`0.95 ms`** at `640×360`.

### 1.2 Quantization & Numerical Fidelity (Zero-Op Algebraic Shaping)
- **Native Hexagon V81 `W4` weights via `BW_AXIS_SCALE_OFFSET`**:
  - `QNN_DATATYPE_SFIXED_POINT_4` (`0x304`) is rejected (`QNN=7004`).
  - **SOTA encoding**: Store `int8` codes in `[-7, +7]` inside `QNN_DATATYPE_SFIXED_POINT_8` and attach `QNN_QUANTIZATION_ENCODING_BW_AXIS_SCALE_OFFSET` with `bitwidth = 4`, `axis = 3`, plus **per-output-channel MSE-optimal clipping** (17-step grid search over `alpha ∈ [0.60, 1.00]`).
  - Impact on 100.7M-param `C=1024` ViT: **`1.86×` faster** (`1.41 → 0.76 ms` @ 384; `1.60 → 0.95 ms` @ 640 with `0.00 MB` spill) and **`-50.6 MB`** smaller `context.bin`.
- **100%-Exact Split-Alpha Per-Tensor SmoothQuant (`D_k`, zero runtime ops)**:
  - DLSS 5 exhibits severe per-channel residual outliers (`30.15×` in `b01_fadd`, `25.51×` in `b01_end/b02_in`, `12.78×` in `b02_fadd`, `8.11×` in `b02_end`, `5.80×` in `b00_end`).
  - Absorb per-stage diagonal channel scalings `D_k` algebraically into `W_lift`, `ffn_scale`, `attn_scale`, `W1/W2/Wq/Wk/Wv/Wproj`, `down/up/merge`, and `head` (`>143 dB` FP32-exact, zero added ops).
  - **Split-alpha rule**: Use `alpha_w8 = 0.65` on `W8` blocks and `alpha_vit = 0.0` (for `W4` ViT) or `0.25` (for `W8` ViT) so 4-bit ViT weights are never distorted by large channel ratios.
- **Full-Resolution Merge-Scale Folding (`m30` / `m70` `sc_in`) & Asymmetry Rule**:
  - Fold the full-resolution upsampled decoder branch scale `sc_in` (`32ch`) backward into the final half-resolution decoder block (`b29` on Preset B / `b69` on Preset A: `wproj`, `attn_scale`, `w2`/`w23`, `ffn_scale`, and incoming `m29`/`m66` scales). This eliminates the full-resolution `[1, fh, fw, 32]` `m_umul` node (`-0.17 to -0.72 ms` across resolutions) while tightening `b29`/`b69` `U8` ranges with **`0.00 dB` FP32 error** (`>143 dB`).
  - **Asymmetry invariant — NEVER fold `sc_ad_eq` backwards into `b00`**: After SmoothQuant, `sc_ad_eq = sc_ad_raw * (D["m70_madd"] / D["b00_end"])` carries up to a `6.58×` channel ratio. Folding `sc_ad_eq` backwards into `b00` undoes SmoothQuant on `U8` `b00_proj_c` (`scale 0.0145 → 0.0954`) and `m70_skc`, costing `-3.75 dB` on dark scenes and `+0.63 MB` spill. Always fold **`sc_in` only** and keep `m30_smul`/`m70_smul` explicit.
- **Zero-Op Per-Head `Q_h / K_h` Dynamic-Range Equilibration**:
  - Because `q_all = x @ W_q` and `k_all = x @ W_k` share a single per-tensor `U8` activation encoding across all `H` attention heads before `StridedSlice → L2Norm`, quiet heads suffer up to `4×` coarse `U8` step error while `L2Norm` is strictly scale-invariant (`(c_h · q_h) / ||c_h · q_h||_2 = q_h / ||q_h||_2` for `c_h > 0`).
  - Scaling each `32`-column head slice of `W_q` and `W_k` so every head peaks at the block's maximum head amplitude (`clip(max_all / max_h, 0.25, 4.0)`) gives every head full `[0..255]` `U8` dynamic range before `L2Norm` at **zero runtime cost** (`>143 dB` FP32-exact).
- **Depth vs Activation Bitwidth Law (`31`-Block Preset B `U8` vs `71`-Block Preset A `ALL-71 U16`)**:
  - **31-block Preset B**: With SmoothQuant active, run `b03..b30` entirely in `U8` activations AND `U8` residual skips (`zero` `U8↔U16` `Convert` ops!), plus `b00` FFN & Attention in `U8`. Keep only 1/4-area `b01..b02` FFN in `U16` and `b00` skip wire in `U16` (`4%` range margin -> `40.4 dB` avg, `±1/255` single-LSB dither `p99 = 2.31 / 255`).
  - **71-block Preset A (`WEIGHTS_HT`)**: Because 71 blocks (`142` cascaded residual FFN + Swin/ViT stages + 10 high-beta `C=32` 1-head Swin softmaxes) amplify `U8` quantization steps `28.7×` (`±1/255` dither `p99 = 8.53 / 255`, `max = 27.48 / 255`, `31.56 dB` collapse on `g_384`), **all 71 blocks must run in `U16` activations (`W8A16` on `C=512..32` + `W4A16-MSE` on `C=1024` ViT, `10%` range margin)** — cutting `±1/255` flicker **`16.4×`** (`p99 = 0.31–0.52 / 255`, `max = 1.25–2.13 / 255` — **`4.4×` cleaner than Preset B** and matching exact FP32!) with zero extra weight bytes (`356.6 MB` 3-graph `context.bin`). Even leaving just `b00` & `b70` in `U8` drops dark-scene PSNR `-4.9 dB` and raises dither `p99` `6.6×`.
- **Keep input `x0` as `U16` (not `U8` on-chip lift) when maximum PSNR matters**:
  - Quantizing Gaussian PCG `noise3` (`[-4, +4]`) to `U8` before `W_lift` loses `-1.9 dB` across all scenes and doubles first-stage spill (`12.5` vs `5.06 MB`), while Oryon NEON FP16 `W_lift → U16` into zero-copy ION memory costs only `~0.26–0.41 ms`.
- **Dedicated pre-cancellation `W16A16` head calibration**:
  - Distribute `W_head` (`32×4`) across final block skip (`skhd`) and projection (`prhd`) in `W16A16` (with explicit `Convert(U8 → U16)` before `Conv2d`). Calibrate `skhd` and `prhd` ranges *separately* from post-cancellation `head_c` (pre-cancellation magnitudes are up to `10×` larger).

### 1.3 Operator & Graph Shaping for HTP `O=3`

The [Swin strip autotuner](NPU_STRIP_TUNING.md) compares independent
encoder and decoder schedules against the installed ladder and an
isolated control on Preset B 384 and Preset A 512.
Its [FFN mode](NPU_FFN_TUNING.md) tests residual bands and skip lifetimes
and reports logical activation peaks separately from compiler spill allocations.

See [Preset B attention scheduling](PRESET_B_NPU_KERNELS.md) for the default
320 two-row schedule, the 800 µs polling exception for that graph in 2× mode,
exact input reuse, and the impact of compilation order on timings.

**At A512, tune the last FFN together with decoder attention.** On the V81, four-row attention strips with a merged 16-row spatial FFN reduced isolated graph median time from 47.083 to 46.501 ms and p95 from 47.320 to 46.785 ms. Six alternating rounds used 60 calls per candidate, and all 24 raw U16 probes matched stock. The lower-spill 24-row alternative was slower. Preserve the calibrated U16 activation and accumulation order. See the [band comparison](NPU_FFN_TUNING.md) before extrapolating to a complete context or making energy claims.

**Use a fresh stock control before crediting a graph change.** On December 12, six rotated rounds of 70 A 320 executions per arm gave the following results. All runs used the same SDK HTP runtime, fixed 1,000 µs polling and zero-copy ION. Times cover QNN execution only.

| A 320 context | Median | p95 | Compiler spill buffer |
| --- | ---: | ---: | ---: |
| Earlier five-graph stock | 23.612 ms | 23.845 ms | 4.06 MiB |
| Fresh single-graph stock | 20.929 ms | 21.134 ms | 10.94 MiB |
| Fresh two-graph narrow | 20.903 ms | 21.108 ms | 10.94 MiB |

The stock rebuild matched the earlier graph on **24 of 24 U16 outputs** and cut median time by 11.4%. Narrow changed the arithmetic and was only 0.026 ms faster than fresh stock. Graph grouping differed, so the cause of the rebuild gain remains open. Match context layout, runtime, power policy and input set when testing the next kernel.

**Keep the original Swin QK schedule.** In the B 384 whole-model comparison, strip-local projection with delayed V reduced the logical peak of the attention section from 11.625 to 6.375 MiB. HTP allocated 5 MiB of spill in both builds. Median time rose from 8.785 to 8.849 ms and p95 from 9.401 to 10.192 ms. The logical peak and the spill buffer are separate quantities. Neither measures DRAM traffic. Use [whole-graph comparisons and parity checks](ATTENTION_MODES.md#swin-qk-and-memory) before adopting a scheduling change.

**Keep global attention selectable.** Stock remains the default. For a fidelity trial, `--attention narrow` saturates the existing QK output quantizer near ±3 with no added nodes. `--attention clipped` adds one clamp per global block. Both preserve windowed attention, the learned prior, the original head temperatures and the B/A activation widths. Do not extend the clamp to Swin. A 512 window weight error increased in the isolated test.

| B 384 global mode | Mean reset RGB PSNR | QNN median / p95 | Spill buffer |
| --- | ---: | ---: | ---: |
| Stock | 45.61 dB | 8.723 / 8.869 ms | 5 MiB |
| Narrow | 46.70 dB | 8.679 / 8.875 ms | 5 MiB |
| Clipped | 46.69 dB | 8.746 / 8.931 ms | 5 MiB |

The [reference comparison](ATTENTION_MODES.md#reference-fidelity) covered 20 frame-derived inputs from four scenes. Narrow improved 18 of 20 B 384 frames, with a worst regression of 0.30 dB. This measures proxy RGB after the 31-block network and reset epilogue, before temporal blending and upsampling. Preset A has timing and attention-weight data only. Keep the optional arithmetic separate from the stock FP32 algebraic equivalence check.


- **Single-op native `Gelu(0.61400 · x) · 2.91784` on `U8` FFN blocks ONLY (Always Use `Sigmoid+Mul` on `U16` FFN blocks)**:
  - On `U8` FFN blocks (31-block Preset B), native `Gelu` matches DLSS 5 `cubic_silu` **+4.05 dB closer** (`52.40` vs `48.35 dB` FP32 mean) than 2-op `Sigmoid+Mul` while cutting `b00` latency `-24.2%` vs `U16`.
  - **QNN HTP `U16 Gelu` silicon pitfall**: Never use native `Gelu` on `UFIXED_POINT_16` tensors — on live Hexagon V81, QNN HTP's `U16 Gelu` loses `-1.69 to -4.05 dB` on real scenes (`30.59 vs 34.64 dB` on `gears`) with zero speedup (`27.29 vs 27.33 ms`). Always use 2-op `Sigmoid+Mul` on all `U16` FFN blocks (`b01..b02` on Preset B; all 71 blocks on Preset A).
- **Exact `Softmax(beta = temperature)` + `L2Norm(axis=3, eps=1e-6)`**:
  - Fold `temperature` directly into QNN `Softmax.beta` and pre-divide `prior / temperature` statically. Use native `L2Norm` for cosine Q/K normalization.
- **Batch-1 Window Attention, Exact-Divisor Strips, & Hybrid `M4_bprep_win1` (`C>=256`)**:
  - Never reshape/transpose attention tensors with `batch > 1` and `dim1 = 64` (e.g., `[n_win, 64, heads, 32]`) — triggers HTP `optim_extfunc.cc` `bad concat` errors (`60 != 64`). Always keep `MatMul` strictly `batch = 1` (`[1, cur_nwin, 64, 32]`).
  - **Crouton-Native Per-Head (`C <= 128`) vs `M4_bprep_win1` (`C >= 256`)**:
    - On **`C = 32 / 64 / 128`** (larger spatial maps), keep per-head crouton-native `[1, h, w, 32]` layout — flat `[1, h*w, heads, 32]` destroys 2D `8×8×32` crouton tiling (`1.78×–2.98×` slower).
    - On **`C = 256 / 512`** (`8–16` heads at `16×24` / `8×12`), **`M4_bprep_win1`** (1 batched `L2Norm` + 1 `Pad` + 1 channel-wide window-pack transpose `[nh, 8, nw, 8*C] → [1, n_win, 64, C]` + exact per-head batch-1 `MatMul/Softmax(beta=temp_h)/MatMul` + 1 unpack transpose + 1 unpad) matches per-head speed (`107 vs 106 µs`), preserves exact per-head `Softmax` temperatures, and slashes 71-block `preset-a` from **`12,844 → 6,747` QNN nodes** — keeping VTCM spill identical to 31-block `preset-b` (`0.00 MB` @ 320, `5.06 MB` @ 384, `13.75 MB` @ 512).
  - On high-res `C=32` blocks (`nh * nw > 256`), chunk window rows cleanly to avoid both HTP `O=3` VTCM spills and strip-concat fragmentation:
    - **Preset B (U8)** uses two full-resolution window rows for new W4 320 builds. For the standard B 384 encoder keep four rows and use three in the decoder. Retain the existing high-resolution strip limits below.
    - **Preset A (`ALL-71 U16`, 71 blocks)**: use **`c32_strip_max_win = 384` + `balanced_strips = True`** (`coarse384`, keeping `C=64` at `320`). Matched 4-section `384×224 → 512×288` profiling proved `s3_mid_enc_128_256` (`1.57×`, `0.00 MB`) and `s4_deep_512_vit` (`1.63×`, `0.00 MB`) scale sub-linearly while `s1_enc_hi` (`1.87×`, `48.62 MB`) and `s2_dec_hi` (`1.78×`, `49.56 MB`) owned 100% of the spill cliff. Switching `192 → 384` with balanced prime-row strips (`b00`: `12→6` strips, shifted prime `nh=37` `b70`: `19→8` strips) cut `s1_enc_hi` `15.55 → 14.05 ms` (`48.62 → 1.81 MB`), `s2_dec_hi` `15.48 → 15.11 ms` (`49.56 → 17.25 MB`), and full 71-block `g_512` from `7,345 → 6,680` nodes, **`48.88 → 17.25 MiB` spill (`-64.7%`)**, and **`53.85 → 51.63 ms` standalone (`52.33 ms` in 3-graph ladder; `2x_512`: `108.19 → 105.62 ms`)** with **100% bit-exact SHA-256 (`7e84a0fe...`)**.
- **Per-Head Convex-Hull `V_h` Attention Bound (Use on 71-Block Preset A; Omit on 31-Block Preset B)**:
  - Because `at_h = Softmax(lg_h) @ V_h` is a convex combination of `V_h`, deep 71-block `preset-a` otherwise suffers unseen-scene `at_h` clipping (`+162%` overflow). Setting `range(at_h) = union(range(at_h), range(V_h))` per head (`b{bi}_vh{hi}`) eliminates overflows while tightening quiet heads `3.0×–4.5×` vs whole-block `range(v_all)` (`+3.8–5.3 dB` on Preset A, `0` ops).
  - Conversely, shallower 31-block `preset-b` experiences negligible unseen-scene overflow and achieves **`+2.4 to +3.0 dB` higher dark-shadow PSNR** *without* `V`-bound expansion (keeping `U8` `at_h` scales maximally tight).
- **Keep `C=512` Weights at `W8` (Reserve `W4-MSE` for `C=1024` ViT)**:
  - Full 71-block silicon verification proved `W4` on `C=512` dense convs gives zero end-to-end speedup (`15.14 vs 15.03 ms`) while costing `-1.42 dB` (`W4` on `group=8` convs is actively slower than `W8`; `W4` on `C=256` costs `-4.0 dB`). Keep `W4-MSE` exclusively on the `100.7M` `C=1024` ViT (`--wbits-512 4` opt-in only for disk savings).
- **Lossless FFN Expert & CLE Fusions**:
  - Fuse multi-expert `C=64/128/256` FFNs into single `W1_cat` and `W23 = blkdiag(w2_e) @ w3` `1×1` convs; fold `1.05`/`0.614` gain scales into `W1`/`W2`; apply Cross-Layer Equalization (CLE) on `Wv ↔ Wproj` and `C=512` split-FFN pairs.
- **High-Res QNN HTP Compile & VTCM Strip-Cap Law (`O=2` vs. `O=3` / `O=1`)**:
  - **`O=3` (`FINALIZE_OPTIMIZATION_FLAG = 3.0`) Super-Quadratic Cliff**: On 31-block Preset B, `O=3` finalize jumps `2.74×` from `512` (`165 s`) → `640` (`452 s`) and exceeds `1200 s` at `>= 960`. On 71-block Preset A (`~155–200 s` host `graphAddNode` alone), `O=3` hits `589–599 s` at `512` and exceeds `1200 s` at `640`.
  - **`O=1` Skips VTCM Spill Scheduling**: Compiling Preset A `g_640` at `O=1` dumps `549.3 MB` DDR spill traffic (`71.62 MiB` spill buffer) and crawls at **`284.99 ms`**.
  - **SOTA Rule — Per-Graph `O=2` + VTCM-Resident Swin Strips (`cur_nwin <= 360..384`, `< 2.9 MB < 8 MB` VTCM), All-`O=3` Multi-Stage Partitioning on `A640` & `B640`, and Heterogeneous `O=3` Boundary + `O=2` Core Partitioning on `B960`**: Keeping `O=3` on standard real-time graphs (`320..512`) and partitioning high-res `A640`, `B640`, and `B960` over zero-copy ION edges (`native/qnn_partition.hpp`, with consumer-lifetime ION reuse and stage-granular Async cut-abort `--partition-cut-abort`):
    - **Preset A `g_640` (`640×360`, 8-stage All-`O=3` + `b70` 24-row FFN tiling, `cuts = (0, 4, 8, 34, 61, 65, 69)`, `--partition-a640`, default ON)**: Splits the former `O=2` `part3` core at the `120 KiB` `b34` ViT bottleneck so all 8 stages compile at `O=3`, cutting paired end-to-end latency **`80.01 → 74.88 ms`** (`75.78 ms` p95, **`-5.12 ms / -6.40%`** vs 7-stage `O=3+O=2` control and **`-39.4%` vs `123.55 ms` monolithic `O=2`**, `4/4` wins, `0.00 MiB` spill, 100% bit-exact raw `U16` and `6/6` `2880×1800` BGRA temporal-reprojection parity; see [`DISTILLED_EXPERIMENTS.md`](DISTILLED_EXPERIMENTS.md)).
    - **Preset B `g_640` (`640×360`, 3-stage All-`O=3` + `b30` 24-row FFN tiling, `cuts = (0, 29)`, `--partition-b640`, default ON)**: Isolates `b00` and `b30`, slashing spill **`28.31 → 4.56 MiB` (`-83.9%`)** and cutting paired latency **`20.97 → 20.50 ms`** (`20.80 ms` p95, **`-0.48 ms / -2.27%`**, `4/4` wins, 100% bit-exact raw `U16` and `6/6` `2880×1800` BGRA temporal-reprojection parity).
    - **Preset B `g_960` (`960×540` `W8-HQ`, 5-stage `O=3` boundary + `O=2` core, `cuts = (0, 2, 27, 29)`, `--partition-b960`, default ON)**: **`91.42 → 49.73 ms`** (`50.56 ms` p95, **`-45.60%` / `1.838×`**, `4/4` paired wins, **`44.94 → 3.88 MiB` spill (`11.6×` less spill)**, 100% bit-exact raw `U16` SHA-256).
    - On Preset A `448×256`, the `e2d4` outer strip schedule (`b00=2`, `b70=4`) is likewise enabled by default (`STOCK_SCHEDULES["a448"] = "e2d4"`).
    - **Do NOT partition `A512`**: When monolithic `O=3` already compiles cleanly (`46.67 ms`, `14.50 MiB` spill), 8-stage partitioning cuts spill (`3.62 MiB`) but **regresses latency `+1.77 ms` (`+3.78%`)** due to 7 zero-copy ION stage handoffs (`~96 µs`/handoff + `16.3 MiB` inter-stage DDR traffic).
- **[Dragonfly V81 layout, lifetime IR, & `llama.cpp` distilled V81 studies](DRAGONFLY_V81_STUDY.md)** (see also [`LLAMA_DISTILLED_STUDY.md`](LLAMA_DISTILLED_STUDY.md), [`DISTILLED_TRANSFER_MATRIX.md`](DISTILLED_TRANSFER_MATRIX.md), [`DISTILLED_EXPERIMENTS.md`](DISTILLED_EXPERIMENTS.md), and [`NATIVE_V81_BACKEND_DESIGN.md`](NATIVE_V81_BACKEND_DESIGN.md))
  - The four O3 controls attribute 5.51–9.71% of timeline cycles to QK layout work and 0.50–0.69% to PV. Rank-4 `SpaceToDepth(CRD, 8×8)` $K^T$ packing (`kt_crd`) proved on signed V81 profiles that eliminating `MatMul(transpose_in1=True)` really saves **`-18.36M` cycles** (`MatMul -14.14M [-28.8%]`, `Transpose -2.25M`, `Reshape -1.96M`), but QNN HTP's generic `SpaceToDepth(CRD)` kernel costs `+40.41M` cycles (`+11.23%` slower) — proving that capturing this win requires a custom signed native V81 butterfly kernel.
  - Keep the rank-five transpose guard. The tested B512 window pack plus K transpose raised latency from 13.46 to 22.36 ms. Use `scripts/dragonfly_v81.py --lifetime-ir --cost-model` (`Spearman = 0.9879`) to screen candidates before expensive compiles.
- **Graph Size Limit (`>8,000` nodes) — Multi-Graph Chaining Beats Super-Graphs**:
  - Concatenating two 31-block passes (`~8,200–8,950` nodes) inside one QNN graph degrades HTP's `O=3` greedy sequencer (`+2.2 to +12.4 ms` extra VTCM spill/fill). Compile crisp `1×` graphs into **one multi-graph `context.bin`** and chain `Pass 1 → NEON delta bridge → Pass 2` over zero-copy ION buffers (`rpc_polling_us = 9999`, `<60 µs` dispatch).
- **Fast Pre-Finalize Graph Construction (`7.9×–28.3×` Faster Build)**:
  - Pre-build `Qnn_Tensor_t` structs once in a flat `std::vector` (indexed by `id - 1` instead of `std::unordered_map<std::string, ...>` string lookups per node) and stream `weights.bin` smoothly; cuts `qnnGraph_create` pre-finalize host overhead by **`7.9×–28.3×`** and halves end-to-end 5-graph ladder compile time (`~38+ min → 17.7 min`).

### 1.4 QAIRT `2.53.0.261127` (Windows ARM64) Verified Flag, ION, & Skel Matrix
- **Keep `ADSP_LIBRARY_PATH` unset (use Windows OS NPU Driver V81 skel, NOT SDK `unsigned/libQnnHtpV81Skel.so`)**: The unsigned SDK skel executes **`+0.32 to +1.35 ms` slower per pass** across every resolution (`6.47 vs 6.00 ms` @ 320, `8.65 vs 8.31 ms` @ 384, `24.16 vs 22.22 ms` @ 640), and its weight-shared binaries are rejected by the faster OS driver skel (`QNN=1002`).
- **Zero-Copy FastRPC Cached ION Shared Memory (`libcdsprpc.dll` + `QNN_MEM_TYPE_ION`)**:
  - Dynamically load `rpcmem_alloc(RPCMEM_HEAP_ID_SYSTEM = 25, RPCMEM_DEFAULT_FLAGS = 1, bytes)` + `rpcmem_to_fd` from `C:\Windows\System32\libcdsprpc.dll` and register every graph input/output buffer via `QnnMem_register` (`QNN_MEM_TYPE_ION`).
  - Eliminates per-execute FastRPC copy-in / copy-out marshaling of `x0_u16` (`up to 14.7 MB` @ `640×360`) and `out_u16` across both `1×` and `2×` passes while keeping CPU NEON reads/writes L1/L2-cached (`flags = 1`).

| Option / Feature | Status on Windows ARM64 QAIRT `2.53.0.261127` | Action |
| :--- | :--- | :--- |
| `VTCM_SIZE_IN_MB = 8`, `FINALIZE_OPTIMIZATION_FLAG = 3.0` (8-stage All-`O=3` `QnnPartition` on `PA 640`, 3-stage All-`O=3` `QnnPartition` on `PB 640`, 5-stage `O=3+O=2` `QnnPartition` on `PB 960`; `O=2` on monolithic `>640`) | **Essential** (`--partition-a640` cuts `PA 640` `80.01 → 74.88 ms` [`-6.4%` vs 7-stage, `-39.4%` vs mono `O=2`], `0.00 MiB` spill; `--partition-b640` cuts `PB 640` `20.97 → 20.50 ms`, spill `28.3 → 4.6 MiB`; `--partition-b960` cuts `PB 960` `91.42 → 49.73 ms`; validated via `dragonfly_v81 --lint --cost-model`) | Always enable |
| `DCVS_V3` MAX BURST (`sleep_latency_us = 10`) + `RPC_POLLING_TIME = 1000` (+ NPU coordinator wakeup QoS) | **Essential SOTA** (`-82.5%` QNN spin CPU & `-3.45 to -4.54 W` SoC vs `9999 µs`; keep `>= 200 µs` to avoid the `< 200 µs` `+0.77–0.95 ms` FastRPC fast-poll cliff; must be set *after* `contextCreateFromBinary`) | Always enable (`--rpc-polling-us 9999` for legacy) |
| `HMX_TIMEOUT_INTERVAL_US = 30000` (`POWER_CONFIGOPTION_HMX_TIMEOUT_INTERVAL_US`) | **Works (`2.53.0`; keeps HMX power rails warm across 60 FPS `16.6 ms` game frames)** | Always enable |
| Zero-Copy FastRPC Cached ION (`rpcmem_alloc(25, 1)` + `QNN_MEM_TYPE_ION`) | **Works (`0` FastRPC copy marshaling; cached ARM64 NEON writes/reads)** | Always enable |
| `ENABLE_DLBC` (`option 4`, lossless activation bandwidth compression) | **Works 100% bit-exact PSNR (`-0.10 to -0.70 ms` faster on heavy spill graphs `384..640`; on light-spill Preset A `g_320` (`4.06 MiB` buffer / `4.69 MiB` spill traffic vs `110 MB` weight reads), 120-run A/B proved bit-exact SHA-256 `3129d5d2...` but `+0.39 to +0.55 ms` slower: `20.10–20.14` vs `20.53–20.65 ms`)** | Enable on `rk != "320"` (`dlbc = false` on both Preset B & Preset A `g_320`) |
| `BW_AXIS_SCALE_OFFSET` (`bitwidth=4` in `SFIXED_POINT_8`) | **Works (`1.86×` ViT speedup, `-51 MB`)** | Use for W4 ViT |
| Multi-graph `context.bin` (`weight_sharing = false`, OS driver skel) | **Works (`0.0 ms` live switch, `1.04–1.21 s` load, fastest execution)** | Use for unified 1×+2× ladders |
| **`ADAPTIVE_POLLING_TIME` (`option 13`)** | **SEVERE REGRESSION (`+10.2 ms` / `2.23×` slower: `8.3 → 18.5 ms`!)** | **NEVER enable** |
| `ENABLE_PREDICATION`, `ASSUME_SAME_QUANT`, `SHARE_IO_BUFFER`, `CACHED_WEIGHTS`, `NUM_CORES = 2` | **No-op / noise (`±0.03 ms`)** | Omit for simplicity |
| `VTCM_RETENTION` (`opt 2`) | **Neutral on single graph (`-0.017 ms`), REGRESSION (`+1.83%`) on multi-graph switching (`B384→B640`) due to VTCM eviction stalls** | **Do not enable** |
| `USE_EXTENDED_UDMA` (`ctx opt 11`) | **100% bit-exact `-0.20 ms` (`-1.5%` to `-2.3%`) on `B384`/`B512` (`B384→B640` 3-stage: `29.39 ms`), neutral on `A512` (`+0.01%`), `+0.21 ms` on high-spill monolithic `B640`** | Opt-in only (not global default) |
| `WEIGHT_SHARING_ENABLED = true` / `INIT_ACCELERATION = true` | **OS driver skel: rejected (`QNN=5007` / API fallback); SDK `unsigned` skel: `+0.3–1.35 ms` slower** | Wait for Windows OS NPU driver skel update |
| `QnnTensor_createContextTensor`, `ENABLE_DLBC_WEIGHTS` (`opt 5`), `ENABLE_SPARSE_WEIGHTS_COMPRESSION` (`opt 6`), `ENABLE_SLC_ALLOCATOR` (`opt 7`), `GRAPH_SPLITTING_CONFIGS`, `REFERENCE_WEIGHT_SHARING` | **Rejected (`QNN=6000` / `1000`, both online and `offline_v81_device`)** | Do not enable |
| `QNN_PROFILE_LEVEL_DETAILED` | **Fails (`err 6006`)** | Use host QPC wall timing + `compile.json` DDR summary |

---

## 2. Snapdragon X2 Elite Extreme Platform — Standalone SOTA Playbook

### 2.1 Oryon ARM64 CPU & Zero-Contention Game Coexistence
- **Keep neural work off Adreno.** Hexagon executes the network and Oryon handles the pixel kernels. The overlay still uses capture, shared memory, texture upload and DirectComposition. Measure game frame times and presentation separately before claiming an overhead figure.
- **Game-Friendly CPU Scheduling**: Run overlay capture/worker/NPU-bridge threads at **`THREAD_PRIORITY_BELOW_NORMAL`** using **`4–8` Oryon cores** (leaving `10–14` of the 18 Oryon cores completely free for game simulation/render threads; `<3–5%` total CPU).
- **x64-Emulated Python OpenBLAS Thread Guard**: When running calibration / weight export under x64 Python on Windows ARM64, cap `OPENBLAS_NUM_THREADS=4` (`OMP_NUM_THREADS=4`, `MKL_NUM_THREADS=4`) — default 18-thread OpenBLAS causes severe user-space spinlock thrashing on small `[H*W, 32..512]` GEMMs.
- **Compiler Flags**: Build native ARM64 binaries with `aarch64-w64-mingw32-clang++ -std=c++17 -O3 -ffp-contract=off -static -march=armv8.6-a+fp16+dotprod+i8mm`.
- **ARM64 NEON FP16 Vectorized Hot Paths (Proven `1.9×–9.0×` Faster Than FP32, SVE2, & SME)**:
  - **FP16 `4×32` register-tiled GEMM** (`vfmaq_laneq_f16`) for `W_lift` (`16→32`) writing directly into zero-copy ION `x0_u16` — lifts `384×224` in **`0.26 ms`** (`640×360` in **`0.53 ms`**, 8T).
  - **Vectorized `vld4q_u16` + Degree-3 Minimax Polynomial Sigmoid Decoder**: Dequantizes 4-channel `out_u16` from ION memory, evaluates gate `σ(g)` in SIMD without scalar `std::exp`, and applies static-pixel EMA stabilization in **`0.14–0.21 ms`** (`2×` faster than scalar decode).
  - **8-Wide FP16 Rolling-2-Row NEON Surface-Match Bilinear Compositor** (`float16x8_t`, precomputed `(idx, f)` row/col tables): Processes 8 RGB pixels per SIMD instruction (half the registers/ops of 4-wide FP32) into cached BGRA memory in **`1.23–1.41 ms` @ `2880×1800`** (down from `1.92–2.47 ms`).
  - **8-Wide FP16 Rolling-2-Row NEON 4-Tap 3-Channel RGB Joint Bilateral Upsample (RGB-JBU)**: Preserves razor-sharp isoluminant edges with zero color halos in **`1.80–1.88 ms` @ `2880×1800`** (down from `3.48–3.72 ms` — **faster than the previous Fast bilinear mode!**).
  - **Cached-Axis + 0-ULP Bit-Exact FP32 NEON Mixed-Res `2×` Delta Bridge (`apply_delta_and_lift_pass2`)**: Caches `(x0*3, x1*3, wx, wx0)` and `(y0, y1, wy, wy0)` once per preset switch (`BridgeAxisCache`) and runs strict IEEE-754 `-ffp-contract=off` 4-pixel NEON bilinear interpolation + `[0, 1]` clamp, cutting `2x_320_384` `bridge_interp_ms` at `2880×1800` moving frames **`0.157 → 0.080 ms` (`1.97×`)**, `p95` **`0.265 → 0.113 ms` (`2.35×`)**, and `bridge_total_ms` **`0.595 → 0.485 ms`** with `0`-bit FNV-1a delta vs scalar.
  - **1D Row/Col High-Pass Luma-Gradient Pan Alignment + 2D Sparse SAD Verification**: Tracks global camera pan between async NPU updates in **`~0.06 ms`**.
- **NEON composition.** Reuse horizontal indices, use contiguous loads with table lookups when the source span permits, and retain the general gather at wider spans. Round the signed correction before saturating the sum with the original pixel. In the [paired compositor test](COMPOSITOR.md), eight threads at 2880×1800 with a 384×224 grid reduced Surface Match median / p95 from 0.766 / 0.943 to 0.670 / 0.824 ms. The worst textured-scene channel error was one 8-bit level. Four threads used fewer aggregate CPU cycles. Choose by the frame budget and verify power separately.

- **Oryon ARM SVE2 & SME Silicon Ground Truth (Keep Overlay CPU Paths on Per-Core FP16 NEON!)**:
  - **Hardware ISA (`IsProcessorFeaturePresent` + `RDVL`/`RDSVL`)**: `SVE2 = YES`, `SVE_I8MM = YES`, `SVE_F64MM = YES`, **`SVE VL = 128-bit (16 B)`**; `SME = YES`, **`SME SVL = 512-bit (64 B)`**, `SME2 = NO`, `SME_FA64 = NO`, `SME_F16F16 = NO`, `SME_F32F32 = NO`.
  - **Shared SME Coprocessor Topology**: Dense FP32 `[245760×32×128]` SME `FMOPA` scales `1T: 0.73 TFLOPS` → **`18T: 1.46 TFLOPS` = exact `2.0×` of `1T`** (`INT8` `SMOPA`: `1.42 → 1.83 TOPS`). The 18 Oryon cores share **2 SME coprocessor units** (`~0.73 TFLOPS` FP32 each).
  - **Live Overlay CPU Hot-Path Comparison (`max_diff <= 1`)**:

    | Overlay CPU Kernel (`2880×1800`, 8 Oryon Threads) | SOTA 8-Wide FP16 NEON (`128b` per-core) | 4-Wide FP32 NEON (`128b` per-core) | Non-Streaming SVE2 (`128b` gather) | Streaming SVE / SME (`512b`, 2 shared units) | Verdict |
    | :--- | :---: | :---: | :---: | :---: | :--- |
    | `compose_fast` (`2880×1800`) | **`1.18–1.38 ms`** | `1.92 ms` | `2.83 ms` | `7.90 ms` | **8-Wide FP16 NEON** |
    | `compose_jbu` (`2880×1800`) | **`1.82–1.96 ms`** | `3.48 ms` | `5.24 ms` | `12.53 ms` | **8-Wide FP16 NEON** |
    | `W_lift + U16` (`384×224`) | **`0.263 ms`** (FP16 FMA) | — | — | `1.804 ms` (FP32 `FMOPA`) | **FP16 NEON** |

### 2.2 FastRPC, Power & Thermal Stability
**Match the deadline to source cadence.** Real-time unified Sync starts in BURST with the [60 Hz deadline guard](NPU_DEADLINES.md) enabled by default. The guard qualifies on actual inference frames, requests duty cycling when there is headroom and returns to BURST on misses or timing regressions. Async and tiled modes suspend it. Idle relaxation after 500 ms remains independent. Use the Insert panel or `--npu-deadline-hz` to set the source rate and `--no-npu-deadline` for a BURST control.

In B `2x_320` replay at 60 Hz, both policies delivered 60.00 fresh effects/s. Guarded processing p95 was 15.70 ms versus 15.79 ms for BURST. The guard stayed at BURST at 120 Hz. A successful duty vote is evidence of driver acceptance only. The NPU and SoC power rails were unavailable on December 12. Power figures from earlier runs below apply to those configurations alone.

**Eliminate duplicate inference first.** Reuse requires a complete byte match of every required input grid, the same preset and valid graph history. Recompute temporal decoding and composition even on a cache hit. Count reused calls separately from executed calls. The 800 µs polling exception applies only to eligible B `2x_320` bundles with the two-row schedule. Otherwise use the 1,000 µs default unless explicitly overridden.


- **Perf Config Ordering & Individual Submission Invariant (Never `#ifdef` Enum Values!)**:
  - Always call `deviceGetInfrastructure → createPowerConfigId → setPowerConfig` **AFTER** `contextCreateFromBinary` opens the DSP session. Setting it beforehand silently fails to stick.
  - **`QNN_HTP_PERF_INFRASTRUCTURE_POWER_CONFIGOPTION_HMX_TIMEOUT_INTERVAL_US` (`= 4`) is a C `enum` constant, NOT a `#define` macro** — guarding it with `#ifdef` silently compiled it out. Submit `RPC_POLLING_TIME (9999us)`, `DCVS_V3 (BURST/MAX/sleepDisable=1)`, and `HMX_TIMEOUT_INTERVAL_US (30000us)` **individually** and check/log each `Qnn_ErrorHandle_t` (`--audit-power`): on Snapdragon X2 EE (`QAIRT 2.53.0.261127`, driver `30.0.230.10000`), all three are **compiled, submitted, and accepted (`rc = 0`)**.
- **Zero-Copy Energy-Aware Host & Async Stack (All ON by Default, 0-Byte BGRA Equivalent)**:
  - **Tuned FastRPC Polling (`RPC_POLLING_TIME = 1000 µs`) + NPU Coordinator Wakeup Priority/QoS (`--npu-wakeup-prio`)**: Replaces `9999 µs` spin-wait (`13.20 → 2.31 ms/eff` QNN spin CPU, `-82.5%`) while staying safely above the `< 200 µs` FastRPC interrupt cliff (`+0.77–0.95 ms`) and avoiding deeper C-state exit jitter (`200 µs`). Raising only the sleeping NPU coordinator thread (`THREAD_PRIORITY_HIGHEST` + `PROCESS_POWER_THROTTLING_EXECUTION_SPEED` + `1 ms` timer resolution) eliminates wakeup lag under 14-worker CPU contention (`+0.43 fps`, `-1.21 ms` `age p95`, `-2.25 W` SoC).
  - **Bit-Exact NEON Temporal Sigmoid Fast Path (`--temporal-sigmoid-skip`)**: Skips `fast_sigmoid_f32` for 4-lane groups where every lane is forced by `gate == 0` or `a_still >= 0.50` (`0` differing bytes across 32 Returnal frames).
  - **Immutable `PublishedEffect` Ownership & Temporal History Reuse (`--reuse-published-history`)**: Eliminates both `1.97 MiB` producer/display pair copies and the `1.97 MiB` temporal history copy per fresh `384×224` effect (`0` writable-buffer waits, `0` differing bytes).
  - **Zero-Alloc / Zero-Copy Host Display Pipeline (`--fast-host-pipeline`)**: Persistent 64B-aligned per-band `ComposeBandScratch`, zero-copy 2-slot `(s_lo, s_hi)` row-cache indexing (eliminates `929 MB/s` Fast / `1.86 GB/s` Native JBU `memcpy`s), non-FMA 4-wide NEON horizontal row expand with cell-broadcast fast path, register-only `vuzp` NEON de-interleave + fused single-dispatch `downsample_proxy_pair`, stack-allocated `estimate_global_shift`, single-pass `cur_src_sig` quiescence gate, and zero-copy `cur_proxy` handoff (`-17.4%` host CPU, `-18% to -20%` `2880×1800` compose time `1.22 → 1.00 ms`, `-0.95 W` SoC standalone, `+0.43` Adreno GPU FPS under `62 W` soak; `0` differing BGRA bytes across Fast & Native JBU).
  - **Zero-Copy Pass-1 Proxy + Register-Direct 4×8 NEON `16→32` Lift (`--fast-npu-lift`)**: Reads `local_p1` directly without copying into `S1.proxy` and runs register-direct `vfmaq_lane_f16` lift + U16 quantizer (`<= 16` NEON registers, skips exact `0.0` lanes `k=10,15`, `0` differing U16 codes, `-11.4%` producer CPU, `+0.43 fps`).
  - **Parked Bypass + HTP Idle Power Relaxation (`--park-bypass` + `--relax-idle-power`)**: Parks the worker thread on a condition variable, stops the hidden control-panel timer (`0` ticks/s), and releases the `DCVS_V3` `bus=MAX/core=MAX/sleepDisable=1` vote (`ADJUST_UP_DOWN / sleepDisable=0`, `RPC_POLLING_TIME=0`) after `>= 500 ms` of Bypass or still-frame quiescence — cutting Bypass SoC power by **`-0.59 W` (`5.33 → 4.74 W`, `-11.1%`)** and laptop wall power by **`-0.70 W`** with `0` differing post-resume BGRA bytes (`28.6 ms` first enhanced frame).
  - **Measured Cumulative Gain (`2x_320_384` Fast `1.75×`, `2880×1800 @ 120 Hz` headless silicon, vs legacy `B0`)**: **`-54.0%` total host CPU** (`30.06 → 13.82 ms/eff`), **`-83.9%` producer CPU** (`15.45 → 2.48 ms/eff`), **`-22.8%` compose latency** (`1.33 → 1.03 ms`), **`-0.36 ms` fresher `age p95`**, and **`-3.45 W` SoC (`-15.7%` J/effect)** with **`0` differing BGRA bytes** across all 32 Returnal frames. Every default remains individually A/B-switchable via `--rpc-polling-us 9999` and `--no-*` CLI flags.
- **PRISM Emulation Coexistence, Thermal Duty-Cycle Governor, & `-117 MiB` Player Memory Lifetime (`docs/GAME_PACING.md`)**:
  - **Automatic PRISM `x64`/`x86` `Share CPU` (`IsWow64Process2`) + Lock-Free Work-Stealing**: Detects x64/x86-emulated foreground games automatically and limits composition to `4` lock-free atomic work-stealing workers with `THREAD_PRIORITY_LOWEST` on the Async inference thread (`-14%` to `-40%` compose `p95`/`p99` spikes under 14-thread CPU contention; override via `--share-cpu` / `--no-share-cpu`).
  - **Thermal SoC Pacing Governor (`ThermalPacingGovernor`, `--thermal-guard`, default ON)**: Engages `QNN_HTP_PERF_INFRASTRUCTURE_POWER_CONFIGOPTION_DUTY_CYCLE_MODE` between Async dispatches when package SoC exceeds `38 W`, and softly steps Async cadence to `60 Hz` (`> 46 W`) / `45 Hz` (`> 52 W`) under sustained thermal load to prevent abrupt OS throttling.
  - **Single-Slot Unified Player Buffer Lifetime (`--eager-alloc-all-slots` to revert)**: Allocates only the active preset's working buffers rather than eagerly holding all 5 resolution slots, cutting private resident RAM by **`-117 MiB` (`230.6 → 112.0 MiB`)** with a `0.41 ms` preset-switch allocation.
- **Snapdragon X2 EE Hardware Power Rails (`Win32_PerfFormattedData_PowerMeterCounter_EnergyMeter`)**:
  - Under 60 s sustained `2880×1800` `2x_320_384` Fast (`1.75×` boost) with concurrent 60 Hz D3D11 replay, legacy `async_uncapped` drew `4.36 W` NPU / `20.45 W` SoC; with the promoted energy stack above, standalone `120 Hz` replay draws `~18.15 W` SoC (`-3.45 W` vs legacy `21.60 W`). Opt-in `--max-npu-hz 45` trades cadence for `-1.90 W` NPU / `-5.41 W` SoC, **but** on a `60 Hz` (`16.67 ms`) source `22.22 ms` beats against `16.67 ms` (`p95` age `+24.4 ms`); keep `--max-npu-hz` opt-in for 38–45 FPS gameplay soaks, never default.
- **Zero-NPU Idle/Bypass Discipline**: Immediately pause NPU execution and hide the overlay window when bypassed (`Ctrl+Alt+F8`), minimized, or unfocused -> verified **`0` NPU calls** during bypass.

### 2.3 Windows 11 Capture & Flicker-Free Zero-Lag Presentation Stack
- **Click-Through DirectComposition Overlay (`w × (h + 2)` MPO-Disqualified Swapchain & True 16-bit scRGB HDR)**:
  - Create a `WS_POPUP` with `WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOPMOST | WS_EX_TRANSPARENT | WS_EX_LAYERED | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW`, bound to `IDXGISwapChain1` (`DXGI_SWAP_EFFECT_FLIP_DISCARD`, `DXGI_ALPHA_MODE_PREMULTIPLIED`, `SetMaximumFrameLatency(1)`) via `IDCompositionDevice`.
  - **True 16-bit scRGB HDR (`native/hdr_pipeline.hpp`, `--hdr auto|on|off`, `Ctrl+Alt+R`, `Insert → Image → HDR`)**: Default `Auto` tracks Windows 11 "Use HDR" (`Win+Alt+B`) and "SDR content brightness" (`SDRWhiteLevel`) live per-monitor via `DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO_2` (`type=15` compat POD so Windows 11 ACM WCG is never misclassified as HDR under `-D_WIN32_WINNT=0x0A00`) + `DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL` (`type=11`) + fresh `IDXGIOutput6::GetDesc1()`. Runs end-to-end `DXGI_FORMAT_R16G16B16A16_FLOAT` (`DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709`) across WGC (`DirectXPixelFormat_R16G16B16A16Float`), DXGI DesktopDup (`DuplicateOutput1` with `R16G16B16A16_FLOAT` + `1024`-entry exact ST.2084 PQ LUT for `R10G10B10A2_UNORM`), Oryon ARM64 `float16x8_t` (`vld4q_f16`/`vst4q_f16`/`vsqrtq_f16`) soft-knee perceptual proxy downsampling + 0-ULP-identity WCG/highlight-safe linear relighting (`compose_arrays_rgba16f` Fast Bilinear & Native 4-tap RGB-JBU), and live `SDR ↔ HDR` swapchain recreation (`w × (h + 2)`). On-demand soft-knee tonemapping keeps GDI lens previews and WIC PNG snapshots clean while preserving uncapped `1,000–10,000` nit highlights and negative Rec.2020 scRGB primaries on screen.
  - **Disqualify Full-Screen Hardware MPO / Independent Flip Conflicts**: Allocate the composition swapchain `2` rows taller than the target window (`Width = w`, `Height = h + 2`, with `2` zeroed transparent rows in `dst_bgra`). DirectComposition composites `SetContent(swapchain)` at 1:1 physical pixels clipped to `ov_hwnd` (`w × h`), while `Height = h + 2 != monitor_height` permanently prevents Windows 11 DWM / Adreno MDSS from promoting `ov_hwnd` into an Independent Flip / MPO plane that conflicts with `WDA_EXCLUDEFROMCAPTURE`.
- **Driver-Fenced Full-Subresource `UpdateSubresource` + VBlank-Locked `Present1(1, 0)` (Do NOT Use `D3D11_USAGE_DYNAMIC` `MAP_WRITE_DISCARD` on Adreno WDDM)**:
  - Writing to a `20.7 MB` `D3D11_USAGE_DYNAMIC` texture with `D3D11_MAP_WRITE_DISCARD` + async `CopyResource` + un-VSynced `Present1(0, 0)` aliases Adreno X2-90 WDDM's dynamic rename pool while DWM composition copies are still in flight, flashing uninitialized/transparent bands even on still images.
  - **SOTA path**: Compose into cached RAM (`dst_bgra` sized `w × (h + 2) × 4`), upload via driver-fenced full-subresource `ctx->UpdateSubresource(backBuffer, 0, nullptr, dst_bgra.data(), UINT(dst_pitch), 0)` (`~0.66–0.70 ms` @ `2880×1800`, zero partial-tile Adreno UBWC read-modify-write), and flip with VBlank-aligned `swapchain->Present1(1, 0, &present_params)`.
- **Post-DirectComposition UI-Thread `WDA_EXCLUDEFROMCAPTURE` & Owned-HUD Z-Order Discipline**:
  - Keep `ov_hwnd` hidden during `context.bin` cold load until `CreateTargetForHwnd` + `dcomp_dev->Commit()` completes, then apply `SetWindowDisplayAffinity(ov_hwnd, WDA_EXCLUDEFROMCAPTURE)` on the UI thread before `SWP_SHOWWINDOW`, immediately after `SWP_SHOWWINDOW`, and again after the first presented `Commit()`.
  - Keep the interactive `Insert` panel as an independent topmost, no-activate popup with `WDA_EXCLUDEFROMCAPTURE`. This keeps controls reachable while the effect window is hidden or waiting for the first present. Suppress the Win11 yellow capture border via `IGraphicsCaptureSession3::put_IsBorderRequired(false)` and cursor capture via `put_IsCursorCaptureEnabled(false)`. Skip repaint when formatted telemetry is unchanged.
- **8×8-Strided Still-Frame Quiescence Gate + Ultra-Static Pixel (`md < 2/255`) Ripple Lock**:
  - Sample an `8×8`-strided RGB grid (`< 0.04 ms` @ `2880×1800`) against the last rendered reference frame with a `±3/255` threshold (absorbing Windows 11 ACM 10-bit→8-bit DWM dithering). After 1 settling frame, freeze both Hexagon V81 execution and `Present1` (`0` flips/sec, `0%` NPU, `IDLE (Static Hold)`), breaking the self-sustaining `Present1 → DWM → WGC FrameArrived` loop on static screens.
  - Inside `UniversalTeacherEngine`'s NEON head decoder, apply an ultra-static pixel EMA lock (`gate_still = clamp(1 - md * 90, 0, 1)`, `a = max(a_base, 0.85 * gate_still^2)` for `md < 2.8/255`, `0.0` for moving pixels `md >= 7/255`) so distant UI carets or subtle `±1 LSB` grain cannot ripple static regions of the image (zero motion ghosting).
- **Self-Healing Capture (Do NOT Auto-Fallback From Monitor-WGC to DXGI Desktop Duplication)**:
  1. Whole-screen default **`Monitor-WGC` (`CreateForMonitor`)** or per-window **`Window-WGC` (`CreateForWindow`)** with exact client-area crop relative to `DWMWA_EXTENDED_FRAME_BOUNDS`.
  2. Auto-fallback only on initial `Window-WGC` attach failure / >1.5 s first-frame stall → `Monitor-WGC` cropped to target client rect. Never silently switch `Monitor-WGC` to `IDXGIOutputDuplication` on static-screen `WAIT_TIMEOUT` (keep explicit `--capture dxgi` opt-in).
  - Keep `HexagonSession` *outside* the D3D11/Capture recovery loop so fullscreen/resolution switches recover cleanly without reloading `context.bin` (and support live `Preset B ↔ Preset A ↔ User Bundles` hot-swapping on the worker thread without losing window capture).
- **Operating Modes (`SYNC` vs `ASYNC`)**:
  - **`--sync` (0-Frame-Lag Lockstep)**: Captures, runs Hexagon V81, composes into cached `dst_bgra`, uploads via `UpdateSubresource`, and flips on VBlank -> **zero motion separation/silhouettes even during fast whip-pans** (`11.29–12.04 ms` / `83–89 FPS` Fast, `11.79–12.44 ms` / `80–85 FPS` RGB-JBU @ full `2880×1800` on Preset B `1x_384`; `30.0–30.1 FPS` @ `2880×1800` on flicker-free `ALL-71 U16` Preset A `1x_384`, or `48.0 FPS` @ `1280×720` on Preset A `1x_320`).
  - **Async Decoupled (`Ctrl+Alt+S`, Default Foreground Mode `2x_320_384` @ `1.35×` Boost)**: Display thread presents at native panel refresh while Hexagon V81 updates asynchronously (`60–164 Hz`) with matching still-frame quiescence and the shipped **Async Visual Stability & Anti-Detachment Stack** ([`VISUAL_QUALITY_AND_ASYNC_STABILITY.md`](VISUAL_QUALITY_AND_ASYNC_STABILITY.md)):
    - **Single-Pass Sub-Cell Global Pan Alignment**: Applies fractional `(f_dx, f_dy)` inside the bilinear grid-coordinate lookup (`<0.013 ms`), cutting sub-pixel pan temporal flicker by **`-49.6%`**.
    - **Deadzoned NEON `Surface Lock` (`--surface-lock balanced`, default ON)**: Suppresses detached silhouette halos during fast motion (**`-13.1%`** `Balanced`, **`-21.7%`** `Strict` halo MAE) with `0.000` attenuation on static scenes.
    - **`LocalMotion` `(0,0)` + `3×3` Consensus + `TemporalReprojection` (ON by Default in Async)**: Eliminates `(0,0)` zero-displacement blind spots and single-tile outlier pops (`--no-local-motion` / `--no-temporal-reprojection` to override).
    - **Steady 2-Pass Scheduling (`pass1_slipstream = false` default) & Hardened `ElasticSyncController` (`--elastic-sync`)**: Cuts continuous-pan frame-delta pumping **`2.19×`** vs interleaved Pass-1 slipstream.
    - **White Point / Paper White Conditioning (`--white-point off|auto|<0.60..1.60>`)**: Applies `1/W` proxy normalization + asymmetric high-key roll-off (cutting dark-scene washout **`-25.7%`** and bright-scene highlight distortion **`-32.9%`**).
    - **Same-Resolution `2×` Baseline Invariant**: In `AsyncTeacherRunner::start_unified`, when `pass2_idx == pass1_idx` (`2x_320`, `2x_384`, `2x_512`), `&S2 == &S1` so `apply_delta_and_lift_pass2` overwrites `S1.proxy` with Pass-1 output $x_1$; bind `p0_hi` to the untouched worker buffer `local_p1` (never `S1.proxy`) so `decode_pass2_total_edit` computes $x_2 - x_0$ and restores `S2.proxy = x_0` — verified `0.0` max edit diff & `0`-byte BGRA diff (`SYNC == ASYNC`) across all 12 Preset B and 8 Preset A presets (`--verify-sync-async` & `--self-test`).
  - **Mixed-Resolution `2×` Active-Rectangle Bridge Invariant (`apply_delta_and_lift_pass2`)**: Because `configure(w, h)` fits each aspect-preserved grid independently (e.g., at `2880×1800`, `g_320` has `fit_w=307, off_x=6` while `g_384` has `fit_w=358, off_x=13`), resizing across the full padded grids shifts Pass-1 edits by up to `43–47 px` near screen edges (`16:10` horizontal, `16:9` / `21:9` vertical). Always map Pass-2 pixel centers through the active rectangles with edge-extension border clamping consistent with `downsample_proxy()`: `xc = clamp(c, off2, off2 + fit2 - 1)`, `x1 = clamp(off1 + ((xc + 0.5 - off2) / fit2) * fit1 - 0.5, 0, w1 - 1)` (and identically vertically), keying `BridgeAxisCache` on full active-rect parameters while preserving the exact same-resolution fast path (`0`-byte diff on `2x_320/384/512`). Verified via `--verify-geometry` (`46.62 → 0.90 px` worst-case centroid error across 30 landmark tests at `16:10`, `16:9`, and `21:9`) and genuine `2880×1800` Returnal footage (`-43.3%` RMSE / `-54.8%` chroma error at left-edge silhouette, `-29.5%` RMSE on moving sleeve vs. FP32 Two-Pass Reconstruction at `0.095 ms` bridge median).
- **Platform Hard Limits (Windows DWM/Security)**:
  - **Fullscreen** — Prefer windowed or borderless presentation. `--force-borderless` only removes window decorations. See the [DX11 guide](GAME_COMPATIBILITY_DLSS45_AND_HOOK_PATTERNS.md) for game settings and capture tests.
  - **Shortcuts** — Start both programs normally and check the tray if Windows rejects a shortcut registration.

---

## 3. Combined End-to-End DLSS 5 (`preset-b` & `preset-a`) Architecture & Live Silicon Ledger

**Foveated NR in single-pass Sync.** The [coordinate maps](COMPOSITOR.md#foveated-nr) reuse the existing NEON sampler and compositor. The live self-test exercised four eligible steps on the standard five-grid ladder. Switching back to uniform sampling reproduced r5 output in 22 synthetic comparisons across A and B. The [prototype timings](COMPOSITOR.md#prototype-measurements) reflect a smaller dispatch. The stock graph schedules and default sampling are unchanged.

### 3.1 Clean Reset-Lane Input Invariant (Zero Blue/Cyan Halos)
Without native game-engine motion vectors, DLSS 5's history lanes `[7:10]` **must match current RGB lanes `[4:7]`** (reset mode, `lanes[11:13] = +1.0`, `lanes[13:15] = -1.0`), and temporal EMA smoothing (`temporal = 0.30`) must smooth **only `edit_grid`** under a strict static-pixel gate (`md < 0.03`). Feeding unwarped previous frames into DLSS 5's history lanes causes blue/cyan disocclusion halos on moving silhouettes.

**Wake the NPU only after checking for exact reuse.** A stream of incoming frames can keep the CPU and display active while Hexagon has no graph to run. On B320 two-pass replay, Sync and Async both reached zero polling during long hit sequences, then restored the active vote before the next miss. Track the wake cost and [compare power with bypass](NPU_DEADLINES.md#reading-the-paired-results).

Cache only unfiltered raw outputs keyed by the complete input. For a two-pass return retain the matching bridge and check both input grids when they differ. Recompute the temporal edit and composition on every hit. The [12-frame reset test](PRESET_B_NPU_KERNELS.md#returning-to-a-repeated-scene) verified identical output on both model families. Keep pure hits and partially reused pairs out of deadline qualification.

**Choose attention strips separately for each grid.** In the [matched larger-grid study](NPU_STRIP_TUNING.md#december-14-results-on-x2-elite-extreme), B512 benefited from three encoder rows and five decoder rows. A640 benefited from four encoder rows and two decoder rows at O2. B640 retained two rows on both sides. All 60 full-resolution comparisons for the selected variants matched. Keep mixed-pass presets on the original ladder until the complete context has been rebuilt and retested.

Measure [compiler schedules in isolation and again inside the complete ladder](NPU_FFN_TUNING.md#full-preset-a-ladder-verification). The A512 16-row merge gained 1.24% in isolation. The rebuilt ladder gained 18.3% there while the unchanged A640 graph slowed by 1.7%. Compiler spill size alone cannot predict either result.

With [opt-in temporal reprojection](ATTENTION_AND_TEMPORAL.md#motion-validation-on-snapdragon-x2-elite-extreme), align the previous edit and its source proxy together. Reject uncertain shifts, suppress history on hard cuts and keep the local RGB gate. Four controlled pans reduced motion-compensated edit variation by 16.9–29.8%. All four post-cut frames matched a fresh render. The paired B 320 replay delivered 120.0 effects/s either way, with p95 correction age moving from 8.214 to 8.241 ms. Verify parallax, HUD edges and moving silhouettes in the target game before enabling it broadly.

### 3.2 Unified Multi-Graph 1× + 2× DLSS 5 `preset-b` Ladder (`v35_unified_ladder`, 31 Blocks / `114.14M`)
Built with V3.6 + `QAIRT 2.53.0.261127` (`364.1 MB` 5-graph `context.bin`, `1.21 s` cold load, **`0.0 ms` live preset switching**, zero-copy ION, `DLBC=1` on `g_384..g_640`, `m30` `sc_in` fold, per-head `Q/K` equilibration, `W4-MSE` ViT, 100% synthetic calibration):

| Live Preset (`Insert` UI) | Pass 1 → Pass 2 | Raw Hexagon V81 Med / p95 | NPU Hz | VTCM Spill | `--sync` End-to-End @ `1280×720` | Synthetic-Cal Live PSNR (`blue9` / `stone` / `gears`) |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: |
| **`1x_320`** *(Ultra-Fast)* | `320×192` | **`6.11 / 6.15 ms`** | **`163.6 Hz`** | **`0.00 MB`** | **`6.94–7.13 ms` (`140–144 FPS`)** | **`43.75 / 38.23 / 40.23 dB`** (`40.74 dB` avg) |
| **`1x_384`** *(Default Sync)* | `384×224` | **`8.31 / 8.36 ms`** | **`120.3 Hz`** | `5.06 MB` | **`9.18–9.45 ms` (`106–109 FPS`)** | **`41.28 / 39.97 / 39.87 dB`** (`40.37 dB` avg) |
| **`1x_448`** *(Balanced)* | `448×256` | `11.19 / 11.34 ms` | `89.3 Hz` | `16.94 MB` | `12.39–12.61 ms` (`79–81 FPS`) | `33.07 / 35.79 / 34.76 dB` (`34.54 dB` avg) |
| **`1x_512`** *(Sharp)* | `512×288` | **`14.44 / 14.55 ms`** | **`69.2 Hz`** | `13.75 MB` | **`15.75–15.95 ms` (`63 FPS`)** | **`45.95 / 44.34 / 37.32 dB`** (`42.54 dB` avg) |
| **`1x_640`** *(Native DLSS 5)* | `640×360` | **`22.22 / 22.61 ms`** | **`45.0 Hz`** | `15.63 MB` | `23.97–24.34 ms` (`41–42 FPS`) | **`46.96 / 44.93 / 39.01 dB`** (`43.63 dB` avg) |
| **`2x_320`** *(Ultra-Fast 2×)* | `320→320` | **`12.22 / 12.26 ms`** | **`81.8 Hz`** | `0.00 MB` | **`13.51–14.00 ms` (`71–74 FPS`)** | Chained 2× (`delta=2.97`) |
| **`2x_320_384`** *(60+ FPS 2×!)* | `320→384` | **`14.56 / 14.63 ms`** | **`68.7 Hz`** | `5.06 MB` | **`16.29–16.30 ms` (`61.4 FPS`)** | Chained 2× (`delta=3.63`) |
| **`2x_384`** *(Balanced 2×)* | `384→384` | **`16.59 / 16.62 ms`** | **`60.3 Hz`** | `5.06 MB` | **`18.42–18.60 ms` (`54 FPS`)** | `-3.49 ms` vs single-graph 2× (`delta=4.72`) |
| **`2x_384_512`** *(Sharp 2×)* | `384→512` | **`22.92 / 23.07 ms`** | **`43.6 Hz`** | `13.75 MB` | `24.75–25.49 ms` (`39–40 FPS`) | `-6.69 ms` vs single-graph 2× (`delta=4.75`) |
| **`2x_512`** *(Full 512 2×)* | `512→512` | **`28.90 / 29.06 ms`** | **`34.6 Hz`** | `13.75 MB` | `31.14–31.62 ms` (`32 FPS`) | Both passes `512×288` (`delta=4.81`) |
| **`2x_384_640`** *(Native 640 2×)* | `384→640` | **`30.67 / 30.86 ms`** | **`32.6 Hz`** | `15.63 MB` | `33.14–34.00 ms` (`30 FPS`) | `-13.10 ms` vs single-graph 2× (`delta=3.27`) |
| **`2x_512_640`** *(Ultra 640 2×)* | `512→640` | **`36.93 / 37.18 ms`** | **`27.1 Hz`** | `15.63 MB` | `39.39–40.56 ms` (`25 FPS`) | `4.7×` faster than GPU 2× (`174 ms`), neural pass on Hexagon |

**Full-Panel `2880×1800` `--sync` Lockstep (`1x_384`, 8 Oryon threads, driver-fenced `UpdateSubresource` + `h+2` swapchain)**:
- **Fast Surface-Match FP16 NEON**: **`11.29 ms` (`88.6 FPS`)** (`pack=0.42`, `qnn=8.50`, `dec=0.21`, `comp=1.41`, `pres=0.70 ms`)
- **Native 4-Tap 3-Channel FP16 RGB-JBU**: **`11.79 ms` (`84.8 FPS`)** (`comp=1.88`, `pres=0.66 ms`)

*(Standalone `W8` ViT HQ singles or `convert_dlss5_weights.py --profile hq` remain available when peak `+2–3 dB` PSNR is preferred over minimum latency.)*

### 3.3 Unified Multi-Graph DLSS 5 `preset-a` (`WEIGHTS_HT`, 71 Blocks / `145.76M`) — Full 5-Res Parity Ledger (`r10` Shipped)
Built with V3.6 + `QAIRT 2.53.0.261127` + `r10` Dragonfly optimizations (`0.0 ms` live switching across all 12 `1× + 2×` presets matching Preset B 1-for-1, zero-copy ION, `DLBC=0` on `g_320` and `DLBC=1` on `g_384..g_640`, `e2d4` outer Swin strips on `g_448`, `d4merge16` + `coarse384` on `g_512`, **default 7-stage heterogeneous `O=3` boundary `part0,1,5,6` + `O=2` interior `part2,3,4` `QnnPartition` on `g_640` (`--partition-a640`, `0.00 MiB` spill, `-35.8%` vs monolithic `O=2`, byte-identical `2880×1800` overlay output)**, `M4_bprep_win1` on `C>=256`, 71-block SmoothQuant `D_k` `143.69 dB` FP32-exact, `m70` `sc_in` fold, per-head `Q/K` equilibration, **flicker-free `ALL-71 U16` (`Sigmoid+Mul`, `W8A16` `C=512..32` + `W4A16-MSE` `C=1024` ViT)**, 16-frame 3D-lit zero-copyright synthetic calibration + `10%` margin + per-head `V_h` convex-hull bounds):

| Live Preset (`Insert` UI) | Pass 1 → Pass 2 | Raw Hexagon V81 Med / p95 (`r10` Ladder) | NPU Hz | VTCM Spill | Notes & Fidelity (`±1 LSB` Dither `p99`) |
| :--- | :---: | :---: | :---: | :---: | :--- |
| **`1x_320`** *(Fastest Flicker-Free)* | `320×192` | **`20.69 / 20.80 ms`** *(20.48 single)* | **`48.3 Hz`** | **`4.06 MiB`** | `37.54 / 37.71 / 32.03 dB` (`35.76` avg) · **`p99 = 0.31/255`** |
| **`1x_384`** *(Default Sync)* | `384×224` | **`28.90 / 29.04 ms`** *(28.34 single)* | **`34.6 Hz`** | **`5.44 MiB`** | **`39.94 / 37.60 / 34.64 dB`** (`37.39` avg) · **`p99 = 0.52/255`** |
| **`1x_448`** *(Balanced, `e2d4`)* | `448×256` | **`35.29 / 35.49 ms`** | **`28.3 Hz`** | **`7.50 MiB`** | **`46.06 dB` avg** (`44.63 dB` live Returnal; `-1.80 ms` via `e2d4`) |
| **`1x_512`** *(Sharp, `d4merge16`)* | `512×288` | **`46.91 / 47.07 ms`** | **`21.3 Hz`** | **`18.31 MiB`** | **`41.12 / 34.18 / 34.79 dB`** (`36.70` avg) · **`p99 = 0.34/255`** |
| **`1x_640`** *(Native DLSS 5, 7-Stage `O=3+O=2`)* | `640×360` | **`78.70 / 79.18 ms`** | **`12.7 Hz`** | **`0.00 MiB`** | **`42.17 dB` avg** (`-35.8%` vs `122.48 ms` mono `O=2`; `3.62×` vs `O=1`) |
| **`2x_320`** *(Fast 2×)* | `320→320` | **`41.38 / 41.65 ms`** | **`24.2 Hz`** | `4.06 MiB` | Chained 2× (`delta=7.76`) |
| **`2x_320_384`** *(Balanced 2×)* | `320→384` | **`49.60 / 49.90 ms`** | **`20.2 Hz`** | `5.44 MiB` | Chained 2× (`delta=7.49`) |
| **`2x_384`** *(Full 384 2×)* | `384→384` | **`57.80 / 58.15 ms`** | **`17.3 Hz`** | `5.44 MiB` | Chained 2× (`delta=6.51`) |
| **`2x_384_512`** *(Sharp 2×)* | `384→512` | **`75.96 / 76.24 ms`** | **`13.2 Hz`** | `18.31 MiB` | Chained 2× (`delta=5.71`) |
| **`2x_512`** *(Full 512 2×)* | `512→512` | **`93.61 / 94.00 ms`** | **`10.7 Hz`** | `18.31 MiB` | Both passes `512×288` (`delta=5.62`) |
| **`2x_384_640`** *(Native 640 2×)* | `384→640` | **`107.68 / 108.15 ms`** | **`9.3 Hz`** | `5.44 / 0.00 MiB` | **`-43.57 ms`** vs monolithic `O=2` (`151.25 ms`) |
| **`2x_512_640`** *(Ultra 640 2×)* | `512→640` | **`126.23 / 126.85 ms`** | **`7.9 Hz`** | `18.31 / 0.00 MiB` | **`-49.16 ms`** vs monolithic `O=2` (`175.39 ms`) |

- **Flicker Elimination Proof**: Upgrading Preset A from 67 `U8` blocks to `ALL-71 U16` reduced live `±1/255` single-LSB dither jumps **`16.4×`** (`p99: 8.53 → 0.52 / 255`, `max: 27.48 → 2.13 / 255` — **`4.4×` cleaner than Preset B's `2.31 / 10.90`**) and cut distant corner-UI untouched-screen shift **`7.1×`** (`p99: 8.28 → 1.16 / 255`, `max: 20.69 → 6.05 / 255`, matching exact FP32).
- **Full-Panel `2880×1800` `--sync` Lockstep (`1x_384`, 8 Oryon threads)**: **`33.69 ms` (`29.7 FPS`)** Fast FP16 NEON / **`34.53 ms` (`29.0 FPS`)** Native 4-Tap 3-Channel FP16 RGB-JBU (`1x_320` recommended for highest `--sync` fluidity; `ASYNC` mode (`Ctrl+Alt+S`) maintains native `60–120+ FPS` panel refresh!).

### 3.4 Studio `4K` (`3840×2160`) Reference Synthesis (`Preset B 4K` & `Preset A 4K`, `--profile ref4k`)
For maximum still-image & screenshot relighting fidelity at full **`3840×2160` (`4K` UHD, `8.29 MP`, 1:1 pixel pitch)** on Hexagon V81:
- **Global-Anchored Overlapped-Tile Synthesis (`tile_ref`)**: Running a single `3840×2160` monolithic graph is both memory-prohibitive and out-of-distribution for DLSS 5's `1/64` global ViT (`60×34 = 2,040` tokens vs trained `~60–120`). Instead, HexEn runs one **global anchor pass** (`g_640` over the full frame) so scene-wide lighting, exposure, and shadows stay 100% globally coherent, then runs overlapped native-pitch **high-res tiles** (`5×5` `g_960` tiles with `25%` overlap / `hf_radius=48` on Preset B; `7×7` `g_640` tiles with `20%` overlap / `hf_radius=32` on Preset A), fuses `E_fused = Smooth_R(E_global) + (E_tile - Smooth_R(E_tile))`, and blends overlapping tiles with a $C^1$-smooth 2D raised-cosine (`Hann`) window.
- **`[✓] Sync` Still-Image Workflow**: Enable the drawn **`[✓] Sync`** checkbox in the `Insert` control panel, select **`Preset B 4K`** or **`Preset A 4K`** from the `2×2` Model Family bar, and click **`1x 4K`** or **`2x 4K`**. HexEn computes the full `3840×2160` pass once synchronously on Hexagon V81 (showing progress/ready toast), drops back to **`0%` NPU static hold**, and lets you sweep Split-Screen, Cursor Wipe, `360×360` Neural Loupe, X-Ray, HUD Guard, Strength/Boost, and `[Snap PNG]` at 120 Hz with **`0` extra NPU calls**.

| Studio `4K` Bundle (`--profile ref4k`) | Graph / Preset | Weights & Precision | Hexagon V81 Med / p95 | VTCM Spill | Live Fidelity & `3840×2160` Seam Continuity |
| :--- | :--- | :--- | :---: | :---: | :--- |
| **Preset B 4K** (`v35_4k_ref_ladder`) | **`g_512`** (`512×288`) | `W8-HQ` (`alpha_vit=0.25`) | **`13.88 / 14.56 ms`** | `13.75 MiB` | `397.9 MB` `context.bin`, `1.32 s` load, `9` presets |
| *3 graphs (`512/640/960`)* | **`g_640`** (`640×360`, global) | `W8-HQ` | **`23.42 / 23.58 ms`** | `28.38 MiB` | Global scene-light anchor (`2x_640`: `47.09 ms`) |
| | **`g_960`** (`960×540` 5-stage `O=3+O=2`, `--partition-b960`) | `W8-HQ` | **`49.73 / 50.56 ms`** *(mono `O=2`: `91.42 ms`)* | **`3.88 MiB`** *(vs `44.94 MiB`)* | **`-45.60%` (`1.838×`)**, `4/4` wins, **100% bit-exact U16 SHA-256** (`45.01 dB`) |
| | **`1x_4k_ref`** (`3840×2160` `1×`) | `g_640` + `5×5` `g_960` | **`~1.27 s`** *(mono: `2.31 s`)* | — | Seam ratio **`0.998× / 1.001×`**; grad max excess **`0.012 / 255`** |
| | **`2x_4k_ref`** (`3840×2160` `2×`) | 2-Pass `3840×2160` | **`~2.54 s`** *(mono: `4.63 s`)* | — | Seam ratio **`0.997× / 1.006×`**; grad max excess **`0.026 / 255`** |
| **Preset A 4K** (`v35_preseta_4k_ref_ladder`) | **`g_384`** (`384×224`) | `ALL-71 U16 + W8A16` | **`28.68 / 28.70 ms`** | `5.44 MiB` | `517.9 MB` `context.bin`, `1.57 s` load, `10` presets |
| *3 graphs (`384/512/640`)* | **`g_512`** (`512×288`, `coarse384`) | `ALL-71 U16 + W8A16` | **`52.96 / 53.14 ms`** | `17.25 MiB` | `2x_512`: `106.45 ms` |
| | **`g_640`** (`640×360` 7-stage `O=3+O=2`, `--partition-a640`) | `ALL-71 U16 + W8A16` | **`76.44 / 78.32 ms`** *(mono `O=2`: `123.55 ms`)* | **`0.00 MiB`** *(vs `24.88 MiB`)* | **`-38.13%` (`1.616×`)**, `4/4` wins, **100% bit-exact U16 SHA-256** (`45.62 dB`, `2.2×` faster compile) |
| | **`1x_4k_ref`** (`3840×2160` `1×`) | `g_640` + `7×7` `g_640` | **`~3.82 s`** *(mono: `7.07–8.05 s`)* | — | Seam ratio **`1.004× / 0.989×`**; grad max excess **`0.0085 / 255`** |
| | **`2x_4k_ref`** (`3840×2160` `2×`) | 2-Pass `3840×2160` | **`~7.64 s`** *(mono: `16.12 s`)* | — | Full 71-block `ALL-71 U16 + W8A16` 2-pass `4K` reference |

### 3.5 Snapdragon X (1st-Gen X1 Elite / X1 Plus, Hexagon V73) Community Preview
- **Offline QAIRT `2.53.0` Verification**: Cross-compiling real DLSS 5 Preset B (`g_320`, `g_384`, **`W4-MSE` ViT**) with `QNN_HTP_DEVICE_ARCH_V73` (`73`, `dlbc=0`, `vtcm_mb=8`) succeeds cleanly (`137.8 MB` `context.bin`, `0.00 MiB` spill on `g_320`, `5.06 MiB` spill on `g_384`), proving QAIRT `2.53.0` supports `W4-MSE` `BW_AXIS_SCALE_OFFSET` natively on `V73` without needing a `W8` fallback.
- **Runtime Auto-Adaptation**: `native/qnn_dep_check.hpp` and `nrprobe/dependency_check.py` auto-detect `V73` (`QnnDevice_getPlatformInfo` + DriverStore `QnnHtpV73StubDrv.dll`), disable `DLBC`, clamp VTCM with automatic `4 MiB` fallback retry, default the overlay to 45-TOPS-friendly `1x_384` (Preset B) / `1x_320` (Preset A), and provide `python -m scripts.check_dependencies --community-report` for sanitized zero-personal-path X1 user reports. Live X1 silicon timings remain community-verified (unmeasured on this X2 host).

### 3.6 Public BYO DLSS 5 Weight Conversion Pipeline (Preset A, Preset B, & Studio `4K`)
No proprietary NVIDIA weights or game assets are required in the public repo:
- **Static PE Extractor**: `nrprobe/dlss5_extractor.py` parses `nvngx_dlssnr.dll` (or `.zip` or extracted folder) strictly as data, auto-detecting and validating both **`WEIGHTS_HT`** (71-block `preset-a`, 153 tensors) and **`WEIGHTS_CC_SMALL_FP8`** (31-block `preset-b`, 77 tensors) without ever executing the DLL. Note that `310.9.16.0+` DLLs contain **both** presets inside the same file.
- **Zero-Copyright Calibration**: Built-in 16-frame procedural HDR/fractal/3D-lit calibration suite (plus exact per-head `V_h` convex-hull bounds on `preset-a`; optional `--calib-dir` accepts user screenshots).
- **One-Command Build & Launch**:
  ```powershell
  # Preset B (31 blocks, 114.14M — fastest 120-164 Hz NPU, 5-res 12-preset unified ladder):
  python -m scripts.convert_dlss5_weights --weights "C:\path\to\nvngx_dlssnr.dll" --preset preset-b --profile unified --output models\dlss5_presetb_unified

  # Preset A (71 blocks, 145.76M — full 5-res 12-preset parity flicker-free ALL-71 U16 ladder):
  python -m scripts.convert_dlss5_weights --weights "C:\path\to\nvngx_dlssnr.dll" --preset preset-a --profile unified --output models\dlss5_preseta_unified

  # Studio 4K (3840x2160) Still-Image Reference bundles (W8-HQ Preset B + ALL-71 U16 W8A16 Preset A):
  python -m scripts.convert_dlss5_weights --weights "C:\path\to\nvngx_dlssnr.dll" --preset both --profile ref4k
  python -m scripts.run_universal_overlay --sync --threads 8
  ```

### 3.7 Model switching and portable startup

- Stop the async worker before releasing the active model. Validate incoming metadata first. Publish the session, engine and preset selection together after configuration. On failure, restore the previous pair. If restoration fails, propagate both errors and stop the worker. Display recovery requires a live model. The live regression in `tests/test_overlay_model_switch.py` exercises missing session data, missing CPU weights, invalid metadata, retry and terminal shutdown.
- Keep platform detection usable with the standard library alone. The public Python paths require NumPy, Pillow and SciPy. Optional ONNX and profiling packages load only for research commands that need them. Test the extracted archive with no developer packages and no compiler. If extraction reordered file times, compare the executable and source hashes in `bin/BUILD_INFO.json` before rebuilding.

---

## 4. Maintenance Protocol
When updating this file:
1. **Replace superseded practices** rather than keeping historical dead ends.
2. **Require live Hexagon V81 silicon measurements** (`med`, `p95`, spill, live PSNR) before promoting any new optimization into Sections 1–3.
3. **Retest driver-rejected QAIRT flags** whenever a **Windows Qualcomm NPU / CDSP driver update** arrives (specifically `WEIGHT_SHARING_ENABLED` and `INIT_ACCELERATION` on the OS driver skel, plus `ENABLE_DLBC_WEIGHTS`, `ENABLE_SLC_ALLOCATOR`, and `ENABLE_SPARSE_WEIGHTS_COMPRESSION`).
