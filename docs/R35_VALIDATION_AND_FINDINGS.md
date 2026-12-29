# HexEn r35 — Early NPU Pickup, GPU-Timestamped DX12 Timing, and Two-Game Live Validation

- **Branch:** `vk-r35` (base: `origin/main` `9659527`, tag `portable-20261228-r34`)
- **Final code commit:** `6f6472a` (11 atomic commits ahead of `9659527`)
- **Hardware & OS:** Snapdragon X2 Elite Extreme (`X2E-94-100`, Oryon Gen 3 ARM64), Adreno X2-90 (`32.0.187.1`, Vulkan `1.4.351`), Hexagon V81 (`30.0.230.10000`, QAIRT `2.53.0.261127`), Windows 11 ARM64, `2880×1800` 120 Hz HDR, unlocked on AC, PresentMon display confirmation active.
- **Unchanged production defaults:** `Auto -> DX12 Overlap`, `1x_640`, `--vk-dx12-input auto` (`copy` readback, `4 ms` Async draw wait, 1 unfinished DX12 job cap, X1 included), `--foveate-area` ON, `--vk-present-mode fifo_wait2`, `--vk-pace-before-capture` **default OFF** (opt-in flag kept).

---

## 1. Commit Map (`vk-r35`, base `9659527`)

| Step | Commit | Summary |
|---|---|---|
| Step 1 | `7634c30` | Symmetric DX12 (`admission_wait`) & Vulkan (`vk_present_pacing`) wait telemetry; per-arm DX12 share, late-draw %, backoffs, re-probes, pickup p50/p95, wait placement; `"n/a"` (`None`) for unmeasured fields. |
| Step 2 | `bb885bb` | Early DX12 NPU observer arming at top of `present()` before `vkWaitForPresent2KHR` with single `(sharedPickup, delivered)` pair, no re-arming active tickets, present-thread-only `Slot` writes, and early-return lease safety. |
| Step 3 | `c49f5cf` | GPU end-timestamp DX12 service timer via `queue_->GetClockCalibration()`; logs GPU-stamp vs fallback counts, excludes post-wait fallbacks from `Dx12ServiceBackoff`, and fixes Pure Vulkan `!drawClock` proxy fallback timer. |
| Step 4a | `8ad2235` | Explicit `Active / BackedOff / Reprobing` state machine in `Dx12ServiceBackoff`: brief ~1.5 s (`24–48` frames) re-probes, `30 s → 60 s → 90 s` exponential backoff, `<= 5%` cumulative probe-duty cap. |
| Step 5 | `0a0e318` | Async-only `--vk-pace-before-capture` (default OFF): 10 ms responsive sliced wait, zero WGC surface held during wait, `lastPacedWaitId` swapchain reset, newer/same/no-frame WGC counters. |
| Step 6 | `3a8db72` | Fixed pre-declared non-inferiority limits (`game_fps` 3%, `gap_p95` 3 ms, `age_p95`/`cAge_p95` 5 ms, `J/disp` 3%, `dispFPS` 3%, `fresh/s` 3%) checked strictly `IMPROVED → NO MEANINGFUL LOSS → REGRESSED → INCONCLUSIVE` (`INCONCLUSIVE` never passes); A/A used only for block sizing; git commit stamped in every result. |
| Step 8a | `2100357` | Non-front `retireLeases()` sweep past stuck DX12 jobs; per-ticket cooldown deduplication (`tripDx12Cooldown()` counts stuck jobs once). |
| Step 8b | `e56fb43` | Corrected r34 docs (`REQUIRE_FULL_SUBGROUPS_BIT` / `VUID-02759`, `"gap fixed"`, KCD II `"auto chose off"`, post-wait timer artifact, KCD II Sync FPS regression); recorded offline `~29 ms` wait audit & `1x 640+` Hexagon V81 Preset B evaluation. |
| Step 4b | `62b94e6` | Initial two-game backoff retune (`w=120, miss>=7%, p95>=15ms`) — tested live on both games, which caught `p95>=15ms` false-tripping on Clair Obscur engine stutters (`36 trips/hr`). |
| Bench fix | `d32c0e0` | Fixed `evaluate_run_validity` (`display_confirm.py` & `bench_r32_live_ac.py`) to accept `Single::Super640` (`1x 640+`, `foveation.single == "800"` where `foveated_preset == preset`). |
| Step 4c | `6f6472a` | Removed false-tripping `service p95` trigger and calibrated miss window to **`window_size=120`, `min_window_frames=80`, `max_miss_rate=9.5%`** (cleanly separating Clair Obscur's `<= 7.5%` 120-frame peak across 23 min from KCD II's `14.3–17.3%` steady miss rate). |

