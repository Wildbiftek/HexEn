# HexEn r40 · Contact Patch — Validation Report, 8×8 Flow Field & Two-Game Live Findings

- **Branch:** `vk-r40` (base: `origin/main` `e56e782`, tag `portable-20261231-r39`)
- **Final Native Commit:** `39ffa75` (10 native/harness/doc commits ahead of `e56e782`, `dirty=False`; plus `994e2ae` test-only stabilization in `tests/vk_dx12_async_late_check.cpp` touching zero native/shader code)
- **Hardware & OS:** Snapdragon X2 Elite Extreme (`X2E-94-100`, Oryon Gen 3 ARM64), Adreno X2-90 (`32.0.187.1`, Vulkan `1.4.351`), Hexagon V81 (`30.0.230.10000`, QAIRT `2.53.0.261127`), Windows 11 ARM64, `2880×1800` 120 Hz HDR, unlocked on AC, PresentMon display confirmation active.
- **Sanitized committed benchmark artifacts (`0` personal paths, `0` window titles, `0` raw captures):**
  - [docs/benchmarks/r40_clair_summary.json](benchmarks/r40_clair_summary.json) (`112/112` live AC arms `VALID`, `0` faults, `0` backoffs across `4674d74`, `d8232c3`, and frozen `39ffa75`)
  - [docs/benchmarks/r40_kcd2_summary.json](benchmarks/r40_kcd2_summary.json) (`88/88` live AC arms `VALID`, `0` faults, `0` backoffs across `1b9a90b` and frozen `39ffa75`, plus Step 6 `1×` Foveation crop metrics)
- **Shipping r40 defaults (every new default keeps a `--no-*` CLI opt-out):**
  - `Auto → DX12 Overlap`, `1x_640` preset
  - **NEW default ON (Vulkan & DX12):** `8×8` step-guided flow field with still-safe accept & short-chain guard (`--vk-flow-8x8` / `--dx12-flow-8x8`; opt-out `--no-vk-flow-8x8` / `--no-dx12-flow-8x8`, or `--no-flow-step-guided`)
  - **Kept defaults (verified & approved):** `--vk-present-mode fifo_wait2`, `--vk-draw-pace off` (opt-in `fence|late_depth1|both`), `--vk-dx12-async-wait 6` (opt-in `auto`), Foveated NR **OFF** by default (opt-in `--foveate step|640+` or HUD toggle), `--vk-dx12-input auto` and `--foveate-area` ON (X1 included), `--dx12-foveate-area` ON, time-scaled steps OFF.

---

## 1. Atomic Commit Map (`vk-r40`, base `e56e782`)

| Step | Commit | Summary & Verdict |
|---|---|---|
| Step 1 | `717aa7a` | Added `tests/flow_shader_cpu_ref.hpp` + `r38_gpu_inline` / `r39_gpu_guided` modes in `tests/motion_replay.cpp`; verified **8,792/8,792 (`100.00%`)** bit-exact Adreno SPIR-V parity on `640×360` & `384×224`. **PASS.** |
| Step 2 | `569ed34` | Still-safe guided accept (`subHasZero` 4-subtile veto on `16×16` + `stepDelta==(0,0)` veto + `0.77*initial` / `0.020` margin, `1.15` cap) mirrored in `native/vk_apex_flow.comp` and DX12 `csFlowCatchup` (`native/hybrid_shader.hpp`), plus unclipped `catchup_steps` short-chain guard (`native/live_hybrid.hpp`, `vulkan_apex.cpp`, `dx12_hybrid.hpp`). **PASS** (live KCD II `BadStl` flat `0.365→0.360%`; Clair `16×16` cut `0.425→0.190%` [`+0.098 pp` vs r38], fully closed by Step 3 `8×8` to **`0.085–0.095%`**). |
| Step 3 (VK) | `b4ec5f9` | Added Vulkan `8×8` guided flow field (`vkApexFlowCatchup8x8`, `3 px` spacing, 1:1 `stepTiles0`, reconstruct bit-2 `0x4` shift, GMEM sizing, readback, `MotionMatchEval` auto-stride): **24,720/24,720 (`100.00%`)** bit-exact Adreno SPIR-V parity, GPU `0.078–0.102 ms` at `640×360` (`<= 0.158 ms` budget). **PASS.** |
| Step 5 | `8d2a685` | Added opt-in `AdaptiveDx12Wait` (`--vk-dx12-async-wait auto|<0..40>`) + unit tests. Initial KCD II test flapped at `7–8 ms` (`−0.78 FPS`). **REJECTED AS DEFAULT** (kept opt-in). |
| Step 8 (r39 docs) | `1085d7d` | Applied all 4 r39 documentation corrections in `docs/R39_RELEASE.md`, `docs/R39_VALIDATION_AND_FINDINGS.md`, and `docs/CHANGELOG.md`. **PASS.** |
| Harness | `1b9a90b` | Enforced `0.10 pp` `mme_bad_still_pct` gate in `scripts/bench_stats.py` and extracted `vk_flow_8x8`, `vk_dx12_adaptive_wait_*`, `effective_queue_depth`, and `mme_by_age` in `scripts/bench_r32_live_ac.py`. **PASS.** |
| Step 5 (damp) | `9fd275f` | Damped `AdaptiveDx12Wait` (`max 6 ms`, `margin 0.55 ms`, `3000 ms` decay, debounced late rise). Live Clair Obscur (`4674d74`) still gave `0.65%` late draws (`> 0.5%` bar) and `+1.67 ms` `gap99` vs fixed `6 ms` (`0.07%` late). **REJECTED AS DEFAULT** (fixed `6 ms` retained; `auto` kept opt-in). |
| Step 4a | `4674d74` | Added per-frame `capture → submit → GPU start → GPU end → on screen` QPC-joined stage split + `effective_queue_depth` + `pace_wait_placement` for both Vulkan and DX12 (`--dx12-draw-timers`), `18/18` `tests.test_display_confirm` PASS. **PASS.** |
| Step 4b | `d8232c3` | Added opt-in `DrawLateDepth1Policy` & `--vk-draw-pace off|fence|late_depth1|both`. All 4 Step 4b pacing candidates (`fifo_wait1`, `fence`, `late_depth1`, `both`) **FAILED** live Clair Obscur (`fresh/s −0.86 to −4.07`, `gap95 +10.1 to +28.7 ms`, `cAge95 +6.1 to +20.5 ms`). **REJECTED AS DEFAULT** (`fifo_wait2` + `--vk-draw-pace off` retained). |
| Step 3 (DX12 + Flip) | **`39ffa75`** | **Frozen native commit:** Ported `8×8` flow field to DX12 (`native/hybrid_shader.hpp` `regional & 256`, `dx12_hybrid.hpp`) and set `8×8` **DEFAULT ON** for both Vulkan & DX12 (`--no-vk-flow-8x8` / `--no-dx12-flow-8x8`). **PASS.** |
| Step 0a/8 (test) | `994e2ae` | Test-only fix in `tests/vk_dx12_async_late_check.cpp` (zero native/shader changes): 30-frame Adreno DVFS warmup + `28 ms` cadence matching in Step 5a, plus out-of-loop `delivAt` vector & `f<2` FIFO fill pacing in Step 2 Case 2. Verified **8/8** idle-GPU hardware suite + **3/3** consecutive passes. **PASS.** |

