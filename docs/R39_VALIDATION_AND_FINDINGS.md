# HexEn r39 · Slingshot — Validation Report, Separable Proxy Audit & Two-Game Live Findings

- **Branch:** `r39-offline` (base: `origin/main` `21fa631`, tag `portable-20261231-r38`)
- **Final Native Commit:** `9507af9` (10 atomic commits ahead of `21fa631`, `dirty=False`)
- **Hardware & OS:** Snapdragon X2 Elite Extreme (`X2E-94-100`, Oryon Gen 3 ARM64), Adreno X2-90 (`32.0.187.1`, Vulkan `1.4.351`), Hexagon V81 (`30.0.230.10000`, QAIRT `2.53.0.261127`), Windows 11 ARM64, `2880×1800` 120 Hz HDR, unlocked on AC, PresentMon display confirmation active.
- **Sanitized committed benchmark artifacts (`0` personal paths, `0` window titles, `0` raw clips):**
  - [docs/benchmarks/r39_kcd2_summary.json](benchmarks/r39_kcd2_summary.json) (`112/112` live AC arms `VALID`, `0` faults across 3 sessions on `87a61b2` & `911b12f`)
  - [docs/benchmarks/r39_clair_summary.json](benchmarks/r39_clair_summary.json) (`54/54` live AC arms `VALID`, `0` faults, `0` backoffs on final native commit `9507af9`, plus explicitly separated synthetic 120 Hz HDR AC probes on `2404ebc` & `69809eb`)
- **Shipping r39 defaults (every promoted default keeps a clean opt-out):**
  - `Auto → DX12 Overlap`, `1x_640` preset
  - **NEW default ON:** `--flow-step-guided` (`--no-flow-step-guided` opt-out) — 4-step GPU chaining + `±1` step-guided micro-refinement on both Vulkan & DX12
  - **NEW default `6 ms`:** `--vk-dx12-async-wait 6` (`--vk-dx12-async-wait <0..40>` override) — paired with the exact 2-pass separable DX12 compute proxy (`911b12f`)
  - **NEW default ON:** `--async-1x-foveate` (`--no-async-1x-foveate` opt-out; **Foveated NR itself remains OFF by default**) — unlocks `1×` foveation (`Step` `640→512` and `640+`) in Async mode and in the `Insert → Quality → Foveation` HUD
  - **NEW UI control:** Live **Direct Drive GPU motion** toggle in Dashboard `Motion` & Classic `Tools`, persisted in `prefs.json` (`"direct_drive"`, default ON)
  - **Kept OFF / Dropped:** `--vk-present-mode fifo_wait1` **DROPPED** (kept `fifo_wait2`)

---

## 1. Atomic Commit Map (`r39-offline`, base `21fa631`)

| Track | Commit | Summary |
|---|---|---|
| Track 1 | `2a32eae` | 2.2× faster bit-exact SM 5.0 DX12 short-step shader (`native/dx12_flow_steps.hpp`, `493,200/493,200` bit-exact). |
| Track 2 | `94f98a9` | 4-step GPU catch-up chaining + `--flow-step-guided` across Vulkan (`vk_apex_flow.comp`, `vulkan_apex.cpp`) & DX12 (`hybrid_shader.hpp`, `dx12_hybrid.hpp`). |
| Track 2 Fix | `87a61b2` | Bound all 4 step SSBOs (`bindings 4..7`) in `tests/vk_flow_catchup_bench.cpp`. |
| Track 3 | `daeb4fb` | Opt-in single-pass `1×` Async foveation (`--async-1x-foveate`: `1x_640 → 1x_512` & `640+`). |
| Track 3 Fix 1 | `885760f` | Wired `allow_async_1x_fov` into the second `engine.set_foveation()` call site in `universal_hexagon_overlay.cpp`. |
| Track 3 Fix 2 | `69809eb` | Used `dispatched_preset` for Async `cur_preset` so `1×` foveated `out_gidx` matches the dispatched grid. |
| Track 4 | `2404ebc` | Added live **Direct Drive GPU motion** toggle to Dashboard `Motion` & Classic `Tools`, live setters on `Dx12Hybrid` & `VulkanApex`, `"direct_drive"` persistence, and `tests/panel_layout.cpp` coverage. |
| Separable Proxy | `911b12f` | Replaced 2D `sampleBoxExact` in `native/vk_dx12_input_producer.hpp` with exact 2-pass separable box integral (`csProxySepY [64,1,1]` → `csProxySepX [8,8,1]`). |
| Promo 1 | `094988e` | Promoted `--flow-step-guided` ON (`--no-flow-step-guided`) and `--vk-dx12-async-wait` `4 → 6 ms` across Vulkan, DX12, overlay, and `tests/vk_dx12_async_late_check.cpp`. |
| Promo 2 | `9507af9` | **Final native commit:** Enabled `--async-1x-foveate` default ON (`--no-async-1x-foveate`; Foveated NR stays OFF), unlocked `1×` Foveation UI in Async (`pipeline_panel.hpp`, `unified_overlay_panel.hpp`), and added Async `1×` UI regression test to `tests/panel_layout.cpp`. |

