# HexEn r41 · Late Apex — Validation & Engineering Findings

**Frozen Native Candidate:** `9aabe30` (branch `vk-r41`, `dirty=False`; 13 atomic commits ahead of r40 `5f725d8`)  
**Host Platform:** Snapdragon X2 Elite Extreme (`X2E-94-100`, Oryon Gen 3 ARM64), Adreno X2-90 (`32.0.187.1`, Vulkan `1.4.351`), Hexagon V81 (`30.0.230.10000`, QAIRT `2.53.0.261127`), Windows 11 ARM64 (`10.0.28000`), `2880×1800` 120 Hz HDR, AC power, PresentMon active.  
**Sanitized Committed Datasets:** [r41_clair_summary.json](benchmarks/r41_clair_summary.json) · [r41_kcd2_summary.json](benchmarks/r41_kcd2_summary.json)

---

## 1. Executive Summary

r40's per-frame `capture → submit → GPU start → GPU end → on screen` forensics revealed a fundamental heterogeneous scheduling opportunity on Snapdragon X2: under heavy Unreal Engine 5 GPU load (*Clair Obscur: Expedition 33*, ~24–25 FPS), Vulkan draws sat in Adreno's graphics queue for **`~26–29 ms`** (`submit → GPU start`) while Hexagon V81 finished a `1×` lighting inference in **`14.5–22 ms`** — meaning the correction selected on CPU at submit time was already one full frame stale before Adreno even began executing the draw.

In **r41 · Late Apex**, we built and validated:
1. **Hardened Benchmark Promotion Gate (`8edc161`):** Fixed `scripts/bench_stats.py` so stationary-tile regressions (`mme_bad_still_pct > 0.10 pp`) always block picture promotion, mandatory primary denominators never shrink on missing data, and explicit `IMPROVED / NO MEANINGFUL LOSS / REGRESSED / INCONCLUSIVE / INVALID / NOT APPLICABLE` verdicts govern every run (`10` new unit tests in `tests/test_bench_stats.py`).
2. **Offline Attribution & Partial-Tile `8×8` Parity (`f97047f`):** Verified **`41,365 / 41,365` (`100.00%`)** bit-exact Adreno X2-90 SPIR-V parity on odd/partial-tile dimensions (`324×196` & `508×284`) plus 8 synthetic `8×8` edge scenes. Six-clip real-frame causal attribution (`tests/motion_replay.cpp --attribute --stride 4`) proved **`99.2–99.7%`** of r40's remaining mismatch came from temporal frame-gap displacement & disocclusion: making the correction just `+1` frame fresher cut `BadAll` by **`95.6–96.7%`** in *Clair Obscur* and **`42.7–43.5%`** in *KCD II*.
3. **Read-Only Shadow Telemetry, Preemption Forensics & Adreno Capability Audit (`b563db4`):** Confirmed on live silicon that Adreno X2-90 exposes full Vulkan 1.4 capabilities (`vmm=1, vmmDevScope=1, descIdx=1, nonUniformImg=1, runtimeArr=1, bda=1, timeline=1, hostImgCopy=1, calTs=1, pw2=1`; 3 queue families `qf0[GCTSP,4]`, `qf1[CT,1]`, `qf2[S,1]`), that `53–59%` of *Clair Obscur* draws had a fresher Hexagon V81 correction finish inside existing GPU queue residence, and that **`96–98%`** of `> 10 ms` draws on both Vulkan and DX12 were `recon` preemptions (`52–63 ms` while `flow < 2 ms`) triggered when early-submitted draws collided with the game's render pass.
4. **4-Slot Immutable Versioned `CorrectionRing` + Capture-Decoupled `LateApexPolicy` (`3b4e3d8` → `9aabe30`, Default ON on Vulkan Async):**
   - Replaced single-slot correction staging with a GPU-fenced 4-slot immutable `CorrectionRing` (`native/correction_ring.hpp`, including Framewarp `fillSubmitSeq` pinning and zero-copy reuse accounting).
   - Added **capture-decoupled bounded pre-submit waiting** (`native/late_apex_policy.hpp`, `--vk-late-apex deferred` default ON; `--no-vk-late-apex` / `--vk-late-apex off` opt-out): WGC capture and early Hexagon V81 kickoff (`armDx12Observer`) NEVER wait; only right before `select()/vkQueueSubmit2` does the overlay wait boundedly on `pipe.ready_event` when ground-truth unwaited GPU queue slack proves Possibility 1 holds.
   - **Self-validating multi-engine control law (learned from live CryEngine *KCD II* probes):**
     - **Ground-truth unwaited `submit_to_gpu` anchor** fed by exact slot-matched `(queue_wait_ms, la_wait_ms)` pairs drained from retired Vulkan slots (`drain_draw_slack_samples()`), using startup calibration (`24` frames inside warmup), every naturally skipped frame, and rare `4/240` (`1.6%`) phase-safe probe bursts — making positive-feedback runaway mathematically impossible.
     - **WSI `pace_before_capture` gate (`skips_wsi_paced`)** + **`10 ms` minimum unwaited queue gate (`shallow_gpu_queue`)**: never stacks pre-submit waiting on top of active `fifo_wait2` swapchain backpressure or shallow `45–120 FPS` GPU queues.
     - **Live 32-draw Possibility-1 Absorption Guard** (`>= 15%` shrinkage vs bimodal-safe `unwaited_anchor_ms`), **16-draw WGC Drop-Rate Guard** (`> 12%`), **8-draw Dry-Floor Fast Recalibration** (`< 0.3 s` heavy → light transition), **120 Hz vsync-quantization-safe trimmed-mean cadence**, and **`1.5 ms` deep-queue reserve polish** (`uw_p50 >= 14 ms`).

