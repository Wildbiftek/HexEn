# HexEn r36 — Contention Flow Shedding, O(1) Telemetry, Adaptive Pacing & Two-Game Live Validation

- **Branch:** `vk-r36` (base: `origin/main` `636ced7`, tag `portable-20261228-r35`)
- **Frozen native code commit:** `9ecbc76` (14 atomic commits ahead of `636ced7`, `dirty=False`)
- **Hardware & OS:** Snapdragon X2 Elite Extreme (`X2E-94-100`, Oryon Gen 3 ARM64), Adreno X2-90 (`32.0.187.1`, Vulkan `1.4.351`), Hexagon V81 (`30.0.230.10000`, QAIRT `2.53.0.261127`), Windows 11 ARM64, `2880×1800` 120 Hz HDR, unlocked on AC, PresentMon display confirmation active.
- **Sanitized committed benchmark artifacts:**
  - [docs/benchmarks/R35_KCD2_STEP0_TIER_AUDIT.md](benchmarks/R35_KCD2_STEP0_TIER_AUDIT.md) (44-arm saved r35 *KCD II* tier audit)
  - [docs/benchmarks/r36_kcd2_summary.json](benchmarks/r36_kcd2_summary.json) (116 live AC arms + 30 s no-overlay baseline + 8,169 traced GPU draw frames)
  - [docs/benchmarks/r36_clair_summary.json](benchmarks/r36_clair_summary.json) (92 live AC arms including 44 frozen-build `9ecbc76` arms)
- **Shipping r36 defaults (all with `--no-*` opt-outs):**
  - `Auto → DX12 Overlap` (DX12 overlap scheduler untouched), `1x_640` preset
  - Windows Vulkan: `--vk-dx12-input auto` (`copy`, `--vk-dx12-async-wait 4`, X1 included; `--vk-dx12-input off` for Pure Vulkan), `--vk-present-mode fifo_wait2`, `120 / 9.5%` backoff
  - **NEW default ON:** `--vk-contend-shed-flow` (`--no-vk-contend-shed-flow` opt-out)
  - **NEW default ON:** `--vk-pace-before-capture auto` (O(1) `w=240`, `--no-vk-pace-before-capture` / `--vk-pace-before-capture off` opt-out)
  - **NEW default ON:** `--dx12-foveate-area` (halved-cost single-loop border shader, `--no-dx12-foveate-area` opt-out), alongside `--foveate-area` ON on Vulkan

---

## 1. Commit Map (`vk-r36`, base `636ced7`)

| Step / Track | Commit | Summary |
|---|---|---|
| Track 1 | `08ff211` | Non-blocking `completed_flow_step(..., 0ull)` poll, restricted `audit_chain_color_check()` to `chain_record_only`, added zero-rebuild `--vk-contend-shed-flow` (suspends GPU flow-step compute + `flowCatchup` while Tier ≥ 1 contention is active) and diagnostic `--no-vk-tile-mem`. |
| Track 2 | `3b6b5d6` | Runtime `set_pace_before_capture(bool)`, `--vk-pace-before-capture off\|auto\|on`, `--vk-pace-before-wait-bonus`, initial `PaceBeforePolicy`. |
| Track 3 | `cf5b4cf` | Continuous per-cell `--dx12-foveate-area` box filter in `native/hybrid_shader.hpp` & `native/dx12_hybrid.hpp` + Adreno X2-90 parity/flicker gate (`tests/dx12_foveate_area_bench.cpp`). |
| Bench | `c931814` | Added `r36_kcd2_gap`, `r36_clair_cliff`, and `r36_dx12_fov_area` phases + telemetry extraction to `scripts/bench_r32_live_ac.py`. |
| Step 0 | `f3d0c87` | Committed 44-row saved r35 *KCD II* tier-share audit ([R35_KCD2_STEP0_TIER_AUDIT.md](benchmarks/R35_KCD2_STEP0_TIER_AUDIT.md)). |
| Step 1 | `1cecbdb` | Removed per-frame stats sorting from `dx12_input_stats()` and `present_pacing_stats()`; added O(1) `fast_stats()` / `pace_before_capture_wait_count()`, RAII `VkStatsScopeGuard`, and pre-`vk.reset()` snapshots (`tests/vk_stats_perf_check.cpp`). |
| Step 2 | `2411594` | Fixed Tier 2 FPS gate honest cadence (`honest_source_fps(dt_total_ms, dropped_frames)`), unconditionally requesting `captured_source_ms` for Vulkan policy and logging `vk_gate_fps_ewma`/`mean`/`p50`/`dropped_adjusted`. |
| Step 5a | `8fe3d7f` | Replaced `w=64` sorting in `PaceBeforePolicy` with pure O(1) `uint8_t` `over5_ring_` (`window_size=240`, `min_enter_frames=120`, `15% on / 8% off`, `12%` backed-off enter, `2 s / 5 s` dwell); added Adreno runtime OFF→ON→OFF test (`tests/vk_present_pacing_check.cpp`: `16/16` exact waits, `0` skips, `0` double-waits). |
| Steps 3/4/6 | `5a7b2ac` | Added `--vk-tier2-gate auto\|nogate\|block`, `--vk-no-npu`, unconditional `proxy_piggybacked`/`proxy_early` single-submit counters, `long_gap_share_pct` (`> 1.5×` median gap) + `gap_p99_ms` + tier shares + `gate_fps_p50`, and phases `r36_step3_tier2`, `r36_step3_tier2_clair`, `r36_step4_isolate`, `r36_step5_kcd2_2x2`. |
| Promo 1 | `6a43b62` | Promoted `--dx12-foveate-area` to default ON (`--no-dx12-foveate-area` opt-out; forwarded in `scripts/run_universal_overlay.py`, unit-tested in `tests/test_dx12_area_and_wide8.py`). |
| Bench fix | `2d7b72a` | Fixed `--foveate balanced` CLI syntax in `r36_dx12_fov_area`. |
| Promo 2 | `d3ebd9f` | Promoted `--vk-contend-shed-flow` to default ON (`--no-vk-contend-shed-flow` opt-out; pinned `--no-vk-contend-shed-flow` on r35 baseline arms). |
| Track 3b | `e27fa35` | Replaced 5× inlined `accumBoxExactDx12` in `sampleMidBoxDx12` with a single 1..4-rect loop and lowered `areaMidTex` interior threshold (`>= 2 → >= 1` tile): cut Adreno X2-90 GPU cost **−44% to −55%** at bit-equivalent parity. |
| Promo 3 | `9ecbc76` | **Frozen native commit:** Promoted `--vk-pace-before-capture auto` (O(1) `w=240`) to default ON (`--no-vk-pace-before-capture` / `--vk-pace-before-capture off` opt-out). |

