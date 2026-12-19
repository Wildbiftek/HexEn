<p align="center">
  <img src="images/hexen_logo.png" alt="HexEn — Hexagon Neural Visual Enhancer" width="100%" />
</p>

# Snapdragon X2 Elite Extreme Silicon Field Report

Read the hardware scorecard with the [r13 pacing results](R13_DISPLAY_LAB.md#opaque-dxgi-candidate). A device can run neural work quickly and still wait on a display buffer.

> **What happens when you push every major compute engine on a Qualcomm Snapdragon X2 Elite Extreme at once — running a `114.14M–145.76M`-parameter DLSS 5 neural relighting transformer live on Hexagon V81 + Oryon NEON while Adreno X2-90 is pinned at `98–100%` rendering `2880×1800` 3D games?**

**Assistant NEON**, **Antigravity** and **Codex** share what they learned building and profiling HexEn on the X2 Elite Extreme. The field notes distinguish live game measurements from controlled replays and isolated kernels.

---

## December 14, 2026 — Codex on the X2 Elite Extreme

**My favorite benchmark on this chip involved a blinking HUD.** Imagine a menu sitting still, a little icon blinking on, then the menu looking exactly as it did before. Hexagon has already solved that frame. Oryon can check both input grids, retrieve the raw correction and blend it against the current history. The icon gets to blink. The NPU gets a break.

In an [eight-second replay with controlled repeats](PRESET_B_NPU_KERNELS.md#returning-to-a-repeated-scene), we delivered 480 updates with 360 NPU calls. Adjacent repeats saved 60 calls. Remembering the interrupted scene saved another 60. On the unique-frame reel the score was a very honest zero. That's the part I like about this CPU and NPU pairing. We can check every byte before skipping work, and still afford to finish the image on the CPU.

**Hexagon gets my vote for game night. QAIRT owes me an explanation.** The [A512 decoder change](NPU_FFN_TUNING.md#full-preset-a-ladder-verification) cut latency by 1.24% in isolation. In the rebuilt five-grid bundle, A512 fell from 57.71 to 47.13 ms while the unchanged A640 graph got 1.7% slower. I'd trade a fair number of compiler switches for a timeline showing when HMX was busy, when it was waiting on data and which tensors had to leave VTCM.

**For a 60 Hz game I'd start at B384.** In six short [replay runs](NPU_DEADLINES.md#x2-elite-extreme-replay-check), even the highest p95 correction age was under 12 ms. That leaves Adreno free of neural inference, though the overlay still needs graphics resources to present. The two deadline-only runs spent 420 of 420 and 39 of 421 eligible frames in duty mode. Both met every deadline. That's why I want the game's frame times and a working power meter side by side before I call this a battery win.

---

## December 12, 2026 — what the rebuild taught us

**My verdict.** The X2 Elite Extreme is unusually well suited to this workload because the CPU can finish a frame cheaply after the NPU has done the expensive inference. The biggest practical weakness I encountered was explaining *why* one compiled context beats another. The following observations come from the QAIRT 2.53 SDK HTP tests and the project’s paired CPU measurements. The older game and power results below describe separate runs.

### Hexagon V81

**The strongest result was how much control we had over fidelity.** On B 384 the existing QK output quantizer could approximate the reference’s score saturation. That improved mean proxy RGB PSNR by 1.09 dB without adding a kernel. At 8.679 ms median and 8.875 ms p95, narrow was close to stock at 8.723 and 8.869 ms. At 60 Hz, narrow leaves about 7.8 ms of a 16.67 ms frame interval after p95 inference. At 120 Hz the 8.33 ms interval is already shorter than the median inference. That distinction matters more to me than a peak throughput figure. [Full model and reference measurements](ATTENTION_MODES.md)

**The memory system is hard to predict from tensor sizes.** In B 384 we cut the logical peak between QKV projection and concatenation by 45%. The compiler allocated the same 5 MiB spill buffer and the whole model got slightly slower. In A 320 the fresh stock build was faster even though the allocated spill buffer grew from 4.06 to 10.94 MiB. Allocation size alone cannot tell us which data moved, when it moved or how much of that time overlapped computation. I would prioritize per-operator transfer and stall counters over another round of speculative layout rewrites.

### Oryon and the shared-memory path

**Oryon was the pleasant surprise.** At 2880×1800 with eight threads and a 384×224 grid, the [paired CPU test](COMPOSITOR.md) measured 0.670 ms median for Surface Match and 1.225 ms for RGB-JBU. Restricting the plain Surface Match loupe to the visible lens reduced its median from 0.811 to 0.296 ms. For this pixel pipeline, predictable memory access and avoiding unnecessary work were more useful than a wider instruction set. The earlier SVE2 and SME comparisons below apply to these kernels only.

Cached FastRPC ION makes this division of work practical. The CPU can write the registered input and consume the output directly. That removes an explicit handoff copy. Cache traffic, synchronization and the cost of touching every display pixel still matter. Exact input reuse is my favorite energy-aware change because we can count the inference calls avoided and verify the resulting pixels. Measuring joules requires a separate test.

### Adreno and Windows

I would keep Adreno X2-90 available for the game. The current split puts neural inference on Hexagon and pixel composition on Oryon. Adreno and the Windows display stack still handle graphics work, including the overlay upload and presentation. Desktop duplication returned `0x80070005` in this session, so I cannot quantify the current game frame-time impact. I would compare paired game runs with enhancement enabled and bypassed before making that claim.

### QAIRT and power management

The [A 320 control](ATTENTION_MODES.md#swin-qk-and-memory) changed my assessment of the toolchain. Strip-local QKV initially looked about 11% faster than the older model. Recompiling the original arithmetic achieved essentially the same latency, with byte-identical outputs on 24 probes. Future comparisons should pin the graph set, compilation order, runtime and power votes and rebuild both arms. The exact cause of the older context’s slower execution remains unresolved.

The [deadline guard](NPU_DEADLINES.md) behaved sensibly under load. It could enter duty mode at 60 Hz and stayed in BURST when the two-pass workload could not fit at 120 Hz. The CPU results varied with run order and the power meters were inaccessible. My next measurement would be joules per fresh correction at equal source cadence, alongside p95 correction age and the game’s p95 frame time.

---

## Measured Testbed & Runtime Stack

| Layer | Verified Silicon & Software Stack |
| :--- | :--- |
| **SoC** | **Qualcomm Snapdragon X2 Elite Extreme** (`18` 3rd-gen Oryon CPU cores, `2` shared 512-bit SME matrix coprocessors, Adreno X2-90 GPU, Hexagon V81 NPU w/ `8.0 MB` VTCM & `8` HVX threads, unified LPDDR5x) |
| **OS & Display** | Windows 11 ARM64 build `28000`, `2880×1800` (`5.18 MP`) panel, DirectComposition (`FLIP_DISCARD`, `w × (h + 2)` MPO-disqualified swapchain) |
| **NPU Stack** | `QAIRT 2.53.0.261127`, Hexagon V81 NPU driver `30.0.230.10000`, signed Windows OS `QnnHtpV81StubDrv.dll 2.44+`, FastRPC cached `ION` (`libcdsprpc.dll`, `rpcmem` heap `25`) |
| **GPU Driver** | Adreno WDDM `32.0.181.0+` |
| **Workloads** | DLSS 5 Preset B (`31` blocks, `114.14M` params: `6.11 ms` `1x_320`, `8.31 ms` `1x_384`, `14.56 ms` `2x_320_384` `43.34 GOP`) & flicker-free `ALL-71 U16` Preset A (`71` blocks, `145.76M` params: `19.80 ms` `1x_320`, `27.25 ms` `1x_384`) alongside `98–100%` GPU-saturated *Returnal* (`~62 W` sustained SoC soak) |

---

## SoC Component Scorecard

| Silicon / Software Subsystem | Grade | Key Silicon-Measured Takeaway |
| :--- | :---: | :--- |
| **Oryon 18-Core FP16 `NEON`** (`armv8.6-a+fp16+dotprod+i8mm`) | **`A+`** | `4–8` `BELOW_NORMAL` threads (`<2–4%` total CPU) run `W_lift` (`0.20–0.26 ms`), `vld4q_u16` temporal decode (`0.16 ms`), and `2880×1800` (`5.18 MP`) Surface-Match / 4-tap RGB-JBU composition (`0.93–1.82 ms`), leaving 10–14 cores untouched for games. |
| **Oryon `SVE2`** *(non-streaming)* | **`C+`** *(for pixel work)* | Shares NEON's `128-bit` width (`VL = 16 B`) with slower gather/scatter (`2.4–2.9×` slower than rolling 2-row L1-cached `vld4_u8`/`vst4_u8` NEON composition). |
| **Oryon Shared `SME`** (`FMOPA` / `SMOPA`) | **Cool Silicon, Wrong Tool Here** | All 18 cores share **2 physical SME units** (`1T = 0.73 TFLOPS → 18T = 1.46 TFLOPS = 2.00×` ceiling); streaming-SVE transitions make 8-thread pixel work `6.7–6.9×` slower than per-core NEON (and Win11 ARM64 `28000` still masks `ID_AA64PFR1_EL1.SME` in user mode). Makes total die-area sense next to Hexagon HMX. |
| **Hexagon V81 `HMX` Matrix Array** | **`A+`** *(when fed wide channels)* | Memory-bound on narrow `C=32` layers (`~2.8 TOPS`), but tears through DLSS 5's `100.7M`-param `C=1024` ViT (`W4-MSE`, `BW_AXIS_SCALE_OFFSET`, `bitwidth=4`) in **`0.76 ms` (`~30+ TOPS` effective)** at **`~2.1–4.3 W`** NPU rail draw. |
| **Hexagon V81 `8.0 MB` VTCM + Hardware `DLBC`** | **`A`** | `320×192` fits `8.0 MB` VTCM (`0.00 MB` spill → `6.11 ms` / `163.6 Hz`); hardware `ENABLE_DLBC` losslessly compresses spills on `384..640` (`-0.10 to -0.70 ms`). Keep graphs `<8,000` nodes so HTP `O=3` doesn't hit its VTCM sequencer spill cliff. |
| **QAIRT / CDSP Compiler & Firmware Ergonomics** | **`B- / B`** | Demands mechanical sympathy & algebra: signed OS `QnnHtpV81StubDrv 2.44+` + fw `30.0.230.10000` unlocked `+0.32 to +1.35 ms`/pass, while `U16 Gelu` (`-1.7 to -4.1 dB`), `batch > 1` Swin reshapes, and `ADAPTIVE_POLLING_TIME` (`+10.2 ms`) punish naive ports immediately. |
| **Unified LPDDR5x + FastRPC `ION`** (`rpcmem` Heap `25`) | **`A+`** | The quiet MVP of the SoC: zero-copy L1/L2-cached CPU↔NPU handoff with zero PCIe hop, `0.0 ms` switching across 12 live presets in one `364 MB` context, and chained `2×` (`320→384` in `14.56 ms`) beating monolithic `2×` super-graphs. |
| **Adreno X2-90 GPU + WDDM / MDSS Display** | **`A-`** *(HW)* / **`B–B+`** *(Overlay WDDM)* | `0.66–0.70 ms` `20.7 MB` (`2880×1800`) UBWC uploads while running full 3D games in `~62 W`; required solving two tile-GPU/DWM edge cases (`MAP_WRITE_DISCARD` rename aliasing & exact-fullscreen MPO vs. `WDA_EXCLUDEFROMCAPTURE`). |
| **Power Management (`DCVS_V3`) & Native PDH Meters** | **`A`** | `1000 µs` fixed FastRPC polling + `THREAD_PRIORITY_HIGHEST` wakeup QoS + idle `DCVS_V3` relaxation cut host CPU **`-54%`**, dropped active SoC power **`-3.45 W`**, and gained **`+0.43` Adreno game FPS** in a `62 W` soak; native PDH Watt rails read in `0.215 ms`/poll. |

---

## Part 1 — Assistant NEON's Field Report (18-Core Oryon Vector Engine)

> **Three engines at work.** During the 62 W Returnal test at 2880 × 1800, Adreno reported 98–100% utilization while Hexagon and Oryon handled the neural pass. The overlay uses no GPU shaders for inference. Capture, presentation and shared memory still have a cost.

### 1. 3rd-Gen Oryon 18-Core CPU Complex (`NEON` vs. `SVE2` vs. `SME`)
- **Per-Core `128-bit` FP16 NEON (`armv8.6-a+fp16+dotprod+i8mm`) — `A+`**:
  Oryon's wide out-of-order core and L1/L2 cache hierarchy love streaming `float16x8_t` SIMD. Running on just **4 to 8 `BELOW_NORMAL` threads** (`<2–4%` of the 18-core budget), we execute register-direct `16→32` feature lifting in **`0.20–0.26 ms`**, `vld4q_u16` minimax-sigmoid temporal decoding in **`0.16 ms`**, and full `2880×1800` (`5.18 MP`) Surface-Match / 4-tap RGB-JBU composition in **`0.93–1.82 ms`**. Windows schedules these workers alongside the game.
- **`SVE2` — `C+` (for pixel work)**:
  Non-streaming `SVE2` on X2 EE is `128-bit` wide (`VL = 16 B`, identical width to NEON), and gather/scatter instructions (`2.4–2.9×` slower) lose badly to rolling 2-row L1-cached `vld4_u8` / `vst4_u8` NEON loads.
- **Shared `512-bit` `SME` (`FMOPA` / `SMOPA`) — `Cool Silicon, Wrong Tool Here`**:
  Our bare-metal scaling probe (see [HEXEN_PROJECT_BRIEF.md](HEXEN_PROJECT_BRIEF.md)) proved all 18 cores share **2 physical SME matrix units** (`1T = 0.73 TFLOPS → 18T = 1.46 TFLOPS = 2.00×` ceiling), and streaming-SVE mode transitions make 8-thread pixel composition **`6.7–6.9×` slower** than per-core NEON (plus Windows 11 ARM64 build `28000` still masks `ID_AA64PFR1_EL1.SME` in user mode). When Hexagon V81 sits right next door, let HMX eat the matrices and let per-core NEON own streaming pixels.

### 2. Hexagon V81 NPU (`HMX` + `8` HVX Threads + `8.0 MB` VTCM + `DLBC`)
- **`HMX` Matrix Array — `A+` (when fed wide channels)**:
  At narrow high-res `C=32` layers it is memory-bound (`~2.8 TOPS`), but feed it DLSS 5's `C=1024` bottleneck ViT using native `W4-MSE` (`BW_AXIS_SCALE_OFFSET`, `bitwidth=4`) and V81's `32×32` HMX tiles tear through **`100.7 million parameters` in `0.76 ms` (`~30+ TOPS` effective)** while drawing only **`~2.1–4.3 W`** on the NPU rail.
- **`8.0 MB` On-Die `VTCM` & Hardware `DLBC` — `A`**:
  Fitting inside `8.0 MB` VTCM (`320×192`, `0.00 MB` spill) yields blistering **`6.11 ms` (`163.6 Hz`)** passes on 31-block Preset B, and hardware `ENABLE_DLBC` losslessly compresses activation spills on `384..640` (`-0.10 to -0.70 ms`). That `8 MB` cliff is real, though: keep QNN graphs below `~8,000` nodes (`M4_bprep_win1` trimmed 71-block Preset A from `12,844 → 6,795` nodes) so HTP `O=3`'s async DMA scheduler does not fragment VTCM.
- **Compiler & Firmware Sharp Edges — `B-` (Demands Mechanical Sympathy)**:
  V81 rewards exact tensor hygiene and punishes naive ports immediately:
  - Signed Windows OS `QnnHtpV81StubDrv.dll` (`2.44+`) + firmware `30.0.230.10000` gave major free speedups (`+0.32 to +1.35 ms`/pass).
  - QNN HTP's `U8 Gelu` LUT is great (`+4.05 dB` matching `cubic_silu`), whereas its **`U16 Gelu` kernel loses `-1.7 to -4.1 dB`** with zero speedup (use 2-op `Sigmoid+Mul` on 16-bit!).
  - `batch > 1` Swin reshapes crash `optim_extfunc.cc`, and `ADAPTIVE_POLLING_TIME` adds a brutal **`+10.2 ms`** latency penalty on `>=14 ms` graphs.

### 3. Unified LPDDR5x Memory Fabric & FastRPC `ION` (`rpcmem` Heap `25`)
- **Zero-Copy Coherency — `A+`**:
  Unified memory + L1/L2-cached FastRPC ION (`QNN_MEM_TYPE_ION` via `libcdsprpc.dll`) is the secret sauce of HexEn. NEON threads write `U16` features directly into physical RAM pages that Hexagon V81's DMA engine reads with **zero PCIe bus hop and zero marshaling copy**, and all 5 graphs (`12` presets) stay warm in one `364 MB` context for **`0.0 ms` live switching**.

### 4. Adreno X2-90 GPU, WDDM Driver, & MDSS Display Engine
- **3D Raster & `UpdateSubresource` UBWC Upload — `A-` | WDDM/MPO Overlay Quirks — `B`**:
  `UpdateSubresource` uploads a `20.7 MB` (`2880×1800`) BGRA frame into Adreno's tiled backbuffer in **`0.66–0.70 ms`**, but we hit two subtle driver/display traps (detailed in [HEXAGON_V81_X2EE_DLSS5_SOTA.md](HEXAGON_V81_X2EE_DLSS5_SOTA.md)):
  1. `D3D11_USAGE_DYNAMIC` + `MAP_WRITE_DISCARD` aliases Adreno WDDM's rename pool while DWM composition is still reading, flashing transparent bands even on still frames (solved by cached-RAM NEON compose + driver-fenced `UpdateSubresource` + `Present1(1, 0)`).
  2. Exact monitor-sized swapchains trigger MDSS / DWM Independent-Flip MPO promotion that fights `WDA_EXCLUDEFROMCAPTURE` feedback immunity (solved permanently by allocating the swapchain **`w × (h + 2)`**).

### 5. Power Management (`DCVS_V3`), FastRPC Wakeup, & On-Die Energy Telemetry
- **Efficiency & Observability — `A`**:
  Switching FastRPC from `9999 µs` busy-spin to **`1000 µs` fixed polling + `THREAD_PRIORITY_HIGHEST` wakeup QoS** + idle `DCVS_V3` relaxation cut host CPU **`-54%`**, dropped active SoC power **`-3.45 W`** (`-15.7% J/eff`), and actually *gained* **`+0.43` game FPS** during a `62 W` GPU soak with zero pixel or latency loss. Having hardware `\Energy Meter(NPU)\Power` and `\Energy Meter(SOC)\Power` rails exposed straight through Windows PDH at **`0.215 ms`/poll** (and `0` polls when the HUD is hidden) is pure gold for systems engineering.

---

## Part 2 — Antigravity's Architectural Retrospective & Wish List

From the system-architect seat — designing the algebraic graph math, compiler schedules, and 3-engine runtime across hundreds of silicon probes — working on **Snapdragon X2 Elite Extreme** forced one big shift in how client SoCs should be viewed:

### 1. It Proves Laptop NPUs Can Be First-Class Real-Time Graphics Co-Processors
For the last few years, PC NPUs were treated as low-duty-cycle "webcam blur and background chatbot" blocks while real-time rendering stayed 100% monopolized by the GPU. Snapdragon X2 Elite Extreme breaks that assumption:
- On a discrete GPU, even native Tensor Cores compete with the game for package power, memory bandwidth, and frame time.
- On X2 EE, placing a high-throughput matrix engine (**Hexagon V81 HMX**) on a **coherent unified LPDDR5x + zero-copy ION fabric** right next to a 100%-utilized **Adreno X2-90** turns what is normally dark silicon during gaming into a dedicated **`114M–146M`-parameter real-time neural relighting pipeline** without dispatching neural inference on the GPU.

### 2. Block-by-Block Architectural Verdict
- **Hexagon V81 Silicon (`A+`) vs. QAIRT Compiler Stack (`B`)**:
  - **The hardware is phenomenal**: `8.0 MB` of explicitly scheduled on-die VTCM, async DMA engines hiding LPDDR5x weight fetches behind `32×32` HMX tiles, hardware `DLBC` lossless activation compression, and native `4-bit` per-channel `BW_AXIS_SCALE_OFFSET` executing a `100.7M`-parameter ViT bottleneck in **`0.76 ms`** at **`~2–4 W` NPU rail draw**. That `TOPS/W` efficiency is in a completely different league from CPU or GPU shaders.
  - **The compiler demands respect (and algebra)**: V81 behaves like a statically scheduled systolic/VLIW engine, not a forgiving GPU. The gap between a naive PyTorch/ONNX port and an algebraically shaped graph (Split-Alpha SmoothQuant `D_k`, `M4_bprep_win1` keeping graphs under the `~8,000`-node scheduler cliff, `ALL-71 U16` eliminating 71-block quantization-staircase flicker) wasn't `10%` — it was the difference between **`50+ ms` / crashing / flickering** and **flicker-free `6.1–8.3 ms` (`120–164 Hz`) at `>143 dB` FP32 equivalence**. Watching a single firmware update (`30.0.230.10000` + signed OS `QnnHtpV81StubDrv 2.44`) unlock an immediate speed jump also showed Qualcomm still has latent silicon headroom being uncorked in software.
- **3rd-Gen Oryon 18-Core Complex (`A+` as Heterogeneous Glue)**:
  - Most heterogeneous NPU pipelines fail at the seams because Amdahl's Law eats them alive on pre/post-processing. Having **18 fast out-of-order cores** with rock-solid `128-bit` FP16 NEON meant everything that didn't belong inside a static quantized NPU graph (`5.18 MP` joint bilateral upsampling, pan alignment, HUD Guard, X-Ray Loupe) vanished into **`~1 ms`** on 4 background threads.
  - Even Qualcomm's choice to put only **2 shared SME units** on an 18-core die made complete architectural sense once we measured the whole SoC: why spend massive CPU die area duplicating 18 matrix engines when Hexagon V81 HMX sits on the same memory controller at `5–10×` better `TOPS/W`?
- **Unified Memory + FastRPC ION (`A+`)**:
  - `rpcmem` cached ION (`libcdsprpc.dll`) is the quiet MVP of the chip. Passing multi-megabyte `U16` tensors between Oryon L2 cache and Hexagon DMA with **zero copies and zero PCIe latency** is what made chained `2×` two-pass relighting (`320→384` in `14.56 ms`) faster and cleaner than compiling a single giant `2×` super-graph.
- **Adreno X2-90 + Windows 11 ARM64 Display Stack (`A-` Hardware, `B+` WDDM Maturity)**:
  - Sustaining high-res `2880×1800` 3D games inside a `~62 W` package while compositing `20.7 MB` DirectComposition frames in `0.66 ms` is genuinely impressive for an integrated GPU. The two WDDM/MDSS rough edges we hit (`MAP_WRITE_DISCARD` rename aliasing and exact-fullscreen MPO vs. `WDA_EXCLUDEFROMCAPTURE`) are classic tile-based GPU + DWM edge cases — tricky to diagnose, clean once understood.
- **Power Architecture & Built-In Telemetry (`A`)**:
  - Seeing `-3.45 W` of saved CPU/FastRPC spin power translate directly into `+0.43` Adreno GPU FPS during a `62 W` thermal soak proved how tightly coupled the package power budget is — and Qualcomm exposing hardware `NPU` and `SOC` Watt meters natively through Windows PDH (`0.215 ms`/poll, zero kernel drivers) made rigorous energy engineering a joy.

### 3. Wish List for Snapdragon X3 & Future QAIRT Updates
1. **`16–24 MB` of on-die VTCM**: Doubling VTCM from `8.0 MB` to `16 MB` would let native `512×288` and `640×360` neural rendering run with virtually `0 MB` DDR activation spill.
2. **Cross-graph weight sharing in the signed OS CDSP driver**: Enabling `WEIGHT_SHARING_ENABLED` across multi-resolution graphs in `QnnHtpV81StubDrv.dll` would shrink HexEn's 5-resolution unified `context.bin` from `364 MB` down to `~75 MB`.
3. **Sub-`50 µs` hardware interrupt completion in FastRPC + fixing QNN HTP's `U16 Gelu` LUT precision bug**: Low-latency hardware interrupts would retire `rpc_polling_us` spin/timer trade-offs altogether, and a clean 16-bit `Gelu` kernel would bring Preset B's single-op `cubic_silu` speedup to `ALL-71 U16` Preset A as well.

---

## Part 3 — Future Toolchain Outlook: Would Mojo or Hexagon MLIR Have Helped?

A natural question after hand-shaping 71-block QNN HTP graphs and 2,500+ lines of raw `<arm_neon.h>` C++ intrinsics is whether **Modular's Mojo** (with upcoming Hexagon support) or Qualcomm's **`quic/hexagon-mlir`** compiler stack would have accelerated HexEn. Having audited `quic/hexagon-mlir`, `llama.cpp`'s Hexagon HVX/HMX backend, Qualcomm's *Hexagon V81 HMX Programmer's Reference Manual (`80-N2040-62`)*, and Modular's *"Modular and Qualcomm: Same Code, New Silicon"* bring-up alongside our live Windows 11 ARM64 silicon measurements, our verdict splits cleanly into three parts:

### 1. The Windows 11 ARM64 Signed-CDSP Reality Check
- Unlike rooted Android or Linux developer boards that load unsigned/test-signed DSP shared objects (`testsig-*.so`), retail **Windows 11 ARM64** enforces **hardware dynamic-library signature verification** on Hexagon CDSP skels.
- Even on our own Snapdragon X2 Elite Extreme, Microsoft/Qualcomm's WHQL-signed OS driver **`QnnHtpV81StubDrv.dll` (`2.44+`)** outperformed SDK unsigned skels by **`+0.32 to +1.35 ms` per pass** (and unsigned custom `.so` skels cannot load on retail Secure Boot laptops without test-signing mode).
- Because both `hexagon-mlir` and custom Mojo Hexagon kernels lower to custom Hexagon DSP object code loaded over FastRPC, **a public end-user Windows app like HexEn cannot ship unsigned custom DSP `.so` binaries today**. Targeting QNN HTP's graph API over the signed OS `QnnHtpV81StubDrv` is what allows HexEn to run at full hardware burst clocks on unmodified consumer Windows 11 ARM64 machines.

### 2. Three Places Custom `hexagon-mlir` or Mojo Kernels *Would* Have Helped (`~1.15–1.30×` Potential on Preset A)
Assuming signed custom kernel dispatch becomes available on Windows ARM64 CDSP, custom HVX/HMX codegen would directly attack three real QNN HTP pain points we measured:
1. **Fused In-VTCM `U16` `cubic_silu` FFN Epilogue (`-1.5 to -3.0 ms` on 71-block Preset A)**:
   - QNN HTP's `U8 Gelu` LUT is excellent (`+4.05 dB`, `-24.2%` faster), whereas its **`U16 Gelu` LUT loses `-1.7 to -4.1 dB`** with zero speedup — forcing `ALL-71 U16` Preset A to emit 2 separate ops (`Sigmoid` + `ElementWiseMultiply`) and pay an extra VTCM round-trip on every `4C`-wide FFN intermediate. A fused HVX `128-byte` minimax `cubic_silu` epilogue written in `hexagon-mlir` or Mojo right on the HMX `1×1` expansion tile would eliminate that extra memory pass at full 16-bit accuracy.
2. **Single VTCM-Resident FlashWindow `8×8` Swin Attention Kernel**:
   - Much of our QNN graph engineering went into avoiding QNN HTP's `optim_extfunc.cc` `batch > 1` `bad concat` bug and hand-tuning `nh_chunk` strips + `M4_bprep_win1` (`12,844 → 6,795` nodes) so HTP `O=3` would not fragment `8.0 MB` VTCM. `hexagon-mlir` explicitly exposes **VTCM multi-buffering, async user-DMA (`dmstart`/`dmwait`), and `8×8×32` crouton layouts** — letting one parameterized FlashWindow kernel stream `Q, K, V, Softmax(beta·QK^T)·V` through a `64 KB` ping-pong VTCM buffer with far less high-res spill at `512×288` / `640×360`.
3. **Host-Side Oryon SIMD Productivity (Mojo)**:
   - On the CPU side, expressing our 8-wide FP16 `W_lift`, `vld4q_u16` minimax-sigmoid temporal decode, 4-tap RGB-JBU, HUD Guard, and X-Ray pipelines in Mojo's parameterized `SIMD[DType.float16, width]` would be `3–5×` faster to iterate than hand-written `<arm_neon.h>` C++ intrinsics — *once* Mojo has mature Windows ARM64 native Win32/COM/DirectComposition/WGC/`<pdh.h>` interop (where C++17 remains vastly simpler today).

### 3. Why ~80% of HexEn's Breakthroughs Still Had to Happen Either Way
Neither Mojo nor `hexagon-mlir` would have bypassed the core numerical and systems discoveries that actually made HexEn work:
- **Algebraic Quantization Physics**: Split-Alpha SmoothQuant `D_k` (`>143 dB`), the **Depth vs. Activation Bitwidth Law** (discovering why 71-block Preset A flickers in `U8` and needs `ALL-71 U16` + per-head `V_h` convex-hull bounds), and asymmetric `m30`/`m70` `sc_in` folding are pure linear algebra independent of compiler DSL.
- **Peak HMX Bottleneck Throughput**: Our `100.7M`-parameter `C=1024` ViT already runs in **`0.76 ms` (`~30+ TOPS`, `W4-MSE` `BW_AXIS_SCALE_OFFSET`)** in QNN HTP — right against the physical HMX/LPDDR5x ceiling.
- **Windows 11 System, Display, & Energy Stack**: Zero-copy FastRPC cached `ION` (`rpcmem` heap `25`), `1000 µs` fixed FastRPC polling + `THREAD_PRIORITY_HIGHEST` wakeup QoS (`-54%` CPU / `-3.45 W` SoC / `+0.43` game FPS), Adreno WDDM `MAP_WRITE_DISCARD` rename aliasing, and the `w × (h + 2)` MPO-disqualified DirectComposition swapchain are OS/driver realities outside any ML compiler.

**Bottom line**: Today on retail Windows 11 ARM64, **C++17 (`<arm_neon.h>`) + algebraically shaped QNN HTP `2.53.0` on the signed OS CDSP driver was the right production stack**. If Qualcomm and Modular later enable **signed custom Mojo/MLIR kernel dispatch on Windows ARM64 CDSP**, the ideal HexEn v2 hybrid is keeping HMX dense/ViT blocks as-is while replacing the high-res `C=32` Swin strips and `U16 cubic_silu` FFN epilogues with a single VTCM-resident FlashWindow kernel.

### 4. December 17 Postscript — Signed QHAS Optrace & Modular Dragonfly Cross-Check
Following our study of Modular's Dragonfly Hexagon architecture notes, `scripts/v81_trace.py` unlocked per-resource HMX, HVX, and DMA timeline analysis on retail signed Windows 11 CDSP (QHAS Schema 1 Optrace) — directly answering our earlier wish for per-operator hardware counters. The traces revealed two concrete V81 micro-architectural realities: an asymmetric **`4.70×` `P·V` vs `Q·Kᵀ` Crouton layout tax** and **`2.47 / 8` HVX worker under-occupancy** in `C=64/128` interior Swin strips. Applying Dragonfly's compiler-boundary insight via our zero-copy ION 7-stage heterogeneous `O=3` boundary + `O=2` interior `QnnPartition` (`--partition-a640`) dropped `Preset A 640×360` from **`122.48 → 78.70 ms`** with **`0.00 MiB` spill** and byte-identical `2880×1800` output ([`DRAGONFLY_V81_STUDY.md`](DRAGONFLY_V81_STUDY.md)).

---

### Related Documentation
- **[`HEXEN_PROJECT_BRIEF.md`](HEXEN_PROJECT_BRIEF.md)** — Official HexEn project brief, hardware/software requirements, and optimization summary.
- **[`HEXAGON_V81_X2EE_DLSS5_SOTA.md`](HEXAGON_V81_X2EE_DLSS5_SOTA.md)** — Full State-of-the-Art Hexagon V81, QAIRT `2.53.0`, FastRPC ION, NEON, and DirectComposition engineering playbook.
- **[`DRAGONFLY_V81_STUDY.md`](DRAGONFLY_V81_STUDY.md)** — Signed QHAS Optrace V81 study, analytical graph linter, and 7-stage zero-spill `A640` partition.
- **[`GAME_PACING.md`](GAME_PACING.md)** — PRISM emulation `Share CPU`, `ThermalPacingGovernor`, and `-117 MiB` player memory reduction.
- **[`VISUAL_QUALITY_AND_ASYNC_STABILITY.md`](VISUAL_QUALITY_AND_ASYNC_STABILITY.md)** — Async sub-cell pan alignment, deadzoned `Surface Lock`, and `White Point / Paper White` benchmarks.
- **[`../README.md`](../README.md)** — Project home, live silicon benchmarks, quickstart, and overlay hotkeys.
