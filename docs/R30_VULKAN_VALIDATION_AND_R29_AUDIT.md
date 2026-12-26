# R30 Vulkan Validation & r29 Audit Summary

**Host / Condition:** Snapdragon X2 Elite Extreme (`X2E94100`), Adreno X2-90 Vulkan `1.4.351` (driver `32.0.187.1`), Hexagon V81 (`30.0.230.10000`, QAIRT `2.53.0.261127`), Windows 11 ARM64. All live silicon measurements below ran **unlocked, on battery (`AC=0`, 97% -> 65%)**. Defaults for renderer (`Auto` -> DX12 Overlap) and preset (`Preset B 1x_640`) were **not** changed. All commits are local only (no push/tag/release).

---

## 1. Bugs Reproduced & Fixed / Step-by-Step Go / No-Go

| Step | Status / Commit | Bug Reproduced / Measurements (Medians & Spread) | Added Delay |
|---|---|---|---|
| **1. Vulkan ION Ring** | **PASS** (`207c38e`) | Reproduced both legacy bugs in `tests/vk_ion_ring.cpp` (`dual_owner=5`, `rw_overlap=2`, `orphan_state2=149715`). Fixed with `hexen::vk_ion::IonSlotRing` + `SlotToken{slot, ticket, ring_gen}` (fresh ticket minted on both `acquire_write()` and `take_for_htp()`). **1,500,000** random steps (`439,367` acquires, `204,396` HTP jobs, `6,596` mid-job resets): **0 dual owners, 0 RW overlaps, 0 orphans, `all_free=1`**. Live V81+X2-90 ION bench (`unlocked, battery`): **0 input diffs, 0 HTP diffs** (`g_320` GPU `0.113 ms`, `g_384` `0.179 ms`, `g_640` `0.757 ms`). | `0.00 ms` |
| **2. Vulkan Recovery** | **PASS** (`d994f5d`) | Replaced hard `250 ms` fence throw with `100 ms` short-step wait (`native/vk_recovery.hpp`, `vulkan_apex.cpp`): hides overlay at `250 ms`, faults only at `2000 ms` or `VK_ERROR_DEVICE_LOST`. Independent `VkRecoveryPolicy` (`30s/60s/120s`, 3 retries + 10-min replenish + unlock/resume reset) never consumes DX12 retries; falls back `Vulkan -> DX12 Overlap -> DX11`. Bounded present rebuilds (`3` in `60 s`, delays `150/400/1000 ms`). `--inject-vk-fault` (`timeout`, `device_lost`, `present_fail`) + `--verify-vk-recovery` passed live including during `384 -> 640` switch and NPU rebuild. | `0.00 ms` steady-state |
| **3. Thermal Guard (`1x_640`)** | **3a/3c PASS; 3b NO-GO** (`5d62f4b`) | **3b (`unlocked, battery`, mirrored `B-D-D-B` on `g_640`):** Uncapped `21.71|21.72 ms` Burst vs `21.48|21.51 ms` Duty (`4.25|4.49 W` vs `4.53|4.46 W` NPU — 0 savings). `30 Hz`: `21.89|21.76 ms` vs `21.94|22.05 ms` (+0.8%, `0.07 W` NPU delta < spread). `24 Hz`: `21.89|22.06 ms` vs `23.26|22.40 ms` (**+3.9% median, +6.3% worst round — FAILS 3% gate**). Kept `duty_qnn_max_ms = 17.5 ms`. **3a:** Added opt-in `--thermal-relative-caps` (default OFF: Warm 85% / Hot 65% of preset max rate, clamped <= legacy caps). **3c:** Added `SyncThermalPacer::observe_soc_watts()`: reverts Sync Hot 1/2 halving if SoC watts don't drop `>= 2.0 W` in `10 s`, with `5 min` cooldown. | `0.00 ms` |
| **4a. Multi-Renderer Flicker Bench** | **PASS -> Triggers 4b** (`c893411`) | Committed `tests/renderer_flicker_bench.cpp` + `scripts/bench_renderer_flicker.py` + `scripts/bench_dx12_vs_vulkan.py` (`960x540` HDR FP16, `384x224`, active-edit parity `19.012 / 18.977 / 18.975`). **120 FPS overall flicker RMS (x255) across 12.5/25/42 Hz:** CPU `1.655` (`1.365/1.712/1.889`), DX12 **`4.961` (`+199.7%`)**, Vulkan **`4.960` (`+199.7%`)**. **30 FPS vs 120 FPS:** CPU per-frame EMA shifts `1.304/1.671` -> `1.920/1.791` (4x slower wall-clock convergence at 30 FPS); unfiltered DX12/Vulkan hit `7.004/10.200`. | Bench only |
| **4b. `--gpu-antiflicker`** | **PASS** (`f7490ff`) | Elapsed-time (`tau = 45 ms`) motion-compensated grid-space IIR filter (`native/gpu_antiflicker.hpp`, default OFF). **120 FPS overall flicker RMS:** DX12 `4.961 -> 1.037` (**-79.1%**), Vulkan `4.960 -> 1.037` (**-79.1%**, beats CPU `1.655`). **30 FPS:** `-48.8%` @ 12.5 Hz, `-60.5%` @ 25 Hz (identical wall-clock `exp(-dt/tau)` convergence). `trailMAE`: `9.12/8.56/7.75` vs unfiltered `9.12/8.63/7.86` (zero trails). `cutF0 = 0.000`. `lightLag = 0.0 ms` (120 & 30 FPS). | `0.00 ms` GPU; `0.12-0.22 ms` NEON CPU (`0.00 ms` converged) |
| **5. Sync Options & Self-Checks** | **Self-Checks PASS (`e10a9eb`, `796c92e`); Cadence PASS; Overlap CONDITIONAL (battery)** | **Offscreen Self-Checks (`unlocked`):** `--verify-sync-selfcheck` HDR **PASS** (`worst_rms=0.000405 <= 0.0005`, `worst_max=0.005859 <= 0.01`); `--verify-sync-sdr` **PASS** (`worst_rms=0.000260`, `worst_max=0.003922`); new `--verify-vk-selfcheck` **PASS** (`hdr/sdr/degraded max_err = 0.0`, `ion_coherent=true`). Separate opt-in commit `796c92e` enables `--sync-selfcheck` by default (`--no-sync-selfcheck` opt-out). **Mirrored `sync_duel` (4 arms/order, `unlocked, battery`, 60 FPS source):**<br>• **`--sync-cadence` (`1x_384`):** **PASS** — `gap_rms` **`8.18 [7.56..8.60]` -> `4.02 [3.74..4.77] ms` (-50.9%)**, `p95 age` **`49.98 [49.89..50.01]` -> `33.41 [33.36..33.42] ms` (-16.57 ms)**, `p95 gap` `45.91 -> 41.67 ms`, `SoC` `7.69 -> 7.62 W`.<br>• **`--sync-overlap` (`2x_320_384`):** **CONDITIONAL NO-GO ON BATTERY (retest on AC)** — `fresh_hz` **`30.10 [29.85..30.66]` -> `48.44 [46.90..49.94]` (+60.9%)**, `p95 age` **`54.19 [50.02..58.36]` -> `41.69 [41.68..41.70] ms` (-12.50 ms)**, `p95 gap` `49.99 -> 25.06 ms`, `SoC` `9.07 -> 12.05 W`. Misses strict `>= 52 fresh/s` bar by `3.56 fresh/s` due to battery clocks. | Cadence `-16.6 ms` p95 age; Overlap `-12.5 ms` p95 age |
| **6. Fullscreen Stand-Down** | **PASS** (`24bc347`) | Extracted `native/fse_standdown.hpp` + `tests/fse_standdown.cpp`. Panel still hides for any FSE app; effect pauses **only** when foreground FSE targets our capture (locked game PID or tracked monitor), and auto-resumes after `>= 2.0 s` continuous borderless unless user toggled it manually. | `0.00 ms` |
| **7. Review Cleanup Branch** | **PASS** (`cleanup/r29-retired-flags` @ `561305f`) | Separate local branch (not merged into `main`, `-482/+250` lines, 747/747 tests green): extracted `VkRecoveryCoordinator` out of `run_worker` into `native/vk_recovery.hpp`; removed 36 dead `AsyncVk::Trial` fields / 51 ignored `--vk-*` CLI flags and 13 retired r27 Sync scheduling/surface flags (`--sync-offset`, `--sync-phase`, `--sync-ahead`, `--sync-linear`, `--sync-priority`, `--sync-isolate`, `--sync-one`, `--sync-late`, `--sync-flip`, `--sync-surface*`). | `0.00 ms` (no behavior change) |