---

## 2. Isolated Adreno X2-90 Microbenchmarks (Strictly Separated from Live Games)

1. **SM 5.0 DX12 Short-Step Shader (`2a32eae`, `tests/dx12_inline_step_check.cpp`):**
   - `493,200 / 493,200` tiles (`100.000%` bit-exact, `maxDxErr = 0`, `maxDyErr = 0`) against `CpuShortStepMatcher`, including odd `320×180` dimensions (`2,760/2,760`).
   - Adreno X2-90 GPU speedup: **`2.15–2.25×` faster** (`0.137 ms` median across 11 motion cases).
   - 4-step `dx = +32` catch-up parity: `874/920` tiles recovered on both unguided (`flow_p50 = 0.089 ms`) and `--flow-step-guided` (`flow_p50 = 0.026 ms`, **`3.4×` faster flow pass**).
2. **2-Pass Exact Separable DX12 Input Producer (`911b12f`, `2880×1800` RGBA16F):**
   - **Foveated `512×288` (`1x_640 → 1x_512`):** `1.549 → 0.340 ms` p50 (**`4.56×` faster**), `4.383 → 2.570 ms` p95.
   - **Uniform `640×360`:** `0.815 → 0.351 ms` p50 (**`2.32×` faster**).
   - **Numerical fidelity:** **`0.00018` RMS / `0.00049` max diff** (`<= 1` FP16 ULP) vs exact 2D reference; `--verify-vk-sync` PASS, `--verify-vk-selfcheck` PASS, alternating-frame flicker `0.000000`.

---

## 3. Synthetic 120 Hz HDR AC Probes (Strictly Separated from Live Games)

- **Track 5 Glass-to-Glass Floor (`r39_track5_synth_ac`, `2404ebc`):**
  - At light load (`2880×1800` HDR 120 Hz synthetic window), `fifo_wait2` base-frame Present-to-Display (`PtD` p50/p95) is already `17.04 / 18.64 ms` at 60 FPS and `18.16 / 24.62 ms` at 30 FPS — sitting on the Windows DWM scanout floor (`fifo_wait1` shaved only `0.0–0.2 ms`).
- **Track 3 Effect Glass-to-Glass (`r39_track3_fov1x_confirm`, `69809eb`):**
  - Enabling `--foveate step --async-1x-foveate` (`1x_640 → 1x_512`) dropped real Hexagon V81 `QNN50` `21.0 → 13.7 ms`, display-confirmed effect age `cAge50/95` **`69.4/71.7 → 38.2/54.9 ms` (`−31.3 / −16.7 ms`)**, and whole-SoC power **`−4.0 W`**.

---

## 4. Live AC Game Validation — *Kingdom Come: Deliverance II* (CryEngine, `112/112 VALID`)

