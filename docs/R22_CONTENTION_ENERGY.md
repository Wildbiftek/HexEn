# r22 · Contention Reduction, Zero-Injector Backends, and Snapdragon X2 Energy Study

Optimization and qualification study for HexEn on Snapdragon X2 Elite Extreme (`X2E94100`, Qualcomm Adreno X2-90, Hexagon V81, Windows 11 Build 28000 ARM64), strictly prioritized for **zero-injector configurations** in order:

1. **Priority 1 — DX12 Overlap** (production default)
2. **Priority 2 — Pure Vulkan + `VK_QCOM_*` Vendor Extensions**
3. **Priority 3 — Hybrid DX12-Compute + Vulkan Presentation**

> **Live Desktop Lock Constraint**: All live Mode 8 display-qualified runs were blocked during execution by `Windows Default Lock Screen` (`fg_hwnd=66458`, `title='Windows Default Lock Screen'`, `input_desktop='Default'`). Under the lock screen, `SetForegroundWindow` fails and Windows DWM downgrades composition from Mode 8 (`Hardware Composed: Independent Flip`) to Mode 4 composed flip. **Zero Mode 4 lock-screen runs were treated as Mode 8 benchmarks.** All hardware parity, QCOM extension microbenchmarks, `gpu_pulse` offscreen GPU contention runs, and Returnal sustained replay power runs completed deterministically without desktop composition dependency.

---

## 1. Priority 1 — DX12 Overlap (`dx12_hybrid.hpp` & `coop_alignment.hpp`)

### Implemented Changes
- **DX12 hybrid transport (`native/dx12_hybrid.hpp`)**:
  - `uma_proxy` (`--dx12-uma-proxy`): CPU-readable `CUSTOM WRITE_BACK L0` proxy target (`cpuGrid`) alongside GPU copy path.
  - `grid_ring` (`--dx12-grid-ring`): 3-pair immutable grid ring with two-pass `pack_target` synchronization avoiding single-slot write/read hazards.
  - `host_grid` (`--dx12-host-grid`): CPU `CUSTOM WRITE_BACK L0` + `WriteToSubresource` grid upload path (`COMMON` initial state when `resolve != nullptr`) with 256-byte width alignment guard.
  - `compact_g2_only` (`--vk-dx-compact` / DX12 compact descriptor binding): restricts compact G2 packing.
- **Cooperative alignment & power (`native/coop_alignment.hpp`, `native/universal_hexagon_overlay.cpp`)**:
  - Added lock-free `Alignment::pass2_started(double now)` and `stage2_duration`/`stage2_history` tracking so mid-flight checks estimate remaining Pass 2 wait directly instead of full two-pass latency.
  - Added `double max_cap = 3.8` (`--align-cap-ms`, tested up to `5.0`), widened `local()` (`5..95 ms`) and `budget()` (`6..95 ms`) windows for 24–30 FPS scenarios, and added `Alignment::reset()`.
  - Added `--identity-align-skip`, `--slack-eco`, and opt-in `--pass1-slipstream`.

### Parity (`dx12_replay`)
Verified in `results/graphics/1797953999538910800/dx12_replay.log` (`rc=0`):
- `11on12 direct`, `11on12 isolated render queue`, `11on12 grid ring`, `11on12 host grid` (`host_grid_fallback=0`), and `11on12 uma proxy + grid ring + compute resolve` all passed with `0` changed channels on identical/reused frames and parity across `1x_448 HDR compute + split 1`, `1x_448 HDR compute resolve + split 4`, `1x_448 HDR graphics + split 4`, `1x_384 SDR BGRA8 compute + split 1`, and `2x_320_384 SDR BGRA8 graphics + split 4`.

### Offscreen GPU Contention Benchmark (`hybrid_gpu_bench` + 4-Shader `gpu_pulse`)
Two mirrored rounds (`forward` + `reverse`, `warmup=12`, `iters=110` at `2880x1800`) under concurrent DX11 4-shader `gpu_pulse` contention (`78.8–83.5` pulses/s). All arms achieved `0` identity diffs, `0` readback diff bytes, `100.0%` flow exact match, and `0.0` reconstruct max abs error (`100%` parity):

