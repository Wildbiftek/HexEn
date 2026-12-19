# HexEn GGUF block prototype

This prototype isolates one block. It cannot predict the cost of moving intermediate values through the complete network. See the [full GGML comparison](GGUF_FULL.md).

The [December 14 hardware comparison](SOFTWARE_DISTILLATION.md#hardware-results) supersedes earlier device-access limitations for the tested A512 block and isolated attention configurations.

For the complete 1x networks and stock ladder comparison, see [full GGML presets and QNN benchmarks](GGUF_FULL.md).

## Runtime boundary

`HexEn.ps1 --gguf` runs the custom GGUF v3 architectures `hexen-swin-b00` and `hexen-swin-enc1` using the GGML libraries in Qualcomm GenieX 0.13.0. HexEn's game overlay continues to use the verified QNN bundles.

The prototype has three distinct operations.

1. **Local export** writes calibrated Preset A block zero (50,048 bytes) or the first encoder stage (200,032 bytes) to a GGUF file in the ignored `results/geniex` directory. This one-time step reads the local A512 graph. It dequantizes per-output W8 weights to FP16 and retains both the learned positional bias and a pre-scaled FP16 mask. It does not recover precision lost to quantization. Keep both files local.
2. **Hexagon execution** consumes the exported file and packed features. It opens a single GenieX HTP device and submits one graph. The runner verifies the registry and selected device, checks support for every node before execution, and rejects GGML CPU or QNN modules in the native process. An unsupported graph, inaccessible driver, or execution error stops the run. There is no automatic retry on another compute device.
3. **Diagnostics** are explicit. The CPU mode uses four Oryon threads and a separate NumPy reference. The upstream host planner runs descriptor generation with no numerical result. Neither counts as NPU execution.

The host reads the model, allocates buffers, submits the graph, and transfers the input and output bands. NPU-only refers to neural operations. The standalone block accepts 64 to 8,192 positions in complete 8 by 8 windows, each with 32 channels. The FFN, both scaled skips, Q/K/V projections, L2 normalization, attention, layout changes, output projection and residual additions are in the same GGML graph.

## First encoder stage

`--stage encoder1` runs b01 through b04 in one graph, starting **after** the first 2×2 average pool and ending at the first encoder skip. It accepts a packed 32-channel rectangle with dimensions divisible by eight up to 256×144. The default is a 64×64 crop. Crops zero-pad at their own edges and cannot be stitched to reproduce the full image without overlap. Block zero remains available as `--stage b00` and keeps its original GGUF format. The two models are independent. Pooling, the deeper encoder, decoder, temporal processing and presentation are outside this prototype.

On this development machine the encoder export and matching numerical references for both sizes have been prepared. To measure the signed backend in desktop PowerShell, use either command.

```powershell
.\HexEn.ps1 --gguf --stage encoder1 --tune --rounds 3
.\HexEn.ps1 --gguf --stage encoder1 --width 256 --rows 36864 --tune --rounds 3
```

For a new checkout, first install the [pinned runtime](GENIEX_GGML.md) and prepare local artifacts. The CPU diagnostic creates a reference keyed by stage, width, model bytes and packed input. Changing any of these requires a fresh reference or a matching explicit `--reference`. The hardware sweep never creates a reference by running CPU inference.

```powershell
.\HexEn.ps1 --gguf --stage encoder1 --export
.\HexEn.ps1 --gguf --stage encoder1 --tune --diagnostic cpu --rounds 1
.\HexEn.ps1 --gguf --stage encoder1 --width 256 --rows 36864 --tune --diagnostic cpu --rounds 1
.\HexEn.ps1 --gguf --stage encoder1 --tune --diagnostic plan
```

The tuner checkpoints `results/geniex/tune_encoder1_*.json` after each sample. Each process loads one backend. Only configurations completing every round below 0.01 absolute peak feature error qualify for the transfer-inclusive median ranking. The signed runtime gets one additional untimed verbose submission of the fastest configuration. `device_trace.ops` and `device_trace.profile` depend on what the signed build emits. An empty list means unknown. OPBATCH totals overlap per-op counters. Timings exclude graph setup, map generation and model loading. The sweep never changes overlay settings.

To isolate a kernel, omit `--tune` and use individual controls. For example, change `--fa 2` to `--fa 1` to request HVX attention, `--mm 2` to `--mm 1` to request HVX matmul, or `--fusion 1` to `--fusion 0`. Other controls include `--hvx 4`, `--power balanced`, `--allocator static` (up to 8,192 positions), and `--trace` for an untimed device run.

```powershell
.\HexEn.ps1 --gguf --stage encoder1 --attention batch --activation silu --fa 2 --mm 2 --fusion 1 --trace
```

### What changed

- The exporter checks all four shifts, bias-free projections and per-block normalization parameters. A single precomputed index map per transition replaces separate Q, K and V padding passes. Padding before projection works because the projections have zero bias. A dedicated zero window supplies fresh padding after each attention step. Four GET_ROWS operations include the final restoration to unshifted order.
- The graph allocator recycles dead intermediates. Persistent input, index and weight buffers are separate. Only one of the FP32 positional bias and the pre-scaled FP16 mask is uploaded.
- Direct SiLU shortens intermediate lifetimes. With a single attention head, putting independent windows on the batch axis makes the result contiguous in window order and removes four permute-and-copy pairs. The original layout remains available for comparison.

### Encoder measurements

The table uses deterministic seed 3108 and the signed **CPU** backend on four Oryon threads. Each round includes four warmups, 50 resident calls and 50 calls including transfers. Entries summarize three rounds at 64×64 and one exploratory round at 256×144. The separate Preset A build was active. Buffer sizes sum the two GGML allocations in decimal MB and exclude runtime-private memory. The final column comes from the newer **host planner**.

| Shape | Configuration | Buffer MB | Median with I/O ms | p95 with I/O ms | Max error | Planned ops |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| 64×64 | Fixed, flash | 65.54 | 9.374 | 11.102 | 0.003612 | 56 |
| 64×64 | Reuse, flash | 7.46 | 9.770 | 12.467 | 0.003612 | 56 |
| 64×64 | Reuse, plain | 7.88 | 11.582 | 14.443 | 0.003084 | 64 |
| 64×64 | Reuse, SiLU, flash | 4.77 | 8.756 | 10.423 | 0.002597 | 56 |
| 64×64 | Reuse, SiLU, batch | 5.16 | 8.519 | 10.104 | 0.002597 | 52 |
| 256×144 | Reuse, flash | 56.92 | 79.226 | 81.818 | 0.006125 | 64 |
| 256×144 | Reuse, plain | 61.26 | 100.994 | 104.953 | 0.003167 | 72 |
| 256×144 | Reuse, SiLU, flash | 36.34 | 74.242 | 76.020 | 0.006144 | 64 |
| 256×144 | Reuse, SiLU, batch | 40.65 | 71.525 | 74.366 | 0.006144 | 60 |

Three additional center crops used locally captured inputs through the reset feature lift, reference b00 and average pooling. With direct SiLU, both flash layouts produced identical CPU outputs on all three. Peak error versus the independent padded reference was 0.003109 or less. This does not test the visual output of a full network.

At 64×64 the planner fused eight projection/residual pairs and four QKV groups. At 256×144 it retained the four QKV groups but split all eight residual adds. Reducing the requested HVX count did not restore those fusions. Prioritize the full-size device trace before attempting a tiled rewrite. The signed build and planner use different llama.cpp revisions. Windows denied service-manager access in the test session (error 5), so signed HTP support, time and energy per inference remain unverified.

## Run block zero

Use the project root. The pinned runtime and planner are already available on the development machine. For a fresh checkout, see [GenieX setup](GENIEX_GGML.md). Export only when the model file is missing.

```powershell
.\HexEn.ps1 --gguf --export
.\HexEn.ps1 --gguf --benchmark --rows 4096
```

The second command is the strict NPU test. Run it in a regular PowerShell window on the Snapdragon computer. It compares explicit attention and FlashAttention over five alternating rounds. Results are saved under `results/geniex/gguf_hexagon_*.json`. Use `--fa 1` to request HVX attention instead of the default `--fa 2` FP16 HMX preference. The backend decides the eligible kernel.

These commands explicitly request the CPU comparison and the upstream scheduling simulation.

```powershell
.\HexEn.ps1 --gguf --diagnostic cpu --benchmark --rows 4096
.\HexEn.ps1 --gguf --diagnostic plan --benchmark --rows 4096
```

For a checked hardware run, use the included local reference if present. To regenerate it, choose a new output name for the first command. The second command uses the saved outputs and performs no CPU inference. It fails when peak feature error reaches 0.01. This is an initial smoke check, not a visual-quality threshold. Keep the model, input and row count identical.

```powershell
.\HexEn.ps1 --gguf --diagnostic cpu --attention plain --rows 4096 --output results/geniex/gguf-smoke.f32
.\HexEn.ps1 --gguf --benchmark --rows 4096 --reference results/geniex/gguf-smoke.f32
```

For one inference workload use `--attention plain` or `--attention flash`. `--input` and `--output` take raw little-endian FP32 window-packed tensors shaped [windows, 64, 32]. Output creation refuses to overwrite an existing file. The built-in diagnostic input is a seeded stress pattern. The timed path repeats execution for measurement.

## Block zero measurements on Snapdragon X2 Elite Extreme

The figures below use a local frame with input features reconstructed at the A512 boundary. The GGUF runner does not load a frame or QNN during inference. Three separate QNN model compilations were active during these CPU measurements. Use these results for selecting experiments and repeat with an idle machine before drawing throughput conclusions.

Each result is the median across five rounds of 50 timed calls after four warmups. Times are milliseconds. The p95 column summarizes per-round p95s. Resident calls exclude host transfers. I/O includes uploading the already packed input and returning the output. Loading the model, frame capture, feature lift, packing and presentation are excluded.

| Positions | Explicit median | Flash median | Flash p95 | Flash with I/O | Flash max absolute error |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 512 | 0.460 | 0.420 | 0.618 | 0.440 | 0.00000328 |
| 4,096 | 2.565 | 2.098 | 2.722 | 2.140 | 0.00003122 |
| 8,192 | 4.962 | 4.068 | 5.122 | 4.103 | 0.00003466 |

The CPU reference accumulates in FP64 using the exported weights and FP16-rounded K and V. The explicit path adds the original bias before applying beta. The flash path applies beta to the dot products and adds the pre-scaled mask. The maximum errors compare against the explicit mathematical reference. These are feature differences. Full-image fidelity and temporal stability remain unmeasured for GGUF.

At 4,096 positions the [upstream scheduler](https://github.com/ggml-org/llama.cpp/pull/34516) accepted all 23 flash graph nodes and produced 13 operations including one shared Q/K/V projection, fused Sigmoid and multiply, and two fused projection and residual adds. The explicit graph used 15 operations. The flash kernel itself requested 129,664 bytes of VTCM for HMX versus 417,792 for HVX. These are individual scheduler requests. They do not estimate total memory traffic or energy. The signed GenieX package uses an earlier revision. The development session denied service-manager access before HTP initialization, so **no GGML NPU latency has been measured**.

## Isolated kernels

```powershell
.\HexEn.ps1 --ggml-bench --backend cpu --rows 512 4096 8192 --rounds 5 --plan --qnn
```

This separate comparison tool can optionally invoke QNN in its own process. It is independent of the GGUF runtime. Select `--kernel attn` or `--kernel ffn` to narrow the sweep. Use `--frame` with a local 2880 by 1800 BGRA frame to reproduce the type of workload below. The QNN shape controls use patterned U16 data and ten warmups. They do not establish pixel parity or a speed ratio between two Hexagon backends.

| Positions | GGML CPU FFN split | CPU FFN single graph | CPU FFN SiLU | CPU attention explicit | CPU attention flash | QNN NPU U16 FFN | QNN NPU U16 attention |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 512 | 0.839 | 0.262 | 0.238 | 0.209 | 0.162 | 0.032 | 0.042 |
| 4,096 | 2.262 | 1.218 | 1.040 | 0.811 | 0.357 | 0.060 | 0.097 |
| 8,192 | 3.930 | 2.391 | 2.049 | 1.499 | 0.578 | 0.080 | 0.158 |

The isolated attention benchmark starts with normalized Q/K and packed V. It excludes the projections. The full block above includes them. At 8,192 positions the CPU attention core improved by 61%, while the entire block improved by 18%. In four separate FFN comparisons with real QNN output, mean per-frame RMS difference was 0.0000702 for FP16 and 0.00247 for Q8_0. Q8_0 failed the 0.01 peak-error gate on all four frames and is excluded from the GGUF block.

The design follows the [Hexagon fusion matrix](https://github.com/ggml-org/llama.cpp/pull/34467) and [Qualcomm's HexKL lowering walkthrough](https://github.com/qualcomm/hexagon-mlir/blob/f7012ac08538259d61e6452059cdef37f85d0568/docs/tutorials/stablehlo.md). Keep the skip available before projection, issue Q/K/V together, and include layout conversion in the timed graph. Next test the signed backend and confirm numerical error on-device before extending the architecture.
