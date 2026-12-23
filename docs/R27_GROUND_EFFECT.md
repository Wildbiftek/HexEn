# r27 Ground Effect · engineering preview

The local player uses the shared loupe conversion. Predictive Framewarp, the new governor and cubic projection are opt-in DX12 lab schedules. The [r26 portable policy](R26_SLIPSTREAM.md) still requires confirmation of the real image and a four-refresh source interval. These experiments do not change its defaults.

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

Ground Effect moves the two-refresh target from 1.13 to 1.03 refreshes after the real Present while preserving the one-refresh minimum. The report's `ground_model_120hz` shows the modeled effect on the same 2,550 intervals. The median window grows to 7.08–7.10 ms. Timer granularity and wake delays can consume that margin.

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

