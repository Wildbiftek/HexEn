# HexEn r43 — Validation Report & Engineering Findings

**Frozen Native Validation Commit:** `69ba51d` (plus Windows default-ON promotion `89c0c12` flipping `vk_win_presenter` default `0→1` in `native/universal_hexagon_overlay.cpp` with zero rendering/shader changes, and test-harness `-ldcomp` fix in `e089af2`)  
**Host Platform:** Snapdragon X2 Elite Extreme (`X2E-94-100`, Oryon Gen 3 ARM64), Adreno X2-90 (`32.0.187.1`, Vulkan `1.4.351`), Hexagon V81 (`30.0.230.10000`, QAIRT `2.53.0.261127`), Windows 11 ARM64 (`10.0.28000`), `2880×1800` 120 Hz HDR, AC power, PresentMon active.  
**Sanitized Committed Datasets (`0` personal paths, `0` raw window titles, `0` raw captures):**
- [r43_kcd2_summary.json](benchmarks/r43_kcd2_summary.json) (`36/36` final `69ba51d` arms `VALID` across `N=6` mirrored blocks Uniform & Foveated + Step 2a shadow forensics + Step 4 lifecycle check)
- [r43_clair_summary.json](benchmarks/r43_clair_summary.json) (`36/36` final `69ba51d` arms `VALID` across `N=6` mirrored blocks Uniform & Foveated + `N=4` Step 5b Pure Vulkan + Step 2a/2b/2c live arms)
- [r43_step3_presenter_probe_summary.json](benchmarks/r43_step3_presenter_probe_summary.json) (offline & live capture-driven Windows presenter bakeoff)
- Updated architecture record: [R43_WINDOWS_VULKAN_SWAPCHAIN_BYPASS_PLAN.md](R43_WINDOWS_VULKAN_SWAPCHAIN_BYPASS_PLAN.md)

---

## 1. Atomic Commit Map (`vk-r43`, base `cdd476d`)

| Step | Commit | Summary & Verdict |
|---|---|---|
| Step 1 | `1390d72` | Added signed `source_to_pickup_ms` (`t_frame0 - captured_source_ms`) to `frame_stage_split` on both Vulkan and DX12 (Async & Sync), promoted `picture_delay_mean_ms` (`≤ 3.0 ms`) and `picture_delay_p95_ms` (`≤ 5.0 ms`) to mandatory primary gate metrics in `scripts/bench_stats.py` & `scripts/display_confirm.py`, re-scored published r41/r42 arms, and corrected r41/r42 notes & `docs/CHANGELOG.md`. **PASS (`32/32` unit tests).** |
| Step 2 | `74b9f38` | Extended `--vk-late-apex shadow` with per-frame short-queue & GPU-latch forensics (`scripts/r43_late_apex_analysis.py`), added opt-in `--vk-late-apex-marker` (default OFF) and opt-in `--vk-late-apex-net-guard` (default OFF, `probe_burst=12`), and ran full live *Clair Obscur* (shadow, budget sweep, capture marker, Pure Vulkan) and *KCD II* (shadow) suites. **NO CPU-SIDE WAIT PASSED BOTH LIMITS → KEPT r42 DEFAULTS UNCHANGED (user-approved); GPU-side late latch flagged for r44 (`53.9–56.7%` qualifying in *Clair*).** |
| Step 3 | `e4d4843` | Built capture-driven `tests/vk_win_presenter_probe.cpp` + `scripts/r43_step3_probe.py`, corrected `R43_WINDOWS_VULKAN_SWAPCHAIN_BYPASS_PLAN.md` (`IPresentationManager` fence model & R27 single-handover root cause), discovered Adreno SDR `B8G8R8A8_UNORM` external-import UBWC black bug vs `R8G8B8A8_UNORM` UBWC preservation, discovered zero-copy DXGI `FLIP_DISCARD` backbuffer sharing (`CreateSharedHandle` = `S_OK`), and proved Go Line next to live *KCD II* & *Clair Obscur*. **GO LINE PASSED.** |
| Step 4 | **`69ba51d`** | **Frozen native commit:** Added Windows-only (`#ifdef _WIN32`) opt-in `--vk-win-presenter vkswapchain\|dxgi` (default `vkswapchain`; non-Windows compiles zero Windows presenter code): opaque `IDXGISwapChain3` (`FLIP_DISCARD`, `BufferCount=3`, `SetMaximumFrameLatency(2)`, HDR `R16G16B16A16_FLOAT` / SDR `R8G8B8A8_UNORM`), zero-copy Vulkan import, shared `ID3D12Fence` → `presentQueue->Wait` + `Present1(1,0)`, single-consumption `waitDxgiLatencySliced()` pacing matching `fifo_wait2` & Late Apex `wsiPaced`, automatic fallback to `vkswapchain` on failure or `--vk-framewarp`. **PASS in *KCD II* (`-8.82 / -8.60 ms`, 9/9 PASS in both modes) & *Clair Obscur* (`-4.46 ms` Fov 9/9 PASS; `-4.32 ms` Uni 8/9 PASS / 1 INCONCLUSIVE `age_p95`, 0 regressions). Kept opt-in pending user decision.** |
| Step 5 | `e089af2` | Added `-ldcomp` to 9 standalone Vulkan C++ test harnesses in `tests/test_pipeline.py` (zero native/shader changes), ran the full idle-GPU verification gate (**`811/811` repo tests**, `--verify-vk-selfcheck`, `verify_project_health.py`), live resize check, Step 5c delay breakdown, sanitized `docs/benchmarks/r43_*.json`, and r43 validation docs & changelog. **PASS.** |
| Release promotion | `89c0c12` | Promoted `--vk-win-presenter dxgi` to **default ON on Windows** (`#ifdef _WIN32` in `native/universal_hexagon_overlay.cpp`, adding `--no-vk-win-presenter` opt-out and automatic `vkswapchain` fallback when `--vk-framewarp` is passed without an explicit `dxgi` flag). Verified `3/3` live desktop smoke cases (`default → dxgi`, `--no-vk-win-presenter → vkswapchain`, `--vk-framewarp → vkswapchain`), `--verify-vk-selfcheck`, and `43/43` unit/self-check tests. **PASS.** |