**Proven offline / unlocked-battery vs. still unproven:**
- All **747 unit tests** + offscreen Vulkan Apex suite (`HDR 1x_640` `vk14_apex_split` `1.380 ms` p50 / `1.488 ms` p95, `0.053 ms` CPU submit, `IdMax=0.00000`) + ION parity + live fault injection + driver self-checks passed.
- **Unproven until AC + real games:** (a) AC `--sync-overlap` throughput on `2x_320_384` (battery hit `48.44` vs `52.0`), (b) real-game DX12 `1x_640` vs `2x_320_384` and DX12 vs Vulkan contention/watts/visuals, (c) real-game Sync Hot 1/2 watt savings, (d) subjective visual checks during live Vulkan fault injection & borderless-vs-FSE stand-down.
- **Skipped:** None of Steps 1–7 were skipped; `--gpu-clock`/`--dxgi-clock` were avoided per admin rule; Framewarp/HUD/Loupe and retired r27 scheduling options were left untouched.

---

## 2. Phase C User Live Test List (<= 30 Minutes Total, Plugged In on AC)

Run all commands from repo root (`C:\...\HexEn`) with AC power connected. Mirrored order (`ABBA`) is used for every A/B comparison. Report `corrections/s`, `p95 age`, `p95 display gap`, `game FPS`, and `watts`.