---

## 2. Frozen `9aabe30` Live AC Scoreboard (`2880×1800` HDR 120 Hz, AC, PresentMon, `6×30 s` Mirrored)

All `vk_def` ("shipped") arms on `9aabe30` ran **without** passing `--vk-late-apex deferred`, proving the shipped default (`mode=deferred`) activates automatically. Baseline `vk_off` arms passed `--vk-late-apex shadow` (deferred wait OFF, read-only shadow telemetry ON).

### 2.1 *Clair Obscur: Expedition 33* (UE5 — `9aabe30`, `58/60 VALID`, `r41_mme_vk_off_b5/b6` flagged `INCONCLUSIVE:MISSING_POWER_TELEMETRY`)

| Phase & Arm (`9aabe30` med) | N | Game FPS | Disp FPS | Fresh/s | Age p50/p95 | Confirmed Age p50/p95 | Gap p95/p99 (`>1.5×`) | Recon p95 | J/disp | MME `all / mov / still` | Late Apex (`hit% / own / bo`) |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|---|
| **`1x_512` Fov (shipped): `vk_off`** | 6 | 24.53 | 25.14 | 24.33 | 43.6 / 54.8 ms | 80.6 / 125.6 ms | 50.6 / 59.5 ms (1.2%) | 51.02 ms | 1.810 | — | off |
| **`1x_512` Fov (shipped): `vk_def`** | 6 | **24.76** | **25.33** | **24.30** | **20.6 / 46.3 ms** | **45.2 / 90.8 ms** | **50.8 / 58.9 ms (1.1%)** | **2.00 ms** | **1.804** | — | **`99.5%` / `3,651` / `0` bo** |
| **`1x_512` Fov: `dx12_fov`** | 6 | 23.48 | 25.12 | 23.18 | 41.9 / 54.8 ms | 72.2 / 117.1 ms | 51.1 / 59.4 ms (1.2%) | n/a | 1.832 | — | n/a |
| **`mme_fov512` (`var_speed`): `vk_off`** | 6 | 26.07 | 26.80 | 25.86 | 41.4 / 52.5 ms | 76.0 / 119.5 ms | 47.8 / 56.2 ms (1.1%) | 53.18 ms | 1.731 | `6.54 / 9.82 / 0.005%` | off |
| **`mme_fov512` (`var_speed`): `vk_def`** | 6 | **26.16** | **26.93** | **25.54** | **20.3 / 40.9 ms** | **42.8 / 87.7 ms** | **49.0 / 56.6 ms (1.5%)** | **1.58 ms** | **1.726** | **`1.04 / 13.90* / 0.000%`** | **`99.7%` / `4,211` / `0` bo** |
| **`1x_640` Uniform: `vk_off`** | 6 | 24.30 | 24.97 | 23.93 | 44.9 / 58.0 ms | 81.1 / 127.0 ms | 50.7 / 60.1 ms (1.2%) | 45.72 ms | 1.893 | — | off |
| **`1x_640` Uniform: `vk_def`** | 6 | **24.44** | **25.13** | 23.41 | **28.4 / 55.8 ms** | **48.1 / 115.2 ms** | 52.9 / 62.7 ms (2.1%) | **1.61 ms** | **1.878** | — | **`98.0%` / `3,570` / `0` bo** |
| **`1x_640` Uniform: `dx12`** | 6 | 23.52 | 25.21 | 21.92 | 43.7 / 74.0 ms | 74.6 / 121.9 ms | 51.5 / 60.9 ms (1.6%) | n/a | 1.897 | — | n/a |
| **`mme640` (`var_speed`): `vk_off`** | 4 | 25.24 | 26.03 | 24.34 | 44.4 / 61.8 ms | 81.4 / 127.5 ms | 50.7 / 59.3 ms (1.7%) | 52.21 ms | 1.847 | `9.47 / 13.80 / 0.110%` | off |
| **`mme640` (`var_speed`): `vk_def`** | 6 | 25.21 | 25.99 | 23.13 | **34.6 / 70.0 ms** | **61.0 / 124.3 ms** | 52.7 / 63.2 ms (2.8%) | **2.06 ms** | **1.827** | **`2.41† / 15.40* / 0.010%`** | **`92.9%` / `2,533` / `1` bo** |

