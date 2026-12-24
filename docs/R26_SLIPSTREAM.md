# r26 Slipstream · Framewarp Auto

The r26 portable player adds a narrow Auto profile to DX12 Overlap. The portable r25 release is unchanged. See the [manual](../QUICKSTART.md#framewarp-auto) for setup. No game plug-in, Vulkan optical flow session or additional neural weights are involved. The source lab executable supports both backends.

See [r27 Launch Control](R27_GROUND_EFFECT.md) for the two-refresh lab trials and their current limits.

## From capture to a possible extra refresh

1. The DX12 area shader stores fifteen 32 × 32 native-resolution luminance patches in unused alpha lanes of the existing compact RGBA16F output. Hexagon and the existing local refinement read the same RGB. No full-frame history texture, motion dispatch or second GPU readback is needed.
2. Oryon compares a 16 × 16 center with every other row sampled. A short ±4 search expands to ±8 on difficult patches. A close alternative, little texture or inconsistent timing suppresses a vote. The predictor requires the same displacement over two successive intervals in at least ten of fifteen regions. Each participating region needs two agreeing neighbors.
3. For a supported pan, Adreno reconstructs the previous finished effect at projected pixel coordinates. It uses the current capture and its bound edit, guide and refinement field again. Both the destination and projected region must qualify. An out-of-bounds projection holds the real pixel. The predictor never feeds itself or submits another NPU job.
4. The extra draw uses one command list and its own Present. The renderer checks the real draw fence and obtains the presentation slot without blocking on it. A new WGC arrival preempts the optional wait. The capture lease returns with the last draw fence, including a successful extra draw. There is a short window after the last source check when a new frame can still arrive.
5. The governor combines source spacing, refresh period, real-frame elapsed time, expected Hexagon work, recent SoC power and thermal state. It can combine the area proxy and real draw on the graphics queue. Async compute retains its own submission. Persistent pressure restores the split schedule, suppresses fills and skips patch generation during cooldown. Repeated deadline misses extend backoff. Sustained inference slack allows CPU sharing and interrupt-driven pickup with default polling. Existing thermal limits and user model settings stay in force.

The initial DX12 predictor (`dx12-slip-auto`) uses a dominant integer pan with regional vetoes. This is narrower than [Vulkan's regional matcher](R25_FRAMEWARP.md). The projection rounds half of each component to whole pixels. Rotation, fine parallax, text inside an accepted region and a reversal after the last sample remain hazards. A frozen region next to a moving one can leave a seam.

## Camera trial

Use `dx12-slip-camera-auto` in the same harness to add `--dx12-warp-camera` to the governed run. The diagnostic `dx12-slip-camera-shadow` measures motion with the governor disabled and never submits a fill.

* The camera path also samples 4×4 and 8×8 averages from the existing area intermediate. Three bands of alpha occupy 160 × 288 entries. A still native patch vetoes motion from the background. Search stops at the first reliable scale, with a maximum reach of 64 native pixels per axis. The estimator rejects ambiguous alternatives outside the local minimum and fits each axis at fractional precision.
* Each patch needs consistent velocity across two source intervals and two neighboring votes. At a depth boundary, two neighbors along an uninterrupted line can also support the endpoint. Seven or more patches must survive. This permits a turning view or different foreground and background speeds without requiring one displacement for the whole screen. A dedicated projection shader receives signed half-step offsets with 1/64-pixel precision in a 64-byte constant block. It blends similar neighboring motion and holds the real image where the destination or any source tap is untrusted.
* The original guide, edit and capture stay bound. Fractional projection blends source texels in linear HDR and evaluates the correction at the same address. An early sampler trial returned 0.9375 at a bright edge whose expected value was 0.94481. Explicit source taps passed the tighter replay check. There is no second enhanced image to blend or store.
* On ARM64 the camera matcher deinterleaves alpha with NEON. Its FP16 input values are already rounded to bytes. The real draw uses the standard shader. The pixel replay includes an odd crop, signed offsets, a half-pixel projection and adjacent layers moving in opposite directions. At layer boundaries all four source taps must belong to compatible motion.
* This is a causal prediction. There is no future image or game depth buffer to resolve a newly revealed surface. Inside a large tile, independently moving text, thin objects and abrupt changes in depth can still move incorrectly. Counts and timings cannot establish perceptual quality.

## Reproduce on an unlocked 120 Hz HDR desktop

Use the native build tools, a local Preset B bundle and the Windows timing and power collectors. The comparison uses a generated 2880 × 1800 DX11 window. The normal player receives no new default flags.

```powershell
$py = ".\.venv\Scripts\python.exe"
& $py -B -m scripts.async_vulkan
& $py -B -m scripts.async_duel --modes dx12 dx12-slip-auto dx12-slip-uma --seconds 15 --load 10 --source-interval 4
& $py -B -m scripts.async_duel --modes dx12 dx12-slip-auto --seconds 32 --load 10 --source-interval 2
& $py -B -m scripts.async_duel --modes dx12 dx12-slip-auto --seconds 12 --load 10 --source-interval 4 --graphics 4
& $py -B -m scripts.async_duel --modes dx12-slip-auto --seconds 14 --load 10 --source-interval 4 --once --resize
# Camera trials. Run the report on each timed session.
& $py -B -m scripts.async_duel --modes dx12 dx12-slip-camera-auto --load 19 --source-interval 2 --seconds 17
& $py -B -m scripts.async_duel --modes dx12-slip-camera-shadow dx12-slip-camera-auto --load 16 --source-interval 4 --seconds 12 --once
# Use the numbered folder printed by each timing run. Resize is diagnostic only.
& $py -B -m scripts.async_duel_report results/async-vulkan/RUN
```

| Route | Behavior |
| --- | --- |
| `dx12` | Ordinary Overlap control |
| `dx12-slip-shadow` | Measure motion without displaying predictions |
| `dx12-slip-fill` | Enable the extra draw, retain the standard queue policy |
| `dx12-slip-auto` | Add the SoC governor and conditional graphics submission fusion |
| `dx12-slip-camera-shadow` | Score motion as completed source proxies are picked up. No extra draw or wait |
| `dx12-slip-camera-auto` | Governed fill with multi-scale camera motion and a dedicated projection shader |
| `dx12-slip-camera-early-auto` | Split neural proxy from the real draw and score as soon as its owning fence signals |
| `dx12-slip-camera-adaptive-auto` | Split at low cadence, fuse graphics at higher cadence and prewarm during recovery |
| `dx12-slip-uma` | Also write the CPU proxy directly from the shader, eliminating its staging copy |

All Slipstream routes pack directly into a fenced grid ring when pitches match. The lab restricts the warp switches to timed runs of at most 90 seconds with Async event logging. Check `hybrid.slip` in each run and `slip_display` in the summary. Whole-session submission counters include warm-up. Display and energy comparisons use the same interior power window. Fills never count as fresh neural corrections. Only complete, ordered, unflagged Mode 8 traces qualify for the combined display rate, gap and energy score.

## Adreno X2-90 · 32.0.187.1

Windows ARM64, 2880 × 1800 HDR at 120 Hz, B 320 → 384 Async with Local Motion. Two 15-second trials per configuration in forward and reverse order. The generated source scrolls by four pixels at 30 Hz with a fixed calibration band across its top quarter. Ten patches see movement, five stay stationary. This simple horizontal pan favors the predictor.

| Combined measured windows | Overlap | Slipstream Auto |
| --- | ---: | ---: |
| Confirmed real images | 607 | 606 |
| Confirmed fills | 0 | 606 |
| Confirmed displays/s | 30.01 | 59.98 |
| Fresh corrections displayed/s | 30.01 | 29.99 |
| Median display spacing | 33.33 ms | 16.67 ms |
| p95 display spacing by run | 33.43 / 33.47 ms | 16.77 / 18.32 ms |
| p95 correction age by run | 47.46 / 47.53 ms | 47.73 / 47.68 ms |
| Whole SoC power | 16.78 W | 18.68 W |
| Energy per displayed image | 559 mJ | 311 mJ |
| Energy per fresh correction | 559 mJ | 623 mJ |

These are time-weighted results over 20.23 and 20.21 seconds. Auto used 44% less energy per displayed image and 11% more power. The display cadence improved. The underlying game and neural rates stayed near 30 Hz and input latency was not measured. One of the two UMA traces had a flagged event, so there is no combined UMA cadence claim.

Auto combined 879 proxy/draw pairs over both full runs and packed 1,155 MiB directly into mapped upload memory. The extra presentation still needs a graphics submission. Matching and unpacking took 17.21 ms over 877 observations on the host. Direct packing removes a CPU copy. It does not remove the upload from that buffer to GPU textures.

An initial capture-relative timer often produced alternating 8.3 and 25 ms display gaps. Targeting the midpoint in whole refresh intervals after the real presentation call corrected the imbalance. The replay in `tests/dx12_replay.cpp` checks compact RGB against the area shader and compares every projected pixel with an independently indexed completed draw, including held regions, uncovered borders, odd dimensions and nonzero crop offsets. These checks establish the address mapping. They cannot establish whether a predicted pose matches the next game image.

## Higher source cadence

Two 32-second trials per route, standard then Auto and Auto then standard. Same pan at 60 source frames/s on the 120 Hz desktop. All four traces qualified. The measured power windows totaled 46.55 seconds for the control and 45.55 seconds for Auto.

| Combined measured windows | Overlap | Slipstream Auto |
| --- | ---: | ---: |
| Confirmed real images | 2,793 | 2,733 |
| Confirmed fills | 0 | 2,550 |
| Confirmed displays/s | 60.01 | 115.98 |
| Fresh corrections displayed/s | 59.55 | 59.47 |
| Median display spacing | 16.67 ms | 8.33 ms |
| p95 display spacing by run | 16.77 / 16.77 ms | 10.79 / 9.03 ms |
| p95 correction age by run | 47.50 / 47.54 ms | 48.12 / 47.97 ms |
| Whole SoC power | 22.04 W | 22.72 W |
| Energy per displayed image | 367 mJ | 196 mJ |
| Energy per fresh correction | 370 mJ | 382 mJ |

Host matching averaged 22 µs over 3,634 observations. The governor fused 3,636 real draws during the full runs. The p99 display spacing still reached 16.7 ms. A steady pan on a clean desktop is a best case. Before exposing a normal player control, verify moving HUD boundaries, partial-region seams, fractional travel, irregular camera movement and real input latency in games.

## Pressure and recovery

The current governor is a first pass for the X2 test machine. It treats 45 W measured SoC power, a Hot thermal decision, a slow real draw submission or inadequate refresh headroom as reasons to back off. The power threshold is a tuning choice. It is unrelated to the device's rated thermal limits. The real path and its normal CPU and NPU thermal policies keep running. An earlier version based cooldown on the last *matched* source. Resetting the motion history could then prevent recovery. The current budget tracks successive real sources even during backoff.

With a separate four-chunk DX12 graphics producer, two 12-second trials per route produced no extra frames. Auto suppressed optional work 618 times and fused only ten graphics pairs. Display-timed fresh corrections averaged 21.22/s at 50.67 W against 21.66/s at 50.07 W for the control. Three of four combined display traces failed the completeness check. There is no evidence of a benefit under saturation. Keep the existing Overlap path as default.

The generated resize diagnostic traversed 2880 × 1800 → 1920 × 1200 → 2880 × 1800 and recorded 377 successful optional calls. It is excluded from throughput and power scoring.

## Camera measurements on Snapdragon X2-90

All measurements below used the external DX12 player, Preset B 320 → 384 Async, Local Motion and a 2880 × 1800 HDR desktop at 120 Hz. The game tests preceded the last layer-edge and shadow timestamp corrections. Game FPS here means renderer submissions. Display rate requires complete Windows overlay timing in the rail window. Session counters include startup.

### Generated scenes

The 12-pixel pan produced zero supported frames with the original integer matcher. Sampling only native and 8×8 patches also missed it. Adding 4×4 patches recovered 341 of 343 observations in an early 30 FPS check. A separate pair of 16-second trials per route at 60 FPS and five pixels per frame produced 60.06 → 112.36 confirmed displays/s, 21.87 → 22.74 W and 364 → 202 mJ/display. Timed corrections moved from 59.74 to 59.59/s. The prediction costs additional energy per fresh correction.

The layered test (`--load 19`) moves the background by five pixels and the foreground by twelve per source frame under a stationary strip. The first version retained seven of ten moving patches. The line support rule recovered all ten in every supported sample across two 17-second trials. Together they had 1,658 supported samples and 1,175 confirmed fills inside the power windows. Host matching and accounting averaged 28.7 µs per observation.

| Layered 60 FPS | Overlap | Camera Auto |
| --- | ---: | ---: |
| Confirmed displays/s | 60.0¹ | 109.0 / 107.7 |
| Energy per display | 376.5 mJ¹ | 208.3 / 211.7 mJ |
| Median spacing | 16.67 ms¹ | 8.33 / 8.33 ms |
| p95 spacing | 16.74 ms¹ | 16.67 / 16.70 ms |
| SoC power by trial | 22.02 / 22.58 W | 22.70 / 22.81 W |
| p95 timed correction age | 47.64 / 47.54 ms | 50.47 / 52.72 ms |

¹ The first control had 725 of 729 expected display events. Its combined display metrics are excluded. The median improves substantially while tail intervals persist. Older corrections and higher total power remain tradeoffs.

### Game checks

* **Clair Obscur.** In four 11-second runs, Overlap and Camera Auto averaged 23.07 and 22.79 timed corrections/s at 44.64 and 46.08 W. Camera Auto backed off 507 times, scored six observations and submitted zero fills. Both trials had shorter p95 overlay gaps (92 / 92 ms versus 109 / 100 ms), but the source cadence varied. No demonstrated prediction benefit under this load.
* **Second Clair Obscur pan.** The final active run also submitted zero fills. Shadow observed 59 of 338 mapped proxies because it accidentally required a nonnegative CPU capture delay. The median dispatch-minus-source offset was −6.5 ms. The corrected observer uses the original WGC timestamp carried by each proxy slot, independent of CPU delay validity. The incomplete run cannot establish motion acceptance under contention. See the corrected pan retest below.
* **Neon Abyss 2.** The game ran at 120 FPS. In the completed 10-second pair, the game held 119.98 / 120.00 FPS with p95 renderer spacing 9.36 ms on both paths. Camera Auto backed off 979 times and submitted no fills. SoC readings were 27.99 / 27.68 W. Windows supplied insufficient overlay display events, so this only validates suppression and game pacing. Interrupted runs were excluded. The 60 FPS results above are generated, and a capped game still needs validation.

The corrected observer scored all 345 mapped proxies on a generated 12-pixel pan. The lab and report now reject incomplete camera observation. Shadow recorded 339 supported frames with zero calls. The active run displayed 60.0 images/s with 213 confirmed fills in the scoring window. A small moving patch against a still background produced zero fills across 469 observations. The three-size resize sequence completed with 357 optional submissions.

### Pressure crossover

With the same four-chunk DX12 load, five-pixel pan and 60 FPS request, the earlier combined shader build and revised build ran in A/B/B/A order for 12 seconds each. The revised build also has NEON extraction and layer checks. No trial submitted a fill.

| Measured interior | Earlier A | Revised B |
| --- | ---: | ---: |
| Generated source FPS | 38.8 / 38.2 | 46.4 / 41.4 |
| Fresh submissions/s | 26.0 / 29.1 | 32.8 / 30.1 |
| SoC watts | 51.38 / 50.33 | 51.98 / 51.99 |
| mJ/fresh submission | 1,977 / 1,728 | 1,584 / 1,730 |

The revised path showed higher throughput at higher watts. The changing source rate and incomplete display traces prevent an isolated shader speedup or display claim. Keep Overlap as default. The next test needs a capped moving game with verified camera sample coverage and a comparison that holds GPU load and source cadence steady.

## Vulkan queue retest on driver 32.0.187.1

The X2-90 drove a 120 Hz HDR desktop. Each calibrated zero-copy Vulkan route used the same DX11 generator, Preset B 320 → 384 and a 60 FPS request. One unloaded 12-second run per route was followed by two runs per route with the independent four-chunk DX12 load, reversing order for the second pass. These are GPU marker intervals. They do not identify DMA packet dispatch or exclusive GPU occupancy.

| Queue | Unloaded proxy start p95 | Loaded start p95 | Loaded residual p95 | Loaded proxy span p95 |
| --- | ---: | ---: | ---: | ---: |
| Main graphics | 1.06 ms | 84.22 / 83.17 ms | 51.63 / 72.22 ms | 10.06 / 19.13 ms |
| Second graphics | 1.20 ms | 75.59 / 71.92 ms | 67.58 / 51.46 ms | 0.72 / 0.75 ms |
| Compute | 1.62 ms | 71.85 / 68.42 ms | 54.24 / 62.71 ms | 0.73 / 0.74 ms |

All 487 loaded compute samples had a ready capture fence by proxy submission. The conservative residual excludes overlap with capture readiness, the previous draw and calibration uncertainty. The compute start median rose from 0.48 to 16.66 / 16.40 ms. Compute still helped isolate the short proxy itself, but it did not isolate scheduling from competing work. Source rate varied from 32.6 to 38.5 FPS under load. No driver downgrade or priority changes were used.

```powershell
& $py -B -m scripts.async_duel --modes zero-gfx-time zero-compute-time zero-second-time --seconds 12 --load 10 --source-interval 2 --once
& $py -B -m scripts.async_duel --modes zero-gfx-time zero-compute-time zero-second-time --seconds 12 --load 10 --source-interval 2 --graphics 4
```

## Early motion and adaptive recovery

The early trial uses separate command lists for the compact proxy and real draw. The CPU scores the compact input as soon as the owning graphics or compute fence permits it. Existing proxy wake events are hints. Fence values from different timelines are never interchangeable. A rejected prediction can release the capture lease without a CPU wait for the real draw. Only a retired real draw, a free presentation slot and an uninterrupted source interval allow a fill. The deadline, model, precision and thermal limits are unchanged.

The adaptive trial maintains fusion for fast graphics sources. It switches after sustained source intervals over 22 ms, with hysteresis on return. While a cooldown counts down, it can read the last three already-requested proxies to rebuild motion history. It uses the ordinary neural worker's slack test for interrupt-driven pickup independently of the fill cooldown. A follow-up guard suppresses warmup while vetoes remain active, including a source running at full refresh. Explicit polling settings keep precedence.

### Clair Obscur retest

In the first four 12-second runs the corrected observer scored all 311 mapped inputs, with 89 supported predictions. The active early trial scored 69 of 70 samples before draw retirement, rejected 61 without waiting for that draw and submitted two fills. Both have individual Windows display events. One fell in the measured power window. The previous schedule submitted none. These were separate pans and the observer does not apply the fill budget. Its 89 predictions are not a count of missed displays.

Vulkan host-copy compute on the same driver had 201 of 201 capture fences ready by submission. The start wait was 26.14 ms median, 61.92 ms p95. Residual p95 was 37.32 ms after excluding the previous draw. The proxy span was only 0.79 ms p95. The new measurements use calibrated markers, without an elevated Windows scheduler trace.

Four additional 11-second trials ran early, adaptive, adaptive, early. The interior power windows covered about 12 seconds per method in total.

| Measurement | Early | Adaptive |
| --- | ---: | ---: |
| SoC power | 45.02 W | 44.53 W |
| Display-timed fresh corrections/s | 23.75 | 24.10 |
| Energy per timed correction | 1,895 mJ | 1,848 mJ |
| Confirmed displays/s including fills | 26.65 | 25.42 |
| Fills in scoring windows | 4 | 0 |
| Whole-session fill calls | 4 | 2 |
| Power or thermal vetoes | 318 | 323 |
| p95 display gaps | 92 / 92 ms | 100 / 92 ms |

Both adaptive fills had display events outside the power windows. The small difference in power does not establish a sustained efficiency gain. The source rate varied. Even a confirmed fill can be poorly placed. One early fill arrived 8.34 ms after the preceding real frame and 92.02 ms before the next one. The report measures absolute midpoint error on contiguous, complete real/fill/real triplets only.

### Generated cadence and recommendation

On the layered 60 FPS test, two 15-second trials per route gave 116.63 → 119.67 confirmed displays/s and 24.14 → 23.77 W for the original camera schedule versus adaptive. The adaptive runs had p95 midpoint errors of 0.65 / 0.64 ms and p95 display gaps of 9.00 / 9.00 ms. The earlier always-split trial drew more power on the 60 FPS test, even with 1,422 estimates completed before real draw retirement. These comparisons preceded the full-refresh warmup guard.

With the guard in place, 12-second generated checks at 30, 60 and 120 FPS all had complete display timing. Adaptive reached 60.0, 120.1 and 119.7 displays/s in the short scoring windows (counts per window can round slightly above refresh). The 120 FPS run had zero active matches, warmups and fills. At 30 FPS, 338 of 339 active estimates finished before real draw retirement. The HDR resize check completed with 362 optional calls before this final guard.

```powershell
& $py -B -m scripts.async_duel --modes dx12-slip-camera-auto dx12-slip-camera-adaptive-auto --load 19 --source-interval 2 --seconds 15
& $py -B -m scripts.async_duel --modes dx12-slip-camera-early-auto dx12-slip-camera-adaptive-auto --pid GAME_PID --seconds 11
```

The earlier algorithms remain timed comparison routes. Auto uses the display forecast below.

## Display forecast

The player stores the last 16 DXGI submission IDs with their times. Each real Present checks the refresh counter of a previous presentation against the time of that same submission. The compositor may skip IDs between samples. Repeated, unknown or stale samples block new fills. A real draw still in flight at the next capture or a refresh count error over 1.35 periods puts the predictor into cooldown. Counting the previous optional draw as congestion was too conservative. It flagged 92 of 93 calls on a generated 60 FPS pan.

Five steady intervals and three good feedback deltas are required. The player requires four ticks between source frames. A two-tick source is restricted to diagnostic runs. At least ten patches need consistent motion. Seven unsuccessful estimates suspend guide generation for five frames. The original real draw owns priority. Framewarp checks the graphics fence, source signal, free presentation slot and remaining time before it issues an optional draw. It makes no additional Hexagon request. Previously submitted work can still run late.

A power sample must be positive and less than three seconds old. Auto requires AC, a 120 Hz composition clock, sufficient thermal margin and the tested hardware and rendering profile. The player can return to ordinary Overlap when the window changes size or the optional renderer cannot be created. A temporary power or cadence veto skips optional work without rebuilding the swapchain. The UI reports submissions. Only the offline display report verifies when an image reached a refresh.

### Game validation on driver 32.0.187.1

Clair Obscur, 2880 × 1800 HDR at 120 Hz. Two eleven-second passes per schedule in reverse order, about twelve seconds of interior power measurements per schedule. Results below are time weighted. Both methods that could submit fills correctly stayed out of this overloaded pan. Capture cadence and power varied across pans.

| Schedule | Confirmed displays/s | Timed fresh corrections/s | SoC W | p95 gaps by pass, ms | CPU motion estimates |
| --- | ---: | ---: | ---: | ---: | ---: |
| Overlap | 22.56 | 20.33 | 46.04 | 100 / 109 | 0 |
| Adaptive | 22.17 | 19.69 | 45.33 | 117 / 109 | 47 |
| Forecast trial | 23.51 | 21.11 | 47.05 | 109 / 109 | 0 |

The forecast used 2.00 J per displayed image against 2.04 J for Overlap, with higher absolute power. These short observations do not establish a sustained power saving. Both schedules still had long holds. This trial predates the narrower player profile and used the lab governor.

Skyrim SE, same display, two twelve-second passes per player mode. Outdoors the game delivered about 38–41 FPS. Auto made zero optional draws and measured 48.3–48.7 W versus 47.1–47.2 W for Overlap. Indoors the player approached 60 FPS but the power veto covered every measured budget decision. The indoor game trace had insufficient source samples during the scoring interval, so it contributes no paired score. Neither game validates the appearance of an active fill. No game images were stored.

### Running the checks

```powershell
& $py -B -m scripts.async_duel --modes dx12 dx12-framewarp --seconds 16 --load 19 --source-interval 2
& $py -B -m scripts.async_duel --modes dx12 dx12-framewarp --seconds 15 --load 19 --source-interval 4
& $py -B -m scripts.async_duel --modes dx12-framewarp --seconds 14 --once --resize --load 19 --source-interval 2
```

Use `scripts.async_duel_report` on each fixed-size run directory. `dx12` remains an unmodified control in timed experiments. `dx12-framewarp` exercises the player policy with `--framewarp-auto`. The separate `dx12-slip-camera-forecast-auto` lab route uses the same display timing logic without hardware and mains-power restrictions and also evaluates two-tick inputs. Counters in `slip.window` count eligible timings, cadence rejections, pressure cooldowns, unavailable feedback and warmup in that order. A timing opportunity can still be vetoed by power, missing motion, or a newer capture. Count a fill as displayed only with a matching Windows event. The comparison report requires complete, ordered mode-8 data before publishing cadence, midpoint error or energy per displayed image.

The standard player with the default Auto output and no trial flags reported 130 supported estimates in the nine-second 30 FPS launch check. The override `--no-framewarp` kept the same model and Overlap route with zero estimates. The resize regression checks that the optional renderer is present at 2880 × 1800, absent at 1920 × 1200 and present again after returning to the original extent.

### Why four ticks

The initial layered 60 FPS pan reached 115.3 confirmed displays/s in one pass, but the reverse pass included a dropped event. Advancing the nominal deadline by 0.095 of a refresh led to 25 and 7 flagged presentations in two scoring windows. Delaying by a full tick still left one incomplete trace and three flags in the other. Some losses also occurred without a fill. No incomplete trace qualifies for a smoothness claim.

The final decision now asks DXGI for the current real Present ID before using a spare slot. At the two-tick cadence none of 610 proposed fills had that confirmation in time. At four ticks all 287 did. The latter run had 218 fills inside the power window, a 0.102 ms p95 absolute midpoint error and 56.9 confirmed displays/s. The player therefore rejects two-tick cadence **before** acquiring motion data or waiting. The additional confirmation uses a CPU query and does not submit GPU work.

The 30 FPS restriction intentionally limits coverage. A 120 Hz screen offers four refreshes per frame at this rate. One well-placed prediction can halve the visible gap, but it cannot raise the simulation rate or input sampling rate. The extension to faster sources needs a reliable earlier display signal and a controlled game demonstration.

### Final player measurements

Generated layered pan with a stationary HUD, 5- and 12-pixel motion, 30 FPS source. Run order was Overlap, Auto, Auto, Overlap for 18 seconds each. Each route had two interior power windows, about 25–26 measured seconds in total.

| Metric | DX12 Overlap | Framewarp Auto |
| --- | ---: | ---: |
| SoC power, time weighted | 17.79 W | 18.40 W |
| Fresh corrections displayed/s | 29.99 | 29.98 |
| p95 fresh correction age per pass | 47.59 / 47.42 ms | 47.43 / 47.63 ms |
| Complete display traces | 2 of 2 | 1 of 2 |
| Confirmed displays/s, complete traces | 29.99 | 59.2 |
| p95 visible gap, complete traces | 33.46 / 33.47 ms | 16.78 ms |
| mJ per displayed image, complete traces | 593 | 302 |

In the complete Auto trace Windows confirmed all 395 real presentations and 384 fills. The p95 midpoint error was 0.105 ms. The tail still includes misses, with 8.25 ms p99 midpoint error. The other trace included one flagged real presentation in the power window, about 83 ms before the first fill. It remains excluded from cadence and displayed-energy comparisons. The gain is smoother updates per joule on suitable motion. SoC watts and energy per genuine correction both increased on this test.

No motion estimates or fills were submitted on the final 60 FPS bypass test. Additional screening during development found zero fills at full refresh, on a stationary picture, on an isolated moving patch, during uneven source pacing or under heavy graphics load. The last timing change only narrowed eligibility. Pixel replay checked both ordinary and mapped memory, including invalid regions, half-pixel shifts and boundaries between layers.

On a separate generated four-pixel pan, both orders had complete display data. Overlap averaged 29.97 displays/s at 16.72 W and 558 mJ/display. Auto averaged 57.89 at 17.95 W and 310 mJ/display. Real correction rate remained 29.97–29.98/s. The median display gap halved from 33.33 to 16.67 ms in both runs. The Auto p95 gaps were 33.22 and 16.84 ms, so missed opportunities can still leave a full source interval. P95 fresh correction age stayed within 0.2 ms of the control in each order.

### Clair Obscur on Low with the 30 FPS cap

Four additional 13-second passes compared Auto, Overlap, Overlap and Auto. The game delivered 27.5–28.6 FPS. Both Auto passes together yielded 74 candidate timings, 91 prior real draws still pending and 586 power vetoes. Auto ran zero CPU matches and submitted zero fills. Weighted results were 28.20 versus 28.13 confirmed displays/s and 48.88 versus 47.73 W for Auto versus Overlap. P95 gaps were 75 / 83 versus 84 / 84 ms. The cap alone could not create the spare power budget. These numbers describe fallback behavior and do not demonstrate smoother gameplay.

The subsequent early power check bypasses the optional capture lease and display queries on insufficient power headroom, missing or stale telemetry, or battery operation. The original post-Present veto remains for a change during capture. A thermal or high-power veto also keeps the existing cooldown. The `bypassed` counter counts preflight skips, while `power_veto` covers late checks. The game figures above precede this change.

On the revised build a continuous 32-second 30 FPS layered test included a nine-second offscreen graphics burst. The player submitted 168 fills before the burst, none throughout it and 317 after it. The power path bypassed 278 captures. The first resumed fill came 3.18 seconds after load ended. These are submission counts. The test checks recovery, not display throughput. The standard launcher retest found 123 supported estimates with Auto and zero with the opt-out. The layout trace again verified disable and reactivation around an HDR resize.

One post-change four-pixel pan had a complete trace at 57.8 displays/s, 18.06 W and 312 mJ/display. Its repeat lacked sufficient event coverage. The post-change layered run had 579 of 581 presentations confirmed, with one optional and one real flag about 15 ms apart. Neither incomplete run is used to claim a display rate. Keep the narrow profile, withhold any broader rollout and check active motion in a power-eligible game before expanding the supported profile.
