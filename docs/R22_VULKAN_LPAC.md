# HexEn R22 — Vulkan Global LOW Priority & LPAC Scheduling Investigation on Snapdragon X2 Elite Extreme

## Executive Verdict (`Adreno X2-90`, Windows 11 ARM64 Build `28000`)

**Result for this GPU, driver, and OS:**
1. **No LPAC routing or contention-isolation benefit measured.** Although Qualcomm's native Vulkan driver (`Qualcomm(R) Adreno(TM) X2-90 GPU`, Vulkan `1.4.351`, `Driver Build: 3777290fe9, Ifc8f55f84d, 1788759568`, `09/07/2026`, `auto-glymur-llvm_1`, LUID `77423`) advertises and returns `VK_SUCCESS` for `VK_QUEUE_GLOBAL_PRIORITY_LOW` (`128`), `MEDIUM` (`256`), and `HIGH` (`512`) on compute-only Family `1` (`VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT`, `flags=6`, no `GRAPHICS`), `LOW` produces **no statistically distinguishable scheduling change** vs `MEDIUM` (`DEFAULT` or `HIGH`) across synthetic microbenchmarks, `queue_lanes`, `2880x1800` FP16 hybrid replay, or live `--vk-low-compute` (`zero-compute-host-lowc`) capture+reconstruction trials.
2. **Architectural scheduling behavior:** Both `vk-gfx` (Family `0`) and `vk-async` (Family `1`) behave analogously to DX12's **DIRECT (3D)** lane rather than DX12's **COMPUTE** lane under this Windows WDDM/Vulkan stack:
   - Against `DX12 DIRECT`, `vk-async` Family `1` suffers `8.57–10.58 ms` p95 service delay (`14.32–16.46 ms` saturated), matching `DX12 DIRECT -> DX12 DIRECT` (`8.89 ms`) and `DX12 DIRECT -> vk-gfx` (`9.04–10.14 ms`).
   - Against `DX12 COMPUTE`, `vk-async` Family `1` has near-zero contention in both directions (`0.156–0.170 ms` p95 sparse, `0.031–0.204 ms` saturated), matching `DX12 DIRECT <-> DX12 COMPUTE` (`0.158 ms` / `0.199 ms`) and opposite to `DX12 COMPUTE -> DX12 COMPUTE` (`8.47 ms`).
   - Even when `DX12 DIRECT` executes the exact same `matched_cs` compute shader, `vk-async` incurs `8.36–9.05 ms` p95 delay regardless of `LOW`/`MEDIUM` priority.
3. **Autotuner disposition:** `routing_verdict = no_routing_change_detected`; no live promotion (`installable = False`); **retain `DX12 Overlap` as shipping `Auto` default** (`zero-compute-host-lowc` remains available strictly as an opt-in testing arm).
4. **Attribution boundary:** Because this environment ran unelevated without WPT `GPUView.exe`/`wpa.exe`, Kernel DxgKrnl packet/node ETW correlation and `.etl` inspection remain **unresolved (`unresolved_elevation_required`)**; conclusions rest on calibrated GPU timestamps, two-process throughput retention, `queue_lanes`, `vulkan_hybrid_replay`, and live `async_duel` WGC/SoC energy runs.

---

## Baseline Identity & Reproducibility Metadata

- **Git commit:** `1f13b2509c0495a49c60711a1332659ce62e1e32` (+ local R21/R22 changes)
- **System / Platform:** `Snapdragon(R) X2 Elite Extreme - X2E94100 - Qualcomm Oryon(TM) CPU`, Windows 11 ARM64 build `28000`, `120 Hz`, `AC=1`, `saver=0`
- **Native Vulkan ICD:** `Qualcomm(R) Adreno(TM) X2-90 GPU`, `vendor_id=0x5143` (`20803`), `device_id=909329968`, `driver_id=8`, `driver_version=2151157760`, `api_decoded=1.4.351`, `luid=77423` (`luid_matches_dxgi=true`)
- **Rejected translation adapters:**
  - `Microsoft Direct3D12 (Qualcomm(R) Adreno(TM) X2-90 GPU)` (`Dozen` / Mesa `26.3.0-devel`, `icd_kind=translation_layer`, `luid=77423`, rejected despite matching LUID)
  - `Microsoft Direct3D12 (Microsoft Basic Render Driver)` (`Dozen`, `luid=78172`, rejected)
