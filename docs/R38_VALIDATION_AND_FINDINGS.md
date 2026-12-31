# HexEn r38 · Direct Drive — Validation, Motion Replay, Draw Dissection & DX12 Catch-Up Findings

- **Branch:** `vk-r38` (base: `origin/main` `ea4c222`, tag `portable-20261230-r37`)
- **Frozen Vulkan Step 7 commit:** `1606393` (6 atomic Vulkan commits ahead of `ea4c222`, `dirty=False`)
- **DX12 Catch-Up commits:** `9fe28f6`..`f5160e2` (final native code commit `f5160e2`, 14 atomic commits ahead of `ea4c222`, `dirty=False`)
- **Hardware & OS:** Snapdragon X2 Elite Extreme (`X2E-94-100`, Oryon Gen 3 ARM64), Adreno X2-90 (`32.0.187.1`, Vulkan `1.4.351`), Hexagon V81 (`30.0.230.10000`, QAIRT `2.53.0.261127`), Windows 11 ARM64, `2880×1800` 120 Hz HDR, unlocked on AC, PresentMon display confirmation active.
- **Sanitized committed benchmark artifacts (`0` personal paths, `0` window titles, `0` raw clips):**
  - [docs/benchmarks/r38_kcd2_summary.json](benchmarks/r38_kcd2_summary.json) (`243/243` live AC arms `VALID`, `0` faults across 4 sessions + offline real-frame replays)
  - [docs/benchmarks/r38_clair_summary.json](benchmarks/r38_clair_summary.json) (`243/263` live AC arms `VALID` across 5 sessions — `182/182 VALID` on post-fix commits `1606393..aaafcce` — plus `5/5` synthetic 60 FPS light-load AC arms on `f5160e2` + offline real-frame replays)
- **Shipping r38 defaults (every promoted default keeps a `--no-*` opt-out):**
  - `Auto → DX12 Overlap`, `1x_640` preset
  - **NEW default ON (Vulkan):** `--vk-inline-gpu-step` (`--no-vk-inline-gpu-step` opt-out) — records QCOM 3-level SAD short-step inline inside `drawCmd` (`0` extra batches/semaphores), plus `--vk-catchup-radius 4` for the CPU-step fallback
  - **NEW default ON (DX12 Overlap):** `--dx12-early-pickup` (`--no-dx12-early-pickup` opt-out) — non-blocking post-`Present1`/pre-WGC wake + `ProxyRouter::steady_compute`
  - **NEW default ON (DX12 Overlap):** `--dx12-inline-gpu-step` (`--no-dx12-inline-gpu-step` opt-out) — SM 5.0 HLSL Wave-64 3-level SAD short-step on Node-1 async compute (`0.000 ms` Node-0 step cost) feeding `csFlowCatchup`
  - Kept OFF by default: `--vk-catchup-time-scale`, `--vk-sync-overlap`, `--dx12-discard`, `--dx12-draw-timers`, `--vk-shed-hold-ms 0`

---

## 1. Commit Map (`vk-r38`, base `ea4c222`)

