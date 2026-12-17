# Game pacing and Preset A experiments

December 17, 2026. Snapdragon X2 Elite Extreme, Windows ARM64, local r10 follow-up. The aim is to reduce visible stops when frames arrive unevenly and to measure how much CPU time remains for an emulated application. A separate graph campaign targets 30 ms for full A448 and A512.

## Where a pause can enter

In Sync the image waits for inference. A 35 ms graph can supply fewer than 29 new results a second even before capture, composition and presentation. In Async the display can compose against a completed correction while the producer works on another input.

Previously a single repeated capture after movement could enter a 35 ms wait for a settling correction. This can happen between two distinct game frames. Only the adaptive window routes already avoided this wait. The unified Async path now checks outstanding work on that first repeat across capture routes. A ready correction can display immediately. If the producer is busy the display loop can accept a new capture. With no work pending the display can keep its last image. Capture timeouts still check for a late final result. Startup, recording, legacy-copy diagnostics and configuration changes have separate handling.

**Share CPU** on Tools is an independent, optional policy. The worker pool keeps the same logical bands and scratch buffers. The display thread processes band zero. Up to three helpers can claim remaining bands and the caller can finish them too. A worker delayed before taking a band cannot hold up the rest of the frame. A worker already executing must finish before the buffers can be reused. The producer's unified Async thread runs below normal priority under this policy, and the display skips the opportunistic 0.8 ms publication wait. The existing assignment returns when the switch is off. This keeps the game process, affinity, OS power plan, model, frame rate cap and display synchronization untouched.

Session logs now include `overlay_gap_p50_ms`, `overlay_gap_p95_ms`, `overlay_gap_p99_ms`, gap counts above 25 and 50 ms, and composition p95 and p99. Gaps measure successive successful overlay submissions within the measurement window. Intentional static scenes can produce long gaps. Compare the same moving scene, and measure the game's own frame times separately.

## Repeated captures on the display worker

The same source image remained current for 20 ms, with an 8 ms sleep before each synthetic capture. These are real worker loops on signed V81 with Preset A384, Async, native composition and Local Motion Compensation. A twelve-image ring moved six source pixels per update at 2880 × 1800. One pattern pans smoothly back and forth. A second uses fine high-contrast edges and a sudden wrap. Reversed runs lasted seven seconds. A test-only observer measured successive **distinct input images** reaching the worker's presentation branch after the first 500 ms. It counted an image as corrected if at least one completed output for that image had an accepted correction. The table gives medians across runs, plus aggregate counts over the measured windows. This excludes DWM, monitor presentation and the game's own rendering.

| Pattern | Timing policy | Runs | Distinct updates/s | Gap p95 / p99 ms | Images with accepted edits |
|---|---|---:|---:|---:|---:|
| Smooth | Previous | 2 | 27.54 | 58.32 / 64.50 | 358 / 358 |
| Smooth | New | 2 | 50.00 | 27.99 / 29.11 | 650 / 650 |
| Smooth | New + Share CPU | 2 | 50.00 | 22.74 / 28.04 | 650 / 650 |
| High contrast | Previous | 4 | 27.23 | 55.67 / 56.92 | 500 / 706 |
| High contrast | New | 4 | 50.00 | 27.57 / 29.51 | 415 / 1,300 |
| High contrast | New + Share CPU | 4 | 50.00 | 27.24 / 30.87 | 397 / 1,301 |

**Tradeoff.** The new path displayed nearly every incoming change on both patterns. It retained every accepted enhancement opportunity on the smooth pattern. On the high-contrast pattern, the guard often rejected an older correction to avoid applying a mismatched edit to new pixels. Even the absolute number of corrected images fell in that case. The capture loop previously held up new frames while waiting for an edit. The session-only `--settle-repeats` switch restores the earlier policy, including the prior exceptions for adaptive timing. Keep the scene-change thresholds intact. The paired measurements used separately compiled copies with only the first-repeat condition changed. The checked-in test now selects these same two policies in one binary.