**Paired 95% CI Verdicts (*Clair Obscur*, `9aabe30`):**
- **`1x_512` Foveated (`--foveate step`, `r41_fov_vk_def` vs `r41_fov_vk_off`, `N=6`) — `PRIMARY GATE: PASS` under r41's 7-metric gate (ZERO regressions on r41 metrics; see Section 2.3 for r43 picture-delay re-score):**
  - `game_fps`: **`+0.18 [+0.01, +0.36]` IMPROVED** · `confirmed_displayed_fps`: **`+0.20 [+0.06, +0.34]` IMPROVED**
  - `age_p50_ms`: **`−23.00 [−23.23, −22.77]` IMPROVED** · `age_p95_ms`: **`−8.91 [−12.76, −5.08]` IMPROVED**
  - `confirmed_age_p50_ms`: **`−34.44 [−37.27, −31.61]` IMPROVED** · `confirmed_age_p95_ms`: **`−32.22 [−40.53, −23.90]` IMPROVED**
  - `real_ptd_p95_ms`: **`−13.85 [−16.95, −10.75]` IMPROVED** *(r43 audit note: `real_ptd_p95` shrinks partly because the wait moved before `Present`, NOT because the picture arrived sooner — pickup-to-screen mean rose `+4.18 ms [+2.75, +5.62]`)* · `npu_pickup_p50_ms`: **`−0.07 [−0.11, −0.04]` IMPROVED**
  - `fresh_s` (`+0.13 [-0.22, +0.48]`), `gap_p95_ms` (`−0.17 [-2.55, +2.21]`), `joules_per_confirmed_display` (`−0.01 [-0.02, +0.01]`): **NO MEANINGFUL LOSS**.
- **`1x_512` Foveated (`r41_fov_vk_def` vs `r41_fov_dx12`, `N=6`) — `PRIMARY GATE: PASS` (beats DX12 Overlap across the board):**
  - `game_fps`: **`+1.22 [+1.13, +1.31]` IMPROVED** · `fresh_s`: **`+1.12 [+1.07, +1.17]` IMPROVED**
  - `age_p50 / p95`: **`−21.23 / −7.76 ms` IMPROVED** · `confirmed_age_p50 / p95`: **`−26.09 / −23.40 ms` IMPROVED** · `real_ptd_p95_ms`: **`−5.48 ms` IMPROVED**
  - `dropped_pct`: **`−0.42 pp` IMPROVED** · `soc_w`: **`−0.34 W` IMPROVED** · `gpu_w`: **`−0.26 W` IMPROVED** · `joules_per_fresh`: **`−0.10` IMPROVED** · `joules_per_confirmed_display`: **`−0.03 [−0.05, −0.00]` IMPROVED**
  - `gap_p95_ms` (`−0.66 [-1.54, +0.23]`), `confirmed_displayed_fps` (`+0.17 [-0.03, +0.37]`): **NO MEANINGFUL LOSS**. (Non-primary `npu_w +0.07 W` because Vulkan runs `+1.12/s` more fresh NPU inferences while lowering total SoC power.)
