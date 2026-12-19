# HexEn — Distilled Hexagon Optimization Transferability Matrix

Use this table to separate portable changes from ideas that need a different DSP runtime. The [measured results](DISTILLED_EXPERIMENTS.md) identify the schedules used for conversion.

> Classification of every optimization extracted from `llama.cpp` distilled Hexagon plugins (`#34655`, `#34657`, `#34660`), mainline `ggml-hexagon` backports (`#34453`, `#34467`, `#34506`, `#34650`), Modular Dragonfly (`plugins/dragonfly`), and Qualcomm GenieX (`v0.13.0`) into six actionable execution categories (A–F).

---

## Category Definitions

- **A — Signed QNN Runtime**: Directly configurable or implementable via our existing signed QAIRT `2.53.0` HTP runtime, `QnnPartition`, `IonSharedManager`, or host graph/context flags.
- **B — Pre-Compile Graph Transformations**: Mathematically exact (or isolated approximate) QNN graph IR rewrites executed before `graphFinalize` (`O=3` / `O=2`), requiring zero custom DSP code.
- **C — Signed GenieX / `ggml-hexagon` Backend**: Executable via currently signed `ggml-hexagon` / GenieX HTP binaries (`v0.13.0`+).
- **D — Host-Side ARM64 / NEON / SVE2 / SME / Adreno Cooperation**: CPU/GPU-side preprocessing, decoding, temporal composition, or offline weight packing on Snapdragon X2 Elite Extreme.
- **E — Future Signed Custom DSP Kernels**: Requires compiling and signing a custom Hexagon V81 `.so` skel (`dspqueue` persistent worker + HVX/HMX inline assembly) under Windows Secure Boot.
- **F — Fundamentally LLM-Specific**: Tied to autoregressive `T=1` decode, GQA KV caches, MoE routing, or Gated Delta Net state; does not transfer meaningfully to dense 2D spatial vision U-Nets.

---

## Ranked Opportunity Matrix (Categories A–F)

