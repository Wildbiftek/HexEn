# HexEn r37 — Background Oryon Optical Flow, Pure-Vulkan Pickup Forensics & Two-Game Live Validation

- **Branch:** `vk-r37` (base: `origin/main` `15e9cf9`, tag `portable-20261229-r36`)
- **Frozen native code commit:** `e9c8c69` (13 atomic commits ahead of `15e9cf9`, `dirty=False`)
- **Hardware & OS:** Snapdragon X2 Elite Extreme (`X2E-94-100`, Oryon Gen 3 ARM64), Adreno X2-90 (`32.0.187.1`, Vulkan `1.4.351`), Hexagon V81 (`30.0.230.10000`, QAIRT `2.53.0.261127`), Windows 11 ARM64, `2880×1800` 120 Hz HDR, unlocked on AC, PresentMon display confirmation active.
- **Sanitized committed benchmark artifacts (`228/228` live AC arms `VALID`, `0` personal paths):**
  - [docs/benchmarks/R36_STEP0_FLOW_MOTION_AUDIT.md](benchmarks/R36_STEP0_FLOW_MOTION_AUDIT.md) (Step 0 saved r36 flow/motion/stage audit + r36 dispFPS tie correction)
  - [docs/benchmarks/r37_kcd2_summary.json](benchmarks/r37_kcd2_summary.json) (162/162 live AC arms across 6 sessions; 42/42 on frozen `e9c8c69`)
  - [docs/benchmarks/r37_clair_summary.json](benchmarks/r37_clair_summary.json) (66/66 live AC arms across 3 sessions; all 66/66 on frozen `e9c8c69`)
- **Shipping r37 defaults (all with `--no-*` opt-outs):**
  - `Auto → DX12 Overlap` (DX12 renderer untouched), `1x_640` preset, `--dx12-foveate-area` **ON** (kept after Step 6 live KCD II measurement)
  - **NEW default ON:** `--vk-shed-cpu-steps` (`--no-vk-shed-cpu-steps` opt-out) — background-thread `AsyncCpuStepWorker` feeding zero-submit host-coherent SSBO flow steps to Adreno `flowCatchupPipe` whenever GPU flow steps are shed under contention
  - **Updated `--vk-dx12-input auto`:** prefers healthy DX12 Node-1 compute ahead of Tier-2 single-submit across all frame rates, with post-shedding backoff retuned to `max_miss_rate = 30%`, `max_service_p50_ms = 7.5 ms` (`--vk-dx12-input off` remains Pure Vulkan)
  - **Updated `--vk-contend-shed-flow` (ON):** now also sheds GPU flow steps whenever `--vk-framewarp` is vetoed or power-gated (`> 45 W`)
  - Kept: `--vk-pace-before-capture auto` (O(1) `w=240`), `--foveate-area` ON, `fifo_wait2`, `4 ms` Async DX12 draw wait

---

## 1. Executive Answers to the r37 Investigation Questions

1. **Did shedding hurt the picture?**
   **Yes — on steady rotating pans (`orbit dx=6`), shedding GPU flow steps raised badly-matched moving tiles by `+21.48% [+19.79, +23.16]` in *Clair Obscur* (`47.53%` with BG Option A vs `68.84%` shed-only) and `+9.48% [+5.61, +13.35]` in *KCD II* (`46.61%` vs `55.49%`); background-thread Option A (`--vk-shed-cpu-steps`, default ON) recovers that panning accuracy with zero extra GPU submits and `0/7` primary regressions in both games.**
2. **Which part of the flow work cost *KCD II* its FPS?**
   **Running the `0.20 ms` GPU flow-step work as a 2nd `VkSubmitInfo2` batch (`subs[1]`, with its own `stepDoneSem` semaphore) inside `vkQueueSubmit2` on saturated Adreno Node-0 — not the catch-up pass itself.** Disabling catch-up while keeping the `subs[1]` GPU steps (`r37_s2_gpu_nocu`) still lost **`−6.48` game FPS** (`41.13 → 34.52`) and doubled `recon > 10 ms` stalls (`15.37% → 31.34%`), whereas moving steps to CPU (`r37_s2_cpu_nocu`) kept full `41.16 FPS` and `16.61%` `recon > 10 ms`. *(Whether recording the GPU step inline inside `drawCmd` with zero 2nd batch/semaphore avoids this stall or whether the GPU step work itself is the cost is tested in r38 Step 3A.)*