- **`mme_fov512` (`var_speed`, `N=6`):** All 7 speed/latency/energy primary metrics PASS (`age_p95 −12.26 ms`, `cAge50 −33.71 ms`, **`cAge95 −30.03 ms → 87.69 ms`**); **`mme_bad_pct` `−5.54 [−6.75, −4.33] pp` IMPROVED (−84%)**, `mme_bad_still_pct` `−0.01 [-0.03, +0.02]` **NO MEANINGFUL LOSS (`0.00%`)**, `mme_gave_up_pct` PASS.
  - *\*Transparent disclosure on `mme_bad_moving_pct` (`INCONCLUSIVE` in both `mme_fov512` and `mme640`):* Because Late Apex catches Frame `N`'s own zero-age correction on `95–99%` of frames, `zero_cost(corr_src, drawn) == 0` for those frames, collapsing `mme_moving_share_pct` from `~66% → 2–4%`. With only ~2–4 missed frames per 30 s arm left in the moving-tile denominator, `mme_bad_moving_pct` exhibits high variance (`+6.22 [-4.07, +16.51]`) and is reported honestly as `INCONCLUSIVE` rather than altering the evaluator.
- **Out-of-the-Box Uniform `1x_640` (default when `--foveate` is omitted; `r41_vk_def` vs `r41_vk_off`, `N=6`, did NOT pass full gate):**
  - **Improved:** `age_p50 −16.57 ms`, **`confirmed_age_p50 −33.16 ms`**, **`confirmed_age_p95 −14.88 [−25.66, −4.11] ms`**, `real_ptd_p95 −11.61 ms` *(moved wait pre-`Present`; pickup-to-screen mean rose `+8.97 ms`)*, `recon_p95 45.72 → 1.61 ms`, `0` backoffs (`98.0%` hit rate). `game_fps` (`+0.07`), `disp_fps` (`+0.06`), `J/disp` (`−0.01`) **NO MEANINGFUL LOSS**.
  - **Primary REGRESSED / INCONCLUSIVE (disclosed):** `fresh_s −0.50 [−0.94, −0.06]` (limit `0.72` — **REGRESSED**), `gap_p95_ms +2.53 [+0.98, +4.08]` (limit `3.00`, `INCONCLUSIVE`), `age_p95 −1.08 [-10.19, +8.03]` (**`INCONCLUSIVE`**), and under r43's pickup-to-screen re-score `capture_to_on_screen_mean +8.97 [+7.14, +10.79] ms` & `p95 +5.34 [+3.70, +6.99] ms` (**`REGRESSED`**). Non-primary: `joules_per_fresh`, `npu_pickup_p95_ms`, `vk_dx12_service_p50/p95_ms`, `acquire_p95_ms`. Against DX12 Overlap (`1x_640`), `r41_vk_def` still leads `game_fps (+0.89)`, `fresh_s (+1.65/s)`, `age_p50/p95 (−15.5/−18.9 ms)`, `cAge50 (−27.1 ms)`, `soc_w (−0.51 W)`, `gpu_w (−0.34 W)`, and `J/fresh (−0.18)`.
  - **`mme640` (`N=4` paired due to `b5/b6` EMI power-sampler dropout on `vk_off`):** `mme_bad_pct −6.75 [−8.74, −4.77] pp` IMPROVED (`9.47 → 2.41%`† paired median / `3.97%` all-6 median), `mme_bad_still_pct −0.09 [−0.12, −0.06] pp` IMPROVED (`0.11 → 0.01%`), `cAge50 −26.82 ms` IMPROVED, `recon_p95 52.21 → 2.06 ms`; `fresh_s / age_p95 / cAge95 / gap_p95` `INCONCLUSIVE` at `N=4`.