### Test 1 — Clair Obscur (Async DX12): `1x_640` vs `2x_320_384` + Visual Check (~8 min)
Focus **Clair Obscur** in a static-to-panning outdoor scene (`Borderless`). Press `Ctrl+Alt+P` once in each preset to save matched Before/After/Split PNGs under `results/snapshots/`.
```powershell
# Generate & run mirrored 2-round (ABBA) comparison (30s per arm):
.\.venv\Scripts\python.exe -m scripts.bench_dx12_vs_vulkan --live-plan --title "Clair Obscur" --preset 1x_640 --compare-preset 2x_320_384 --seconds 30 --rounds 2 --out results\probes\phase_c\t1_plan.json
# Or run arms directly in ABBA order:
.\.venv\Scripts\python.exe -m scripts.run_universal_overlay --title "Clair Obscur" --no-prefs --async --presentation dx12 --preset 1x_640 --measure-energy --session-seconds 30 --session-log results\probes\phase_c\t1_r1_640.json
.\.venv\Scripts\python.exe -m scripts.run_universal_overlay --title "Clair Obscur" --no-prefs --async --presentation dx12 --preset 2x_320_384 --measure-energy --session-seconds 30 --session-log results\probes\phase_c\t1_r1_2x320.json
.\.venv\Scripts\python.exe -m scripts.run_universal_overlay --title "Clair Obscur" --no-prefs --async --presentation dx12 --preset 2x_320_384 --measure-energy --session-seconds 30 --session-log results\probes\phase_c\t1_r2_2x320.json
.\.venv\Scripts\python.exe -m scripts.run_universal_overlay --title "Clair Obscur" --no-prefs --async --presentation dx12 --preset 1x_640 --measure-energy --session-seconds 30 --session-log results\probes\phase_c\t1_r2_640.json
```
- **Pass rule (keep `1x_640` default):** `1x_640` has `>= 85%` of `2x_320_384` corrections/s, `p95 age` within `+20 ms`, `SoC watts` within `+1.5 W`, and visually cleaner/sharper snapshot. (Optional: repeat one 30s arm with `--gpu-antiflicker` to judge live shimmer reduction.)