---

## 2. Step 1–3 Offline Replay on 6 Real Clips (`orbit`, `sweep`, `var_speed` × 2 Games)

Measured with the bit-exact CPU reference (`tests/flow_shader_cpu_ref.hpp`, `100.00%` Adreno SPIR-V parity) on both the **aligned** scoring grid (`Aln`) and an **offset** scoring grid (`Off`, preventing grid-alignment flattery):

| Variant | KCD II Aln (`All / Mov / Stl %`) | KCD II Off (`All / Mov / Stl %`) | Clair Aln (`All / Mov / Stl %`) | Clair Off (`All / Mov / Stl %`) | Notes |
|---|---:|---:|---:|---:|---|
| `16_r38` (unguided `16×16`) | `23.72 / 27.27 / 1.280` | `19.75 / 22.64 / 1.016` | `28.93 / 34.23 / 0.193` | `27.02 / 31.91 / 0.071` | r38 baseline |
| `16_r39` (r39 guided `16×16`) | `9.55 / 10.88 / 1.200` | `8.29 / 9.42 / 0.986` | `14.96 / 17.61 / 0.581` | `13.11 / 15.42 / 0.360` | Clair `Stl` regressed `3×` (`0.193→0.581%`) |
| `16_sub0_sd0_r77` (**Step 2 `16×16`**) | `10.04 / 11.45 / 1.095` | `8.65 / 9.85 / 0.879` | `15.53 / 18.34 / 0.363` | `13.63 / 16.07 / 0.199` | Cuts Clair `Stl −38% / −45%`, trades only `+0.57–0.73 pp` mov |
| `8_r39` (`8×8` old accept) | `7.62 / 8.70 / 0.789` | `6.60 / 7.53 / 0.589` | `12.01 / 14.18 / 0.278` | `10.18 / 12.01 / 0.136` | Strong gain on BOTH aligned and offset grids |
| **`8_sd0_r77_c115` (Step 3 shipped `8×8`)** | **`7.87 / 8.99 / 0.795`** | **`6.78 / 7.73 / 0.609`** | **`12.34 / 14.57 / 0.231`** | **`10.40 / 12.27 / 0.110`** | **Beats `16_r39` on ALL 3 metrics on BOTH aligned & offset grids; restores Clair `Stl` within `+0.038 pp` of r38** |

**Isolated Adreno X2-90 `8×8` GPU flow pass timing (`tests/vk_flow_catchup_bench.cpp`, `39ffa75`):**
- `640×360` object pan: `16×16` `0.027 ms` | **`8×8` `0.078 ms` p50** (`0.079 ms` p95) — **51% below** the `0.158 ms` r38 budget.
- `640×360` full-screen pan: `16×16` `0.030 ms` | **`8×8` `0.102 ms` p50** (`0.107 ms` p95) — **35% below** the `0.158 ms` budget.
- `384×224` full-screen pan: `16×16` `0.021 ms` | **`8×8` `0.077 ms` p50** (`0.078 ms` p95).

---

