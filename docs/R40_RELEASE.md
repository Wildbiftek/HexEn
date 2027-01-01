# HexEn r40 · Contact Patch

[Download r40 for Windows ARM64](https://github.com/Wildbiftek/HexEn/releases/tag/portable-20261231-r40) · [Keep r39 handy](https://github.com/Wildbiftek/HexEn/releases/tag/portable-20261231-r39)

```text
  // HEXEN R40 · CONTACT PATCH           [200/200 LIVE AC ARMS VALID | 0 FAULTS | 0 BACKOFFS]
  ────────────────────────────────────────────────────────────────────────────────────────────
   8x8 FLOW FIELD [UE5  ] ████████████  VK 14.5% (-18.5pt) | DX12 11.6% | STILL 0.10% | 0.11ms
   8x8 FLOW FIELD [KCD2 ] ████████████  VK  7.7% (-13.0pt) | DX12  8.4% | STILL 0.28% | 7/7*
   ADRENO SPIR-V  [X2-90] ████████████  24,720/24,720 EXACT (100%) | 0.102ms FULL PAN (<=0.16)
   STAGE SPLIT    [4a   ] ████████████  CAPTURE -> SUBMIT -> GPU START -> GPU END -> ON SCREEN
   IDLE-GPU GATE  [FULL ] ████████████  797/797 REPO TESTS | 8/8 HW SUITES | 4/4 VERIFY PASS
  ────────────────────────────────────────────────────────────────────────────────────────────
   Auto -> DX12 Overlap (8x8 flow ON) | Vulkan: 8x8 flow ON + separable proxy + 6ms + fifo_wait2
   1x Async Foveation tested on matched 2880x1800 crops (38.7-40.0 dB center) | Foveated NR OFF
```

**r39 brought the boost. r40 puts four times as many tires on the tarmac — packing a dense `8×8` still-safe optical flow field into both Vulkan and DX12 so HexEn grips through variable-speed corners while keeping stationary HUD text locked down.**

In **r39 · Slingshot**, 4-step guided flow halved moving-tile error across CryEngine and UE5, yet two weak spots stayed on the telemetry sheet: `16×16` flow tiles were twice as coarse as the `8×8` measured short steps feeding them, and the looser guided accept check let stationary *Clair Obscur* text/background drift `0.115% → 0.425%`. In **r40 · Contact Patch**, we audited **200 live AC arms (`200/200 VALID`, `0` faults, `0` backoffs)** across *Clair Obscur: Expedition 33* (UE5) and *Kingdom Come: Deliverance II* (CryEngine), plus 6-clip aligned & offset offline replays, QPC-joined per-frame stage forensics, matched `2880×1800` foveation crop audits, and **797/797** idle-GPU tests — shipping a sharper, steadier motion layer on **both** Vulkan 1.4 Apex and DX12 Overlap (while honestly rejecting four pacing/wait experiments that didn't earn default status):

1. **Dense `8×8` Still-Safe Step-Guided Flow Field on Both Vulkan & DX12 (`--vk-flow-8x8` & `--dx12-flow-8x8`, Default ON — `569ed34`, `b4ec5f9`, `39ffa75`):**
   - **Four times the vector density, zero extra GPU submissions — and honest claims:** Doubling resolution on both axes (`16×16 → 8×8`, `3 px` sample spacing, 1:1 with the `8×8` measured step grid) doesn't magically give "4× accuracy," but it gives the reconstruct shader four times as many independent motion vectors along moving silhouettes and thin edges, paired with a stricter still-safe accept gate (`stepDelta == (0,0)` & 4-subtile zero veto + `0.77×initial` / `0.020` margin) and an unclipped short-chain guard so truncated histories after resets never masquerade as full chains.
   - **Bit-exact silicon parity & sub-budget GPU speed (`tests/vk_flow_catchup_bench.cpp`):** **`24,720 / 24,720` (`100.00%`)** bit-exact match between `tests/flow_shader_cpu_ref.hpp` and Adreno X2-90 SPIR-V (`vkApexFlowCatchup8x8`), running in **`0.078 ms`** (object pan) / **`0.102 ms`** (full-screen pan) at `640×360` — **35–51% faster** than r38's `0.158 ms` unguided shader!
   - **Six-clip offline replay (`orbit`, `sweep`, `var_speed` × 2 games, verified on BOTH aligned and offset scoring grids so grid matching cannot flatter `8×8`):**
     - *KCD II* aligned **`23.72 / 27.27 / 1.280%` (r38) → `9.55 / 10.88 / 1.200%` (r39) → `7.87 / 8.99 / 0.795%` (r40 `8×8`)**; offset **`19.75 / 22.64 / 1.016% → 8.29 / 9.42 / 0.986% → 6.78 / 7.73 / 0.609%`**.
     - *Clair Obscur* aligned **`28.93 / 34.23 / 0.193%` (r38) → `14.96 / 17.61 / 0.581%` (r39) → `12.34 / 14.57 / 0.231%` (r40 `8×8`)**; offset **`27.02 / 31.91 / 0.071% → 13.11 / 15.42 / 0.360% → 10.40 / 12.27 / 0.110%`**.
   - **Frozen `39ffa75` live AC Motion Quality Gate (`var_speed`, Scorer ON `--eval-motion-match 4`, `4×30 s` mirrored):**
     - **Vulkan `8×8` vs r38 (`16×16` unguided):** *Clair Obscur* slashes moving error **`32.88% → 14.54%` (`−18.53 pp` IMPROVED)**, overall **`21.79% → 9.57%` (`−12.35 pp`)**, and restores still tiles cleanly to **`0.10% → 0.10%` (`−0.00 pp [−0.04, +0.04]` NO MEANINGFUL LOSS)** at `flow50 = 0.113 ms`; *KCD II* slashes moving error **`20.75% → 7.66%` (`−12.98 pp` IMPROVED)**, overall **`13.89% → 5.22%` (`−8.62 pp`)**, still **`0.35% → 0.28%` (`−0.07 pp` NO MEANINGFUL LOSS)**, and gave-up **`0.98% → 0.87%`** at `flow50 = 0.102 ms` (**`0` regressions**).
     - **Isolated `8×8` vs `16×16` (`1b9a90b`, `4674d74`, `39ffa75`):** Vulkan `8×8` beats still-safe `16×16` on moving *and* still tiles in both games (*Clair*: `Mov 20.93% → 17.91%`, `Stl 0.190% → 0.085%`; *KCD II*: `Mov 9.75% → 7.58%`, `Stl 0.360% → 0.280%`). **DX12 `8×8` vs `16×16` (`39ffa75`)** passes **`PRIMARY GATE: PASS (7/7 + 4/4 picture, 0 regressions)`** in *KCD II* (`All 7.21% → 5.92%`, `Mov 10.14% → 8.39%`, `Stl 0.45% → 0.34%`, `GU 1.08% → 0.86%`, `recon50 1.581 → 1.575 ms`), and strictly improves `Stl` (`0.18% → 0.11%`) and `GU` (`0.30% → 0.13%`) in *Clair Obscur* (`Mov 16.07% → 11.56%`; block-4 OS stutter widened `All` to `INCONCLUSIVE`).
   - Opt-out anytime via **`--no-vk-flow-8x8`** / **`--no-dx12-flow-8x8`** (or `--no-flow-step-guided`).

2. **Per-Frame `capture → submit → GPU → on screen` Forensics (`4674d74`) & Honest Step 4b / Step 5 Rejections (`d8232c3`, `8d2a685`, `9fd275f`):**
   - Built 1:1 QPC-joined per-frame stage timing across both Vulkan and DX12 (`--dx12-draw-timers`), plus `effective_queue_depth` and `pace_wait_placement` telemetry (`18/18` unit tests PASS).
   - **Finding (corrected in r42 Step 1):** In *Clair Obscur* (`4674d74`), median `submit → GPU start` was `+12.8 ms` longer on Vulkan (`28.2` vs `15.4 ms`, later absorbed by r41 Late Apex), while r42 per-frame mean forensics + a 0-shader clear+present probe proved that Vulkan's persistent post-draw deficit against DX12 (`+3.4–3.9 ms` *Clair*, `+8.3–9.1 ms` *KCD II*) sits **after `drawDoneSem` (`0.08–0.15 ms`), inside Qualcomm's `vkQueuePresentKHR` WSI graphics-queue work (Hypothesis B)**, not in hidden draw work or `acquireSem` waiting (`0.00 ms`). In *KCD II* (`39ffa75`, where `pace=auto(on)` engages), Vulkan cuts `submit → GPU start` in half (`5.05` vs `10.18 ms`) and beats DX12 Overlap in `1×` Foveated on confirmed `DispFPS` (`50.85` vs `48.15`, `+2.54`), `Fresh/s` (`36.19` vs `33.55`), `Age95` (`61.5` vs `70.0 ms`), `Gap95` (`36.4` vs `41.2 ms`), and `J/disp` (`0.975` vs `1.028`).
   - **Rejected as defaults (kept opt-in for future driver/Android tests):** All 4 Step 4b pacing candidates (`fifo_wait1`, `--vk-draw-pace fence`, `late_depth1`, `both`) starved ~24 FPS UE5 (`fresh/s −0.86 to −4.07`, `gap95 +10.1 to +28.7 ms`, `cAge95 +6.1 to +20.5 ms`) → **kept `fifo_wait2` + `--vk-draw-pace off`**. Step 5 `--vk-dx12-async-wait auto` flapped before damping (`−0.78 FPS` *KCD II*) and still gave `0.65%` late draws (`> 0.5%` bar) + `+1.67 ms` `gap99` in *Clair Obscur* after damping (`max 6 ms`) vs fixed `6 ms` (`0.07%` late) → **kept fixed `--vk-dx12-async-wait 6`**.

3. **Same-Frame `1×` Foveation Picture Audit, Pure Vulkan Baseline & Full Idle-GPU Gate (`994e2ae`, `230f8f2`):**
   - **Step 6 (`1×` Foveation picture check, *KCD II* `2880×1800`):** Protected `60%×60%` center stays **`38.74–39.96 dB`** (`sharpness ratio 0.998–1.001`), transition ring `39.39–39.46 dB` (no visible seam), moving outer/HUD edges `36.09–36.64 dB`. **Foveated NR remains OFF by default** (opt-in via HUD or `--foveate step`).
   - **Step 7 (Pure Vulkan `--vk-dx12-input off`):** Confirmed across both games (uniform & `1×` foveated) that Adreno Node-0 graphics queue wait adds `+12.4 to +19.8 ms` to `pick50` (`+39 to +61 ms` `age95`, `+35 to +50 ms` `cAge95`), confirming Windows `--vk-dx12-input auto` stays default ON (X1 included). *(Honest gap: the lowered-render-res KCD II session ran at `48–52 FPS` with `20.9–21.6 W` GPU — still GPU-bound — so an un-saturated `60+ FPS` light-load real game remains untested live; idle `24/60/120 FPS` is verified in `vk_draw_timing_check`.)*
   - **Step 0a / Step 8 test stabilization (`994e2ae`):** Fixed an Adreno cold-clock DVFS / unthrottled `hold=0` cadence artifact and a Case 2 loop-scope capture race strictly inside `tests/vk_dx12_async_late_check.cpp` (zero native/shader changes), verifying **797/797** repo tests (`skipped=17`), **8/8** standalone idle-GPU hardware checks (`3/3` consecutive on `vk_dx12_async_late_check`), **4/4** `--verify-*` parity checks (`0` ION diffs), and **r39 doc corrections** (`1085d7d`).

---

## Frozen `39ffa75` Live AC Scoreboard (`2880×1800` HDR 120 Hz, AC, PresentMon — `80/80 VALID`)

Full per-arm tables, Step 0b native-res *KCD II* diagnostic table (`1b9a90b`, `48/48 VALID`), Step 4a/4b *Clair Obscur* tables (`72/72 VALID`), and every `REGRESSED` / `INCONCLUSIVE` disclosure live in [R40_VALIDATION_AND_FINDINGS.md](R40_VALIDATION_AND_FINDINGS.md) and sanitized committed JSONs ([r40_clair_summary.json](benchmarks/r40_clair_summary.json), [r40_kcd2_summary.json](benchmarks/r40_kcd2_summary.json)).

| Game & Phase (`4×30 s` mirrored, `39ffa75`) | Mode / Grid | Arm | Game FPS | Disp FPS | Fresh/s | Age95 (ms) | cAge95 (ms) | Gap95 (ms) | Pick50 (ms) | Flow50 (ms) | J/disp | `BadAll / BadMov / BadStl` |
|---|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| ***Clair Obscur*** (Uni `orbit`, Scorer OFF) | Async `1x_640` | **`vk_shipped_uni`** | **`23.35`** | `23.99` | **`22.85`** | **`59.0`** | `131.7` | **`51.7`** | **`1.85`** | `0.119` | `1.94` | `n/a` (`98.7%` dx12, `0.0%` late, `0` bo) |
| ***Clair Obscur*** (Uni `orbit`, Scorer OFF) | Async `1x_640` | `dx12_shipped_uni` | `22.64` | `24.21` | `21.37` | `72.8` | **`126.7`** | `53.0` | `3.11` | `n/a` | `1.94` | `n/a` |
| ***Clair Obscur*** (Uni `orbit`, Scorer OFF) | Async `1x_640` | `vk_pure_uni` (`off`) | `23.55` | `24.12` | `17.46` | `121.0` | `182.0` | `51.1` | `21.62` | `0.119` | `1.95` | `n/a` (Pure Vulkan control) |
| ***Clair Obscur*** (`1×` Fov `orbit`, Scorer OFF) | Async `1x_512` | **`vk_shipped_fov`** | **`23.71`** | `24.38` | **`23.46`** | **`55.6`** | `130.0` | **`51.5`** | **`1.77`** | `0.096` | **`1.86`** | `n/a` (`-0.57 W` SoC vs DX12) |
| ***Clair Obscur*** (`1×` Fov `orbit`, Scorer OFF) | Async `1x_512` | `dx12_shipped_fov` | `22.57` | `24.32` | `22.30` | `56.6` | **`124.3`** | `52.9` | `2.62` | `n/a` | `1.88` | `n/a` |
| ***Clair Obscur*** (MME `var_speed`, Scorer ON) | Async `1x_640` | `vk_r38` → **`vk_8x8`** | `24.98 → 24.57` | `25.71 → 25.25` | `24.36 → 23.29` | `60.9 → 78.1*` | `123.9 → 149.1*` | `50.9 → 53.6*` | `1.76 → 1.80` | **`0.158 → 0.113`** | `1.86 → 1.89` | **`21.8→9.6% / 32.9→14.5% / 0.10→0.10%`** |
| ***Clair Obscur*** (MME `var_speed`, Scorer ON) | Async `1x_640` | `dx12_16` → **`dx12_8x8`** | `23.96 → 23.95` | `25.80 → 25.74` | `21.84 → 21.66` | `77.5 → 77.2*` | `122.8 → 123.7*` | `50.1 → 51.9*` | `4.50 → 4.61` | `0.045 → 0.063` | `1.86 → 1.86` | **`10.8→7.7%* / 16.1→11.6% / 0.18→0.11%`** |
| ***KCD II*** (~50 FPS, Uni `orbit`, Scorer OFF) | Async `1x_640` | `vk_shipped_uni` | `48.18` | **`48.34`** | **`33.36`** | **`72.8`** | `124.8` | **`37.9`** | **`11.18`** | `0.106` | `1.07` | `n/a` (`97.9%` dx12, `0.1%` late, `0` bo) |
| ***KCD II*** (~50 FPS, Uni `orbit`, Scorer OFF) | Async `1x_640` | `dx12_shipped_uni` | **`51.35`** | `48.04` | `31.06` | `74.8` | `124.8` | `41.5` | `13.28` | `n/a` | `1.10` | `n/a` |
| ***KCD II*** (~50 FPS, `1×` Fov `orbit`, Scorer OFF) | Async `1x_512` | **`vk_shipped_fov`** | `50.58` | **`50.85`** | **`36.19`** | **`61.5`** | **`115.0`** | **`36.4`** | **`9.61`** | `0.077` | **`0.97`** | `n/a` (beats DX12 on DispFPS/Fresh/Age95/Gap95/J) |
| ***KCD II*** (~50 FPS, `1×` Fov `orbit`, Scorer OFF) | Async `1x_512` | `dx12_shipped_fov` | **`51.61`** | `48.15` | `33.55` | `70.0` | `116.7` | `41.2` | `10.03` | `n/a` | `1.03` | `n/a` |
| ***KCD II*** (~50 FPS, MME `var_speed`, Scorer ON) | Async `1x_640` | `vk_r38` → **`vk_8x8`** | `47.93 → 47.99` | `48.07 → 48.38` | `33.51 → 33.62` | `72.0 → 72.6` | `123.6 → 122.9` | `38.1 → 37.5` | `11.62 → 11.68` | **`0.156 → 0.102`** | `1.04 → 1.04` | **`13.9→5.2% / 20.8→7.7% / 0.35→0.28%`** (`0` reg) |
| ***KCD II*** (~50 FPS, MME `var_speed`, Scorer ON) | Async `1x_640` | `dx12_16` → **`dx12_8x8`** | `51.81 → 51.36` | `48.08 → 48.11` | `31.18 → 31.19` | `76.5 → 77.4` | `124.5 → 125.0` | `42.1 → 40.9` | `12.89 → 12.97` | `0.039 → 0.059` | `1.04 → 1.03` | **`7.2→5.9% / 10.1→8.4% / 0.45→0.34%`** (**7/7 PASS**) |

*\*Clair Obscur Scorer-ON tail columns (`age95`/`cAge95`/`gap95`) and `dx12_8x8` `mme_bad_pct` were `INCONCLUSIVE` at `n=4` due to host readback spikes / a block-4 OS stutter (Scorer-OFF arms remained clean at `age95 59.0 ms`, `gap95 51.7 ms`).*

---

## Verified Build & Test Gate (`39ffa75` + `994e2ae`)

- **Binaries:** Prebuilt MIT ARM64 `HexEn.exe`, `bin/universal_hexagon_overlay.exe`, and `bin/teacher_v35_unified_bench.exe`, plus standalone `HexEn-FrameGen.cmd`.
- **Shipping Defaults (every promoted default keeps a `--no-*` or value CLI opt-out):**
  - `Auto → DX12 Overlap`, `1x_640` preset
  - **NEW Shared Motion (Vulkan + DX12):** `8×8` still-safe step-guided flow field **ON** (`--no-vk-flow-8x8`, `--no-dx12-flow-8x8`, `--no-flow-step-guided`), `--async-1x-foveate` **ON** (Foveated NR itself remains **OFF** by default), live **Direct Drive** UI toggle **ON**.
  - **DX12 Overlap:** `--dx12-flow-8x8` **ON**, `--dx12-early-pickup` **ON**, `--dx12-inline-gpu-step` **ON**, `--dx12-foveate-area` **ON**, `--dx12-discard` **OFF**.
  - **Vulkan 1.4 Apex:** `--vk-flow-8x8` **ON**, `--vk-inline-gpu-step` **ON**, `--vk-dx12-input auto` (separable proxy; `--vk-dx12-input off` for Pure Vulkan / Android / Linux), `--vk-dx12-async-wait 6` (`auto` opt-in), `--vk-pace-before-capture auto`, `--vk-draw-pace off`, `--foveate-area` **ON**, `fifo_wait2`, `--vk-sync-overlap` **OFF**.
- **Tested QAIRT SDK:** `2.53.0.261127` (Hexagon V81 `30.0.230.10000`, Adreno X2-90 `32.0.187.1`, Vulkan `1.4.351`).
- **Checks (idle GPU):** **4/4 `--verify-*` parity self-checks PASS** (`0` ION diffs), **8/8 standalone idle-GPU Adreno/WARP hardware suites PASS** (`3/3` consecutive on `vk_dx12_async_late_check`, `24,720/24,720` `8×8` SPIR-V parity, `39,600/39,600` DX12 short-step parity), **797/797 full repo `unittest` discovery PASS (`skipped=17`, `0` failures)**, and **`scripts/verify_project_health.py` PASS** (zero bundled weights, zero personal paths).
- **Compatibility:** Existing `models/` bundles from r14–r39 drop straight in with **no reconversion required**.
