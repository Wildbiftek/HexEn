# r27 Launch Control · engineering notes

See the [release notes](R27_RELEASE.md) and [manual](../QUICKSTART.md#framewarp-auto) for shipping behavior. The following early experiments predate the final player schedule. The local player uses the shared loupe conversion. Predictive Framewarp, the new governor and cubic projection are opt-in DX12 lab schedules. The [r26 portable policy](R26_SLIPSTREAM.md) still requires confirmation of the real image and a four-refresh source interval. These experiments do not change its defaults.

## Loupe

Large HDR previews use the existing composition workers for row conversion. Small images stay serial. Keeping the whole converted image lets a drag immediately recrop it without waiting for a neural job. The same pixel operation runs in either case. The test covers odd dimensions, padded rows, CPU sharing and 1, 4 and 8 workers.

A generated 2880 × 1800 conversion ran at a requested 60 Hz for four 12-second intervals on Snapdragon X2 Elite Extreme. The order was serial, shared, shared, serial with eight workers and CPU sharing. Output was byte-identical.

| Conversion | Median ms | p95 ms | p99 ms | Gross SoC W |
| --- | ---: | ---: | ---: | ---: |
| Serial | 3.74 / 3.84 | 8.58 / 8.73 | 8.80 / 9.53 | 7.04 / 4.18 |
| Shared | 2.35 / 2.75 | 3.35 / 3.92 | 4.09 / 4.68 | 4.09 / 3.24 |

Background load varied. The power readings include the rest of the machine on the SoC rail. Conversion time excludes capture, inference, window movement and presentation.

### Unlocked loupe check

On the 120 Hz HDR desktop the generated drag test moved the actual layered window through 360 measured positions per scale. It checked nine locations against screen coordinates encoded in the source and independently blended the glass at each point. All 6,480 measured probes matched. The live Sync and Async players also passed the two-pass 1.75× preview, 3× size, edge parking, reopening and auto-fold checks.

| Pane | Median position and repaint | p95 | Longest interval between DWM flushes | Intervals over 12.5 ms |
| --- | ---: | ---: | ---: | ---: |
| 1×, 666 × 338 | 0.28 ms | 0.50 ms | 10.81 ms | 0 |
| 3×, 1806 × 976 | 1.83 ms | 2.23 ms | 10.78 ms | 0 |

The live panel test also passed the drag, detach, re-dock and fold sequence in full and compact layouts. The drag probe uses one known image, exercises the real crop and window update, and paces itself with DwmFlush. It checks registration and host timing. It cannot certify individual panel scans, compositor drops or neural freshness on a moving game.

## What happened to the 60 FPS midpoint?

Four earlier generated 60 FPS DX12 control traces on a 120 Hz display had complete, unflagged Mode 8 events. Across 2,550 consecutive intervals, only seven real images had reached the screen by the nominal optional submission time, 1.13 refreshes after Present returned. Waiting for confirmation at this point loses almost every opportunity.

The two-refresh experiment instead uses a recent advancing DXGI timeline, at least five stable source intervals and three good feedback observations. It accepts a lag of one or two presentation IDs only in a bounded window. The real draw must retire, a presentation slot must be available and a newer source preempts the wait. Backlog, stale history or missing statistics veto the reservation. Four-refresh sources still require confirmation. A virtual timeline with one-frame feedback delay admitted 595 of 600 opportunities including warmup. This tests scheduling logic only.

The report's `midpoint_model_120hz` uses the earlier of the next capture drain and one refresh after the observed real display. Median time remaining after the nominal submission deadline was 6.25–6.26 ms across the controls. Only gaps of 1.65–2.35 refreshes count toward modeled fits.

The Ground Effect Framewarp experiment moves the two-refresh target from 1.13 to 1.03 refreshes after the real Present while preserving the one-refresh minimum. The report's `ground_model_120hz` shows the modeled effect on the same 2,550 intervals. The median window grows to 7.08–7.10 ms. Timer granularity and wake delays can consume that margin.

| Assumed draw budget | Intervals with room at 1.13 | Intervals with room at 1.03 |
| --- | ---: | ---: |
| 5.4 ms | 2,360 | 2,498 |
| 5.6 ms | 2,298 | 2,489 |
| 6.5 ms | 674 | 2,262 |
| 7.6 ms | 42 | 295 |

These are retrospective opportunities on an unmodified control. They assume usable motion and omit any extra queue delay caused by the optional work. The runtime has no access to the next arrival. Count only ordered, observed real → extra → real displays as successful fills.

A second, local sensitivity test replayed the same timing records through the C++ window and governor. It held real presentation times fixed, assumed steady supported motion after two warmup samples, available GPU fences, 25 W, and instantaneous feedback at each recorded display. For each modeled fill that fit, the next feedback included its extra ID. At the original deadline with ideal source spacing the 5.4 ms path fit 2,284 intervals. Substituting the recorded capture callback spacing for source spacing reduced that to 1,958 of 2,104 admissions. The separated-layer path fit 1,855 of 2,049. The 7.6 ms general budget admitted none. With callback jitter and the earlier 1.03 target the uniform path fit 2,166 of 2,194 admissions and separated layers fit 2,153 of 2,190. Earlier still, 1.00 fit 2,179 of 2,196 uniform admissions but left no margin at the first refresh boundary. Callback jitter differs from source jitter. The outstanding risk is displacing a real frame when a prediction overruns. Measure those real-frame gaps explicitly before promotion.

## One decision per capture

The governor coordinates guide generation, graphics submission, CPU sharing and Hexagon polling. Telemetry records five bins in order.

| State | Action |
| --- | --- |
| Power | Bypass optional work on missing or stale power data, battery, thermal pressure or the 45 W limit. After a power or thermal trip require two distinct readings below 42 W. |
| Recovery | Restore split scheduling after backlog or repeated refusals. Limit motion work during cooldown. |
| Base | Keep normal rendering while cadence or confidence is insufficient. |
| Cruise | Allow CPU sharing and interrupt-driven pickup when eight consecutive intervals have sufficient inference slack. |
| Fill | Prepare motion. At two refreshes fuse only short neural jobs. At four refreshes use split scheduling. Check the draw budget again immediately before submission. |

At two refreshes, estimated neural work below 75% of the interval allows fusion. At 85% or above, or with unknown work, the guide starts separately so inference can start earlier. Between these thresholds the governor keeps its previous choice. The economy path respects the explicit polling policy. The governor leaves model choice, image settings and thermal limits alone. Three repeated refusals increase backoff. The report separates reservations, reservation vetoes, draw cost vetoes and submissions. A reservation never counts as a display.

Under generated GPU pressure the power guard bypassed all 677 captures in one run. In a 30 FPS test with no usable presentation confirmations, refusal backoff cut motion samples from 258 to 58 across two similar 12-second runs, with zero optional submissions in both. The locked desktop produced Mode 4 events. Those trials exercise fallback behavior only. They cannot establish active fill rate, end-to-end latency or an energy win per displayed frame.

### Earlier locked 60 FPS generated checks

These 12-second runs used the 1.03 target. The control and final governor pairs used the same scene. Rates and gross power cover the trimmed steady interval. Optional submissions span the whole run. Windows reported Mode 4 and incomplete or flagged events, so there is no qualified displayed FPS or energy per displayed frame.

| Scene | Schedule | Real calls/s | Fresh corrections/s | Median source to neural offer | SoC W | Extra submissions |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| Pan | Overlap | 59.91 | 58.78 | 1.78 ms | 22.41 | 0 |
| Pan | Ground | 60.00 | 58.31 | 1.78 ms | 23.52 | 8 |
| Layers | Overlap | 59.88 | 59.88 | 1.78 ms | 22.64 | 0 |
| Layers | Ground | 59.94 | 59.23 | 1.53 ms | 23.35 | 244 |

The initial always-fused two-refresh experiment submitted 144 and 340 extras on these scenes but delayed the median neural offer to 3.93 and 4.12 ms. The work-aware policy restored earlier input delivery at the cost of fewer attempts. In the final pan run only 49 observations passed the display window. The difference between scenes warrants an unlocked repeat before tuning the thresholds. Power increased in both final pairs.

## Regional motion and reconstruction

DX12 already carries fractional motion in a 5 × 3 field estimated from original capture patches. The new projection paths skip redundant neighborhood blending when all regions agree exactly or when distinct accepted layers are entirely outside the blend radius. Separated layers still check all contributing taps at boundaries. Ambiguous fields retain the general shader.

The cubic trial applies Catmull–Rom only to the optional projected HDR source. Its 4 × 4 footprint must fit fully within the crop and the accepted destination region. Each channel is clamped to the local 2 × 2 range. Edges keep guarded linear sampling, and rejected motion holds the real pixel. The original edit, guide and refinement remain bound. There is no additional full-frame history or inference.

A physical DX12 replay on Adreno X2-90, driver 32.0.187.1, uses three generated frames, an odd 801 × 511 crop and an independent analytic midpoint. The motion test uses a zero edit to isolate reconstruction. Mean absolute error includes held pixels.

| Generated scene | Hold | Linear | Bounded cubic |
| --- | ---: | ---: | ---: |
| Horizontal pan | 0.283977 | 0.013824 | 0.003927 |
| Fractional movement | 0.242896 | 0.018716 | 0.014076 |
| Rotation | 0.259809 | 0.015776 | 0.010781 |
| Two depths | 0.282180 | 0.010778 | 0.004835 |
| Stationary HUD | 0.188946 | 0.009201 | 0.002616 |
| Stop | 0 | 0 | 0 |

At 2880 × 1800, GPU timestamps bracket only the optional draw with an active edit and local refinement. Each case has 32 measured samples per pass. The final two linear passes measured median horizontal fractional cost of 4.86–5.00 ms versus 6.66–6.73 ms on the general shader. Separate layers took 5.11–5.19 ms versus 6.54–6.60 ms. The two shortcuts matched the general path byte for byte across the full image with linear and cubic sampling. Two-axis cubic cost 6.90 ms versus 4.88–4.97 ms for linear. Keep linear as the first 60 FPS candidate. Evaluate cubic at 30 FPS where there is more time. Synthetic error does not cover disocclusion or prove perceptual quality in a game.

## Unlocked 120 Hz tests

The generated 2880 × 1800 HDR fixture used Preset B 2× 320 → 384 with Local Motion on the X2 Elite Extreme. Load 12 is a uniform pan and load 19 has separate moving layers and a fixed HUD. All comparisons here use Windows display events and power samples in the same trimmed window. The first 14–15 second trials included Mode 3 transitions and flagged real presents near startup. They remain excluded. For the sustained comparisons the existing harness discards four seconds at each end of runs lasting at least 30 seconds, then restricts the window to complete rail samples. Every quoted display rate requires a complete, ordered, unflagged Mode 8 trace. Each power figure is the whole SoC including the generated source.

### How the candidates differ

* **Ground** uses the reservation forecast and work-aware governor. **Clock** replaces the last millisecond-rounded sleep with a reusable high-resolution waitable timer. A new capture wins a simultaneous wake. The 60 FPS pan screen showed 116.1 displayed FPS and 23.76 W for Ground, 116.5 FPS and 23.44 W for Clock, and 60.0 FPS and 23.00 W for Overlap. The small difference between timers needs replication.
* **Clock Eco** fixes the CPU FastRPC polling budget at 250 µs. In the first layered screen it reduced power from 24.16 to 23.26 W versus Clock. Correction age at p95 rose from 48.1 to 63.1 ms. That age increase did not recur consistently.
* **Fresh Eco** adds a worker-side check before consuming a pending neural input. On a stable 60 FPS cadence near inference saturation, the worker can wait up to 3.25 ms for a replacement when the old input is likely to miss the second real frame's selection point. A capture wakes the worker immediately. A miss incurs cooldown. Existing rate limits, user pairing policy and the normal real draw keep priority. The timer and input policy are lab options.

The report separately counts on-time extra images. For each complete interval between consecutive real displays, both gaps must lie within 25% of 8.33 ms. This tolerance is an engineering diagnostic. It cannot establish visual quality. The paced-image energy denominator includes real displays and only those on-time extra images. Boundary fills without two observed neighbors receive no credit.

### Layered motion, two passes per policy

The 31-second trials ran Fresh Eco, Clock Eco, Clock Eco, Fresh Eco. The clock and polling budget were identical.

| Schedule | Display FPS | Fresh corrections/s | Fresh age p95 ms | SoC W | On-time intervals | mJ/paced image |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Fresh Eco | 116.83 | 59.58 | 47.99 | 22.41 | 93.19% | 193.44 |
| Clock Eco | 118.46 | 59.64 | 48.35 | 23.92 | 96.47% | 202.96 |
| Clock Eco | 117.63 | 59.35 | 48.75 | 23.97 | 95.58% | 204.28 |
| Fresh Eco | 119.39 | 59.94 | 48.04 | 23.11 | 98.88% | 193.80 |

The worker obtained a newer input in 13 of 14 waits across the two Fresh Eco sessions. Fresh Eco used less gross power in both comparisons, but on-time placement varied. With so few replacement events, power differences cannot be attributed solely to waiting. The 99th-percentile interval still reached about 16.7 ms in the initial clock trials.

### Guardrails

* Under sustained synthetic graphics load at 53.04 W, the governor bypassed all 629 captures for optional work. There were zero motion matches and zero fills. The source itself ran at 47.3 FPS. This pressure trace had flagged events and is excluded from display-rate comparisons.
* With the producer set to native 120 FPS, Windows measured 119.1 displayed FPS with zero matches and zero fills.
* HDR resize through 1920 × 1200 and back to 2880 × 1800 passed. Both live Sync and Async loupe self-tests passed.

### Final comparison against DX12 Overlap

The 32-second pan runs used Overlap, Fresh Eco, Fresh Eco, Overlap. The totals below pool both windows for each policy, weighted by measured duration or display count as appropriate. All four trimmed windows qualified. Both policies delivered 2,794 real images. Fresh Eco also delivered 2,672 extra images.

| Metric | Overlap | Fresh Eco |
| --- | ---: | ---: |
| Measured seconds | 46.60 | 46.56 |
| Real images/s | 59.96 | 60.01 |
| Displayed images/s | 59.96 | 117.39 |
| Fresh neural corrections/s | 59.34 | 59.79 |
| Display gap p95, two runs (ms) | 16.76 / 16.77 | 9.00 / 9.02 |
| Display gap p99, two runs (ms) | 18.34 / 18.37 | 16.67 / 16.67 |
| Fresh correction age p95, two runs (ms) | 47.64 / 47.61 | 48.06 / 48.05 |
| Gross SoC W | 22.18 | 22.74 |
| mJ/displayed image | 369.82 | 193.68 |
| mJ/paced image | 369.82 | 194.57 |
| mJ/fresh neural correction | 373.70 | 380.27 |

Of 2,792 interior intervals, 2,647 had a well-timed fill (94.81%), 24 had a fill outside tolerance and 121 had none. One additional fill lacked a second real neighbor at the window edge. The p95 midpoint error was 0.67 ms in both runs. Energy per paced image fell 47.4%, with 0.56 W higher gross SoC draw and about 0.43 ms higher p95 fresh correction age. This demonstrates near-doubling on synthetic material. There are still single-refresh misses, and energy per fresh neural correction increased slightly.

## Isolated capture delays

Recover Eco adds `--ground-recover` to Fresh Eco. At 60 FPS on a 120 Hz display an isolated delay can stretch a two-refresh interval to three, then leave just one refresh before the next capture. Neither interval gets a fill. After a stable run the scheduler checks that both source and real presentation clocks return to their original phase over the pair. It discards the old motion field. The first two normal captures rebuild motion from the existing compact proxy while DXGI confirms the presentation sequence. The third normal capture can qualify. This adds no readback, command submission or wait to collect the two samples.

The shortcut needs a clean queue and three new advancing confirmations. A one-refresh catch-up can see the same recent ID and refresh counter twice. That snapshot provides a baseline only and earns no votes. Missing feedback, repeated feedback after the catch-up, a pending draw, sustained jitter and a genuine source gap still require the normal recovery. The power and thermal guards remain in force. The replay exercises counter wrap, callback-only delays, source delays, a second excursion, stale feedback and pressure during recovery.

Load 20 generates a steady pan with one three-refresh interval and one single-refresh interval every 60 frames. The report independently counts callback pairs following a submitted fill and five stable intervals. It measures misses starting with the delayed frame, caps them at 12 and reports failures at that bound. The report separates return to submission from return to a correctly paced display. Only a complete, unflagged Mode 8 trace earns a displayed rate. The midpoint test still charges for late and missing fills.

### Results with one delay per second

Four 32-second generated 2880 × 1800 HDR trials ran in the order Recover, Fresh, Fresh, Recover. Both used the same eight-offset search, Preset B 2× 320 → 384 and 250 µs FastRPC policy. The trimmed windows covered 46.5 seconds per schedule. Windows confirmed all 10,372 presentations in those windows.

| Measurement | Fresh Eco | Recover Eco |
| --- | ---: | ---: |
| Eligible callback pairs | 45 | 45 |
| Median missed intervals until first paced fill, each order | 9 / 9 | 4 / 4 |
| No fill submitted in the next 12 intervals | 5 | 1 |
| On-time fills / interior intervals | 2,224 / 2,790 | 2,424 / 2,789 |
| On-time coverage | 79.71% | 86.91% |
| Displayed images per second | 109.24 | 113.73 |
| Real images per second | 60.02 | 60.00 |
| Timed fresh corrections per second | 59.54 | 59.49 |
| Fresh correction age p95 in ms | 48.27 / 48.09 | 48.25 / 48.22 |
| Gross SoC W | 23.05 | 22.76 |
| mJ per real or correctly paced image | 213.76 | 203.03 |
| mJ per fresh correction | 387.08 | 382.66 |

Energy per paced image fell 5.0%. Average power fell 0.28 W across both orders, but changed by +0.08 W in the second pair. The p99 gap remained near 17.3 ms and off-center fills rose from 65 to 73. This improves recovery without guaranteeing an uninterrupted 120 Hz stream. An earlier rule requiring a new display ID even during the one-refresh catch-up recovered only four times over two runs and left the median at nine misses. The final version tolerates an identical recent baseline without awarding confidence for it.

A separate steady odd-pixel pan reached 117.42 displayed FPS at 23.12 W with 1,258 of 1,336 intervals correctly filled (94.16%). The resize diagnostic went from 2880 × 1800 to 1920 × 1200 and back without a DX12 failure or CPU fallback. Resize is excluded from performance scoring. One intermediate replay exited at the GPU timestamp ordering check while two builds were running. The same executable passed alone, and two isolated runs of the final replay passed with the original timing tolerances. The transient failure remains unexplained.

### Game checks

Four focused runs per title used the two schedules in both orders at 2880 × 1800 HDR. They used the first recovery build, before the refined catch-up feedback check and eight-offset search. Measurements include no game images.

| Game | Game FPS over full sessions | Steady gross SoC W | Power bypasses / captures | Fills |
| --- | ---: | ---: | ---: | ---: |
| Skyrim SE indoors | 37.2–37.8 | 48.6–50.5 | 2,603 / 2,603 | 0 |
| Clair Obscur, Low, 60 cap | 24.2–27.1 | 44.9–48.1 | 1,163 / 1,163 | 0 |

The power guard uses individual samples, with two distinct readings below 42 W to rearm after reaching 45 W. A run average just below 45 W does not clear the hold. Both games exercised the fallback. Neither demonstrated active 60 → 120 recovery or its visual quality. Keep the experiment opt-in pending a title that sustains 60 FPS with power headroom.

### Oryon motion search

The ARM64 camera matcher shares a current row across eight neighboring offsets and accumulates absolute differences with NEON. The largest sum is 32,640. The seventeenth offset uses the original function. The order of candidates, tie breaking, subpixel refinement and support tests stay the same. The replay checks every cost against the old search across 66 patch pairs, including ties and maximum contrast, for 19,074 comparisons.

A local single-thread test of 15 patches alternated old and new search in both orders with 1,200 iterations per batch. Median times were 7.68 → 5.99 µs for an exact shift, 7.55 → 5.84 µs with low-bit perturbations and 6.57 → 4.64 µs on unrelated noise. These timings exclude proxy unpacking, motion consensus and GPU work.

## Framewarp with limited power headroom

The player now distinguishes a thermal hold from the 45 W SoC limit. A hot state can persist during cooldown. Missing power telemetry and unplugging still stop optional draws. The power limit applies to the entire SoC. The lab report counts AC, invalid readings, hot state, high power and rearming separately. The first two seconds typically include unavailable readings.

The Room experiment uses the existing compact proxy to rebuild motion while the previous display slip clears. It asks for guides only on a stable slow source with spare neural time and a retired real draw. Priming runs during normal neural pickup. A priming frame cannot submit a fill. No extra texture copy, command list or polling loop is needed to warm the estimator. The 30 FPS path still needs confirmation of the real presentation. There is a second veto immediately before projection if the rail reading has gone stale, power reaches 45 W, the machine switches off AC or the thermal guard is hot. Full rearming after a trip still requires two distinct readings below 42 W. The five-refresh (24 FPS) timing experiment passed a virtual clock check only.

### What happened in Clair Obscur

Eight focused runs at 2880 × 1800 HDR used Low detail and the intended 30 FPS limit. Each view ran Recover Eco, Room Eco, Room Eco and Recover Eco. The first comparison began just before the pan confirmation. The light-view repeat followed a cap check. No motion estimate ran during the power bypass, so the traces cannot certify pan consistency.

| View | Measured game FPS, full sessions | SoC W, trimmed | Optional work bypassed | Fills |
| --- | ---: | ---: | ---: | ---: |
| First | 31.3–31.7 | 47.31–50.04 | 1,533 / 1,533 | 0 |
| Lighter | 29.2–30.3 | 46.36–48.41 | 1,226 / 1,226 | 0 |

A separate 12-second reading in the first view with HexEn off measured 35.55 FPS and 46.22 W. The game alone exceeded the fill limit during that sample. Camera movement and frame rate differed, so subtracting it from the other readings would misstate HexEn's power cost.

There was also little display time available. Across the eight trimmed windows, Windows recorded the real presentation by 17.75 ms after Present returned in 577 of 1,703 interior intervals (33.9%). In 514 intervals the following capture drain still left at least 7.6 ms from that target, the measured conservative budget for a general projection. This retrospective screen assumes a 120 Hz display. It omits motion quality, effect age, queue stalls, earlier WGC wakeups and the time DXGI takes to report confirmation. It cannot count actual fill opportunities or predict a frame rate. Even changing the power limit would leave the late real images unresolved.

### Generated load

The controlled test used two moving layers, a fixed HUD and a 30 FPS source on the 120 Hz HDR display. A separate DX12 producer split its work into four groups at 35 batches per second. All four 16-second sessions had complete, unflagged Mode 8 event coverage in the measured windows. The rate of displayed images counts all fills. For a stricter measure, a paced fill needs both neighboring gaps within half a refresh of 16.67 ms. Energy per paced image credits only real images and those paced fills.

| Order | Schedule | Displayed FPS | W | Paced / interior fills | mJ per paced image |
| --- | --- | ---: | ---: | ---: | ---: |
| 1 | Room | 39.0 | 40.04 | 12 / 101 | 1,291 |
| 2 | Recover | 34.5 | 40.44 | 1 / 50 | 1,344 |
| 3 | Recover | 33.4 | 40.10 | 1 / 35 | 1,336 |
| 4 | Room | 38.0 | 39.47 | 6 / 88 | 1,289 |

Room increased the number of correctly placed fills from 2 to 18. Most fills still missed the desired midpoint. Fresh correction age at p95 stayed between 55.6 and 56.2 ms. A lighter 29-batch screen showed 48.9 versus 50.2 displayed FPS for Room versus Recover, so the improvement depends on contention.

With 39 batches/s, disabling FastRPC polling on both passes cost 40.17 / 41.18 W versus 39.76 / 41.12 W at 250 µs. Neither schedule filled. Keep the existing polling policy. A 60-batch calibration missed its requested rate and was excluded. With 35 batches/s, writing the compact proxy directly to mapped unified memory saved 1.62 / 0.77 W in a separate paired test. Its FPS advantage reversed with order. Neither path scored a single centered fill in that comparison.

### Display feedback

Advance trials targeted 1.42 refreshes after the real submission at 32 W or more, instead of 2.13, and required real confirmation. One early trace was ineligible for display scoring and the other produced one correctly spaced fill out of 112. Keep the original target.

The Guard trial instead tracks a confirmed real image, its fill and the following real image by consecutive Present IDs. If the middle ID was never observed, the result is unknown. Three measured misses without a centered fill put the optional path to sleep for 15 source frames. Continued failures double the rest to 30 and then 60 frames. A centered pair resets the penalty. A power bypass or cadence change clears the history. The implementation reads the refresh counters already collected for admission. It never waits for missing feedback. The independent Windows event report remains the check on actual spacing.

Across two loaded passes at 35 batches/s, Guard reduced whole-run fill submissions from 197 to 62 and average gross power from 38.92 / 38.14 W to 37.95 / 37.31 W. DXGI classified 47 uneven fills and 14 unknowns, with one still pending at exit. The first Guard trace had six flagged events and is excluded from display scoring. In the second pair Guard delivered 32.0 versus 37.7 displayed FPS. Neither path produced a correctly placed fill. Guard saved energy per paced image but the p95 gap grew from 33.48 to 50.00 ms. Keep the backoff experimental.

In two clean 30 FPS checks Guard never entered placement cooldown. The 32-second run measured 58.3 displayed FPS at 18.47 W with 651 of 697 intervals correctly filled. A short repeat reached 56.7 FPS at 17.73 W with 242 of 273. In the 60 FPS delay test the four-tick placement check stayed dormant as intended. Display output reached 113.8 FPS at 22.49 W with a median four missed intervals before recovery. At 50.99 W under saturated graphics load there were no matches or fills. Incomplete timing excludes that stress test from display scoring.

### Local preview decision

Keep the normal DX12 Overlap defaults and 30 FPS profile. The player includes the shared loupe conversion, exact eight-offset camera search and distinct power and thermal messages. Recover, Room, Advance and Guard remain source-lab trials. Do not promote an increase in submission count alone. The next real-game comparison needs a title or scene that has sustainable power headroom with the effect running. Use the game-only power reading first and compare consecutive real and optional display times again.

## Reproduce and decide

Use the ARM64 toolchain and the existing DX12 replay build. Run the replay normally for the virtual clock and HDR fixtures, then pass `--ground-cost` for full-resolution shader comparisons. The live harness needs a local Preset B bundle, power counters, Windows presentation events and an unobstructed 120 Hz HDR desktop on AC.

```powershell
$py = ".\.venv\Scripts\python.exe"
& $py -B -m unittest tests.test_hdr_pipeline tests.test_dx12_slipstream tests.test_correction_cadence
$cc = (& $py -B -c "from scripts.run_universal_overlay import COMPILER;print(COMPILER)")
& $cc -std=c++17 -static -O2 -D_WIN32_WINNT=0x0A00 -Inative -Inative/third_party tests/dx12_replay.cpp -o results/r27replay.exe -ldxgi -ld3d11 -ld3d12 -ld3dcompiler
& .\results\r27replay.exe
& .\results\r27replay.exe --ground-cost
& $cc -std=c++17 -static -O2 -D_WIN32_WINNT=0x0A00 -Inative -Inative/third_party -municode tests/panel_layout.cpp -o results/gepanel.exe -luser32 -lgdi32 -lole32 -lwindowscodecs -luuid -lshlwapi -lshell32
& .\results\gepanel.exe --drag-clock
& .\results\gepanel.exe results --live
& $py -B -m scripts.run_universal_overlay --async --threads 8 --hdr auto --self-test results/lens-async.json
& $py -B -m scripts.run_universal_overlay --sync --threads 8 --hdr auto --self-test results/lens-sync.json
& $py -B -m scripts.async_vulkan
& $py -B -m scripts.async_duel --modes dx12-slip-camera-room-eco dx12-slip-camera-recover-eco --source-interval 4 --load 19 --seconds 16 --groups 4 --rate 35
& $py -B -m scripts.async_duel --modes dx12-slip-camera-guard-eco dx12-slip-camera-room-uma-eco --source-interval 4 --load 19 --seconds 18 --groups 4 --rate 35
& $py -B -m scripts.async_duel --modes dx12-slip-camera-advance-eco dx12-slip-camera-room-uma-eco --source-interval 4 --load 19 --seconds 18 --groups 4 --rate 35
& $py -B -m scripts.async_duel --modes dx12-slip-camera-recover-eco dx12-slip-camera-fresh-eco --load 20 --source-interval 2 --seconds 32
& $py -B -m scripts.async_duel --modes dx12-slip-camera-recover-eco --load 12 --source-interval 2 --seconds 31 --once
# Diagnostic only. Inspect the recorded sizes and backend counters directly.
& $py -B -m scripts.async_duel --modes dx12-slip-camera-recover-eco --load 20 --source-interval 2 --seconds 15 --resize --once
& $py -B -m scripts.async_duel --modes dx12 dx12-slip-camera-fresh-eco --load 12 --source-interval 2 --seconds 32
& $py -B -m scripts.async_duel --modes dx12-slip-camera-fresh-eco dx12-slip-camera-clock-eco --load 19 --source-interval 2 --seconds 31
& $py -B -m scripts.async_duel --modes dx12-slip-camera-fresh-eco --load 19 --source-interval 2 --seconds 14 --graphics 4 --once
& $py -B -m scripts.async_duel --modes dx12-slip-camera-fresh-eco --load 19 --source-interval 2 --seconds 15 --resize --once
& $py -B -m scripts.async_duel --modes dx12-slip-camera-fresh-eco --load 12 --source-interval 1 --seconds 14 --once
& $py -B -m scripts.async_duel --modes dx12 dx12-slip-camera-ground-auto --load 12 --source-interval 2 --seconds 15
& $py -B -m scripts.async_duel --modes dx12 dx12-slip-camera-ground-auto --load 19 --source-interval 2 --seconds 15
& $py -B -m scripts.async_duel --modes dx12 dx12-slip-camera-ground-auto dx12-slip-camera-cubic-auto --load 19 --source-interval 4 --seconds 15
& $py -B -m scripts.async_duel --modes dx12 dx12-slip-camera-ground-auto --load 12 --source-interval 2 --graphics 4 --seconds 15
# Substitute the actual run folder after each comparison.
& $py -B -m scripts.async_duel_report results/async-vulkan/RUN
```

Use `dx12-slip-camera-reserve-auto` to isolate the reservation policy and `dx12-framewarp` to reproduce the shipped gate. Compare both orders. Require complete unflagged Mode 8 coverage, actual midpoint placement, preserved real-frame cadence and correction age, and measured joules per useful display. Repeat with resize and transitions into pressure. Leave the release policy alone until those checks and a moving game comparison pass.

For the full `22 / 60 / 120 FPS × ages 1..3` offline realignment study with the `r24` area proxy (reversing the `4-tap` reversal failure at `60 FPS / age 1` while documenting the remaining `22 FPS` and `age = 2..3` failure cases), see [R27_REALIGNMENT_AREA_PROXY.md](R27_REALIGNMENT_AREA_PROXY.md).

---

## Checkpoint 01 · Transition Scoring, Causal Replay & Acceptance Gates

Reproducible weight-free harness and tests live in [scripts/async_duel_report.py](../scripts/async_duel_report.py) (`transition_pacing`), [scripts/framewarp_taper_replay.py](../scripts/framewarp_taper_replay.py), and [tests/test_framewarp_taper.py](../tests/test_framewarp_taper.py). Raw replay output is written to `results/framewarp/r27_checkpoint01_replay.json`.

### Real-Frame vs Combined Gap Separation

`combined_display()` now scores `real_gaps_ms` (`p50`/`p95`/`p99`/`max`), `combined_gaps_ms`, `real_delay_ms`, `fill_delay_ms`, `consecutive_missed_midpoints`, `recovery_intervals`, `useful_displays_per_joule`, and `worst_transitions` separately on qualified Mode 8 traces (`dropped=1`, non-Mode-8, or incomplete streams remain `qualified=False` / `transition_pacing=None`, never fabricated). `30 -> 60` (`16.67 ± 4.17 ms`) and `60 -> 120` (`8.33 ± 2.08 ms`) remain strictly separate.

Separating real-frame gaps from combined gaps resolves the earlier `Guard` vs `Room` p95 inversion (`35 batches/s`, `4` groups, `2880×1800` `120 Hz` HDR, Preset B `2× 320 → 384`, Adreno `32.0.187.1`):

| Trace (`slip-roomGuard.log`, `1798035439467952200`) | Qualified | Combined gap p95 (ms) | Real gap p95 / p99 (ms) | Real delay p95 (ms) | Paced / Off-center | Useful/J | SoC W |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| `0-dx12-slip-camera-guard-eco-g4` | `False` (`6` flagged) | `50.00` (unscored) | `50.01 / 58.33` (raw) | `22.72` (raw) | `None` | `None` | `37.95` |
| `0-dx12-slip-camera-room-uma-eco-g4` | `True` | `34.88` | `50.04 / 51.71` | `22.65` | `0 / 58` | `0.7699` | `38.92` |
| `1-dx12-slip-camera-guard-eco-g4` | `True` | `50.00` | `50.01 / 50.13` | `22.75` | `0 / 27` | `0.8032` | `37.31` |
| `1-dx12-slip-camera-room-uma-eco-g4` | `True` | `33.48` | `50.02 / 50.14` | `22.72` | `0 / 94` | `0.7858` | `38.15` |

*Finding:* `Guard` did **not** worsen real-frame gaps (`50.01 ms` vs `50.02–50.04 ms`). Instead, `Room` injected `58–94` off-center fills (`0` paced), diluting combined `p95` to `33.48–34.88 ms` while real frames and `real_delay_ms` remained stalled identically under `35 batches/s` load.

### Trace Replay Scorecard (`scripts/framewarp_taper_replay.py`)

- **Clair Obscur Low (`slip-coLight.log`, `slip-coRoom.log`, `8` runs, `2× 320 → 384`, `120 Hz` HDR):** Reproduced exact retrospective counts (`1,703` intervals, `577` confirmed by `17.75 ms`, `514` with `>= 7.6 ms` room, `456` streaks: `411` length-1, `37` length-2, `6` length-3, `1` length-4, `1` length-7). With actual power (`46.36–50.04 W`), all causal policies admitted `0` fills. On the timing-only counterfactual (`30 W` override, ignoring power), `full` and `placement_guard` admitted `1–2` isolated blips in `4` of `8` runs, while `immediate_coast` and `tapered_hysteretic` still admitted `0` because causal `real_delay_p95` was `61.47–68.37 ms`.
- **Offline Alternate-Fill Drop (`guardFull` `1798035613126137800`, `guardClean` `1798035538762674000`):** Exact match to `roomTaper.txt` — `guardClean` degraded from `58.3 Hz` (`p95 = 17.04 ms`, `0` gaps `> 37.5 ms`) at `keep_every_n=1` to `44.2 Hz` (`33.39 ms`, `2` gaps) at `n=2`, `39.3 Hz` (`33.43 ms`, `4` gaps) at `n=3`, and `30.0 Hz` (`33.48 ms`, `4` gaps) at `n=0`.
- **Causal Policy Replay Across Recorded Conditions** *(uses strictly causal timestamps `<= t_dec`; replay cannot predict live GPU savings when suppressed fills would alter WDDM queuing)*:
  - `clean_30fps` (`slip-guardClean.log`, `slip-guardFull.log`, `real_delay_p95 = 13.78–13.92 ms`): `full` admitted `638` / `219`; `immediate_coast` and `tapered_hysteretic` kept `629` / `210` (`22` / `20` startup Coast frames).
  - `loaded_30fps_29b` (`slip-warmPrep.log`, `36.01–36.22 W`, `real_delay_p95 = 21.08–21.27 ms`): `full` `271` / `252` vs `immediate_coast` & `tapered_hysteretic` `236` / `216` (`37` / `46` Coast frames).
  - `loaded_30fps_35b_room` (`slip-warmPrep35.log`, `39.47–40.44 W`, `real_delay_p95 = 21.16–22.04 ms`): `full` `224–250` vs `immediate_coast` & `tapered_hysteretic` `62–210` (`22–112` Coast frames); real run paced counts were `1` (`Recover`) and `6–12` (`Room`, `82–89` off-center).
  - `loaded_30fps_35b_guard` (`slip-roomGuard.log`, `real_delay_p95 = 22.65–22.75 ms`): on the `Guard` traces (`real_delay` above `17.75 ms`), causal delay gating dropped admissions from `238 / 243` (`full` / `placement_guard`) to **`4 / 12`** (`immediate_coast` & `tapered_hysteretic`, `193–198` Coast frames).
  - `isolated_60fps_recover` (`slip-recoverFinal.log`, `60 → 120`, `21.76–23.10 W`, `real_delay_p95 = 14.18–14.27 ms`): with `soft_lim = 15.0 ms` (clean `p99 = 14.65 ms`) and `Economy` decoupled from NPU `work/dt`, `tapered_hysteretic` retained `1,131–1,194` fills (`0–3` unfit, `58–82` Coast frames) vs `full` `1,171–1,227` (`1,062–1,129` real paced fills).
- **Repeated-Control Noise Bands (Mirrored Pairs):**
  - `30 FPS 35 batches/s` (`slip-warmPrep35`, `slip-roomGuard`): `soc_w_delta = 0.336–0.780 W`, `real_p95_delta = 0.018–0.028 ms`, `useful_displays_per_joule` spread **`0.15%–2.04%`**.
  - `60 FPS` isolated delay (`slip-recoverFinal`): `soc_w_delta = 0.803–0.864 W`, `real_p95_delta = 0.006–0.010 ms`, `useful_displays_per_joule` spread **`1.18%–3.31%`**.

### Predeclared Acceptance Gates for Checkpoints 02–03
1. **Qualification:** Complete, ordered, unflagged Mode 8 display trace (`qualified=True`) across both mirrored orders (`0` vs `1`).
2. **Real-Frame Protection:** Real-frame `p95` and `p99` gap within `+0.5 ms` of the non-filling `dx12` Overlap control (never regressing `real_p95` for combined-gap smoothing).
3. **Correction Freshness:** `timed_fresh_age p95` within `+1.5 ms` of `dx12` Overlap (`+0.5 ms` at steady `60 FPS`).
4. **Energy Efficiency Gain:** Candidate must improve `useful_displays_per_joule` (and reduce `mJ/paced image`) consistently in **both** forward and reverse orders, exceeding repeated-control spread (`> 2.5%` under `30 FPS` load, `> 3.5%` at `60 FPS`) over the matched lab baseline (`Recover Eco` / `Room Eco`), while avoiding alternating fills.
5. **Stability & Safety:** Zero fills on native `120 FPS`, zero fills above `45 W` / Hot thermal state (requiring 2 distinct `< 42 W` polls to rearm), `degrade_missed_real` no worse than baseline, and bounded transitions without thrashing under clean or congested steady state.

*Policy recommendation carried into Checkpoint 02:* Use causal DXGI `SyncQPCTime` real-frame display latency (`real_delay_ms = SyncQPCTime - submitted_at`, zero extra queries/queues) inside the unified `slipstream::Governor`, and race **`Taper`** (`Full -> Economy -> Coast -> Recover`, shedding `7.6 ms` general/cubic shaders, `pack_graphics` fusion, and `ground_fresh` waits in `Economy`) directly against **`DirectCoast`** (`Full -> Coast -> Recover`).

---

## Checkpoint 02 · Unified Graceful Degradation DX12 Lab

### Architecture & Lab Modes (`scripts/async_schedules.py`)
Consolidated `Governor`, `DisplayWindow`, `Budget`, and `PlacementGuard` into one controller inside [native/slipstream.hpp](../native/slipstream.hpp) (wired in [native/universal_hexagon_overlay.cpp](../native/universal_hexagon_overlay.cpp), [native/dx12_hybrid.hpp](../native/dx12_hybrid.hpp), and [native/live_hybrid.hpp](../native/live_hybrid.hpp)):
- **`DisplayWindow::observe(..., sync_ms)`** measures causal `real_delay_ms` (`SyncQPCTime - submitted_at`) only on non-fill real presents (`entry.fill == false`), updating `real_delay_ema` and `clean_delay_streak` (`soft_lim = 15.0 ms` at `60 → 120`, `15.5 ms` at `30 → 60`; `hard_lim = 16.5 ms` at `60 → 120`, `17.75 ms` at `30 → 60`).
- **Four Observable Modes in `Governor::plan_degrade()`:**
  - `Full`: normal eligible fills (`allow_fill=true`, `fast_only=false`, `fuse=(ticks==2 && fuse_short)`).
  - `Economy` (`--ground-taper` only): sheds speculative NPU/GPU overhead (`fuse=false`, `allow_fresh_wait=false`, `fast_only=true` blocking `7.6 ms` general/cubic shaders while allowing `5.4–5.6 ms` uniform/separated fills) and adds `dynamic_queue_margin(w)` to `can_finish()`.
  - `Coast`: halts optional proxy patches and fill draws (`guides=false`, `allow_fill=false`, `gv.pad1=-1`) while continuing normal real draws and DXGI `SyncQPCTime` monitoring with zero sacrificial fills.
  - `Recover`: waits out congestion (`>= 4` clean Coast frames, `>= 8` after `PlacementGuard` 2-miss trip), then warms compact proxy motion during `Recover` (`guides=true`, `slow_prime=true`, `allow_fill=false`) and reopens `Full` (or `Economy` under `Taper` on mild placement miss) after sustained clean timing (`clean_delay_streak >= 5`, `recover_frames >= 2`, `w.prepare()`).
- **Registered Opt-In Lab Schedules (`r26` Framewarp Auto & DX12 Overlap unchanged):**
  - `dx12-slip-camera-taper-eco`: `(*dx12-slip-camera-recover-eco, "--ground-taper")`
  - `dx12-slip-camera-coast-eco`: `(*dx12-slip-camera-recover-eco, "--ground-coast")`

### Offline Verification Summary (Desktop Locked)
- Built `results/async-vulkan/hexen_async.exe`, `results/universal_hexagon_overlay/universal_hexagon_overlay.exe`, and `results/r27replay.exe`.
- **`results/r27replay.exe` + `--ground-cost`:** PASS (`exit 0`). Verified both `DegradePolicy::Taper` and `DegradePolicy::DirectCoast` adversarial timelines (clean 30 FPS `Full`, `16.0 ms` soft-margin `Economy` vs `Coast`, `dynamic_queue_margin` vetoing `7.6 ms` while passing `5.4 ms`, `21.5 ms` congestion `Coast`, brief 2-frame relapse rejection, sustained `Coast -> Recover -> Full`, `is_fill` delay isolation, 2-miss `PlacementGuard` `8`-frame cooldown & non-lockout recovery, refresh change & 32-bit ID/vblank wrap, and `>= 45 W` + duplicate-poll `< 42 W` guardrails), plus all `11on12` HDR/SDR pixel parity checks (`changed channels = 0`, zero nonfinite, `wide8` `pix_diffs=0`).
- **Python suites & health checks:** `tests.test_framewarp_taper`, `tests.test_dx12_slipstream`, `tests.test_correction_cadence`, `tests.test_hdr_pipeline` (`25/25` `OK`), `scripts.framewarp_taper_replay --write-json results/framewarp/r27_checkpoint01_replay.json` (`exit 0`), and `scripts.verify_project_health` (`ALL PROJECT HEALTH & FIDELITY CHECKS PASSED`).

### Checkpoint 03 Commands (Requires Unlocked `120 Hz` `2880×1800` HDR Desktop on AC)
```powershell
$py = ".\.venv\Scripts\python.exe"
# 1. Clean 30 FPS & 60 FPS regression + HDR resize
& $py -B -m scripts.async_duel --modes dx12 dx12-framewarp dx12-slip-camera-recover-eco dx12-slip-camera-taper-eco dx12-slip-camera-coast-eco --source-interval 4 --load 19 --seconds 18
& $py -B -m scripts.async_duel --modes dx12 dx12-slip-camera-recover-eco dx12-slip-camera-taper-eco dx12-slip-camera-coast-eco --source-interval 2 --load 12 --seconds 32
& $py -B -m scripts.async_duel --modes dx12-slip-camera-taper-eco --source-interval 4 --load 19 --seconds 15 --resize --once

# 2. Loaded 30 FPS (29 & 35 batches/s, 4 groups) & isolated 60 FPS delay
& $py -B -m scripts.async_duel --modes dx12 dx12-slip-camera-room-eco dx12-slip-camera-taper-eco dx12-slip-camera-coast-eco --source-interval 4 --load 19 --groups 4 --rate 35 --seconds 20
& $py -B -m scripts.async_duel --modes dx12 dx12-slip-camera-room-eco dx12-slip-camera-taper-eco dx12-slip-camera-coast-eco --source-interval 4 --load 19 --groups 4 --rate 29 --seconds 18
& $py -B -m scripts.async_duel --modes dx12-slip-camera-recover-eco dx12-slip-camera-taper-eco dx12-slip-camera-coast-eco --source-interval 2 --load 20 --seconds 32

# 3. Negative controls: native 120 FPS & saturated graphics load
& $py -B -m scripts.async_duel --modes dx12-slip-camera-taper-eco dx12-slip-camera-coast-eco --source-interval 1 --load 12 --seconds 14 --once
& $py -B -m scripts.async_duel --modes dx12-slip-camera-taper-eco --source-interval 4 --load 19 --groups 4 --seconds 16 --once

# 4. Inspect any timed run folder
& $py -B -m scripts.async_duel_report results/async-vulkan/RUN
```

## Checkpoint 03 on the unlocked desktop

These results apply to one X2 Elite Extreme on AC, Adreno driver 32.0.187.1, a
2880 × 1800 HDR desktop at 120 Hz, Preset B 2× 320 → 384 and Local Motion.
Keep the existing four-refresh Framewarp Auto profile. The new schedules are
lab options. No thermal, recovery, polling or player defaults changed.

### What the player can actually use

The normal timed player needs an explicit `--framewarp-auto` to exercise its
Framewarp eligibility checks. Use `current-framewarp` in `pace_game` or
`dx12-framewarp` in `async_duel`. The instrumented `--dx12-overlap` path
has the queue controls but bypasses the player’s automatic route and redraw
observer. An empty observer now reports unavailable. It never counts as 0%.

The observer recorded 1,294 real frames across four 14-second Clair Obscur
sessions with and without Auto. The game submitted about 24 FPS. Auto held
all 636 captures, including 245 at the power ceiling and 290 in rearm.
No optional frames were submitted. One Auto run had a discontinuous Windows
display trace. Use the player counters for these observations and exclude the
pair from display comparisons.

| Check | Frames | Share of all observations |
| --- | ---: | ---: |
| Same-source correction published before the next capture | 1,208 | 93.4% |
| Publication could reach an earlier refresh | 1,199 | 92.7% |
| Slot available before the next capture | 1,294 | 100% |
| Prior draw retired at publication | 351 | 27.1% |
| Draw and slot ready early enough | 344 | 26.6% |
| Also reserve 4 ms for redraw | 276 | 21.3% |

The 50% gate applies to usable opportunities. A slot can open too late.
Checking only publication would overstate the opportunity by 855 frames.
Keep the extra redraw disabled.

A second check matched the post-Present CPU timestamp to a unique Mode 8
Present end within 1 ms, allowing 2 µs of timestamp rounding. Of 1,045 cases
with early publication and enough slot time, 985 matched. Render latency
placed completion on the same side of publication as the fence in 977.
Of 661 still pending at publication, an estimated 423 had time left after
render completion, 323 had at least 4 ms and 275 had at least 6 ms.
These estimates assume no additional queue wait. Even crediting all 323
at 4 ms would yield 599 / 1,294 (46.3%) on the available evidence.
The next experiment should timestamp actual fence retirement and measure
the cost of reusing the finished real draw. Keep all probes read-only until
the ready fraction and measured cost justify a redraw.

### Clair Obscur timing and power

Two orders, 17 seconds per arm. The first game launch and an interrupted
reverse block were excluded. The entire reverse block was repeated.
Figures are medians ± half the range. Gaps are milliseconds. Game FPS uses
source submissions in the matched window. The covered game's own Present
flags include occlusion. No overlay events were flagged in these six DX12
measurements. The clocks are Windows observations. Panel scanout was not
measured.

| Route | Game FPS | Overlay gap p50 / p95 / p99 | SoC W | GPU W | NPU W | Timeouts |
| --- | ---: | --- | ---: | ---: | ---: | ---: |
| Game alone | 26.77 ± 1.44 | — | 41.95 ± 1.83 | 17.69 ± 0.59 | 0.28 ± 0.01 | — |
| Overlap controls | 23.90 ± 0.33 | 41.66 / 96.22 / 116.84 | 44.30 ± 0.79 | 17.74 ± 0.15 | 1.97 ± 0.01 | 0 |
| Display QoS | 23.89 ± 0.41 | 33.52 / 104.48 / 125.36 | 44.51 ± 0.03 | 17.71 ± 0.28 | 1.95 ± 0.03 | 1 |
| Thermal cadence | 23.84 ± 0.48 | 37.50 / 96.20 / 112.85 | 44.49 ± 0.43 | 17.68 ± 0.24 | 1.95 ± 0.00 | 0 |

QoS hurt the long gaps. The thermal runs ended Warm and did not establish
a benefit for the Hot policy. Keep both opt-in. Of 1,860 consecutive
overlay intervals, 1,852 were within 0.7 ms of a multiple of 8.33 ms.
This is consistent with a fixed 120 Hz compositor timeline. Panel VRR
remains unverified. Across 1,481 matched refresh samples, the two DXGI
refresh counters agreed. A clock offset correction cannot help those samples.

### Steady and the benchmark checks

`dx12-slip-camera-steady-eco` extends Taper. It rebuilds motion history on
two regular frames after a verified late/short pair, during the existing
cooldown. Neither irregular frame gets a fill. A new input still wins
and a real draw must retire first. Steady enforces the 45 W ceiling even
during the usual minimum-on period after two cool readings. It counts only
new real-frame delay samples. Its near-refresh clock adjustment uses
[DXGI frame statistics](https://learn.microsoft.com/en-us/windows/win32/api/dxgi/ns-dxgi-dxgi_frame_statistics)
and discards unknown, distant or future estimates. The `steady-uma-eco`
variant changes only compact proxy storage.

The first short layered and delay screens had startup flags and stay
excluded. Subsequent short screens predeclared a four-second warmup with
`--warmup-seconds 4`. Raw events remain available. Scoring now requires the
combined stream to qualify even if all real presents matched. An off-center
fill followed by an empty interval counts as one continuous interruption.

| Generated HDR scene | Finding |
| --- | --- |
| 30 FPS, layers and HUD | Existing Auto delivered 59.04 / 57.90 FPS at 18.03 / 18.23 W. Of 458 measured fills, 456 were centered. Two flags invalidated the reverse control and two more invalidated forward Steady. Shared memory lost efficiency to Recover in the forward order. |
| 60 FPS, uniform pan | Taper delivered 115.32 / 115.60 FPS. Real gap p95 reached 17.30 ms in both orders against 16.73 / 16.77 ms. Both miss the 0.5 ms protection gate. |
| 60 FPS, storage comparison | Steady reached 117.74 / 116.23 FPS at 23.27 / 22.68 W. Real p95 was 17.29 / 17.30 ms against 16.75 / 16.77 ms. Reverse real p99 was 24.97 ms. Mapped unified memory reduced throughput to 115.04 / 112.71 FPS and lost on useful displays/J against Recover in both orders. |
| 60 FPS with isolated delays | Steady delivered 109.67 / 113.71 FPS at 22.50 / 22.45 W. Useful displays/J were 4.80 / 5.00 versus Recover at 5.01 / 4.68. The direction reversed. |
| 30 FPS plus four GPU groups at 35 batches/s | Room placed zero of 184 measured fills at the midpoint. Steady submitted 0 / 1 fills in the whole runs and drew 38.68 / 39.14 W versus Room at 39.12 / 40.33 W. Real p99 missed the protection gate in the forward order. |
| 30 FPS plus four GPU groups at 29 batches/s | Steady submitted 178 fills across two full runs versus 360 for Room. In the measured windows, only 1 of 112 Steady fills and 2 of 208 Room fills were centered. Useful images/J did not improve consistently. |
| Native 120 FPS | Taper, Coast and Steady each submitted zero fills in the negative control. |

### Reproduction and recovery

Run from a source checkout with an installed Preset B bundle. Use the
normal executable for recovery and game measurements. The synthetic
schedule comparisons use the Async lab executable. Run one at a time.

```powershell
$py = ".\.venv\Scripts\python.exe"
& $py -B -m scripts.recovery_window --seconds 150 --fault npu
& $py -B -m scripts.recovery_window --seconds 15 --fault slot
& $py -B -m scripts.recovery_window --seconds 150 --interactive
& $py -B -m scripts.pace_game --pid $gameId --bundle models/dlss5_presetb_unified --display-events --measure-energy --thermal-samples --rounds 2 --seconds 17 --presentation-probe --arms off dx12-direct-clock-overlap dx12-direct-clock-qos-overlap dx12-direct-clock-thermal-overlap
& $py -B -m scripts.pace_game --pid $gameId --bundle models/dlss5_presetb_unified --display-events --measure-energy --thermal-samples --rounds 2 --seconds 14 --arms current current-framewarp
& $py -B -m scripts.async_duel --modes dx12 dx12-framewarp dx12-slip-camera-recover-eco dx12-slip-camera-steady-eco dx12-slip-camera-steady-uma-eco --warmup-seconds 4 --source-interval 4 --load 19 --seconds 15
& $py -B -m scripts.async_duel_report results/async-vulkan/RUN
```

For game measurements set `$gameId` to the foreground game's process ID.
For the interactive test return to the generated card after each transition.
Inspect the notifications and buckets after Alt+Tab, unlock, HDR off/on and
resume. A healthy final bucket alone cannot certify the intervening events.

The original card stopped at 120 seconds during a 150-second session.
The desktop was also locked or asleep near the end. Both early manual
runs remain inconclusive. The card now outlives the requested session.
An automated 150-second run with one injected NPU failure produced one
successful rebuild, 4,446 DX12 frames and 4,046 fresh corrections. The
last ten seconds had 300 presents and 80 fresh corrections. This was a
recovery check with other checks running, so use the separate timing
runs for performance. The injected slot stall used a test-only 500 ms
retry interval plus minimize/restore. It produced 69 DX11 and 333 DX12
frames and ended with fresh corrections. The normal retry delay remains
unchanged.

The resize test confirmed the player's 2880 × 1800 active layout, the
1920 × 1200 fallback and the return to the active layout. Steady also
recreated both extents. Under saturated graphics load, the single
negative-control trials submitted no fills at 51.51 W (Taper) and 49.73 W
(Steady). The DX12 replay kept four generated HUD regions stationary with HUD hold
enabled at pan steps of 8, 12 and 20 pixels. The live overlay layout and
ticker checks passed. Real-game active fills, stationary HUD quality by
eye and recovery after each physical transition remain unverified.

## Can the next correction use the gap after a real draw?

Two independent DX12 Overlap trials leave the player defaults unchanged.
Both use the mapped grid ring, timed Async sessions, `--no-prefs` and
`--async-events`. The first trial moves CPU work earlier. The second reduces
the work Adreno performs per pixel.

* `--dx12-fence-pack` listens for publication inside the existing capture
  wait. If the real draw is still outstanding it requests one [D3D12 fence
  notification](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12fence-seteventoncompletion).
  WGC wins simultaneous wakes. The player rechecks completion and the source
  before converting the two RGB grids into a spare retired FP16 upload pair.
  It leaves the active pair alone and adds no GPU command list, extra Present,
  new waiting budget or retained capture surface. An arrival during conversion
  can still cost the remainder of the conversion. The next actual draw keeps
  its normal motion, visibility and age checks. Changed source sequence,
  timestamp, owner, mask, local warp, image tuning or a predicted edit
  disqualifies the prepared data. The report separates waits, reuses and
  unused packs. A reuse alone earns no display credit.
* `--dx12-draw-fit` evaluates the same two integer aspect-fit divisions on
  the CPU and passes both results in unused bits of the existing view
  constants. The proxy selector stays in bit zero. The camera shader and
  motion word are unchanged. No sampling or HDR arithmetic is approximated.

### Isolated Adreno timing

Run the DX12 replay executable with `--draw-cost`. Timestamps bracket the
real output draw only, outside the snapshot copy and CPU wait. The comparison
uses generated 2880 × 1800 FP16 HDR textures, regional rejection, HUD logic
and local refinement. Alternating eight-frame blocks in ABBA order reduces
clock drift. Each run discards 64 warm-up draws and measures 256 draws per
arm. Two source positions must match byte for byte. Ordinary replay also
compares an odd crop against the reference.

| Run | Standard p50 / p95 ms | Precomputed p50 / p95 ms |
|---|---:|---:|
| 1 | 1.9318 / 2.4024 | 1.8966 / 2.3016 |
| 2 | 1.8464 / 2.3414 | 1.8380 / 2.2850 |
| 3 | 1.9336 / 2.4211 | 1.8965 / 2.3703 |

The median saving was 8–37 µs. A separate experiment issuing all four
guide and edit loads ahead of the mask checks raised median cost from
1.9049 to 1.9138 ms and from 1.9353 to 1.9638 ms. That code was removed.

### Generated 30 FPS window, 120 Hz display

Unlocked X2 Elite Extreme, B 2× 320 → 384, load 19, four seconds of
startup excluded. Paired rows are arithmetic means of forward and reverse
runs. Power covers the SoC including the source and any load generator.
The initial clean grid-only runs reused all 1,636 prepared pairs, but
some display events were missing, so those runs cannot establish a display
improvement. With four groups at 29 batches/s the grid-only trials reused
1,620 of 1,620 packs and saw 58 pending draws. All eight loaded traces
qualified. Fresh rates remained near 30/s and p95 correction age was
56.44–56.75 ms across schedules.

With the actual Auto policy and the same load, all 15 pending draws woke
before capture won. All 414 prepared pairs were reused. Mean CPU packing
time was 45 µs. The combined schedule raised mean SoC power by 1.03 W and
did not improve p95 age. Keep fence packing experimental.

| Loaded Auto, 18 s each | Displayed/s including fills | Fresh/s | p95 fresh age ms | SoC W |
|---|---:|---:|---:|---:|
| Control | 43.68 | 29.87 | 56.48 | 35.21 |
| Fence + fit | 42.92 | 29.98 | 56.59 | 36.24 |

A second set of four loaded, 16-second runs isolated the fit change with
Auto. All four traces qualified. The controls averaged 42.51 displays/s,
56.71 ms p95 fresh age and 35.43 W. Fit alone averaged 42.17 displays/s,
56.52 ms and 37.49 W. The two larger CPU clusters accounted for about
1.56 W of the difference while GPU power differed by about 0.09 W.
These are whole-machine observations. The test cannot isolate background
work or assign the power increase to the shader. The small draw saving
does not justify changing the default.

Without the independent load, the four Auto runs at preset polling averaged
18.42 W. Fixing FastRPC polling at 250 µs averaged 20.21 W across four
otherwise matched runs. Three of the eight display traces had missing or
flagged events. Keep preset polling and avoid a display-rate conclusion.

### Measuring the remaining window

For each successfully awakened pending draw, the instrumented build
logs the matched publication, the fence check and the first CPU observation
of completion. This bounds usable time including wake-up latency. It cannot
locate the exact GPU completion tick. The 4 ms counter requires a prepared
pair, a free presentation slot and an estimated earlier refresh after
reserving another 4 ms. The denominator includes every observed real frame.

| Independent load | Pending / woke | Publication to wake p50 / p95 ms | Room for 4 ms | Of which pending at publication |
|---|---:|---:|---:|---:|
| 29 batches/s | 16 / 16 | 1.45 / 2.35 | 346 / 442 | 16 |
| 35 batches/s | 13 / 13 | 1.26 / 2.36 | 304 / 443 | 13 |

These two 15-second checks used the grid ring without Framewarp. At 35
batches/s fresh throughput fell to 26.86/s even though source delivery
held at 29.95/s. Waiting for the fence added at most 29 candidates in
885 observations. A candidate can still lose to the next capture or a
newly congested queue. Repeat the observer with the game under load
before adding a second draw. The earlier game estimate of 46.3% remains
below the 50% gate.

### Skip optional waits when inference trails capture

The last two single-pass checks exercised a change to the fence trial.
After four consecutive frames without a same-source publication before
the next capture, the player stops checking for a pack inside the wait.
The existing observer remains active. One timely publication reopens
the window. No sleep, trial timer or change to inference is needed.

* At 60 FPS (load 12), the previous trial packed three pairs in 856
  checks. The revised trial performed nine checks, bypassed 848 and
  prepared none. Both sessions showed 60 real frames/s with no fills.
  Fresh corrections went from 58.93 to 59.87/s and power from 22.09 to
  21.63 W. Source timing differed between sessions. Only the reduction
  in optional checks is established by this single comparison.
* At 30 FPS with four groups at 29 batches/s, only one check was
  bypassed. All 432 prepared pairs were reused. All 12 pending draws
  resumed. The 4 ms counter reached 345/444.
* A separate resize check before the wait suppression change confirmed
  active → fallback → active at 2880 × 1800 → 1920 × 1200 → 2880 × 1800.
  Diagnostic resize sessions are excluded from timing comparisons.

### Reproduce

Build the lab player with `scripts.async_vulkan`. The runner mirrors the
order unless `--once` is present. Run `scripts.async_duel_report` with
the directory printed by each timing trial. Use the session JSON directly
for resize. The timing report deliberately rejects resize diagnostics.

```powershell
$py = ".\.venv\Scripts\python.exe"
& $py -B -m scripts.async_vulkan
& $py -B -m scripts.async_duel --modes dx12-ring dx12-fence dx12-fit dx12-fence-fit --source-interval 4 --load 19 --warmup-seconds 4 --seconds 14 --groups 4 --rate 29
& $py -B -m scripts.async_duel --modes dx12-framewarp dx12-framewarp-fence-fit --source-interval 4 --load 19 --warmup-seconds 4 --seconds 18 --groups 4 --rate 29
& $py -B -m scripts.async_duel --modes dx12-framewarp dx12-framewarp-fit --source-interval 4 --load 19 --warmup-seconds 4 --seconds 16 --groups 4 --rate 29
& $py -B -m scripts.async_duel --modes dx12-framewarp dx12-framewarp-fit dx12-framewarp-fit-eco dx12-framewarp-eco --source-interval 4 --load 19 --warmup-seconds 4 --seconds 16
& $py -B -m scripts.async_duel --modes dx12-fence --source-interval 4 --load 19 --warmup-seconds 4 --seconds 15 --groups 4 --rate 35 --once
& $py -B -m scripts.async_duel --modes dx12-framewarp-fence-fit --source-interval 2 --load 12 --warmup-seconds 4 --seconds 15 --once
& $py -B -m scripts.async_duel --modes dx12-framewarp-fence-fit --source-interval 4 --load 19 --warmup-seconds 4 --seconds 15 --resize --once
```

## Matched Sync and worker waits on X2

These are bounded lab comparisons on a generated 2880 x 1800 HDR window
on a 120 Hz display. No player setting, imported graph, thermal limit or
default changed. Build the lab player before running the comparisons.
The fixture needs local Preset B and an unlocked desktop.

```powershell
$py = ".\.venv\Scripts\python.exe"
& $py -m scripts.async_vulkan
& $py -m scripts.sync_duel --compare --direct --buffers 3
& $py -m scripts.sync_duel --compare --direct --buffers 3 --source-interval 4 --seconds 13
& $py -m scripts.sync_duel --matched --direct --buffers 3 --verify --seconds 12
& $py -m scripts.sync_duel --matched --direct --buffers 3 --verify --preset 1x_384 --seconds 12
& $py -m scripts.async_duel --modes dx12-framewarp dx12-framewarp-quiet --source-interval 4 --load 19 --warmup-seconds 4 --seconds 15 --groups 4 --rate 29
```

### Following one correction

The CPU control still reads the entire source, composes with NEON and
uploads the result to its padded chain. At 60 FPS with B 320 -> 384 the
first control spent a median 3.96 ms in readback, 15.43 ms in QNN,
4.82 ms composing and 1.36 ms uploading. The matched path uses an opaque
DX12 chain. It takes one WGC capture, submits both compact grids, waits
on that slot's actual graphics or compute fence and runs the existing
synchronous inference and decode. It checks the capture sequence,
arrival and proxy fence again before drawing the correction on the
retained source. No Async correction selection or midpoint generation
participates. A fence timeout fails the experiment. Unsupported controls
and recovery transitions still need work before interactive use.

Use `--matched` alone to retain a private GPU copy, `--direct` to keep
a WGC lease through the real draw or `--compute` to prepare that direct
input on the compute queue. Release the lease with the final retirement
fence before Present. The direct path skips full-resolution staging in
both directions. The final version also unpacks directly into the two
Sync work arrays, removing 1,769,472 bytes of intermediate float RGB
copies per mixed pair. The 1x path removes 1,032,192 bytes per capture.
These counts describe payload size. Physical DRAM traffic was not measured.

### Read the numbers

`results/sync-duel/<run>/summary.json` scores an interior power window.
Each row records the WGC source time and a local sequence issued at
dequeue. Producer rate comes from the test window independently. A source
may be dropped before dequeue. The capture sequence is local to HexEn.
Use `source_to_call` to assess all submissions. The display report matches
Windows events inside individual Present calls. Age uses the timed subset.
RMS compares successive display intervals with their source intervals
only where both adjacent submissions have display timestamps. A flagged
or unknown presentation breaks the pair. Gaps in that subset can understate
holds. Display energy is reported only with complete timestamps. Stage
`compose` on DX12 counts grid packing and `upload` counts draw submission.
GPU execution can continue after either CPU timer ends.

Changing the queue alone left the 60 FPS source near 40 fresh submissions/s
with either graphics or compute. With two capture buffers, both direct
graphics runs drained zero older captures. The third buffer allowed
selection of newer sources during inference. An interval-zero trial
alone left p95 timed age near 58 ms. Three buffers with ordinary
interval-one presentation reached about 50 ms in the initial screen.
The third buffer costs another FP16 capture surface, about 39.6 MiB
at the target resolution. Keep the ordinary presentation interval.

### Mirrored results on the generated HDR source

Each row averages two trials, in CPU / matched / matched / CPU order.
The 30 FPS comparison preceded direct unpack into Sync scratch buffers.
The 60 FPS comparison used the final build. Both use B 320 -> 384.
The table uses fresh QNN-backed submissions only for throughput and energy.
WGC-to-call is the mean of the two run medians across all submissions.
Windows timing coverage is pooled across the two scored windows.

| Source | Path | Fresh/s | SoC W | J/fresh submission | WGC-to-call ms | Timed / submitted |
|---|---|---:|---:|---:|---:|---:|
| 30 | CPU Sync | 29.89 | 24.66 | 0.825 | 22.43 | 191 / 421 |
| 30 | Matched DX12 | 30.03 | 20.83 | 0.694 | 13.97 | 422 / 423 |
| 60 | CPU Sync | 34.61 | 23.99 | 0.693 | 31.82 | 427 / 487 |
| 60 | Matched DX12 | 41.39 | 20.81 | 0.503 | 26.12 | 582 / 582 |

At 60 FPS, the GPU rail rose from 0.35 to 0.50 W and the NPU rail rose
from 2.75 to 3.21 W. Total measured SoC demand fell 13%. These are short
whole-SoC windows including the source. No idle subtraction or summing
of component rails. All 582 matched calls in the final pair had display
timestamps. Their p95 age was 43.30 and 41.75 ms. The earlier pair had
674 of 751 timed. CPU Sync used a different presentation mode and had
partial coverage in both pairs. Avoid inferring an equivalent reduction
in input latency or display energy from these timings. A separate 384
single-pass screen reached 58.92 fresh submissions/s at 21.91 W. It
needs a mirrored retest.

### Synthetic image checks

Verification runs separately, with temporal feedback at zero. The lab
reads the exact client crop and pre-Present buffer into temporary memory,
checks CPU downsampling, compares CPU and GPU composition with the same
edit, then invalidates the proxy cache and reruns the CPU-prepared QNN
reference. Only counters and aggregate errors are saved. Each run sampled
six moving frames and compared every RGB channel.

| Preset B | Proxy values changed | Independent reference graph calls | Worst frame RMS, scRGB | Peak absolute error |
|---|---:|---:|---:|---:|
| 384 | 0 / 1,548,288 | 6 | 0.0002632 | 0.001953125 |
| 320 -> 384 | 0 / 2,654,208 | 12 | 0.0002547 | 0.002929688 |

The FP16 draw is close to CPU composition but differs in rounding. These
checks do not certify temporal feedback, arbitrary HDR content, Preset A,
HUD behaviour, profile changes or device recovery. Leave CPU Sync available
and treat this first measurement as a timed experiment. The later
[player checks](#matched-sync-in-the-player) supersede that restriction.

### Framewarp waits

Moving all five synchronous work batches onto the NPU submission thread
hurt throughput. The revised `dx12-framewarp-owner` retains parallel lifts
and serializes just two small decodes in the same logical band order.
`dx12-framewarp-timer` combines the real-draw wait and midpoint timer when
a prediction already has support. New capture wins a tie. Recheck the
actual retirement fence before consuming the slot. For four-tick input
the experimental timer targets 0.8 ms earlier to compensate for losing
the previous integer-millisecond truncation. The two-tick deadline stays
unchanged. `dx12-framewarp-quiet` combines the two experiments.

Session counters include warmup. Worker wakes count condition waits that
returned with a new pool generation. These counters exclude shutdown and
already queued work. They cannot measure all kernel context switches or
whole-system sleep states.

The first revised four-arm sweep averaged 49.49 displayed updates/s at
35.17 W for Auto and 49.28 at 34.21 W for the combined trial. The
instrumented 15-second repeat under four groups of generated load
at rate 29 reversed the power result.

| Mirrored repeat | Worker wakes per run | Merged waits per run | Fresh/s | Displayed/s including fills | SoC W |
|---|---:|---:|---:|---:|---:|
| Auto | 1,963.5 | 0 | 29.95 | 50.42 | 33.66 |
| Quiet | 1,289 | 242 | 29.89 | 49.29 | 34.08 |

Fewer worker wakes did not give a consistent energy or cadence win.
Keep both changes experimental. The strongest next test is longer matched
Sync under GPU contention with three capture buffers, fixed preset and
identical presentation geometry. Compare WGC-to-call as well as the
display event subset. Include real game pacing, failure recovery and
thermal behaviour before considering a player default.

## Matched Sync in the player

The r27 source player selects **DX12 Matched Sync** for eligible Auto and
DX12 Sync sessions. Async remains the initial mode. Keep Compatible for a
CPU comparison. This promotion covers HDR Window WGC, protected opaque
presentation, the tested X2-90 driver 32.0.187.1 with V81, and fixed
native A and B grids with pure input graphs and fast lift. The initial
rollout covered B 320 → 384 and B 384. See the [expanded ladder](#full-matched-ladder)
for the remaining configurations. Other models and drivers,
automatic presets, Neural History, custom image controls, split views,
recording, midpoint generation, foveation and monitor capture stay on
their established paths. A timed run needs `--sync-player` to exercise
this policy so existing CPU baselines remain reproducible.

The worker discovers eligibility before rebinding the capture device.
It holds the corresponding window texture until the matching draw, with
three WGC buffers and a two-slot presenter. A separate compute queue
prepares the compact proxy. The worker waits on its fence and unpacks
directly into the inference scratch grids. It checks the lease, serial,
source ID and correction before drawing. Direct packing into the retired
slot avoids an intermediate copy of 1,376,256 bytes of FP16 grids per
corrected 384 frame. The grids still have to reach the GPU. The 60 Hz
NPU deadline remains active and can change the power vote. No Async
Framewarp, prediction or reduced neural rate enters this comparison.

### Sustained contention

Generated 2880 × 1800 HDR, 120 Hz display, approximately 60 Hz input,
B 320 → 384, four groups of offscreen DX12 graphics work at 29 batches/s.
Each comparison runs CPU, matched, matched, CPU. Average the two per-run
scores for each renderer. Watts cover the whole SoC and each correction
counts a successful fresh inference submission. The CPU baseline uses
its usual padded presentation. These are end-to-end path comparisons.

| Run | Fresh/s | SoC W | J/fresh | Median WGC stamp to Present call, ms |
|---|---:|---:|---:|---:|
| 32 s × 2 CPU | 32.69 | 41.34 | 1.264 | 33.82 |
| 32 s × 2 matched compute | 46.72 | 39.77 | 0.851 | 23.33 |
| 20 s × 2 regular CPU | 29.02 | 41.24 | 1.421 | 34.83 |
| 20 s × 2 regular matched | 45.57 | 39.58 | 0.869 | 24.03 |

In the longer test the p95 WGC-to-display age was about 66.7 ms on CPU
and 41.7 ms matched for the timed subsets (1,684/1,710 and 2,405/2,443).
An earlier graphics-only trial delivered 29.02 versus 28.98 fresh/s
and raised WGC-to-call time from 35.05 to 37.59 ms. Keep separate
compute for this profile. The different time blocks do not isolate the
contribution from each individual change.

### Clair Obscur

Two passes in each order per renderer, eight sessions total, moving HDR
window at 2880 × 1800 on a 120 Hz display. No images or add-ons.
The game runs used the instrumented automatic route. The second set
required individual restarts because the scorer rejected discontinuous
game telemetry. Keep every original trace. The game stream had an
initial 4.0–7.8 second gap on the opaque path while WGC delivered
101–180 timestamped frames inside each gap. A timestamped capture
cannot establish a unique game render. The [independent DXGI check](#independent-game-timing) below resolves this ambiguity on a new run.

For an exploratory steady comparison, rescore **all eight** sessions from
10 seconds after launch through two seconds before stop, aligned to the
power samples. This window was chosen after inspecting the gaps. It
covers 5–10 seconds per run. The first four sessions also scored at a
seven-second warmup and gave the same direction. Values below are means
of four run scores, including means of within-run percentiles.

| Path | Game presents/s | Game interval p95 ms | Fresh/s | Median pickup to Present ms | SoC W | J/fresh |
|---|---:|---:|---:|---:|---:|---:|
| CPU Sync | 23.90 | 51.02 | 19.08 | 42.92 | 46.74 | 2.460 |
| Matched | 23.69 | 49.18 | 23.69 | 18.56 | 43.28 | 1.830 |

Game rates drifted during both comparisons. No game FPS gain is established.
The proxy wait fell from 17.03 to 1.48 ms. GPU power averaged 17.08 versus
17.16 W and NPU power 1.84 versus 2.13 W. Whole-SoC energy per fresh
submission fell by about 26%. Use CPU pickup as the work start because
488 of 755 matched WGC stamps were ahead of pickup. Only 54/524 CPU
submissions had usable display times versus 755/755 matched. Do not
infer a comparable end-to-end display latency or count all other events
as dropped frames.

### Recovery, quality and reproducing the measurements

The regular player enables bounded NPU and graphics recovery when it
enters matched Sync unless explicitly disabled. These policies remain
active through the fallback and subsequent rebind. A simulated NPU
failure yielded 31 uncorrected pass-through frames and one successful
rebuild. The player requests that the opaque surface hide during the
rebuild. The gap between submissions was still 1.29 seconds. A forced
graphics slot stall yielded 116 CPU frames and one successful retry after
minimize and restore. Both tests resized 2880 × 1800 → 1920 × 1200 →
2880 × 1800 and ended with 61 fresh matched frames in the last 1.5
seconds. These are controlled fault tests. They do not cover actual
device removal, suspend or an independent visual check of the rebuild.

The lab replay checked six generated frames per preset against an
independent CPU pass with temporal feedback disabled. All proxy channels
matched exactly. Peak end-to-end RGB RMS was 0.000277 for the pair and
0.000265 for B 384, with worst absolute differences 0.00293 and
0.00196 in scRGB. The final FP16 render is close but not bit-exact.
This is not a temporal quality audit of arbitrary scenes.

```powershell
$py = ".\.venv\Scripts\python.exe"
& $py -m scripts.sync_duel --production --compare --player --graphics 4 --rate 29 --seconds 32
& $py -m scripts.sync_duel --production --matched --player --recovery npu --seconds 16
& $py -m scripts.sync_duel --production --matched --player --recovery slot --seconds 17
& $py -m scripts.sync_duel --production --fallback dx11 --seconds 12
& $py -m scripts.sync_duel --production --fallback split --seconds 12
# Run separately with a focused game. Supply its process ID in $gamePid.
& $py -m scripts.sync_duel --production --compare --player --pid $gamePid --game-warmup 10 --seconds 30
```

Use independent game submission timestamps across the flip transition to
compare the full session. Keep the game trace,
WGC timestamp, CPU pickup, successful submission and Windows display event
separate. A missing event cannot certify either a stall or a display.

### Independent game timing

A generated window timed 1,260 Present calls directly. During opaque
presentation the PresentMon service returned 1,128 records for it, with
460 backwards steps in the timestamps. The largest forward jump was
9,891.6 ms. The application's own longest interval was 26.7 ms. Sorting
the service records alone cannot recover omitted calls.

The optional **DXGI clock** uses a separate process limited to the
selected game's PID. It subscribes to the Windows DXGI provider using
a [PID filter](https://learn.microsoft.com/en-us/windows/win32/api/evntprov/ns-evntprov-event_filter_descriptor).
It keeps non-test Present starts (event 42), replaces swap-chain
pointers with local numbers and stops within 90 seconds. There is no
saved system trace. Windows required one administrator prompt for the
collector. Both the game and HexEn stayed unelevated. The normal player
does not need this collector.

Reject loss, mixed chains, invalid clock order and ambiguous matches.
Require each available game record from PresentMon to correspond to a
different DXGI start within 50 µs. The two subscriptions timestamp the
same operation at slightly different instants. Count game submissions
from DXGI over the **full** session. Only display events can establish
actual display times. Keep missing display observations missing.

Clair Obscur, borderless HDR at 2880 × 1800, 120 Hz, B 320 → 384.
One 23-second run per path in order, before the guide change below.
Game columns include startup. The power and correction columns use
interior power samples with a three-second warmup.

| Path | DXGI calls | PresentMon records | Game FPS | Worst game gap ms | Fresh/s | SoC W |
|---|---:|---:|---:|---:|---:|---:|
| CPU Sync | 675 | 675 | 29.31 | 60.51 | 22.10 | 51.11 |
| Matched Sync | 685 | 387 | 29.70 | 61.47 | 29.04 | 47.92 |

All 1,062 available game events correlated within 3.5 µs. The 10,095 ms
gap on the matched path was a telemetry hole. DXGI captured 298 additional
Present calls. This resolves the observed submission gap without assuming
the screen stayed smooth or retroactively filling older traces. Without
the independent clock, a full-session gap above 250 ms suppresses the game
FPS result. Only complete steady windows qualify for separate scoring.

```powershell
# In a focused game with explicit permission for the collector
& $py -m scripts.sync_duel --production --pid $gamePid --player --compare --dxgi-clock --seconds 23
# Generated source with its own independent clock, no elevation
& $py -m scripts.sync_duel --production --matched --player --trace-source --seconds 21
```

### Full matched ladder

Both local unified bundles passed all 12 fixed native layouts. Support is
limited to the tested X2-90 driver, HDR WGC, pure input graphs, normal
image controls and the other eligibility checks above. The player verifies
the preset ID, pass count and actual dimensions. Same-grid pairs keep a
single original guide. Mixed pairs select the second rectangle below the
first. Studio tiles and custom layouts are excluded.

| Passes | A and B |
|---|---|
| One | 320, 384, 448, 512, 640 |
| Two at the same resolution | 320, 384, 512 |
| Two at different resolutions | 320 → 384, 384 → 512, 384 → 640, 512 → 640 |

**Guide reuse.** On matched Sync the reconstruction shader can read the
original FP16 color guide directly from its own compact capture. The
lease and fence checks keep the correct texture alive. The CPU writes
only the edit grid. This removes a CPU float RGB read, half conversion,
RGBA16F upload and one GPU texture copy per corrected frame. The GPU still
reads the guide during reconstruction. Async retains its separate guide
because it can show a correction from a different frame.

| Final grid | Original upload bytes | New upload bytes |
|---|---:|---:|
| 320 × 192 | 983,040 | 491,520 |
| 384 × 224 | 1,376,256 | 688,128 |
| 448 × 256 | 1,835,008 | 917,504 |
| 512 × 288 | 2,359,296 | 1,179,648 |
| 640 × 360 | 3,686,400 | 1,843,200 |

These are checked payload sizes, not measurements of DRAM transactions.
The three DX12 slots also omit the redundant guide textures and the
corresponding upload space. Four unneeded host scratch arrays are no
longer sized on this path. For 320 → 384 those arrays alone used 3 MiB.
Pixel audits allocate their comparison arrays separately.

**Replay.** Six generated 2880 × 1800 HDR frames per layout, 144 total,
with independent CPU inference and temporal feedback disabled. Every
one of 72,364,032 RGB proxy channels matched. Worst per-frame final
RGB RMS was 0.000301, worst absolute error 0.002930 in scRGB. The
replay rejects any input change, RMS above 0.0005 or maximum above
0.01. These thresholds apply to this generated fixture. They do not
establish perceptual parity across games or validate all temporal states.

**Production checks.** Generated 60 Hz HDR source, 2880 × 1800, 120 Hz
display. Four 14-second runs per preset in CPU, matched, matched, CPU order,
using means of two interior power windows per route. J/fresh is the mean
of the run ratios and includes the entire SoC.

| Preset | Path | Fresh/s | SoC W | J/fresh | Median pickup to Present ms |
|---|---|---:|---:|---:|---:|
| A 448 | CPU | 20.33 | 25.45 | 1.252 | 48.58 |
| A 448 | Matched | 23.37 | 21.13 | 0.904 | 42.14 |
| B 384 → 512 | CPU | 27.72 | 25.85 | 0.933 | 35.50 |
| B 384 → 512 | Matched | 31.01 | 22.55 | 0.727 | 31.95 |

An injected A 448 NPU failure produced 32 pass-through frames, one
rebuild and 35 fresh matched submissions in the final 1.5 seconds.
Enhancement submissions paused for 2.82 seconds during recovery.
B 384 → 512 recovered from a graphics slot fault with 86 CPU fallback
frames, one retry and 46 fresh matched submissions in the final 1.5
seconds. Both fixtures returned from 1920 × 1200 to 2880 × 1800.

The comparison includes both the renderer switch and guide reuse.
It should not be used to assign all of the speed or power gain to the
memory change. The other newly eligible grids have pixel evidence only.

**Isolated upload comparison.** B 320 → 384 under four DX12 graphics
groups at 29 batches/s. Fourteen seconds per arm, uploaded → resident →
resident → uploaded, then the reverse. Average of four runs per route.

| Guide | CPU packing µs | Fresh/s | SoC W | J/fresh | Timed display age p95 ms |
|---|---:|---:|---:|---:|---:|
| Uploaded | 38.1 | 45.78 | 41.44 | 0.905 | 50.66 |
| Resident | 19.9 | 45.70 | 40.16 | 0.879 | 54.02 |

Packing is the median measured matched composition stage. Direct
residency reduced energy per correction by about 2.9% at nearly unchanged
throughput. The average of the per-run display-age p95s increased by
3.36 ms on timed subsets (1,379/1,475 uploaded and 1,374/1,473 resident).
Keep watching the tail under load. The resident route avoids 688,128
bytes of redundant payload per corrected frame on this pair.

```powershell
# Source lab binary for pixel replay and the isolated comparison
& $py -m scripts.async_vulkan
& $py -m scripts.sync_duel --audit-ladder
& $py -m scripts.sync_duel --guide-compare --graphics 4 --rate 29 --seconds 14
& $py -m scripts.sync_duel --guide-compare --resident-first --graphics 4 --rate 29 --seconds 14
# Regular player
& $py -m scripts.sync_duel --production --player --compare --family a --preset 1x_448 --seconds 14
& $py -m scripts.sync_duel --production --player --compare --family b --preset 2x_384_512 --seconds 14
```

### Matched Sync under GPU load

The resident-guide runs above showed a tail that was easy to misread.
Rechecking the slowest 5% of timed displays in the four resident runs,
using a fixed three-second warmup and two-second cooldown, gave these
mean contributions on the **same** frames.

| Segment | ms |
|---|---:|
| WGC timestamp to CPU pickup | 9.69 |
| Pickup to usable input | 5.91 |
| Usable input to Present | 16.88 |
| Present to reported display | 25.28 |

Hexagon took 15.55 ms inside the third segment, against 15.45 ms across
all timed frames. The timing tool now reports this decomposition for its
power window. It retains signed WGC offsets, since Windows can timestamp
a capture ahead of CPU pickup. It never adds percentiles of different
populations or interpolates missing displays.

**Direct shared input.** The DX12 compute shader already has both grids.
It writes FP16 values directly to a mapped write-back buffer and keeps
only the final guide as a GPU texture. The CPU waits for the same proxy
fence before unpacking. The draw samples that same capture and guide
under the same lease. For B 320 → 384 this removes a 384 × 416 × 8 =
1,277,952 byte GPU texture-to-buffer copy per input and shrinks each
guide texture by 589,824 logical bytes. The mapped buffer still receives
the two rectangles. The correction upload stays at 688,128 bytes.
These are payloads and texture dimensions, not physical DRAM counters.

**Matched draw.** A dedicated shader variant uses the existing CPU grid
fit and skips the split view, motion lookup, age attenuation and
stale-guide comparisons that cannot apply on this route. It preserves
the four bilateral taps, HDR relighting, HUD protection and uncorrected
pass-through. The shared guide starts at row zero. The ordinary stacked
guide still starts below the first grid for mixed pairs.

B 320 → 384, generated HDR at 2880 × 1800 on a 120 Hz display, four
graphics groups at 29 batches/s. Two 14-second runs per variant in the
order below and then the reverse. Each percentile is the mean of two
within-run percentiles over timed displays, with missing events excluded
from display timing. Fresh/s counts new neural submissions.

| Input and draw | Input wait p95 ms | Display age p95 / p99 ms | Fresh/s | SoC W | J/fresh | Timed |
|---|---:|---:|---:|---:|---:|---:|
| Resident control | 8.36 | 54.49 / 58.98 | 45.65 | 39.45 | 0.864 | 696/736 |
| Matched draw only | 8.33 | 50.65 / 58.99 | 46.45 | 39.69 | 0.854 | 717/748 |
| Shared input and matched draw | 2.75 | 42.38 / 50.66 | 51.32 | 40.46 | 0.788 | 824/828 |
| Shared input only | 2.71 | 47.32 / 50.66 | 50.38 | 41.09 | 0.816 | 796/812 |

The combined path reduced energy per correction but used about 1 W more
while processing 12.4% more fresh frames. Median display age stayed
near 33.3 ms. The p95 gap between adjacent timed presentations stayed
near 34 ms. Lower age does not guarantee even pacing.

A second forward/reverse sweep kept both GPU changes. Eight workers
and preset polling delivered 51.58 fresh/s at 40.41 W and 42.35 ms p95.
Four workers delivered 50.50 at 40.77 W and 42.35 ms. With eight workers,
250 µs polling delivered 50.93 at 39.43 W and 46.15 ms. Zero polling
delivered 49.92 at 39.04 W and 49.43 ms. These fixed-route results favor eight workers. The player-specific
polling test below revisits the tradeoff after adding the selector.

**Clair Obscur.** Matched B 320 → 384, 2880 × 1800 borderless HDR,
120 Hz. Four focused 18-second sessions, resident → combined → combined →
resident. The first nine and final two seconds were outside the power
window. PresentMon missed game events near startup in all four sessions.
All steady scoring windows passed the game cadence checks. The overlay
had timed observations for every scored submission. An earlier control
with a partial game interval and a focus-interrupted candidate are
excluded from this balanced set.

| Transfer | Pickup to Present p95 ms | Display age p95 ms | Fresh/s | SoC W | J/fresh | Timed |
|---|---:|---:|---:|---:|---:|---:|
| Resident control | 20.80 | 79.35 | 29.93 | 47.24 | 1.579 | 362/362 |
| Forced shared and matched draw | 19.83 | 79.35 | 29.40 | 47.76 | 1.626 | 356/356 |

The first two p95 ages were about 75 ms, the last two about 83 ms.
The slowest 5% of each run spent 69–80 ms on average **after** the
Present call began. The independent game clock was not enabled in this
comparison. No full-session game FPS or causal claim about the driver
follows from the overlay timestamps. With a generated 30 FPS source
and the same four load groups, forced shared input reduced p95 from
41.68 to 33.38 ms but raised average power from 36.62 to 37.07 W
at effectively unchanged throughput.

**Player policy.** Only B 320 → 384 on the existing qualified HDR
window path tries the adaptive renderer. The player starts with a
compact copy. In each group of 32 pickups it requires at least 40
pickups/s and eight input waits of 4 ms or longer before sharing.
Exit on an average interval of 28 ms or longer, an interruption over
150 ms or invalid timing. After 16 shared windows sample the copy path
again, since its wait is invisible while bypassed. Allocation or shader
initialization failure retries the original resident renderer.

The adaptive renderer reuses the same mapped buffer, descriptors,
command stream and proxy fence for both methods. It keeps the full
stacked texture allocation to avoid a resize on a policy change. During
a shared frame it writes only the final guide into that texture and
skips the unused first-grid padding in the mapped buffer. The fixed
shared lab variant can also shrink the allocation. A generated replay
alternated transfer modes every frame, with three audited frames per
mode. All 2,654,208 proxy channels matched the CPU, with worst final
scRGB RMS 0.0002911 and peak absolute error 0.002930.

**Regular player.** Two 16-second generated trials per route under
the same four-group load, alternating order. The resident control used
the original lab draw. The candidate used automatic renderer eligibility
and the normal player binary. Direct shared input was active on 1,474 of
1,602 submissions across the two player sessions, including warmup. The
automatic 30 FPS check used it on zero of 475 submissions. The selector
was added after the fixed-route game comparison, so this is synthetic
evidence for the policy.

| Route | Ready p95 ms | Display age p95 / p99 ms | Fresh/s | SoC W | J/fresh | Timed |
|---|---:|---:|---:|---:|---:|---:|
| Resident | 8.21 | 50.65 / 58.99 | 46.06 | 39.72 | 0.862 | 885/928 |
| Adaptive | 3.05 | 42.39 / 50.69 | 50.83 | 40.48 | 0.796 | 1,011/1,025 |

At the original polling interval, the SoC used 0.76 W more
on average while doing 10.4% more fresh work. Energy per correction
fell by 7.6%. Neither route changed the median age by a refresh or the
p95 presentation interval appreciably. A forced graphics slot stall
during resize produced 120 CPU fallback frames, one retry and 69 fresh
matched frames in the final 1.5 seconds. The longest gap including
the test window's deliberate minimize was 1.02 seconds.

The adaptive buffer follows the
[DX12 buffer state rules](https://learn.microsoft.com/en-us/windows/win32/direct3d12/using-resource-barriers-to-synchronize-resource-states-in-direct3d-12#implicit-state-transitions).
After the first timing sweep, the copy branch gained an explicit UAV
to copy-destination barrier because the buffer remains bound during
dispatch even when the shader writes only the texture.

**Polling follow-up.** A six-run screening sweep of resident, adaptive
500 µs and adaptive 250 µs, then the reverse, yielded 50.65, 46.22 and
42.37 ms p95 respectively, at 39.79, 39.79 and 39.05 W. The barrier
change landed between the first 500 µs trial and the two 250 µs trials.
Treat this sweep as exploratory. The integrated build requests 250 µs
only for automatic shared-input inference. The next ordinary inference
restores the preset vote. Explicit polling overrides stay in control.

**Final integrated build.** Same generated four-group load, 16 seconds per
arm, resident → player → player → resident. Both executables include the
explicit copy handoff. Values are means of the two per-route measurements.

| Route | Ready p95 ms | Display age p95 / p99 ms | Fresh/s | SoC W | J/fresh | Timed |
|---|---:|---:|---:|---:|---:|---:|
| Resident | 8.26 | 50.66 / 58.98 | 45.90 | 40.58 | 0.884 | 882/926 |
| Adaptive with shared polling | 3.02 | 47.32 / 50.68 | 50.16 | 39.42 | 0.786 | 999/1,010 |

The player p95s were 50.61 and 44.03 ms, so the improvement was uneven.
The p95 display gap was about 34 ms in both arms. Over the complete runs
the player bypassed 1,462 of 1,590 compact copies and retained the single
grid upload on every draw. At 30 FPS it bypassed zero of 476 copies.
The alternating replay passed again with worst scRGB RMS 0.000272 and
maximum 0.002930. Replaying control pickup and ready timestamps through
the compiled selector yielded zero shared decisions on 1,701 game frames
including the preliminary control. That decision replay does not measure
the integrated player's performance in the game.

```powershell
# Rebuild the lab binary before isolated trials
& $py -m scripts.async_vulkan
& $py -m scripts.sync_duel --shared-compare --graphics 4 --rate 29 --seconds 14
& $py -m scripts.sync_duel --matched --compute --resident --buffers 3 --sync-draw --sync-shared --sync-cycle --verify
# Regular player, then a slow-source check with --source-interval 4
& $py -m scripts.sync_duel --production --player --matched --graphics 4 --rate 29 --seconds 16
# Focused game, no additional tracing privilege
& $py -m scripts.sync_duel --pid $gamePid --shared-compare --game-warmup 9 --seconds 18
```

### Matched Sync after Present

The timed player can now sample the existing proxy and final draw command
lists and join their calibrated GPU timestamps to individual Windows
display events. `--sync-clock` uses the actual API bracket for each source,
even if query results retire out of order. No extra probe command list or
CPU fence wait is needed. The regular player leaves these queries off.
Use `gpu.paired`, `coverage` and the flagged count alongside percentiles.
The age tail and the call-to-display tail select different populations.
The first GPU marker includes dispatch and any time before the marker
executes. The draw span can include preemption. The last GPU marker precedes
Windows render completion. Neither clock measures physical pixel response.

`--submit-order` repeats timed automatic player runs in the requested order.
All use the same B 320 → 384, direct capture, three WGC buffers and automatic
shared input selection by default. The overrides expire with each test.

| Trial | Change from normal |
|---|---|
| normal | Two presentation slots, wait before capture, interval one |
| one | Limit queued presentations to one |
| late | One slot, wait after inference before the matched draw |
| isolate | Separate capture and draw queues at normal priority |
| priority | Separate high priority draw queue, regular capture priority |
| flip | Interval zero |
| linear | Read the slot's FP16 correction directly through a typed buffer view |

**Transfer check.** Linear reads retain the per-slot retirement fence, packed
half precision values and identical four weighted taps. At 384 × 224 the CPU
still writes 688,128 bytes per correction. The typed view skips a GPU copy of
that payload and removes the per-slot edit texture. These are logical bytes,
not a measured DRAM bandwidth claim. Six generated HDR checks alternating
shared and ordinary inputs had zero proxy changes, worst scRGB RMS 0.000284
(rounded up) and maximum absolute error 0.002930 versus CPU Sync.

**Generated, 2880 × 1800 HDR, 120 Hz.** All 2,080 submissions at a 30 FPS
source stayed resident. On the faster four-group load (29 batches/s,
roughly 58 source FPS), 6,900 of 7,604 used shared input. Every run's
shared count matched replay of the compiled policy on its own pickup and
ready timestamps. Zero shared fallbacks or full-size local copies.
The first 30 FPS run averaged 15.35 ms before the draw started versus
0.80 ms between draw markers in the slowest 5% by call-to-display time.

Under the faster load, control → late → isolate → flip → late → control
gave 25.52 versus 24.86 ms mean per-run call-to-display p95 for control
and late. Windows flagged 17/808 versus 19/809. Interval zero reached
18.85 ms but flagged 52/404, with only 43.78 confirmed displays/s.
A separate priority → linear → normal → linear → priority sweep gave
25.12, 25.01 and 25.10 ms for priority, linear and normal respectively.
The 14-second trials do not establish a throughput or power win.

**Clair Obscur, 2880 × 1800 borderless HDR at 120 Hz.** Each arm ran
17 seconds with seven seconds of warmup and aligned power samples ending
at least two seconds before shutdown. Run order was normal, late, priority,
linear and the reverse. Means of per-run percentiles, in ms. The return
stamp includes the small amount of admission bookkeeping just after Present.
Windows timed 1,574/1,574 steady submissions, each paired with a draw.

| Trial | Return to display p95 | Age p95 / p99 | Display gap p95 | Fresh/s | SoC W | J/fresh |
|---|---:|---:|---:|---:|---:|---:|
| Normal | 57.49 | 71.24 / 100.35 | 75.39 | 27.35 | 45.99 | 1.682 |
| Late | 66.15 | 104.18 / 154.18 | 79.34 | 26.54 | 45.07 | 1.699 |
| Priority | 55.86 | 71.02 / 100.19 | 75.36 | 27.78 | 46.98 | 1.691 |
| Linear | 58.57 | 75.36 / 92.04 | 71.20 | 29.84 | 46.87 | 1.571 |

Across control runs the slowest 5% by time from Present call to display
averaged 61.79 ms from submission to the first draw marker, 0.51 ms
between markers and 5.73 ms after the last marker. A separate higher
priority queue cut the p95 submit-to-first-marker interval from 51.62 to
46.61 ms, but added about 1 W and barely changed display age. The gap
before execution includes dependencies and other scheduled work. This
measurement alone cannot assign all of it to a particular process.

**Query-free confirmation.** Normal → one → linear and the reverse, 16 s
per trial with 6 s warmup. Windows timed all 1,075 steady submissions.

| Trial | Return to display p95 | Age p95 / p99 | Fresh/s | SoC W | J/fresh |
|---|---:|---:|---:|---:|---:|
| Normal | 57.85 | 75.36 / 92.04 | 27.01 | 46.28 | 1.715 |
| One | 56.36 | 100.03 / 112.52 | 22.81 | 46.48 | 2.038 |
| Linear | 57.99 | 71.20 / 117.03 | 26.35 | 45.87 | 1.741 |

**Decision.** Keep normal admission, queue priority and texture reads.
One slot moved waiting upstream. Direct reads saved a copy but failed to
repeat the throughput advantage and had worse p99 age. The source rate
varied, especially in the first linear trials. These short runs compare
schedules in a moving scene, not identical frames. PresentMon's separate
game stream had gaps outside the scored intervals in all 14 runs. Use
only its checked steady intervals for game cadence.

The integrated player used the specialized resident draw on all 6,213
game frames, with zero full-resolution local copies, shared fallbacks
or shared selections. This agrees with the compiled selector replay on
each run. The game tested the slow-source branch. The generated workload
above exercised switching. Keep both when checking a future change.
The next timing target is the wait before the first draw marker. Compare
a separate queue at ordinary priority against the priority experiment
at matched source rates before attributing the result to priority alone.

```powershell
& $py -m scripts.sync_duel --matched --production --player --sync-clock --graphics 4 --rate 29 --seconds 14 --submit-order normal,late,isolate,flip,late,normal
& $py -m scripts.sync_duel --matched --compute --resident --buffers 3 --sync-draw --sync-shared --sync-cycle --verify --sync-linear
& $py -m scripts.sync_duel --matched --production --player --sync-clock --pid $gamePid --seconds 17 --game-warmup 7 --submit-order normal,late,priority,linear,linear,priority,late,normal
```

### Launch Control

The source player now has a timing-only early-draw experiment. After the
matched proxy fence retires, the worker reserves that frame's upload slot
and submits the final draw **before** calling Hexagon. A separate,
monotonically increasing CPU fence gates the draw queue. The final GPU
retirement fence still owns the WGC lease and slot lifetime. The render
thread packs the result directly into the same 672 KiB FP16 allocation,
orders the writes, signals the edit fence and presents the matching buffer.
The optional linear variant samples that allocation directly and skips the
upload-to-texture copy. Early submission itself needs no new frame, history
or grid copy.

A cancelled draw must not keep the queue blocked or display a previous
correction. On unwind the guard clears the reserved bytes and signals the
wait. The cancelled draw retires without Present. Normal frames pay no
clearing cost. In the injected NPU failure and resize trial one draw was
cancelled, one rebuild succeeded, 23 passthrough frames were recorded and
45 fresh frames reached Present in the last 1.5 seconds. The longest gap
during recovery was 1.41 s. Six generated HDR checks per input layout
(texture and linear, alternating shared and ordinary proxies) had zero
proxy changes, worst RMS 0.000284 rounded up and maximum error 0.002930
against CPU Sync.

Only compare the **eligible-to-start** interval across schedules.
For ordinary submission it starts at ExecuteCommandLists. For an early
draw it starts at CPU publication immediately before Signal. Subtracting
the earlier command submission instead would include the intended wait for
inference. The first GPU timestamp marks progress on the command list.
It includes queue dependencies and dispatch delays. It cannot distinguish
Windows scheduling from driver or GPU delays.

**Clair Obscur, 2880 × 1800 HDR, 120 Hz.** B 320 → 384, 16 s per arm,
6 s warmup. Normal → isolate → ahead-priority → priority → ahead-isolate
and the reverse. Capture and proxy priorities stayed unchanged. Every
isolated trial used a separate graphics queue. The priority trials changed
only that queue from normal to high. The automatic player recorded 4,256
matched frames. The selector stayed resident throughout, as expected at
26–29 FPS. All 1,894 displays in the power windows paired with GPU
timestamps, with zero Windows drop flags.

Means of two per-run measurements. Lead is median time from draw submission
to edit publication. Wait, return-to-display and source age are p95 in ms.

| Schedule | Lead | Wait | Return to display | Age | Fresh/s | SoC W | J/fresh |
|---|---:|---:|---:|---:|---:|---:|---:|
| Normal | 0 | 51.59 | 58.73 | 75.37 | 27.45 | 46.56 | 1.698 |
| Isolate | 0 | 48.18 | 56.52 | 71.21 | 27.36 | 47.61 | 1.742 |
| Priority | 0 | 55.87 | 63.40 | 75.35 | 26.28 | 46.54 | 1.772 |
| Ahead, isolated | 16.60 | 61.76 | 69.99 | 87.86 | 25.75 | 46.45 | 1.804 |
| Ahead, priority | 16.49 | 50.50 | 56.09 | 75.37 | 27.41 | 47.60 | 1.738 |

The early high-priority draw beat ordinary high priority by 7.31 ms after
Present but only beat the source player's default schedule by 2.64 ms.
Its source age was unchanged. Queue isolation alone came within 0.43 ms
of its post-Present p95. Game rate shifted between passes. These are short
observations with different frame content. The measured draw itself took
0.53–0.55 ms p95 across the five averages. Getting into the queue earlier
did not reserve a dispatch slot.

**Previous draw check.** `gpu.prior_draw` checks each timed wait over
33⅓ ms against the immediately preceding submission's final draw marker,
including prior submissions that Windows did not display. All 466 long
waits had an adjacent query. In 393 cases (84.3%) the previous draw had
finished at least 1 ms **before** the current draw became eligible. This
rules out the previous draw still executing as the sole explanation for
those waits. It leaves presentation dependencies and competing work open.

**Confirmation without GPU timestamps.** Six further trials, normal →
ahead-linear-priority → ahead-priority and the reverse at the same settings.
Windows timed 1,120 of 1,120 steady presentations. The early trials held a
source rate of 26.0–26.1 FPS. The second normal control reached 29.1 FPS.
Do not infer a precise change in game FPS from these runs.

| Schedule | Return p95 ms | Age p95 / p99 ms | Fresh/s | SoC W | J/fresh |
|---|---:|---:|---:|---:|---:|
| Normal | 58.53 | 71.21 / 100.39 | 27.37 | 47.05 | 1.724 |
| Ahead, priority | 60.80 | 75.39 / 108.71 | 26.02 | 47.11 | 1.810 |
| Ahead, priority, linear | 66.09 | 83.70 / 108.73 | 25.92 | 46.59 | 1.797 |

Direct reads skipped **823** edit texture copies across two full sessions,
about **540 MiB of logical payload**. Both early routes still used one
672 KiB packed CPU write per corrected frame. They did not allocate a
second staging grid. The linear path averaged 0.52 W less than the other
early route. Its individual return p95 values of 59.35 and 72.83 ms show
why the average power saving alone is insufficient.

**Decision.** Keep ordinary matched submission and priority. The
instrumented gain did not repeat. Across 6,762 total frames there were
zero local full-frame copies, zero shared fallbacks and zero shared
selections. PresentMon had gaps in the separate game stream outside the
scored intervals. All 3,014 overlay displays in those intervals were timed.
These are Windows display events, not a measure of panel response.
The next test should compare equal producer rates and the same queue
load, separating GPU eligibility from the wait for the next composited
refresh. Do not infer a reserved scheduling slot from an early submission.

```powershell
# Generated replay and cancellation checks
& $py -m scripts.sync_duel --matched --compute --resident --buffers 3 --sync-draw --sync-shared --sync-cycle --verify --sync-ahead
# Repeat the above with --sync-linear to exercise typed reads
& $py -m scripts.sync_duel --production --player --matched --sync-ahead --recovery npu --seconds 17
# Foreground game, no saved frames
& $py -m scripts.sync_duel --pid $gamePid --production --matched --player --sync-clock --submit-order normal,isolate,ahead-priority,priority,ahead-isolate,ahead-isolate,priority,ahead-priority,isolate,normal --seconds 16 --game-warmup 6
& $py -m scripts.sync_duel --pid $gamePid --production --matched --player --submit-order normal,ahead-linear-priority,ahead-priority,ahead-priority,ahead-linear-priority,normal --seconds 16 --game-warmup 6
```

### Can matched Sync slip into the game's rendering gaps?

**Clair Obscur, Adreno X2-90, driver 32.0.187.1.** Four 25-second
runs used the ordinary and separate normal-priority graphics queues in
ABBA order. The player used B 320 → 384, direct 2880 × 1800 WGC HDR,
a 120 Hz display, a resident guide, packed corrections and the ordinary
two-slot presentation limit. No game images were recorded.

After the edit and presentation slot were ready, the diagnostic player
shuffled four delays per block. The wait used a high-resolution timer.
The cost below starts **before** that timer and ends at the Windows
display event. Starting at Present would hide the cost of the bet.

| Assigned delay | Displays | Median time to submission | Mean remaining | p95 remaining | p95 source age |
|---|---:|---:|---:|---:|---:|
| 0 ms | 494 | 0.17 ms | 24.94 ms | 60.26 ms | 83.69 ms |
| 1 ms | 493 | 1.46 ms | 26.19 ms | 63.01 ms | 83.69 ms |
| 3 ms | 491 | 3.49 ms | 29.07 ms | 67.28 ms | 83.72 ms |
| 6 ms | 495 | 6.51 ms | 32.60 ms | 68.26 ms | 92.02 ms |

Each of the 1,973 scored displays matched one DX12 draw and one
DxgKrnl queue packet bracketing both calibrated GPU markers. The trace
reported zero losses. In all 321 draws waiting over 33.33 ms for their
first marker, queue residence accounted for most of the delay. The
averages were **0.030 ms** from application submission to kernel enqueue,
**49.609 ms** to first dispatch and **0.131 ms** from dispatch to the
first marker. Median draw duration across all frames was **0.517 ms**.

Game DMA intervals covered 98.75–99.04% of the four observation windows
and 99.58% of the slow queue waits. Only 6.27 ms of the average slow
wait overlapped game DMA slices already underway at enqueue. In 313
of 321 cases a DMA slice from a later game packet started and finished
before the pending draw dispatched. In 191 cases the union of slices
from later game packets covered at least 10 ms of queue residence.
Across 64.43 seconds only 372 gaps between recorded game
slices lasted at least 0.5 ms. These are unions across contexts and
engines. They cannot establish exclusive engine occupancy, causal blame
for every stall or a free slot for another process. Windows exposes
[queue priorities](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/ne-d3d12-d3d12_command_queue_priority)
and [preemption capabilities](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/gpu-preemption).
The observed order rules out treating these processes as a single FIFO.

**Prediction check.** Fit the cheapest delay per quarter of the refresh
cycle in runs one and two, then freeze it for the reverse pair. The
chosen waits were 1, 0, 1 and 0 ms by time remaining modulo the refresh
period. Comparing means within each phase and weighting by phase frequency
gave −0.535 ms in training and **+0.064 ms** on the reverse pair.
This estimates the effect on that draw. It does not model the feedback
of a sustained delay on subsequent frames.

There were 490 complete shuffled quartets. The paired mean additional
times for 1, 3 and 6 ms were +1.42, +4.27 and +7.79 ms. Approximate 95%
intervals from 2,000 resamples of one-second clusters within runs were
[−0.71, +3.43], [+2.40, +6.08] and [+5.65, +9.99] ms. For 1 ms on the
ordinary queue alone the estimate was −1.03 ms [−4.02, +2.12].
On the separate queue it was +3.83 ms [+1.03, +6.38].

Across the four mixed-delay sessions the ordinary queue averaged 30.41
fresh corrections/s at 48.20 W and the separate queue 30.78 at 48.64 W.
The one-second power samples cannot resolve individual delay choices.
All 3,042 full-session draws used the specialized resident shader with
zero local full-frame copies, selector mismatches or shared fallbacks.
The separate game PresentMon stream had gaps. These rates describe
HexEn corrections and cannot establish game FPS.

**Continuous check without GPU timestamps or ETW scheduler collection.**
The most promising subset got a separate ABBA game comparison on the
ordinary graphics queue, four 19-second sessions with 6 seconds of warmup.
The `offset` experiment waited 1 ms on every draw without querying the
refresh clock. All 1,211 scored corrections had timed display events.
The table gives equal-weight means of the two runs per schedule, including
means of per-run percentiles.

| Schedule | Fresh displays/s | SoC W | SoC J/display | Pickup to display p50 / p95 | p95 display gap | p95 after Present returns |
|---|---:|---:|---:|---:|---:|---:|
| Immediate | 31.04 | 47.26 | 1.525 | 33.78 / 75.73 ms | 71.20 ms | 57.73 ms |
| Wait 1 ms | 29.03 | 46.58 | 1.607 | 39.68 / 78.31 ms | 79.50 ms | 57.71 ms |

Immediate won both throughput comparisons (32.74 vs 30.45, 29.34 vs
27.61) and both energy-per-display comparisons. The SoC rail includes
the game. The delay reduced average power by 0.68 W while losing 6.5%
of the fresh displays. WGC occasionally stamped frames ahead of CPU
pickup. The independent pickup clock avoids relying on that offset.
The two early game clocks were incomplete and the later two partial.
Treat this as a result for the external overlay only.

All 2,246 confirmation draws kept the original HDR surface on the GPU
and used one 672 KiB edit upload each. No full-frame local copies,
selector mismatches or shared fallbacks occurred. An attempted generated
comparison overlapped game startup and was discarded in full.

**Decision.** Keep ordinary immediate submission at normal priority.
Waiting for a refresh phase or a fixed offset did not reliably buy an
earlier display on this driver and workload. The remaining opportunity is
to change the ordering constraint itself, for example by having a
cooperating renderer schedule the draw before its next batch. Test that
in a generated producer against game cadence and total energy. Keep the
[Clair Obscur ReShade incompatibility](R24_COOPERATION.md) in force.

Reproduction with the game already focused and `$gamePid` set to its
process ID. Only the first command requests elevation, for the bounded
150-second numeric GPU packet collector. Use the directory printed by the
first command as `$trial`. Keep timed instrumentation separate from the
continuous comparison.

```powershell
& $py -m scripts.sync_duel --pid $gamePid --production --matched --player --gpu-clock --sync-clock --submit-order phase,phase-isolate,phase-isolate,phase --seconds 25 --game-warmup 6
& $py -m scripts.sync_packets $trial
& $py -m scripts.sync_duel --pid $gamePid --production --matched --player --submit-order normal,offset,offset,normal --seconds 19 --game-warmup 6
```

### After the r27 local build · direct compute to a presentation surface

**Generated lab only.** This experiment replaces the final graphics submission
in matched Sync without changing the game. It leaves the local Launch Control
package and the normal flip chain alone. The motivation is the large direct
queue delay measured above. The old [compute resolve](R16_LATENCY.md) needed
a 39.55 MiB FP16 scratch texture and a final graphics copy at 2880 × 1800.

On the X2-90, a native D3D11 device on the capture adapter can create a
displayable HDR texture that DX12 imports as a writable UAV. Register three
allocations once with the [Windows presentation manager](https://learn.microsoft.com/en-us/windows/win32/comp_swapchain/comp-swapchain-examples).
Wait for availability before reuse, write the selected buffer from compute,
transition it to COMMON and wait for the writer fence before presenting.
The WGC lease carries its own retirement value back to D3D11On12.
The normal matched source, guide, inference and FP16 output stay intact.
There are still two compute dispatches around the CPU and Hexagon work.
Windows can still perform composition, and the capture interop still owns a
direct queue. No injector, capture hook or dedicated display hardware is assumed.

The reference is the same generated player with the specialized matched
shader, fixed resident guide and ordinary opaque DXGI output. Each trial uses
Preset B 320 → 384 and a nominal 60 FPS HDR source on the 120 Hz display.
There is no separate GPU stress process in the first comparison. Means
are across two runs in reverse order. Timing excludes pixel readback.

| Route | Fresh/s | Display events / scored calls | SoC W | J/fresh | Pickup to display p95 ms |
|---|---:|---:|---:|---:|---:|
| DXGI flip | 45.36 | 611 / 642 | 19.58 | 0.432 | 35.35 |
| Manager, graphics | 42.20 | 598 / 598 | 19.27 | 0.457 | 54.75 |
| Manager, compute | 41.46 | 587 / 587 | 19.08 | 0.460 | 54.01 |
| Manager, compute, direct edit reads | 41.19 | 583 / 583 | 19.41 | 0.471 | 54.75 |

The graphics control also slowed down on this surface. Full-resolution
scratch and copies were zero on the compute path. Direct edit reads
removed one 672 KiB texture copy on each of 1,058 frames. They retained
the packed CPU write and raised energy per correction. Do not assume
a lower logical byte count implies less physical memory traffic.

**Timing contract.** DXGI uses PresentMon events within the player call.
The other paths use [GetDisplayedTime](https://learn.microsoft.com/en-us/windows/win32/api/presentation/nf-presentation-iindependentflipframepresentstatistics-getdisplayedtime)
matched by ID and content tag. Convert 100 ns interrupt time to QPC using
bracketed samples before and after each session. Reject unstable clocks
and multiple outputs. Count the first flip once per ID. Missing flips stay
unobserved even if the manager accepted the request. Windows may report
both composed and independent instances of one ID. The two timing sources
describe different Windows events, so treat cross-API latency differences
as indicative. Neither is a panel measurement.

**Contention.** A background worker can publish one completed surface
while the next capture starts. The owner joins that job before changing
the buffer, so work cannot accumulate. For this route the session's call
bracket measures enqueue on the owner thread. Use pickup-to-display and
confirmed cadence for comparisons. At four chunks of offscreen DX12 load
29 times per second, two runs each gave 45.21 timed displays/s for DXGI,
29.58 for the worker and 29.20 with direct edit reads. Corresponding
SoC joules per observed display were 0.814, 1.179 and 1.189. This
includes the producer and stress load. DXGI had 38 flagged calls in 860,
the worker routes none in 1,069. The worker lowered absolute watts but
spent longer waiting for the next compact input.

The second contention sweep kept the workload fixed and separated the
two compute queues. The producer held 57.77–58.13 FPS across all six runs.
The split retrieved a little throughput, but the next guide still arrived
late. The queues alone do not guarantee concurrent execution.

| Route | Timed displays/s | SoC W | J/timed display | Pickup to input ready p50 ms | Pickup to display p95 ms |
|---|---:|---:|---:|---:|---:|
| DXGI flip | 44.33 | 39.53 | 0.892 | 3.48 | 48.02 |
| Compute, one queue | 29.17 | 36.85 | 1.264 | 17.61 | 80.95 |
| Compute, separate output queue | 30.07 | 37.46 | 1.245 | 17.52 | 80.75 |

Every scored manager call had a timed flip (471 and 484). DXGI had
715 timed events and 29 flags. Energy here divides the total SoC power
by the rate of timed frames, including the penalty for unconfirmed frames.
The CPU-to-Hexagon graph and the viewport were the same. Keep these
figures separate from the uncapped player's fresh submit rate.

**Equal-rate check.** With a nominal 30 FPS source and no stress process,
all 1,421 scored presentations had display timestamps. The ordinary DXGI
route averaged 30.06 displays/s at 18.82 W (0.626 J/display). The worker
delivered 29.97 at 20.22 W (0.675 J/display), and direct edit reads delivered
30.01 at 20.29 W (0.676 J/display). The 95th percentile display gap was
41.7 ms for all three. The lower power measured under contention did not
translate into better efficiency here.

**Decision.** Keep the regular DXGI output and tiled correction texture.
Across 26 generated timing runs, 7,165 of 12,941 full-session frames used
direct compute output. None of the 26 runs reported a local full-frame
copy. The new approach removes a separate graphics submission, but
does not eliminate contention. The 672 KiB direct-read experiment removes
a smaller transfer without improving the present results. No real game
was tested in this phase and no release default changed.

The generated fidelity gate passed 54 checks, six per run across nine
runs. Every compact input matched exactly. Maximum end-to-end RMS
was 0.000286 rounded up, peak absolute error 0.002930 rounded up,
within the existing 0.0005 and 0.01 limits. These are comparisons
against the same-frame reference. The FP16 final image is not bit exact.

For reproduction use the [composition lab SDK setup](R13_DISPLAY_LAB.md)
and the Vulkan development headers needed to build the existing Sync audit.
The optional executable stays in `results/sync-surface`. Use only the generated
window. The harness rejects game PIDs, player defaults and release binaries.

```powershell
& $py -m scripts.sync_duel --build-surface
& $py -m scripts.sync_duel --surface-order compute,linear,draw,flip --verify --seconds 17
& $py -m scripts.sync_duel --surface-order pump,pump-linear --verify --seconds 17
& $py -m scripts.sync_duel --surface-order pump-split,pump,flip --verify --seconds 16
& $py -m scripts.sync_duel --surface-order compute,flip,draw,linear,linear,draw,flip,compute --seconds 13
& $py -m scripts.sync_duel --surface-order flip,pump,pump-linear,pump-linear,pump,flip --graphics 4 --rate 29 --seconds 15
& $py -m scripts.sync_duel --surface-order pump,flip,pump-split,pump-split,flip,pump --graphics 4 --rate 29 --seconds 14
& $py -m scripts.sync_duel --surface-order flip,pump,pump-linear,pump-linear,pump,flip --source-interval 4 --seconds 14
```

## Launch Control · DXGI contention and real-frame spacing

DXGI remains the player path. The optional composition manager, high compute
priority and delayed fence join live in the generated lab. The player still
has its original Auto eligibility and power limits. Matched Sync displays a
correction with its own input. The fill experiments below use Async Overlap.

### One trace, multiple decisions

Use the short screen to **reject** an unproductive change. A short winner
still needs an independent longer comparison in both orders. Reuse each run's
timestamps to check the source rate, gaps between real frames, combined gaps,
correction age, verified display coverage and power over the same interval.
Keep pixel audits separate because their reference draws cost GPU time.
Count a useful image as a real display or a fill with both neighboring gaps
within the existing midpoint tolerance. The mirrored report sums these counts
and divides by total rail energy. It keeps the two cadence bands separate and
omits the pooled Framewarp score if either display stream fails qualification.
Retain per-run tail percentiles and the raw timestamps for analysis.

### Generated screens on X2 at 2880 × 1800 HDR and 120 Hz

* **Compact input priority.** With four groups of competing draws at 29 batches/s,
  raising only the compute queue priority changed Matched Sync DXGI from
  44.25 to 43.41 confirmed displays/s and 38.11 to 40.42 W. The separate
  compute-output path moved from 29.80 to 29.96 at 37.17 to 39.28 W.
  DXGI had 14 and 17 flagged events respectively. Only timed events count
  toward the rates. This screen provides no reason to raise priority.
* **Joining at the draw.** The matched path avoided 549 explicit GPU waits
  after CPU confirmation. Confirmed output changed from 44.08 to 42.82/s
  and pickup-to-display p95 from 47.55 to 48.22 ms. Under Async Framewarp
  all 336 deferred joins still needed a wait. No cancelled lease was observed
  in those two instrumented arms. Keep the ordinary join in the player.
* **Image checks.** Six reference comparisons each for high-priority DXGI,
  high-priority split output and late-join DXGI gave zero compact input
  differences, maximum end-to-end RMS below 0.000284 and peak error below
  0.002930. The timing trials run without reference copies.
* **Clock offsets.** The loaded 30 FPS two-layer fixture often split four
  refreshes into 1 + 3 or 3 + 1. A single interruptible wake 1.25 ms before
  the projected refresh produced 6 centered fills among 70 displays of
  predictions. Waking 0.25 ms after it produced 0 among 91. Control had 4
  among 89. All three traces had complete Mode 8 coverage. Reject both.
* **Two-refresh real frames.** On a steady four-tick cadence only, try
  [DXGI flip interval 2](https://learn.microsoft.com/en-us/windows/win32/api/dxgi1_2/nf-dxgi1_2-idxgiswapchain1-present1)
  for the real frame. Optional work keeps interval 1 and still needs a
  confirmed real frame. Skip protection on pending work, cadence changes,
  penalties or rest. The first screen moved from 4 centered fills to 34,
  with gross SoC power rising from 34.70 to 36.06 W. Extending the real
  frame can prevent early replacement. It cannot make a late fill arrive
  sooner.

### Longer comparison · DXGI interval 2 for the real frame

Four 32-second trials ran in control, protection, protection, control order.
After warmup, cooldown and rail alignment the scored windows totaled 46.47 s
for Recover and 46.50 s for protection. All 3,981 scored displays had
unflagged Mode 8 timestamps, and the competing producer held 29 batches/s.
The system ended each run warm. This is a sustained comparison for this
workload, without a thermal soak or game validation.

| Metric | Recover | Protect real |
| --- | ---: | ---: |
| Timed fresh corrections/s | 29.93 | 29.93 |
| Centered fills / real intervals | 14 / 1,392 | 255 / 1,393 |
| Total fills | 527 | 665 |
| Useful displays/s | 30.30 | 35.48 |
| Useful displays/J | 0.872 | 0.985 |
| SoC W | 34.74 | 36.01 |
| Real gap p95, ms | 41.66–41.67 | 41.67 |
| Combined gap p99, ms | 41.67–41.70 | 34.04–35.36 |
| Fresh display age p95, ms | 56.54–56.58 | 56.59–56.64 |

The gain held in both orders. Efficiency improved 13% by the centered-fill
measure while energy per fresh correction increased from 1.161 to 1.203 J.
Only 18.3% of the intervals had a centered fill. Keep this branch experimental.
The next check should isolate late GPU completions from early replacements
and compare against player Auto in a real, power-eligible 30 FPS game.

The 60 FPS HDR resize check completed 795 Overlap frames, with zero local
full-frame copies and zero protected real presents. The normal single-refresh
route stayed active at that cadence.

### Reproduction

The two Async modes below use the same lab build and 250 µs polling.
The reference is the Recover schedule. This does not compare against a
different release binary. For screening append `--once` and use 13 seconds.
Use `lab-high`, `lab-join`, `lab-lead` or `lab-edge` in place of `lab-hold`
to isolate the other changes. The Sync harness uses a separate clock per
presentation API. Never pool the two.

```powershell
& $py -m scripts.sync_duel --build-surface
& $py -m scripts.sync_duel --surface-order flip-fast,pump-fast,flip-join --verify --seconds 16
& $py -m scripts.sync_duel --surface-order flip,flip-fast,pump-fast,pump-split --graphics 4 --rate 29 --seconds 12
& $py -m scripts.sync_duel --surface-order flip-join,flip --graphics 4 --rate 29 --seconds 12
& $py -m scripts.async_duel --modes dx12-slip-camera-lab-eco dx12-slip-camera-lab-hold-eco --warmup-seconds 4 --load 19 --source-interval 4 --seconds 32 --groups 4 --rate 29
& $py -m scripts.async_duel_report results/async-vulkan/RUN
& $py -m scripts.async_duel --modes dx12-slip-camera-lab-hold-eco --load 20 --source-interval 2 --seconds 15 --resize --once
```

## Framewarp · protect the real frame, then race the fence

The goal is one real display and one useful prediction every four refreshes
at 120 Hz. Previously Auto waited for the real image to be confirmed before
starting the optional draw. In the congested case the GPU often finished
one refresh too late. Waking earlier alone also let predictions crowd out
the real image.

* Under load with stable 30 FPS input, request two refreshes on the real DXGI flip.
  The next optional flip still requests one. Require recent advancing IDs,
  steady source spacing and a healthy draw queue. Skip the optional path
  when protection is unavailable.
* Wait for real draw retirement and a vacant slot. While confirmation
  is pending, an immediately preceding real or fill ID can authorize GPU
  preparation. The prediction uses the existing grid and render target.
  There is no extra history copy, queue or polling loop.
* Project the first post-fence refresh from the DXGI clock. Check the
  current real ID, scanout time and fill fence. Leave 1 ms of the first
  refresh for admission. New capture, loss of eligibility or a power
  veto cancels the optional present. The next real draw overwrites a
  discarded buffer on the same queue.
* Auto checks power again before presenting and applies the 45 W trip
  even immediately after a cool rearm. Experimental minimum-on behavior
  remains separate. The two distinct cool samples are still required.

The deadline bounds **submission**. Windows can still schedule a display
later. Score the first gap separately from the next real gap. At 30 FPS,
both must be within half a refresh of 16.67 ms to earn a centered fill.
An on-time prediction followed by an irregular real display earns no
credit. Useful displays per joule counts real images plus centered fills
using whole-SoC energy in the same time window.

Auto selects the fenced schedule at 30 W whole-SoC power and returns to
ordinary timing below 26 W. This hysteresis separates the tested light and
loaded bands and keeps adjacent readings from switching schedules every
poll. Power is a coarse workload indicator. Actual admission still depends
on DXGI and GPU completion. The original display, driver and cadence
checks remain in force. The forced timing option is confined to the lab.

### Test design

`--continuous` keeps the same generated HDR source alive while players
change. This removes desktop exposure from tearing down the source between
trials. Each arm retains its own clocks, warmup and power window.
`--focus-probe` optionally makes that generated window focusable.
Neither option operates on a game. A reported flash between tests and a
later smooth run are observations. Neither by itself identifies a cause of in-game flicker.

An earlier 32-second loaded trial with no admission margin still showed a
late prediction in one order. In the other order 57 combined presentations
were flagged. A later focusable pass also had 63 flagged presentations.
Several occurred during real-only intervals. Those traces cannot certify
pacing. They are excluded from comparisons. The next gate uses the normal
Async player with the stricter power check. The player initially tried fenced timing at all
loads. The light result below motivated a narrower policy.

### Generated qualification

On the X2-90 at 2880 × 1800 HDR, with a 30 FPS source and four competing
graphics groups at 29 batches/s, the 18-second forward and reverse runs
used the same Async player binary for plain Overlap and Auto. Both player
routes had complete Mode 8 display coverage in the scored power windows.
The separate Recover Eco comparison had three flagged events in its first
order, so it has no paired score here.

| Metric | Overlap | Fenced Auto |
|---|---:|---:|
| Useful displays/s | 29.99 | 41.23 |
| SoC power, W | 34.51 | 34.92 |
| Useful displays/J | 0.869 | 1.181 |
| Real gap p95, ms, forward / reverse | 41.64 / 41.67 | 41.66 / 41.65 |
| Real gap p99, ms | 41.71 / 41.73 | 41.73 / 41.76 |
| Combined gap p99, ms | 41.71 / 41.73 | 35.05 / 35.62 |
| Fresh display age p95, ms | 56.59 / 56.39 | 56.74 / 56.62 |

Of 665 scored real-frame intervals, 249 contained a centered fill, two
were early, zero were late, and 43 had an uneven successor. The other
371 had no fill. Across the two *whole* sessions, the GPU prepared 481
draws and the player sent 403 to DXGI. The difference includes deliberate
cancellations. Do not count these submissions as extra displayed frames.

The lighter comparison was mixed. In the clean reverse order, fenced Auto
centered 215/242 intervals at 17.11 W and previous Auto centered 243/243 at
17.64 W. The forward candidate had 56 flagged events. There is no paired
efficiency claim for the lighter case. At native 119.84 FPS the player
requested zero protected presents and zero fills. The separate 60 FPS
resize test switched from 2880 × 1800 to 1920 × 1200 and back, with
819 Overlap frames, no protected presents, no fills and no local capture
copies. The resize trial checks recovery only.

The subsequent fixed-fence 32-second comparison against Recover Eco had 41
flagged events in the first candidate run. The reverse run scored 260/697
centered and zero late, versus 6/667 centered and 199 late on Recover Eco.
No combined score is assigned to that candidate pair.

### Load-aware player

The final policy ran two 28-second loaded sessions. Both had complete
Mode 8 coverage in their scored windows. **491 of 1,273 intervals** were
centered, six fills came early, three came late, and 87 had an uneven
following real display. The remaining 686 intervals contained no fill.
That is **41.57 useful displays/s at 35.26 W** or **1.179 useful displays/J**.
The real gap p99 was 41.71 / 41.76 ms. Combined p99 was 35.03 / 34.85 ms.
Fresh display age p95 was 56.63 ms in both runs. Recover Eco had 66 flagged
events in its first arm. Its second arm scored five centered, 90 early and
181 late over 637 intervals. No mirrored gain is assigned against that
incomplete control.

All three late fills entered Present within 1.3 ms of the real display.
They spent more than 23 ms between Present return and display. Rejecting
real display ages above 12.5 ms would have discarded nearly half the good
midpoints and still admitted one late fill. The scheduler keeps the GPU
fence and avoids that additional veto. In the light test at 18.31 W,
ordinary timing handled all fills, with 232 centered, ten empty and zero
off-center intervals. The scoped Auto profile stays limited to 30 FPS on
120 Hz. These are generated tests and cannot certify flicker-free gameplay.

The 17-second direct player comparison with the previous Auto schedule
lost 31 events to flags on the first candidate arm. The clean reverse
order gave 120 versus six centered intervals out of 302 at 36.15 versus
36.16 W. Late fills fell from 83 to zero in that arm, but the combined
gap p99 rose from 33.98 to 41.67 ms. Real gap p99 was 41.70 versus
41.67 ms. A correctly placed subset is not a guarantee of smoother tails.

A final same-binary test reversed the first schedule. The fenced arms
scored 189/484 and 198/484 centered intervals with zero late, six early
and 67 uneven successors in total. The clean baseline arm had seven
centered and 128 late. The other baseline arm had 78 flagged events.
In multiple continuous comparisons the flagged arm was second in run
order, including when the control ran second. The cause is unresolved.
Keep the profile narrow. Before widening it, cross-check real and optional
DXGI IDs against display events through the mode switches, including a
power-eligible moving game. Do not relax the complete-trace rule.

### Reproduce

Use `dx12-framewarp-lab-base` and `dx12-framewarp-lab-fence` to isolate
scheduling inside the same lab binary. `dx12-framewarp` exercises the
regular player policy. Use a fresh report directory for each comparison.

```powershell
& $py -m scripts.async_vulkan
& $py -m scripts.sync_duel --build-surface
& $py -m scripts.async_duel --continuous --warmup-seconds 4 --modes dx12 dx12-slip-camera-lab-eco dx12-framewarp --load 19 --source-interval 4 --groups 4 --rate 29 --seconds 18
& $py -m scripts.async_duel --continuous --warmup-seconds 4 --modes dx12-slip-camera-lab-eco dx12-framewarp --load 19 --source-interval 4 --groups 4 --rate 29 --seconds 32
& $py -m scripts.async_duel --continuous --warmup-seconds 4 --modes dx12-framewarp-lab-base dx12-framewarp --load 19 --source-interval 4 --seconds 15
& $py -m scripts.async_duel --warmup-seconds 4 --modes dx12-framewarp --load 19 --source-interval 1 --seconds 13 --once
& $py -m scripts.async_duel --modes dx12-framewarp --load 20 --source-interval 2 --seconds 15 --resize --once
& $py -m scripts.async_duel --continuous --warmup-seconds 4 --modes dx12-framewarp dx12-slip-camera-lab-eco --load 19 --source-interval 4 --groups 4 --rate 29 --seconds 28
& $py -m scripts.async_duel --continuous --warmup-seconds 4 --modes dx12-framewarp-lab-base dx12-framewarp --load 19 --source-interval 4 --groups 4 --rate 29 --seconds 17
& $py -m scripts.async_duel --continuous --warmup-seconds 4 --modes dx12-framewarp-lab-fence dx12-framewarp-lab-base --load 19 --source-interval 4 --groups 4 --rate 29 --seconds 23
& $py -m scripts.async_duel_report results/async-vulkan/RUN
```

## Launch Control · DXGI display audit and transfer costs

### Why the drop counter and the picture can disagree

Use `scripts.async_duel --display-audit` with timed DX12 Overlap. The
audit keeps the player schedule and collects real and optional Present
brackets, chain epochs and IDs. A separate thread samples DXGI statistics
every 3 ms. Composition chains without media statistics fall back to
`GetFrameStatistics`. No pixel data leaves the player. The observer is
off during ordinary play.

Join PresentMon events to exact call brackets and compare the submitted
IDs with observed display refresh counts. A polled timestamp does not
establish scanout time. Count refresh spacing only on a complete,
single-epoch sequence with one event per call, strictly increasing IDs and
refreshes, no missing IDs and no recorded overlay hides. A 2+2 pair on
120 Hz spans two refreshes on each side of the prediction. Keep the
original Mode 8 pacing score separate. The audit never fabricates missing
timestamps or upgrades a flagged primary result.

In the 50-second generated run, DXGI confirmed all 2,172 presentations in
the aligned rail window. After switching from plain Overlap to Auto in a
continuous test, PresentMon flagged 115 of 1,067 presentations in Auto.
DXGI confirmed those 65 real and 50 predicted IDs, with a distinct refresh
for every ID. Two additional comparison sets showed 13 and 27 similar
flags. All 155 matched flags were Mode 3 (hardware independent flip in the
installed SDK), including 62 predictions. The unflagged timing score
requires Mode 8 (hardware-composed independent flip). The results establish
a reporting disagreement on this system. They do not determine which
driver or service event caused it.

No measured player requested an overlay hide. Earlier per-run test windows
were destroyed between arms, leaving the desktop visible. Bounded generated
Framewarp comparisons now keep one source window alive by default.
Use `--no-continuous` to isolate window lifetimes. Game capture, resize and
verification keep their own lifecycles. Nothing here prevents intentional
hiding on focus loss or a display change. These counters cannot diagnose a
physical flash or verify what a person saw between tests.

### Clair Obscur on Low, 2880 × 1800 HDR, 120 Hz

Four focused 15-second runs in both orders plus one 28-second light scene
used numeric telemetry only. DXGI confirmed 1,542/1,542 scored overlay
presents. All were real images. Auto presented at 27.80 / 28.44 Hz at
45.69 / 48.23 W versus 27.92 / 28.27 Hz at 46.59 / 43.60 W on plain
Overlap. The 45 W power guard and irregular cadence limited opportunities.
In the lighter view Auto presented at 29.98 Hz and 41.60 W. It evaluated
35 motion samples and accepted none. This validates the fallback path.
Active in-game fills still need a repeatable, power-eligible pan with
sufficient agreement across the image. Retain the existing motion gates.

The game's separate PresentMon stream had a 14.464 s hole while capture
delivered 433 distinct callbacks in the light view. Shorter conflicts
occurred in the other four runs. The report flags a game event gap of at
least 250 ms with five or more distinct capture callbacks, suppresses the
headline source rate and withholds mirrored qualification. Raw game timing
remains available. Neither capture nor overlay rate substitutes for game
FPS.

### Same image, different movement of data

* `dx12-framewarp-uma` replaces compact readback with writes into shared
  memory. The two 16-second loaded arms produced 136 / 122 centered
  predictions versus 193 / 182 on ordinary Auto. SoC power fell just
  0.12 / 0.21 W. Keep the ordinary path.
* `dx12-framewarp-trim` copies only the occupied columns of the stacked
  320 × 192 and 384 × 224 inputs, leaving row pitch unchanged. Two boxes
  skip 64 × 192 × 8 bytes (96 KiB) per frame. Replay checked the active
  FP16 samples including camera alpha and the final projected output.
  The two 21-second trials avoided 115.22 MiB of logical copy payload
  across 1,229 frames. SoC power rose from 35.71 / 34.96 W to
  38.01 / 37.14 W. This is an experimental switch only. Copy payload
  is not a measurement of external DRAM traffic.

All power figures are whole-SoC rail averages. The observer is enabled
in both arms. Results are specific to this hardware and workload.

```powershell
& $py -m scripts.async_vulkan
& $py -m scripts.async_duel --display-audit --modes dx12 dx12-framewarp --load 19 --source-interval 4 --groups 4 --rate 29 --warmup-seconds 4 --seconds 27 --once
& $py -m scripts.async_duel --display-audit --modes dx12-framewarp dx12-framewarp-uma --load 19 --source-interval 4 --groups 4 --rate 29 --warmup-seconds 4 --seconds 16
& $py -m scripts.async_duel --display-audit --modes dx12-framewarp dx12-framewarp-trim --load 19 --source-interval 4 --groups 4 --rate 29 --warmup-seconds 4 --seconds 21
& $py -m scripts.async_duel --display-audit --modes dx12 dx12-framewarp --pid $gameId --warmup-seconds 4 --seconds 15
& $py -m scripts.async_duel_report results/async-vulkan/RUN
```

## Camera motion at fractional guide positions

The timed DX12 Auto comparisons run the legacy vote on the same original
images as the candidate. Each guide has 15 regions. A predictor needs
two consecutive, similarly spaced displacements and at least ten regions
with spatial agreement. Motion evidence comes from the unenhanced input.
The fill applies it to the corrected view. The stationary foreground veto, depth boundaries, power guard and presentation deadlines
are unchanged.

* `dx12-framewarp-phase` reuses the three integer cost tables on a failed
  patch. It checks half-sample positions around up to three competing
  minima and requires the reverse search to return exactly the opposite
  displacement. An already accepted Auto field keeps its original shifts.
* `dx12-framewarp` now extracts guide alpha while unpacking both RGB
  inputs. A one-use proxy serial and the slot's own fence protect the read.
  A different pickup still takes the separate path. Each hit avoids
  rereading 160 × 288 × 8 bytes (360 KiB) of mapped input. That measures
  logical CPU loads. Cache hits and external DRAM traffic differ.
* `dx12-framewarp-separate` retains the previous read path as a control.
  `dx12-framewarp-camera` combines refinement with the fused read. `dx12-framewarp-seed` also
  retains the third steady interval and, under the protected presentation
  schedule, the fourth during acquisition at 30 Hz. These original frames can supply history through
  an existing neural pickup. They cannot trigger a fill or a new wait.
  Reset, queue, source cadence and power checks still apply.

### Generated HDR and timing evidence

The native replay checks both pan directions at guide scales 1, 4 and 8,
including a stationary HUD, reversal, stop, cut and repeated stripes.
The 14 px/frame DX11 fixture (load 21) moves 3.5 middle-guide samples
per input. A first attempt that only refined the best integer location
qualified zero frames. Scoring competing locations at equal precision
qualified 282 of 282 comparable histories in a 14-second run. The old
matcher accepted zero on the very same 296 inputs including warmup.
In the shorter scored window, DXGI confirmed 178 fills, with 172 centered
between real frames. The short power samples were 17.51 W for Auto and
17.33 W for the combined trial. This does not establish a sustained saving.

### Clair Obscur

Eight focused borderless HDR trials used Low, a requested 30 FPS cap and
a 120 Hz display. No game images were recorded. The first four runs were
camera / Auto / Auto / camera. The two camera runs scored 54 opportunities,
with 29 comparable histories. Both methods qualified zero on these same
inputs. The two separate Auto controls scored 85 opportunities, qualified
18 and sent nine fills. Seven were independently confirmed in scored
windows. The game timing stream had gaps, so these runs cannot establish
game FPS or a relative performance win. Real overlay updates averaged
29.94–30.08 Hz across the four scored windows.

In a second mirrored set, neither schedule produced a fill. One arm
spent its entire run in power bypass. The original history trial collected
38 warm guides but used none for a comparable decision. It primed at
intervals two and three while protected presentation checks readiness
before the fourth interval can advance to five. The corrected trial
reuses the guides at three and four instead. This change has only
generated-input evidence so far. Keep motion refinement and priming
experimental. A game promotion needs repeatable new displays under the
same power limit plus visual checks of depth boundaries and HUD stability.

### Follow-up under generated GPU contention

The corrected history trial in both orders with load 21, four competing
graphics groups and 29 batches/s qualified five decisions using warm
history. Across the two scored windows, centered displays fell from
85 + 83 to 79 + 74. Both arms ran near 30 real updates/s. The paired
power readings were 36.03 / 35.97 W without priming and 36.90 / 35.61 W
with priming. Keep the ordinary display schedule.

The six game runs with fused reads used the single pass for all 164
scored pickups and 38 warm guides, avoiding 71.02 MiB of logical input
rereads. A generated CPU comparison across three rotating input buffers
verified identical RGB floats and alpha bytes. The combined RGB and
guide pickup took about 25–26 µs versus 28–33 µs separately. The report's
match timer begins after RGB pickup, so it is inappropriate to attribute
the whole change in that timer to faster matching.

### Read-path decision

Enable fused guide pickup for the existing player Auto route. With the
original matcher, load 19 and the same competing load, all 596 scored
pickups used the fused path. The scored windows differ in length, so
compare centered fills per real interval. Separate reads gave 84/241
and 92/241. Fused reads gave 92/241 and 87/210. Whole-SoC power was
35.95 / 34.79 W separately and 35.32 / 34.59 W fused. Fresh correction
rates were 30.07 / 30.04 and 29.77 / 29.83 Hz respectively. All real
presentations in these windows were confirmed. This is a reduction
in explicit reads with a small measured tradeoff in fresh rate. Sustained battery life is untested.

Reproduce with the current mode names. Earlier traces named the separate
control `dx12-framewarp` and the fused trial `dx12-framewarp-fuse`.

```powershell
& $py -m scripts.async_vulkan
& $py -m scripts.async_duel --modes dx12-framewarp-separate dx12-framewarp --load 19 --source-interval 4 --groups 4 --rate 29 --seconds 15 --warmup-seconds 4 --display-audit
& $py -m scripts.async_duel --modes dx12-framewarp-seed dx12-framewarp-camera --load 21 --source-interval 4 --groups 4 --rate 29 --seconds 15 --warmup-seconds 4 --display-audit
& $py -m scripts.async_duel --modes dx12-framewarp-camera dx12-framewarp-separate --pid $gameId --seconds 14 --warmup-seconds 4 --display-audit
& $py -m scripts.async_duel_report results/async-vulkan/RUN
```

### Motion at depth boundaries and HUD history

Framewarp has no game depth buffer. The timed layer experiment uses
parallax in the original capture as a depth cue. It preserves every
field accepted by the ordinary matcher. After a rejection, it looks for
connected groups of three or more mutually consistent regions in two
successive motion fields. Groups can follow corners where an entire
straight row would cross a foreground edge. The second experiment allows
more variation in speed along a common heading, but requires reverse
matching at the same pyramid level before accepting that evidence.
Both require at least 10 of 15 regions. They project each supported
region separately and leave unsupported pixels alone.

On generated load 22 (stepped 5 and 12 pixel motion with fixed HUD),
the original rule passed 0 of 301 comparable inputs and the layered
rule passed all 301 on the same inputs. DXGI confirmed 196 fills in
the shorter scoring interval, 194 centered between real updates on a
120 Hz display. The separate control displayed none. Power rose from
17.63 to 17.99 W. These are the initial motion trials before the slot
change below.

**Clair Obscur** on Low, 30 FPS cap, 2880 × 1800 HDR at 120 Hz.
Four short pan trials in both orders showed 29.95–30.04 real overlay
updates/s. The two layer trials scored 197 inputs, with 128 comparable
histories and 46 fields with ten stable regions. Both algorithms
accepted the same single field. It displayed at the midpoint. Layer
power was 39.63 / 39.04 W against 39.54 / 38.76 W for Auto.

In two longer pan trials, only one produced comparable samples.
Twenty of 42 histories met the stability threshold. Reverse matching
verified 22 of 26 regions and raised same-input acceptance from 9 to
10. Four fills reached Present across the sessions. One was confirmed
in the shorter scoring interval, with no way to attribute it to the
extra acceptance. Power was 43.35 / 43.51 W. The player bypassed 985
opportunities including startup. The game PresentMon streams had gaps,
so these measurements cannot establish a game FPS gain. Keep both
matchers experimental. Subsequent builds tag each recovered Present
for independent display confirmation.

### Compact grid ownership and the three-slot ring

The transfer experiment swaps ownership of the 320-wide RGB float
vector into the worker mailbox. The capture thread retains a validated
slot and generation for duplicate detection and compares the first
grid only when the second one matches. The worker never sees mapped
GPU memory. The 384-wide grid remains available to the alignment code.
Slot reuse can force a full unpack to preserve the reference. On the
original slot schedule this happened 401 times across 919 swaps under
load 19. A separate stop/start check verified 402 transitions, including
45 comparisons when the second grid matched.

With Overlap, the compact pass, real draw and optional fill can advance
the fence by three. Indexing a three-slot ring by that fence can land
on the same slot on the next capture, erasing the previous HUD reference.
Auto now prefers a consumed, retired spare when available. It checks both
the graphics and capture fences. It never waits for a spare. Without a
usable HUD reference it skips the optional fill. The fill fence also
covers the previous compact texture until the HUD read completes.

**Generated DX12 results.** 2880 × 1800 HDR at 30 FPS on 120 Hz,
four competing graphics groups at 29 batches/s. Count only complete
real-to-real intervals with a DXGI-confirmed fill two refreshes from
each endpoint. The slot builds ran sequentially, so absolute power
and cross-build differences are indicative. They are short measurements.

| Scene and build | Centered / intervals | SoC W | Real overlay Hz |
| --- | ---: | ---: | ---: |
| Load 19, Auto before | 90/270 + 83/241 | 35.58 / 34.96 | 29.97 / 30.03 |
| Load 19, Auto with history protection | 140/241 + 142/241 | 34.19 / 34.16 | 29.98 / 30.09 |
| Load 19, protected plus transfer | 156/240 + 135/242 | 35.17 / 36.00 | 29.96 / 30.09 |
| Load 22, combined with mandatory HUD but old slot order | 43/240 | 35.24 | 30.00 |
| Load 22, combined with protected slots | 144/241 | 37.94 | 30.10 |

On load 22 the number of independently confirmed recovered fills rose
from 52 to 169, including off-center fills. All 242 real presentations
in the latter window were confirmed. No alternate buffer was allocated.
On load 19 the protected transfer variant swapped 859 first grids with
zero restores, avoiding a logical copy on 859 of 863 offers. SoC power
rose in both comparisons and the cadence benefit reversed in the second
order. Keep the transfer timed-only. Keep the slot and HUD safeguards in
Auto. Only generated tests have exercised those final changes.

Both resize runs went from active at 2880 × 1800 to inactive at
1920 × 1200 and back to active. The transfer audit passed 296
transition checks including 32 duplicate comparisons. Resize trials
exercise fallback only and are excluded from timing comparisons.

Reproduce from the repository root with the timed binary rebuilt.

```powershell
& $py -m scripts.async_vulkan
& $py -m scripts.async_duel --modes dx12-framewarp dx12-framewarp-transfer --load 19 --source-interval 4 --groups 4 --rate 29 --seconds 15 --warmup-seconds 4 --display-audit
& $py -m scripts.async_duel --modes dx12-framewarp-combined dx12-framewarp-transfer-check --load 22 --source-interval 4 --groups 4 --rate 29 --seconds 15 --warmup-seconds 4 --display-audit --once
& $py -m scripts.async_duel_report results/async-vulkan/RUN
& $py -m scripts.async_duel --modes dx12-framewarp-transfer-check dx12-framewarp-combined --load 15 --source-interval 4 --seconds 14 --resize --once
```

### Why camera regions drop out

The timed `dx12-framewarp-ring` control changes only slot preference.
Both schedules protect both compact textures through fill completion and
reject an optional draw without HUD history. This isolates allocation
order without restoring the old hazard.

**Clair Obscur, Low, 30 FPS cap, 2880 × 1800 borderless HDR at 120 Hz.**
Four focused 14 s runs in both orders, with a gentle horizontal pan,
confirmed all 838 real overlay presentations in the DXGI scoring windows.
Auto produced 30.23 / 29.50 real updates/s at 43.07 / 44.50 W. The ring
control produced 29.24 / 29.90 at 44.70 / 43.54 W. No overlay hides.
The source PresentMon streams had gaps, so these figures describe only
the overlay. Power and scheduling vetoes left 12 scored inputs across
the full sessions, seven with comparable history. None reached the
10-region threshold and neither schedule needed a spare. This validates
fallback under contention. It cannot establish an active game fill gain.
The subsequent two runs also admitted no fills. Exclude that pair from
timing and power comparisons because a replay overlapped the first run.

**Read-only motion observation.** Two separate 24 s pans measured all
676 and 689 mapped inputs respectively, without presenting a prediction.
In 1,365 samples, 193 histories had an interval ratio outside 0.60–1.65.
Eight more were reset, priming or separated by a gap. For the remaining
1,164 histories the 15 regions per frame fall into exclusive categories.

| Final region outcome | Count |
| --- | ---: |
| Stationary fine patch, including possible HUD | 1,681 |
| No accepted search at any scale | 4,162 |
| Current match with no valid prior | 1,417 |
| Velocity mismatch with nonpositive dot product | 28 |
| Velocity mismatch switching between fine and wide guides | 631 |
| Other velocity mismatch | 4,307 |
| Temporally stable | 5,234 |

The search failure bins describe the **last** scale tried. A speed or
direction mismatch can come from scene motion, a different visible
surface, a bad match or timestamp error. These aggregate counts cannot
distinguish all four. The wide flag covers both 4× and 8× guides.
Only 262 histories retained ten stable regions. Spatial consensus then
reduced that to 92. A higher raw match count does not guarantee a usable
camera field.

**Clock experiment.** On the second pan, calculate a second field using
equal displacements per captured frame. Preserve the original masks and
shifts. Of 581 comparable histories, both rules accepted 29, capture
timing alone accepted 11, equal steps alone accepted 10 and both rejected
531. The equal-step test gained 750 region votes but lost 327. Of its
ten additional fields, two formed conservative three-region groups
within the bounded 30 FPS timing window. Only one retained ten regions
after the reverse check. Keep this as a shadow diagnostic. Keep the
player's timing, motion, HUD and power thresholds.

### Motion pickup and search cost

The camera observer now extracts alpha from the same read as RGB when
the stacked proxy is eligible. All 689 observed inputs in the second pan
used that path. This avoids a separate 160 × 288 × 8 byte read per input,
242.23 MiB of logical rereads. It does not measure DRAM traffic. The match
timer now excludes guide extraction, so comparing that timer alone would
overstate the improvement.

A search compares 128 unsigned byte samples per displacement. Even
maximum contrast sums to 32,640. Store each 17 × 17 cost table in
578 bytes instead of 1,156. On ARM64, a minimum over the first 16 costs
plus a separate tail test skips rows with no possible competing match.
Apply the original ambiguity test inside the remaining rows. Retain
32-bit arithmetic for the threshold. The fine search also reuses the
stationary patch cost. No graph, precision or display policy changed.

A local CPU test of 128 generated pairs in alternating order measured
median times of 479 ns for the 32-bit search, 479 ns with narrowing
alone and 431 ns with narrowing and row rejection (10 trials of 60,000
searches each). A separate comparison with the previous header matched
4,624,000 costs and 48,000 results at scales 1, 4 and 8 including
2,885 positive fractional matches. These are isolated search results,
not a frame-rate or battery-life prediction.

The full generated DX12 replay passed on a clean desktop. With the game
also running, three replay attempts failed the existing timestamp-order
check. One instrumented failure reported a calibrated GPU marker 0.397 ms
before CPU submission on the isolated render queue. Keep the strict
0.25 ms check and print the failing row for diagnosis. No failed trace
contributes to the benchmark results.

**Same-build generated comparison.** At 30 FPS on 120 Hz with four
competing graphics groups, both orders confirmed 422 real presentations
per schedule, with no overlay hides. The ring control rejected 85 + 75
predictions for missing HUD history. Auto selected a spare 99 + 89
times and recorded zero such vetoes. DXGI confirmed all 11 presentations
flagged by PresentMon in the first Auto arm. All numbers below describe
the new binary, including its strict HUD requirement. Earlier versions
with different protections are not interchangeable controls.

| Slot preference | Centered fills / intervals | Confirmed fills | SoC W | Fresh corrections/s |
| --- | ---: | ---: | ---: | ---: |
| Original ring | 36/210 + 35/210 | 48 + 42 | 35.54 / 34.68 | 29.85 / 29.97 |
| Protected Auto | 83/210 + 75/210 | 100 + 89 | 35.32 / 35.67 | 30.01 / 29.62 |

Keep the protected schedule. Power moved in opposite directions between
orders, averaging 0.39 W higher with Auto. These short runs establish
better midpoint coverage on the fixture. They do not establish a
sustained energy saving or active gameplay improvement.

```powershell
& $py -m scripts.async_vulkan
& $py -m scripts.async_duel --modes dx12-framewarp-ring dx12-framewarp --load 19 --source-interval 4 --groups 4 --rate 29 --seconds 14 --warmup-seconds 4 --display-audit
& $py -m scripts.async_duel --modes dx12-framewarp-ring dx12-framewarp --pid $gameId --seconds 14 --warmup-seconds 4 --display-audit
& $py -m scripts.async_duel --modes dx12-slip-camera-shadow --pid $gameId --seconds 24 --warmup-seconds 4 --once --display-audit
& $py -m scripts.async_duel_report results/async-vulkan/RUN
```

### Independent regional motion histories

The timed `dx12-framewarp-tracks` path retains two velocity estimates
for each of 15 regions. A slow surface and a faster one can disappear
and reappear without averaging their speeds together. These are inferred
motion layers. The game supplies no depth buffer. Each track carries
a six-interval bit mask and a running velocity estimate. The tracker
adds no image history, readback, submission or neural pass.

A region needs three hits in six intervals, including both most recent
intervals. The tracker clears stationary regions, discards opposing velocities
and resets continuity on an invalid time interval. The original Auto
result wins whenever it has ten supported regions. On a rejection,
the tracker requires mutual support in connected groups of at least
three for both the current motion and the historical estimates. It then
checks motion in reverse at the winning scale and rebuilds the groups.
At least ten independently supported regions must survive. The shader
uses half of each **current** displacement and never projects a dormant
track. The existing HUD check and all presentation and power vetoes
still apply.

The native replay exercises layer crossings, alternating matches, a
reappearing surface, six missed intervals, reversal, a stationary HUD
and separate 5 and 12 pixel steps. The shadow route scores the same
inputs as ordinary matching without issuing an optional presentation.
The count of regions with two tracks is a sum of region observations,
not a count of distinct objects.

### Power experiments with the same two neural passes

All trials use Preset B 320 → 384, 2880 × 1800 HDR and a 120 Hz display.
Generated load 22 includes stepped motion and a stationary HUD. Four
competing groups submit at 29 batches/s. The short runs score display
after four seconds of warmup. Match and power-policy counts cover the
whole session. Compare only arms within a block. Power is the whole
SoC rail. No experiment raises the power ceiling or bypasses thermal
or display checks.

* Four CPU workers instead of eight reduced centered fills in both
  orders. Requesting the nominal Hexagon core target while allowing
  maximum boost left median inference near 16 ms. Neither gave a
  repeatable power win. The initial screen allowed a one-interval
  gap. The revised tracker requires consecutive hits.
* Limiting the core maximum to nominal partway through warmup took
  inference from about 16 to 20 ms. The thermal guard recorded 131
  and 130 thermal holds in the two capped trials. Median throughput
  alone would miss the loss in fresh corrections. The control gave
  29.98 / 29.81 fresh corrections/s and the cap gave 28.86 / 28.90.
* The fixed-cap experiment requests nominal duty before the first
  inference, so the cold baseline is measured at that clock. It keeps
  the original bus request. The timed cap backs off when the sampled
  moving average exceeds 23 ms. Driver acceptance confirms only the
  request. Actual frequency was not measured.

The read-only generated run found additional coverage on 365 of 367
comparable pairs. Ordinary Auto reached ten votes on zero of those
pairs. All 3,650 reverse checks passed. All 371 samples reused the
existing guide extraction. Shadow submitted no fill.

| Stepped scene with competing graphics | Centered / intervals | DXGI confirmed fills | SoC W | Fresh corrections/s |
| --- | ---: | ---: | ---: | ---: |
| Tracks, preset clock | 62/210 + 61/210 | 77 + 79 | 34.73 / 34.96 | 29.87 / 29.64 |
| Tracks, fixed nominal maximum | 64/211 + 68/211 | 76 + 84 | 34.28 / 35.20 | 29.22 / 29.35 |

Both ran without thermal holds. The fixed cap moved median inference
from 15.65–15.72 to 19.67 ms. The power difference changed sign.

### Clair Obscur with foreground and background motion

Low detail, 30 FPS cap, 2880 × 1800 borderless HDR at 120 Hz. Four
14-second panning trials, then four 13-second trials with the camera
still and the order reversed halfway through. These are short tests.
All eight runs together confirmed 1,584 of 1,584 scored real overlay
presentations through DXGI, zero fills and zero overlay hides. The
separate game clock had gaps in four runs. Exclude those source rates
from comparisons. Fresh rates below describe HexEn corrections.

| View and policy | SoC W | Fresh corrections/s |
| --- | ---: | ---: |
| Pan, read-only tracks | 47.14 | 28.24 |
| Pan, ordinary Auto | 43.90 | 28.89 |
| Pan, tracks | 46.57 | 27.79 |
| Pan, tracks with fixed cap | 43.83 | 27.25 |
| Still, tracks | 45.86 / 45.31 | 29.96 / 29.82 |
| Still, tracks with fixed cap | 46.24 / 46.22 | 27.41 / 27.19 |

The observer scored 393 inputs. Of 328 comparable pairs, ordinary
Auto reached ten votes twice. The tracker saw two speeds in 2,310
region observations. Only 825 observations had enough recent hits.
Just one pair had ten mature regions and none passed spatial consensus.
Of 4,920 comparable regions, 1,136 failed the residual test and 1,094
changed speed too much. The 61 irregular pairs also reset history.
These totals support investigating cadence and local acceleration
before lengthening memory again. Old matches alone cannot justify
a prediction.

Power and recovery holds left the active tracker one sample across
both panning runs. A trial average below 45 W does not guarantee two
consecutive readings below the rearm threshold. The apparent 2.74 W
saving during a pan disappeared in both stationary comparisons. The
fixed cap averaged 46.23 W at 27.30 fresh/s, versus 45.58 W at 29.89
fresh/s with normal clocks. Keep the original clock policy.

### Shortening the CPU wait

Leave Hexagon at normal clocks with eight CPU workers. Compare the
preset FastRPC polling policy with a 250 µs request and interrupt-only
pickup on both passes. Use the same four competing groups and generated
load 22 in both orders. Each trial ran for 13 seconds with a four-second
warmup. Scored DXGI counts omit the boundary intervals.

| Polling policy | Centered / intervals | DXGI confirmed fills | SoC W | Fresh corrections/s |
| --- | ---: | ---: | ---: | ---: |
| Preset | 62/179 + 52/180 | 73 + 61 | 35.83 / 35.69 | 29.88 / 29.71 |
| 250 µs | 68/180 + 60/180 | 79 + 71 | 35.63 / 35.05 | 30.07 / 30.03 |
| Interrupts | 53/180 + 59/180 | 66 + 72 | 35.04 / 36.27 | 29.98 / 30.08 |

In the short sweep, the 250 µs runs averaged 35.34 W and 30.05 fresh/s,
against 35.76 W and 29.80 fresh/s with the preset. Interrupt-only
pickup had the slowest median QNN time in each order.

The longer repeat started with 250 µs and reversed order after two
24-second trials. The measured power advantage held in both pairs.
The improvement in centered fills did not.

| Polling policy | Centered / intervals | DXGI confirmed fills | SoC W | Fresh corrections/s | Mean J/fresh |
| --- | ---: | ---: | ---: | ---: | ---: |
| Preset | 183/512 + 168/514 | 220 + 207 | 35.34 / 36.10 | 29.96 / 29.91 | 1.193 |
| 250 µs | 159/512 + 167/511 | 192 + 203 | 35.10 / 35.67 | 29.97 / 29.94 | 1.181 |

The shorter wait saved 0.34 W on average at similar correction rates.
It also produced 25 fewer centered fills. DXGI confirmed every scored
submission including 25 real and 11 extra displays flagged by PresentMon
in one control. No hides occurred. Keep 250 µs as a power experiment.
It has not been validated with this tracker in the game. These results
do not establish a sustained battery-life gain.

### Memory and verification

The tracker reads the latest displacements in place, dropping one
15-vector scratch array. It invalidates the corresponding history
estimate on a reverse mismatch. When all reverse checks pass it reuses
the spatial result instead of rebuilding the same neighbor graph.
The two histories add 480 bytes of persistent state on this ARM64
build. No full-resolution buffer is retained for the tracker.

Two generated microbenchmarks tried forming neighboring windows from
fewer NEON loads with vector extracts. Across ten trials of 60,000
searches the eight-offset and sixteen-offset variants took median
455 and 446 ns per search. The existing code took 374 ns. Keep the
existing load pattern. The retained search matched all 4,624,000 costs
and 48,000 search results from the reference on generated data.

The final unloaded 30 FPS generated test sent zero Auto fills. DXGI
confirmed all 211 tracked fill submissions. Of 211 measured intervals
between real presentations, 209 split evenly into two and two refreshes,
one split three and one and one was empty. The fill submission count
can include a boundary display. Both active modes rounded to 18.00 W
and delivered at least 30 fresh corrections/s. This is one short test
on a deliberately separable motion pattern. The read-only path on
the same fixture recovered 398 fields from 399 comparable pairs.
Stop-start motion with resize produced no fills and switched from
eligible 2880 × 1800 to ineligible 1920 × 1200 and back successfully.

All new modes are timed experiments. Keep standard Auto for players.
For the next comparison, measure which neighboring regions share
acceleration on the original guides, separating source cadence changes
from actual local motion. Score against reverse matches in shadow mode
before considering any change to prediction acceptance.

```powershell
& $py -m scripts.async_vulkan
& $py -m scripts.async_duel --modes dx12-slip-camera-tracks-shadow dx12-framewarp dx12-framewarp-tracks --load 22 --source-interval 4 --seconds 14 --warmup-seconds 4 --display-audit --once
& $py -m scripts.async_duel --modes dx12-framewarp-tracks-eco dx12-framewarp-tracks --load 22 --source-interval 4 --groups 4 --rate 29 --seconds 24 --warmup-seconds 4 --display-audit
& $py -m scripts.async_duel --modes dx12-slip-camera-tracks-shadow dx12-framewarp dx12-framewarp-tracks dx12-framewarp-tracks-fixed --pid $gameId --seconds 14 --warmup-seconds 4 --display-audit --once
& $py -m scripts.async_duel_report results/async-vulkan/RUN
```

## Post-r27 experiments · acceleration and CPU polling

The portable r27 release predates these timed experiments. Player defaults
are unchanged. Use a source build and the DX12 Async comparison harness.

### How much motion fits three intervals?

On a 30 FPS camera pan, a 25 ms capture followed by a 41.7 ms capture
can represent two equal game steps. The acceleration trial tests two
clocks on the same original image guides. One uses actual capture
intervals. The other assumes a capped game with equal steps. The second
clock cannot contribute individual votes to the first. A tie favors
measured time.

Velocity belongs at the midpoint of a pair of frames. The matcher
compares successive velocity changes over their midpoint intervals,
requires a consistent heading and bounds both acceleration and the
prediction error. It considers three intervals of 22–45 ms totaling
88–112 ms, after ordinary and two-layer tracking have both abstained.
A missed match, a reversal or a stationary HUD region cannot supply a
vote. A candidate needs at least ten regions in spatially consistent
groups across all three intervals. The reverse search can remove
regions and break a group. Only a verified current shift can reach the
shader. Acceleration changes confidence, never the projection distance.

The estimator retains one additional array of 15 displacement vectors
(180 bytes on this build) and an interval. It uses the existing alpha
guides, image buffers and reverse search. Identical candidate sets
share one spatial check. Only the better supported clock proceeds to
reverse verification. No new GPU readback or neural pass is needed.

### When to shorten the FastRPC wait

On the two-pass path, require six consecutive jobs with at least 8 ms
estimated slack after the input queue and full inference work. Try
250 µs while at least 5 ms remain, between 26 and 42 ms source periods.
A motion prediction reserves the ordinary policy for 135 ms. Thermal
and existing idle policies retain priority. Explicit polling overrides
are incompatible with this timed trial. The driver call is cached when
the polling request matches the previous one.

### Clair Obscur

Ten short trials in a Low detail borderless HDR view at 2880 × 1800,
30 FPS cap and 120 Hz. Each trial ran 13–14 seconds. The display and
power report trims startup and boundary samples. Motion counters cover
the session. Only numeric counters were saved.

* During the first pan, the observer measured 358 inputs and 325
  comparable pairs. Ordinary matching reached ten regions 49 times.
  Among 205 rejected fields eligible for acceleration testing, the
  measured clock produced 367 consistent region observations and the
  fixed clock produced 511. Neither formed a verified field. The three
  active passes had only three motion samples between them under the
  power and recovery guards. No fills reached the display.
* From a stationary viewpoint, the control delivered 29.80 / 29.92
  fresh corrections per second at 38.17 / 38.34 W. Adaptive polling
  delivered 29.87 / 27.81 at 39.10 / 37.98 W. The mean cost rose
  from 1.281 to 1.337 J per fresh correction. The worker requested a
  short wait for 91 of 790 jobs with zero request failures. Leave
  preset polling in place.
* During the last gentle pan, the acceleration trial ran at 39.16 W
  with 41 motion samples. Ordinary matching accepted eight, and DXGI
  confirmed two fills. They split their intervals into 4+4 and 4+1
  refreshes. Neither was rescued by acceleration. The other run drew
  44.90 W and the power guard left zero samples. The difference in
  scene load prevents attributing a speed or power win to the matcher.

DXGI confirmed 1,970 real presentations and two extra presentations.
There were zero overlay hides. Separate game timing had gaps in the
last six trials, so the throughput above is for fresh corrections only.

### Generated acceleration and stop-start tests

In a 13-second run on the two moving layers with a fixed HUD, the shadow
estimator found 245 additional fields from 367 eligible triples. The
measured clock won 232 and the fixed clock won 13. All 2,450 reverse
checks passed. The shadow mode never issued an extra draw. With both
changes active, DXGI confirmed 86 fills, 85 centered, in 181 measured
intervals. Tracking alone produced zero fills in 182 intervals. Power
rose from 16.39 to 18.01 W. Neither rate describes game FPS.

To isolate polling, keep acceleration on in all four 15-second trials
under generated GPU contention. Reverse run order after the first pair.
Include only the common scored interval after warmup and boundary trim.

| CPU wait | Centered / intervals | Confirmed fills | SoC W | Fresh corrections/s | J/confirmed display |
| --- | ---: | ---: | ---: | ---: | ---: |
| Preset | 67/242 + 58/240 | 86 + 65 | 33.33 / 36.06 | 30.11 / 30.03 | 0.817 / 0.946 |
| Adaptive | 97/241 + 100/241 | 115 + 115 | 35.28 / 35.15 | 29.87 / 30.00 | 0.797 / 0.794 |

Energy per confirmed overlay display counts real and extra displays.
Energy per fresh neural correction counts only new Hexagon results.
The former improved in both orders. The latter and total power changed
direction between orders. These are short screens for further tests.
Stop-start motion produced no fills across the 2880 × 1800, 1920 × 1200,
2880 × 1800 resize cycle. The middle size correctly disabled the path.

Keep both changes experimental. A synthetic timing benefit does not
establish image quality during gameplay. Before another active test,
compare the tracker with the verified display opportunities on the
same real frames. Record how many supported fields lose their slot to
power, thermal recovery, an unavailable buffer or a newer source.

Rebuild the timing player and run from the repository root. The generated
source moves two textured layers by 2/4/6/8/6/4 and 8/12/16/20/16/12
pixels per interval. One real image spans four refreshes. The competing
GPU producer submits four groups at 29 batches/s.

```powershell
& $py -m scripts.async_vulkan
& $py -m scripts.async_duel --modes dx12-slip-camera-accel-shadow dx12-framewarp-tracks dx12-framewarp-tracks-both --load 23 --source-interval 4 --seconds 13 --warmup-seconds 4 --display-audit --once
& $py -m scripts.async_duel --modes dx12-framewarp-tracks-accel dx12-framewarp-tracks-both --load 23 --source-interval 4 --groups 4 --rate 29 --seconds 15 --warmup-seconds 4 --display-audit
& $py -m scripts.async_duel --modes dx12-framewarp-tracks-poll dx12-framewarp-tracks --pid $gameId --seconds 14 --warmup-seconds 4 --display-audit
& $py -m scripts.async_duel_report results/async-vulkan/RUN
```

## Where Framewarp loses a display opportunity

The timed DX12 player has an independent motion observer. It reads camera
samples in the unused alpha lanes of the two existing neural input grids.
It keeps its own compact history across scheduling holds, even if the live
matcher has to restart. It adds motion scoring and can request guide
generation during a hold. It adds no readback or GPU submission. Only
the live matcher can drive a draw. The usual motion, HUD, power, thermal,
source preemption and display checks still apply.

Each capture carries a record through pickup and presentation. The report
links the exact real and optional Present calls to Windows display IDs.
A missing guide stays unknown. An observer score of ten or more means
motion support only. A guide picked up after a deadline cannot prove
an on-time prediction was possible. The empty four-refresh count requires
consecutive real IDs in one epoch with both display times known. No
interpolation of missing IDs is allowed.

### Clair Obscur

Ten short runs used Low, a requested 30 FPS cap, borderless 2880 × 1800
HDR and 120 Hz. Only numeric telemetry was retained. The three diagnostic
runs scored 1,229 of 1,232 captures across the full sessions.

* The first pan produced seven supported fields among 387 mapped inputs.
  Six arrived during the 45 W hold and one during thermal recovery.
  The control without extra scoring drew 47.20 W versus 47.85 W in the
  diagnostic. Neither reached live motion scoring.
* In the lighter pan the two observers scored 427 and 415 inputs. Neither
  found a qualifying field. The 40.17 W run delivered 29.91 fresh
  corrections/s. Of 53 live checks, 32 had comparable histories. Eight
  had at least ten stable regions, yet no more than two regions on any
  one frame passed spatial consensus. Of 480 region observations, 226
  were stable and 163 failed the residual check. The other run was in
  power bypass, including rearm, after startup.
* Across all ten scored windows DXGI confirmed 1,914 real overlay
  displays, zero fills and zero overlay hides. Some independent game
  timing streams had gaps. These are overlay rates only.

The six middle trials ran in forward and reverse order without observer
scoring. Each ran 13 seconds. Power and correction rates use the trimmed
interval. Copy and retry counters cover the full session.

| Schedule | Fresh corrections/s | SoC W | J/fresh |
| --- | ---: | ---: | ---: |
| Acceleration control | 26.48 / 29.27 | 46.93 / 43.89 | 1.772 / 1.500 |
| Power hold handoff | 28.33 / 28.15 | 46.35 / 46.07 | 1.636 / 1.637 |
| Confirmation retry | 28.39 / 22.21 | 46.68 / 45.36 | 1.644 / 2.042 |

During a hold the handoff gives the worker ownership of the first RGB
grid. The ordinary copy resumes when Auto is active. CPU polling can
shorten only during ceiling or rearm holds with measured slack and no
higher priority policy. Only two of 683 jobs used the short wait. The
two sessions avoided 680 copies with zero restores, 478.125 MiB of logical
payload at 320 × 192 × 3 floats. Physical memory traffic was not measured.
Energy per correction changed direction between orders. No game run
invoked the confirmation retry, so its FPS variation cannot be credited
to the new wait.

### Isolated confirmation timing

On a protected 30 → 120 Hz flip, if Windows still shows the immediately
preceding known ID, the trial allows one interruptible recheck 1.5 ms
after the original confirmation target. It requires the exact real ID,
a retired fill fence, no new capture and the original deadline. It reuses
the prepared buffer without redrawing. A late frame gets no extension.

Generated accelerating layers with a fixed HUD used four competing
graphics groups at 29 batches/s. Each row combines two scored windows.
A centered fill divides four refreshes into 2 + 2.

| Duration per arm | Schedule | Centered / real intervals | Confirmed fills | SoC W |
| --- | --- | ---: | ---: | ---: |
| 15 s | Control | 92 / 479 | 113 | 36.68 / 35.20 |
| 15 s | Retry | 113 / 480 | 142 | 34.67 / 34.96 |
| 19 s | Control | 155 / 724 | 180 | 35.13 / 35.50 |
| 19 s | Retry | 163 / 723 | 194 | 35.49 / 34.88 |

The longer repeat reversed the starting order and tagged retry Presents.
Of 25 full-session retries, four returned the real ID. Three tagged
Presents fell in the scored windows and DXGI confirmed all three at
2 + 2. Overall centered fills went from 83 to 73 in one pair and from 72
to 90 in the other. Do not attribute the aggregate difference to retries.
Keep both schedules experimental. The next useful motion test is a
read-only comparison of neighboring displacements under perspective
changes, with reverse and occlusion checks before any new fill is shown.

The generated transfer oracle passed 372 checks with 62 handoffs and no
restores. Static input produced zero supported fields or fills. The
stop-start resize trial deactivated at 1920 × 1200 and reactivated at
2880 × 1800. Native replay checked ID wrap, the deadline, projected
pixels and HUD protection.

```powershell
& $py -m scripts.async_vulkan
& $py -m scripts.async_duel --pid $gameId --modes dx12-framewarp-tracks-audit dx12-framewarp-tracks-accel --once --seconds 14 --warmup-seconds 4 --display-audit
& $py -m scripts.async_duel --pid $gameId --modes dx12-framewarp-tracks-accel dx12-framewarp-tracks-relief dx12-framewarp-tracks-retry --seconds 13 --warmup-seconds 4 --display-audit
& $py -m scripts.async_duel --modes dx12-framewarp-tracks-retry dx12-framewarp-tracks-accel --load 23 --source-interval 4 --groups 4 --rate 29 --seconds 19 --warmup-seconds 4 --display-audit
& $py -m scripts.async_duel --modes dx12-framewarp-tracks-relief-check --load 23 --source-interval 4 --seconds 13 --warmup-seconds 4 --display-audit --once
& $py -m scripts.async_duel_report results/async-vulkan/RUN
```

## Perspective-aware camera consensus

These timed DX12 Overlap experiments target the existing 2880 × 1800 HDR
Auto route with B 320 → 384. Ordinary player defaults are unchanged.
The camera model uses the 5 × 3 tile centers and their 25/24 vertical
spacing in horizontal tile units. Given an image position p relative to
the center, a first-order pinhole model predicts displacement

```text
t + k p dot(p,t) + z p + r perpendicular(p)
```

Here t is central motion, z is expansion, r is roll and k controls
perspective. Opposite patches cancel the odd terms when added. Seven
opposite pairs and six fixed choices of k bound the search. Both
intervals must fit with one k. This is an image-space consistency check
without game camera matrices or a depth buffer.

* Keep every field accepted by the previous matcher. Only try to recover
  rejects with at least ten stable measurements. Remove isolated tips
  until each kept region has two neighbors. Verify motion in reverse
  at the same scale and refit after a lost region.
* Use the measured half displacement in each verified region. The model
  supplies confidence only. Keep unverified regions fixed and keep the
  HUD mask, occlusion, real-frame priority and power guards.
* Reuse the existing compact guides and completed inverse searches
  within the same frame. Clear their validity bits on every advance.
  No new capture copy, full-resolution history, GPU dispatch for motion
  estimation or neural pass is needed. Displaying a fill still costs a draw.
* In perspective audit mode only the independent observer uses the model.
  A second, observer-only test lets local speeds vary from 0.5× to 2×
  while checking heading and scale consistency across two intervals.
  These depth votes never change a projected pixel or count as a live fill.

### Clair Obscur on Low at the 30 FPS cap

Six 13-second trials ran observer, control and active, then the reverse
order. Two 16-second follow-ups measured the depth hypothesis. All used
gentle pans, 120 Hz borderless HDR, timings and aggregate counts only.
Power and fresh rates omit warmup and boundary samples. Motion counts
include the entire session.

| Route | Fresh corrections/s | SoC W | Extra displays |
| --- | ---: | ---: | ---: |
| Acceleration control | 29.17 / 29.40 | 48.11 / 41.12 | 0 |
| Perspective | 29.87 / 28.59 | 45.08 / 43.47 | 0 |

All eight scored windows together contained 1,596 confirmed real
displays, no unresolved overlay IDs and no overlay hides. Independent
game timing had gaps, so these figures describe the overlay only.
Power and timing checks left just eight live samples in the two active
trials. The continuous observer found 44 eligible rejected fields over
717 inputs in the first comparison and 92 over 877 in the follow-up.
None passed the rigid model. In the follow-up no rigid fit reached ten
regions even before pruning. Allowing different apparent speeds raised
26 fields to ten regions, 11 survived neighborhood pruning and four
passed the reverse check. The regular observer had five supported
fields across the same 877 inputs. Power averaged 46.11 W in each run.
A shadow acceptance does not establish that a display slot was free.

### Generated turning scene and energy

Load 24 moves rectangular textured tiles at the predicted center
velocities for yaw, roll and expansion. The top row stays fixed. It
tests known shifts and boundaries. A real 3D scene needs a separate
visual check. The HUD and isolated local movement controls remain separate.
With no competing GPU producer, the observer passed 367 additional
fields without affecting the display. In the active trial DXGI confirmed
157 perspective fills and 151 landed at 2 + 2 refreshes.

The loaded comparison used four competing graphics groups at 29 batches/s
in both orders. Each trial ran 15 seconds. The table combines the two
trimmed windows per route, about 16 seconds total per route.

| Route | Real + fills | Centered | Displays/s | SoC W | J/display |
| --- | ---: | ---: | ---: | ---: | ---: |
| Acceleration control | 483 + 0 | 0 | 30.01 | 34.59 | 1.153 |
| Perspective | 483 + 205 | 176 | 42.78 | 35.37 | 0.827 |

All 205 extra displays were tagged perspective fills. Among intervals
with both real neighbors known, 27 were 2 + 3 and one was 1 + 3.
Total power rose about 0.78 W. Energy per confirmed display fell 28.3%.
Fresh corrections remained near 30/s. The 582 active motion checks all
used the existing RGB unpack. No second guide read was needed. Native
replay verified the exact encoded shifts, stationary center, ordinary
pans, occlusion, reversal, expiry and HUD behavior. Reusing a previous
reverse result within a frame passed replay, though no inverse searches
were reusable on this particular loaded scene.

A separate ARM64 microbenchmark compared all 289 costs against the
existing NEON kernel. Staging rows and extracting overlapping vectors
took roughly 397 ns versus 296 ns for the current kernel. Changing the
offset group width or hoisting source loads also failed to improve it.
Retain the existing kernel. Keep the perspective route experimental.
The next game test should associate each verified depth candidate
with actual spare refreshes, and validate depth boundaries under
continuous rotation before allowing variable-depth fills.

```powershell
& $py -m scripts.async_vulkan
& $py -m scripts.async_duel --modes dx12-framewarp-tracks-perspective-audit dx12-framewarp-tracks-perspective --load 24 --source-interval 4 --seconds 13 --warmup-seconds 4 --display-audit --once
& $py -m scripts.async_duel --modes dx12-framewarp-tracks-accel dx12-framewarp-tracks-perspective --load 24 --source-interval 4 --groups 4 --rate 29 --seconds 15 --warmup-seconds 4 --display-audit
& $py -m scripts.async_duel --pid $gameId --modes dx12-framewarp-tracks-perspective-audit dx12-framewarp-tracks-accel dx12-framewarp-tracks-perspective --seconds 13 --warmup-seconds 4 --display-audit
& $py -m scripts.async_duel_report results/async-vulkan/RUN
```

## Variable-depth perspective and display opportunities

Two timed DX12 schedules extend the perspective study. The depth observer
scores original compact guides continuously and never supplies its vectors
to the draw. Active depth is the last fallback after an unsuccessful rigid
fit. All release defaults and power, cadence, deadline and HUD checks stay
in place. The inferred scale is a consistency test, not scene geometry.

Each patch must point along the estimated flow (positive dot product and
absolute cross product at most 0.20 times the dot). The projected speed
ratio must be between 0.5 and 2 in both intervals and differ by at most
22% of the smaller ratio. Require ten surviving patches, two neighbors per
patch, retained anchors and a reverse check. If the reverse pass removes
a patch, refit before accepting. Send only the measured local half shifts.
Reuse the same compact guide pair, prior search results and output mask.
The live search abandons fits that can no longer beat the incumbent.
Observation retains exact support histograms.

The report binds recovered observer fields to their source opportunity.
It calls a four-refresh interval empty only between adjacent confirmed real
IDs on the same chain with no fill and no recorded hide. It estimates the
player's cutoff one millisecond before the first refresh after the real
display by interpolating bracketing DXGI sync ticks (8.2–8.5 ms per tick,
at most eight ticks apart). Missing evidence stays unknown. An early
observer result means the motion estimate was ready by that cutoff.
The reported admission reason still applies. Only a separate active fill
with its own DXGI ID counts as a display.

Load 25 adds two interior speed changes to load 24. The native test checks
exact local shifts, a stationary top row, occlusion, a direction reversal
and history expiry. In a clean generated run the observer identified 181
early four-refresh openings among 182 measured real displays. The active
run delivered 182 real and 158 additional confirmed displays. Of 157 fills
with both real neighbors known, 154 were centered, two were 2 + 3 and one
was 3 + 1. This short test verifies delivery and does not establish visual
quality on continuously varying depth.

### Clair Obscur on X2 Elite Extreme

Low, in-game 30 FPS cap, 2880 × 1800 HDR at 120 Hz. We used six
13-second runs in opposite orders and two 17-second observer runs in
a lighter view. The final pass of the main sequence may include the
end of the pan. No captured images or game vectors were saved.

* The six trimmed windows confirmed 1,042 real overlay displays and no
  fills. Average SoC readings per run ranged from 45.81 to 48.83 W.
  No active motion evaluations ran. The observer attributed 326 of 349
  measured decisions to the power ceiling or thermal hold. Across both
  full observer passes, 91 fields reached perspective testing, 16 reached
  ten raw scale votes and only one survived spatial pruning. Eight of
  its ten regions passed reverse matching. Do not infer a speed difference
  between the two active matchers here.
* The lighter observer passes averaged 40.63 W over the scored windows.
  The independent game clock had gaps. DXGI confirmed 604 measured real
  overlay displays with no hides. Across the two complete passes, 972
  mapped inputs produced one new rigid field and 19 additional variable
  fields. Of the latter, 13 had a confirmed four-tick gap and an early
  estimate. The player stopped six during warmup, two at telemetry,
  two at cadence, one under pressure and two at motion.
* Restricting to the trimmed windows leaves six additional estimates,
  four early four-tick gaps and just two motion rejections with three
  successive live scores. The other two were warmup and pressure. These
  were observer-only opportunities. GPU completion, HUD retention and
  eventual display were not demonstrated in the game. Keep depth opt-in.

### Generated load and CPU work

Four competing graphics groups at 29 batches/s, 15 seconds per pass in
both orders. Each route contributed about 16.1 seconds of measured time.
The power figure covers the SoC. Energy divides the same interval's
joules by confirmed overlay displays, including predictions.

| Load 25 | DXGI real + extra | Displays/s | Fresh corrections/s | SoC W | J/display |
| --- | ---: | ---: | ---: | ---: | ---: |
| Rigid perspective | 483 + 0 | 30.00 | 29.94 | 35.10 | 1.170 |
| Variable depth | 484 + 237 | 44.79 | 29.94 | 35.34 | 0.789 |

Energy per confirmed display fell 32.6%. Absolute consumption increased
0.24 W in this short comparison. All 585 active guide samples used the
existing unpack. DXGI confirmed every measured ID with no hides. One
variable pass lacked complete PresentMon coverage, so only the other
contributed joint spacing data (102 centered out of 123). A separate
repeat confirmed 98 fills and centered 82 of 97 bracketed fills. The
repeat is excluded from the table. Startup, sustained power and long-term
thermal behavior need separate testing.

On this ARM64 CPU, synthetic rigid plus fallback fitting took a median
3.97 µs with bounded search and 7.45 µs with exhaustive peak counting.
The selected masks agreed for 2,048 generated inputs in both fits.
This is a fit-only comparison with the diagnostic path. Exhaustive testing
of all 32,768 occupancy masks agreed with the reference neighborhood check.

```powershell
& $py -m scripts.async_vulkan
& $py -m scripts.async_duel --modes dx12-framewarp-tracks-depth-audit dx12-framewarp-tracks-depth --load 25 --source-interval 4 --seconds 13 --warmup-seconds 4 --display-audit --once
& $py -m scripts.async_duel --modes dx12-framewarp-tracks-perspective dx12-framewarp-tracks-depth --load 25 --source-interval 4 --groups 4 --rate 29 --seconds 15 --warmup-seconds 4 --display-audit
& $py -m scripts.async_duel --pid $gameId --modes dx12-framewarp-tracks-depth-audit dx12-framewarp-tracks-perspective dx12-framewarp-tracks-depth --seconds 13 --warmup-seconds 4 --display-audit
& $py -m scripts.async_duel_report results/async-vulkan/RUN
```