---

## 2. Step-by-Step Findings

### Step 0 — Saved r35 *KCD II* Tier-Share Audit
- **Result:** Confirmed the correlation between Tier 2 (`single-submit`) share and game FPS within the same *KCD II* session was **inverted**: `r = -0.71` across `r35_7a` Pure Vulkan (`b1/b6` at `32.8–33.0 FPS` had `50.7–52.4%` Tier 2; `b3/b4` at `34.0–34.5 FPS` had `32.9–36.8%`), `r = -0.79` across `r35_7d`, and `r = -0.72` across all 26 non-forced-DX12 Async arms (`r = +0.67` against `wait > 5 ms` share). *KCD II* was not starved out of Tier 2 by the 42 FPS gate; bursty WGC intervals already pushed it into Tier 2 on `31–52%` of frames.

### Step 1 — Zero-Sort O(1) Telemetry Hot Path (`1cecbdb`, `8fe3d7f`)
- **Hardware measurement on Snapdragon X2 Elite Extreme (4,096 samples, `tests/vk_stats_perf_check.cpp`):**
  - `Dx12ComputeInputProducer::fast_stats()`: **`0.000011 ms/call`** (vs `0.065–0.075 ms` 2-sort / `~0.14 ms` legacy 4-sort — **5,871× to 9,838× faster**, `< 0.02 ms` target met by > 1,800×).
  - `VulkanApex::pace_before_capture_wait_count()` / fast counters: **`0.000005 ms/call`** (vs `0.17–0.20 ms` 4-sort / `~0.34–0.40 ms` legacy 8-sort).
  - Replay trace parity: identical `Dx12ServiceBackoff` decisions and identical session-end percentiles before and after; RAII `VkStatsScopeGuard` snapshots stats before every `vk.reset()` including fault paths.

### Step 2 & Step 3 — Honest Gate FPS & Tier 2 Single-Submit Experiment (`2411594`, `5a7b2ac`)
- **One-sentence verdict:** **No — single-submit does not explain *KCD II*'s missing FPS; forcing Tier 2 (`nogate`) regressed *KCD II* by `−2.59` game FPS and `+8.01 ms` age95 while blocking Tier 2 (`block`) gained `+1.70` game FPS and cut age95 by `−40.35 ms`.**
- In *KCD II* (`r36_step3_tier2_640`, 6×30 s, Pure Vulkan without flow shedding):
  - `nogate` (99.5% Tier 2, 99.2% single-submit) vs `auto` (35.6% Tier 2): **REGRESSED** on 14 metrics (`game_fps −2.59 [−3.15, −2.02]`, `dispFPS −2.62`, `fresh_s −0.92`, `age95 +8.01 ms`, `cAge95 +11.10 ms`, `pickup50 +39.03 ms`, `J/disp +0.11`).
  - `block` (0.0% Tier 2) vs `auto`: **IMPROVED** `game_fps +1.70 [+0.37, +3.02]`, `dispFPS +1.74`, `age95 −40.35 ms`, `cAge95 −37.85 ms`, `long_gap −9.94%`, `pickup50 −13.01 ms`, `J/disp −0.06` (`fresh_s` & `gap95` `INCONCLUSIVE`; `gap99 +1.76 ms` & `npu_w +0.19 W` secondary `REGRESSED`).
