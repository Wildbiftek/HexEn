# HexEn field guide

**[r43 Clear Air](R43_RELEASE.md)** ([validation report](R43_VALIDATION_AND_FINDINGS.md), [Windows swapchain-bypass record](R43_WINDOWS_VULKAN_SWAPCHAIN_BYPASS_PLAN.md)) is the latest release, shipping **zero-copy Windows DXGI Flip-Model presentation (`--vk-win-presenter dxgi`, Default ON on Windows)** for Vulkan 1.4 Apex (cutting picture delay `-8.82 / -8.60 ms` and lifting game FPS `+1.91 / +1.94` in *KCD II* with `0` regressions vs DX12 in Foveated, and cutting picture delay `-4.46 / -4.32 ms` in *Clair Obscur*, `99.5%` Independent Flip, full Adreno HDR FP16 + SDR RGBA8 UBWC), adding mandatory source-to-on-screen picture delay to the release gate, auditing Late Apex to set up r44's GPU-side late latch (`53.9–56.7%` qualifying), and passing `811/811` idle-GPU repo tests + `--verify-vk-selfcheck`. **[r42 Speed Trap](R42_RELEASE.md)** ([validation report](R42_VALIDATION_AND_FINDINGS.md)) is the previous release. See the full [CHANGELOG](CHANGELOG.md) for r15–r43 history.

[Install and play](../QUICKSTART.md) · [Build or publish](../BUILD_AND_PUBLISHING.md) · [Contribute](../CONTRIBUTING.md)

