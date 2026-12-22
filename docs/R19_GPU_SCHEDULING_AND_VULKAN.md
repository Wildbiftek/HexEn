# r19 GPU Scheduling, Preemption, Shared ION Bridge & Vulkan Qualification Study

> Machine-locked offscreen hardware evaluation on Snapdragon X2 Elite Extreme (`X2E94100`), Adreno X2-90 GPU, Windows 11 ARM64 build `28000`, `2880x1800` `120 Hz` primary panel, AC power, `QAIRT 2.53.0.0` (FastRPC heap `25`). See the [r20 desktop follow-up](R20_DISPLAY.md) for WGC, PresentMon and synthetic GPU packet results. Foreground game attribution remains open.

---

## 1. Spec Evaluation & Unified Integration Design

The `HexEn-GPU-Scheduling-and-Vulkan.md` (`r19`) plan was audited and integrated directly into HexEn's existing infrastructure rather than building a parallel harness:

- **Capabilities & SoC screening (`native/video_caps_probe.cpp`, `native/vulkan_surface_probe.cpp`, `scripts/graphics_lab.py`, `scripts/soc_scope.py`)**: Extended the existing capability probes to separate the native Qualcomm Vulkan `1.4` ICD from Microsoft/Mesa `Dozen` translation layers and route capability, preemption, bridge, and Vulkan extension runs through `scripts/soc_scope.py` (`cache()`).
- **Preemption, priority, headroom & Vulkan lanes (`tests/preempt_producer.cpp`, `tests/preempt_consumer.cpp`, `scripts/preempt_lab.py`, `scripts/queue_lanes.py`)**: Measured cross-process scheduling sensitivity using calibrated timestamps (`vkGetCalibratedTimestampsKHR`), mirrored round ordering, and explicit priority/denial/silent-ignore/producer-starvation checks. Never requests `GLOBAL_REALTIME` or `VK_QUEUE_GLOBAL_PRIORITY_REALTIME`.
- **DroidDeck-style GPU-HTP bridge (`native/qnn_ion_shm.hpp`, `native/gpu_htp_bridge_probe.cpp`, `scripts/gpu_htp_bridge_lab.py`)**: Extended the production ION helper (`qnn_ion_shm.hpp`) with explicit FastRPC ION allocation/wrap, `QNN_HTP_MEM_SHARED_BUFFER` offset binding, `ExplicitSlotRing<N>`, and dual-imported Vulkan `VK_EXT_external_memory_host` + FastRPC ION validation on real signed `models/dlss5_presetb_unified` (`g_384`).
- **Stall attribution & autotuner CLI (`native/scheduler_probe.cpp`, `scripts/collect_scheduler.py`, `scripts/dx12_packets.py`, `scripts/tune_pipeline.py`)**: Added `--gpu-sched-lab`, `--graphics-install`, `--graphics-rollback`, and `--graphics-home` to `scripts/tune_pipeline.py` (invokable via `.\HexEn.ps1 --tune-pipeline`) alongside hardware-keyed companion profile installation/rollback and hard non-promotion guards so synthetic, elevated-priority, or headroom-cap runs never touch shipping `Auto` (`DX12 Overlap`).

---

## 2. Installed Capability Baseline