3. **Which stage holds the Pure-Vulkan pickup delay, and can it be fixed without DX12?**
   **`gpu_queue_wait_ms` on Adreno Node-0.** In Pure Vulkan with shedding ON, `gpu_queue_wait_ms` accounts for **`29.28 ms` p50 / `90.62 ms` p95** of *Clair Obscur*'s `31.38 ms` total pickup (`93.3%`) and **`10.68 ms` p50 / `65.65 ms` p95** in *KCD II* (while `proxy_gpu_ms` is `0.22 ms` and idle worker wakeup is `0.02–0.03 ms`). It collapses to `0.34–0.36 ms` when routed to DX12 Node-1 compute. On Windows Adreno driver `32.0.187.1`, startup queue-family logging confirms 3 exposed queue families (`qf0[GCTSP, count=4]`, `qf1[CT, count=1]`, `qf2[S, count=1]`, all `LOW|MEDIUM|HIGH`), yet the Windows ICD still serializes `qf1` behind 3D work on WDDM Node 0 — so **it cannot be eliminated inside Pure Vulkan on this Windows driver**; whether Android/Linux Adreno Vulkan drivers schedule compute independently without this contention is **unverified** until confirmed on a real Android/Linux device report.

---

## 2. Commit Map (`vk-r37`, base `15e9cf9`)

| Step | Commit | Summary |
|---|---|---|
| Step 0 | `67bf05f` | Audited saved r36 session JSONs ([R36_STEP0_FLOW_MOTION_AUDIT.md](benchmarks/R36_STEP0_FLOW_MOTION_AUDIT.md)) and corrected r36 docs where Vulkan vs DX12 `dispFPS` (`+0.33 [−0.31, +0.97]`) was a statistical tie. |
| Step 1 | `fd47faa` | Added universal opt-in final-field motion-match evaluator (`--eval-motion-match [stride]`, `native/motion_match_eval.hpp`), verified on synthetic `tests/motion_chain_accuracy.cpp` and `tests/motion_match_eval_unit.cpp`, plus picture gate in `scripts/bench_stats.py`. |
| Steps 2 & 5 | `5082bcb` | Added Vulkan draw-stage (`flow` vs `recon`) p50/p95/`>10 ms` telemetry, `vk_flow_shed_switches` counter, optional `--vk-shed-hold-ms`, and fixed `--flow-steps cpu` early-return trap during shedding. |
| Step 3 | `2de3f70` | Added 6-stage `pickup_breakdown` telemetry (`capture_wait`, `capture_to_proxy_submit`, `gpu_queue_wait`, `proxy_gpu`, `observer_unpack`, `worker_wakeup` / `worker_wakeup_idle`, `ion_lift_cpu`), real Vulkan lifecycle stamps, and r37 benchmark phases. |
| Camera rig | `0e69f1c` | Added foreground-guarded `--camera-macro orbit` generator for repeatable steady panning tests. |
| Step 1 fix | `e68939b` | Fixed `--eval-motion-match` on Vulkan GPU flow to score against the exact drawn frame `t` (`umaProxy`) rather than the `t−1` proxy. |
| Step 3 policy | `1be0f42` | Updated `--vk-dx12-input auto` to prefer healthy DX12 Node-1 compute over Tier-2 single-submit even at `>= 42 FPS`, and retuned post-shedding `Dx12ServiceBackoff` to `max_miss_rate = 30%` / `max_service_p50_ms = 7.5 ms`. |
| Step 5 fix | `61d222e` | Allowed `--vk-contend-shed-flow` to remain active when `--vk-framewarp` is vetoed by `soc_governor` or power-gated (`> 45 W`). |
| Unit test | `b2c75bc` | Updated `tests/vk_contention_policy.cpp` Case 4 miss-rate assertion to `33.3%` (`> 30%`). |
| Option A v1 | `8d2576f` | Added `--vk-shed-cpu-steps` uploading Oryon CPU short steps (`FlowStepVec`) into a host-coherent Vulkan SSBO ring (`16 KB`/slot) read directly by `flowCatchupPipe` with `0` extra GPU submits (`allow_one_step_extrap` for 1-frame freshness). |
| Bench phase | `60f3eea` | Added 6-block `r37_step2_optA_640` paired comparison phase (`pv_shed`, `pv_optA`, `sh_shed`, `sh_optA`). |
| Option A v2 | `a25ebf3` | Offloaded Option A CPU short steps onto background `AsyncCpuStepWorker` (`~0.10 ms` NEON L0 extract on caller thread + post-present idle-window early kick; `~0.82 ms` p50 / `1.31 ms` p95 off-thread SAD), fixed `completed()` idempotency on late-draw slots, verified bit-exact parity + reset in `tests/test_flow_steps.cpp`. |
| Promotion | `e9c8c69` | **Frozen native commit:** Promoted `--vk-shed-cpu-steps` to default ON (`--no-vk-shed-cpu-steps` opt-out; forwarded in `scripts/run_universal_overlay.py`). |
| Artifacts | `344960b` | Committed sanitized `docs/benchmarks/r37_kcd2_summary.json` and `docs/benchmarks/r37_clair_summary.json` (`228/228 VALID`, `0` personal paths). |