---

## 2. Step 1 — True Picture Delay in the Gate & r41/r42 Re-Score

### 2.1 How Much Time Passes Before Pickup (`source_to_pickup_ms`)
Adding `source_to_pickup_ms = t_frame0 - captured_source_ms` to both Vulkan and DX12 `frame_stage_split` proved that DX12's lower glass-to-glass picture delay is **real** and not hidden pre-pickup wait:

| Game & Mode (`N=6`, frozen `69ba51d`) | `vk_sc` `s2p` mean | `vk_dxgi` `s2p` mean | `DX12 Overlap` `s2p` mean | Note |
|---|---:|---:|---:|---|
| ***KCD II* Uniform `1x_640`** | `+2.77 ms` | `+2.19 ms` | **`+0.52 ms`** | `vk_dxgi` trims `-0.59 ms` pre-pickup wait vs `vk_sc` |
| ***KCD II* Foveated `1x_512`** | `+1.69 ms` | `+1.13 ms` | **`+0.56 ms`** | Both backends are within `0.6–1.1 ms` |
| ***Clair Obscur* Uniform `1x_640`** | `-1.93 ms` | `-2.16 ms` | `-0.79 ms` | Slight negative WGC `SystemRelativeTime` clock offset (~`-2 ms`) on both |
| ***Clair Obscur* Foveated `1x_512`** | `-2.38 ms` | `-2.47 ms` | `-0.17 ms` | Both backends pick up immediately with negligible pre-pickup queuing |

### 2.2 Published r41 & r42 Re-Score (Starts at Pickup `t_frame0`, Pre-Pickup Excluded)
- **r41 (`9aabe30`, `N=6`, *Clair Obscur*, `vk_def − vk_off`):** Uniform `1x_640` added **`+8.97 [+7.14, +10.79] ms`** mean / **`+5.34 [+3.70, +6.99] ms`** p95 (`~55%` wait absorbed, **REGRESSED**); Foveated `1x_512` added **`+4.18 [+2.75, +5.62] ms`** mean (`~68–70%` absorbed, **REGRESSED**) / `-1.38 [-4.08, +1.32] ms` p95. *KCD II* was unaffected (`-0.02 ms` Fov / `+0.24 ms` Uni, stand-down active).
- **r42 (`ff4a52d`, `N=4`, `vk_ser − dx12`):** *Clair* Fov **`+12.83 [+9.97, +15.69] ms`**, *Clair* Uni **`+15.93 [+14.55, +17.31] ms`**, *KCD II* Fov **`+9.57 [+8.26, +10.88] ms`**, *KCD II* Uni **`+10.65 [+10.11, +11.19] ms`**; Pure Vulkan *Clair* Fov (`pvk_fov − pvk_fov_nola`) **`+11.60 [+9.93, +13.27] ms`** (`~20%` absorbed).
- All three required corrections (partial wait absorption, `real_ptd_p95` wait-shift caveat, and Foveated NR OFF default clarification) were committed to [R41_VALIDATION_AND_FINDINGS.md](R41_VALIDATION_AND_FINDINGS.md), [R42_VALIDATION_AND_FINDINGS.md](R42_VALIDATION_AND_FINDINGS.md), and [CHANGELOG.md](CHANGELOG.md) in `1390d72`.

---

## 3. Step 2 — Late Apex Short-Queue Forensics, Budget Sweep & Capture Marker