## 3. Step 0b/0c Diagnostic Table — Same-Session *KCD II* (`1b9a90b`, Native Render Res, `48/48 VALID`)

Closed the r39 gap by testing Vulkan vs DX12 Overlap in the **exact same session** on shipped defaults (`orbit`, Scorer OFF, `4×30 s` mirrored) and separately with `--eval-motion-match 4` (`var_speed`, reporting `mme_by_age`):

| Phase / Arm | Game FPS | Disp FPS | Fresh/s | Age p50/p95 | cAge p50/p95 | Gap p95/p99 (`>1.5×`) | Pick p50 | Flow p50 | J/disp | MME `All / Mov / Stl / GU` |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| `pA` `a_vk_16_w6` (Uniform `16×16`) | 45.18 | 44.60 | 32.80 | 54.2 / 73.8 | 84.8 / 126.8 | 39.3 / 52.8 (21.3%) | 11.4 | 0.099 | 1.125 | n/a |
| `pA` `a_vk_8x8_w6` (Uniform `8×8`) | 45.17 | 44.79 | 32.64 | 53.9 / 73.9 | 84.8 / 128.9 | 39.2 / 55.1 (20.0%) | 11.3 | 0.106 | 1.147 | n/a |
| `pA` `a_dx12_uni` (DX12 Uniform) | **46.52** | **45.98** | **33.28** | 61.7 / 73.1 | **82.5 / 117.0** | 39.4 / **47.5** (**11.8%**) | 14.5 | n/a | 1.128 | n/a |
| `pB` `b_vk_16_fov` (`1×` Fov `1x_512`) | **46.90** | 46.40 | **35.44** | **43.8 / 61.5** | 68.9 / 115.5 | 38.3 / 55.0 (18.4%) | **7.9** | 0.037 | 1.072 | n/a |
| `pB` `b_dx12_fov` (`1×` Fov `1x_512`) | 46.41 | **46.68** | 35.25 | 44.5 / 62.6 | **66.8 / 105.4** | **35.3 / 42.5** (**9.6%**) | 10.4 | n/a | 1.074 | n/a |
| `pC` `c_vk_r38` (`16×16` unguided) | 42.95 | 42.56 | 31.71 | 54.7 / 76.1 | 86.8 / 136.7 | 43.1 / 62.8 (20.0%) | 11.0 | 0.157 | 1.182 | `13.86 / 20.55 / 0.365 / 0.915%` |
| `pC` `c_vk_16` (Step 2 `16×16`) | 44.27 | 43.38 | 32.24 | 54.8 / 75.8 | 86.0 / 134.2 | 41.9 / 61.8 (19.7%) | 10.9 | 0.074 | 1.163 | `6.63 / 9.75 / 0.360 / 0.920%` |
| `pC` `c_vk_8x8` (Step 3 `8×8`) | 44.04 | 43.44 | 32.54 | 54.7 / 74.9 | 85.1 / 132.1 | 40.9 / 59.4 (19.3%) | 11.3 | 0.103 | 1.155 | **`5.17 / 7.58 / 0.280 / 0.610%`** |
| `pC` `c_dx12_16` (DX12 `16×16`) | 44.73 | 44.80 | 33.67 | 60.3 / 76.8 | 82.9 / 118.6 | 39.4 / 45.3 (9.4%) | 15.0 | 0.037 | 1.115 | `6.76 / 9.53 / 0.460 / 0.875%` |

- **Step 0b paired verdict (native res):** On uniform `1x_640` (`a_vk_16_w6` vs `a_dx12_uni`), DX12 Overlap held `cAge95 −8.06 ms [−15.55, −0.57]` (Vulkan `REGRESSED`); `game_fps −0.84 [−2.87, +1.20]`, `disp_fps −0.34`, `fresh_s +0.03`, `J/disp −0.005` were `INCONCLUSIVE`; `age95 +0.55 ms` and `gap95 −0.94 ms` were `NO MEANINGFUL LOSS`. On `1×` Foveated (`b_vk_16_fov` vs `b_dx12_fov`), Vulkan matched `game_fps +0.44`, `age95 −1.39 ms`, `J/disp +0.004` (`NO MEANINGFUL LOSS`), while DX12 led `cAge95` (`+11.85 ms` Vulkan `REGRESSED`), `gap99` (`+12.65 ms`), and `long_gap%` (`+8.90 pp`).
- **Step 2 & Step 3 Vulkan motion verdict (`c_vk_8x8` vs `c_vk_16` & `c_vk_r38`):** `c_vk_8x8` strictly **IMPROVED** ALL 4 picture metrics over `c_vk_16` (`All −1.49 pp`, `Mov −2.14 pp`, **`Stl −0.080 pp [−0.109, −0.051]`**, `GU −0.24 pp`) with **0** speed/delay regressions, and beat `c_vk_r38` by **`Mov −12.98 pp [−13.74, −12.23]`**, **`Stl −0.080 pp`**, `game_fps +0.98`, `disp_fps +0.99`, `gap95 −1.77 ms`, `J/disp −0.024`.

---

## 4. Step 4a Per-Frame Time Split (`capture → submit → GPU start → GPU end → on screen`)