---

## 3. Diagnostic Findings (Steps 0–6)

### Step 2 — Flow Dissection (`r37_kcd2_step2_flow`, `0e69f1c`, 6×30 s, `orbit dx=6`)
| Arm (`1x_640`, Pure Vulkan, `pb off`) | Backend / Steps rec | Game FPS | dispFPS | fresh/s | `age95` / `cAge95` (ms) | `recon > 10 ms` | `badMov %` | `J/disp` |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| `r37_s2_shed` (shed ON) | `gpu_qcom_v1` / `6.0` | **`41.13`** | **`42.12`** | **`28.93`** | `139.0 / 194.0` | **`15.37%`** | `22.59%` | **`1.219`** |
| `r37_s2_noshed` (r35 flow + catchup) | `gpu_qcom_v1` / `928.0` | `33.64` (`−7.51`) | `34.06` (`−8.10`) | `23.31` (`−5.40`) | `167.5 / 247.5` | `31.81%` | `42.83%`* | `1.481` |
| `r37_s2_gpu_nocu` (GPU steps, no catchup) | `gpu_qcom_v1` / `968.5` | `34.52` (`−6.48`) | `34.86` (`−7.00`) | `23.89` (`−4.92`) | `165.6 / 238.2` | `31.34%` | `20.93%` | `1.442` |
| **`r37_s2_cpu_nocu`** (CPU steps, no catchup) | **`cpu` / `1,223.5`** | **`41.16`** (NML) | **`41.87`** (NML) | **`28.96`** (NML) | `141.8 / 195.1` | **`16.61%`** | `22.68%` | **`1.228`** (NML) |

*\*Before `e68939b`, `noshed` scored against the lagged `t−1` readback proxy; `e68939b` fixed Vulkan MME to always score against exact drawn frame `t` (`umaProxy`), used in all Option A and Step 7 runs below.*

### Option A — Inline (`60f3eea`) vs Background-Thread `AsyncCpuStepWorker` (`a25ebf3` / `e9c8c69`, 6×30 s, `orbit dx=6`)
- Inline Option A (`60f3eea`) ran `observe_cpu_rgba16f` (`1.01 ms` p50 / `1.84 ms` p95) on the main render thread, cutting `badMov` by `−11.0%` but causing 5 timing regressions (`age50 +1.69 ms`, `cAge95 +3.10 ms`, `pickup +1.28 ms`).
- Offloading to **`AsyncCpuStepWorker`** (`a25ebf3`, `~0.10 ms` NEON extract on caller + post-present idle-window early kick) eliminated all 5 regressions on Shipped Defaults:
  - ***KCD II* (`a25ebf3`, `r37_oa_sh_optA` vs `r37_oa_sh_shed`):** **`badMov 55.49% → 46.61%` (`−9.48% [−13.35, −5.61]` IMPROVED)**, **`0/32` regressions** (`game_fps 41.85→41.89` NML, `dispFPS 41.03→40.91` NML, `age95 76.62→76.75 ms` NML, `pickup50 10.93→10.66 ms`). On Pure Vulkan (`pv_optA` vs `pv_shed`): `badMov 64.97% → 53.83%` (`−10.76%` IMPROVED), `gaveUp 2.00% → 1.58%` (`−0.32%` IMPROVED), with `dispFPS −0.79 [−1.50, −0.09]` / `J/disp +0.027 [+0.006, +0.048]` `REGRESSED` across the 42 FPS Tier-2 hysteresis edge (`T2 80.2% → 67.5%`).
  - ***Clair Obscur* (`e9c8c69`, `r37_oa_sh_optA` vs `r37_oa_sh_shed`):** **`badMov 68.84% → 47.53%` (`−21.48% [−23.16, −19.79]` IMPROVED)**, **`0/7` primary regressions** (`game_fps 23.80→23.79` NML, `dispFPS 24.34→24.33` NML, `J/disp 1.923→1.930` NML, `gpu_w −0.043 W` IMPROVED; only secondary `vk_dx12_service_p50 +0.037 ms`). On Pure Vulkan (`pv_optA` vs `pv_shed`): **`badMov 71.47% → 55.83%` (`−14.95% [−16.60, −13.30]` IMPROVED)**, **`0/32` regressions**.