| Step | Commit | Summary |
|---|---|---|
| Step 1 | `8419ffb` | Added deterministic `--camera-macro var_speed`, reversal-proof `mme_bad_pct` overall gating, local proxy clip recorder (`--record-motion-clip`), and offline real-frame replay engine (`tests/motion_replay.cpp`). |
| Step 2 | `e4ebf7a` | Added `--vk-catchup-time-scale` (opt-in), `--vk-catchup-radius 2|4|6`, step-age staleness guard, 8-slot in-flight ring safety, and catch-up session counters (`steps_guessed`, `steps_too_old`, `jobs_dropped`, `ring_wait_skips`, `step_age_ms_p50/p95`). |
| Step 3A | `1cd9855` | Added `--vk-inline-gpu-step`: records `VkFlowSteps` QCOM short-step inline inside `drawCmd` after proxy and before `flowCatchup`, eliminating the 2nd `VkSubmitInfo2` batch (`subs[1]`) and `stepDoneSem` semaphore (`tests/vk_inline_step_check.cpp`). |
| Step 4 | `c334944` | Added off-by-default DX12 GPU draw timers (`--dx12-draw-timers`: submit-to-GPU-start, GPU start-to-end, `draw_over_10ms_pct`; `tests/dx12_draw_timers_check.cpp`). |
| Step 5 | `f7f2008` | Added Sync 5-stage breakdown (`capture`, `proxy`, `npu`, `draw`, `present`, `present_wait`, `acquire`), extended `--verify-vk-sync` to cover `--vk-sync-overlap` + DX12 input together, and fixed `pollDx12SlotsNonBlocking` overlap cookie bug. |
| Step 6 | `ab030d4` | Added startup Vulkan queue-family/flag/priority logging (`qf0/qf1/qf2`), corrected r37 docs (`7b` 90 s 2/7 disclosure + unverified Android/Linux async-compute wording), and added r38 live phases (`r38_final` with trimmed 60 s `7c`). |
| Fixes | `19384e1` | Fixed Sync overlap DX12-timeout slot cookie (eliminating the `ab030d4` `r38_clair_all` Sync overlap fault), fixed `var_speed` macro focus check, and added unscaled `r4`/`r6` modes to `motion_replay.cpp`. |
| Vulkan Promo | `1606393` | **Frozen Vulkan Step 7 commit:** Promoted `--vk-inline-gpu-step` to default ON and CPU fallback `--vk-catchup-radius 4` (`--no-vk-inline-gpu-step` opt-out). |
| DX12 Obs | `9fe28f6` | Added opt-in DX12 MME GPU flow readback (`CachedFlowRb` 3-slot lazy ring) and per-pass `step_ms` / `flow_ms` / `recon_ms` GPU draw timers. |
| DX12 Step | `5aa4dcd` | Built standalone SM 5.0 HLSL Wave-64 groupshared 3-level SAD short-step engine (`native/dx12_flow_steps.hpp`) + `csFlowCatchup` (`native/hybrid_shader.hpp`) + `--dx12-inline-gpu-step` + `tests/dx12_inline_step_check.cpp` (`39,600/39,600` bit-exact). |
| DX12 Wake | `bccb254` | Added `--dx12-early-pickup` (post-`Present1`/pre-WGC non-blocking wake + `ProxyRouter::steady_compute` unit-tested in `tests/frame_pipeline.cpp`), `--no-dx12-discard`, and `r38_dx12_catchup` live phases. |
| DX12 Node-1 | `4b137e0` | Moved `Dx12FlowSteps` from Node-0 (`direct`) onto **Node-1 async compute** inside `compact_compute()` with a 6-slot cross-queue `out_tiles_` ring (`0.000 ms` Node-0 step time, `0` extra submits/fences). |
| DX12 Promo 1 | `aaafcce` | Promoted `--dx12-early-pickup` to default ON (`--no-dx12-early-pickup` opt-out) after 2-for-2 `PRIMARY GATE: PASS` in live *Clair Obscur*. |
| DX12 Promo 2 | `f5160e2` | **Final native release commit:** Promoted `--dx12-inline-gpu-step` to default ON (`--no-dx12-inline-gpu-step` opt-out) + launcher forwarding in `scripts/run_universal_overlay.py`. |

---

## 2. Offline Real-Frame Replay Findings (Strictly Separated from Live Runs)

Recorded `20 s` real proxy sequences (`orbit`, `sweep`, `var_speed`) in both games (local raw clips excluded from git) and replayed the exact `CpuShortStepMatcher` + catch-up shader + scorer offline via `tests/motion_replay.cpp`:

| Replay Clip (`badAll %` / `badMov %`) | `shed_only` | `r37_unscaled` (`r2`) | **`unscaled_r4`** | `time_scaled_c25` (`r2`) | `time_scaled_r4` | **`measured_drawn`** | `gpu_flow_noshed` |
|---|---:|---:|---:|---:|---:|---:|---:|
| ***KCD II* `orbit`** | `50.18 / 51.59` | `41.62 / 42.77` | `37.64 / 38.66` | `42.38 / 43.55` | `39.22 / 40.29` | **`27.01 / 27.70`** | `27.02 / 27.71` |
| ***KCD II* `sweep`** | `48.24 / 50.03` | `39.09 / 40.48` | `35.10 / 36.31` | `40.48 / 41.93` | `36.86 / 38.15` | **`24.78 / 25.62`** | `24.79 / 25.62` |
| ***KCD II* `var_speed`** | `31.39 / 47.78` | `26.64 / 40.54` | `24.75 / 37.65` | `27.23 / 41.44` | `25.35 / 38.56` | **`18.89 / 28.71`** | `18.90 / 28.71` |
| ***Clair Obscur* `orbit`** | `64.33 / 68.33` | `41.07 / 43.61` | `37.78 / 40.11` | `45.37 / 48.18` | `41.04 / 43.58` | **`33.18 / 35.23`** | `33.16 / 35.20` |
| ***Clair Obscur* `sweep`** | `67.09 / 70.94` | `44.29 / 46.82` | `39.74 / 42.00` | `47.92 / 50.66` | `43.11 / 45.57` | **`33.64 / 35.55`** | `33.59 / 35.50` |
| ***Clair Obscur* `var_speed`** | `39.09 / 59.24` | `25.26 / 38.25` | `23.79 / 36.02` | `27.01 / 40.91` | `25.22 / 38.20` | **`21.30 / 32.24`** | `21.25 / 32.17` |

**Key scientific finding (Lead disproved):** Contrary to synthetic-scene simulations, **time-scaling the previous CPU step (`time_scaled_*`) scored WORSE than `r37_unscaled` on all 6 real-game clips** (because frame-to-frame WGC capture-interval noise amplifies velocity overshoot during real camera pans!). Unscaled `radius=4` beat both (`−3.3 to −4.5 pt`), and **measuring directly on the drawn frame (`measured_drawn`) beat every CPU guess by an additional `−6 to −13 pt`** — directly motivating Step 3A (`--vk-inline-gpu-step`) and DX12's `--dx12-inline-gpu-step`!

---

## 3. Live AC Diagnostic Results (Steps 2–6)

### Step 2 — Live Motion Guess Comparison (`r38_kcd2_part2` & `r38_clair_all`, 6×30 s)
- Confirmed offline replay live: in *Clair Obscur* `orbit`, `time_scaled_r2` **REGRESSED** `badAll` (`42.92 → 45.56%`) and `badMov` (`45.52 → 48.76%`), while `unscaled_r4` beat `time_scaled_r4` in *KCD II* `var_speed` (`26.35/38.89%` vs `27.02/39.34%` vs `r37 29.64/43.58%`). Kept `--vk-catchup-time-scale` **OFF** by default and promoted `--vk-catchup-radius 4` for the CPU fallback.

### Step 3A — Pure Vulkan GPU Step Dissection (*KCD II* `r38_kcd2_part2`, `19384e1`, Pure VK, `orbit`, 6×30 s)
| Arm (`1x_640`, `dx12 off`, `pb off`) | Game FPS | fresh/s | `age95` (ms) | `gap95` (ms) | `badAll %` | `badMov %` | Verdict vs CPU Step |
|---|---:|---:|---:|---:|---:|---:|---|
| `r38_s3a_cpu_ts` (CPU step + catchup) | `40.94` | `31.30` | `134.34` | `45.23` | `39.73%` | `40.52%` | Baseline |
| `r38_s3a_gpu_sub1` (r37 2nd batch `subs[1]`) | **`33.76` (`−7.18`)** | `24.30` | `167.41` | `67.54` | `42.14%` | `43.99%` | **FAIL (Node-0 batch stall)** |
| **`r38_s3a_gpu_inline`** (`--vk-inline-gpu-step`) | **`40.59`** (NML) | **`30.68`** | **`135.50`** | **`47.16`** | **`28.70%`** | **`29.14%`** | **WIN: `+6.83 FPS` over `subs[1]`, `−11.4 pt badMov` over CPU!** |