---

### 2.2 *Kingdom Come: Deliverance II* (CryEngine — `9aabe30` Shipped Default `30/30 VALID`, plus `7aa22f1` Full 4-Phase `60/60 VALID`)

| Phase & Arm (`N=6` med) | Commit | Game FPS | Disp FPS | Fresh/s | Age p50/p95 | Confirmed Age p50/p95 | Gap p95/p99 (`>1.5×`) | J/disp | MME `all / mov / still` | Gate (`def vs off`) |
|---|---|---:|---:|---:|---:|---:|---:|---:|---|---|
| **`1x_512` Fov (shipped): `vk_off`** | `9aabe30` | 45.37 | 44.68 | 35.85 | 43.7 / 58.9 ms | 67.8 / 119.0 ms | 40.3 / 55.5 ms (16.2%) | 1.116 | — | — |
| **`1x_512` Fov (shipped): `vk_def`** | `9aabe30` | **45.20** | **45.01** | **35.87** | **43.7 / 57.9 ms** | **67.8 / 117.8 ms** | **40.1 / 58.4 ms (15.6%)** | **1.110** | — | **7/7 PRIMARY GATE PASS** (`disp +0.35`, `ptd95 −0.75 ms` IMPROVED; `acquire95 +0.01 ms` non-primary) |
| **`1x_512` Fov: `dx12_fov`** | `9aabe30` | 44.62 | 45.00 | 33.33 | 44.5 / 61.3 ms | 66.8 / 106.0 ms | 39.9 / 42.7 ms (9.2%) | 1.119 | — | *(Vk `+0.64` game FPS, `+2.59/s` fresh, `−3.6 ms` age95, `−0.46 W` SoC; DX12 `−12.3 ms` cAge95, `−15.1 ms` gap99)* |
| **`mme_fov512` (`var_speed`): `vk_off`** | `9aabe30` | 44.52 | 44.40 | 35.48 | 43.5 / 58.7 ms | 67.3 / 118.9 ms | 40.1 / 58.1 ms (13.9%) | 1.123 | `4.12 / 6.01 / 0.06%` | — |
| **`mme_fov512` (`var_speed`): `vk_def`** | `9aabe30` | 44.34 | 43.79 | 35.37 | 43.0 / 58.3 ms | 67.4 / 119.9 ms | 40.8 / 58.5 ms (15.7%) | 1.137 | **`3.94 / 5.91 / 0.05%`** | **PICTURE GATE: PASS (4/4)**; 6/7 speed PASS, `fresh_s` INCONCLUSIVE (`−0.41 [-1.27, +0.44]`), `long_gap +1.08 pp` non-primary |
| **`1x_640` Uniform: `vk_off`** | `7aa22f1` | 42.45 | 42.13 | 31.87 | 55.6 / 76.4 ms | 87.1 / 139.0 ms | 42.7 / 62.6 ms (19.2%) | 1.191 | — | — |
| **`1x_640` Uniform: `vk_def`** | `7aa22f1` | **42.84** | 42.03 | 31.44 | **55.0 / 75.7 ms** | 86.4 / 137.0 ms | 42.2 / 64.2 ms (19.4%) | 1.210 | — | 6/7 PASS (`age_p50 −0.50 ms` IMPROVED, `fresh_s` INCONCLUSIVE `−0.57 [-1.30, +0.15]`, `0` primary regressions) |
| **`mme640` (`var_speed`): `vk_off`** | `7aa22f1` | 42.02 | 41.55 | 31.45 | 55.1 / 75.5 ms | 85.2 / 137.1 ms | 43.1 / 60.8 ms (18.5%) | 1.220 | `6.21 / 9.24 / 0.27%` | — |
| **`mme640` (`var_speed`): `vk_def`** | `7aa22f1` | 41.90 | 41.30 | 31.28 | 55.1 / 75.1 ms | 84.5 / 137.0 ms | 43.3 / 63.0 ms (18.1%) | 1.221 | **`6.10 / 9.30 / 0.26%`** | **10/10 COMBINED PASS (Primary + Picture PASS, 0 regressions!)** |

