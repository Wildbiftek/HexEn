# HexEn r38 · Direct Drive

[Download r38 for Windows ARM64](https://github.com/Wildbiftek/HexEn/releases/tag/portable-20261231-r38) · [Keep r37 handy](https://github.com/Wildbiftek/HexEn/releases/tag/portable-20261230-r37)

```text
  // HEXEN R38 · DIRECT DRIVE           [511 LIVE AC ARMS | 2 ENGINES | 0 FAULTS*]
  ────────────────────────────────────────────────────────────────────────────────
   VK INLINE STEP   [KCD2 ] ████████████  -19.1pt MOV ERR | 0.20ms GPU  | 0 EXTRA SUBS
   VK INLINE STEP   [UE5  ] ████████████  -7.6pt  MOV ERR | 7/7 SPEED   | 0/7 REG
   DX12 EARLY PICK  [UE5  ] ████████████  -18.1ms AGE95   | 6.0ms PICK  | 2x 7/7 PASS
   DX12 NODE-1 STEP [UE5  ] ████████████  -24.9pt MOV ERR | 0.00ms N0   | 100% BIT-EXACT
   LIGHT LOAD 60FPS [SYNTH] ████████████  0.0% SHED       | 0 SWITCHES  | 60.02 FPS
  ────────────────────────────────────────────────────────────────────────────────
   Auto -> DX12 Overlap (inline Node-1 step + early pickup ON) | Vulkan: inline step ON
```

**r37 guessed where the road was going. r38 locks steering directly onto the asphalt — on both Vulkan and DX12.**

In **r37 · Downforce**, background Oryon CPU flow steps recovered panning grip without adding extra Vulkan submissions — yet every draw was still extrapolating from the *previous* frame's motion, leaving ~40% of moving tiles misaligned during speed changes, stops, and reversals. In **r38 · Direct Drive**, we built an offline real-frame proxy replay harness, ran **511 live AC arms** (`243` in CryEngine *Kingdom Come: Deliverance II*, `263` in Unreal Engine 5 *Clair Obscur: Expedition 33*, plus `5` synthetic 60 FPS light-load AC arms) with PresentMon display confirmation and a deterministic variable-speed camera rig (`--camera-macro var_speed`), and replaced guesswork with **measured-on-the-drawn-frame GPU optical flow on BOTH backends** — plus a full **DX12 Overlap catch-up pass** (every promoted default keeps a clean `--no-*` opt-out):

1. **Vulkan Inline `drawCmd` GPU Short-Step (`--vk-inline-gpu-step`, Default ON — `1cd9855`, `1606393`):**
   - **Why r37 stalled Adreno — solved:** Recording Adreno's fixed-function `GL_QCOM_image_processing` 3-level SAD short-step (`~0.20 ms` GPU) **directly inside `drawCmd`** between proxy and `flowCatchup` — with **zero 2nd `VkSubmitInfo2` batch and zero `stepDoneSem` semaphore** — completely eliminates r37's `−6.83` game FPS Node-0 scheduler stall (`40.59` vs `33.76 FPS` in *KCD II* Step 3A, matching CPU steps' `40.94 FPS` while smashing `badMov` from `40.52% → 29.14%`!). Also works identically with `--vk-dx12-input off` (Pure Vulkan / Android / Linux) and raises the CPU fallback catch-up search radius to `4`.
   - **Frozen `1606393` Step 7a (`var_speed`, `--eval-motion-match 8`, 6×30 s mirrored):**
     - **CryEngine (*KCD II*):** Slashes overall bad tiles **`26.62% → 13.73%` (`−12.71 pt [−14.39, −11.03]` IMPROVED)** and moving-tile error **`39.45% → 20.52%` (`−19.06 pt [−21.55, −16.56]` IMPROVED)** (`inline=1210`, `shed=0`, `stepGpu=0.197/0.213 ms`, `0` regressions).
     - **Unreal Engine 5 (*Clair Obscur*):** **Full `PRIMARY GATE: PASS`** — cuts overall bad tiles **`26.64% → 21.84%` (`−4.88 pt [−5.96, −3.79]` IMPROVED)** and moving-tile error **`40.66% → 33.39%` (`−7.60 pt [−9.21, −5.99]` IMPROVED)** with **7/7 speed/latency/power metrics `NO MEANINGFUL LOSS`** (`inline=746`, `shed=0`, `stepGpu=0.205/0.228 ms`, `0` backoffs).
2. **DX12 Overlap Catch-Up — Early Pickup & Steady `ProxyRouter` (`--dx12-early-pickup`, Default ON — `bccb254`, `aaafcce`):**
   - **Root cause found in live `7b` traces:** On heavy UE5 scenes, DX12 Overlap's `ProxyRouter` was freezing its startup 12-frame period and falsely evicting Node-1 async compute during camera pans (`lost_cadence` / `slow`), dumping `37–62` frames onto `21–30 ms` Node-0 graphics and inflating `age95` to `79.9 ms` and `pick95` to `14.8 ms`.
   - **The fix:** Added `ProxyRouter::steady_compute` (tolerates natural scene-orbit swings when Node-1 cuts wait by `>= 8 ms` & `>= 60%`, stops evicting established compute on stale startup period while keeping quiet-60 Hz return, lost-gain retreat, and admission-timeout retreat) plus non-blocking post-`Present1` / pre-WGC `gpu->wake` polling (`--no-dx12-early-pickup` opt-out).
   - **2-for-2 `PRIMARY GATE: PASS` in *Clair Obscur* (`0` regressions):** Slashed Orbit `age95` **`78.08 → 57.44 ms` (`−18.05 ms` IMPROVED)** and **`74.22 → 58.19 ms` (`−12.84 ms` IMPROVED)**, improved `fresh/s +0.29`, `age50 −0.42 ms`, `cAge95 −1.85 ms`, `pick50 −0.09 ms`, and `J/fresh −0.03`. On final confirmation (`aaafcce`, zero extra flags), shipped DX12 Overlap closed Vulkan's entire `age95` lead (`60.8 vs 58.8 ms` tie), cut `pick95` to `6.0 ms`, and led on `game_fps` (`24.23`), `dispFPS` (`24.62`), `fresh/s` (`23.33`), `cAge95` (`125.6 ms`), and `gap95/99` (`50.4 / 60.3 ms`).
3. **DX12 Overlap Catch-Up — Node-1 Async Compute HLSL 3-Level SAD Short-Step (`--dx12-inline-gpu-step`, Default ON — `5aa4dcd`, `4b137e0`, `f5160e2`):**
   - Built a zero-extension **SM 5.0 HLSL Wave-64 groupshared 3-level SAD short-step engine** (`native/dx12_flow_steps.hpp`) + `csFlowCatchup` (`native/hybrid_shader.hpp`) running directly inside `compact_compute()` on **Node-1 Async Compute** (with a 6-slot cross-queue `out_tiles_` ring, **`0.000 ms` Node-0 graphics step time**, `0` extra `ExecuteCommandLists`, and `0` extra fences) — verified **`39,600 / 39,600` (`100.000%` bit-exact)** against `CpuShortStepMatcher` and **`897 / 920` `+12`-cell catch-up recovery** on Adreno X2-90.
   - **Live *Clair Obscur* (`var_speed`, 6×30 s mirrored, `4b137e0`):** Cuts DX12 overall bad tiles **`33.61% → 18.43%` (`−15.09 pt [−15.52, −14.66]` IMPROVED)** and moving-tile error in **HALF: `54.86% → 30.02%` (`−24.91 pt [−25.64, −24.17]` IMPROVED — beating Vulkan's `33.33%` by `−3.37 pt`!)**, while keeping `draws > 10 ms` lower than baseline (`10.68%` vs `11.30%`) and beating Vulkan on `game_fps`, `dispFPS`, and `cAge95` (`123.9 vs 130.9 ms`). At light 60 FPS load (`1.4 W` GPU), `ProxyRouter` stays on Graphics so short-step adds `0.00 ms`.
   - **Honest trade-off & opt-out:** Because DX12 lacks Adreno's fixed-function QCOM block-match instruction, pure-HLSL Wave-64 SAD shares GPU ALU/L2 budget with 100%-loaded UE5 (`−0.70` game FPS / `−2.9%`, `−0.77` fresh/s vs DX12 without short-step). Enabled by default for dramatic panning sharpness parity; pass **`--no-dx12-inline-gpu-step`** anytime if you prefer maximum raw game FPS over motion-locked lighting.
4. **Honest Diagnostics, Fair Sync & Full Hardware Verification (`8419ffb`..`f5160e2`):**
   - Added `--camera-macro var_speed`, reversal-proof `mme_bad_pct` gating, local proxy clip recorder + offline `tests/motion_replay.cpp` (proving time-scaled extrapolation actually *underperforms* unscaled `r4` on real game frames, while drawn-frame GPU measurement hits the theoretical ceiling!).
   - Added opt-in DX12 GPU draw timers (`--dx12-draw-timers`) + DX12 MME GPU flow readback (`9fe28f6`), Sync stage breakdown (`f7f2008`, fixing two `--vk-sync-overlap` + DX12-input bugs), Vulkan startup queue-family logging (`ab030d4`), live *KCD II* `--vk-framewarp` shedding proof (`41.35 vs 41.24 FPS`, `0` loss), and a synthetic 60 FPS light-load AC check confirming **`0.0%` shedding and `0` shed switches** on both shipped Vulkan and `--no-vk-inline-gpu-step` (`--vk-shed-hold-ms` stays `0`). Kept `--vk-sync-overlap` and `--dx12-discard` OFF by default after live measurements.

---

## Live AC Scoreboard (`2880×1800` HDR 120 Hz, AC, PresentMon)

Full per-arm tables, offline real-frame replays, Step 2–6 diagnostics, DX12 ablations, and every `REGRESSED` / `INCONCLUSIVE` disclosure live in [R38_VALIDATION_AND_FINDINGS.md](R38_VALIDATION_AND_FINDINGS.md) and sanitized committed JSONs ([r38_kcd2_summary.json](benchmarks/r38_kcd2_summary.json), [r38_clair_summary.json](benchmarks/r38_clair_summary.json)).

| Game & Suite (6 mirrored blocks) | Commit | Mode / Preset | Arm | Game FPS | dispFPS | fresh/s | age p50 / p95 (ms) | cAge p95 (ms) | gap p95 (ms) | pickup p50/p95 (ms) | J/disp | `badAll` / `badMov` |
|---|---|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| ***KCD II*** (`7a` 30 s, `var_speed`, MME) | `1606393` | Async `1x_640` | `vk_r37` (CPU step) | `42.15` | `41.52` | `32.65` | `54.9 / 76.2` | `139.6` | `42.2` | `10.5 / 22.8` | `1.269` | `26.62% / 39.45%` |
| ***KCD II*** (`7a` 30 s, `var_speed`, MME) | `1606393` | Async `1x_640` | **`vk_ship` (r38 inline)** | `41.91` | `41.32` | `32.70` | `55.0 / 75.7` | `139.1` | `43.1` | `10.3 / 22.2` | `1.261` | **`13.73% / 20.52%`** |
| ***KCD II*** (`7b` 30 s, `orbit`) | `1606393` | Async `1x_640` | `vk_off` (Pure VK) | `41.34` | `41.15` | `30.25` | `77.9 / 127.9` | `183.4` | `43.3` | `29.9 / 63.3` | `1.208` | `n/a` |
| ***KCD II*** (`7b` 30 s, `orbit`) | `1606393` | Async `1x_640` | **`vk_ship` (r38)** | `41.53` | `40.88` | `31.43` | `55.8 / 76.5` | `137.2` | `43.1` | `10.5 / 23.0` | `1.216` | `n/a` |
| ***KCD II*** (`7b` 30 s, `orbit`) | `1606393` | Async `1x_640` | **`dx12_overlap` (pre-catchup)** | **`46.26`** | **`43.75`** | **`35.32`** | `55.8 / 75.5` | **`119.3`** | **`40.3`** | `14.0 / 28.1` | **`1.145`** | `n/a` |
| ***KCD II*** (`7c` 60 s, still) | `1606393` | Async `1x_640` | `vk_ship` / `dx12` | `44.86 / 49.58` | `44.14 / 48.03` | `32.89 / 37.14` | `54.8/84.7` vs `46.1/66.2` | `144.6 / 108.9` | `39.9 / 36.6` | `14.2 / 11.3` | `1.12 / 1.05` | `n/a` |
| ***KCD II*** (`7d` 30 s, still) | `1606393` | Sync `1x_384` | `vk_ship` / `dx12_sync` | `42.29 / 50.92` | **`42.75`** / `40.09` | **`41.86`** / `39.65` | `14.8/42.9` vs **`12.4/19.7`** | `104.3` / **`57.3`** | **`45.0`** / `46.5` | `n/a` | **`1.089`** / `1.193` | `n/a` |
| ***Clair Obscur*** (`7a` 30 s, `var_speed`) | `1606393` | Async `1x_640` | `vk_r37` → **`vk_ship` (r38)** | `24.81 → 24.76` | `25.13 → 25.09` | `24.10 → 23.98` | `45.2/57.5 → 45.7/57.2` | `135.7 → 134.8` | `49.5 → 49.4` | `2.1 → 2.1` | `1.90 → 1.90` | **`26.6→21.8%` / `40.7→33.4%`** |
| ***Clair Obscur*** (DX12 Motion, `var_speed`) | `4b137e0` | Async `1x_640` | `dx12_base` → **`dx12_n1+early`** | `26.12 → 25.42` | `26.48 → 26.20` | `24.25 → 23.53` | `41.6/75.9 → 41.9/74.8` | `120.2 → 123.9` | `48.0 → 49.1` | `3.5/7.8 → 3.4/7.9` | `1.83 → 1.84` | **`33.6→18.4%` / `54.9→30.0%`** |
| ***Clair Obscur*** (DX12 Motion, `var_speed`) | `4b137e0` | Async `1x_640` | `vk_ship` (same session) | `25.31` | `25.82` | `24.28` | `44.0 / 57.5` | `130.9` | `49.1` | `2.1 / 4.1` | `1.84` | `20.15% / 33.33%` |
| ***Clair Obscur*** (`7b` 30 s, `orbit`, post-DX12) | `aaafcce` | Async `1x_640` | `vk_off` (Pure VK) | `23.68` | `24.18` | `17.77` | `85.3 / 127.3` | `209.5` | `66.6` | `23.2 / 68.8` | `1.974` | `n/a` |
| ***Clair Obscur*** (`7b` 30 s, `orbit`, post-DX12) | `aaafcce` | Async `1x_640` | **`vk_ship` (r38)** | `23.48` | `24.02` | `22.87` | `47.2 / 58.8` | `139.7` | `51.7` | **`2.2 / 4.4`** | `1.954` | `n/a` |
| ***Clair Obscur*** (`7b` 30 s, `orbit`, post-DX12) | `aaafcce` | Async `1x_640` | **`dx12` (`--dx12-early-pickup`)** | **`24.23`** | **`24.62`** | **`23.33`** | **`44.0 / 60.8`** | **`125.6`** | **`50.4`** | `2.9 / 6.0` | **`1.927`** | `n/a` |
| ***Clair Obscur*** (`7c` 60 s, still, post-DX12) | `aaafcce` | Async `1x_640` | `vk_ship` / `dx12` | `27.84 / 28.73` | `28.16 / 28.58` | **`26.64`** / `26.12` | `40.0/55.5` vs `37.6/69.3` | `118.3` / **`115.2`** | `46.4` / **`44.3`** | `2.0/4.0` vs `2.9/5.4` | `1.73 / 1.72` | `n/a` |
| ***Clair Obscur*** (`7d` 30 s, still) | `1606393` | Sync `1x_384` | `vk_ship` / **`dx12_sync`** | `26.40` / **`27.95`** | `26.74` / **`28.05`** | `26.27` / **`27.38`** | `13.7/35.9` vs **`11.5/13.5`** | `117.2` / **`73.8`** | `57.8` / **`51.4`** | `n/a` | `1.70` / **`1.65`** | `n/a` |

*\*`0` faults across all `430` arms on commits `19384e1`..`f5160e2`; one early `ab030d4` Sync-overlap timeout bug in `r38_clair_all` was fixed in `19384e1` before all Step 7 and DX12 runs.*

---

## Verified Build & Test Gate (`f5160e2`)

- **Binaries:** Prebuilt MIT ARM64 `HexEn.exe`, `bin/universal_hexagon_overlay.exe`, and `bin/teacher_v35_unified_bench.exe`, plus standalone `HexEn-FrameGen.cmd`.
- **Shipping Defaults (every promoted default has a `--no-*` opt-out):**
  - `Auto → DX12 Overlap`, `1x_640` preset
  - **DX12 Overlap:** `--dx12-early-pickup` **ON** (`--no-dx12-early-pickup`), `--dx12-inline-gpu-step` **ON** (`--no-dx12-inline-gpu-step`), `--dx12-foveate-area` **ON** (`--no-dx12-foveate-area`), `--dx12-discard` **OFF**
  - **Vulkan 1.4 Apex:** `--vk-inline-gpu-step` **ON** (`--no-vk-inline-gpu-step`), `--vk-catchup-radius 4`, `--vk-shed-cpu-steps` **ON** (fallback when `--no-vk-inline-gpu-step` is set), `--vk-dx12-input auto` (`--vk-dx12-input off` for Pure Vulkan / Android / Linux), `--vk-pace-before-capture auto`, `--foveate-area` **ON**, `fifo_wait2`, `--vk-sync-overlap` **OFF**
- **Tested QAIRT SDK:** `2.53.0.261127` (Hexagon V81 `30.0.230.10000`, Adreno X2-90 `32.0.187.1`, Vulkan `1.4.351`).
- **Checks:** **4/4 `--verify-*` parity self-checks PASS** (`0` ION diffs), **796/796 Python & C++ unit + idle-GPU Adreno/WARP hardware sanity tests PASS** (including `39,600/39,600` bit-exact DX12 Node-1 inline step + `897/920` `+12`-cell catch-up, `vk_inline_step_check`, `dx12_draw_timers_check`, `vk_draw_timing_check`, `vk_dx12_async_late_check`, `vk_dx12_auto_check`, `vk_present_pacing_check`, `vk_dx12_wait_cases`), **5/5 synthetic 60 FPS light-load AC arms VALID (`0` shed switches)**, and **`scripts.verify_project_health` PASS** (zero bundled weights, zero personal paths).
- **Compatibility:** Existing `models/` bundles from r14–r37 drop straight in with **no reconversion required**.