### Step 3 — 6-Stage Pure-Vulkan Pickup Breakdown (Medians across 6 blocks on `e9c8c69`, p50 / p95 ms)
| Game & Arm (`7a`, `1x_640`) | `capture_wait` | `cap→submit` | **`gpu_queue_wait`** | `proxy_gpu` | `obs_unpack` | `wakeup` (`idle`) | `ion_lift_cpu` | **Total pickup** |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| ***Clair Obscur* `vk_off` (Pure VK)** | `4.94 / 60.80` | `0.26 / 0.72` | **`29.28 / 90.62`** | `0.22 / 0.26` | `0.17 / 0.35` | `0.06 (0.02)` | `1.19 / 2.06` | **`31.38 / 95.35`** |
| ***Clair Obscur* `vk_ship` (DX12 Node-1)** | `3.04 / 34.20` | `0.18 / 0.51` | **`0.34 / 5.32`** | `1.54 / 3.65` | `0.17 / 0.36` | `0.01 (0.01)` | `1.23 / 2.14` | **`2.38 / 23.23`** |
| ***KCD II* `vk_off` (Pure VK)** | `9.21 / 34.47` | `6.19 / 9.90` | **`10.68 / 65.65`** | `0.22 / 0.25` | `0.21 / 0.49` | `5.38 (0.03)` | `1.22 / 2.11` | **`27.62 / 74.28`** |
| ***KCD II* `vk_ship` (DX12 Node-1)** | `8.38 / 35.75` | `0.17 / 0.55` | **`0.36 / 0.64`** | `2.51 / 4.62` | `0.18 / 0.33` | `7.70 (0.02)` | `1.04 / 2.04` | **`11.67 / 25.42`** |

- **Step 3 *KCD II* 6-arm matrix (`r37_step3_pickup_640`, `0e69f1c`):** With shedding ON, `r37_s3_on_pboff` and `r37_s3_on_pbon` BOTH **passed 7/7 primary** vs `r37_s3_off_t2a` (`fresh/s +3.08/+3.22`, `age95 −52.6/−56.0 ms`, `cAge95 −40.7/−51.8 ms`, `gap95 −8.2/−8.7 ms`, `game_fps +0.49/+1.14`, `dispFPS` & `J/disp` `NML`), whereas `r37_s3_auto_t2b` (under the old 9.5% threshold) backed off at 12.9% misses (`dx12=7.2%`) and regressed `dispFPS −0.75`. This directly justified `1be0f42` (prefer healthy DX12 input over Tier-2 + retune post-shedding backoff to `30%`).

### Step 4, Step 5 & Step 6 Diagnostics (`0e69f1c`)
- **Step 4 — Pacing (`r37_step4_pace_640`, 4×90 s *KCD II*, Pure Vulkan + shed):** `pb_auto` (`96.7%` active) and `pb_on` (`100%`) both **IMPROVED** `game_fps` (`+1.44` / `+1.82`), `age95` (`−16.9` / `−19.6 ms`), and `cAge95` (`−14.7` / `−15.4 ms`) with `0` regressions (`dispFPS` / `gap95` / `J/disp` `INCONCLUSIVE` at `N=4`). `--vk-pace-before-capture auto` remains **default ON**.
- **Step 5 — Shedding switch count & Framewarp (`r37_step5_framewarp_640`):**
  - Across all 228 arms, `vk_flow_shed_switches` median was **`1.0` per run** (zero flapping; `--vk-shed-hold-ms` remains opt-in `0` default).
  - Leaving `--vk-framewarp` ON in >45 W *KCD II* before `61d222e` disabled shedding (`shed=0%`) and **REGRESSED 7/7 primary** (`game_fps −7.31`, `dispFPS −7.80`, `fresh_s −5.00`, `cAge95 +54.2 ms`, `J/disp +0.262`) for `0` fills. Commit `61d222e` fixed shedding to stay ON whenever Framewarp is vetoed or power-gated.
- **Step 6 — DX12 `--dx12-foveate-area` (`r37_kcd2_step6_dx12_fov`, 6×30 s, `2x_512_640 --foveate balanced`, faster `e27fa35` shader):** `fresh_s` (`+0.08`), `age95` (`+1.74 ms`), `cAge95` (`+0.06 ms`), and `J/fresh` (`−0.002`) passed `NO MEANINGFUL LOSS`, `gpu_w` `IMPROVED` (`−0.15 W`), `gap95` was `INCONCLUSIVE`, and `game_fps` (`−1.01 [−1.49, −0.53]`), `dispFPS` (`−0.96 [−1.40, −0.52]`), and `J/disp` (`+0.025 [+0.009, +0.042]`) were `REGRESSED`. Per explicit user approval, `--dx12-foveate-area` stays **default ON** (`--no-dx12-foveate-area` opt-out) for `−92.2%` edge shimmer suppression.

---