*(Experimental commit `f6e802a` adding `--vk-present-mode fifo_wait3` [depth=3, 4 swapchain images] was evaluated live on Clair Obscur in Option B and cleanly dropped back to `6f6472a` because plain `fifo` strictly outperformed it on every metric.)*

---

## 2. Frozen Baseline Two-Game Live AC Results (`e56fb43`, `112 / 112 VALID`)

All arms ran on AC, `2880×1800` borderless HDR 120 Hz, same static scene per game, mirrored interleaved blocks, PresentMon display confirmation active (`0` Vulkan faults, `0` DX12 timeouts across all 112 arms).

### Game A: Clair Obscur: Expedition 33 (UE5, ~25 FPS, ~50–53 W SoC, ~18.6 W GPU)

| Suite & Arm | fresh/s | age p50 / p95 (ms) | cAge p95 (ms) | gap p95 (ms) | pickup p50 (ms) | pace wait p95 (ms) | game FPS | J/disp | DX12 share |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| **7a Async `1x_640` (6×30 s)** | | | | | | | | | |
| Vulkan `off` | 19.72 | 82.13 / 120.75 | 196.37 | 54.63 | 22.58 | 0.003 (`after`) | 24.98 | 2.087 | 0.0% |
| **Vulkan `on`** | **23.64** | **45.44 / 62.53** | **133.32** | **54.43** | **2.63** | 0.005 (`after`) | 24.59 | 2.071 | 99.9% |
| DX12 Overlap | 23.59 | 41.82 / 76.82 | 120.08 | 51.28 | 2.62 | 39.15 (`before`) | 25.40 | 2.038 | n/a |
| **7b Async `1x_640` long (4×150 s)** | | | | | | | | | |
| Vulkan `off` (`e56fb43`) | 20.19 | 82.34 / 119.80 | 194.78 | 54.36 | 22.62 | 0.003 (`after`) | 25.53 | 2.097 | 0.0% |
| Vulkan `auto` (`e56fb43`, `bo=2` in 10 min) | 23.63 | 46.33 / 76.17 | 155.51 | 55.40 | 3.41 | 0.006 (`after`) | 25.16 | 2.093 | 89.7% |
| **7c Sync `1x_384` (6×30 s)** | | | | | | | | | |
| Vulkan `off` | 24.43 | 34.03 / 72.00 | 109.25 | 89.56 | n/a | 0.007 (`after`) | 25.60 | 2.011 | 0.0% |
| **Vulkan `auto`** | **25.30** | **14.43 / 17.63** | **84.19** | **58.12** | n/a | 0.008 (`after`) | 25.34 | 1.920 | 98.8% |
| DX12 Sync | 26.40 | 12.25 / 14.29 | 71.86 | 54.42 | n/a | 28.85 (`before`) | 26.53 | 1.867 | n/a |
| **7d Step 5 Pace-Before (6×30 s, Async `1x_640`)** | | | | | | | | | |
| `pace_before` OFF (`auto`) | 23.67 | 44.71 / 77.39 | 152.28 | 60.29 | 2.78 | 13.71 (`after`) | 25.41 | 2.032 | 98.7% |
| `pace_before` ON (`auto`) | 23.49 | 45.86 / 80.48 | 147.31 | 54.70 | 2.69 | 0.013 (`before`) | 25.56 | 2.048 | 98.6% |
| **Step 8 `1x 640+` (4×30 s, Sync `1x_640`)** | | | | | | | | | |
| Plain `1x_640` | 25.86 | 27.17 / 55.87 | 133.79 | 58.92 | n/a | 4.29 (`after`) | 25.93 | 2.000 | 98.8% |
| `1x_640+` (`Single::Super640`) | 26.29 | 27.27 / 55.67 | 124.89 | 58.20 | n/a | 2.46 (`after`) | 26.42 | 2.000 | 98.8% |

### Game B: Kingdom Come: Deliverance II (CryEngine, ~33–45 FPS, ~50–55 W SoC, ~21.5 W GPU)

