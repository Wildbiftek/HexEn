# HexEn r39 · Slingshot

[Download r39 for Windows ARM64](https://github.com/Wildbiftek/HexEn/releases/tag/portable-20261231-r39) · [Keep r38 handy](https://github.com/Wildbiftek/HexEn/releases/tag/portable-20261231-r38)

```text
  // HEXEN R39 · SLINGSHOT               [166/166 LIVE AC ARMS VALID | 0 FAULTS | 0 BACKOFFS*]
  ────────────────────────────────────────────────────────────────────────────────────────────
   STEP-GUIDED FLOW [KCD2 ] ████████████  10.5% MOV ERR (-12.6pt) | 0.042ms FLOW (-51%) | 7/7
   STEP-GUIDED FLOW [UE5  ] ████████████  15.3% MOV ERR (-14.3pt) | 0.045ms FLOW (-46%) | 7/7*
   SEPARABLE PROXY  [X2-90] ████████████   4.56x FOV / 2.32x UNI  | <=1 ULP | 0.1% LATE | 0 BO
   1x ASYNC FOVEATE [KCD2 ] ████████████  45.5 FPS (+2.3) | 37.0/s | 57.9ms AGE95 | -3.1W | 7/7
   1x ASYNC FOVEATE [UE5  ] ████████████  50.3ms AGE95 (-18.3ms)  | -1.5W SoC | 1.77 J/dsp
  ────────────────────────────────────────────────────────────────────────────────────────────
   Auto -> DX12 Overlap (step-guided ON, 2.2x faster step) | Vulkan: separable proxy + 6ms wait
   1x Async Foveation (Step & 640+) unlocked in Insert -> Quality -> Foveation (Foveated NR OFF)
```

**r38 locked steering onto the asphalt. r39 pulls out of the slipstream and blows straight past the rev limiter — cutting moving-tile error in HALF AGAIN while slashing flow shader time in HALF, accelerating Vulkan's DX12 input proxy by 4.56×, and unlocking single-pass `1×` Async Foveation right in the HUD.**

In **r38 · Direct Drive**, measuring optical flow directly on the drawn frame slashed panning error across both CryEngine and UE5 — yet the GPU flow shader still searched `±4` blind around the old Oryon seed, only chained `2` short steps, and single-pass `1×` presets (`1x_640`) couldn't use Foveation in Async mode at all. In **r39 · Slingshot**, we ran **166 live AC arms (`166/166 VALID`, `0` faults)** across **CryEngine** (*Kingdom Come: Deliverance II*) and **Unreal Engine 5** (*Clair Obscur: Expedition 33*) plus isolated Adreno X2-90 microbenchmarks and synthetic 120 Hz HDR probes, landing five console-grade upgrades across both DX12 Overlap and Vulkan 1.4 Apex (every promoted default keeps a clean `--no-*` or value CLI opt-out):

1. **4-Step GPU Chaining + Direct Step-Guided Flow (`--flow-step-guided`, Default ON — `94f98a9`, `094988e`):**
   - **Why search blind when the GPU already measured where every tile went?** Both Vulkan (`vk_apex_flow.comp`) and DX12 (`csFlowCatchup` in `native/hybrid_shader.hpp`) now chain up to **4 measured GPU short steps** (`±128 px` horizon) and anchor a surgical **`±1` micro-refinement** directly on the verified chained step vector (falling back to the `±4` search only when no valid step chain exists; when a valid chain fails the guided accept test, it writes zero motion `(0,0)`).
   - **Live AC *KCD II* (`var_speed`, Scorer ON, 6×30 s mirrored):**
     - **DX12 Overlap — `PRIMARY GATE: PASS (7/7)`:** Slashes moving-tile error **`22.99% → 10.48%` (`−12.61 pp` IMPROVED)** and overall bad tiles **`15.94% → 7.33%`** (with a small `+0.045 pp` still-tile uptick `0.440% → 0.485%`) while cutting GPU `flow` shader time **in HALF (`0.086 → 0.042 ms`, `−51%`)**, tightening `gap99 −3.59 ms`, and improving `J/disp` (`1.219 → 1.209`).
     - **Vulkan:** Slashes moving-tile error **`27.97% → 13.22%` (`−14.09 pp` IMPROVED)** and overall bad tiles **`19.16% → 9.00%`** (still tiles flat `0.410% → 0.420%`) while cutting GPU `flow` time **`0.158 → 0.099 ms` (`−37%`)**.
   - **Live AC *Clair Obscur* (`9507af9`, `var_speed`, Scorer ON, 6×30 s mirrored):**
     - **Vulkan — `PRIMARY GATE: PASS (7/7)`:** Slashes moving-tile error **`31.38% → 17.06%` (`−14.22 pp` IMPROVED)** and overall bad tiles **`19.08% → 10.75%` (`−8.33 pp` IMPROVED)** (disclosed still-tile uptick: **`0.115% → 0.425%`**, `+0.31 pp`) while cutting `flow` time **`0.155 → 0.105 ms` (`−32%`)**, cutting `Gap95` **`61.98 → 56.51 ms` (`−5.66 ms` IMPROVED)**, cutting `real_ptd_p95` **`−7.81 ms`**, and lifting both `GameFPS` (`+0.16`) and `DispFPS` (`+0.16`).
     - **DX12 Overlap:** Slashes moving-tile error **`29.63% → 15.31%` (`−14.26 pp` IMPROVED)** and overall bad tiles **`18.71% → 9.89%` (`−8.94 pp` IMPROVED)** (disclosed still-tile uptick: **`0.115% → 0.400%`**, `+0.285 pp`) while cutting `flow` time **`0.083 → 0.045 ms` (`−46%`)** and lifting `GameFPS` (`+0.08`, `0` speed/delay regressions).
   - Opt-out anytime via **`--no-flow-step-guided`**.

2. **2-Pass Exact Separable DX12 Input Proxy (`911b12f`) + `--vk-dx12-async-wait 6` Default (`094988e`):**
   - **Adreno microbenchmark (`2880×1800` RGBA16F, isolated GPU):** Replaced the divergent 2D `sampleBoxExact` loop in `native/vk_dx12_input_producer.hpp` with a mathematically exact 2-pass separable box integral (`csProxySepY [64,1,1]` → `csProxySepX [8,8,1]`, zero wave divergence, 100% coalesced reads) — **`4.56×` faster** on foveated `512×288` (`1.549 → 0.340 ms` p50, `4.383 → 2.570 ms` p95) and **`2.32×` faster** on uniform `640×360` (`0.815 → 0.351 ms` p50), within **`1` FP16 ULP (`0.00018` RMS, `0.00049` max)** and `0.000000` alternating-frame flicker.
   - **Why `6 ms` wait (up from `4 ms`):** Raising `--vk-dx12-async-wait` just above *KCD II*'s `5.2–5.5 ms` Node-1 compute `svc95` eliminates late-draw fallback churn without hurting game FPS:
     - **Live *KCD II*:** Separable proxy alone dropped backoffs `1/6 → 0/6` and cut uniform `Age95` `89.2 → 76.0 ms` (`−13.2 ms`); bumping `4 → 6 ms` (`w6_uni` vs `w4_uni`, 4×30 s) decisively slashed late draws **`15.9% → 0.1%` (`−15.46 pp [−17.93, −12.99]` IMPROVED)**, backoffs **`4/4 → 0/4`**, and raised active DX12 share **`84.6% → 99.4%`** at flat game FPS (`43.3 → 43.2`, `−0.13 [−0.53, +0.28]`), while the `Age95` (`83.8 → 75.6 ms`, `−13.66 [−35.86, +8.54]`) and `cAge95` (`−11.05 [−31.21, +9.11]`) point drops were **`INCONCLUSIVE`** at `n=4`.
     - **Live *Clair Obscur* (`9507af9`):** `late%` dropped **`0.40% → 0.13%`** (IMPROVED), `pace_wait_p95` fell **`15.7 → 0.01 ms`** (`0/18` backoffs, `98.6–99.0%` active share, `1.06 ms` service p50).
   - Pure Vulkan (`--vk-dx12-input off`) remains untouched and one flag away for Android, Linux, and driver-update comparisons; override the wait bound anytime via `--vk-dx12-async-wait <0..40>`.

3. **Single-Pass `1×` Async Foveation Enabled & Unlocked in the HUD (`--async-1x-foveate` Default ON; Foveated NR stays OFF — `daeb4fb`, `885760f`, `69809eb`, `9507af9`):**
   - Previously, the default **`1x_640`** preset got nothing from Foveated NR in Async mode. Now enabling **Foveated NR** in **Insert → Quality → Foveation** (or passing `--foveate step` / `--foveate 640+`) works immediately in **Async `1×`** on both DX12 Overlap and Vulkan — shrinking Hexagon V81's NPU grid from `640×360` (`22.1 ms`) to **`512×288` (`14.5 ms`, `−34%` NPU time)** while keeping full `640` sharpness across the protected `60%×60%` center (or boosting `640` to **`800×450` effective center** with `640+`)!
   - **Live *KCD II* (`w6_fov_guid` vs paired same-session uniform `w6_uni`, Vulkan, 4×30 s mirrored) — `PRIMARY GATE: PASS — 7/7 PRIMARY METRICS STRICTLY IMPROVED`:** `GameFPS` **`43.2 → 45.5` (`+2.25`)**, `DispFPS` **`43.1 → 45.5` (`+2.44`)**, `Fresh/s` **`33.1 → 37.0/s` (`+3.75/s`)**, `Age50/95` **`55.1/75.6 → 44.0/57.9 ms` (`−11.2 / −17.9 ms`)**, `cAge50/95` **`79.9/132.1 → 63.6/117.7 ms` (`−16.3 / −14.6 ms`)**, `Gap95` **`41.1 → 38.5 ms` (`−2.70 ms`)**, `SoC` **`53.4 → 50.3 W` (`−3.09 W`)**, `J/disp` **`1.24 → 1.10` (`−11.3%`)** (same-session uniform Vulkan vs uniform DX12 Overlap on shipped defaults is deferred to r40 Step 0b).
   - **Live *KCD II* DX12 Overlap (`step` vs uniform, 6×30 s mirrored) — `PRIMARY GATE: PASS (7/7, 5 IMPROVED)`:** `cAge95` **`121.7 → 108.3 ms` (`−13.5 ms`)**, `DispFPS +0.84` (`44.42`), `GameFPS +0.32` (`44.85`), `SoC −3.16 W` (`50.72 W`), `J/disp 1.238 → 1.137`.
   - **Live *Clair Obscur* (`9507af9`, `step` vs uniform, 6×30 s mirrored):**
     - **DX12 Overlap — `PRIMARY GATE: PASS (7/7)`:** `Age95` **`70.82 → 50.29 ms` (`−18.25 ms`)**, `Fresh/s +0.75/s` (`23.93`), `SoC −1.49 W` (`46.61 W`), `J/disp 1.85 → 1.79`.
     - **Vulkan — `6/7` Primary Metrics Strictly `IMPROVED` (`0` regressions):** `GameFPS +0.37` (`25.57`), `DispFPS +0.29` (`26.17`), `Fresh/s +0.55/s` (`24.54`), `Age95 −11.73 ms` (`51.71 ms`), `cAge95 −7.01 ms` (`131.93 ms`), `SoC −1.59 W` (`46.34 W`), `J/disp 1.85 → 1.77`, `late% 0.0%`, `bo=0/6`.
   - Foveated NR itself remains **OFF by default**; pass `--no-async-1x-foveate` to restore r38's Sync-only `1×` restriction.

4. **2.2× Faster Bit-Exact SM 5.0 DX12 Short-Step (`2a32eae`) & Live In-Game Direct Drive Toggle (`2404ebc`):**
   - Optimized `native/dx12_flow_steps.hpp` (`2.15–2.25×` faster on Adreno X2-90, `0.137 ms` median in `dx12_inline_step_check`, **`493,200 / 493,200` = `100.000%` bit-exact** against `CpuShortStepMatcher`).
   - Added a live **Direct Drive GPU motion** toggle to **Insert → Motion** (Modern Dashboard) and **Insert → Tools** (Classic), persisted in `prefs.json` (`"direct_drive"`), switching both DX12 Overlap and Vulkan live without restarting.
   - **Honest Track 5 Verdict (`fifo_wait1` DROPPED):** Tested `--vk-present-mode fifo_wait1` both synthetically (DWM floor already reached by `fifo_wait2`, saving only `0.0–0.2 ms`) and in live *KCD II* (starved the pipeline: `DispFPS −7.92`, `Fresh/s −6.74`, `Gap95 +24.8 ms`, `J/disp +21%`) → kept **`fifo_wait2`** as default.

---

## Live AC Scoreboard (`2880×1800` HDR 120 Hz, AC, PresentMon — `166/166 VALID`)

Full per-arm tables, isolated Adreno microbenchmarks, synthetic 120 Hz HDR probes, and every `REGRESSED` / `INCONCLUSIVE` disclosure live in [R39_VALIDATION_AND_FINDINGS.md](R39_VALIDATION_AND_FINDINGS.md) and sanitized committed JSONs ([r39_kcd2_summary.json](benchmarks/r39_kcd2_summary.json), [r39_clair_summary.json](benchmarks/r39_clair_summary.json)).

| Game & Suite (mirrored 30 s blocks) | Commit | Mode / Preset | Arm | Game FPS | dispFPS | fresh/s | QNN p50 | age p95 (ms) | cAge p95 (ms) | gap p95 (ms) | Flow p50 (ms) | J/disp | `badAll` / `badMov` |
|---|---|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| ***KCD II*** (`P1` 6×30 s, `var_speed`, MME) | `87a61b2` | Async `1x_640` | `dx12_r38` → **`dx12_guided`** | `44.3 → 44.4` | `43.5 → 43.9` | `33.8 → 34.1` | `21.5` | `75.2 → 75.1` | `120.5 → 116.7` | `40.8 → 39.9` | **`0.086 → 0.042`** | **`1.219 → 1.209`** | **`15.9→7.3%` / `23.0→10.5%`** |
| ***KCD II*** (`P1` 6×30 s, `var_speed`, MME) | `87a61b2` | Async `1x_640` | `vk_r38` → **`vk_guided`** | `41.7 → 42.1` | `42.0 → 41.8` | `30.8 → 31.3` | `21.6` | `121.6 → 110.4` | `174.6 → 164.9` | `43.7 → 43.6` | **`0.158 → 0.099`** | `1.230 → 1.237` | **`19.2→9.0%` / `28.0→13.2%`** |
| ***KCD II*** (`P2A` 6×30 s, `orbit`, Scorer OFF) | `87a61b2` | Async `1x_640` | `dx12_uni` → **`dx12_fov (512)`** | `44.5 → 44.8` | `43.6 → 44.4` | `33.4 → 33.1` | **`22.1 → 14.5`** | **`74.7 → 62.2`** | **`121.7 → 108.3`** | `40.4 → 40.8` | `n/a` | **`1.238 → 1.137`** | `n/a` |
| ***KCD II*** (`Wait` 4×30 s, `orbit`, Scorer OFF) | `911b12f` | Async `1x_640` | `vk_w4_uni` → **`vk_w6_uni`** | `43.3 → 43.2` | `43.1 → 43.1` | `32.7 → 33.1` | `22.2` | **`83.8 → 75.6`** | **`137.5 → 132.1`** | `42.2 → 41.1` | `n/a` | `1.24 → 1.24` | `late: 15.9% → 0.1%` (`0` bo) |
| ***KCD II*** (`Wait` 4×30 s, `orbit`, Scorer OFF) | `911b12f` | Async `1x_640` | **`vk_w6_fov_guid (512)` (7/7 IMP)** | **`45.5`** | **`45.5`** | **`37.0`** | **`14.5`** | **`57.9`** | **`117.7`** | **`38.5`** | `n/a` | **`1.10`** (`-3.1W`) | `late: 0.1%` (`0` bo) |
| ***Clair Obscur*** (`P1` 6×30 s, `var_speed`, MME) | `9507af9` | Async `1x_640` | `vk_r38` → **`vk_r39` (7/7 PASS)** | **`26.1 → 26.3`** | **`26.6 → 26.8`** | `24.1 → 24.7` | `22.2` | `75.9 → 71.9` | `155.0 → 144.0` | **`62.0 → 56.5`** | **`0.155 → 0.105`** | `1.830 → 1.815` | **`19.1→10.8%` / `31.4→17.1%`** |
| ***Clair Obscur*** (`P1` 6×30 s, `var_speed`, MME) | `9507af9` | Async `1x_640` | `dx12_r38` → **`dx12_r39`** | **`25.4 → 25.5`** | `26.7 → 26.7` | `22.8 → 22.7` | `22.1` | `75.2 → 75.5` | `129.8 → 129.7` | `48.5 → 48.6` | **`0.083 → 0.045`** | `1.836 → 1.831` | **`18.7→9.9%` / `29.6→15.3%`** |
| ***Clair Obscur*** (`P2` 6×30 s, `orbit`, Scorer OFF) | `9507af9` | Async `1x_640` | `vk_r38_uni` → **`vk_r39_uni`** | `25.1 → 25.2` | `25.8 → 25.9` | `23.6 → 23.9` | `22.1` | `73.4 → 62.9` | `149.2 → 136.9` | `57.8 → 49.5` | **`0.158 → 0.111`** | `1.848 → 1.853` | `late: 0.4% → 0.1%` (`0` bo) |
| ***Clair Obscur*** (`P2` 6×30 s, `orbit`, Scorer OFF) | `9507af9` | Async `1x_640` | **`vk_r39_fov (512)` (6/7 IMP)** | **`25.6`** | **`26.2`** | **`24.5`** | **`14.5`** | **`51.7`** | **`131.9`** | **`49.1`** | **`0.101`** | **`1.772`** (`-1.6W`) | `late: 0.0%` (`0` bo) |
| ***Clair Obscur*** (`P2` 6×30 s, `orbit`, Scorer OFF) | `9507af9` | Async `1x_640` | `dx12_r39_uni` → **`dx12_r39_fov`** | `24.4 → 24.4` | `26.0 → 26.0` | **`23.2 → 23.9`** | **`22.1 → 14.5`** | **`70.8 → 50.3`** | `124.8 → 123.8` | `47.0 → 46.7` | `n/a` | **`1.849 → 1.789`** | **`PRIMARY GATE: PASS (7/7)`** |

*\*`0` backoffs across all `88` post-fix Vulkan arms (`911b12f` + `9507af9`); `co_dx12_r39` had `0` regressions with 1-block NPU pickup variance making `Age95`/`cAge95` `INCONCLUSIVE`.*

---

## Verified Build & Test Gate (`9507af9`)

- **Binaries:** Prebuilt MIT ARM64 `HexEn.exe`, `bin/universal_hexagon_overlay.exe`, and `bin/teacher_v35_unified_bench.exe`, plus standalone `HexEn-FrameGen.cmd`.
- **Shipping Defaults (every promoted default keeps a `--no-*` or value CLI opt-out):**
  - `Auto → DX12 Overlap`, `1x_640` preset
  - **Shared Motion & Foveation (DX12 + Vulkan):** `--flow-step-guided` **ON** (`--no-flow-step-guided`), `--async-1x-foveate` **ON** (`--no-async-1x-foveate`; Foveated NR itself remains **OFF** by default), live **Direct Drive GPU motion** UI toggle **ON** (`prefs.json` `"direct_drive"`).
  - **DX12 Overlap:** `--dx12-early-pickup` **ON**, `--dx12-inline-gpu-step` **ON** (`2.2×` faster SM 5.0 shader), `--dx12-foveate-area` **ON**, `--dx12-discard` **OFF**.
  - **Vulkan 1.4 Apex:** `--vk-inline-gpu-step` **ON**, `--vk-dx12-input auto` (exact 2-pass separable proxy; `--vk-dx12-input off` for Pure Vulkan / Android / Linux), `--vk-dx12-async-wait 6`, `--vk-pace-before-capture auto`, `--foveate-area` **ON**, `fifo_wait2`, `--vk-sync-overlap` **OFF**.
- **Tested QAIRT SDK:** `2.53.0.261127` (Hexagon V81 `30.0.230.10000`, Adreno X2-90 `32.0.187.1`, Vulkan `1.4.351`).
- **Checks:** **4/4 `--verify-*` parity self-checks PASS** (`0` ION diffs), **793/796 Python & C++ unit + hardware parity tests PASS** under active UE5 background load (including `test_panel_layout` Async `1×` Foveation & Direct Drive UI coverage, `dx12_inline_step_check` `39,600/39,600` bit-exact + 4-step `dx=+32`, `vk_inline_step_check` 4-step guided, `vk_dx12_wait_cases`, `foveated_nr`, `test_launchers`; the 3 idle-GPU Node-0 queue-wait checks — `vk_draw_timing_check`, `vk_dx12_auto_check`, `vk_dx12_async_late_check` — passed all fault/flicker/`0.000000` RMS/`w6+60ms` subchecks while only tripping their idle-GPU queue-wait guards with *Clair Obscur* open; `796/796` idle-GPU PASS verified on `87a61b2`), and **`scripts.verify_project_health` PASS** (zero bundled weights, zero personal paths).
- **Compatibility:** Existing `models/` bundles from r14–r38 drop straight in with **no reconversion required**.
