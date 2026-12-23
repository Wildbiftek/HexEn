# r25 lab · Adreno motion-guided framewarp

**Source experiment.** Predict a complete HDR frame from three recent real frames. The live Vulkan test player warps finished, enhanced images. [Capture guides](#compact-original-guides-and-camera-guided-fill) can estimate motion from the original frames. The separate offline tool also accepts original frames and needs no neural weights. Both run motion estimation on Adreno. DX12 Overlap remains the player default. Neither experiment needs a game add-on.

## Live Vulkan on generated HDR motion

Build the prime Vulkan player on the X2 test system with the native toolchain, Vulkan headers, glslang, a working Preset B bundle and the project power and presentation collectors. The source-only switches are `--vk-warp-shadow` and `--vk-warp-fill`. Use the runner below so it also configures the three-buffer window capture, direct compute queue, independent pickup, host grid upload and late selection. Keep the desktop unlocked. The runner opens its own moving test window and writes numeric results to a new folder under `results/async-vulkan`.

```powershell
$py = ".\.venv\Scripts\python.exe"
& $py -B -m scripts.async_vulkan --prime
& $py -B -m scripts.async_duel --modes zero-compute-warp-shadow zero-compute-warp-fill --load 10 --source-interval 4 --resize --verify --seconds 13 --once
& $py -B -m scripts.async_duel --modes zero-compute-host zero-compute-warp-fill --load 10 --source-interval 2 --seconds 25
# Replace RUN with the numbered timing folder printed by the previous command
& $py -B -m scripts.async_duel_report results/async-vulkan/RUN
```

The report produces `comparison.html` and `summary.json`. Use the Framewarp table for combined displays. Other cadence and correction tables track the real path. Only score timing runs with verification and resize disabled. For the pressure comparison use `--graphics 1 --seconds 11`. On a 120 Hz desktop, source intervals 1, 2 and 4 target 120, 60 and 30 Hz respectively. Generated loads 10, 11 and 12 select a four-pixel pan, a stationary field with a changing frame counter and a five-pixel pan.

**Shadow** keeps a three-image scRGB history on the GPU. The direct WGC handoff stays intact. By default each admitted real frame adds one GPU history copy. The [dual-target experiment](#writing-history-in-the-real-draw) removes that copy. The shader records a small grid of changed-pixel votes. Only aggregate counters, IDs and timings are logged. Shadow never presents a prediction.

**Fixed Fill** uses the same predictor. It may place **one** half-interval prediction between successive real presentations. Neither neural input nor motion history receives that prediction. Windows presentation IDs advance independently from real capture and inference IDs. The predictor estimates an empty refresh from recent cadence. It cannot know in advance when the next real frame will arrive.

* Require at least 1.85 refresh periods per source interval, consistent source and arrival timing, and a retired previous draw. Skip history copies when these checks fail. Gaps over 52 ms reset history.
* During the capture wait, a WGC signal preempts optional work. Require motion on at least 5% of the sampled grid, time left before the next expected real frame, previous presentation retirement and a nonblocking swapchain acquisition. A GPU dispatch already submitted can still compete with new work.
* After three low-motion predictions skip four inputs before rebuilding history. Missing timing support, unsupported formats and absent QCOM functionality disqualify the experiment. The player does not automatically opt in.

### Variable cadence

The two variable schedules set `--vk-variable` and write real history in the same draw. Use **variable Shadow** to measure prediction without submitting any extra frames. **Variable Fill** can present one extra frame per real input. Compare against **target Fill** to keep the same history path with fixed timing.

```powershell
& $py -B -m scripts.async_duel --modes zero-compute-target-fill zero-compute-variable-fill --load 13 --seconds 14 --once
& $py -B -m scripts.async_duel --modes zero-compute-variable-shadow zero-compute-variable-fill --load 14 --source-interval 4 --seconds 11 --once
& $py -B -m scripts.async_duel --modes zero-compute-variable-fill --load 10 --source-interval 4 --resize --verify --seconds 13 --once
```

* Three admitted real frames suffice. The latest source interval must span at least 1.85 refreshes and at most 65 ms. The two intervals can differ by up to 2×, with 0.25 ms allowance for timestamp noise. Capture pickup jitter and a busy previous draw can still reset history.
* For A → B → C, the shader scales B → C displacement by the duration of A → B divided by the duration of B → C when checking motion against A. Only source timestamps enter this ratio. A separate local clock measures elapsed time since pickup. After the draw clears, the player estimates the first refresh with room for prediction and submission using recent GPU durations. Lead is the target age divided by the latest source interval. A new capture interrupts the wait.
* Under 5% global coverage, require at least 12 confident changed samples in an 8 × 8 region of the vote grid. Stationary regions still hold their pixels. The report separates history rejections from prediction deadlines, swapchain waits and low motion. Local passes are candidates and can still miss presentation.
* Load 13 cycles the source through 2, 4, 3 and 4 refreshes per frame, moving one pixel per requested refresh. Load 14 scrolls a patch covering 1/64 of the screen. The resize verifier uses the chosen lead on the four-pixel pan. Its image error check only applies to load 10.

On the X2-90 at 120 Hz, a 14-second load 13 comparison produced 36.94 → 51.17 confirmed displays/s, including 129 extra frames in the measured window. Both traces had complete display events. The p95 display gap stayed near 33.4 ms. SoC power rose from 20.00 to 20.69 W and energy per display fell from 542 to 404 mJ. A local patch passed the regional check 316 times and the static test submitted no predictions. The resize run checked 11 identical history attachments, with sampled mean absolute error falling from 0.02824 to 0.00221. Five unequal-interval translations matched the scalar shader. These are generated workloads.

### Clair Obscur on Adreno X2-90

**Keep Fill experimental.** Eight focused runs used the external Vulkan player, window capture at 2880 × 1800 HDR, Preset B 320 → 384, Full, Async and Local Motion. The game folder was untouched. The first six runs compared the host control, Shadow and Fill in both orders for 13 seconds each. A lighter camera pan used Fill and the control for 12 seconds each. No game images were saved.

| Fill trial | Game presents/s | Real frames processed | History copies | Predictions started | Predictions displayed |
| --- | ---: | ---: | ---: | ---: | ---: |
| First scene, forward | 23.86 | 307 | 31 | 3 | 0 |
| First scene, reverse | 23.54 | 296 | 23 | 4 | 0 |
| Lighter pan | 27.69 | 323 | 4 | 0 | 0 |

Rates use the measured power window. Work counters include startup. In the first scene only three predictions reached the motion check. Each fell below 3% coverage, short of the 5% threshold. During the pan, the middle 80% of capture drain intervals spanned 28.3–45.2 ms. The history requirements never held long enough to start a prediction. The original counters combine several rejection reasons, so these runs cannot isolate GPU fence delays from timing jitter. There is no demonstrated gameplay benefit. These measurements predate the variable scheduler.

#### Variable timing follow-up

Six focused 12-second runs used the dual-target path in both orders with the same player settings. No administrator access, game installation changes or saved images were needed. The history and dispatch counts below include startup. Windows display counts cover the interior power measurement window only. All six traces matched every presentation in that window.

| Mode | Histories / real frames | Starts | Reached motion check | Confirmed fills | Game Hz | SoC W |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Fixed Fill | 39 / 299 | 8 | 5 | 0 | 24.20 | 49.41 |
| Variable Shadow | 186 / 271 | 55 | 17 | 0 | 22.71 | 47.06 |
| Variable Fill | 221 / 325 | 38 | 7 | 1 | 28.46 | 48.98 |
| Variable Fill | 223 / 313 | 37 | 5 | 0 | 27.41 | 49.50 |
| Variable Shadow | 236 / 318 | 50 | 14 | 0 | 27.84 | 47.02 |
| Fixed Fill | 42 / 351 | 9 | 6 | 0 | 29.87 | 42.32 |

Variable Fill reduced interval jitter rejections from 371 to 5. Of 75 starts, 54 waits expired, nine were interrupted and 12 reached the confidence test. Ten failed that test and one of the remaining two ran out of time waiting for the previous presentation. GPU timestamps on completed work exclude scheduling before dispatch and cannot explain all missed deadlines. Source rates varied too much to attribute the power difference to Framewarp alone. Keep the feature opt-in.

A separate 12-second pan in each mode ran at 21.7–21.9 game presents/s. All 59 variable starts are accounted for. The wait expired on 24, eight were interrupted, 21 lacked motion support and six were submitted. All six passed via regional support with 0.18–1.43% sampled coverage. Two appeared within the scored window, versus zero for fixed Fill. Median real pickup-to-display time rose from 25.7 to 40.3 ms even though the p95 combined display gap fell from 108.3 to 92.3 ms. This single pair cannot establish a pacing win. No gameplay pixels were inspected. Next, measure submission-to-ready time including queue residence and reject work unlikely to finish before the intended refresh.

### Scheduling for GPU queue residence

Use the same prime player for both sides of a comparison. **Timed Fill** instruments the previous variable policy. **Queue Fill** uses the same clock queries to schedule predictions. **Queue Shadow** measures the new policy without showing predictions. These require Vulkan calibrated timestamps with both the device and Windows performance counter domains. The fixed and ordinary variable paths still run without calibration.

```powershell
& $py -B -m scripts.async_duel --modes zero-compute-timed-fill zero-compute-queue-fill --load 13 --seconds 12
& $py -B -m scripts.async_duel --modes zero-compute-timed-fill zero-compute-queue-fill --load 10 --source-interval 4 --groups 4 --rate 45 --seconds 12
& $py -B -m scripts.async_duel_report results/async-vulkan/RUN
```

The first GPU timestamp estimates the time from entering Vulkan submission to the top of the pipeline, including driver work. The second timestamp includes stalls inside the GPU interval. Neither identifies the Windows scheduling cause. The time until the host sees a signaled fence is an upper bound. The scheduler ignores this upper bound when estimating GPU service time. It reads late queries only after their fence completes, before that slot can be reused. The report separates completed, expired and interrupted attempts and flags missing or invalid samples.

Queue Fill keeps the original timing margin for small delays. Under pressure it uses a moving estimate of submission through GPU completion to pick a later refresh or skip optional work. The real-frame deadline stays fixed. The extra reserve decays to zero after 300 ms without observations. A probe after that pause also starts a fresh pressure count. Repeated substantial overruns suspend history writes for 3, 6 and then 12 real inputs. The next prediction needs three new real frames. No extra graphics queue or background polling thread is required.

In the initial generated pressure test, the first GPU timestamp often appeared within 1 ms of submission while the interval between timestamps reached about 19 ms. Budgeting only for the first delay lost fresh corrections. Always reserving extra time also reduced useful fills on lighter workloads. The final policy uses the original margin until it observes a significant delay.

In one load 13 comparison on the X2-90, Timed Fill and Queue Fill respectively delivered 53.37 and 50.84 displays/s, 36.19 and 36.81 fresh corrections/s, and 20.61 and 19.29 W SoC. Whole-system power went from 42.95 to 43.27 W. Both display gaps were 33.37 ms at p95. The first resize test of the lighter margin produced 346 valid calibrated samples. The four-pixel pan error fell from 0.02870 held to 0.00276 predicted. A single pair cannot establish a power advantage.

A four-run generated pressure retest used a 30 Hz pan, a competing DX12 producer with four groups at 45 batches/s and 13 seconds per run. Across both orders Timed Fill started 366 predictions with 360 expired waits. Queue Fill started 110 with 54 expiries. Queue Fill's median submission-to-first-marker delay was about 17 ms with a further 2.1 ms between markers. The two Queue Fill runs had median time budgets of 14.1 and 22.0 ms. That difference was enough for 0 and 36 confirmed fills, respectively, during the scored windows. Both controls had incomplete presentation timestamps. Do not compare their display rates. SoC power changed from 44.69 to 44.99 W in one order and from 45.31 to 44.41 W in the other. Fewer missed predictions have yet to translate into consistent pacing or power savings.

For a game comparison, use a repeatable moving borderless HDR view and a single foreground game process. The following commands collect timings only and leave the installation untouched. Keep the game in focus throughout. Replace RUN with the resulting folder name.

```powershell
$game = Get-Process -Name SandFall-Win64-Shipping -ErrorAction Stop
& $py -B -m scripts.async_duel --pid $game.Id --modes zero-compute-host zero-compute-timed-fill zero-compute-queue-fill --seconds 12
& $py -B -m scripts.async_duel_report results/async-vulkan/RUN
```

#### Clair Obscur with calibrated prediction timings

Six 12-second focused runs on Adreno X2-90 used the same moving 2880 × 1800 HDR scene, Preset B 320 → 384, Async Full, Local Motion and three-buffer window capture. The external player ran ordinary host Vulkan, Timed Fill and Queue Fill, then reversed the order. All six runs had complete Windows display timings in the interior power window. The table uses that window. Attempt counts below cover entire runs, including warmup. The player saved no game images.

| Schedule | Game Hz | Fresh corrections/s | Displayed fills | Gap p95 ms | Real pickup to display p50 ms | SoC W |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Host | 26.94 | 14.03 | 0 | 83.71 | 37.37 | 47.36 |
| Timed Fill | 25.40 | 14.33 | 1 | 83.73 | 39.19 | 46.47 |
| Queue Fill | 24.28 | 13.35 | 1 | 92.05 | 41.78 | 46.10 |
| Queue Fill | 25.76 | 14.58 | 1 | 75.39 | 34.62 | 46.78 |
| Timed Fill | 23.93 | 13.45 | 1 | 92.08 | 45.03 | 46.71 |
| Host | 25.17 | 13.86 | 0 | 92.07 | 38.38 | 45.68 |

Queue Fill started 60 predictions against 94 for Timed Fill. Expired waits fell from 43 to 27, with nearly the same expiry fraction. In 18 of those 27 Queue Fill expiries the first GPU timestamp alone was already beyond budget. Eleven more predictions were interrupted. Of the 22 reaching the motion check, 19 lacked confident motion. Both schedulers added just two measured displays. Mean SoC power across the two runs was 46.52 W for Host, 46.59 W for Timed Fill and 46.44 W for Queue Fill. The direction of the difference reversed between orders. Keep Framewarp experimental.

### Checking motion before full resolution

`zero-compute-precheck-fill` uses Queue Fill timing with a sparse GPU check. Each 8 × 8 workgroup evaluates 64 existing motion votes at 16-pixel spacing. The same consensus, projection, RGB change and regional thresholds apply. Either a regional pass or 5% total support enables the full HDR dispatch. The GPU writes the indirect command on the same queue. Real history writes and motion estimation still run. The CPU reads the count and decision after the existing fence. During steady motion the player returns to the original full shader after two qualifying predictions. Two consecutive low-motion results restore the sparse path. Interrupted attempts do not count toward either threshold.

With `--verify`, the full shader always runs and its motion count and acceptance decision must match the sparse check. All 552 completed checks matched over generated loads 10, 11 and 14. Load 10 also recreated both HDR extents. The full pan's sampled error fell from 0.02831 held to 0.00226 predicted. The sparse check concerns prediction eligibility. These tests do not assess gameplay artifacts.

```powershell
& $py -B -m scripts.async_duel --modes zero-compute-precheck-fill --load 10 --source-interval 4 --resize --verify --seconds 13 --once
& $py -B -m scripts.async_duel --modes zero-compute-queue-fill zero-compute-precheck-fill --load 11 --source-interval 4 --seconds 11
```

Generated static HDR trials skipped all 210 full predictions across two runs. In those runs median GPU time went from 2.27 to 1.44 ms and SoC power fell in both orders. With a continually moving patch, the adaptive path used the sparse check just twice in 313 attempts. Load 15 alternates 60 stationary and 60 moving patch frames. It avoided 58 full writes per run, but SoC power increased by 1.2–1.7 W in that pair of comparisons. Some display traces were incomplete. Treat the avoided writes as a work reduction only. A 2880 × 1800 FP16 RGBA image has 39.55 MiB of logical data. Actual DRAM traffic can differ.

For the source-only `zero-compute-precheck-fill-eco` schedule the runner sets CPU FastRPC polling to 250 µs. In a separate pair of load 15 tests the ordinary and shorter polling schedules respectively delivered 26.17 and 26.08–26.12 fresh corrections/s. Power fell from 17.56 to 17.11 W in forward order and from 17.06 to 16.88 W in reverse. Display rate went from 44.07 to 43.25 and 44.07 to 44.08 Hz. Keep the normal preset policy for general use.

#### In-game verification of the sparse check

Another six focused Clair Obscur runs used the same HDR configuration for 10 seconds each, reversing the order after the first three. All six display traces were complete. Rates and energy below pool the interior windows by duration. Coverage is the fraction of observed time between consecutive real displays for which the real path selected a valid correction. It does not grade the image or treat predictions as new corrections.

| Schedule | Game Hz | Fresh/s | Coverage | Extra displays | SoC W | J/fresh |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Queue Fill | 25.31 | 14.39 | 83.5% | 2 | 45.55 | 3.165 |
| Adaptive precheck | 24.29 | 14.18 | 71.8% | 2 | 44.72 | 3.154 |
| Adaptive precheck, 250 µs polling | 25.63 | 14.35 | 88.0% | 0 | 46.51 | 3.241 |

With normal polling the early check ran on 58 of 64 attempts and avoided 48 full HDR writes across both complete sessions. The remaining six attempts used the direct shader during sustained motion. This removed about 1.85 GiB of logical image writes. Average GPU power was 18.70 W versus 19.01 W. The source rate differed and correction coverage fell by 11.7 percentage points. The 0.3% change in joules per fresh correction is too small for a reliable efficiency claim. Shorter polling consumed more power in the game despite the synthetic result.

### Predicting motion before GPU submission

The three source-only Vulkan trials below build on `zero-compute-precheck-fill`. All preserve normal real-frame rendering, the GPU motion thresholds and the real-frame deadline. None changes the player default.

* `zero-compute-motion-observe-fill` scores the CPU decision and submits every remaining candidate. GPU verdicts include attempts interrupted by a capture or completed late. The scorer excludes hypothetical skips from its vote history. The observed sequence still reflects the GPU workload and cooldowns of the original schedule.
* `zero-compute-motion-gate-fill` skips the optional GPU work on a negative decision. Skips have no GPU verdict. A GPU pass can still miss its presentation deadline.
* `zero-compute-motion-idle-fill` also avoids writing full-resolution history for up to five subsequent real draws after a quiet rejection. Each eligible draw first checks the previous two completed inputs. Renewed activity rebuilds three consecutive history frames before prediction can resume.

Oryon reads the existing mapped FP16 neural inputs after the graphics fence. Three consecutive slots must agree on dimensions and layout. Missing data lets the GPU decide. A 16 × 16 region measures RGB change common to both intervals. A local displacement check compares an 8 × 8 green-channel patch across the two intervals with 12 nearby offsets. An offset must reduce absolute error by more than 35% and keep mean error below 0.05. A matching patch can rescue a small moving object. Ambiguous activity needs two recent GPU counts below 12 moving samples before suppression. The next ambiguous candidate gets a probe. Quiet sequences get a probe every eighth opportunity. No additional GPU readback, image files or model are required.

In the first two 22-second Clair Obscur observations, change magnitude alone admitted all 117 opportunities even though only seven passed GPU motion checks. The revised predictor added the displacement and recent support checks. On generated HDR content, the following decisions were scored before enabling skips.

| Generated test | GPU passes kept | GPU passes missed | Rejections identified / GPU rejects |
| --- | ---: | ---: | ---: |
| 4 px pan with resize | 339 | 0 | 0 / 0 |
| Stationary with frame ID | 0 | 0 | 66 / 75 |
| Moving patch, 1/64 of frame | 187 | 0 | 0 / 0 |
| Patch stopping and restarting | 161 | 0 | 54 / 60 |

All 821 completed verification comparisons agreed between the sparse and full GPU paths. One more GPU decision retired after interruption. The pan's sampled mean absolute error was 0.00221 versus 0.02823 for holding. These tests cover the generated fixtures only.

```powershell
& $py -B -m scripts.async_duel --modes zero-compute-motion-observe-fill --load 10 --source-interval 4 --resize --verify --seconds 13 --once
& $py -B -m scripts.async_duel --modes zero-compute-precheck-fill zero-compute-motion-idle-fill --load 15 --source-interval 4 --seconds 13
```

On the 30 Hz stop/start fixture, four 13-second trials in forward and reverse order compared the GPU precheck with active prediction and idle history suppression. Each schedule produced 114 confirmed extra displays per interior window and 100% measured real-frame correction coverage. Fresh corrections averaged 26.18/s and 26.22/s respectively. Across the complete sessions, optional GPU submissions fell from 492 to 379 and history writes fell from 589 to 531. These are net differences between schedules with different cooldowns. The 228 idle history vetoes cannot be counted as 228 net savings. Average SoC power fell from 18.19 to 18.06 W but the direction reversed between orders.

#### Clair Obscur with motion admission

Six focused 12-second trials at 2880 × 1800 HDR ran in forward and reverse order. All six interior display event sets were complete and unflagged. Throughput and power are weighted by measured duration. Coverage uses the observed time between real displays. The extra display count sums each pair of interior windows. The motion decisions below cover the whole sessions.

| Schedule | Game Hz | Fresh/s | Coverage | Extra displays | SoC W | J/fresh |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| GPU precheck | 26.21 | 14.10 | 81.4% | 3 | 45.21 | 3.207 |
| CPU observer | 27.18 | 14.37 | 82.7% | 1 | 45.09 | 3.138 |
| CPU gate with idle history | 24.45 | 13.61 | 92.5% | 4 | 43.67 | 3.209 |

The observer kept all 15 GPU passes and anticipated just 1 of 46 rejections. The active gate admitted all 70 candidates, including 56 GPU rejections. It suppressed no history writes. Its median CPU decision took 4.9 and 5.3 µs. The lower game rate, wider p95 display gaps (about 92 versus 83 ms) and near-identical energy per fresh correction rule out promotion. The variation in workload prevents attributing the power and coverage differences to the gate.

A second check replayed the four scored game runs with a simple rule that skips one candidate after three consecutive GPU failures and resets the counter. It would have removed 17 failed submissions but also 4 of 29 GPU passes, including two that the player submitted for presentation. This replay holds the candidate stream fixed. It cannot simulate the change in queue pressure or establish display outcomes.

Keep motion admission experimental. Quiet regions can save work, but a single shifting patch often survives the CPU test in gameplay. The GPU also requires unique motion, velocity consistency and concentrated support.

### Neighboring motion over three frames

Two source-only Vulkan trials extend the precheck. They read the same three completed FP16 inputs on Oryon. The existing QCOM motion and HDR resolve still decide which predictions can reach the display.

* `zero-compute-motion-consensus-observe-fill` evaluates the gate without suppressing GPU work. Each candidate reports the largest group of matching vectors and the largest group that also passes both interval checks. The report bins these counts from zero to four by GPU outcome. Only the observer can measure false negatives.
* `zero-compute-motion-consensus-fill` stops searching after the first verified pair. It skips optional prediction on insufficient support and probes every third such opportunity, or every eighth during quiet content. Missing inputs still pass through. History writes stay on the existing precheck schedule.

Each sampled 16 × 16 region has four neighboring 4 × 6 green-channel patches. NEON processes adjacent patches together. Each patch compares twelve nonzero offsets between the oldest and newest input, requires a distinct best match and checks the gain over holding. The source timestamps split each winning displacement around the middle input. Both estimates must lower the middle-frame error by more than 8% relative to holding their respective endpoints. A shared direction and distance count only within the same region. The CPU records counts and timings without storing vectors or pixels.

Two initial 22-second Clair Obscur observation runs scored 139 candidates. Of 21 GPU passes, 19 had four matching patches through both intervals, one had three and one had two. Of 118 rejected candidates, 72 also had four. The final gate accepts even a pair regardless of recent GPU results. It can cheaply exclude some incoherent motion, but agreement alone cannot establish that full-resolution motion is safe.

#### Generated HDR checks

With the game closed, the observer kept all 850 GPU-supported candidates and anticipated 111 of 129 GPU rejections. The test with a small moving patch and the stop/start test produced 14 supported cases in which only two patches agreed across both intervals. An unconditional requirement for three matching patches would lose those cases. The initial tests with the game running in the background had too few eligible frames and are excluded.

| Motion | GPU passes retained | GPU rejections anticipated |
| --- | ---: | ---: |
| 4 px pan and resize | 341 / 341 | 0 / 2 |
| Stationary with frame counter | 0 / 0 | 57 / 65 |
| Variable frame intervals | 169 / 169 | 0 / 2 |
| Moving patch covering 1/64 of the frame | 181 / 181 | 0 / 0 |
| Patch stopping and restarting | 159 / 159 | 54 / 60 |

The resize test measured 0.00260 mean absolute error against 0.02852 for holding. These comparisons use the existing GPU decision as the eligibility reference. They do not measure perceived quality in a game.

```powershell
& $py -B -m scripts.async_duel --modes zero-compute-motion-consensus-observe-fill --load 10 --source-interval 4 --resize --verify --seconds 13 --once
& $py -B -m scripts.async_duel --modes zero-compute-motion-consensus-observe-fill --load 13 --verify --seconds 7 --once
& $py -B -m scripts.async_duel --modes zero-compute-precheck-fill zero-compute-motion-consensus-fill --load 15 --source-interval 4 --seconds 13
```

In four timed 13-second stop/start runs the gate cut submissions from 497 to 419 but increased real-frame history writes from 590 to 710. That is about 4.63 GiB of extra logical FP16 attachment writes at 2880 × 1800. Actual memory traffic depends on compression and caching. Skipping the GPU check also bypasses the cooldown that follows three completed low-motion results. Mean SoC power was 17.81 W for precheck and 18.39 W for consensus, with a reversal between orders. One display event was flagged in the forward gate run and one in the reverse control. Neither pair qualifies for display-rate comparisons. The earlier idle-history trial remains a separate control.

#### Focused game comparison

Six additional 12-second Clair Obscur runs at 2880 × 1800 HDR compared the final policies in both orders. Every interior window had a complete, ordered display trace. Rates and power use duration-weighted interior measurements. Motion and submission counts cover whole sessions.

| Schedule | Game Hz | Fresh/s | Coverage | Extra displays | SoC W | J/fresh |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| GPU precheck | 27.13 | 14.88 | 100% | 0 | 46.00 | 3.092 |
| Consensus observer | 28.06 | 16.19 | 100% | 0 | 46.05 | 2.845 |
| Consensus gate | 27.15 | 14.77 | 97.2% | 0 | 46.46 | 3.145 |

The observer anticipated 24 of 62 GPU rejections and retained the only GPU pass. The active gate skipped 19 of 58 opportunities, with no GPU labels for those 19. It submitted 39 predictions, of which 35 failed the GPU check. The 68 baseline submissions had a different candidate stream. Only the 19 explicit skips can be attributed directly to the gate. Active median decision time was 82 and 101 µs versus 129 and 138 µs for observation. The workloads varied. The observer submitted every candidate, so its higher fresh rate cannot be credited to skipped work.

All four supported active attempts expired. The first GPU markers arrived 19.80 and 15.91 ms into budgets of 11.57 and 6.91 ms. The other two started within budget but spanned 65.80 and 57.23 ms on the GPU timeline. Those spans include stalls and do not establish shader execution time. The report joins ordered GPU timings to submitted decisions only when the stream is complete. It separates these two expiry cases where clock uncertainty permits.

Keep the gate in the lab. The 95th-percentile display gap changed from 83.32 to 83.34 ms in one order and from 92.05 to 83.74 ms in the other. Energy per correction rose slightly on average.

### Timing individual GPU stages and coordinating history

`zero-compute-motion-coordinated-fill` shares the consensus gate's decision and the existing idle check. A quiet veto enables up to five history skips, each conditional on the two preceding inputs still looking quiet. A veto on changing content contributes to the low-motion count when the player has no recent supported streak. Three combined misses ending in a CPU veto pause history for two draws. A GPU-supported decision clears that count even when its fence retires late. A history gap always requires a new triple of real frames. Real rendering and Hexagon continue independently.

The optional `-stages-fill` variants of precheck, motion-consensus and motion-coordinated retain the same submission and fence. Four compute timestamps between the existing top and bottom markers bracket guide generation, matching, the sparse check and HDR resolve. The last interval covers the readback barrier and tail. Timings include synchronization, scheduling gaps and clock effects. The first marker follows submission and cannot directly measure hardware dispatch. A zero-sized indirect dispatch still has overhead.

The report joins timestamps by real frame ordinal, validates each sum against the original GPU span and separates direct, vetoed, approved and verification dispatches. It reports the first interval crossing the budget, with ambiguous clock samples separated. An expiry after the final timestamp can reflect late host observation. Each report retains the ten longest calibrated GPU spans in `summary.json`. No new image readback is required.

```powershell
& $py -B -m scripts.async_duel --modes zero-compute-motion-coordinated-stages-fill --load 10 --source-interval 4 --resize --verify --seconds 13 --once
& $py -B -m scripts.async_duel --modes zero-compute-motion-consensus-fill zero-compute-motion-coordinated-fill zero-compute-motion-coordinated-stages-fill --load 15 --source-interval 4 --seconds 13
```

On the generated HDR resize test, 343 calibrated GPU spans yielded 341 completed sparse/full comparisons with no disagreement. Pan error was 0.00235 against 0.02841 held. On the stop/start test, two runs per schedule reduced full-resolution history writes from 708 to 528 and submissions from 414 to 365 without stage timing. Fresh rate changed from 26.23 to 26.18/s and SoC power rose from 17.56 to 18.58 W. One coordinated trace failed display qualification. The complete reverse pair showed 106 extra displays against 114 for consensus. Restarting a triple after suppressing history can lose useful predictions.

#### Game measurements with individual timestamps

Eight focused 12-second runs in Clair Obscur at 2880 × 1800 HDR used four schedules in forward and reverse order. All interior display traces qualified. Rates and power are duration-weighted. Coverage uses the observed time between real displays. Extra displays sum the two measured windows per schedule.

| Schedule | Game Hz | Fresh/s | Coverage | Extra displays | SoC W | J/fresh |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Consensus | 26.21 | 13.78 | 89.3% | 3 | 46.50 | 3.375 |
| Coordinated | 26.55 | 14.84 | 98.1% | 2 | 47.20 | 3.182 |
| Consensus with markers | 26.11 | 14.15 | 94.3% | 1 | 47.45 | 3.353 |
| Coordinated with markers | 24.43 | 13.67 | 76.7% | 1 | 45.00 | 3.293 |

Without markers, coordination improved mean energy per correction by 5.7% but drew more power. Its individual pairs went from 3.436 to 3.012 and 3.316 to 3.374 J/fresh. The reverse-order p95 display gap widened from 75.39 to 91.66 ms. Whole-session history draws increased from 433 to 441 despite seven explicit motion cooldown skips. Scene load differed enough to preclude attributing the differences solely to the scheduler. Keep the policy experimental.

All 118 recorded attempts in the instrumented runs had usable stage timings. Of 53 expiries, 38 had missed the deadline by the first GPU timestamp, two crossed it in guide generation and 13 during matching. Of 24 GPU-supported attempts, 12 expired, six each at the first marker and during matching. The sparse check and resolve were never the first interval to cross the deadline.

Median submission to first GPU marker was 11.46 ms. The median GPU span was 2.47 ms with matching at 1.73 ms. Of 11 spans longer than 50 ms, seven spent the most time between the guide and matching markers, two in the guide interval and two in resolve. Large gaps occur in different intervals, sometimes even when the final dispatch does no work. These measurements cannot distinguish GPU preemption from a long-running shader within one interval.

#### Reusing RGB samples in the matching shader

The optional `patch` matcher keeps nine latest-frame RGB samples across the stationary test and full-resolution search candidates. It retains the same positions, summation order, thresholds and earlier guide search. The ordinary gather shader remains the control. Run the generated qualification and timing comparison with the following command.

```powershell
& $py -B -m scripts.framewarp --patch-bench --repeats 75
```

The six 2880 × 1800 comparisons ran in both orders with 75 repetitions per arm. Each repeated triplet stayed resident. Output FP16 bit patterns matched for every scene, plus 16 smaller cases, five uneven interval cases and one wide search. Matching medians averaged across both orders fell from 3.617 to 3.508 ms with added grain and 0.939 to 0.864 ms on a cut. Pan, fractional, subpixel and occlusion results changed by less than 0.005 ms. These savings are small relative to the observed scheduling delays.

The live experimental matcher passed 338 sparse/full comparisons through HDR resize and 184 with changing intervals. Use `zero-compute-motion-coordinated-patch-fill` for a generated trial without markers or the following pair with markers to isolate the shader.

```powershell
& $py -B -m scripts.async_duel --modes zero-compute-motion-coordinated-stages-fill zero-compute-motion-coordinated-patch-stages-fill --load 15 --source-interval 4 --seconds 13
```

#### Matched game shader comparison

Four further focused 11-second Clair Obscur runs held coordination and stage markers fixed. All four interior display traces qualified. The original and cached shaders had 63 and 65 calibrated attempts. Pooled median matching time fell from 1.744 to 1.680 ms, but the two individual pairs changed from 1.803 to 1.536 and 1.716 to 1.744 ms. GPU spans exceeding 50 ms numbered four and five. The original and cached shaders respectively delivered 16.36 and 16.10 fresh corrections/s at 46.77 and 45.73 W. Energy per fresh correction was 2.858 and 2.840 J. Neither displayed an extra prediction in the measured windows. The effect of caching on throughput changed direction between orders. Keep both the cached matcher and coordinated schedule opt-in.

Across all eight instrumented game runs there were 246 complete, calibrated attempts. Of 107 expiries, 78 missed the budget by the first marker, five in the guide interval and 24 in matching. Of the 20 spans over 50 ms, 16 had their largest interval in matching, two in guide and two in resolve. This describes where delays appeared on the timeline, including possible preemption. It does not measure exclusive execution time. The queue probe below tests whether a separate submission predicts these delays.

### Probing the presentation queue before prediction

All five probe trials use the coordinated scheduler and ordinary matching shader. A pre-recorded command resets a private timestamp query and writes a bottom-of-pipe marker on the same graphics queue that will submit the prediction. One fence protects this command and query across captures. The marker reads no pixels. It measures elapsed time through a separate submission and cannot reserve GPU time for the next command.

* `probe-observe` issues the marker after the real draw fence signals and overlaps it with the compact CPU motion check. A busy marker still allows prediction.
* `probe-gate` skips prediction if the marker remains pending at the same decision point.
* `probe-adaptive` uses that gate only after recent measured pressure. Its estimate expires after 300 ms.
* `probe-early-observe` and `probe-early` move the marker ahead of the real draw fence check. They overlap any remaining draw wait. A marker can then be overtaken by a new capture or an expired draw deadline before motion scoring.

All versions allow at most one extra interruptible 1 ms capture wait when the marker is pending and the budget has more than 1.5 ms of slack. The original deadline and source priority remain in force. The player does not block on the probe fence. Only one marker can be outstanding. An observer with a previous pending marker bypasses instrumentation while a gate skips the opportunity.

In the report, marker times end at the calibrated GPU timestamp. Decision times include the scan and any wait. Eligible submissions are joined by real frame ordinal, including late completions and interruptions. Probe vetoes have no GPU verdict. “Ready” means the player observed completion in time to check motion. “Fills submitted” counts whole-session presentation attempts. Only the interior display table counts confirmed extra displays.

```powershell
& $py -B -m scripts.async_duel --modes zero-compute-motion-coordinated-stages-fill zero-compute-probe-observe-stages-fill zero-compute-probe-gate-stages-fill zero-compute-probe-adaptive-stages-fill --load 15 --source-interval 4 --seconds 13
& $py -B -m scripts.async_duel --modes zero-compute-motion-coordinated-stages-fill zero-compute-probe-early-observe-stages-fill zero-compute-probe-early-stages-fill --load 15 --source-interval 4 --seconds 13
```

#### Clair Obscur queue probe results

Fourteen focused 2880 × 1800 HDR runs used the same stage markers, shader and coordinated scheduling. The first comparison used four policies for 12 seconds apiece, then reversed their order. The second used three policies in both orders for 10 seconds apiece. Each comparison has its own control because the game rate differed. All 14 trimmed display windows had complete, ordered events. Power is the whole SoC reading. J/fresh divides summed measured energy by fresh corrections. History writes and submitted predictions include warm-up, while extra displays cover the measured windows.

| First comparison | Game Hz | Fresh/s | SoC W | J/fresh | History writes | Predictions | Extra displays |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Coordinated control | 24.12 | 13.16 | 45.47 | 3.46 | 412 | 89 | 4 |
| Observer | 23.12 | 12.62 | 44.83 | 3.55 | 385 | 81 | 2 |
| Fixed gate | 24.15 | 12.96 | 45.74 | 3.53 | 465 | 4 | 1 |
| Pressure only | 23.41 | 12.91 | 45.94 | 3.56 | 434 | 50 | 2 |

The first observer measured a median 121 µs in the submission call, 0.98 ms to the decision and 8.69 ms to the GPU marker. The marker was pending for 76 of 81 submissions. Of these, 35 completed in time, 40 expired and one was interrupted. Three reached a presentation call. The fixed gate vetoed 137 candidates and admitted only four. A veto also bypasses GPU feedback that would otherwise inform the history cooldown. Pressure-only probing reduced marker traffic but produced fewer confirmed extra displays than its control.

| Early comparison | Game Hz | Fresh/s | SoC W | J/fresh | History writes | Predictions | Extra displays |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Coordinated control | 22.64 | 12.16 | 45.12 | 3.71 | 311 | 65 | 6 |
| Early observer | 22.64 | 13.11 | 44.55 | 3.40 | 317 | 68 | 7 |
| Early gate | 23.08 | 13.18 | 46.05 | 3.49 | 338 | 49 | 0 |

Moving the marker earlier reduced median observer submission time to 20.5 µs. The 15.46 ms median time to a decision includes the existing draw wait. Of 161 markers, 82 opportunities expired before prediction, six were interrupted and five failed motion admission. The other 68 yielded the following comparison.

| Early observer at submission | Ready | Expired | Interrupted | Fill calls |
| --- | ---: | ---: | ---: | ---: |
| Clear | 21 | 27 | 1 | 4 |
| Pending | 12 | 6 | 1 | 4 |

A marker can show that the queue progressed, but cannot guarantee uninterrupted execution of the next submission. Of 49 clear observations, 21 subsequent predictions missed the budget by their first GPU timestamp. In the active early gate both measured windows had zero extra displays. Its p95 gaps were 116.7 and 83.7 ms versus 100.4 and 100.4 ms for the control. The early observer had higher fresh throughput and lower energy per correction in both orders, yet all seven confirmed extra displays came in one run. Real-frame correction coverage was 67.9% and 65.1% versus 90.7% and 57.0% for control. Keep all probe policies experimental.

#### Generated HDR checks

The early and fixed gates passed the 13-second resize trials at load 10 and source interval 4. Each matched all 158,810,112 proxy values exactly. The largest absolute output difference was 0.0009765625 across 12 output checks per policy. Motion verification covered 336 early and 318 fixed predictions.

Six 12-second runs at load 15 and source interval 4 compared the early policies in both orders. All measured windows had 100% real-frame correction coverage and 33.4 ms p95 display gaps. Display counts are summed over two measured windows per row.

| Generated 30 Hz source | Fresh/s | SoC W | J/fresh | Extra displays |
| --- | ---: | ---: | ---: | ---: |
| Coordinated control | 25.86 | 18.47 | 0.714 | 178 |
| Early observer | 25.90 | 17.09 | 0.660 | 180 |
| Early gate | 26.00 | 17.02 | 0.654 | 179 |

All seven predictions submitted behind a pending marker in observation mode finished on time. Both early modes used less measured energy per correction here, but the observer achieved nearly the same result without rejecting work. These short runs cannot establish sustained power savings or attribute the difference to vetoes. The next measurement should reuse timestamps from the real draw and compare the remaining prediction budget with actual completion, without adding another queue submission.

### Predicting Framewarp availability from the real draw

The source-only Vulkan player can use the real resolve command's top and bottom timestamps to decide whether another prediction fits. Normal Framewarp runs have full clock diagnostics disabled. These two trials enable only the resolve pair, using the existing query slots. They make no extra queue submission and start no capture-fence observer. Once the real draw fence has signaled and motion passes, the player reads the pair without a query wait. It moves the prediction's existing GPU/QPC calibration forward to this point. A missing or implausible sample leaves the original admission policy in charge.

* `draw-observe` records the decision and still submits risky predictions so the report can count mistakes.
* `draw-gate` skips a risky prediction. It never skips two consecutive eligible candidates on this signal. A new capture or expired deadline still takes precedence.
* `draw-budget-observe` and `draw-budget-gate` also reserve at least 1.25 refresh periods for the prediction if the draw waited over one refresh before its first timestamp. The reservation changes only the risk score. The actual deadline stays fixed. All four modes omit timestamp writes during the first two draws of a history refill.

The first two 18-second Clair Obscur observation runs exposed the limits of predicting from queue wait alone. A preliminary weighted estimate flagged 11 out of 115 submissions. Only two of the 36 expired predictions were flagged, and one flagged prediction reached a fill call. The revised estimate uses the elapsed GPU span between the two draw timestamps. This span can include synchronization and preemption. It is not a measure of shader cycles.

The player tracks the recent minimum draw span, allowing it to rise by up to 4% per measured candidate. The baseline resets after 750 ms without a valid sample. If a draw exceeds 2.5 times the baseline and its excess exceeds half a refresh, the estimate adds twice that excess to the recent prediction cost plus a 0.5 ms margin. The report compares this estimate with the remaining budget before recording commands. Canceled predictions have no GPU verdict. Timing rows join to actual submissions by real-frame ordinal.

```powershell
& $py -B -m scripts.async_duel --modes zero-compute-motion-coordinated-stages-fill zero-compute-draw-observe-stages-fill zero-compute-draw-gate-stages-fill --load 15 --source-interval 4 --seconds 12
& $py -B -m scripts.async_duel --modes zero-compute-draw-observe-stages-fill zero-compute-draw-gate-stages-fill --load 10 --source-interval 4 --resize --verify --seconds 13 --once
```

#### Real draw results in Clair Obscur

After the two exploratory runs, six 12-second focused 2880 × 1800 HDR runs compared the span rule with coordinated scheduling in both orders. The following rates cover the trimmed measurement windows. The counts cover full sessions, including warm-up. Each row combines two runs.

| Schedule | Source Hz | Fresh/s | SoC W | Ready | Expired | Interrupted | Extra displays |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Coordinated control | 29.22 | 17.48 | 44.63 | 14 | 23 | 10 | 0 |
| Draw observer | 28.33 | 15.37 | 47.35 | 13 | 15 | 6 | 0 |
| Draw gate | 28.32 | 15.79 | 47.13 | 6 | 19 | 7 | 0 |

All six display windows qualified. The p95 display gap was 75.4 ms throughout. The observer flagged one interrupted candidate and missed all 15 expirations. The gate vetoed just one candidate. Every prediction ready in time lacked the required motion support. The source rate varied, so these short sessions do not isolate timestamp overhead.

In the two observer runs, the median draw span was 1.08 ms both before successful completions and before expirations. Median remaining budgets were 12.65 and 8.83 ms respectively. Median waits for the *next* dispatch were 2.91 and 13.44 ms. The budget variant tests whether the combination of existing pressure and limited remaining time helps. Neither draw timestamp guarantees a future dispatch slot.

#### Controlled GPU pressure and HDR resize

A generated pan at source interval 4 with an independent DX12 load (`--graphics 4`) supplied positive motion support. Across two initial observer and two gate runs, replaying the additional budget test flagged 31 submissions. All expired or were interrupted. A separate six-run comparison then tested the new rule live, 12 seconds per run in both orders.

| Generated load | Fresh/s | SoC W | History writes | Submitted predictions | Vetoes |
| --- | ---: | ---: | ---: | ---: | ---: |
| Coordinated control | 18.89 | 49.57 | 441 | 41 | 0 |
| Budget observer | 19.16 | 51.47 | 435 | 47 | 0 |
| Budget gate | 19.32 | 50.59 | 461 | 41 | 17 |

The observer flagged 16 of 47 predictions. Ten expired, six were interrupted, and none reached a presentation call. It missed 18 other expirations and four interruptions. The active gate made 17 vetoes yet submitted as many predictions as the control. A veto does not generate a GPU timing or motion verdict, so the feedback and history schedule can change. Only three of six display traces qualified. The table reports fresh corrections, with no claim about display smoothness or sustained energy savings.

Both budget modes passed 13-second generated HDR resize checks with no separate markers. Each had 158,810,112 exactly matching proxy values and 12 output checks with maximum absolute difference 0.0009765625. All 681 eligible candidates were admitted. The sparse and full motion checks agreed on all 677 completed predictions.

```powershell
& $py -B -m scripts.async_duel --modes zero-compute-motion-coordinated-stages-fill zero-compute-draw-budget-observe-stages-fill zero-compute-draw-budget-gate-stages-fill --load 10 --source-interval 4 --graphics 4 --seconds 12
```

#### Budget rule in Clair Obscur

The final six 10-second focused runs used the same two orders, with the budget rule and timestamp suppression during history refill. Each of the six trimmed display windows qualified. Extra displays are confirmed by the presentation trace. The other counts below describe full sessions.

| Schedule | Source Hz | Fresh/s | SoC W | J/fresh | Extra displays | p95 display gaps by run (ms) |
| --- | ---: | ---: | ---: | ---: | ---: | --- |
| Coordinated control | 27.38 | 15.27 | 46.64 | 3.05 | 2 | 83.7 / 67.0 |
| Budget observer | 27.73 | 16.04 | 47.03 | 2.93 | 0 | 75.4 / 75.4 |
| Budget gate | 25.00 | 12.99 | 45.09 | 3.47 | 0 | 91.7 / 83.4 |

The observer flagged 11 out of 53 submissions. Seven expired and four finished on time. All four failed motion support. It missed 17 other expirations. The gate vetoed three candidates and submitted 53 predictions. Just one reached a fill call. Neither mode used separate graphics markers. The observer's advantage on fresh corrections reversed with run order. The control experienced a higher source rate than the gate, so the data cannot isolate the cost of the admission rule.

All three final schedules had a pooled median display interval of 33.3 ms. On the 120 Hz display only 11 of 247 gate intervals rounded to four refreshes. The report counts a long hold adjacent to a short interval only once, using complete, ordered display traces and keeping runs separate.

| Schedule | Intervals | Holds ≥80 ms | Holds next to an interval <12 ms | Game submission gap p95 |
| --- | ---: | ---: | ---: | ---: |
| Coordinated control | 277 | 12 | 12 | 44.5 ms |
| Budget observer | 277 | 10 | 6 | 42.5 ms |
| Budget gate | 247 | 28 | 22 | 51.0 ms |

Game submission gaps use the game's Present start times within each measured window. Windows provided display times for the overlay only. The gate occupied the middle two runs in the six-run sequence. Subjective pace is worth comparing again in randomized blocks at matched source rates.

Keep the coordinated control. Across the two six-run game comparisons, only 19 of 263 attempts met the GPU motion criteria. Of 94 predictions ready before the deadline and next capture, 88 lacked motion support. Investigate the mismatch between compact motion admission and the full GPU vote on moving scenes before tightening the time budget again. A useful next comparison would separate a steady pan from local animation at the same source cadence, recording motion support and expiry independently. Preserve the motion safety thresholds until generated pixel checks establish that any change is safe.

### Motion support and randomized comparisons

The three `-support-fill` trials add identical diagnostics to the control, budget observer and budget gate. The GPU writes flags alongside the ordinary tile votes. After the existing prediction fence signals, the player aggregates counts and checks the GPU decision, including late and interrupted attempts. Only numeric aggregates reach the session log. Extra shader and CPU work makes comparisons meaningful within this group. The diagnostics are off in ordinary builds and do not modify the warp or its thresholds.

1. The CPU looks for matching motion in two compact patches across three frames. Coordinated scheduling also periodically submits an otherwise rejected candidate to check for recovery.
2. The GPU checks motion at 16 × 16 pixel intervals. Matched counts any positive confidence. Strong requires confidence of at least 0.65. Exact requires two of four neighbors to agree on the displacement. Near also counts two positive-confidence neighbors within one pixel per axis moving in the same general direction. Near is diagnostic only.
3. Changed requires the sampled pixel to move visibly after projection and stationary-pixel protection. Support requires at least 5% of all tiles or 12 votes in one aligned 8 × 8 tile region. Peak counts the strongest region. Support, finishing on time, calling Present and a confirmed extra display are separate outcomes.

The four-pixel generated pan passed support on 1,006 of 1,008 attempts across the three HDR resize runs. The independent full shader agreed with all 1,004 completed motion checks. With the odd-pixel generated pan, 786 of 791 attempts passed. Exact agreement then covered 48–49% of all tiles and the one-pixel diagnostic covered about 64%. This difference alone cannot establish which displacements are correct.

```powershell
$modes = 'zero-compute-motion-coordinated-support-fill','zero-compute-draw-budget-observe-support-fill','zero-compute-draw-budget-gate-support-fill'
& $py -B -m scripts.async_duel --modes @modes --seconds 13 --load 10 --source-interval 4 --resize --verify --once
& $py -B -m scripts.async_duel --modes @modes --seconds 10 --load 12 --source-interval 4 --once
& $py -B -m scripts.async_duel --modes @modes --seconds 10 --pid $gameId --randomize
```

The game command needs an already focused borderless game and a steady horizontal pan. The runner draws a random first permutation, then rotates it by one for the second block. Each schedule appears twice in different positions with no adjacent repeats. The plan stores the seed and both orders. The report checks the plan against the player clock windows and excludes incomplete display traces from display pacing comparisons.

#### Clair Obscur horizontal pan

Six focused 10-second runs at 2880 × 1800 HDR used the same support counters on all schedules. The randomized order was gate, control, observer, then control, observer, gate. All six trimmed display windows qualified. Each row pools two runs. Power covers the whole SoC. A paired hold lasts at least 80 ms and borders a gap shorter than 12 ms. Extra displays are confirmed, and fresh/s counts new neural corrections.

| Schedule | Game Hz | Fresh/s | SoC W | J/fresh | Extra displays | Paired holds / intervals |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Coordinated control | 25.89 | 14.19 | 47.39 | 3.34 | 0 | 12 / 260 |
| Budget observer | 25.56 | 13.87 | 45.14 | 3.26 | 2 | 13 / 257 |
| Budget gate | 25.34 | 13.11 | 46.25 | 3.53 | 2 | 21 / 255 |

Including warm-up, the CPU saw a consistent pair on 147 of 148 attempts. The remaining attempt was a recovery check. The GPU accepted 24, including 16 that expired. Of 60 ready before interruption or deadline, 52 lacked sufficient motion support. The observer and gate each produced one confirmed extra display per measured window. The observer used the least energy per correction across both windows combined, but its advantage reversed in the second block. Keep the control as the reference.

| All attempts, including warm-up | Attempts | Passed | Ready and passed | Matched tiles | Strong | Exact | Near | Changed |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Control | 54 | 3 | 0 | 2.20% | 0.74% | 0.30% | 0.31% | 0.18% |
| Observer | 45 | 11 | 3 | 3.90% | 1.16% | 0.71% | 0.72% | 0.58% |
| Gate | 49 | 10 | 5 | 1.96% | 0.51% | 0.24% | 0.26% | 0.16% |

Only 0.79% of tiles across all attempts had strong vectors before neighbor agreement. On rejected attempts, exact support covered 0.073% of tiles and near support covered 0.077%. For an optimistic bound, put every additional near tile in the best region and count each as visibly changed. Even then only six of 124 rejections could reach either threshold, including three of the 52 on-time rejections. No change to visible output was tested by this calculation.

#### Search range check

Run `& $py -B -m scripts.framewarp --pan-range` for a generated, equal-interval 640 × 360 horizontal translation sweep using Adreno gather. Compare the predicted midpoint with an independent reference inside a 32-pixel border. On this pattern the live scale-2 search followed steps through 8 pixels and reverted to holding at every tested step from 9 through 18 pixels. The existing offscreen scale-4 search followed steps through 16 pixels and held at 18. At 9, 10, 12, 14 and 16 pixels, scale 4 reduced mean absolute error by more than 99% relative to holding.

The camera moved by hand. The counters cannot measure true game displacement outside the search window. The sweep establishes a testable range limitation, without identifying how often the game exceeded it. Next, measure a coarse camera offset on the existing guide and recenter the fine search in observation mode. Test irregular intervals, local objects, occlusions and HUD edges before changing visible predictions. The scale-4 lab path currently requires equal intervals.

### Hierarchical Adreno matching in shadow mode

The source-only `zero-compute-hierarchy-shadow-fill` trial measures a second motion field on exactly the same three enhanced frames. The original field alone controls visible output, indirect dispatch, history feedback and presentation. Additional commands affect GPU timing. Shadow counts describe motion eligibility, so they cannot establish how many extra frames a visible implementation would deliver.

The first level uses Qualcomm 8 × 8 block matching on a quarter-resolution luma guide, with a 9 × 9 search for each 32 × 32 patch. A unique minimum that beats holding proposes an offset for four fine tiles. The second level retains every positive original vector. For an unmatched tile it centers a 3 × 3 search on the proposed half-resolution displacement and checks the winner against actual HDR taps at full resolution. A new vector must exceed eight pixels on at least one axis, stay within ±16 per axis, beat the stationary candidate, be unique and agree with the previous interval after cadence scaling. Small images without sufficient search borders fall back to the original field.

Both guide levels occupy the same R8 history atlas. Original vectors, seeds and refined vectors occupy disjoint areas of one motion image. The shadow check stores flags separately from the baseline votes and indirect arguments. Only per-attempt aggregate counts are logged. No extra full-resolution history or output is allocated. The separate offscreen harness can resolve the candidate on generated frames for comparison with known targets.

```powershell
& $py -B -m scripts.framewarp --hierarchy-check
& $py -B -m scripts.async_vulkan --prime
& $py -B -m scripts.async_duel --modes zero-compute-hierarchy-shadow-fill --load 10 --source-interval 4 --resize --verify --seconds 13 --once
& $py -B -m scripts.async_duel --modes zero-compute-hierarchy-shadow-fill --load 16 --source-interval 4 --seconds 12 --once
& $py -B -m scripts.async_duel --modes zero-compute-motion-coordinated-support-fill zero-compute-hierarchy-shadow-fill --pid $gameId --seconds 11
```

#### Generated checks

All 28 offscreen comparisons passed, including an odd-sized 643 × 369 image, stationary HUD, occlusion, scene cut, repeated patterns and unequal intervals. At horizontal steps of 9 through 16 pixels the new field reduced full-frame midpoint error by at least 97% relative to holding. At 12 pixels the mean absolute error fell from 0.45756 to 0.00277. At 18 pixels the matcher held the test image. This test uses fixed translation and known ground truth.

| Live generated input | Attempts | Original supported | Hierarchical supported | Additional on time |
| --- | ---: | ---: | ---: | ---: |
| Four-pixel HDR resize | 327 | 325 | 325 | 0 |
| Twelve-pixel pan | 116 | 0 | 115 | 114 |
| Variable intervals | 176 | 176 | 176 | 0 |

The first HDR resize attempt with the game running in the background failed the pan check with only 6,372 sampled pixels and one completed motion check. A clean repeat passed 326 motion checks, 12 output checks and 157,040,640 exact proxy values. The twelve-pixel test submitted zero fills, confirming the candidate could not authorize a presentation.

#### Clair Obscur shadow comparison

Four focused 11-second runs at 2880 × 1800 HDR used a slow manual horizontal pan in control, shadow, shadow, control order. All four display traces qualified. Each row combines two runs. The match span includes the extra searches in shadow mode and can include stalls. Power is whole-SoC. The game rate differed between schedules.

| Schedule | Game Hz | Fresh/s | SoC W | Match p50 / p95 ms | Confirmed extra displays |
| --- | ---: | ---: | ---: | ---: | ---: |
| Ordinary support audit | 24.27 | 14.00 | 44.78 | 1.86 / 4.25 | 2 |
| Hierarchical shadow | 24.95 | 14.05 | 45.11 | 2.32 / 69.48 | 0 |

For the paired comparison, use only the 49 shadow attempts. The wider search added 145 tile matches, of which 12 were strong, one gained neighbor agreement and zero produced an additional visible-change vote. Both fields passed the same three attempts, all after the deadline. The control ran on different frames. These results do not identify the camera's true displacement or separate external GPU contention from the cost of each additional shader.

The paired experiment below follows up on the lack of extra support. The hierarchy remains experimental.

### Paired rejection and camera diagnostics

`zero-compute-pair-shadow-fill` adds a third FP16 color attachment to the history draw. It holds the unenhanced WGC pixels from the same source as the displayed frame. Original and enhanced pictures use separate guide atlases, motion fields and vote buffers with identical ring indices and cadence. The original side never drives the indirect dispatch. The existing enhanced matcher retains sole control of presentation. The extra three full-size textures cost about 119 MiB at 2880 × 1800 before guides and alignment. This is a source-only diagnostic. Keep it out of normal play.

Each tile contributes once to the ordinary breakdown and once to the wider breakdown. An ordinary failure records the first failed guide check after allowing all recovery paths a chance. A wider failure records the first check that stopped refinement. A small seed means fewer than two quarter-resolution texels on both axes. Hold means the match failed to improve enough over leaving the pixel in place. Margin means the runner-up was too close. Failure categories overlap in principle, so the order matters.

A separate camera search uses Adreno 8 × 8 SAD on 128 anchors. Its quarter-resolution search covers ±128 × ±48 full-size pixels. The half-resolution guide refines each result. The preceding interval must support the same velocity after cadence scaling. A cluster within four pixels per axis needs at least 16 confirmed anchors, half the valid candidates and three quadrants. The result estimates dominant image translation. Rotation, parallax, scene cuts and foreground motion can defeat that model.

Only aggregate counts and estimates leave the player. The report checks IDs, grid totals, camera bounds and both motion fields. It excludes triplets with fewer than three active enhancement draws from paired totals. In this mode the first GPU stage includes the entire original search. Use total time for the joint workload.

```powershell
& $py -B -m scripts.async_vulkan --prime
& $py -B -m scripts.async_duel --modes zero-compute-pair-shadow-fill --load 17 --source-interval 4 --seconds 12 --once
& $py -B -m scripts.async_duel --modes zero-compute-hierarchy-shadow-fill zero-compute-pair-shadow-fill --pid $gameId --seconds 12
& $py -B -m scripts.async_duel_report $runDirectory
```

#### Generated HDR checks

The four-pixel resize run completed three renderer rebuilds, 330 motion checks, 12 output checks and 154,828,800 exact proxy values. The table counts fully active triplets only. The remaining short fixtures are motion checks and fall below the nine-second minimum for reporting power. Triplets were sampled after admission, so each scene has a different denominator.

| Card motion per frame | Paired triplets | Original camera confident | Enhanced camera confident | Both within 4 px of each other |
| --- | ---: | ---: | ---: | ---: |
| −4 px with resize | 331 | 253 | 253 | 253 |
| −5 px | 223 | 172 | 147 | 143 |
| −12 px | 83 | 83 | 83 | 83 |
| −40 px | 223 | 222 | 222 | 222 |
| +64 px | 30 | 30 | 30 | 30 |
| Static | 3 | 0 | 0 | 0 |
| Moving patch | 221 | 0 | 0 | 0 |

The confident estimates for the four even shifts recovered the commanded displacements to the nearest pixel. Five-pixel estimates rounded to −5 or −6. On the 40-pixel pan the ordinary matcher passed 222 of 223 triplets on both inputs even though its eight-pixel range cannot represent the true translation. The checker pattern repeats every 32 pixels. This makes a shorter false match plausible. On the reverse 64-pixel pan both ordinary and hierarchical support stayed at zero. The camera search recovered +64 in all 30 cases.

#### Clair Obscur, paired inputs

On Snapdragon X2 Elite Extreme at 2880 × 1800 borderless HDR, two manual pan sequences used reversed order. The first set ran for 12 seconds per trial. The final hierarchy control exited with access violation `0xc0000005` after writing its session. Its faulting module is unresolved. Both paired trials completed. The second set ran for 11 seconds per trial, paired → hierarchy → hierarchy → paired. All four exited cleanly and their display traces qualified. The report now requires the harness energy sidecar written after successful player exit, so it rejects the incomplete first set.

All four clean **paired** runs contribute motion counts. Of 98 probes, 57 used enhancement on all three frames. The remaining 41 include bypass draws and are excluded. Every counted input pair used the same timestamps and coordinate grid. There is no independent game motion ground truth.

| Same 57 triplets | Original WGC | Neural output |
| --- | ---: | ---: |
| Tiles examined | 1,159,380 | 1,159,380 |
| Positive motion matches | 50,581 | 22,927 |
| Strong matches | 12,062 | 2,507 |
| Exact neighbor agreement among strong matches | 7,536 | 862 |
| Visible-change votes | 5,356 | 518 |
| Supported attempts, ordinary / hierarchical | 16 / 16 | 3 / 3 |
| Confident camera estimates | 13 | 11 |
| Estimates outside ±16 on either axis | 7 | 4 |

A close runner-up was the first failed ordinary check for 64.6% of original tiles and 63.6% of enhanced tiles. Earlier-interval validation accounted for a further 12.9% and 12.6%. Of 1,159,380 enhanced tiles the hierarchy recovered just 138. Its biggest losses were ambiguous coarse seeds (23.1% of all tiles), insufficient gain over holding at the HDR check (20.2%) and small seeds (15.7%). These counters do not isolate a specific neural operation.

Original-only support occurred 2, 4, 4 and 3 times in the four paired runs. There were zero enhanced-only passes. Of those 13 extra opportunities, nine expired, three were interrupted and one finished on time in the **joint** workload. This is eligibility, not a confirmed extra display. Both camera estimates were confident on 11 triplets and agreed within four pixels per axis on all 11. Even where those estimates agree, a foreground subject or HUD can move differently.

Use the complete second set alone for throughput and power. The hierarchy control averaged 25.07 game presents/s, 13.57 fresh corrections/s and 45.66 W whole-SoC. The paired diagnostic averaged 25.27, 13.54 and 45.37 W. Neither schedule produced a confirmed extra display. The paired runs had p95 gaps of 59–61 ms between real presentation calls versus 49–50 ms for the controls. Short manual runs and different game rates do not establish an energy advantage.

The paired path remains diagnostic. The following experiment uses the original guides for visible predictions.

### Compact original guides and camera-guided Fill

Two optional source-lab schedules share the coordinated history, pressure checks and presentation deadline of `zero-compute-motion-coordinated-support-fill`.

* `zero-compute-capture-guide-fill` builds a half-resolution R8 luma guide from the original WGC image in the real graphics command buffer. This happens after the input queue hands the texture to graphics, before drawing the enhanced image and releasing the capture. Only frames admitted to enhanced history write guides. Both use the same ring index. The ordinary local search reads the original luma guide and still uses the enhanced history for fine validation and output.
* `zero-compute-camera-guide-fill` adds a quarter-resolution level below the guide ring. On a prediction attempt, 128 Adreno anchor searches feed a workgroup reduction on the GPU. The camera confidence requirements match the paired diagnostic above. If either axis exceeds eight pixels with sufficient confidence, a 5 × 5 half-resolution search centers on the estimated translation. Otherwise the existing local search is used. The estimate supplies no direct pixel authorization.

The wide search requires a unique local minimum, improvement over holding, support in the preceding interval, bounded enhanced HDR residuals, neighbor agreement and matching source motion at the projected pixel. Offscreen samples and unchanged UI pixels hold. When both guide intervals match exactly at the same displacement within one texel of the cadence prediction, independent HDR checks can confirm that match despite an ambiguous fine detail search. This avoids rejecting correct large integer shifts on repeated detail. Mixed triplets can include passthrough draws. The report counts fully active triplets separately.

At 2880 × 1800 the three half-size guide slots use about 3.71 MiB. The guided variant allocates about 5.56 MiB including the lower atlas band, before driver alignment. It retains the existing three enhanced FP16 frames. It needs no full-size original history, CPU motion readback on the critical path, additional queue submission or extra neural pass. The first Framewarp stage no longer includes guide construction. Compare end-to-end pacing, power and confirmed display events across schedules.

```powershell
& $py -B -m scripts.async_vulkan --prime
& $py -B -m scripts.async_duel --modes zero-compute-camera-guide-fill --load 10 --source-interval 4 --resize --verify --seconds 13 --once
& $py -B -m scripts.async_duel --modes zero-compute-camera-guide-fill --load 17 --source-interval 4 --verify --seconds 10 --once
& $py -B -m scripts.async_duel --modes zero-compute-motion-coordinated-support-fill zero-compute-capture-guide-fill zero-compute-camera-guide-fill --pid $gameId --seconds 10
& $py -B -m scripts.async_duel_report $runDirectory
```

#### Generated performance and quality checks

The first wide implementation left 39.8% of hold error on the four-pixel resize and 46.4% on the 40-pixel card. Both failed the 25% ceiling. Keeping the ordinary search for small shifts and validating exact two-interval matches repaired those failures without changing the threshold.

| Shift | Completed sparse/full checks | Held MAE | Predicted MAE | Error remaining |
| --- | ---: | ---: | ---: | ---: |
| −4 px with resize | 323 | 0.02847 | 0.00241 | 8.5% |
| −40 px | 229 | 0.08809 | 0.00541 | 6.1% |
| +64 px | 80 | 0.09019 | 0.00560 | 6.2% |

The oracle measures sampled predictive error against the known fractional translation of the latest enhanced frame, excluding the chart and exposed edge. It cannot establish quality on arbitrary game content. The three runs passed the real output and proxy checks. On a separate live 40-pixel card the camera guided all 271 attempts, 265 passed support within budget and 141 extra displays were confirmed in the scored interval. The static card triggered zero estimates on four attempts. The isolated moving patch triggered zero camera estimates on 285 attempts and passed local support 283 times.

#### Clair Obscur, live Fill

Six focused ten-second runs used the same moving 2880 × 1800 borderless HDR scene and a manual horizontal pan. The order was existing matcher, compact guides, camera-guided, then the reverse. All exited cleanly and qualified for display attribution. Each row combines two runs. Motion and queue counts cover the whole sessions. Power, fresh neural corrections and extra display events use the scored windows.

| Motion source | Support / attempts | Supported in time | Confirmed fills by run | Game Hz | Fresh/s | SoC W | J/fresh |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Enhanced history | 6 / 62 | 2 | 1 + 0 | 25.14 | 14.81 | 45.87 | 3.10 |
| Compact original guides | 33 / 62 | 13 | 7 + 0 | 25.94 | 15.50 | 45.02 | 2.90 |
| Original guides with camera | 17 / 49 | 5 | 2 + 0 | 25.23 | 14.64 | 45.48 | 3.11 |

All 373 compact-only and 329 camera-guided history draws had matching guide writes. The compact-only path passed 22 of 33 attempts on the first run and 11 of 29 on the second. Of those, 13 and zero respectively finished within budget. Manual panning and game rates differed. The lower energy per correction is promising but needs replication. A confirmed display establishes presentation, not visual correctness.

Only three camera estimates met the wide-search rule. They were approximately +12, −21 and −27 horizontal pixels. The three local searches returned two, three and zero positive matches out of 20,340 tiles each, with zero strong matches. Two attempts expired. The third finished on time but lacked support. Both extra displays in the camera variant came from the ordinary search. Another 37 estimates had at least 16 temporally consistent anchors across three quadrants and suggested motion beyond 16 pixels, but lacked the required majority. There is no independent camera truth for these frames.

| Schedule | Median queue wait (ms) | Median GPU span (ms) | Expired | Interrupted | Queued beyond budget |
| --- | ---: | ---: | ---: | ---: | ---: |
| Enhanced history | 9.13 | 2.54 | 26 | 2 | 19 |
| Compact original guides | 7.86 | 2.36 | 27 | 7 | 25 |
| Original guides with camera | 11.30 | 2.70 | 23 | 8 | 18 |

Queue wait measures calibrated submission to first GPU timestamp. The last column counts attempts whose queue delay alone exceeded the available budget after allowing for clock error. GPU span includes stalls between timestamps. These observations cannot isolate scheduling from the different game workloads.

Both options remain in the source lab. The next experiment uses compact guides as its control and retains independent confidence checks.

### Regional motion during capture

`zero-compute-field-fill` estimates spatially varying image motion on the graphics queue during capture. It uses the same R8 atlas and enhanced three-frame ring as the camera experiment. Once two previous history draws are valid, the capture command buffer writes a grid of anchor vectors into dedicated lower rows of the motion image. This adds no queue submission, host round trip or full-size original history. Some fields will go unused if the next real frame arrives first. The field count in the report measures this extra work.

Each 128 × 128 area searches up to ±96 horizontal and ±40 vertical pixels on the quarter-size guide with 8 × 8 Qualcomm SAD. A candidate must improve on holding, beat the next displacement and fit the preceding interval. Nearby anchors vote on a translation for each local search. Weights fall with distance, allowing different parts of the picture to move differently during rotation or across depth layers. The model estimates apparent motion without assuming that the game exposes depth, projection matrices or a camera pose.

At prediction time a 5 × 5 local search checks the proposed displacement against the guides and enhanced history. For non-exact matches a bounded gradient fit adjusts translation in quarter-pixel steps. It must improve the integer residual and beat holding, with both intervals verified on HDR taps. Vectors must agree in direction and within 0.75 pixels per axis at neighboring and projected source cells. The resolver holds unchanged pixels and out-of-bounds projections. The original local matcher remains available for weak or absent seeds. Large rejected seeds hold to avoid selecting a distant repetition as a short pan.

```powershell
& $py -B -m scripts.framewarp --field-check
& $py -B -m scripts.async_vulkan --prime
& $py -B -m scripts.async_duel --modes zero-compute-field-fill --load 10 --source-interval 4 --resize --verify --seconds 13 --once
& $py -B -m scripts.async_duel --modes zero-compute-capture-guide-fill zero-compute-field-fill zero-compute-field-latest-fill --pid $gameId --seconds 10
```

In generated tests, compare a predicted image with the independently generated next image. The metric is mean absolute RGB error. Lower is better. Gather is the ordinary enhanced-image matcher. The compact camera control in the game test is a different algorithm.

| Scene | Hold | Gather | Regional |
| --- | ---: | ---: | ---: |
| Fractional pan | 0.15074 | 0.15074 | 0.08318 |
| Rotation with translation | 0.15813 | 0.15813 | 0.09231 |
| Two depth layers | 0.18289 | 0.18285 | 0.10585 |
| Small motion | 0.05299 | 0.02597 | 0.01426 |
| Reverse | 0.18896 | 0.18896 | 0.01800 |
| Occlusion | 0.27378 | 0.01575 | 0.01575 |
| HUD | 0.29979 | 0.00790 | 0.00740 |

Static and cut fixtures had zero error. Generated live HDR verification also passed for −4, −40 and +64 pixel motion, including resize. Accuracy on these patterns cannot establish how often the matcher can safely advance real gameplay.

### Adreno X2-90 driver 32.0.187.1

The native Vulkan device reported 211 extensions, up from 203 with 32.0.181.0. The API remains 1.4.351. The comparison used separate processes to enumerate each installed user-mode driver on the same current Windows installation, with the earlier hardware report as a cross-check. No existing extension disappeared or changed revision. No additional QCOM extension, matching capability, queue family or memory heap appeared. The DirectX probes showed the same relevant capabilities.

* `VK_KHR_present_mode_fifo_latest_ready` and `VK_EXT_present_mode_fifo_latest_ready` expose the same presentation mode. The Win32 surface and feature both reported support.
* `VK_KHR_internally_synchronized_queues` and `VK_AMD_buffer_marker` offer host queue synchronization and diagnostic options.
* `VK_EXT_descriptor_heap`, `VK_EXT_shader_uniform_buffer_unsized_array`, `VK_EXT_image_sliced_view_of_3d` and `VK_EXT_rgba10x6_formats` add resource and format features.

[Latest Ready](https://docs.vulkan.org/refpages/latest/refpages/source/VK_KHR_present_mode_fifo_latest_ready.html) can retire consecutive ready presents at vertical blank and display the last one. It cannot make a pending GPU submission ready. `zero-compute-field-latest-fill` and `zero-compute-capture-guide-latest-fill` require the KHR extension, feature and surface mode. Ordinary runs keep FIFO. A generated 40-pixel pan gave 29.95 versus 30.07 fresh corrections/s at 18.54 versus 19.65 W for FIFO and Latest Ready. The latter presentation trace failed qualification, so discard that display comparison.

The separate `VK_NV_optical_flow` probe still advertised support but failed its 3-second fence wait on the zero-shift translation fixture (`VK_TIMEOUT`, 2). The earlier driver report completed this test. Do not infer a usable optical-flow path from enumeration alone. The QCOM matcher used by Framewarp ran successfully. One DX12 alternating-queues replay also reached its fence timeout during concurrent testing. The identical executable passed three consecutive isolated replays. This does not establish a driver fault.

### Clair Obscur · capture-side regional motion

Two ten-second runs per mode in forward then reverse order. Manual horizontal pan at 2880 × 1800 HDR. Each scored window was about five seconds after exclusions. The reported power is the entire SoC, including the game. Fresh counts refer to real presentations with a new neural correction. Additional confirmed displays count Framewarp predictions separately.

| Vulkan mode | Source Hz | Fresh/s | SoC W | J/fresh | Confirmed fills by run | Combined p95 gap ms |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Compact guides + FIFO | 24.05 | 13.42 | 45.91 | 3.422 | 2, 10 | 83.34, 83.71 |
| Regional + FIFO | 24.34 | 14.41 | 45.47 | 3.156 | 6, 0 | 83.34, 83.34 |
| Regional + Latest Ready | 24.55 | 13.42 | 45.86 | 3.418 | Excluded | Excluded |

Latest Ready had display timestamps for 102/124 and 112/124 calls. Its fresh rate and energy describe submissions only. The regional FIFO trial improved fresh throughput in both orders. Pooled throughput rose 7.4% and energy per correction fell 7.8%. The samples are short and the motion varied. Confirmed fills fell from twelve to six, and the longest routine holds still spanned about ten 120 Hz refreshes.

Including warm-up, the regional path built 158 fields for 57 prediction attempts. Only 18 passed motion support and eight of those finished on time. For compact guides, 28 of 68 passed and 19 of those finished on time. Median timed GPU execution fell from 2.13 to 1.01 ms, excluding work moved into capture, while queue residence rose from 8.51 to 9.74 ms. These observations favor avoiding unused fields and testing paired local acceptance on identical motion before any promotion. Keep DX12 Overlap as default and FIFO as the Vulkan baseline.

### Four adjacent candidates per hardware instruction

After the game run, the regional capture search switched from one QCOM SAD per displacement to a four-wide gather plus single comparisons at the edge of each valid reference range. The search space and rejection rules are unchanged. The offscreen `field-single` method keeps the original reference. `--field-check` compares FP16 output bits across the two versions as well as measuring reconstruction error. Run `--field-bench` to compare the two searches on the same resident rotation triplet in forward and reverse order.

```powershell
& $py -B -m scripts.framewarp --field-bench --repeats 100
& $py -B -m scripts.framewarp --field-bench --no-build --seconds 12 --rate 60
```

At 2880 × 1800, the mean of two median GPU times per method fell from 3.26 to 2.89 ms on rotation, 3.64 to 3.26 ms on parallax and 3.20 to 2.80 ms on fractional motion. All three generated results matched their references. These offscreen times include luma conversion, matching and resolve.

On the generated rotation triplet, four nine-second runs per rate gave the following averages. Seven interior Windows power samples per run. GPU power is a component of SoC power.

| Workload | Predictions/s | GPU mJ/prediction | SoC mJ/prediction | SoC W |
| --- | ---: | ---: | ---: | ---: |
| Single, unpaced | 279.57 | 45.78 | 78.55 | 21.96 |
| Gather, unpaced | 314.32 | 42.03 | 70.55 | 22.17 |
| Single, paced | 60.00 | 36.17 | 122.03 | 7.32 |
| Gather, paced | 60.00 | 32.35 | 119.69 | 7.18 |

No paced timer slots were missed. At fixed rate, GPU energy fell 10.6%. The 1.9% mean SoC saving is smaller than run-to-run variation. Without pacing, throughput rose 12.4% and SoC energy per prediction fell 10.2%, with slightly higher average power. These tests exclude the game and neural workload. The in-game results above use the earlier single search.

### Predicting field demand and comparing identical frames

The source lab now has three ways to schedule the same four-wide anchor search. They use the original capture guides, identical spatial and temporal tests, and the same real-frame priority. The scheduling decision does not lower a confidence threshold or advance the display deadline.

| Suffix after `zero-compute-` | When the anchors run |
| --- | --- |
| `field-fill` | As soon as a third valid guide is available in capture |
| `field-smart-fill` | Early if at least two of the last three eligible triplets reached prediction and the remaining interval exceeds one refresh plus estimated GPU cost. Otherwise on demand |
| `field-lazy-fill` | Only on demand in the prediction command buffer |
| `field-compare-fill` | Early, with an independent compact shadow matcher in the prediction command buffer |

A gap in valid history resets demand at the next warm-up draw. Deferred work reads the same guide ring after the capture barrier. It writes the reserved seed rows before local matching. Every admitted prediction still gets a field. The report separates prepared, used, deferred and unused work. Saved fields equal eligible triplets minus prepared and deferred fields. Count savings do not measure energy.

The comparison shares the original guide, enhanced frame triplet, source timestamps and projected time. Each matcher has its own motion storage and votes. Only regional output can be displayed. The report joins decisions by real presentation ID, validates tile counts and records neither, both and one-sided acceptance. Additional compact work changes timing. Use ordinary trials to measure performance. Agreement does not establish image accuracy.

```powershell
& $py -B -m scripts.async_vulkan --prime
& $py -B -m scripts.async_duel --modes zero-compute-field-compare-fill zero-compute-field-lazy-fill zero-compute-field-smart-fill --load 17 --resize --verify --source-interval 4 --seconds 13 --once
& $py -B -m scripts.async_duel --modes zero-compute-field-fill zero-compute-field-lazy-fill zero-compute-field-smart-fill --load 17 --source-interval 4 --graphics 1 --seconds 11
& $py -B -m scripts.async_duel --modes zero-compute-field-compare-fill zero-compute-capture-guide-fill zero-compute-field-fill zero-compute-field-smart-fill --pid $gameId --seconds 10
& $py -B -m scripts.async_duel_report $runDirectory
```

Generated HDR resize on a −40 px pan passed 311 paired, 327 predictive and 329 deferred motion checks. The paired trial agreed on 309 accepted triplets and had four compact-only accepts. Under sustained synthetic GPU load, predictive scheduling avoided 38 of 48 fields. Its two runs averaged 19.76 fresh corrections/s and 54.73 W against 20.39 and 50.46 W for eager capture. The deferred control reached 19.25 at 52.96 W. Some Windows traces were incomplete, so these are submission and whole-SoC power measurements. Keep scheduling experimental.

In two clean generated 30 Hz runs per mode, early preparation gave 29.98 fresh/s at 19.29 W and predictive gave 30.03 at 18.81 W. The latter had one incomplete display trace. All 563 eligible fields were built. Nine were deferred, six early fields went unused. The two shadow trials found 549 joint accepts, nine compact-only accepts and three joint rejections on 561 shared triplets. Compare known displacement with the projected image before interpreting those decisions.

### Four-wide matching in Clair Obscur

Eight 10-second trials on 32.0.187.1 in forward and reverse order. Gentle manual rotation from a fixed position, 2880 × 1800 borderless HDR. About five seconds per arm remained after excluding warm-up and boundaries. All eight Windows display traces qualified. The game was not replayed deterministically, so compare source rates as well as throughput.

| Variant | Source/s | Fresh/s | SoC W | J/fresh | Extra displays | p95 gaps ms |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Compact | 26.57 | 15.22 | 46.22 | 3.036 | 4 + 3 | 83.34, 67.07 |
| Early four-wide | 27.85 | 17.05 | 45.61 | 2.675 | 3 + 2 | 83.34, 75.00 |
| Predictive four-wide | 24.62 | 13.01 | 45.18 | 3.474 | 1 + 2 | 83.33, 83.70 |
| Paired diagnostic | 27.37 | 15.77 | 45.42 | 2.881 | 1 + 3 | 83.74, 75.00 |

Early four-wide delivered 12.0% more fresh corrections/s than compact and used 11.9% less energy per correction. Source rate was also 4.8% higher. Its timed prediction stage took a median 1.18 ms after queueing for 8.27 ms, excluding preparation in capture. For compact those numbers were 2.51 and 8.84 ms. Sixteen of 59 early attempts exhausted their budget in the queue alone. Only 26 of 59 qualified for motion, 11 finished in time with support and five reached a confirmed display in the scored window.

Prediction removed 101 of 162 possible fields. Only two of its ten early fields were used and 51 searches ran after admission. Total energy per correction increased. Keep early preparation for regional experiments. Do not promote this predictor.

In the paired diagnostic, both matchers accepted 14 triplets and both rejected 17. Compact accepted one additional triplet. Regional accepted none exclusively. This direct comparison controls for source timing but does not provide ground truth. The game runs used four-wide matching before the later generated small-motion trial.

### Identical-frame prediction error

Use `zero-compute-field-compare-fill --verify --source-interval 4 --once --seconds 8` with generated loads 10, 17 and 18. Each tile uses the same projected time, held pixel, known signed displacement and edge exclusions for both matchers. The readback rejects mismatched reference samples. These checks are not available on game input.

| Motion in pixels | Samples | Hold MAE | Compact MAE | Regional MAE |
| --- | ---: | ---: | ---: | ---: |
| −4 | 2,875,412 | 0.029149 | 0.000053 | 0.000232 |
| −40 | 2,884,350 | 0.085811 | 0.083824 | 0.003638 |
| +64 | 959,072 | 0.099571 | 0.099571 | 0.008732 |

On the −40 test, both matchers accepted 200 of 203 attempts. Despite similar support, the compact displacement often tracked the wrong repetition. The regional search reduced error by 95.7% against compact. On +64, only regional gave any support (65 of 68 attempts). On −4, compact was more accurate. Confidence gates are essential but insufficient evidence of fidelity.

A follow-up experiment routed small integer shifts with exact regional matches to compact search. On a generated 1280 × 720 four-pixel pan, total GPU time fell from 0.414 to 0.321 ms. The stationary-HUD scene regressed from 0.004554 to 0.004681 error, even after verifying the fine tile in both previous intervals. The shortcut was removed. Future attempts should inspect adjacent and projected source votes where the two estimators meet.

### Driver extension checks for r25

On the X2-90 with 32.0.187.1, the separate [optical flow](https://docs.vulkan.org/spec/latest/chapters/VK_NV_optical_flow/optical_flow.html) diagnostic split upload, execution and readback into three bounded submissions. The first fence returned and [the AMD buffer marker](https://docs.vulkan.org/refpages/latest/refpages/source/VK_AMD_buffer_marker.html) contained 1. The execution submission, including the second marker, returned `VK_TIMEOUT` after three seconds on the first 640 × 384 zero-shift input. Readback never started. The earlier combined probe timed out without markers. This locates the failing submission, without identifying a driver or hardware root cause.

The diagnostic now reports stage and fence result. Capability reports distinguish advertised support from successful translations on the matching ICD build. The extension benchmark stops optical stress after a failed fence. Use `--skip-flow` to omit this path on a known affected system. The player has no optical-flow dependency.

```powershell
& $py -B -m scripts.vulkan_ext_lab --skip-flow --seconds 2
& $py -B -m scripts.framewarp --cubic-check --repeats 30
```

* QCOM box filtering from 2880 × 1800 to 384 × 224 passed the ramp test at 0.199 ms median. Hardware SAD found the known (+4, −2) shift at 0.126 ms median on a 640 × 384 image. The ramp check alone cannot qualify the box filter as a neural input replacement.
* The two-stage generated memory test took 1.650 ms with device-local storage, 0.803 ms with 8 MiB tile memory and 0.784 ms with 14 MiB. Fusing the passes took 0.578 ms. Tile storage remains useful for transient work. Capture guides and enhanced history must survive across submissions.
* Under the same four-chunk graphics load, the offscreen replay p95 service delay was 16.29 ms on medium Vulkan priority, 14.83 ms on high and 14.56 ms for normal DX12. A short contention study cannot justify raising live priority.
* [QCOM selectable cubic weights](https://docs.vulkan.org/refpages/latest/refpages/source/VK_QCOM_filter_cubic_weights.html) were tested on an independent resolve descriptor set. All motion and guide sampling stayed linear. Catmull–Rom reduced small-motion error from 0.014258 to 0.013444 and fractional pan error from 0.083179 to 0.082700. Rotation and parallax gains were under 0.2%. Static, cut, HUD and occlusion checks matched linear. Zero-tangent cardinal regressed small motion. B-spline and Mitchell increased occlusion error from 0.01575 to 0.05453 and 0.02838. Keep linear for live display pending a ringing and energy check.
* [QCOM image processing 3](https://docs.vulkan.org/refpages/latest/refpages/source/VK_QCOM_image_processing3.html) reported linear gather support, but neither extended gather modes nor extended block-match clamp. [Internal queue synchronization](https://docs.vulkan.org/refpages/latest/refpages/source/VK_KHR_internally_synchronized_queues.html) concerns host access. It cannot retire a competing graphics submission. [Descriptor heaps](https://docs.vulkan.org/refpages/latest/refpages/source/VK_EXT_descriptor_heap.html) would require changes to descriptor management. Neither is an evidence-backed remedy for the measured queue wait. These are capability assessments, not performance trials.

### Writing history in the real draw

The optional `--vk-history-target` route uses two FP16 color attachments in a [Vulkan subpass](https://docs.vulkan.org/refpages/latest/refpages/source/VkSubpassDescription.html). The fragment shader computes the enhanced color once and writes it to both the swapchain image and the current history slot. Rejected frames still use the single-output shader. This avoids reading the full finished frame back from the swapchain for the history transfer. The history write, three retained images and final prediction-to-swapchain copy remain. [Vulkan presentation rules](https://docs.vulkan.org/refpages/latest/refpages/source/vkQueuePresentKHR.html) prevent simply sampling a released swapchain image as history before reacquisition.

```powershell
& $py -B -m scripts.async_duel --modes zero-compute-target-shadow zero-compute-target-fill --load 10 --source-interval 4 --resize --verify --seconds 13 --once
& $py -B -m scripts.async_duel --modes zero-compute-warp-fill zero-compute-target-fill --load 10 --source-interval 2 --seconds 17
& $py -B -m scripts.async_duel --modes zero-compute-warp-fill zero-compute-target-fill --load 10 --source-interval 4 --seconds 16
```

The generated resize trials recorded 690 dual-target draws, zero history transfers and 22 byte-identical full-frame comparisons between attachments. Verification adds diagnostic readbacks, disabled in timing runs. Fill reduced sampled midpoint error from 0.03204 to 0.00288. Shadow presented zero predictions. Pixel verification uses generated input only.

| Generated pan | History path | Displays/s | Gap p95 | SoC W | mJ/display |
| --- | --- | ---: | ---: | ---: | ---: |
| 60 Hz, forward | Copy | 119.21 | 8.41 ms | 24.67 | 207.0 |
| 60 Hz, forward | Dual target | 117.98 | 8.41 ms | 24.85 | 210.6 |
| 30 Hz, reverse | Copy | 59.99 | 25.06 ms | 18.62 | 310.3 |
| 30 Hz, reverse | Dual target | 60.05 | 25.05 ms | 18.42 | 306.7 |

Only complete ordered pairs are shown. The 60 Hz reverse dual-target run lacked 13 display timings and the 30 Hz forward dual-target run had one flagged event. Across the two 60 Hz trials the dual target saved about 0.05 W on the GPU rail and 0.045 W on the memory rail. Whole-SoC power changed direction between orders at both rates. Keep the copy route as the control. Neither the timing nor energy data support changing the default.

### Generated live-player results on Adreno X2-90

Windows ARM64, 2880 × 1800 scRGB, Preset B 320 → 384 Async Full with Local Motion, 60 Hz generated four-pixel pan on a 120 Hz display. Two 25-second runs per setting in opposite orders. Power and display counts share the interior Windows sensor window. The first pair had complete, ordered Mode 8 timestamps. Both Fill measurements qualified. The reverse control had 53 flagged calls out of 1,213 and is excluded from display comparisons.

| Metric | Host Vulkan | Fill | Fill in reverse order |
| --- | ---: | ---: | ---: |
| Confirmed displays/s | 59.97 | 116.14 | 114.12 |
| Real frames / predictions displayed | 1,215 / 0 | 1,213 / 1,134 | 1,153 / 1,039 |
| Display gap p95 | 16.71 ms | 8.97 ms | 10.10 ms |
| Real capture drain to display p95 | 14.64 ms | 15.24 ms | 15.20 ms |
| Fresh neural corrections/s | 59.63 | 59.18 | 58.99 |
| Whole SoC | 22.30 W | 24.79 W | 24.90 W |
| GPU / NPU | 0.86 / 4.33 W | 1.61 / 4.37 W | 1.60 / 4.39 W |
| SoC energy per display | 371.9 mJ | 213.5 mJ | 218.2 mJ |

Fill delivered 43% lower energy per displayed update in the first pair while drawing 2.49 W more. Energy per fresh neural correction rose from 374 to 419 mJ. A prediction reuses an existing correction. Neither battery life nor game FPS improvements follow from this test. Display times are Windows events, excluding physical panel response.

The initial pressure run copied 273 full HDR images without a useful fill. Checking queue retirement and cadence ahead of copying reduced this to zero copies and zero predictions across 640 real frames in two loaded runs. Long real-frame stalls remained. In the stationary test no prediction reached presentation. A separate 120 Hz input test produced zero predictions.

In the 30 Hz resize check, Shadow and Fill each completed 338 measured predictions. Shadow presented none. Fill presented 338. Across 4.29 million sampled points, Fill reduced mean absolute linear RGB error from 0.03204 to 0.00287 against the known two-pixel translation of the latest enhanced image. The comparison excludes the static chart and borders. It tests geometric alignment without a future neural ground truth. Both paths preserved the real output within 0.000977 maximum sampled error, with exact neural proxy parity.

### Adaptive spatial matching and HDR reconstruction

Run from a source checkout with the Vulkan tools, a local Preset B bundle and an unlocked desktop for the live checks. The box probe and generated triplets need no model.

```powershell
& $py -B -m scripts.framewarp --field-check
& $py -B -m scripts.framewarp --cubic-check --repeats 32
& $py -B -m scripts.vulkan_ext_lab --box-only
& $py -B -m scripts.async_vulkan --prime
& $py -B -m scripts.async_duel --modes zero-compute-field-adaptive-compare-fill zero-compute-field-adaptive-cubic-fill zero-compute-field-box-fill --load 10 --source-interval 4 --seconds 14 --resize --verify --once
```

**Adaptive.** Each 128 × 128 region consults its own original-frame anchor and eight neighbors. All nine must have passed the two-interval test, have zero latest SAD and agree on a displacement within the compact search radius. Otherwise the regional fit stays active. The outer ring, mixed depths, incomplete neighborhoods and fractional motion retain the ordinary fallback and confidence checks. Matching never bypasses the final stationary-pixel protection. The adaptive comparison runs a second compact matcher on the same source history for diagnostics only.

On the X2-90, all 11 tested triplets matched the regional output channel for channel. These covered +4, −40 and +64 pixel pans, slow and fast fractional motion, rotation, parallax, reverse motion, occlusion, a fixed HUD and a repeating pattern. The 1280 × 720 +4 pan fell from 0.412 to 0.368 ms median GPU time and the HUD case from 0.429 to 0.378 ms. The small fractional case went from 0.543 to 0.550 ms. These are short offscreen measurements with 32 repetitions. The live resize comparison saw 341 joint accepts and one joint rejection. On that run the compact matcher had slightly less pan error (0.00250 vs 0.00268).

**Box filtering.** `--box-only` integrates the actual FP16 source with fractional pixel coverage on CPU. Each column gives mean absolute error in linear scRGB against that integral for a checkerboard, diagonal stripes and sparse highlights with negative surroundings, respectively. The two-stage column models the 4 × 4 intermediate geometry in DX12 without GPU rounding. The timing includes Vulkan submission and fence completion over 24 samples, excluding upload and readback.

| Active grid | QCOM box | Two-stage model | Four taps | Median ms |
| --- | --- | --- | --- | ---: |
| 307 × 192 | .00033 / .00022 / .00009 | .00106 / .01357 / .02727 | .03940 / .09308 / .22321 | .329 |
| 358 × 224 | .00020 / .00017 / .00011 | .00001 / .01931 / .03642 | .48881 / .06872 / .21963 | .339 |
| 410 × 256 | .00030 / .00018 / .00012 | .00253 / .03568 / .04293 | .12769 / .06523 / .21600 | .262 |
| 461 × 288 | .00016 / .00016 / .00008 | .00069 / .05158 / .04763 | .00069 / .06644 / .20594 | .227 |
| 576 × 360 | .00037 / .00015 / .00006 | .02000 / .08141 / .07320 | .48000 / .07105 / .17543 | .222 |

The experimental Vulkan path samples the imported WGC texture directly. The shader fits both proxy grids, replicates edge padding, applies the HDR curve and writes packed values into the existing mapped buffer. It requires QCOM box filtering for FP16 optimal images and both footprints within the device limits. In generated verification only, an independent CPU area reference sampled 704,940 channels over 379 pairs including resize. Maximum error after the HDR curve was 0.000751 against a 0.004 limit. D3D11 reconstruction using the same completed grid differed by at most 0.000977 over 3,212,392 sampled channels. This separates filter accuracy from reconstruction parity. An initial replay using the previous four-tap input failed, as the two filters intentionally differ. The separate reference and readbacks are disabled during timing runs.


**Bounded Catmull–Rom.** The live `field-cubic` and `field-adaptive-cubic` paths use the [default Catmull–Rom coefficients](https://docs.vulkan.org/refpages/latest/refpages/source/VkSamplerCubicWeightsCreateInfoQCOM.html) only on the final projected sample. The history image must support cubic filtering with its actual usage flags. Matching and the pan reference retain linear sampling. Each projected RGB channel is limited to the min/max of the four adjacent texels. This preserves real negative scRGB values and highlights.

A half-pixel edge moving between −0.125 and 4.0 exposed 48,862 overshoots from unbounded Catmull–Rom, peaking at 0.2578. Bounded projection eliminated them and matched linear mean absolute error (0.002277). Median resolve time was 0.120 ms against 0.114 ms for linear. Against independently generated future frames, error improved from 0.014258 to 0.013347 on the small fractional pan, 0.083179 to 0.082635 on the larger fractional pan, 0.105849 to 0.105634 on parallax and 0.092311 to 0.092185 on rotation. The unbounded variant is confined to the offline sweep.

On a −40 px generated HDR pan, adaptive bounded projection reduced the sampled error from 0.09294 held to 0.01335. The separate box trial reduced it from 0.10011 to 0.01358. On the +64 px reverse pan the combined trial with 250 µs polling reduced it from 0.08678 to 0.01143. These runs included resize. Each passed the independent reconstruction check within 0.000977. Pan errors use a linearly resampled reference, so the independent analytic scenes carry more weight when evaluating the filter itself.

### Clair Obscur spatial trials

Eight focused 10-second trials used a gentle horizontal pan on the 2880 × 1800 borderless HDR scene, then reversed the mode order. The player ran externally on Adreno X2-90 driver 32.0.187.1. Each row combines two trials. Average power is the whole SoC. Energy divides that figure by the rate of fresh corrections. The last column lists the two p95 gaps between confirmed displays. A completed GPU prediction only counts as an extra display if the Windows trace confirms it.

| Vulkan trial | Source/s | Fresh/s | W | J/fresh | Extra displays | p95 gap ms |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Regional, linear | 24.28 | 13.81 | 46.02 | 3.332 | 0 + 3 | 92.05 / 92.05 |
| Adaptive, linear | 25.33 | 14.60 | 46.14 | 3.160 | 2 + 2 | 83.06 / 83.71 |
| Adaptive, bounded Catmull–Rom | 22.72 | 12.30 | 43.98 | 3.574 | 0 + 0 | 92.12 / 108.37 |
| Regional, QCOM box | 22.33 | 12.11 | 43.40 | 3.584 | 0 + 0 | 108.71 / 100.00 |

Adaptive linear delivered 5.7% more fresh corrections/s and used 5.2% less energy per correction. The source also ran 4.3% faster, power rose 0.13 W and the extra display count changed by just one. Short runs, changing scenery and different source rates limit attribution. No game images were saved. These counters cannot establish subjective quality.

Of 46 adaptive attempts, 18 met motion support, eight were ready in time with support and four reached a confirmed display. Queue residence alone consumed the available budget in 20 attempts. The median measured queue wait was 10.29 ms versus a 1.28 ms execution span. For regional those numbers were 10.72 and 1.29 ms. The live bottlenecks remain scheduling and reliable motion support. Both higher-quality sampling trials drew fewer watts in their runs but cost more joules per useful correction.

### Controlled comparisons

A generated four-pixel pan with a source near 30 Hz reduced the median GPU execution span from 4.134 to 3.595 ms with adaptive selection. Both produced about 30 fresh corrections/s, but measured energy rose from 0.615 to 0.651 J per correction. One adaptive display trace was incomplete. The box path cost 0.629 J per correction. The first sweep predates bounding the cubic filter, so it is used only for the linear and box comparisons.


In a separate six-run randomized test with the same generated motion, the combined adaptive, bounded cubic and box path reached 30.08 fresh/s at 0.618 J per correction. Regional reached 29.92 at 0.658 J and combined with 250 µs RPC polling reached 30.05 at 0.641 J. The apparent savings against regional depended on the first pass. The second pass measured 0.612 against 0.611 J. The shorter polling setting cost more energy in both comparisons against normal polling. Two combined-mode display traces lacked full coverage, so these results support throughput and power comparisons only.

With a separate four-chunk DX12 graphics load, six randomized runs measured regional at 17.67 fresh/s and 2.832 J per correction, adaptive at 18.30 and 2.773 J, and adaptive with 250 µs polling at 18.00 and 2.783 J. Adaptive median GPU execution fell from 1.477 to 1.304 ms, but 10 of 18 attempts exhausted the budget in the queue. Three incomplete Windows display traces preclude a smoothness claim. Keep ordinary RPC polling and use adaptive linear as the next research control. DX12 Overlap remains the eligible player default.

```powershell
& $py -B -m scripts.async_duel --modes zero-compute-field-fill zero-compute-field-combined-fill zero-compute-field-combined-fill-eco --load 10 --source-interval 4 --seconds 12 --randomize
& $py -B -m scripts.async_duel --modes zero-compute-field-fill zero-compute-field-adaptive-fill zero-compute-field-adaptive-fill-eco --load 10 --source-interval 4 --seconds 11 --graphics 4 --randomize
```

## Offline sequence tool

Use the Windows ARM64 checkout with the project's LLVM-MinGW toolchain, Vulkan headers, glslang under `tooling/native_toolchain/vulkan_matrix`, and the native Qualcomm Vulkan driver. The harness checks the active adapter, formats, sampler, timestamps and block matching features. The power test also needs the locally built overlay's power stream with readable Windows GPU and SoC counters.

```powershell
# Build, run the generated quality checks and time the 2880 by 1800 workload
.\.venv\Scripts\python.exe -m scripts.framewarp
# Repeat only the correctness checks
.\.venv\Scripts\python.exe -m scripts.framewarp --no-build --check-only
# Match throughput with a timer, then compare unpaced work per joule
.\.venv\Scripts\python.exe -m scripts.framewarp --no-build --seconds 14 --rate 60
.\.venv\Scripts\python.exe -m scripts.framewarp --no-build --seconds 10
```

Results go to a new numbered directory under `results/framewarp`. The synthetic tests keep numeric results only. A failed energy check means the trial lacks usable telemetry. The GPU timing covers guide generation, matching and full-frame resolve. The resident benchmark repeats one triplet, warms up before measuring and excludes uploads and readback. The throughput denominator includes submission and fence waits. Fixed-rate trials include sleep and skip missed slots. They measure local timer deadlines, independent of display refresh.

### Try your own raw sequence

Supply three or more equally spaced real frames with identical dimensions between 96 and 4096 per axis. Use tightly packed, top-down RGBA in little-endian binary16, linear scRGB, with no headers or row padding. Use a new output path and material you own.

```powershell
.\.venv\Scripts\python.exe -m scripts.framewarp --no-build --input real.raw --output predicted.raw --width 1920 --height 1080 --lead 0.5 --scale 2
```

For inputs A, B, C, D the file contains predictions for C + ½ interval and D + ½ interval. Interleave them with the real frames yourself for offline viewing. Lead ranges from 0 to 1 input interval. Zero should reproduce the latest source. The ring uploads one fresh image at a time and rotates the input descriptors and guide slots. Predictions never enter the ring. The file driver uses synchronous transfers so its wall time includes file and staging costs. Allow space for the temporary output and the final file.

## Where the work goes

* A sampled HDR image becomes a compact R8 luminance guide. Only the new guide needs to be generated after warmup. The 2× grid averages a 2×2 footprint. The optional 4× grid samples the center of a wider footprint, increasing reach at the expense of detail.
* Each 8×8 guide tile searches 81 displacements. `--method gather` uses [VK_QCOM_image_processing2](https://docs.vulkan.org/refpages/latest/refpages/source/VK_QCOM_image_processing2.html) to evaluate rows in groups of four. `qcom` uses individual hardware SAD calls. `scalar` computes SAD in a Vulkan shader on the same Adreno device. The scalar control still requires a compatible Qualcomm driver. HexEn implements the warp.
* The 2× grid can see ±8 source pixels per axis, the 4× grid ±16. A two-interval search recovers odd integer steps on the 2× grid. Half-pixel candidates are checked against the intervening image. Sparse full-resolution taps refine difficult matches. The predictor rejects weak or inconsistent evidence.
* The resolve requires two agreeing neighbors and compatible motion at the projected coordinate. It bilinearly samples the latest HDR image, preserves alpha, and holds still pixels and exposed edges. The stationary-pixel check helps with HUD elements. It cannot identify every piece of UI.

## Synthetic X2-90 results

Windows ARM64 on the Adreno X2-90, Vulkan driver ID 2151182336. Generated 2880 × 1800 scRGB pan of (+4, −4) pixels per real interval. Half-interval prediction with cached 2× guides. Four 14-second timer-paced trials in scalar, gather, gather, scalar order. Each used 12 interior Windows power samples. Both paths achieved 60 predictions/s with zero missed timer slots. The following values average the two runs per method. GPU power is part of the SoC measurement.

| Method | Match median | Total GPU median | Total GPU p95 by run | GPU W | SoC W | SoC mJ/prediction |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Scalar GPU SAD | 4.298 ms | 5.205 ms | 5.244 / 5.240 ms | 4.80 | 8.52 | 142.0 |
| QCOM gather | 0.120 ms | 1.034 ms | 1.061 / 1.049 ms | 0.77 | 4.98 | 83.0 |

The output difference between methods averaged 0.000000018 in linear RGB. The final resolve took about 0.71 ms, now the largest part of this pan. In an earlier unpaced comparison, reusing two guides cut conversion from 0.58 to 0.19 ms. The rolling sequence produced seven predictions from nine real frames. All seven were bit-identical to rebuilding each triplet separately, including at odd image dimensions.

Additional generated scenes used 100 unpaced iterations each. The last columns compare mean absolute linear RGB error against an independently rendered target. HDR values can exceed 1. These measurements omit any concurrent game workload.

| Scene | Grid | GPU median | GPU p95 | Hold last frame | Framewarp |
| --- | --- | ---: | ---: | ---: | ---: |
| (+3, +1) px | 2× | 1.581 ms | 1.617 ms | 0.19071 | 0.00133 |
| (+3.5, +1.5) px | 2× | 3.470 ms | 3.921 ms | 0.22461 | 0.00305 |
| (+0.5, 0) px | 2× | 3.481 ms | 3.937 ms | 0.03890 | 0.00062 |
| (+12, −8) px | 4× | 0.948 ms | 1.383 ms | 0.49107 | 0.00274 |
| Scene cut | 2× | 1.464 ms | 1.818 ms | 0 | 0 |

## Limits and next integration gate

The future target is generated independently of the three input frames. A pan that stops or reverses **after** the latest frame has identical history to a continuing pan. On the 640×360 test, an unexpected stop increased mean absolute linear RGB error from 0 to 0.299. Reversal went from 0.302 to 0.431. The observed stop, scene cut, static image and ambiguous stripe case stayed unchanged. The narrower search held the 12-pixel pan. The 4× search recovered it. These are specific fixtures, without a guarantee for arbitrary game content.

Keep this source-only pending gameplay checks for HUD edges, camera reversals, cuts, VRR, input latency and power under changing load. The synthetic pan validates a known translation. Real game motion and lighting can depart from that model, and a sudden stop is fundamentally unpredictable from the three available inputs.
