# Signed V81 fidelity study

Read these numbers alongside the tested graph, input and precision. For the separate error introduced by reusing lighting on a moving frame, see [the pan replay](R13_DISPLAY_LAB.md#pan-follow-up).

See [the lab manual](FIDELITY_LAB.md) for the reproducible commands, input format and private reports. All figures below are local observations on a Snapdragon X2 Elite Extreme. They are neither frame times for the game nor promises about another machine.

## Decision

Keep the installed production profiles and the full-resolution shortcut in both presets. All ten grid inventories matched the expected topology. The selected generalized V4 mask is empty at every grid. The concentration of tests at 384 reflects the single-site gate. No 384 formula qualified for deployment at larger sizes. An untested formula at another grid remains unverified.

| Target | 320 | 384 | 448 | 512 | 640 |
| --- | --- | --- | --- | --- | --- |
| B installed median, ms | 6.30 | 8.66 | 10.41 | 14.05 | 21.82 |
| A installed median, ms | 20.83 | 29.09 | 36.96 | 47.55 | 123.19 |
| B and A head | V0 | V0 | V0 | V0 | V0 |
| Adapter and pool | M0 / D0 | M0 / D0 | M0 / D0 | M0 / D0 | M0 / D0 |

These first baselines used the installed ladder, a deterministic input, ten warm-ups and 24 timed calls per grid. The signed device lane was serialized. CPU compilation ran concurrently during part of the study. The runtime applied the fixed power vote and used ION. No reliable energy or thermal data were available. No new live capture, presentation or sustained game performance claim follows from these timings.

## Verified two-consumer option for A384

D4 computes each strip's full raw entry result once. It uses that result immediately for the average pool, then publishes all raw strips in order for the full-resolution shortcut. The original U16 encodings and both branches remain intact. A new five-graph build kept the original production order and changed only A384.

| Four paired rounds, 24 timed calls | Control median | D4 median | Control p95 | D4 p95 |
| --- | ---: | ---: | ---: | ---: |
| A384, all presets registered | 29.265 | 28.812 | 29.472 | 28.981 |
| Doubled A384 | 58.463 | 57.577 | 58.723 | 57.899 |
| A384, rotating player inputs | 29.133 | 28.645 | 29.300 | 28.781 |

Times are ms. The targeted clean A384 test in the compiled ladder won four of four rounds (29.167 to 28.766 ms). Spill allocation decreased by 64 KiB. All 40 raw checks, 48 sequence renders and the per-grid player history checks matched. A384 also matched both reserved scenes. Other grids showed small timing changes, including A640 at 123.74 vs 123.52 ms. Keep D4 as a separate local A384 option. At A512 it respected the 18 tiled shortcut consumers but gained no speed. At A640 it also missed the performance gate.

To reproduce after building the fresh controls, run `python -m scripts.fidelity_ladder --d4-384 --frames-list results/npu_main/unique.txt`. Check the local `verification.json` and launch the validated `bundle` beside it with `--config` and `--preset 1x_384`. This option has not been combined with the A640 order change. A [paired Async replay](PIPELINE_TUNING.md#does-faster-a384-inference-deliver-a-newer-correction) confirmed the NPU speedup at 90 and 120 Hz. Overall correction age moved by less than 0.2 ms, and the energy result depended on the timing policy. A live game pacing and power check is still needed before changing production defaults.

## A640 scheduling follow-up

The [544-wide boundary study and A640 trial](A640_SCHEDULING.md) use the original ladder order. The seven-stage A640 candidate was the first fully validated partition. The [subsequent five-stage comparison](PRESET_A_GRID_STUDY.md) saved another 2.06% at 640 with a higher spill allocation than seven. In the full player, the seven-stage median QNN time fell from 123.83 to 89.42 ms. Both doubled presets ending at 640 saved about 34 ms. All validation and reserved scene renders matched. The earlier compilation-order result below remains a control. The two changes have not been combined.

## Verified compilation-order option for A640

The installed and fresh ladders matched eight raw outputs per grid and 48 temporal renders per preset family (four frames × 12 modes). The reversed A build used the original registration order for its complete-ladder check. All graph settings, weights and sampling stayed fixed. It matched the full set of raw and render checks and A640 matched on both locked scenes. In four alternating rounds of 20 executions, A640 won four times. Median fell from 123.43 to 121.66 ms and p95 from 124.33 to 122.31 ms. A320 rose from 20.95 to 21.38 ms, and doubled A320 rose from 41.83 to 42.84 ms. The two chains ending at A640 improved by 1.17% and 1.24%. Use this only as an opt-in for A640. The faster order leaves A640 well outside a 30 ms budget.

After the cliff and order checks, run the following to stage the locally verified order. The second command prints a launch command using a private folder keyed to this machine's results. A regular launch uses the original installed bundles. No files in the installed model folder need replacement.

```powershell
.\.venv\Scripts\python.exe -B -m scripts.fidelity_order --frames-list results/npu_main/unique.txt
.\.venv\Scripts\python.exe -B -m scripts.fidelity_optin
```

## Where the A slowdown occurs

The initial paired A512 and A640 measurements were 47.33 and 123.42 ms. The time ratio was 2.61 against a pixel ratio of 1.5625, a 49.47 ms excess over a proportional extrapolation. Actual score counts were 70,987,776 and 108,814,336. The global token count increased from 64 to 96, which increases its quadratic score work by 2.25×. The measured global stage was too small to explain most of the difference.

Changing only A512's isolated compiler setting moved the rotating-input median from 46.58 ms at O3 to 60.81 ms at O2. A640 at O2 still took 121.46 ms in isolation. All three matched installed hashes on four distinct player inputs per grid. O3 at A640 was excluded by the V81 build constraint. Compiler setting matters, and a substantial same-O2 gap remains. Extrapolation is a diagnostic comparison, not an estimate of recoverable time.

The final clean, pattern-input measurements used four alternating rounds of 24 timed calls. A512 measured 47.04 ms installed, 47.08 fresh, 47.02 reversed, 59.99 isolated O2 and 46.27 isolated O3. A640 measured 122.74 ms installed, 122.53 fresh, 120.66 reversed and 120.63 isolated O2. The separate rotating-input replay retained all frame hashes. The later A640 rotating run measured 126.68 ms fresh and 124.63 reversed, showing that absolute timing drifted. The median BASIC RPC-minus-accelerator difference was 0.31 ms at A640.

| Requested | Neural field | A isolated O2, ms | B isolated O3, ms |
| --- | --- | ---: | ---: |
| 512 × 288 | 512 × 288 | 59.99 | 13.36 |
| 544 × 306 | 544 × 312 | 74.46 | 16.00 |
| 544 × 324 | 544 × 328 | 123.04 | — |
| 576 × 306 | 576 × 312 | 97.30 | — |
| 576 × 324 | 576 × 328 | 114.28 | 17.45 |
| 608 × 342 | 608 × 344 | 113.84 | 18.74 |
| 640 × 360 | 640 × 360 | 120.63 | 20.50 |

The 544-wide and 576-wide cross-checks demonstrate a shape-dependent discontinuity. Increasing padded height from 312 to 328 added 48.58 ms at width 544 and 16.98 ms at width 576. These exports recalibrate each grid separately using the same procedure. The extra grids are diagnostic shapes only. This evidence identifies a scaling problem in the compiled execution path. It cannot isolate a particular firmware kernel, stall or bus transaction.

The 544-wide height test is particularly informative. The paired full graph increased by 65%, while separate blocks 01, 02, 05, 06, 09 and 10 increased by approximately 2–17%. An isolated block cannot explain this transition by itself. The [boundary study](A640_SCHEDULING.md) adds a 320-row intermediate field and tests the entry, exit, C32 strips and lifetime of the full-resolution shortcut. A profiling build with actual memory traffic or stall counters would distinguish the remaining hypotheses.

| Separate A cut, ms | 512 O3 | 512 O2 | 640 O2 |
| --- | ---: | ---: | ---: |
| Entry | 5.91 | 7.22 | 10.63 |
| Half encoder | 6.25 | 7.42 | 16.17 |
| Middle encoder | 5.10 | 6.40 | 16.52 |
| Packed encoder | 5.88 | 6.67 | 9.08 |
| Global | 1.71 | 2.18 | 2.97 |
| Packed decoder | 5.39 | 6.19 | 8.23 |
| Middle decoder | 5.55 | 6.85 | 17.58 |
| Half decoder | 6.26 | 7.22 | 16.14 |
| Exit including merge | 6.71 | 7.74 | 12.66 |

Each row is the median of three independently timed cut runs with 20 calls each. These cuts change compiler boundaries and use pattern inputs. Do not add the rows. The detailed signed profiler exposed operator names but returned zero operator cycles. BASIC counters are nested. A smaller spill allocation does not demonstrate less traffic. The allocation fell from 31.25 MiB at A544 to 17.56 MiB at A576 while execution slowed considerably.

A640 pointwise U16 FFN band experiments matched the player output and history. Half-grid bands took 121.69 vs 121.22 ms, middle bands 120.90 vs 121.02 and both 120.18 vs 120.77. All increased spill and missed the 1% paired improvement requirement. A shifted C64 block measured about 3.17 ms in isolation and about 1.59 ms when divided into smaller independent strips. The corresponding FFN alone took just 0.24 ms. In the full graph six-row C64 strips took 119.61 vs 120.24 ms. Four-row C64 strips took 120.45 vs 120.06 ms. Four-row half-grid C32 strips took 123.44 vs 120.94 ms. Six-row C64 plus selected shifted C32 strips reached 118.61 vs 121.13 ms and matched gameplay bytes. The mixed schedule increased spill allocation by 128 KiB, so the existing exact gate rejected it.

## Numerical results

This study used a local 2880 × 1800 gameplay sequence with four validation frames, distinct calibration and reserved final scenes. Native composition, gain 1, reset, fixed history and evolving history were evaluated separately. The diagnostic image path matched ordinary rendering on all grids. Repeat comparisons matched raw codes, decoded edit, history state, applied blend, proxy and BGRA. Calibration patches at each grid rejected attenuated edits, alternating one-level changes and seams. A separate logit perturbation exceeded the sigmoid bound. That perturbation was a numerical control, not an injected live frame.

At 384, 84 B and 102 A graph outputs were exposed for operand capture. Two calibration and two validation frames per family retained the original raw output. FP64 reassociation error across the tested sites stayed below 1.4 × 10⁻¹³. The first changed boundary in V4 is the replacement of the quantized V projection with a symmetric conversion of Y. The fixed-input stem tests preserved Q/K and probabilities. The full output changed. Every V4 site and every alternative terminal head failed the conservative history guard, including five A cases passing the initial RGB near screen. This blocked deployment combinations.

At 512, eliminating all eligible V projections would remove 452,984,832 B or 603,979,776 A logical MACs. At 640 the corresponding figures are 707,788,800 and 943,718,400. These figures count the exit once. They exclude additional conversions and do not predict elapsed time.

### Single-site measurements at 384

Each comparison used a fresh isolated O3 stock control and an untapped candidate with the same grid, four paired rounds of 20 timed executions and alternating order. The latency column shows the stock and candidate medians in ms. Timing used a deterministic input. The quality checks used gameplay. RGB MAE, relative RMS of the signed edit, temporal MAE and absolute logit change are separate worst cases over the validation sequence. A block label means V4 at just that block. Terminal V4 corresponds to B30 or A70. The screen column excludes the independent history veto.

| Preset and change | Stock → test | Test p95 | RGB MAE | Edit % | Temporal | Δ logit | Image screen |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | --- |
| A V1 | 28.683 → 28.759 | 29.011 | 0.0217 | 2.04 | 0.0418 | 0.0021 | experimental |
| A V2 | 28.526 → 28.558 | 29.002 | 0.0198 | 1.96 | 0.0384 | 0.0109 | near |
| A V3 | 28.694 → 28.968 | 29.335 | 0.0385 | 2.73 | 0.0725 | 0.0124 | experimental |
| A V4 | 28.679 → 28.406 | 28.584 | 0.0363 | 2.65 | 0.0692 | 0.0115 | experimental |
| A V5 | 28.446 → 28.539 | 28.965 | 0.0391 | 2.75 | 0.0738 | 0.0113 | experimental |
| A b00 | 28.612 → 28.178 | 28.369 | 0.1361 | 5.29 | 0.1904 | 0.2951 | rejected |
| A b01 | 28.219 → 28.372 | 28.701 | 0.0765 | 3.90 | 0.1212 | 0.1612 | experimental |
| A b02 | 28.400 → 28.489 | 28.793 | 0.0589 | 3.45 | 0.0873 | 0.1806 | experimental |
| A b03 | 28.413 → 28.461 | 28.584 | 0.0497 | 3.05 | 0.0917 | 0.1343 | experimental |
| A b04 | 28.318 → 28.585 | 28.727 | 0.1287 | 4.93 | 0.1768 | 0.3275 | experimental |
| A b66 | 28.429 → 28.559 | 28.781 | 0.0083 | 1.28 | 0.0164 | 0.0537 | near |
| A b67 | 28.421 → 28.487 | 28.630 | 0.0110 | 1.45 | 0.0215 | 0.0584 | near |
| A b68 | 28.467 → 28.653 | 28.812 | 0.0137 | 1.63 | 0.0268 | 0.0301 | near |
| A b69 | 28.431 → 28.514 | 28.666 | 0.0154 | 1.71 | 0.0300 | 0.0610 | near |
| B V1 | 8.738 → 8.843 | 9.067 | 1.0289 | 44.06 | 0.9196 | 0.2606 | rejected |
| B V2 | 8.741 → 9.043 | 9.109 | 1.0318 | 44.16 | 0.9223 | 0.2606 | rejected |
| B V3 | 8.825 → 8.895 | 9.054 | 1.0315 | 44.18 | 0.9215 | 0.2608 | rejected |
| B V4 | 8.696 → 8.799 | 8.876 | 0.1111 | 11.80 | 0.2040 | 0.2834 | rejected |
| B V5 | 8.722 → 8.856 | 9.267 | 0.1096 | 11.72 | 0.2026 | 0.2834 | rejected |
| B b00 | 8.780 → 8.888 | 8.987 | 0.6814 | 34.02 | 0.8733 | 3.8828 | rejected |
| B b01 | 8.797 → 8.861 | 8.957 | 0.6074 | 33.93 | 0.9099 | 4.2605 | rejected |
| B b02 | 8.796 → 8.795 | 8.961 | 0.5722 | 28.42 | 0.8823 | 1.9595 | rejected |
| B b28 | 8.833 → 8.815 | 8.927 | 0.2378 | 17.20 | 0.4135 | 0.6854 | rejected |
| B b29 | 8.712 → 8.699 | 8.756 | 0.1940 | 15.50 | 0.3467 | 0.5489 | rejected |

The worst B V3 crop on reset frame 3 showed a broad color shift in the dark region, visible in the signed difference map. On the worst A V4 reset crop, frame 2, error was much fainter. The two inspected crops do not establish scene coverage or temporal acceptability. Highlight, face, UI and disocclusion coverage remains incomplete.

### Separate references and branch isolation

With the original cut inputs restored, both trunks and both V0 heads reproduced the clean raw outputs exactly on two validation frames. Changing only the pooled entry path produced mean per-RGB-channel RMS errors of 11.27 and 16.63 raw codes in A, and 58.16 and 48.08 in B. Changing only the late adapter produced 1.06 and 1.10 in A, and 16.99 and 17.02 in B. Pooling does not make the adapter disposable. D1–D3 passed local normalized-row identities. They do not remove work from the required full-resolution path.

In the first validation frame, cancellation ratios exceeded 100 at 324 A elements and 742 B elements. With one raw code as the denominator floor, maximum ratios were about 681 and 774. The corresponding maximum local projection errors in that subset were 0.00102 and 0.00573. Ratio alone would overstate the error near zero.

A V2 reduced local logit RMS versus fixed-probability FP64 from 0.00415/0.00401 to 0.00033/0.00033 on the two validation frames. Some RGB channels moved farther away. B V2 lowered local logit RMS from 0.05000/0.05021 to 0.02167/0.02155 but its RGB projection errors grew markedly. Relative to the separate recovered-weight reconstruction, B01 moved proxy PSNR from 46.59/46.20 dB to 47.16/46.45 dB while the player rejected it. These controls answer different questions. None proves a faster, visually superior replacement.

All 32 signed V7 isolation probes passed for U8/U16, 1/2/4/8 windows and C4/8/16/32 storage. Physical padding and kernel choice are unknown. For U16, worst error versus the per-window real product reached 246 raw levels in a padded case. The 17-window CPU V6 prototype matched the scalar integer calculation and isolated every perturbation. No packed HVX lowering was established. No complete-graph win is attributed to batching.

## Precision and adapter controls

The B384 narrow V2 value mix widened to U16 with an explicit cast of the frozen U8 probabilities. Worst RGB MAE fell from 1.032 to 0.062 but relative edit error remained 8.80% and latency rose to 9.39 ms. V3 and V4 widening produced 9.12% and 8.80% respectively. For both families, C8, C16 and C32 zero padding of V2 retained its image and history failures. W8 folded V4 head weights did not pass either. These variants carry their own casts, memory costs and rounding. No kernel fusion claim is implied.

M1 removed the adapter multiply in the graph and changed both decoder and final FFN paths. Worst edit errors were 8.06% on A and 57.63% on B. M2 retained the multiplier and reduced those errors to 2.93% and 20.70%. Both variants failed history. No joint V/M deployment candidate qualified. The two-consumer D4 schedule preserved the original shortcut, including the late B conversion. B384 was byte-matched at 8.85 vs 8.78 ms. A512 preserved all 18 published shortcut slices and was byte-matched at 46.68 vs 46.34 ms. A640 was byte-matched at 120.29 vs 120.09 ms. A384 improved from 28.42 to 27.84 ms in the first isolated trial and from 28.35 to 27.83 ms on repeat.

## Limits and escalation

The study leaves training closed. The static, learned and reduced-detail lanes require a separate decision after practical dynamic alternatives and adequate scene coverage. No shortcut was discarded. A failed arithmetic rewrite does not establish that all exact layouts have been exhausted. The private tables retain timings and mismatches for rejected trials. No model-derived artifact belongs in Git or a portable release.