### 3.1 Step 2a Shadow Forensics (`s2g < 10 ms` Predictors & GPU-Side Late Latch Reference)

| Game & Mode | Draws | Short-Queue (`s2g < 10 ms`) | `s2g` mean | Best History Predictor (ROC AUC) | **GPU-Side Latch Own-Frame (`≥ 0 / ≥ 2 / ≥ 4 ms`)** |
|---|---:|---:|---:|---|---|
| ***Clair* Uniform `1x_640`** | `1,465` | `32.7%` | `24.95 ms` | `prev_game_present_gap_low` (`0.664`) | **`57.3% / 56.7% / 55.4%`** |
| ***Clair* Foveated `1x_512`** | `1,478` | `32.8%` | `24.69 ms` | `prev_game_present_gap_low` (`0.655`) | **`54.2% / 53.9% / 53.4%`** |
| ***KCD II* Uniform `1x_640`** | `2,490` | `63.9%` | `11.87 ms` | `last4_mean_low` (`0.654`) | `15.1% / 14.0% / 12.4%` |
| ***KCD II* Foveated `1x_512`** | `2,577` | `61.4%` | `12.62 ms` | `last4_short_count` (`0.634`) | `20.5% / 18.8% / 17.6%` |

- **Fundamental CPU-side ceiling:** History predictors are weak (`AUC 0.63–0.66`), and even an **impossible future-knowing oracle** (`wait iff s2g ≥ 10 ms`) catches at most `66.6%` (Uni) / `67.2%` (Fov) in *Clair Obscur* — below Step 2's `70%` own-catch bar!

### 3.2 Step 2b Budget Sweep & Step 2c Capture Marker (*Clair Obscur*, `N=4`, `vkswapchain`)

| Mode & Arm (`N=4`) | Game FPS | Fresh/s | Pic Delay (mean / p95) | Confirmed Age (p50 / p95) | Gap p95 | Own Catches | vs `off` `pic_mean` (95% CI) & Verdict |
|---|---:|---:|---:|---:|---:|---:|---|
| **Fov** `off` | `24.99` | `24.39` | `43.57 / 85.8 ms` | `81.2 / 129.8 ms` | `49.7 ms` | `0` | Baseline |
| **Fov** `budget 8 ms` | `24.99` | `24.45` | `43.00 / 83.7 ms` | `80.9 / 128.4 ms` | `49.6 ms` | `0` | `-0.57 ms` (`0%` catches — no-op) |
| **Fov** `budget 12 ms` | `24.97` | `24.46` | `44.24 / 83.7 ms` | `81.8 / 129.2 ms` | `49.8 ms` | `0` | `+0.67 ms` (`0%` catches — no-op) |
| **Fov** `budget 16 ms` | `24.96` | `20.58` | `49.28 / 91.9 ms` | `80.2 / 131.6 ms` | `55.6 ms` | `181` | **`+5.71 ms` REGRESSED** (timeout cliff, `fresh -3.8/s`) |
| **Fov** `budget 28 ms` *(today)* | `25.00` | `24.22` | `48.22 / 85.8 ms` | **`45.2 / 114.0 ms`** | `50.2 ms` | **`634`** | **`+4.65 [+3.46, +5.83] ms` REGRESSED** (`cAge50 -36 ms`) |
| **Fov** `marker` *(Step 2c)* | `24.95` | `23.33` | `42.14 / 85.9 ms` | `80.5 / 129.5 ms` | `54.5 ms` | `33` | **REJECTED** (`gap95 +5.13 ms`, `fresh -1.08/s`, 84% early exit) |
| **Uni** `off` | `24.64` | `23.62` | `45.05 / 89.9 ms` | `82.5 / 137.7 ms` | `50.5 ms` | `0` | Baseline |
| **Uni** `budget 8 / 12 / 16` | `24.72` | `24.05` | `44.26–45.24 ms` | `82.2–82.6 / 129–133` | `50.3 ms` | `0` | `0%` catches (NPU `~23.8 ms > 16 ms`) |
| **Uni** `budget 28 ms` *(today)* | `24.70` | `23.79` | `50.51 / 92.0 ms` | **`47.5 / 115.0 ms`** | `52.0 ms` | **`605`** | **`+5.46 [+1.09, +9.81] ms` REGRESSED** (`cAge50 -35 ms`) |
| **Uni** `marker` *(Step 2c)* | `24.79` | `22.73` | `44.52 / 94.0 ms` | `81.8 / 135.4 ms` | `59.8 ms` | `40` | **REJECTED** (`gap95 +10.45 ms`, `fresh -1.07/s`, 83% early exit) |
| **Pure VK Fov** `nola` *(off)* | `26.21` | `16.29` | `37.91 / 77.7 ms` | `94.2 / 139.6 ms` | `49.9 ms` | `0` | Baseline (`r43_step2_pvk_clair`, `N=4`) |
| **Pure VK Fov** `default` *(today)* | `26.04` | **`22.18`** | `48.44 / 85.8 ms` | `83.5 / 126.9 ms` | `55.6 ms` | `92` | **`+10.53 [+5.49, +15.56] ms` REGRESSED** (`+5.89/s` fresh trade) |