## 4. Complete Frozen `e9c8c69` Step 7 Tables (6 Mirrored Blocks Each)

### Game A: *Clair Obscur: Expedition 33* (UE5, `2880×1800` HDR 120 Hz, AC, `e9c8c69`, `dirty=False`)
| Suite & Arm | Game FPS | dispFPS | fresh/s | age p50 / p95 (ms) | cAge p95 (ms) | gap p95 / p99 (ms) | Long gap `>1.5×` | pickup p50 (ms) | J/disp | Bad Mov % / Still % / GaveUp % | Shed % (`sw`) | DX12 % (`late%`, `bo`) | Pacing % |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| **7a Async `1x_640` (6×30 s, `orbit`, MME)** | | | | | | | | | | | | | |
| `vk_off` (`--vk-dx12-input off`) | 23.80 | 24.00 | 14.65 | 91.18 / 158.76 | 247.38 | 78.35 / 113.00 | 13.54% | 31.38 | 1.967 | 55.13 / 5.57 / 3.41 | 98.7% (1) | 0.0% (n/a, 0) | 83.0% |
| **`vk_ship` (r37 defaults)** | **23.75** | **24.26** | **21.54** | **49.09 / 88.80** | **177.82** | **70.61 / 104.25** | **8.63%** | **2.38** | **1.935** | **47.28 / 0.46 / 0.21** | 98.7% (1) | **98.7%** (1.9%, **0**) | 10.9% |
| `dx12_overlap` | **24.73** | 23.71 | 15.77 | 88.81 / 206.00 | 290.54 | 81.74 / 117.23 | 11.96% | 21.53 | 1.970 | 12.46* / 0.14* / 3.88 | n/a | n/a | n/a |
| **7b Async `1x_640` long (6×90 s, still)** | | | | | | | | | | | | | |
| `vk_off` (`--vk-dx12-input off`) | 24.48 | 24.37 | 15.43 | 88.11 / 155.67 | 242.06 | 75.91 / 110.60 | 13.44% | 30.96 | 1.983 | n/a | 99.6% (1) | 0.0% (n/a, 0) | 82.2% |
| **`vk_ship` (r37 defaults)** | **24.55** | **24.71** | **22.01** | **46.70 / 88.72** | **190.30** | **71.92 / 109.53** | **8.79%** | **2.65** | **1.968** | n/a | 99.6% (1) | **99.6%** (0.9%, **0**) | 5.1% |
| **7c Sync `1x_384` (6×30 s, still)** | | | | | | | | | | | | | |
| `vk_ship` (r37 defaults) | 24.12 | 24.52 | 23.95 | 14.62 / 37.54 | 136.26 | 59.78 / 102.72 | 6.22% | n/a | 1.852 | n/a | 0.0% (0) | 98.9% (0.0%, 0) | 0.0% |
| **`dx12_sync`** | **25.61** | **25.84** | **25.37** | **12.25 / 14.39** | **81.54** | **56.02 / 74.23** | 7.82% | n/a | **1.786** | n/a | n/a | n/a | n/a |

### Game B: *Kingdom Come: Deliverance II* (CryEngine, `2880×1800` HDR 120 Hz, AC, `e9c8c69`, `dirty=False`)
| Suite & Arm | Game FPS | dispFPS | fresh/s | age p50 / p95 (ms) | cAge p95 (ms) | gap p95 / p99 (ms) | Long gap `>1.5×` | pickup p50 (ms) | J/disp | Bad Mov % / Still % / GaveUp % | Shed % (`sw`) | DX12 % (`late%`, `bo`) | Pacing % |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| **7a Async `1x_640` (6×30 s, `orbit`, MME)** | | | | | | | | | | | | | |
| `vk_off` (`--vk-dx12-input off`) | 41.88 | 41.26 | 28.48 | 76.12 / 125.59 | 182.96 | 53.42 / 72.23 | 25.55% | 27.62 | 1.272 | 51.05 / 3.66 / 1.85 | 99.3% (1) | 0.0% (n/a, 0) | 90.1% |
| **`vk_ship` (r37 defaults)** | 41.53 | 40.69 | **30.79** | **55.64 / 78.47** | **145.46** | **51.34 / 71.03** | **20.89%** | **11.67** | 1.294 | **47.73 / 2.12 / 0.96** | 99.3% (1) | **99.3%** (7.2%, **0**) | 89.9% |
| **`dx12_overlap`** | **46.22** | **44.77** | **34.84** | 55.86 / 75.48 | **118.75** | **40.08 / 53.06** | **11.11%** | 13.39 | **1.200** | 3.99* / 0.32* / 1.25 | n/a | n/a | n/a |
| **7b Async `1x_640` long (6×90 s, still)** | | | | | | | | | | | | | |
| `vk_off` (`--vk-dx12-input off`) | 46.14 | **44.92** | 29.43 | 70.01 / 116.54 | 168.76 | 40.69 / 58.09 | 32.66% | 26.43 | **1.112** | n/a | 99.8% (1) | 0.0% (n/a, 0) | 97.0% |
| **`vk_ship` (r37 defaults)** | 44.98 | 43.34 | **30.80** | **49.58 / 70.63** | **136.31** | 41.61 / 67.00 | 30.81% | **9.64** | 1.159 | n/a | 99.8% (1) | **99.8%** (9.3%, **0**) | 96.9% |
| **7c Sync `1x_384` (6×30 s, still)** | | | | | | | | | | | | | |
| `vk_ship` (r37 defaults) | 42.64 | 43.05 | 42.30 | 14.44 / 44.28 | 108.66 | 45.22 / 67.31 | 19.05% | n/a | 1.046 | n/a | 0.0% (0) | 99.4% (0.0%, 0) | 0.0% |
| `dx12_sync` | **51.76** | 41.11 | 40.75 | **12.18 / 20.34** | **60.11** | 46.43 / 51.48 | 18.79% | n/a | 1.154 | n/a | n/a | n/a | n/a |