| Suite & Arm | fresh/s | age p50 / p95 (ms) | cAge p95 (ms) | gap p95 (ms) | pickup p50 (ms) | pace wait p95 (ms) | game FPS | J/disp | DX12 share |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| **7a Async `1x_640` (6×30 s)** | | | | | | | | | |
| Vulkan `off` | 23.87 | 86.98 / 168.84 | 251.43 | 63.35 | 38.20 | 48.80 (`after`) | 33.32 | 1.583 | 0.0% |
| Vulkan `on` (forced — Step 4 cal) | 22.63 | 58.44 / 126.28 | 210.70 | 67.91 | 19.67 | 54.11 (`after`) | 31.58 | 1.660 | 95.5% |
| DX12 Overlap | 36.03 | 49.63 / 71.87 | 116.07 | 41.25 | 12.15 | 38.00 (`before`) | 44.95 | 1.273 | n/a |
| **7b Async `1x_640` long (4×150 s)** | | | | | | | | | |
| Vulkan `off` (`e56fb43`) | 24.41 | 87.28 / 168.18 | 249.20 | 62.19 | 38.63 | 42.01 (`after`) | 34.12 | 1.589 | 0.0% |
| Vulkan `auto` (`e56fb43` — **auto chose off**) | 24.42 | 86.29 / 168.07 | 248.97 | 62.42 | 37.95 | 50.58 (`after`) | 34.20 | 1.586 | 2.8% |
| **7c Sync `1x_384` (6×30 s)** | | | | | | | | | |
| Vulkan `off` | 33.08 | 18.87 / 43.05 | 84.55 | 55.21 | n/a | 0.007 (`after`) | 43.03 | 1.494 | 0.0% |
| Vulkan `auto` (1:1 disp lock) | 39.90 | 15.27 / 40.49 | 101.50 | 45.16 | n/a | 16.38 (`after`) | 40.05 | 1.212 | 99.3% |
| DX12 Sync | 36.55 | 12.56 / 15.24 | 54.09 | 50.73 | n/a | 14.95 (`before`) | 46.91 | 1.374 | n/a |
| **7d Step 5 Pace-Before (6×30 s, Async `1x_640`)** | | | | | | | | | |
| `pace_before` OFF (`auto` → backed off) | 23.20 | 90.83 / 169.75 | 253.21 | 62.22 | 41.25 | 46.93 (`after`) | 32.46 | 1.633 | 5.1% |
| **`pace_before` ON (`auto` → backed off)** | **25.14** | **76.03 / 132.65** | **212.59** | **57.87** | **26.35** | **37.81 (`before`)** | **35.06** | **1.589** | 8.5% |

---

## 3. Fixed-Limit Gate Verdicts (Every `REGRESSED` & `INCONCLUSIVE` Disclosed)

Pre-declared limits: `game_fps` 3%, `gap_p95` 3 ms, `age_p95` & `cAge_p95` 5 ms, `J/disp` 3%, `dispFPS` 3%, `fresh/s` 3%.