### 4.1 Phase 1 — `--flow-step-guided` (`87a61b2`, `var_speed`, Scorer ON, 6×30 s mirrored)
| Group | Game FPS | Disp FPS | Fresh/s | Age95 | cAge95 | Gap95 | Flow50 (ms) | BadMov% | BadAll% | BadStl% | SoC W | J/disp | Verdict vs r38 |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| `p1_dx12_r38` | 44.28 | 43.51 | 33.83 | 75.2 | 120.5 | 40.8 | 0.086 | 22.99 | 15.94 | 0.440 | 52.9 | 1.219 | Baseline |
| **`p1_dx12_guided`** | **44.39** | **43.90** | **34.12** | **75.1** | **116.7** | **39.9** | **0.042** | **10.48** | **7.33** | 0.485 | 52.9 | **1.209** | **`PRIMARY GATE: PASS (7/7)`** (`BadMov −12.61 pp`, `BadStl +0.045 pp`) |
| `p1_vk_r38` | 41.73 | 42.01 | 30.83 | 121.6 | 174.6 | 43.7 | 0.158 | 27.97 | 19.16 | 0.410 | 51.9 | 1.230 | Baseline |
| **`p1_vk_guided`** | **42.10** | 41.85 | **31.26** | **110.4** | **164.9** | **43.6** | **0.099** | **13.22** | **9.00** | 0.420 | 51.8 | 1.237 | **`BadMov −14.09 pp`, `Flow50 −37%`** (`BadStl` flat; `Age95`/`cAge95` `INCONCLUSIVE` pre-separable fix) |

*Note on guided fallback semantics: both `vk_apex_flow.comp` and DX12 `csFlowCatchup` fall back to the `±4` search ONLY when no valid step chain exists (`!stepOk`); when a valid step chain exists and fails the guided `±1` accept test, the shader writes zero motion `(0,0)` (no `±4` fallback after a rejected guided match).*

### 4.2 Phase 2A/2B & Phase 3 (`87a61b2`, `1x_640`, 6×30 s `orbit` & 4×25 s `var_speed`)
- **DX12 Overlap `1×` Foveation (`p2a_dx12_fov_step` vs `p2a_dx12_uni`) — `PRIMARY GATE: PASS (7/7, 5 IMPROVED)`:** `QNN 22.1 → 14.5 ms`, `Age95 74.7 → 62.2 ms`, `cAge95 121.7 → 108.3 ms (−13.5 ms)`, `DispFPS 43.62 → 44.42 (+0.84)`, `GameFPS 44.50 → 44.85`, `SoC 53.87 → 50.72 W (−3.16 W)`, `J/disp 1.238 → 1.137`.
- **Vulkan `640+` (`p2a_vk_fov_s640` vs `p2a_vk_uni`):** Flat FPS (`42.32 → 42.37`), `Age95 89.2 → 80.0 ms`, `cAge95 141.9 → 137.6 ms`, `SoC −0.72 W` (`Age95`/`cAge95` `INCONCLUSIVE` pre-separable).
- **Phase 2B Combined Motion (`p2b_vk_fov_guid_mme` vs `p2b_vk_uni_mme`, `var_speed`):** `GameFPS 41.75 → 45.00`, `DispFPS 42.02 → 45.12`, `Flow50 0.158 → 0.036 ms`, `BadMov 25.58% → 13.12%`, `BadAll 17.33% → 9.39%`, `SoC 52.41 → 49.70 W`, `J/disp 1.238 → 1.099`.
- **Phase 3 `fifo_wait1` vs `fifo_wait2` — `DEFINITIVE FAIL / DROPPED`:** Shaved `PtD95 −6.3 ms` (`76.2 → 70.2 ms`) at massive pipeline starvation (`DispFPS 41.38 → 33.55 [−7.92]`, `Fresh/s 32.08 → 25.21 [−6.74]`, `Gap95 42.58 → 67.35 ms [+24.8 ms]`, `J/disp 1.275 → 1.541 [+21%]`). Kept `fifo_wait2`.