*\*DX12 MME evaluates against `t−1` readback proxy while Vulkan evaluates against exact drawn frame `t` (`umaProxy`).*

---

## 5. Every `REGRESSED` & `INCONCLUSIVE` Result (Full Disclosure)

Fixed pre-declared limits: `game_fps` 3%, `gap_p95` 3 ms, `age_p95` & `cAge_p95` 5 ms, `J/disp` 3%, `dispFPS` 3%, `fresh/s` 3%; picture limit: `mme_bad_moving_pct` 1.0%.

| Comparison | Commit | Primary Gate | Primary `IMPROVED` | Primary `NO MEANINGFUL LOSS` | Primary `REGRESSED` (mean `[95% CI]`) | Primary `INCONCLUSIVE` (mean `[95% CI]`) |
|---|---|---|---|---|---|---|
| **Clair Obscur `7a` `vk_ship` vs `vk_off`** | **`e9c8c69`** | **PASS (7/7 + Pic)** | `fresh_s` (+6.83), `age95` (−68.20), `cAge95` (−67.88), `gap95` (−7.74), `dispFPS` (+0.30), `J/disp` (−0.028); Pic: `badMov` (−7.50%) | `game_fps` (−0.08) | **None** *(sec: `npu_w` +0.30 W, `acq95` +0.09 ms)* | **None** |
| **Clair Obscur `7b` (6×90 s) `vk_ship` vs `vk_off`** | **`e9c8c69`** | **PASS (7/7)** | `fresh_s` (+6.57), `age95` (−65.74), `cAge95` (−57.25), `gap95` (−3.89), `dispFPS` (+0.34) | `game_fps` (+0.05), `J/disp` (−0.011) | **None** *(sec: `npu_w` +0.36 W, `acq95` +0.09 ms)* | **None** |
| **Clair Obscur `7a` `vk_ship` vs `dx12`** | **`e9c8c69`** | **Mixed** | `fresh_s` (+4.79), `age95` (−99.71), `cAge95` (−92.95), `gap95` (−9.01) | `dispFPS` (+0.36 `[−0.31, +1.02]`), `J/disp` (−0.021) | **`game_fps` (−0.95 `[−1.13, −0.77]`)** *(sec: `badMov` +34.8%* `t` vs `t−1`)* | **None** |
| **Clair Obscur `7c` `dx12` vs `vk_ship`** | **`e9c8c69`** | **PASS (7/7 DX12)** | **All 7/7:** `fresh_s` (+1.36), `age95` (−24.50), `cAge95` (−55.50), `gap95` (−5.75), `dispFPS` (+1.37), `game_fps` (+1.53), `J/disp` (−0.075) | None | None *(sec: `soc_w` +0.61 W, `drop%` +0.27%)* | None |
| **KCD II `7a` `vk_ship` vs `vk_off`** | **`e9c8c69`** | **PASS (7/7 + Pic)** | `fresh_s` (+2.03), `age95` (−47.14), `cAge95` (−37.77); Pic: `badMov` (−3.18%) | `gap95` (−1.06), `dispFPS` (−0.62), `game_fps` (−0.31), `J/disp` (+0.022) | **None** *(sec: `npu_w` +0.31 W, `acq95` +0.02 ms)* | **None** |
| **KCD II `7b` (6×90 s) `vk_ship` vs `vk_off`** | **`e9c8c69`** | **FAIL (5/7)** | `fresh_s` (+1.31), `age95` (−45.91), `cAge95` (−33.11) | `gap95` (+0.34), `game_fps` (−1.04) | **`dispFPS` (−1.47 `[−1.74, −1.20]` vs `1.35`), `J/disp` (+0.043 `[+0.033, +0.053]` vs `0.033`)** *(sec: `gap99` +6.36 ms)* | **None** |
| **KCD II `7a` `vk_ship` vs `dx12`** | **`e9c8c69`** | **FAIL (DX12 leads)** | None *(sec: `gpu_w` −0.68 W, `pickup50` −1.73 ms)* | `age95` (+2.89) | **`fresh_s` (−4.08), `cAge95` (+26.53), `gap95` (+11.12), `dispFPS` (−4.08), `game_fps` (−4.68), `J/disp` (+0.093)** | None |
| **KCD II `7c` `dx12` vs `vk_ship`** | **`e9c8c69`** | **INC (3/7 DX12)** | `age95` (−23.39), `cAge95` (−46.66), `game_fps` (+9.15) | None | None *(sec: `soc_w` +1.78 W, `gpu_w` +1.05 W, `drop%` +0.25%)* | **`fresh_s` (+1.22), `gap95` (−2.16), `dispFPS` (+0.96), `J/disp` (+0.028)** |
| **Clair BG OptA `sh_optA` vs `sh_shed`** | **`e9c8c69`** | **Pic WIN / 0 Reg** | Pic: **`badMov` (−21.48 `[−23.16, −19.79]`)** *(sec: `gpu_w` −0.043 W)* | `dispFPS` (−0.01), `game_fps` (−0.01), `J/disp` (+0.004) | **None** *(sec: `dx12_svc50` +0.037 ms)* | `fresh_s` (−0.20), `age95` (−0.61), `cAge95` (+3.17), `gap95` (+1.84) |
| **Clair BG OptA `pv_optA` vs `pv_shed`** | **`e9c8c69`** | **Pic WIN / 0 Reg** | Pic: **`badMov` (−14.95 `[−16.60, −13.30]`)** *(sec: `gpu_w` −0.097 W)* | `gap95`, `dispFPS`, `game_fps`, `J/disp` | **None (`0/32`)** | `fresh_s` (−0.03), `age95` (+1.69), `cAge95` (+2.58) |
| **KCD II BG OptA `sh_optA` vs `sh_shed`** | **`a25ebf3`** | **Pic WIN / 0 Reg** | Pic: **`badMov` (−9.48 `[−13.35, −5.61]`)** | `age95` (+0.54), `dispFPS` (−0.22), `game_fps` (−0.16) | **None (`0/32`)** | `fresh_s` (−0.17), `cAge95` (+0.92), `gap95` (+0.62), `J/disp` (+0.021) |
| **KCD II BG OptA `pv_optA` vs `pv_shed`** | **`a25ebf3`** | **Pic WIN / 2 Reg** | Pic: **`badMov` (−10.76 `[−14.18, −7.34]`)**, `gaveUp` (−0.32%) | `age95` (−1.40) | **`dispFPS` (−0.79 `[−1.50, −0.09]`), `J/disp` (+0.027 `[+0.006, +0.048]`)** | `fresh_s`, `cAge95`, `gap95`, `game_fps` |
| KCD II Step 2 `gpu_nocu` vs `shed` | `0e69f1c` | **FAIL (0/7)** | None *(sec: `gpu_w` −0.08 W)* | None | **All 7/7:** `game_fps` (−6.48), `dispFPS` (−7.00), `fresh_s` (−4.92), `age95` (+22.2), `cAge95` (+41.9), `gap95` (+15.5), `J/disp` (+0.223) | None |
| KCD II Step 5 `fw_on` vs `fw_off` (pre-fix) | `0e69f1c` | **FAIL (0/7)** | None | None | **All 7/7:** `game_fps` (−7.31), `dispFPS` (−7.80), `fresh_s` (−5.00), `age95` (+32.8), `cAge95` (+54.2), `gap95` (+8.3), `J/disp` (+0.262) | None |
| KCD II Step 6 `--dx12-foveate-area` | `0e69f1c` | **FAIL (3/7)** | None *(sec: `gpu_w` −0.15 W)* | `fresh_s` (+0.08), `age95` (+1.74), `cAge95` (+0.06) | **`game_fps` (−1.01 `[−1.49, −0.53]`), `dispFPS` (−0.96 `[−1.40, −0.52]`), `J/disp` (+0.025 `[+0.009, +0.042]`)** | `gap95` (+0.34 `[−2.53, +3.21]`) |