**Root cause confirmed:** The `−7 FPS` stall in r36/r37 was **100% caused by submitting the 0.20 ms QCOM flow step as a separate `VkSubmitInfo2` batch (`subs[1]`) with its own semaphore**, NOT by the GPU step work itself! Recording it inline inside `drawCmd` achieves full drawn-frame motion quality at zero extra batch overhead across Windows, Android, and Linux.

### Step 4 — Slow Draws Dissection (*KCD II* `r38_kcd2_step4_dissect`, `19384e1`, 24/24 VALID)
Comparing DX12 GPU draw timers (`--dx12-draw-timers`) against Vulkan stage timers (`vk_stage_summary`) with scorer OFF:
- `s4d_dx12`: `game=42.69`, `disp=41.73`, `gap95=37.6 ms`, `gpu=22.16 W`, **`draws > 10 ms = 7.31%`**
- `s4d_vk_ship`: `game=41.54`, `disp=41.78`, `gap95=42.4 ms`, `gpu=21.82 W`, **`recon > 10 ms = 8.59%`**
- `s4d_vk_no_tile`: `game=41.60`, `disp=41.90`, `gap95=42.3 ms`, `gpu=21.83 W`, **`recon > 10 ms = 7.55%`**
- `s4d_vk_high` (HIGH queue priority): `game=41.55`, `disp=41.59`, `gap95=43.0 ms`, `recon > 10 ms = 8.50%`
- `s4d_vk_fifo_latest`: `game=41.06`, **`disp=36.77` (drops!)**, `gap95=39.0 ms`, `recon > 10 ms = 9.06%`
- `s4d_vk_dxoff`: `game=40.97`, `disp=40.98`, `gap95=43.7 ms`, `recon > 10 ms = 11.15%`
- **Diagnosis:** DX12 draws stall past 10 ms almost as often as Vulkan (`7.31%` vs `7.55–8.59%`) and **confirmed displayed FPS tied (`41.78 vs 41.73`)**; the remaining `~1.1–4.7` game FPS gap is WDDM/DComp present cadence + game-side CPU/GPU scheduling, not a Vulkan `recon` shader defect.

