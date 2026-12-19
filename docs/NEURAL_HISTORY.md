# Neural history · what the player remembers

The r14 [Prediction control](R14_EFFECT_GENERATION.md) changes the lighting
presented between neural updates. It never supplies input to T4. Test one
control at a time so moving-edge errors have a clear cause.

**Start with T0.** With history off, the model doesn't borrow input
detail from the preceding image. T4 mixes selected history into the next
neural input. It has its own confidence test and a separate state for
each pass. It cannot make an old correction arrive earlier.

For a clean comparison, keep the compositor, game view, Local motion
and output filter fixed. Check fine textures while stopped, then move
past a doorway. Pay attention to the edge of the frame and the newly
visible background. A change in lighting or shimmer is meaningful even
when the frame counter stays steady.

The original study below covers the input history variants. See
[display alignment](ATTENTION_AND_TEMPORAL.md) for the separate step
that places a completed correction on the current image.

| Operation | Recommendation |
|---|---|
| Preset A, Sync 1× | T0 normally. Try T4 at 25% for a moving scene. Use T6 at 25% as a second check around foreground edges. |
| Preset A, Async 1× | T0 normally. T4 at 25% is worth an A/B test with display Local motion held fixed. |
| Preset A, 2× | Keep T0 in both modes. The measured pair already has a long correction interval. |
| Preset B, 1× | Keep T0 in both modes. For diagnosis try T6 at 25% with the output filter enabled and watch stationary textures. |
| Preset B, 2× | Keep T0 in both modes. Sync loses throughput and Async can add a display interval. |

T6 is a candidate for reducing false matches. No mode won across stability, detail, coverage and delivery. In particular, the synthetic A result at 50% needs a larger, reviewed gameplay set before adoption. The next useful test is a matched moving portrait with foreground hair and a screen-fixed HUD, plus a rapid turn exposing a detailed background. Evaluate region masks and per-frame enhancement strength before considering any promotion.

## Player controls

Open **Insert → Tools → Neural history**. The checkbox switches directly between T0 and T4 in both Sync and Async. The initial mix is 25%. Select any percentage to change the mix, including while off. Compact has a **History** checkbox showing the same value. To reset the recurrent state, switch off and on again. **History map** shows final-pass confidence and **Performance** restores the counters.

Regular launches save the switch and mix for Presets A and B separately in preferences and pinned game profiles. Older profiles start off at 25%. Use `--no-prefs` for a temporary trial. Existing unified bundles work without conversion.

## Research controls

Use `--neural-lab` or explicit neural CLI overrides for the session-only research controls. These leave normal history preferences intact.

```powershell
.\.venv\Scripts\python.exe -m scripts.run_universal_overlay --model unified --sync --neural-lab
.\.venv\Scripts\python.exe -m scripts.run_universal_overlay --model unified_preseta --async --local-motion --neural-history-a T4 --neural-strength 0.25
```

In lab mode, open **Tools** in the expanded panel. The history button cycles T0–T6 for the current family. The adjacent strength cycles 25%, 50%, 75%, 100%. Reset invalidates both passes on the next job. **History map** replaces the performance readout with samples of the last pass's confidence, before the strength multiplier. Red means rejected. Brighter teal means higher confidence. Select **Performance** to go back. These settings last for this process and are excluded from Auto and saved game profiles. Cycle to **History OFF** for T0. Restart without these switches to restore normal saved settings.

| Mode | Input to lanes 7–9 |
|---|---|
| T0 | Duplicate current RGB, the default |
| T1 | Same position, 35% of the usual RGB mismatch threshold, diagnostic only |
| T2 | Global shift with hard rejection |
| T3 | Global plus local residual motion with hard rejection |
| T4 | Local, continuous contrast, RGB error and elapsed-time weights |
| T5 | T4 with five-tap Catmull–Rom sampling |
| T6 | Conservative trial with squared confidence and a reverse check on fitted residuals |