A separate 24-second test changed between A384 and A448, toggled T4 at 25%, switched to Sync and back to Async, toggled CPU sharing, opened and expanded the loupe feed, then restored full-screen processing. Both lens requests received pixels. The synthetic path exercises model selection and delivery to the loupe. It cannot verify glass appearance, drag alignment, desktop capture or actual scanout. Windows was locked for this run.

## Same-shape trace review

The [corrected Dragonfly trace set](DRAGONFLY_V81_STUDY.md) identifies the stock and ten-row A544 × 328 runs by binary hash. For each Q/K normalization label, count active HVX workers over the union of that label's execution intervals. Each row pools these per-label histograms by busy duration. The path column sums the corresponding attributed dominant-path cycles. This measures work scheduled under a label, with no assumption that other workers are idle.

| Grid | Q/K sites | Path Mcycles | Mean active workers | Busy time at 1–3 workers |
|---|---|---:|---:|---:|
| A544 stock | b01–04 and b66–69 | 37.227 | 2.62 | 68.03% |
| A544 ten-row | Same | 16.968 | 5.60 | 15.44% |
| A544 stock | b05–14 and b56–65 | 31.259 | 2.85 | 69.29% |
| A544 ten-row | Same | 31.368 | 2.84 | 74.01% |
| A544 stock | b70 | 16.350 | 2.99 | 82.08% |
| A544 ten-row | b70 | 15.645 | 3.13 | 79.76% |
| A448 | b01–04 and b66–69 | 8.128 | 6.73 | 7.97% |
| A512 | Same | 10.241 | 7.16 | 9.67% |
| A448 | b05–14 and b56–65 | 6.881 | 4.01 | 19.92% |
| A512 | Same | 10.051 | 2.47 | 78.95% |

The 544-wide recovery is concentrated in the half-resolution blocks. These already average over six active workers on the two O3 grids. A512 still has relatively low occupancy in the interior. The new experiments keep the original projection, all 71 U16 blocks, 32-channel normalization axis, per-head scales, row pitch, order of padding, batch-one attention and O3 with DLBC. The half and inner experiments each split normalization into two full-width bands before rejoining the result. The exit trial instead cuts at b69 so that the full-resolution decoder runs in a separate graph. The two-stage handoff keeps its original skip.

## Working-grid alternatives

The existing fixed-grid option keeps center sampling density and reduces peripheral sampling. It changes the neural inputs, so reduced-grid timings are separate from exact graph trials. Here are the installed Preset A results from four reversed and rotated rounds on the ARM64 player. Each job ran eight warmups and 24 timed frames, with a requested 60% center in both directions and native composition at 2880 × 1800. Output hashes matched repeats of the **same** configuration. Processing includes CPU preparation and composition. Capture and monitor presentation are excluded.

| Selected | Executed grid | Protected center | QNN median / p95 ms | Processing median / p95 ms |
|---|---|---|---:|---:|
| A448 | 448 | Uniform | 36.217 / 36.617 | 39.648 / 40.299 |
| A448 | 384 | 60% × 60% | 29.239 / 29.790 | 32.260 / 33.199 |
| A448 | 320 | 60% × 60% | 21.095 / 21.626 | 23.535 / 24.887 |
| A512 | 512 | Uniform | 48.030 / 48.283 | 51.531 / 52.109 |
| A512 | 384 | 60% × 60% | 29.266 / 29.729 | 32.326 / 33.084 |
| A512 | 320 | 51% × 46% | 21.108 / 21.570 | 23.457 / 24.480 |