- **Artifacts referenced:**
  - Queue/priority probe: `results/graphics/1797954572670881600/vulkan_surface_probe.json`
  - Full 281-arm LPAC study: `results/scheduling/lpac_1797955704722487600/` (`lpac_study.json`, `interference_matrix.json`, `comparison.md`, `manifest.json`)
  - Queue lanes priority study: `results/graphics/1797956572291237400/comparison.json`
  - Trace & calibration cohort: `results/scheduling/lpac_1797956755890261800/trace/trace_summary.json`
  - Live Vulkan `--vk-low-compute` parity: `results/async-vulkan/1797956970458000800/`
  - Live mirrored `async_duel`: `results/async-vulkan/1797957049226535900/`
  - Graphics lab 8/8 suite: `results/graphics/1797957274032360100/`

---

## 1. Auditable Queue Family & Global Priority Selection

Verified via `native/vk_priority_audit.hpp` in `results/graphics/1797954572670881600/vulkan_surface_probe.json` and per-arm `vk_audit` records:

| Family | Flags (Raw / Names) | Queues | Exact `COMPUTE \| TRANSFER` (no `GRAPHICS`) | Timestamp Bits | Advertised Priorities | Creation (`DEFAULT / LOW / MED / HIGH`, `local_p=0.5`) |
|---|---|---:|---|---:|---|---|
| `0` | `415` (`GRAPHICS \| COMPUTE \| TRANSFER \| SPARSE \| PROTECTED`) | `4` | `false` | `48` | `LOW (128)`, `MEDIUM (256)`, `HIGH (512)` | All `VK_SUCCESS` (`implicit_default` / `core_1_4`) |
| `1` | `6` (`COMPUTE \| TRANSFER`) | `1` | **`true`** (`lpac_candidate_family`) | `48` | `LOW (128)`, `MEDIUM (256)`, `HIGH (512)` | All `VK_SUCCESS` (`implicit_default` / `core_1_4`) |
| `2` | `8` (`SPARSE_BINDING`) | `1` | `false` | `48` | `LOW (128)`, `MEDIUM (256)`, `HIGH (512)` | Queryable; non-compute |

- `VK_KHR_global_priority` / Vulkan `1.4` `globalPriorityQuery` is `true`; `pQueuePriorities` remained fixed at `0.5f`; `REALTIME` is prohibited and rejected by `parse_global_priority`. No silent fallback occurred in any arm (`priority_denied=false`, `priority_silent_ignore=false`).

---

## 2. r19 Control Reproduction & Idle / A/A Baselines

- **r19 reproduction (`dx12-gfx` 4-chunk, depth-2 load vs `marker` probe, 2 mirrored rounds):**
  - `r19_dx12_compute_normal_marker`: `p50 = 0.0768 ms`, **`p95 = 0.1574 ms`**, `p99 = 0.2225 ms` (reproduces historical `~0.19 ms` reference).
  - `r19_vk_async_medium_marker`: `p50 = 3.7009 ms`, **`p95 = 8.2658 ms`**, `p99 = 11.5272 ms` (reproduces historical `~9–11 ms` reference).
- **A/A repeatability control (`dx12-gfx gfx_draw -> vk-async medium small_compute`, 2 mirrored rounds):**
  - Arm A: `p95 = 10.4208 ms`; Arm B: `p95 = 10.1442 ms` -> **A/A band = `2.65%`**.
