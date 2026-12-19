# Choosing Hexagon kernels with GGML

Start here for individual kernel choices. Use the [complete network study](GGUF_FULL.md) when deciding whether a backend can support the player.

## What HexEn runs

See [full GGML presets and QNN comparison](GGUF_FULL.md) for the network-level sweep with `--gguf --full`.

The game overlay uses the existing V81 QNN bundles. The experimental probe builds synthetic or local Preset A GGML graphs directly through the C ABI. See [the standalone GGUF block and measured kernel comparisons](GGUF_BLOCK.md) for the block-zero and encoder prototypes. Each configuration gets its own child process and its own backend settings. The isolated --ggml-bench probes need no GGUF, model server, network request during inference, or game capture.

Three backends answer different questions.

| Backend | What it establishes | What it cannot establish |
| --- | --- | --- |
| `plan` | The operations, fusions, HVX worker counts and VTCM requests chosen by the December 13 upstream host scheduler | Device throughput, numerical output, or what an older signed package actually runs |
| `cpu` | The installed experiment's GGML graph, data layout and numerical reference on Oryon | HTP suitability or speed |
| `hexagon` | With driver access, registered operations, numerical error, resident timing and timing including input and output transfers | Whole-frame fidelity or energy savings from an isolated FFN |

The upstream planner uses [llama.cpp 6790357](https://github.com/ggml-org/llama.cpp/commit/6790357d4f99d81e3ead72b4e7f64e33467d6066) and its [host-only stub](https://github.com/ggml-org/llama.cpp/pull/34516). It uses the project's LLVM-MinGW ARM64 compiler, CMake and Ninja. The first build verifies the upstream archive and supplies the empty standalone pkg-config template omitted from the vendored GGML directory. The planner has a separate binary and never emits a speed or accuracy score.

The CPU and real HTP probes use [Qualcomm GenieX v0.13.0 for Windows ARM64](https://github.com/qualcomm/GenieX/releases/tag/v0.13.0), pinned to [llama.cpp 56354d9](https://github.com/ggml-org/llama.cpp/tree/56354d960f6da37d0de1d52f3cc5254b24298423/ggml/src/ggml-hexagon). This package predates the December 12-13 kernel changes. Keep the matching signed V81 skeleton and host libraries together. The experimental download is isolated under `tooling` and leaves the installed GenieX application untouched.

## Reproduce the comparison

Run from the project root in a regular PowerShell session. Use `--fetch` once per package. The first command builds the planner. The second verifies the real package on CPU. The third attempts a real HTP run.

```powershell
.\HexEn.ps1 --ggml-probe --backend plan --fetch --activation sigmoid-mul --rows 8192 --hvx 8 --vtcm-mib 8
.\HexEn.ps1 --ggml-probe --backend cpu --fetch --rows 512
.\HexEn.ps1 --ggml-probe --backend hexagon --rows 8192 --activation sigmoid-mul --mm 2 --hvx 8 --vtcm-mib 8 --verbose --profile
```

Use `--schedule whole` for a single FFN graph or `--schedule split` for one graph per operation. The default runs both. Output goes to `results/geniex`. The FFN expands 32 channels to 128, applies an activation, projects back to 32, then adds the residual. A separate 64-by-64 Softmax checks row normalization. One FFN row is one spatial position. A 512-wide band of 16 image rows therefore uses `--rows 8192`.

- `--mm 1`, `2` and `3` request HVX, FP16 HMX or integer HMX where supported. Inspect the selected plan for each operation. `--weights q8_0` quantizes only the two experimental matrices.
- `--activation sigmoid-mul` expresses the two operators used in the QNN graph. The GGML inputs are FP32. It does not reproduce QNN's intermediate U16 rounding. `--activation silu` uses the direct operation.
- `--fusion 0` disables fusion. `--lower 1` allows intermediate FP16 lowering. Leave lowering off when establishing a precision control.
- `--hvx`, `--vtcm-mib`, `--batch`, `--queue` and `--power` control the session. For a specific subgraph, run it in isolation. The vendor ABI cannot dictate independent tiling instructions for each HMX operation. The planner shows what the backend actually selected.
- `--verbose` and `--profile` are for diagnosis. Repeat without them for timing. Compare resident and transfer-inclusive measurements. Each has four initial graph warmups shared across the measurement series and 50 samples per series. The changed-input numerical check compares every element to the same FP16-weight reference.

## Results on December 13

With eight requested HVX workers, FP16 weights and internal lowering off, the host scheduler produced the following plans. VTCM numbers are per-operation requests. They cannot be added together to infer bandwidth.

| Rows | Budget | Activation | Planned FFN | Largest request |
| ---: | ---: | --- | --- | ---: |
| 8,192 | 8 MiB | Sigmoid and multiply | HMX expand, fused Sigmoid and multiply, HMX projection with add | 8,380,416 bytes |
| 8,192 | 8 MiB | SiLU | HMX expand, SiLU, HMX projection with add | 7,374,848 bytes |
| 8,192 | 6 MiB | SiLU | HMX expand, SiLU, HMX projection, separate add | 5,277,696 bytes |
| 4,096 | 4 MiB | SiLU | HMX expand, SiLU, HMX projection with add | 3,704,832 bytes |

At 8,192 rows, forcing split dispatch expanded the explicit activation case from three to five operations. With Q8_0 weights and `--mm 3`, only the contraction selected W8A8. The expansion stayed on tiled HMX. This is why the probe records the selected operation descriptors.

The v0.13.0 CPU backend passed both graph schedules at 512 rows. Maximum absolute FFN error was 0.000000835 with FP16 weights and 0.000873 with Q8_0. The Softmax error was below 0.00000001. The Windows AppContainer denied the plugin's service-manager query with error 5. No GGML hardware latency or watts were measured. QNN device access was tested separately.

## What to try in production

Keep the residual addition inside the projection graph and preserve the existing U16 activation. Compare 8- and 16-row spatial bands at 512 columns. The [QNN band measurements](NPU_FFN_TUNING.md) are the production evidence. The GGML plans explain why the choice may be sensitive to scratch space. Verify raw bytes, composed pixels, p95 frame age, fresh frames and measured energy before changing the game backend.

The [SiLU and Sigmoid changes](https://github.com/ggml-org/llama.cpp/pull/34453) and [matmul fusion work](https://github.com/ggml-org/llama.cpp/pull/34467) motivate the two activation encodings. The [SSM convolution epilogue](https://github.com/ggml-org/llama.cpp/pull/34506) illustrates keeping a normalization consumer next to its producer, but HexEn's Swin path has different math.

Qualcomm's [December StableHLO workflow](https://github.com/qualcomm/hexagon-mlir/blob/f7012ac08538259d61e6452059cdef37f85d0568/docs/tutorials/stablehlo.md) makes activation packing, weight packing, accumulation across K tiles, and HVX epilogues explicit. Account for layout conversions and the final residual read along with the two matrix multiplies. Prepack static weights where supported. Keep the K reduction order and activation scales intact. A compiler tutorial does not confer Windows DSP deployment support.