| Layer / Component | Measured Hardware Result | Engineering Consequence |
| --- | --- | --- |
| CPU / OS / Display | `Snapdragon X2 Elite Extreme X2E94100`, build `28000`, `120 Hz`, `ac=1` | `NEON/FP16/DotProd/I8MM/SVE/SVE2/SME = true`; `SME2 = false` |
| DXGI Adapter | `Qualcomm(R) Adreno(TM) X2-90 GPU`, `luid=77423`, `UMA=true`, `cache_coherent_uma=true`, `tile_based_renderer=true` | Shared physical memory; `dedicated=128 MiB`, `shared=31.6 GiB` |
| DXGI Preemption (`IDXGIAdapter4::GetDesc3`) | `GraphicsPreemptionGranularity = DMA_BUFFER_BOUNDARY (0)`, `Compute = DMA_BUFFER_BOUNDARY (0)` | Preemption occurs at DMA buffer/chunk boundaries, motivating fine command-buffer chunking |
| D3D12 Queues & Priority | `DIRECT`, `COMPUTE`, `COPY` (`19.2 MHz` clock); `NORMAL (0)` & `HIGH (100)` `create_hr=0x00000000` | Bundled llvm-mingw headers lack Agility dynamic global priority (`headers_present=false`) |
| Native Vulkan ICD | `Qualcomm Technologies Inc. Adreno Vulkan Driver`, `api 1.4.351`, `driver 2151157760`, `E17.52.12.00`, `luid=77423` | `VK_KHR_global_priority` (`LOW=128`, `MEDIUM=256`, `HIGH=512` across families 0/1/2), `vkCreateDevice` `VK_SUCCESS` |
| Vulkan Translation Layers | 2× `Dozen` / `Mesa 26.3.0-devel` (`api 1.2.359`), `luid=77423` and `78172` | `global_priority=false`, `VK_QCOM_*=false`, `VK_NV_optical_flow=false`, `fp16_scrgb=false`; strictly isolated |
| Vulkan Host & Timing Extensions | `VK_EXT_external_memory_host` (`4096 B` alignment), `VK_KHR_calibrated_timestamps` (`19 ns` max dev), `VK_KHR_present_wait/id`, `fp16_scrgb=true` | Enables dual-import zero-copy testing and sub-microsecond cross-API clock correlation |
| Vulkan Vendor Extensions | `VK_QCOM_tile_memory_heap` (`16,384,000 B` / `15.625 MiB`, heap `2`, type `10`, `queue_submit_boundary=false`), `VK_QCOM_image_processing` 1/2/3 (`sample_weighted`, `box_filter`, `block_match`, `block_match2`) | Both vendor extensions are exposed natively and usable for compute pipelines |

---

## 3. Two-Process Preemption, Cross-Queue, Priority & Headroom Sweep (`preempt_lab`)

Measured with mirrored `r0`/`r1` rounds (`2.5 s`, `results/soc/dbe9d24bc749...`), `0` timeouts, `0` denied priorities, `0` silent ignores, and producer throughput ratio `1.002–1.013` (no producer starvation).

| Study Axis | Comparison / Arm | Key Measured Service Delay / Exec (ms) | Takeaway |
| --- | --- | --- | --- |
| Idle Baseline | `idle_dx12_marker` / `idle_dx12_hybrid` / `idle_vk_gfx` / `idle_vk_async` | `p95`: `0.835` / `2.555` (`exec 3.684`) / `1.013` / `1.471` | Clean sub-3 ms idle fence/delay baselines |
| Chunk Granularity (`dx12-gfx`) | `c1_d2` -> `c4_d2` -> `c16_d2` (`~55–57` batches/s) | `p95`: `18.148` -> `10.336` (`-43.05%`) -> **`4.140`** (`-77.19%`); `120 Hz` miss `43.06% -> 12.45% -> 0.0%` | Confirms DMA-buffer preemption: finer producer batching cuts tail delay strongly |
| Chunk Granularity (`dx12-copy` / `vk-gfx`) | `dx12-copy c1->c16` / `vk-gfx c1->c4` | `dx12-copy p95`: `6.087 -> 0.853` (`-86.0%`); `vk-gfx p95`: `10.291 -> 8.225` (`-20.1%`) | Consistent across DX12 Copy and Vulkan Graphics queues |
| Process & Depth | `inproc_gfx_c4` vs `xproc_gfx_c4_d2`; depth `d1/d2/d4` | `inproc 14.258` vs `xproc 10.336` (`-27.5%`); depth `13.866 / 10.336 / 10.738` | Depth `2` beats depth `1`; cross-process matches real isolation |
| Cross-Queue Isolation | `dx12 COMPUTE` (99% load) -> `DIRECT`; `dx12-gfx c4` -> `COMPUTE` | `p95`: `0.134–0.172 ms` (`miss 0.0%`); `COMPUTE` under `gfx`: `0.191 ms` | DX12 `COMPUTE` vs `DIRECT` isolates cleanly in synthetic tests; Vulkan `vk-async` under `dx12-gfx c4` still saw `8.974 / 11.352 ms p95` |
| Queue Priority | `dx12_compute HIGH` / `vk_gfx_vk_load` / `dx12_direct` / `vk_* under dx12-gfx` | `dx12_compute 0.191->0.176 (+7.7%)`; `vk_gfx_vk 10.675->10.599 (+0.7%)`; under `dx12-gfx c4`: `dx12_direct -16.3%`, `vk_gfx -20.4%`, `vk_async -26.5%` | Elevated queue priority does **not** reliably overcome saturated `dx12-gfx` contention |
| Synthetic Headroom | `duty 100 / 95 / 90 / 80%` under `dx12-gfx c4` + `hybrid_draw` | `p95`: `12.534` / `15.342` / `13.644` / `13.463` (`p99`: `15.86–16.88 ms`) | Coarse producer duty caps alone did not reduce synthetic tail delay under fixed chunking |