- **Uncontended idle baselines (`small_compute` 256x256 RGBA8 iters=16 preflight-verified):**
  - `dx12-gfx`: `p50 = 0.4055 ms`, `p95 = 0.6821 ms`, `63.85 probes/s` (saturated: `0.0267 ms` p95, `10,310.26 probes/s`).
  - `dx12-compute`: `p50 = 0.3606 ms`, `p95 = 0.5180 ms`, `65.79 probes/s` (saturated: `0.0368 ms` p95, `7,344.37 probes/s`).
  - `vk-async` (`default/low/med/high`): `p50 = 0.3562–0.3885 ms`, `p95 = 0.4638–0.5675 ms`, `63.30–65.31 probes/s` (saturated `low/med`: `0.0294` / `0.0273 ms` p95, `12,283` / `13,075 probes/s`).
  - `vk-gfx` (`default/low/med/high`): `p50 = 0.3541–0.3934 ms`, `p95 = 0.4689–0.6796 ms`, `62.35–64.79 probes/s`.
  - Idle producer rates (`4 chunks`, `depth=2`): `dx12-gfx gfx_draw = 56.29 batches/s`, `dx12-gfx matched_cs = 54.38`, `dx12-compute matched_cs = 58.05`, `vk-async matched_cs = 53.31–55.82`, `vk-gfx matched_cs = 53.11–57.70`, `dx12-gfx bandwidth = 199.44`, `vk-async bandwidth = 194.81–195.16`, `dx12-copy copy = 295.38 batches/s`.

---

## 3. Reciprocal Interference & DX12 Engine Topology (`small_compute` / `matched_cs` / `gfx_draw`)

### 6-Round, 2-Session Confirmation (`LOW` vs `MEDIUM`, `results/scheduling/lpac_1797955704722487600`)

| Pair (Load -> Probe) | MED p95 (ms) | LOW p95 (ms) | Diff (ms) | Red (%) | Per-Round Reductions (%) | 95% CI Diff (ms) | Cons / Prod Ratio vs Ctrl | Prod Idle Ret (%) | SoC W (MED / LOW) | Verdict |
|---|---:|---:|---:|---:|---|---|---|---:|---:|---|
| `crit_gfx_to_async` (`dx12-gfx -> vk-async`) | `10.5794` | `10.2693` | `-0.3101` | `+2.93` | `-32.58, 32.03, -41.29, 40.42, 27.16, -48.95` | `[-5.19, +4.28]` | `1.033 / 0.999` | `98.80%` | `37.56 / 37.87` | `rejected` |
| `crit_async_to_gfx` (`vk-async -> dx12-gfx`) | `8.5658` | `10.0089` | `+1.4431` | `-16.85` | `-21.31, -19.12, 2.37, -2.22, 7.22, -15.65` | `[-0.44, +1.90]` | `0.993 / 1.009` | `101.92%` | `38.89 / 39.87` | `rejected` |
| `crit_cs_to_async` (`dx12-compute -> vk-async`) | `0.1562` | `0.1643` | `+0.0081` | `-5.19` | `-127.44, -5.55, -16.70, -2.01, 12.52, 38.99` | `[-0.083, +0.118]` | `1.023 / 1.000` | `98.46%` | `34.14 / 39.80` | `rejected` |
| `crit_async_to_cs` (`vk-async -> dx12-compute`) | `0.1700` | `0.1694` | `-0.0006` | `+0.35` | `16.74, -5.49, -14.12, 4.20, 2.45, -6.01` | `[-0.019, +0.019]` | `1.012 / 0.998` | `102.88%` | `39.48 / 40.03` | `rejected` |
| `ctrl_gfx_to_vkgfx` (`dx12-gfx -> vk-gfx`) | `10.1419` | `9.0381` | `-1.1038` | `+10.88` | `25.74, -5.25, 27.06, -38.78, -6.44, 4.71` | `[-3.10, +2.67]` | `0.992 / 0.993` | `98.84%` | `36.24 / 43.13` | `rejected` |