---

## 6. Offline & Idle-GPU Hardware Sanity Gate (`e9c8c69`, All PASS)

- **4/4 `--verify-*` parity self-checks:** `--verify-sync-selfcheck`, `--verify-sync-sdr`, `--verify-vk-selfcheck`, `--verify-vk-sync` (`0` ION u16 diffs, `0` slot collisions).
- **5/5 Idle-GPU Adreno X2-90 + WARP Hardware Sanity Suites (`56.4 s` total):**
  1. `test_vk_draw_timing_check`: Calibrated GPU (`0.34 / 0.44 / 0.42 ms`) & fence fallback (`0.52 / 0.60 / 0.44 ms`) across `24 / 60 / 120 FPS`, `tier=0`, `nonZero=0`.
  2. `test_vk_dx12_auto_check`: `5/5` fault fallbacks (`0.000000` RMS), inactive auto delta `+0.100 ms`, activation `139 ms`, cooldown return `200 ms`, Step 3 routing verified.
  3. `test_vk_dx12_async_late_check`: `5/60/90 ms` delayed & `340 ms` stuck jobs, alternating flicker `0.000000`, `6/6` `fifo_wait2` early pickup cases, `240/240` Adreno GPU timestamps, `0` backoff trips, non-front lease release `3/3`.
  4. `test_vk_present_pacing_check`: `fifo_wait2`, hidden-cap `fifo_fence2`/`fifo_fence1`, fill `presentId` isolation, `pace_before_capture` + runtime toggle + stop-slice abort, `fast_counters=0.000004 ms/call`.
  5. `test_vk_dx12_wait_cases`: Cases A–D lockless wait concurrency, WARP `0–20 ms` delayed timer (`0` trips), `fast_stats()` `8,620×` parity.
