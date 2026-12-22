# Fixed-shape software distillation

The aim of these experiments is to exploit shapes known at build time. The [signed-device transfer matrix](DISTILLED_TRANSFER_MATRIX.md) distinguishes portable scheduling changes from backend research.

These developer experiments specialize inference for an exported network, grid and device. They retain the trained parameters. No training, plugin installation, signing changes or new DSP binaries are involved. The overlay still loads its signed QNN bundle. Research tools live outside the launch path.

## Repeat a search

Run from the repository root. Use the same calibrated installed model, QAIRT SDK, pinned GenieX package and prepared [GGUF fixtures](GGUF_FULL.md) for comparisons. The optional frame file contains one local 2880×1800 BGRA path per line. Keep all inputs, compiled contexts, GGUFs and raw probes private and outside version control.

~~~powershell
.\.venv\Scripts\python.exe -B -m scripts.distill qnn --target b512 b640 a512 --budget 4 --batch 2 --jobs 1 --runs 60 --rounds 6 --frames-list results/npu_main/unique.txt --verify-render
.\.venv\Scripts\python.exe -B -m scripts.distill ggml --target b512 --budget 11 --runs 6 --rounds 4
.\.venv\Scripts\python.exe -B -m scripts.benchmark_ggml --backend hexagon --kernel attn --rows 64 4096 --rounds 4 --qnn --block
.\.venv\Scripts\python.exe -B -m scripts.distill_profile --target b512 b640 a512
~~~

Omit the frame list and render option for synthetic screening. The QNN profile command builds a separate ARM64 diagnostic, checks the power vote and both ION registrations, warms each graph, then queries BASIC events. A failed async submission is recorded once. Its result has no inferred submit/wait split. Keep profiling, benchmark and compilation sessions separate. The QNN compiler can take many minutes per graph and several GiB per job. Increase `--jobs` only when memory permits. No deployment command runs here.

* `scripts.distill` calls the strip tuner's emitter, compiler receipts, inference probes, alternating order, latency and energy gates. Both searches share identity, checkpoint, paired measurement, error and statistics code. A lock serializes searches in one output root. Use the default `results/distill` on a local drive. Each target has a build cache and independent measurement records. A record contains the specification, status, raw digests or error metrics, timing rounds and failure reasons. A build marked failed stays excluded. A new output root forces a retry. An interrupted call without a completed record can resume.
* Compilation keys cover the graph, static files, quantizers, session, model and context hashes, QAIRT host libraries, compiler executable and rewrite code. Measurement keys additionally cover the machine and driver inventory, backend and evaluator versions, fixtures, target, cohort and repetition settings. GGML checks model, input, oracle and runtime hashes. A new cohort gets fresh control measurements. Keep the original bundle in place for relative static file references.
* The initial QNN pair uses shared input packing per field and per strip. A failed joint rewrite puts unshifted encoder-only trials first. Further budgets explore one coordinate at a time, strip heights paired with layout changes, merge/FFN bands and skip lifetimes. A diverse latency beam retains exact intermediate candidates even when they missed the promotion threshold. The shortlist uses traffic, working-set risk and node count. Neither raw mismatches nor a planner run can qualify for production. No Bayesian fit is justified by this sample size.
* Supply `--seed` with a JSON array of plans to transfer schedule ideas. For example `[{"windows":{"b00":"field"},"b30":4}]` changes the encoder and the B decoder height. `[{"attention":"combined","fa":2}]` selects a signed GGML combination. Use `--budget 1` to isolate either. A plan carries no measurements across machines. Per-grid metadata and the pinned backend constrain which plans can execute.
* For QNN, `--time-rejected` also measures raw mismatches in the approximate track. Their output and rejection remain explicit. `--verify-render` uses the existing staging gate for successful exact screens and checks all standalone presets. The original full-ladder acceptance, rollback, frame-pacing and energy requirements still apply before installation. No new schedule name is added to the converter from screening alone.
* For numerical diagnostics run `python -m scripts.distill_quality <build-record-path> --frames-list <list> --latency 13.9` with the measured single-pass latency. This validates the compile receipt and uses a temporary single-graph binding, including a same-grid double pass where available. Temporal strength is 0.30 with reprojection and local motion. Cadence is simulated at 60 Hz. PSNR uses BGR bytes, SSIM uses non-overlapping 8×8 luma blocks. Tone-tail MAE, consecutive error change and stationary/moving masks are diagnostic proxies. They do not prove freedom from ghosting. Generated frames are temporary.