*(Note: Sparse periodic consumers sleep `8–22 ms` between probes, so shared graphics wait lowers `completed_probes_per_s` similarly in both `MEDIUM` and `LOW` — `78%` vs idle — while `Cons Ratio vs Ctrl` = `0.993–1.033` confirms neither workload starved relative to `MEDIUM`.)*

### Priority, Cross-Engine, Workload, Saturated, and Chunk/Depth Controls

- **DX12 engine topology controls (sparse `small_compute`):**
  - `scr_dx12_gfx_to_gfx`: `p95 = 8.8902 ms` (`p99 = 11.3630 ms`, prod ret `98.69%`)
  - `scr_dx12_gfx_to_cs`: `p95 = 0.1583 ms` (`p99 = 0.3058 ms`, prod ret `99.80%`)
  - `scr_dx12_cs_to_gfx`: `p95 = 0.1985 ms` (`p99 = 0.6934 ms`, prod ret `98.35%`)
  - `scr_dx12_cs_to_cs`: `p95 = 8.4743 ms` (`p99 = 11.5107 ms`, prod ret `97.92%`)
- **Identical compute shader on `DX12 DIRECT` (`scr_dx12_gfxcs_to_async`):** `LOW = 8.3646 ms`, `MEDIUM = 9.0472 ms` (2-round exploratory CI `[-2.26, +0.90] ms`). Contention tracks the **WDDM graphics/direct engine**, not compute-vs-graphics shader type.
- **Full `DEFAULT / LOW / MEDIUM / HIGH` screening (`vk-async` vs `vk-gfx`):**
  - `scr_gfx_to_async`: `DEF = 8.91 ms`, `LOW = 10.98 ms`, `MED = 10.61 ms`, `HIGH = 10.01 ms`.
  - `scr_async_to_gfx`: `DEF = 8.24 ms`, `LOW = 11.26 ms`, `MED = 11.48 ms`, `HIGH = 13.52 ms`.
  - `scr_cs_to_async`: `DEF = 0.257 ms`, `LOW = 0.260 ms`, `MED = 0.215 ms`, `HIGH = 0.149 ms`.
  - `scr_async_to_cs`: `DEF = 0.157 ms`, `LOW = 0.195 ms`, `MED = 0.193 ms`, `HIGH = 0.153 ms`.
  - `scr_vkgfx_to_async`: `LOW = 8.35 ms`, `MED = 9.08 ms`; `scr_async_to_vkgfx`: `LOW = 10.44 ms`, `MED = 10.71 ms`.
- **Bandwidth (`2048x2048` read+write) & Copy (`2048x2048`):**
  - `bw_gfx_to_async`: `LOW = 3.84 ms`, `MED = 4.09 ms`; `bw_async_to_gfx`: `LOW = 4.08 ms`, `MED = 3.97 ms`.
  - `copy_gfx_to_async`: `LOW = 2.70 ms`, `MED = 2.74 ms`; `copy_dx12copy_to_async`: `LOW = 2.89 ms`, `MED = 2.75 ms`.
- **Saturated two-sided throughput (`--saturated`):**
  - `sat_gfx_to_async`: `LOW = 16.4613 ms` (`162.19 probes/s`, prod `54.99 b/s` = `97.69%`), `MED = 16.4562 ms` (`150.85 probes/s`, prod `55.61 b/s` = `98.80%`).
  - `sat_async_to_gfx`: `LOW = 14.3153 ms` (`181.81 probes/s`, prod `53.92 b/s` = `100.38%`), `MED = 14.4607 ms` (`168.33 probes/s`, prod `54.13 b/s` = `101.53%`).
  - `sat_cs_to_async`: `LOW = 0.0311 ms` (`10,568.0 probes/s`), `MED = 0.0325 ms` (`10,447.5 probes/s`).
  - `sat_async_to_cs`: `LOW = 0.2037 ms` (`567.6 probes/s`), `MED = 0.2000 ms` (`596.1 probes/s`).