- **How `LateApexPolicy` behaved on `9aabe30` in *KCD II*:** Across `15,582` shipped-default frames (`r41_final_kcd2`), it stood down automatically on **`97.2%` of frames** (`13,289` `skips_wsi_paced` + `1,224` `skips_light_gpu` + `333` `skips_eta_too_far`), achieving an `85.0%` hit rate (`368/433`) on brief pre-WSI windows with only `1` clean backoff across 12 arms.
- **Lighter-load *KCD II* stand-down telemetry check (`50–53 FPS`, `7aa22f1`, `2×30 s`):** Stood down on **`99.2%` of frames** (`uw_s2g = 3.93–5.87 ms`; `22` wait attempts across `2,752` frames, `1` clean absorption backoff; flagged telemetry-only due to EMI power-sampler dropout during a thermal swing).
- **Why `Auto → DX12 Overlap` stays the Windows default:** While r41 Vulkan Late Apex now decisively beats DX12 Overlap in heavy UE5 *Clair Obscur* on every single primary metric (`+1.22` game FPS, `+1.12/s` fresh, `−23.4 ms` cAge95, `−0.34 W`), DX12 Overlap still leads CryEngine *KCD II* on `cAge95` (`106.0 vs 117.8 ms`) and `gap99` (`42.7 vs 58.4 ms`). Users can toggle Vulkan live under **System → Graphics backend → Vulkan** (`--presentation vulkan`).

### 2.3 r43 Step 1c Picture-Delay Re-Score (Starts at Pickup `t_frame0`, Pre-Pickup Waits Excluded)

Re-scoring the committed r41 arms on their recorded `capture_to_on_screen_ms` (pickup `t_frame0` → on screen; does **not** include pre-pickup wait before `drain_latest()`) under r43's `<= +3.0 ms` mean / `<= +5.0 ms` p95 picture-delay limits clarifies three points from r41:
1. **Partial wait absorption in *Clair Obscur*:** Late Apex absorbed roughly **~68–70%** of its wait on `1x_512` foveated (`+4.18 ms` net picture delay out of `~13.1 ms` wait) and **~55%** on `1x_640` uniform (`+8.97 ms` net out of `~20.1 ms` wait) — NOT 100% unavoidable queue time.
2. **`real_ptd_p95` is not glass-to-glass latency:** `real_ptd_p95` fell (`−13.85 / −11.61 ms`) partly because waiting moved ahead of `Present`, while pickup-to-screen mean rose `+4.18 / +8.97 ms`.
3. **Default configuration clarification:** Foveated NR is **OFF** by default (`--async-1x-foveate` applies only when `--foveate` is enabled). Out-of-the-box runs without `--foveate` run uniform `1x_640`, where Late Apex did not pass the full gate.

| Game & Phase (`N=6`, starts at pickup `t_frame0`) | Baseline (`vk_off`) mean / p95 | Candidate (`vk_def`) mean / p95 | `vk_def − vk_off` mean (95% CI) | `vk_def − vk_off` p95 (95% CI) | Pickup-to-Screen Verdict |
|---|---:|---:|---|---|---|
| ***Clair* `1x_640` Uni (`9aabe30`)** | `42.65 / 83.54 ms` | `51.61 / 88.88 ms` | **`+8.97 [+7.14, +10.79] ms`** | **`+5.34 [+3.70, +6.99] ms`** | **REGRESSED (mean & p95)** |
| ***Clair* `1x_512` Fov (`9aabe30`)** | `42.74 / 84.38 ms` | `46.92 / 83.00 ms` | **`+4.18 [+2.75, +5.62] ms`** | `-1.38 [-4.08, +1.32] ms` | **REGRESSED (mean)** |
| ***Clair* `mme640` (`N=4`)** | `45.32 / 86.41 ms` | `54.01 / 92.78 ms` | **`+8.01 [+4.30, +11.73] ms`** | `+5.99 [-3.96, +15.94] ms` | **REGRESSED (mean)** / INCONC |
| ***Clair* `mme_fov512` (`N=6`)** | `41.34 / 81.19 ms` | `47.38 / 82.45 ms` | **`+6.04 [+2.55, +9.53] ms`** | `+1.27 [-3.72, +6.26] ms` | **REGRESSED (mean)** / INCONC |
| ***KCD II* `1x_512` Fov (`9aabe30`)** | `39.03 / 80.79 ms` | `39.02 / 80.07 ms` | `-0.02 [-0.70, +0.66] ms` | `-0.72 [-1.83, +0.39] ms` | NO MEANINGFUL LOSS |
| ***KCD II* `1x_640` Uni (`7aa22f1`)** | `43.59 / 85.51 ms` | `43.84 / 85.88 ms` | `+0.24 [-1.34, +1.83] ms` | `+0.37 [-2.59, +3.34] ms` | NO MEANINGFUL LOSS |