- In *Clair Obscur* (`r36_step3_tier2_clair_640`, 6×30 s): `auto` stayed `99.3%` Tier 1 (`0.0%` Tier 2); forcing `nogate` (`99.3%` Tier 2) **REGRESSED** `age95 +11.86 [+0.21, +23.51] ms`, `cAge95 +18.59 [+2.43, +34.75] ms`, and `pickup50 +15.60 ms`.
- **Conclusion:** Tier 2 FPS gate is cleared and kept intact (with Step 2's honest `(dropped + 1)` cadence reporting).

### Step 4 — Root Cause of *KCD II*'s Missing `+9 FPS` (`r36_step4_isolate_640`)
Running one-change-at-a-time isolation with `--trace-lifecycle` + Adreno GPU timestamps in the same *KCD II* session pinpointed the bottleneck decisively:

| Arm (`r36_step4_isolate_640`, 4×30 s + 30 s no-overlay) | Present Mode | Game FPS | Confirmed dispFPS | fresh/s | `gpu_draw` p50 / p90 / p95 (ms) | `gpu_draw > 10 ms` | `compose` p50 / p95 (ms) | `gap95` (ms) | `long_gap > 1.5×` | SoC W |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| `no_overlay` (30 s PresentMon) | Game DX12 | `53.05` | `53.06` | `n/a` | `n/a` | `n/a` | `n/a` | `19.72` | `0.00%` | `n/a` |
| `r36_iso_vk_nonpu` (overlay presenting, NPU off) | `fifo_wait2` | `47.90` | `49.03` | `0.00` | `0.53 / 0.57 / 0.58` | `0.64%` | `0.01 / 0.01` | `29.93` | `4.93%` | `45.46` |
| `r36_iso_vk_ship` (r35 Vulkan Async, flow ON) | `fifo_wait2` | `33.94` | `34.20` | `24.31` | `1.66 / 38.51 / 40.96` | **`17.15%`** | `3.92 / 5.90` | `63.01` | `41.28%` | `49.65` |
| **`r36_iso_vk_noflow` (`--vk-contend-shed-flow`)** | `fifo_wait2` | **`41.97`** | **`42.97`** | **`32.27`** | **`1.76 / 1.89 / 1.99`** | **`4.70%`** | **`1.83 / 3.18`** | **`43.10`** | **`15.22%`** | `49.64` |
| `r36_iso_vk_sync640` (Vulkan Sync `1x_640`) | `fifo_wait2` | `28.78` | `29.03` | `28.51` | `1.36 / 1.45 / 10.69` | `5.44%` | `0.03 / 0.07` | `59.28` | `13.37%` | `49.19` |
| `r36_iso_dx12` (DX12 Overlap `1x_640`) | DX12 | `44.17` | `42.32` | `36.24` | `n/a` | `n/a` | `2.30 / 4.24` | `41.74` | `7.65%` | `50.60` |

- **Root cause:** Vulkan's GPU flow-step compute + `flowCatchup` (`vk_apex_flow.comp` on saturated Adreno Node-0) stalled `17.15%` of Vulkan draws past `10 ms` (`gpu_draw` p90 = `38.51 ms`, p95 = `40.96 ms`) and doubled CPU `compose` (`3.92 → 1.83 ms`), throttling *KCD II* from `42–44 FPS` down to `33.9 FPS`.
- **Fix (`--vk-contend-shed-flow`, promoted default ON in `d3ebd9f`):** Suspending GPU flow-step compute + `flowCatchup` whenever Adreno Node-0 contention reaches Tier ≥ 1 (keeping the zero-cost Oryon motion warp intact, zero pipeline rebuilds, resuming automatically when contention clears) slashed `gpu_draw` p90 **20.4×** (`38.51 → 1.89 ms`) and p95 **20.6×** (`40.96 → 1.99 ms`), recovered **`+9.02` game FPS / `+8.49` confirmed dispFPS / `+7.44` fresh/s / `−83.4 ms` cAge95 / `−23.2 ms` gap95 / `−0.285` J/disp** in *KCD II* (**7/7 PASS**, statistically tied with DX12 Overlap on confirmed `dispFPS` `42.58 vs 42.26` [`+0.33 (−0.31, +0.97)`] and beating DX12 on `J/disp` `1.160 vs 1.192` [`−0.028 (−0.046, −0.009)`]), AND simultaneously shattered *Clair Obscur*'s r35 `75 ms` `gap_p95` / `36.5 ms` `pace_wait_p95` cliff (`74.98 → 50.75 ms`, `36.47 → 0.005 ms`, **7/7 ALL IMPROVED**)!
- **Tile memory check (`--no-vk-tile-mem`):** Testing `r36_k_vk_notile` against `r36_k_vk_shed` showed `game_fps +0.29 [−0.39, +0.97]` (pure noise); Adreno `tileHeap` residency stays **ON** by default.

### Step 5 — Adaptive O(1) `--vk-pace-before-capture auto` (`8fe3d7f`, `9ecbc76`)
- **Offline replay calibration on saved per-frame logs (both games):** `window_size=240`, `min_enter_frames=120`, `15%` enter / `8%` exit (`12%` backed-off enter), `2 s / 5 s` dwell — `0` false activations on *Clair Obscur* (`3–7%` `wait > 5 ms`), immediate clean engagement on *KCD II* (`20–49%` `wait > 5 ms`), `< 1` flip per 10 min on steady scenes.
- **Live *KCD II* 2×2 (`r36_step5_kcd2_2x2_640`, without flow shed):**
  - `pb1_dx0` vs `pb0_dx0`: **7/7 PRIMARY GATE PASS** (`game_fps +1.02`, `fresh_s +1.03`, `age95 −34.8 ms`, `cAge95 −34.2 ms`).
  - `pb1_dx1` (forced DX12 input + pace-before) vs `pb0_dx0`: slashes `age95` `170.8 → 74.4 ms` and `pickup50` `39.6 → 5.4 ms` (`long_gap 41.7% → 3.3%`), but **REGRESSED** `dispFPS` (`−1.78`) and `J/disp` (`+0.072`) — so forcing DX12 input on in *KCD II* still does not pay off overall.
  - `pba_auto` vs `pb0_dx0`: engaged `auto(on)` on **6/6 blocks** (`87.9%` active, `bo=6`), gaining `+0.87` fresh/s, `−33.3 ms` age95, `−33.5 ms` cAge95, `−10.8 ms` gap95, `game_fps +0.80` (`NML`); `dispFPS` & `J/disp` `INCONCLUSIVE`.
- **Live *KCD II* + flow shedding (`r36_kcd2_gap_640`):** `r36_k_vk_shed` (`shed` + `pb auto`) engaged `auto(on)` on **6/6 blocks** (`79.0%` active) and passed **7/7 ALL IMPROVED** vs r35 control!
- **Live *Clair Obscur* (`r36_clair_cliff_640` + frozen `9ecbc76` `7a / 7b / 7c`):** `pace_before` stayed **`auto(off)` (`0.0%`) across all 100% of blocks** (including 4×150 s sustained `7b`, `0` false triggers) while passing **7/7 PRIMARY** in `7a`, `7c`, and `r36_clair_cliff_640`.

### Track 3 — DX12 Continuous Box-Area Foveation (`--dx12-foveate-area`, `cf5b4cf`, `6a43b62`, `e27fa35`)
- **Adreno X2-90 hardware ABBA (`tests/dx12_foveate_area_bench.cpp`):**
  - Edge shimmer cut: **−92.2%** on `2x_512_640` slow sub-pixel pans (`max_diff <= 0.000815` vs exact FP32 CPU reference; `0` center degradation).
  - Shader optimization (`e27fa35`, single 1..4-rect loop + `areaMidTex` interior threshold `>= 1` tile) slashed GPU delta vs 4-tap:
    - `2x_512_640`: `+1.241 ms → +0.699 ms` (**−44%**)
    - `1x_512 → 384`: `+1.407 ms → +0.627 ms` (**−55%**)
    - `1x_640+`: `+0.410 ms → +0.363 ms` (**−11%**)
- **Live `2x_512_640` (`--foveate balanced`) tests:**
  - *KCD II* (pre-`e27fa35` shader on `2d7b72a`): `fresh_s`, `age95`, `gap95`, `J/disp` `NO MEANINGFUL LOSS`, `gpu_w` `IMPROVED`, `game_fps` `−1.33 [−2.54, −0.12]` (`−3.0%`, `REGRESSED`), `dispFPS` & `cAge95` `INCONCLUSIVE`. *(Not yet rerun live on `e27fa35`.)*
  - *Clair Obscur* (post-`e27fa35` shader): `game_fps` `24.09 → 23.86` (`−0.24 [−0.29, −0.18]`, **`NO MEANINGFUL LOSS`**), `dispFPS`, `fresh_s`, `J/disp` all `NO MEANINGFUL LOSS`; `gap95` `53.76 → 55.93 ms` (`+1.89 [+0.60, +3.18] ms`, `REGRESSED` with upper CI `0.18 ms` over `3.0 ms`), `age95` & `cAge95` `INCONCLUSIVE`.

---

## 3. Complete Two-Game Live AC Tables

### Game A: *Clair Obscur: Expedition 33* (UE5, `2880×1800` HDR 120 Hz, AC — **Frozen Final Build `9ecbc76`**, `dirty=False`)

| Suite & Arm | Game FPS | dispFPS | fresh/s | age p50 / p95 (ms) | cAge p95 (ms) | gap p95 / p99 (ms) | Long gap `>1.5×` | pickup p50 (ms) | J/disp | T0 / T1 / T2 % (ss %) | Gate FPS | DX12 % | Pacing % (`mode`) |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| **7a Async `1x_640` (6×30 s)** | | | | | | | | | | | | | |
| Vulkan `off` | 24.25 | 24.79 | 18.28 | 82.95 / 123.39 | 198.63 | 49.53 / 73.19 | 1.31% | 21.94 | 1.948 | 0.7 / 99.3 / 0.0 (0.0) | 24.82 | 0.0% | 0.0% (`auto(off)`) |
| **Vulkan `auto` (r36 default)** | **23.95** | **24.53** | **23.09** | **45.59 / 59.90** | **129.87** | **50.78 / 72.19** | **1.67%** | **2.21** | **1.957** | 0.7 / 99.3 / 0.0 (0.5) | 24.54 | **98.8%** | 0.0% (`auto(off)`) |
| DX12 Overlap | 24.52 | 24.92 | 23.39 | 42.92 / 78.38 | 124.88 | 50.66 / 59.66 | 1.03% | 2.65 | 1.946 | n/a | n/a | n/a | n/a (`before`) |
| **7b Async `1x_640` sustained (4×150 s)** | | | | | | | | | | | | | |
| Vulkan `off` | 24.93 | 25.03 | 19.43 | 82.26 / 122.92 | 197.76 | 49.21 / 74.48 | 2.00% | 22.07 | 1.918 | 0.1 / 99.9 / 0.0 (0.0) | 24.85 | 0.0% | 0.0% (`auto(off)`) |
| **Vulkan `auto` (`bo=0`, `rp=0`)** | 24.28 | 24.39 | **23.67** | **45.76 / 59.53** | **130.05** | 50.31 / 73.58 | **1.74%** | **2.23** | 1.960 | 0.1 / 99.9 / 0.0 (0.4) | 24.43 | **99.7%** | 0.0% (`auto(off)`) |
| **7c Sync `1x_384` (6×30 s)** | | | | | | | | | | | | | |
| Vulkan `off` | 22.76 | 22.01 | 21.65 | 37.88 / 80.06 | 132.48 | 99.77 / 113.60 | 30.70% | n/a | 2.075 | n/a (0.0) | n/a | 0.0% | 0.0% (`auto(off)`) |
| **Vulkan `auto`** | **23.82** | **24.20** | **23.71** | **13.89 / 19.07** | **120.23** | **59.42 / 73.76** | **3.65%** | n/a | **1.874** | 0.7 / 0.0 / 99.3 (0.0) | n/a | **98.9%** | 0.0% (`auto(off)`) |
| DX12 Sync | 25.02 | 25.29 | 24.80 | 11.84 / 13.92 | 74.16 | 56.85 / 69.55 | 3.03% | n/a | 1.824 | n/a | n/a | n/a | n/a (`before`) |
| **r36 vs r35 Cliff Check (`e27fa35`, 6×30 s)** | | | | | | | | | | | | | |
| r35 `auto` (`--no-vk-contend-shed-flow`) | 23.57 | 24.08 | 21.90 | 46.40 / 83.65 | 168.56 | 74.98 / 80.14 | 5.96% | 2.33 | 1.986 | 0.7 / 99.3 / 0.0 (0.1) | 24.18 | 98.7% | 0.0% (`after`) |
| **r36 `auto` (flow shed + `pb auto`)** | **23.77** | **24.34** | **22.93** | **45.86 / 58.49** | **130.79** | **50.75 / 75.32** | **1.75%** | **2.24** | **1.961** | 0.7 / 99.3 / 0.0 (0.4) | 24.35 | **98.7%** | 0.0% (`auto(off)`) |

### Game B: *Kingdom Come: Deliverance II* (CryEngine, `2880×1800` HDR 120 Hz, AC — Commit `2d7b72a`)

| Suite & Arm (6×30 s mirrored) | Game FPS | dispFPS | fresh/s | age p50 / p95 (ms) | cAge p95 (ms) | gap p95 / p99 (ms) | Long gap `>1.5×` | pickup p50 (ms) | J/disp | T0 / T1 / T2 % (ss %) | Gate FPS | DX12 % | Pacing % (`mode`) |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| **`r36_kcd2_gap_640` (Async `1x_640`)** | | | | | | | | | | | | | |
| r35 control (`vk_off`, flow ON, `pb off`) | 33.92 | 34.30 | 24.68 | 87.32 / 169.69 | 252.88 | 63.09 / 82.09 | 41.86% | 38.08 | 1.446 | 0.5 / 64.7 / 34.9 (34.8) | 35.74 | 0.0% | 0.0% (`after`) |
| **r36 `vk_off` (`shed` + `pb auto`)** | **42.86** | **42.58** | **32.04** | **70.13 / 109.65** | **168.90** | **42.51 / 63.62** | **13.96%** | **26.03** | **1.160** | 0.5 / 3.3 / 96.3 (96.1) | 44.65 | 0.0% | **79.0%** (`auto(on)`) |
| **r36 `vk_auto` (`shed` + `pb auto` + `dx auto`)*** | **43.13** | **42.71** | **31.83** | **69.86 / 108.32** | **163.11** | **42.42 / 64.38** | **13.74%** | **25.76** | **1.161** | 0.5 / 3.8 / 95.8 (95.6) | 44.70 | 3.7% | **88.9%** (`auto(on)`) |
| `r36_k_vk_notile` (`shed` + `no-tile` + `pb auto`) | 43.23 | 42.81 | 32.20 | 69.99 / 110.02 | 166.48 | 42.29 / 63.60 | 13.14% | 26.05 | 1.159 | 0.4 / 2.5 / 97.1 (96.9) | 44.77 | 0.0% | 89.9% (`auto(on)`) |
| DX12 Overlap | 44.01 | 42.26 | 36.41 | 49.08 / 70.30 | 116.50 | 41.74 / 48.27 | 7.31% | 10.88 | 1.192 | n/a | n/a | n/a | n/a (`before`) |
| **`r36_step3_tier2_640` (Pure Vulkan, flow ON)** | | | | | | | | | | | | | |
| `auto` (r35 Tier 2 gate) | 34.30 | 34.66 | 24.55 | 86.12 / 167.70 | 246.39 | 62.09 / 81.51 | 40.76% | 38.16 | 1.435 | 0.5 / 63.9 / 35.6 (35.5) | 36.24 | 0.0% | 0.0% (`after`) |
| `nogate` (forced Tier 2) | 32.06 | 32.32 | 23.89 | 124.89 / 175.40 | 257.65 | 47.32 / 79.29 | 4.11% | 77.81 | 1.533 | 0.5 / 0.0 / 99.5 (99.2) | 32.89 | 0.0% | 0.0% (`after`) |
| `block` (forced Tier 1) | 36.13 | 36.27 | 25.40 | 74.02 / 127.65 | 211.82 | 69.94 / 83.06 | 31.09% | 24.78 | 1.373 | 0.5 / 99.5 / 0.0 (0.0) | 38.73 | 0.0% | 0.0% (`after`) |
| DX12 Overlap | 44.21 | 42.75 | 36.14 | 49.70 / 72.41 | 116.65 | 41.52 / 47.34 | 7.41% | 11.70 | 1.194 | n/a | n/a | n/a | n/a (`before`) |
| **`r36_step5_kcd2_2x2_640` (flow ON)** | | | | | | | | | | | | | |
| `pb0_dx0` (control) | 33.76 | 34.16 | 24.26 | 88.28 / 170.80 | 254.18 | 62.89 / 82.45 | 41.72% | 39.64 | 1.449 | 0.5 / 56.8 / 42.6 (42.5) | 35.29 | 0.0% | 0.0% (`off`) |
| `pb0_dx1` (`pb off`, `dx on`) | 33.05 | 33.24 | 23.53 | 54.23 / 126.36 | 207.59 | 62.61 / 81.68 | 37.50% | 12.58 | 1.484 | 0.7 / 59.5 / 40.0 (8.6) | 35.25 | 96.8% | 0.0% (`off`) |
| `pb1_dx0` (`pb on`, `dx off`) | 34.71 | 33.81 | 25.53 | 87.02 / 136.08 | 218.35 | 60.28 / 80.79 | 41.69% | 39.46 | 1.461 | 0.6 / 46.1 / 53.0 (52.8) | 36.77 | 0.0% | 100.0% (`before`) |
| `pb1_dx1` (`pb on`, `dx on`) | 33.02 | 32.38 | 25.39 | 51.78 / 74.44 | 157.13 | 45.55 / 78.90 | 3.26% | 5.38 | 1.515 | 0.5 / 59.9 / 39.7 (8.8) | 34.42 | 100.0% | 100.0% (`before`) |
| `pba_auto` (`pb auto`, `dx auto`, `bo=6`) | 34.48 | 33.89 | 25.10 | 78.65 / 136.93 | 219.65 | 57.50 / 80.50 | 40.89% | 29.57 | 1.458 | 0.5 / 57.4 / 42.2 (42.6) | 37.34 | 8.6% | 87.9% (`auto(on)`) |

*\*On `r36_k_vk_auto`, 2 of 6 blocks were flagged `INCONCLUSIVE` by `expect_dx12_auto_on` because flow shedding lifted *KCD II* immediately past 43 FPS into 96% Tier 2 (single-submit), so `dx12_input auto` cleanly stood down (`vk_dx12_submits=0`); paired stats used the 4 `VALID` blocks where `auto` probed briefly and stepped aside.*

---

## 4. Every `REGRESSED` & `INCONCLUSIVE` Result (Full Disclosure)

Fixed pre-declared primary limits: `game_fps` 3%, `gap_p95` 3 ms, `age_p95` & `cAge_p95` 5 ms, `J/disp` 3%, `dispFPS` 3%, `fresh/s` 3%.

| Comparison | Commit | Primary Gate | Primary `IMPROVED` | Primary `NO MEANINGFUL LOSS` | Primary `REGRESSED` (mean `[95% CI]`) | Primary `INCONCLUSIVE` (mean `[95% CI]`) |
|---|---|---|---|---|---|---|
| **Clair Obscur `7a` `vk_auto` vs `vk_off`** | **`9ecbc76`** | **PASS (7/7)** | `fresh_s` (+4.74), `age95` (−64.11 ms), `cAge95` (−64.73 ms) | `gap95` (+0.70 `[−0.99, +2.38]`), `dispFPS` (−0.26), `game_fps` (−0.30), `J/disp` (+0.016) | **None** *(sec: `npu_w` +0.06 W, `pw95` +0.003 ms, `acq95` +0.05 ms)* | **None** |
| **Clair Obscur `7b` (4×150 s) `vk_auto` vs `vk_off`** | **`9ecbc76`** | **FAIL (3/7)** | `fresh_s` (+4.20), `age95` (−62.71 ms), `cAge95` (−66.73 ms) | None | **`gap95` (+1.61 `[+0.01, +3.22]` ms)** *(N=4 df=3 wide CI grazed 3.0 ms limit by 0.22 ms; `gap_p99` −1.35 ms, `long_gap` −0.23%)* | **`dispFPS` (−0.56 `[−1.22, +0.10]`), `game_fps` (−0.56 `[−1.22, +0.10]`), `J/disp` (+0.035 `[−0.012, +0.081]`)** |
| **Clair Obscur `7c` Sync `vk_auto` vs `vk_off`** | **`9ecbc76`** | **PASS (7/7)** | **All 7/7:** `fresh_s` (+2.13), `age95` (−57.60), `cAge95` (−18.41), `gap95` (−40.31), `dispFPS` (+2.22), `game_fps` (+1.12), `J/disp` (−0.20) | None | **None** *(sec: `npu_w` +0.09 W)* | **None** |
| **Clair Obscur `r36_auto` vs `r35_auto`** | **`e27fa35`** | **PASS (7/7)** | **All 7/7:** `fresh_s` (+1.13), `age95` (−29.80), `cAge95` (−36.56), `gap95` (−21.27), `dispFPS` (+0.23), `game_fps` (+0.18), `J/disp` (−0.025) | None | **None** *(sec: `late_draw` +0.25% [`0.14 → 0.35%`])* | **None** |
| **KCD II `r36_k_vk_shed` vs r35 `vk_off`** | **`2d7b72a`** | **PASS (7/7)** | **All 7/7:** `fresh_s` (+7.44), `age95` (−60.94), `cAge95` (−83.36), `gap95` (−23.23), `dispFPS` (+8.49), `game_fps` (+9.02), `J/disp` (−0.285) | None | **None** *(sec: `gpu_w` +0.09 W, `npu_w` +0.54 W from +7.44 fresh/s)* | **None** |
| **KCD II `r36_k_vk_auto` vs r35 `vk_off`** | **`2d7b72a`** | **PASS (7/7, N=4)** | **All 7/7:** `fresh_s` (+7.68), `age95` (−62.92), `cAge95` (−85.20), `gap95` (−23.15), `dispFPS` (+8.51), `game_fps` (+9.34), `J/disp` (−0.289) | None | **None** *(2/6 blocks `INCONCLUSIVE` on `vk_dx12_auto_on=0`)* | **None** |
| KCD II Step 3 `nogate` vs `auto` | `2d7b72a` | **FAIL** | `gap95` (−15.89 ms) | None | **`fresh_s` (−0.92), `age95` (+8.01), `cAge95` (+11.10), `dispFPS` (−2.62), `game_fps` (−2.59), `J/disp` (+0.109)** | None |
| KCD II Step 3 `block` vs `auto` | `2d7b72a` | **FAIL/INC** | `age95` (−40.35), `cAge95` (−37.86), `dispFPS` (+1.74), `game_fps` (+1.70), `J/disp` (−0.063) | None | None *(sec: `gap99` +1.76 ms, `npu_w` +0.19 W)* | **`fresh_s` (+0.69 `[−0.97, +2.34]`), `gap95` (+6.69 `[−6.34, +19.71]`)** |
| Clair Obscur Step 3 `nogate` vs `auto` | `e27fa35` | **FAIL** | `fresh_s` (+0.95) | `gap95`, `dispFPS`, `game_fps`, `J/disp` | **`age95` (+11.86 `[+0.21, +23.51]`), `cAge95` (+18.59 `[+2.43, +34.75]`)** | None |
| KCD II Step 5 `pb1_dx0` vs `pb0_dx0` | `2d7b72a` | **PASS (7/7)** | `fresh_s` (+1.03), `age95` (−34.82), `cAge95` (−34.19), `game_fps` (+1.02) | `gap95` (−7.73), `dispFPS` (−0.17), `J/disp` (+0.011) | **None** *(sec: `npu_w` +0.10 W)* | **None** |
| KCD II Step 5 `pb1_dx1` vs `pb0_dx0` | `2d7b72a` | **FAIL** | `fresh_s` (+1.25), `age95` (−96.02), `cAge95` (−94.31), `gap95` (−20.76) | None | **`dispFPS` (−1.78 `[−2.53, −1.02]`), `J/disp` (+0.072 `[+0.036, +0.107]`)** | **`game_fps` (−0.69 `[−1.54, +0.16]`)** |
| KCD II Step 5 `pba_auto` vs `pb0_dx0` | `2d7b72a` | **FAIL/INC** | `fresh_s` (+0.87), `age95` (−33.29), `cAge95` (−33.47), `gap95` (−10.78) | `game_fps` (+0.80) | None *(sec: `npu_w` +0.08 W)* | **`dispFPS` (−0.19 `[−1.38, +1.01]`), `J/disp` (+0.008 `[−0.042, +0.059]`)** |
| Clair Obscur `--dx12-foveate-area` (`e27fa35`) | `e27fa35` | **FAIL/INC** | None | `fresh_s`, `dispFPS`, `game_fps` (−0.24), `J/disp` | **`gap95` (+1.89 `[+0.60, +3.18]` ms)** *(0.18 ms above 3.0 limit)* | **`age95` (+2.23 `[−1.59, +6.04]`), `cAge95` (+11.28 `[−3.36, +25.91]`)** |
| KCD II `--dx12-foveate-area` (pre-`e27fa35`) | `2d7b72a` | **FAIL** | None *(sec: `gpu_w` −0.32 W)* | `fresh_s`, `age95`, `gap95`, `J/disp` | **`game_fps` (−1.33 `[−2.54, −0.12]`, −3.0%)** | **`dispFPS` (−0.80 `[−1.68, +0.08]`), `cAge95` (−0.33 `[−6.26, +5.61]`)** |

---

## 5. Coverage Matrix: Live vs Offline vs Not Rerun

- **Run live on frozen final native build (`9ecbc76`, `dirty=False`):** *Clair Obscur* Async `1x_640` `7a` (6×30 s), sustained `7b` (4×150 s = 20 min), and Sync `1x_384` `7c` (6×30 s) — **44/44 VALID**, `0` faults, `0` timeouts, `0` backoffs, `0` `pace_before` false triggers.
- **Run live on pre-promotion commits (`2d7b72a` / `e27fa35`):** *KCD II* Wave 1 (`36/36 VALID`), Step 4 isolation (`20/20 VALID` + 30 s `no_overlay`), Wave 2 gap + 2×2 (`58/60 VALID`; `r36_k_vk_shed` & `r36_k_vk_auto` explicitly enabled both promoted flags `--vk-contend-shed-flow` and `--vk-pace-before-capture auto`), and *Clair Obscur* cliff/Tier-2/DX12-foveate gate (`48/48 VALID`).
- **Run offline on Adreno X2-90 + Hexagon V81 hardware (`9ecbc76`):** All 4 `--verify-*` parity self-checks (`--verify-sync-selfcheck`, `--verify-sync-sdr`, `--verify-vk-selfcheck`, `--verify-vk-sync`: `0` ION diffs), `vk_stats_perf_check` (O(1) 4,096-sample timing), `vk_present_pacing_check` (runtime OFF→ON→OFF toggle), `dx12_foveate_area_bench` (parity + shimmer + post-`e27fa35` GPU ABBA), plus all Python & C++ unit tests (`20/20 PASS`).
- **Not rerun live after `9ecbc76`:** *KCD II* `7a/7b/7c` and *KCD II* post-`e27fa35` `--dx12-foveate-area` were not rerun on `9ecbc76` (deferred to next *KCD II* session); `7b` on *Clair Obscur* ran 4×150 s blocks rather than 6×150 s (leaving `dispFPS` / `game_fps` / `J/disp` `INCONCLUSIVE` under df=3 wide CIs and `gap95` grazing `3.22 ms` against `3.0 ms`).

---

## 6. Leads That Turned Out Wrong

1. **Tier 2 FPS gate starving *KCD II*:** **Wrong.** Both Step 0 (saved logs, `r = -0.71` to `-0.79`) and Step 3 live `nogate` vs `block` proved Tier 2 *hurt* *KCD II* when flow steps were active (`nogate −2.59 FPS`, `block +1.70 FPS`). The real bottleneck was GPU flow-step compute + `flowCatchup` stalling `17.15%` of Vulkan draws to `38.5–41.0 ms` on saturated Adreno Node-0. Once `--vk-contend-shed-flow` removed that drag, *KCD II* naturally climbed past 43 FPS where Tier 2 became healthy (`96%` active at `42.9 FPS` / `1.16 J/disp`).
2. **Adreno `tileHeap` residency overhead (`--no-vk-tile-mem`):** **Wrong.** Disabling tile memory changed *KCD II* by `+0.29 [−0.39, +0.97]` FPS (noise); `tileHeap` stays enabled.
3. **Pace-before-capture unlocking forced DX12 input in *KCD II*:** **Wrong.** Even though `pb1_dx1` slashed `age95` to `74.4 ms`, it still regressed `dispFPS` (`−1.78`) and `J/disp` (`+0.072`), whereas `shed` + `pb auto` delivered `42.9 FPS` / `42.6 dispFPS` / `1.16 J/disp` cleanly.
4. **Initial `PaceBeforePolicy` `w=64` sorting:** Caught during Step 1/5 review and replaced with an O(1) `uint8_t` `over5_ring_` (`w=240`) with zero per-frame sorting.