Set `--neural-history-a` and `--neural-history-b` separately. Shared startup overrides are `--neural-motion same|global|local`, `--neural-sampler linear|catmull`, `--neural-strength` (0–1, default 0.5 when enabled), `--neural-threshold` (0.001–0.25, default 0.055 in unit RGB) and `--neural-age-ms` (1–500, default 100). A zero mix bypasses the experiment. Motion and sampler overrides take precedence over the table. The existing `--temporal` knob controls the output filter and `--local-motion` controls Async display alignment. Neither is needed for input matching. Use the real-time pure unified paths. Studio tiled stills and legacy Async paths are outside this experiment.

## What the network receives

[NVIDIA's research description](https://research.nvidia.com/labs/adlr/DLSS5/) describes causal temporal processing. The exact lane interpretation comes from the independent [frame reconstruction](https://github.com/aloshdenny/open-dlss/blob/main/docs/frame.md), [network reconstruction](https://github.com/aloshdenny/open-dlss/blob/main/docs/network.md) and the corresponding `nr_preprocess.comp`, `nr_common.glsl` and `nr_composite.comp` shaders. These are evidence for a reconstruction. The proprietary training distribution and a vendor runtime equivalence test are unavailable.

| Lanes | Reconstructed meaning and HexEn convention |
|---|---|
| 0–3 | Noise and constant one. Preserve the existing noise field and seed. |
| 4–6 | Current RGB in display code space, centered and divided by eight |
| 7–9 | Reprojected prior neural RGB in the same representation. Invalid history substitutes current RGB. |
| 10–12 | Style divided by 128, tone and structure. HexEn's usual values are 0, 1, 1. |
| 13–15 | Two mask inputs and a spare lane, normally −1, −1, 0. No separate history-valid bit. |

The reconstruction uses external current-to-previous motion and validity, handles HDR and paper white, and centers half-rounded RGB as `(x − 0.5) / 8` in [−0.0625, 0.0625]. HexEn starts with a four-sample BGRA proxy in display code space. There is no engine velocity buffer, depth or HDR reconstruction. The original lift keeps its own centering and rounding order. A rejected position uses that exact current operand. Accepted RGB is mixed in float and rounded to half before centering. The conditioned NEON lift still accumulates directly into 32 features and uses the same U16 quantizer. It never materializes a 16-channel image.

The previous image in the reconstruction is the temporally blended neural result before styling. Dequantize the four outputs, add RGB divided by four to the pass input and clamp. The sigmoid of channel four gates a blend toward sampled history. The learned scale read locally from the final block is **0.73974609375** in A (70) and **0.76708984375** in B (30). This logit is a mixing signal. Treating it as a calibrated visibility probability requires evidence. HexEn stores a separate recurrent value with the learned blend additionally gated by source confidence, truncated toward zero to FP16 precision and held as float. The displayed correction still goes through the existing temporal decoder and compositor. Boost, sharpening, color, grain, HUD protection and the loupe cannot enter this state.

`nrprobe/dlss5_extractor.py`, both V3.5 exporters and the NRHYB002 lift agree on the channel ordering. All 96 historical coefficients were nonzero for each checked ladder grid. At 320, current/history L2 norms were 9.068/1.891 (A) and 8.423/1.634 (B). The synthetic calibration path through `export_teacher_tiers.prepare_any` and `nrprobe.image_features.lift` duplicates current RGB and sets the controls. Calibration therefore provides no direct coverage guarantee for independent previous RGB. We leave the existing scales, SmoothQuant factors, quantization policy, contexts and signed runtime intact.

## Ownership and rejection

A Sync producer and an Async worker each own a sequence. Only successful evaluations publish state. The Async worker uses the consumed source ID and source timestamp. Display reuse never advances the sequence. The display field remains independent. Both legs own distinct source RGB, recurrent RGB, sampled RGB, confidence, lane scratch and tile vectors. The second leg matches the unenhanced source while using the actual bridged input for reset and prediction. Each leg estimates offsets in its own mapped grid. Changing the foveation map resets the histories. This avoids transferring a displacement in coarse-grid units directly to the fine grid. A tile translation is still an approximation near a changing spatial sampling rate.

Reject stale or out-of-order inputs, invalid extents, large shifts, high trimmed source error, ambiguous or flat tiles, motion outside the valid area, stationary overlays inconsistent with a pan and per-pixel RGB mismatches. T4–T6 fade from half the maximum age to zero. The local search uses 16×16 tiles and HexEn's fractional residual matcher. A failed local fit can fall back to a verified global shift. T6 checks reverse residuals only where local fitting succeeded. There is no dense bidirectional flow or reliable object segmentation. Similar colors on newly revealed surfaces can pass these tests.

For accepted pixels the historical input is `current + strength × confidence × (sample − current)`. The two usual exact-input caches are bypassed while conditioning is active. Existing idle suppression remains available. If an identical source still reaches the producer within the age budget, it holds the prepared lanes and recurrent image while refreshing the source identity. The lab deliberately forces recurrence unless `hold_static` is set. Separate raw and filtered output representations already exist in the head and edit buffers. Adding proxy and edit does not reproduce the recurrent image exactly, even on the first evaluation. The private pass buffers cost 13 floats per grid pixel plus one flow record per tile, about 3.05 MiB at 320×192 per active pass, excluding the existing engine. This is an allocation estimate, not measured DRAM traffic.

## Reproduce

Use a source checkout, the normal native build tools, NumPy and Pillow. The silent synthetic videos need FFmpeg. Run one device job at a time with other effects and lenses paused.

```powershell
$py = ".\.venv\Scripts\python.exe"
& $py -m scripts.neural_history_lab sensitivity
& $py -m scripts.neural_history_lab taps
& $py -m scripts.neural_history_lab matrix --baseline <trusted-prior-player.exe> --partitioned <private-A-bundle>
& $py -m scripts.neural_history_lab gameplay --frames-list <private-split.json>
& $py -m scripts.neural_history_lab stability
& $py -m scripts.neural_history_lab motion
& $py -m scripts.neural_history_lab report
& $py -m scripts.neural_history_lab host
& $py -m scripts.tune_pipeline --bundle models/dlss5_presetb_unified --presets 1x_384 2x_384_512 --strategies off --compare-history T4 T6 --history-strength 0.25 --native --hz 60 --motion on --boost 1 --rounds 2 --seconds 6 --warmup 2 --seed 93
```

Replace the placeholders with existing local paths. Matrix options are optional. Taps require the private 384 probe bundle from the [fidelity lab](FIDELITY_LAB.md). Gameplay uses the lab's disjoint calibration, validation and final split format. Repeat tuning with `dlss5_preseta_unified` for A. T0 is included automatically. History comparisons cannot be installed as profiles.

The private batch player accepts a job-level `neural_history` object with `variant` (0–6), `strength`, `threshold`, `max_age` in ms, `hold_static`, `fb`, `motion` (−1 automatic, 0 same, 1 global, 2 local), `sampler` (−1 automatic, 0 linear, 1 cubic), `source` (0 blended, 1 source, 2 raw) and `precision` (0 truncated, 1 nearest, 2 float). Frame fields are `source_id`, `source_ms` and `history_reset`. Fault injections are restricted to batch diagnostics. Keep `results/neural-history`, private source lists, tensors, reports and tuner scratch local. The lab only generates visual comparisons from synthetic scenes.

## Device results · 16 December 2026

Snapdragon X2 Elite Extreme, Hexagon V81, local signed runtime and existing bundles. These measurements describe this machine. Device experiments used eight CPU workers. The timing replay used a synthetic 2880×1800 source at 60 Hz, native composition, boost 1 and an independently generated spatial reference. Runs with another effect active and an earlier faulty vector build are excluded.

### Response to history

The 320 probe uses the third evaluation of an identical synthetic input, output temporal strength zero and T4 at 50%, unless indicated. Errors below are mean absolute differences from T0. RGB is in 8-bit levels. Logits are dequantized before sigmoid.

| Preset | Lift codes changed | Raw RGB Δ | Logit Δ | Render Δ | Render Δ, prior source | Render Δ, prior raw | Render Δ, +0.002 input probe |
|---|---:|---:|---:|---:|---:|---:|---:|
| A | 73.63% | 1.537 | 2.620 | 1.444 | 0.013 | 1.595 | 0.108 |
| B | 58.55% | 1.207 | 0.819 | 1.113 | 0.909 | 0.846 | 0.929 |

A valid source operand is rounded to half before centering, so even a perfectly aligned historical source differs slightly from the reset path. The unexpectedly large B response to that small change warrants caution. Changing publication to round-to-nearest or float gives render differences from T0 of 1.445 and 1.447 for A, 1.284 and 0.930 for B. There is no accuracy target here that favors either alternative. The first FP64 decode with directed half conversion matched 99.997% of A components and 99.995% of B, with maximum absolute discrepancies 0.000244 and 0.000488. The next two FP64 identity-warp updates agreed on at least 99.990% of components for both families, with a worst difference of 0.000488. This checks the recurrent arithmetic against the same device head codes and confidence masks. It is not an independent full-network or engine-motion oracle. Fewer than 0.012% of proxy-plus-edit components exactly matched at frame one. Keeping a separate neural image is justified.

At 384, the private tap player reproduced all six clean head buffers byte for byte (reset, blended and tint for each family). Changed activation codes for blended history were as follows.

| Preset | First attention projection | First block end | Deep block end | Final head |
|---|---:|---:|---:|---:|
| A | 69.84% | 87.12% | 99.94% at 38 | 99.81% |
| B | 5.77% | 45.59% | 91.58% at 18 | 99.64% |

The largest increase in endpoint occupancy among tapped tensors was 0.047 percentage points for A and 0.021 for B. Neither endpoint of the U16 lift or head was hit in the aligned 320 probe. Endpoints can be legitimate values. These probes show signal propagation and no broad saturation on the sample. They cannot establish training intent, rule out internal clipping on other scenes or prove preservation of specific facial details.

### State, parity and stability

The matrix covered all 12 presets plus four mapped cases for each of B, A and the private partitioned A ladder. Six source evaluations per case included repeats, motion and a return. All 288 T0 frame hashes matched the pre-change player. Zero strength, over-age and explicit reset matched T0 throughout. The first conditioned result matched T0 in all 48 cases. Every subsequent T4 result changed, each leg retained the expected prior source ID and graph counts stayed at one or two per evaluation. Hash equality is backed by direct comparisons of lifted codes, raw heads and rendered bytes on the sensitivity probes. This checks the unchanged control separately from the intended differences on valid history.

For each family, five runs of 320 identical frames at 320 tested T0, forced T4 at 50%, forced T6 at 25%, T4 with the live hold and a one-frame history inversion. With the hold, every result matched T0. Forced runs had 100 distinct output hashes over their last 100 frames. The metrics below use the final 20 grid corrections, scaled by 255. The last column compares the last correction with the first.

| Preset | Mode | Consecutive MAE | Two-frame MAE | Detail ratio | Mean RGB shift |
|---|---|---:|---:|---:|---|
| A | T4 | 0.010 | 0.011 | 1.051 | −0.67, −0.92, −0.74 |
| A | T6 | 0.011 | 0.012 | 1.010 | +0.26, +0.16, +0.19 |
| B | T4 | 1.109 | 1.119 | 0.974 | −0.11, −0.02, −0.13 |
| B | T6 | 1.123 | 1.241 | 0.983 | +0.18, +0.17, +0.34 |

A nearly settled with a systematic shift. B kept fluctuating without an obvious two-frame cycle. Inverting the historical sample on evaluation 121 moved A by 4.53 and B by 5.94 levels relative to clean T4. At evaluation 136 the deviations were 0.079 and 1.55. At 320 they were 0.027 and 0.99. B's residual is comparable to its ongoing fluctuations. These results give no safe nonzero universal strength bound.

### Sync delivery

Two reverse-order rounds of three seconds with two seconds of warmup, 60 Hz deadline, T4 at 25%. To reproduce, replace `--motion on` with `--mode sync --motion off`, select just `--compare-history T4` and use `--seconds 3` in the timing command. The input estimator still runs locally. All four configurations had zero display suppression. The short windows make these latency checks directional.

| Preset and grid | QNN ms T0 → T4 | p95 age ms T0 → T4 | Fresh/s T0 → T4 |
|---|---:|---:|---:|
| A 384 | 29.36 → 29.41 | 32.94 → 33.92 | 31.26 → 30.59 |
| A 384→512 | 76.84 → 77.08 | 81.56 → 84.64 | 12.46 → 12.09 |
| B 384 | 8.98 → 9.00 | 11.81 → 12.45 | 60.00 → 60.01 |
| B 384→512 | 22.94 → 23.10 | 26.72 → 28.49 | 38.43 → 35.88 |

### Async delivery with display Local motion

Two six-second rounds in opposite order per setting, each with two seconds of warmup. T4 and T6 used 25%. Age averages each round's p95. Fresh counts delivered corrections per second, independent of game FPS. Worker time divides measured motion, combined sampling and publication by completed pass count, including holds. It excludes the lift and can omit work before an early rejection. CPU is total process CPU time per fresh correction, summed across threads.

| Preset and grid | Mode | QNN ms | Age ms | Fresh/s | Worker ms/pass | CPU ms/fresh |
|---|---|---:|---:|---:|---:|---:|
| A 384 | T0 | 29.18 | 68.91 | 32.15 | — | 16.45 |
| | T4 | 29.32 | 68.85 | 32.42 | 0.84 | 18.30 |
| | T6 | 29.34 | 68.85 | 32.36 | 0.89 | 17.80 |
| A 384→512 | T0 | 76.61 | 168.44 | 12.76 | — | 48.80 |
| | T4 | 76.87 | 168.60 | 12.49 | 0.97 | 52.47 |
| | T6 | 76.95 | 168.74 | 12.48 | 0.94 | 51.46 |
| B 384 | T0 | 8.95 | 19.05 | 59.94 | — | 11.01 |
| | T4 | 8.94 | 18.92 | 59.83 | 0.91 | 12.48 |
| | T6 | 8.93 | 18.84 | 59.83 | 0.84 | 10.58 |
| B 384→512 | T0 | 22.85 | 52.42 | 39.16 | — | 20.13 |
| | T4 | 23.13 | 68.60 | 37.98 | 0.91 | 23.59 |
| | T6 | 23.15 | 68.78 | 37.48 | 1.00 | 21.84 |

The one-pass Async work is near the top of the 0.2–1.0 ms target. Two passes pay twice. B 384→512 crossed a 60 Hz presentation boundary in both rounds. Small apparent speedups within the spread of two runs are inconclusive. Suppression was zero except A 384→512, where it remained below 0.6% on average. These are controlled replays. They do not measure game frame times, thermal steady state or user-perceived response.

### Local gameplay sample

Twenty existing private frames in four disjoint scene groups were replayed at 384 with output smoothing 0.30. Four initial resets leave 16 transitions. Fourteen used some history. T4 at 50% accepted a mean weight of 0.308 before the mix. B's mean absolute edit fell from 2.262 to 2.251, horizontal edit detail rose from 0.909 to 0.914 and mean signed edit fell from 1.144 to 1.070. A's magnitude fell from 2.971 to 2.806, detail rose from 0.693 to 0.710 and signed edit rose from 0.370 to 0.659. T6 at 25% reduced magnitude to 2.202 and 2.836 respectively. No lift endpoints were hit. These are grid-correction statistics. The sample lacks verified motion, visibility and content labels, so it cannot resolve hair, facial animation, head turns, reflections or camera rotation. No game imagery is distributed.

### Motion and detail

Run `python -m scripts.neural_history_lab report` after both motion jobs to make a local table in `results/neural-history/motion.md` and links to the silent videos. The clips play 32 synthetic samples at 8 FPS for inspection. Their source clock advances at 60 Hz. T4 in the clips uses 50%, T6 uses 25%. The lower left shows the signed change in candidate-minus-control RGB after warping the previous difference by known motion, amplified 10×. Gray is zero or unavailable correspondence. The other panels show input confidence and current-to-previous tile motion.

The scene has a static start, a scrolling wall, foliage, thin fence slats, a moving cloth layer, a screen-fixed bar, abrupt exposure changes and a cut. Masked frame means are averaged over frames with samples. Grid error measures absolute change in the correction at corresponding visible surfaces in 8-bit levels. Wall and cloth measure the displayed correction. Magnitude and horizontal gradient detail guard against simply weakening the effect. The last column measures distance from T0 where an in-frame surface becomes visible. It cannot determine the correct enhancement there.

| Preset | Input | Output filter | Grid error | Wall | Cloth | Magnitude | Detail | Reveal Δ |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| A | T0 | 0 | 1.833 | 1.715 | 1.697 | 5.624 | 0.636 | — |
| A | T4 50% | 0 | 1.655 | 1.530 | 1.519 | 5.687 | 0.650 | 0.934 |
| A | T0 | 0.30 | 1.674 | 1.523 | 1.315 | 5.591 | 0.667 | — |
| A | T4 50% | 0.30 | 1.488 | 1.336 | 1.223 | 5.667 | 0.670 | 0.910 |
| A | T4 25% | 0.30 | 1.564 | 1.414 | 1.247 | 5.520 | 0.662 | 0.445 |
| A | T6 25% | 0.30 | 1.574 | 1.423 | 1.258 | 5.531 | 0.663 | 0.391 |
| B | T0 | 0 | 1.670 | 1.521 | 1.768 | 4.467 | 0.580 | — |
| B | T4 50% | 0 | 1.705 | 1.544 | 1.740 | 4.446 | 0.565 | 1.195 |
| B | T0 | 0.30 | 1.479 | 1.312 | 1.282 | 4.401 | 0.602 | — |
| B | T4 50% | 0.30 | 1.438 | 1.291 | 1.127 | 4.400 | 0.583 | 1.166 |
| B | T4 25% | 0.30 | 1.398 | 1.251 | 1.118 | 4.341 | 0.586 | 1.330 |
| B | T6 25% | 0.30 | 1.397 | 1.239 | 1.250 | 4.410 | 0.593 | 1.299 |

All modes rejected the cut and both exposure transitions. T4 accepted 79.7% of visible positions and 17.5% of invalid positions on the per-frame metric. T6 accepted 76.7% and 12.2%. T2 scored 75.0% and 8.7%, but B's moving-cloth error rose to 1.344. A's T3 had slightly lower grid error (1.480) than T4 and a larger reveal difference (0.979). The A T4 HUD error rose from 0.673 to 0.736. The raw sigmoid Brier score against synthetic visibility went from 0.630 to 0.317 on A and 0.810 to 0.775 on B with T4 at 50%. There is no basis to use this channel alone for rejection.

In the magnified crops, the gold trim stays distinct in both images. In the rapid pan the matcher follows the wall well, while much of the cloth interior goes dark on the confidence map. Subtle differences in the wall and foliage become easier to see in the signed view. These observations and the remaining false matches argue against deriving a quality preset solely from lower temporal error.

### CPU measurements

At 320 with output filtering, median T4 stage costs in ms for A/B were motion 0.168/0.125, fused confidence and sampling 0.130/0.084, lift 0.172/0.156 and publication 0.298/0.206. Host time including input and decode rose by 0.579/0.390 ms over T0. Short paired matrix estimates for 640 rose by 1.55/1.50 ms. The 512→640 pair rose by 3.08/2.33 ms. Large grids miss the initial CPU target.

Run `python -m scripts.neural_history_lab host` for the independent eight-thread microbenchmarks. Median of 101 warmed runs, in ms. Copy moves one float RGB proxy. Confidence measures an integer-aligned maximum RGB error and ramp. The integer mix includes confidence, sampling, conversion and stores. The two final columns force fractional samples everywhere. Each includes dispatch and synchronization, so do not add the columns.

| Grid | Empty dispatch | Copy | Confidence | Integer mix | Linear | Five-tap |
|---|---:|---:|---:|---:|---:|---:|
| 320×192 | 0.018 | 0.022 | 0.023 | 0.040 | 0.219 | 0.542 |
| 384×224 | 0.009 | 0.016 | 0.020 | 0.042 | 0.179 | 0.754 |
| 512×288 | 0.012 | 0.022 | 0.031 | 0.076 | 0.290 | 1.284 |

A source copy at 384 moves 1,032,192 bytes in each direction. Cache residency and physical memory traffic were not measured. The isolated cost and similar or worse motion scores give little reason to prefer cubic sampling.