- **Why `--vk-late-apex-marker` failed:** On Adreno WDDM, a 0-command-buffer timeline-signal `vkQueueSubmit2` exits at `~2.9 ms` (`83–84%` early) without queuing behind the external D3D12 game's render passes, while the extra per-frame submit regresses `gap_p95` by `+5.13 / +10.45 ms`.
- **Whole-path net-cost guard (`--vk-late-apex-net-guard`):** Correctly detected the `+4.8–6.3 ms` net cost (`> 3.0 ms`) and tripped backoff (`net_cost_backoffs = 1`), kept opt-in default OFF alongside `--vk-late-apex-marker`.
- **Decision (user-approved):** Keep r42 Late Apex defaults unchanged in r43 (no CPU wait satisfies both `≤ +3 ms` picture delay and `≥ 70%` catches); pursue a **GPU-side late latch** in r44 (`0 ms` CPU wait, `53.9–56.7%` qualifying in *Clair Obscur*).

---

## 4. Step 3 — Windows Presenter Bakeoff (`tests/vk_win_presenter_probe.cpp`)

Full offline & live capture-driven results (`2880×1800` 120 Hz HDR, PresentMon QPC clock; see [R43_WINDOWS_VULKAN_SWAPCHAIN_BYPASS_PLAN.md](R43_WINDOWS_VULKAN_SWAPCHAIN_BYPASS_PLAN.md) Section 6 for complete format/UBWC matrix):

| Suite & Mode | PM `e2pm` (`>10 ms`) | PM `e2o` mean / p95 | vs DX12 `e2o` | PM M8 / Comp IFlip | Verdict |
|---|---:|---:|---:|---:|---|
| **Offline heavy (`45 FPS`, `dl=5 / dl=40`)** | | | | | |
| `dx12` (control) | `0.58 / 0.61 ms` (`0.0%`) | `4.92 / 4.45 ms` | `0.00 ms` | `100%` / — | Control |
| `comp_gpu` (`d11Ctx4->Wait`) | **`0.63 / 0.64 ms` (`0.0%`)** | **`5.11 / 4.31 ms`** | **`+0.19 / -0.14 ms`** | `100%` / `100%` | **PASS** |
| `comp_cpu` (host wait + empty D3D11) | `0.78 / 0.80 ms` (`0.0 / 0.5%`) | `5.09 / 4.90 ms` | `+0.17 / +0.45 ms` | `100%` / `100%` | **PASS** |
| `dxgi_direct_gpu` (zero-copy DXGI BB) | **`0.64 / 0.66 ms` (`0.0%`)** | **`5.24 / 4.66 ms`** | **`+0.32 / +0.21 ms`** | `100%` / — | **PASS (0 SDK deps)** |
| `vkswapchain` (baseline) | `5.30 / 4.83 ms` (`4.4 / 13.5%`) | `9.65 / 8.50 ms` | `+4.73 / +4.05 ms` | `100%` / — | Baseline bug |
| `vk_hostwait_q0` / `q1` (Step 3b) | `11.81 / 11.91 ms` (`90 / 89%`) | `15.34 / 15.60 ms` | `+10.41 / +10.67 ms` | `100%` / — | **DISPROVEN** |
| `dx12_copy_direct` / `compute` (Step 3d) | `5.97 ms` (`2.3%`) / `DEVICE_REMOVED` | `10.61 ms` / fail | `+5.69 ms` / fail | `100%` / fail | **REJECTED** |
| **Live *Clair Obscur* (`28 FPS`, `dl=40`)** | | | | | |
| `dx12` (control) | `0.17 ms` (`0.0%`) | `7.27 / 14.45 ms` | `0.00 ms` | `100%` / — | Control |
| **`dxgi_direct_gpu`** | **`0.16 ms` (`0.0%`)** | **`7.25 / 14.34 ms`** | **`-0.02 ms`** | **`100%`** / — | **PASS** |
| `comp_gpu` / `comp_cpu` | `0.13 / 1.02 ms` (`0.0%`) | `7.18 / 6.93 ms` | `-0.09 / -0.35 ms` | `62%` / `100%` | **PASS** |
| `vkswapchain` | `2.53 ms` (`6.0%`) | `9.12 / 17.94 ms` | `+1.85 ms` | `100%` / — | WSI stall |
| **Live *KCD II* (`55 FPS` `dl=40` / `49 FPS` `dl=90`)** | | | | | |
| `dx12` (control) | `0.08 / 0.10 ms` (`0.0%`) | `6.17 / 6.70 ms` | `0.00 ms` | `100%` / — | Control |
| **`comp_gpu`** | **`0.08 / 0.10 ms` (`0.0 / 0.23%`)** | **`6.97 / 7.16 ms`** | **`+0.80 / +0.46 ms`** | `66 / 59%` / **`100%`** | **GO LINE PASS** |
| `comp_cpu` | `1.08 / 1.07 ms` (`0.0%`) | `6.96 / 7.54 ms` | `+0.79 / +0.84 ms` | `65 / 57%` / `100%` | **GO LINE PASS** |
| **`dxgi_direct_gpu`** | **`0.10 / 0.40 ms` (`0.17 / 1.25%`)** | **`6.80 / 7.85 ms`** | **`+0.63 / +1.14 ms`** | **`100%`** / — | **PASS (`dl=40`, 0 SDK deps)** |
| `vkswapchain` | `2.62 / 3.44 ms` (`4.4 / 3.5%`) | `8.15 / 9.39 ms` | `+1.98 / +2.69 ms` | `100%` / — | WSI stall |
| `vk_hostwait_q0` (Step 3b) | `7.04 ms` (`30.1%`) | `12.20 / 20.38 ms` | `+6.03 ms` | `100%` / — | **DISPROVEN** |