- **Unit tests & repo hygiene:** `test_display_confirm` (14/14), `test_flow_steps` (7/7 incl. `AsyncCpuStepWorker` bit-exact parity + reset), `test_vk_contention_policy`, `test_soc_governor`, `test_motion_chain_accuracy_smoke`, `test_motion_match_eval_unit`, `test_vk_flow_steps_parity_smoke`, `test_vk_flow_catchup_smoke`, and `scripts/verify_project_health.py` — **ALL PASS**.

---

## 7. Coverage Matrix & Leads That Turned Out Wrong

- **Run live on frozen `e9c8c69` (`dirty=False`):** *Clair Obscur* `7a` (6×30 s), `7b` (6×90 s), `7c` (6×30 s), BG Option A gate (6×30 s) — **66/66 VALID**; *KCD II* `7a` (6×30 s), `7b` (6×90 s), `7c` (6×30 s) — **42/42 VALID**.
- **Run live on pre-freeze diagnostic commits:** *KCD II* BG Option A (`a25ebf3`, 24/24 VALID, functionally identical to `e9c8c69` default ON), Step 2 flow dissection (`0e69f1c`, 24/24), Steps 3–5 diagnostics (`0e69f1c`, 60/60), Step 6 DX12 foveate-area (`0e69f1c`, 12/12).
- **Not run live:** Low-settings `60+ FPS` light-load shedding oscillation test (covered offline via `vk_draw_timing_check` + `vk_dx12_auto_check` and confirmed `1` switch/arm in all 228 live arms), and post-`61d222e` `--vk-framewarp` live re-run in *KCD II* (verified directly via `soc_governor` / shedding predicate unit coverage).
- **Leads that turned out wrong:**
  1. **Shedding oscillating twice per second without a hold time:** **Wrong.** Live `vk_flow_shed_switches` was `1.0` per arm across all 228 arms (one clean transition when game load begins, zero flapping).
  2. **Catch-up shader or `stepDoneSem` wait causing *KCD II*'s `-7 FPS` stall:** **Wrong.** `r37_s2_gpu_nocu` removed catch-up and `stepDoneSem` wait on draw entirely yet still lost `−6.48 FPS`; the `subs[1]` GPU flow-step batch (with its `stepDoneSem` signal) on Adreno Node-0 caused the stall (r38 Step 3A isolates inline `drawCmd` vs `subs[1]`).
  3. **DX12 input staying harmful in *KCD II* Async after r36 shedding:** **Wrong.** Before shedding (r35, 33 FPS), DX12 input regressed *KCD II*; after r36 shedding removed Node-0 flow contention (42+ FPS), DX12 Node-1 compute passed **7/7 primary** (`+3.22 fresh/s`, `−56.0 ms` age95, `+1.14` game FPS).
  4. **Inline CPU steps being cheap enough on the main thread:** **Wrong.** Even `1.01 ms` p50 on the render thread regressed `age50` / `cAge95` / `pickup` in *KCD II*; moving SAD to background `AsyncCpuStepWorker` with post-present early kick eliminated all 5 regressions.