| Arm (Round 0 / Round 1) | `csProxy` p50 (ms) | `upload` p50 (ms) | `reconstruct` p50 (ms) | `total_gpu` p50 (ms) | `pack_us` p50 | Upload Skip | SoC W | GPU W | Verdict |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---|
| `baseline` | 1.657 / 0.644 | 0.020 / 0.019 | 1.017 / 1.020 | 1.516 / 1.519 | 34.2 / 30.7 | 0.0% | 38.37 / 36.83 | 29.79 / 29.18 | Baseline |
| `dirty_skip` | 10.969 / 1.961 | 0.0008 / 0.0010 | 1.020 / 1.021 | 1.510 / 1.523 | 0.1 / 0.1 | 60.0% | 41.35 / 36.82 | 30.77 / 28.75 | Neutral |
| `dx12_uma_proxy` | **15.393 / 11.191** | 0.0009 / 0.0010 | 1.021 / 1.023 | 1.496 / 1.499 | 0.2 / 0.1 | 60.0% | 41.32 / 39.71 | 30.11 / 30.25 | **REJECT** (`csProxy` contention regression) |
| `dx12_grid_ring` | 2.027 / 7.184 | 0.0002 / 0.0002 | 1.027 / 1.022 | 1.517 / 1.505 | 0.4 / 0.2 | **80.0%** | 41.19 / 38.86 | 30.51 / 29.85 | **KEEP** (Mode-8 pending) |
| `dx12_host_grid` | **0.424 / 0.802** | **0.0002 / 0.0002** | 1.028 / 1.028 | **1.493 / 1.507** | **0.1 / 0.2** | **80.0%** | **38.03 / 37.72** | **29.56 / 28.64** | **STRONGEST** (lowest GPU W & p50 total, `0` fallback) |

> Why `dx12_uma_proxy` regressed: writing `RWStructuredBuffer<uint2> cpuGrid` on a `CUSTOM WRITE_BACK L0` heap during shader execution contended heavily with `gpu_pulse` (`csProxy` p50 jumped to `11.19–15.39 ms` in both rounds vs `0.42–0.80 ms` for `dx12_host_grid`), raising SoC power by ~1.5–3 W. Conversely, `dx12_host_grid` (`WriteToSubresource` into `WRITE_BACK L0` upload textures) eliminated GPU copy uploads (`0.0002 ms` p50 / `0.0004 ms` mean) while raising skip rate from `60%` to `80%`.

### Returnal Sustained Replay Power Study (`results/npu_main/unique.txt`, `--preset 2x_320_384`, 12 s)

| Rate & Arm | Fresh | QNN med (p95) ms | Reused / Aborts | Process CPU % | SoC W | NPU W | CPU W | MEM W | SoC mJ / fresh |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| **24 Hz** `baseline` | 202 | 15.89 (16.56) | 0 / 0 | 28.7% | 9.18 | 1.99 | 4.94 | 0.98 | 546.0 |
| **24 Hz** `--slack-eco` | 202 | 16.14 (16.65) | 0 / 0 | **5.1%** | **8.68** | 1.98 | **4.45** | 0.96 | **516.5 (-5.4%)** |
| **24 Hz** `--pass1-slipstream` | 202 | 15.65 (16.49) | 129 / 30 | 79.6% | 9.05 | 1.70 | 5.15 | 1.01 | 538.6 |
| **24 Hz** `combo` (`slack + slipstream`) | 202 | 15.52 (16.63) | 143 / 101 | 72.7% | **8.63** | **1.68** | 4.72 | 0.96 | **512.9** |
| **60 Hz** `baseline` | 484 | 15.23 (15.52) | 0 / 0 | 71.9% | 16.47 | 4.28 | 9.41 | 1.55 | **409.1** |
| **60 Hz** `--slack-eco` | 471 | 15.23 (15.55) | 0 / 0 | 67.7% | 16.45 | 4.31 | 9.34 | 1.58 | 419.8 |
| **60 Hz** `--pass1-slipstream` | **282** | 15.23 (15.94) | 324 / 72 | 68.0% | 15.83 | 3.60 | 9.49 | 1.52 | **674.7 (REGRESSION)** |
| **60 Hz** `combo` | **351** | 15.18 (15.86) | 324 / 72 | 60.5% | 15.80 | 3.57 | 9.51 | 1.52 | 540.8 |