- **Critical UBWC silicon discovery:** Importing `B8G8R8A8_UNORM` into Vulkan drops Adreno UBWC (`20,736,000 B` vs D3D's `20,918,272 B`), causing D3D/DWM readback to return solid black `(0,0,0,0)` (`0/9` FAIL). Using **`R8G8B8A8_UNORM`** for SDR (`20,918,272 B`, `9/9` PASS `max_err=0.00078`) and **`R16G16B16A16_SFLOAT`** for HDR (`41,836,544 B`, `10/10` PASS `max_err=0.00018`) preserves full UBWC.
- **Clock validation (Step 3e):** PresentMon sees both `IPresentationManager` and `IDXGISwapChain3` directly on QPC, and `IPresentationManager::GetDisplayedTime()` matches QPC ticks to `±0.0001 ms` (`0` premature displays).

---

## 5. Step 4 & Step 5a/5b — Final Frozen 6-Block Results (`69ba51d`)

### 5.1 *Kingdom Come: Deliverance II* (`N=6`, frozen `69ba51d`, AC, 2880×1800 HDR 120 Hz)

| Mode & Arm (`N=6`) | Game FPS | Disp FPS | Fresh/s | Pic Delay (mean / p95) | Confirmed Age (p50 / p95) | Gap p95 | J/disp | PM Mode 8 |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| **Uniform** `vk_sc` | `43.06` | `42.46` | `32.24` | `45.76 / 90.6 ms` | `86.0 / 134.6 ms` | `42.0 ms` | `1.253` | `99.5%` |
| **Uniform** `vk_dxgi` | **`44.97`** | **`43.73`** | `32.96` | **`36.95 / 76.7 ms`** | **`77.3 / 123.3 ms`** | `42.7 ms` | **`1.221`** | `99.5%` |
| **Uniform** `DX12 Overlap` | `43.99` | `43.95` | `33.53` | `32.62 / 65.5 ms` | `81.8 / 120.7 ms` | `39.9 ms` | `1.218` | `99.5%` |
| **Foveated** `vk_sc` | `44.84` | `44.27` | `34.71` | `40.87 / 83.6 ms` | `68.5 / 120.0 ms` | `40.5 ms` | `1.138` | `99.5%` |
| **Foveated** `vk_dxgi` | **`46.78`** | **`46.47`** | **`36.19`** | **`32.27 / 68.5 ms`** | **`62.4 / 106.7 ms`** | `39.8 ms` | **`1.082`** | `99.5%` |
| **Foveated** `DX12 Overlap` | `44.47` | `44.92` | `33.06` | `30.70 / 64.0 ms` | `66.6 / 106.1 ms` | `37.5 ms` | `1.128` | `99.6%` |

**Paired 95% CI Verdicts (*KCD II*, `N=6`):**
- **`vk_dxgi` vs `vk_sc` — Uniform: 9/9 PASS** (`pic_mean` **`-8.82 [-11.39, -6.25]`**, `pic_p95` `-13.82 [-20.74, -6.91]`, `cAge95` `-11.36 [-15.43, -7.28]`, `game_fps` `+1.91 [+1.44, +2.38]`, `disp_fps` `+1.27 [+0.58, +1.97]`, `J/disp` `-0.032 [-0.052, -0.012]`).
- **`vk_dxgi` vs `vk_sc` — Foveated: 9/9 PASS** (`pic_mean` **`-8.60 [-10.08, -7.12]`**, `pic_p95` `-15.17 [-18.67, -11.66]`, `cAge95` `-13.29 [-15.77, -10.81]`, `game_fps` `+1.94 [+1.74, +2.14]`, `disp_fps` `+2.19 [+1.69, +2.70]`, `fresh/s` `+1.48 [+0.33, +2.63]`, `J/disp` `-0.056 [-0.070, -0.043]`).
- **`vk_dxgi` vs `DX12 Overlap` — Foveated: 0 REGRESSIONS** (7/9 PASS: **IMPROVED** `game_fps +2.31`, `disp_fps +1.55`, `fresh/s +3.13/s`, `J/disp -0.046`; **NO MEANINGFUL LOSS** `pic_mean +1.57 [+0.79, +2.35]`, `cAge95 +0.60 [-3.35, +4.54]`, `age95 -1.61`; **2 INCONCLUSIVE** `pic_p95 +4.42 [-0.22, +9.07]`, `gap95 +2.27 [-1.58, +6.11]`).
- **`vk_dxgi` vs `DX12 Overlap` — Uniform: FAIL** (`game_fps +0.98` IMPROVED; **REGRESSED** `pic_mean +4.32 [+3.13, +5.52]`, `pic_p95 +11.18 [+6.74, +15.63]`, `gap95 +2.86 [+1.45, +4.26]`, `fresh/s -0.57 [-1.05, -0.09]`; `cAge95 +2.59 [-0.81, +5.98]` INCONCLUSIVE).
- **`vk_sc` vs `DX12 Overlap` — FAIL** in both modes (`pic_mean +13.14 / +10.17 ms`, `pic_p95 +25.00 / +19.59 ms`, `cAge95 +13.94 / +13.89 ms`).

### 5.2 *Clair Obscur: Expedition 33* (`N=6`, frozen `69ba51d`, AC, 2880×1800 HDR 120 Hz)

| Mode & Arm (`N=6`; Pure VK `N=4`) | Game FPS | Disp FPS | Fresh/s | Pic Delay (mean / p95) | Confirmed Age (p50 / p95) | Gap p95 | J/disp | PM Mode 8 |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| **Uniform** `vk_sc` | `23.26` | `23.90` | `22.41` | `52.80 / 92.1 ms` | `48.3 / 124.3 ms` | `54.0 ms` | `1.965` | `99.3%` |
| **Uniform** `vk_dxgi` | **`23.48`** | **`24.01`** | **`22.75`** | **`48.48 / 87.8 ms`** | **`46.2 / 107.0 ms`** | `54.1 ms` | **`1.959`** | `99.2%` |
| **Uniform** `DX12 Overlap` | `22.32` | `23.85` | `21.35` | `36.23 / 75.4 ms` | `79.8 / 131.1 ms` | `53.2 ms` | `1.990` | `99.3%` |
| **Foveated** `vk_sc` | `23.52` | `24.21` | `22.91` | `49.17 / 86.5 ms` | `46.8 / 102.3 ms` | `51.6 ms` | `1.889` | `99.2%` |
| **Foveated** `vk_dxgi` | **`23.72`** | **`24.32`** | **`23.23`** | **`44.71 / 82.2 ms`** | **`43.6 / 90.4 ms`** | `51.8 ms` | **`1.878`** | `99.3%` |
| **Foveated** `DX12 Overlap` | `22.29` | `23.91` | `21.89` | `35.94 / 78.0 ms` | `76.7 / 128.0 ms` | `53.2 ms` | `1.919` | `99.2%` |
| **Pure VK** `uni` (`N=4`, `b44f0cc`) | `25.69` | `25.33` | `22.29` | `52.78 / 92.0 ms` | `84.4 / 145.6 ms` | `55.6 ms` | `1.838` | `99.2%` |
| **Pure VK** `fov` (`N=4`, `b44f0cc`) | `26.04` | `25.64` | `22.18` | `48.44 / 85.8 ms` | `83.5 / 126.9 ms` | `55.6 ms` | `1.770` | `99.3%` |
| **Pure VK** `fov_nola` (`N=4`, `b44f0cc`) | `26.21` | `25.68` | `16.29` | `37.91 / 77.7 ms` | `94.2 / 139.6 ms` | `49.9 ms` | `1.762` | `99.3%` |

**Paired 95% CI Verdicts (*Clair Obscur*, `N=6`):**
- **`vk_dxgi` vs `vk_sc` — Foveated: 9/9 PASS** (`pic_mean` **`-4.46 [-5.96, -2.96]`**, `game_fps` `+0.21 [+0.08, +0.33]`, `fresh/s` `+0.32 [+0.16, +0.48]`, `cAge95` `-11.86 [-26.13, +2.41]` NO LOSS).
- **`vk_dxgi` vs `vk_sc` — Uniform: 0 REGRESSIONS (8/9 PASS, 1 INCONCLUSIVE)** (`pic_mean` **`-4.32 [-5.64, -2.99]`**, `cAge95` **`-17.35 [-28.95, -5.75]`**, `game_fps` `+0.22 [+0.14, +0.29]`, `disp_fps` `+0.12 [+0.02, +0.21]`, `fresh/s` `+0.34 [+0.12, +0.57]`; submit-side `age_p95_ms -1.28 [-13.07, +10.51]` INCONCLUSIVE due to bimodal Late Apex cluster variance).
- **`vk_dxgi` vs `DX12 Overlap` — Foveated & Uniform: FAIL on picture delay** while **beating DX12 on 6–7 of 9 primary metrics**: Foveated improves `game_fps +1.43`, `disp_fps +0.41`, `fresh/s +1.34/s`, `age95 -15.65 ms`, **`cAge95 -37.59 ms`**, `gap95 -1.44 ms`, `J/disp -0.042`, but trails `pic_mean` **`+8.77 [+6.49, +11.05] ms`** (`pic_p95 +4.19 [-0.30, +8.68]` INCONCLUSIVE); Uniform improves `game_fps +1.16`, `disp_fps +0.16`, `fresh/s +1.41/s`, **`cAge95 -24.17 ms`**, `J/disp -0.031`, but trails `pic_mean` **`+12.25 [+10.21, +14.29] ms`** & `pic_p95` **`+12.44 [+7.75, +17.13] ms`**.

---

## 6. Step 5c — Stage-by-Stage Breakdown of Remaining Picture Delay vs DX12

Every millisecond of `source_to_on_screen_ms = s2p + c2s + s2g + gse + e2pm + pm2d` (`N=6`, frozen `69ba51d`):

| Game & Mode | Arm | Total `pic` | `s2p` | `c2s` | `s2g` | `gse` | `e2pm` (`p50` / `>10%`) | `pm2d` |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| ***KCD II* Uni** | `vk_sc` | `45.76` | `+2.77` | `9.82` | `12.34` | `5.72` | `9.15` (`2.82` / `21.6%`) | `5.96` |
| ***KCD II* Uni** | `vk_dxgi` | `36.95` | `+2.19` | `9.87` | `8.90` | `5.81` | `3.92` (`0.47` / `13.3%`) | `6.27` |
| ***KCD II* Uni** | `dx12` | `32.62` | `+0.52` | `6.33` | `15.53` | `4.63` | `0.39` (`0.44` / `0.0%`) | `5.22` |
| | **`Δ vk_dxgi − dx12`** | **`+4.33`** | `+1.67` | **`+3.54`** | `-6.64` | `+1.18` | **`+3.54`** | `+1.05` |
| ***KCD II* Fov** | `vk_sc` | `40.87` | `+1.69` | `6.99` | `12.27` | `4.77` | `8.80` (`2.65` / `22.3%`) | `6.35` |
| ***KCD II* Fov** | `vk_dxgi` | `32.27` | `+1.13` | `7.28` | `9.49` | `5.56` | `2.54` (`0.45` / `8.4%`) | `6.29` |
| ***KCD II* Fov** | `dx12` | `30.70` | `+0.56` | `3.34` | `16.72` | `4.39` | `0.30` (`0.41` / `0.0%`) | `5.39` |
| | **`Δ vk_dxgi − dx12`** | **`+1.57`** | `+0.57` | **`+3.94`** | `-7.24` | `+1.17` | **`+2.24`** | `+0.89` |
| ***Clair* Uni** | `vk_sc` | `52.80` | `-1.93` | `26.44` | `14.60` | `3.55` | `4.16` (`0.83` / `6.2%`) | `5.98` |
| ***Clair* Uni** | `vk_dxgi` | `48.48` | `-2.16` | `27.38` | `12.97` | `3.31` | `1.09` (`0.02` / `2.0%`) | `5.89` |
| ***Clair* Uni** | `dx12` | `36.23` | `-0.79` | `2.88` | `24.42` | `4.32` | `0.27` (`0.05` / `0.1%`) | `5.14` |
| | **`Δ vk_dxgi − dx12`** | **`+12.25`** | `-1.37` | **`+24.50`** | `-11.45` | `-1.01` | `+0.83` | `+0.75` |
| ***Clair* Fov** | `vk_sc` | `49.17` | `-2.38` | `19.63` | `18.45` | `3.23` | `4.05` (`0.80` / `8.4%`) | `6.19` |
| ***Clair* Fov** | `vk_dxgi` | `44.72` | `-2.47` | `20.29` | `16.91` | `2.95` | `1.05` (`0.02` / `1.9%`) | `5.98` |
| ***Clair* Fov** | `dx12` | `35.94` | `-0.17` | `2.11` | `23.72` | `4.72` | `0.28` (`0.03` / `0.1%`) | `5.28` |
| | **`Δ vk_dxgi − dx12`** | **`+8.77`** | `-2.30` | **`+18.17`** | `-6.81` | `-1.76` | `+0.77` | `+0.70` |

**Largest remaining part that is ours (not fixed in r43):**
1. ***Clair Obscur*:** **Late Apex's pre-submit CPU wait (`c2s + s2g` = `+11.36 ms` Fov / `+13.05 ms` Uni net)** — `c2s` is `+18.17 / +24.50 ms` longer than DX12 while Adreno only absorbs `6.81 / 11.45 ms` in `s2g`. Meanwhile `vk_dxgi` shrank post-draw `e2pm` to just `+0.77 / +0.83 ms` (`p50 = 0.02 ms`). Replacing the CPU wait with a **GPU-side late latch** in r44 targets this entire deficit directly.
2. ***KCD II*:** Two co-equal contributors (`s2g` is already `6.6–7.2 ms` faster on Vulkan than DX12):
   - **`capture_to_submit` (`+3.54 ms` Uni / `+3.94 ms` Fov):** synchronous DX12-input wait (`dx12_wait p50 = 2.6–2.9 ms`) + WGC CPU overhead vs DX12 Overlap's asynchronous compute pass.
   - **Residual cross-API `e2pm` tail (`+3.54 ms` Uni / `+2.24 ms` Fov; `8.4–13.3% > 10 ms` vs `0.0%` on DX12):** Median `e2pm` already matches DX12 (`0.45–0.47` vs `0.41–0.44 ms`), but the cross-API Vulkan→D3D12 shared-fence `Wait` + `Present1` still queues behind heavy CryEngine bursts on ~8–13% of frames (down from `vk_sc`'s `21.6–22.3%`, `8.80–9.15 ms`).

---

## 7. Step 4 Robustness & Step 5e Idle-GPU Verification (`69ba51d`)

- **Full repo `unittest discover` + `tests/test_pipeline.py` (`-ldcomp` link fix):** **`811 / 811` PASS** (`17` expected hardware/optional skips), including all 9 standalone Vulkan C++ hardware suites (`vk_base_tier_check`, `vk_draw_timing_check`, `vk_dx12_async_late_check`, `vk_dx12_auto_check`, `vk_dx12_input_bench`, `vk_foveate_area_bench`, `vk_framewarp_replay`, `vk_inline_step_check`, `vk_present_pacing_check`) and `test_vk_selfcheck`.
- **`universal_hexagon_overlay.exe --verify-vk-selfcheck` (idle GPU):** **PASS** (`hdr_max_err = 0.0`, `sdr_max_err = 0.0`, `degraded_max_err = 0.0`, `ion_coherent = true`, **`dxgi_win_presenter_check.passed = true`** with `hdr_presenter = "dxgi"` [`0.0`], `sdr_presenter = "dxgi"` [`0.0`], `framewarp_fallback_presenter = "vkswapchain"`).
- **`scripts/verify_project_health.py`:** **ALL PASS** (git hygiene, zero-weight guards, runtime auditor, PE32+ & calibration, V3.6 algebraic equivalence, all 10 model bundles).
- **Step 4 live robustness checks on `--vk-win-presenter dxgi`:**
  - **Alt+Tab & capture exclusion (25 s live *KCD II*):** `exit = 0`, `vk_win_presenter_active = dxgi`, `1,144` presents, `0` Vulkan/NPU faults, `0` fallbacks, `WDA_EXCLUDEFROMCAPTURE` verified (`opaque_fallbacks = 0`), steady handles `717 → 717 (Δ0)`, private memory `+0.59 MB`, WS `+0.46 MB`.
  - **Live window resize (12 s desktop target):** 3 sequential live resizes (`2528×1362 → 2888×1722 → 2016×1202 → 2848×1542`), `407` presents, `0` faults, `0` fallbacks, `vk_win_presenter_active = dxgi`.
- **Explicitly NOT run / skipped (honest disclosure):**
  1. **30-minute continuous leak soak** was not run (replaced by the 25 s steady handle/memory check to keep testing short).
  2. **Live Windows HDR toggle (`Win+Alt+B`)** during an active `--vk-win-presenter dxgi` session was not run (HDR FP16 and SDR RGBA8 parity were verified offline in `--verify-vk-selfcheck` and `vk_win_presenter_probe`).
  3. **`VK_LAYER_KHRONOS_validation`** is not installed on this ARM64 host (`validation_active = false` in Step 3 probe).
  4. **Step 5b Pure Vulkan *Clair Obscur*** (`N=4`) was measured on pre-squash Step 2 commit `b44f0cc` rather than re-run on `69ba51d` (Pure Vulkan `vkswapchain` code is unchanged between `b44f0cc` and `69ba51d`).
  5. **Defaults:** Auto remains `DX12 Overlap` (Vulkan does not pass every limit vs DX12 in both games yet), Late Apex remains at r42 defaults, and **`--vk-win-presenter dxgi` was promoted to default ON on Windows** in `89c0c12` following user review of the 6-block validation results.