Same-session QPC-joined `p50` medians across 4 mirrored 30 s blocks (with effective queue depth & wait placement):

| Game & Commit | Arm | Queue Depth / Wait Placement | `cap → sub` | `sub → GPU` | `GPU exec` | `GPU → screen` | `cap → screen` | `cAge50 / cAge95` |
|---|---|---|---:|---:|---:|---:|---:|---:|
| **Clair Obscur** (`4674d74`, Uni `orbit`) | `a_vk_16_w6` | depth 2 / `auto(off)` (`0.01 ms`) | `4.56 ms` | **`28.18 ms`** | `1.81 ms` | `7.08 ms` | `44.80 ms` | `85.7 / 131.6 ms` |
| **Clair Obscur** (`4674d74`, Uni `orbit`) | `a_dx12_uni` | depth 2 / `before_capture` (`40 ms`) | `2.53 ms` | **`15.40 ms`** | `1.75 ms` | `5.21 ms` | `37.57 ms` | `78.2 / 125.2 ms` |
| **Clair Obscur** (`4674d74`, `1×` Fov `orbit`) | `b_vk_16_fov` | depth 2 / `auto(off)` (`0.01 ms`) | `3.58 ms` | **`26.85 ms`** | `1.76 ms` | `7.33 ms` | `43.98 ms` | `84.5 / 131.3 ms` |
| **Clair Obscur** (`4674d74`, `1×` Fov `orbit`) | `b_dx12_fov` | depth 2 / `before_capture` (`41 ms`) | `1.77 ms` | **`15.18 ms`** | `1.70 ms` | `5.30 ms` | `33.98 ms` | `74.6 / 122.7 ms` |
| **KCD II** (`39ffa75`, `var_speed`) | `vk_shipped_8x8` | depth 2 / `auto(on)` (`26.6 ms`) | `9.33 ms` | **`5.05 ms`** | `1.74 ms` | `8.25 ms` | `33.57 ms` | `79.8 / 122.9 ms` |
| **KCD II** (`39ffa75`, `var_speed`) | `dx12_shipped_8x8` | depth 2 / `before_capture` (`34.9 ms`) | `6.02 ms` | **`10.18 ms`** | `1.68 ms` | `5.86 ms` | `25.80 ms` | `78.5 / 125.0 ms` |