- **Chunk / depth sweep (`gfx_to_async` / `async_to_gfx`, `LOW` vs `MED`):**
  - `(c=1, d=1)`: `15.53 vs 16.21 ms` / `15.78 vs 12.86 ms`.
  - `(c=4, d=1)`: `9.36 vs 14.47 ms` (2-round CI `[-45.22, +35.01] ms`) / `7.98 vs 13.84 ms`.
  - `(c=4, d=2)`: `11.59 vs 11.00 ms` / `12.14 vs 9.33 ms`.
  - `(c=16, d=2)`: `4.29 vs 4.12 ms` / `4.14 vs 4.10 ms`.
  *(Chunk splitting and in-flight depth dominate queueing latency by `~3–4x`, whereas `LOW` vs `MEDIUM` never leaves noise.)*
- **`queue_lanes --auto-vulkan --lpac-priorities` (`results/graphics/1797956572291237400/comparison.json`):**
  All 8 `vk-main` and `vk-async` arms (`default`, `low`, `med`, `high`) cluster within noise at `9.86–10.16 ms` p95 across `direct`, `compute`, and `copy` (`83.51–86.13 dispatches/s`), vs `DX11 shader-one = 10.85–10.92 ms` (`78.16 dispatches/s`).

---

## 4. Real HexEn Workload Results

### A. Offscreen `2880x1800` FP16 Proxy + scRGB Reconstruction (`vulkan_hybrid_replay.exe`)

All replay arms verified `zero_edit_identity_diffs = 0`, `nonfinite_count = 0`, `odd_crop_verified = true`, `scrgb_out_of_range_pixels > 0`:

- **Idle (`proxy` ~`0.50–0.63 ms` p95; `both` ~`0.50–1.22 ms` p95; `dx12 hybrid_draw = 0.60 ms` p95).**
- **Under `dx12-gfx (gfx_draw)` load (`c=4, d=2`):**
  - `rep_gfx_both_async_default`: `12.12 ms` p95 (`38.42 W`)
  - `rep_gfx_both_async_low`: `12.68 ms` p95 (`37.44 W`)
  - `rep_gfx_both_async_medium`: `11.11 ms` p95 (`41.32 W`)
  - `rep_gfx_both_async_high`: `11.42 ms` p95 (`38.37 W`)
  - `rep_gfx_both_gfx_low / medium`: `8.61 ms` (`39.70 W`) / `9.30 ms` (`37.76 W`) (2-round CI `[-3.57, +2.19] ms`)
  - `rep_gfx_proxy_async_low / medium`: `10.20 ms` / `10.56 ms` (p50 GPU exec `0.154 ms`)
  - `rep_gfx_dx12_hybrid`: `13.83 ms` p95 (`39.68 W`, p50 GPU exec `0.660 ms`)
- **Under `dx12-compute (matched_cs)` load (`c=4, d=2`):**
  - `rep_cs_both_async_{default,low,medium,high}`: `0.168 / 0.178 / 0.269 / 0.290 ms` p95 (`36.3–40.8 W`).
  - `rep_cs_dx12_hybrid`: `0.122 ms` p95 (`38.22 W`).

### B. Live Vulkan Player Path (`hexen_async.exe --vk-low-compute` / `zero-compute-host-lowc`)

- **Parity & resize verification (`results/async-vulkan/1797956970458000800`, 14 s):**
  - `zero-compute-host-lowc` (`VK_QUEUE_GLOBAL_PRIORITY_LOW` on `q[1]` Family `1`, `computePrio=0.5f`): `output check 51 12129056 0 0.0009765625` (`0` diffs beyond 1 LSB), `proxy check 1548 684785664 0 0.0`, `1575` frames, `0` drops, `0` timeouts, `54.94 FPS`, `36.98 W` SoC.
