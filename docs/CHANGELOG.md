# HexEn change log

## [r43 Clear Air](R43_RELEASE.md) · 2027-01-02

- **True Source-to-On-Screen Picture Delay in Promotion Gate & r41/r42 Audit (`1390d72`):** Added signed `source_to_pickup_ms` (`t_frame0 − captured_source_ms`) to `frame_stage_split` on both Vulkan and DX12 (Async & Sync) and promoted `picture_delay_mean_ms` (`≤ 3.0 ms`) and `picture_delay_p95_ms` (`≤ 5.0 ms`) to mandatory primary metrics in `scripts/bench_stats.py` & `scripts/display_confirm.py`. Proved pre-pickup delay is negligible/small on both backends (`−2.5 to −0.2 ms` *Clair*, `+0.5 to +2.8 ms` *KCD II*), re-scored published r41/r42 arms on pickup-to-screen delay, and corrected r41/r42 notes on partial wait absorption, `real_ptd_p95`, and default uniform `1x_640`.
- **Late Apex Forensics, Budget Sweep & Capture Marker Assessment (`74b9f38`):** Extended `--vk-late-apex shadow` with per-frame short-queue predictors (`scripts/r43_late_apex_analysis.py`), added opt-in `--vk-late-apex-marker` (default OFF) and `--vk-late-apex-net-guard` (default OFF, `probe_burst=12`). Live *Clair Obscur* & *KCD II* testing showed history predictors peak at `AUC 0.63–0.66`, smaller budgets (`8/12/16 ms`) miss the clustered NPU window or hit a timeout cliff, and a 0-CB capture marker exits early (`83–84%`) while regressing `gap_p95` `+5.13/+10.45 ms` (rejected). Kept r42 Late Apex defaults unchanged; shadow telemetry quantified **GPU-side late latch** eligibility at **`53.9–56.7%`** (`≥ 2 ms` margin, `0 ms` CPU wait) in *Clair Obscur* (`14.0–18.8%` in *KCD II*) for r44.
- **Capture-Driven Windows Presenter Bakeoff (`e4d4843`) & Zero-Copy DXGI Flip-Model Presenter (`--vk-win-presenter dxgi`, Default ON on Windows — `69ba51d`, `89c0c12`):** Built `tests/vk_win_presenter_probe.cpp` + `scripts/r43_step3_probe.py`, disproved Step 3b `vk_hostwait_q0/q1` (`+6.0 to +10.7 ms`) and rejected Step 3d copies (`+5.69 ms` / `DEVICE_REMOVED`), caught Adreno's SDR `B8G8R8A8_UNORM` external-import UBWC black bug (solved with UBWC-preserving `R8G8B8A8_UNORM` SDR + `R16G16B16A16_SFLOAT` HDR), and proved zero-copy Vulkan rendering directly into `IDXGISwapChain3` `FLIP_DISCARD` backbuffers (`100%` PresentMon Mode 8, `0` SDK dependencies) alongside `IPresentationManager`. Integrated Windows-only (`#ifdef _WIN32`) `--vk-win-presenter dxgi` into `native/vulkan_apex.cpp` (`69ba51d`) and promoted it to **default ON on Windows** (`89c0c12`; `--vk-win-presenter vkswapchain` / `--no-vk-win-presenter` opt-outs, automatic fallback on `--vk-framewarp` or error, Android/Linux 100% native `VkSwapchainKHR`, Auto stays `DX12 Overlap`).
  - **Frozen `69ba51d` 6-block live AC results (`vk_dxgi` vs `vk_sc`):** ***KCD II* Uniform 9/9 PASS** (`pic_mean −8.82 [−11.39, −6.25] ms`, `cAge95 −11.36 ms`, `game_fps +1.91`, `disp_fps +1.27`, `J/disp −0.032`); ***KCD II* Foveated 9/9 PASS** (`pic_mean −8.60 [−10.08, −7.12] ms`, `cAge95 −13.29 ms`, `game_fps +1.94`, `disp_fps +2.19`, `fresh/s +1.48`, `J/disp −0.056`, **`0` regressions vs DX12 Overlap**); ***Clair Obscur* Foveated 9/9 PASS** (`pic_mean −4.46 [−5.96, −2.96] ms`, `game_fps +0.21`, `fresh/s +0.32`); ***Clair Obscur* Uniform 0 regressions** (`pic_mean −4.32 [−5.64, −2.99] ms`, `cAge95 −17.35 ms`, `game_fps +0.22`, submit-side `age_p95` `INCONCLUSIVE`).
  - **Verification:** Passed **`811/811`** idle-GPU repo tests (`-ldcomp` added to `tests/test_pipeline.py`), `--verify-vk-selfcheck` (`dxgi_win_presenter_check.passed=true`, HDR/SDR `0.0` err), `verify_project_health.py`, live Alt+Tab + `WDA_EXCLUDEFROMCAPTURE` + 3× live window resize, and committed sanitized [r43_kcd2_summary.json](benchmarks/r43_kcd2_summary.json), [r43_clair_summary.json](benchmarks/r43_clair_summary.json), [r43_step3_presenter_probe_summary.json](benchmarks/r43_step3_presenter_probe_summary.json), and [R43_VALIDATION_AND_FINDINGS.md](R43_VALIDATION_AND_FINDINGS.md). Existing model bundles work without reconversion.

## [r42 Speed Trap](R42_RELEASE.md) · 2027-01-01

- **Post-Draw Vulkan WSI Speed Trap (`--vk-draw-complete-watch` + `tests/vk_minimal_present_probe.cpp`) & r43 Windows Swapchain-Bypass Plan (`241a1e8`, `1054768`):** Added a dedicated per-frame `drawDoneSem` host watcher (`drawObsThread`), pre/post-`scPre` `acquire_wait_gpu_ms` GPU timestamps, 3-way PresentMon join with `> 10 ms` shares (`scripts/display_confirm.py`), and a 0-shader Vulkan 1.4 vs DX12 Flip-Model minimal clear+present probe. Proved **Hypothesis B** across offline contention (`+5.08 / +3.48 ms`, unchanged at `+3.02–3.82 ms` across `--no-comp`, `--no-pid`, `--images 2/4`, `--sdr`, `--high-prio`, `--acquire-top`), live *KCD II* (`+3.32 ms` minimal / **`+8.60–8.76 ms`, `20.7–22.7% > 10 ms`** overlay), and live *Clair Obscur* (`+1.38 ms` minimal / **`+3.62–3.67 ms`, `5.5–7.5% > 10 ms`** overlay) while ruling out Hypothesis A (`gpu_end → host_complete = 0.08–0.16 ms`) and `acquireSem` inflation (`acquire_wait_gpu_ms = 0.00 ms`) against DX12's `0.23–0.40 ms` (`0.0–0.1% > 10 ms`). Corrected r40's median-only root-cause notes and authored [R43_WINDOWS_VULKAN_SWAPCHAIN_BYPASS_PLAN.md](R43_WINDOWS_VULKAN_SWAPCHAIN_BYPASS_PLAN.md) (design only, not built in r42).
- **Pure Vulkan *Clair Obscur* Foveated Inversion Fixed (`6748cb8` — Android/Linux Path):** Added Pure Vulkan `obsThread` non-blocking burst-coalescing and calibrated `LateApexPolicy`'s Pure Vulkan proxy lead (`last_proxy_service_ms()` when `!dx12_input_active()`), lifting Pure Vulkan (`--vk-dx12-input off`) `1x_512` foveated from r40's `13.1/s` (`15.03/s` `--no-vk-late-apex`) to **`20.97/s` (`+5.95/s [+3.22, +8.67]` IMPROVED)** while beating Pure Vulkan Uniform on `game_fps (+0.30)`, `age_p95 (-15.5 ms)`, `gap_p99 (-6.7 ms)`, and `J/disp (-0.097)` (disclosed `gap_p95 +5.14 ms` trade vs `--no-vk-late-apex`).
- **9-Stage `vk_c2s_breakdown`, Honest Step 4 Overlap Rejection, DX12 `8×8` Confirmation & Full Idle-GPU Gate (`f5249bd`, `ff4a52d`, `ab62804`, `573acd8`):** Added O(1) 9-stage `capture → submit` telemetry and live-tested `select()`-before-`dx12_wait` overlap (`--vk-overlap-select-dx12`): cut `dx12_wait` (`2.64→0.03 ms` / `3.01→0.87 ms`) and `c2o50` (`-3.33 / -1.43 ms`) but failed the strict gate in both games (*KCD II* Fov `age_p95 +3.71 ms`, *Clair* Uni `gap_p99 +2.77 ms`), so default was kept **OFF** (`ab62804`, opt-in flag retained). Shipped Vulkan (`ab62804`) already leads DX12 Overlap on game FPS across all 4 modes (*Clair* Fov sweeps **`7/7 PRIMARY IMPROVED`**, *KCD II* Uni `+0.27` erasing r40's `-2.99` deficit). Repeated the *Clair Obscur* DX12 `8×8` vs `16×16` gate (**3/3 Picture IMPROVED**, `6/7` speed PASS, `0` regressions, r40's `+1.5 pp` `long_gap` gone → kept `--dx12-flow-8x8` ON), documented the Step 5c DX12 graphics-lane `step_count=0` (`2.1–3.2×` unguided `8×8`) finding without modifying DX12, passed **`808/808`** idle-GPU repo tests (`skipped=17`), **`10/10`** standalone C++/Adreno suites, **`6/6`** `--verify-*` parity checks, and `verify_project_health`, and committed sanitized [r42_clair_summary.json](benchmarks/r42_clair_summary.json), [r42_kcd2_summary.json](benchmarks/r42_kcd2_summary.json), [r42_step1b_offline_summary.json](benchmarks/r42_step1b_offline_summary.json), and [R42_VALIDATION_AND_FINDINGS.md](R42_VALIDATION_AND_FINDINGS.md). Existing model bundles work without reconversion.

## [r41 Late Apex](R41_RELEASE.md) · 2027-01-01

- **Capture-Decoupled Vulkan Async Late Apex (`--vk-late-apex deferred`, Default ON) & 4-Slot Immutable `CorrectionRing` (`3b4e3d8` → `9aabe30`):** Replaced single-slot Vulkan correction staging with a GPU-fenced 4-slot immutable `CorrectionRing` (`native/correction_ring.hpp`, including Framewarp `fillSubmitSeq` pinning) and added a capture-decoupled, self-validating pre-submit NPU latch (`native/late_apex_policy.hpp`; `--no-vk-late-apex` / `--vk-late-apex off` opt-out, `--vk-late-apex-budget-ms 28`). WGC capture and early Hexagon V81 kickoff never wait; right before `vkQueueSubmit2`, Vulkan waits boundedly on `pipe.ready_event` strictly inside verified Adreno graphics-queue residence governed by a ground-truth unwaited `submit → GPU start` anchor (exact slot-matched retired draw samples), active WSI `pace_before_capture` gate, `10 ms` shallow-queue gate, 32-draw bimodal-safe Possibility-1 Absorption Guard, 16-draw WGC Drop-Rate Guard, 8-draw `< 0.3 s` dry-floor recalibration, 120 Hz vsync-safe trimmed-mean cadence, and `1.5 ms` deep-queue reserve polish.
  - **Frozen `9aabe30` *Clair Obscur* (`1x_512` opt-in `--foveate step`, `6×30 s` mirrored):** **`7/7 PRIMARY GATE PASS` vs r40 Vulkan under r41's 7-metric gate (`0` regressions)** — cuts confirmed age **`80.6/125.6 → 45.2/90.8 ms` (`−34.4 / −32.2 ms`)**, slashes `recon_p95` **`51.02 → 2.00 ms`**, lifts game FPS **`+0.18`** & disp FPS **`+0.20`**, achieves **`99.5–99.7%` hit rate (`0` backoffs across 12 arms)**, and cuts `var_speed` overall mismatch **`6.54% → 1.04%` (`−84%`, `0.00%` still)** (`mme_bad_moving_pct` disclosed `INCONCLUSIVE` due to `95–99%` zero-age denominator shrinkage; r43 Step 1c audit notes Adreno absorbed ~68–70% of the wait, adding `+4.18 ms [+2.75, +5.62]` pickup-to-screen delay, and `real_ptd_p95` fell partly from moving waits pre-`Present`). Out-of-the-box uniform `1x_640` (Foveated NR is OFF by default) did **not** pass the full gate (`fresh_s −0.50 [−0.94, −0.06]` `REGRESSED`, `age_p95` `INCONCLUSIVE`, `+8.97 ms` pickup-to-screen delay with ~55% absorption) while delivering `recon_p95 45.7 → 1.61 ms`, `cAge50/95 −33.2 / −14.9 ms`, and `mme_bad_pct −75%` (`9.47 → 2.41%` paired median).
  - **Frozen `9aabe30` *KCD II* (`1x_512` opt-in `--foveate step`, `30/30 VALID`, plus `7aa22f1` `60/60 VALID`):** Stands down cleanly on **`97.2%` of frames** (`skips_wsi_paced` + `skips_light_gpu`), passing **`7/7 PRIMARY GATE PASS`** (`disp +0.35`, `ptd95 −0.75 ms` IMPROVED, `0` primary regressions, `−0.02 ms` pickup-to-screen) and **`4/4 PICTURE GATE PASS`** (`4.12 → 3.94%`, `mov 6.01 → 5.91%`, `still 0.06 → 0.05%`); uniform `mme640` (`7aa22f1`) passed **`10/10 COMBINED PASS`**. Verified `99.2%` stand-down at `50–53 FPS` and `0.0 ms` at `60/120 FPS` light load. **`Auto → DX12 Overlap` remains the Windows default** (DX12 still leads *KCD II* `cAge95` & `gap99`).