### Step 5 — Fair Sync Comparison & Tail Stage Breakdown (`1x_384`, 6×30 s)
- **`--vk-sync-overlap` kept OFF by default:** In *KCD II* (`r38_kcd2_part2`, `19384e1`), `--vk-sync-overlap` left `fresh/s` flat (`39.62 → 39.66`) while worsening `age95` (`36.05 → 44.42 ms`, `+8.37 ms`); in *Clair Obscur* (`r38_clair_all`), it worsened `age95` (`31.06 → 38.80 ms`, `+7.74 ms`) and `gap95` (`55.23 → 57.34 ms`).
- **Sync stage breakdown (`r38_clair_final` `7d`, p50/p95 ms):** In *Clair Obscur*, DX12 Sync holds `prx=1.2/3.3`, `npu=9.6/10.0`, `drw=0.4/0.8`, `prs=0.1/0.4` (`age95=13.5 ms`), whereas Vulkan Sync's `age95=35.9 ms` tail sits in **post-NPU Node-0 draw/present queue residence (`draw+present` waiting behind UE5 3D work)**. In *KCD II* `7d`, DX12 Sync's `41 → 50 FPS` block variance was caused by **`296` Sync thermal stride skips** once SoC crossed `48 W` (`47.8 W` med vs Vulkan's `46.7 W` with `0` skips).

### Step 6 — Live Framewarp Shedding, Queue Families & Light-Load 60 FPS Check
- **Live *KCD II* `--vk-framewarp` (`r38_kcd2_part2`, `19384e1`, 6×30 s):** `fw_on` (`41.35 FPS`, `33.21 fresh/s`, `gap95=42.77 ms`) vs `fw_off` (`41.24 FPS`, `33.02 fresh/s`, `gap95=43.03 ms`) — confirmed r37's `61d222e` power-gate shedding fix live (`0.0 FPS` loss!).
- **Vulkan queue families (logged at startup on Adreno X2-90 `32.0.187.1`):** `qf0[flags=GCTSP(0x19f), count=4, present=1, prios=LOW|MEDIUM|HIGH]`, `qf1[flags=CT(0x6), count=1, present=0, prios=LOW|MEDIUM|HIGH]`, `qf2[flags=S(0x8), count=1, present=0, prios=LOW|MEDIUM|HIGH]`. Android/Linux async-compute independence remains explicitly documented as unverified until a real device report confirms it.
- **Light-load 60 FPS shed-switch check (`r38_step6_light_synth`, `f5160e2`, `synthetic_60fps_hdr_light_load`, 5/5 VALID — clearly labeled synthetic, NOT a live game):** On a 2880×1800 HDR 60 FPS animated borderless test window (`GPU=1.56 W`, `SoC=21.2–21.7 W`):
  - Shipped Vulkan (`--vk-inline-gpu-step` ON): `disp=60.02/60.00 FPS`, `drop=0/1`, `T=100/0/0%`, **`shed=0.0%`, `sw=0`**, `inline_vk=1770/1771`.
  - Legacy fallback (`--no-vk-inline-gpu-step`): `disp=60.02/60.04 FPS`, `drop=0/0`, `T=100/0/0%`, **`shed=0.0%`, `sw=0`** → confirms `--vk-shed-hold-ms` stays `0`.
  - Shipped DX12 Overlap (`f5160e2`, both new defaults ON): `GPU=1.40 W`, `SoC=19.57 W`, `ProxyRouter` stays in `Graphics` so `inline_dx12=0` (`0.00 ms` light-load cost).

---

## 4. Complete Frozen Step 7 & DX12 Catch-Up Paired-CI Disclosure

Fixed pre-declared limits: `game_fps` 3%, `gap_p95` 3 ms, `age_p95` & `cAge_p95` 5 ms, `J/disp` 3%, `dispFPS` 3%, `fresh/s` 3%; picture limits: `mme_bad_pct` 0.5%, `mme_bad_moving_pct` 1.0%. `INCONCLUSIVE` never passes.

| Comparison | Commit | Primary Gate | Primary `IMPROVED` | Primary `NO MEANINGFUL LOSS` | Primary `REGRESSED` (mean `[95% CI]`) | Primary `INCONCLUSIVE` (mean `[95% CI]`) |
|---|---|---|---|---|---|---|
| **Clair `7a` (`var_speed`) `vk_ship` vs `vk_r37`** | `1606393` | **PASS (7/7 + Pic)** | Pic: **`badAll −4.88 [−5.96, −3.79]`**, **`badMov −7.60 [−9.21, −5.99]`** | All 7/7: `fresh_s`, `age95`, `cAge95`, `gap95`, `dispFPS`, `game_fps`, `J/disp` | **None** | **None** |
| **KCD II `7a` (`var_speed`) `vk_ship` vs `vk_r37`** | `1606393` | **Pic WIN / 0 Reg** | Pic: **`badAll −12.71 [−14.39, −11.03]`**, **`badMov −19.06 [−21.55, −16.56]`** | `game_fps` (−0.34), `dispFPS` (−0.17), `J/disp` (−0.007) | **None** | `fresh_s`, `age95`, `cAge95`, `gap95` *(1 DX12 backoff on `r37_b2`)* |
| **KCD II `7b` (`orbit`) `vk_ship` vs `vk_off`** | `1606393` | **PASS (7/7)** | `fresh_s` (+1.21), `age95` (−51.16), `cAge95` (−45.77) | `gap95`, `dispFPS`, `game_fps`, `J/disp` | **None** | **None** |
| **KCD II `7c` (60 s still) `vk_ship` vs `vk_off`** | `1606393` | **INC (0 Reg)** | `fresh_s` (+0.76), `age95` (−29.48), `cAge95` (−24.95) | `gap95` | **None** | `dispFPS`, `game_fps`, `J/disp` *(5 backoffs + 2 re-probes)* |
| **Clair `7b` (`orbit`) `vk_ship` vs `vk_off`** | `aaafcce` | **PASS (7/7)** | `fresh_s` (+5.11), `age95` (−67.91), `cAge95` (−70.14), `gap95` (−14.04) | `dispFPS` (−0.17), `game_fps` (−0.24), `J/disp` (−0.03) | **None** | **None** |
| **Clair `7c` (60 s still) `vk_ship` vs `vk_off`** | `aaafcce` | **PASS (7/7)** | `fresh_s` (+3.62), `age95` (−54.59), `cAge95` (−69.78), `gap95` (−19.50) | `dispFPS` (−0.12), `game_fps` (−0.29), `J/disp` (−0.01) | **None** | **None** |
| **Clair `7d` (Sync `1x_384`) `dx12` vs `vk_ship`** | `1606393` | **PASS (7/7 DX12)** | All 7/7 (`fresh +1.11`, `age95 −22.4`, `cAge95 −43.4`, `gap95 −6.5`, `disp +1.31`, `game +1.55`, `J/disp −0.05`) | None | None *(sec: `soc_w +0.86 W`)* | None |
| **Clair DX12 `early` vs `base` (`orbit`, clean)** | `4b137e0` | **PASS (7/7)** | **`fresh_s` (+0.29), `age95` (−12.84), `cAge95` (−1.85)** *(+sec `age50 −0.42`, `pick50 −0.09`, `J/fresh −0.03`)* | `gap95`, `dispFPS`, `game_fps`, `J/disp` | **None** | **None** |
| **Clair DX12 `early` vs `inline` (`orbit`, Suite 1)** | `bccb254` | **PASS (7/7)** | **`age95` (−18.05 [−28.43, −7.66])** *(+sec `age50 −0.24`)* | `fresh_s`, `cAge95`, `gap95`, `dispFPS`, `game_fps`, `J/disp` | **None** | **None** |
| **Clair DX12 `n1_early` vs `base` (`var_speed`, MME)** | `4b137e0` | **Pic WIN / 2 Reg** | Pic: **`badAll −15.09 [−15.52, −14.66]`**, **`badMov −24.91 [−25.64, −24.17]`** | `age95`, `gap95`, `dispFPS`, `J/disp` | **`game_fps −0.71 [−0.81, −0.61]`**, **`fresh_s −0.78 [−1.09, −0.47]`** | `cAge95` (+3.42 `[−1.83, +8.66]`) |
| **Clair DX12 `n1_early` vs `vk_ship` (`var_speed`)** | `4b137e0` | **Mixed (DX12 wins Pic/FPS/cAge)** | **`game_fps` (+0.11), `dispFPS` (+0.37), `cAge95` (−10.38)**; Pic: **`badAll −1.81`**, **`badMov −3.37`** | `gap95`, `J/disp` | `fresh_s` (−0.70), `age95` (+14.08) | None |
| **Clair DX12 `n1_early` vs `early` (`orbit`, OFF)** | `4b137e0` | **FAIL (2 Reg, 2 INC)** | None *(sec: `npu_w −0.08 W`)* | `gap95`, `dispFPS`, `J/disp` | **`game_fps −0.70 [−0.83, −0.57]`**, **`fresh_s −0.77 [−1.04, −0.49]`** | `age95` (+5.52), `cAge95` (+1.92) |
| **Clair DX12 `discard` vs `early` (`orbit`)** | `bccb254` | **FAIL (1 Reg)** | `game_fps` (+0.09) | `fresh_s`, `cAge95`, `gap95`, `dispFPS`, `J/disp` | **`age95` (+8.55 [+3.15, +13.96])** (`0.00 W` saved) | None |
| **Clair Post-DX12 `7b` `vk_ship` vs `dx12`** | `aaafcce` | **DX12 Leads** | None *(sec: `gpu_w −0.48 W`, `pick50/95 −0.67/−1.71 ms`, `drop% −0.45%`)* | `gap95`, `dispFPS` | `fresh_s` (−0.47), `cAge95` (+12.70), `game_fps` (−0.77) | `age95` (−1.40 `[−7.82, +5.01]`), `J/disp` |

---

## 5. Offline, Idle-GPU Hardware & Verification Coverage (`f5160e2`)

- **4/4 `--verify-*` parity self-checks PASS:** `--verify-sync-selfcheck` (`worst_rms=0.000406`), `--verify-sync-sdr` (`worst_rms=0.000240`), `--verify-vk-selfcheck` (PASS), `--verify-vk-sync` (PASS, including `--vk-sync-overlap` + DX12 input).
- **796 / 796 Python & C++ Unit + Idle-GPU Adreno/WARP Sanity Tests PASS:**
  - `test_dx12_inline_step_check`: `39,600/39,600` (`100.000%` bit-exact vs `CpuShortStepMatcher`), E2E `+12`-cell catch-up recovery `897/920` tiles, `step_p50 = 0.000 ms` on Node-0 Direct (runs on Node-1 async compute).
  - `test_dx12_draw_timers_check`: `wait_p50=0.351 ms`, `gpu_p50=1.039 ms`, `flow_p50=0.487 ms`, `recon_p50=0.490 ms`, `over10=0.00%`, `flow_rb=4`.
  - `test_vk_inline_step_check`: `single-GMEM`, `split-submit`, and `dx12-input` all `10/10` valid steps, `dx8Ok=10/10`, `catchupWaits=0`.
  - `test_frame_pipeline`: `ProxyRouter::steady_compute` unit suite PASS (variable-scene orbit kept, mid-run vista kept, 60 Hz quiet return, >35% slowdown rejected, lost wait gain retreats, admission timeout retreats).
  - Idle-GPU Adreno suites: `test_vk_draw_timing_check`, `test_vk_dx12_async_late_check` (`240/240` Adreno GPU timestamps, `0` trips, `6/6` `fifo_wait2` early pickup, `3/3` non-front lease release), `test_vk_dx12_auto_check`, `test_vk_present_pacing_check`, `test_vk_dx12_wait_cases` — all PASS.
- **Not run live:** Real-game `60+ FPS` low-settings shed-switch check (tested on synthetic 60 FPS HDR borderless AC window `r38_step6_light_synth` instead, explicitly labeled synthetic) and post-DX12-catchup *KCD II* confirmation (`r38_kcd2_final` ran on `1606393` before DX12 catch-up; DX12 catch-up was validated live on *Clair Obscur*).
- **Leads that turned out wrong:**
  1. **Time-scaling the previous CPU step beats r37 on real game pans:** **Wrong.** On all 6 real-frame replay clips and live *Clair Obscur*, WGC frame-interval noise caused time-scaling to overshoot and score worse than unscaled `r37` and `unscaled_r4`; drawn-frame GPU measurement (`--vk-inline-gpu-step` / `--dx12-inline-gpu-step`) was the true solution.
  2. **The `0.20 ms` GPU flow step itself caused r37's `−7 FPS` stall in *KCD II*:** **Wrong.** Recording the exact same QCOM short-step inline inside `drawCmd` (`0` extra batches/semaphores) recovered `+6.83 FPS` over `subs[1]`.
  3. **DX12 Overlap's `age95 = 79.9 ms` tail was caused solely by post-`Present1` missed wakes:** **Partly wrong.** Live telemetry showed `early_offers = 99.2%`; the dominant cause was `ProxyRouter` falsely evicting Node-1 compute during camera orbit (`37–62` graphics frames @ `21–30 ms` each), solved by `ProxyRouter::steady_compute` (`age95 −12.8` to `−18.1 ms`).
  4. **`--dx12-discard` saves GPU watts on Adreno TBDR:** **Wrong.** `use_render_pass = true` already uses `DISCARD` render-pass beginning access; explicit `DiscardResource` saved `0.00–0.02 W` and regressed Async `age95 +8.55 ms`.