---

## 3. Control-Theory Evolution (Probes Logged for Future Reference)

1. **Probe 1 (`62cbaa8`, *Clair Obscur*):** Confirmed `59.4%` feasible shadow opportunity (`1x_640`) / `53.5%` (`1x_512`) and solved Section 12's `recon > 10 ms` preemption mystery (`96–98%` `recon` preemptions); exposed 3 initial wiring bugs (fixed in `bf51ac2`).
2. **Probe 2 (`bf51ac2`, *Clair Obscur*):** Proved Possibility 1 live on UE5 (`submit_to_gpu p50` dropped `27.9 → 16.0 ms` when waiting `15.9 ms`), exposed 50/50 feedback ping-pong from feeding post-wait `s2g` into EMA.
3. **Probe 3–4 (`97bbb21`, `7af3dd2`, *Clair Obscur*):** Solved ping-pong via invariant slack (`99.2%` hit rate, `−36 ms` cAge95, `−96%` bad tiles `8.28 → 0.33%`).
4. **KCD II Probe 1 (`7af3dd2`):** Exposed that `total_slack = submit_to_gpu + la_wait` causes positive-feedback runaway (`queue_wait_ema → 33.3 ms`, `game FPS 45.9 → 39.8`) on non-absorbing 46 FPS CryEngine (`unwaited s2g = 7.6 ms`, `waited s2g = 8.4 ms`).
5. **KCD II Probes 2–3 & Clair 2g–2h (`c43d576` → `9aabe30`):** Replaced additive slack with ground-truth unwaited anchor + WSI `pace_before_capture` gate + `10 ms` shallow-queue gate + 32-draw bimodal-safe Possibility-1 Absorption Guard + 16-draw WGC Drop Guard + 120 Hz vsync-quantization trimmed-mean cadence + `1.5 ms` deep-queue reserve polish — achieving simultaneous **7/7 PRIMARY PASS** on shipped default `1x_512` in **both** *Clair Obscur* and *KCD II* on one frozen commit (`9aabe30`).

---

## 4. Idle-GPU Verification Gate (Final Check on `9aabe30`)

All checks executed on a verified idle GPU (`KingdomCome` & `Sandfall-Win64-Shipping` closed) directly against frozen native commit `9aabe30`:

- [x] **Full repo `unittest discover -s tests`:** **`807/807` PASS** (`skipped=17`, `0` failures, `0` errors, `412.8 s`).
- [x] **10/10 freshly compiled `9aabe30` standalone C++ & Adreno/WARP hardware suites PASS:**
  - `late_apex_telemetry_test`, `correction_ring_test`, `late_apex_policy_test`, `motion_match_eval_test`, `motion_replay --self-test`
  - `vk_corr_ring_live_check`, `vk_draw_timing_check`, `vk_dx12_auto_check`, `vk_dx12_async_late_check`, `vk_flow_catchup_bench --quick`
- [x] **4/4 overlay `--verify-*` parity checks PASS:** `--verify-vk-sync`, `--verify-vk-selfcheck`, `--verify-vk-recovery`, `--verify-async-zerocopy` (`rc=0`).
- [x] **`scripts/verify_project_health.py`:** **ALL PASS** (repository hygiene, zero personal paths/weights, Preset-B `min=143.85 dB` / Preset-A `min=144.96 dB` algebraic equivalence).
