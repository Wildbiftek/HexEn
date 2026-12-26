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

> **Also pending on AC (from `docs/R30_VULKAN_VALIDATION_AND_R29_AUDIT.md` Phase C):** DX12 `1x_640` vs `2x_320_384` snapshot/watts check (Test 1), Sync Hot 60 FPS half-rate watt check (Test 3), live injected Vulkan fault non-freeze eyeball check (Test 4), borderless-vs-FSE stand-down check (Test 5), and optional AC `--sync-overlap` (`>= 52 fresh/s`) re-check.