In `scripts/queue_lanes.py` (`results/graphics/1797876593926449800`), uncontended/lab lane rankings selected `'dx11': 'shader-one'`, `'main': 'vk-main-one'`, `'async': 'vk-async-one'` (`10.0–10.9 ms p95` vs `16.0–18.5 ms`). All `preempt_report` and `queue_lanes` results remain `installable=False`.

---

## 4. GPU-HTP Bridge & Explicit Slot Ring (`gpu_htp_bridge_lab`)

Tested end-to-end on signed `models/dlss5_presetb_unified` graph `g_384` (`in 5,505,024 B`, `out 688,128 B`, `QAIRT 2.53.0.0`, FastRPC heap `25`, 30 wraparound runs + 6 seeds + `4096 B` trailing canaries + HTP restart recovery, `results/bridge/1797877207608559000`):

| Bridge Edge | Zero-Copy Verified | Remaining Host Copies | QNN Exec p50 / p95 (ms) | GPU Time p50 (ms) | Notes / Error Codes |
| --- | --- | ---: | ---: | ---: | --- |
| `raw` | `false` | `2` | `8.871 / 8.974` | — | `host_copy = 153.3 us`; `0` U16 diffs |
| `ion_1slot` | `false` | `2` | `8.696 / 8.944` | — | `cold_reg = 4.947 ms`; `host_copy = 156.8 us`; `0` diffs |
| `ion_3slot_ring` | `false` | `2` | `8.694 / 8.979` | — | `cold_reg = 11.677 ms`; `delayed_consumer_blocked=true`, `released_slot_reacquired=true`, `wraparound_ok=true`, `0` diffs |
| `ion_shared_buffer_offset` (`QNN_HTP_MEM_SHARED_BUFFER`) | `false` | `2` | `8.748 / 8.977` | — | `supported=true`, `qnn_error=0x0`, `cold_reg = 2.685 ms`, `canary_intact=true`, `0` diffs |
| `qnn_mem_dx12_probe` (`QNN_MEM_TYPE_DX12`) | `false` | `—` | `—` | `—` | `supported=false`, `qnn_error=0x1f41` (unsupported on V81) |
| `virtualalloc_neg` (negative control) | `false` | `—` | `—` | `—` | `rpcmem_to_fd=-1`, `qnn_error=0x1f40` |
| **`vk_gpu_to_htp`** | **`true`** | **`1`** | `8.689 / 8.792` | `0.534` | `vk=0`, `qnn=0x0`, `total=9.232 ms`, `mem_type=1`, `host_coherent=false`, `0` diffs, canary intact |
| **`vk_htp_to_gpu`** | **`true`** | **`1`** | `8.676 / 8.892` | `0.448` | `vk=0`, `qnn=0x0`, `total=9.131 ms`, `0` diffs, canary intact |
| **`vk_bidir`** | **`true`** | **`0`** | `8.657 / 8.957` | — | `total=9.247 ms`, `0` U16 diffs, trailing canaries intact, `htp_restart_ok=true` |

Note: Because `vk_bidir` currently uses Vulkan host-imported (`VK_EXT_external_memory_host`) non-coherent `mem_type=1` over FastRPC ION buffers, **DX12 `D3D12` zero-copy directly to QNN (`QNN_MEM_TYPE_DX12`) is unsupported (`0x1f41`)** on V81; production `DX12 Overlap` capture remains unaffected. The C++ `ExplicitSlotRing<N>` timeout, stale-generation discard, and slow-consumer backpressure state machine is covered by unit tests.

---

## 5. Vulkan Vendor Extensions, Optical Flow & Contended Hybrid Replay (`vulkan_ext_lab`)

