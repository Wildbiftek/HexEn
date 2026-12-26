# R31 Frame-to-Frame Short-Step Motion & Vulkan 1.3 Base Tier Summary

**Host / Measurement Conditions:** Snapdragon X2 Elite Extreme (`X2E94100`), Adreno X2-90 Vulkan `1.4.351` (driver `32.0.187.1`), Hexagon V81 (`30.0.230.10000`, QAIRT `2.53.0.261127`), Windows 11 ARM64.
- **Steps 1–4:** measured **unlocked, battery (`AC=0`)**.
- **Steps 5–6:** measured **locked, AC (`AC=1`, `LogonUI` active)**.
- **Scope & Invariants:** Local commits only (no push/tag/release). DX12 behavior untouched. All new motion/base-tier features are behind flags OFF by default (`--flow-steps`, `--flow-catchup`, `--vk-base-tier`); only Step 2 (stale-cache bug fix) ships ON. Standalone motion headers (`native/flow_steps.hpp`, `native/vk_flow_steps.hpp`) contain zero Windows/D3D types.

---

## 1. Before / After, Go / No-Go & Added Time (Steps 1–6)

| Step | Verdict / Commit | Before (r29 Baseline) -> After (Verified Numbers & Spread) | CPU / GPU Time Added |
|---|---|---|---|
| **1. Accuracy Bench & Counters** | **PASS** (`f1d473f`, `unlocked, battery`) | Added 18-scene ground-truth benchmark (`tests/motion_chain_accuracy.cpp`, 5 dev + 3 heldout seeds, ages `4` & `7`) + session counters (`motion_telemetry.*`, `hybrid.vk_flow.*`). **r29 baseline heldout (Shipped):** `640×360` Core16 **`588/864 (68.1%)`** lost (`AlwaysML 59.5%`, `BgMAE 0.54`); `384×224` Core16 **`803/864 (92.9%)`** lost (`AlwaysML 74.8%`, `BgMAE 0.58`, `switch-on 0/54 = 0.0%`). | `0.00 ms` (counters only) |
| **2. Stale Pyramid Cache Bug** | **PASS — Ships ON** (`388a8af`, `unlocked, battery`) | Replaced `Pyramid` `src_ptr` + `hash_proxy()` (at `384×224`, stride `8064 = 7×1152` sampled only column `x=0`) with exact `ready_seq` keying + sequence-restart invalidation; cleared temporal coarse memory & `multilayer_hold` on `flush()`/`shutdown()`. `check_pyramid_recycled_buffer_384()` in `tests/compose_neon.cpp`: **`0.000000` max diff** vs fresh buffer. | `0.00 ms` |
| **3. CPU Short Steps & Chain** | **PASS — GO** (`327af7e`, `unlocked, battery`) | Added `--flow-steps=off|record|cpu|gpu` (`native/flow_steps.hpp`, NEON 8×8 integer SAD + 3-level padded luma pyramid + brightness compensation + ordered capture collection in `LiveHybrid::poll()` + 4-connected cluster switch-on). **Heldout (3 unseen seeds, Shipped):**<br>• **`640×360`:** Core16 **`68.1% -> 0/864 (0.0% <= 3%)`**, All18 `1.1%`, Pillar `0/54 (0.0%)`, StripesBoth `11/54 (20.4%)`, `BgMAE 0.54 -> 0.02`, switch-on `>=3%` **`54/54 (100.0% >= 90%)`**, false triggers **`0/81 (0.0%)`**.<br>• **`384×224`:** Core16 **`92.9% -> 9/864 (1.0% <= 6%)`**, All18 `2.9%`, Pillar `0/54 (0.0%)`, StripesBoth `19/54 (35.2%)`, `BgMAE 0.58 -> 0.02`, switch-on `0.0% ->` **`54/54 (100.0%)`**, false triggers **`0/81 (0.0%)`**. | CPU 1-thread (incl. 8-bit copy + 3-level pyr): **`0.540 ms`** dev / `0.614 ms` heldout @ `640` (`battery`); **`0.226 ms`** @ `384` |
| **4. Vulkan GPU Short Steps** | **PASS — GO** (`e1b1551`, `unlocked, battery`) | Standalone `native/vk_flow_steps.hpp` (`VK_QCOM_image_processing` v1 `textureBlockMatchSADQCOM`, ordinary `R8_UNORM` ring, 2nd `vkQueueSubmit2` batch after `proxyDoneSem`, 14.4 KB host-cached output). **Parity across all 22 scenes × both grids × UMA (incl. `yOff=192` 2×) & `VkImageView`:** **`0 / 1,087,680` `(dx, dy, accepted)` mismatches** (`2` accepted tiles off by `1` in cost from TP FP16 ULP `0.50` at `SAD >= 512`, zero MV/accept effect). **Mirrored 2-round speed:**<br>• **`640×360`:** **`0.174 ms` GPU p50** (`spread 0.000 ms`, `p95 0.192 ms`, gate `<= 0.25 ms`, `3.1×` faster than CPU); `proxyDoneSem` `0.099 -> 0.129 ms` (`+0.030 ms <= 0.031 ms` spread — within noise).<br>• **`384×224`:** **`0.147 ms` GPU p50** (`spread 0.000 ms`, `p95 0.165 ms`); `proxyDoneSem` `0.083 -> 0.095 ms` (`+0.012 ms <= 0.013 ms` spread). | GPU **`0.174 ms` p50** @ `640` / **`0.147 ms`** @ `384`; `0.00 ms` NPU start delay beyond noise |
| **5. GPU Measured Catch-Up** | **PASS — GO** (`7c4a58d`, `locked, AC`) | Added `--flow-catchup` (`vk_apex_flow.comp` `vkApexFlowCatchup`: 4-subtile min-cost `8×8` selector, `0..2` steps since CPU's measured frame, `±2` search with strict `abs(d) <= kHalf` dedup, distance penalty from each start; draw waits on `stepDoneSem` only when flag is ON). **Object tiles right up to `dx=24` (1- & 2-step):**<br>• **`640×360`:** `1.4%` (`dx=5`) & `0.0%` (`dx=8..24`) -> **`100.0%` on every `dx=0..24`**; still bg `0` diffs, HUD `0` diffs, hard cut `0/920`.<br>• **`384×224`:** `0.0%` (`dx=5..24`) -> **`100.0%` on every `dx=0..24`**; still bg `0` diffs, HUD `0` diffs, hard cut `0/336`. | Flow GPU **`+0.0279 ms`** (`0.0949 -> 0.1229 ms`, spread `0.0002 ms`) @ `640` & **`+0.0246 ms`** (`0.0797 -> 0.1043 ms`) @ `384` (gate `<= 0.05 ms`). Draw wait: **`0.003 ms`** after `0.4 ms` WSI lead (`0.253 ms` back-to-back) |
| **6. Vulkan 1.3 Base Tier** | **PASS — Code Path Proven** (`d751a24`, `locked, AC`) | Added `--vk-base-tier` hiding Vulkan 1.4 features, `ip2`, `tile_memory_heap`, `external_memory_host`, `host_image_copy`, `unified_image_layouts`, and `fifo_latest_ready`; switches to `VK_KHR_push_descriptor` (`vkCmdPushDescriptorSetKHR`), staging copy, ordinary `DEVICE_LOCAL`, explicit `COLOR_ATTACHMENT_OPTIMAL`, and `FIFO`. **A/B on X2-90 (`tests/vk_base_tier_check.cpp`):** HDR FP16 **`0 / 921,600` pixel diffs** (`max=0, rms=0`), SDR BGRA8 **`0 / 921,600` pixel diffs**, GPU-vs-CPU short steps **`0 / 1,344` diffs** on both. | Emulated on X2-90 (`752/752` unit tests OK); speed on X1-85 **not measured** |

**What is proven ONLY on generated scenes / emulated hardware:**
- Steps 1, 3, 4, and 5 accuracy and timing are proven on **generated scenes** (`tests/motion_chain_accuracy.cpp`, `tests/vk_flow_steps_bench.cpp`, `tests/vk_flow_catchup_bench.cpp`). Real-game step acceptance rate, chain color-check pass rate, GPU contention, and visual lock on moving characters still require Step 7 live runs.
- Step 6 (`--vk-base-tier`) ran on Adreno X2-90 with Vulkan 1.4 / X2 extensions masked out. **A real Snapdragon X (X1-85) laptop has NOT been tested** — Step 6 proves the Vulkan 1.3 + `VK_QCOM_image_processing` v1 code path and bit-exact image/step parity (`FIFO` instead of `FIFO_LATEST_READY`, staging copy instead of host image copy, ordinary `DEVICE_LOCAL` instead of `tile_memory_heap`, UMA readback instead of `external_memory_host` ION lift, explicit `COLOR_ATTACHMENT_OPTIMAL` instead of `unified_image_layouts`, `vkCmdPushDescriptorSetKHR`), not X1-85 runtime speed.

**What was skipped and why:**
- **Vulkan validation layer check:** `VK_LAYER_KHRONOS_validation` is not installed on this laptop (`validation=0`, no installs permitted); image layouts, Sync2 barriers, and `VK_IMAGE_USAGE_SAMPLE_BLOCK_MATCH_BIT_QCOM` usage were audited by hand and verified across full + base-tier hardware runs.
- **Explicitly excluded per rules:** Framewarp, HUD, anti-flicker filter, default preset/renderer, `VK_QCOM_image_processing_2` / tile memory for short steps, widening `±4`, and moving the long matcher to GPU.

---

## 2. Step 7 — Live AC Test List (<= 25 Minutes Total, Plugged In on AC)

Run from repo root (`HexEn\`) on **AC power** with **Clair Obscur** focused in Borderless mode.

### Test 1 — Clair Obscur (`1x_640`, Async): DX12 (`--no-framewarp`) vs Vulkan (New Flags Off) (~10 min)
Fair apples-to-apples renderer comparison (mirrored ABBA, 2 rounds × 30 s; `scripts/bench_dx12_vs_vulkan.py` updated to pass `--no-framewarp` on DX12):
```powershell
# Optional: print exact ABBA command plan:
.\.venv\Scripts\python.exe -m scripts.bench_dx12_vs_vulkan --live-plan --title "Clair Obscur" --preset 1x_640 --seconds 30 --rounds 2 --out results\probes\r31_live\t1_plan.json

# Run ABBA arms:
.\.venv\Scripts\python.exe -m scripts.run_universal_overlay --title "Clair Obscur" --no-prefs --async --presentation dx12 --preset 1x_640 --no-framewarp --measure-energy --session-seconds 30 --session-log results\probes\r31_live\t1_r1_dx12.json
.\.venv\Scripts\python.exe -m scripts.run_universal_overlay --title "Clair Obscur" --no-prefs --async --presentation vulkan --preset 1x_640 --measure-energy --session-seconds 30 --session-log results\probes\r31_live\t1_r1_vk.json
.\.venv\Scripts\python.exe -m scripts.run_universal_overlay --title "Clair Obscur" --no-prefs --async --presentation vulkan --preset 1x_640 --measure-energy --session-seconds 30 --session-log results\probes\r31_live\t1_r2_vk.json
.\.venv\Scripts\python.exe -m scripts.run_universal_overlay --title "Clair Obscur" --no-prefs --async --presentation dx12 --preset 1x_640 --no-framewarp --measure-energy --session-seconds 30 --session-log results\probes\r31_live\t1_r2_dx12.json
```
- **Pass rule (decides if Vulkan leads):** Compare medians + ABBA spread for **shown FPS**, **game FPS**, **p95 display gap**, **p95 correction age**, and **SoC watts**. Vulkan must show `0` faults/rebuilds and match or beat DX12 (`--no-framewarp`) beyond round-to-round spread with identical picture quality.

### Test 2 — Clair Obscur (Vulkan `1x_640`): `--flow-steps=record` Telemetry Audit (~5 min)
Play normally with camera turns and moving characters for 30 s (records short steps & audits chains with **zero on-screen change**):
```powershell
.\.venv\Scripts\python.exe -m scripts.run_universal_overlay --title "Clair Obscur" --no-prefs --async --presentation vulkan --preset 1x_640 --flow-steps record --measure-energy --session-seconds 30 --session-log results\probes\r31_live\t2_record.json
```
- **Inspect in `t2_record.json` & pass rule:**
  - `motion_telemetry.flow_steps.step_accept_rate` (`>= 70%` expected on textured gameplay),
  - `motion_telemetry.flow_steps.chain_color_ok_rate` (must substantially beat r21's ~50% before trusting steps),
  - `hybrid.vk_flow.step_gpu_ms_p50` / `p95` (confirm `<= 0.35 ms` under live game GPU load).

### Test 3 — Clair Obscur (Vulkan `1x_640`): Steps + Catch-Up OFF vs ON Visual Check (~10 min)
Stand in a scene with a crossing character (still camera) and also perform brisk camera pans; run OFF then ON (30 s each, repeat once if needed):
```powershell
.\.venv\Scripts\python.exe -m scripts.run_universal_overlay --title "Clair Obscur" --no-prefs --async --presentation vulkan --preset 1x_640 --flow-steps off --no-flow-catchup --measure-energy --session-seconds 30 --session-log results\probes\r31_live\t3_off.json
.\.venv\Scripts\python.exe -m scripts.run_universal_overlay --title "Clair Obscur" --no-prefs --async --presentation vulkan --preset 1x_640 --flow-steps gpu --flow-catchup --measure-energy --session-seconds 30 --session-log results\probes\r31_live\t3_on.json
```
- **Pass rule:** Lighting stays locked onto the moving character during still-camera crossings and fast turns (visible reduction in detachment), with zero HUD drag, cut ghosts, or measurable pacing/watt regression vs `t3_off.json`.

> **Also pending on AC (from `docs/R30_VULKAN_VALIDATION_AND_R29_AUDIT.md` Phase C):** DX12 `1x_640` vs `2x_320_384` snapshot/watts check (Test 1), Sync Hot 60 FPS half-rate watt check (Test 3), live injected Vulkan fault non-freeze eyeball check (Test 4), and borderless-vs-FSE stand-down check (Test 5).

---

## 3. Unlocked-AC Automated Validation Addendum (`AC=1, 98-100%, Desktop=Default`)

While awaiting live game runs, all non-game and synthetic-window benchmarks were re-run **unlocked on AC power**:

1. **Bug caught & fixed during AC suite (`native/vulkan_apex.cpp` `harvestTimestamps()`):** Expanding the per-slot query pool from `10` to `12` queries in Step 4 caused `vkGetQueryPoolResults(..., 12, ...)` to return `VK_NOT_READY` whenever `--flow-steps` was OFF (queries `10..11` never written), silently zeroing Vulkan `dxTiming` and `last_ion_lift_gpu_ms()`. Fixed by reading base queries `0..9` independently of step queries `10..11`, and added a `total_gpu_p50 > 0` guard in `tests/vulkan_apex_bench.cpp`.
2. **R30 Sync Options on Unlocked AC (mirrored `sync_duel`, 4×4 arms, 60 FPS HDR source):**
   - **`--sync-overlap` (`2x_320_384`) — PASS:** `fresh_hz` **`44.40 [44.20..44.48]` → `54.23 [53.32..54.89] fresh/s`** (`+22.1%`, clears `>= 52.0` gate on all 4 arms; battery had been `48.44`); `p95 age` **`58.35 → 41.78 ms` (`-16.57 ms`)**; `p95 gap` `33.37 → 25.19 ms`; `gap_rms` `8.27 → 6.85 ms` (`-17.2%`); `SoC` `21.91 → 23.23 W`.
   - **`--sync-cadence` (`1x_384`) — NO-GO ON AC (keep opt-in OFF):** On AC, stock `1x_384` already sustains `53.91 [53.53..54.25] fresh/s` (`gap_rms 5.79 ms`, `p95 age 41.72 ms`), whereas `--sync-cadence` drops to `k=4, m=2` (`30.54 fresh/s`, `gap_rms 5.68 ms` = `-1.9%`, inside spread). Useful on battery/constrained clocks (`-50.9%` on battery), not an AC `1x_384` win.
3. **Unlocked-AC Re-Benchmarks (Steps 3–6, R30 Apex/ION/Flicker, Overlay Self-Checks — ALL PASS):**
   - **Step 3 CPU single-thread (`motion_chain_accuracy`):** `640×360` **`0.463 ms/step`** dev / **`0.467 ms/step`** heldout (beats the `0.50 ms` target on AC; battery was `0.540/0.614 ms`); `384×224` **`0.172 ms/step`**.
   - **Step 4 GPU short steps (`vk_flow_steps_bench`):** `640×360` **`0.174 ms` p50** (`p95 0.191 ms`, `proxyDoneSem` delta **`+0.000 ms`**); `384×224` **`0.146 ms` p50** (`p95 0.164 ms`); `0 / 1,087,680` `(dx, dy, accepted)` mismatches.
   - **Step 5 GPU catch-up (`vk_flow_catchup_bench`):** `100.0%` on all `dx=0..24` (both grids), flow GPU **`+0.0280 ms`** @ `640` / **`+0.0246 ms`** @ `384`, draw wait **`0.003 ms`** after `0.4 ms` WSI lead.
   - **Step 6 (`vk_base_tier_check`):** `0 / 921,600` pixel diffs (HDR + SDR) and `0 / 1,344` short-step diffs (emulated on X2-90; real Snapdragon X still untested).
   - **R30 Vulkan 1.4 Apex & V81 Zero-Copy ION (`bench_dx12_vs_vulkan`):** `HDR 1x_640 vk14_apex_split` **`1.368 ms` p50 / `1.397 ms` p95** (`CpuSub 0.060 ms`, `IdMax 0.00000`); ION lift **`0` input / `0` HTP diffs** (`g_320 0.105 ms`, `g_384 0.155 ms`, `g_640 0.534 ms` GPU vs `0.542 ms` 8-thread CPU; `QNN 6.38 / 8.71 / 21.27 ms`).
   - **R30 Flicker (`bench_renderer_flicker`) & Live Self-Checks:** DX12/Vulkan `--gpu-antiflicker` **`-79.1%`** (`4.961 → 1.037`); `--verify-vk-selfcheck`, `--verify-vk-recovery`, `--verify-sync-selfcheck` (`worst_rms 0.000405`), and `--verify-sync-sdr` (`worst_rms 0.000260`) all **PASS**.
4. **Automated Live-Window `2880×1800` 60 FPS HDR Async Trials (`dx11_capture` + real `universal_hexagon_overlay.exe`, `1x_640`, unlocked AC):**
   - **Mirrored ABBA DX12 (`--no-framewarp`) vs Vulkan (`stress=19` 2-layer parallax):** Vulkan delivered **`42.9 | 43.0` vs `41.3 | 41.5` fresh/s** (`+3.7%`, zero spread overlap), tighter `p95 age` (**`57.0 | 56.4 ms` vs `59.4 | 68.8 ms`**), identical `58.5 FPS` / `19.6 ms` gap95, `SoC 27.06 | 27.40 W` vs `26.29 | 27.37 W`, and `0` Vulkan faults.
   - **Live `--flow-steps record`:** `step_accept_rate = 99.9%`, `chain_color_ok_rate = 99.3%` (`stress=19`) and `100.0%` (`stress=14`), `0` missing steps across `1,051` WGC frames (`stepGPU 0.566–0.627 ms` at `1.6 W` idle GPU DVFS clock).
   - **Live `--flow-steps gpu --flow-catchup` vs OFF:** On `stress=14` (still-camera moving local patch), multilayer activation jumped from **`0 / 1,059 (0.0%)` → `1,047 / 1,049 (99.8%)`** (`100.0%` color-OK, `4,693` catch-up tiles); on `stress=19`, **`56,511` catch-up tiles** with **`99.0%` (`1,041/1,051`) already ready at draw time** (zero wait) and flat SoC power (`27.92 → 27.87 W`).
   - **Live `--vk-base-tier --flow-steps gpu --flow-catchup` (`stress=19`):** Ran cleanly end-to-end (`58.0 FPS`, `40.7 fresh/s`, `age95 56.9 ms`, `99.9%` accept, `99.3%` color-OK, `46,975` catch-up tiles, `99.5%` already ready, `0` faults). Real-game Clair Obscur runs in Section 2 remain required for final visual & GPU-contention sign-off.

---

## 4. Live Real-Game Validation Addendum (`Clair Obscur: Expedition 33`, `unlocked, AC`, `1x_640` Async HDR-FP16)

All 3 live tests in Section 2 were executed on **Clair Obscur: Expedition 33** (`2880×1800` Borderless Windowed, HDR-FP16 scRGB, `1x_640` Async, `AC=1` / `80–93%` battery, GPU saturated at `~16.5 W`, `SoC ~42.5 W`):

### Test 1 — Mirrored ABBA (4×30 s): DX12 (`--no-framewarp`) vs Vulkan (R31 flow flags OFF)
Logs: `results/probes/r31_live_ac/test1_dx12_vs_vk/{r1_dx12,r1_vulkan,r2_vulkan,r2_dx12}.json`

| Metric | DX12 R1 | DX12 R2 | **DX12 Mean** | Vulkan R1 | Vulkan R2 | **Vulkan Mean** | **Δ (VK − DX12)** |
|---|---:|---:|---:|---:|---:|---:|---:|
| **Shown FPS** | 18.48 | 18.27 | **18.37** | 18.08 | 18.29 | **18.18** | −0.19 (−1.0%) |
| **Game FPS** | 18.61 | 18.34 | **18.47** | 18.08 | 18.25 | **18.16** | −0.31 (−1.7%) |
| **Fresh corrections/s** | 14.29 | 17.87 | **16.08** | 11.54 | 11.38 | **11.46** | **−4.62 (−28.7%)** |
| **NPU calls (30 s)** | 503 | 549 | **526** | 519 | 525 | **522** | −4 (−0.8%) |
| **Display gap p50 / p95 (ms)** | 51.5 / 74.8 | 53.6 / 77.4 | **52.5 / 76.1** | 53.5 / 76.0 | 53.5 / 74.2 | **53.5 / 75.1** | +1.0 / **−0.9 ms** |
| **Correction age p50 / p95 (ms)** | 62.1 / 179.5 | 55.9 / 81.5 | **59.0 / 130.5** | 87.3 / 164.7 | 89.5 / 173.9 | **88.4 / 169.3** | **+29.4 / +38.9 ms** |
| **Compose / Present p50 (ms)** | 0.59 / 0.09 | 0.60 / 0.08 | **0.60 / 0.08** | 2.73 / 3.68 | 2.87 / 3.80 | **2.80 / 3.74** | +2.20 / +3.66 ms |
| **NPU / GPU / CPU / SoC (W)** | 1.81 / 16.52 / 19.94 / 42.55 | 1.97 / 16.44 / 19.74 / 42.45 | **1.89 / 16.48 / 19.84 / 42.50** | 1.87 / 16.48 / 20.14 / 42.83 | 1.90 / 16.54 / 19.72 / 42.52 | **1.89 / 16.51 / 19.93 / 42.67** | +0.00 / +0.04 / +0.09 / +0.18 W |
| **System Power (W)** | 72.49 | 71.94 | **72.21** | 72.26 | 72.61 | **72.43** | +0.22 W |
| **SoC mJ / fresh** | 2977 | 2375 | **2676** | 3710 | 3736 | **3723** | **+1047 (+39.1%)** |

- **Verdict (NO-GO for switching default yet — keep DX12 default):** Stability (`0` faults), FPS (`−1.0%`), display gap (`−0.9 ms` p95), and watts (`+0.18 W` SoC) all matched DX12. However, under heavy `16.5 W` real-game GPU contention (unlike the light `dx11_capture` window in Section 3), Vulkan only displayed **`345` of `522` NPU completions (`11.46 fresh/s` vs `16.08` on DX12, `−28.7%`)**, driving `reused=231–238`, `+29.4 ms` p50 / `+38.9 ms` p95 correction age, and `+39.1%` SoC mJ/fresh. Telemetry points straight at `mapped=481–484 / 545–551` (~12% unmapped offers), `present p50 = 3.74 ms` vs `0.08 ms` on DX12, and `slot_offers = 0`. Fix Vulkan's under-contention fresh-delivery drop before considering Vulkan as default.

### Test 2 — Vulkan `--flow-steps=record` (30 s live gameplay, `test2_flow_record.json`)
- **Verdict: STRONG PASS**
  - **Backend:** `gpu_qcom_v1` (`VK_QCOM_image_processing` v1 hardware block-match)
  - **Steps recorded:** `478` frames (`1,720,800` tiles); **step tile accept rate = `88.24%`** (`1,518,383 / 1,720,800`)
  - **Chained moves passing flow color check:** **`95.23%`** (`617,877 / 648,813` valid chain tiles; `207 / 493` chains built, `87.1%` valid tiles per chain; drops: `gap=21` from `>100 ms` hitches at ~16.6 FPS, `missing=14`, `cut=0`, `resize=0`) — massively beats the ~50% r21 historical concern.
  - **Real-game GPU step time:** **`0.207 ms` p50 / `0.227 ms` p95** (`494` samples) — clears `<= 0.25 ms` even under `16.5 W` game GPU saturation.
  - **Baseline GPU catch-up (catch-up OFF):** `moved=70,298` (`16.1%`), `still=9,470` (`2.2%`), **`gave_up=357,232` (`81.7%`)**; ML hidden `3.06%`, weak `2.05%`.

### Test 3 — Vulkan Visual A/B: `--flow-steps=off --no-flow-catchup` vs `--flow-steps=gpu --flow-catchup` (`test3b_on.json`, 97.0 s)
- **User visual verdict: PASS ("this is better it seems")** — faster camera turns and character motion across a still camera held lighting more tightly on the character compared to baseline ("seems fine"), with zero HUD drag or visual artifacts.
- **Live 97 s telemetry (`test3b_on.json`, `1,263` steps, `1,291` presents):**
  - **Step tile accept rate:** **`91.05%`** (`4,139,767 / 4,546,800`); **chain color-OK rate:** **`96.60%`** (`1,909,461 / 1,976,641`); **`340` chain-driven multilayer switch-ons** (`26.8%` of ML frames); `0` rejected / `0` ambient-only frames (`1,267 / 1,285` ML).
  - **GPU catch-up rescue:** **`88,240` catch-up tiles** rescued; `moved_tiles` nearly **doubled** (`16.1% → 30.0%`, `163,012`), `still_tiles` rose to `14.0%` (`76,059`), and **`gave_up_tiles` dropped `−25.7 pts` (`81.7% → 56.0%`, `304,649`)**.
  - **ML hidden/weak tiles dropped:** hidden `3.06% → 1.95%`, weak `2.05% → 1.05%`.
  - **GPU overhead:** `step_gpu_ms` **`0.196 ms` p50 / `0.223 ms` p95** (`1,289` samples); `compose_ms_med = 3.17 ms` (vs `3.35 ms` in Test 2 without catch-up); `catchup_waits = 1,239`, `catchup_already_ready = 41`.

---

## 5. Post-Test-1 Vulkan Zero-Copy Direct WGC Fix (`205a177`, `unlocked, AC`)

Root-cause telemetry from Clair Obscur Test 1 above showed `imports=0`, `sem_skipped=0/551`, and `pickup_ms = 28.2–33.7 ms` vs `2.44 ms` on DX12 because `native/vulkan_apex.cpp` was still copying the full `41.5 MiB` `2880×1800` HDR WGC capture surface via `d3d11Ctx4->CopySubresourceRegion` on WDDM Node 0 every frame.

- **Fix (`205a177`):** Ported zero-copy direct WGC import (`VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT` with `WgcExport` cached on `ID3D11Texture2D` via `SetPrivateDataInterface`), automatic 3-buffer WGC pool sizing when Vulkan zero-copy is active (`native/universal_hexagon_overlay.cpp`), bounded lease retirement (`wait_fence_with_stall_policy`, seamless copy-path fallback if live-switched from a 2-buffer pool), and `captureFenceD3D->GetCompletedValue() >= captureSeq` capture-semaphore elision.
- **Bit-exact parity (`tests/vulkan_apex_bench.cpp`, `unlocked, AC`):**
  - `[direct-wgc HDR crop=64,40] imports=1 sem_skipped=3 released=3/3 maxOutErr=0.000000 maxPrxErr=0.000000`
  - `[direct-wgc SDR crop=64,40] imports=1 sem_skipped=3 released=3/3 maxOutErr=0.000000 maxPrxErr=0.000000`
  - ION lift parity unchanged (`0 / 12,091,392` input diffs, `0 / 1,511,424` HTP diffs).
- **Heavy GPU Contention ABBA (`dx12-gfx` `chunks=2 depth=2 duty=75%`, `2880×1800` HDR, `unlocked, AC`):**
  - Vulkan zero-copy WGC skipped **`100%` (`313/313`)** capture semaphores (`imports=3`, `0` faults), matched DX12 `pickup_ms` (`92.23` vs `93.08 ms`) and `fresh/s` (`6.29` vs `6.40`), and **beat DX12** on correction age (`p50 189.0` vs `207.3 ms [−18.4 ms]`; `p95 350.7` vs `358.5 ms [−7.8 ms]`) and reused frames (`85` vs `95 [−10.5%]`).
- **Next live check:** Re-run Section 2 Test 1 in Clair Obscur (`scripts.run_universal_overlay --presentation vulkan`, now wired in `8aa0edd`) before deciding whether to promote Vulkan to `Auto`. DX12 Overlap remains the `Auto` default in the meantime.

---

## 6. Post-`205a177` Live Clair Obscur AC Re-Test (`unlocked, AC`, `2880×1800` HDR)

Re-ran Section 2 Test 1 (mirrored ABBA `4×30 s`, `1x_640` Async, `results/probes/r32_prep_clair_ac/`) plus live `--flow-steps gpu --flow-catchup` with zero-copy direct WGC enabled:

- **ABBA DX12 (`--no-framewarp`) vs Vulkan (`205a177` direct WGC):**
  - **Vulkan Direct WGC telemetry:** `imports=3`, **`sem_skipped = 529/529` & `543/543 (100%)`**, `vk_ion_lifted_frames = 502`, `0` faults.
  - **Before vs After `205a177` (Vulkan):** `fresh/s` rose **`+8.0%`** (`11.46 → 12.37/s`), `pickup_ms_med` dropped **`−27%`** (`30.9 → 22.5 ms`), `age95` beat DX12 (**`165.1 ms` vs `175.4 ms [−10.3 ms]`**), and SoC power matched DX12 (`42.43 W` vs `42.07 W`, inside DX12's `2.51 W` spread).
  - **Renderer Default Verdict:** **Keep DX12 Overlap as `Auto` default on Windows.** Even with zero-copy WGC eliminating the 41.5 MiB copy, Adreno maps Vulkan Family 0/1 to WDDM Node 0 (`3D`) behind UE5's `~55 ms` render frames (`pickup_p50 = 22.5 ms`, `12.37 fresh/s`), whereas DX12 Compute runs on WDDM Node 4 (`pickup_p50 = 2.9–16.9 ms`, `15.03 fresh/s`). Vulkan 1.4 Apex remains a verified first-class selectable backend (`--presentation vulkan`) unlocking QCOM v1 motion chaining and catch-up.
- **Full Motion Stack + Direct WGC (`D3_vk_flow_catchup_wgc`, 25 s live Clair Obscur):** **STRONG PASS** — `imports=3`, `sem_skipped = 453/453 (100%)`, **`step_accept_rate = 92.43%`**, **`chain_color_ok_rate = 96.92%`**, **`76` chain triggers**, **`82,737` catch-up tiles rescued**, **`step_gpu_ms_p50 = 0.197 ms`**, `SoC 39.73 W`, `0` faults.