- **Mirrored live contention comparison (`--graphics 1 --source-interval 4 --seconds 12`, `results/async-vulkan/1797957049226535900`):**

| Mode (Round 0 / Round 1) | Fresh/s | Source FPS | SoC Power (W) | Energy / Timed (mJ) | Correction Age p50 / p95 / p99 (ms) |
|---|---:|---:|---:|---:|---|
| `dx12` (Overlap default) | `22.15 / 23.44` | `59.80 / 59.81` | `40.45 / 40.43` | `2305.0 / 2183.6` | `96.4 / 105.0 / 119.0` \| `82.2 / 103.1 / 122.7` |
| `zero-compute-host` (`MEDIUM`) | `23.80 / 24.65` | `56.94 / 56.66` | `41.24 / 41.27` | `2200.6 / 2077.5` | `85.3 / 104.6 / 121.7` \| `83.0 / 104.4 / 121.3` |
| `zero-compute-host-lowc` (`LOW`) | `24.55 / 24.64` | `57.57 / 58.59` | `41.20 / 41.39` | `2136.2 / 2082.8` | `83.9 / 105.6 / 122.0` \| `81.8 / 103.6 / 123.4` |
| `zero-compute-host-highc` (`HIGH`) | `23.14 / 23.99` | `57.07 / 57.46` | `41.29 / 40.88` | `2229.1 / 2160.9` | `83.2 / 104.1 / 119.5` \| `83.0 / 104.2 / 119.5` |

Under live `--graphics 1` contention, `zero-compute-host-lowc` matches `zero-compute-host` and `zero-compute-host-highc` within run-to-run noise (`~103.6–105.6 ms` p95 correction age, `~41.2–41.4 W`, `~57.6–58.6 FPS` vs `59.8 FPS` for `dx12`), confirming **no live LPAC advantage**.

---

## 5. ETW / GPUView Trace Cohort & Separation of Facts vs Hypotheses

- **Measured facts:** `results/scheduling/lpac_1797956755890261800/trace/trace_summary.json` captured untraced controls alongside full QPC+GPU CSVs (`submit_qpc`, `submit_after_qpc`, `gpu_start_qpc`, `gpu_end_qpc`, `fence_wake_qpc`, calibrated `VK_TIME_DOMAIN_DEVICE_KHR` + QPC). Calibrated timestamp `max_deviation` p95 was `24–33 ns`, QPC-to-GPU clock drift was `< 2 us` across runs, and CSV logging overhead fell well inside normal run jitter (`-7.0` to `+2.0 ms` against `gfx`, `-0.001` to `+0.084 ms` against `compute`).
- **Blocked / unresolved:** Kernel `DxgKrnl` ETW and `wpr.exe -start GPU` did not execute because `is_elevated() == False` (`elevation_required`), and `GPUView.exe` / `wpa.exe` are not installed on `PATH`. Thus WDDM node ordinal, DMA packet preemption counts, and hardware queue IDs remain **`unresolved_elevation_required`**.
- **Hypothesis (unconfirmed by ETW):** Because Qualcomm's native Vulkan Family `1` shows exact reciprocity parity with `DX12 DIRECT` (slow against `DX12 DIRECT`, sub-`0.3 ms` against `DX12 COMPUTE`) regardless of `DEFAULT`/`LOW`/`MEDIUM`/`HIGH`, Windows' Qualcomm WDDM user/kernel submission path likely maps both Vulkan families onto the 3D/DIRECT WDDM context node rather than an async-compute/LPAC WDDM node — pending elevated GPUView verification.

---

## 6. Autotuner Decision & Promotion Safety

