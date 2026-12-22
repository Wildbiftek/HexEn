# Calibrating Auto on the local machine

**r15 renderer screening.** Use `--screen-renderers <run-directory>` on paired graphics trials from `scripts.pace_dx11`. The report checks device, player, configuration and effective routes. Graphics results stay separate from installed neural quality profiles. [Reproduction commands](R15_PIPELINE.md#reproduce-from-the-source-checkout).

For paired `pace_game` or `pace_dx11` runs with `--display-events`, use
`python -m scripts.renderer_report <run-directory>`. This diagnostic retains
timeouts and reports Windows display events separately from submissions.
The tuning screen rejects presentation failures even after the queue recovers.

**What Auto selects.** A calibration chooses from installed neural workloads. The optional Hybrid presenter requires a manually selected pair. Disable Auto when comparing the [two Hybrid presenters](../QUICKSTART.md#opaque-dxgi).

The [r13 display lab](R13_DISPLAY_LAB.md) adds a separate, model-free
`python -m scripts.tune_pipeline --screen-display results/display_lab/RUN`
report. It cannot install a synthetic result or change the player.

The pipeline tuner evaluates completed corrections on the installed graphs. It does not compile a ladder, change weights or switch Auto on. For graph scheduling, see [strip tuning](NPU_STRIP_TUNING.md).

## Run a calibration

Start with a real-time Preset B bundle. Close other heavy applications and keep the same power source throughout. These examples run on synthetic frames at 2880 × 1800. The first lists the valid choices. The second measures them in forward and reverse order.

```powershell
.\HexEn.ps1 --tune-pipeline --list
.\HexEn.ps1 --tune-pipeline --native --boost 1.35 --presets 2x_384_512 2x_512 --strategies off first balanced --min-fresh 38 --max-age 56 --rail SOC --seed 46
```

Read the printed run folder under `results/pipeline`. Each run has `runs.json` for individual measurements and `report.json` for the ranking. Repeat the comparison with a second seed before installing. Keep the reference, rates, gates and image controls fixed. Use `--stress` separately to exercise scene-cut rejection. A run with no passing candidates exits with code 2.

```powershell
.\HexEn.ps1 --tune-pipeline --native --boost 1.35 --presets 2x_384_512 --strategies off first --centers 45 60 --min-fresh 38 --max-age 56 --rail SOC --seed 93
.\HexEn.ps1 --tune-pipeline --install-report results\pipeline\run-EXAMPLE\report.json
```

Replace `run-EXAMPLE` with the chosen run. Alternatively, append `--install` to the measurement command. Installation requires at least two rounds of six seconds or more with a common energy source. It atomically replaces one local profile per model key. Any previous version is saved as `.json.bak`. For rollback, close HexEn, move the numbered JSON file out of `results/pipeline` and optionally restore its backup. Run folders and profiles are excluded from portable builds.

### Limit QNN execution time

Add `--max-qnn-ms 30` to require p95 QNN execution time of 30 ms or less **in every round**. This checks the measured total for the pass pair. The CPU bridge, image composition and time spent displaying an older correction are outside that measurement. Cached results cannot qualify as zero-time executions. The limit is optional and applies during calibration. It does not change the live clock policy.

~~~powershell
.\HexEn.ps1 --tune-pipeline --native --boost 1.35 --rail SOC --presets 2x_384_640 --reference 2x_512_640 --strategies off first --centers 45 --rounds 2 --seconds 8 --max-age 70 --max-qnn-ms 30 --seed 46
~~~

Check the rejection reasons in the console or each row's `reasons` in `report.json`. Passing the QNN budget alone does not qualify a preset. Check fresh corrections per second, age, suppression, source FPS and image error. Energy ranking still requires a common measured rail.

On X2 Elite Extreme with AC power, the command above ran two eight-second rounds per setting at 120 Hz. The CPU used the optimized NEON input conversion. The more demanding 512 → 640 reference is fixed across both rows. Both had zero suppression.

| Preset B 384 → 640 | Working grids | QNN median ms | Worst QNN p95 ms | Age p95 ms | Fresh/s | Weighted error |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| Uniform | 384 → 640 | 30.52 | 31.17 | 69.04 | 30.28 | 2.817 |
| First pass Step, 45% center | 320 → 640 | 28.12 | 28.81 | 64.77 | 32.16 | 2.598 |

Only Step passed every limit in these two rounds. An earlier sweep during graph compilation fell below 30 fresh corrections per second in one Step run, even though QNN stayed within budget. Step changes the first pass's sample positions. The second grid remains uniform and Local motion stays enabled. The result is specific to the generated scene. It does not establish bitwise equivalence, game FPS or battery savings.

## Use the result

Restart HexEn. Match the tested settings and turn on **Auto** in the top row (**Tools → Auto** in r8). For the example above choose Preset B, any real-time 2× preset, Native, 1.35× boost, Async and Local motion. Leave the NPU cap off. **Auto: CAL** means a measured choice is active. **Auto: ON** uses ordinary Auto. To take over, turn Auto off or pick a preset manually. Editing the calibrated sampling geometry also leaves Auto. Preview and outline stay available.

- The model key includes the manifest, sampled compiled context, context and runtime timestamps, and processor information. Recalibrate after changing builds, drivers, power plans or cooling. The key is only a cache hint.
- Auto checks AC or battery, frame dimensions, 1× or 2×, worker count, Sync or Async, Native or Fast, boost, motion, reprojection, NPU cap and Sync deadline. It expects 100% strength, neutral image controls, temporal 0.30, HUD Guard off and standard pair timing. It leaves stored manual sampling settings intact. Tiled still-image presets and `--no-prefs` skip calibration.
- Rows are sorted by score. A fallback must have at least 8% lower measured p95 age. Two consecutive over-budget windows step down. Eight clean windows with measured headroom allow a step up. Each window needs one second and at least 20 presents. Prolonged overload on the last choice returns control to ordinary Auto until the conditions change or Auto is cycled. Idle gaps reset the streaks.
- The replay rate is a test target. HexEn does not detect a game's target frame rate. Live feedback uses correction age and rejection. It does not poll energy sensors in the rendering loop.

## Preset B trial on Snapdragon X2 Elite Extreme

The 120 Hz command above set a delivery floor of 38 fresh corrections per second and a p95 age ceiling of 56 ms. Uniform 2×512 had the lowest image error on seed 46 (2.37), but missed both delivery targets at 33.29 fresh/s and 60.60 ms. First-pass Step on 384 → 512 ran 320 → 512 and kept the motion grid uniform. It reached 44.98 fresh/s at 60% center. The second sweep on seed 93 tested the center size.

| 384 → 512, seed 93 | Fresh/s | p95 age | SoC mJ per fresh | Weighted error |
| --- | ---: | ---: | ---: | ---: |
| Uniform | 40.63 | 52.32 ms | 578.3 | 3.251 |
| Step, 60% | 44.88 | 52.02 ms | 522.0 | 2.890 |
| Step, 45% | 44.86 | 52.03 ms | 515.9 | 2.838 |

Repeating the two Step settings on seed 46 also favored 45% (45.08 fresh/s, 506.0 mJ, error 2.886). Both sweeps used AC power, eight workers, Native, 1.35× boost, Async with Local motion, and no cap. Values are medians of two 11-second measurements per choice in opposite orders, each after two seconds of warmup. Suppression was zero in the table. An earlier high-contrast stress run with fast random edges triggered heavy suppression and qualified no choices.

The 45% result is a starting point for a moving scene. The small differences between center widths may vary by content. Uniform 2×512 remains useful when fidelity takes priority. Replay omits real game load, Windows capture and display presentation. The numbers do not predict game FPS, battery life or end-to-end input latency.

## Add an overload fallback

A 45% and a 60% center at the same graph sizes took almost the same time. Auto needs a genuinely faster choice to step down. The optional `--fallback-age` flag adds a separate, stricter age target. The normal fidelity gate still chooses the primary. Each fallback target applies the same tolerance relative to the most accurate candidate meeting that tighter deadline. A fast tier may therefore be visibly softer. Omit the flag for one shared quality threshold.

```powershell
.\HexEn.ps1 --tune-pipeline --native --boost 1.35 --rail SOC --presets 2x_384_512 2x_384 2x_320_384 2x_320 --strategies first off --centers 45 --min-fresh 38 --max-age 56 --fallback-age 40 --seed 46
```

The local Preset B run selected Step at 384 → 512 (working grids 320 → 512) and Step at 384 → 384 (320 → 384) under load. Synthetic p95 age changed from 51.97 to 36.09 ms. Weighted error rose from 2.89 to 4.32. The game started during the calibration sweep, so background power varied substantially. Use a quiet desktop when repeating it. After reviewing the report, install it as described above.

## Measure a game

Start a borderless game, close other HexEn instances, and leave the game in a reproducible scene with motion. Use a title that identifies one window. This example assumes the previous calibration has been installed. Keep the scene and camera as consistent as possible through the automatic restarts.

```powershell
.\HexEn.ps1 --qnn-session --title "Kingdom Come: Deliverance II" --preset 2x_384_512 --boost 1.35 --threads 8 --arms bypass pipeline_uniform pipeline_auto --seconds 12 --rounds 2
```

These two pipeline modes use Native, Async, Local motion and the original system capture interval. The timed Auto run reads only the calibration with saved preferences disabled. The session runner hides the panel, does not save images and alternates the test order. Inspect `summary.md` in the printed run folder. The calibrated frame counts show how much of a run actually used each grid. The [PresentMon service client](NPU_DEADLINES.md) measures the game's process separately. If the trace is unavailable, use the capture statistics only for diagnosing the overlay.

### KCD II on Snapdragon X2 Elite Extreme

At 2880 × 1800 on AC power the first profile exhausted its only effective choice after roughly four seconds. The comparison below used the new two-tier profile. It averaged two 12-second measurements per mode, alternating uniform, Auto, Auto, uniform. The game ran around 29 FPS. The earlier bypass runs measured 27.91 and 28.33 FPS in a separate sequence.

| Metric | Uniform 384 → 512 | Calibrated Auto |
| --- | ---: | ---: |
| Game FPS, PresentMon | 28.69 | 28.68 |
| Game frame interval p95 | 37.51 ms | 37.43 ms |
| Correction age p95 | 70.02 ms | 58.41 ms |
| Fresh corrections per second | 17.51 | 18.47 |
| NPU power | 3.17 W | 2.40 W |
| SoC power | 45.53 W | 44.21 W |
| NPU energy per fresh correction | 181.0 mJ | 130.1 mJ |

Auto used 320 → 512 for 135 presents and 320 → 384 for 616, with two startup presents outside calibration. The improvement involved reducing second-pass detail for most frames. Neither mode suppressed any corrections. The 56 ms target was still missed. Correction age starts at host processing and ends when Present returns. Too few source timestamps were available for an end-to-end latency claim. This short test measures one scene and does not establish battery-life gains or equivalent visual fidelity.

## Window capture timing

The [Capture panel](../QUICKSTART.md#window-capture-timing) now defaults to **Async only**. On supported systems HexEn requests a [Windows Graphics Capture minimum update interval](https://learn.microsoft.com/en-us/uwp/api/windows.graphics.capture.graphicscapturesession.minupdateinterval) of 1 ms for an Async window. This sets the minimum gap Windows allows between updates. Frame availability still depends on the game and the desktop. Whole-display capture and DXGI keep system timing.

### Repeat the comparison

Keep the game window and camera motion consistent. The first command holds both grids fixed. The second requires the installed two-tier calibration above. Both reverse the order in round two.

```powershell
.\HexEn.ps1 --qnn-session --title "Kingdom Come: Deliverance II" --preset 2x_384_512 --boost 1.35 --threads 8 --arms pipeline_fast pipeline_uniform --seconds 12 --rounds 2
.\HexEn.ps1 --qnn-session --title "Kingdom Come: Deliverance II" --preset 2x_384_512 --boost 1.35 --threads 8 --arms pipeline_auto_fast pipeline_auto --seconds 12 --rounds 2
```

`pipeline_uniform`, `pipeline_auto` and `pipeline_wake` explicitly use system timing so previous results remain reproducible. `pipeline_fast` forces the short interval and `pipeline_auto_fast` uses the new Async default. Interval comparisons require Window WGC captures for both sides. The fast runs must report 10,000 Windows ticks (1 ms). Check the system minimum too. A machine that already uses 1 ms offers no difference to test.

### KCD II results with calibrated Auto

Snapdragon X2 Elite Extreme on AC, 2880 × 1800, Preset B, Native, Local motion, 8 workers, boost 1.35. The window reported 16 ms before the request and 1 ms after. Each column averages two 12-second runs per policy, including the per-run p95 values. The order was 1 ms, system, system, 1 ms. PresentMon measured the game separately.

| Metric | System | 1 ms |
| --- | ---: | ---: |
| Game FPS | 29.00 | 29.03 |
| Game frame interval p95 | 37.34 ms | 37.19 ms |
| GPU readback wait (Map) p95 | 13.33 ms | 1.18 ms |
| Host dispatch p95 | 21.34 ms | 6.84 ms |
| Correction age p95 | 57.19 ms | 47.65 ms |
| Fresh corrections per second | 17.92 | 26.24 |
| NPU power | 2.45 W | 2.80 W |
| SoC power | 44.12 W | 43.01 W |
| Gross NPU energy per fresh correction | 136.70 mJ | 106.67 mJ |
| Gross SoC energy per fresh correction | 2465.98 mJ | 1638.38 mJ |

Both 1 ms runs cleared the 56 ms age target (48.09 and 47.21 ms). The system runs reached 56.99 and 57.39 ms. Across both runs, dispatch took longer than 12 ms for 17 of 687 new frames with the short interval and 92 of 633 with system timing. Redraws fell from 133 to 34. No edits were suppressed.

Auto changed grids during the tests. The second 1 ms run stayed at 320 → 512 for every calibrated frame, while the system runs used 320 → 384 most often. More frequent corrections raised average NPU power even as energy per correction fell. This short comparison cannot establish battery life or equal image quality.

A separate fixed 384 → 512 comparison also reduced Map p95 in both rounds, from 16.21 and 16.55 ms to 0.89 and 1.05 ms. Correction age reached 67.66 and 47.98 ms with the short interval, missing the target once. Higher GPU priority, separate graphics devices, delaying redraws and extra buffering gave no consistent advantage.

### Check the capture routes without a game

On an interactive Windows desktop with the local Preset B bundle, run the synthetic DX11 test. It opens temporary 960 × 540 windows and logs counters only.

```powershell
$env:HEXEN_TEST_DX11_BUNDLE = 'models\dlss5_presetb_unified'
.\.venv\Scripts\python.exe -B -m unittest discover -s tests -p test_dx11_capture.py -v
```

All eight cases used Window WGC on the test machine. Both legacy discard and flip presentation reported 16 ms in default Sync, 1 ms in default Async, 16 ms in Async with System selected and 1 ms in Sync with Always selected. Other hosts may lack interval control or use a monitor fallback.

### Reading the stage timings

The report separates the wait for a new frame from acquisition, copy, CPU read access (Map), host processing, composition, upload and Present. Each stage has its own distribution. Adding the p95 values would mix different frames. Dispatch ends when Present returns. Correction age follows the correction in use, which can be older than the current dispatch.

Windows sometimes timestamped frames several milliseconds ahead of the host clock. The report shows the signed offset and omits capture lead and source age when fewer than 80% of successful, unsuppressed presents have valid samples. These KCD II runs did not reach that threshold. None of the timings measure input-to-display latency.

New logs also track the original input age across redraws and the delay from publishing an Async correction to its first accepted Present return. These counters were validated on synthetic windows after the game trials. Older logs show a dash for missing fields.

## Adaptive capture

The [window timing options](../QUICKSTART.md#window-capture-timing) are independent of calibrated Auto. **Async only** remains the default. **Adaptive** and **Eco** are experimental and start with the same 1 ms Async window request. They leave Sync, DXGI and whole-display capture alone.

### Neon Abyss 2 at high refresh

A separate AC test used Preset B, calibrated Auto, Native, Local motion, 1.35 boost and eight workers at 2880 × 1800. Only the four uninterrupted 12-second runs were counted. Their order was 1 ms, System, System, 1 ms. These numbers compare the two fixed policies before adding Adaptive and Eco.

| Mean of per-run values | System | Async only |
| --- | ---: | ---: |
| Game submissions/s | 161.31 | 158.27 |
| Estimated game frames displayed/s | 119.04 | 117.99 |
| Successful overlay presents/s | 57.85 | 116.48 |
| Fresh neural corrections/s | 51.29 | 52.80 |
| Fresh correction age p95 | 51.91 ms | 40.60 ms |
| Age of all accepted corrections p95 | 56.21 ms | 53.67 ms |
| GPU readback p95 | 4.55 ms | 4.53 ms |
| NPU power | 4.29 W | 4.31 W |
| SoC power | 34.09 W | 38.71 W |

More opportunities to display a correction helped its first presentation. The extra work cost 4.62 W on the SoC rail. Auto varied the working grids and motion varied during play. These short trials cannot establish a change in game frame rate. The 1 ms runs suppressed 20 and 3 edits, versus 0 and 1 on System. The original counters cannot identify the cause.

The rate table now distinguishes game submissions, game frames reaching the display, successful HexEn presents and newly computed corrections. The game display estimate uses the time span between displayed frames from PresentMon, omits dropped submissions and requires complete display timings with at least 80% session coverage. A correction can cover several overlay frames.

### How pacing works

- **Adaptive** limits high rates on battery. **Eco** also does so on AC. Unknown power status keeps Adaptive at full rate. Power is sampled at most once a second.
- Two consecutive windows of at least 750 ms averaging 90 or more capture arrivals/s trigger a 16 ms minimum. A window below 45/s, a gap longer than 150 ms or a return to AC in Adaptive restores the 1 ms request on the next observed update. The gap between thresholds prevents repeated switching at 60 Hz. The controller counts host arrivals, excluding redraws.
- HexEn changes the minimum in the existing window session and checks the returned interval. A failed change stops further attempts for that attachment. The Capture panel reports the actual minimum when available.
- For Async unified models these modes can consume the pending correction on the first repeated frame instead of submitting the same sampled image again and waiting up to 35 ms for it. A changed view, snapshot, Sync or model change retains the normal processing path.

A synthetic 960 × 540 DX11 window alternating full-rate animation and slower motion produced three confirmed interval transitions in Eco. Adaptive stayed fast on AC. One Eco run included occluded presents, so these observations only establish switching behavior. The 2880 × 1800 power comparison and a physical battery run remain open.

### Repeatable capture tests

Run the following from a source checkout on an active desktop with the native compiler and a local Preset B bundle. It builds a temporary DX11 player in the run directory and uses a dim, scrolling 2880 × 1800 pattern. The session runner reverses the order in the second round, closes each window and writes `summary.md`. It never targets a game or saves screenshots. A locked desktop cannot run this capture test.

```powershell
.\HexEn.ps1 --qnn-session --synthetic-scroll --boost 1.35
```

For a game, use the title identifying its borderless window. This example uses fixed grids. Change the arms to `pipeline_auto_fast pipeline_auto_adaptive pipeline_auto_eco` for an installed calibration matching the current power source. `pipeline_fast` gives a 1 ms control without the repeat optimization.

```powershell
.\HexEn.ps1 --qnn-session --title "NeonAbyss2" --preset 2x_384_512 --boost 1.35 --arms pipeline_fast pipeline_adaptive pipeline_eco --seconds 12 --rounds 2
```

Inspect **Limited** before drawing conclusions about savings. Zero means the controller did not see a reason to restrict capture during the test. The **Reused** count is a subset of suppressed edits. A mismatch means the alignment check rejected the image, which can include a legitimate scene cut.

### Pan recovery experiment

The replay-only `--pan-recovery` option looks for a small translation after Local motion rejects a match. It checks 48 locations, verifies the offset against the whole-image RGB sample and requires independent support from at least three quadrants. It never modifies producer history. The production matcher stays unchanged and experimental reports cannot be installed.

```powershell
.\HexEn.ps1 --tune-pipeline --native --boost 1.35 --rail SOC --presets 2x_384_512 2x_384 --strategies first --centers 45 --seconds 6 --rounds 2 --max-age 56 --seed 91 --stress
```

Repeat with `--pan-recovery`, then repeat both with seed 108 in reverse order. The deliberately difficult sequence pans across textured edges behind an independently moving foreground at 120 Hz. Each cell averages four runs per setting, two per seed. Error is measured against the 512 two-pass current-frame reference. Lower is better.

| Working grids | Pan check | Suppressed | Fresh/s | Weighted error | Temporal error |
| --- | --- | ---: | ---: | ---: | ---: |
| 320 → 512 | Off | 48.1% | 36.58 | 5.636 | 5.594 |
| 320 → 512 | On | 17.1% | 44.33 | 4.679 | 4.825 |
| 320 → 384 | Off | 53.4% | 41.48 | 6.708 | 6.439 |
| 320 → 384 | On | 40.7% | 51.37 | 6.728 | 6.871 |

Neither grid passed the 5% suppression limit. The smaller grid also increased frame-to-frame error. Expect `No eligible result` and exit code 2 on these trials. These are synthetic stress results, independent of the Neon Abyss 2 observations.

## Matching and confidence

**Keep pan recovery in replay.** Scaling the search helped a little on the 384 grid. On 512 the r8 matcher already found the same offsets in our fixed-cadence test, and fading its corrections increased weighted error by 8.2%. None of the stress configurations met the 5% suppression limit. Live Local motion, existing profiles and Auto keep their previous behavior.

The control here is the r8 **experimental** matcher. All four modes use the same full-image check and require three supporting quadrants. **Scaled** sizes the search and sample spacing independently on each axis and caps the influence of foreground outliers when selecting a candidate. **Blend** uses the residual error and quadrant support to scale just the recovered neural correction. **Combined** applies both changes. Failed matches still show the current source. No policy writes a recovered edit into history.

### Timed comparison

Snapdragon X2 Elite Extreme on AC, 2880 × 1800 synthetic input at 120 Hz, Native, boost 1.35, eight threads, Async Local motion and first-pass foveation at 45%. Each row averages four six-second measurements after two seconds of warmup, reversing the order on the second round of each seed. The reference is a current-frame uniform 512 → 512 pass pair from the same model family. Age is the mean of per-run p95 correction ages. Error weights center, rim and temporal error 50%, 25% and 25%. Lower is better.

| Model | Working grids | Policy | Suppressed | Fresh/s | Age (ms) | Error | Temporal |
| --- | --- | --- | ---: | ---: | ---: | ---: | ---: |
| B | 320 → 384 | r8 | 40.55% | 50.40 | 35.53 | 6.702 | 6.791 |
| B | 320 → 384 | Scaled | 35.61% | 52.27 | 35.56 | 6.675 | 6.694 |
| B | 320 → 384 | Blend | 40.85% | 51.30 | 35.57 | 6.624 | 6.625 |
| B | 320 → 384 | Combined | 35.21% | 52.29 | 35.50 | 6.602 | 6.578 |
| B | 320 → 512 | r8 | 16.77% | 44.31 | 50.00 | 4.675 | 4.828 |
| B | 320 → 512 | Scaled | 16.46% | 43.90 | 50.59 | 4.652 | 4.785 |
| B | 320 → 512 | Blend | 16.86% | 44.39 | 51.74 | 5.103 | 5.061 |
| B | 320 → 512 | Combined | 16.76% | 44.11 | 51.78 | 5.117 | 5.078 |
| A | 320 → 384 | r8 | 58.90% | 17.42 | 103.25 | 9.334 | 8.283 |
| A | 320 → 384 | Scaled | 58.56% | 17.83 | 102.39 | 9.297 | 8.170 |
| A | 320 → 384 | Blend | 56.97% | 18.52 | 102.56 | 9.304 | 8.194 |
| A | 320 → 384 | Combined | 57.39% | 18.02 | 102.38 | 9.293 | 8.167 |
| A | 320 → 512 | r8 | 55.51% | 12.97 | 144.13 | 8.577 | 6.832 |
| A | 320 → 512 | Scaled | 54.08% | 12.64 | 144.09 | 8.584 | 6.841 |
| A | 320 → 512 | Blend | 55.26% | 12.79 | 144.08 | 8.632 | 6.825 |
| A | 320 → 512 | Combined | 53.76% | 13.00 | 144.02 | 8.633 | 6.849 |

The 64 stress runs used seeds 91 and 108. All 16 ordinary-motion control runs on B (seed 46) had zero suppression. On A the age alone exceeded the 56 ms budget on both grids. The next useful experiment there is reducing correction age before tuning match strength.

### Same corrections at fixed cadence

Timing can change which edit is available when a frame arrives. To isolate matching and blending, we replayed identical completed Preset B edits for all policies at 90, 120 and 144 Hz with simulated latencies of 16 ms for 384 and 21 ms for 512. These are test inputs. Each grid averages four stress seeds at three rates. Suppression counts only frames with a completed edit. Quality includes startup frames.

| Policy | 384 suppressed | 384 error | 384 temporal | 512 suppressed | 512 error | 512 temporal |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Live policy (off) | 49.05% | 6.8223 | 6.6597 | 43.20% | 5.5467 | 5.5628 |
| r8 | 41.86% | 6.7645 | 6.5535 | 10.07% | 4.5468 | 4.5649 |
| Scaled | 40.34% | 6.7526 | 6.5335 | 10.07% | 4.5468 | 4.5649 |
| Blend | 41.86% | 6.7832 | 6.6445 | 10.07% | 4.9193 | 4.8420 |
| Combined | 40.34% | 6.7765 | 6.6354 | 10.07% | 4.9193 | 4.8420 |
| Guarded | 40.34% | 6.7835 | 6.6561 | 10.07% | 4.5491 | 4.5565 |

On 384, the apparent timed win for Combined disappeared with identical edit timing. Scaled alone reduced suppression by 1.52 percentage points and weighted error by 0.18% relative to r8. Guarded delayed fading until the final quarter of the residual budget and used a smaller penalty for three-quadrant matches. It still lost to Scaled on 384. All six policies produced identical scores in four ordinary-motion controls at 120 Hz. These synthetic comparisons do not establish gameplay quality or battery life.

### Reproduce the comparison

```powershell
.\HexEn.ps1 --tune-pipeline --compare-pans --native --boost 1.35 --rail SOC --presets 2x_384_512 2x_384 --strategies first --centers 45 --rounds 2 --seconds 6 --max-age 56 --seed 91 --stress
.\.venv\Scripts\python.exe -B -m scripts.compare_pan_fidelity --seeds 91 108 133 207 --hz 120
```

Repeat the first command with seed 108, then run both seeds with `--bundle models\dlss5_preseta_unified`. For the B control use seed 46 and omit `--stress`. Repeat the second command at 90 and 144 Hz, then with `--normal --seeds 46 207 --hz 120`. Timed trials write `comparison.md`, `comparison.json` and `runs.json` under `results/pipeline/run-*`. Fixed trials write `results.json` under `results/pipeline/fixed-*`. Neither command installs a profile.

## Async input timing

The source harness supports `--include-predictive` to `--compare-cadence` for a three-way comparison and measures the oldest 5% of accepted corrections by stage. See the [Slipstream trials](SLIPSTREAM.md#which-timing-works).

Use `--compare-cadence` to compare automatic timing with the [experimental timing policy](ATTENTION_AND_TEMPORAL.md#longer-inference-times). This requires uncapped Async with Local motion. Run order reverses in the second round. Each trial writes `comparison.md`, `comparison.json` and `runs.json` under `results/pipeline/run-*`. No profile can be installed from this comparison.

~~~powershell
.\HexEn.ps1 --tune-pipeline --bundle models\dlss5_preseta_unified --compare-cadence --native --boost 1.35 --rail SOC --presets 1x_384 1x_448 --strategies off --rounds 2 --seconds 6 --max-age 56 --seed 46
~~~

**Pickup** measures how old the input is when inference starts. **First use** measures age on the first accepted presentation of a newly computed correction. **Age** also counts presentations that reuse it. The report gives the mean of per-run p95 values for all three. Check fresh corrections per second and suppression alongside age.

On the X2 Elite Extreme, this 120 Hz synthetic test produced the following two-round averages. The new timing policy remains optional. Other graph builds were still running during this comparison, so small differences may reflect system load.

| Preset A | Timing | Pickup ms | First use ms | Age ms | Fresh/s | Suppressed | Error |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 1×384 | Automatic | 7.98 | 43.97 | 60.64 | 33.18 | 0.1% | 5.568 |
| 1×384 | Fresh cadence | 0.54 | 35.93 | 60.51 | 29.81 | 0.8% | 5.562 |
| 1×448 | Automatic | 7.30 | 52.46 | 77.33 | 22.97 | 0% | 5.775 |
| 1×448 | Fresh cadence | 2.93 | 50.33 | 77.17 | 24.25 | 0% | 5.781 |

At 384 the first accepted correction arrived roughly one source interval sooner. Lower throughput meant more presentations reused it, so overall p95 age barely moved. Both grids still missed the 56 ms target. The earlier four-second screen on 320 → 384 recorded zero waits because the next input was outside the timing window.

### Checking delivery and energy together

The cadence report now tests every round against the configured limits for correction age, fresh corrections per second, suppression and presentation rate. It lists the failed limits even when the average passes. A measurement comparison cannot install a profile. The energy column uses the median gross millijoules per fresh correction on one rail and requires a common source and valid readings in every round. A dash means the measurements cannot be compared.

In the r9 follow-up, add `1x_320` to the preset list above and run it once with `--hz 90` and once with `--hz 120`. Each row shows automatic → fresh cadence on the same 2880 × 1800 synthetic replay with Preset A, Local motion, native composition, seed 46, 8 threads and two reversed six-second rounds. The age column averages the per-run p95. SoC energy includes other applications.

| Input | Grid | Age in ms | Fresh/s | SoC mJ per fresh |
| --- | --- | ---: | ---: | ---: |
| 90 Hz | 320 | 46.58 → 46.45 | 46.27 → 45.08 | 423 → 439 |
| 90 Hz | 384 | 68.75 → 57.57 | 32.29 → 30.08 | 688 → 657 |
| 90 Hz | 448 | 79.76 → 79.89 | 25.23 → 26.19 | 869 → 807 |
| 120 Hz | 320 | 43.93 → 43.91 | 45.20 → 46.86 | 482 → 464 |
| 120 Hz | 384 | 60.50 → 60.33 | 32.90 → 29.67 | 624 → 672 |
| 120 Hz | 448 | 77.05 → 76.96 | 20.98 → 24.40 | 1,015 → 866 |

Only 320 cleared the 56 ms age and 30 fresh/s targets in every round at both rates. Start there for that budget. At 90 Hz, cadence saved about one frame of age on 384 but still missed 56 ms. At 120 Hz the same mode improved first use from 43.93 to 35.63 ms while lowering fresh delivery below 30/s. Leave automatic timing as the default. The 90 Hz 448 cadence arm took zero waits, so differences in that row do not establish a scheduling gain. These short runs do not predict gameplay or battery life.

### Does faster A384 inference deliver a newer correction?

We repeated the seed 46 cadence test on the matched five-graph control and the [D4 A384 trial](FIDELITY_RESULTS.md). Both use the same front and back weights and only the 384 graph changed. The player sampled the same moving 2880 × 1800 scene, with native composition, 1.35× Boost, eight threads, Local motion and a shared 2×512 reference. Each rate used two reversed rounds of stock and D4 under both policies. The full 120 Hz comparison was repeated after a missing power window. The table uses the complete runs with Windows SoC counters on AC.

| Input and timing | Median QNN ms | Correction age p95 ms | Fresh/s | Gross SoC mJ per fresh |
| --- | ---: | ---: | ---: | ---: |
| 90 Hz automatic | 29.11 → 28.64 | 68.58 → 68.48 | 33.34 → 33.52 | 564 → 557 |
| 90 Hz cadence | 29.35 → 28.84 | 57.66 → 57.76 | 30.08 → 30.94 | 590 → 582 |
| 120 Hz automatic | 29.11 → 28.62 | 60.52 → 60.37 | 32.92 → 32.49 | 636 → 645 |
| 120 Hz cadence | 29.36 → 28.65 | 60.41 → 60.44 | 29.61 → 31.90 | 668 → 639 |

Each cell shows stock → D4. Timings average the two per-run statistics. D4 improved execution in all four comparisons. Age changed by less than 0.2 ms in every row. At 120 Hz with cadence the trial accepted more corrections per second, but first-use p95 rose from 35.71 to 43.72 ms. The faster graph reached a different part of the input cycle. No row reached the 56 ms age target. Keep the existing defaults. Treat energy as a short synthetic measurement and compare only within a row.

### When a shorter wait helps

We repeated the comparison on seed 93 with both the 60 Hz and 120 Hz targets. The B trials used the 384 → 640 preset, first-pass Step at 45% when specified, a 512 → 640 reference and seven seconds per run. The A trials used the previous A settings and six seconds. These paired tests ran under CPU compilation load. Read each comparison within its row.

| Source | Preset | p95 age, automatic → cadence (ms) | Fresh/s, automatic → cadence |
| --- | --- | ---: | ---: |
| 60 Hz | A 1×384 | 68.94 → 52.43 | 33.33 → 28.87 |
| 60 Hz | A 1×448 | 85.67 → 85.70 | 24.32 → 23.99 |
| 60 Hz | A 320 → 384 | 102.57 → 102.64 | 19.57 → 19.56 |
| 60 Hz | B 384 → 640 uniform | 77.53 → 69.44 | 28.97 → 28.41 |
| 60 Hz | B 384 → 640 Step | 69.41 → 52.85 | 30.50 → 28.81 |
| 120 Hz | B 384 → 640 uniform | 69.30 → 69.24 | 29.31 → 28.97 |
| 120 Hz | B 384 → 640 Step | 68.92 → 61.03 | 32.04 → 29.70 |

On A 1×384 at 60 Hz, the new policy met the 56 ms age goal but fell below 30 fresh corrections per second. A 1×448 and 320 → 384 never entered the wait window. For those settings the extra timing option adds no demonstrated benefit. The B Step pair reduced age by about one display interval at each rate. A dedicated first-pass profile still requires a separate calibration with the normal timing policy.

## Low frame rates and early refresh

**Leave early refresh off for lower correction age.** The experimental `--early-refresh` switch is for comparing correction throughput when live Async Windows Graphics Capture (WGC) runs slowly. It is session-only. It leaves the installed calibration and model files untouched.

When recent capture intervals average at least 24 ms, the display worker can check for a completed result 25 ms after dispatching an input. A new WGC frame takes priority. The check requires an unconsumed correction for the exact staging image and no later submission. A timeout on an unchanged image can drain the result without sending that image through the producer again. No new wait is inserted before presenting an incoming game frame. Sync, DXGI and headless replay retain their normal scheduling.

To repeat the comparison with the two-tier profile above and a running game, use the session runner. Both arms use system capture timing. The `pipeline_wake` arm turns on early refresh and `pipeline_auto` provides the control.

```powershell
.\HexEn.ps1 --qnn-session --title "Kingdom Come: Deliverance II" --preset 2x_384_512 --boost 1.35 --threads 8 --arms pipeline_wake pipeline_auto --seconds 10 --rounds 2
```

### KCD II scheduling trial

At 2880 × 1800 on AC, two rounds in opposite orders produced the following means. PresentMon measured game timing. Dispatch measures host processing start through Present return for a newly captured image. Correction age also includes how long a previously computed edit has been carried forward.

| Metric | Calibrated Auto | Early refresh |
| --- | ---: | ---: |
| Game FPS | 28.83 | 29.05 |
| Game frame interval p95 | 37.52 ms | 37.10 ms |
| Fresh corrections per second | 18.28 | 22.90 |
| Correction age p95 | 65.67 ms | 75.41 ms |
| Fresh correction age p95 | 63.56 ms | 69.05 ms |
| Median dispatch | 3.83 ms | 5.50 ms |
| CPU ms per fresh correction | 25.45 | 21.96 |
| NPU mJ per fresh correction | 140.57 | 114.07 |
| Mean SoC power | 43.90 W | 45.19 W |

The 25 ms check produced 235 additional gap updates across the two trials. Total overlay presents went from 627 to 767. Auto switched grids during these runs and sometimes returned to ordinary Auto. The experimental arm suppressed three edits versus zero for the control. This is a short comparison of policies under load. It does not establish a game FPS or battery-life improvement. A later safeguard preserves the original timeout when an early check misses.

Three earlier prototypes were discarded. Waking on every qualifying publication increased p95 age by 10.6 ms. Waiting for the current correction increased median dispatch by 18.5 ms. Restricting that wait to stale edits still worsened p95 age by 21.1 ms. Keep the dispatch and fresh-age columns in view when evaluating future changes. A higher correction count alone can hide an older tail.

## What the scores mean

The tuner replays a panning background and independently moving foreground. `--frames-list` accepts a local text file containing 2–96 paths to raw BGRA frames of the same size, relative to that list. Keep source material private. Temporary frames and reference pixels are removed on normal exit. No game capture is required.

A uniform current-frame render at `--reference` with temporal history off supplies the comparison. The measured path uses normal temporal processing. Each displayed result is sampled every 20 pixels in both directions, including suppressed corrections. The error combines mean absolute error in the central 60% by width and height (50% weight), the outer 10% border (25%) and changes in the signed residual over time (25%). Units are 8-bit channel levels. This measures agreement with a chosen reference. It cannot establish perceptual preference.

Every round must pass the requested minimum display rate, fresh corrections per second, p95 age and maximum suppression fraction. The default display floor is 95% of the replay rate. Among passing choices the median error must be within `--tolerance` (default 0.25) of the lowest median error. Lower scores win. Each term is relative to the best passing value for that term.

| Term | Weight |
| --- | ---: |
| Image and temporal error | 40% |
| p95 correction age | 20% |
| Gross energy per fresh correction | 20% |
| Process CPU time per fresh correction | 10% |
| Inverse fresh correction rate | 10% |

The automatic rail preference is SoC then NPU. Every run must have the same source on the chosen rail. Missing energy disables the term for the entire comparison and blocks installation. The SoC rail includes other applications. These are gross measurements without an idle subtraction. Avoid comparing scores across different sweeps.

For Sync, try `--mode sync --hz 60 --reference 1x_512 --presets 1x_448 1x_512 --strategies off single --deadlines 0 60`. Async supports uniform sampling or first-pass `first` (Step), `balanced` and `dense`. Sync also supports `both`, `mixed` and `fast` where the installed ladder permits them. Use `--threads 4 6 8`, `--motion both`, `--caps 0 40` or `--bundle` for targeted experiments. The governor never changes these user choices.

## Whole-SoC energy, three objectives & atomic rollback

In r20, `tune_pipeline.py` adds `--objective {performance,balanced,efficiency}`, `--interleave-bypass` (paired incremental SoC energy subtraction alongside extended `GPU`/`MEMORY`/`INFRA`/`CPU_CLUSTER_0/1/2` PDH rails), `pareto_frontier()` dominance reporting, `--profile-home`, and atomic `--rollback-profile <key>` restoration while preserving Auto `version=1` compatibility. See [r20 Whole-SoC Energy Tuning](R20_PROFILE_GUIDED_ENERGY.md) for Preset A/B 60 Hz calibrations, repeated-frame work accounting, and offscreen DX12 GPU-contended measurements.