## What transfers from llama.cpp

Reviewed December 14, 2026. [Common framework #34655](https://github.com/ggml-org/llama.cpp/pull/34655), [Qwen3.5 #34657](https://github.com/ggml-org/llama.cpp/pull/34657) and [Qwen4 #34660](https://github.com/ggml-org/llama.cpp/pull/34660) were drafts. The [framework specification](https://github.com/ggml-org/llama.cpp/blob/c8286391bbb9/docs/distilled/README.md) separates model compatibility, execution compatibility and run-time checks. HexEn guards input identity, device placement and output parity at those boundaries. An unsupported case fails closed. The [4B implementation](https://github.com/ggml-org/llama.cpp/blob/51897470e61c/docs/distilled/hexagon/qwen3.5-4b.md) and [35B implementation](https://github.com/ggml-org/llama.cpp/blob/bc31f24054e5/docs/distilled/hexagon/qwen4-35b-a3b.md) motivate fixed dimensions, reusable arenas and moving invariant packing out of the execution loop.

The [4B backport notes](https://github.com/ggml-org/llama.cpp/blob/51897470e61c/docs/distilled/hexagon/qwen3.5-4b-backport-ideas.md) report tradeoffs from narrow tiles, extra quantization, precomputed metadata and low-precision nonlinearities. The [35B notes](https://github.com/ggml-org/llama.cpp/blob/bc31f24054e5/docs/distilled/hexagon/qwen4-35b-a3b-backport-ideas.md) motivate testing coalesced transfers and mixed accumulation. Reuse and overlap also matter for vision, but causal decoding, expert paging and token selection have no role here. The overlay already has persistent QNN contexts, registered input/output memory, separate inference work and temporal reuse. Keep those paths intact.

| Merged work | Application to this experiment |
|---|---|
| [#32582](https://github.com/ggml-org/llama.cpp/pull/32582) | Inspect actual HMX kernel selection, experiment with selective casts and keep global lowering disabled. |
| [#34453](https://github.com/ggml-org/llama.cpp/pull/34453) | Activation instructions can dominate after projection fusion. Swin FFNs have no GLU gate. |
| [#34467](https://github.com/ggml-org/llama.cpp/pull/34467) | Group shared-input QKV before any consumer. Keep the skip ready for the contraction and output projection. |
| [#34506](https://github.com/ggml-org/llama.cpp/pull/34506) | Staged normalization is useful inspiration. The implementation matches an SSM convolution and specific views. Swin uses independent C32 L2 norms. |
| [#34650](https://github.com/ggml-org/llama.cpp/pull/34650) | Test stride compatibility and small-head workload shape. Decoder-specific KV reuse does not extend across independent image windows. |

The latest Hexagon change in the checked mainline history was [6f5774124c](https://github.com/ggml-org/llama.cpp/commit/6f5774124c), after the [host stub](https://github.com/ggml-org/llama.cpp/commit/6790357d4f). Neither is a compatible replacement for the pinned [GenieX 0.13.0](https://github.com/qualcomm/GenieX/releases/tag/v0.13.0) host and V81 DSP pair. The local package hashes matched the pin, and Windows reported a valid Microsoft Windows Hardware Compatibility Publisher catalog. The available signed device ran the actual graphs. No code from a downloaded PR ran.

## Memory model and guardrails

`estimate(nodes, tensors, profile, detail=True)` reports producers, consumers, last reads, physical byte estimates rounded to alignment, residual overlap, same-size storage reuse, aliasable reshapes, pad expansion, layout traffic and per-region totals. A slice charges its selected extent. Every other materialized edge pays for reading and writing. Convolution and matrix product estimates count two operations per multiply-accumulate. Other operation weights are heuristic. Potential HMX-aligned work, HVX work and arithmetic intensity help compare graph formulations. The export order is visible. The compiled schedule, fusion, cache hits, DMA overlap and actual DRAM bytes are not observable from this model.

For v81 the resource profile uses 128-byte alignment, 32-channel tiles and eight HVX threads. The search reserves 2 MiB of the 8 MiB nominal VTCM as an explicit heuristic. Double-buffer risk uses two activation sets plus constants and optional scratch. This flags whole exports that need internal tiling. It cannot predict a particular spill. The compiler's spill/fill allocation is a separate measurement. Supply calibrated `hmx`, `hvx` and `ddr` rates in operations/s and bytes/s to get a roofline estimate. Without independently measured rates the estimate stays empty. The older and future v73, v75, v79 and v85 profiles deliberately leave unverified capacities and rates unknown. Only v81 is wired for physical execution.

The QNN rewrite moves one spatial permutation before three bias-free 1×1 projections. Each branch retains its quantizer and original per-pixel normalization. The shifted decoder moves constant zero padding across the projections only after checking for zero bias. This is algebraically valid in FP32. A compiler may change quantized edge rounding. Verification therefore includes every U16 output channel including the temporal lane. All heads retain batch one, 64 tokens, 32 channels and at most 384 windows per strip. The old FFN path keeps U8 GELU and U16 sigmoid/multiply. Existing per-grid optimization level, DLBC, HMX timeout, polling and registered buffers were retained. No optimizer flag was inferred from a lower allocation.

## Signed GGML details

The [pinned fusion implementation](https://github.com/ggml-org/llama.cpp/blob/56354d960f6da37d0de1d52f3cc5254b24298423/ggml/src/ggml-hexagon/htp-fusion.cpp) checks shared activation pointers, compatible weight types, K, tiling, selected kernel and HMX count for multi-projection fusion. F16 stacking needs K divisible by 32. The residual epilogue needs compatible shapes, types and contiguity and a viable tile solver result. The graph already uses contiguous output-major F16 projection weights and FP32 feature/residual values. The new experiments preserve the single resident graph and precomputed boundary maps. One host compute call can still contain multiple HTP batches.

Each GGML record lists the geometry per block. B and A at 512×288 use 30 and 70 attention sites respectively. Spatial windows have 64 tokens and one 32-channel vector per head. C32, C64, C128, C256 and C512 have 1, 2, 4, 8 and 16 heads. The first and shifted last C32 fields have 2,304 and 2,405 windows. Spatial bias is a learned 64×64 prior per head, multiplied by the same head temperature used for Q. Invalid padded inputs are zeroed. The eight C1024 bottleneck sites have 32 heads, one global sequence and no spatial prior. Sequence lengths depend on the grid.

* `direct` folds the flash output order into the inverse gather index before upload. `group` bounds the independent window group to a divisor of the window count. No keys are shared between windows.
* `strided` retains compatible multi-head views. `pack` replaces regular gathers with verified reshape/transpose pairs. `combined` also handles the inverse regular permutation. Irregular shifted blocks keep their original maps. `selective` additionally casts only the C32 QKV input, retaining normalization and accumulation boundaries. `scale` moves the uniform C32 temperature into FlashAttention.
* The isolated attention harness disables runtime weight repacking for mutable K/V. In the [host backend](https://github.com/ggml-org/llama.cpp/blob/56354d960f6da37d0de1d52f3cc5254b24298423/ggml/src/ggml-hexagon/ggml-hexagon.cpp) eligible leaf left operands are tiled once. Replacing a tiled leaf with untransformed activation bytes on the next upload corrupts that comparison. Whole-network weights retain normal repacking. `blocked` includes the CPU V transpose in transfer-inclusive time. GGUF loading, preparation and one-time uploads are outside resident timing.
* On B512, requesting integer attention still selected `hmx-f16-seq` for all 60 profiled calls across two submissions. At 512 the combined graph retained one QKV fusion per block and 40 B or 104 A fused projection/add operations per submission. Even after removing many contiguous copies the selected small-head kernel remained the main cost.

## Hardware results

Snapdragon X2 Elite Extreme X2E94100, Windows ARM64 build 28000, V81 driver 30.0.230.10000, QAIRT 2.53.0.261127 SDK HTP. Separate GGML process with the signed GenieX 0.13.0 set. The 1× production table uses two runs of the installed five-graph binaries copied into isolated folders. Each run warmed each graph ten times then timed 48 executions. Values are medians of the two per-run statistics. One additional A run failed during a later chain with FastRPC/QNN 1003. It was discarded and the repeat limited to the five singles and 512→512. The A448 result is materially slower than the historical 34.58 ms.

| Grid | B median / p95 ms | A median / p95 ms | B GGML batch → heads ms | A GGML batch → heads ms |
|---|---:|---:|---:|---:|
| 320×192 | 6.22 / 6.33 | 20.76 / 20.89 | 117.59 → 111.05 | 189.63 → 181.38 |
| 384×224 | 8.53 / 8.63 | 29.03 / 29.20 | 158.51 → 150.67 | 254.36 → 242.24 |
| 448×256 | 10.40 / 10.64 | 37.02 / 37.19 | 208.45 → 195.69 | 328.16 → 311.75 |
| 512×288 | 13.90 / 14.09 | 47.08 / 47.29 | 271.91 → 259.01 | 430.59 → 407.21 |
| 640×360 | 21.35 / 21.62 | 122.74 / 123.69 | 416.63 → 400.76 | 651.46 → 626.42 |

B512→512 took 27.77 ms and A512→512 94.27 ms for the back-to-back graph calls. This excludes the overlay's intermediate feature work. GGML columns are the initial six-call resident screen with global lowering off. Treat small differences as provisional.

### QNN schedule decisions

Thirteen challengers, three separately compiled controls, no promotions. Each isolated graph saw four synthetic and 20 distinct local frame inputs. Four rounds alternated and rotated all arms with 80, 56 and 32 timed calls per B512, B640 and A512 arm respectively. All challengers lost every paired median comparison. Seven passed all U16 probes. The other six were measured under `--time-rejected` for diagnosis. The signed graphs used the existing O3, 8 MiB allocation, DLBC and eight HVX threads. Earlier [silicon tests](HEXAGON_V81_X2EE_DLSS5_SOTA.md) found reduced HVX counts slower, retention/cached weights within noise and splitting unsupported. This run retained those settings. No generic flag sweep was repeated.

| Grid and shared packing | Nodes | Spill MiB | Logical layout MiB | Median / p95 ms | U16 |
|---|---:|---:|---:|---:|---|
| B512 control | 4251 | 13.5625 | 516.68 | 13.487 / 13.667 | exact |
| Both field | 4075 | 13.1875 | 461.50 | 15.171 / 15.327 | changed |
| Both strip | 4179 | 9.875 | 424.71 | 13.992 / 14.152 | changed |
| Encoder field | 4146 | 13.50 | 498.68 | 13.786 / 14.006 | exact |
| Encoder strip | 4210 | 13.50 | 480.68 | 14.416 / 14.623 | exact |
| Encoder field + merge FFN24 | 4259 | 13.5625 | 518.93 | 13.896 / 14.085 | exact |
| Encoder strip + four rows | 4162 | 13.5625 | 480.68 | 14.378 / 14.556 | exact |
| Encoder field + 4/4 | 4154 | 13.625 | 498.68 | 13.667 / 13.857 | exact |
| B640 control | 4842 | 28.3125 | 823.60 | 20.400 / 20.554 | exact |
| Both field | 4432 | 34.875 | 737.75 | 25.415 / 25.619 | changed |
| Both strip | 4692 | 29.25 | 680.52 | 21.117 / 21.301 | changed |
| Encoder field | 4638 | 29.0625 | 795.48 | 21.187 / 21.438 | exact |
| Encoder field + 4/4 | 4319 | 32.0625 | 795.48 | 21.739 / 21.960 | exact |
| A512 control | 6908 | 14.50 | 1475.11 | 46.449 / 46.673 | exact |
| Both field | 6768 | 51.00 | 1364.75 | 52.790 / 53.101 | changed |
| Both strip | 6848 | 14.625 | 1291.17 | 48.345 / 48.500 | changed |

The most aggressive B512 strip trial cut logical traffic from 1843.83 to 1753.89 MiB and reduced spill allocation by 27%. Repeating small projections increased latency. The field trial's differences on the first synthetic input were confined to the last four rows. Testing the encoder separately recovered exact output. In 20-frame asynchronous cadence simulation, encoder-only field packing matched all rendered BGR bytes for 1× and 2×. Both-field packing gave 107.40 dB and 56.96 dB respectively, with mean luma SSIM 0.99999999 and 0.99936. For both-field double pass the worst BGR difference was 9 levels. Mean shadow and highlight absolute luma errors were 0.111 and 0.070, with a consecutive error change of 0.120 levels averaged over the sequence including the initial zero. The temporal lane can amplify sparse changes. None of these observations establish the compiler's internal cause.

A separate 12-sample BASIC profile of each installed context recorded these nested event medians. Times must not be added together. The SDK returned unsupported (1000) from graphExecuteAsync, so host submission and completion waiting cannot be timed independently here. HexEn's asynchronous overlay mode uses a worker around the blocking API.

| Grid | Host blocking | Host RPC | HTP RPC | Accelerator | Accelerator excluding wait |
|---|---:|---:|---:|---:|---:|
| B512 | 13.955 | 13.915 | 13.677 | 13.604 | 13.523 |
| B640 | 21.556 | 21.512 | 21.288 | 21.215 | 21.126 |
| A512 | 47.445 | 47.399 | 47.188 | 47.113 | 47.006 |

### Attention and block measurements

Four alternating rounds of 50 calls per mode. The isolated A512 attention harness uses normalized Q/K, learned temperature and bias from block zero. The GGML block includes both pointwise residual paths, FFN, projections, L2 normalization and attention on prepacked windows. The spatial QNN block also includes window permutation and reconstruction. The QNN timing probe uses patterned U16 inputs, so this compares shapes and execution paths. GGML is checked independently against its numerical reference.

| Workload | QNN µs | Flash batch µs | Flash heads µs | Explicit µs | Explicit with pretransposed V µs |
|---|---:|---:|---:|---:|---:|
| One 64×32 window | 34.4 | 91.6 | 94.7 | 97.5 | 91.6 |
| 64 windows | 99.3 | 942.9 | 824.8 | 1060.0 | 1045.8 |
| Full 4,096-position block | 200.9 | 1739.1 | 1610.8 | 1834.2 | — |

The one-window tie disappeared with transfers and V preparation (144.2 versus 91.9 µs). At 64 windows the heads layout took 930.3 µs with transfers versus 1102.8 µs for blocked attention. The best block was 8.0× QNN. Maximum absolute errors stayed below 0.0033 in the isolated tests and 0.00043 in the complete block. A previous run with leaf repacking enabled exceeded 0.4 at 64 windows. The harness now guards that setting separately from the network.

### Complete signed GGML networks

The fresh two-submission profile averaged 270.81 ms of named operations on B512 and 425.85 on A512. FlashAttention accounted for 129.92 and 215.68 ms, activation for 32.30 and 42.06, standalone matmul for 30.93 and 46.17, L2 normalization for 24.18 and 41.81, and row gathers for 25.60 and 32.83. Fused matrix operations have separate counters. This reproduces the main bottleneck in the earlier profile, with higher measured FlashAttention and matmul times.

Two five-call B512 screening rounds put direct remapping at 257.73 ms, grouping at 256.85, strided at 257.13, regular packing at 254.31 and the combination at 249.45. Explicit bias/softmax took 285.49 ms with 0.03140 peak feature error against GGML batch. Moving uniform temperature to the flash scale took 255.80 ms with 0.02945 error. Both failed the 0.01 cutoff. The selective C32 cast matched this fixture and lost to combined. This does not establish general numerical equivalence.

Four alternating six-call confirmation rounds, resident median / median of per-round p95 in ms. Each arm warms once after persistent graph construction. Six samples make each arm's p95 its maximum. One heads-layout B512 round had a 5654.72 ms maximum. Its origin was undetermined and the observation remains in the raw record.

| Grid | Batch | Previous heads | Combined | Combined + selective cast | Combined / installed QNN |
|---|---:|---:|---:|---:|---:|
| B512 | 272.84 / 274.94 | 259.09 / 260.47 | 249.62 / 251.04 | 250.68 / 251.70 | 17.96× |
| B640 | 418.05 / 421.78 | 401.56 / 403.34 | 387.05 / 389.36 | 388.75 / 391.98 | 18.13× |
| A512 | 428.86 / 430.71 | 409.56 / 411.68 | 398.02 / 400.77 | 401.05 / 403.43 | 8.45× |

The combined path won all four comparisons against heads on each priority grid and matched the GGML batch results byte for byte on the prepared fixture. It remains experimental. No claim of equality to QNN or of temporal parity across other frames follows. The signed backend does not provide a separate host-submit versus wait split for the synchronous GGML compute call. The OPBATCH profile confirms device work.

On B512 combined, setup through graph allocation and static uploads took a median 245.73 ms. Input upload took 4.47 ms and readback 0.075 ms. Intermediate allocation fell from 121.5 MiB with heads to 117 MiB. In two profiled submissions CONT counts fell from 172 to 32 and GET_ROWS from 148 to 136. A512 combined used the same 121.5 MiB as heads and B640 used 189.84 MiB on both. Startup and transfer timings are excluded from the execution table.

To reproduce the confirmation, save the following as a local seed JSON and pass its path to `scripts.distill ggml --seed <path> --budget 3 --target b512 b640 a512 --runs 6 --rounds 4`.

~~~json
[{"attention":"flash","fa":2},{"attention":"combined","fa":2},{"attention":"selective","fa":2}]
~~~

The other seven grids had two alternating four-call screening rounds. Each combined output matched the GGML control fixture. These are short screens and have lower confidence than the priority confirmations.

| Grid | Batch median / p95 ms | Combined median / p95 ms |
|---|---:|---:|
| B320 | 117.73 / 118.23 | 108.60 / 109.48 |
| B384 | 158.96 / 159.32 | 146.74 / 147.75 |
| B448 | 207.20 / 208.07 | 191.06 / 191.79 |
| A320 | 189.72 / 190.34 | 177.65 / 178.30 |
| A384 | 254.71 / 255.19 | 236.76 / 237.88 |
| A448 | 328.32 / 330.00 | 306.00 / 307.27 |
| A640 | 651.68 / 653.93 | 611.93 / 613.01 |

Across the common search records, counting a proposal once per grid and excluding controls and repeated confirmation cohorts, QNN evaluated 13 challengers and rejected all 13. GGML evaluated 24, rejected two and retained 22 as experimental screens. The earlier all-grid baseline survey and microbenchmarks are separate. No production promotion occurred. The new GGML path is opt-in. The previous full-model tuner remains usable.

### Frame pacing and power

The B512 encoder-field schedule was the exact candidate that reduced spill without introducing extra FFN bands. It lost isolated timing, so this was a diagnostic comparison only. Two alternating eight-second runs per configuration used 20 local frames at a nominal 60 Hz, eight threads, boost 1.75, asynchronous reprojection and local motion. This compares the installed ladder against a temporary single-graph binding. Context size also changes. Values are means of per-run statistics.

| Mode | Source p95 ms | QNN p95 ms | Correction age p95 ms | Fresh/s | Suppressed edits/run | NPU mJ/fresh | SoC mJ/fresh |
|---|---:|---:|---:|---:|---:|---:|---:|
| 1× installed | 16.98 | 14.41 | 18.53 | 41.68 | 145.5 | 98.52 | 373.48 |
| 1× trial | 17.02 | 14.38 | 18.51 | 41.88 | 144 | 99.08 | 388.62 |
| 2× installed | 16.98 | 28.39 | 68.19 | 8.73 | 381 | 527.95 | 1865.22 |
| 2× trial | 17.02 | 28.18 | 68.14 | 9.09 | 377 | 498.84 | 1741.88 |

The control/trial age differences were under 0.05 ms. Gross native rail estimates moved in opposite directions across pass counts. These short runs do not establish battery savings. The isolated timing harness had no complete energy stream. There is no calibrated junction temperature trace. High suppression on this particular series of distinct inputs limits generalization to a continuous game scene. Review cadence, motion rejection and correction reuse together before tuning for a nominal 60 Hz.

A separate synthetic 960×540 DX11 flip window ran four five-second sessions through Window WGC and DirectComposition in installed/trial/trial/installed order. Successful presents were 106/106/106/104 with 65/67/64/60 NPU calls. This confirms actual capture and presentation. The slow color sweep does not simulate a GPU-saturated game, and no scanout or live game frame-time conclusion follows.

Per-process median peak host working sets sampled during isolated B512, B640 and A512 control measurements were 208.9, 233.1 and 306.5 MiB respectively. The B512 encoder field used 208.6 MiB. The original compilation wave predates the optional process sampler, so its compiler peak is unavailable. The 16 receipts preserve compile durations, binary sizes and compiler spill allocation. A cached compile is never treated as a new peak-memory measurement.

### Priorities

1. **QNN and host scheduling.** Keep the installed ladders. Study why multi-pass correction age and suppression climb on abrupt motion. Profile actual per-region time before investing in another full compile. The broad field rewrite reduces logical movement but changes projection geometry and can increase spill. Explore interior-only scheduling with an unchanged shifted border and no redundant reconstruction.
2. **Signed small-window attention.** Seek a fixed noncausal 64×32 kernel with learned per-head bias, batched independent windows, stride-aware inputs and direct spatial output. Keep softmax and normalization stable. This is the largest demonstrated GGML gap.
3. **Signed normalization and FFN epilogues.** Seek Q/K vector normalization and temperature in the projection epilogue and a region-local expansion/SiLU or GELU/contraction path with residual and selective precision. Existing SSM and GLU matchers cannot express this graph.
4. **Signed gather and DMA support.** Seek masked shifted-window gather, pooling and reconstruction with guaranteed zero padding, plus persistent descriptor reuse. Require compatible host and DSP versions and test full graph accuracy before use.

## December 17 `llama.cpp` Distilled V81 Campaign

A follow-up source-level audit of `llama.cpp` distilled Hexagon PRs (`#34655`, `#34657`, `#34660`), mainline backports (`#34453`, `#34467`, `#34506`, `#34650`), and six hardware-verified experiments (Lifetime IR + Resource-DAG cost model, rank-4 `SpaceToDepth` layout transforms, stage-isolated FFN tiling, All-`O=3` multi-stage partitioning, HVX work elimination, and persistent HTP flags) is documented in:

- [`LLAMA_DISTILLED_STUDY.md`](LLAMA_DISTILLED_STUDY.md) — source-level reverse engineering with exact commit SHAs.
- [`DISTILLED_TRANSFER_MATRIX.md`](DISTILLED_TRANSFER_MATRIX.md) — Category A–F transferability matrix with V81 outcomes.
- [`DISTILLED_EXPERIMENTS.md`](DISTILLED_EXPERIMENTS.md) — paired V81 benchmarks, signed operator-cycle attribution, and `2880×1800` BGRA temporal parity.
- [`NATIVE_V81_BACKEND_DESIGN.md`](NATIVE_V81_BACKEND_DESIGN.md) — research architecture for a future signed native V81 DSP backend.

Two byte-exact production wins (6/6 byte-identical `2880×1800` BGRA temporal-reprojection frames) were promoted into `scripts/convert_dlss5_weights.py`:
- **`A640` 8-stage All-`O=3` + `b70` 24-row FFN tiling (`--partition-a640`)**: **`80.006 → 74.884 ms`** (`-5.122 ms / -6.40%`, `4/4` wins, `0.00 MiB` spill).
- **`B640` 3-stage All-`O=3` + `b30` 24-row FFN tiling (`--partition-b640`)**: **`20.973 → 20.496 ms`** (`-0.476 ms / -2.27%`, `4/4` wins, spill `28.31 → 4.56 MiB`).

## r20 Profile-Guided QNN Search (`scripts.distill qnn`)

`scripts/distill.py` and `scripts/distill_pgo.py` add Optrace/precompile bottleneck prioritization (`--dry-run --explain`), `ObservationStore` legacy import (`--import-history`), `hexen.qnn_plan_manifest.v1` manifests, A/A noise controls (`--aa-control`), zero-recompile `--resume`, live PDH `SOC`/`NPU` energy sampling, and a CV-gated Stage-1 Ridge ranker (`--use-ranker`). See [r20 Profile-Guided QNN Search & Whole-SoC Energy](R20_PROFILE_GUIDED_ENERGY.md) for measured silicon campaigns and ranker CV results across `b384`, `b512`, `b640`, `a512`, and partitioned `a640`.
