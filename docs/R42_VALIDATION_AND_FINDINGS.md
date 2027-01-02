# HexEn r42 — Validation Report & Engineering Findings

**Frozen Native Commit:** `ab62804` (branch `vk-r42`, base `main` `da933aa` / r41 `portable-20270101-r41`, plus test-only commit `573acd8` in `tests/vk_dx12_async_late_check.cpp`)  
**Host Platform:** Snapdragon X2 Elite Extreme (`X2E-94-100`, Oryon Gen 3 ARM64), Adreno X2-90 (`32.0.187.1`, Vulkan `1.4.351`), Hexagon V81 (`30.0.230.10000`, QAIRT `2.53.0.261127`), Windows 11 ARM64 (`10.0.28000`), `2880×1800` 120 Hz HDR, AC power, PresentMon active.  
**Sanitized Committed Datasets (`0` personal paths, `0` window titles, `0` raw captures):**
- [r42_kcd2_summary.json](benchmarks/r42_kcd2_summary.json) (`40/40` live AC overlay arms `VALID` + live Step 1b probe)
- [r42_clair_summary.json](benchmarks/r42_clair_summary.json) (`44/44` live AC overlay arms `VALID` + live Step 1b probe)
- [r42_step1b_offline_summary.json](benchmarks/r42_step1b_offline_summary.json) (`13` offline Step 1b minimal probe cases + Step 5c DX12 Adreno X2-90 timing)
- Architecture plan for r43: [R43_WINDOWS_VULKAN_SWAPCHAIN_BYPASS_PLAN.md](R43_WINDOWS_VULKAN_SWAPCHAIN_BYPASS_PLAN.md)

---

## 1. Atomic Commit Map (`vk-r42`, base `da933aa`)