For an HDR game, try [Hybrid GPU](../QUICKSTART.md#hybrid-gpu).
For trails or shimmer, start with [motion and history](NEURAL_HISTORY.md).
For stalls, compare [the game, correction and display clocks](GAME_PACING.md).
A lower NPU time alone cannot predict what the display will show.

## Recent releases & validation (r30–r43)

- [r43 · Clear Air release notes](R43_RELEASE.md), [two-game 6-block validation, Late Apex forensics & DXGI presenter report](R43_VALIDATION_AND_FINDINGS.md), & [Windows swapchain-bypass record](R43_WINDOWS_VULKAN_SWAPCHAIN_BYPASS_PLAN.md)

- [r42 · Speed Trap release notes](R42_RELEASE.md), [two-game forensics & Pure Vulkan validation](R42_VALIDATION_AND_FINDINGS.md), & [r43 Windows Vulkan swapchain-bypass plan](R43_WINDOWS_VULKAN_SWAPCHAIN_BYPASS_PLAN.md)
- [r41 · Late Apex release notes](R41_RELEASE.md) & [two-game live AC validation & Late-Apex scheduling report](R41_VALIDATION_AND_FINDINGS.md)
- [r40 · Contact Patch release notes](R40_RELEASE.md) & [two-game live AC validation & 8×8 flow report](R40_VALIDATION_AND_FINDINGS.md)
- [r39 · Slingshot release notes](R39_RELEASE.md) & [two-game live AC validation & separable proxy audit](R39_VALIDATION_AND_FINDINGS.md)
- [r38 · Direct Drive release notes](R38_RELEASE.md) & [two-game live AC validation & DX12 catch-up](R38_VALIDATION_AND_FINDINGS.md)
- [r37 · Downforce release notes](R37_RELEASE.md) & [two-game live AC validation](R37_VALIDATION_AND_FINDINGS.md)
- [r36 · Active Aero release notes](R36_RELEASE.md) & [two-game live AC validation](R36_VALIDATION_AND_FINDINGS.md)
- [r35 · True Clock release notes](R35_RELEASE.md) & [validation findings](R35_VALIDATION_AND_FINDINGS.md)
- [r34 · Green Flag](R34_RELEASE.md) · [r33 · Zero Drift](R33_RELEASE.md) · [r32 · Photo Finish](R32_RELEASE.md) ([live AC validation](R32_LIVE_AC_VALIDATION.md), [memory-traffic ledger](MEMORY_TRAFFIC_LEDGER_R32.md))
- [r31 · Full-Grid Parity](R31_RELEASE.md) · [r30 · Zero-Copy Chain](R30_RELEASE.md) · [Vulkan 1.4 Apex architecture](VULKAN_14_APEX_ARCHITECTURE.md)

## Play and troubleshoot

- [Follow a frame through the pipeline and check DX12 Overlap](R15_PIPELINE.md)

- [How a captured frame becomes a neural correction](HEXEN_PROJECT_BRIEF.md)
- [Import authorized local weights and choose a bundle](BYO_DLSS5_GUIDE.md)
- [Panel layout, lens, ticker and controls](OVERLAY_PLAN.md)
- [Borderless windows, DX11 and capture recovery](GAME_COMPATIBILITY_DLSS45_AND_HOOK_PATTERNS.md)
- [T0 and T4 input history, with separate settings for A and B](NEURAL_HISTORY.md)
- [Moving edges, Surface Lock and white point](VISUAL_QUALITY_AND_ASYNC_STABILITY.md)
- [Where the grid and foveation controls came from](OPTISCALER_NR_RESOLUTION.md)
- [What changed in each release](CHANGELOG.md)

## Measure presentation and power

- [r20 · Hybrid display latency, DX12 packet timings and renderer choices](R20_DISPLAY.md)
- [r20 · profile-guided QNN search, whole-SoC energy rails and Pareto tuning](R20_PROFILE_GUIDED_ENERGY.md)
- [r19 · GPU scheduling, preemption, shared ION bridge and Vulkan qualification](R19_GPU_SCHEDULING_AND_VULKAN.md)
- [r18 · offscreen Adreno X2-90 autotuner, dirty upload skipping and generalized Hybrid GPU](R18_HYBRID_OFFSCREEN_STUDY.md)
- [Snapdragon X and X2 compatibility profiles](SNAPDRAGON_COMPATIBILITY.md)
- [Half+ and selective tile results](R14_HALF_PLUS.md)
- [Pretrained flow on V81, native timing and rotation checks](R14_FLOW_PORTS.md)
- [Repeating textures, pretrained motion, SME, Hexagon and display hardware](R14_MOTION_AND_ACCELERATORS.md)
- [Full-frame Sync, motion-guided effects and diffusion benchmarks](R14_FRAME_GENERATION.md)
- [Clair Obscur, display gaps and the learned confidence study](R14_CLAIR_AND_CONFIDENCE.md)

- [r14 · motion, neural rate and two-keyframe prediction](R14_EFFECT_GENERATION.md)
- [Opaque DXGI experiments, hardware scanout and power](R13_DISPLAY_LAB.md)
- [CPU composition, GPU reconstruction and foveated grids](COMPOSITOR.md)
- [Game timing, readback and redraw experiments](GAME_PACING.md)
- [Per-mode NPU timings and the limits of FPS comparisons](PERFORMANCE.md)
- [Power votes, idle behavior and measured energy](NPU_DEADLINES.md)
- [Calibrate Auto on local hardware](PIPELINE_TUNING.md)
- [Current questions and earlier design proposals](FRAME_PACING_ROADMAP.md)
- [The earlier timing and frame-age experiments](SLIPSTREAM.md)

## Investigate image quality and Hexagon execution

- [Reproduce an image-quality comparison](FIDELITY_LAB.md)
- [Measured fidelity and signed-runtime controls](FIDELITY_RESULTS.md)
- [Pan recovery, local motion and output alignment](ATTENTION_AND_TEMPORAL.md)
- [Global attention and window attention](ATTENTION_MODES.md)
- [Verified V81 kernel and graph constraints](HEXAGON_V81_X2EE_DLSS5_SOTA.md)
- [Read signed compiler profiles and identify expensive operations](V81_COMPILER_PROFILE.md)
- [Run a constrained Swin strip search](NPU_STRIP_TUNING.md)
- [Trace feed-forward activation lifetimes](NPU_FFN_TUNING.md)
- [Preset B attention and CPU input preparation](PRESET_B_NPU_KERNELS.md)
- [Why 448 and 512 have different scheduling costs](PRESET_A_GRID_STUDY.md)
- [The 544-wide scheduling threshold and 640 partitions](A640_SCHEDULING.md)
- [Memory movement within the Preset A transformer](PACKED_INTERIOR.md)
- [Measure the decoder as part of a complete graph](DECODER_STUDY.md)
- [Production ladder results and earlier isolated trials](DISTILLED_EXPERIMENTS.md)

## Read the design history

- [Transfer lessons from Modular to signed Hexagon](DRAGONFLY_V81_STUDY.md)
- [Hardware field report and host instruction choices](SNAPDRAGON_X2_EE_SILICON_REVIEW.md)
- [Review of the llama.cpp Hexagon plug-ins](LLAMA_DISTILLED_STUDY.md)
- [Which techniques transfer to the supported runtime](DISTILLED_TRANSFER_MATRIX.md)
- [Feasibility of an alternative native backend](NATIVE_V81_BACKEND_DESIGN.md)
- [Assess fixed-shape specialization](SOFTWARE_DISTILLATION.md)
- [Kernel-selection experiments](GENIEX_GGML.md)
- [Single-block prototype](GGUF_BLOCK.md)
- [Full-model GGML comparison with QNN](GGUF_FULL.md)
- [Earlier smaller-model candidates](PRESET_B_STUDENT_CANDIDATES.md)
- [Design constraints for a proposed one-pass model](STUDENT_ARCHITECTURE_RETENTION.md)
- [Pinned references and model-format history](SOURCE_NOTES.md)

The [research archive](research/README.md) keeps earlier measurements in their original context. Historical paths and build commands may differ from the current checkout.
