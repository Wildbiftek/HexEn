<p align="center">
  <img src="images/hexen_logo.png" alt="HexEn — Hexagon Neural Visual Enhancer" width="100%" />
</p>

# Project Brief: **HexEn** (*Hex*agon Neural Visual *En*hancer)

*Real-time neural lighting and detail on Snapdragon X2 Elite Extreme.*

---

## 1. Executive Summary & Vision

**HexEn** is an independent Windows 11 ARM64 overlay that enhances a captured window or display. It supports locally converted Preset B (31 blocks, 114.14M parameters) and Preset A (71 blocks, 145.76M parameters) in single-pass and chained two-pass modes. Hexagon V81 runs the network and Oryon handles input preparation and composition.

### The Problem HexEn Solves
A game can saturate Adreno while leaving the NPU idle. Moving neural inference to Hexagon keeps that work off the game's shader queue. Windows capture and presentation still use graphics resources. CPU load, shared bandwidth and power limits can affect game performance.

### The HexEn Solution
- **Optional [Foveated NR](../QUICKSTART.md#foveated-nr-experimental).** In single-pass Sync, a smaller graph can keep the selected sampling density in a fixed rectangle by reducing it near the edges. Try 448 → 384 in portable r6. Uniform sampling remains the default.
- **Zero Adreno GPU Neural Load**: Hexagon V81 executes the entire 31-block or 71-block transformer/UNet backbone over zero-copy FastRPC cached ION shared memory (`native/qnn_ion_shm.hpp`), while `4–8` Oryon threads running at `THREAD_PRIORITY_BELOW_NORMAL` (`<3–5%` total SoC CPU) handle FP16 NEON feature lifting and 4-tap RGB joint bilateral composition (`native/universal_teacher_engine.hpp`).
- **Non-Invasive Universal Overlay**: Captures either the whole primary display (`Monitor 0` default) or any Borderless Windowed game via `Windows.Graphics.Capture` and presents through a feedback-immune (`WDA_EXCLUDEFROMCAPTURE`), click-through DirectComposition overlay (`native/universal_hexagon_overlay.cpp`) with an interactive `Insert` HUD (`native/unified_overlay_panel.hpp`) — zero DLL injection, zero game-engine mods, zero anti-cheat hooks.
- **Local conversion.** HexEn ships without NVIDIA DLLs or weights. The importer reads PE resources as data and compiles the selected graphs locally. See [authorized inputs and model handling](BYO_DLSS5_GUIDE.md#before-you-import).

---

## 2. Hardware & Software Requirements Specification

All host dependencies are automatically audited at startup (with direct remedy URLs on version mismatch) by `nrprobe/dependency_check.py` (`python -m scripts.check_dependencies`) and `native/qnn_dep_check.hpp`.

### 2.1 Hardware Requirements
| Component | Minimum | Recommended (Verified SOTA Target) |
| :--- | :--- | :--- |
| **SoC / Processor** | Snapdragon X2 Elite (`Hexagon V81` `dsp_arch=v81`) | **Snapdragon X2 Elite Extreme** (`18` 3rd-gen Oryon cores, 2 shared SME units, Adreno X2-90, Hexagon V81 w/ `8.0 MB` VTCM & `8` HVX threads) |
| **System Memory** | `16 GB` unified LPDDR5x (runtime overlay) | **`32 GB+` unified LPDDR5x** (for offline multi-graph `O=3` HTP ladder compilation) |
| **Storage** | `1.5 GB` free SSD space | `4 GB+` NVMe SSD (`~357–364 MB` per compiled multi-graph `context.bin` + QAIRT SDK) |

### 2.2 Operating System, Drivers, & Runtime Stack
| Dependency Layer | Minimum Version | Recommended SOTA Version | Why It Matters |
| :--- | :--- | :--- | :--- |
| **Windows 11 ARM64 OS** | Build `10.0.22621` (22H2) | **`10.0.26100+` / `10.0.28000`** (24H2+) | Borderless `IGraphicsCaptureSession3`, MCDM NPU scheduling, low-latency DirectComposition flip |
| **Hexagon V81 NPU Driver** | `30.0.228.0` | **`30.0.230.10000+`** | Major V81 firmware & sustained HMX burst clock uplift |
| **Windows OS NPU QNN V81 Skel/Stub** (`QnnHtpV81StubDrv.dll`) | `2.41.0.0` | **`2.44.0.0+`** | Signed OS CDSP V81 skel executes **`+0.32 to +1.35 ms` faster** per pass than SDK unsigned skels |
| **FastRPC ION Runtime** (`libcdsprpc.dll`) | Present in DriverStore | **Present (`rpcmem` heap `25`)** | Zero-copy L1/L2-cached CPU↔NPU ION shared memory (`QNN_MEM_TYPE_ION`) |
| **Adreno WDDM Display Driver** | `31.0.0.0` | **`32.0.181.0+`** | Clean WGC surface delivery, `UpdateSubresource` fencing, & `FLIP_DISCARD` composition |
| **Qualcomm AI Runtime SDK (`QAIRT`)** | `2.51.40` | **`2.53.0.261127+`** | Full `v81` HTP compiler (`QnnHtpPrepare.dll`), `BW_AXIS_SCALE_OFFSET` `W4`, `ENABLE_DLBC`, & `HMX_TIMEOUT_INTERVAL_US = 30000` rail warm-hold |

### 2.3 Build Toolchain, Python Pipeline, & Game Display Requirements
- **Native ARM64 C++ Compiler**: `llvm-mingw` (`ucrt-aarch64`) `aarch64-w64-mingw32-clang++` **`17.0+`** (**`19.0+` recommended**), compiled with `-std=c++17 -O3 -ffp-contract=off -static -march=armv8.6-a+fp16+dotprod+i8mm`, plus Windows 11 SDK `windows.graphics.capture.interop.h`.
- **Python Conversion Environment**: Python **`3.11+`** (**`3.12+` recommended**), `numpy >= 1.26` (`2.0+` rec), `Pillow >= 10.0` (`10.4+` rec), `scipy >= 1.11` (`1.13+` rec). *(Under x64-emulated Python on ARM64, HexEn automatically caps `OPENBLAS_NUM_THREADS=4` to prevent 18-core spinlock thrashing.)*
- **User-Provided Weight Asset**: Local copy of NVIDIA `nvngx_dlssnr.dll` (`310.8.0+` for Preset A; `310.9.16.0+` embeds **both** Preset B and Preset A inside one file).
- **Target Application Display Mode**: **Borderless Windowed** mode (or `--force-borderless`; Windows DWM cannot composite desktop overlays above true Exclusive Fullscreen) and matching privilege elevation (run HexEn elevated if the game runs as Administrator, per Windows UIPI).

---

## 3. How HexEn Proceeded: The Engineering Arc

1. **Phase 1 — Custom Hexagon-Native Distilled Students (`StudentV4 → C7_V7_Apex → StudentV8`)**:
   Started by distilling the 2×-pass DLSS 5 look into custom W8A16 UNet + Swin + bilateral-grid students. `C7_V7_Apex` (`2.99M` params) ran in `7.24 ms` on V81 (`2.76 TOPS`, memory-bound on high-res convolutions). When scaling to `StudentV8` (`~15 ms` budget) with an 8-layer `6×10×512ch` Cosine-ViT "World Brain", Hexagon V81's HMX matrix engine jumped from `2.8 TOPS` to **`~30 TOPS`**, swallowing `~20M+` parameters in under `2 ms`. That observation sparked the key breakthrough: *if V81 HMX devours wide transformer bottlenecks that fast, can we reshape the real 114M–146M DLSS 5 teacher itself to run live on Hexagon?*
2. **Phase 2 — Running Real `114.14M` DLSS 5 Preset B Live on Pure Hexagon V81**:
   Moved from CPU+NPU hybrids onto **100% Pure Hexagon V81** (`scripts/export_teacher_v35_exact.py`). Solved real-game visual and windowing issues: eliminated cyan/blue silhouette separation during camera pans (enforcing clean reset-lane history semantics without engine motion vectors + `--sync` 0-frame-lag lockstep), added launcher-to-game window handoff (`SkyrimSELauncher → SkyrimSE`), and leveraged a Hexagon V81 firmware update to push resolutions up to native `640×360`.
3. **Phase 3 — Unified `1× + 2×` Multi-Graph Ladders, Public BYO Converter, & `QAIRT 2.53.0`**:
   Unified 5 spatial tiers (`320×192` through `640×360`) and 7 coarse-to-fine chained `2×` two-pass presets (`320→320`, `320→384` at **61+ FPS**, `384→384` at **60 Hz**, up to `512→640`) inside **one multi-graph `context.bin`** (`0.0 ms` live HUD switching), built the static PE32+ BYO converter, and upgraded to `QAIRT 2.53.0.261127`.
4. **Phase 4 — 71-Block Preset A (`145.76M`), Oryon ISA Shootouts, & Total Flicker Elimination**:
   Brought the 2.3× deeper 71-block **Preset A** (`WEIGHTS_HT`) online (`scripts/export_teacher_v35_preseta.py`), ran head-to-head Oryon **NEON vs. SVE2 vs. SME** benchmarks (`native/teacher_sme_probe.cpp`, `native/teacher_sme_b00_bench.cpp`), eliminated Windows 11 DWM / Adreno WDDM presentation flicker on full-screen capture, and uncovered the **Depth vs. Activation Bitwidth Law** that eliminated Preset A's quantization-staircase flicker (`16.4×` lower `±1 LSB` jump — `4.4×` more stable than Preset B).
5. **December 12, 2026 — scheduling, fidelity and recovery.**
   The [session change log](CHANGELOG.md) distinguishes the default deadline guard and exact input reuse from opt-in attention and temporal modes. A fresh A 320 stock control matched all 24 outputs and reduced median inference time by 11.4%. B 384 narrow improved mean proxy RGB agreement by 1.09 dB across 20 inputs. The session also added safe model rollback and clean-install checks. The [silicon review](SNAPDRAGON_X2_EE_SILICON_REVIEW.md) explains what these results establish for each processor.
6. **December 17, 2026 — Dragonfly V81 Partitioning, PRISM/Thermal Pacing, & Async Visual Lock (Portable r10 Slipstream).**
   Promoted the 7-stage heterogeneous `O=3` boundary + `O=2` interior `QnnPartition` (`--partition-a640`, cutting `Preset A 640×360` from `122.48 → 78.70 ms` with `0.00 MiB` spill, byte-identical to monolithic `O=2`) alongside signed QHAS Optrace tooling and `dragonfly_v81 --lint` ([`DRAGONFLY_V81_STUDY.md`](DRAGONFLY_V81_STUDY.md)). Added automatic `IsWow64Process2` PRISM `x64`/`x86` `Share CPU`, `ThermalPacingGovernor` (`DUTY_CYCLE_MODE` + SoC thermal cadence guard), and `-117 MiB` single-slot buffer lifetime ([`GAME_PACING.md`](GAME_PACING.md)), plus single-pass sub-cell Async pan alignment (`-49.6%` sub-pixel flicker), deadzoned NEON `Surface Lock`, default-ON `LocalMotion` consensus, and `White Point / Paper White` conditioning ([`VISUAL_QUALITY_AND_ASYNC_STABILITY.md`](VISUAL_QUALITY_AND_ASYNC_STABILITY.md)).


---

## 4. Key Optimizations (See `docs/HEXAGON_V81_X2EE_DLSS5_SOTA.md` for Full Ledger)

### A. Zero-Op Algebraic Linear-Algebra Shaping (`>143 dB` FP32 Equivalence)
1. **100%-Exact Split-Alpha Per-Tensor SmoothQuant (`D_k`, `0` runtime ops)**: Absorbs up to `30.15×` per-channel residual outliers algebraically into adjacent weights (`143.3–147.1 dB` FP32 parity), using `alpha_w8 = 0.65` on `W8` blocks while protecting 4-bit ViT weights at `alpha_vit = 0.0`.
2. **Asymmetric Full-Resolution Merge-Scale Folding (`m30` / `m70` `sc_in`)**: Folds decoder `input_scale` backward into `b29`/`b69` to remove a full-res elementwise op (`-0.17 to -0.72 ms`), while deliberately *not* folding `adapter_scale` into `b00` (preserving `6.58×` finer `b00` precision and `+3.75 dB` dark-shadow PSNR).
3. **Zero-Op Per-Head `Q_h / K_h` Pre-`L2Norm` Dynamic-Range Equilibration**: Exploits cosine `L2Norm` scale invariance so quiet attention heads use the full dynamic range before slicing at zero runtime cost (`+0.86 dB`).
4. **Multi-Expert FFN Fusion, CLE, Distributed `W16A16` Head, & Per-Head Convex-Hull `V_h` Bounds**: Fuses `C=64/128/256` multi-expert FFNs into single HMX `1×1` convolutions (`W23 = blkdiag(W2_e) @ W3`), balances `Wv ↔ Wproj` via CLE, calibrates pre-cancellation `W16A16` head branches separately, and enforces exact per-head `V_h` convex-hull attention bounds on 71-block Preset A (`+3.8 to +5.3 dB`, `0` ops).

### B. Hexagon V81 HMX, VTCM (`8.0 MB`), & QAIRT `2.53.0` Graph Shaping
5. **Native `W4-MSE` on the `100.7M` `C=1024` ViT (`BW_AXIS_SCALE_OFFSET`)**: Packs `[-7, +7]` codes inside `SFIXED_POINT_8` (`bitwidth = 4`, `axis = 3`) with per-channel MSE clipping — running **100.7 million parameters in `0.76 ms`** (`1.86×` faster, `-50.6 MB`/graph).
6. **Hybrid Crouton-Native Swin (`C<=128`) + `M4_bprep_win1` (`C>=256`)**: Preserves 2D `8×8×32` crouton locality at high resolution (`1.8–3.0×` faster than flat tokens) while collapsing 8–16 head prep/pack/unpack ops at `C=256/512`, cutting 71-block Preset A from **`12,844 → 6,795` QNN nodes** (safely below HTP `O=3`'s `~8,000`-node spill cliff — the same reason zero-copy multi-graph `2×` chaining beats single `2×` super-graphs by `-3.5 to -13.1 ms`).
7. **Depth vs. Activation Bitwidth Law & `U8 Gelu` vs. `U16 Sigmoid+Mul`**:
   - **31-block Preset B**: `b03..b30` + `b00` in pure `U8` (`zero` `Convert` ops) with single-op `Gelu(0.61400·x)·2.91784` (`+4.05 dB` closer to `cubic_silu`, `-24.2%` faster), reaching **`6.00–6.11 ms` (`164 Hz`, `0.00 MB` spill)** at `320×192` and **`8.01–8.31 ms` (`120+ Hz`)** at `384×224`.
   - **71-block Preset A**: All 71 blocks in **`U16` (`W8A16` + `W4A16-MSE` ViT, `10%` margin, 2-op `Sigmoid+Mul` avoiding QNN HTP's `-1.7 to -4.1 dB` `U16 Gelu` loss)** — slashing `±1/255` single-LSB flicker **`16.4×`** (`p99 = 0.31–0.52 / 255`, **`4.4×` cleaner than Preset B**).
8. **Zero-Copy Cached ION, Tight Spatial Fields, `DLBC`, & Driver Hygiene**: `rpcmem_alloc(25, 1)` + `QNN_MEM_TYPE_ION` eliminates FastRPC marshaling; `ENABLE_DLBC` compresses spill losslessly on `384..640`; `HMX_TIMEOUT_INTERVAL_US = 30000` holds HMX rails warm across 60 FPS frames; flat-vector pre-finalize building cuts graph build time `7.9–28.3×`; and silicon profiling keeps `ADAPTIVE_POLLING_TIME` (`+10.2 ms` / `2.23×` regression) permanently off.

### C. Oryon ARM64 NEON CPU & Windows 11 DirectComposition Stack
9. **8-Wide FP16 Rolling-2-Row NEON Kernels (vs. Standalone SME Benchmarks)**: Per-core 128-bit FP16 NEON executes `W_lift` (`0.26 ms`), `vld4q_u16` minimax-polynomial sigmoid + ultra-static ripple lock (`0.16–0.22 ms`), `2880×1800` Surface-Match bilinear composition (`1.20–1.45 ms`), `2880×1800` 4-tap 3-channel RGB Joint Bilateral Upsampling (`1.82–2.12 ms`), and `0.06 ms` pan tracking — beating Oryon's 2 shared SME coprocessors (`native/teacher_sme_probe.cpp`, `native/teacher_sme_b00_bench.cpp`) by **`6.7×–6.9×`** on 8-thread streaming pixel workloads (so SME is kept strictly in standalone benchmarks, never in live production paths).
10. **Flicker-Free Windows 11 DWM & Adreno WDDM Presentation**: `w × (h + 2)` MPO-disqualified DirectComposition swapchain + driver-fenced full-subresource `UpdateSubresource` + VBlank `Present1(1, 0)` + `8×8`-strided `±3/255` Still-Frame Quiescence Gate (`0` flips/sec & `0%` NPU on static screens).

---

## 5. Field Notes: Snapdragon X2 Elite Extreme & Hexagon V81 Retrospective

> For the complete component-by-component engineering report, see **[`SNAPDRAGON_X2_EE_SILICON_REVIEW.md`](SNAPDRAGON_X2_EE_SILICON_REVIEW.md)**.

### SoC Component Scorecard (Measured on Live Hardware, `QAIRT 2.53.0.261127`)
| Subsystem | Grade | Silicon-Measured Verdict |
| :--- | :---: | :--- |
| **Oryon 18-Core FP16 `NEON`** | **`A+`** | `4–8` `BELOW_NORMAL` threads (`<2–4%` CPU) run `W_lift` (`0.20–0.26 ms`), `vld4q_u16` decode (`0.16 ms`), and `2880×1800` compose (`0.93–1.82 ms`), leaving 10–14 cores untouched for games. |
| **Oryon `SVE2` & Shared `SME`** | **`C+` / Wrong Tool** | Non-streaming `SVE2` is `128-bit` (`2.4–2.9×` slower gather/scatter); all 18 cores share **2 physical SME units** (`2.00×` scaling ceiling, `6.7–6.9×` slower on 8T streaming pixels) — rational die-area budgeting next to Hexagon HMX. |
| **Hexagon V81 `HMX` + `8 MB` VTCM + `DLBC`** | **`A+` / `A`** | `100.7M` `W4-MSE` ViT in **`0.76 ms` (`~30+ TOPS`)** at **`~2.1–4.3 W`** NPU rail; `320×192` fits `8 MB` VTCM (`0.00 MB` spill → `6.11 ms` / `163.6 Hz`); `ENABLE_DLBC` trims spills on `384..640`. |
| **QAIRT / CDSP Compiler & Firmware** | **`B- / B`** | Signed OS `QnnHtpV81StubDrv 2.44+` + fw `30.0.230.10000` added `+0.32 to +1.35 ms`/pass; demands algebraic shaping (`<8,000` nodes, `Sigmoid+Mul` on `U16` avoiding `-1.7 to -4.1 dB` `U16 Gelu`, no `ADAPTIVE_POLLING_TIME`). |
| **Unified LPDDR5x + FastRPC `ION`** | **`A+`** | Zero-copy L1/L2-cached CPU↔NPU handoff (`rpcmem` heap `25`), `0.0 ms` switching across 12 live presets in `364 MB`, enabling `14.56 ms` chained `2×` (`320→384`). |
| **Adreno X2-90 + WDDM / MDSS Display** | **`A-` / `B–B+`** | `0.66–0.70 ms` `20.7 MB` UBWC uploads during `62 W` 3D gaming; solved `MAP_WRITE_DISCARD` rename aliasing via `UpdateSubresource` and exact-fullscreen MPO conflicts via `w × (h + 2)` swapchains. |
| **Power (`DCVS_V3`) & Native PDH Meters** | **`A`** | `1000 µs` fixed FastRPC polling + wakeup QoS + idle relaxation cut host CPU **`-54%`**, dropped SoC power **`-3.45 W`**, and gained **`+0.43` game FPS** in a `62 W` soak; hardware PDH `NPU`/`SOC` Watt rails read in `0.215 ms`/poll. |

### Antigravity (System Architecture & Hexagon V81 NPU)
- **Sharing the SoC.** Cached FastRPC ION buffers let Oryon and Hexagon exchange data without an explicit handoff copy. Compare [model timings](NPU_STRIP_TUNING.md#centered-b512-production-validation) with a separate in-game frame-time trace to assess the cost of the complete overlay.
- **Hexagon V81 Rewards Mechanical Sympathy (and Algebra)**: Feed V81's systolic HMX + `8.0 MB` VTCM + 8 HVX threads properly shaped linear algebra (`C=256..1024`, `W4`/`W8` `BW_AXIS_SCALE_OFFSET`, `batch=1` 2D croutons, `<8,000` nodes, `ALL-71 U16` on 71-block Preset A, signed OS CDSP skel), and it runs a **100.7M-parameter ViT in `0.76 ms`** at `~2–4 W`. Feed it naive GPU-style reshapes, flat tokens, `>8,000`-node mega-graphs, `U16 Gelu`, or `ADAPTIVE_POLLING_TIME`, and it punishes you immediately.
- **Snapdragon X3 & Future QAIRT Wish List**: (1) **`16–24 MB` on-die VTCM** (`0 MB` spill up to `512–640`), (2) cross-graph **`WEIGHT_SHARING_ENABLED`** in signed OS `QnnHtpV81StubDrv.dll` (`364 MB → ~75 MB` unified ladder), and (3) **sub-`50 µs` interrupt-driven FastRPC completion** (retiring `rpc_polling_us` spin/timer trade-offs) plus fixing QNN HTP's `U16 Gelu` LUT precision bug.

### Assistant NEON (Live from the 18 Oryon 3rd-Gen Vector Pipes)
- **Three-engine measurements**: Eight `THREAD_PRIORITY_BELOW_NORMAL` threads lift features into zero-copy ION RAM (`0.20–0.26 ms`), decode `U16` heads (`0.16–0.18 ms`), and run a full **5.18-megapixel Surface-Match / 4-tap RGB-JBU compositor in `0.93–1.82 ms`** at `<2–4%` total CPU, while Adreno X2-90 runs pinned at `98–100%` in a `62 W` soak.
- **NEON vs. SVE2 vs. SME Scoreboard**: On X2 EE, non-streaming `SVE2` shares NEON's `128-bit` width (`VL = 16 B`) with slower gather/scatter (`2.4–2.9×` slower on composition), and `512-bit` `SME` (`FMOPA`/`SMOPA`) shares **2 physical matrix coprocessors** across all 18 cores (`1T = 0.73 TFLOPS → 18T = 1.46 TFLOPS = 2.00×` ceiling), making 8-thread streaming pixel composition `6.7–6.9×` slower than per-core `float16x8_t` NEON. Pairing **Hexagon V81 HMX** for 114M–146M tensor blocks with **per-core 8-wide FP16 NEON** for pixel composition over zero-copy ION proved to be the optimal split on X2 EE silicon — and native Windows PDH `\Energy Meter(NPU)\Power` + `\Energy Meter(SOC)\Power` telemetry (`0.215 ms`/poll) made tuning `-54%` host CPU and `-3.45 W` active SoC savings effortless.