| Comparison | Commit | Primary Gate | `IMPROVED` (primary) | `NO MEANINGFUL LOSS` (primary) | `REGRESSED` (primary) | `INCONCLUSIVE` (primary) |
|---|---|---|---|---|---|---|
| Clair Obscur 7a `vk_on` vs `vk_off` | `e56fb43` | **PASS (7/7)** | `fresh_s` (+3.80), `age95` (−56.7 ms), `cAge95` (−60.4 ms) | `gap95` (+0.09 ms), `dispFPS` (−0.30), `game_fps` (−0.34), `J/disp` (−0.02) | None | None |
| Clair Obscur 7b `vk_auto` vs `vk_off` | `e56fb43` | FAIL/INC (6/7) | `fresh_s` (+3.27), `age95` (−42.4 ms), `cAge95` (−38.9 ms) | `dispFPS`, `game_fps`, `J/disp` | None | `gap95` (+2.44 [−2.71, +7.58] ms, from 2 false trips) |
| **Clair Obscur 7b `vk_auto` vs `vk_off` (v2)** | **`6f6472a`** | **FAIL (6/7)** | **`fresh_s` (+2.50), `age95` (−36.3 ms), `cAge95` (−32.2 ms)** | **`dispFPS` (−0.47), `game_fps` (−0.43), `J/disp` (+0.03)** | **`gap95` (+8.51 [+0.23, +16.80] ms)** *(see §5)* | None |
| Clair Obscur 7c Sync `vk_auto` vs `vk_off` | `e56fb43` | **PASS (7/7)** | `fresh_s` (+1.25), `age95` (−55.5 ms), `cAge95` (−20.6 ms), `gap95` (−34.1 ms), `dispFPS` (+1.31), `J/disp` (−0.12) | `game_fps` (+0.03) | None | None |
| Clair Obscur 7d `pace_before` ON vs OFF | `e56fb43` | FAIL/INC | None | `gap95`, `dispFPS`, `game_fps`, `J/disp` | None *(sec: `soc_w` +0.50 W)* | `fresh_s`, `age95` (+11.0 ms), `cAge95` |
| KCD II 7a `vk_on` vs `vk_off` (forced ON) | `e56fb43` | **FAIL (must back off)** | `age95` (−42.6 ms), `cAge95` (−39.1 ms) | None | **`fresh_s` (−1.35), `dispFPS` (−2.17), `game_fps` (−1.93), `J/disp` (+0.10)** | `gap95` (+2.26 ms) |
| KCD II 7b `vk_auto` vs `vk_off` (`auto chose off`) | `e56fb43` | FAIL/INC (0 reg.) | None | `age95`, `cAge95`, `dispFPS`, `game_fps`, `J/disp` | None | `fresh_s` (+0.04), `gap95` (−0.89) |
| KCD II 7b `vk_auto` vs `vk_off` (active, retuned) | `d32c0e0` | FAIL/INC (0 reg.) | None | `fresh_s`, `age95`, `dispFPS`, `game_fps`, `J/disp` | None (`0/22` metrics) | `cAge95` (−0.48), `gap95` (−4.54) |
| KCD II 7b `vk_auto` vs `vk_off` (light-load 29 FPS) | `d32c0e0` | FAIL/INC (0 reg.) | None | `fresh_s`, `age95`, `gap95`, `dispFPS`, `game_fps` | None *(sec: `age50` +0.04 ms)* | `cAge95` (−1.36), `J/disp` (+0.01) |
| KCD II 7c Sync `vk_auto` vs `vk_off` (kept trade) | `e56fb43` | **FAIL (trade kept)** | **`fresh_s` (+6.86), `dispFPS` (+7.38), `gap95` (−10.8 ms), `J/disp` (−0.30)** | `age95` (−3.17 ms) | **`game_fps` (−2.76), `cAge95` (+13.4 ms)** | None |
| KCD II 7d `pace_before` ON vs OFF | `e56fb43` | **PASS (7/7)** | **`fresh_s` (+2.10), `age95` (−37.7 ms), `cAge95` (−42.7 ms), `gap95` (−10.9 ms), `dispFPS` (+1.38), `game_fps` (+2.77)** | `J/disp` (−0.05) | None *(sec: `soc/gpu/npu` W)* | None |
| Clair Obscur Opt B `fifo` vs `vk_off` | `f6e802a` | **PASS (7/7)** | `fresh_s` (+3.29), `age95` (−37.4 ms), `cAge95` (−32.2 ms) | `gap95` (−5.67 ms), `dispFPS`, `game_fps`, `J/disp` | None *(sec: `real_ptd95` +19.4 ms)* | None |
| Clair Obscur Opt B `fifo` vs `fifo_wait2` | `f6e802a` | FAIL/INC (trade) | **`gap95` (−8.57 ms)** | `fresh_s` (+0.48), `dispFPS`, `game_fps`, `J/disp` | None *(sec: `real_ptd95` +18.1 ms, `late` +2.2%)* | `age95` (+1.54), `cAge95` (+3.87) |
| Clair Obscur Opt B `fifo_wait3` vs `fifo_wait2` | `f6e802a` | **FAIL (dropped)** | `gap95` (−7.97 ms) | `dispFPS`, `game_fps`, `J/disp` | **`age95` (+14.3 ms), `cAge95` (+22.0 ms)** *(sec: `real_ptd95` +22.5 ms)* | `fresh_s` (−0.51) |

---

## 4. Step 2, Step 3 & Step 4 Calibration Findings

1. **Step 2 target met (`npu_pickup_p50 <= 3.5 ms`):** Early observer arming dropped Clair Obscur Async `npu_pickup_p50` from `22.58 ms` (`vk_off`) / `6.76 ms` (r34) to **`2.63 ms`** (`7a vk_on`) and **`2.92 ms`** (`7b vk_auto` on `6f6472a`), matching DX12 Overlap (`2.62 ms`).
2. **Step 3 GPU end-timestamps 100% active on Adreno X2-90:** **`18,878 / 18,878` (`100.0%`)** of live DX12 jobs across both games' `7a`/`7b` runs used `queue_->GetClockCalibration()` (`0` fallbacks).
   - **Lead corrected:** r34's `8–12 ms` / `24.6 ms` KCD II `service_ms_p50` was an artifact of the post-wait first-look timer bug. True GPU-stamped KCD II `service_ms_p50` is **`3.02–3.24 ms`** (`gpu_ms_p50 = 2.56 ms`), while `service_ms_p95` is **`33.3–35.3 ms`** and real `(late + busy) / submits` miss rate is **`14.3%–17.3%`**.
   - Even with true timers, forcing DX12 input `on` in KCD II Async genuinely regresses `game_fps` (`−1.93`), `dispFPS` (`−2.17`), `fresh/s` (`−1.35`), and `J/disp` (`+0.10`), confirming `auto chose off` is the right outcome for KCD II Async.