Measured on committed build (`df7f404`) at `RUN_DIR=results/vulkan_ext/1797878182198251100` (`results/soc/bab763379358...`):

- **`VK_QCOM_image_processing`**:
  - `box_filter` (`2880x1800 -> 384x224 RGBA16F`): **numerically validated** (`nonfinite=0`, `max_abs_err_ramp=0.000977`, `mean_abs_err_ramp=0.000549`), `0.205 ms p50` / `0.276 ms p95`.
  - `block_match_sad` (`textureBlockMatchSADQCOM` on `640x384 R8_UNORM`, `8x8` blocks): dispatched cleanly (`vk_result=0`, `0.059 ms p50` / `0.060 ms p95`), but **failed numerical shift discrimination (`numerically_validated=false`)** — all 9 candidate shifts clustered at `19.657–19.667` (`matched_shift_max_sad=25.741`) instead of zero at planted shift `(4,-2)`. The [r21 retest](R21_ASYNC_VULKAN.md#qualcomm-motion-search) traced the failure to normalized sampler coordinates in this probe. The corrected 8×8 integer-shift test passes. Live motion qualification remains open.
- **`VK_QCOM_tile_memory_heap`**:
  - Two-pass compute (`stage1 -> stage2` at `8/12/14 MiB`): `0.820 / 0.787 / 0.802 ms p50` vs `device_local` `8 MiB` `1.645 ms p50` (`-50%` to `-52%`), `0.0` full & odd error; `fused_single_pass` was fastest overall at **`0.562 ms p50`** (`0.592 ms p95`).
  - Bidirectional preemption interaction (`tile_memory_preemption_tradeoff=false`): holding `8` or `12 MiB` improved rather than hurt contention behavior (`tile_prod` `1,016–1,023 vs 521 iters/s`; consumer under `dx12-gfx c4`: `gpu_exec 0.813–0.823 vs 1.657 ms`, `service_delay p95 11.999–12.281 vs 15.332 ms`, `p99 13.008–18.304 vs 19.628 ms`).
- **`VK_NV_optical_flow` extended fixtures & contention**:
  - Extended fixtures (`translation_passed=true`): zero/integer/subpixel translations (`0.03–0.11 px` EPE, `0.0` bad), `rotation` (`0.092 px`), `foreground` (`0.190 px`, `bad=3.2%`), `hud_static` (`0.206 px`, `bad=3.3%`), `weak_texture` (`0.378 px`, `bad=9.2%`) in `0.47–0.85 ms` (`cost ~0–3.5`). Note output sign (`ref - tgt = -shift`) and **strict gating rules**: periodic `repeat` (`bad=100%`, `epe=8.00 px`) and `scene_cut` (`bad=99.4%`, `epe=40.37 px`, `cost=6.125`) fail optical flow unless gated out.
  - Contention concurrency: `idle` `3,598.6 exec/s` (`p50 0.254 / p95 0.355 ms`) -> under `dx12-compute c4` `954.1 exec/s` (`p50 1.007 / p95 1.742 ms`) -> under `dx12-gfx c4` `123.5 exec/s` (**`p50 8.587 / p95 16.706 / p99 16.879 ms`**).
- **`vulkan_hybrid_replay` (`2880x1800 RGBA16F` offscreen)**:
  - `odd_crop_verified=true`, `zero_edit_identity_diffs=0`, `nonfinite_count=0`, `scrgb_out_of_range_pixels=2,507,400`.
  - Under `dx12-gfx c4` contention: `vk_high (512)` `gpu_exec 0.452 ms`, `service_delay p95 9.155 ms` vs `vk_medium (256)` `0.450 ms / 12.582 ms` vs `dx12_normal` `0.659 ms / 11.540 ms` (`vk_idle`: `0.398 ms / 0.691 ms`).

---

## 6. Readiness Matrix

| Capability / Component | Code Status | Offscreen Replay Tested | Live Unlocked Test Required | Auto Default Changed? |
| --- | --- | --- | --- | --- |
| `video_caps_probe` + `vulkan_surface_probe` + ICD isolation | Implemented & built | Yes (`8/8` `graphics_lab --auto-vulkan`) | Yes (`--wgc` desktop surface checks) | No |
| `preempt_lab` (chunking, cross-queue, priority, headroom) | Implemented & built | Yes (`36` mirrored arms) | Indirect (`pace_game` validates live impact) | No |
| `queue_lanes` + `soc_scope.py` ranking & hard non-promotion | Implemented & tested | Yes (`8` new unit tests + full `491`-test suite `OK (skipped=15)`) | Yes (live qualification before install) | No (`Auto` untouched) |
| `qnn_ion_shm.hpp` + `gpu_htp_bridge_lab` + `ExplicitSlotRing<N>` | Implemented & built | Yes (`g_384` `0` diffs across `vk_bidir`) | No (`QNN_MEM_TYPE_DX12` unsupported `0x1f41`) | No |
| `vulkan_ext_lab` (`QCOM_ip`, `QCOM_tile_memory_heap`, `NV_optical_flow`, `vk_hybrid_replay`) | Implemented & built | Yes (`box_filter`, `tile_mem`, `flow`, `hybrid` verified; `block_match_sad` subsequently validated on r21 integer fixtures) | Live swapchain WGC/PresentMon if Vulkan interop pursued | No |
| `scheduler_probe.cpp` + `collect_scheduler.py` + `dx12_packets.py` (`pid`/`dwm`) | Implemented & built (`hexen_scheduler.exe`) | Yes (`dx12_packets` unit-tested) | **Yes** (`--elevate` live ETW trace) | No |
| `tune_pipeline.py` `--gpu-sched-lab` / `--graphics-install` / `--graphics-rollback` | Implemented & CLI-tested | Yes | Yes (live qualification -> install) | No |

### Offscreen Verification Gates Passed
- `unittest discover -s tests -v`: **`491` tests, `OK` (`15` live-hardware/optional skips)**
- `scripts.graphics_lab --panel`: `6/6` checks exit `0`
- `scripts.graphics_lab --panel --auto-vulkan --cache`: `7/7` checks exit `0` (`SOC_KEY=86340da8...`)
- `scripts.display_lab --replay`: exit `0` (`passthrough_exact=true`, `rounded_proxy` `0` diffs)
- `scripts.run_universal_overlay --build-only`: exit `0`
- `scripts.tune_pipeline --gpu-sched-lab report`: exit `0` (`10` cached reports, `none installed (default Auto untouched)`)
- `scripts.verify_project_health`: all hygiene, driver/QAIRT dependency, PE32+ calibration, V3.6 equivalence, and local bundle checks PASS

---

## 7. Required Handoff Conclusions

1. **Which graphics and compute preemption boundaries does Windows report, and which interruptions do traces actually demonstrate?**
   - `IDXGIAdapter4::GetDesc3` reports `GraphicsPreemptionGranularity = DMA_BUFFER_BOUNDARY (0)` and `ComputePreemptionGranularity = DMA_BUFFER_BOUNDARY (0)`. Offscreen cross-process traces confirm DMA-buffer preemption behavior under contention: cutting producer `dx12-gfx` batch chunking from `c1` to `c16` (`~55–57` batches/s) dropped consumer `service_delay` `p95` by `-77.19%` (`18.148 -> 4.140 ms`, `120 Hz` miss `43.06% -> 0.0%`), and synthetic DX12 `COMPUTE` vs `DIRECT` concurrency stayed at `0.134–0.191 ms p95` (`miss 0.0%`). However, live elevated kernel ETW `DxgKrnl` GPU-packet preemption confirmation (via `scripts.collect_scheduler --elevate` and `hexen_scheduler.exe`) requires an unlocked UAC session and remains **pending live unlocked capture** (`Auto` `DX12 Overlap` unchanged).

2. **Does any permitted global priority improve game-loaded delivery without starving the producer?**
   - Both D3D12 `HIGH (100)` (`DIRECT`/`COMPUTE`/`COPY`) and Vulkan `VK_QUEUE_GLOBAL_PRIORITY_HIGH (512)` (native ICD; `REALTIME` never requested) succeed with `0` denials, `0` silent ignores, and `0` producer starvation (`producer ratio 1.002–1.013`). Offscreen results are **workload-dependent rather than a universal rescue**: `vulkan_hybrid_replay` `vk_high` improved contended `p95` over `vk_medium` (`9.155` vs `12.582 ms`) and `dx12_normal` (`11.540 ms`), and `dx12_compute HIGH` improved slightly (`0.191 -> 0.176 ms p95`, `+7.7%`), whereas synthetic `dx12_direct`, `vk-gfx`, and `vk-async` `HIGH` under saturated `dx12-gfx c4` did not improve reliably. Live unlocked game delivery under PresentMon remains untested, and elevated priority is permanently blocked from auto-promotion into `Auto`.

3. **Which GPU–HTP transfers share storage safely, and does that reduce visible display delay?**
   - On signed `models/dlss5_presetb_unified` (`g_384`, `QAIRT 2.53.0.0`, FastRPC heap `25`), native DX12 zero-copy via `QnnMem_register(QNN_MEM_TYPE_DX12)` is **unsupported (`0x1f41`)** on V81. Conversely, FastRPC ION + Vulkan `VK_EXT_external_memory_host` (`4096 B` alignment, non-coherent `mem_type=1`) dual-import **shares storage safely** across `vk_gpu_to_htp` (`1` host copy left), `vk_htp_to_gpu` (`1` host copy left), and `vk_bidir` (`0` host copies remaining, `9.247 ms` total p50, `0` U16 diffs across 30 wraparound runs + 6 seeds, `4096 B` trailing canaries intact, HTP restart OK), and `QNN_HTP_MEM_SHARED_BUFFER` offset binding (`0x0`) also passes. This eliminates `~0.15–0.31 ms` of CPU staging copies per effect, which is small compared to GPU graphics contention (`9.15–12.58 ms p95`); whether it reduces visible desktop display delay requires live unlocked WGC/swapchain qualification and cannot be assumed before live testing.

---

## 8. Unlocked desktop verification checklist (`r18` + `r19`)

Run these interactively once the Windows desktop session is unlocked:

### Part A — `r18` Live Generalized Hybrid GPU & HDR/SDR Checks
1. Live WGC + Hybrid DX12/DX11 + Vulkan surface capability smoke:
   ```powershell
   .\.venv\Scripts\python.exe -B -m scripts.graphics_lab --panel --wgc --auto-vulkan --cache
   ```
2. Paired synthetic DX11 game pacing (`1x_448` HDR, `1x_384` SDR, and `2x_320_384` HDR with automatic DX12 and CPU controls):
   ```powershell
   .\.venv\Scripts\python.exe -B -m scripts.pace_dx11 --preset 1x_448 --hdr on --display-events --measure-energy --compositors auto-dx12 cpu --seconds 15 --rounds 2
   .\.venv\Scripts\python.exe -B -m scripts.pace_dx11 --preset 1x_384 --hdr off --display-events --measure-energy --compositors auto-sdr cpu --seconds 15 --rounds 2
   .\.venv\Scripts\python.exe -B -m scripts.pace_dx11 --preset 2x_320_384 --hdr on --display-events --measure-energy --compositors auto-dx12 cpu --seconds 15 --rounds 2
   ```
3. Live overlay interactivity test: run `.\HexEn.ps1` over a game/window, toggle Windows HDR (`Win+Alt+B`), cycle presets (`1x_384`, `1x_448`, `2x_320_384`), verify Split Wipe `1..5` and `ImageTuning` sliders.

### Part B — `r19` Live Game Pacing, Display Scanout & Elevated ETW Stall Attribution
4. Real foreground game pacing + PresentMon + queue traces (`$gamePid` = verified foreground game PID):
   ```powershell
   .\.venv\Scripts\python.exe -B -m scripts.pace_game --pid $gamePid --bundle models/dlss5_presetb_unified --display-events --measure-energy --thermal-samples --rounds 2 --seconds 17 --arms dx12-direct-clock-overlap dx12-direct-clock-adaptive dx12-direct-clock-predict
   ```
5. Live DWM scanout / display latency lab:
   ```powershell
   .\.venv\Scripts\python.exe -B -m scripts.display_lab --seconds 15 --rounds 2 --trace --gpu-time
   ```
6. For a paired synthetic GPU trace use the [r20 fixture command](R20_DISPLAY.md#reproduce). The standalone collector lacks paired fixture roles and work intervals.
7. Inspect integrated SoC lab & companion profile summary:
   ```powershell
   .\HexEn.ps1 --tune-pipeline --gpu-sched-lab report
   ```