- **SoC cache keys:** `27ace4c3fa7da3ed9bb68f65eec0ab6616faf0f23e9c6f0be3cc3243afa0001f` (`untraced`, 281 arms) and `ffc0526ae357f5b0fd7a4f2a87fc29a0c04e3017e98512d72e29cc840ac25c6c` (`trace` cohort), kept strictly distinct from each other and from installed `Auto` profiles.
- **Shortlist & disposition:** `routing_verdict = no_routing_change_detected`; all 6-round confirmation pairs rejected (`95% CI` spans 0); 4 exploratory 2-round entries (`cd_c4_d1_gfx_to_async_low`, `scr_dx12_gfxcs_to_async_low`, and 2 graphics-family `rep_gfx_both_gfx_low` replay rows) passed the 2-round mechanical screen with huge uncertainty intervals (`[-45.2, +35.0] ms` / `[-2.26, +0.90] ms` / `[-3.57, +2.19] ms`) that vanished in 6-round confirmation. `installable = False` everywhere; shipping `Auto` (`DX12 Overlap`) stays unchanged.

---

## 7. Changed Files, Verification & Copyable Reproduction Commands

### Files Added / Modified
- `native/vk_priority_audit.hpp`, `native/vulkan_surface_probe.cpp`, `native/vulkan_hybrid_replay.cpp`, `native/scheduler_probe.cpp`, `native/async_vulkan.hpp`, `native/async_vulkan.cpp`, `native/universal_hexagon_overlay.cpp`
- `tests/lpac_matched_cs.comp`, `tests/lpac_bw_cs.comp`, `tests/lpac_gfx.vert`, `tests/lpac_gfx.frag`, `tests/vulkan_producer.cpp`, `tests/preempt_producer.cpp`, `tests/preempt_consumer.cpp`, `tests/test_lpac_scheduling.py`
- `scripts/vulkan_producer.py`, `scripts/queue_lanes.py`, `scripts/collect_scheduler.py`, `scripts/dx12_packets.py`, `scripts/preempt_lab.py`, `scripts/soc_scope.py`, `scripts/tune_pipeline.py`, `scripts/async_schedules.py`, `scripts/build_portable_dist.py`
- `docs/R22_CONTENTION_ENERGY.md`, `docs/R22_VULKAN_LPAC.md`

### Copyable Reproduction & Elevated ETW / GPUView Commands (PowerShell)

```powershell
# 1. Dry-run & matrix manifest
.\.venv\Scripts\python.exe -B -m scripts.tune_pipeline --gpu-sched-lab lpac --lpac-mode dry-run

# 2. Full 281-arm LPAC campaign (+ --lpac-mode resume --lpac-dir <dir> if resumed)
.\.venv\Scripts\python.exe -B -m scripts.tune_pipeline --gpu-sched-lab lpac --lpac-mode full

# 3. Queue-lanes LPAC priority sweep and SoC cache summary
.\.venv\Scripts\python.exe -B -m scripts.queue_lanes --auto-vulkan --lpac-priorities
.\.venv\Scripts\python.exe -B -m scripts.tune_pipeline --gpu-sched-lab report

# 4. Elevated ETW DxgKrnl + WPR GPUView ETL trace capture (run in elevated PowerShell)
Start-Process powershell -Verb RunAs -ArgumentList "-NoProfile -ExecutionPolicy Bypass -Command Set-Location '$PWD'; .\.venv\Scripts\python.exe -B -m scripts.tune_pipeline --gpu-sched-lab lpac --lpac-mode trace"

# 5. Manual WPR GPUView ETL capture & inspection (if WPT/GPUView is installed)
wpr.exe -start GPU -filemode -instancename HexEnLPAC
.\.venv\Scripts\python.exe -B -m scripts.preempt_lab --auto-vulkan --lpac trace --seconds 2.0
wpr.exe -stop "$PWD\results\scheduler\lpac_gpuview.etl" -instancename HexEnLPAC
# Inspect Context & Hardware Queue lanes by PID/NodeOrdinal in GPUView:
GPUView.exe "$PWD\results\scheduler\lpac_gpuview.etl"
```