### Test 2 — Clair Obscur (`1x_640`): DX12 Overlap vs Vulkan 1.4 Apex (~6 min)
Same scene, mirrored ABBA:
```powershell
.\.venv\Scripts\python.exe -m scripts.run_universal_overlay --title "Clair Obscur" --no-prefs --async --presentation dx12 --preset 1x_640 --measure-energy --session-seconds 30 --session-log results\probes\phase_c\t2_r1_dx12.json
.\.venv\Scripts\python.exe -m scripts.run_universal_overlay --title "Clair Obscur" --no-prefs --async --presentation vulkan --preset 1x_640 --measure-energy --session-seconds 30 --session-log results\probes\phase_c\t2_r1_vk.json
.\.venv\Scripts\python.exe -m scripts.run_universal_overlay --title "Clair Obscur" --no-prefs --async --presentation vulkan --preset 1x_640 --measure-energy --session-seconds 30 --session-log results\probes\phase_c\t2_r2_vk.json
.\.venv\Scripts\python.exe -m scripts.run_universal_overlay --title "Clair Obscur" --no-prefs --async --presentation dx12 --preset 1x_640 --measure-energy --session-seconds 30 --session-log results\probes\phase_c\t2_r2_dx12.json
```
- **Pass rule (Vulkan promotion gate):** `0` Vulkan faults/rebuilds, `game FPS`, `corrections/s`, `p95 age`, `p95 gap`, and `SoC watts` match or beat DX12 Overlap beyond run-to-run spread, with identical visual output.

### Test 3 — 60 FPS Game in Sync while Hot: With vs Without Half-Rate Action (~6 min)
Focus a 60 FPS game (e.g., **Skyrim** or **KCD 2** at 60 FPS cap) once SoC draw is near/above `48 W` (`Hot`), mirrored ABBA:
```powershell
.\.venv\Scripts\python.exe -m scripts.run_universal_overlay --title "Skyrim" --no-prefs --sync --sync-thermal-action --measure-energy --session-seconds 30 --session-log results\probes\phase_c\t3_r1_on.json
.\.venv\Scripts\python.exe -m scripts.run_universal_overlay --title "Skyrim" --no-prefs --sync --no-sync-thermal-action --measure-energy --session-seconds 30 --session-log results\probes\phase_c\t3_r1_off.json
.\.venv\Scripts\python.exe -m scripts.run_universal_overlay --title "Skyrim" --no-prefs --sync --no-sync-thermal-action --measure-energy --session-seconds 30 --session-log results\probes\phase_c\t3_r2_off.json
.\.venv\Scripts\python.exe -m scripts.run_universal_overlay --title "Skyrim" --no-prefs --sync --sync-thermal-action --measure-energy --session-seconds 30 --session-log results\probes\phase_c\t3_r2_on.json
```
- **Pass rule:** If halving drops SoC watts by `>= 2.0 W` within `10 s`, it stays active and lowers power; otherwise verify the Step 3c guard automatically reverts halving after `10 s` and does not re-trigger for `5 min`.

### Test 4 — Live Injected Vulkan Faults (Visual Non-Freeze Check, ~4 min)
Run one short launch per fault kind on an open game window; visually verify the overlay **never freezes** (hides during timeout stall, cascades cleanly to DX12 Overlap / DX11, and resumes corrected frames):
```powershell
.\results\universal_hexagon_overlay\universal_hexagon_overlay.exe --config models\dlss5_presetb_unified --title-match "Clair Obscur" --no-prefs --async --presentation vulkan --vk-retry-base-ms 5000 --inject-vk-fault timeout:1:60 --session-seconds 25 --session-log results\probes\phase_c\t4_timeout.json
.\results\universal_hexagon_overlay\universal_hexagon_overlay.exe --config models\dlss5_presetb_unified --title-match "Clair Obscur" --no-prefs --async --presentation vulkan --vk-retry-base-ms 5000 --inject-vk-fault device_lost:1:60 --session-seconds 25 --session-log results\probes\phase_c\t4_devlost.json
.\results\universal_hexagon_overlay\universal_hexagon_overlay.exe --config models\dlss5_presetb_unified --title-match "Clair Obscur" --no-prefs --async --presentation vulkan --vk-retry-base-ms 5000 --inject-vk-fault present_fail:4:60 --session-seconds 25 --session-log results\probes\phase_c\t4_present.json
```
- **Pass rule:** Never a frozen image, crash, or exit; `timeout` hides then recovers/falls back cleanly; `device_lost` falls back to DX12 Overlap (with `overlap_recovery.retries_used == 0`); `present_fail:4` escalates cleanly after 3 bounded rebuilds.