> Key findings: `--slack-eco` cut 24 Hz process CPU from `28.7%` to `5.1%` (`-23.6 pp`) and saved `-5.4%` SoC power and `mJ/fresh` with zero freshness loss (`202`), while staying cleanly inactive when frame intervals are `<22 ms` (`60 Hz`). Conversely, forced `--pass1-slipstream` on discrete captured `unique.txt` frames triggered `72` cut aborts at `60 Hz` and dropped freshness from `484 -> 282` (`674.7 mJ/fresh`) — **keep `--pass1-slipstream` opt-in / gated, never forced globally**.

---

## 2. Priority 2 — Pure Vulkan & `VK_QCOM_*` Vendor Extensions

### Adreno X2-90 Capability Matrix (`vulkan_surface_probe.json`)
Source: `results/graphics/1797952635399417900/vulkan_surface_probe.json` (`Qualcomm(R) Adreno(TM) X2-90 GPU`, `Vulkan 1.4.351`, `Driver Build: 3777290fe9`, `Compiler Version: E17.52.12.00`):

| Extension / Capability | Native Adreno ICD | Dozen Layer | Key Hardware Limits & Properties |
|---|---|---|---|
| `VK_QCOM_tile_memory_heap` | **Supported (`true`)** | `false` | `heap_index=2`, `type_index=10` (`property_flags=17`), **`15.625 MiB` (`16,384,000 B`)**, `tile_buffer_transfers=true`, `queue_submit_boundary=false` |
| `VK_QCOM_tile_properties` | **Supported (`true`)** | `false` | `2880x1800` RGBA16F: `tile_size=[896, 960, 1]`, `apron_size=[0, 0]`, `origin=[0, 0]` |
| `VK_QCOM_tile_shading` | **Advertised (`true`)** | `false` | All flags `true` except `anisotropic_apron=false`; `max_apron_size=8`, `prefer_non_coherent=true`, `tile_granularity=[16, 16]`, `max_tile_shading_rate=[8, 8]` *(see ICD trap below)* |
| `VK_QCOM_image_processing / 2 / 3` | **Supported (`true`)** | `false` | `texture_box_filter`, `texture_sample_weighted`, `texture_block_match`, `texture_block_match2`, `image_gather_linear` all `true`; `image_gather_extended_modes=false`, `block_match_extended_clamp_to_edge=false` |
| `VK_EXT_global_priority` / `query` | **Supported (`true`)** | `false` | Families `0` (`flags=415`, 4 queues), `1` (`flags=6`, 1 queue), `2` (`flags=8`, 1 queue) all support `LOW/MEDIUM/HIGH`; `vkCreateDevice(HIGH) = VK_SUCCESS` |
| `VK_KHR_push_descriptor` | **Supported (`true`)** | `false` | `max_push_descriptors=32` |
| `VK_QCOM_render_pass_store_ops` / `shader_resolve` / `filter_cubic_weights` / `cooperative_matrix_conversion` / `VK_EXT_host_image_copy` | **Supported (`true`)** | `false` | Verified advertised in native Qualcomm ICD; `glslang.exe` compiles `GL_QCOM_tile_shading` & `GL_QCOM_image_processing*` to SPIR-V cleanly |