- **Hardened Promotion Gate, Read-Only Shadow/Preemption Forensics, Partial-Tile `8×8` Parity & Full Idle-GPU Gate (`8edc161`, `f97047f`, `b563db4`):** Enforced `mme_bad_still_pct` (`0.10 pp`) and non-shrinking primary denominators in `scripts/bench_stats.py` (`10` new tests); verified **`41,365/41,365` (`100.00%`)** Adreno `8×8` partial-tile SPIR-V parity (`324×196`, `508×284`) + 6-clip causal Late-Apex attribution (`tests/motion_replay.cpp --attribute`); added opt-in `--late-apex-shadow` & Adreno Vulkan 1.4 capability audit (`native/late_apex_telemetry.hpp`); registered r41 headers in `scripts/run_universal_overlay.py` rebuild deps; passed **`807/807`** idle-GPU repo tests (`skipped=17`), **`10/10`** standalone C++/Adreno suites, **`4/4`** `--verify-*` parity checks, and `verify_project_health`; and committed sanitized [r41_clair_summary.json](benchmarks/r41_clair_summary.json), [r41_kcd2_summary.json](benchmarks/r41_kcd2_summary.json), and [R41_VALIDATION_AND_FINDINGS.md](R41_VALIDATION_AND_FINDINGS.md). Existing model bundles work without reconversion.

## [r40 Contact Patch](R40_RELEASE.md) · 2026-12-31