### 4.3 Separable Proxy & Wait-Ms Resolution (`911b12f`, `18/18` + `16/16` VALID, `orbit`)
- **Separable fix on Uniform `1x_640` (`r39_kcd2_sep_verify`):** Dropped DX12 backoffs `1/6 → 0/6`, raised active DX12 share `84.8% → 99.2%`, cut `dxGpu50` `2.73 → 2.35 ms`, and slashed `Age95` **`89.2 → 76.0 ms` (`−13.2 ms`)** and `cAge95` `141.9 → 134.2 ms`.
- **Wait-Ms Probe (`r39_kcd2_wait_probe`, 4 mirrored 30 s blocks, `orbit`):**
  - `w6_uni` vs `w4_uni`: `late%` **`15.9% → 0.1%` (`−15.46 pp [−17.93, −12.99]` IMPROVED)**, backoffs **`4/4 → 0/4`**, active share **`84.6% → 99.4%`**, `GameFPS` flat (`43.3 → 43.2`, `−0.13 [−0.53, +0.28]`). Point medians improved on `Age95` (`83.8 → 75.6 ms`, paired `−13.66 [−35.86, +8.54]`) and `cAge95` (`137.5 → 132.1 ms`, paired `−11.05 [−31.21, +9.11]`), but both age CIs cross zero and are **`INCONCLUSIVE`** at `n=4` (only the late-draw/backoff fix is statistically proven).
  - **`w6_fov_guid` vs `w6_uni` — `PRIMARY GATE: PASS — 7/7 PRIMARY METRICS STRICTLY IMPROVED`:** `GameFPS 43.2 → 45.5 (+2.25)`, `DispFPS 43.1 → 45.5 (+2.44)`, `Fresh/s 33.1 → 37.0/s (+3.75/s)`, `Age50/95 55.1/75.6 → 44.0/57.9 ms (−11.2 / −17.9 ms)`, `cAge50/95 79.9/132.1 → 63.6/117.7 ms (−16.3 / −14.6 ms)`, `Gap95 41.1 → 38.5 ms (−2.70 ms)`, `SoC 53.4 → 50.3 W (−3.09 W)`, `J/disp 1.24 → 1.10 (−11.3%)`, `late% 0.1%`, `bo=0/4`. (Note: `w6_fov_guid` is foveated `1x_512` and must not be compared cross-session against `p1`/`p2a` uniform DX12 Overlap.)

---

## 5. Live AC Game Validation — *Clair Obscur: Expedition 33* (UE5, `54/54 VALID` on `9507af9`)

### 5.1 Phase 1 — Motion Gate (`var_speed`, Scorer ON, 6×30 s mirrored)
| Group | Game FPS | Disp FPS | Fresh/s | Age95 | cAge95 | Gap95 | Flow50 | BadMov% | BadAll% | BadStl% | late% | SoC W | J/disp |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| `co_vk_r38` (`--no-flow-step-guided`, `wait=4`) | 26.1 | 26.6 | 24.1 | 75.9 | 155.0 | 62.0 | 0.155 | 31.38 | 19.08 | 0.12 | 0.5 | 48.6 | 1.830 |
| **`co_vk_r39` (shipped r39 — 7/7 PASS)** | **26.3** | **26.8** | **24.7** | **71.9** | **144.0** | **56.5** | **0.105** | **17.06** | **10.75** | 0.42 | **0.3** | 48.6 | **1.815** |
| `co_dx12_r38` (`--no-flow-step-guided`) | 25.4 | 26.7 | 22.8 | 75.2 | 129.8 | 48.5 | 0.083 | 29.63 | 18.71 | 0.12 | n/a | 49.0 | 1.836 |
| **`co_dx12_r39` (shipped r39)** | **25.5** | 26.7 | 22.7 | 75.5 | 129.7 | 48.6 | **0.045** | **15.31** | **9.89** | 0.40 | n/a | 48.9 | **1.831** |

- **Vulkan r39 vs r38 (`PRIMARY GATE: PASS`):** `BadMov −14.22 pp [−14.76, −13.68]` (IMPROVED), `BadAll −8.33 pp [−8.95, −7.71]` (IMPROVED), `Gap95 −5.66 ms [−9.22, −2.10]` (IMPROVED), `GameFPS +0.16` (IMPROVED), `DispFPS +0.16` (IMPROVED), `real_ptd_p95 −7.81 ms` (IMPROVED). Disclosed trade-offs: still-tile bad rate ticked up **`0.115% → 0.425%` (`+0.31 pp`)** under r39's guided accept rule (addressed in r40 Steps 2 & 3), and `dx12_wait_max_ms` rose `+2.13 ms` (`4.87 → 6.98 ms`) as the direct mechanical result of raising the wait cap `4 → 6 ms` (`dx12_wait_p95` dropped `2.07 → 2.02 ms`).
- **DX12 r39 vs r38 (`0` speed/delay regressions):** `BadMov −14.26 pp [−15.07, −13.45]` (IMPROVED), `BadAll −8.94 pp [−9.52, −8.36]` (IMPROVED), `GameFPS +0.08` (IMPROVED). Disclosed trade-off: still-tile bad rate ticked up **`0.115% → 0.400%` (`+0.285 pp`)** (addressed in r40 Step 2). Primary gate marked `INCONCLUSIVE` strictly on `Age95` (`[-4.14, +10.34]`) and `cAge95` (`[-6.30, +14.24]`) from a single block-4 NPU pickup spike (`co_dx12_r39_b4`, `pick95 = 29.8 ms`); medians were flat (`75.2 → 75.5` / `129.8 → 129.7 ms`).