| Rank | Optimization / Technique | Upstream Source | Cat | Expected Benefit | Impl Cost | Risk | Confidence | Experimental Status / Action |
|---|---|---|---|---|---|---|---|---|
| **1** | **All-`O=3` Interior Sub-Partitioning (`A640` 8/9-stage)** — split `part3` (`5,363` nodes, `O=2`, `27.44 ms`) at `b34` ViT (`120 KiB`) so 100% of `A640` compiles at `O=3` | Distilled static stage localization + HexEn `A640` `O=3` edge win | **B** | **High** (`3–8 ms` on `A640`) | Low | Low | **High** | **PROMOTED** (`80.01 -> 74.88 ms`, `-6.40%`, `4/4` wins, `0.00 MiB` spill, `6/6` BGRA exact) |
| **2** | **Generalized Multi-Stage `O=3` Partitioning (`A512`, `B640`)** — evaluate multi-stage `O=3` over zero-copy ION on `B640` (`28.3 MiB` spill) and `A512` (`14.5 MiB` spill) | Distilled VTCM working-set localization + `QnnPartition` ION recycling | **A+B** | **Med–High** (`0.5–4 ms`) | Low | Low | **Med–High** | **`B640` 3-stage PROMOTED** (`20.97 -> 20.50 ms`, `-2.27%`, `-23.8 MiB` spill, `6/6` BGRA exact); **`A512` 8-stage REJECTED** (`+3.78%`) |
| **3** | **Rank-4 `SpaceToDepth(CRD)` Direct $K^T$ Packing (`kt_crd`)** — replace `Reshape+Transpose+Reshape` + `MatMul(transpose_in1=True)` with `SpaceToDepth(mode=1)` + `Reshape([1,W,32,64])` + `transpose_in1=False` | Planar hardware-native producer layout (`qwen35-decode.c`) | **B** | **Medium** (`0.3–2 ms` if QNN drops Flat bounce) | Medium | Medium | **Medium** | **REJECTED** (`+11.23%`, `0/4` wins, exact): `v81_profile` proved `-18.36M` MatMul/Transpose cycles saved, but QNN `SpaceToDepth(CRD)` cost `+40.41M` cycles |
| **4** | **Global ViT `L2Norm`-Before-`Transpose([0,2,3,1])` (`vit_kt_fused`)** — eliminate `transpose_in1=True` on all 8 `C=1024` ViT blocks with 0 added nodes | Producer-consumer layout folding | **B** | **Low–Med** (`0.1–0.5 ms`) | Low | Low | **Medium** | **REJECTED** (`+0.033 ms / +0.24%`, neutral, exact) |
| **5** | **Contiguous Multi-Head `StridedSlice` -> `Split(axis=3)` (`split_heads`)** — collapse 360–1,344 slice ops into 48–156 `Split` ops (`A512`: `6,908 -> 5,720` nodes) | Distilled dispatch/op-count reduction | **B** | **Low–Med** (`0.2–1.5 ms`) | Low | Low | **Med–High** | **REJECTED** (`B512 +0.24%`, `A512 +0.39%`, exact — QNN already aliases `StridedSlice`) |
| **6** | **Full `SpaceToDepth(DCR)` / `DepthToSpace(DCR)` Swin Pack/Unpack (`s2d_qv_d2s`)** — replace remaining `Reshape+Transpose+Reshape` window pack/unpack (`-652` nodes on `B512`) | Native layout transforms | **B** | **Medium** (depends on HTP S2D/D2S HVX kernel) | Low | Medium | **Low–Med** | **REJECTED** (`+22.26%`, `0/4` wins, exact) |
| **7** | **Stage-Isolated Cross-Layer Spatial Tiling (`part_last` `b30`/`b70`)** — apply 24-row FFN spatial tiling ONLY inside isolated final `O=3` stage to avoid global hoisting spill | Distilled tile-local VTCM streaming (`qwen35-ffn.c`) + `PACKED_INTERIOR.md` | **B** | **Low–Med** (`0.2–0.8 ms` on `part_last`) | Medium | Low | **Medium** | **PROMOTED** with Exp 4 (`A640` `b70` + `B640` `b30` 24-row FFN tiling, `6/6` BGRA exact) |
| **8** | **Preset B `M4_bprep_win1` Batched `L2Norm` + Channel-Wide Pack (`b_m4_bprep_win1`)** — port Preset A's `C>=256` batched `L2Norm` to Preset B (`-1,464` ops) | Batched vectorization + HexEn Preset A parity | **B** | **Medium** (`0.4–1.2 ms` on `B512`/`B640`) | Medium | Low | **High** | **REJECTED** (`+1.17%`, `0/4` wins, `38.45 dB` PSNR despite `-3.16M` `L2Norm` cycles) |
| **9** | **Preset B Direct `U16` Conv2d Epilogue (`b_direct_u16_epilogue`)** — remove 4 full/half-res `U8->U16` `Convert` nodes (`b00_w2`, `b00/01/02_proj`) | Distilled fused epilogue quantization (`qwen35-attn.c`) | **B** | **Low–Med** (`0.2–0.6 ms` + higher SNR) | Low | Low | **High** | **UNSUPPORTED** (QNN HTP `2.53.0` rejects mixed `U8->U16` residual scaling) |
| **10** | **HTP Persistent Flags (`vtcm_retention`, `use_extended_udma`, context graph ordering for `B384->B640`)** | Persistent VTCM (`HAP_compute_res_acquire_cached`), 40-bit DMA | **A** | **Low–Med** (`0.1–0.5 ms`) | Low | Low | **Medium** | **`vtcm_retention` REJECTED** (`+1.83%` on 2-graph `B384->B640`); **`use_extended_udma` OPT-IN ONLY** (`-0.20 ms` on `B384`/`B512`, neutral `A512`, `+0.21 ms` mono `B640`; `3stage_extudma` `B384->B640 = 29.39 ms`) |
| **11** | **Tensor Lifetime IR, Static Arena Coloring & Resource-DAG Cost Model** | `q35_decode_ctx_t` static VTCM map + `conv2d-ops.c` tile solver | **D** | **High (Tooling)** — guides search without blind compiles | Low | Low | **High** | **RETAINED** (`Spearman=0.9879`, `Concordance=0.9778`, `scripts/dragonfly_v81.py`) |
| **12** | **Zero-Copy ION Path & Host FastRPC Dispatch Audit** | Single-dispatch `dspqueue` amortization | **A+D** | **Low** (`0` copies on ION; measures stage overhead) | Low | Low | **High** | **VERIFIED** (`0` host `memcpy` bytes; `~96 µs`/handoff; `B384->B640 = 29.94 ms < 30 ms`) |
| **13** | **Offline ARM64 NEON Weight Repacking / Fast Import** | `host/repack.cpp` (`vuzp`/`vtrn` NEON repacking) | **D** | **Low** (speeds one-time weight import; no runtime FPS impact) | Medium | Low | **High** | Deferred (QNN already packs offline) |
| **14** | **Mainline `ggml-hexagon` / GenieX Vision Execution (`CONV_2D`, `L2_NORM`, `FLASH_ATTN_EXT`)** | Mainline `ggml-hexagon` `80ca635e` (`conv2d-ops.c` `#32989`, `#34506`) | **C** | **Negative vs QNN** (FP16/F32 path lacks DLSS 5 INT8/U16 quantized Conv2d & Swin bias fusion; see `docs/GGUF_FULL.md`) | High | High | **High** | **Rejected** for production (tracked as research fallback) |
| **15** | **Custom Signed Native Distilled HexEn V81 Backend (`libhexen-distilled-v81.so`)** — single-dispatch `dspqueue`, 2-cacheline L2-DDR barrier, fused `64x32` Swin `K0–K6` in VTCM, in-Crouton `Gelu`/`SiLU`, V81 `qf16`/`Q6_Vqf32_equals_Vsf`, dual-64C HMX `:deep` | `pr34655`/`pr34657`/`pr34660` + Dragonfly `K0–K6` | **E** | **Transformative** (`1.8x–2.8x` theoretical speedup: `B512 ~5–7 ms`, `A512 ~18–24 ms`) | Very High | High (Windows Secure Boot DSP signing) | **High (arch)** / **Blocked (signing)** | **§7 Design** (`docs/NATIVE_V81_BACKEND_DESIGN.md`) |
| **16** | **Per-Channel Residual Scale Folding (`a_residual_scale_fold`)** — fold `bXX_fskip`/`bXX_askip` (`156` `ElementWiseMultiply` ops) | Constant/scale folding | **B** | **Blocked mathematically** (vectors are per-channel signed `[-0.38, +2.23]` with near-zero entries `-0.001` that blow up `1/alpha`) | Medium | High | **High (reject)** | **Rejected** after inspecting real weights |
| **17** | **Planar `Q8_0` KV Cache / GQA Split-KV / GDN Recurrent State / MoE Expert Cache** | `qwen35-decode.c`, `qwen35-gdn.c`, `qwen4-moe.c`, `host/expert-cache.cpp` | **F** | **None** (DLSS 5 has no autoregressive KV cache, no GDN recurrence, and no sparse MoE routing) | N/A | N/A | **High** | **Not transferable** (only the underlying planar-alignment principle transfers via Rank 3) |
| **18** | **`T=1` Permanent Zero-Scratch-DDR Whole-Model VTCM Residency** | `q35_decode_ctx_t` (`1.10 MiB` live state in `8 MiB` VTCM) | **F** | **Infeasible verbatim** (`A512` has `9 MiB` single tensor + `36 MiB` FFN + `15.2 MiB` U-Net skips > `8 MiB` VTCM) | N/A | N/A | **High** | **Generalized** via spatial strips & multi-stage `O=3` partitions (Ranks 1, 2, 7) |

---

## Execution Priority Summary

1. **Immediate High-Confidence Exact Wins (Categories A & B)**:
   - **Exp 2**: `kt_crd`, `vit_kt_fused`, `s2d_qv_d2s` (with QHAS Optrace proof of work eliminated vs relocated).
   - **Exp 4**: `A640` 8/9-stage **All-`O=3`** sub-partitioning, `A512` & `A448` multi-stage `O=3`, `B640` 5-stage `U16` isolation, and `B384 -> B640` `< 30 ms` target.
   - **Exp 3**: Stage-isolated cross-layer spatial tiling on `part_last` (`b30`/`b70`).
   - **Exp 5**: Exact `split_heads` + isolated approximate tracks (`b_m4_bprep_win1`, `b_direct_u16_epilogue`).
   - **Exp 6**: Persistent execution flags (`vtcm_retention`, `use_extended_udma`) + FastRPC/ION overhead audit.
2. **Long-Term Architectural Roadmap (Category E)**:
   - Complete standalone signed V81 backend design in [`docs/NATIVE_V81_BACKEND_DESIGN.md`](NATIVE_V81_BACKEND_DESIGN.md), strictly respecting Windows Secure Boot DSP signing policy.