For a 30 ms **processing** target in Sync, select 320 in the Fovea page. For a 30 ms **inference** target, 384 preserves more peripheral detail. Neither route accelerates a full 448- or 512-wide graph. Single-pass foveation pauses in Async. See [the player guide](../QUICKSTART.md#foveated-nr-experimental).

## Preset B exit versus wide split

Following the [Dragonfly study](DRAGONFLY_V81_STUDY.md), the two-stage exit was compiled in a complete private B ladder in 911 s. It and the three-stage candidate use 15.82 MiB of cross-stage ION memory. In the completed ladders, the original, exit and wide 640 schedules reserve 28.31, 25.38 and 4.56 MiB of spill respectively. Six order-balanced rounds compared 512 → 640 in the same player, each with eight warmups and 32 timed frames. All repeated output checksums matched.

| Grid | QNN median / p95 ms | Processing median ms | Wins vs installed |
|---|---:|---:|---:|
| Installed | 35.623 / 36.444 | 40.028 | — |
| Two-stage exit | 35.840 / 36.629 | 40.034 | 1/6 |
| Three-stage wide | 35.330 / 36.138 | 39.386 | 5/6 |

Removing the third dispatch increased median time. Wide improved on stock by 0.82%, below the 1% minimum. Stop at this screen and keep stock. No new complete verification was warranted for the exit schedule.

## Full Preset A graph results

The isolated O3 screen used six order-balanced rounds per graph. Each round ran ten warmups and 32 timed calls rotating through four real player inputs. Every measured output matched the retained U16 hashes. The table uses the median of round medians and the median of round p95s. A split needs lower or equal p95, no extra reserved spill, at least 1% time saved and at least three quarters of the paired wins to advance. Isolated results alone cannot replace an installed graph.

| Grid | Schedule | Median ms | p95 ms | Spill MiB |
|---|---|---:|---:|---:|
| A448 | Retained | 35.710 | 36.154 | 7.94 |
| A448 | Fresh | 35.702 | 36.172 | 7.94 |
| A448 | Half | 35.698 | 35.997 | 7.94 |
| A448 | Inner | 35.679 | 36.012 | 9.69 |
| A448 | Exit | 35.436 | 36.012 | 6.56 |
| A512 | Retained | 47.080 | 47.443 | 14.50 |
| A512 | Fresh | 47.137 | 47.488 | 14.50 |
| A512 | Half | 47.138 | 47.435 | 14.50 |
| A512 | Inner | 47.071 | 47.561 | 14.50 |
| A512 | Exit | 46.588 | 46.964 | 7.81 |

The normalization splits gained less than 0.2%. A448 exit won six rounds against fresh but saved only 0.74%. A512 exit won six and saved 1.17% against fresh, 1.05% against retained. Direct ION edges require 8.75 MiB at 448 and 11.25 MiB at 512. Those allocations exceed the reductions in reserved spill. The first stage alone took about 30.4 ms at A448 and 39.9 ms at A512. Even eliminating the entire final stage would fall short of 30 ms at these timings.

## Concurrent x64 workload

`tests/pace_work.cpp` was compiled for AMD64 and ran on the ARM64 host. Twelve normal-priority threads execute a fixed integer workload at 120 ticks per second. A barrier ends each batch when its slowest task finishes. The simulator records each batch duration and counts misses above 8.33 ms. It has no GPU work, game code, shader compilation, streaming or input handling. These numbers cannot attribute a hitch in Returnal or Clair Obscur to emulation.

The native player concurrently ran a moving 2880 × 1800 pattern through signed QNN, Async, native composition and Local Motion Compensation. A used T4 at 25%. B ran without T4. The player used its normal below-normal display priority in both arms. Every arm ran one warm-up second followed by six measured seconds for A448 and seven for the other grids. Results are medians of two reversed rounds for A448 and four order-balanced rounds for the other grids. The x64 samples use the final seconds of each run, excluding startup. One core means one CPU second per wall second, summed across HexEn threads. This is process CPU time, independent of the NPU's utilization. A512 used 3.9 million iterations per x64 task. The other grids used 1.8 million.

| Player and target | Policy | CPU cores | Compose p95 ms | Output gap p99 ms | x64 batch p95 / p99 ms | x64 misses | Fresh/s |
|---|---|---:|---:|---:|---:|---:|---:|
| A448, 90 Hz | Standard | 0.598 | 1.79 | 13.11 | 3.26 / 4.58 | 0.083% | 25.63 |
| A448, 90 Hz | Four fixed | 0.471 | 2.70 | 14.24 | 3.79 / 4.75 | 0% | 25.97 |
| A448, 90 Hz | Share CPU | 0.536 | 2.46 | 13.75 | 3.99 / 4.42 | 0% | 25.61 |
| B384, 120 Hz | Standard | 1.187 | 1.64 | 9.02 | 3.19 / 3.53 | 0% | 107.48 |
| B384, 120 Hz | Share CPU | 0.975 | 2.57 | 9.53 | 3.26 / 4.33 | 0% | 106.84 |
| B384, 120 Hz | Polling and priority boost off | 1.047 | 1.50 | 9.08 | 3.20 / 3.66 | 0% | 104.24 |
| A512, 90 Hz | Standard | 0.694 | 2.13 | 14.12 | 6.61 / 6.91 | 0.069% | 20.26 |
| A512, 90 Hz | Share CPU | 0.584 | 2.67 | 14.21 | 6.62 / 6.88 | 0.069% | 20.25 |
| A512, 90 Hz | Share CPU with polling and priority boost off | 0.590 | 3.07 | 14.33 | 6.62 / 6.91 | 0% | 20.20 |

Share CPU reduced CPU time by roughly 10–18% in these tests. The p95 composition penalty was 0.54–0.94 ms. The x64 task timings were mixed, with no clear miss-rate improvement. Leave sharing off by default. The fixed four-worker and zero-polling alternatives remain comparison settings. All tests here are headless. A replay gap measures completion in the player loop. It excludes DWM and scanout. This fast pattern also triggered the motion guard often on A, with median suppressed counts of 204/203 for standard/shared A448 and 256.5/255.5 for A512. A fresh correction count includes only accepted corrections. Never infer smooth motion or unchanged game FPS from the number of NPU calls.

### A512 confirmation

The separate eight-round run compared 128 timed calls per arm per round against the retained A512 control. The exit trial won all eight rounds with exact outputs. Median QNN time fell from 47.160 to 46.617 ms (1.15%), while p95 **rose** from 47.779 to 47.931 ms. The existing p95 criterion stops the candidate. The production player still uses the original A512 graph. Neither grid reached 30 ms at full density. The B640 and A512 split measurements also show why a smaller reserved spill figure needs a separate accounting of registered handoff buffers.

## Replaying locally

Use the source checkout, local signed runtime, LLVM-MinGW toolchain and your own unified bundles. Run the sessions separately. The x64 and worker tests generate their own inputs. QNN studies require the private isolated controls and frame split described in the [fidelity lab](FIDELITY_LAB.md). The split tests use the retained O3 A448 and A512 schedules. Build receipts and private frame data stay under `results/`.

```powershell
$py = ".\.venv\Scripts\python.exe"
& $py -m scripts.run_universal_overlay --build-only
$player = "results/universal_hexagon_overlay/universal_hexagon_overlay.exe"

# Compare the previous and current worker and exercise the loupe and history switches.
& $py -m scripts.pace_worker --build-only
& $py -m scripts.pace_worker --rounds 4 --seconds 7
& $py -m scripts.pace_worker --pattern smooth --rounds 2 --seconds 7
& $py -m scripts.pace_worker --sequence --rounds 1 --seconds 24

# Compare CPU schedulers under an x64 workload.
& $py -m scripts.pace_contention --player $player --family a --preset 1x_448 --history --arms stock four share --rounds 2 --seconds 6
& $py -m scripts.pace_contention --player $player --family b --preset 1x_384 --hz 120 --arms stock share quiet
& $py -m scripts.pace_contention --player $player --family a --preset 1x_512 --history --near-budget --arms stock share combined
& $py -m scripts.benchmark_slot_storage $player $player --compare-sharing

# Exact and reduced-working-grid studies.
& $py -m scripts.pace_qk --jobs 3
& $py -m scripts.pace_exit "<A512-exit-build-key>"
& $py -m scripts.pace_focus --player $player

# Use a verified isolated exit folder produced by scripts.dragonfly_handoffs.
& $py -m scripts.gap_ladder b640-exit --source-dir $exitFolder
& $py -m scripts.pace_b640 --player $player
```

For the confirmation command, substitute the 20-character key printed after `Ready 288 exit`. It returns a failing status when a timing requirement fails. The B640 screen needs the [wide ladder](DRAGONFLY_V81_STUDY.md#reproducing-the-follow-up) too. The two-stage build uses the sibling `handoffs/b640/exit` directory. The direct synthetic worker benchmark now uses the same binary for both timing policies. The control uses the same setting as the session-only `--settle-repeats` switch.

On an unlocked 2880 × 1800 desktop, `scripts.pace_dx11 --scene busy --player <player>` compares the two CPU policies with a visible x64 DX11 scrolling window. Its `repeats` scene adds a run with the previous first-repeat policy. The target reports present-return intervals. Neither test hooks a game or saves screen images.

## Lock-free cooperative pool, PRISM auto-detection, and thermal SoC guard

Building directly on the cooperative `Share CPU` policy above:

1. **Lock-free cooperative band claiming (`native/returnal_fast_pool.hpp`)**: `dispatch_shared()` now claims bands with `std::atomic<int>` (`atomic_next_band_`, `atomic_unfinished_`, `atomic_active_helpers_`) instead of locking `mutex_` twice per band. On `scripts.pace_worker --family b --pattern smooth` (5 s, signed V81), lock-free `shared` lowered `overlay_gap_p95_ms` from **18.81 ms** (`current`) to **12.43 ms** (`-33.9%`) with `0` gaps > 50 ms. On `scripts.pace_contention --family b --preset 2x_320_384 --seconds 5 --rounds 2` (concurrent x64 workload under PRISM), `share` cut HexEn CPU core usage by up to **28%** (`1.073 -> 0.769` cores) and reduced x64 `task_p95` from `4.36 ms` to `3.36 ms` while sustaining **60.0–60.2 fresh corrections/s** and `overlay_gap_p99` of `12.69–13.16 ms`.
2. **Automatic Windows ARM64 PRISM detection (`native/overlay_extras.hpp`)**: `detect_pid_arch()` queries `GetProcessInformation(..., ProcessMachineTypeInfo)` (with `IsWow64Process2` fallback) cached per foreground/target PID. Verified live on Windows 11 ARM64: native ARM64 processes report `ARM64` (`TargetArch::Arm64Native`) and emulated x64 processes (`pace_work.exe`) report `PRISM x64` (`TargetArch::PrismX64`). Whenever a PRISM `x64`/`x86` game is active (unless `--no-share-cpu` is explicitly passed), HexEn automatically enables lock-free 4-participant cooperative composition, drops the Async NPU producer to `THREAD_PRIORITY_BELOW_NORMAL` with normal QoS, and skips the 0.8 ms display wait.
3. **Thermally aware Hexagon V81 & SoC pacing (`ThermalPacingGovernor`)**:
   - Enables Hexagon V81 `DUTY_CYCLE_MODE` (`dcvsEnable=1, sleepDisable=0, min=SVS2, target/max=MAX`) between Async dispatches instead of holding `PERFORMANCE_MODE` voltage floors continuously.
   - Polls live Windows PDH / HWiNFO SoC watts and rolling QNN latency creep every 2 s during active enhancement (0 polls during parked Bypass), stepping cleanly across `Cool -> Warm (60 Hz NPU ceiling, 250 us FastRPC poll, Share CPU) -> Hot (45 Hz NPU ceiling, 0 us interrupt-driven FastRPC, Share CPU)` with 3 s dwell and hysteresis. Pass `--no-thermal-guard` to disable.
4. **Guarded pan recovery & out-of-the-box Async launch defaults**: Live Async playback now defaults to `pan::Mode::Guarded` with confidence-weighted strength (`strength * aligned.weight`), and launching `HexEn.exe`, `HexEn.cmd`, or `HexEn.ps1` opens the cleaned control panel with full-screen enhancement immediately enabled in Async **Preset B `2x 320 → 384`**, **1.35× Boost**, **Local motion ON**, and **HUD Guard ON**.