### 5.2 Phase 2 — Speed / Latency / Power + Default-ON `1×` Async Foveation (`orbit`, Scorer OFF, 6×30 s)
| Group | Fov Grid | Game FPS | Disp FPS | Fresh/s | QNN | Age50 | Age95 | cAge95 | Gap95 | Pick50 | late% | SoC W | J/disp |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| `co_vk_r38_uni` | uniform | 25.1 | 25.8 | 23.6 | 22.1 | 44.1 | 73.4 | 149.2 | 57.8 | 1.8 | 0.4 | 47.7 | 1.848 |
| `co_vk_r39_uni` | uniform | 25.2 | 25.9 | 23.9 | 22.1 | 43.9 | 62.9 | 136.9 | 49.5 | 1.8 | **0.1** | 47.8 | 1.853 |
| **`co_vk_r39_fov`** | **`1x_512`** | **25.6** | **26.2** | **24.5** | **14.5** | **42.1** | **51.7** | **131.9** | **49.1** | **1.7** | **0.0** | **46.3** | **1.772** |
| `co_dx12_r39_uni` | uniform | 24.4 | 26.0 | 23.2 | 22.1 | 42.0 | 70.8 | 124.8 | 47.0 | 2.9 | n/a | 48.1 | 1.849 |
| **`co_dx12_r39_fov`** | **`1x_512`** | 24.4 | 26.0 | **23.9** | **14.5** | **40.8** | **50.3** | **123.8** | **46.7** | **2.6** | n/a | **46.6** | **1.789** |

- **Disclosures (`REGRESSED` / `INCONCLUSIVE`):**
  - `co_dx12_r39_fov` vs `co_dx12_r39_uni`: **`PRIMARY GATE: PASS (7/7)`**; secondary `pace_wait_p95` ticked `+1.23 ms` (`40.1 → 41.4 ms`) because faster NPU turnaround reaches DX12's admission wait sooner.
  - `co_vk_r39_fov` vs `co_vk_r39_uni`: **6/7 primary metrics strictly `IMPROVED`** (`0` primary regressions); `Gap95` (`49.5 → 49.1 ms`, CI `[-8.94, +5.39]`) was `INCONCLUSIVE` due to 1-block wait variance, and secondary `gpu_w` ticked `+0.09 W` from higher FPS (`SoC` dropped `−1.59 W`).
  - `co_vk_r39_uni` vs `co_vk_r38_uni`: `late%` **IMPROVED** (`0.40% → 0.13%`), `pace_wait_p95` dropped `15.7 → 0.01 ms`, `cAge95` NO MEANINGFUL LOSS (`−12.4 ms`), `Age95`/`Gap95` `INCONCLUSIVE` on 1 block-1 outlier (`0` primary regressions); secondary `dx12_wait_max_ms` rose `+1.24 ms` per the `6 ms` cap.
  - `co_vk_r39` vs `co_dx12_r39`: Vulkan leads on `GameFPS` (`+0.76` / `+1.13`), `Fresh/s` (`+0.79` / `+0.58`), `DispFPS` (foveated `+0.13`), `dropped%`, `GPU W`, `J/disp` (foveated `1.77 vs 1.79`), and `pickup p50` (`1.68–1.78 vs 2.60–2.92 ms`); DX12 Overlap retains lower `cAge95` (`124–125 vs 132–137 ms`), `real_ptd_p95` (`79 vs 84 ms`), `Gap99` (`56–60 vs 71–72 ms`), and `long_gap_share` (`0.9–1.2% vs 3.4–3.5%`). Therefore **`Auto → DX12 Overlap`** remains the conservative Windows default.
