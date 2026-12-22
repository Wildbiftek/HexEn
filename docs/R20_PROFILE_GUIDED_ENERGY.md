# r20 · Profile-Guided QNN Optimization and Whole-SoC Energy Tuning

Offline profile-guided graph search (`scripts.distill qnn`, backed by `scripts/distill_pgo.py`) and whole-SoC energy calibration (`scripts/benchmark_sustained_session.py`, `scripts/tune_pipeline.py`, `native/overlay_extras.hpp`, `native/pipeline_auto.hpp`) on Snapdragon X2 Elite Extreme (Hexagon V81, Adreno X2-90, Windows ARM64). Installed bundles under `models/` and active user calibration files under `results/pipeline/` remain untouched.

## Release review

Keep the installed graphs. No measured challenger cleared the latency, spill, fidelity and energy gates. A640's partition audit is not a new timing measurement. The original search results below describe the first campaign.

- The duplicate A/A control previously had the same empty plan as stock and could replace it in training. The ranker now excludes that control from baseline selection. It keeps full cohort identifiers and requires timed evidence for the requested target.
- The old `cv_best_gain` field reported a **log latency ratio**. It now reports the mean held-out fractional speed gain, so positive is better. On the original observations the corrected model and heuristic picks lost 3.03% and 6.89% respectively. The ranker can prioritize experiments. It cannot promote a plan. Even a higher correlation is insufficient when its top picks lose to the heuristic.
- The four-target dry run deferred 12 previously rejected proposals across B384, B512, B640 and A512. Exact single-transform results in the V81 Dragonfly ledger and nonpositive four-pair PGO rejections are kept out of automatic proposals. A new combination remains eligible. Use `--changed-premise` with a rationale for a retest. No new graph was compiled by this review.
- The pipeline compares displayed corrections per joule only when **every** run has a valid display ID measurement. Otherwise the entire comparison uses produced corrections per joule and labels them as a proxy. Stock noise comparisons match thread count and local motion, and scoring completes before applying the tie break.
- For B at 60 Hz the existing Sync 320 → 384 pair passed the strict replay gate. Sync 384 spent about 21% less gross energy per fresh correction but missed the image error limit. Keep it a manual efficiency choice. The cut-heavy reel alone cannot qualify a switch away from Async gameplay. See the [live game comparison](R20_DISPLAY.md#clair-obscur).

## 1. Dragonfly Integration & Architecture

- **Upstream Modular reference**: [`plugins/dragonfly` at revision `83f101993c90`](https://github.com/modular/modular/tree/83f101993c9021071d216868cc06976faa6a1bdd/plugins/dragonfly) (audited in [`DRAGONFLY_V81_STUDY.md`](DRAGONFLY_V81_STUDY.md)). `dragonfly_v81.probe_mojo_toolchain()` confirms `wsl_installed = False` and `can_compile_dragonfly_mojo = False` on this Windows host, so Python (`scripts/distill_pgo.py`) implements the deterministic planning path while preserving an optional offline manifest adapter (`hexen.qnn_plan_manifest.v1`).
- **What r20 adds beyond prior HexEn target spec, liveness IR, 7-stage A640 partitioner, and ION reuse**:
  1. **Declarative transform registry (`TRANSFORMS` in `scripts/distill_pgo.py`)**: Records parameters, preconditions, affected blocks, expected savings, possible regressions, historical rejections (`kt_notrans5d`, `c128_joint_pack` blocked unless `--changed-premise` is supplied), permanent prohibitions (`a640_monolith_o3` always blocked), permutation-invariant canonicalization (`canonical_plan`), and replayable `plan_to_manifest` / `manifest_to_plan` JSON manifests.
  2. **Versioned `ObservationStore` & Optrace join (`results/<out>/observations.jsonl` + `index.json`)**: Imports legacy `results/distill` and QHAS Optrace `timeline.json`/`report.json` records with explicit `provenance`, `incomplete_fields`, V81 vs V73 target-arch isolation (`--arch auto|v81|v73`), distinct `plan_id`/`artifact_id`/`profile_id`/`cohort_id`/`bundle_id` keys, non-additivity caveats (`overlapping_counters_non_additive`), and unknown counters kept as `None`.
  3. **Bottleneck-driven proposer + CV-gated `PairedRanker`**: Replaces static 2-point seeds with Optrace/precompile bottleneck prioritization (`--dry-run --explain`), paired A/A controls (`--aa-control`), `--resume` (zero-recompile cohort replay), `--retry-failed` (full `ctx/` wipe), disk/time caps, and an optional Ridge paired-ratio ranker (`--use-ranker`) enforcing strict Stage-1 `PRECOMPILE_FEATURE_KEYS` leak prevention, separate latency/feasibility/energy scalers, and GroupKFold CV comparison against the analytical heuristic.
  4. **Out-of-process Windows PDH whole-SoC rails & 3-objective Pareto tuner**: `NpuPowerMeter` in `--power-stream` mode now exposes `GPU`, `MEMORY`, `INFRA`, `CPU_CLUSTER_0/1/2` alongside `SOC`, `NPU`, `SYSTEM`, `BATTERY` (`rail_units: "mW"`). `benchmark_sustained_session.py` adds `integrate_energy_counter_j()` reset/wrap handling, `work_accounting_summary()`, and `incremental_soc_energy()` bypass subtraction (flagging FPS/thermal drift and retaining negative deltas). `tune_pipeline.py` adds `--objective {performance,balanced,efficiency}`, `--interleave-bypass`, `pareto_frontier()`, stock noise-tie preference, `--rollback-profile`, and `pipeline::Governor` metadata/diagnostics.

## 2. Bounded QNN PGO Silicon Campaigns (`results/distill_pgo/`)

Executed on signed Windows QNN HTP (`QAIRT 2.53.0.261127`, `8 MiB` VTCM, `8 HVX` workers, `dlbc=1`, `zero_copy_ion=True`) with `scripts/distill.py` auto-sized 1 Hz PDH energy windows (`b384: 1400`, `b512: 850`, `b640: 550`, `a512: 240` timed calls × 4 alternating paired rounds after warmup). History import loaded 16 legacy distill and 12 QHAS Optrace records (`44` total records stored across 7 targets).

### Before / After Preset Results (Measured Silicon vs Static Estimates)

| Target (`O`) | Arm / Transform | Kind | Optrace Profile | Parity (U16) | Median ms | p95 ms | Spill MiB | Live SoC mJ/call | Live NPU mJ/call | A/A or Paired Delta | Decision |
|---|---|---|---|---|---:|---:|---:|---:|---:|---|---|
| `b512` (`O=3`) | `stock` control (cohort 1) | Measured | `4f23f9ae` (`conf=high`, `qk_tax=9.53%`) | Exact | `13.509` | `13.808` | `13.56` | `172.67` | `64.88` | Baseline | **Retain control** |
| `b512` (`O=3`) | `aa_control` (cohort 1) | Measured | `4f23f9ae` (`conf=high`) | Exact | `13.520` | `13.798` | `13.56` | `171.53` | `65.75` | `-0.10%` med, `-0.66%` SoC, `+1.35%` NPU | Noise reference |
| `b512` (`O=3`) | `kt_crd` (`K` S2D CRD) | Measured | `4f23f9ae` (`conf=high`) | Exact | `15.060` | `15.361` | `13.69` | `184.64` | `72.48` | `-11.48%` (`0/4` wins) | **Reject** (slower, more spill) |
| `b512` (`O=3`) | `conv_hoist` | Measured | `4f23f9ae` (`conf=high`) | Exact | `13.514` | `13.789` | `13.56` | `172.07` | `66.52` | `-0.03%` (`1/4` wins) | **Reject** (`O=3` already hoists) |
| `b512` (`O=3`) | `stock` / `aa_control` (c2) | Measured | `4f23f9ae` (`conf=high`) | Exact | `13.512` / `13.504` | `13.788` / `13.776` | `13.56` | `172.54` / `172.45` | `65.70` / `65.26` | `-0.05%` SoC A/A noise | **Retain control** |
| `b512` (`O=3`) | `s2d_qv_d2s` (Q/V S2D DCR) | Measured | `4f23f9ae` (`conf=high`) | Exact | `16.162` | `16.430` | `18.19` | `197.21` | `71.52` | `-19.61%` (`0/4` wins) | **Reject** (+4.63 MiB spill) |
| `b384` (`O=3`) | `stock` control | Measured | None (`conf=unknown`) | Exact | `8.726` | `8.961` | `5.00` | `114.78` | `39.91` | Baseline | **Retain control** |
| `b384` (`O=3`) | `aa_control` | Measured | None (`conf=unknown`) | Exact | `8.716` | `8.943` | `5.00` | `116.08` | `40.64` | `+0.11%` med, `+1.13%` SoC, `+1.84%` NPU | Noise reference |
| `b384` (`O=3`) | `kt_crd` | Measured | None (`conf=unknown`) | Exact | `9.174` | `9.412` | `5.19` | `119.87` | `42.96` | `-5.14%` (`0/4` wins) | **Reject** |
| `b384` (`O=3`) | `s2d_qv_d2s` | Measured | None (`conf=unknown`) | Exact | `9.556` | `9.794` | `5.38` | `121.92` | `42.27` | `-9.51%` (`0/4` wins) | **Reject** |
| `b640` (`O=3`) | `stock` control | Measured | `33fb3d1f` (`conf=high`, `qk_tax=9.02%`) | Exact | `20.692` | `21.017` | `28.31` | `264.77` | `103.72` | Baseline | **Retain control** |
| `b640` (`O=3`) | `kt_crd` | Measured | `33fb3d1f` (`conf=high`) | Exact | `24.574` | `24.961` | `26.12` | `295.35` | `120.77` | `-18.76%` (`0/4` wins) | **Reject** (lower spill, much slower) |
| `a512` (`O=3`) | `stock` control | Measured | `a29035c1` (`conf=high`, `qk_tax=5.85%`) | Exact | `46.708` | `47.140` | `14.50` | `554.45` | `262.80` | Baseline | **Retain control** |
| `a512` (`O=3`) | `kt_crd` | Measured | `a29035c1` (`conf=high`) | Exact | `51.303` | `51.885` | `45.44` | `618.25` | `274.43` | `-9.84%` (`0/4` wins) | **Reject** (+30.94 MiB spill) |
| `a640` (`O=3/O=2`) | `partition-tune_light_4600_o3edges` | **Audit + Est.** | `7` stages (`part0..6`) | Verified | `107.06` **est.** (`78.70` prior V81 meas.) | — | `25.625` ION | — | — | `6` ION slots; monolith `O=3` forbidden | **Retain partitioned control** |

### Search Cost, `--resume`, and Learned Ranker Feedback

- **Compile & search wall-clock costs**:
  - `b512` (5 builds + 2 × 4-round PDH cohorts): `24m08s` (`compile_s`: `174–234 s` per graph). Immediate `--resume`: **`20.57 s`** with **0 recompiles and 0 re-timings**.
  - `b384` (4 builds + 4 rounds): `~10m` (`compile_s`: `81.7–100.3 s`).
  - `b640` (2 builds + 4 rounds): `~13m` (`compile_s`: `306.1–341.7 s`).
  - `a512` (2 builds + 4 rounds): `34m02s` (`compile_s`: `814.7–942.4 s`).
- **Closed-loop `PairedRanker` (`--use-ranker --dry-run --explain` after campaign)**:
  - Accepted (`samples=20`, `timed_samples=20`, `energy_samples=7`, `groups=8`): `cv_spearman_model = 0.2157` vs `cv_spearman_heuristic = 0.0329`, `cv_best_gain_model = 0.02989` vs `0.06662`, `cv_top2_recall_model = 0.0` / `cv_top2_recall_heuristic = 0.0` (0 held-out cohorts had >= 2 non-spilling faster-than-stock winners).
  - Crucially, after observing `kt_crd` and `s2d_qv_d2s` regressions across `b384/b512/b640/a512`, the ranker shifted next proposals to `['ffn_col', 'conv_hoist']` (`b512` over-VTCM `37.25 -> 26.00 MiB`, `b640` `62.56 -> 44.98 MiB`), `wave_strips` / `win_in` on `a512`, `ffn_col` (`over_vtcm 175.06 -> 97.72 MiB`) on `a640`, and `conv_hoist` on `b384`.
- **Rejected hypotheses & hardware limits requiring new signed DSP kernels**:
  - `kt_notrans5d` (rank-5 gather fallback, `-66%`), `c128_joint_pack` (broken U16 shifted parity), monolithic `a640` `O=3` (forbidden sequencer cliff), plus r20 rejections `kt_crd`, `s2d_qv_d2s`, and `conv_hoist` on `O=3` installed ladders. Notably, `b640` `kt_crd` lowered compiled spill (`28.31 -> 26.12 MiB`) yet slowed execution `+18.76%`, proving spill reduction alone cannot predict latency.
  - Eliminating remaining Q*K^T Crouton/Flat bounces (~9–10% Optrace share on Preset B) and 75–78% HVX-only stall share without spill/scheduling regression requires **signed Hexagon V81 DSP kernels** (fused `64x32` batched non-causal window attention with per-head Q/K L2Norm + bias epilogue, and region-local GELU FFN tiling), which are unavailable under signed-only user deployment.

## 3. Whole-SoC Energy & Three-Objective Calibration (`results/pipeline_pgo/`)

Measured using genuine `2880x1800` BGRA Returnal reel frames (`results/npu_main/unique.txt`, 20 unique frames; `repeat_frames.txt`, 10 identical copies), `--hz 60`, `--rail SOC`, `--interleave-bypass` (matched `--start-off --async` bypass in every round), and `--frames-list` offscreen replay. Display ID attribution uses `fresh_output_proxy` in offline replay because live DWM display timestamps require an unlocked interactive desktop.

### Preset B (`dlss5_presetb_unified`) 60 Hz Sync vs Async & BURST vs 60 Hz Deadline (Fresh Frames)

| Preset & Mode | Deadline | FPS | Fresh/s | Suppressed | QNN med/p95 ms | Age p95 ms | Error | Gross SoC mJ/fresh | Inc. SoC mJ/fresh (Reliable?) | Proxy Fresh/J | Default / Pareto |
|---|---|---:|---:|---:|---|---:|---:|---:|---:|---:|---|
| `2x_320_384 sync` | `0` (BURST) | `57.14` | `57.23` | `0.0%` | `15.30 / 15.66` | `17.84` | `1.897` | `276.2` | `184.6` (Yes) | `3.62` | **Pass [Pareto]**, `efficiency` top |
| `2x_320_384 sync` | `60 Hz` | `57.12` | `57.21` | `0.0%` | `15.29 / 15.63` | `17.87` | `1.897` | `277.7` | `186.0` (Yes) | `3.60` | **Pass**, `balanced`/`perf` top (cpu tiebreak) |
| `1x_384 sync` | `60 Hz` | `59.93` | `60.01` | `0.0%` | `9.00 / 9.41` | `11.21` | `2.191` | `217.9` | `130.6` (Yes) | `4.59` | Excl. at `tol=0.25` (`2.191 > 2.147`); top at `tol=0.35` |
| `1x_384 sync` | `0` (BURST) | `59.92` | `60.01` | `0.0%` | `8.98 / 9.41` | `11.16` | `2.191` | `218.4` | `131.0` (Yes) | `4.58` | Excl. at `tol=0.25`; Pareto at `tol=0.35` |
| `2x_384_512 sync` | `0 / 60` | `38.76 / 38.72` | `38.84 / 38.81` | `0.0%` | `23.03 / 23.55` | `26.46 / 26.47` | `1.125` | `385.6 / 385.4` | `250.6 / 250.2` (**No**: `workload_fps_drift_35.3%`) | `2.59 / 2.60` | Excl. (`FPS < 57.0`) |
| `1x_384 async` | `0` | `59.87` | `41.98` | `30.0%` | `9.02 / 9.47` | `18.90` | `3.141` | `309.1` | `184.2` (Yes) | `3.24` | Excl. (`suppression 30.0% > 5%`) |
| `2x_320_384 async` | `0` | `59.83` | `32.95` | `43.9%` | `15.28 / 15.70` | `35.34` | `3.188` | `483.9` | `324.4` (Yes) | `2.07` | Excl. (`suppression 43.9% > 5%`) |
| `2x_384_512 async` | `0` | `59.83` | `11.90` | `72.5%` | `23.10 / 23.62` | `52.43` | `3.370` | `1293.6` | `852.9` (Yes) | `0.77` | Excl. (`fresh/s`, `suppression`) |
| Bypass (`r1` / `r2`) | — | `60.0` | `0.0` | — | — | — | — | Mean `5.17 / 5.32 W` SoC | Baseline (`npu_calls=0`, `0.43 / 0.45 W` NPU) | — | Paired subtraction baseline |

*Note on Sync `deadline=0` vs `60 Hz`*: On stationary offline replay where every frame matches 60 Hz pacing cleanly, `deadline=0` (BURST) and `60 Hz` differed by `< 0.6%` on `SOC` (`276.2` vs `277.7 mJ/fresh`, inside PDH sampling noise). Notice `--tolerance 0.25` strictly enforces quality before energy; under `--tolerance 0.35`, `1x_384 sync dl=60` becomes eligible and sweeps all three objectives (`4.59 fresh/J`, `11.21 ms` p95 age). Async without `--reproject` suppressed 30–72.5% of edits across `unique.txt`'s discrete clip steps & cuts.

### Repeated-Frame Contrast & Preset A (`dlss5_preseta_unified`) 60 Hz

- **Repeated-frame stationary contrast (`repeat_frames_session.json`, `2x_320_384`, 12 s Async at 60 Hz)**:
  - `fresh_corrections = 0`, `distinct_enhanced_presents = 721`, `cached_reuse = 1442` (`2 * 721`), `submitted_npu_calls = 0`, `discarded_outputs = 0`, `suppressed_edits = 0`.
  - Mean `SOC = 8.772 W`, `NPU = 0.430 W`, `CPU(0+1+2) = 0.937 + 2.643 + 2.827 = 6.407 W` (`MEM = 0.953 W`, `INFRA = 1.861 W`). `gross_mj_per_fresh` stays strictly `unavailable` (`"No fresh corrections"`) — zero-fresh stationary reuse never manufactures a division-by-zero rate.
- **Preset A 60 Hz (`unique.txt`, `run-qgtwzxm2`)**:
  - Under strict `--min-fps 57` / `--min-fresh 30`, all 6 Preset A arms are excluded (`1x_384 Sync` delivers `31.6–31.7 FPS` / `31.7 fresh/s`, `32.4 ms` p95 age, `378–389 mJ` gross SoC / fresh, `157–159 mJ` NPU / fresh; `1x_448 Sync` delivers `25.9 FPS` / `26.0 fresh/s`, `39.3–39.4 ms` p95 age, `457–510 mJ` SoC).
  - Re-scored at Preset A's declared service level (`--min-fresh 25 --min-fps 25 --max-age 45`): `performance` & `balanced` select `1x_384 sync dl=0` (`383.6 mJ`, `2.61 fresh/J`, `[Pareto]`), while `efficiency` selects `1x_384 sync dl=60` (`380.9 mJ`, `2.63 fresh/J`, `[Pareto]`). Both Sync arms flag `incremental_reliable = False` (`workload_fps_drift ~47%`) relative to 60 Hz bypass.

### Offscreen DX12 GPU-Contended Sustained Whole-SoC Rails (`gpu_contended_soc.json`)

2 alternating rounds (`30 s` each, `preempt_producer.exe --mode dx12-gfx --chunks 4 --depth 2 --duty 100.0` alongside `2x_320_384` Async 60 Hz on `unique.txt`, `--no-local-motion --no-temporal-reprojection`, live `1 Hz` PDH). **Overlapping sub-rails (`GPU`, `NPU`, `CPU_CLUSTER_*`, `MEMORY`, `INFRA`) must NEVER be summed with `SOC`**.

| Round & Arm | FPS | Fresh/s | Reuse / Repeat | SOC W | NPU W | GPU W | MEM W | INFRA W | CPU 0/1/2 W | Gross SoC mJ/fresh | Inc. SoC mJ/fresh (Reliable?) |
|---|---:|---:|---|---:|---:|---:|---:|---:|---|---:|---|
| `r1` Bypass (`dx12-gfx`) | `59.97` | `0.0` | `0 / 0` (`0` NPU calls) | `38.19` | `0.48` | `32.08` | `1.26` | `2.43` | `0.48 / 1.28 / 1.38` | `—` | Bypass baseline |
| `r1` Active `2x_320_384` | `59.93` | `47.55` | `0 / 373` (`3604` NPU calls) | `51.54` | `4.55` | `32.69` | `1.83` | `3.42` | `1.40 / 4.18 / 5.24` | `1084.0` | **`280.87`** (`reliable=True`) |
| `r2` Active `2x_320_384` | `59.93` | `51.87` | `0 / 243` (`3602` NPU calls) | `50.56` | `4.48` | `32.34` | `1.80` | `3.31` | `1.31 / 4.12 / 4.95` | `974.8` | **`214.18`** (`reliable=True`) |
| `r2` Bypass (`dx12-gfx`) | `59.97` | `0.0` | `0 / 0` (`0` NPU calls) | `39.45` | `0.49` | `31.88` | `1.30` | `2.52` | `0.58 / 1.89 / 2.03` | `—` | Bypass baseline |

**Key takeaway**: Under ~32 W Adreno DX12 GPU load, `gross` SoC energy inflates ~2.1× (`~1030` vs `~484 mJ/fresh` idle), whereas interleaved bypass subtraction isolates the true marginal neural pipeline cost (**`214–281 mJ/fresh`**, `+11.1 to +13.4 W`: ~`+4.0 W` NPU plus `+5.9 to +7.7 W` Oryon CPU feature lift/bridge/composition).

## 4. Isolated Install, Rollback & Blocked Live-Game Scope

- **Install & atomic rollback CLI verified (`results/pipeline_pgo/test_install_home`)**: Installed `balanced` -> `13312940322753163467.json` (`1324` bytes, `HAS_BUNDLE=False`, `objective="balanced"`, `rail="SOC"`, zero changes to `results/pipeline/`), overwrote with `efficiency` (creating `.json.bak`), and rolled back (`ROLLBACK_BYTE_EXACT=True`, restored `balanced`).
- **Initial campaign on locked desktop**: Interactive live-game WGC + `Present1(1)` + PresentMon display-ID timestamps (`matched_display_id`) cannot run cleanly when the Windows desktop is locked (`E_ACCESSDENIED` in AppContainer/disconnected WGC). Those live display attribution numbers remain unqualified pending an unlocked desktop run.

## 5. Copyable Reproducible Commands

```powershell
# 1. Dry-run PGO with Optrace profile + legacy import + A640 partition audit + explanations
.\HexEn.ps1 --distill qnn --target b512 b640 a512 a640 b384 --import-history --dry-run --explain --output results/distill_pgo

# 2. Bounded PGO search (live PDH SoC/NPU energy, A/A control) and zero-recompile resume
.\HexEn.ps1 --distill qnn --target b512 --budget 3 --batch 2 --rounds 4 --aa-control --explain --output results/distill_pgo
.\HexEn.ps1 --distill qnn --target b512 --budget 3 --batch 2 --rounds 4 --aa-control --explain --resume --output results/distill_pgo

# 3. Evaluate learned Stage-1 CV ranker explanations
.\HexEn.ps1 --distill qnn --target b512 b640 a512 a640 b384 --use-ranker --dry-run --explain --output results/distill_pgo

# 4. Whole-SoC 3-objective calibration with interleaved bypass (isolated profile-home)
.\HexEn.ps1 --tune-pipeline --bundle models/dlss5_presetb_unified --reference 2x_512 --presets 1x_384 2x_320_384 2x_384_512 --mode both --strategies off --deadlines 0 60 --hz 60 --seconds 12 --rounds 2 --rail SOC --objective balanced --interleave-bypass --frames-list results/npu_main/unique.txt --profile-home results/pipeline_pgo

# 5. Isolated install & atomic rollback
.\HexEn.ps1 --tune-pipeline --install-report results/pipeline_pgo/report_balanced.json --profile-home results/pipeline_pgo/test_install_home
.\HexEn.ps1 --tune-pipeline --rollback-profile 13312940322753163467 --profile-home results/pipeline_pgo/test_install_home

# 6. Unlocked-desktop live game verification & matched display events (run interactively)
.\HexEn.ps1 --qnn-session --title "Returnal" --preset 2x_320_384 --boost 1.75 --threads 8 --arms bypass sync sync_deadline_60 async_uncapped --seconds 30 --rounds 2
.\.venv\Scripts\python.exe -B -m scripts.pace_game --pid <GamePID> --bundle models/dlss5_presetb_unified --display-events --measure-energy --thermal-samples --rounds 2 --seconds 17 --arms dx12-direct-clock-overlap dx12-direct-clock-adaptive
```