### Offscreen `VK_QCOM_*` Microbenchmarks
1. **`VK_QCOM_tile_memory_heap` + `VK_KHR_push_descriptor` (`vk_qcom_bench`, `n=80` at `2880x1800 -> 384x224 -> 24x14 -> 2880x1800`, 691 KiB unified tile slab)**:
   - **Parity**: `tile_memory_proxy_flow_parity_diff_halfs = 0` (byte-exact match between `DEVICE_LOCAL` and `VK_QCOM_tile_memory_heap`).
   - **Idle (`n=80`)**:
     - `DEVICE_LOCAL`: proxy `p50=0.0807 ms`, flow `p50=0.0159 ms`, rec `p50=0.5161 ms`, **total `p50=0.6135 ms`, `p95=0.6334 ms`** (`mean=0.6321 ms`, `max=1.9497 ms`)
     - `QCOM tile_memory_heap`: proxy `p50=0.0784 ms`, flow **`p50=0.0139 ms (-12.7%)`**, rec `p50=0.5085 ms`, **total `p50=0.6015 ms (-2.0%)`, `p95=0.6199 ms (-2.1%)`** (`mean=0.6195 ms`, `max=1.9454 ms`)
   - **Under active DX11 4-shader `gpu_pulse` contention (`n=80`)**:
     - `DEVICE_LOCAL`: proxy `p50=0.0814 ms`, flow `p50=0.0159 ms`, rec `p50=0.5168 ms`, **total `p50=0.6172 ms`, `p95=0.6446 ms`** (`mean=0.6270 ms`, `max=1.2931 ms`)
     - `QCOM tile_memory_heap`: proxy `p50=0.0793 ms`, flow **`p50=0.0140 ms (-11.8%)`**, rec `p50=0.5102 ms`, **total `p50=0.6068 ms (-1.7%)`, `p95=0.6209 ms (-3.7%)`** (`mean=0.6250 ms`, `max=2.0426 ms`)
   - **Why modest (~10–24 us total)**: Adreno's system cache / GMEM already captures much of a 691 KiB intermediate pair on consecutive compute dispatches, though migrating `currentProxy + flow` into `VK_QCOM_tile_memory_heap` eliminates DDR allocation backing and reliably shaves `2.0–3.7%` on `p95` chain latency.
   - **`VK_KHR_push_descriptor`**: `push_descriptor_us p50 = 0.5 us` (contended `0.5 us`) vs `update_descriptor_us p50 = 0.3 us` (idle/contended). Descriptor writes are sub-microsecond and not a scheduling bottleneck.
2. **`VK_QCOM_image_processing2` (`sad.json`)**:
   - Reference measurement in `results/vulkan_ext/1797916643099068800/sad.json` (`640x384`, `72x40` 8x8 blocks, 81 candidates): `textureBlockMatchSADQCOM` achieved `7,800–7,855 searches/s` (`p50=0.119 ms`, `SOC=21.17–22.35 W`, `GPU=10.65–10.84 W`, **`2.69–2.87 mJ/search`**) with `wrong_blocks=0`, versus `1,396–1,411 searches/s` (`p50=0.674 ms`, `SOC=21.57–23.06 W`, `GPU=15.95–16.07 W`, **`15.29–16.51 mJ/search`**) for scalar `texelFetch` (`~5.5x` throughput and `~5.3x` better SoC efficiency).
3. **`VK_QCOM_tile_shading` (`GL_QCOM_tile_shading` `tile_attachmentQCOM` compute limitation)**:
   - Even with `local_size = (16, 16)` matching reported `tile_granularity = [16, 16]` and `VK_ATTACHMENT_LOAD_OP_CLEAR`, calling `vkCmdDispatchTileQCOM` trapped deterministically inside Qualcomm ICD `3777290fe9` during command buffer recording (`ts step: dispatch_tile`) with exception **`0xc0000094` (`STATUS_INTEGER_DIVIDE_BY_ZERO`)**. Marked **NOT VIABLE** on current driver `3777290fe9` (`--vk-tiled` explicit shared-memory compute tiling remains the working alternative).

### Live Pipeline Cross-API Parity & Energy (`async_duel --once --verify --resize`, 14 s, `2880x1800 <-> 1920x1200`, HDR, `2x_320_384`)
Verified in `results/async-vulkan/1797952946642220600/plan.json` and `results/async-vulkan/1797953131102015700/plan.json`:

| Mode | Priority | Frames (Rebuilds) | Output Check Diffs / Max Abs | Proxy Diffs (`samples`) | Fresh (`Fresh/s`) | Fresh Age p95 (ms) | QNN med (ms) | SoC W (`mJ/fresh`) | NPU / GPU W |
|---|---:|---:|---|---:|---:|---:|---:|---:|---:|
| `zero-compute-host-skipsem` | P2 | 1569 (3) | **0** / `0.000977` | **0** (`682.1M`) | 777 (55.20) | 37.06 | 15.52 | 30.18 (546.6) | 3.92 / 2.62 |
| `zero-compute-host-highc` | P2 | 1582 (3) | **0** / `0.000977` | **0** (`686.6M`) | 775 (55.00) | 36.87 | 15.53 | **32.43 (589.7)** | 3.99 / 2.68 |
| `zero-compute-host-p2` | P2 | 1576 (3) | **0** / `0.000977` | **0** (`684.3M`) | 776 (55.09) | 36.95 | 15.50 | 28.96 (525.7) | 4.23 / 2.76 |
| `zero-dx12-uma-host` | P3 | 1557 (3) | **0** / `0.000977` | **0** (`673.7M`) | 772 (54.78) | 37.56 | 15.50 | 28.43 (518.9) | 4.19 / 2.41 |
| `zero-dx12-uma-compact-host` | P3 | 1564 (3) | **0** / `0.000977` | **0** (`678.2M`) | 773 (54.88) | 37.36 | 15.48 | 28.57 (520.6) | 4.18 / 2.41 |
| `zero-dx12-uma-host-wake` | P3 | 1572 (3) | **0** / `0.000977` | **0** (`677.3M`) | 775 (55.05) | 38.31 | 15.51 | **26.74 (485.7)** | **3.88 / 2.24** |

- **`sem_skipped`** (`--vk-skip-ready-sem`): Under uncontended `--verify`, D3D11 rarely retires before host `vkQueueSubmit`, yielding `sem_skipped = 0..1`; real contention benefit awaits live GPU pressure testing.
- **Pure Vulkan `--cooperative-rendering local --identity-align-skip --vk-verify`** (`hexen_async.exe`, 12 s under WGC): `vulkan_frames = 1385` (`lanes = [0, 0, 1385]`), `vulkan_failed = 0`, `vk_differences = 0`, `vk_max_abs = 0.0009765625`, `identity_align_skip = true`, `cooperative = {policy: 5, checks: 137, hits: 132, crossed: 0, latch_ms: 135.02, requested_ms: 205.14}`, `fresh_corrections = 685` (`56.74/s`, `fresh_age_p95_ms = 36.62 ms`).

---

## 3. Priority 3 — Hybrid DX12-Compute + Vulkan (`async_dx_proxy.hpp`)

- All three Hybrid DX12-Compute + Vulkan variants (`zero-dx12-uma-host`, `zero-dx12-uma-compact-host`, `zero-dx12-uma-host-wake`) achieved byte-exact pixel and proxy parity (`0` output diffs across `153` output checks, `0` proxy diffs across `2.03B` samples (`673.7M` + `678.2M` + `677.3M`), and `3` resize rebuilds per run).
- Notably, **`zero-dx12-uma-host-wake`** (`vk_dx_wake = true`, `vk_dx_uma = true`, `vk_host = true`) drew the **lowest power and energy per fresh correction** across all 6 parity runs (`26.74 W` SoC, `485.7 mJ/fresh`, `2.24 W` GPU — `-6.4%` vs non-wake `518.9 mJ/fresh`).

---

## 4. Engineering Decision Matrix (Zero-Injector Ordered)