3. **Step 4 backoff calibration (`e56fb43 → 62b94e6 → 6f6472a`):**
   - `e56fb43` (`w=48, miss>=8%`): `12.0 trips/hr` (`2` in 10 min) in Clair Obscur because a brief 4–6 frame hitch tripped 48 frames.
   - `62b94e6` (`w=120, miss>=7%, p95>=15ms`): verified cleanly on KCD II active gameplay (`d32c0e0`, 4/4 blocks `bo=3, rp=2, recov=0, dx%=2.4%`, `0/22` regressions) and light-load 29 FPS (`auto` exited to Pure Vulkan at `dx%=1.1%`), **but** raised Clair Obscur false trips to `36.0 trips/hr` (`6` in 10 min) because normal ~1 s UE5 engine stutters (`gap=65–76 ms`, `pw=28–67 ms`) stall Vulkan & DX12 together with `0` late draws (`dxw <= 0.5 ms`), tripping `p95 >= 15 ms`.
   - `6f6472a` (removed `p95` trigger; **`w=120, min=80, miss>=9.5%`**): replay across all 20 prior live runs showed Clair Obscur's worst 120-frame miss spike across 23 minutes is **`<= 7.5%`** vs KCD II's **`14.3–17.3%`** steady (`22.5–34.2%` peak). Live re-test on Clair Obscur (`r35_live_ac_clair_v2_7b`, 4×150 s) achieved **`bo=0, dx%=99.7%` across 3/4 blocks** (7.5 continuous minutes, `11,678` submits) and `1` trip on `b1` during a genuine 5-second UE5 stall (`40` frames `pw > 40 ms` at `t=5–10 s`) that recovered cleanly on re-probe #1 (`6.0 trips/hr` total, `0` trips in steady gameplay).

---

## 5. Step 5 (`--vk-pace-before-capture`), the `~27–29 ms` Wait Cliff & Option B (`fifo_wait3` vs `fifo`)

1. **`--vk-pace-before-capture` stays default OFF (flag kept for r36):**
   - **Clair Obscur (`7d`):** `0.0–0.4%` newer frames, `late_draw` tripled (`0.34% → 1.00%`), `SoC +0.50 W` `REGRESSED`, `fresh/age95/cAge95` `INCONCLUSIVE`.
   - **KCD II (`7d`):** `4.0–7.9%` newer frames, `vk_dx12_service_p95` plunged `34.9 → 4.80 ms`, and passed **7/7 primary** (`game_fps +2.77`, `fresh +2.10`, `age95 −37.7 ms`, `cAge95 −42.7 ms`, `gap95 −10.9 ms`).
   - Fails the Step 5 both-games pass rule → stays OFF by default. Follow-up r36 work: adaptive activation when `present_wait_p95 >= 15 ms` (or when backed off), testing a `5.5 ms` draw wait in KCD II, active Framewarp fills (`< 40 W`), and 60/120 Hz light-load checks.
2. **Root cause of the `~27–29 ms` `vkWaitForPresent2KHR` wait & `gap_p95` cliff (solved):**
   - `fifo_wait2` (`present_wait_depth = 2`) waits for frame `N − 2` to finish displaying. At `26.1 FPS`, 2 frame intervals = **`76.6 ms`**.
   - In Clair Obscur v2 `7b`, `vk_off` had `real_ptd_p95 = 78.1 ms`, so only `2.4%` (`95/3900`) of frames exceeded `76.6 ms` (`pw95 = 0.003 ms`, `gap95 = 51.8 ms`). `vk_auto` added `~4 ms` (`real_ptd_p95 = 82.3 ms`), pushing `pw > 5 ms` from `2.4%` to `5.3–6.2%` (`205–242/3900`) — stepping across the 5% percentile cliff (`pw95 = 27.4 ms`, `gap95 = 60.1 ms`).
   - At `24.6 FPS` (`7a`, `2 × 40.7 ms = 81.4 ms`), `< 5%` hit the wait (`pw95 = 0.005 ms`, `gap95 = 54.43 vs 54.63 ms`, `NO MEANINGFUL LOSS`).
