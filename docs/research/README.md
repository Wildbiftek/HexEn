# HexEn Research Archive & Silicon Investigation Notes

For today's player, start in the [field guide](../README.md). These
notebooks preserve the original device, model, toolchain and timing
assumptions. Use them to reproduce an experiment. Current import,
presentation and release instructions live outside this archive.

This directory preserves the 28 chronological research reports, optrace audits, and hardware ablation studies generated on **Snapdragon X2 Elite Extreme** (18-core Oryon ARM64 + Adreno X2-90 + Hexagon V81 NPU) that directly informed **HexEn**'s production architecture.

> **Start Here for Current State of the Art**:
> - [`../HEXEN_PROJECT_BRIEF.md`](../HEXEN_PROJECT_BRIEF.md) — Official project brief, software & driver requirements, chronicle, and SoC assessment.
> - [`../HEXAGON_V81_X2EE_DLSS5_SOTA.md`](../HEXAGON_V81_X2EE_DLSS5_SOTA.md) — Living Hexagon V81 & Snapdragon X2 EE engineering playbook (every winning V3.6 + `QAIRT 2.53.0` optimization and anti-pattern).
> - [`../OPTISCALER_NR_RESOLUTION.md`](../OPTISCALER_NR_RESOLUTION.md) — Why OptiScaler dynamically scales NVIDIA Tensor Core passes while Hexagon V81 uses zero-latency multi-graph ladders.
> - [`../../BUILD_AND_PUBLISHING.md`](../../BUILD_AND_PUBLISHING.md) — Build instructions, BYO weight onboarding, and public release runbook.

---

## Preserved Findings by Theme

### 1. DLSS 5 Reconstruction, Numerics, & Offline Reference
- [`OFFLINE_REFERENCE.md`](OFFLINE_REFERENCE.md) — Exact DLSS 5 stage-by-stage offline reference execution & tensor contracts.
- [`DOT_ARITHMETIC.md`](DOT_ARITHMETIC.md) — Half/E4 publication grids, dot-product rounding, and numerical fidelity bounds.
- [`IMAGE_QUALITY.md`](IMAGE_QUALITY.md) — Visual and quantitative PSNR/RMS comparison methodology across real scenes.
- [`PRESET_B_MEASUREMENTS.md`](PRESET_B_MEASUREMENTS.md) — Early Preset B (`WEIGHTS_CC_SMALL_FP8`, 31-block) throughput & accuracy measurements.
- [`MEASUREMENTS.md`](MEASUREMENTS.md) — Baseline end-to-end latency and device power/thermal measurements.
- [`CAPTURE_REFERENCE.md`](CAPTURE_REFERENCE.md) & [`NATIVE_CAPTURE.md`](NATIVE_CAPTURE.md) — Standalone reference capture protocol and output validation boundaries.
- [`HANDOFF.md`](HANDOFF.md) — Comprehensive technical handoff log capturing early architecture discovery milestones.

### 2. Hexagon V81 HTP Micro-Tiling, Optrace Audits, & Quantization Studies
- [`HTP_PUBLICATION_AUDIT.md`](HTP_PUBLICATION_AUDIT.md) — Full `QnnHtpOptraceProfilingReader` audit explaining why stock 106-op FP16 E4 publication took 1.175 s (14,563 `@Fill` / 5,582 `@Spill` cycles) and proving the necessity of native quantized HMX graphs.
- [`QUANTIZED_FFN.md`](QUANTIZED_FFN.md) — First contiguous native quantized FFN proof on Hexagon V81 (`U16`/`W8`) with zero CPU/GPU fallback.
- [`BLOCK0_INVESTIGATION.md`](BLOCK0_INVESTIGATION.md) & [`HTP_BLOCK0.md`](HTP_BLOCK0.md) — Full-resolution `C=32` Block 0 window-packing, L2Norm, Softmax, and `U8→U16` boundary contracts.
- [`HTP_ENCODER1.md`](HTP_ENCODER1.md) & [`HTP_ENCODER2_SCALING.md`](HTP_ENCODER2_SCALING.md) — Shifted-window real-zero padding guard and multi-stage encoder scaling on HTP.
- [`HTP_PREFIX.md`](HTP_PREFIX.md) — Persistent multi-stage Hexagon prefix execution and VTCM lifetime accounting.
- [`QNN_OPTIMIZATION_DECISION.md`](QNN_OPTIMIZATION_DECISION.md) — Controlled QNN HTP optimization flag and graph-partitioning decision matrix.
- [`MODULAR_ANDROID_STUDY.md`](MODULAR_ANDROID_STUDY.md) — Analysis of Modular's Hexagon kernel findings and how HMX crouton amortization applies to DLSS 5.
- [`SECTION_GATE.md`](SECTION_GATE.md) — Section-level gating criteria separating viable real-time paths from dead ends.

### 3. Adreno GPU, Cooperative Matrix, `llama.cpp`, & Contention Studies
- [`C32_BLOCK.md`](C32_BLOCK.md), [`C32_EXPERIMENTS.md`](C32_EXPERIMENTS.md), & [`RESIDENT_C32.md`](RESIDENT_C32.md) — Resident GPU C=32 cooperative operand-tile experiments and Adreno memory-bandwidth walls.
- [`NATIVE_DENSE.md`](NATIVE_DENSE.md) — Native OpenCL dense GEMM harness and GPU contention probes (proving why 100% NPU offload is mandatory when games saturate Adreno at 98–100%).
- [`LLAMA_KERNEL_ASSESSMENT.md`](LLAMA_KERNEL_ASSESSMENT.md) & [`QNN_LLAMA_APPLICABILITY.md`](QNN_LLAMA_APPLICABILITY.md) — Assessment of `ggml-org/llama.cpp` OpenCL/Hexagon kernels and applicability to vision Swin/UNet workloads.
- [`QKV_FOCUS.md`](QKV_FOCUS.md), [`QK_ATTENTION.md`](QK_ATTENTION.md), [`QK_WORK_DISTRIBUTION.md`](QK_WORK_DISTRIBUTION.md), & [`FFN_FRAME_PIPELINE.md`](FFN_FRAME_PIPELINE.md) — Attention layout, work distribution, and frame-pipeline scheduling benchmarks.

### 4. Provenance Locks
The historical `*-sources-lock.json`, `native-toolchain-lock.json` and pinned `requirements*-lock.txt` snapshots recorded local machine paths, so they are kept out of the public repository. Links in these notes to measurement outputs under `results/` were also removed, because those raw files are local and are not published.