| Candidate | Priority | Status | Evidence Summary |
|---|---|---|---|
| `--dx12-host-grid` | P1 (DX12) | **PENDING LIVE MODE-8** (`RETAIN FOR LIVE TEST`) | Eliminates GPU upload copy (`0.0002 ms`), `80%` skip rate, lowest contended GPU W (`29.56/28.64 W`) & total p50 (`1.493/1.507 ms`), `host_grid_fallback=0`, `0` parity diffs |
| `--slack-eco` | P1 (DX12) | **RETAIN OPT-IN / CANDIDATE** | `-5.4%` SoC W & `mJ/fresh` + `-23.6 pp` CPU at 24 Hz (`202` fresh); cleanly inactive at 60 Hz |
| `--identity-align-skip` & `Alignment::pass2_started()` | P1 / P2 | **RETAIN / TESTED** | Wired for DX12 & Pure Vulkan (`132/137` hits, `0` diffs); C++ unit tests passing |
| `--dx12-grid-ring` | P1 (DX12) | **KEEP EXPERIMENTAL** | `80%` skip rate & parity exact, slightly higher contended `csProxy` than `--dx12-host-grid` |
| `--dx12-uma-proxy` (compute UAV write) | P1 (DX12) | **REJECT (as default)** | `0` parity diff but severe contended `csProxy` regression (`11.19–15.39 ms` vs `0.42–0.80 ms`) |
| `--pass1-slipstream` (unconditional) | P1 (DX12) | **REJECT (as default)** | Saves NPU W at 24 Hz (`512.9 mJ/f` combo) but `72` cut aborts dropped 60 Hz `unique.txt` freshness `484 -> 282` |
| `--vk-skip-ready-sem` (`skipsem`) | P2 (Vulkan) | **PENDING LIVE MODE-8** | Parity exact (`0` diffs); designed for Windows GPU queue-dispatch delay under game load |
| `--vk-high-compute` (`HIGH` queue priority) | P2 (Vulkan) | **KEEP OPT-IN ONLY** | Adreno accepts `HIGH` (`VK_SUCCESS`), `0` diffs, but raised idle/light SoC power (`32.43 W` / `589.7 mJ/f`) |
| `VK_QCOM_tile_memory_heap` (proxy + flow slab) | P2 (QCOM) | **PROMOTE PROTOTYPE NEXT** | `0` parity diff, `-2.0%` idle / `-3.7%` contended `p95`, `-11.8%..-12.7%` flow time in 691 KiB unified slab |
| `VK_QCOM_tile_shading` (`vkCmdDispatchTileQCOM`) | P2 (QCOM) | **REJECT ON CURRENT ICD** | Deterministic `0xc0000094` (int div-by-zero) in Qualcomm ICD `3777290fe9` |
| `zero-dx12-uma-host-wake` | P3 (Hybrid) | **PENDING LIVE MODE-8** | Parity exact (`0` diffs), lowest SoC energy of the 6 parity runs (`26.74 W`, `485.7 mJ/f`) |

---

## 5. Pending Unlock: Ready-to-Run Mode 8 Live Duels

Once the desktop is unlocked (`Windows Default Lock Screen` cleared, `2880x1800` HDR 120 Hz):

```powershell
# Priority 1: DX12 Overlap cooperative alignment & grid/energy trials (Mode 8 mirrored)
.\.venv\Scripts\python.exe -B -m scripts.coop_game --policies local local-idskip local-host-grid local-slack local-cap5 --plain --seconds 15

# Priority 2 -> Priority 3: Pure Vulkan + Hybrid DX12-Compute under synthetic DX12 contention (Mode 8 mirrored)
.\.venv\Scripts\python.exe -B -m scripts.async_duel --modes dx12 dx12-host-grid zero-compute-host zero-compute-host-skipsem zero-compute-host-highc zero-dx12-uma-host zero-dx12-uma-host-wake --graphics 1 --source-interval 4 --seconds 15
```

---

## 6. Automated Build & Test Verification

- **Release overlay build**: `.\.venv\Scripts\python.exe -B -m scripts.run_universal_overlay --build-only` -> exit `0` (`[build] Done.`).
- **Async Vulkan player build**: `.\.venv\Scripts\python.exe -B -m scripts.async_vulkan --prime` -> exit `0`.
- **Native Graphics & DX12/Vulkan/Cooperative Lab**: `.\.venv\Scripts\python.exe -B -m scripts.graphics_lab --auto-vulkan --wgc` (`results/graphics/1797953999538910800`): **all 8 checks returned `0`** (`video_caps_probe`, `frame_pipeline`, `cooperative`, `starvation_replay`, `dx12_replay` with `host_grid_fallback=0`, `wgc_interop_probe`, `vulkan_surface_probe`, `vulkan_flow_probe`).
- **Python Test Suite**: `.\.venv\Scripts\python.exe -B -m unittest discover -s tests -p "test_*.py"` -> **`Ran 579 tests in 59.613s` — `OK (skipped=15)`** (`0` failures, `0` errors).