3. **Option B (`fifo_wait3` vs `fifo` vs `fifo_wait2`, 6×30 s Clair Obscur):**
   - `fifo_wait3` (depth=3, 4 swapchain images) regressed `age95` (`+14.3 ms`), `cAge95` (`+22.0 ms`), `real_ptd_p95` (`+22.5 ms`), and tripped `bo=1` on `3/6` blocks → **dropped**.
   - Plain `fifo` (`wait=0`, 3 images) passed **7/7 primary** vs `vk_off`, cut `gap95` by `−8.57 ms` vs `fifo_wait2` (`55.3 → 48.3 ms`, `0` backoffs), but regressed `real_ptd_p95` by `+18.1 ms` (`80.8 → 102.0 ms`) and raised `late_draw` (`0.6% → 2.6%`) → **`fifo_wait2` kept default**, `--vk-present-mode fifo` remains available opt-in.

---

## 6. Step 8 `1x 640+` Evaluation (Offline Hexagon V81 + Live Sync Cost)

- **Offline Hexagon V81 Preset B (7 open-source frames, `assets/quality-games/`):**
  - 16:10 `2880×1800` (`720×450` eff center): QNN `21.96 → 21.92 ms`, Center HF **`+8.0%`**, Edge HF `−4.0%`, Pan flicker Center `−1.0%` / Edge `+5.8%`.
  - 16:9 `2560×1440` (`800×450` eff center): QNN `21.92 → 22.06 ms`, Center HF **`+13.4%`**, Edge HF `−3.7%`, Pan flicker Center `−9.4%` / Edge `−16.1%`.
- **Live Clair Obscur cost (`4×30 s`, Vulkan Sync `1x_640` vs `1x_640+`, `Single::Super640` active):** Effectively zero live cost (`age50 27.17 vs 27.27 ms`, `J/disp 2.00 vs 2.00`, DX12 service p50 `1.82 → 1.64 ms` `IMPROVED`; primary metrics `INCONCLUSIVE` at `N=4`).

---

## 7. Coverage Ledger (Live vs Offline-Only vs Not Tested)

- **Tested live on AC (`2880×1800` HDR, PresentMon active):**
  - `e56fb43`: Full Step 7a–d in Clair Obscur (`56/56 VALID`) and KCD II (`56/56 VALID`), plus Clair Obscur Step 8 `1x 640+` (`4×30 s`).
  - `d32c0e0`: KCD II Step 7b active gameplay (`8/8 VALID`) + KCD II Step 7b light-load 29 FPS (`8/8 VALID`) + Clair Obscur Step 7b (`8/8 VALID`, caught `p95` bug).
  - `6f6472a`: Clair Obscur Step 7b (`8/8 VALID`, 3/4 blocks `bo=0, 99.7%` active).
  - `f6e802a` (dropped): Clair Obscur Option B 4-arm showdown (`24/24 VALID`).
- **Tested offline only (unit + WARP + Adreno X2-90 + 4/4 `--verify-*` parity self-checks):**
  - Step 2 6-case `fifo_wait2` early-observer test; Step 3 WARP & Adreno 0/8/15/20 ms hold-back GPU-timestamp test & Pure Vulkan `!drawClock` guard; Step 4 backoff/stutter/re-probe/5%-duty unit tests; Step 5 WGC/swapchain/stop-slice Adreno test; Step 6 fixed-limit verdict tests; Step 8 non-front `retireLeases()` & per-ticket cooldown dedup on `SHARED_NTHANDLE` WGC pool + `1x 640+` Hexagon V81 Preset B IQ/flicker eval; `1x 640+` run-validity unit tests.
- **Not tested:**
  - Step 5 `--vk-pace-before-capture` with **active Framewarp fills** (`r35_7d_pace_fw`) — both Clair Obscur (`53 W`) and KCD II (`54 W`) exceed the `45 W` SoC PowerGate (`0` fills).
  - **KCD II Step 7b re-run specifically on `6f6472a`** (verified live on `e56fb43` and `d32c0e0`; offline replay on all 6 KCD II `vk_on` logs confirms `14.3–17.3%` real miss rate >> `9.5%`).
  - **Snapdragon X1** live runs (only Snapdragon X2 Elite Extreme on desk).