### Test 5 — Borderless-Disguised-as-"Fullscreen" Stand-Down Check (~3 min)
Launch a game configured as `"Fullscreen"` that Windows runs as borderless flip-model (e.g. **Clair Obscur** or **KCD 2**), attach HexEn normally, and also Alt-Tab to a real exclusive-fullscreen app (e.g., **RE3**):
```powershell
.\.venv\Scripts\python.exe -m scripts.run_universal_overlay --title "Clair Obscur" --no-prefs --async --session-seconds 30 --session-log results\probes\phase_c\t5_borderless.json
```
- **Pass rule:** HexEn must **not** stand down on a borderless flip-model game; if another unrelated app enters FSE, the panel hides while the target effect stays armed; if the target game itself enters FSE then returns to borderless for `>= 2 s`, enhancement auto-resumes.

### Bonus (Optional, 3 min on AC) — Re-check `--sync-overlap` on AC Power
```powershell
.\.venv\Scripts\python.exe -m scripts.sync_duel --overlap-compare --preset 2x_320_384 --source-interval 2 --seconds 20
.\.venv\Scripts\python.exe -m scripts.sync_duel --overlap-compare --overlap-first --preset 2x_320_384 --source-interval 2 --seconds 20
```
- **Pass rule:** `>= 52.0 fresh/s` median across mirrored rounds with `p95 age <= stock + 2 ms` (already `-12.5 ms` better than stock on battery).

---

## 3. Phase C Live Clair Obscur AC Results (`unlocked, AC`, `2880×1800` HDR)

Executed hands-off against live *Clair Obscur: Expedition 33* (`results/probes/r32_prep_clair_ac/`, `0` occluded frames across all 16 arms):

| Phase C Check | Result (`unlocked, AC`) | Verdict |
|---|---|---|
| **Test 1: DX12 `1x_640` vs `2x_320_384` (ABBA `4×30 s`)** | `1x_640`: **`15.84 fresh/s`** (`15.89/15.78`), `age50/95 58.4/155.7 ms`, `gap95 75.4 ms`, `game 18.39 FPS`, **`SoC 41.86 W`** (`41.55/42.17`).<br>`2x_320_384`: `18.16 fresh/s` (`16.20/20.11`), `age50/95 54.0/117.4 ms`, `gap95 75.0 ms`, `game 19.30 FPS`, `SoC 41.18 W` (`39.33/43.03`). | **`87.2%` fresh/s (`>= 85%` PASS)**, **`+0.68 W` (`<= +1.5 W` PASS)**, `gap95 +0.4 ms`, `age50 +4.4 ms` (R1 `age95` favored `1x_640` `150.7 vs 160.3 ms`; R2 `2x` dipped to `74.5 ms` at `20.4 FPS`). Keep `1x_640` default. |
| **Test 2: DX12 (`--no-framewarp`) vs Vulkan (`205a177` direct WGC, ABBA `4×30 s`)** | DX12: `18.13 FPS`, `15.03 fresh/s`, `age50/95 68.7/175.4 ms`, `gap95 81.3 ms`, `SoC 42.07 W`.<br>Vulkan: `17.80 FPS`, `12.37 fresh/s`, **`age95 165.1 ms (−10.3 ms)`**, `gap95 81.8 ms`, `SoC 42.43 W`, `imports=3`, **`sem_skipped 100%` (`1072/1072`)**, `0` faults. | **Vulkan stable & improved (`+8%` fresh/s, `−25%` pickup vs pre-`205a177`), but DX12 Node-4 Async Compute keeps `Auto` default** (`15.03 vs 12.37 fresh/s` under `16.3 W` UE5 Node-0 saturation). |
| **Test 4: Live Injected Vulkan Faults (`3×20 s`)** | `timeout:1:60` (`2019 ms` stall → `vk_faults=1`), `device_lost:1:60` (`vk_faults=1`), `present_fail:4:60` (`3` bounded rebuilds → `vk_faults=1`). All 3: `rc=0`, **`dx12_retries_used=0`**, clean DX12 fallback + Vulkan recovery (`imports=6..9`, `0` crashes/freezes). | **PASS (3/3)** |
| **Test 5: Borderless FSE Stand-Down (`20 s`)** | Auto DX12 on `2880×1800` borderless Clair Obscur: `15.50 fresh/s`, `0` occluded, `0` false FSE stand-downs, `SoC 37.20 W`. | **PASS** |
| **Bonus: Live `--gpu-antiflicker` DX12 (`20 s`)** | `19.14 FPS` shown & game, **`16.75 fresh/s`**, `age50/95 55.2/131.5 ms`, `gap95 76.3 ms`, `SoC 42.20 W`, `0` faults. | **PASS** |
| **Still awaiting a 60 FPS game (Skyrim/KCD 2)** | **Test 3** (60 FPS Sync Hot half-rate `2 W` watt-savings guard — Clair Obscur runs ~18 FPS, below the `>= 49 FPS` Sync Hot halving trigger). | Pending 60 FPS game |