- **Dense `8×8` Still-Safe Step-Guided Flow Field on Both Vulkan & DX12 (`--vk-flow-8x8` & `--dx12-flow-8x8`, Default ON):** Upgraded both Vulkan (`vkApexFlowCatchup8x8` in `native/vk_apex_flow.comp`, `3 px` sample spacing, 1:1 with `8×8` measured steps) and DX12 (`csFlowCatchup` / `reconstruct` `regional & 256` in `native/hybrid_shader.hpp`) from `16×16` to a dense `8×8` motion field with a stricter still-safe guided accept gate (`stepDelta==(0,0)` & 4-subtile zero veto + `0.77×initial` / `0.020` margin) and unclipped short-chain history guard (`--no-vk-flow-8x8` / `--no-dx12-flow-8x8` opt-outs). Verified **24,720/24,720 (`100.00%`)** bit-exact Adreno SPIR-V parity (`tests/flow_shader_cpu_ref.hpp`) at `0.078–0.102 ms` (`640×360`, **35–51% faster** than r38's `0.158 ms` unguided shader) and consistent gains on both aligned and offset 6-clip offline replays. On frozen `39ffa75` (`80/80` final / `200/200` total live AC arms `VALID`, `0` faults, `0` backoffs): Vulkan cuts variable-speed moving error **`32.88% → 14.54%` (`−18.53 pp`)** in *Clair Obscur* (still restored `0.10% → 0.10%`, `flow50 0.113 ms`) and **`20.75% → 7.66%` (`−12.98 pp`)** in *KCD II* (still `0.35% → 0.28%`, `flow50 0.102 ms`, `0` regressions); DX12 `8×8` vs `16×16` passes **`PRIMARY GATE: PASS (7/7 + 4/4 picture)`** in *KCD II* (`All 7.21% → 5.92%`, `Mov 10.14% → 8.39%`, `Stl 0.45% → 0.34%`, `GU 1.08% → 0.86%`) and strictly improves *Clair Obscur* `Stl` (`0.18% → 0.11%`) and `GU` (`0.30% → 0.13%`) (`Mov 16.07% → 11.56%`; block-4 OS stutter widened `All` to `INCONCLUSIVE`).
- **Per-Frame `capture → submit → GPU → on screen` Forensics, Honest Rejection of Pacing/Auto-Wait Defaults & `1×` Foveation Picture Check:** Added 1:1 QPC-joined per-frame stage split + `effective_queue_depth` / `pace_wait_placement` telemetry across Vulkan & DX12 (`--dx12-draw-timers`, `18/18` unit tests); initial r40 median analysis noted `+12.8 ms` longer *Clair Obscur* `submit → GPU start` (later absorbed by r41 Late Apex), and r42 Step 1 per-frame mean + `drawDoneSem` + minimal-probe forensics subsequently proved that Vulkan's persistent post-draw deficit against DX12 (`+3.4–3.9 ms` *Clair*, `+8.3–9.1 ms` *KCD II*) comes from Qualcomm's `vkQueuePresentKHR` WSI graphics-queue submission (Hypothesis B; `drawDoneSem` retires in `0.08–0.15 ms`, `acquire_wait_gpu_ms = 0.00 ms`). Tested and **rejected as defaults** `--vk-present-mode fifo_wait1`, `--vk-draw-pace fence|late_depth1|both` (all 4 starved ~24 FPS UE5: `fresh/s −0.86 to −4.07`, `gap95 +10.1 to +28.7 ms`, `cAge95 +6.1 to +20.5 ms` → kept `fifo_wait2` + `--vk-draw-pace off`), and `--vk-dx12-async-wait auto` (regressed *Clair* `late%` to `0.65%` `> 0.5%` bar + `gap99 +1.67 ms` vs fixed `6 ms` `0.07%` → kept fixed `6 ms`, `auto` opt-in). Audited matched `2880×1800` *KCD II* `1×` Foveated (`1x_512`) vs Uniform (`1x_640`) crops (`38.74–39.96 dB` protected center, `36.09–36.64 dB` moving outer/HUD; **Foveated NR stays OFF by default**), ran Pure Vulkan (`--vk-dx12-input off`) controls across both games, corrected all 4 r39 doc notes, stabilized Adreno DVFS warmup & Case 2 stack scope in `tests/vk_dx12_async_late_check.cpp` (**797/797** full repo `unittest` + **8/8** idle-GPU hardware suites + **4/4** `--verify-*` PASS), and committed [r40_clair_summary.json](benchmarks/r40_clair_summary.json), [r40_kcd2_summary.json](benchmarks/r40_kcd2_summary.json), and [R40_VALIDATION_AND_FINDINGS.md](R40_VALIDATION_AND_FINDINGS.md). Existing model bundles work without reconversion.

## [r39 Slingshot](R39_RELEASE.md) · 2026-12-31

- **4-Step GPU Chaining + Direct Step-Guided Flow (`--flow-step-guided`, Default ON) & 2.2× Faster Bit-Exact SM 5.0 DX12 Short-Step:** Extended both Vulkan (`vk_apex_flow.comp`) and DX12 (`csFlowCatchup` in `native/hybrid_shader.hpp`) to chain up to 4 verified GPU short steps (`±128 px` horizon) and perform a targeted `±1` micro-refinement around the chained step delta (`--no-flow-step-guided` opt-out; falls back to `±4` only when no valid chain exists, and writes zero motion when a valid chain fails the guided accept test), paired with a `2.15–2.25×` faster `100.000%` bit-exact SM 5.0 DX12 short-step shader (`493,200/493,200` tiles, `0.137 ms` median on Adreno X2-90). Cuts variable-speed moving-tile error in **HALF AGAIN** while cutting flow GPU shader time by `32–51%`: *KCD II* DX12 Overlap **`22.99% → 10.48%` (`−12.61 pp`, `BadStl +0.045 pp`, `Flow50 0.086 → 0.042 ms`, `PRIMARY GATE: PASS 7/7`)** and Vulkan **`27.97% → 13.22%` (`−14.09 pp`, `BadStl` flat, `Flow50 0.158 → 0.099 ms`)**; *Clair Obscur* (`9507af9`) Vulkan **`31.38% → 17.06%` (`−14.22 pp`, `Gap95 −5.66 ms`, `GameFPS +0.16`, `PRIMARY GATE: PASS 7/7`, disclosed `BadStl 0.115% → 0.425%`)** and DX12 Overlap **`29.63% → 15.31%` (`−14.26 pp`, `Flow50 0.083 → 0.045 ms`, `0` speed/delay regressions, disclosed `BadStl 0.115% → 0.400%`)**.
- **Exact 2-Pass Separable DX12 Input Proxy (`4.56×` Faster Foveated / `2.32×` Uniform) & `--vk-dx12-async-wait 6` Default:** Replaced the divergent 2D box loop in `native/vk_dx12_input_producer.hpp` with a mathematically exact 2-pass separable box integral (`csProxySepY [64,1,1]` → `csProxySepX [8,8,1]`, `<= 1` FP16 ULP `0.00018` RMS, `0.000000` alternating-frame flicker; `1.549 → 0.340 ms` foveated `512×288`, `0.815 → 0.351 ms` uniform `640×360` on Adreno X2-90) and raised `--vk-dx12-async-wait` default from `4 → 6 ms` (`--vk-dx12-async-wait <0..40>` override; Pure Vulkan `--vk-dx12-input off` remains untouched). In live *KCD II*, the separable proxy cut uniform `Age95` `−13.2 ms` (`89.2 → 76.0 ms`, `0/6` backoffs) and raising `4 → 6 ms` (`w6_uni` vs `w4_uni`) decisively dropped backoffs `4/4 → 0/4`, slashed late draws **`15.9% → 0.1%` (`−15.46 pp [−17.93, −12.99]`)**, and lifted active DX12 share `84.6% → 99.4%` (with `Age95` `−13.66 [−35.86, +8.54]` `INCONCLUSIVE` at `n=4`); in live *Clair Obscur*, cuts `late%` **`0.40% → 0.13%`** and `pace_wait_p95` `15.7 → 0.01 ms` (`0/18` backoffs).
- **Single-Pass `1×` Async Foveation Unlocked in Engine & HUD (`--async-1x-foveate` Default ON; Foveated NR Remains OFF) + Live Direct Drive UI Toggle:** Enabled `1×` Async foveation (`1x_640 → 1x_512` `Step` and `640+`) by default when Foveated NR is toggled on (`--no-async-1x-foveate` opt-out) and unlocked the `1× Grid` controls & hints in Async mode in both Dashboard (`Insert → Quality → Foveation`) and Classic (`Fovea`) panels, plus added a live persisted **Direct Drive GPU motion** toggle (`Insert → Motion` / Classic `Tools`, `"direct_drive"` in `prefs.json`). Live `1x_640 --foveate step` (`1x_512`, `QNN 22.1 → 14.5 ms`): *KCD II* Vulkan passes **`7/7 PRIMARY METRICS STRICTLY IMPROVED`** (`GameFPS 43.2 → 45.5`, `DispFPS 43.1 → 45.5`, `Fresh/s 33.1 → 37.0/s`, `Age95 75.6 → 57.9 ms`, `cAge95 132.1 → 117.7 ms`, `Gap95 41.1 → 38.5 ms`, `SoC −3.09 W`, `J/disp 1.24 → 1.10`) and DX12 Overlap passes **`7/7`** (`cAge95 −13.5 ms`, `SoC −3.16 W`); *Clair Obscur* DX12 Overlap passes **`7/7`** (`Age95 −18.25 ms`, `SoC −1.49 W`, `J/disp −0.06`) and Vulkan improves **`6/7` primary metrics** (`GameFPS +0.37`, `Age95 −11.73 ms`, `cAge95 −7.01 ms`, `SoC −1.59 W`, `0` primary regressions). Tested and **dropped** `--vk-present-mode fifo_wait1` (kept `fifo_wait2` after `DispFPS −7.92` / `Gap95 +24.8 ms` starvation in *KCD II*). Committed sanitized [r39_kcd2_summary.json](benchmarks/r39_kcd2_summary.json), [r39_clair_summary.json](benchmarks/r39_clair_summary.json), and [R39_VALIDATION_AND_FINDINGS.md](R39_VALIDATION_AND_FINDINGS.md). Existing model bundles work without reconversion.

## [r38 Direct Drive](R38_RELEASE.md) · 2026-12-31

- **Vulkan Inline `drawCmd` GPU Short-Step (`--vk-inline-gpu-step`, Default ON) & Radius-4 CPU Fallback — Real Motion Measured on the Drawn Frame:** Step 1 real-frame offline replays (`tests/motion_replay.cpp`) proved time-scaling a stale CPU step (`--vk-catchup-time-scale`, kept OFF) scored worse than unscaled `r4` due to WGC interval noise, while drawn-frame GPU measurement hit the ceiling. Step 3A proved r37's `−7 FPS` *KCD II* stall came from submitting GPU steps as a 2nd `VkSubmitInfo2` batch (`subs[1]`) with `stepDoneSem` — recording Adreno's `0.20 ms` QCOM 3-level SAD short-step **inline inside `drawCmd`** (`0` extra batches/semaphores; works on Pure Vulkan / Android / Linux too) recovers `+6.83 FPS` over `subs[1]` and slashes moving-tile error on deterministic `--camera-macro var_speed` (`1606393` Step 7a): **`39.45% → 20.52%` (`−19.06 pt` IMPROVED; `badAll 26.62% → 13.73%`)** in *KCD II* (`0` regressions) and **`40.66% → 33.39%` (`−7.60 pt` IMPROVED; `badAll 26.64% → 21.84%`)** in *Clair Obscur* (**full 7/7 `PRIMARY GATE: PASS`**; `--no-vk-inline-gpu-step` opt-out).
- **DX12 Overlap Catch-Up — Early Pickup & Steady `ProxyRouter` (`--dx12-early-pickup`, Default ON) + Node-1 Async Compute HLSL 3-Level SAD Short-Step (`--dx12-inline-gpu-step`, Default ON):** Fixed `ProxyRouter` falsely evicting Node-1 compute on camera-orbit frame-time swings (`ProxyRouter::steady_compute`) + non-blocking post-`Present1`/pre-WGC `gpu->wake` polling: passed **2-for-2 `PRIMARY GATE: PASS`** in *Clair Obscur* (**`age95 78.1 → 57.4 ms` / `74.2 → 58.2 ms` [`−18.1` / `−12.8 ms` IMPROVED]**, `cAge95 −1.85 ms`, `fresh/s +0.29`, `pick95 14.8 → 6.0 ms`, `0` regressions; confirmed on frozen `aaafcce`). Built a zero-extension SM 5.0 HLSL Wave-64 groupshared 3-level SAD short-step engine (`native/dx12_flow_steps.hpp`) + `csFlowCatchup` running inside `compact_compute()` on **Node-1 Async Compute** (`6`-slot cross-queue ring, `0.000 ms` Node-0 step cost, **`39,600/39,600` = `100.000%` bit-exact** vs `CpuShortStepMatcher`, `897/920` `+12`-cell catch-up recovery): cuts DX12 UE5 moving-tile error in **HALF (`54.86% → 30.02%`, `−24.91 pt` IMPROVED, beating Vulkan's `33.33%`)** and `badAll` **`33.61% → 18.43%` (`−15.09 pt`)** at `0.00 ms` light-load cost, with a disclosed `−0.70 FPS` (`−2.9%`) shared-ALU trade-off on 100%-loaded UE5 (`--no-dx12-inline-gpu-step` opt-out). Measured `--dx12-discard` live in Async & Sync (`0.00–0.02 W` saved, Async `age95 +8.55 ms`) → kept OFF.
- **DX12 Draw Timers & MME Flow Readback, Fair Sync Breakdown, Queue-Family Telemetry & Full Verification:** Added opt-in `--dx12-draw-timers` + DX12 MME GPU flow readback (`CachedFlowRb`), Sync 5-stage breakdown + `--verify-vk-sync` overlap+DX12 check (fixing two overlap slot-cookie bugs; kept `--vk-sync-overlap` OFF after live `+7.7/+8.4 ms` `age95` trade), startup Vulkan queue-family logging, live *KCD II* `--vk-framewarp` shedding verification (`0` FPS loss), synthetic 60 FPS light-load AC check (`0.0%` shed, `0` switches), **796/796** unit & idle-GPU hardware tests + **4/4** `--verify-*` parity checks PASS, and committed sanitized [r38_kcd2_summary.json](benchmarks/r38_kcd2_summary.json), [r38_clair_summary.json](benchmarks/r38_clair_summary.json), and [R38_VALIDATION_AND_FINDINGS.md](R38_VALIDATION_AND_FINDINGS.md). Existing model bundles work without reconversion.

## [r37 Downforce](R37_RELEASE.md) · 2026-12-30

- **Background-Thread Oryon Optical Flow (`--vk-shed-cpu-steps`, Default ON) — `−21.5%` UE5 / `−9.5%` CryEngine Panning Error, `0` Extra GPU Batches:** Step 2 flow dissection proved running the `0.20 ms` GPU flow-step as a 2nd `VkSubmitInfo2` batch (`subs[1]`) with `stepDoneSem` on saturated Adreno Node-0 cost *KCD II* `−6.48` game FPS (`recon > 10 ms` `15.4% → 31.3%`) even with catch-up disabled. Added `AsyncCpuStepWorker` (`~0.10 ms` NEON L0 extract on caller + post-present idle-window early kick + `~0.82 ms` p50 off-thread 3-level SAD + `16 KB` host-coherent SSBO ring directly into `flowCatchupPipe`, `--no-vk-shed-cpu-steps` opt-out, bit-exact parity + reset verified): cuts moving-tile panning error **`−21.48% [−23.16, −19.79]`** in *Clair Obscur* (`0/7` primary regressions; `−14.95%` / `0/32` on Pure Vulkan) and **`−9.48% [−13.35, −5.61]`** in *KCD II* (`0/32` regressions; `−10.76%` on Pure Vulkan).
- **DX12 Node-1 Compute Preferred Over Tier-2 (`--vk-dx12-input auto`, `0` Backoffs) & Framewarp Power-Gate Shedding Fix:** Updated `--vk-dx12-input auto` to keep healthy DX12 compute active ahead of Tier-2 single-submit even at `>= 42 FPS` and retuned post-shedding backoff to `max_miss_rate = 30%` / `max_service_p50_ms = 7.5 ms` (`--vk-dx12-input off` remains Pure Vulkan). On frozen `e9c8c69` (`228/228` live AC arms `VALID`, `0` faults, `0` backoffs across all frozen runs): *KCD II* **30 s `7a`** passed **7/7 primary + 3/3 picture** (`99.3%` DX12, `+2.03` fresh/s, `−47.1 ms` age95, `−37.8 ms` cAge95, `11.7 ms` pickup; **90 s `7b` failed 2 of 7**: `dispFPS −1.47`, `J/disp +0.043` vs Pure Vulkan's 98.7% Tier-2 while cutting `age95 −45.9 ms`); *Clair Obscur* passed **7/7 + 3/3 picture** on `7a` and **7/7** on `7b` (`98.7–99.6%` DX12, `2.38 ms` pickup, `+6.83` fresh/s, `−68.2 ms` age95, beating DX12 Overlap on `fresh/s`, `age95`, `cAge95`, `gap95`, and `gpu_w` while DX12 wins `game_fps`). Fixed `--vk-contend-shed-flow` to remain active whenever `--vk-framewarp` is vetoed or power-gated (`> 45 W`), recovering **`+7.31` game FPS** and `−54.2 ms` cAge95 when `--vk-framewarp` is left on in heavy games.
- **Universal Motion-Match Evaluator (`--eval-motion-match`), 6-Stage Pure-Vulkan Forensics & Step 6 DX12 Foveate Audit:** Added opt-in post-alignment `--eval-motion-match` (exact drawn frame `t` `umaProxy` on Vulkan) + foreground-guarded `--camera-macro orbit` + 6-stage `pickup_breakdown` telemetry proving Adreno Node-0 `gpu_queue_wait_ms` (`29.28 / 90.62 ms` UE5, `10.68 / 65.65 ms` CryEngine) holds `93.3%` of Pure Vulkan's pickup delay on Windows driver `32.0.187.1`. Kept `--dx12-foveate-area` ON by default after Step 6 *KCD II* `2x_512_640` measurement on the `e27fa35` shader (`−1.01` game FPS / `−0.96` dispFPS / `+0.025` J/disp trade for `−92.2%` edge shimmer suppression), verified **5/5** idle-GPU Adreno/WARP sanity suites + **4/4** `--verify-*` parity checks, and committed full sanitized JSONs (`docs/benchmarks/r37_kcd2_summary.json`, `docs/benchmarks/r37_clair_summary.json`) and [R37_VALIDATION_AND_FINDINGS.md](R37_VALIDATION_AND_FINDINGS.md). Existing model bundles work without reconversion.

## [r36 Active Aero](R36_RELEASE.md) · 2026-12-29

- **Contention Flow-Step Shedding (`--vk-contend-shed-flow`, Default ON) — `+9.02` Game FPS in *KCD II*, Cliff Eliminated in *Clair Obscur*:** Hardware GPU timestamp isolation (`r36_step4_isolate_640`) proved *KCD II*'s missing Vulkan FPS came from GPU flow-step compute + `flowCatchup` stalling `17.15%` of draws past `10 ms` (`gpu_draw` p90/p95 `38.51 / 40.96 ms`, doubling compose `3.92 → 1.83 ms`), while disproving the Tier 2 gate starvation hypothesis (`r = -0.71` in Step 0; `nogate −2.59` FPS / `block +1.70` FPS in Step 3). Suspending GPU flow steps while Tier ≥ 1 contention is active (`--no-vk-contend-shed-flow` opt-out, zero rebuilds, Oryon motion warp intact) dropped `gpu_draw` p90 **20.4×** (`1.89 ms`) and p95 **20.6×** (`1.99 ms`), passing **7/7 ALL IMPROVED** in *KCD II* (`+9.02` game FPS [`42.86`], `+8.49` confirmed dispFPS [`42.58`, tied with DX12's `42.26` at `+0.33 (−0.31, +0.97)`], `+7.44` fresh/s, `−60.9 ms` age95, `−83.4 ms` cAge95, `−23.2 ms` gap95, `−0.285` J/disp [`1.160`, beating DX12's `1.192` at `−0.028 (−0.046, −0.009)`]) AND crushing *Clair Obscur*'s r35 `75 ms` `gap_p95` cliff (`74.98 → 50.75 ms`, `pace_wait_p95 36.47 → 0.005 ms`, **7/7 ALL IMPROVED**; frozen `9ecbc76` `7a` & `7c` both **7/7 PASS** with `2.21 ms` pickup and `0` backoffs over 20 min sustained `7b`).
- **Zero-Sort O(1) Telemetry Hot Path, Honest Gate Cadence & Adaptive `--vk-pace-before-capture auto` (Default ON):** Removed per-frame 4–8× sorting from `dx12_input_stats()` and `present_pacing_stats()` via lock-light O(1) counters (`fast_stats()` `0.000011 ms/call`, **5,871–9,838× faster** on X2; pacing counters `0.000005 ms/call`) and RAII pre-reset snapshots (`VkStatsScopeGuard`); fixed Vulkan Tier 2 gate FPS to adjust source capture timestamps by `(dropped + 1)` and log `vk_gate_fps_p50` + tier/single-submit/long-gap telemetry; promoted pure O(1) `w=240` `--vk-pace-before-capture auto` (`15% on / 8% off` `wait > 5 ms`, runtime toggle verified `16/16` exact waits on Adreno; `--no-vk-pace-before-capture` opt-out), which engages on 6/6 *KCD II* blocks (`79–89%`) while staying `auto(off)` (`0.0%`) on 100% of *Clair Obscur* blocks.
- **DX12 Continuous Box-Area Foveation (`--dx12-foveate-area`, Default ON) & Committed Sanitized Benchmark JSONs:** Ported per-cell foveated area box filtering to DX12 Overlap (`--no-dx12-foveate-area` opt-out; `−92.2%` edge shimmer, `max_diff <= 0.000815`) and halved its Adreno GPU delta (`−44%` on `2x_512_640` [`+1.24 → +0.70 ms`], `−55%` on `1x_512→384` [`+1.41 → +0.63 ms`]) via a single 1..4-rect loop in `sampleMidBoxDx12`. Committed full sanitized per-game benchmark JSONs (`docs/benchmarks/r36_kcd2_summary.json`, `docs/benchmarks/r36_clair_summary.json`) and [R36_VALIDATION_AND_FINDINGS.md](R36_VALIDATION_AND_FINDINGS.md) with full disclosure of every `REGRESSED` and `INCONCLUSIVE` result. Existing model bundles work without reconversion.

## [r35 True Clock](R35_RELEASE.md) · 2026-12-28

- **Early DX12 NPU Pickup (`2.63 ms`) & 100% GPU End-Timestamped DX12 Timing:** Arm the DX12 NPU observer at the top of `present()` *before* `vkWaitForPresent2KHR` (single delivery pair, present-thread-only `Slot` writes, early-return lease safety; 6/6 `fifo_wait2` delayed-present Adreno cases PASS), bringing *Clair Obscur* Async `npu_pickup_p50` down to **`2.63 ms`** (`<= 3.5 ms` target, matching DX12 Overlap's `2.62 ms`) and passing **7/7 primary** in 7a (`+3.80 fresh/s`, `−56.7 ms` `age95` [`62.5 ms`], `−60.4 ms` `cAge95`, `gap95 +0.09 ms`). Replace CPU first-look DX12 timing with `queue_->GetClockCalibration()` GPU end-timestamps (**`18,878 / 18,878` [100.0%]** live jobs hardware-clocked, `0` fallbacks; `<= ±0.06 ms` drift across 0–20 ms hold-backs on Adreno X2-90), excluding post-wait fallbacks from `Dx12ServiceBackoff` and guarding Pure Vulkan's `!drawClock` proxy fallback.
- **Two-Game Calibrated Self-Backoff & Bounded Re-Probing:** Add explicit `Active / BackedOff / Reprobing` states with brief ~1.5 s re-probes (`30 s → 60 s → 90 s` escalation, `<= 5%` cumulative probe-duty cap) and calibrate strictly from both games' GPU-stamped distributions (`window_size=120`, `min_window_frames=80`, `max_miss_rate=9.5%`, removing a tested `p95` trigger that false-tripped on UE5 engine stutters): *Clair Obscur* 7b stays **`99.7%` active (`bo=0` on 3/4 150 s blocks)** while *KCD II* Async (`14.3–17.3%` real misses, `−1.93` game FPS when forced on) cleanly chooses Pure Vulkan (**`auto chose off`**, `2.4%` duty, `0/22` regressions). Keep `--vk-dx12-input auto` active in Sync mode (retaining `+7.38` dispFPS / `+6.86` fresh/s / `−10.8 ms` gap95 / `−0.30` J/disp in *KCD II* Sync at a disclosed `−2.76` game FPS / `+13.4 ms` cAge95 trade, and 7/7 wins in *Clair Obscur* Sync).
- **Opt-In `--vk-pace-before-capture`, `~27–29 ms` Wait Root Cause, Fixed Pass Gates & Hardening:** Add Async-only `--vk-pace-before-capture` (default OFF; responsive 10 ms sliced wait, zero WGC surface held during wait, zero double-waits): passes 7/7 in *KCD II* (`+2.77` game FPS, `−37.7 ms` `age95`, `svc95 34.9 → 4.80 ms`), `INCONCLUSIVE` in *Clair Obscur* (`0.0–0.4%` newer frames) → kept default OFF per two-game gate. Solve the `~27–29 ms` wait cliff (`fifo_wait2` vs `real_ptd_p95` at 26 FPS; Option B confirmed `fifo_wait2` default for tighter `real_ptd_p95` and `--vk-present-mode fifo` opt-in for lowest `gap95`). Replace A/A noise waivers with fixed `3% / 3 ms / 5 ms` limits (`INCONCLUSIVE` never passes), add symmetric DX12 `admission_wait` & `Single::Super640` validity support, sweep non-front WGC leases past stuck DX12 jobs, deduplicate stuck-job cooldowns, audit r34 docs & `1x 640+` (`+8.0%`/`+13.4%` center HF on V81, near-zero live Sync cost), and archive full results in [R35_VALIDATION_AND_FINDINGS.md](R35_VALIDATION_AND_FINDINGS.md). Existing model bundles work without reconversion.

## [r34 Green Flag](R34_RELEASE.md) · 2026-12-28

- **Stall-Free Windows Vulkan `--vk-dx12-input auto` Across Two Engines (`174/174` Live AC Arms VALID, `0` Faults, `0` Timeouts):** Replace the mutex-held DX12 wait with lock-free per-thread events + fence re-check (4/4 WARP concurrency Cases `A–D`), split draw-view vs NPU-job slot state with safe WGC capture leases and a 1-job in-flight cap, and add a **`4 ms` bounded Async DX12 draw wait (`--vk-dx12-async-wait 4`)** (`99.0%` hit rate, reducing r33's Async `gap95 +6.35 ms` to `+1.44 [−3.92, +6.79] ms` [`INCONCLUSIVE` under r35's fixed 3 ms limit, with sporadic `~29 ms` FIFO waits still firing on `2/6` blocks] while holding **`−36.6 ms` `age95` / `−39.1 ms` `cAge95`** in UE5 *Clair Obscur*). Add live-state contention policy + `[34, 42] FPS` Tier-2 hysteresis + `5 s` Tier-2 FPS dwell + `alpha = 0.10` harmonic FPS EWMA + Async `Dx12ServiceBackoff`, crushing CryEngine *KCD II* flapping (`18–21× → 1/1`) by having `auto` step aside to Pure Vulkan after a ~1.5 s probe (`4.4%–6.0%` DX12 share in 30 s arms; r34's `24.6 ms` service reading also included a `20.2 ms` post-present-wait timer bug fixed in r35), while *KCD II* Sync Vulkan gains **`+5.24 fresh/s`**, **`+6.04` confirmed FPS**, and **`−0.23 J/disp`** at a **`−1.95 [−3.09, −0.81]` `game_fps` (`REGRESSED`)** tradeoff. Keep `Auto → DX12 Overlap` as the Windows default (DX12 untouched) and `--vk-dx12-input auto` enabled without X1 gating (`--vk-dx12-input off` for Pure Vulkan).
- **`1x 640+` Super-Foveation (`800×450` Effective Center on Native `640` Filter) & Adreno Small-Box Fix:** Add `Single::Super640` (`640+` in the `1× Sync` Foveation row; `--foveate 640+` / `800`), running the native `640×360` Hexagon V81 graph at **`800×450` effective center** (`1.25×` linear / `+56%` center pixel density; `720×450` on 16:10 `2880×1800` reclaiming all 64 letterbox columns). Add a subgroup-uniform exact paired-bilinear fallback in `vk_apex_proxy.comp` for `< 2.45 px` footprints to eliminate Adreno `OpImageBoxFilterQCOM` small-box quantization bias (`10.6×` cleaner `hdr_foveated_area_640_to_800` proxy RMS `0.001917 → 0.000181`, `0` ION diffs, `< 1` FP16 ULP).
- **Conspicuous Emerald Reactor Glow, Tray Corner Status Dots & Governor/Portability Polish:** Dynamically synthesize per-pixel-alpha tray icons (`overlay_tray.hpp`) with glowing neon-emerald green rings + glowing green bottom-right dot when running and unlit rings + matte grey corner dot when paused/FSE/setup; update the top-left HUD emblem (`panel_strips.hpp`) so **only** the green concentric rings blaze emerald when Effect is ON (`0.00%` CPU timer overhead) and nothing glows when OFF; narrow Async Auto Quality thermal hold to verified Cool-state `cold_qnn_ms` baselines; fix dashboard present-mode timing readout; add Vulkan 1.3 `subgroupSizeControl` (`req=64`) + `gl_NumSubgroups != 1u` mobile/Android guard; log per-frame `dx12_wait_ms` / `present_wait_ms` / `acquire_ms` and wire A/A noise floors + `auto` activation validity into `bench_r32_live_ac.py`. Existing model bundles work without reconversion.

## [r33 Zero Drift](R33_RELEASE.md) · 2026-12-28

- **Calibrated GPU Draw Timing & `--vk-dx12-input auto` Windows Vulkan Default:** Replace slot-reuse draw timing (~3 frames late, causing false Tier 2 at idle) with a platform-neutral calibrated GPU clock (`native/vk_clock.hpp`, `0.01 µs` dev + timeline-semaphore fallback; idle draw drops `45–94 ms → 0.33–0.70 ms`, Tier 0 across 24/60/120 FPS). Harden `--vk-dx12-input auto` (`500 ms` dwell, `CopyReadback` lock, dedicated `compactHostImg`, bounded pre-acquire / `120 ms` Sync / `150 ms` observer waits, and seamless inline Pure Vulkan fallback on init/timeout/device-loss in both Async & Sync — `5/5` fault cases `0.000000` RMS) and promote it to the **Windows Vulkan default** (opt-out `--vk-dx12-input off` for Pure Vulkan; non-Windows stays `off`). In 6-block live *Clair Obscur* (`fifo_wait2`, `36/36 VALID`, `0` faults, `0` timeouts): Async `1x_640` cuts `age95` **`−43.3 ms`** and display-confirmed `cAge95` **`−43.0 ms`** (`+3.11 fresh/s`, `−19.5 ms` pickup, `game_fps` within noise; `gap_p95 +6.35 ms` trade-off), and Sync `1x_384` cuts `age95` **`−52.8 ms`**, `cAge95` **`−21.6 ms`**, and `gap_p95` **`−32.0 ms`** while lifting confirmed FPS **`+1.57`** and cutting `J/disp` **`−0.17`**.
- **Portable Zero-Subgroup Proxy & `--foveate-area` Default ON:** Verify `COMPUTE_BIT` + `VOTE|BALLOT|ARITHMETIC` + `subgroupSize >= 64` before enabling subgroup box filtering, add zero-subgroup-capability `vkApexProxyBoxNoSubgroup` / `vkApexProxyFallback` SPIR-V builds (`[]` subgroup caps, verified under `--vk-base-tier` at `rms = 0.000325`), and promote **`--foveate-area` to default ON** (`--no-foveate-area` opt-out; `−92.4%` edge shimmer, `+0.078–0.090 ms` GPU). Live 6-block `fifo_wait2` retest on *Clair Obscur* `2x_512_640` confirmed **`−11.4 ms` `age95`**, **`−5.0 ms` `gap95`**, and **`−0.47 W` NPU** (replacing the withdrawn r31 `−41 ms` claim).
- **Trustworthy 6-Block Telemetry, Real-ID Framewarp Pacing, Live SoC Governor & Present Modes:** Add 1:1 per-frame PresentMon QPC join, real GPU proxy & NPU lifecycle stamps, strict missing-key failure, and 6-block A/A `SDC95` paired CI stats (`scripts/bench_stats.py`); separate `--vk-async-present-mode` / `--vk-sync-present-mode` (both kept `fifo_wait2` after `36/36 VALID` live WSI proof: `0.01 ms` Sync wait, `−13.8%` Async / `−4.2%` Sync drops) with `fifo_fence2`/`fifo_fence1` fallback; isolate real `presentId` pacing from interleaved Framewarp fills + tighten strict-FIFO fill cutoff; evaluate `soc_governor::arbitrate()` once/frame and wire Async Auto Quality, Sync Auto Quality, Vulkan Framewarp, and UI consumers; persist only `Pass`/`ParityFail` in the Vulkan Sync self-check cache (with idle startup pre-check); display live active present mode in the dashboard. Existing model bundles work without reconversion.

## [r32 Photo Finish](R32_RELEASE.md) · 2026-12-27

- **Vulkan Paced FIFO (`fifo_wait2`) Default & PresentMon Display Confirmation:** Replace `FIFO_LATEST_READY` with `VK_PRESENT_MODE_FIFO_KHR` + `vkWaitForPresent2KHR` depth 2 (`--vk-present-mode fifo_latest|fifo|fifo_wait2|fifo_wait1`, default `fifo_wait2`), eliminating `11.6%` steady-state drops in live *Clair Obscur* (`37.0%` on contended 60 FPS) down to **`0.0%`**, lifting Pure Vulkan confirmed FPS **`+14.3%`** (`20.54 → 23.47 FPS`, matching DX12 Overlap), raising game FPS to `22.90`, and cutting energy per confirmed display **`−13.3%`** (`2.491 → 2.159 J/disp`).
- **Refresh-Phase Framewarp, QCOM Box-Area Foveation & Vulkan Sync Overlap:** Add DWM vblank midpoint snapping + pre-acquire abort to `VkSlipPacer` (`49.85 → 52.03` confirmed FPS, `−50%` midpoint p95 error, `0` displaced real frames, `−41.7% J/disp`), opt-in `--vk-framewarp-foveate` for 2× Async foveation (`30.02 → 40.18` confirmed FPS), opt-in `VUID-06990` `--foveate-area` (`−92.4%` edge shimmer, `+0.08–0.09 ms` GPU), opt-in 3-slot `--vk-sync-overlap` (`+34.4%` fresh/s at 60 FPS, `+3.4%` / `−3.7 ms` age95 in *Clair Obscur*), and opt-in `--vk-dx12-input off|auto|on` (`default: off`, Pure Vulkan untouched; with FIFO beats DX12 Overlap in Async `1x_640` at `20.64/s`, `86.0 ms` age95, `2.140 J/disp`, `49.5 W` and cuts Sync confirmed age95 `−70.5 ms`).
- **Governors, Thermal Honesty & Telemetry:** Add FPS-aware Async Automatic Quality (`1x_640` holds at 27–30 FPS, `0` oscillation), cached driver self-check for `--auto-vk-sync` + `Vulkan → DX12 Sync → CPU Sync` fault cascade, rolling-median 2 W watt-savings guard + data-driven revert of `--thermal-relative-caps` to default OFF after `< 0.3 W` Hot savings in *Clair Obscur*, unified `SocGovernor` priority arbiter, Modern Dashboard live pipeline readout, `--trace-lifecycle`, PresentMon `VALID/INCONCLUSIVE/FAILED` gates, and the r32 memory-traffic ledger. Existing model bundles work without reconversion.

## [r31 Full-Grid Parity](R31_RELEASE.md) · 2026-12-27

- **Full GPU Feature Parity across DX12 Overlap, DX12 Matched Sync & Vulkan 1.4 Apex:** Add GPU Foveation across all three GPU paths (30 s mirrored ABBA in *Clair Obscur* confirmed **`−21.7 / −14.4 ms`** Age50/95 on DX12 Overlap `2x_512_640 → 2x_384_640`; the earlier 12 s single-order r31 `−41.1 ms` Vulkan Async claim did **not** reproduce in r32 ABBA [`94.0/131.8 → 94.5/137.1 ms`] and is withdrawn pending a 6-block `fifo_wait2` retest), hardware GPU Neural X-Ray (`Delta` & `AO-Bounce Heatmap`), Automatic Quality with GPU preset hysteresis, borderless game auto-lock, and DX12 Matched Sync support for Neural History, Image Tuning, Split View (1–4), and SDR (default ON).
- **Vulkan 1.4 Apex Matched Sync & Look Presets:** Ship full HDR, SDR, and Foveated Vulkan 1.4 Matched Sync (`57.0 fresh/s` at 60 FPS AC, `--verify-vk-sync` `0` ION diffs), opt-in `--auto-vk-sync` (`Vulkan Sync → DX12 Sync → CPU Sync` fault cascade; DX12 stays `Auto + Sync` default after live *Clair Obscur* ABBA), opt-in `--vk-sync-ion-lift`, live `Standard` / `Natural` / `Cinematic` Look Presets + Tone/Structure sliders, and `--foveate` / `--neural-history` / `--look-preset` CLI flags.
- **Three AC-proven default-ON promotions (with `--no-*` opt-outs):** Promote `--sync-overlap` (`+22.1%` fresh/s, `−16.6 ms` Age95 on `2x_320_384`), `--thermal-relative-caps` (`85%` Warm / `65%` Hot preset-relative Async caps, `0.00 ms` Cool overhead), and `--vk-adaptive-contention` with a harmonic-`dt` `>= 40 FPS` Tier-2 gate (`+17.4%` FPS / `−19.4 ms` Gap95 under 100% 3D contention, `0` unloaded false triggers, and `−24.5 ms` Age95 / `−10.4 ms` Gap95 in live *Clair Obscur*).
- **Unified Modern Dashboard & Vulkan Framewarp fix:** Fold every legacy Classic submenu natively into the Modern Dashboard (`Image`, `Quality`, `System`, `Diagnostics`), fix White Point Auto `10.0% → 100.0%` readout, wire opt-in `--vk-framewarp` to obey `Framewarp: Auto`, and fix the fill wall-time cooldown bug (`21 → 259` fills, `28.7 → 50.1 FPS` effective display cadence at `20.7 W` SoC). Existing model bundles work without reconversion.

## [r30 Zero-Copy Chain](R30_RELEASE.md) · 2026-12-26

- **DX12 Overlap (`Auto` default):** Add native Adreno TBDR Tier-1 `BeginRenderPass(DISCARD)`, Direct-queue compute motion flow (`csFlow`), cached swapchain RTVs, batched `ResourceBarrier` arrays, root-signature visibility flags, `CREATE_NOT_ZEROED`, shader bytecode caching, and opt-in `--dx12-defer-join` / `--dx12-host-grid` (`−26.8%` CPU submit, `−8.3 ms` correction age in *Clair Obscur*, `0` pixel diffs).
- **Vulkan 1.4 Apex:** Add zero-copy Direct WGC import (`−41.5 MiB` staging copy), ticketed generation-token ION ring (`1.5M` steps, `0` overlaps), spec-compliant external-host mapping + live `GPU → ION → Hexagon V81` coherency self-check, TP L1 `SAMPLED_IMAGE` reconstruct (`−14.0%` Full-GMEM GPU), non-freezing fault recovery (**3/3 live in *Clair Obscur***), live/prefs Vulkan-to-DX11 fallback fix, opt-in zero-history `--vk-framewarp` and `--vk-adaptive-contention`, and Vulkan 1.3 `--vk-base-tier`.
- **Promoted visual, motion & stability defaults:** Hardware QCOM v1 frame-to-frame motion chaining & GPU catch-up on Vulkan (`95.8–99.0%` color-check pass rate in *Clair Obscur*), elapsed-time anti-flicker (`−79.1%` shimmer), unified bright-area White Point + `0.0005` tracker deadband + 4-axis `thin8` Text-Only HUD Guard + dark-preserving Surface Lock luminance balance, automatic Matched Sync driver self-checks, target-scoped Exclusive Fullscreen stand-down with 2-second auto-resume, and Sync Hot 2 W watt-savings guard.
- **Backend & repo cleanup:** Retire legacy pre-Apex Vulkan (`async_vulkan.cpp` + companions), legacy Student V7/V8 engines, the UI `DX11 Hybrid` picker entry (`Auto` · `DX12` · `Vulkan` · `Compatible`), retired r27/r29 lab flags, and 20 unreferenced legacy experiment scripts (`−7,740+` lines). Existing model bundles work without reconversion.

## [r29 Vulcan Prism](R29_RELEASE.md) · 2026-12-25

- Ship console-grade **Vulkan 1.4 Apex** backend with `15.625 MiB` on-chip Adreno GMEM residency, hardware `textureBoxFilterQCOM` proxies, `FIFO_LATEST_READY`, and bit-exact **Zero-Copy Adreno → Hexagon V81 ION Lift** (`0 / 12,091,392` diffs).
- Overhaul HUD & Loupe with a 3D raytraced ruby crystal X, `1.5×` larger Q6 optical Loupe with flat emerald-cut prism bevels, procedural IQ-Simplex fire/sparks unfold and smoke fold VFX, Snapdragon X (V73) Preview defaults, and Exclusive Fullscreen stand-down tray alerts.

## [r28 Apex Lock](R28_RELEASE.md) · 2026-12-24

- Upgrade asynchronous motion tracking with multi-layer consensus, color-guided disocclusion fill, and continuous two-band blending, keeping Preset B `1x_640` Async + Framewarp Auto as the Snapdragon X2 default.

## [r27 Launch Control](R27_RELEASE.md) · 2026-12-24

- Add [Matched DX12 Sync](../QUICKSTART.md#matched-dx12-sync) for supported fixed A and B presets on the tested X2 HDR profile. Keep Async as the startup mode.
- Keep the original HDR image and color guide on Adreno. On B 320 → 384, return a 672 KiB correction and switch to shared input memory when repeated late pickups justify it.
- Give real frames priority as power rises, protect HUD history in Framewarp Auto and share loupe conversion work across CPU workers.
- Add opt-in recovery tests and display audits. Keep early draw submission, two-layer motion tracking and alternative power policies in the [timing lab](R27_GROUND_EFFECT.md).

## [r26 Slipstream](R26_RELEASE.md) · 2026-12-23

- Enable [Framewarp Auto](R26_SLIPSTREAM.md) in DX12 Overlap for steady 30 FPS camera pans on the tested 120 Hz HDR Adreno X2-90 profile. Save Auto or Off in Motion, or override it for one launch.
- Add Framewarp to Compact and a one-click lens fold to both headers. Refresh the glass on incoming frames, including small changes between signature samples.
- Reuse the capture and compact neural input for motion. Check real-frame display confirmation, queue pressure, motion agreement and power before drawing an extra view.
- Add display timing, energy, resize, fallback and pixel replay checks. Existing bundles, Sync, standalone generation and the Vulkan research player retain their own paths.

## [r25 Split Times](R25_RELEASE.md) · 2026-12-23

- Add external [Vulkan Framewarp trials](R25_FRAMEWARP.md) for original-frame guides, variable cadence, regional motion and adaptive spatial selection. Test competing estimators on identical input and count confirmed displays separately from predictions.
- Add hardware area-filter checks, a live QCOM box proxy trial and optional Catmull–Rom projection. Keep the regular DX12 Overlap area path and existing model bundles.
- Bound optical-flow diagnostics after an execution timeout and document [Clair Obscur cooperation compatibility](R24_COOPERATION.md). No game installation is needed for these Vulkan tests.

## [r24 Clean Air](R24_RELEASE.md) · 2026-12-22

- Promote 2-pass Candidate B area-averaged proxy (`csAreaMid` -> `720×450` L2 `midTex` -> `areaProxy`) to default on DX12 Overlap (`--no-dx12-area-proxy` / `4tap` opt-out), cutting Hexagon V81 sub-pixel edit flicker `-48.97%` / `-33.21%` and running faster than 4-tap both offscreen and on live *Clair Obscur* HDR frames, with opt-in `--dx12-wide-refine` (`±8`) and `--dx12-discard`. See [the area-proxy and wide-refine study](R24_AREA_PROXY_AND_WIDE8.md).
- Fix partitioned-graph (`g_640`) post-cut async starvation, retire aborted partition sequences so `--self-test` and `--verify-sync-async` parity waits never hang, fix the blank `1x_640` lens when Effect is off, and roll back partial ION edge allocations cleanly to `bind_raw`.
- Harden onboarding, SDK lookup, launchers, and CI: warn and record unknown DLSS 5 SHA-256 hashes with bounded PE resource walks, fail strictly on invalid explicit `--qnn-sdk` paths, verify weight topology before reporting a DLL ready, harden `.cmd` / `HexEn.ps1` special-character paths and pip-less `.venv` repair, add `windows-11-arm` CI with pinned `llvm-mingw`, add the paired FP32-reference fidelity gate, and update 8-stage A640 and neutral anti-cheat docs.
- Record r21–r24 GPU contention and visual studies: [async Vulkan](R21_ASYNC_VULKAN.md), [Vulkan LPAC](R22_VULKAN_LPAC.md), [HAGS / inbox dynamic priority / x64 inline fixture](R23_GPU_CONTENTION_PROBES.md), [correction-plane no-go closeout](R24_CORRECTION_PLANE_NOGO.md), autotuner `--gpu-load` / `--slack-eco` / `--gpu-sched-lab` arms, and live *Clair Obscur* `off` vs `blit` vs `overlap` telemetry. Existing model bundles work without reconversion.

## [r20 Power Band](R20_RELEASE.md) · 2026-12-21

- Add quick manual detail and update-rate choices, clearer status marks,
  compact Diagnostics and whole-SoC millijoules per fresh correction.
- Defer measured V81 single-transform regressions before graph preparation.
  Restrict forced final and compute resolve to historical benchmarks and
  remove non-exact DXC variants from the candidate pool.

- Use Hybrid GPU on eligible single and paired grids in SDR and HDR.
  Reuse unchanged lighting uploads. Existing models work without conversion.
- Keep Auto on DX12 Overlap. The dedicated final draw and cadence selector
  remain timed trials. [See the game and synthetic results](R20_DISPLAY.md).
- Compare fresh corrections per joule with interleaved bypass measurements.
  Keep duplicate controls separate from the original baseline and skip
  previously rejected proposals in the [profile-guided search](R20_PROFILE_GUIDED_ENERGY.md).
- Test independent DX12 list groups with the opt-in cooperative helper.
  Report control and candidate timeouts separately. Separate shader routing
  from display evidence when the overlay event stream is missing.
  The portable package now includes the required graphics benchmark sources.

### Included in r20 · Team Orders (r16 and r17)

- Measure capture-ready to displayed latency and separate CPU Present,
  pending GPU work and the final display wait. Compare experimental DX12
  schedules and replay camera motion on a synthetic scene offline.
- Opt into bounded submissions in a cooperative DX11, DX12 or Vulkan
  renderer. The existing player continues to use Overlap where eligible.
- Screen mirrored GPU scheduling studies locally by machine and workload.
  Validate offscreen challengers against the displayed path before use.
  See the [release notes and lab manual](R17_COOPERATIVE.md).
- Existing bundles still work. No extra driver, hook or player preference
  is needed. Vulkan tools are optional for developers.

## December 21, 2026 · Portable r15 Double Clutch

**The pit crew found time between frames.** Auto and DX12 start a ready
lighting job while the swap chain is busy. Press Insert and open System
to see the active renderer. Choose DX11 or Compatible to roll back.
Existing r14 model folders work without conversion.

- The native pipeline panel puts the controls beside their processing
  stages. Diagnostics → All controls opens the detailed tabs. Standalone
  frame generation has a separate view and still runs without weights.
- [DX12 Overlap](R15_PIPELINE.md#choose-a-rendering-path) uses direct
  window capture, split graphics or asynchronous compute for the two
  neural inputs and a guarded wait for a presentation slot. Unsupported
  settings retain their DX11 paths. Snapdragon X Preview stays on Compatible.
- In the [six-run Clair Obscur confirmation](R15_PIPELINE.md#clair-obscur-admission-and-source-starvation),
  p95 correction age was 56 ms with Overlap and 106 ms with Adaptive.
  Long display intervals remain possible. Motion extrapolation during
  missing captures stays in synthetic replay.


## December 19, 2026 · Portable r14 Slip Angle

**For players.** Try `HexEn-FrameGen.cmd` for standalone interpolation
without weights. For neural lighting, bring your existing model folders.
Fresh Preset B settings use two passes at 320 → 384 and 1.35× Boost
on Snapdragon X2. Snapdragon X Preview gets a single 384 pass at
1.75× Boost. Start in Async with Quality. Try Half+ from Capture.

- Added [Half+](R14_HALF_PLUS.md) to the Neural rate cycle. It targets
  alternating enhancement and motion warp, with early refresh on change.
  The CPU ranks unresolved tiles for the optional V81 model, packs a
  maximum of 512, rejects late results and backs off after repeated misses.
- The [Snapdragon compatibility profiles](SNAPDRAGON_COMPATIBILITY.md)
  filter mismatched models and gate Capture controls using the accelerator,
  driver, texture support and presentation queue. The read-only probe also
  reports CPU instruction flags and D3D11 format support.

- Standalone and Sync midpoints now detect centered camera roll from
  the source pair and validate it on small blocks. Stationary content and
  independently moving regions can keep their existing local matches.
  The [V81 comparison](R14_FLOW_PORTS.md#native-integration) includes
  packed SME correlation and timing-only Clair Obscur runs.
- Added a [pretrained motion lab](R14_FLOW_PORTS.md) for RIFE Lite,
  NeuFlow v2, FastFlowNet and IFRNet-S on V81. It compares generated
  midpoints with the native matcher and tests a cheap rotation check.
  The player keeps its existing matcher. Supply checkpoints locally.

- [Standalone frame generation](../QUICKSTART.md#standalone-frame-generation)
  runs without imported weights on a WGC window or monitor. Use
  `HexEn-FrameGen.cmd` or `--frame-gen-only`.
- [Experimental V81 motion refinement](R14_FRAME_GENERATION.md#learned-motion-on-v81)
  is available via `--htp-motion` for standalone and Sync midpoints
  and lower-rate Async effect prediction. Train the small model locally
  on generated data. The optional
  matcher now verifies [integer pans](R14_FRAME_GENERATION.md#motion-preparation-and-clair-obscur)
  per tile, rejects unusable corrections earlier and packs sparse
  midpoint requests into the smaller graph.
- [Repeating textures and fractional pans](R14_MOTION_AND_ACCELERATORS.md)
  now use a shared camera estimate, quarter-pixel midpoint sampling and
  local validation in both ordinary and learned frame generation. Includes
  offline SME and Hexagon benchmarks and a Windows video capability probe.
- [Frame generation experiments](R14_FRAME_GENERATION.md) keep finished
  Sync interpolation separate from Async effect prediction. Both default
  off. The timing lab now separates time to GPU completion from the
  remaining delay before a reported display.

- [Clair Obscur checks and learned confidence study](R14_CLAIR_AND_CONFIDENCE.md)
  cover both automatic compositors. Hybrid computes visibility with a
  verified NEON interior loop. The learning experiment stays offline.

- [Neural rate and Prediction](../QUICKSTART.md#neural-rate-and-prediction)
  are session controls for manual Async with Local motion. Quality is the
  default. Adaptive exposes optional Prediction. Fixed ratios remain in the
  test harness. Existing bundles work unchanged.
- Output Auto prefers exact-size opaque DXGI for eligible HDR windows,
  including CPU composition. Compatible selects the padded CPU path. Fresh
  setups start in Native mode. Saved Fast preferences remain in effect.
- Hybrid checks motion against the newest GPU capture and excludes
  invalid guide samples before blending. The CPU compositor refines
  accepted pans on Preset A 448 and 320 → 384.
- [Replay, live pacing and power results](R14_EFFECT_GENERATION.md)
  distinguish a fresh correction from a display update. Two-keyframe
  prediction remains experimental.

## December 18, 2026 · Portable r13 Pit Crew

**For players.** Start with the familiar CPU compositor. For an HDR game
window, try [Hybrid GPU](../QUICKSTART.md#hybrid-gpu) in Capture. The
optional [opaque presenter](../QUICKSTART.md#opaque-dxgi) is available
from the portable launcher. Reuse your existing unified models.

- Hybrid sends two small input grids to the CPU and Hexagon. Adreno
  reconstructs the full-size output on the current captured image.
  Neural inference stays on Hexagon. The supported pair is 320 → 384.
- Local motion checks camera movement across the frame and discards
  lighting in regions that no longer agree. In four generated horizontal
  pans the mean absolute linear scRGB error fell from 0.002788 to
  0.000694. One vertical control still favored CPU composition.
- Opaque DXGI verifies capture exclusion, drops stale work on focus loss,
  keeps compiled shaders for the return trip and delays allocation of
  two full-frame buffers until fallback. Windows selects the actual
  display route. The tray and normal startup defaults are unchanged.
- In [four one-minute Clair Obscur trials](R13_DISPLAY_LAB.md#opaque-dxgi-candidate)
  on an X2 Elite Extreme, system power averaged 82.20 W opaque and
  84.25 W padded. SoC power was similar. Game event histories under
  opaque coverage were incomplete. Display gaps still reached 125 ms
  in the shorter diagnostic trials.
- The source checkout includes a Windows presentation-manager lab,
  a Vulkan capability probe, synthetic capture and focus tests, and
  separate timing reports for game submissions, overlay submissions
  and display observations. The lab presenter stays outside the regular
  player. V73 remains a community preview.

## December 18, 2026 · Portable r12 Flywheel

**For players.** Async Stall-aware Refresh starts on for Windows Graphics Capture. Existing model folders work without reconversion. New V81 unified conversions use faster A640 and B640 schedules. Sync and DXGI keep their existing pacing. The experimental scheduling switches below are for benchmarks.

### Player changes and engineering results

- [Separated presentation waits from redraw work](GAME_PACING.md#pending-copies-and-redraw-cooldowns) when calculating the Async Stall-aware Refresh cooldown. In five matched Clair Obscur pairs, gaps over 100 ms fell from 11 to five. Gaps over 50 ms increased and correction age rose slightly. Added timing checks for copies still pending after a redraw.

- [Fixed a second 40 ms wait during redraw cooldown](GAME_PACING.md#avoiding-a-second-40-ms-wait) in Async Stall-aware Refresh. Across two matched 20-second Clair Obscur runs per schedule, 80–110 ms overlay gaps fell from 18 to seven. Gaps above 50 ms increased and fresh corrections/s fell slightly. Sync and DXGI are unchanged.

- [Overlapped capture with presentation waits](GAME_PACING.md#overlapping-capture-with-presentation-waits) in the default Async WGC Stall-aware Refresh path. In three matched Clair Obscur passes the 2 ms early wait reduced 100 ms queue timeouts from seven to zero. Overlay gaps over 100 ms fell from 12 to seven. CPU use and the number of gaps over 80 ms increased. Sync, DXGI and the separate adaptive load experiments are unchanged.

- Tested [capture scheduling across GPU load transitions](GAME_PACING.md#controlled-transitions-in-clair-obscur) in Clair Obscur. Neither adaptive policy passed the frame pacing and timeout checks. Added repeatable offscreen GPU bursts, a promotion report and timing details for presentation waits. Standard Stall-aware Refresh remains the default.

- Added [sustained-load capture experiments](GAME_PACING.md#scheduling-capture-under-sustained-load) and timing checks for upload waits. In three short Clair Obscur rounds the adaptive policy delivered 21.66 fresh corrections/s. Heavy load only occurred in a control run. The player default stays unchanged.

- Added a [randomized emergency redraw test](GAME_PACING.md#does-an-emergency-redraw-delay-the-next-correction) that follows the next capture through to an accepted neural correction. In Clair Obscur the median paired difference was +0.40 ms. A follow-up wait optimization only changed five waits in 33 redraws. Both experiments remain benchmark-only.

- Tested [conditional late redraws during continuous camera movement](GAME_PACING.md#continuous-camera-movement-in-clair-obscur). Hybrid reduced overlay p99 but had a longer worst gap than earlier backoff. It remains experimental. Added per-second motion checks and extended the timing recorder's wait for delayed game frames.

- Tested two [adaptive backoff refinements in Clair Obscur](GAME_PACING.md#longer-frame-pacing-comparisons). The late redraw experiment avoided overlay gaps over 100 ms in both 45-second trials but had slower p99 intervals than earlier backoff. Added spike counts, worst gaps and a repeatable session comparison report. Default capture is unchanged.

- Added [capture timing experiments](GAME_PACING.md#waiting-before-submitting-the-next-capture) and measurements that include waits before acquisition. Automatic backoff reduced p95 correction age in four Clair Obscur pairs, with mixed results for long overlay gaps. The default capture schedule is unchanged.

- Restored presentation pacing after a temporary queue timeout. HexEn checks for space without blocking until Windows signals that normal waits can resume.
- Added [Windows scheduler timing](GAME_PACING.md#windows-scheduler-timing-in-clair-obscur) for developers. In Clair Obscur the long waits occurred mostly before GPU dispatch. The standard two-slot presentation policy remains in place.

- Fixed saved game profiles overriding `--sync` and `--async`. Explicit mode choices last for the session or until you change Sync in the panel or with Ctrl+Alt+S. Saving unrelated settings preserves the previous mode.
- Added a [queue marker before CPU composition](GAME_PACING.md#queue-delay-before-upload-in-clair-obscur) and an experimental `--balance-compose` switch. Smaller strips shortened composition in Clair Obscur but increased correction age. The standard schedule remains the default.
- Extended the [GPU timing report](GAME_PACING.md#live-default-and-previous-presentation) with markers before upload and after presentation. Adaptive readback now releases its spare staging texture after sustained congestion and recreates it on demand.
- Added [GPU queue tracing](GAME_PACING.md#gpu-queue-and-surface-readiness) and [refresh during stalled copies](GAME_PACING.md#refresh-during-a-stalled-gpu-copy). With two capture buffers in Clair Obscur, `--readback-stall` cut long overlay gaps from 64 to 13 per nine-second run. It uses more CPU and leaves the underlying GPU delay in place. **Insert → Capture → Stall-aware refresh** starts on for Async WGC. The switch applies across games. Use `--no-readback-stall` for a one-session override.
- Added [Windows capture pool sizing](GAME_PACING.md#windows-capture-buffers-under-contention) with `--wgc-buffers 1|2|3`. One buffer reduced p95 correction age by about 10 ms in Clair Obscur. GPU readback p95 remained near 61 ms. Two buffers remain the default.
- Added an optional [refresh budget](GAME_PACING.md#budgeted-refresh-in-clair-obscur) that spaces out redraws and reuses matching image samples. In Clair Obscur it cut time spent composing extra redraws by 40% versus the original 24 ms refresh. Adaptive readback alone still delivered the most fresh corrections.
- Fixed the missing tray icon for interactive command-line launches. Normal and quiet launches share one player. Launching again reveals the panel. Timed benchmarks stay independent. Direct `--config` launches also select the matching HTP runtime when the launcher has not supplied one.
- Added optional [WGC correction refresh during readback](GAME_PACING.md#corrections-during-readback), whole-resource copies and GPU timing probes. Delayed refresh reduced long overlay gaps on the synthetic load and lowered target FPS. The standalone diagnostic options remain available.
- Tested [shared Swin window layouts](DECODER_STUDY.md#shared-window-layouts-in-the-c64-and-c128-attention-blocks) at A448 and A512. Only input packing preserved every tested output and its improvement was below the promotion threshold.

- Added optional DXGI presentation queue limits and separate wait telemetry. [Eight Clair Obscur runs](GAME_PACING.md#presentation-backpressure) showed mixed results. Stall-aware refresh uses a two-frame presentation queue.
- Added [partition memory planning](LLAMA_DISTILLED_STUDY.md#3-what-hexen-adopted) before QNN compilation and allocation checks in the native benchmark. Existing bundles still work.

- Added experimental Async GPU readback with one or two pending textures and automatic backoff. Disabling stall-aware refresh restores immediate readback on a standard launch. [Clair Obscur measurements](GAME_PACING.md#bounded-gpu-readback) showed fewer long overlay gaps with two slots, alongside older corrections.

- Added a foreground game pacing comparison with PresentMon and recorded [Clair Obscur results](GAME_PACING.md#clair-obscur--expedition-33). The HDR readback wait remains a source of long overlay gaps.
- Tested [paired Q/K normalization](NATIVE_V81_BACKEND_DESIGN.md#full-a512-result) through the complete A512 graph. Output matched on all tested inputs. The stock graph remains faster and reserves less spill memory.

- New standard V81 unified conversions use eight stages at A640 and three at B640. Both passed the [full ladder comparison](DISTILLED_EXPERIMENTS.md#unified-conversion-and-promotion). Existing contexts continue to work. Use `--legacy-a640` or `--no-partition-b640` to reproduce the previous schedules.
- Restricted the new schedules to the tested target and fixed Clipped and Narrow rebuilds from partitioned bundles. The tuner checks every round's output and keeps A448 and A512 monolithic.
- Moved thermal sensor reads off the display worker. Resolved polling and rate limits before dispatch and added optional `--adaptive-share-cpu` for Async games. See the [DX11 and power measurements](GAME_PACING.md).
- The new single-pass V81 A640 and B640 schedules use a fixed 250 µs polling interval by default. In [paired inference tests](DISTILLED_EXPERIMENTS.md#single-pass-power-policy) the combined graph and polling changes reduced gross SoC energy per call by 13.6% and 8.4% respectively.
- Added repeatable single-graph Q/K comparisons and a weight-free V81 normalization probe. The native DSP backend remains experimental.

## December 17, 2026 · Portable r11 Highbeam

- Wired end-to-end **Snapdragon X (1st-Gen X1 Elite / X1 Plus / X1-26-100, `Hexagon V73`) Support, Graceful Warnings, & Succinct GitHub/Forum Telemetry**:
  - **Full V73 runtime & launcher wiring**: Added CPU-brand fallback detection (`X1E`/`X1P`/`X1-26-100` even when NPU drivers are missing), automatic QAIRT `hexagon-v73/unsigned` skeleton+catalog binding during live compilation/benchmarking (`scripts/convert_dlss5_weights.py`), pre-load `V73 ↔ V81` bundle architecture mismatch detection (native C++ + Python preflight), non-ION `QNN_TENSORMEMTYPE_RAW` fallback in `QnnPartition` (`native/qnn_partition.hpp`), core-count-aware worker thread scaling for 8–12 core Snapdragon X SKUs, dynamic `Hexagon V73 ready:` tray detection, and `_v73` bundle discovery.
  - **Graceful warnings & succinct copy-pasteable telemetry**: Classified startup, driver (`QNN=14001`, `1002`, `0xC0000005`), arch-mismatch, VTCM, and capture errors in both native C++ (`native/qnn_dep_check.hpp`) and Python (`scripts/check_dependencies.py`), automatically saving sanitized zero-personal-path 12-line fenced Markdown cards + JSON sidecars to `results/diagnostics/hexen_community_report.{md,json}`, offering 1-click clipboard copy in GUI/Tray dialogs, and adding **Tray → Copy diagnostic report (GitHub/forums)**, `Check-System.cmd --forum`, `HexEn.cmd --forum`, and `--diag-report`.
- Added **True 16-bit scRGB HDR (`DXGI_FORMAT_R16G16B16A16_FLOAT`, `DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709`)** across capture, Oryon ARM64 FP16 NEON composition, and DirectComposition presentation (`native/hdr_pipeline.hpp`):
  - **Windows-setting-sensitive (`HDR: Auto` default)**: Tracks Windows 11 **Use HDR** (`Win+Alt+B` / Settings) and **SDR content brightness** (`SDRWhiteLevel` nits) live per-monitor via `DisplayConfigGetDeviceInfo` (`type=15` distinguishing Windows 11 ACM SDR/WCG from HDR + `type=11` `SDRWhiteLevel`) and fresh `IDXGIOutput6::GetDesc1()` + `WM_DISPLAYCHANGE`/`WM_SETTINGCHANGE`.
  - **Overlay-togglable & persistent**: 3-state **`HDR: Auto / ON / OFF`** button in `Insert → Image`, global hotkey **`Ctrl+Alt+R`**, CLI flags `--hdr auto|on|off` & `--hdr-white-nits <80..480>`, persisted in `overlay_prefs.json` and per-game `Pin App` profiles.
  - **Zero-ULP identity & uncapped highlights**: Soft-knee perceptual proxy (`scrgb_to_perceptual_01_f16`) preserves `200..4,000+` nit highlight gradients for DLSS 5 ViT/Swin and JBU while linear relighting (`apply_edit_scrgb_f16`) maintains `0`-ULP identity when neural delta is zero, preserves negative Rec.2020 wide-gamut primaries and `1,000–10,000` nit specular highlights, and supports Fast Bilinear, Native 4-tap RGB-JBU, `Surface Lock`, Split Wipe, Neural Loupe, X-Ray, HUD Guard, and 4K Reference presets. Verified via native ARM64 `tests/test_hdr_pipeline.py` and live `--self-test --hdr auto` / `--hdr on`.
- Added **Snapdragon X (1st-Gen X1 Elite / X1 Plus, `Hexagon V73`) Community Preview** support: live `QnnDevice_getPlatformInfo` + Windows DriverStore `QnnHtpV73StubDrv.dll` auto-detection (`native/qnn_dep_check.hpp`, `nrprobe/dependency_check.py`), automatic `DLBC` disable + VTCM clamping with `4 MiB` fallback retry, offline cross-compilation (`--htp-arch v73 --vtcm-mb {auto,4,8}` — verified compiling real DLSS 5 Preset B `W4-MSE` ViT `g_320`/`g_384` for `arch=73` under `QAIRT 2.53.0`), 45-TOPS-friendly default presets on V73 (`1x_384` B / `1x_320` A), and sanitized zero-personal-path `python -m scripts.check_dependencies --community-report` feedback generation.
- Generalized heterogeneous `O=3` boundary + `O=2` interior `QnnPartition` execution to **Studio 4K (`--profile ref4k`)** (`--partition-b960` and `--partition-a640`, both default ON) and verified 4-round paired live Hexagon V81 speedups with **100% bit-exact raw `U16` SHA-256**: **Preset B 4K `g_960`** dropped from `91.42 → 49.73 ms` (**`-45.60%` / `1.838×`**, `44.94 → 3.88 MiB` spill, `4/4` wins) and **Preset A 4K `g_640`** dropped from `123.55 → 76.44 ms` (**`-38.13%` / `1.616×`**, `24.88 → 0.00 MiB` spill, `4/4` wins).
- Added stage-granular Async cut-abort checkpoints (`QnnPartition::execute_abortable`, `--partition-cut-abort` default ON), partition ION footprint auditing (`scripts/dragonfly_v81.py --audit-partition`), and `--finalize-order {ascending,highres-first}` in `convert_dlss5_weights.py`. Verified on live V81 silicon that lowering Preset A `vec_mha_min_c` from `256 → 128` regresses `A512` by `-8.99%` (`51.46 → 56.08 ms`, `0/4` wins) despite `-600` QNN nodes — retaining `vec_mha_min_c = 256` as default (see [Dragonfly V81 study §10](DRAGONFLY_V81_STUDY.md)).
- Completed the [Async visual quality & anti-detachment pass](VISUAL_QUALITY_AND_ASYNC_STABILITY.md): single-pass sub-cell global pan alignment (`-49.6%` sub-pixel pan temporal flicker, `<0.013 ms`), deadzoned NEON **Surface lock** (`Off / Balanced / Strict`; `-13.1%` / `-21.7%` silhouette halo MAE, `0.000` static attenuation), `LocalMotion` `(0,0)` + `3×3` neighbor consensus enabled by default in Async, steady 2-pass scheduling default (`2.19×` lower pan pumping), and `wilsjo2`-inspired **White point / Paper white** (`Off / Auto / 75%–135%`, `-25.7%` dark washout & `-32.9%` bright highlight distortion) alongside `scripts/probe_nr_conditioning.py`.
- Completed the [PRISM emulation & thermal jank-reduction pass](GAME_PACING.md): foreground launches now start ON in playable Async `2x 320 → 384` (`1.35×` Boost) while tray launches stay paused, added automatic `IsWow64Process2` PRISM `x64`/`x86` detection with lock-free work-stealing `Share CPU`, added `ThermalPacingGovernor` (`DUTY_CYCLE_MODE` + `60 Hz` / `45 Hz` SoC thermal guard), hardened `ElasticSyncController`, and reduced unified player private RAM by **`-117 MiB`** (`230.6 → 112.0 MiB`) via single-slot buffer allocation.
- Added Windows 11 above-lock (`LockApp.exe` / `LogonUI.exe`) occlusion detection in `--self-test` so automated live WGC self-tests stay deterministic whether the desktop is unlocked or locked.

## December 17, 2026 · Portable r10 Slipstream

- Promoted the 7-stage heterogeneous `O=3` boundary + `O=2` interior partition (`--partition-a640`, default on) for unified stock Preset A 640×360 conversions and the `e2d4` outer Swin strip schedule for Preset A 448×256. In the full 5-grid Preset A unified ladder on X2 Elite Extreme, `g_640` dropped from 122.48 to **78.70 ms** median (`79.18 ms` p95, **0.00 MiB** spill, `-35.8%`), `g_448` fell from 37.09 to **35.29 ms**, `2x_384_640` measured **107.68 ms**, and all `2880×1800` overlay renders matched the monolithic control byte-for-byte. Pass `--no-partition-a640` to keep monolithic `O=2`.
- Added native zero-copy FastRPC ION `QnnPartition` execution and `2x` chain benchmarking (`g_384->g_640`, `g_512->g_640`, `g_640->g_640`) to `teacher_v35_unified_bench.exe` (`--bench-multi`, `--infer-graph`, `--infer-all`).
- Added the [Dragonfly V81 hardware study](DRAGONFLY_V81_STUDY.md): 8-way signed Preset A + Preset B QHAS Schema 1 Optrace breakdown in `v81_trace.py` (`Q·Kᵀ` vs `P·V` Crouton layout tax, HVX/HMX/DMA stalls, 8-HVX wave efficiency), analytical Crouton/HMX/UDMA ranker and pre-compile graph linter (`scripts/dragonfly_v81.py --lint`), Preset A/B `--control` paired replay in `scripts/gap_replay.py`, and the zero-personal-path `scripts/handoff_report.py` diagnostic tool.
- Added [compiled V81 profiling and Q/K experiments](V81_COMPILER_PROFILE.md) to the developer tuner. The optional diagnostics use isolated contexts and preserve the existing release gates. See the [decoder scheduling results](DECODER_STUDY.md) for the A544, A448 and A512 trials.

- Added [Neural history](NEURAL_HISTORY.md) to Tools, with a Compact toggle and direct mix choices. The option uses T4 and starts off with 25% selected. Preferences and pinned profiles remember each model family separately. Other variants remain available through `--neural-lab`.

- Park the full or Compact panel at the taskbar with the grip and lens accessible. Click **Raise** to recover the controls. The ticker pauses while hidden.
- Enlarged the grip, aligned the main switches, grouped live telemetry into fixed columns and removed Compact's duplicate docking button.
- Added an [opt-in Async timing experiment](SLIPSTREAM.md), a breakdown of the oldest accepted corrections, and paired local player and Preset A validation tools.
- Reduced repeated work in the ARM64 four-tap compositor by gathering eight output pixels from a table of rounded half-precision samples.

## December 16, 2026 · Portable r9 Glass

- Added a [dockable lens](../QUICKSTART.md#dockable-lens-and-ticker) and a scrolling telemetry and tips display. **Lens** cycles through 1×, 3× and off. Drag the glass away or click **Float**. Double-click to dock it again. Both sizes show the scene at its original scale.
- Centered the docked glass over the panel at both sizes. The translucent V-cut now curves around the corners with continuous highlights, soft reflections and a clear center.
- The panel opens in lens-only mode when the full-screen effect is off. The preview uses a two-pass preset at 100% strength and 1.75× Boost. Switching on **Effect** folds the lens and uses the player's settings.
- Smoothed the glass and flame boundary. Cached the filtered flame artwork across size changes and combined pixel copying and blending into a single pass. The ARM64 renderer blends only the tinted spans and skips redraws when the pixels under the glass stay unchanged.
- Added per-round delivery checks and comparable energy readings to the [Async cadence comparison](PIPELINE_TUNING.md#async-input-timing).
- Improved [drag rendering](OVERLAY_PLAN.md#lens-rendering-and-verification) by reusing the bitmap and reading the completed frame directly. The preview wakes on new frames or movement and pauses neural work when the glass misses the capture target.
- Fixed repeated window reordering when the lens or ticker was visible. The panel and ticker stay opaque while the glass keeps its transparency and reflections.
- Added the [performance dashboard](PERFORMANCE.md) for player history, schedule comparisons, foveated grids, Async correction delivery and 4K stills.
- Added [fixed 1× grids](../QUICKSTART.md#which-grid-runs) for Sync 448 and 512. Choose 384 or 320 in Fovea, check the effective center in the footer and save the choice per game. Existing profiles use Step.
- Corrected Sync work estimates for cached redraws and mixed pairs that reuse the first pass. Tools shows a dash for unavailable TOPS/W and no longer substitutes display FPS for missing inference rates.
- Accelerated [NEON input packing](PRESET_B_NPU_KERNELS.md#input-quantization-on-oryon) for A and B. The new `lift_equiv` check compares every installed grid to the reference lift.
- Added [optional Async timing](PIPELINE_TUNING.md#async-input-timing) for longer inference times. `--compare-cadence` measures the delay before inference, age on first use, age across presentations and fresh correction rate.
- Added a [per-round QNN p95 budget](PIPELINE_TUNING.md#limit-qnn-execution-time), calibration rejection reasons and [additional A384 and B640 schedule searches](NPU_STRIP_TUNING.md#near-the-30-ms-budget).
- Added [Preset B compiler-order trials](NPU_STRIP_TUNING.md#finalization-order-results). Finalizing 640 and 384 first improved 640 throughput in sustained replay but slowed smaller grids. The standard conversion order remains unchanged.
- Unified the full panel around [five tabs](../QUICKSTART.md#panel-guide), a model picker, persistent controls, grouped presets, hover guidance and single-slider reset. Compact and the mini pill keep their dimensions.
- Added live fresh-correction and suppression counters to Tools. The panel now polls power only when showing it. Timing averages reset periodically even when console logging is disabled.
- Added [replay comparisons](PIPELINE_TUNING.md#matching-and-confidence) for resolution-aware matching and confidence weighting. Timed runs exercise the real NPU. A separate fixed-cadence comparison reuses the same correction for each policy. Neither experiment changes live motion or installs an Auto profile.
- Documented [Preset A graph scheduling](PRESET_A_GRID_STUDY.md), [memory movement](PACKED_INTERIOR.md) and the [fidelity checks](FIDELITY_RESULTS.md). The combined A448 and A640 trial stays local. Standard conversions and bundled defaults are unchanged.

## December 15, 2026 · Portable r8

- Added [window capture timing](../QUICKSTART.md#window-capture-timing). **Async only** requests a 1 ms minimum where supported. Sync defaults to Windows timing. Choose **System** to restore r7 timing.
- Added experimental **Adaptive** and **Eco** modes. Both can limit sustained high refresh and skip a blocking wait on repeated frames. Battery savings remain unverified.
- Added a [pass inspector](../QUICKSTART.md#pass-inspector) with separate input previews, protected-region outlines and paired Async inspection.
- Added optional [pipeline calibration](PIPELINE_TUNING.md) for Sync and Async. **Tools → Auto: CAL** can step between measured choices and return to ordinary Auto under sustained overload.
- Session reports distinguish game submissions, displayed frames, overlay updates and fresh corrections. They show stage timings, suppression causes and per-grid counts. Sparse source timestamps no longer produce latency estimates.
- Added a [source-only DX11 benchmark](PIPELINE_TUNING.md#adaptive-capture) and a [pan recovery experiment](PIPELINE_TUNING.md#pan-recovery-experiment) for replay. Experimental matches cannot be installed into Auto. [Early refresh](PIPELINE_TUNING.md#low-frame-rates-and-early-refresh) remains off by default.

## December 15, 2026 · Portable r7

- Added [two-pass Foveated NR](../QUICKSTART.md#two-pass-foveation) in the Fovea tab. Choose a compressed first pass or compress both, preview the grid choices and save a mode per game. Existing profiles default to **1x only**.
- First-pass foveation now works in Async with [Local Motion Compensation](../QUICKSTART.md#async-with-local-motion-compensation). The Fovea tab shares the Tools motion switch. The second input stays uniform. See [matched-grid comparisons](COMPOSITOR.md#equal-grid-fidelity-study).
- [Photo finish](https://wildbiftek.github.io/HexEn/) now has three interactive comparisons. The README links to the sliders and the portable ZIP still excludes game imagery.
- Aligned the first correction to the second input through cached coordinate tables. Both model families reuse existing graphs. [Replay results](COMPOSITOR.md#two-pass-sampling) cover timing, fidelity and preliminary energy measurements.

## December 15, 2026 · Portable r6

- Added optional [Foveated NR](../QUICKSTART.md#foveated-nr-experimental) for single-pass Sync. The Fovea tab controls the protected center, packed-input preview and outline. Eligible presets use one smaller installed graph. Ordinary sampling remains the default.
- Pin App stores the center size, offset and enable switch. Outline and preview stay out of profiles and snapshots. Async, 2×, tiled 4K and incompatible grid pairs resume uniform sampling.
- The panel and batch results distinguish the selected preset from the working grid. The [self-test](../BUILD_AND_PUBLISHING.md#check-the-fovea-tab) checks geometry changes, still-frame updates and the return to uniform output.

## December 15, 2026 · Portable r5

- Added a download button, compatibility checklist and three matched Kingdom Come: Deliverance II comparisons to the [online README](https://github.com/Wildbiftek/HexEn#photo-finish). The portable ZIP excludes game images. The comparison check accepts only the three reviewed files in the repository.
- Added automated Windows tests without weights on pushes and pull requests. The host compiler probe and path checks now handle the hosted Windows environment.
- The r5 tag identifies the source used to build the unsigned ARM64 package. The inference and overlay code is unchanged from the refreshed r4 build. Existing r4 users can keep their compiled models.

- File Explorer and the Windows tray now show the red X inside a hexagonal loupe with a transparent background at 14 sizes from 16 to 256 pixels.
- The portable builder and project health checks now verify the MinGW-w64 runtime, winpthreads and LLVM notices against the toolchain copies. A missing or modified notice blocks packaging.

- Clarified the scope of the MIT license, authorized weight import and local model handling. Corrected the Python and QAIRT setup guidance and distinguished GPU shader use from end-to-end frame time.
- Added a [security policy](../SECURITY.md), [contributor guide](../CONTRIBUTING.md) and GitHub forms for bugs, performance reports, features and private vulnerability reports. Future portable builds include both guides.

## December 14, 2026

### Portable release · Player 3 has entered the race

- Added a [Grand Prix ASCII intro](images/hexen_grand_prix.svg) to the README with a scrolling message, a sunset circuit and a hidden text-mode BBS scene. The intro stays still when reduced motion is requested.
- Updated the [HexEn banner](images/hexen_logo.png), [wordmark](images/hexen_logo_wordmark.png) and [1280 × 640 social preview](images/hexen_social_preview.png). The red X and green rings ship in [14 icon sizes](../native/hexen.ico) from 16 to 256 pixels. The [landing page](../README.md) doubles as an arcade racing manual.
- Rebuilt the Windows ARM64 overlay and model compiler with QAIRT 2.53.0.261127. Verified the extracted package, prebuilt binary selection and first-run import prompt. The local test suite passed 222 tests and skipped 13. A clean copy without local models passed 206 tests and skipped 26. Project health and model fidelity checks passed.
- Tightened the [publication checks](../BUILD_AND_PUBLISHING.md#52-manual-dry-run-inspection-of-what-git-would-publish) for staged and untracked files, extra media, disguised binary data and personal paths in HTML and SVG. The portable builder checks the approved logo files and icon by SHA-256.

### Hexagon performance and energy

- Promoted the [centered B512 decoder layout](NPU_STRIP_TUNING.md#centered-b512-production-validation) for fresh stock unified Preset B imports. It mixes two-row and five-row strips. Existing compiled models keep their layout until [upgraded](NPU_STRIP_TUNING.md#validate-a-complete-stock-ladder).
- In six alternating rounds on X2 Elite Extreme, the centered layout won all six at both 1× and 2×. Single-pass median fell from 14.033 to 13.874 ms (1.13%) and p95 from 14.240 to 14.054 ms. Two-pass median fell from 28.003 to 27.852 ms. All 120 raw outputs and 240 temporal renders matched exactly across five grids and twelve presets.
- Allowed equal or lower spill allocation in the full-ladder promotion check. B512 held at 13.5625 MiB. The target must still improve its median by at least 1%, win at least 75% of rounds and hold or improve p95. Added paired replay checks for pacing, correction age, fresh updates and energy when reliable readings are available.
- In four paired 1× B512 replays, median NPU energy per fresh correction fell 0.92% and SoC energy per fresh correction rose 4.15%. The 2× changes were +2.16% and +2.45% respectively. These are headless measurements. Battery life and live game FPS remain unverified.
- The [earlier full-ladder comparison](NPU_STRIP_TUNING.md#complete-ladder-results-on-x2-elite-extreme) introduced tuned A512, A640 and B512 schedules. A640 improved from 140.39 to 122.42 ms and B512 from 14.58 to 13.86 ms in that run. B448 stayed unchanged after six challengers fell short.
- Verified the [five-grid Preset A ladders](NPU_FFN_TUNING.md#full-preset-a-ladder-verification), including the 512 improvement and the small 640 slowdown.
- Added [exact reuse on scene returns](PRESET_B_NPU_KERNELS.md#returning-to-a-repeated-scene) in real-time Sync on A and B. Preserved valid history at partially exposed borders in opt-in reprojection.
- Extended exact scene returns to Async. Moved NPU wakeup after cache lookup. Added battery discharge and per-round comparisons with bypass.
- Added [matched QNN sessions](NPU_DEADLINES.md#matched-qnn-sessions) with separate game and source intervals, duty-frame counts, gross energy per correction and per-run checkpoints.
- Added [full-ladder validation](NPU_STRIP_TUNING.md) and per-fresh-correction graph and CPU timing to the QNN session report.

### Motion, image controls and capture

- Added **Compact** controls, **Image** sliders, tuning comparisons and **Capture** recovery in the native overlay. The tray can retry capture and select a route while the effect is hidden. See [the quickstart](../QUICKSTART.md#tuning-the-picture).
- Fixed attachment retry after a failed monitor fallback, discarded stale frames when changing targets and repaired the Skyrim fullscreen warning. Added a [windowed DX11 test](GAME_COMPATIBILITY_DLSS45_AND_HOOK_PATTERNS.md#dx11-regression-test) for legacy and flip swapchains.
- Added optional [Local motion for Async](ATTENTION_AND_TEMPORAL.md#local-motion-for-async) in the overlay Tools menu, saved preferences and app profiles. Added a NEON kernel benchmark, independent foreground/background checks and the `async_local` comparison arm.
- Added [automatic two-pass scheduling](ATTENTION_AND_TEMPORAL.md#two-pass-correction-age) for uncapped Async with local motion or reprojection. After repeated scene mismatches, the worker can wait up to 5.5 ms for fresher input while presentation continues. In a 60 Hz B512 cut sequence, displayed correction p95 age fell from 68.10 to 51.61 ms. Fresh corrections fell from 9.22 to 8.96 per second. Use `--no-fresh-pair` to restore immediate pickup.
- Extended [optional Async alignment](ATTENTION_AND_TEMPORAL.md#async-scene-changes-and-correction-age) to suppress stale corrections after cuts and catch near-ready results. Preserved Sync and the default Async policy.
- Accelerated [motion alignment](ATTENTION_AND_TEMPORAL.md#december-14-motion-checks) and added a stricter fallback for larger diagonal pans in the opt-in filter.
- Added capture timestamps, source age, p99 correction age, suppression and late publication counts to the [QNN session report](NPU_DEADLINES.md#measuring-correction-age). Fixed the simulated display using an edit before it was available.

### Tray and installation

- Added [tray mode](../QUICKSTART.md#tray-mode) with a paused start, single-instance controls and an optional native desktop executable. The compact panel puts model selection and extra tools in expandable sections.
- Added first-run setup without a model and a right-click weight importer that stages new real-time bundles before installation.
- Fixed the native double-click startup failure with QNN error 14001. Added `--check-tray` and a fresh-install check for release builds. A running tray can stay open during a rebuild. Reopen it to load the update.
- Staged command-line model replacements, preserved rollback copies and isolated optional research imports.
- Added `--finish-preseta` for the full five-grid build with verification, a single-build lock, and reversible installation.

### Developer tools and experiments

- Added [fixed-shape optimization experiments](SOFTWARE_DISTILLATION.md) and a [shifted decoder probe](NPU_STRIP_TUNING.md#shifted-decoder-follow-up) to screen new layouts before full-ladder validation.
- Extended the [QNN strip tuner](NPU_STRIP_TUNING.md#december-14-results-on-x2-elite-extreme) with parallel compilation, serialized timing and optional full-resolution render checks. Selected single graphs reduced median latency by 4.6% at B512 and 13.5% at A640. Retained stock at B640.
- Added [unattended GGML attention tuning](GGUF_FULL.md) through `HexEn-Tune.cmd` or `--gguf-tune`, with a resumable local report, accuracy checks and separate device profiling.
- Extended the separate GGML path to the [complete stock A and B 1x networks](GGUF_FULL.md) at all five grids. Added matched QNN fixtures, independent operator replay and a checked comparison runner.
- Added a [separate GGUF backend prototype](GGUF_BLOCK.md) for Preset A block 0 and the four-block first encoder stage. Added checked kernel sweeps, shifted-window gathers, graph buffer reuse and batched flash attention. Hexagon is required unless a diagnostic is requested explicitly. Plain and FlashAttention paths share a common input/output layout and a saved reference can check both.
- Added the `--ggml-bench` kernel suite with four FFN schedules, three attention variants and optional QNN shape controls. GGUF files are excluded from source control and portable packages.
- Evaluated the signed [GGML sweep](GGUF_FULL.md#should-ggml-replace-qnn) and added an explicit bias plus unmasked softmax trial. Kept QNN as the game backend.

## December 13, 2026

- The flag-free launcher prefers a matched QAIRT V81 runtime when the parent has no DSP path. Explicit runtime choices remain available.
- The panel groups models and pass counts, shows mixed resolutions with arrows and labels capture denials. Capture retries are rate-limited.
- [Windows power](NPU_DEADLINES.md#windows-power-and-capture) now includes a read-only HWiNFO fallback and a standalone diagnostic. Timed runs can opt into native sampling.
- [GGML kernel experiments](GENIEX_GGML.md) compare a pinned GenieX build with the latest upstream scheduling changes in an isolated process. The overlay stays on QNN.
- Six older test modules were combined into three around HTP boundaries, block layouts and image comparisons. Added checks for power data validity, source continuity, GGML settings and runtime selection.

## December 12, 2026, follow-up

- **DLL loading.** The overlay, native benchmark, Python launcher and conversion path ignore legacy SDK paths in session metadata. Use `QAIRT_SDK_ROOT` or `QNN_SDK_ROOT` with an absolute trusted path, a project or portable SDK installation, or the standard Qualcomm installation. Conversion also accepts `--qnn-sdk`. QNN uses one SDK per process, with restricted Windows dependency searches. FastRPC binds only the driver already loaded from the Windows DriverStore. Missing FastRPC falls back to copied buffers. Trust the installation and model source. This change does not validate arbitrary model binaries.
- **Mixed passes.** A byte-identical first grid can reuse the corresponding raw U16 result when the second grid changes. The bridge and pass two still run. See [the mixed-grid test](PRESET_B_NPU_KERNELS.md).
- **Energy.** Added [opt-in per-correction telemetry and alternating trials](NPU_DEADLINES.md#measuring-energy-in-a-game). Power sampling stays off on the normal launcher path.
- **Visual stability.** The optional [camera-pan filter](ATTENTION_AND_TEMPORAL.md) checks a fallback candidate for odd shifts. The [CPU comparison](ATTENTION_MODES.md#reference-fidelity) now includes Preset A.
- **Compiler scheduling.** Added the [A512 decoder band sweep](NPU_FFN_TUNING.md) and an opt-in `--a512-d4merge16` option for `scripts.attention_modes`. The ladder verifier checks all five resolutions, twelve preset bindings, stock U16 parity, full-resolution renders with a supplied frame list, and separate graph and chain timing.

## December 12, 2026

The original five-resolution models remain available. The default launcher keeps stock attention and the existing temporal filter. The new attention variants are separate local builds. Portable packages contain the tools to build them and no model weights.

### Gameplay and rendering

| Area | Change | How to use it |
| --- | --- | --- |
| [NPU deadline](NPU_DEADLINES.md) | Real-time Sync starts in BURST and can request duty cycling after qualifying at the source frame rate. The 60 Hz guard is on by default. Async and tiled modes suspend it. | Press **Insert** to set the rate. Use `--no-npu-deadline` for a BURST control. |
| [Preset B kernels](PRESET_B_NPU_KERNELS.md) | New W4 320 builds use two-row Swin strips. Eligible `2x_320` uses 800 µs fixed RPC polling. The same-grid bridge fuses correction and input preparation. | Older bundles retain their existing schedule. Both explicit polling flags override automatic selection. |
| [Exact reuse](PRESET_B_NPU_KERNELS.md) | Unified Sync and Async reuse the last U16 result only when all required grids match and the graph history is valid. Temporal decoding and composition still run. | Compare executed and reused calls in session telemetry. |
| [Oryon compositor](COMPOSITOR.md) | Reuse horizontal indices, gather adjacent RGB samples with NEON table lookups, restrict plain loupe work to intersecting blocks and round signed edits before addition. Capture timeouts now count toward the 500 ms idle policy. | Automatic. Corrected rounding can change pixels by one 8-bit level. |
| [Global attention](ATTENTION_MODES.md) | Added stock, narrow and clipped selection to conversion, onboarding, the launcher and model-family tabs. Explicit launch choices preserve the saved game family and preset. | Use `--attention narrow` or `--attention clipped`. Both families have local 320 and 384 builds covering five pass combinations. |
| [Temporal reprojection](ATTENTION_AND_TEMPORAL.md) | Align the previous edit and proxy on confident pans. Reject exposed borders and reset history on hard cuts. The network input stays in reset mode. | Opt in with `--temporal-reprojection`. Check for trails on independently moving objects. |

### Reliability and installation

- **Model switching.** The worker owns the session and engine together. It checks metadata before teardown, restores the previous model on failure and preserves a newer pending selection. If both loads fail, it records both errors and stops before display recovery. The live test verified rollback output, retry and clean termination.
- **First launch.** Windows ARM64 detection now uses the standard library. PowerShell handles a missing or incomplete environment and keeps setup output separate from JSON. NumPy, Pillow and SciPy remain the runtime dependencies. ONNX, ONNX Runtime and psutil load only for research operations that use them.
- **Portable builds.** Smoke tests hide the optional research stack, run the five CLI help or diagnostic paths and check prebuilt resolution. When ZIP extraction makes source files look newer, the launcher and converter compare the original source and executable hashes recorded in `bin/BUILD_INFO.json`. A local source edit can still trigger a rebuild.

### Profiling and decisions

- [Swin strips](NPU_STRIP_TUNING.md), [FFN scheduling](NPU_FFN_TUNING.md) and [QK layout](ATTENTION_MODES.md#swin-qk-and-memory) now have isolated comparisons with output checks. The alternative QK packing, strip-local projection and FFN experiments remain outside the default graphs.
- **A 320 control.** Fresh stock reached 20.929 ms versus 23.612 ms for the earlier ladder. All 24 output tensors matched. The rebuild changed context grouping, so its 11.4% latency reduction cannot be credited to the new kernel. The [comparison instructions](ATTENTION_MODES.md) include the separate control bundle.
- **B 384 fidelity.** Narrow averaged 46.70 dB versus 45.61 dB for stock on the CPU reference comparison. It was closer on 18 of 20 inputs. This is reset-frame proxy RGB. Preset A still needs a comparable image-quality study.

### Verification and limits

The final local run passed 143 tests, including the live model-switch regression, and all project health and algebraic parity checks. The unpacked ZIP bootstrapped with locally supplied wheels, resolved both prebuilt binaries without a compiler and exported a 4,111-node B 320 graph with the local QAIRT SDK. The test did not exercise a public package download.

Windows denied live desktop duplication in the overlay self-test. The power counters were unavailable. The timing and image results do not establish in-game FPS or energy savings. See the [engineering playbook](HEXAGON_V81_X2EE_DLSS5_SOTA.md) and [silicon review](SNAPDRAGON_X2_EE_SILICON_REVIEW.md) for the measurement context.