| Step | Commit | Summary & Verdict |
|---|---|---|
| Step 1a/1c/1d | `241a1e8` | Added opt-in `--vk-draw-complete-watch` dedicated `drawObsThread` watching `drawDoneSem`, expanded Vulkan query pool (`12→14`/slot) with pre/post-`scPre` `acquire_wait_gpu_ms` timestamps, added 9-column `frame_stage_split` + 3-way PresentMon join + `over10_pct` reporting in `scripts/display_confirm.py`, and added `test_r42_step1_post_draw_hypothesis_a_vs_b_and_over10`. **PASS.** |
| Step 1b | `1054768` | Built standalone `tests/vk_minimal_present_probe.cpp` (0-shader Vulkan 1.4 vs `--dx12` Flip-Model clear+present with dedicated host watcher, swapchain toggles, and optional D3D12 3D contender). **PASS (Hypothesis B proven offline + live in both games).** |
| Step 4 (diag) | `f5249bd` | Added zero-sort O(1) 9-stage `vk_c2s_breakdown` telemetry (`cap_to_present_entry`, `present_wait`, `dx12_wait`, `acquire`, `select_wait`, `upload_cpu`, `record_cmd`, `submit_cpu`, `total_c2s`). **PASS.** |
| Step 5a | `6748cb8` | Added Pure Vulkan `obsThread` non-blocking burst-coalescing + Pure Vulkan `LateApexPolicy` proxy-lead calibration (`last_proxy_service_ms()` when `!dx12_input_active()`), plus `r42_*` benchmark phases. **PASS (`13.1/s → 20.97/s` Pure Vulkan Foveated in *Clair Obscur*, `+5.95/s` `[+3.22, +8.67]` IMPROVED).** |
| Step 4b | `ff4a52d` | Implemented `select()`-before-`dx12_wait` overlap (`--no-vk-overlap-select-dx12` opt-out), fixed `c2sPresWaitSamples` to track only in-`present()` waits, and added Case 7 overlap check to `tests/vk_dx12_async_late_check.cpp`. **TESTED LIVE IN BOTH GAMES → REJECTED AS DEFAULT.** |
| Step 4c | **`ab62804`** | **Frozen native commit:** Reverted `overlap_select_dx12_wait` default back to `false` (kept opt-in `--vk-overlap-select-dx12`) after live A/B showed *KCD II* Foveated `age_p95 +3.71 ms [+1.62, +5.81]` and *Clair Obscur* Uniform `gap_p99 +2.77 ms [+0.94, +4.60]` regressions. Runtime behavior is bit-for-bit identical to `ff4a52d`'s `r42_s4_vk_ser` / `r42_s4f_vk_ser` arms. **PASS.** |
| Test fix | `573acd8` | Test-only stabilization in `tests/vk_dx12_async_late_check.cpp` (dynamic `winmm.dll` `timeBeginPeriod(1)` for Case 7's 6 ms synthetic delay, zero native changes). **PASS (`808/808` unittest + `10/10` C++/Adreno suites).** |

---

## 2. Step 1 (a/b/c/d) — Post-Draw Delay Root Cause: **Hypothesis B Proven**

### 2.1 Live Per-Frame Evidence (4-Block Arm Means & `> 10 ms` Shares, `ff4a52d` Shipped Serial Path)

| Game & Mode | Backend | `cap→sub` mean (`>10%`) | `sub→GPU` mean (`>10%`) | `GPU exec` mean (`>10%`) | `acqWait` mean (`>10%`) | `gpu_end→host` (`drawDoneSem`) | **`host→PM GPU`** (`>10%`) | `gpu_end→PM GPU` (`>10%`) | `PM GPU→screen` (`>10%`) |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|
| ***KCD II* Uni `1x_640`** | Vulkan (`ser`) | `10.04` (`36.4%`) | `11.69` (`34.9%`) | `5.29` (`11.1%`) | **`0.00` (`0.0%`)** | **`0.14` (`0.1%`)** | **`+8.76` (`20.7%`)** | `8.90` (`20.8%`) | `5.87` (`12.6%`) |
| ***KCD II* Uni `1x_640`** | DX12 Overlap | `6.29` (`0.0%`) | `14.91` (`62.7%`) | `4.42` (`8.2%`) | n/a | n/a | n/a | **`0.40` (`0.0%`)** | `5.11` (`6.2%`) |
| ***KCD II* Fov `1x_512`** | Vulkan (`ser`) | `6.99` (`3.1%`) | `12.02` (`39.3%`) | `4.72` (`9.6%`) | **`0.00` (`0.0%`)** | **`0.13` (`0.1%`)** | **`+8.60` (`22.7%`)** | `8.73` (`22.9%`) | `6.27` (`15.6%`) |
| ***KCD II* Fov `1x_512`** | DX12 Overlap | `3.58` (`0.0%`) | `16.18` (`67.2%`) | `3.90` (`7.1%`) | n/a | n/a | n/a | **`0.30` (`0.0%`)** | `5.21` (`6.8%`) |
| ***Clair* Uni `1x_640`** | Vulkan (`ser`) | `25.97*` (`90.5%`) | `10.81` (`28.0%`) | `3.66` (`4.3%`) | **`0.00` (`0.0%`)** | **`0.11` (`0.0%`)** | **`+3.67` (`5.5%`)** | `3.77` (`5.7%`) | `5.88` (`11.6%`) |
| ***Clair* Uni `1x_640`** | DX12 Overlap | `2.99` (`0.0%`) | `21.10` (`63.0%`) | `4.72` (`6.9%`) | n/a | n/a | n/a | **`0.25` (`0.1%`)** | `5.10` (`5.8%`) |
| ***Clair* Fov `1x_512`** | Vulkan (`ser`) | `19.12*` (`92.1%`) | `15.01` (`67.4%`) | `3.27` (`3.8%`) | **`0.00` (`0.0%`)** | **`0.10` (`0.0%`)** | **`+3.62` (`7.5%`)** | `3.72` (`7.8%`) | `6.18` (`12.3%`) |
| ***Clair* Fov `1x_512`** | DX12 Overlap | `2.46` (`0.0%`) | `22.12` (`64.0%`) | `4.41` (`6.1%`) | n/a | n/a | n/a | **`0.23` (`0.0%`)** | `5.25` (`7.0%`) |

*\*In Clair Obscur, Vulkan's `cap→sub` includes r41's intentional ~17–23 ms `LateApex` deferred NPU wait (which shrinks `sub→GPU` by `-7 to -10 ms` and cuts `confirmed_age_p50` by `-28 to -29 ms` vs DX12).*

### 2.2 Step 1b Minimal 0-Shader Clear+Present Probe (Offline + Live Next to Both Games)

| Case (`vk_minimal_present_probe.exe`, PresentMon Mode 8) | Matched `n` | `gpu_end→host` | **`host→PM GPU` mean (`p95`)** | `e2pm > 10 ms` | `gpu_end→screen` |
|---|---:|---:|---:|---:|---:|
| Offline idle: `vk_idle_30` vs `dx12_idle_30` | `114` / `112` | `0.16` / `0.17 ms` | **`+0.81`** (`0.96`) vs **`-0.08`** | `0.0%` / `0.0%` | `5.41` / `6.00 ms` |
| Offline heavy 3D (25 FPS): `vk_heavy_25` vs `dx12_heavy_25` | `109` / `87` | `0.12` / `0.12 ms` | **`+5.08`** (`10.03`) vs **`+0.50`** | **`5.5%`** / `0.0%` | `9.77` / `4.61 ms` |
| Offline heavy 3D (45 FPS): `vk_heavy_45` vs `dx12_heavy_45` | `210` / `193` | `0.09` / `0.10 ms` | **`+3.48`** (`5.96`) vs **`+0.49`** | **`2.9%`** / `0.0%` | `7.67` / `4.45 ms` |
| Offline 45 FPS swapchain toggles (`--no-comp`, `--no-pid`, `--images 2/4`, `--sdr`, `--high-prio`, `--acquire-top`) | `184–221` | `0.09–0.12 ms` | **`+3.02 to +3.82 ms`** (`6.0–10.1`) | `2.7–6.8%` | `7.00–8.17 ms` |
| **Live next to *KCD II*:** `kcd2_min_vk_45` vs `kcd2_min_dx12_45` | `279` / `284` | `0.09` / `0.16 ms` | **`+3.32`** (`10.34`) vs **`-0.07`** | **`6.5%`** / `0.0%` | `8.22` / `5.42 ms` |
| **Live next to *KCD II*:** `kcd2_min_vk_nocomp` / `nopid` | `282` / `280` | `0.09` / `0.09 ms` | **`+2.06`** / **`+2.01 ms`** | `2.6%` / `3.2%` | `7.12` / `7.09 ms` |
| **Live next to *Clair Obscur*:** `clair_min_vk_24` vs `clair_min_dx12_24` | `151` / `182` | `0.08` / `0.10 ms` | **`+1.38`** (`9.48`) vs **`-0.05`** | **`3.3%`** / `0.0%` | `6.35` / `4.85 ms` |
| **Live next to *Clair Obscur*:** `clair_min_vk_nocomp` / `nopid` | `160` / `159` | `0.08` / `0.08 ms` | **`+0.57`** / **`+0.87 ms`** | `0.0%` / `0.0%` | `5.64` / `5.47 ms` |

- **Verdict:** **Hypothesis B is proven** across offline and both live games. **Hypothesis A** (`e2hc = 0.08–0.16 ms`) and **Step 1c `acquireSem` inflation** (`acquire_wait_gpu_ms = 0.00 ms`) are both **ruled out**. Both APIs experience the same genuine Adreno mid-renderpass preemptions (`recon_after_acq_ms` `8.7–11.4% > 10 ms` in *KCD II*, `3.6–4.3%` in *Clair*, matching DX12's `7.1–8.3%` and `6.1–6.9%`).
- **Action taken:** Wrote [R43_WINDOWS_VULKAN_SWAPCHAIN_BYPASS_PLAN.md](R43_WINDOWS_VULKAN_SWAPCHAIN_BYPASS_PLAN.md) (not built in r42) and corrected the root-cause notes in [R40_VALIDATION_AND_FINDINGS.md](R40_VALIDATION_AND_FINDINGS.md), [R40_RELEASE.md](R40_RELEASE.md), and [CHANGELOG.md](CHANGELOG.md).

---

## 3. Step 4 — *KCD II* `capture → submit` Breakdown, Overlap A/B & Game-FPS Closure

### 3.1 9-Stage `vk_c2s_breakdown` (*KCD II* `ff4a52d`, 4-Block Means)

| Sub-Stage inside `capture → submit` (ms) | Uni Serial (`ab62804` default) | Uni Overlap (`--vk-overlap-select-dx12`) | Fov Serial (`ab62804` default) | Fov Overlap (`--vk-overlap-select-dx12`) |
|---|---:|---:|---:|---:|
| `cap_to_present_entry` | `1.11` (`p50 0.47`) | `1.10` (`p50 0.46`) | `1.01` (`p50 0.41`) | `1.01` (`p50 0.40`) |
| `present_wait` (in-`present()` only) | `0.60` (`p50 0.00`) | `0.50` (`p50 0.00`) | `0.44` (`p50 0.00`) | `0.61` (`p50 0.00`) |
| **`dx12_wait`** | **`2.64` (`p95 4.92`)** | **`0.03` (`p95 0.00`)** | **`3.01` (`p95 5.44`)** | **`0.87` (`p95 3.13`)** |
| `acquire` (`vkAcquireNextImageKHR`) | `0.03` | `0.02` | `0.03` | `0.02` |
| **`select_wait`** (Oryon CPU align) | `5.29` (`p50 5.24`) | `5.79` (`p50 5.81`) | `2.40` (`p50 2.34`) | `2.99` (`p50 2.88`) |
| `upload_cpu` / `record_cmd` / `submit_cpu` | `0.76 / 0.14 / 0.12` | `0.75 / 0.14 / 0.12` | `0.48 / 0.14 / 0.12` | `0.55 / 0.15 / 0.13` |
| **`total_c2s`** (`>10 ms` share) | `10.58` (`36.4%`) | **`8.35` (`3.5%`)** | `7.52` (`3.1%`) | **`6.21` (`4.0%`)** |
| `capture → on_screen` p50 (glass-to-glass) | `35.13 ms` | **`31.80 ms` (`-3.33`)** | `31.05 ms` | **`29.62 ms` (`-1.43`)** |

### 3.2 Why `--vk-overlap-select-dx12` Was Rejected as Default ON (`ab62804`)
Although running `select()` before `dx12_wait` eliminated `dx12_wait` (`2.64→0.03 ms` Uniform, `3.01→0.87 ms` Foveated), cut glass-to-glass `capture → on_screen` p50 (`-3.33 / -1.43 ms`), and cut `dx12_late_draw_rate` (`0.16→0.08%` / `0.46→0.12%`), it **failed our strict pass gate in both games**:
- ***KCD II* Foveated (`ovl` vs `ser`):** **`age_p95 +3.71 ms [+1.62, +5.81]` REGRESSED** (limit `5.0 ms`) and **`confirmed_age_p50 +1.62 ms [+0.03, +3.22]` REGRESSED** — latching `pipe.ready_effect` 2.8 ms earlier crossed right over the completion window of frame `N-1`'s `1x_512` Hexagon inference. (*KCD II* Uniform `ovl` vs `ser` was `fresh_s` & `cAge95 +2.05 [-1.96, +6.06]` `INCONCLUSIVE`, with `age_p50 -1.13 ms` IMPROVED.)
- ***Clair Obscur* Uniform (`ovl` vs `ser`):** Starting `LateApexPolicy` 1.2 ms earlier pushed `1x_640` into its 28 ms budget (`own_catches 614 → 538`, triggering backoff in block 3), regressing **`gap_p99 +2.77 ms [+0.94, +4.60]` REGRESSED** and **`long_gap_share +0.47 pp [+0.11, +0.84]` REGRESSED** (`fresh_s -0.78/s`, `cAge50 +7.64 ms`, `INCONCLUSIVE`).
- **And r40's `-2.99 FPS` *KCD II* Uniform deficit is already gone on `ab62804` (`ser`):** With r41's 4-slot `CorrectionRing` + deferred Late Apex already landed, Vulkan (`ser`) now **leads DX12 Overlap on `game_fps`** in *KCD II* Uniform (`43.75` vs `43.48`, `+0.27`), *KCD II* Foveated (`45.48` vs `44.45`, `+1.03`), *Clair Obscur* Uniform (`25.17` vs `24.12`, `+1.05 [+0.82, +1.28]` **IMPROVED**), and *Clair Obscur* Foveated (`25.43` vs `24.14`, `+1.30 [+1.18, +1.42]` **IMPROVED**).

---

## 4. Step 5 — Pure Vulkan Inversion Fix, DX12 `8×8` Repeat Gate & DX12 Graphics-Lane Note

### 4.1 Step 5a — Pure Vulkan *Clair Obscur* (`--vk-dx12-input off`, Android/Linux Path)

**Root cause of r40's `13.1/s` foveated vs `17.5/s` uniform inversion:** Under heavy UE5 load on Adreno's single Windows graphics queue, ~40% of Pure Vulkan proxies drain in back-to-back coupled pairs (`~1.5 ms` apart). Because `2 × 14.5 ms` (`1x_512`) fits inside one `41.7 ms` game frame, the second inference overwrote the first unconsumed `ready_effect` before the next display (`fresh/s = 13.1/s`), whereas `2 × 22.1 ms` (`1x_640`) spanned two frames (`17.5/s`, `age50 = 83.6 ms`).

**Fix (`6748cb8`) & Live Proof (`r42_step5a_pure_vk`, 4 blocks):**

| Pure Vulkan Arm (`ff4a52d`, `--vk-dx12-input off`) | Game FPS | Disp FPS | **Fresh/s** | `cAge50 / cAge95` | `gap95 / gap99` | Pick p50 | J / disp |
|---|---:|---:|---:|---:|---:|---:|---:|
| `r42_pvk_fov_nola` (`1x_512`, `--no-vk-late-apex`) | `25.42` | `26.01` | `15.03` | `89.1 / 159.4 ms` | **`46.8 / 54.7 ms`** | `14.4 ms` | `1.718` |
| **`r42_pvk_fov` (`1x_512`, shipped defaults)** | **`25.37`** | **`26.00`** | **`20.97` (`+5.95/s`)** | **`84.4 / 149.9 ms`** | `51.9 / 61.5 ms` | **`14.1 ms`** | **`1.719`** |
| `r42_pvk_uni` (`1x_640`, shipped defaults) | `25.08` | `25.74` | `21.66` | `96.5 / 166.8 ms` | `58.4 / 68.2 ms` | `21.4 ms` | `1.817` |

- **Paired verdicts:**
  - `r42_pvk_fov` vs `r42_pvk_fov_nola`: **`fresh_s +5.95/s [+3.22, +8.67]` IMPROVED** (`15.03 → 20.97/s`, closing r40's `13.1/s` inversion!), `game_fps / disp_fps / J/disp` `NO MEANINGFUL LOSS`, `cAge50 -4.69 ms` & `cAge95 -9.52 ms` `INCONCLUSIVE`, with a disclosed **`gap_p95 +5.14 ms [+3.34, +6.93]` REGRESSED** (`46.8 → 51.9 ms`) and `age_p50 +11.05 ms` (selection-time wait; on-screen `cAge50` improved `-4.7 ms`). Note: `direct.superseded` was `0` on `fov`, confirming **100% of the `+5.95/s` gain came from calibrating `LateApexPolicy`'s Pure Vulkan proxy lead (`last_proxy_service_ms()`)**.
  - `r42_pvk_fov` vs `r42_pvk_uni`: Foveated beats Uniform on **`game_fps +0.30 [+0.07, +0.53]` IMPROVED**, **`age_p95 -15.47 ms [-22.80, -8.13]` IMPROVED**, **`gap_p99 -6.72 ms [-11.90, -1.53]` IMPROVED**, and **`J/disp -0.097 [-0.120, -0.074]` IMPROVED**, while closing the `fresh/s` gap (`-0.69 [-4.51, +3.14]`, `INCONCLUSIVE`).

### 4.2 Step 5b — DX12 `8×8` vs `16×16` Repeat Gate (*Clair Obscur*, `var_speed`, `--eval-motion-match 8`, 4 blocks)
- **Picture Gate: PASS (`3/3 IMPROVED`):**
  - `mme_bad_pct`: `11.05% → 8.64%` (**`-2.41 pp [-2.63, -2.19]` IMPROVED**)
  - `mme_bad_moving_pct`: `17.72% → 13.77%` (**`-3.95 pp [-4.24, -3.66]` IMPROVED**)
  - `mme_bad_still_pct`: `0.130% → 0.068%` (**`-0.062 pp [-0.100, -0.025]` IMPROVED**)
- **Speed / Delay / Power (`6/7` primary PASS, `0` regressions):** `game_fps +0.02`, `disp_fps -0.15`, `fresh_s +0.14`, `age_p95 -0.92 ms`, `gap_p95 +0.39 ms`, `J/disp +0.007` all **NO MEANINGFUL LOSS**. r40's `+1.5 pp` `long_gap_share` concern disappeared completely (**`+0.11 pp [-1.26, +1.47]`**, `1.38% → 1.49%`). Only `confirmed_age_p95` was **`-0.03 ms [-10.38, +10.32]` INCONCLUSIVE** (dead-zero mean with UE5 4-block tail variance).
- **Decision (approved):** Keep **`--dx12-flow-8x8` ON by default**.

### 4.3 Step 5c — DX12 Light-Load Graphics Lane Note (Note Only — DX12 Untouched)
- **Confirmed in `native/dx12_hybrid.hpp:2403–2449`:** When `ProxyRouter` routes to the graphics lane under light load, `inline_gpu_flow_step` does not dispatch short steps (`step_draws = 0`) and passes `catchup_steps = 0` to `csFlowCatchup`, causing `8×8` flow to execute the full 81-candidate `±4` unguided search on 4× as many tiles.
- **Measured on Adreno X2-90 (`2880×1800` HDR textured pan, `60` frames × 2 mirrored rounds, `results/r42_step5c`):**
  - `640×360` `8×8`: guided (`step=1`) **`0.097–0.102 ms`** vs graphics-lane unguided **`0.207 ms`** (`~2.1×`, up to `0.416 ms` at lower idle DVFS).
  - `512×288` `8×8`: guided (`step=1`) **`0.048–0.049 ms`** vs graphics-lane unguided **`0.153–0.163 ms`** (`~3.2×`).
  - `step_draws = 0` confirmed on the graphics lane. Logged for future DX12 tuning.

### 4.4 Step 5d — True 60+ FPS Light-Load Real Game
- **Deferred / Not Run:** No non-GPU-bound 60+ FPS real game was tested in this session (deferred per user request; synthetic 24/60/120 FPS light-load checks passed on idle silicon in `vk_draw_timing_check`).

---

## 5. Final Live Summary Table (Shipped Defaults `ab62804` ≡ `ff4a52d ser` vs DX12 Overlap, 4 Paired Blocks)

| Game & Mode | Path | Game FPS | Disp FPS | Fresh/s | `cAge50 / cAge95` | `gap95 / gap99` | J / disp | Paired Gate vs DX12 (Vulkan − DX12) |
|---|---|---:|---:|---:|---:|---:|---:|---|
| ***Clair* Fov `1x_512`** | **Vulkan** | **`25.43`** | **`26.19`** | **`24.93`** | **`42.8 / 86.5 ms`** | **`47.2 / 54.9 ms`** | **`1.718`** | **`7/7 PRIMARY IMPROVED`** (`gFPS +1.30`, `dFPS +0.26`, `fr +1.13`, `age95 -11.6`, `cAge95 -30.8`, `gap95 -1.56`, `J -0.021`) |
| ***Clair* Fov `1x_512`** | DX12 | `24.14` | `25.94` | `23.80` | `71.8 / 117.4 ms` | `48.7 / 56.0 ms` | `1.739` | — |
| ***Clair* Uni `1x_640`** | **Vulkan** | **`25.17`** | `25.85` | **`24.40`** | **`45.8 / 111.3 ms`** | `48.7 / 60.4 ms` | **`1.791`** | `6/7 PASS` (`gFPS +1.05`, `fr +1.39`, `cAge50 -27.9` IMPROVED; `age95 -10.7` `INCONCLUSIVE`; `long_gap +0.62 pp` non-primary `REGRESSED`) |
| ***Clair* Uni `1x_640`** | DX12 | `24.12` | `25.98` | `23.02` | `73.7 / 117.7 ms` | `48.2 / 56.7 ms` | `1.799` | — |
| ***KCD II* Fov `1x_512`** | Vulkan | **`45.48`** | `44.90` | **`34.97`** | `67.8 / 119.7 ms` | `39.4 / 58.4 ms` | `1.107` | `gFPS +1.03`, `fr +0.18` ahead; **`cAge95 +15.6 ms`, `gap99 +15.8 ms` `REGRESSED` (100% Hypothesis B WSI tax)** |
| ***KCD II* Fov `1x_512`** | DX12 | `44.45` | `45.68` | `34.79` | **`66.7 / 104.1 ms`** | **`36.2 / 42.6 ms`** | `1.094` | — |
| ***KCD II* Uni `1x_640`** | Vulkan | **`43.75`** | `43.24` | `33.60` | `83.8 / 130.1 ms` | `40.6 / 59.3 ms` | `1.220` | `gFPS +0.27` ahead (r40 `-2.99` deficit gone); **`cAge95 +12.7 ms`, `gap99 +16.2 ms` `REGRESSED` (100% Hypothesis B WSI tax)** |
| ***KCD II* Uni `1x_640`** | DX12 | `43.48` | `44.36` | `34.28` | **`81.3 / 117.5 ms`** | **`39.7 / 43.0 ms`** | `1.213` | — |

### 5.1 r43 Step 1c Picture-Delay Re-Score (Starts at Pickup `t_frame0`, Pre-Pickup Waits Excluded)

Re-scoring committed r42 arms (`ff4a52d`, `N=4`) on `capture_to_on_screen_ms` (starts at pickup `t_frame0`, **not** `captured_source_ms` — DX12 comparisons are therefore provisional until r43 Step 1a measures pre-pickup `source_to_pickup_ms` on both backends):

| Game & Comparison (`ff4a52d`, `N=4`, starts at pickup `t_frame0`) | Arm A mean / p95 | Arm B mean / p95 | `B − A` mean (95% CI) | `B − A` p95 (95% CI) | Pickup-to-Screen Verdict |
|---|---:|---:|---|---|---|
| ***Clair* Fov `1x_512`:** `vk_ser` vs `dx12` | `34.46 / 74.14 ms` | `47.30 / 82.17 ms` | **`+12.83 [+9.97, +15.69] ms`** | **`+8.03 [+7.24, +8.82] ms`** | **REGRESSED** (provisional) |
| ***Clair* Uni `1x_640`:** `vk_ser` vs `dx12` | `34.16 / 73.91 ms` | `50.09 / 85.83 ms` | **`+15.93 [+14.55, +17.31] ms`** | **`+11.92 [+8.87, +14.97] ms`** | **REGRESSED** (provisional) |
| ***KCD II* Fov `1x_512`:** `vk_ser` vs `dx12` | `29.17 / 58.52 ms` | `38.74 / 80.69 ms` | **`+9.57 [+8.26, +10.88] ms`** | **`+22.17 [+20.74, +23.61] ms`** | **REGRESSED** (provisional) |
| ***KCD II* Uni `1x_640`:** `vk_ser` vs `dx12` | `31.13 / 64.24 ms` | `41.78 / 82.05 ms` | **`+10.65 [+10.11, +11.19] ms`** | **`+17.81 [+14.71, +20.91] ms`** | **REGRESSED** (provisional) |
| ***Clair* Pure VK `1x_512`:** `pvk_fov` vs `pvk_fov_nola` | `39.39 / 81.56 ms` | `50.99 / 87.79 ms` | **`+11.60 [+9.93, +13.27] ms`** | **`+6.22 [+1.88, +10.56] ms`** | **REGRESSED** (~20% absorbed) |
| ***Clair* DX12 `8×8` vs `16×16`** | `34.40 / 74.30 ms` | `34.94 / 74.12 ms` | `+0.54 [-0.52, +1.60] ms` | `-0.17 [-0.85, +0.50] ms` | NO MEANINGFUL LOSS |

---

## 6. Reviewer LEADs Audited

| LEAD | Outcome | Evidence |
|---|---|---|
| **Step 1 Hyp A** (hidden tile work after draw-end stamp) | **REJECTED** | `gpu_end → host_complete = 0.08–0.16 ms` (`0.0–0.1% > 10 ms`) across offline & both live games. |
| **Step 1 Hyp B** (driver's own `vkQueuePresentKHR` graphics work queues behind game) | **CONFIRMED** | `host_complete → PM GPU = +8.6–8.8 ms` (`21–23% > 10 ms`) in *KCD II*, `+3.6–3.7 ms` (`5.5–7.5%`) in *Clair Obscur*, and `+1.4–5.1 ms` on 0-shader minimal probe. |
| **Step 1c `acquireSem` wait** counted as draw time | **REJECTED** | `acquire_wait_gpu_ms = 0.00 ms` (`0.0% > 10 ms`) everywhere; `> 10 ms` draws are real mid-renderpass preemptions on both APIs. |
| **Step 2/3 post-submit GPU late latch** | **DEFERRED / REVISIT IF NEEDED IN r43** | r41's spec-valid CPU `--vk-late-apex deferred` captured `98.8–99.7%` of own-frame completions (`-28 to -34 ms` `cAge50`), but r42's gate did not measure picture delay (`capture_to_on_screen_ms` rose `+4.18 / +8.97 / +11.60 ms`); r43 Step 2 evaluates short-queue filtering and reports GPU-latch counterfactual counts if a mode cannot pass `<= +3 ms`. |
| **Step 4 `dx12_wait` causes `-2.99 FPS` *KCD II* deficit** | **PARTIALLY WRONG** | `dx12_wait` (`2.6–3.0 ms`) was indeed serial before `select_wait` (`2.4–5.3 ms`), **but** overlapping them regressed `age_p95` (*KCD II* Fov) and `gap_p99` (*Clair* Uni); meanwhile r41's `CorrectionRing` + Late Apex had already eliminated r40's `-2.99 FPS` deficit (Vulkan `ser` now leads DX12 on game FPS in all 4 modes). |
| **Step 5c DX12 graphics lane `step_count = 0`** | **CONFIRMED** | `native/dx12_hybrid.hpp:2403–2449`, `step_draws = 0`, `2.1–3.2×` slower unguided `8×8` pass (`0.15–0.42 ms`). |

---

## 7. Idle-GPU Verification Gate (`ab62804` + test-only `573acd8`)

All checks executed on a verified idle GPU (`KingdomCome` & `Sandfall` closed):
- [x] **Full repo `unittest discover -s tests`:** **`808/808` PASS** (`skipped=17`, `0` failures, `0` errors; `test_vk_dx12_async_late_check` re-verified `OK` after `573acd8`).
- [x] **10/10 standalone C++ & Adreno hardware suites PASS:** `late_apex_telemetry_test`, `correction_ring_test`, `late_apex_policy_test`, `motion_match_eval_test`, `motion_replay --self-test`, `vk_corr_ring_live_check`, `vk_draw_timing_check`, `vk_dx12_auto_check`, `vk_dx12_async_late_check` (all 7 cases incl. Case 7 overlap `6.98→0.00 ms`), `vk_flow_catchup_bench --quick`.
- [x] **6/6 overlay `--verify-*` parity checks PASS:** `--verify-vk-sync`, `--verify-vk-selfcheck`, `--verify-vk-recovery`, `--verify-sync-overlap`, `--verify-sync-selfcheck`, `--verify-async-zerocopy`.
- [x] **`scripts/verify_project_health.py`:** Verified after doc/benchmark commit.