---

## 4. Vulkan Memory Coherency Hardening & Native DX12–Hexagon Zero-Copy Audit (`unlocked, AC`)

Executed on Adreno X2-90 (`32.0.187.1`, Vulkan `1.4.351`) + Hexagon V81 (`30.0.230.10000`, QAIRT `2.53.0.261127`), preserving `Auto` -> DX12 Overlap:

| Audit Item | Commit | Verified Result (`unlocked, AC`) | Verdict |
|---|---|---|---|
| **A1–A3. Vulkan External-Host Coherency & True Self-Check** | `08a6757` | Fixed `VUID-VkMappedMemoryRange-memory-00684` by explicitly calling `vkMapMemory` on imported ION buffers (strictly requiring `HOST_VISIBLE` `mt=4` `DEV_LOCAL\|HOST_VIS\|HOST_COH`, verifying `mapped == hostPtr`, guarding flush/invalidate by `vkMapped && !hostCoherent`), preferring coherent+cached `mt=6` for UMA staging buffers (`vulkan_apex.cpp`, `vk_flow_steps.hpp`), and flushing `ionNoiseBuf`/`ionWeightsBuf`. Upgraded `--verify-vk-selfcheck` (`vk_selfcheck.hpp`) to run live FastRPC Heap 25 ION allocation + QNN register + Vulkan import + 2 alternating adversarial HDR frames (`GPU->ION->V81` vs `CPU->V81`: `0` diffs) and emit all 12+ `ion_coherency` fields instead of inferring coherency from extension presence. | **PASS** |
| **A4. 7-Direction Cross-Device Coherency Stress** | `08a6757` | `tests/vk_coherency_stress.cpp`: **0 tensor diffs, 0 canary corruptions** across all 7 paths (`CPU<->GPU`, `CPU<->HTP`, `GPU->HTP`, `HTP->GPU`, `GPU->HTP->GPU`) over **42** wraparound iterations & 3 epochs (mid-stream ring resets, `640×360 -> 960×540` resize/Vk restart, full HTP context restart; non-coherent buffer type reported `UNAVAILABLE` on Adreno `32.0.187.1`). Re-ran `vulkan_apex_ion_bench`: `0 / 12,091,392` input diffs, `0 / 1,511,424` HTP output diffs (`g_320` `0.111 ms`, `g_384` `0.154 ms`, `g_640` `0.525 ms`). | **PASS** |
| **B1–B3. Native DX12 -> QNN_MEM_TYPE_DX12 Matrix** | `bbe40ca` | `tests/dx12_qnn_mem_probe.cpp`: `QnnGpu.dll` (`3.17.0`) accepted **10/10** valid D3D12 heap/resource types (`0x0 QNN_SUCCESS`) using `ID3D12Resource*`, proving the handle contract. `QnnHtp.dll` (`5.53.0`, V81) rejected **12/12** cases (10 heap types + 2 1D shapes/dtypes) with `0x1f41`, logging internally **`Unsupported Platform Mem Type 4 on arch 81`**. | **DEFINITIVELY UNSUPPORTED ON HTP** |
| **B4. Reverse Ownership (`OpenExistingHeapFromAddress`)** | `bbe40ca` | `ID3D12Device3::OpenExistingHeapFromAddress(FastRPC_ION_heap25)` returned `S_OK (0x00000000)` at runtime, confirming UMA backing, but is **disqualified for production** because Microsoft explicitly restricts it to diagnostic/PIX tools. | **DO NOT SHIP (DIAGNOSTIC-ONLY)** |
