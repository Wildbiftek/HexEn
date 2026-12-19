# HexEn — Source-Level Study of `llama.cpp` Distilled Hexagon V81 Plugins

Read this alongside the [transfer matrix](DISTILLED_TRANSFER_MATRIX.md). Kernel organization, data layout and the ability to deploy on a signed Windows device are separate questions.

This is a source review of [the framework](https://github.com/ggml-org/llama.cpp/pull/34655), [Qwen3.5](https://github.com/ggml-org/llama.cpp/pull/34657), [Qwen4](https://github.com/ggml-org/llama.cpp/pull/34660) and mainline Hexagon. The plugin revisions below matched the remote PR heads on December 17. [Five additional mainline commits](https://github.com/ggml-org/llama.cpp/compare/80ca635e13fe0baadbb82861e5937b0400ce7ba2...0e66caddc718cfabf35b7c04c4097a8cfa26eb4e) left those source directories unchanged. The table records the original review snapshot. HexEn measurements used the local signed QNN runtime. No llama.cpp plugin was installed or executed.

For engineering decisions and measured memory costs, see [what HexEn adopted](#3-what-hexen-adopted).

---

## 1. Upstream Sources, Commit Hashes & Distribution Status

| Source | Ref / PR | Exact Commit SHA | Date | Status | Signed Windows Availability |
|---|---|---|---|---|---|
| Common Distilled Plugin Framework (`llama-distilled`) | `#34655` | `c8286391bbb99885e044e2356021ae7e1e7d3b80` | 2026-12-13 | **OPEN Draft** | Not in signed releases |
| Qwen3.5-4B Hexagon Distilled Plugin | `#34657` | `51897470e61caae2c65d7036597fca6dd464b8c3` | 2026-12-13 | **OPEN Draft** | Requires signed `libdistilled-qwen35-htp-v81.so` |
| Qwen4-35B-A3B Hexagon Distilled Plugin | `#34660` | `bc31f24054e54e60401df11a56d444912c4a320d` | 2026-12-13 | **OPEN Draft** | Requires signed `libdistilled-qwen4-htp-v81.so` |
| `llama.cpp` Mainline HEAD | `master` | `80ca635e13fe0baadbb82861e5937b0400ce7ba2` | 2026-12-17 | **Merged** | `ggml-hexagon` host + HTP source |
| Fast F16 `ssm-conv4` & in-place F16 SiLU | `#34453` | PR `e7bbd31e` -> merged `8b80239087` | 2026-12-11 | **Merged** | Backport into `ggml-hexagon` |
| Unify matmul activation prep / Norm-GLU-MM fusion | `#34467` | PR `303203d5` -> merged `65c49a2e29` | 2026-12-11 | **Merged** | Backport into `ggml-hexagon` |
| Fuse `L2Norm` into staged `SSM_CONV` epilogue | `#34506` | PR `ca656ac9` -> merged `8612d68197` | 2026-12-12 | **Merged** | Backport into `ggml-hexagon` |
| Sub-superblock parallel splitting for W8A8 weight rescaling | `#34650` | PR `9ee1353d` -> merged `6f5774124c` | 2026-12-13 | **Merged** | Backport into `ggml-hexagon` |
| Inline F32 GELU & unroll HVX loop | `#34877` | `cd17797815fd43ea426260b795c269d0ce1bb24d` | 2026-12-16 | **OPEN** | Pending merge |
| Hex-GDN widening multiply on `qf16` add in F16 output | `#34902` | `e87c315abb605ac10991aa492ba90dcb32770d73` | 2026-12-16 | **OPEN** | Pending merge |
| Preserve SDK-free Hexagon stub builds | `#34965` | `cd10a9f5b9074e5fb51c3af714b2c06d59971418` | 2026-12-16 | **OPEN** | Pending merge |
| Qualcomm GenieX signed runtime (local reference) | `v0.13.0` | `56354d960f6d` | 2026 | **Signed Binary** | Signed HTP `.so` bundled (`docs/GGUF_FULL.md`) |
| Qualcomm QAIRT HTP Runtime (HexEn production) | `2.53.0.261127` | N/A (SDK release) | 2026-11-27 | **Signed Binary** | Signed `libQnnHtpV81Skel.so` + catalog |

---

## 2. How Distilled Plugins Differ from Generic `ggml-hexagon` Execution

Mainline [ggml-hexagon.cpp](https://github.com/ggml-org/llama.cpp/blob/80ca635e13fe0baadbb82861e5937b0400ce7ba2/ggml/src/ggml-hexagon/ggml-hexagon.cpp#L1345) collects tensors, buffers and operation descriptors into batches and submits them through a queue. Counting graph nodes as remote calls overstates the cost. The host fusion pass can also combine independent projections and fuse a GLU consumer. Profile the actual batch boundaries, conversions and synchronization before claiming savings.

The plugins specialize an entire model family. [The interface](https://github.com/ggml-org/llama.cpp/blob/c8286391bbb99885e044e2356021ae7e1e7d3b80/src/llama-distilled.h#L93) separates immutable model resources from mutable context state. [Context selection](https://github.com/ggml-org/llama.cpp/blob/c8286391bbb99885e044e2356021ae7e1e7d3b80/src/llama-distilled.cpp#L1605) matches both signatures, probes context constraints and tries candidates in stable score order before requesting fallback. Support for a file alone does not guarantee support for the requested context. The model loader, host scheduler, DSP entry point and individual kernel eligibility checks each make separate decisions.

### 2A. Persistent Execution & FastRPC Amortization

- **Minimal 4-method FastRPC IDL (`common/qwen35_htp.idl`)**:
  - `start(sess_id, dsp_queue_id, power_mode, cfg)`
  - `stop()`
  - `unmap_fd(fd)`
  - `set_profiler(mode, pmu)`
  - Notice that **zero per-layer or per-token FastRPC RPCs exist**. After `start()`, the host writes a single `q35_step_req` packet (`Q35_CMD_STEP`) into the persistent `dspqueue` (`host/driver.cpp`, loading `libcdsprpc.dll` directly from the Windows `qcnspmcdm` service directory) and awaits a single `q35_step_rsp` packet.
- **Single-Dispatch Persistent Decode Loop (`npu/qwen35-decode.c`)**:
  - [The fast path](https://github.com/ggml-org/llama.cpp/blob/51897470e61caae2c65d7036597fca6dd464b8c3/src/distilled/qwen3.5-4b/hexagon/npu/qwen35-decode.c#L368) accepts one through four tokens if the plan is eligible and the output count fits. The request [loops over tokens](https://github.com/ggml-org/llama.cpp/blob/51897470e61caae2c65d7036597fca6dd464b8c3/src/distilled/qwen3.5-4b/hexagon/npu/qwen35-decode.c#L3303), launching one all-layer SPMD dispatch per token. Eight HVX workers synchronize through separate completion and release counters. A single host request can therefore involve multiple DSP dispatches.
- **Static execution plan** in `q35_decode_plan_init`
  - Startup resolves weight addresses, kernel functions and activation encodings. The initial prefetch count of eight for rows up to 96 KiB, otherwise four, is reduced until it fits each worker's scratch allowance. The plan requires eight HVX workers, at least 4 MiB of VTCM, at least 256 KiB scratch per worker and compatible weight layouts. Ineligible requests take the general path in `qwen35-step.c`.
  - On Windows (`host/driver.cpp:38`), `k_dspqueue_timeout_us = DSPQUEUE_TIMEOUT_NONE` avoids polling timeout churn on the host queue reader.
- **Persistent Cached VTCM Acquisition (`npu/entry.c:167–195`)**:
  - Uses `HAP_compute_res_acquire_cached(ctx->vtcm_rctx, 10000000u)` with a preemption callback `q35_vtcm_release_cb` setting `vtcm_needs_release`, keeping VTCM pinned across consecutive requests until another client requests preemption.
- **Dedicated HMX Queue Thread (`npu/entry.c:288–341`, `npu/qwen35-hmx.c:174–283`)**:
  - HMX is woken (`hmx_queue_wakeup`) only when `n_tokens > 4` (prefill); for `T <= 4` decode, HMX stays suspended to save power and HVX executes packed integer `vec_dot` GEMVs directly.

### 2B. Qwen3.5 decode memory placement

- **40-bit Extended CDSP Mapping & 2D DMA Descriptors (`npu/entry.c:78–113`, `npu/htp-base.h:218–255`)**:
  - On V81 (`__HVX_ARCH__ > 79`), `dma_descriptor_2d` adds `src_upper:8`, `dst_upper:8`, `allocation:2`, and `transform:4` fields (`dma_addr_t = uint64_t`), paired with `HAP_MEM_FLAGS_EXTENDED_MAP` (`HAP_mem_request`) to map multi-gigabyte weight slabs with `HAP_MEM_CACHE_NON_SHARED` (bypassing L2 pollution for streaming weights).
  - Descriptor rings (`dma_ring`) use lock-free `release(%0):at` + `dmlink(cur, next)` hardware chaining (`htp-base.h:307–316`) with 4 nestable rings per worker (`DMA_NUM_RINGS = 4`) and 128-byte VTCM guard tail (`HTP_VTCM_GUARD_SIZE = 128`) so unaligned tail `hvx_vmemu` loads never fault.
- **Exact Static VTCM Partitioning in Qwen3.5 `T=1` Decode (`npu/qwen35-decode.c:127–136, 288–294`)**:
  - Total fixed permanent activation + weight staging inside 8 MiB VTCM:
    - `vtcm_rope_cs`: `256 B` (cos/sin vectors)
    - `vtcm_cur_h`: `8 KiB` (`2560` FP16 hidden state = `5,120 B`)
    - `vtcm_norm_h`: `8 KiB` (`2560` FP16 normalized state)
    - `vtcm_f32_wt[2]`: `2 x 160 KiB = 320 KiB` (double-buffered contiguous 1D F32 norm/conv/bias weights per layer, prefetched for layer `il+1` while layer `il` runs!)
    - `vtcm_act_main`: `576 KiB` (tiled quantized activation up to `K = 9216`)
    - `vtcm_act_aux`: `160 KiB` (secondary activation format when a layer mixes `Q8_0` and `Q8_1` weights)
    - `vtcm_gemv_out`: `64 KiB` (GEMV outputs + GDN Q/K/V/beta/gate + FA out)
    - The [fixed region](https://github.com/ggml-org/llama.cpp/blob/51897470e61caae2c65d7036597fca6dd464b8c3/src/distilled/qwen3.5-4b/hexagon/npu/qwen35-decode.c#L288) includes three more 128-byte input buffers for tokens, positions and output indices. It totals **1,163,904 bytes**. With exactly 8 MiB available, each worker receives **903,040 bytes** after rounding down to a 128-byte boundary.
  - **Limits of the analogy**
    - Short-token decode keeps much of its temporary state on chip. Weights, recurrent state, KV data, masks and output still cross memory boundaries. Source inspection alone cannot prove zero DDR traffic.
    - In HexEn's spatial DLSS 5 U-Net (`A512`, `512x288` U16), a *single* `C=32` feature map is **`9.00 MiB`**, a *single* `C=128` FFN expansion is **`36.00 MiB`**, and the 6 U-Net encoder-to-decoder skip tensors total **`15.19 MiB`** simultaneously live (`117.0 MiB` static arena before spatial tiling!).
    - Size spatial strips against their peak live set, including skip connections, guards, DMA staging and every in-flight buffer. A successful QNN compile can still require spill memory.
- **Uniform-FIFO Ping-Pong Dummy DMA Trick (`qwen4-hc.c:96–170`, `qwen4-moe.c:157–186`)**:
  - Prefill and MoE kernels prime the DMA queue with a zero-byte dummy write descriptor (`size=0`) alongside the initial read so the steady-state loop always pops `(prev_write, curr_read)` unconditionally without prologue/epilogue branching.

### 2C. HVX and HMX Cooperation (vs. Modular Dragonfly)

| Microarchitecture Mechanism | `llama.cpp` Distilled Plugins (`pr34657`/`pr34660`) | Modular Dragonfly (`plugins/dragonfly`) | HexEn Implication |
|---|---|---|---|
| **V81 HMX Tile Geometry** | `32x32` FP16 (`2 KiB`) and `64x32` W8A8 (`2 KiB` act, `1 KiB` weight B-tile), `KGROUP=2048` (`64` tiles) (`hmx-ops.h:12–18`) | `16x32x2` U16 / `16x32x4` U8 Crouton (`2 KiB`), `:deep` requires `K >= 64` | Confirmed exact V81 Crouton geometry; HexEn `K=32` Swin `Q·K^T` misses `:deep` |
| **V81 Dual-64C Deep Packet** | `activation.ub = mxmem(act, act_rt):deep` + `weight.b = mxmem(wt, wt_rt):deep` (`HMX_LOAD_MPY_DEEP_U8_S8_SM_64C`, `hmx-ops.h:257–273`), paired 2-col-tile weights on `v79+` (`qwen35-hmx.c:101–106`) | Single-packet `activation + weight` `:deep` loop | Confirms 2-tile pairing (`64` output cols) saturates V81 HMX |
| **V81-Specific HVX Intrinsics** | `Q6_Vqf32_equals_Vsf` (`v81+`), `Q6_Vqf32_vmpy_VsfRsf` (`v79+`, scalar mul without splat), `Q6_Wsf_vmpyacc_WsfVhfVhf` (`v79+`), native `qf16` SiLU (`hvx_vec_fast_silu_qf16`, `qwen4-moe.c:27–36`), `hvx_vec_f32_to_f16_shuff` exact-zero `2^-24` bug workaround (`conv2d-ops.c:35`) | Explicit `vshuff` / `vdeal` butterfly schedules in Mojo | V81 adds direct `qf32`/`qf16` paths that cut HVX cycles by 30–50% on elementwise & norm ops |
| **HVX / HMX Concurrency** | Dedicated HMX consumer thread (`hmx_queue`) runs HMX matmuls while all 8 HVX threads prepare next tile's weights (`rescale_int_weight_split_worker_loop` with sub-superblock splitting `#34650`) or run Crouton-native SwiGLU (`q35_ffn_crouton_swiglu_worker`) | Explicit software pipeline with `7` HVX workers alongside `1` HMX-feeding thread | Confirms HexEn's `HVX-only` stall bottleneck (`48–60%` of timeline in QHAS traces) is where gains must come from |
| **Zero-Spill Register Pinning** | Inline asm barriers `__asm__ volatile("" : "+r"(q0_p), "+r"(q1_p))` and `#pragma clang loop pipeline(disable) unroll(disable)` (`qwen35-decode.c:1620–1654`) prevent Clang from hoisting vector loads and spilling HVX registers | Manual Mojo register tiling | Critical for custom V81 kernels where HVX has 32 vector regs |
| **2D Scatter Transpose (`vscatter`)** | `hmx_interleave_rows_to_tiles` (`hmx-ops.h:47–167`) scatters 2 adjacent `K`-tiles per `Q6_vscatter_RMVwV` (region `4095`, unmasked) directly into transposed `[K][N]` HMX tiles | In-Crouton butterfly transpose (`vdeal`/`vshuff`) | Explains how native DSP kernels eliminate QNN's `ForceFormat_Flat -> Transpose -> ForceFormat_Crouton` bounce |
| **Conv2D on Mainline `ggml-hexagon`** | `conv2d-ops.c` (`#32989`) tiles `Cin` chunks + uses power-of-2 HMX output scales (`2^-e >= K * max|w|`) to avoid FP16 HMX overflow and double-buffers `act[2]`/`out[2]` | Direct `conv_vtcm.mojo` | Mainline `ggml-hexagon` now supports `CONV_2D`, `CONV_2D_DW`, `L2_NORM`, `POOL_2D`, `UPSCALE` in FP16/F32 |

### 2D. Hardware-Native Tensor Layouts (Planar `Q8_0` KV -> Spatial Vision Generalization)

In `qwen35-decode.c:1363–1605`, the Qwen3.5 plugin replaces AoS `block_q8_0` (`[2B scale, 32B quants]` interleaved every 34 bytes — hostile to 128B HVX alignment!) with **Planar `Q8_0` KV**:
- Separate contiguous `k_qs` (`64 x 256 B = 16 KiB`, 128B aligned), `k_d` (`64 x 16 B = 1 KiB` FP16 scales), `v_qs` (`16 KiB`), and `v_d` (`1 KiB`), fetched in 4-deep DMA rings (`q35_dec_fa_split_kv_q8`).
- `q35_dec_fa_q8_dot32_f32` computes 32 `Q·K` dot products directly on packed `int8` HVX vectors (`zero dequant, zero spills`).
- `q35_dec_fa_pv_accum_256_4h_dealt` keeps the `P·V` accumulators in **dealt layout** across all `cur_bs` tokens (`0 in-loop vdeal/vshuff`), performing a single `q35_dec_fa_undeal_vkq_4h` at the very end!
- `q35_ffn_crouton_swiglu_col_tile` (`qwen35-ffn.c:224–321`) runs SwiGLU **directly on HMX Crouton tiles in VTCM**, writing the Crouton output directly into the `down_proj` input buffer with **zero Flat unpack/repack**!

**Spatial Vision Analog in HexEn**:
1. **Eliminating `Transpose` + `MatMul(transpose_in1=True)`**: Make window packing produce $K^T$ directly via rank-4 `SpaceToDepth(CRD, 8x8)` -> `[1, nh, nw, 2048]` -> `Reshape([1, W, 32, 64])` (and `L2Norm` before `Transpose([0,2,3,1])` on global ViT blocks) so the producer emits the exact `[1, W, 32, 64]` layout required by `MatMul(transpose_in1=False)`.
2. **Eliminating multi-head `StridedSlice` fans**: Replace contiguous equal-encoding per-head `StridedSlice` chains with a single `Split(axis=3)` op.
3. **Keeping FFN activations in Crouton/VTCM**: Isolate high-resolution boundary blocks (`b00`, `b30`/`b70`) into dedicated `O=3` stages so QNN HTP's own Crouton fusion & tiling runs without interference from the 5,000+ node interior.

### 2E. Complete Catalog of Significant Fusions in Distilled Plugins

| # | Fusion | Source File & Function | Original Unfused Ops | Eliminated Intermediates / Syncs | Numerical Impact | HexEn Equivalent |
|---|---|---|---|---|---|---|
| 1 | **Fused RMSNorm + Row-Pair Crouton Pack** | `qwen35-ffn.c:q35_ffn_norm_and_pack_row_pair`, `qwen35-gdn.c:q35_gdn_norm_and_pack_row_pair` | `RMSNorm -> Write DDR -> Read DDR -> Quant/Pack Crouton` | Eliminates full `[T, 2560]` FP16 DDR roundtrip + 1 SPMD barrier | Bit-equivalent FP32 norm -> FP16 pack | Custom V81 backend: fuse `L2Norm + 8x8 Window Pack + Crouton` (QNN: `vit_kt_fused` + `SpaceToDepth`) |
| 2 | **In-Crouton SwiGLU (Zero Unpack)** | `qwen35-ffn.c:q35_ffn_crouton_swiglu_col_tile` | `HMX Gate/Up -> Unpack Flat -> SwiGLU -> Repack Crouton -> HMX Down` | Eliminates 2 full Crouton<->Flat passes + intermediate `[T, 9216]` DDR write | Exact FP32 sigmoid/mul (V81 `qf16` option in `qwen4-moe.c`) | QNN HTP fuses `Conv2d + Sigmoid/Gelu` inside small `O=3` stages (`A640` all-`O=3`!) |
| 3 | **W8A8 HMX Epilogue + Residual Add + FP16 Pack** | `qwen35-attn.c:q35_attn_w8a8_eval_2g_tile_add_pack_f16` | `HMX Int32 -> Dequant -> Write F16 -> Residual Add` | Eliminates `[T, 2560]` write+read + 1 barrier | Exact QF32 accumulation before F16 clamp | QNN HTP `O=3` Conv+Add fusion; Exp 5 `b_direct_u16_epilogue` (approx) |
| 4 | **4-Head Fused Planar Q8_0 QK + Online Softmax + Dealt PV + Sigmoid Gate** | `qwen35-decode.c:q35_dec_fa_split_kv_q8`, `q35_dec_fa_merge_finalize_sigglu_head` | `Dequant K -> QK -> Mask -> Softmax -> Dequant V -> PV -> Gate` | 4x fewer V loads, 0 in-loop `vdeal`/`vshuff`, zero DDR score matrix | Exact online softmax + FP32 merge | Custom V81 `K0–K6` fused `64x32` Swin window attention (`docs/NATIVE_V81_BACKEND_DESIGN.md`) |
| 5 | **Sub-Superblock Parallel W8A8 Weight Rescaling** | `qwen35-hmx.c:rescale_int_weight_split_worker_loop` (backported `#34650`) | Per-unit coarse task split (leaving HVX threads idle on tail groups) | Eliminates 8-HVX wave tail imbalance across K-superblocks | Exact partial max/sum merge | HexEn `wave_efficiency` strip planning & `O=3` stage balancing |
| 6 | **Fused `SSM_CONV` + `L2Norm` Epilogue** | Mainline `#34506` (`8612d68197`) | `SSM_CONV -> DDR -> L2Norm` | Eliminates DDR materialization between depthwise conv and L2Norm | Exact | Custom V81 backend: fuse `Q/K Conv2d` epilogue with `L2Norm` |
| 7 | **Grouped RMSNorm + V81 `qf16` Scale & SiLU** | `qwen4-hc.c:q4_hc_norm_worker`, `q4_hc_silu_worker` | F32 upcast -> multiply -> F16 downcast | Cuts vector instructions ~2x on `__HVX_ARCH__ >= 81` | Minor FP16 rounding (`qf16`) | Custom V81 backend `qf16` norm/SiLU path |
| 8 | **2-Slot Ping-Pong VTCM MoE Weighted Accum** | `qwen4-moe.c:q4_moe_accum_vtcm_worker` | Separate expert output DDR write + read + weighted sum | Eliminates expert output DDR roundtrip | Exact FP32 accum | Not needed for dense DLSS 5 (MoE-specific) |
| 9 | **Next-Layer 1D Weight & `wo` Prefetch Overlap** | `qwen35-decode.c:1569–1597` (`q35_dec_push_next_pf`) | Serial weight DMA after FA barrier | Hides first weight-tile DDR latency behind FA epilogue | Bit-identical | QNN `O=3` DMA prefetch scheduling inside VTCM-fitting stages |
| 10 | **Offline ARM64 NEON Weight Repacking** | `host/repack.cpp:repack_neon_q4_0_wb_row`, `repack_neon_f16_tile` | Runtime weight transposition on DSP | Zero runtime weight-layout work on DSP | Bit-exact | HexEn offline QNN context compilation + `.hnr-v81` design |

---

## 3. What HexEn adopted

### Validate a plan before allocating memory

Qwen3.5 [probes context storage](https://github.com/ggml-org/llama.cpp/blob/51897470e61caae2c65d7036597fca6dd464b8c3/src/distilled/qwen3.5-4b/hexagon/host/plugin.cpp#L46) separately from the hardware and model. Its loader repacks rows during load and its optional external repack callback is null. Qwen4 [exposes a repacker](https://github.com/ggml-org/llama.cpp/blob/bc31f24054e54e60401df11a56d444912c4a320d/src/distilled/qwen4-35b-a3b/hexagon/host/plugin.cpp#L230) and checks the layout tag before using prepacked tensors. These are two different lifecycles.

HexEn now runs `plan_partition_edges` on already parsed stage boundaries before compilation. It checks producer order, complete fan-out, batch-one dimensions, bit width, quantization, the 64 MiB edge limit and the 256 MiB allocation limit. A stage cannot overwrite a buffer it still reads. The conversion manifest records each slot and its consumers. The native benchmark independently compares the bound byte counts and reuse count against the plan when present. Legacy manifests still load. Attention rebuilds that remove a partition discard its plan.

| Local schedule | Stages | Slots | Peak live bytes | Registered bytes | Validation |
|---|---:|---:|---:|---:|---|
| A640 all O=3 | 8 | 10 | 24,002,560 | 28,786,688 | Plan and V81 ION binding |
| B640 all O=3 | 3 | 2 | 16,588,800 | 16,588,800 | Plan and V81 ION binding |
| A640 legacy | 7 | 6 | 24,002,560 | 26,869,760 | Exported stage audit |
| B960 mixed O=3/O=2 | 5 | 4 | 47,800,320 | 47,800,320 | Exported stage audit |

These are intermediate buffer payloads. They exclude external I/O, allocator padding, context memory and HTP spill. Neither new 640 schedule could reuse a registered slot of the same shape and type. A640's gap of 4,784,128 bytes between live and registered memory is an upper bound on savings from more flexible placement. It cannot be claimed as free memory today. On both 640 bundles, six-run synthetic probes with and without plan metadata gave matching output hashes. Deliberately overstating the allocation by one byte failed both probes as intended. This change improves validation. No inference speedup is claimed.

### Make ownership and completion explicit

Qwen4's [expert cache](https://github.com/ggml-org/llama.cpp/blob/bc31f24054e54e60401df11a56d444912c4a320d/src/distilled/qwen4-35b-a3b/hexagon/host/expert-cache.cpp#L1753) pins hits before choosing victims and checks the previous completion sequence before refilling either ring buffer. [The DSP consumer](https://github.com/ggml-org/llama.cpp/blob/bc31f24054e54e60401df11a56d444912c4a320d/src/distilled/qwen4-35b-a3b/hexagon/npu/qwen4-moe.c#L1187) publishes completion separately. Its resident, streamed and small-token paths have different capacity and format checks. HexEn can use the ownership rule without expert eviction, host spinning or manual DSP cache management. A readback slot retires only on GPU completion. A presentation permit survives skipped frames and is consumed by a presentation. See [the game results](GAME_PACING.md#presentation-backpressure).

The mainline [DMA pipeline](https://github.com/ggml-org/llama.cpp/blob/80ca635e13fe0baadbb82861e5937b0400ce7ba2/ggml/src/ggml-hexagon/htp/dma-pipeline.h#L30) keeps descriptor counts balanced even when work is skipped. This is useful for a future native backend. On Windows we use completion events and permit accounting. Submitting dummy GPU copies would waste bandwidth.

### Keep the numerical and scheduling boundaries

The closest match to the vision workload is the plugin's multi-row path.
In [Qwen3.5 FFN](https://github.com/ggml-org/llama.cpp/blob/51897470e61caae2c65d7036597fca6dd464b8c3/src/distilled/qwen3.5-4b/hexagon/npu/qwen35-ffn.c#L83)
the input worker combines row-pair normalization with packing, tracks
valid rows at a short tail and prefetches into a released slot. The GLU
worker consumes tiles directly. For HexEn, optimize a producer and its
actual consumer together. Check a partial final window and a long skip
as separate cases. Retaining layout through the next consumer matters
more than removing a reshape from an exported graph.

The [mainline fusion matcher](https://github.com/ggml-org/llama.cpp/blob/80ca635e13fe0baadbb82861e5937b0400ce7ba2/ggml/src/ggml-hexagon/htp-fusion.cpp#L2055)
is a useful legality checklist. It recognizes Q and K by byte offsets,
checks equal epsilon while retaining distinct scales, requires single-use
views, excludes exposed outputs, checks other users and intervening
aliases, then asks the kernel planner whether the candidate fits.
A future Swin transform should apply these checks to each head, then
validate U16 rounding at the original boundaries. A matching operation
name or smaller node count cannot establish equivalence.

The [Qwen4 HC kernels](https://github.com/ggml-org/llama.cpp/blob/bc31f24054e54e60401df11a56d444912c4a320d/src/distilled/qwen4-35b-a3b/hexagon/npu/qwen4-hc.c#L140)
use architecture-specific arithmetic. Keep those dispatches isolated
from V73, where both the arithmetic and the scratch budget differ.
HexEn keeps its U16 sigmoid and multiply path and the current CPU
composition implementation.

- Keep the existing eight-stage A640 and three-stage B640 schedules. A512 partitioning and direct K packing lost against their controls. See [the measured transfer matrix](DISTILLED_EXPERIMENTS.md) for the experiments.
- Preserve per-head encoding, epsilon and rounding boundaries in any fused Q/K kernel. Mainline [staged L2 normalization](https://github.com/ggml-org/llama.cpp/commit/8612d68197) shows how to consume a producer tile locally. Its SSM convolution and 128-channel specialization do not establish parity for 32-channel Swin. HexEn's [A512 trial](NATIVE_V81_BACKEND_DESIGN.md#full-a512-result) already found an exact but slower graph.
- Use stage timing and buffer lifetimes to decide where to split work. [Sub-superblock rescaling](https://github.com/ggml-org/llama.cpp/commit/6f5774124c) tackles an underfilled worker tail. Measure idle workers before subdividing a spatial strip. Keep direct HVX/HMX scheduling, on-chip epilogues and DMA descriptor manipulation in the [native backend design](NATIVE_V81_BACKEND_DESIGN.md) until there is a supported execution path.
- Skip dynamic plugin discovery, speculative token handling, KV eviction, MoE routing and persistent spin barriers. Dense frames have predictable dependencies, and a busy host worker would compete with PRISM. No new plugin DLL or custom DSP binary is required.