**Root cause (corrected in r42 Step 1):** The table above compared *medians* (`p50`), where *Clair Obscur* Vulkan spent `+12.8 ms` longer in `submit → GPU start` (`28.2` vs `15.4 ms`, later absorbed by r41's `--vk-late-apex deferred`). However, across per-frame *means* and `> 10 ms` shares in r42 Step 1 (`--vk-draw-complete-watch` + `tests/vk_minimal_present_probe.cpp`), `submit → GPU start` was not clearly different from zero across all blocks, `acquire_wait_gpu_ms` was `0.00 ms`, and our draw finished within `0.08–0.15 ms` of its end timestamp (`drawDoneSem`). The persistent post-draw Vulkan-vs-DX12 latency deficit (`+3.4–3.9 ms` / `5.5–7.5% > 10 ms` in *Clair Obscur*; `+8.3–9.1 ms` / `21–23% > 10 ms` in *KCD II*) sits strictly **after `drawDoneSem`, inside Qualcomm's `vkQueuePresentKHR` WSI graphics-queue submission queuing behind the game (Hypothesis B)** — reproduced even on a 0-shader clear+present program (`+1.38 to +5.08 ms` Vulkan vs `-0.07 to +0.50 ms` DX12). See [R42_VALIDATION_AND_FINDINGS.md](R42_VALIDATION_AND_FINDINGS.md) and [R43_WINDOWS_VULKAN_SWAPCHAIN_BYPASS_PLAN.md](R43_WINDOWS_VULKAN_SWAPCHAIN_BYPASS_PLAN.md). Critically, forcing tighter capture pacing (`fifo_wait1` or `--vk-draw-pace`) still starved the ~24 FPS UE5 cadence because every draw stall (`recon > 10 ms`, genuine mid-renderpass Adreno preemption on both APIs) immediately skips a 42 ms display slot.

---

## 5. Step 6 `1×` Async Foveation Picture Check (*KCD II*, `2880×1800`, Same-Frame Pairs)

Comparing `1x_512` foveated (`--foveate step`, `60%×60%` protected center = `576×360` effective, `QNN 14.5–14.7 ms`) against Uniform `1x_640` (`QNN 22.0–22.4 ms`) on matched `2880×1800` frames:

| Region (`2880×1800`) | Still MAE (`u8`) | Still p95 / Max (`u8`) | Still PSNR | Still Temp-MAE | Moving MAE (`u8`) | Moving p95 / Max (`u8`) | Moving PSNR | Moving Temp-MAE |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| Protected Center (`60%×60%`) | `2.24` | `6 / 19` | `38.74 dB` | `1.00` | `2.09` | `5 / 16` | `39.96 dB` | `2.20` |
| Transition Ring | `2.04` | `6 / 20` | `39.39 dB` | `1.04` | `2.08` | `5 / 19` | `39.46 dB` | `2.59` |
| Outer Border | `2.19` | `6 / 32` | `38.32 dB` | `1.07` | `2.79` | `7 / 26` | `36.64 dB` | `3.15` |
| HUD Edges | `2.35` | `7 / 32` | `37.60 dB` | `1.01` | `2.90` | `8 / 26` | `36.09 dB` | `3.41` |
| Full Frame | `2.17` | `6 / 32` | `38.75 dB` | `1.04` | `2.34` | `6 / 26` | `38.36 dB` | `2.65` |

- Sharpness ratio (`fov / uni`): center `0.9979` still / `1.0006` moving; outer `1.0001` still / `1.0035` moving (no visible transition-ring seam; mild softening only on moving outer/HUD edges at `36.1–36.6 dB`).
- **Decision:** Keep **Foveated NR OFF by default** (opt-in via HUD or `--foveate step`). Side-by-side crop sheets were delivered directly to the user and excluded from git.

---

## 6. Step 8 Final Live Validation on Frozen Commit `39ffa75` (`80/80 VALID`, `dirty=False`)

### 6.1 *Clair Obscur: Expedition 33* (UE5, `2880×1800`, `40/40 VALID`, `0` faults, `0` backoffs)

| Phase / Arm (`4×30 s` mirrored) | Game FPS | Disp FPS | Fresh/s | Age50/95 | cAge50/95 | Gap95/99 (`>1.5×`) | Pick50 | Flow50 | SoC / GPU W (`J/disp`) | MME `All / Mov / Stl / GU` |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| Uni `vk_shipped_uni` (`8×8` ON) | **23.35** | 23.99 | **22.85** | 46.7 / 59.0 | 85.0 / 131.7 | 51.7 / 62.0 (1.2%) | **1.85** | 0.119 | 46.8 / **18.4** (1.94) | n/a |
| Uni `dx12_shipped_uni` (`8×8` ON) | 22.64 | 24.21 | 21.37 | **45.2** / 72.8 | **79.2** / 126.7 | 53.0 / 62.5 (1.3%) | 3.11 | n/a | 47.0 / 18.7 (1.94) | n/a |
| Uni `vk_pure_uni` (`dx12In=off`) | 23.55 | 24.12 | 17.46 | 83.3 / 121.0 | 114.6 / 182.0 | 51.1 / 63.3 (1.2%) | 21.62 | 0.119 | 47.0 / 18.4 (1.95) | n/a |
| Fov `vk_shipped_fov` (`1x_512`) | **23.71** | 24.38 | **23.46** | 44.9 / 55.6 | 84.1 / 130.0 | 51.5 / 61.5 (1.1%) | **1.77** | 0.096 | **45.1 / 18.5 (1.86)** | n/a |
| Fov `dx12_shipped_fov` (`1x_512`) | 22.57 | 24.32 | 22.30 | **43.7** / 56.6 | **75.1 / 124.3** | 52.9 / 62.5 (1.2%) | 2.62 | n/a | 45.6 / 18.7 (1.88) | n/a |
| Fov `vk_pure_fov` (`dx12In=off`) | 23.73 | 24.30 | 13.11 | 53.3 / 112.0 | 96.9 / 172.4 | 50.9 / 58.3 (0.5%) | 14.21 | 0.097 | 45.0 / 18.4 (1.86) | n/a |
| MME `vk_r38_ref` (`16×16` unguided) | 24.98 | 25.71 | 24.36 | 44.4 / 60.9 | 81.9 / 123.9 | 50.9 / 58.6 (1.3%) | 1.76 | 0.158 | 47.8 / 18.6 (1.86) | `21.79 / 32.88 / 0.10 / 0.63%` |
| MME **`vk_shipped_8x8`** | 24.57 | 25.25 | 23.29 | 45.0 / 78.1 | 82.1 / 149.1 | 53.6 / 85.9 (3.5%) | 1.80 | **0.113** | 47.8 / 18.6 (1.89) | **`9.57 / 14.54 / 0.10 / 0.55%`** |
| MME `dx12_16_ref` (`--no-dx12-flow-8x8`) | 23.96 | 25.80 | 21.84 | 44.1 / 77.5 | 76.7 / 122.8 | 50.1 / 56.6 (0.6%) | 4.50 | 0.045 | 48.1 / 19.0 (1.86) | `10.83 / 16.07 / 0.18 / 0.30%` |
| MME **`dx12_shipped_8x8`** | 23.95 | 25.74 | 21.66 | 44.2 / 77.2 | 77.3 / 123.7 | 51.9 / 59.2 (1.8%) | 4.61 | 0.063 | 48.1 / 18.9 (1.86) | **`7.74 / 11.56 / 0.11 / 0.13%`** |

- **`vk_shipped_uni` vs `dx12_shipped_uni`:** Vulkan **IMPROVED** `game_fps +0.73 [+0.67, +0.78]`, `fresh_s +1.47 [+0.93, +2.01]`, `gpu_w −0.27 W`, `J/fresh −0.16`, `pick50 −1.25 ms`; **NO MEANINGFUL LOSS** `age95 −11.54 ms`, `gap95 −0.82 ms`, `disp_fps −0.23`, `J/disp +0.01`; **REGRESSED** `cAge50 +5.50 ms [+3.32, +7.68]`, `real_ptd_p95 +7.67 ms`, `age50 +1.60 ms`, `npu_w +0.05 W`; **INCONCLUSIVE** `cAge95 +5.71 [−2.99, +14.42]`, `gap99 −0.88`, `long_gap% −0.01`.
- **`vk_shipped_fov` vs `dx12_shipped_fov`:** Vulkan **IMPROVED** `game_fps +1.08 [+0.96, +1.20]`, `fresh_s +1.13 [+0.98, +1.28]`, `soc_w −0.57 W`, `gpu_w −0.25 W`, `J/disp −0.03 [−0.05, −0.00]`, `pick50 −0.87 ms`; **NO MEANINGFUL LOSS** `age95 −1.01`, `gap95 −1.13`, `disp_fps +0.03`; **REGRESSED** `cAge50 +8.65 ms`, `cAge95 +5.88 ms [+3.14, +8.61]`, `real_ptd_p95 +7.49 ms`, `age50 +1.18 ms`, `npu_w +0.07 W`.
- **`vk_shipped_8x8` vs `vk_r38_ref` (MME):** **IMPROVED** `mme_bad −12.35 pp [−13.78, −10.91]`, `mme_bad_moving −18.53 pp [−20.48, −16.59]`; **NO MEANINGFUL LOSS** `mme_bad_still −0.00 pp [−0.04, +0.04]`, `mme_gave_up −0.05 pp`, `game_fps −0.27`, `disp_fps −0.30`, `J/disp +0.02`; **REGRESSED** minor secondary `pick50 +0.03 ms`, `acquire95 +0.02 ms`; **INCONCLUSIVE** Scorer-ON tail columns (`fresh_s`, `age95`, `cAge95`, `gap95`) due to intermittent `78 ms` spikes under `--eval-motion-match 4` host readback (`vk_r38_ref_b4` also spiked to `76.1 / 106.9 ms`; Scorer-OFF `vk_shipped_uni` stayed clean at `age95 = 59.0 ms`, `gap95 = 51.7 ms`).
- **`dx12_shipped_8x8` vs `dx12_16_ref` (MME):** **IMPROVED** `mme_bad_still −0.07 pp [−0.09, −0.04]`, `mme_gave_up −0.14 pp [−0.23, −0.05]`; **NO MEANINGFUL LOSS** `mme_bad_moving −3.23 pp [−7.15, +0.70]`, `game_fps −0.03`, `disp_fps −0.08`, `J/disp +0.01`; **REGRESSED** `long_gap% +1.50 pp`; **INCONCLUSIVE** `mme_bad −2.18 pp [−4.94, +0.57]` and Scorer-ON tail columns because block 4 hit a transient OS/game stutter (`age95 = 118.5 ms`, `pick95 = 36.2 ms`, `mov = 18.4%`; blocks 1–3 were consistent `16.0/15.5/16.1% → 11.9/11.2/11.2%`).

### 6.2 *Kingdom Come: Deliverance II* (CryEngine, `2880×1800` Lowered Render Res ~48–52 FPS, `40/40 VALID`, `0` faults, `0` backoffs)

> **Load-regime disclosure (Step 7):** At lowered internal render resolution, KCD II ran at **48–52 FPS** while Adreno still drew **20.9–21.6 W GPU** (`49–54 W` SoC) — a high-FPS GPU-bound (~50 FPS) run, *not* a `< 60%` light-load 60+ FPS scene (`vk_dx12_auto_on` properly engaged `97–99%`, `pace=auto(on)` engaged, `vk_flow_shed_switches = 0`, `late = 0.1–0.6%`). An un-saturated 60+ FPS light-load real game remains untested live (synthetic 24/60/120 FPS idle-GPU behavior verified in `vk_draw_timing_check`).

| Phase / Arm (`4×30 s` mirrored) | Game FPS | Disp FPS | Fresh/s | Age50/95 | cAge50/95 | Gap95/99 (`>1.5×`) | Pick50 | Flow50 | SoC / GPU W (`J/disp`) | MME `All / Mov / Stl / GU` |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| Uni `vk_shipped_uni` (`8×8` ON) | 48.18 | **48.34** | **33.36** | **55.0 / 72.8** | 81.0 / 124.8 | **37.9 / 57.1** (22.8%) | **11.18** | 0.106 | 51.9 / **20.9** (1.07) | n/a |
| Uni `dx12_shipped_uni` (`8×8` ON) | **51.35** | 48.04 | 31.06 | 58.1 / 74.8 | 81.2 / 124.8 | 41.5 / 58.3 (**18.3%**) | 13.28 | n/a | 52.8 / 21.5 (1.10) | n/a |
| Uni `vk_pure_uni` (`dx12In=off`) | 47.29 | 47.81 | 31.60 | 72.9 / 112.2 | 103.2 / 161.2 | 43.7 / 60.9 (24.1%) | 25.97 | 0.105 | 52.4 / 20.9 (1.10) | n/a |
| Fov `vk_shipped_fov` (`1x_512`) | 50.58 | **50.85** | **36.19** | **42.3 / 61.5** | **69.5 / 115.0** | **36.4 / 56.0** (19.3%) | **9.61** | 0.077 | 49.5 / **21.2 (0.97)** | n/a |
| Fov `dx12_shipped_fov` (`1x_512`) | **51.61** | 48.15 | 33.55 | 43.7 / 70.0 | 72.9 / 116.7 | 41.2 / 59.0 (17.7%) | 10.03 | n/a | 49.2 / 21.6 (1.03) | n/a |
| Fov `vk_pure_fov` (`dx12In=off`) | 50.55 | 50.80 | 35.65 | 56.7 / 103.0 | 86.3 / 150.4 | 36.3 / 55.3 (20.7%) | 22.76 | 0.076 | 49.0 / 21.2 (0.96) | n/a |
| MME `vk_r38_ref` (`16×16` unguided) | 47.93 | 48.07 | 33.51 | 54.5 / 72.0 | 80.6 / 123.6 | 38.1 / 58.8 (23.1%) | 11.62 | 0.156 | 50.0 / 20.9 (1.04) | `13.89 / 20.75 / 0.35 / 0.98%` |
| MME **`vk_shipped_8x8`** | 47.99 | 48.38 | 33.62 | 54.3 / 72.6 | 79.8 / 122.9 | 37.5 / 56.6 (23.9%) | 11.68 | **0.102** | 50.0 / 21.0 (1.04) | **`5.22 / 7.66 / 0.28 / 0.87%`** |
| MME `dx12_16_ref` (`--no-dx12-flow-8x8`) | 51.81 | 48.08 | 31.18 | 58.0 / 76.5 | 80.0 / 124.5 | 42.1 / 60.2 (19.7%) | 12.89 | 0.039 | 50.0 / 21.5 (1.04) | `7.21 / 10.14 / 0.45 / 1.08%` |
| MME **`dx12_shipped_8x8`** | 51.36 | 48.11 | 31.19 | 58.3 / 77.4 | 78.5 / 125.0 | 40.9 / 60.1 (19.3%) | 12.97 | 0.059 | 49.8 / 21.5 (1.03) | **`5.92 / 8.39 / 0.34 / 0.86%`** |

- **`vk_shipped_uni` vs `dx12_shipped_uni`:** Vulkan **IMPROVED** `fresh_s +2.06 [+0.93, +3.19]`, `age50 −2.90 ms`, `age95 −1.94 ms`, `dropped% −0.24 pp`, `gpu_w −0.59 W`, `J/fresh −0.12`, `pick50 −2.02 ms`, `pace95 −9.47 ms`; **NO MEANINGFUL LOSS** `cAge95 −0.11 ms [−5.11, +4.89]`; **REGRESSED** `game_fps −2.99 [−4.19, −1.78]`, `long_gap% +4.39 pp`, `npu_w +0.24 W`; **INCONCLUSIVE** `disp_fps +0.37`, `gap95 −3.44 ms`, `J/disp −0.02`.
- **`vk_shipped_fov` vs `dx12_shipped_fov`:** Vulkan **IMPROVED** `fresh_s +2.73 [+1.11, +4.34]`, `age50 −1.34 ms`, `age95 −8.11 ms [−12.35, −3.86]`, `gap95 −5.34 ms [−8.04, −2.64]`, **`disp_fps +2.54 [+0.67, +4.42]`**, `gpu_w −0.45 W`, `J/fresh −0.11`, **`J/disp −0.05 [−0.09, −0.01]`**, `pick95 −3.70 ms`, `pace95 −11.49 ms`; **REGRESSED** `game_fps −1.15 [−1.96, −0.33]`, `npu_w +0.24 W`; **INCONCLUSIVE** `cAge50 −2.68 ms`, `cAge95 −2.61 ms`, `gap99 −4.31 ms`, `long_gap% +2.10 pp`.
- **`vk_shipped_8x8` vs `vk_r38_ref` (MME):** **ZERO REGRESSIONS.** **IMPROVED** `mme_bad −8.62 pp [−8.98, −8.25]`, `mme_bad_moving −12.98 pp [−13.83, −12.13]`, `mme_gave_up −0.13 pp`; **NO MEANINGFUL LOSS** `mme_bad_still −0.07 pp [−0.15, +0.00]`, `game_fps +0.25`, `disp_fps +0.46`, `age95 +0.33 ms`, `J/disp −0.01`; **INCONCLUSIVE** `fresh_s +0.28`, `cAge95 −1.26 ms`, `gap95 +0.18 ms`.
- **`dx12_shipped_8x8` vs `dx12_16_ref` (MME):** **`PRIMARY GATE: PASS`** (all 7 primary + all 4 picture metrics PASS, **ZERO REGRESSIONS**): **IMPROVED** `mme_bad −1.17 pp [−1.55, −0.78]`, `mme_bad_moving −1.61 pp [−2.17, −1.06]`, `mme_bad_still −0.10 pp [−0.14, −0.06]`, `mme_gave_up −0.20 pp [−0.29, −0.10]`; **NO MEANINGFUL LOSS** `fresh_s`, `age95`, `cAge95`, `gap95`, `disp_fps`, `game_fps`, `J/disp` (`recon50 1.575` vs `1.581 ms`).
- **Step 7 Pure Vulkan (`--vk-dx12-input off` vs shipped Vulkan across both games):** Confirms DX12 Node-1 compute input remains essential on Windows Adreno (`32.0.187.1`), where Pure Vulkan's Node-0 graphics queue contention inflates `pick50` by **`+19.8 ms` (Clair Uni)** / **`+12.4 ms` (Clair Fov)** / **`+15.3 ms` (KCD II Uni)** / **`+13.6 ms` (KCD II Fov)**, costing **`+39 to +61 ms` `age95`** and **`+35 to +50 ms` `cAge95`** while keeping `game_fps` / `disp_fps` / `gap95` near parity (Tier-2 single-submit activates `62–99%` on KCD II).

---

## 7. Rejected Candidates (and Why)

1. **`--vk-present-mode fifo_wait1` (Step 4b, Clair Obscur `4674d74`):** Starved UE5 — `fresh_s −4.07/s`, `disp_fps −0.92`, `age95 +46.2 ms`, `cAge95 +17.7 ms`, `gap95 +28.7 ms`, `long_gap% +15.8 pp`, `J/disp +0.103`. **Kept `fifo_wait2`.**
2. **`--vk-draw-pace fence`, `late_depth1`, and `both` (Step 4b, Clair Obscur `d8232c3`, `20/20 VALID`):**
   - `fence`: `fresh_s −3.04/s`, `age95 +42.5 ms`, `cAge95 +20.5 ms`, `gap95 +23.5 ms`, `long_gap% +11.9 pp`, `J/disp +0.055`.
   - `late_depth1`: `fresh_s −0.86/s`, `age95 +27.3 ms`, `cAge95 +6.1 ms`, `gap95 +10.1 ms`, `long_gap% +3.5 pp`.
   - `both`: `fresh_s −3.04/s`, `disp_fps −0.63`, `age95 +41.0 ms`, `cAge95 +14.8 ms`, `gap95 +23.9 ms`, `J/disp +0.079`.
   - **Kept `--vk-draw-pace off`** (left opt-in for future driver/Android experiments).
3. **`--vk-dx12-async-wait auto` as Default (Step 5):** Initial version (`8d2a685`) flapped at `7–8 ms` in KCD II (`−0.78 FPS`); damped version (`9fd275f`, `max 6 ms`) still regressed Clair Obscur `dx12_late_draw_rate` to **`0.65%`** (`> 0.5%` bar, vs `0.07%` fixed `6 ms`) and `gap99 +1.67 ms` with zero speed/age upside. **Kept fixed `--vk-dx12-async-wait 6`** (`auto` remains opt-in).
4. **Foveated NR Default ON (Step 6):** Kept **OFF by default** per user approval (opt-in via HUD / `--foveate step`).

---

## 8. Idle-GPU Verification Suite (`39ffa75` + test-only `994e2ae`)

- **4/4 `--verify-*` overlay parity checks PASS** (`--verify-sync-overlap`, `--verify-sync-selfcheck`, `--verify-vk-selfcheck`, `--verify-vk-sync`; `0` ION diffs).
- **8/8 idle-GPU Adreno/WARP hardware C++ suites PASS:**
  - `vk_draw_timing_check`: **PASS** (`CALIBRATED_GPU`: `24/60/120 FPS = 0.44 / 0.40 / 0.45 ms`, `Tier 0`; `FENCE_FALLBACK`: `0.53 / 0.62 / 0.59 ms`, `Tier 0`)
  - `vk_dx12_auto_check`: **PASS** (all fault injection, UBWC, contention activation, `< 2 s` return-to-Vulkan, and policy routing checks)
  - `vk_dx12_async_late_check`: **PASS (3/3 consecutive)** (`0.87 / 0.84 / 0.81 / 0.78 ms`, `<= 0.09 ms` drift across `0–20 ms` hold, `240/240` GPU stamps, `0` trips, `0.000000` RMS flicker, `6/6` early pickup, non-front lease retirement)
  - `vk_inline_step_check`: **PASS** (`single-GMEM`, `split-submit`, `dx12-input`, `step-guided4`, `8x8-guided4` `10/10` valid steps + `7` 8×8 readbacks)
  - `vk_dx12_wait_cases`: **PASS** (WARP Cases A–D, Step 3 timer `<= 0.12 ms`, Step 1 `fast_stats()` `9,616×` speedup)
  - `vk_flow_catchup_bench`: **PASS** (`8,792/8,792` `16×16` + `24,720/24,720` `8×8` = `100.00%` bit-exact Adreno SPIR-V parity; `8×8` `0.078 / 0.102 ms` <= `0.158 ms`)
  - `dx12_inline_step_check`: **PASS** (`39,600/39,600` = `100.000%` bit-exact + odd-dim `2,760/2,760` + 4-step `dx=+32`)
  - `dx12_draw_timers_check`: **PASS** (`over10=0.00%`, `flow_rb=4`)
- **Offline C++ & Python suites PASS:** `vk_contention_policy`, `soc_governor`, `motion_match_eval_test`, `motion_chain_accuracy`, `tests.test_display_confirm` (`18/18 OK`), `scripts/verify_project_health.py` (**ALL PASS**), and the full repo `unittest` discovery suite (**`797/797 OK`**, `skipped=17`, `0` failures, `414 s` on idle silicon).
